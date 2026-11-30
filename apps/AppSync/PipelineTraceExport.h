// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Optional export-only format: never a generic file-serving API.
#define ELDEN_PIPE_ROW 72u
#define ELDEN_PIPE_MAX (16u << 20)
#define ELDEN_PIPE_MAGIC 0x50495045u

static inline uint32_t elden_pipe_u32(const uint8_t *p) {
    return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
static inline uint64_t elden_pipe_u64(const uint8_t *p) {
    return elden_pipe_u32(p)|(uint64_t)elden_pipe_u32(p+4)<<32;
}
static inline int elden_pipe_hex(char c) {
    if(c>='0' && c<='9')return c-'0';
    if(c>='a' && c<='f')return c-'a'+10;
    if(c>='A' && c<='F')return c-'A'+10;
    return -1;
}
static inline bool elden_pipe_uuid(const char *s,uint8_t out[16]) {
    if(!s || strlen(s)!=36)return false;
    uint8_t b[16]={0};unsigned n=0;
    for(unsigned i=0;i<36;) {
        if(i==8 || i==13 || i==18 || i==23){if(s[i++]!='-')return false;continue;}
        int hi=elden_pipe_hex(s[i++]),lo=elden_pipe_hex(s[i++]);
        if(hi<0 || lo<0 || n>=sizeof b)return false;
        b[n++]=(uint8_t)((hi<<4)|lo);
    }
    if(n!=sizeof b)return false;
    memcpy(out,b,sizeof b);return true;
}
static inline bool elden_pipe_validate(const uint8_t *data,size_t bytes,const uint8_t boot[16]) {
    if(!data || !boot || bytes<2*ELDEN_PIPE_ROW || bytes>ELDEN_PIPE_MAX || bytes%ELDEN_PIPE_ROW)return false;
    // Type 0 PIPE v3, known UUID, actual current boot, nonempty anchors/PID.
    if(elden_pipe_u32(data)!=0 || elden_pipe_u32(data+40)!=ELDEN_PIPE_MAGIC ||
       elden_pipe_u32(data+52)!=3 || elden_pipe_u32(data+64)!=1 ||
       !elden_pipe_u64(data+8) || !elden_pipe_u64(data+16) || !elden_pipe_u32(data+44) || memcmp(data+24,boot,16))return false;
    uint64_t last=0,cursor=1,lost=0,contention=0;bool work=false,capped=false;
    for(size_t at=ELDEN_PIPE_ROW;at<bytes;at+=ELDEN_PIPE_ROW) {
        const uint8_t *r=data+at;uint32_t type=elden_pipe_u32(r),a=elden_pipe_u32(r+40);
        uint64_t t0=elden_pipe_u64(r+8),seq=elden_pipe_u64(r+16),t2=elden_pipe_u64(r+24),t3=elden_pipe_u64(r+32);
        if(capped || !t0)return false;
        if(type==8) {
            uint32_t chunks=elden_pipe_u32(r+56),packed=elden_pipe_u32(r+60),flags=elden_pipe_u32(r+64),buffers=elden_pipe_u32(r+68);
            uint32_t packed_chunks=(chunks>127?127:chunks)|((flags&1)?128:0);
            if(seq<=last || seq<cursor || elden_pipe_u32(r+4)!=(uint32_t)seq || t0>t2 || t2>t3 ||
               !(a&0x7fffffffu) || !chunks || chunks>buffers || flags&~3u ||
               ((packed>>16)&255)!=packed_chunks || (packed>>24)!=(buffers>255?255:buffers))return false;
            last=seq;work=true;
        } else if(type==24) {
            if(last==UINT64_MAX || seq<last+1 || seq<cursor || t2<lost || t3<contention || a&~1u || elden_pipe_u32(r+4))return false;
            for(unsigned i=44;i<ELDEN_PIPE_ROW;i+=4)if(elden_pipe_u32(r+i))return false;
            cursor=seq;lost=t2;contention=t3;capped=(a&1)!=0;
        } else return false;
    }
    return work;
}

// The only production caller uses the three compiled-in writer paths below.
// No request data ever reaches this helper. Walk each component without
// following symlinks; an intermediate alias is also refused.
static inline int elden_pipe_open_nofollow(const char *fixed) {
    if(!fixed || fixed[0]!='/')return -1;
    int parent=open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(parent<0)return -1;
    const char *at=fixed+1;
    while(*at) {
        const char *slash=strchr(at,'/');size_t n=slash?(size_t)(slash-at):strlen(at);
        char part[256];
        if(!n || n>=sizeof part || (n==1 && at[0]=='.') || (n==2 && at[0]=='.' && at[1]=='.')){close(parent);return -1;}
        memcpy(part,at,n);part[n]=0;
        int flags=O_RDONLY|O_NOFOLLOW|O_CLOEXEC|(slash?O_DIRECTORY:O_NONBLOCK);
        int next=openat(parent,part,flags);close(parent);
        if(next<0)return -1;
        if(!slash)return next;
        parent=next;at=slash+1;
    }
    close(parent);return -1;
}
static inline bool elden_pipe_owner(uid_t uid) {return uid==0 || uid==501;}
static inline bool elden_pipe_stat_ok(const struct stat *s) {
    return S_ISREG(s->st_mode) && elden_pipe_owner(s->st_uid) && s->st_nlink==1 && !(s->st_mode&(S_IWGRP|S_IWOTH)) &&
           s->st_size>=2*ELDEN_PIPE_ROW && s->st_size<=ELDEN_PIPE_MAX && !(s->st_size%ELDEN_PIPE_ROW);
}
static inline bool elden_pipe_unchanged(const struct stat *a,const struct stat *b) {
    if(a->st_dev!=b->st_dev || a->st_ino!=b->st_ino || a->st_size!=b->st_size || a->st_mode!=b->st_mode || a->st_uid!=b->st_uid || a->st_nlink!=b->st_nlink)return false;
#if defined(__APPLE__)
    return a->st_mtimespec.tv_sec==b->st_mtimespec.tv_sec && a->st_mtimespec.tv_nsec==b->st_mtimespec.tv_nsec &&
           a->st_ctimespec.tv_sec==b->st_ctimespec.tv_sec && a->st_ctimespec.tv_nsec==b->st_ctimespec.tv_nsec;
#else
    return a->st_mtim.tv_sec==b->st_mtim.tv_sec && a->st_mtim.tv_nsec==b->st_mtim.tv_nsec &&
           a->st_ctim.tv_sec==b->st_ctim.tv_sec && a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
#endif
}
typedef struct {uint8_t *bytes;size_t size;} EldenPipeSnapshot;
static inline void elden_pipe_dispose(EldenPipeSnapshot *s) {free(s->bytes);s->bytes=NULL;s->size=0;}
static inline bool elden_pipe_read_snapshot(const char *fixed,const uint8_t boot[16],EldenPipeSnapshot *out) {
    int fd=elden_pipe_open_nofollow(fixed);if(fd<0)return false;
    struct stat before,after;
    if(fstat(fd,&before) || !elden_pipe_stat_ok(&before)){close(fd);return false;}
    size_t size=(size_t)before.st_size;uint8_t *data=malloc(size);
    if(!data){close(fd);return false;}
    size_t at=0;
    while(at<size) {
        ssize_t n=pread(fd,data+at,size-at,(off_t)at);
        if(n<0 && errno==EINTR)continue;
        if(n<=0)break;
        at+=(size_t)n;
    }
    bool ok=at==size && !fstat(fd,&after) && elden_pipe_stat_ok(&after) && elden_pipe_unchanged(&before,&after) && elden_pipe_validate(data,size,boot);
    close(fd);
    if(!ok){free(data);return false;}
    out->bytes=data;out->size=size;return true;
}

static inline bool elden_pipe_read_current(const uint8_t boot[16],EldenPipeSnapshot *out) {
    static const char *const paths[]={
        "/private/var/mobile/Library/Caches/com.apple.backboardd/m2v/frames.trace",
        "/private/var/root/Library/Caches/com.apple.backboardd/m2v/frames.trace",
        "/private/var/tmp/NativeAdrenoMetal.trace/frames.trace"};
    EldenPipeSnapshot chosen={0};
    for(unsigned i=0;i<sizeof paths/sizeof paths[0];++i) {
        EldenPipeSnapshot sample={0};
        if(!elden_pipe_read_snapshot(paths[i],boot,&sample))continue;
        if(chosen.bytes){elden_pipe_dispose(&sample);elden_pipe_dispose(&chosen);return false;}
        chosen=sample;
    }
    if(!chosen.bytes)return false;
    *out=chosen;return true;
}
