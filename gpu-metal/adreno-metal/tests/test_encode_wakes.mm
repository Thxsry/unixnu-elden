// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "EncodeWakePolicy.h"
#include <dispatch/dispatch.h>
#include <cassert>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

using namespace EncodeWakePolicy;
struct Waiter {
    uint64_t target=0;
    Waiter *next=nullptr;
    dispatch_semaphore_t signal=dispatch_semaphore_create(0);
};

int main() {
    Consumer consumer;
    assert(!consumer.takeWake());
    consumer.arm();assert(consumer.takeWake());assert(!consumer.takeWake());
    Waiter a,b,c;Waiter *head=nullptr;
    push(head,&a,2);push(head,&b,4);push(head,&c,1);
    Waiter *ready=takeReady(head,2);
    assert(ready==&a && ready->next==&c && !c.next && head==&b);
    assert(!takeReady(head,3));assert(takeReady(head,4)==&b && !head);

    // Exercise the real Darwin semaphore path, including signal-before-wait,
    // many producers, out-of-order drain registration and FIFO completions.
    std::mutex lock;
    std::deque<uint64_t> queue;
    dispatch_semaphore_t work=dispatch_semaphore_create(0);
    uint64_t queued=0,done=0;
    bool stopping=false;
    std::atomic<uint64_t> executed{0};
    std::thread worker([&] {
        std::unique_lock<std::mutex> g(lock);
        for(;;) {
            while(queue.empty() && !stopping) {
                consumer.arm();g.unlock();
                assert(dispatch_semaphore_wait(work,dispatch_time(DISPATCH_TIME_NOW,10*NSEC_PER_SEC))==0);
                g.lock();
            }
            if(queue.empty() && stopping)break;
            const uint64_t serial=queue.front();queue.pop_front();g.unlock();
            assert(executed.fetch_add(1)+1==serial);
            g.lock();done=serial;Waiter *list=takeReady(head,done);g.unlock();
            while(list) {
                Waiter *next=list->next;dispatch_semaphore_t signal=list->signal;
                dispatch_semaphore_signal(signal);list=next;
            }
            g.lock();
        }
    });
    auto drain=[&] {
        std::unique_lock<std::mutex> g(lock);const uint64_t target=queued;
        if(done>=target)return;
        Waiter waiter;push(head,&waiter,target);g.unlock();
        assert(dispatch_semaphore_wait(waiter.signal,dispatch_time(DISPATCH_TIME_NOW,10*NSEC_PER_SEC))==0);
        g.lock();assert(done>=target);assert(executed.load()>=target);
    };
    std::vector<std::thread> producers;
    for(int i=0;i<4;++i)producers.emplace_back([&] {
        for(int j=0;j<2500;++j) {
            bool wake;
            {std::lock_guard<std::mutex> g(lock);queue.push_back(++queued);wake=consumer.takeWake();}
            if(wake)dispatch_semaphore_signal(work);
            if(j%13==0)drain();
        }
        drain();
    });
    for(auto &p:producers)p.join();
    drain();bool wake;
    {std::lock_guard<std::mutex> g(lock);assert(done==10000 && !head);stopping=true;wake=consumer.takeWake();}
    if(wake)dispatch_semaphore_signal(work);
    worker.join();
    assert(executed.load()==10000);
}
