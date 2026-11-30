// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ImportSweepPolicy.h"
#include <cstdio>
int main() {
    using namespace ImportSweepPolicy;
    static_assert(sameRevision(100,100));
    static_assert(!sameRevision(100,101));
    static_assert(!expired(99,100,1));
    static_assert(!expired(100,0,1));
    static_assert(!expired(1000,900,101));
    static_assert(expired(1000,900,100));
    static_assert(limits(true).entries==192);
    static_assert(limits(false).entries==12);
    static_assert(!overLimit(limits(false),12,16ull<<20));
    static_assert(overLimit(limits(false),13,16ull<<20));
    static_assert(overLimit(limits(false),12,(16ull<<20)+1));
    std::puts("PASS: import cache revision, idle TTL, count and byte budgets");
}
