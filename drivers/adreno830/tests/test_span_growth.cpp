// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NativeAdrenoSpanGrowth.h"
#include <cassert>
#include <cstdio>
int main() {
    static_assert(NativeAdrenoNextSpanCapacity(0,1)==1);
    static_assert(NativeAdrenoNextSpanCapacity(0,64)==64);
    static_assert(NativeAdrenoNextSpanCapacity(64,65)==65);
    static_assert(NativeAdrenoNextSpanCapacity(64,1024)==128);
    static_assert(NativeAdrenoNextSpanCapacity(1024,1024)==0);
    for(size_t limit=1;limit<=262144;limit=limit*2+1) {
        size_t cap=0;
        while(cap<limit){size_t n=NativeAdrenoNextSpanCapacity(cap,limit);assert(n>cap && n<=limit);cap=n;}
    }
    std::puts("PASS: dynamic BO span growth, single-page and maximum bounds");
}
