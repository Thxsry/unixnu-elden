// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The caller serializes these operations with the encoder's queue lock.
// A sleeping consumer owns exactly one future wake. Multiple submissions
// while it is running need no syscall. A drain waiter is only detached after
// its exact FIFO generation has executed; the notifier owns the detached
// list until it signals the corresponding native semaphore.
namespace EncodeWakePolicy {
class Consumer {
    bool sleeping_=false;
public:
    void arm() { sleeping_=true; }
    bool takeWake() {
        const bool wake=sleeping_;
        sleeping_=false;
        return wake;
    }
};

template<class Waiter> void push(Waiter *&head,Waiter *entry,uint64_t target) {
    entry->target=target;
    entry->next=head;
    head=entry;
}

template<class Waiter> Waiter *takeReady(Waiter *&head,uint64_t completed) {
    Waiter *ready=nullptr;
    for(Waiter **p=&head;*p;) {
        Waiter *entry=*p;
        if(entry->target>completed){p=&entry->next;continue;}
        *p=entry->next;
        entry->next=ready;
        ready=entry;
    }
    return ready;
}
} // namespace EncodeWakePolicy
