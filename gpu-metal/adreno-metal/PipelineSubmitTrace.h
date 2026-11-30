// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include <string.h>

namespace PipelineSubmitTrace {
// Wire ABI of tu_darwin_pipeline_ring_read in the optional Mesa patch.
struct Submit {
    uint64_t seq, beginNs, finalReplyNs, returnNs;
    uint32_t fence, syncWaitUs, callUs, spaceWaitUs;
    uint32_t busy, chunks, buffers, flags;
};
static_assert(sizeof(Submit)==64,"pipeline submit wire");

// Same 72-byte physical layout as the existing frames.trace type 8. The
// version-3 PIPE header distinguishes this file from a full diagnostic.
struct Row {
    uint32_t type,idx;
    uint64_t t0,t1,t2,t3;
    uint32_t a,b,c,d,tid,cpu0,cpu1,tid2;
};
static_assert(sizeof(Row)==72,"frames.trace row");
constexpr uint32_t version=3, magic=0x50495045u;
constexpr uint32_t submitType=8, lossType=24;
constexpr uint32_t fileCapFlag=1;
constexpr uint64_t fileRows=(16ull<<20)/sizeof(Row);

inline int hexDigit(char v) {
    if(v>='0' && v<='9')return v-'0';
    if(v>='a' && v<='f')return v-'a'+10;
    if(v>='A' && v<='F')return v-'A'+10;
    return -1;
}
inline bool bootUuid(const char *uuid,uint8_t out[16]) {
    if(!uuid || strlen(uuid)!=36)return false;
    uint8_t bytes[16]={};unsigned n=0;
    for(unsigned i=0;i<36;) {
        if(i==8 || i==13 || i==18 || i==23){if(uuid[i++]!='-')return false;continue;}
        const int hi=hexDigit(uuid[i++]),lo=hexDigit(uuid[i++]);
        if(hi<0 || lo<0 || n>=16)return false;
        bytes[n++]=uint8_t((hi<<4)|lo);
    }
    if(n!=16)return false;
    memcpy(out,bytes,sizeof bytes);return true;
}
inline Row header(uint64_t uptimeUs,uint64_t wallUs,uint32_t pid,const char *boot) {
    Row row{};row.t0=uptimeUs;row.t1=wallUs;row.a=magic;row.b=pid;
    row.c=uint32_t(wallUs/1000000);row.d=version;
    uint8_t uuid[16]={};if(bootUuid(boot,uuid)){memcpy(&row.t2,uuid,8);memcpy(&row.t3,uuid+8,8);row.cpu1=1;}
    return row;
}
inline uint32_t limit(uint32_t v,uint32_t max){return v>max?max:v;}
inline Row submission(const Submit &s) {
    Row row{};row.type=submitType;row.idx=uint32_t(s.seq);
    row.t0=s.beginNs/1000;row.t1=s.seq;row.t2=s.finalReplyNs/1000;row.t3=s.returnNs/1000;
    row.a=s.fence;row.b=s.syncWaitUs;row.c=s.callUs;row.d=s.spaceWaitUs;
    // Keep the legacy type-8 packed fields interpretable. The exact 32-bit
    // chunk/buffer counts are in tid/tid2, and flags are in cpu1.
    const uint32_t chunks=limit(s.chunks,127u)|((s.flags&1u)?128u:0u);
    row.cpu0=limit(s.busy,65535u)|(chunks<<16)|(limit(s.buffers,255u)<<24);
    row.tid=s.chunks;row.tid2=s.buffers;row.cpu1=s.flags;return row;
}
inline Row loss(uint64_t atUs,uint64_t next,uint64_t overwritten,uint64_t contention,uint32_t flags=0) {
    Row row{};row.type=lossType;row.t0=atUs;row.t1=next;row.t2=overwritten;row.t3=contention;row.a=flags;return row;
}
}
