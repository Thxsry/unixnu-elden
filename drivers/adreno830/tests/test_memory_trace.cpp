/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoMemoryTrace.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>
int main() {
    constexpr uint64_t M=1ull<<20;
    assert(NativeAdrenoMemoryTraceClass(4096,19999)==0);
    assert(NativeAdrenoMemoryTraceClass(4096,20000)==1);
    assert(NativeAdrenoMemoryTraceClass(64*M,0)==2);
    assert(NativeAdrenoMemoryTraceClass(160*M-1,90000)==2);
    assert(NativeAdrenoMemoryTraceClass(160*M,0)==3);
    assert(NativeAdrenoMemoryTraceClass(192*M,51907)==3);
    volatile uint32_t counters[4]={};
    std::atomic<unsigned> admitted{0};
    std::vector<std::thread> threads;
    for(unsigned i=0;i<8;++i)threads.emplace_back([&]{
        for(unsigned j=0;j<1000;++j)
            if(NativeAdrenoMemoryTraceTake(&counters[1],16))++admitted;
    });
    for(auto &t:threads)t.join();
    assert(admitted==16 && counters[1]==16);
    assert(!NativeAdrenoMemoryTraceTake(&counters[1],16));
    assert(NativeAdrenoMemoryTraceTake(&counters[3],16));
    assert(counters[3]==1);  // small slow bursts cannot exhaust the huge-BO allowance
    std::puts("PASS: bounded native allocation trace classes and concurrent sample admission");
}
