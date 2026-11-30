// SPDX-License-Identifier: MIT
#include "AllocationTracePolicy.h"
#include <cassert>
#include <cstring>
#include <cstdio>
int main() {
    using namespace AllocationTracePolicy;
    assert(Class(4096,19999)==0 && Class(4096,20000)==1);
    assert(Class(64*kMiB,0)==2 && Class(160*kMiB,0)==3);
    // Common display-sized BGRA/RGBA16F/MSAA resources are not mistaken for
    // exact heaps: the candidate merely bounds the optional size query.
    assert(textureCandidateBytes(2,1904,3040,1,1,1,1)<128*kMiB);
    assert(textureCandidateBytes(4,1904,3040,1,1,1,4)>=128*kMiB);
    assert(textureCandidateBytes(5,1024,1024,1,1,1,1)==96*kMiB);
    assert(textureCandidateBytes(6,UINT64_MAX,UINT64_MAX,1,1,2,1)==UINT64_MAX);
    char row[64];
    int len=format(row,sizeof row,'H',48,UINT32_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,true);
    assert(len>0 && len<=62 && (size_t)len==strlen(row));
    len=format(row,sizeof row,'H',1,1071,481545376,51907,201326592,64,true);
    assert(len>0 && len<=62 && !strcmp(row,"AL H 1 42f 1cb3cca0 cac3 c000000 40 1"));
    len=shape(row,sizeof row,48,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX);
    assert(len>0 && len<=62 && (size_t)len==strlen(row));
    std::puts("PASS: bounded allocation provenance and conservative texture candidate policy");
}
