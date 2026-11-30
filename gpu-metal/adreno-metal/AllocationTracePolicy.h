// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

// Diagnostic only: AL records fit the existing 62-character kernel text
// channel. All numeric fields are hexadecimal except the success flag.
// Requested heap/buffer bytes or texture's *reported* allocatedSize is not
// necessarily the kernel BO size (Turnip can use a rounded size class).
namespace AllocationTracePolicy {
constexpr uint64_t kMiB=1ull<<20;
constexpr unsigned Class(uint64_t bytes,uint64_t elapsedUs) {
    return bytes>=160*kMiB?3:bytes>=64*kMiB?2:elapsedUs>=20000?1:0;
}
constexpr uint64_t saturatedMultiply(uint64_t a,uint64_t b) {
    return b && a>UINT64_MAX/b?UINT64_MAX:a*b;
}
constexpr uint64_t textureCandidateBytes(uint64_t type,uint64_t width,uint64_t height,uint64_t depth,
                                         uint64_t array,uint64_t levels,uint64_t samples) {
    // A conservative candidate for querying allocatedSize, not a layout or
    // allocation formula. 16 bytes/texel bounds the largest Metal scalar
    // formats here, all mip levels occupy <2x the base, and cube faces need 6x.
    uint64_t v=saturatedMultiply(width,height);
    v=saturatedMultiply(v,depth);v=saturatedMultiply(v,array);v=saturatedMultiply(v,samples);
    if(type==5 || type==6)v=saturatedMultiply(v,6);
    if(levels>1)v=saturatedMultiply(v,2);
    return saturatedMultiply(v,16);
}
constexpr uint32_t u32(uint64_t n) {return n>UINT32_MAX?UINT32_MAX:(uint32_t)n;}
constexpr uint32_t u16(uint64_t n) {return n>65535u?65535u:(uint32_t)n;}
inline int format(char *out,size_t n,char kind,unsigned id,uint32_t tid,uint64_t beganUs,uint64_t tookUs,
                  uint64_t bytes,uint64_t options,bool ok) {
    // id is a bounded per-process sample (<=48). Width remains <=62 even
    // for a maximal 64-bit timestamp; clamping only diagnostic integers.
    return snprintf(out,n,"AL %c %x %x %llx %x %x %x %u",kind,id&255u,tid,
                    (unsigned long long)beganUs,u32(tookUs),u32(bytes),u32(options),ok?1u:0u);
}
inline int shape(char *out,size_t n,unsigned id,uint64_t type,uint64_t format,uint64_t width,uint64_t height,
                 uint64_t depth,uint64_t array,uint64_t levels,uint64_t samples) {
    return snprintf(out,n,"AX %x %x %x %x %x %x %x %x %x",id&255u,u16(type),u16(format),u16(width),
                    u16(height),u16(depth),u16(array),u16(levels),u16(samples));
}
} // namespace AllocationTracePolicy
