// SPDX-License-Identifier: BSD-2-Clause-Patent
// Elden VideoToolbox Paravirtualization kernel service (Phase 0 + Phase 2 Iris VPU35 HW Decode).
// Exposes AppleVideoToolboxParavirtualizationDriver + AppleVideoToolboxParavirtualizationUserClient
// matching stock iPadOS 27.2.1 VideoToolboxParavirtualizationSupport ABI (selectors 0..4,
// G2H IOBufferMemoryDescriptor, H2G IOSharedDataQueue + Mach notification port).
//
// When boot-arg `iris=2` brings up SM8750 Iris VPU35 (`elden_iris_decode_ready() == true`),
// this driver serves the full `'vtpv'` wire protocol for hardware H.264 ('avc1') & HEVC ('hvc1')
// decoding uniformly to ALL processes (zero process-name whitelists). Otherwise it cleanly
// returns kVTCouldNotFindVideoDecoderErr (-12906) so VideoToolbox uses stock software decode.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOSharedDataQueue.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/OSByteOrder.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "EldenIris24B156/EldenIrisDecode.h"
#include "EldenIris24B156/EldenIrisEncHfi.h"
#include "EldenIris24B156/EldenIrisEncode.h"
#include "EldenIris24B156/EldenIrisHfi.h"

extern "C" {
void proc_selfname(void *buf, int size);
OSObject *native_legacy_surface_lookup(OSObject *root, uint32_t surfaceID, task_t task);
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *surf);
uint32_t native_legacy_surface_planes(OSObject *surf);
uint64_t native_legacy_surface_plane_offset(OSObject *surf, uint32_t plane);
uint64_t native_legacy_surface_plane_stride(OSObject *surf, uint32_t plane);
}

namespace {

constexpr uint64_t kMinG2HBytes = 0x4000ULL;
constexpr uint64_t kMaxG2HBytes = 64ULL * 1024ULL * 1024ULL;
constexpr uint32_t kH2GQueueBytes = 0x100000U; /* 1 MiB ring; fits 4K IDR 'Eemt' bursts without stall */
constexpr uint32_t kH2GMaxEntryBytes = 0x4000U;
constexpr uint32_t kMaxFragBytes = 8u * 1024u * 1024u;
constexpr uint32_t kMaxSessionsPerClient = 8u;
constexpr uint32_t kMaxEncSessionsPerClient = 4u;
constexpr uint32_t kMaxPendingWaiters = 16u;

constexpr int32_t kCMBaseObjectError_UnsupportedOperation = -12782;
constexpr int32_t kVTPropertyNotSupportedErr = -12900;
constexpr int32_t kVTCouldNotFindVideoDecoderErr = -12906;
constexpr int32_t kVTCouldNotFindVideoEncoderErr = -12908;
constexpr int32_t kVTParameterErr = -12902;
constexpr int32_t kVTVideoDecoderBadDataErr = -12909;
constexpr int32_t kVTVideoEncoderMalfunctionErr = -12911;

/* 'vtpv' FourCCs */
constexpr uint32_t kBoxVtpv = 0x76747076u; /* 'vtpv' */
constexpr uint32_t kBoxPara = 0x70617261u; /* 'para' */
constexpr uint32_t kCodecAvc1 = 0x61766331u; /* 'avc1' */
constexpr uint32_t kCodecHvc1 = 0x68766331u; /* 'hvc1' */

constexpr uint32_t kMsgDecs = 0x64656373u; /* 'decs' */
constexpr uint32_t kMsgDcap = 0x64636170u; /* 'dcap' */
constexpr uint32_t kMsgEncs = 0x656e6373u; /* 'encs' */
constexpr uint32_t kMsgMeps = 0x6d657073u; /* 'meps' */
constexpr uint32_t kMsgJcap = 0x6a636170u; /* 'jcap' */
constexpr uint32_t kMsgRemUui = 0x2d757569u; /* '-uui' */
constexpr uint32_t kMsgRemAll = 0x2d616c6cu; /* '-all' */
constexpr uint32_t kMsgAddDec = 0x2b646563u; /* '+dec' */
constexpr uint32_t kMsgRemDec = 0x2d646563u; /* '-dec' */
constexpr uint32_t kMsgDsup = 0x64737570u; /* 'dsup' */
constexpr uint32_t kMsgDcop = 0x64636f70u; /* 'dcop' */
constexpr uint32_t kMsgDset = 0x64736574u; /* 'dset' */
constexpr uint32_t kMsgDmul = 0x646d756cu; /* 'dmul' */
constexpr uint32_t kMsgDsav = 0x64736176u; /* 'dsav' */
constexpr uint32_t kMsgDcan = 0x6463616eu; /* 'dcan' */
constexpr uint32_t kMsgDsta = 0x64737461u; /* 'dsta' */
constexpr uint32_t kMsgDsts = 0x64737473u; /* 'dsts' (tile decode start - unsupported on Iris VPU35) */
constexpr uint32_t kMsgDfrm = 0x6466726du; /* 'dfrm' */
constexpr uint32_t kMsgDfin = 0x6466696eu; /* 'dfin' */
constexpr uint32_t kMsgDinv = 0x64696e76u; /* 'dinv' */
constexpr uint32_t kMsgDpba = 0x44706261u; /* 'Dpba' */
constexpr uint32_t kMsgDbuf = 0x44627566u; /* 'Dbuf' */
constexpr uint32_t kMsgDemt = 0x44656d74u; /* 'Demt' */
constexpr uint32_t kMsgDfub = 0x44667562u; /* 'Dfub' */
constexpr uint32_t kMsgAddEnc = 0x2b656e63u; /* '+enc' */
constexpr uint32_t kMsgRemEnc = 0x2d656e63u; /* '-enc' */
constexpr uint32_t kMsgEsup = 0x65737570u; /* 'esup' */
constexpr uint32_t kMsgEcop = 0x65636f70u; /* 'ecop' */
constexpr uint32_t kMsgEset = 0x65736574u; /* 'eset' */
constexpr uint32_t kMsgEmul = 0x656d756cu; /* 'emul' */
constexpr uint32_t kMsgEsav = 0x65736176u; /* 'esav' */
constexpr uint32_t kMsgEsta = 0x65737461u; /* 'esta' */
constexpr uint32_t kMsgEsts = 0x65737473u; /* 'ests' (tile encode start - unsupported on Iris VPU35) */
constexpr uint32_t kMsgEpfr = 0x65706672u; /* 'epfr' */
constexpr uint32_t kMsgEfrm = 0x6566726du; /* 'efrm' */
constexpr uint32_t kMsgEcfr = 0x65636672u; /* 'ecfr' */
constexpr uint32_t kMsgEinv = 0x65696e76u; /* 'einv' */
constexpr uint32_t kMsgEpba = 0x45706261u; /* 'Epba' */

/* Parameter keys */
constexpr uint32_t kKeyVer = 0x2c766572u; /* ',ver' */
constexpr uint32_t kKeyErr = 0x2c657272u; /* ',err' */
constexpr uint32_t kKeyDec = 0x2c646563u; /* ',dec' */
constexpr uint32_t kKeyEnc = 0x2c656e63u; /* ',enc' */
constexpr uint32_t kKeyMep = 0x2c6d6570u; /* ',mep' */
constexpr uint32_t kKeyCod = 0x2c636f64u; /* ',cod' */
constexpr uint32_t kKeyDca = 0x2c646361u; /* ',dca' */
constexpr uint32_t kKeyHin = 0x2c68696eu; /* ',hin' */
constexpr uint32_t kKeySup = 0x2c737570u; /* ',sup' */
constexpr uint32_t kKeyKey = 0x2c6b6579u; /* ',key' */
constexpr uint32_t kKeyVal = 0x2c76616cu; /* ',val' */
constexpr uint32_t kKeyPro = 0x2c70726fu; /* ',pro' */
constexpr uint32_t kKeyCan = 0x2c63616eu; /* ',can' */
constexpr uint32_t kKeyFds = 0x2c666473u; /* ',fds' */
constexpr uint32_t kKeyPba = 0x2c706261u; /* ',pba' */
constexpr uint32_t kKeyFrm = 0x2c66726du; /* ',frm' */
constexpr uint32_t kKeyDfl = 0x2c64666cu; /* ',dfl' */
constexpr uint32_t kKeySbf = 0x2c736266u; /* ',sbf' */
constexpr uint32_t kKeyInf = 0x2c696e66u; /* ',inf' */
constexpr uint32_t kKeyUui = 0x2c757569u; /* ',uui' */
constexpr uint32_t kKeyUiP = 0x2c75692bu; /* ',ui+' */
constexpr uint32_t kKeyVdi = 0x2c766469u; /* ',vdi' */
constexpr uint32_t kKeyPts = 0x2c707473u; /* ',pts' */
constexpr uint32_t kKeyDur = 0x2c647572u; /* ',dur' */
constexpr uint32_t kKeyFpr = 0x2c667072u; /* ',fpr' */

/* Parameter types */
constexpr uint32_t kTypU32 = 0x3d753332u; /* '=u32' */
constexpr uint32_t kTypS32 = 0x3d733332u; /* '=s32' */
constexpr uint32_t kTypS64 = 0x3d733634u; /* '=s64' */
constexpr uint32_t kTypUui = 0x3d757569u; /* '=uui' */
constexpr uint32_t kTypUiP = 0x3d75692bu; /* '=ui+' */
constexpr uint32_t kTypPls = 0x3d706c73u; /* '=pls' */
constexpr uint32_t kTypWxh = 0x3d777868u; /* '=wxh' */
constexpr uint32_t kTypTim = 0x3d74696du; /* '=tim' */

/* 'vtpv' header flags */
constexpr uint32_t kFlagG2HExpectsReply = 0x01u;
constexpr uint32_t kFlagH2GExpectsReply = 0x02u;
constexpr uint32_t kFlagH2GIsReply      = 0x04u;
constexpr uint32_t kFlagG2HIsReply      = 0x08u;
constexpr uint32_t kFlagHasMoreFrags    = 0x10u;

static uint64_t nowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}
#if ELDEN_BUILD_MEDIA_DIAG

/* Opt-in single-frame/cover telemetry. Do not enable verbose protocol dumps:
 * the guest messages may contain real media, UUIDs and arbitrary attachments.
 * The normal encode/decode, IOSurface and session lifecycle are unchanged. */
static bool coverDiagEnabled()
{
    uint32_t enabled = 0u;
    return PE_parse_boot_argn("elden-iris-coverdiag", &enabled, sizeof(enabled)) && enabled != 0u;
}

/* Separate, default-off playback timing probe. Only numerical timing/queue
 * data is emitted, not media buffers, guest UUIDs, or addresses. */
static bool startupDiagEnabled()
{
    uint32_t enabled = 0u;
    return PE_parse_boot_argn("elden-iris-startdiag", &enabled, sizeof(enabled)) && enabled != 0u;
}
#endif

static uint16_t rdBe16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static uint32_t rdBe32(const uint8_t *p)
{
    uint32_t v = 0;
    memcpy(&v, p, 4);
    return OSSwapBigToHostInt32(v);
}
static uint64_t rdBe64(const uint8_t *p)
{
    uint64_t v = 0;
    memcpy(&v, p, 8);
    return OSSwapBigToHostInt64(v);
}
static void wrBe32(uint8_t *p, uint32_t v)
{
    uint32_t be = OSSwapHostToBigInt32(v);
    memcpy(p, &be, 4);
}
static void wrBe64(uint8_t *p, uint64_t v)
{
    uint64_t be = OSSwapHostToBigInt64(v);
    memcpy(p, &be, 8);
}

static void formatFourCC(uint32_t be, char out[5])
{
    const uint8_t b[4] = {
        static_cast<uint8_t>((be >> 24) & 0xffu),
        static_cast<uint8_t>((be >> 16) & 0xffu),
        static_cast<uint8_t>((be >> 8) & 0xffu),
        static_cast<uint8_t>(be & 0xffu),
    };
    for (int i = 0; i < 4; ++i)
        out[i] = (b[i] >= 0x20u && b[i] <= 0x7eu) ? static_cast<char>(b[i]) : '.';
    out[4] = '\0';
}

static uint64_t alignUpPage(uint64_t v)
{
    const uint64_t ps = page_size ? static_cast<uint64_t>(page_size) : 0x4000ULL;
    if (v < kMinG2HBytes) v = kMinG2HBytes;
    if (v > kMaxG2HBytes) return 0;
    return (v + ps - 1ULL) & ~(ps - 1ULL);
}

/* Locate a sibling 'para' box after the 48-byte 'vtpv' header. */
static bool findPara(const uint8_t *msg, size_t msgLen, uint32_t wantKey,
                     const uint8_t **outPay, size_t *outLen, uint32_t *outType = nullptr)
{
    if (!msg || msgLen < 0x30u) return false;
    size_t off = 0x30u;
    while (off + 8u <= msgLen) {
        uint64_t bsz = rdBe32(msg + off);
        const uint32_t btype = rdBe32(msg + off + 4u);
        size_t hdrSz = 8u;
        if (bsz == 1u) {
            if (off + 16u > msgLen) break;
            bsz = rdBe64(msg + off + 8u);
            hdrSz = 16u;
        }
        if (bsz < hdrSz + 8u || bsz > msgLen - off) break;
        if (btype == kBoxPara) {
            const uint32_t pkey = rdBe32(msg + off + hdrSz);
            const uint32_t ptyp = rdBe32(msg + off + hdrSz + 4u);
            if (pkey == wantKey) {
                if (outPay) *outPay = msg + off + hdrSz + 8u;
                if (outLen) *outLen = (size_t)(bsz - hdrSz - 8u);
                if (outType) *outType = ptyp;
                return true;
            }
        }
        off += (size_t)bsz;
    }
    return false;
}

static bool getParaU32(const uint8_t *msg, size_t len, uint32_t key, uint32_t *out)
{
    const uint8_t *p = nullptr;
    size_t n = 0;
    if (!findPara(msg, len, key, &p, &n) || n < 4u) return false;
    *out = rdBe32(p);
    return true;
}

static bool getParaS32(const uint8_t *msg, size_t len, uint32_t key, int32_t *out)
{
    uint32_t u = 0;
    if (!getParaU32(msg, len, key, &u)) return false;
    *out = static_cast<int32_t>(u);
    return true;
}

static bool getParaS64(const uint8_t *msg, size_t len, uint32_t key, uint64_t *out)
{
    const uint8_t *p = nullptr;
    size_t n = 0;
    if (!findPara(msg, len, key, &p, &n) || n < 8u) return false;
    *out = rdBe64(p);
    return true;
}

static uint32_t rdLe32(const uint8_t *p)
{
    uint32_t v = 0;
    memcpy(&v, p, 4);
    return OSSwapLittleToHostInt32(v);
}

static uint64_t rdLe64(const uint8_t *p)
{
    uint64_t v = 0;
    memcpy(&v, p, 8);
    return OSSwapLittleToHostInt64(v);
}

static bool getParaWxh(const uint8_t *msg, size_t len, uint32_t key, uint32_t *outW, uint32_t *outH)
{
    const uint8_t *p = nullptr;
    size_t n = 0;
    uint32_t typ = 0u;
    if (!findPara(msg, len, key, &p, &n, &typ) || n < 8u || (typ != 0u && typ != kTypWxh)) return false;
    if (outW) *outW = rdBe32(p + 0u);
    if (outH) *outH = rdBe32(p + 4u);
    return true;
}

static bool vtpvDimsValid(uint32_t w, uint32_t h)
{
    return w >= 64u && h >= 64u && w <= 4096u && h <= 4096u &&
           static_cast<uint64_t>(w) * static_cast<uint64_t>(h) <= 4096ULL * 2304ULL;
}

static bool getParaCmTime(const uint8_t *msg, size_t len, uint32_t key, EldenIrisCmTime *out)
{
    const uint8_t *p = nullptr;
    size_t n = 0;
    uint32_t typ = 0u;
    if (!findPara(msg, len, key, &p, &n, &typ) || n < 24u || !out || (typ != 0u && typ != kTypTim)) return false;
    const uint32_t beFlags = rdBe32(p + 12u);
    const uint32_t leFlags = rdLe32(p + 12u);
    if ((beFlags & ~0x1fu) != 0u && leFlags != 0u && (leFlags & ~0x1fu) == 0u) {
        out->value     = static_cast<int64_t>(rdLe64(p + 0u));
        out->timescale = static_cast<int32_t>(rdLe32(p + 8u));
        out->flags     = leFlags;
        out->epoch     = static_cast<int64_t>(rdLe64(p + 16u));
    } else {
        out->value     = static_cast<int64_t>(rdBe64(p + 0u));
        out->timescale = static_cast<int32_t>(rdBe32(p + 8u));
        out->flags     = beFlags;
        out->epoch     = static_cast<int64_t>(rdBe64(p + 16u));
    }
    return true;
}

/* Pure-integer IEEE-754 float/double -> int64 conversion (zero FP/SIMD under -mgeneral-regs-only). */
static bool ieee754F32ToI64(uint32_t bits, int64_t *out)
{
    const bool neg = (bits >> 31) != 0u;
    const int exp = static_cast<int>((bits >> 23) & 0xffu) - 127;
    if (exp < 0) { *out = 0; return true; }
    if (exp > 62) return false;
    const uint64_t mant = (1ULL << 23) | (bits & 0x7fffffu);
    const uint64_t mag = (exp >= 23) ? (mant << (exp - 23)) : (mant >> (23 - exp));
    *out = neg ? static_cast<int64_t>(0ULL - mag) : static_cast<int64_t>(mag);
    return true;
}

static bool ieee754F64ToI64(uint64_t bits, int64_t *out)
{
    const bool neg = (bits >> 63) != 0u;
    const int exp = static_cast<int>((bits >> 52) & 0x7ffu) - 1023;
    if (exp < 0) { *out = 0; return true; }
    if (exp > 62) return false;
    const uint64_t mant = (1ULL << 52) | (bits & ((1ULL << 52) - 1ULL));
    const uint64_t mag = (exp >= 52) ? (mant << (exp - 52)) : (mant >> (52 - exp));
    *out = neg ? static_cast<int64_t>(0ULL - mag) : static_cast<int64_t>(mag);
    return true;
}

static bool parseDecI64(const char *s, size_t len, int64_t *out)
{
    size_t i = 0u;
    while (i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    bool neg = false;
    if (i < len && s[i] == '-') { neg = true; ++i; }
    else if (i < len && s[i] == '+') { ++i; }
    if (i >= len || s[i] < '0' || s[i] > '9') return false;
    uint64_t acc = 0u;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        if (acc <= (UINT64_MAX - 9u) / 10u)
            acc = acc * 10u + static_cast<uint64_t>(s[i] - '0');
        ++i;
    }
    *out = neg ? static_cast<int64_t>(0ULL - acc) : static_cast<int64_t>(acc);
    return true;
}

/* Lightweight bplist00 inspector (zero heap, zero __DATA, zero FP/SIMD). */
struct BplistView {
    const uint8_t *buf = nullptr;
    size_t len = 0u;
    uint8_t offSize = 0u;
    uint8_t refSize = 0u;
    uint64_t numObj = 0u;
    uint64_t topObj = 0u;
    uint64_t offTbl = 0u;

    bool init(const uint8_t *b, size_t l) {
        if (!b || l < 40u || memcmp(b, "bplist00", 8) != 0) return false;
        const uint8_t *tail = b + l - 32u;
        offSize = tail[6];
        refSize = tail[7];
        numObj = rdBe64(tail + 8u);
        topObj = rdBe64(tail + 16u);
        offTbl = rdBe64(tail + 24u);
        if (offSize == 0u || offSize > 8u || refSize == 0u || refSize > 8u) return false;
        if (numObj == 0u || topObj >= numObj || offTbl >= l - 32u) return false;
        if (numObj > (l - 32u - offTbl) / offSize) return false;
        buf = b;
        len = l;
        return true;
    }

    uint64_t readUIntBE(uint64_t pos, uint8_t width) const {
        uint64_t v = 0u;
        for (uint8_t i = 0u; i < width; ++i) v = (v << 8) | buf[pos + i];
        return v;
    }

    bool objOff(uint64_t idx, uint64_t *outOff) const {
        if (idx >= numObj) return false;
        const uint64_t off = readUIntBE(offTbl + idx * offSize, offSize);
        if (off >= offTbl) return false;
        *outOff = off;
        return true;
    }

    bool readCount(uint64_t pos, uint8_t marker, uint64_t *outCnt, uint64_t *outNext) const {
        uint64_t cnt = marker & 0x0fu;
        pos += 1u;
        if (cnt == 0x0fu) {
            if (pos >= offTbl) return false;
            const uint8_t lm = buf[pos++];
            if ((lm & 0xf0u) != 0x10u) return false;
            const uint32_t ib = 1u << (lm & 0x0fu);
            if (ib > 8u || pos + ib > offTbl) return false;
            cnt = readUIntBE(pos, static_cast<uint8_t>(ib));
            pos += ib;
        }
        *outCnt = cnt;
        *outNext = pos;
        return true;
    }

    bool getString(uint64_t idx, char *out, size_t cap) const {
        uint64_t off = 0u;
        if (!out || cap < 2u || !objOff(idx, &off)) return false;
        const uint8_t m = buf[off];
        const uint8_t kind = m & 0xf0u;
        if (kind != 0x50u && kind != 0x60u) return false;
        uint64_t cnt = 0u, pos = 0u;
        if (!readCount(off, m, &cnt, &pos)) return false;
        const uint32_t stride = (kind == 0x60u) ? 2u : 1u;
        if (cnt > (offTbl - pos) / stride) return false;
        size_t dst = 0u;
        for (uint64_t i = 0u; i < cnt && dst + 1u < cap; ++i)
            out[dst++] = static_cast<char>((stride == 2u) ? buf[pos + i * 2u + 1u] : buf[pos + i]);
        out[dst] = '\0';
        return dst > 0u;
    }

    bool getInt64(uint64_t idx, int64_t *out) const {
        uint64_t off = 0u;
        if (!out || !objOff(idx, &off)) return false;
        const uint8_t m = buf[off];
        if (m == 0x08u) { *out = 0; return true; }
        if (m == 0x09u) { *out = 1; return true; }
        if ((m & 0xf0u) == 0x10u) {
            const uint32_t nb = 1u << (m & 0x0fu);
            if (nb > 8u || off + 1u + nb > offTbl) return false;
            const uint64_t u = readUIntBE(off + 1u, static_cast<uint8_t>(nb));
            *out = static_cast<int64_t>(u);
            return true;
        }
        if (m == 0x22u && off + 5u <= offTbl)
            return ieee754F32ToI64(static_cast<uint32_t>(readUIntBE(off + 1u, 4u)), out);
        if (m == 0x23u && off + 9u <= offTbl)
            return ieee754F64ToI64(readUIntBE(off + 1u, 8u), out);
        return false;
    }

    bool getBool(uint64_t idx, bool *out) const {
        int64_t v = 0;
        if (!out || !getInt64(idx, &v)) return false;
        *out = (v != 0);
        return true;
    }

    bool getPairI64(uint64_t idx, int64_t *v0, int64_t *v1) const {
        uint64_t off = 0u;
        if (!objOff(idx, &off)) return false;
        const uint8_t m = buf[off];
        if ((m & 0xf0u) != 0xa0u) return false;
        uint64_t cnt = 0u, pos = 0u;
        if (!readCount(off, m, &cnt, &pos) || cnt < 2u) return false;
        if (cnt > (offTbl - pos) / refSize) return false;
        const uint64_t r0 = readUIntBE(pos, refSize);
        const uint64_t r1 = readUIntBE(pos + refSize, refSize);
        return getInt64(r0, v0) && getInt64(r1, v1);
    }
};

static bool extractPlistInt64(const uint8_t *buf, size_t len, int64_t *out)
{
    if (!buf || !len || !out) return false;
    BplistView bp;
    if (bp.init(buf, len))
        return bp.getInt64(bp.topObj, out);
    const char *s = reinterpret_cast<const char *>(buf);
    for (size_t i = 0u; i + 9u < len; ++i) {
        if (memcmp(s + i, "<integer>", 9) == 0)
            return parseDecI64(s + i + 9u, len - (i + 9u), out);
        if (i + 6u < len && memcmp(s + i, "<real>", 6) == 0)
            return parseDecI64(s + i + 6u, len - (i + 6u), out);
    }
    return false;
}

static bool extractPlistBool(const uint8_t *buf, size_t len, bool *out)
{
    if (!buf || !len || !out) return false;
    BplistView bp;
    if (bp.init(buf, len))
        return bp.getBool(bp.topObj, out);
    const char *s = reinterpret_cast<const char *>(buf);
    for (size_t i = 0u; i + 7u <= len; ++i) {
        if (memcmp(s + i, "<true/>", 7) == 0) { *out = true; return true; }
        if (i + 8u <= len && memcmp(s + i, "<false/>", 8) == 0) { *out = false; return true; }
    }
    int64_t iv = 0;
    if (extractPlistInt64(buf, len, &iv)) { *out = (iv != 0); return true; }
    return false;
}

static bool extractPlistPairI64(const uint8_t *buf, size_t len, int64_t *v0, int64_t *v1)
{
    if (!buf || !len || !v0 || !v1) return false;
    BplistView bp;
    if (bp.init(buf, len))
        return bp.getPairI64(bp.topObj, v0, v1);
    const char *s = reinterpret_cast<const char *>(buf);
    int found = 0;
    for (size_t i = 0u; i + 6u < len && found < 2; ++i) {
        int64_t v = 0;
        if (i + 9u < len && memcmp(s + i, "<integer>", 9) == 0 && parseDecI64(s + i + 9u, len - (i + 9u), &v)) {
            if (found == 0) *v0 = v; else *v1 = v;
            found++;
            i += 8u;
        } else if (memcmp(s + i, "<real>", 6) == 0 && parseDecI64(s + i + 6u, len - (i + 6u), &v)) {
            if (found == 0) *v0 = v; else *v1 = v;
            found++;
            i += 5u;
        }
    }
    return found == 2;
}

static bool extractPlistDictBool(const uint8_t *buf, size_t len, const char *wantKey, bool *out)
{
    if (!buf || !len || !wantKey || !out) return false;
    BplistView bp;
    if (bp.init(buf, len)) {
        uint64_t off = 0u;
        if (!bp.objOff(bp.topObj, &off)) return false;
        const uint8_t m = bp.buf[off];
        if ((m & 0xf0u) != 0xd0u) return false;
        uint64_t cnt = 0u, pos = 0u;
        if (!bp.readCount(off, m, &cnt, &pos)) return false;
        if (cnt > (bp.offTbl - pos) / (2u * bp.refSize)) return false;
        char kbuf[64];
        for (uint64_t i = 0u; i < cnt; ++i) {
            const uint64_t kref = bp.readUIntBE(pos + i * bp.refSize, bp.refSize);
            const uint64_t vref = bp.readUIntBE(pos + (cnt + i) * bp.refSize, bp.refSize);
            if (bp.getString(kref, kbuf, sizeof(kbuf)) && strcmp(kbuf, wantKey) == 0)
                return bp.getBool(vref, out);
        }
        return false;
    }
    const char *s = reinterpret_cast<const char *>(buf);
    const size_t klen = strlen(wantKey);
    for (size_t i = 0u; i + 11u + klen < len; ++i) {
        if (memcmp(s + i, "<key>", 5) == 0 &&
            memcmp(s + i + 5u, wantKey, klen) == 0 &&
            memcmp(s + i + 5u + klen, "</key>", 6) == 0) {
            return extractPlistBool(buf + i + 11u + klen, len - (i + 11u + klen), out);
        }
    }
    return false;
}

/* Minimal read-only bplist00 / XML CFString extractor for ',key' in 'dcop'/'dset'. */
static bool extractPlistString(const uint8_t *buf, size_t len, char *out, size_t outCap)
{
    if (!buf || !out || outCap < 2u) return false;
    out[0] = '\0';
    if (len >= 40u && memcmp(buf, "bplist00", 8) == 0) {
        const uint8_t *tail = buf + len - 32u;
        const uint8_t offSize = tail[6];
        const uint64_t numObj = rdBe64(tail + 8u);
        const uint64_t topObj = rdBe64(tail + 16u);
        const uint64_t offTbl = rdBe64(tail + 24u);
        if (offSize == 0u || offSize > 8u || topObj >= numObj || offTbl >= len - 32u)
            return false;
        const uint64_t idxOff = offTbl + topObj * offSize;
        if (idxOff + offSize > len - 32u) return false;
        uint64_t objOff = 0u;
        for (uint8_t i = 0; i < offSize; ++i)
            objOff = (objOff << 8) | buf[idxOff + i];
        if (objOff >= offTbl) return false;
        const uint8_t marker = buf[objOff];
        const uint8_t kind = marker & 0xf0u;
        if (kind != 0x50u && kind != 0x60u) return false;
        uint64_t cnt = marker & 0x0fu;
        uint64_t pos = objOff + 1u;
        if (cnt == 0x0fu) {
            if (pos >= offTbl) return false;
            const uint8_t lm = buf[pos++];
            if ((lm & 0xf0u) != 0x10u) return false;
            const uint32_t ib = 1u << (lm & 0x0fu);
            if (ib > 8u || pos + ib > offTbl) return false;
            cnt = 0u;
            for (uint32_t i = 0; i < ib; ++i) cnt = (cnt << 8) | buf[pos + i];
            pos += ib;
        }
        const uint32_t stride = (kind == 0x60u) ? 2u : 1u;
        if (cnt > (offTbl - pos) / stride) return false;
        size_t dst = 0u;
        for (uint64_t i = 0; i < cnt && dst + 1u < outCap; ++i) {
            uint8_t ch = (stride == 2u) ? buf[pos + i * 2u + 1u] : buf[pos + i];
            out[dst++] = (char)ch;
        }
        out[dst] = '\0';
        return dst > 0u;
    }
    /* Fallback: plain XML <string>...</string> */
    const char *s = reinterpret_cast<const char *>(buf);
    for (size_t i = 0; i + 8u < len; ++i) {
        if (memcmp(s + i, "<string>", 8) == 0) {
            size_t start = i + 8u;
            size_t dst = 0u;
            while (start < len && s[start] != '<' && dst + 1u < outCap)
                out[dst++] = s[start++];
            out[dst] = '\0';
            return dst > 0u;
        }
    }
    return false;
}

/* Parse big-endian QuickTime ImageDescription ('=fds') -> codec, dims, Annex-B extradata. */
static bool parseFormatDesc(const uint8_t *fds, size_t fdsLen,
                            uint32_t *outCodec, uint32_t *outW, uint32_t *outH,
                            uint8_t *outExtra, uint32_t extraCap,
                            uint32_t *outExtraLen, uint8_t *outNalSz)
{
    if (!fds || fdsLen < 0x56u) return false;
    const uint32_t codec = rdBe32(fds + 4u);
    const uint32_t w = rdBe16(fds + 0x20u);
    const uint32_t h = rdBe16(fds + 0x22u);
    if (outCodec) *outCodec = codec;
    if (outW) *outW = w;
    if (outH) *outH = h;
    if (outExtraLen) *outExtraLen = 0u;
    if (outNalSz) *outNalSz = 4u;

    size_t off = 0x56u;
    while (off + 8u <= fdsLen) {
        uint64_t asz = rdBe32(fds + off);
        const uint32_t atype = rdBe32(fds + off + 4u);
        size_t hdrSz = 8u;
        if (asz == 1u) {
            if (off + 16u > fdsLen) break;
            asz = rdBe64(fds + off + 8u);
            hdrSz = 16u;
        }
        if (asz < hdrSz || asz > fdsLen - off) break;
        const uint8_t *apay = fds + off + hdrSz;
        const uint32_t alen = (uint32_t)(asz - hdrSz);
        if (atype == 0x61766343u /* 'avcC' */ && outExtra && extraCap) {
            uint8_t nsz = 4u;
            uint32_t n = elden_iris_parse_avcc(apay, alen, outExtra, extraCap, &nsz);
            if (n > 0u) {
                if (outExtraLen) *outExtraLen = n;
                if (outNalSz) *outNalSz = nsz;
            }
        } else if (atype == 0x68766343u /* 'hvcC' */ && outExtra && extraCap) {
            uint8_t nsz = 4u;
            uint32_t n = elden_iris_parse_hvcc(apay, alen, outExtra, extraCap, &nsz);
            if (n > 0u) {
                if (outExtraLen) *outExtraLen = n;
                if (outNalSz) *outNalSz = nsz;
            }
        }
        off += (size_t)asz;
    }
    return true;
}

/* Extract raw compressed bitstream ('sdat') inside reassembled 'sbuf' atom tree. */
static bool extractSdatFromSbuf(const uint8_t *sbf, size_t sbfLen,
                                const uint8_t **outData, uint32_t *outLen)
{
    if (!sbf || sbfLen < 8u || !outData || !outLen) return false;
    *outData = nullptr;
    *outLen = 0u;

    size_t off = 0u;
    while (off + 8u <= sbfLen) {
        uint64_t asz = rdBe32(sbf + off);
        const uint32_t atype = rdBe32(sbf + off + 4u);
        size_t hdrSz = 8u;
        if (asz == 0u) {
            asz = sbfLen - off;
        } else if (asz == 1u) {
            if (off + 16u > sbfLen) break;
            asz = rdBe64(sbf + off + 8u);
            hdrSz = 16u;
        }
        if (asz < hdrSz || asz > sbfLen - off) break;
        if (atype == 0x73646174u /* direct 'sdat' */) {
            *outData = sbf + off + hdrSz;
            *outLen = (uint32_t)(asz - hdrSz);
            return true;
        }
        if (atype == 0x73627566u /* 'sbuf' */) {
            /* Walk children inside 'sbuf' */
            size_t cOff = off + hdrSz;
            const size_t cEnd = off + (size_t)asz;
            while (cOff + 8u <= cEnd) {
                uint64_t csz = rdBe32(sbf + cOff);
                const uint32_t ctype = rdBe32(sbf + cOff + 4u);
                size_t chdr = 8u;
                if (csz == 0u) {
                    csz = cEnd - cOff;
                } else if (csz == 1u) {
                    if (cOff + 16u > cEnd) break;
                    csz = rdBe64(sbf + cOff + 8u);
                    chdr = 16u;
                }
                if (csz < chdr || csz > cEnd - cOff) break;
                if (ctype == 0x73646174u /* 'sdat' */) {
                    *outData = sbf + cOff + chdr;
                    *outLen = (uint32_t)(csz - chdr);
                    return true;
                }
                cOff += (size_t)csz;
            }
        }
        off += (size_t)asz;
    }
    return false;
}

/* Helper to build a 'vtpv' message into a bounded buffer (<= 0x4000 bytes). */
struct VtpvWriter {
    uint8_t *buf;
    size_t cap;
    size_t pos;

    void begin(uint32_t msgType, uint32_t flags, const uint8_t uuid[16], uint64_t replyId) {
        pos = 0x30u;
        memset(buf, 0, 0x30u);
        wrBe32(buf + 0x00u, 0x30u);
        wrBe32(buf + 0x04u, kBoxVtpv);
        wrBe32(buf + 0x08u, msgType);
        wrBe32(buf + 0x0cu, flags);
        if (uuid) memcpy(buf + 0x10u, uuid, 16u);
        wrBe64(buf + 0x20u, replyId);
        wrBe64(buf + 0x28u, 0u);
    }

    bool addRaw(uint32_t key, uint32_t type, const void *pay, size_t payLen) {
        if (pos + 16u + payLen > cap) return false;
        wrBe32(buf + pos + 0u, (uint32_t)(16u + payLen));
        wrBe32(buf + pos + 4u, kBoxPara);
        wrBe32(buf + pos + 8u, key);
        wrBe32(buf + pos + 12u, type);
        if (payLen && pay) memcpy(buf + pos + 16u, pay, payLen);
        pos += 16u + payLen;
        return true;
    }

    bool addU32(uint32_t key, uint32_t v) {
        uint8_t b[4]; wrBe32(b, v);
        return addRaw(key, kTypU32, b, 4u);
    }
    bool addS32(uint32_t key, int32_t v) {
        uint8_t b[4]; wrBe32(b, static_cast<uint32_t>(v));
        return addRaw(key, kTypS32, b, 4u);
    }
    bool addS64(uint32_t key, uint64_t v) {
        uint8_t b[8]; wrBe64(b, v);
        return addRaw(key, kTypS64, b, 8u);
    }
    bool addUuid(uint32_t key, const uint8_t u[16]) {
        return addRaw(key, kTypUui, u, 16u);
    }
    bool addPls(uint32_t key, const char *xml) {
        return addRaw(key, kTypPls, xml, strlen(xml));
    }
};

/* Why a host-to-guest round-trip ('Dbuf'/'Demt') ended. Only kSyncReplied carries a guest ',err'; every
 * other outcome leaves the caller's err at its kVTVideoDecoderBadDataErr default, which is NOT a guest error. */
enum : uint32_t {
    kSyncReplied = 0u,
    kSyncClosing = 1u,   /* user client closing */
    kSyncAborted = 2u,   /* Iris dec_close abort_waits */
    kSyncNoSlot = 3u,    /* all kMaxPendingWaiters in use */
    kSyncTooLarge = 4u,
    kSyncEnqueue = 5u,   /* H2G queue full / gone */
    kSyncTimeout = 6u,   /* guest did not answer within 2 s */
};

/* One string + byte offsets: no pointer table (and no rebased __DATA) for the late-linked object. */
static const char *syncWhyName(uint32_t why)
{
    static const char kNames[] = "replied\0closing\0aborted\0noslot\0toolarge\0enqueue\0timeout\0?";
    static const uint8_t kOff[] = { 0u, 8u, 16u, 24u, 31u, 40u, 48u };
    return kNames + (why < sizeof(kOff) ? kOff[why] : 56u);
}

struct VtpvReplyWaiter {
    bool inUse = false;
    bool done = false;
    uint64_t replyId = 0u;
    int32_t err = 0;
    uint32_t surfId = 0u;
    uint8_t uuid[16] = {};
    volatile uint32_t ev = 0u;
};

} // namespace

class AppleVideoToolboxParavirtualizationUserClient;

namespace {

constexpr uint32_t kMaxSyncReplies = 8u;
constexpr uint32_t kMaxOutstanding = 32u;
constexpr uint32_t kAsyncInFlight  = 3u;

struct VtpvSyncReply {
    uint64_t frameId = 0u;
    uint64_t replyId = 0u;
    bool async = false;
};

struct VtpvOutFrame {
    uint64_t frameId = 0u;
    uint64_t atUs = 0u;
    bool sync = false;
};

struct VtpvSession {
    bool inUse = false;
    bool closing = false;
#if ELDEN_BUILD_MEDIA_DIAG
    bool coverDiag = false;
    bool startupDiag = false;
    uint32_t diagSid = 0u;
    uint32_t diagInputs = 0u;
    uint32_t diagDbufs = 0u;
#endif
    AppleVideoToolboxParavirtualizationUserClient *uc = nullptr;
    uint8_t guestUUID[16] = {};
    uint32_t codec = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    EldenIrisDecSession *iris = nullptr;
    /* Set by Iris dec_close (abort_waits): the worker's guest round-trips ('Dbuf'/'Demt') of this
     * session return at once instead of waiting out the 2 s deadline while the guest is itself
     * blocked in the close ('dinv'/'Dsta'). Cleared before the next elden_iris_dec_open. */
    volatile uint32_t irisAbort = 0u;
    uint8_t *fragBuf = nullptr;
    size_t fragLen = 0u;
    size_t fragCap = 0u;
    uint64_t fragFrameId = 0u;
    uint32_t fragDecodeFlags = 0u;
    uint64_t lastInputUs = 0u;
    uint64_t emittedCount = 0u;
    /* Stall diagnostics (bili Root-407): frames accepted by Iris, the last 'Demt' round-trip, how many
     * 'Demt' round-trips were slow (>= 250 ms) or unanswered, and whether this idle period was reported. */
    uint64_t submittedCount = 0u;
    uint64_t lastDemtRttUs = 0u;
    uint32_t demtSlowCount = 0u;
    bool idleLogged = false;
    VtpvSyncReply syncReplies[kMaxSyncReplies];
    uint32_t syncReplyCount = 0u;
    VtpvOutFrame outstanding[kMaxOutstanding];
    uint32_t outstandingCount = 0u;
};

constexpr uint32_t kEncPendingCap = 64u;
constexpr uint32_t kMaxEncDrainReplies = 4u;

struct VtpvEncPending {
    uint64_t frameId = 0u;
    EldenIrisCmTime pts = {};
    EldenIrisCmTime dur = {};
    bool hasRelUui = false;
    uint8_t relUui[16] = {};
    EldenIrisEncFrameIn fin = {}; /* fin.surface is +1 retained OSObject* until encoded/dropped */
};

struct VtpvEncSession {
    bool inUse = false;
    bool closing = false;
    bool started = false;
    bool sentFdsc = false;
#if ELDEN_BUILD_MEDIA_DIAG
    bool coverDiag = false;
#endif
    AppleVideoToolboxParavirtualizationUserClient *uc = nullptr;
    uint8_t guestUUID[16] = {};
    uint32_t codecFourcc = 0u;
    EldenIrisEncConfig cfg = {};
    EldenIrisEncSession *iris = nullptr;
    uint64_t encodedCount = 0u;
    uint32_t submittedCount = 0u;
    uint32_t errLogCount = 0u;
    uint8_t lastConfig[512] = {};
    uint32_t lastConfigLen = 0u;

    /* Per-session async encode worker queue (runs outside sel3's guest os_unfair_lock so 'Eemt'
     * G2H replies never deadlock with the guest sender thread). */
    VtpvEncPending *pending = nullptr;
    uint32_t pendHead = 0u;
    uint32_t pendTail = 0u;
    uint32_t pendCount = 0u;
    uint64_t drainReplyIds[kMaxEncDrainReplies] = {};
    uint32_t drainReplyCount = 0u;
    bool workerStarted = false;
    bool workerExited = true;
    volatile uint32_t encAbort = 0u;
    volatile uint32_t workerEv = 0u;
    volatile uint32_t exitEv = 0u;
    uint8_t *avccBuf = nullptr;
    uint32_t avccCap = 0u;
    uint8_t *sbufBuf = nullptr;
    uint32_t sbufCap = 0u;
};

static bool strContains(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) return false;
    const size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        if (strncmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

static int32_t applyEncPropParsed(VtpvEncSession *es, const char *key,
                                  bool hasInt, int64_t intVal,
                                  bool hasBool, bool boolVal,
                                  const char *strVal,
                                  bool hasPair, int64_t p0, int64_t p1,
                                  uint32_t *outDynParam, uint64_t *outDynVal)
{
    if (!es || !key || !key[0]) return kVTPropertyNotSupportedErr;
    if (outDynParam) *outDynParam = 0u;
    if (outDynVal) *outDynVal = 0u;

    if (strcmp(key, "AverageBitRate") == 0) {
        if (hasInt && intVal > 0) {
            es->cfg.bitrate = static_cast<uint32_t>(intVal);
            if (outDynParam) *outDynParam = ELDEN_IRIS_ENC_PARAM_BITRATE;
            if (outDynVal) *outDynVal = es->cfg.bitrate;
        }
        return 0;
    }
    if (strcmp(key, "ExpectedFrameRate") == 0) {
        if (hasInt && intVal > 0) {
            es->cfg.fpsNum = static_cast<uint32_t>(intVal);
            es->cfg.fpsDen = 1u;
            if (outDynParam) *outDynParam = ELDEN_IRIS_ENC_PARAM_FRAME_RATE_Q16;
            if (outDynVal) *outDynVal = elden_iris_enc_fps_q16(es->cfg.fpsNum, 1u);
        }
        return 0;
    }
    if (strcmp(key, "MaxKeyFrameInterval") == 0) {
        if (hasInt && intVal > 0) {
            es->cfg.gopFrames = static_cast<uint32_t>(intVal);
            if (outDynParam) *outDynParam = ELDEN_IRIS_ENC_PARAM_GOP_FRAMES;
            if (outDynVal) *outDynVal = es->cfg.gopFrames;
        }
        return 0;
    }
    if (strcmp(key, "MaxKeyFrameIntervalDuration") == 0) {
        if (hasInt && intVal > 0) {
            const uint32_t fps = es->cfg.fpsNum ? es->cfg.fpsNum : 30u;
            es->cfg.gopFrames = static_cast<uint32_t>(intVal) * fps;
            if (outDynParam) *outDynParam = ELDEN_IRIS_ENC_PARAM_GOP_FRAMES;
            if (outDynVal) *outDynVal = es->cfg.gopFrames;
        }
        return 0;
    }
    if (strcmp(key, "ConstantBitRate") == 0) {
        if (hasBool)
            es->cfg.rcMode = boolVal ? ELDEN_IRIS_ENC_RC_CBR_CFR : ELDEN_IRIS_ENC_RC_VBR_CFR;
        return 0;
    }
    if (strcmp(key, "RealTime") == 0) {
        if (hasBool) es->cfg.realTime = boolVal ? 1u : 0u;
        return 0;
    }
    if (strcmp(key, "AllowFrameReordering") == 0) {
        return 0; /* Low-latency 0-B-frame pipeline; accepted cleanly */
    }
    if (strcmp(key, "DataRateLimits") == 0) {
        if (hasPair && p0 > 0 && p1 > 0) {
            const uint64_t bps = (static_cast<uint64_t>(p0) * 8ULL) / static_cast<uint64_t>(p1);
            es->cfg.peakBitrate = static_cast<uint32_t>(bps > 220000000ULL ? 220000000ULL : bps);
            if (outDynParam) *outDynParam = ELDEN_IRIS_ENC_PARAM_PEAK_BITRATE;
            if (outDynVal) *outDynVal = es->cfg.peakBitrate;
        }
        return 0;
    }
    if (strcmp(key, "ProfileLevel") == 0) {
        if (strVal && strVal[0]) {
            if (es->cfg.codec == ELDEN_IRIS_ENC_CODEC_H264) {
                if (strContains(strVal, "ConstrainedBaseline")) es->cfg.profile = ELDEN_IRIS_ENC_H264_PROF_CONSTRAINED_BL;
                else if (strContains(strVal, "Baseline")) es->cfg.profile = ELDEN_IRIS_ENC_H264_PROF_BASELINE;
                else if (strContains(strVal, "ConstrainedHigh")) es->cfg.profile = ELDEN_IRIS_ENC_H264_PROF_CONSTRAINED_HI;
                else if (strContains(strVal, "Main")) es->cfg.profile = ELDEN_IRIS_ENC_H264_PROF_MAIN;
                else if (strContains(strVal, "High")) es->cfg.profile = ELDEN_IRIS_ENC_H264_PROF_HIGH;

                if (strContains(strVal, "3_0")) es->cfg.level = 8u;
                else if (strContains(strVal, "3_1")) es->cfg.level = 9u;
                else if (strContains(strVal, "3_2")) es->cfg.level = 10u;
                else if (strContains(strVal, "4_0")) es->cfg.level = 11u;
                else if (strContains(strVal, "4_1")) es->cfg.level = 12u;
                else if (strContains(strVal, "4_2")) es->cfg.level = 13u;
                else if (strContains(strVal, "5_0")) es->cfg.level = 14u;
                else if (strContains(strVal, "5_1")) es->cfg.level = 15u;
                else if (strContains(strVal, "5_2")) es->cfg.level = 16u;
                else es->cfg.level = 0u;
            } else {
                es->cfg.profile = ELDEN_IRIS_ENC_HEVC_PROF_MAIN;
                es->cfg.level = 0u;
            }
        }
        return 0;
    }
    if (strcmp(key, "ColorPrimaries") == 0) {
        if (strVal && strVal[0]) {
            if (strContains(strVal, "709")) es->cfg.colorPrimaries = 1u;
            else if (strContains(strVal, "2020")) es->cfg.colorPrimaries = 9u;
            else if (strContains(strVal, "P3")) es->cfg.colorPrimaries = 12u;
            else if (strContains(strVal, "SMPTE_C")) es->cfg.colorPrimaries = 6u;
        }
        return 0;
    }
    if (strcmp(key, "TransferFunction") == 0) {
        if (strVal && strVal[0]) {
            if (strContains(strVal, "709")) es->cfg.transferFn = 1u;
            else if (strContains(strVal, "sRGB")) es->cfg.transferFn = 13u;
            else if (strContains(strVal, "2020")) es->cfg.transferFn = 14u;
            else if (strContains(strVal, "240")) es->cfg.transferFn = 7u;
        }
        return 0;
    }
    if (strcmp(key, "YCbCrMatrix") == 0) {
        if (strVal && strVal[0]) {
            if (strContains(strVal, "709")) es->cfg.ycbcrMatrix = 1u;
            else if (strContains(strVal, "601")) es->cfg.ycbcrMatrix = 6u;
            else if (strContains(strVal, "2020")) es->cfg.ycbcrMatrix = 9u;
        }
        return 0;
    }
    /* Packed accepted hint keys (zero pointer array -> zero __DATA!). */
    static const char kHintKeys[] =
        "H264EntropyMode\0Quality\0Priority\0MaximizePowerEfficiency\0AllowOpenGOP\0"
        "BaseLayerFrameRate\0MultiPassStorage\0SourceFrameCount\0CleanAperture\0"
        "PixelAspectRatio\0FieldCount\0EnableHardwareAcceleratedVideoEncoder\0"
        "RequireHardwareAcceleratedVideoEncoder\0MoreFramesBeforeStart\0MoreFramesAfterEnd\0";
    for (const char *p = kHintKeys; *p; p += strlen(p) + 1u) {
        if (strcmp(key, p) == 0) return 0;
    }
    return kVTPropertyNotSupportedErr;
}

static int32_t applyEncPropPlist(VtpvEncSession *es, const char *key,
                                 const uint8_t *valBuf, size_t valLen,
                                 uint32_t *outDynParam, uint64_t *outDynVal)
{
    int64_t iv = 0, p0 = 0, p1 = 0;
    bool bv = false;
    char sv[96] = {};
    const bool hasInt  = valBuf && extractPlistInt64(valBuf, valLen, &iv);
    const bool hasBool = valBuf && extractPlistBool(valBuf, valLen, &bv);
    const bool hasPair = valBuf && extractPlistPairI64(valBuf, valLen, &p0, &p1);
    if (valBuf) (void)extractPlistString(valBuf, valLen, sv, sizeof(sv));
    return applyEncPropParsed(es, key, hasInt, iv, hasBool, bv, sv,
                              hasPair, p0, p1, outDynParam, outDynVal);
}

} // namespace

class AppleVideoToolboxParavirtualizationDriver : public IOService {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationDriver)

    IOLock *mRootLock = nullptr;
    OSObject *mSurfaceRoot = nullptr;
    volatile uint32_t mOpenCount = 0u;
    volatile uint32_t mSendCount = 0u;
    volatile uint32_t mUuidCount = 0u;

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;

    OSObject *getSurfaceRoot();
    uint32_t nextOpenCount() { return __atomic_fetch_add(&mOpenCount, 1u, __ATOMIC_RELAXED) + 1u; }
    uint32_t nextSendCount() { return __atomic_fetch_add(&mSendCount, 1u, __ATOMIC_RELAXED) + 1u; }
    uint32_t nextUuidCount() { return __atomic_fetch_add(&mUuidCount, 1u, __ATOMIC_RELAXED) + 1u; }
};

class AppleVideoToolboxParavirtualizationUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationUserClient)

    AppleVideoToolboxParavirtualizationDriver *mOwner = nullptr;
    task_t mTask = TASK_NULL;
    IOLock *mLock = nullptr;
    IOLock *mWaitLock = nullptr;
    IOLock *mSessLock = nullptr;
    IOBufferMemoryDescriptor *mG2HBuf = nullptr;
    IOMemoryMap *mG2HMap = nullptr;
    uint64_t mG2HSize = 0;
    IOSharedDataQueue *mH2GQueue = nullptr;
    IOMemoryDescriptor *mH2GDesc = nullptr;
    IOMemoryMap *mH2GMap = nullptr;
    mach_port_t mNotifPort = MACH_PORT_NULL;
    char mProcName[24] = {};
    volatile uint32_t mClosing = 0u;
    volatile uint64_t mNextReplyId = 0x1000ULL;
    uint32_t mEstaFailCount = 0u;

    VtpvReplyWaiter mWaiters[kMaxPendingWaiters];
    VtpvSession mSessions[kMaxSessionsPerClient];
    VtpvEncSession *mEncSessions = nullptr;

    void releaseResourcesLocked();
    void teardownAllSessions();
    bool enqueueH2G(const void *data, uint32_t len);
    bool sendH2GSync(uint32_t msgType, const uint8_t uuid[16],
                     const uint8_t *paraBuf, size_t paraLen,
                     int32_t *outErr, uint8_t outUuid[16], uint32_t *outSurfId,
                     const VtpvSession *abortSess = nullptr,
                     uint64_t *outRttUs = nullptr, uint32_t *outWhy = nullptr);
    bool sendH2GEemt(const uint8_t guestUUID[16], uint64_t frameId,
                     int32_t err, uint32_t encodeInfoFlags,
                     const uint8_t *releaseUuid,
                     const uint8_t *sbuf, uint32_t sbufLen,
#if ELDEN_BUILD_MEDIA_DIAG
                     const VtpvEncSession *abortEs = nullptr,
                     int32_t *outGuestErr = nullptr);
#else
                     const VtpvEncSession *abortEs = nullptr);
#endif
    void abortSessionWaits(VtpvSession *sess);
    void abortEncSessionWaits(VtpvEncSession *es);
    void completeWaiter(uint64_t replyId, int32_t err, const uint8_t *uui, uint32_t surfId);

    VtpvSession *findSessionLocked(const uint8_t uuid[16]);
    VtpvEncSession *findEncSessionLocked(const uint8_t uuid[16]);
    VtpvEncSession *allocEncSessionLocked(const uint8_t uuid[16]);
    void closeAndFreeSession(VtpvSession *sess);
    void closeAndFreeEncSession(VtpvEncSession *es);
    bool ensureEncIrisOpen(VtpvEncSession *es);
    void encWorkerLoop(VtpvEncSession *es);
    static void encWorkerEntry(void *arg, wait_result_t);
    void answerDfrm(VtpvSession *sess, uint64_t replyId, int32_t err, bool async);
    void answerSyncFrame(VtpvSession *sess, uint64_t frameId, int32_t err);
    void releaseAsyncReplies(VtpvSession *sess, int32_t err, bool all);
    void handOverDropped(VtpvSession *sess, uint64_t frameId, bool sync, bool wait);
    void dropAllOutstanding(VtpvSession *sess, bool wait);
    void evictIdleSessions(VtpvSession *keep);

    IOReturn handleUpdateBuffers(IOExternalMethodArguments *args);
    IOReturn handleUuid(uint32_t selector, IOExternalMethodArguments *args);
    IOReturn handleSendRaw(IOExternalMethodArguments *args);

    void dispatchPhase2(const uint8_t *msg, size_t msgLen, uint32_t msgType,
                        uint32_t flags, const uint8_t guestUUID[16],
                        uint64_t replyId, uint32_t surf0);

public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

    /* Callbacks invoked by EldenIris24B156 session worker */
    int cbAllocOutput(VtpvSession *sess, uint64_t hintFrameId, EldenIrisOutputSurface *out);
    void cbEmitFrame(VtpvSession *sess, uint64_t frameId, const uint8_t uuid[16],
                     int32_t err, uint32_t infoFlags, void *surface);
    void cbDiscardOutputs(VtpvSession *sess, const uint8_t *uuids, uint32_t count, void **surfaces);
    void cbDrainDone(VtpvSession *sess, uint64_t replyId, int32_t err);
    void cbDropFrame(VtpvSession *sess, uint64_t frameId);
    void cbTickTimeouts(VtpvSession *sess);
    void cbAbortWaits(VtpvSession *sess) { abortSessionWaits(sess); }
};

namespace {
static int vtpvCbAllocOutput(void *cbCtx, uint64_t hintFrameId, EldenIrisOutputSurface *out)
{
    auto *sess = static_cast<VtpvSession *>(cbCtx);
    return (sess && sess->uc) ? sess->uc->cbAllocOutput(sess, hintFrameId, out) : -22;
}
static void vtpvCbEmitFrame(void *cbCtx, uint64_t frameId, const uint8_t uuid[16],
                            int32_t err, uint32_t infoFlags, void *surface)
{
    auto *sess = static_cast<VtpvSession *>(cbCtx);
    if (sess && sess->uc)
        sess->uc->cbEmitFrame(sess, frameId, uuid, err, infoFlags, surface);
    else if (surface)
        static_cast<OSObject *>(surface)->release();
}
static void vtpvCbDiscardOutputs(void *cbCtx, const uint8_t *uuids, uint32_t count, void **surfaces)
{
    auto *sess = static_cast<VtpvSession *>(cbCtx);
    if (sess && sess->uc)
        sess->uc->cbDiscardOutputs(sess, uuids, count, surfaces);
    else if (surfaces) {
        for (uint32_t i = 0; i < count; ++i)
            if (surfaces[i]) static_cast<OSObject *>(surfaces[i])->release();
    }
}
static void vtpvCbDrainDone(void *cbCtx, uint64_t replyId, int32_t err)
{
    auto *sess = static_cast<VtpvSession *>(cbCtx);
    if (sess && sess->uc)
        sess->uc->cbDrainDone(sess, replyId, err);
}
static void vtpvCbDropFrame(void *cbCtx, uint64_t frameId)
{
    auto *sess = static_cast<VtpvSession *>(cbCtx);
    if (sess && sess->uc)
        sess->uc->cbDropFrame(sess, frameId);
}
static void vtpvCbTickTimeouts(void *cbCtx)
{
    auto *sess = static_cast<VtpvSession *>(cbCtx);
    if (sess && sess->uc)
        sess->uc->cbTickTimeouts(sess);
}
static void vtpvCbAbortWaits(void *cbCtx)
{
    auto *sess = static_cast<VtpvSession *>(cbCtx);
    if (sess && sess->uc)
        sess->uc->cbAbortWaits(sess);
}
} // namespace

OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationDriver, IOService)
OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationUserClient, IOUserClient)

bool AppleVideoToolboxParavirtualizationDriver::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    mRootLock = IOLockAlloc();
    setName("AppleVideoToolboxParavirtualizationDriver");
    setProperty("IOUserClientClass", "AppleVideoToolboxParavirtualizationUserClient");
    setProperty("NativeSandboxGrantAll", kOSBooleanTrue);
    registerService();
    IOLog("ELDEN-VTPV: published AppleVideoToolboxParavirtualizationDriver (phase2+grant)\n");
    return true;
}

void AppleVideoToolboxParavirtualizationDriver::stop(IOService *provider)
{
    if (mRootLock) {
        IOLockLock(mRootLock);
        OSSafeReleaseNULL(mSurfaceRoot);
        IOLockUnlock(mRootLock);
    }
    IOService::stop(provider);
}

void AppleVideoToolboxParavirtualizationDriver::free()
{
    OSSafeReleaseNULL(mSurfaceRoot);
    if (mRootLock) {
        IOLockFree(mRootLock);
        mRootLock = nullptr;
    }
    IOService::free();
}

OSObject *AppleVideoToolboxParavirtualizationDriver::getSurfaceRoot()
{
    if (!mRootLock) return nullptr;
    IOLockLock(mRootLock);
    if (!mSurfaceRoot) {
        OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot");
        if (match) {
            IOService *root = IOService::copyMatchingService(match);
            match->release();
            mSurfaceRoot = root; /* +1 retained */
        }
    }
    OSObject *ret = mSurfaceRoot;
    IOLockUnlock(mRootLock);
    return ret;
}

IOReturn AppleVideoToolboxParavirtualizationDriver::newUserClient(
    task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
    if (!handler || type != 0)
        return kIOReturnBadArgument;
    AppleVideoToolboxParavirtualizationUserClient *uc =
        OSTypeAlloc(AppleVideoToolboxParavirtualizationUserClient);
    if (!uc)
        return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, nullptr) ||
        !uc->attach(this) ||
        !uc->start(this)) {
        uc->detach(this);
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

bool AppleVideoToolboxParavirtualizationUserClient::initWithTask(
    task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties))
        return false;
    mTask = owningTask;
    memset(mProcName, 0, sizeof(mProcName));
    proc_selfname(mProcName, sizeof(mProcName));
    if (!mProcName[0]) strlcpy(mProcName, "?", sizeof(mProcName));
    return true;
}

bool AppleVideoToolboxParavirtualizationUserClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider))
        return false;
    mOwner = OSDynamicCast(AppleVideoToolboxParavirtualizationDriver, provider);
    if (!mOwner)
        return false;
    mLock = IOLockAlloc();
    mWaitLock = IOLockAlloc();
    mSessLock = IOLockAlloc();
    if (!mLock || !mWaitLock || !mSessLock)
        return false;
    const uint32_t n = mOwner->nextOpenCount();
    if (n <= 16u || (n % 32u) == 0u)
        IOLog("ELDEN-VTPV: open #%u proc=%s hw=%u\n", n, mProcName, elden_iris_decode_ready() ? 1u : 0u);
    return true;
}

void AppleVideoToolboxParavirtualizationUserClient::releaseResourcesLocked()
{
    if (mH2GQueue) mH2GQueue->setNotificationPort(MACH_PORT_NULL);
    if (mNotifPort != MACH_PORT_NULL) {
        IOUserClient::releaseNotificationPort(mNotifPort);
        mNotifPort = MACH_PORT_NULL;
    }
    OSSafeReleaseNULL(mG2HMap);
    OSSafeReleaseNULL(mG2HBuf);
    mG2HSize = 0;
    OSSafeReleaseNULL(mH2GMap);
    OSSafeReleaseNULL(mH2GDesc);
    OSSafeReleaseNULL(mH2GQueue);
}

void AppleVideoToolboxParavirtualizationUserClient::teardownAllSessions()
{
    __atomic_store_n(&mClosing, 1u, __ATOMIC_RELEASE);
    /* Wake all pending H2G sync waiters so Iris session workers unblock immediately. */
    if (mWaitLock) {
        IOLockLock(mWaitLock);
        for (uint32_t i = 0; i < kMaxPendingWaiters; ++i) {
            if (mWaiters[i].inUse) {
                mWaiters[i].err = -12909;
                mWaiters[i].done = true;
                thread_wakeup((event_t)&mWaiters[i].ev);
            }
        }
        IOLockUnlock(mWaitLock);
    }
    if (mSessLock) {
        for (uint32_t i = 0; i < kMaxSessionsPerClient; ++i) {
            IOLockLock(mSessLock);
            bool active = mSessions[i].inUse;
            IOLockUnlock(mSessLock);
            if (active) closeAndFreeSession(&mSessions[i]);
        }
        for (uint32_t i = 0; i < kMaxEncSessionsPerClient; ++i) {
            IOLockLock(mSessLock);
            VtpvEncSession *es = (mEncSessions && mEncSessions[i].inUse) ? &mEncSessions[i] : nullptr;
            IOLockUnlock(mSessLock);
            if (es) closeAndFreeEncSession(es);
        }
    }
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::clientClose()
{
    teardownAllSessions();
    if (mLock) {
        IOLockLock(mLock);
        releaseResourcesLocked();
        IOLockUnlock(mLock);
    }
    terminate();
    return kIOReturnSuccess;
}

void AppleVideoToolboxParavirtualizationUserClient::stop(IOService *provider)
{
    teardownAllSessions();
    if (mLock) {
        IOLockLock(mLock);
        releaseResourcesLocked();
        IOLockUnlock(mLock);
    }
    mOwner = nullptr;
    IOUserClient::stop(provider);
}

void AppleVideoToolboxParavirtualizationUserClient::free()
{
    teardownAllSessions();
    releaseResourcesLocked();
    if (mEncSessions) {
        IOFreeData(mEncSessions, sizeof(VtpvEncSession) * kMaxEncSessionsPerClient);
        mEncSessions = nullptr;
    }
    if (mSessLock) { IOLockFree(mSessLock); mSessLock = nullptr; }
    if (mWaitLock) { IOLockFree(mWaitLock); mWaitLock = nullptr; }
    if (mLock) { IOLockFree(mLock); mLock = nullptr; }
    IOUserClient::free();
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::registerNotificationPort(
    mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
    (void)refCon;
    if (type != 0 || !mLock) return kIOReturnBadArgument;
    IOLockLock(mLock);
    if (mH2GQueue) mH2GQueue->setNotificationPort(MACH_PORT_NULL);
    if (mNotifPort != MACH_PORT_NULL) {
        IOUserClient::releaseNotificationPort(mNotifPort);
        mNotifPort = MACH_PORT_NULL;
    }
    mNotifPort = port;
    if (mH2GQueue && mNotifPort != MACH_PORT_NULL)
        mH2GQueue->setNotificationPort(mNotifPort);
    IOLockUnlock(mLock);
    return kIOReturnSuccess;
}

bool AppleVideoToolboxParavirtualizationUserClient::enqueueH2G(const void *data, uint32_t len)
{
    if (!data || len < 0x30u || len > kH2GMaxEntryBytes || !mLock) return false;
    for (unsigned attempt = 0; attempt < 50u; ++attempt) {
        if (__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE)) return false;
        IOLockLock(mLock);
        bool ok = (mH2GQueue != nullptr) && mH2GQueue->enqueue(const_cast<void *>(data), len);
        IOLockUnlock(mLock);
        if (ok) return true;
        IOSleep(1);
    }
    IOLog("ELDEN-VTPV: H2G enqueue timeout proc=%s len=%u\n", mProcName, len);
    return false;
}

bool AppleVideoToolboxParavirtualizationUserClient::sendH2GSync(
    uint32_t msgType, const uint8_t uuid[16],
    const uint8_t *paraBuf, size_t paraLen,
    int32_t *outErr, uint8_t outUuid[16], uint32_t *outSurfId, const VtpvSession *abortSess,
    uint64_t *outRttUs, uint32_t *outWhy)
{
    const uint64_t startUs = nowUs();
    if (outErr) *outErr = kVTVideoDecoderBadDataErr;
    if (outSurfId) *outSurfId = 0u;
    if (outRttUs) *outRttUs = 0u;
    if (outWhy) *outWhy = kSyncClosing;
    if (__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE) || !mWaitLock) return false;
    if (abortSess && __atomic_load_n(&abortSess->irisAbort, __ATOMIC_ACQUIRE)) {
        if (outWhy) *outWhy = kSyncAborted;
        return false;
    }
    if (0x30u + paraLen > kH2GMaxEntryBytes) {
        if (outWhy) *outWhy = kSyncTooLarge;
        return false;
    }

    /* Allocate waiter slot */
    IOLockLock(mWaitLock);
    int wIdx = -1;
    for (uint32_t i = 0; i < kMaxPendingWaiters; ++i) {
        if (!mWaiters[i].inUse) { wIdx = (int)i; break; }
    }
    if (wIdx < 0) {
        IOLockUnlock(mWaitLock);
        if (outWhy) *outWhy = kSyncNoSlot;
        return false;
    }
    const uint64_t rid = __atomic_fetch_add(&mNextReplyId, 1ULL, __ATOMIC_RELAXED);
    VtpvReplyWaiter &w = mWaiters[wIdx];
    w.inUse = true;
    w.done = false;
    w.replyId = rid;
    w.err = kVTVideoDecoderBadDataErr;
    w.surfId = 0u;
    memset(w.uuid, 0, sizeof(w.uuid));
    IOLockUnlock(mWaitLock);

    uint8_t stackPkt[512];
    uint8_t *heapPkt = nullptr;
    const size_t totalLen = 0x30u + paraLen;
    uint8_t *pkt = stackPkt;
    size_t pktCap = sizeof(stackPkt);
    if (totalLen > sizeof(stackPkt)) {
        heapPkt = static_cast<uint8_t *>(IOMallocData(totalLen));
        if (!heapPkt) {
            IOLockLock(mWaitLock); w.inUse = false; IOLockUnlock(mWaitLock);
            if (outWhy) *outWhy = kSyncTooLarge;
            return false;
        }
        pkt = heapPkt;
        pktCap = totalLen;
    }
    VtpvWriter wr = { pkt, pktCap, 0u };
    wr.begin(msgType, kFlagH2GExpectsReply, uuid, rid);
    if (paraLen && paraBuf) {
        memcpy(pkt + 0x30u, paraBuf, paraLen);
        wr.pos += paraLen;
    }

    const bool enqOk = enqueueH2G(pkt, (uint32_t)wr.pos);
    if (heapPkt) IOFreeData(heapPkt, totalLen);
    if (!enqOk) {
        IOLockLock(mWaitLock); w.inUse = false; IOLockUnlock(mWaitLock);
        if (outWhy) *outWhy = __atomic_load_n(&mClosing, __ATOMIC_ACQUIRE) ? kSyncClosing : kSyncEnqueue;
        return false;
    }

    const uint64_t deadline = nowUs() + 2000000ULL;
    IOLockLock(mWaitLock);
    while (!w.done && !__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE) && nowUs() < deadline &&
           !(abortSess && __atomic_load_n(&abortSess->irisAbort, __ATOMIC_ACQUIRE))) {
        assert_wait_timeout((event_t)&w.ev, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
        IOLockUnlock(mWaitLock);
        thread_block(THREAD_CONTINUE_NULL);
        IOLockLock(mWaitLock);
    }
    const bool got = w.done;
    if (got) {
        if (outErr) *outErr = w.err;
        if (outUuid) memcpy(outUuid, w.uuid, 16u);
        if (outSurfId) *outSurfId = w.surfId;
    }
    w.inUse = false;
    IOLockUnlock(mWaitLock);
    if (outRttUs) *outRttUs = nowUs() - startUs;
    if (outWhy) {
        /* teardownAllSessions completes waiters itself (done, err -12909): report that as closing. */
        if (__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE)) *outWhy = kSyncClosing;
        else if (got) *outWhy = kSyncReplied;
        else if (abortSess && __atomic_load_n(&abortSess->irisAbort, __ATOMIC_ACQUIRE)) *outWhy = kSyncAborted;
        else *outWhy = kSyncTimeout;
    }
    return got;
}

void AppleVideoToolboxParavirtualizationUserClient::abortSessionWaits(VtpvSession *sess)
{
    if (!sess || !mWaitLock) return;
    __atomic_store_n(&sess->irisAbort, 1u, __ATOMIC_RELEASE);
    /* Waiters are not tagged by session: wake them all; the others re-check and sleep again. */
    IOLockLock(mWaitLock);
    for (uint32_t i = 0; i < kMaxPendingWaiters; ++i)
        if (mWaiters[i].inUse && !mWaiters[i].done) thread_wakeup((event_t)&mWaiters[i].ev);
    IOLockUnlock(mWaitLock);
}

void AppleVideoToolboxParavirtualizationUserClient::completeWaiter(
    uint64_t replyId, int32_t err, const uint8_t *uui, uint32_t surfId)
{
    if (!mWaitLock) return;
    IOLockLock(mWaitLock);
    for (uint32_t i = 0; i < kMaxPendingWaiters; ++i) {
        if (mWaiters[i].inUse && !mWaiters[i].done && mWaiters[i].replyId == replyId) {
            mWaiters[i].err = err;
            mWaiters[i].surfId = surfId;
            if (uui) memcpy(mWaiters[i].uuid, uui, 16u);
            mWaiters[i].done = true;
            thread_wakeup((event_t)&mWaiters[i].ev);
            break;
        }
    }
    IOLockUnlock(mWaitLock);
}

VtpvSession *AppleVideoToolboxParavirtualizationUserClient::findSessionLocked(const uint8_t uuid[16])
{
    for (uint32_t i = 0; i < kMaxSessionsPerClient; ++i) {
        if (mSessions[i].inUse && !mSessions[i].closing &&
            memcmp(mSessions[i].guestUUID, uuid, 16u) == 0)
            return &mSessions[i];
    }
    return nullptr;
}

VtpvEncSession *AppleVideoToolboxParavirtualizationUserClient::findEncSessionLocked(const uint8_t uuid[16])
{
    if (!mEncSessions) return nullptr;
    for (uint32_t i = 0u; i < kMaxEncSessionsPerClient; ++i) {
        if (mEncSessions[i].inUse && !mEncSessions[i].closing &&
            memcmp(mEncSessions[i].guestUUID, uuid, 16u) == 0)
            return &mEncSessions[i];
    }
    return nullptr;
}

VtpvEncSession *AppleVideoToolboxParavirtualizationUserClient::allocEncSessionLocked(const uint8_t uuid[16])
{
    if (!mEncSessions) {
        mEncSessions = static_cast<VtpvEncSession *>(
            IOMallocData(sizeof(VtpvEncSession) * kMaxEncSessionsPerClient));
        if (!mEncSessions) return nullptr;
        memset(mEncSessions, 0, sizeof(VtpvEncSession) * kMaxEncSessionsPerClient);
    }
    if (VtpvEncSession *ex = findEncSessionLocked(uuid))
        return ex;
    for (uint32_t i = 0u; i < kMaxEncSessionsPerClient; ++i) {
        if (!mEncSessions[i].inUse) return &mEncSessions[i];
    }
    return nullptr;
}

void AppleVideoToolboxParavirtualizationUserClient::abortEncSessionWaits(VtpvEncSession *es)
{
    if (!es || !mWaitLock) return;
    __atomic_store_n(&es->encAbort, 1u, __ATOMIC_RELEASE);
    IOLockLock(mWaitLock);
    for (uint32_t i = 0u; i < kMaxPendingWaiters; ++i)
        if (mWaiters[i].inUse && !mWaiters[i].done) thread_wakeup((event_t)&mWaiters[i].ev);
    IOLockUnlock(mWaitLock);
}

void AppleVideoToolboxParavirtualizationUserClient::encWorkerEntry(void *arg, wait_result_t)
{
    auto *es = static_cast<VtpvEncSession *>(arg);
    if (es && es->uc)
        es->uc->encWorkerLoop(es);
    thread_terminate(current_thread());
}

void AppleVideoToolboxParavirtualizationUserClient::encWorkerLoop(VtpvEncSession *es)
{
    uint8_t cfgBox[512];
    for (;;) {
        VtpvEncPending item = {};
        bool haveItem = false;
        uint64_t drainRid = 0u;
        bool haveDrain = false;
        EldenIrisEncSession *iris = nullptr;
        EldenIrisEncConfig cfgSnap = {};
        uint8_t uuidSnap[16] = {};
        uint8_t *avccBuf = nullptr;
        uint32_t avccCap = 0u;
        uint8_t *sbufBuf = nullptr;
        uint32_t sbufCap = 0u;

        IOLockLock(mSessLock);
        for (;;) {
            if (es->closing || __atomic_load_n(&mClosing, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&es->encAbort, __ATOMIC_ACQUIRE)) {
                es->workerExited = true;
                thread_wakeup((event_t)&es->exitEv);
                IOLockUnlock(mSessLock);
                return;
            }
            if (es->pendCount > 0u && es->pending) {
                item = es->pending[es->pendHead];
                memset(&es->pending[es->pendHead], 0, sizeof(VtpvEncPending));
                es->pendHead = (es->pendHead + 1u) % kEncPendingCap;
                es->pendCount--;
                haveItem = true;
                iris = es->iris;
                cfgSnap = es->cfg;
                memcpy(uuidSnap, es->guestUUID, 16u);
                avccBuf = es->avccBuf;
                avccCap = es->avccCap;
                sbufBuf = es->sbufBuf;
                sbufCap = es->sbufCap;
                break;
            }
            if (es->drainReplyCount > 0u) {
                drainRid = es->drainReplyIds[0];
                for (uint32_t k = 1u; k < es->drainReplyCount; ++k)
                    es->drainReplyIds[k - 1u] = es->drainReplyIds[k];
                es->drainReplyCount--;
                haveDrain = true;
                iris = es->iris;
                memcpy(uuidSnap, es->guestUUID, 16u);
                break;
            }
            assert_wait_timeout((event_t)&es->workerEv, THREAD_UNINT, 50u, 1000u * NSEC_PER_USEC);
            IOLockUnlock(mSessLock);
            thread_block(THREAD_CONTINUE_NULL);
            IOLockLock(mSessLock);
        }
        IOLockUnlock(mSessLock);

        if (haveItem) {
            const uint8_t *relUui = item.hasRelUui ? item.relUui : nullptr;
            int erc = -19;
            EldenIrisEncFrameOut fout = {};
            if (iris && avccBuf && sbufBuf) {
                fout.outBuf = avccBuf;
                fout.outCap = avccCap;
                fout.configBuf = cfgBox;
                fout.configCap = sizeof(cfgBox);
                erc = elden_iris_encode_frame(iris, &item.fin, &fout);
            }
            if (item.fin.surface) {
                static_cast<OSObject *>(item.fin.surface)->release();
                item.fin.surface = nullptr;
            }
            if (erc == 0 && fout.outLen > 0u) {
                bool includeFdsc = false;
#if ELDEN_BUILD_MEDIA_DIAG
                bool firstCoverDiag = false;
#endif
                const uint8_t *useCfg = nullptr;
                uint32_t useCfgLen = 0u;

                IOLockLock(mSessLock);
#if ELDEN_BUILD_MEDIA_DIAG
                firstCoverDiag = es->coverDiag && es->encodedCount == 0u;
#endif
                if (fout.configLen > 0u && fout.configLen <= sizeof(es->lastConfig)) {
                    const bool changed = (fout.configLen != es->lastConfigLen) ||
                                         (memcmp(es->lastConfig, cfgBox, fout.configLen) != 0);
                    if (changed) {
                        memcpy(es->lastConfig, cfgBox, fout.configLen);
                        es->lastConfigLen = fout.configLen;
                        includeFdsc = true;
                    }
                }
                if (!es->sentFdsc && es->lastConfigLen > 0u)
                    includeFdsc = true;
                if (includeFdsc && es->lastConfigLen > 0u) {
                    memcpy(cfgBox, es->lastConfig, es->lastConfigLen);
                    useCfg = cfgBox;
                    useCfgLen = es->lastConfigLen;
                    es->sentFdsc = true;
                }
                es->encodedCount++;
                IOLockUnlock(mSessLock);

                EldenIrisSbufParams sp = {};
                sp.codec = cfgSnap.codec;
                sp.width = cfgSnap.width;
                sp.height = cfgSnap.height;
                sp.include_fdsc = includeFdsc ? 1u : 0u;
                sp.is_keyframe = fout.isKeyframe;
                sp.config_box = useCfg;
                sp.config_len = useCfgLen;
                sp.sdat = avccBuf;
                sp.sdat_len = fout.outLen;
                sp.timing.duration = item.dur;
                sp.timing.pts = item.pts;
                sp.timing.dts = item.pts; /* 0 B-frames -> DTS == PTS */

                const uint32_t sbufLen = elden_iris_enc_build_sbuf(&sp, sbufBuf, sbufCap);
                if (sbufLen > 0u) {
#if ELDEN_BUILD_MEDIA_DIAG
                    int32_t guestErr = kVTVideoEncoderMalfunctionErr;
                    const bool replied = sendH2GEemt(uuidSnap, item.frameId, 0, 1u /* kVTEncodeInfo_Asynchronous */,
                                      relUui, sbufBuf, sbufLen, es, firstCoverDiag ? &guestErr : nullptr);
                    if (firstCoverDiag)
                        IOLog("ELDEN-COVER: enc first proc=%s frame=%llu sync=%u fdsc=%u cfg=%u bytes=%u "
                              "pts=%lld/%d flags=%#x duration=%lld/%d flags=%#x reply=%u guestErr=%d\n",
                              mProcName, (unsigned long long)item.frameId, fout.isKeyframe, includeFdsc ? 1u : 0u,
                              useCfgLen, fout.outLen, (long long)item.pts.value, item.pts.timescale, item.pts.flags,
                              (long long)item.dur.value, item.dur.timescale, item.dur.flags, replied ? 1u : 0u, guestErr);
#else
                    (void)sendH2GEemt(uuidSnap, item.frameId, 0, 1u /* kVTEncodeInfo_Asynchronous */,
                                      relUui, sbufBuf, sbufLen, es);
#endif
                } else {
                    if (es->errLogCount < 8u) {
                        es->errLogCount++;
                        IOLog("ELDEN-VTPV: 'Eemt' sbuf fail proc=%s out=%u cfg=%u\n",
                              mProcName, fout.outLen, useCfgLen);
                    }
                    (void)sendH2GEemt(uuidSnap, item.frameId, kVTVideoEncoderMalfunctionErr,
                                      3u /* async|dropped */, relUui, nullptr, 0u, es);
                }
            } else {
                if (es->errLogCount < 8u) {
                    es->errLogCount++;
                    IOLog("ELDEN-VTPV: 'Eemt' enc fail proc=%s erc=%d out=%u pl=%u str=%llu\n",
                          mProcName, erc, fout.outLen, item.fin.planes,
                          (unsigned long long)item.fin.p0Stride);
                }
                (void)sendH2GEemt(uuidSnap, item.frameId, kVTVideoEncoderMalfunctionErr,
                                  3u /* async|dropped */, relUui, nullptr, 0u, es);
            }
            continue;
        }

        if (haveDrain) {
            if (iris) (void)elden_iris_encode_drain(iris);
            if (!__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&es->encAbort, __ATOMIC_ACQUIRE)) {
                uint8_t pkt[128];
                VtpvWriter dwr = { pkt, sizeof(pkt), 0u };
                dwr.begin(kMsgEcfr, kFlagH2GIsReply, uuidSnap, drainRid);
                dwr.addS32(kKeyErr, 0);
                (void)enqueueH2G(pkt, static_cast<uint32_t>(dwr.pos));
            }
        }
    }
}

void AppleVideoToolboxParavirtualizationUserClient::closeAndFreeEncSession(VtpvEncSession *es)
{
    if (!es || !mSessLock) return;
    IOLockLock(mSessLock);
    if (!es->inUse || es->closing) {
        IOLockUnlock(mSessLock);
        return;
    }
    es->closing = true;
    __atomic_store_n(&es->encAbort, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&es->workerEv);
    IOLockUnlock(mSessLock);

    abortEncSessionWaits(es);

    const uint64_t deadline = nowUs() + 5000000ULL;
    IOLockLock(mSessLock);
    while (!es->workerExited && nowUs() < deadline) {
        assert_wait_timeout((event_t)&es->exitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
        IOLockUnlock(mSessLock);
        thread_block(THREAD_CONTINUE_NULL);
        IOLockLock(mSessLock);
    }
    EldenIrisEncSession *iris = es->iris;
    es->iris = nullptr;
    VtpvEncPending *pend = es->pending;
    uint32_t pHead = es->pendHead;
    uint32_t pCount = es->pendCount;
    es->pending = nullptr;
    es->pendHead = 0u;
    es->pendTail = 0u;
    es->pendCount = 0u;
    uint8_t *avccBuf = es->avccBuf;
    uint32_t avccCap = es->avccCap;
    uint8_t *sbufBuf = es->sbufBuf;
    uint32_t sbufCap = es->sbufCap;
    es->avccBuf = nullptr;
    es->avccCap = 0u;
    es->sbufBuf = nullptr;
    es->sbufCap = 0u;
    uint64_t remDrains[kMaxEncDrainReplies] = {};
    uint32_t remDrainCnt = es->drainReplyCount;
    for (uint32_t k = 0u; k < remDrainCnt && k < kMaxEncDrainReplies; ++k)
        remDrains[k] = es->drainReplyIds[k];
    es->drainReplyCount = 0u;
    uint8_t uuidSnap[16] = {};
    memcpy(uuidSnap, es->guestUUID, 16u);
    IOLockUnlock(mSessLock);

    if (pend) {
        for (uint32_t k = 0u; k < pCount; ++k) {
            VtpvEncPending &it = pend[(pHead + k) % kEncPendingCap];
            if (it.fin.surface) {
                static_cast<OSObject *>(it.fin.surface)->release();
                it.fin.surface = nullptr;
            }
        }
        IOFreeData(pend, sizeof(VtpvEncPending) * kEncPendingCap);
    }
    if (sbufBuf) IOFreeData(sbufBuf, sbufCap);
    if (avccBuf) IOFreeData(avccBuf, avccCap);
    if (iris) elden_iris_encode_close(iris);

    if (!__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE)) {
        for (uint32_t k = 0u; k < remDrainCnt && k < kMaxEncDrainReplies; ++k) {
            uint8_t pkt[128];
            VtpvWriter dwr = { pkt, sizeof(pkt), 0u };
            dwr.begin(kMsgEcfr, kFlagH2GIsReply, uuidSnap, remDrains[k]);
            dwr.addS32(kKeyErr, 0);
            (void)enqueueH2G(pkt, static_cast<uint32_t>(dwr.pos));
        }
    }

    IOLockLock(mSessLock);
    memset(es, 0, sizeof(*es));
    es->workerExited = true;
    IOLockUnlock(mSessLock);
}

bool AppleVideoToolboxParavirtualizationUserClient::ensureEncIrisOpen(VtpvEncSession *es)
{
    if (!es || !mSessLock) return false;
    IOLockLock(mSessLock);
    if (es->iris && es->workerStarted) {
        IOLockUnlock(mSessLock);
        return true;
    }
    const EldenIrisEncConfig cfg = es->cfg;
    IOLockUnlock(mSessLock);

    if (cfg.width < 64u || cfg.height < 64u) return false;

    const uint32_t avccCap = (cfg.width > 1920u || cfg.height > 1088u)
        ? (4u * 1024u * 1024u) : (2u * 1024u * 1024u);
    const uint32_t sbufCap = avccCap + 4096u;
    VtpvEncPending *pend = static_cast<VtpvEncPending *>(
        IOMallocData(sizeof(VtpvEncPending) * kEncPendingCap));
    uint8_t *avccBuf = static_cast<uint8_t *>(IOMallocData(avccCap));
    uint8_t *sbufBuf = static_cast<uint8_t *>(IOMallocData(sbufCap));
    if (!pend || !avccBuf || !sbufBuf) {
        if (sbufBuf) IOFreeData(sbufBuf, sbufCap);
        if (avccBuf) IOFreeData(avccBuf, avccCap);
        if (pend) IOFreeData(pend, sizeof(VtpvEncPending) * kEncPendingCap);
        return false;
    }
    memset(pend, 0, sizeof(VtpvEncPending) * kEncPendingCap);

    EldenIrisEncSession *iris = nullptr;
    if (elden_iris_encode_open(&cfg, &iris) != 0 || !iris) {
        IOFreeData(sbufBuf, sbufCap);
        IOFreeData(avccBuf, avccCap);
        IOFreeData(pend, sizeof(VtpvEncPending) * kEncPendingCap);
        return false;
    }

    IOLockLock(mSessLock);
    if (es->closing || !es->inUse || es->iris) {
        const bool alreadyOk = (es->iris != nullptr && es->workerStarted);
        IOLockUnlock(mSessLock);
        elden_iris_encode_close(iris);
        IOFreeData(sbufBuf, sbufCap);
        IOFreeData(avccBuf, avccCap);
        IOFreeData(pend, sizeof(VtpvEncPending) * kEncPendingCap);
        return alreadyOk;
    }
    es->uc = this;
    es->iris = iris;
    es->pending = pend;
    es->pendHead = 0u;
    es->pendTail = 0u;
    es->pendCount = 0u;
    es->avccBuf = avccBuf;
    es->avccCap = avccCap;
    es->sbufBuf = sbufBuf;
    es->sbufCap = sbufCap;
    es->started = true;
    es->workerStarted = true;
    es->workerExited = false;
    __atomic_store_n(&es->encAbort, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(mSessLock);

    thread_t wthr = THREAD_NULL;
    const kern_return_t kr = kernel_thread_start(encWorkerEntry, es, &wthr);
    if (kr == KERN_SUCCESS && wthr != THREAD_NULL) {
        thread_deallocate(wthr);
        return true;
    }

    IOLockLock(mSessLock);
    es->workerStarted = false;
    es->workerExited = true;
    es->iris = nullptr;
    es->pending = nullptr;
    es->avccBuf = nullptr;
    es->avccCap = 0u;
    es->sbufBuf = nullptr;
    es->sbufCap = 0u;
    IOLockUnlock(mSessLock);
    elden_iris_encode_close(iris);
    IOFreeData(sbufBuf, sbufCap);
    IOFreeData(avccBuf, avccCap);
    IOFreeData(pend, sizeof(VtpvEncPending) * kEncPendingCap);
    return false;
}

bool AppleVideoToolboxParavirtualizationUserClient::sendH2GEemt(
    const uint8_t guestUUID[16], uint64_t frameId,
    int32_t err, uint32_t encodeInfoFlags,
    const uint8_t *releaseUuid,
    const uint8_t *sbuf, uint32_t sbufLen,
#if ELDEN_BUILD_MEDIA_DIAG
    const VtpvEncSession *abortEs, int32_t *outGuestErr)
#else
    const VtpvEncSession *abortEs)
#endif
{
    if (__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE) || !mWaitLock) return false;
    if (abortEs && __atomic_load_n(&abortEs->encAbort, __ATOMIC_ACQUIRE)) return false;
    EldenIrisEemtChunker ch;
    if (elden_iris_enc_eemt_init(&ch, guestUUID, frameId, err, encodeInfoFlags,
                                 releaseUuid, sbuf, sbufLen) != 0)
        return false;

    uint8_t *pkt = static_cast<uint8_t *>(IOMallocData(ELDEN_IRIS_EEMT_MAX_ENTRY));
    if (!pkt) return false;

    bool ok = true;
    while (!ch.done) {
        if (__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE) ||
            (abortEs && __atomic_load_n(&abortEs->encAbort, __ATOMIC_ACQUIRE))) {
            ok = false;
            break;
        }
        uint8_t isFinal = 0u;
        const uint32_t pktLen = elden_iris_enc_eemt_next(
            &ch, 0u, pkt, ELDEN_IRIS_EEMT_MAX_ENTRY, &isFinal);
        if (pktLen == 0u) { ok = false; break; }

        if (!isFinal) {
            if (!enqueueH2G(pkt, pktLen)) { ok = false; break; }
            continue;
        }

        /* Final chunk carries kFlagH2GExpectsReply (0x02) and awaits guest reply (0x08). */
        IOLockLock(mWaitLock);
        int wIdx = -1;
        for (uint32_t i = 0u; i < kMaxPendingWaiters; ++i) {
            if (!mWaiters[i].inUse) { wIdx = static_cast<int>(i); break; }
        }
        if (wIdx < 0) {
            IOLockUnlock(mWaitLock);
            ok = false;
            break;
        }
        const uint64_t rid = __atomic_fetch_add(&mNextReplyId, 1ULL, __ATOMIC_RELAXED);
        VtpvReplyWaiter &w = mWaiters[wIdx];
        w.inUse = true;
        w.done = false;
        w.replyId = rid;
        w.err = kVTVideoEncoderMalfunctionErr;
        w.surfId = 0u;
        memset(w.uuid, 0, sizeof(w.uuid));
        IOLockUnlock(mWaitLock);

        wrBe64(pkt + 0x20u, rid);
        if (!enqueueH2G(pkt, pktLen)) {
            IOLockLock(mWaitLock); w.inUse = false; IOLockUnlock(mWaitLock);
            ok = false;
            break;
        }

        const uint64_t deadline = nowUs() + 2000000ULL;
        IOLockLock(mWaitLock);
        while (!w.done && !__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE) &&
               !(abortEs && __atomic_load_n(&abortEs->encAbort, __ATOMIC_ACQUIRE)) &&
               nowUs() < deadline) {
            assert_wait_timeout((event_t)&w.ev, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
            IOLockUnlock(mWaitLock);
            thread_block(THREAD_CONTINUE_NULL);
            IOLockLock(mWaitLock);
        }
        ok = w.done;
#if ELDEN_BUILD_MEDIA_DIAG
        if (ok && outGuestErr) *outGuestErr = w.err;
#endif
        w.inUse = false;
        IOLockUnlock(mWaitLock);
    }

    IOFreeData(pkt, ELDEN_IRIS_EEMT_MAX_ENTRY);
    return ok;
}

void AppleVideoToolboxParavirtualizationUserClient::closeAndFreeSession(VtpvSession *sess)
{
    if (!sess) return;
    IOLockLock(mSessLock);
    if (!sess->inUse || sess->closing) {
        IOLockUnlock(mSessLock);
        return;
    }
    sess->closing = true;
    EldenIrisDecSession *iris = sess->iris;
    sess->iris = nullptr;
    IOLockUnlock(mSessLock);

    if (iris) elden_iris_dec_close(iris);

    dropAllOutstanding(sess, false);

    IOLockLock(mSessLock);
    uint8_t *fb = sess->fragBuf;
    size_t fcap = sess->fragCap;
    sess->fragBuf = nullptr;
    sess->fragLen = 0u;
    sess->fragCap = 0u;
    sess->syncReplyCount = 0u;
    sess->outstandingCount = 0u;
    sess->emittedCount = 0u;
    sess->lastInputUs = 0u;
    sess->submittedCount = 0u;
    sess->lastDemtRttUs = 0u;
    sess->demtSlowCount = 0u;
    sess->idleLogged = false;
    sess->closing = false;
    sess->inUse = false;
    IOLockUnlock(mSessLock);
    if (fb) IOFreeData(fb, fcap);
}

void AppleVideoToolboxParavirtualizationUserClient::answerDfrm(
    VtpvSession *sess, uint64_t replyId, int32_t err, bool async)
{
    if (!sess || __atomic_load_n(&mClosing, __ATOMIC_ACQUIRE)) return;
    uint8_t pkt[128];
    VtpvWriter wr = { pkt, sizeof(pkt), 0u };
    wr.begin(kMsgDfrm, kFlagH2GIsReply, sess->guestUUID, replyId);
    wr.addS32(kKeyErr, err);
    wr.addU32(kKeyInf, async ? 1u : 0u);
    (void)enqueueH2G(pkt, (uint32_t)wr.pos);
}

void AppleVideoToolboxParavirtualizationUserClient::answerSyncFrame(
    VtpvSession *sess, uint64_t frameId, int32_t err)
{
    if (!sess || !mSessLock) return;
    uint64_t rid = 0u;
    bool found = false;
    IOLockLock(mSessLock);
    for (uint32_t i = 0; i < sess->syncReplyCount; ++i) {
        if (!sess->syncReplies[i].async && sess->syncReplies[i].frameId == frameId) {
            rid = sess->syncReplies[i].replyId;
            sess->syncReplies[i] = sess->syncReplies[--sess->syncReplyCount];
            found = true;
            break;
        }
    }
    IOLockUnlock(mSessLock);
    if (found) answerDfrm(sess, rid, err, false);
}

void AppleVideoToolboxParavirtualizationUserClient::releaseAsyncReplies(
    VtpvSession *sess, int32_t err, bool all)
{
    if (!sess || !mSessLock) return;
    for (;;) {
        uint64_t rid = 0u;
        bool found = false;
        IOLockLock(mSessLock);
        if (all || sess->outstandingCount <= kAsyncInFlight) {
            uint32_t oldest = sess->syncReplyCount;
            for (uint32_t i = 0; i < sess->syncReplyCount; ++i) {
                if (sess->syncReplies[i].async &&
                    (oldest == sess->syncReplyCount ||
                     sess->syncReplies[i].replyId < sess->syncReplies[oldest].replyId))
                    oldest = i;
            }
            if (oldest < sess->syncReplyCount) {
                rid = sess->syncReplies[oldest].replyId;
                sess->syncReplies[oldest] = sess->syncReplies[--sess->syncReplyCount];
                found = true;
            }
        }
        IOLockUnlock(mSessLock);
        if (!found) return;
        answerDfrm(sess, rid, err, true);
    }
}

void AppleVideoToolboxParavirtualizationUserClient::handOverDropped(
    VtpvSession *sess, uint64_t frameId, bool sync, bool wait)
{
    if (!sess) return;
    const uint32_t inf = (sync ? 0u : 1u) | 2u; /* kVTDecodeInfo_FrameDropped */
    if (!__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE)) {
        if (wait) {
            uint8_t para[96];
            size_t p = 0u;
            wrBe32(para + p, 24u); wrBe32(para + p + 4u, kBoxPara);
            wrBe32(para + p + 8u, kKeyFrm); wrBe32(para + p + 12u, kTypS64);
            wrBe64(para + p + 16u, frameId); p += 24u;
            wrBe32(para + p, 20u); wrBe32(para + p + 4u, kBoxPara);
            wrBe32(para + p + 8u, kKeyErr); wrBe32(para + p + 12u, kTypS32);
            wrBe32(para + p + 16u, 0u); p += 20u;
            wrBe32(para + p, 20u); wrBe32(para + p + 4u, kBoxPara);
            wrBe32(para + p + 8u, kKeyInf); wrBe32(para + p + 12u, kTypU32);
            wrBe32(para + p + 16u, inf); p += 20u;
            int32_t rErr = 0;
            (void)sendH2GSync(kMsgDemt, sess->guestUUID, para, p, &rErr, nullptr, nullptr, sess);
        } else {
            uint8_t pkt[160];
            VtpvWriter wr = { pkt, sizeof(pkt), 0u };
            wr.begin(kMsgDemt, 0u, sess->guestUUID, 0u);
            wr.addS64(kKeyFrm, frameId);
            wr.addS32(kKeyErr, 0);
            wr.addU32(kKeyInf, inf);
            (void)enqueueH2G(pkt, (uint32_t)wr.pos);
        }
    }
    if (sync) answerSyncFrame(sess, frameId, 0);
    releaseAsyncReplies(sess, 0, false);
}

void AppleVideoToolboxParavirtualizationUserClient::dropAllOutstanding(VtpvSession *sess, bool wait)
{
    if (!sess || !mSessLock) return;
    for (;;) {
        uint64_t fid = 0u;
        bool isSync = false;
        bool found = false;
        IOLockLock(mSessLock);
        if (sess->outstandingCount > 0u) {
            VtpvOutFrame f = sess->outstanding[--sess->outstandingCount];
            fid = f.frameId;
            isSync = f.sync;
            found = true;
        }
        IOLockUnlock(mSessLock);
        if (!found) break;
        handOverDropped(sess, fid, isSync, wait);
    }
    releaseAsyncReplies(sess, 0, true);
    for (;;) {
        uint64_t rid = 0u;
        bool async = false;
        bool found = false;
        IOLockLock(mSessLock);
        if (sess->syncReplyCount > 0u) {
            VtpvSyncReply r = sess->syncReplies[--sess->syncReplyCount];
            rid = r.replyId;
            async = r.async;
            found = true;
        }
        IOLockUnlock(mSessLock);
        if (!found) break;
        answerDfrm(sess, rid, 0, async);
    }
}

void AppleVideoToolboxParavirtualizationUserClient::evictIdleSessions(VtpvSession *keep)
{
    if (!mSessLock) return;
    for (;;) {
        VtpvSession *victim = nullptr;
        EldenIrisDecSession *victimIris = nullptr;
        const uint64_t now = nowUs();
        IOLockLock(mSessLock);
        uint32_t activeCount = 0u;
        VtpvSession *oldest = nullptr;
        uint64_t oldestUs = UINT64_MAX;
        for (uint32_t i = 0; i < kMaxSessionsPerClient; ++i) {
            VtpvSession &cand = mSessions[i];
            if (!cand.inUse || cand.closing || !cand.iris || &cand == keep) continue;
            activeCount++;
            if (cand.lastInputUs < oldestUs) {
                oldestUs = cand.lastInputUs;
                oldest = &cand;
            }
        }
        /* Keep at most 2 concurrent Iris sessions when older ones are idle >=500 ms,
         * and hard-cap at 3 so the 4-slot Iris hardware table never overflows with -28. */
        if (oldest && (activeCount >= 3u || (activeCount >= 2u && now >= oldestUs + 500000ULL))) {
            victim = oldest;
            victimIris = victim->iris;
            victim->iris = nullptr;
        }
        IOLockUnlock(mSessLock);
        if (!victim || !victimIris) break;
        IOLog("ELDEN-VTPV: evicting idle session proc=%s active=%u idleMs=%llu\n",
              mProcName, activeCount, (unsigned long long)((now >= oldestUs) ? (now - oldestUs) / 1000ULL : 0ULL));
        elden_iris_dec_close(victimIris);
        dropAllOutstanding(victim, false);
    }
}

int AppleVideoToolboxParavirtualizationUserClient::cbAllocOutput(
    VtpvSession *sess, uint64_t hintFrameId, EldenIrisOutputSurface *out)
{
    if (!sess || !out || !mOwner) return -22;
    memset(out, 0, sizeof(*out));
    OSObject *root = mOwner->getSurfaceRoot();
    if (!root) return -19;

    /* Build ',frm' (=s64) parameter for 'Dbuf' */
    uint8_t para[24];
    wrBe32(para + 0u, 24u);
    wrBe32(para + 4u, kBoxPara);
    wrBe32(para + 8u, kKeyFrm);
    wrBe32(para + 12u, kTypS64);
    wrBe64(para + 16u, hintFrameId);

    int32_t err = 0;
    uint32_t surfId = 0u;
    uint8_t uui[16] = {};
    uint64_t rttUs = 0u;
    uint32_t why = kSyncReplied;
#if ELDEN_BUILD_MEDIA_DIAG
    uint32_t diagDbuf = 0u, diagSid = 0u;
    if (sess->startupDiag && mSessLock) {
        IOLockLock(mSessLock);
        if (sess->diagDbufs < ELDEN_IRIS_STARTDIAG_FRAMES) {
            diagDbuf = ++sess->diagDbufs;
            diagSid = sess->diagSid;
        }
        IOLockUnlock(mSessLock);
    }
#endif
    const bool ok = sendH2GSync(kMsgDbuf, sess->guestUUID, para, sizeof(para), &err, uui, &surfId, sess, &rttUs, &why);
#if ELDEN_BUILD_MEDIA_DIAG
    /* All initial allocations (the PSC pool is capped at 16) plus only slow
     * replenishments in the bounded first 120 allocations. No live buffer
     * contents, IOSurface ID or address are exported. */
    if (diagDbuf && (diagDbuf <= 16u || rttUs >= 16000u || !ok || err || !surfId))
        IOLog("ELDEN-VIDEO-START: phase=vt-dbuf sid=%u atUs=%llu ordinal=%u frame=%llu rttUs=%llu why=%s guestErr=%d ok=%u\n",
              diagSid, (unsigned long long)nowUs(), diagDbuf, (unsigned long long)hintFrameId,
              (unsigned long long)rttUs, syncWhyName(why), err, ok && !err && surfId ? 1u : 0u);
#endif
    if (!ok || err != 0 || surfId == 0u) {
        /* Without a reply there is no guest error: say why instead of printing the -12909 placeholder. */
        if (why == kSyncReplied)
            IOLog("ELDEN-VTPV: 'Dbuf' FAIL proc=%s guest err=%d surfId=%u rtt=%llums emitted=%llu\n",
                  mProcName, err, surfId, (unsigned long long)(rttUs / 1000ULL),
                  (unsigned long long)sess->emittedCount);
        else
            IOLog("ELDEN-VTPV: 'Dbuf' FAIL proc=%s no reply (%s) rtt=%llums emitted=%llu in=%llu\n",
                  mProcName, syncWhyName(why), (unsigned long long)(rttUs / 1000ULL),
                  (unsigned long long)sess->emittedCount, (unsigned long long)sess->submittedCount);
        return -12;
    }

    OSObject *surf = native_legacy_surface_lookup(root, surfId, mTask);
    if (!surf) {
        /* Return orphan UUID to guest so CVPixelBuffer pool never leaks! */
        cbDiscardOutputs(sess, uui, 1u, nullptr);
        IOLog("ELDEN-VTPV: lookupSurface fail surfId=%u proc=%s\n", surfId, mProcName);
        return -2;
    }
    IOMemoryDescriptor *mem = native_legacy_surface_descriptor(surf);
    if (!mem) {
        void *sArr[1] = { surf };
        cbDiscardOutputs(sess, uui, 1u, sArr);
        return -5;
    }
    out->surface = surf; /* +1 retained */
    out->mem_desc = mem;
    memcpy(out->uuid, uui, 16u);
    out->surface_id = surfId;
    out->planes = native_legacy_surface_planes(surf);
    out->p0_offset = native_legacy_surface_plane_offset(surf, 0u);
    out->p0_stride = native_legacy_surface_plane_stride(surf, 0u);
    out->p1_offset = (out->planes >= 2u) ? native_legacy_surface_plane_offset(surf, 1u) : 0u;
    out->p1_stride = (out->planes >= 2u) ? native_legacy_surface_plane_stride(surf, 1u) : 0u;
    out->total_bytes = mem->getLength();
    return 0;
}

void AppleVideoToolboxParavirtualizationUserClient::cbEmitFrame(
    VtpvSession *sess, uint64_t frameId, const uint8_t uuid[16],
    int32_t err, uint32_t infoFlags, void *surface)
{
    bool isSync = (infoFlags & 1u) == 0u;
    bool wasOutstanding = true;
#if ELDEN_BUILD_MEDIA_DIAG
    bool firstCoverDiag = false;
    uint64_t diagRequestUs = 0u;
    uint32_t diagOrdinal = 0u, diagSid = 0u, diagOutstanding = 0u;
#endif
    if (sess && mSessLock) {
        wasOutstanding = false;
        IOLockLock(mSessLock);
#if ELDEN_BUILD_MEDIA_DIAG
        firstCoverDiag = sess->coverDiag && sess->emittedCount == 0u;
#endif
        for (uint32_t i = 0; i < sess->outstandingCount; ++i) {
            if (sess->outstanding[i].frameId == frameId) {
                isSync = sess->outstanding[i].sync;
#if ELDEN_BUILD_MEDIA_DIAG
                if (sess->startupDiag && sess->emittedCount < ELDEN_IRIS_STARTDIAG_FRAMES) {
                    diagRequestUs = sess->outstanding[i].atUs;
                    diagOrdinal = static_cast<uint32_t>(sess->emittedCount + 1u);
                    diagSid = sess->diagSid;
                }
#endif
                sess->outstanding[i] = sess->outstanding[--sess->outstandingCount];
#if ELDEN_BUILD_MEDIA_DIAG
                if (diagOrdinal) diagOutstanding = sess->outstandingCount;
#endif
                wasOutstanding = true;
                break;
            }
        }
        IOLockUnlock(mSessLock);
    }
    if (!wasOutstanding) {
        /* Frame was already handed over as dropped on timeout/drain; never double-emit. */
        if (sess && uuid) cbDiscardOutputs(sess, uuid, 1u, &surface);
        else if (surface) static_cast<OSObject *>(surface)->release();
        return;
    }

#if ELDEN_BUILD_MEDIA_DIAG
    const uint64_t diagReadyUs = diagOrdinal ? nowUs() : 0u;
#endif
    const uint32_t outInf = isSync ? 0u : 1u;
    if (sess && !__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE)) {
        uint8_t para[128];
        size_t p = 0u;
        /* ',frm' (=s64) */
        wrBe32(para + p, 24u); wrBe32(para + p + 4u, kBoxPara);
        wrBe32(para + p + 8u, kKeyFrm); wrBe32(para + p + 12u, kTypS64);
        wrBe64(para + p + 16u, frameId); p += 24u;
        /* ',err' (=s32) */
        wrBe32(para + p, 20u); wrBe32(para + p + 4u, kBoxPara);
        wrBe32(para + p + 8u, kKeyErr); wrBe32(para + p + 12u, kTypS32);
        wrBe32(para + p + 16u, static_cast<uint32_t>(err)); p += 20u;
        /* ',inf' (=u32): 0 for synchronous caller, 1 for asynchronous caller */
        wrBe32(para + p, 20u); wrBe32(para + p + 4u, kBoxPara);
        wrBe32(para + p + 8u, kKeyInf); wrBe32(para + p + 12u, kTypU32);
        wrBe32(para + p + 16u, outInf); p += 20u;
        /* ',uui' (=uui) when err == 0 */
        if (err == 0 && uuid) {
            wrBe32(para + p, 32u); wrBe32(para + p + 4u, kBoxPara);
            wrBe32(para + p + 8u, kKeyUui); wrBe32(para + p + 12u, kTypUui);
            memcpy(para + p + 16u, uuid, 16u); p += 32u;
        }
        int32_t rErr = 0;
        uint64_t rttUs = 0u;
        uint32_t why = kSyncReplied;
        (void)sendH2GSync(kMsgDemt, sess->guestUUID, para, p, &rErr, nullptr, nullptr, sess, &rttUs, &why);
#if ELDEN_BUILD_MEDIA_DIAG
        /* One line per emitted startup frame, captured after handoff. Ready
         * time includes hardware + output surface preparation (not just VPU
         * cycles); reply time is the guest's native VT handoff, not scanout. */
        if (diagOrdinal)
            IOLog("ELDEN-VIDEO-START: phase=vt-output sid=%u atUs=%llu ordinal=%u frame=%llu requestUs=%llu readyUs=%llu rttUs=%llu why=%s guestErr=%d err=%d sync=%u outstanding=%u\n",
                  diagSid, (unsigned long long)nowUs(), diagOrdinal, (unsigned long long)frameId,
                  (unsigned long long)diagRequestUs, (unsigned long long)diagReadyUs,
                  (unsigned long long)rttUs, syncWhyName(why), rErr, err, isSync ? 1u : 0u, diagOutstanding);
        if (firstCoverDiag)
            IOLog("ELDEN-COVER: Demt first proc=%s frame=%llu err=%d info=%#x %s rttUs=%llu guestErr=%d\n",
                  mProcName, (unsigned long long)frameId, err, outInf, syncWhyName(why),
                  (unsigned long long)rttUs, rErr);
#endif
        /* The guest answers 'Demt' only after VTDecoderSessionEmitDecodedFrame returns. In videocodecd that call
         * (vtdss_enqueueFrame) waits until the client app has dequeued the frame, so a slow or unanswered 'Demt'
         * means the app is not taking decoded frames (consumer stall), not a decoder problem. */
        if (why != kSyncClosing && why != kSyncAborted && (why != kSyncReplied || rttUs >= 250000ULL)) {
            uint32_t slow = 0u;
            uint64_t em = 0u;
            if (mSessLock) {
                IOLockLock(mSessLock);
                slow = ++sess->demtSlowCount;
                em = sess->emittedCount;
                IOLockUnlock(mSessLock);
            }
            if (slow <= 8u || (slow % 64u) == 0u)
                IOLog("ELDEN-VTPV: 'Demt' slow #%u proc=%s frm=%llu %s rtt=%llums err=%d emitted=%llu\n",
                      slow, mProcName, (unsigned long long)frameId, syncWhyName(why),
                      (unsigned long long)(rttUs / 1000ULL), rErr, (unsigned long long)em);
        }
        if (mSessLock) {
            IOLockLock(mSessLock);
            sess->lastDemtRttUs = rttUs;
            IOLockUnlock(mSessLock);
        }
    }
    if (surface)
        static_cast<OSObject *>(surface)->release();
    if (sess && mSessLock) {
        IOLockLock(mSessLock);
        sess->emittedCount++;
        IOLockUnlock(mSessLock);
    }
    /* Apple VT protocol: answer synchronous 'dfrm' ONLY after its 'Demt' round-trip completes. */
    if (sess) {
        if (isSync) answerSyncFrame(sess, frameId, 0);
        releaseAsyncReplies(sess, 0, false);
    }
}

void AppleVideoToolboxParavirtualizationUserClient::cbDropFrame(VtpvSession *sess, uint64_t frameId)
{
    if (!sess || !mSessLock) return;
    bool found = false;
    bool isSync = false;
    IOLockLock(mSessLock);
    for (uint32_t i = 0; i < sess->outstandingCount; ++i) {
        if (sess->outstanding[i].frameId == frameId) {
            isSync = sess->outstanding[i].sync;
            sess->outstanding[i] = sess->outstanding[--sess->outstandingCount];
            found = true;
            break;
        }
    }
    IOLockUnlock(mSessLock);
    if (found) handOverDropped(sess, frameId, isSync, true);
}

void AppleVideoToolboxParavirtualizationUserClient::cbTickTimeouts(VtpvSession *sess)
{
    if (!sess || !mSessLock) return;
    {
        /* Report once per idle period: an open session that got frames but no new 'dfrm' for 3 s. Iris is then
         * idle (every accepted frame emitted unless 'outstanding' > 0): the guest stopped feeding input. */
        const uint64_t now = nowUs();
        IOLockLock(mSessLock);
        const bool report = !sess->idleLogged && sess->submittedCount > 0u && sess->lastInputUs != 0u &&
                            now >= sess->lastInputUs + 3000000ULL;
        if (report) sess->idleLogged = true;
        const uint64_t in = sess->submittedCount, out = sess->emittedCount;
        const uint32_t outst = sess->outstandingCount, held = sess->syncReplyCount, slow = sess->demtSlowCount;
        const uint64_t lastRtt = sess->lastDemtRttUs;
        char cstr[5]; formatFourCC(sess->codec, cstr);
        IOLockUnlock(mSessLock);
        if (report)
            IOLog("ELDEN-VTPV: session idle 3s proc=%s codec='%s' in=%llu emitted=%llu outstanding=%u held=%u "
                  "lastDemt=%llums demtSlow=%u\n", mProcName, cstr, (unsigned long long)in, (unsigned long long)out,
                  outst, held, (unsigned long long)(lastRtt / 1000ULL), slow);
    }
    for (;;) {
        uint64_t expiredFrm = 0u;
        bool isSync = false;
        bool found = false;
        const uint64_t now = nowUs();
        IOLockLock(mSessLock);
        const uint64_t limitUs = (sess->emittedCount == 0u) ? 2000000ULL : 600000ULL;
        for (uint32_t i = 0; i < sess->outstandingCount; ++i) {
            if (now >= sess->outstanding[i].atUs + limitUs) {
                expiredFrm = sess->outstanding[i].frameId;
                isSync = sess->outstanding[i].sync;
                sess->outstanding[i] = sess->outstanding[--sess->outstandingCount];
                found = true;
                break;
            }
        }
        IOLockUnlock(mSessLock);
        if (!found) break;
        IOLog("ELDEN-VTPV: timeout drop frm=%llu sync=%u proc=%s\n",
              (unsigned long long)expiredFrm, isSync ? 1u : 0u, mProcName);
        handOverDropped(sess, expiredFrm, isSync, true);
    }
}

void AppleVideoToolboxParavirtualizationUserClient::cbDiscardOutputs(
    VtpvSession *sess, const uint8_t *uuids, uint32_t count, void **surfaces)
{
    if (sess && uuids && count > 0u && count <= 32u && !__atomic_load_n(&mClosing, __ATOMIC_ACQUIRE)) {
        uint8_t pkt[0x30u + 16u + 32u * 16u];
        VtpvWriter wr = { pkt, sizeof(pkt), 0u };
        wr.begin(kMsgDfub, 0u, sess->guestUUID, 0u);
        wr.addRaw(kKeyUiP, kTypUiP, uuids, (size_t)count * 16u);
        (void)enqueueH2G(pkt, (uint32_t)wr.pos);
    }
    if (surfaces) {
        for (uint32_t i = 0; i < count; ++i)
            if (surfaces[i]) static_cast<OSObject *>(surfaces[i])->release();
    }
}

void AppleVideoToolboxParavirtualizationUserClient::cbDrainDone(
    VtpvSession *sess, uint64_t replyId, int32_t err)
{
    if (!sess || __atomic_load_n(&mClosing, __ATOMIC_ACQUIRE)) return;
#if ELDEN_BUILD_MEDIA_DIAG
    if (sess->coverDiag) {
        IOLockLock(mSessLock);
        const uint64_t in = sess->submittedCount, out = sess->emittedCount;
        const uint32_t outstanding = sess->outstandingCount;
        IOLockUnlock(mSessLock);
        IOLog("ELDEN-COVER: Dfin done proc=%s in=%llu out=%llu outstanding=%u err=%d\n", mProcName,
              (unsigned long long)in, (unsigned long long)out, outstanding, err);
    }
#endif
    dropAllOutstanding(sess, true);
    uint8_t pkt[128];
    VtpvWriter wr = { pkt, sizeof(pkt), 0u };
    wr.begin(kMsgDfin, kFlagH2GIsReply, sess->guestUUID, replyId);
    wr.addS32(kKeyErr, err);
    (void)enqueueH2G(pkt, (uint32_t)wr.pos);
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::handleUpdateBuffers(IOExternalMethodArguments *args)
{
    if (!args || args->scalarInputCount != 1 || args->scalarOutputCount < 3 || !mTask || !mLock)
        return kIOReturnBadArgument;
    const uint64_t req = args->scalarInput[0];
    const uint64_t aligned = alignUpPage(req);
    if (!aligned) return kIOReturnBadArgument;

    IOLockLock(mLock);
    if (!mH2GQueue) {
        mH2GQueue = IOSharedDataQueue::withCapacity(kH2GQueueBytes);
        if (!mH2GQueue) { IOLockUnlock(mLock); return kIOReturnNoMemory; }
        if (mNotifPort != MACH_PORT_NULL)
            mH2GQueue->setNotificationPort(mNotifPort);
        mH2GDesc = mH2GQueue->getMemoryDescriptor();
        if (!mH2GDesc) {
            OSSafeReleaseNULL(mH2GQueue);
            IOLockUnlock(mLock);
            return kIOReturnNoMemory;
        }
        mH2GMap = mH2GDesc->createMappingInTask(mTask, 0, kIOMapAnywhere);
        if (!mH2GMap) {
            OSSafeReleaseNULL(mH2GDesc);
            OSSafeReleaseNULL(mH2GQueue);
            IOLockUnlock(mLock);
            return kIOReturnVMError;
        }
    }

    if (!mG2HBuf || !mG2HMap || aligned > mG2HSize) {
        IOBufferMemoryDescriptor *newBuf = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
            static_cast<vm_size_t>(aligned), page_size);
        if (!newBuf) { IOLockUnlock(mLock); return kIOReturnNoMemory; }
        void *kptr = newBuf->getBytesNoCopy();
        if (kptr) memset(kptr, 0, static_cast<size_t>(aligned));
        IOMemoryMap *newMap = newBuf->createMappingInTask(mTask, 0, kIOMapAnywhere);
        if (!newMap) { newBuf->release(); IOLockUnlock(mLock); return kIOReturnVMError; }
        OSSafeReleaseNULL(mG2HMap);
        OSSafeReleaseNULL(mG2HBuf);
        mG2HBuf = newBuf;
        mG2HMap = newMap;
        mG2HSize = aligned;
    }

    args->scalarOutput[0] = mG2HSize;
    args->scalarOutput[1] = mG2HMap->getAddress();
    args->scalarOutput[2] = mH2GMap->getAddress();
    args->scalarOutputCount = 3;
    IOLockUnlock(mLock);
    return kIOReturnSuccess;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::handleUuid(
    uint32_t selector, IOExternalMethodArguments *args)
{
    if (!args || !args->structureInput || args->structureInputSize != 16)
        return kIOReturnBadArgument;
    const uint8_t *u = static_cast<const uint8_t *>(args->structureInput);
    if (selector == 2u && mSessLock) {
        IOLockLock(mSessLock);
        VtpvSession *s = findSessionLocked(u);
        VtpvEncSession *es = findEncSessionLocked(u);
        IOLockUnlock(mSessLock);
        if (s) closeAndFreeSession(s);
        if (es) closeAndFreeEncSession(es);
    }
    if (mOwner) (void)mOwner->nextUuidCount();
    return kIOReturnSuccess;
}

static const char kXmlHead[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\">";
static const char kXmlTail[] = "</plist>";

static bool addPlsBody(VtpvWriter &wr, uint32_t key, const char *body)
{
    char tmp[384];
    const int n = snprintf(tmp, sizeof(tmp), "%s%s%s", kXmlHead, body, kXmlTail);
    return (n > 0 && static_cast<size_t>(n) < sizeof(tmp)) ? wr.addPls(key, tmp) : false;
}

static void formatNv12PbaXml(char *buf, size_t cap, uint32_t fw, uint32_t fh)
{
    const uint32_t extBottom = ((fh + 31u) & ~31u) - fh;
    char extTag[64] = "";
    if (extBottom > 0u)
        snprintf(extTag, sizeof(extTag), "<key>ExtendedPixelsBottom</key><integer>%u</integer>", extBottom);
    snprintf(buf, cap,
             "%s<dict>"
             "<key>PixelFormatType</key><array><integer>875704438</integer><integer>875704422</integer></array>"
             "<key>Width</key><integer>%u</integer>"
             "<key>Height</key><integer>%u</integer>"
             "<key>BytesPerRowAlignment</key><integer>256</integer>"
             "%s"
             "<key>PlaneAlignment</key><integer>4096</integer>"
             "<key>IOSurfaceProperties</key><dict/>"
             "</dict>%s",
             kXmlHead, fw, fh, extTag, kXmlTail);
}

void AppleVideoToolboxParavirtualizationUserClient::dispatchPhase2(
    const uint8_t *msg, size_t msgLen, uint32_t msgType, uint32_t flags,
    const uint8_t guestUUID[16], uint64_t replyId, uint32_t surf0)
{
    /* Fast path: guest reply to our H2G sync request ('Dbuf' / 'Demt') */
    if (flags & kFlagG2HIsReply) {
        int32_t err = 0;
        (void)getParaS32(msg, msgLen, kKeyErr, &err);
        const uint8_t *uui = nullptr;
        size_t ulen = 0;
        if (!findPara(msg, msgLen, kKeyUui, &uui, &ulen) || ulen < 16u) uui = nullptr;
        completeWaiter(replyId, err, uui, surf0);
        return;
    }

    uint8_t replyBuf[2048];
    VtpvWriter wr = { replyBuf, sizeof(replyBuf), 0u };

    switch (msgType) {
    case kMsgDecs: {
        char decsXml[1024];
        static const char kDecFmt[] =
            "<dict><key>VTCodecType</key><string>%s</string>"
            "<key>VTRating</key><integer>500</integer>"
            "<key>CMClassImplementationName</key><string>Iris %s Dec</string>"
            "<key>CMClassImplementationID</key><string>com.elden.iris.vpu35.%s</string>"
            "<key>IsPreferredInternalPlugin</key><true/>"
            "<key>VTDecoderCapabilities</key><dict/></dict>";
        int n = snprintf(decsXml, sizeof(decsXml), "%s<array>", kXmlHead);
        n += snprintf(decsXml + n, sizeof(decsXml) - (size_t)n, kDecFmt, "avc1", "H.264", "h264");
        n += snprintf(decsXml + n, sizeof(decsXml) - (size_t)n, kDecFmt, "hvc1", "HEVC", "hevc");
        snprintf(decsXml + n, sizeof(decsXml) - (size_t)n, "</array>%s", kXmlTail);
        wr.begin(kMsgDecs, kFlagH2GIsReply, guestUUID, replyId);
        wr.addU32(kKeyVer, 6u);
        wr.addPls(kKeyDec, decsXml);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        IOLog("ELDEN-VTPV: 'decs' -> avc1+hvc1 proc=%s\n", mProcName);
        return;
    }

    case kMsgDcap: {
        int32_t codec = 0;
        (void)getParaS32(msg, msgLen, kKeyCod, &codec);
        wr.begin(kMsgDcap, kFlagH2GIsReply, guestUUID, replyId);
        wr.addU32(kKeyVer, 6u);
        if (static_cast<uint32_t>(codec) == kCodecAvc1 || static_cast<uint32_t>(codec) == kCodecHvc1) {
            char capXml[256];
            const bool avc = (static_cast<uint32_t>(codec) == kCodecAvc1);
            snprintf(capXml, sizeof(capXml),
                     "%s<dict><key>SupportedProfiles</key><array>%s</array><key>MaxLevel</key><integer>%u</integer></dict>%s",
                     kXmlHead,
                     avc ? "<integer>66</integer><integer>77</integer><integer>100</integer>" : "<integer>1</integer>",
                     avc ? 52u : 180u, kXmlTail);
            wr.addPls(kKeyDca, capXml);
        } else {
            wr.addS32(kKeyErr, kVTCouldNotFindVideoDecoderErr);
        }
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgEncs: {
        wr.begin(kMsgEncs, kFlagH2GIsReply, guestUUID, replyId);
        wr.addU32(kKeyVer, 6u);
        if (elden_iris_encode_available()) {
            char encsXml[1024];
            static const char kEncFmt[] =
                "<dict><key>VTCodecType</key><integer>%s</integer>"
                "<key>VTRating</key><integer>500</integer>"
                "<key>VTCodecName</key><string>%s</string>"
                "<key>CMClassImplementationName</key><string>Iris %s Enc</string>"
                "<key>CMClassImplementationID</key><string>com.elden.iris.vpu35.%s.enc</string></dict>";
            int n = snprintf(encsXml, sizeof(encsXml), "%s<array>", kXmlHead);
            n += snprintf(encsXml + n, sizeof(encsXml) - (size_t)n, kEncFmt, "1635148593", "H.264", "H.264", "h264");
            n += snprintf(encsXml + n, sizeof(encsXml) - (size_t)n, kEncFmt, "1752589105", "HEVC", "HEVC", "hevc");
            snprintf(encsXml + n, sizeof(encsXml) - (size_t)n, "</array>%s", kXmlTail);
            wr.addPls(kKeyEnc, encsXml);
            IOLog("ELDEN-VTPV: 'encs' -> avc1+hvc1 proc=%s\n", mProcName);
        } else {
            addPlsBody(wr, kKeyEnc, "<array/>");
        }
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgMeps: {
        wr.begin(kMsgMeps, kFlagH2GIsReply, guestUUID, replyId);
        wr.addU32(kKeyVer, 6u);
        addPlsBody(wr, kKeyMep, "<array/>");
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgJcap: {
        wr.begin(kMsgJcap, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, kVTCouldNotFindVideoDecoderErr);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgRemUui: {
        IOLockLock(mSessLock);
        VtpvSession *s = findSessionLocked(guestUUID);
        VtpvEncSession *es = findEncSessionLocked(guestUUID);
        IOLockUnlock(mSessLock);
        if (s) closeAndFreeSession(s);
        if (es) closeAndFreeEncSession(es);
        return;
    }

    case kMsgRemDec: {
        IOLockLock(mSessLock);
        VtpvSession *s = findSessionLocked(guestUUID);
        IOLockUnlock(mSessLock);
        if (s) closeAndFreeSession(s);
        return;
    }

    case kMsgRemEnc: {
        IOLockLock(mSessLock);
        VtpvEncSession *es = findEncSessionLocked(guestUUID);
        IOLockUnlock(mSessLock);
        if (es) closeAndFreeEncSession(es);
        return;
    }

    case kMsgRemAll: {
        for (uint32_t i = 0; i < kMaxSessionsPerClient; ++i) {
            IOLockLock(mSessLock);
            bool active = mSessions[i].inUse;
            IOLockUnlock(mSessLock);
            if (active) closeAndFreeSession(&mSessions[i]);
        }
        for (uint32_t i = 0; i < kMaxEncSessionsPerClient; ++i) {
            IOLockLock(mSessLock);
            VtpvEncSession *es = (mEncSessions && mEncSessions[i].inUse) ? &mEncSessions[i] : nullptr;
            IOLockUnlock(mSessLock);
            if (es) closeAndFreeEncSession(es);
        }
        return;
    }

    case kMsgAddDec: {
        int32_t codec = 0;
        (void)getParaS32(msg, msgLen, kKeyCod, &codec);
        const uint32_t ucodec = static_cast<uint32_t>(codec);
        int32_t err = 0;
        if (ucodec != kCodecAvc1 && ucodec != kCodecHvc1) {
            err = kVTCouldNotFindVideoDecoderErr;
        } else {
#if ELDEN_BUILD_MEDIA_DIAG
            const bool coverDiag = coverDiagEnabled();
            const bool startupDiag = startupDiagEnabled();
#endif
            IOLockLock(mSessLock);
            VtpvSession *s = findSessionLocked(guestUUID);
            if (!s) {
                for (uint32_t i = 0; i < kMaxSessionsPerClient; ++i) {
                    if (!mSessions[i].inUse) { s = &mSessions[i]; break; }
                }
            }
            if (s) {
                s->inUse = true;
#if ELDEN_BUILD_MEDIA_DIAG
                s->coverDiag = coverDiag;
                s->startupDiag = startupDiag;
#endif
                s->uc = this;
                memcpy(s->guestUUID, guestUUID, 16u);
                s->codec = ucodec;
                s->width = 0u;
                s->height = 0u;
            } else {
                err = kVTCouldNotFindVideoDecoderErr;
            }
            IOLockUnlock(mSessLock);
        }
        wr.begin(kMsgAddDec, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, err);
        wr.addU32(kKeyVer, 6u);
        addPlsBody(wr, kKeyHin, "<dict/>");
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        char cstr[5]; formatFourCC(ucodec, cstr);
        IOLog("ELDEN-VTPV: '+dec' proc=%s codec='%s' err=%d\n", mProcName, cstr, err);
        return;
    }

    case kMsgDsup: {
        wr.begin(kMsgDsup, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, 0);
        addPlsBody(wr, kKeySup,
            "<dict><key>UsingHardwareAcceleratedVideoDecoder</key>"
            "<dict><key>PropertyType</key><string>Boolean</string>"
            "<key>ReadWriteStatus</key><string>ReadOnly</string></dict>"
            "<key>PixelBufferPoolIsShared</key><dict/></dict>");
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgDcop: {
        const uint8_t *kp = nullptr; size_t kl = 0;
        char keyStr[96] = {};
        if (findPara(msg, msgLen, kKeyKey, &kp, &kl))
            (void)extractPlistString(kp, kl, keyStr, sizeof(keyStr));
        wr.begin(kMsgDcop, kFlagH2GIsReply, guestUUID, replyId);
        if (strcmp(keyStr, "UsingHardwareAcceleratedVideoDecoder") == 0) {
            wr.addS32(kKeyErr, 0);
            addPlsBody(wr, kKeyVal, "<true/>");
        } else if (strcmp(keyStr, "PixelBufferPoolIsShared") == 0) {
            wr.addS32(kKeyErr, 0);
            addPlsBody(wr, kKeyVal, "<false/>");
        } else {
            wr.addS32(kKeyErr, kVTPropertyNotSupportedErr);
        }
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgDset: {
        const uint8_t *kp = nullptr; size_t kl = 0;
        char keyStr[96] = {};
        if (findPara(msg, msgLen, kKeyKey, &kp, &kl))
            (void)extractPlistString(kp, kl, keyStr, sizeof(keyStr));
        int32_t err = kVTPropertyNotSupportedErr;
        if (strcmp(keyStr, "RealTime") == 0 ||
            strcmp(keyStr, "ThreadCount") == 0 ||
            strcmp(keyStr, "Priority") == 0 ||
            strcmp(keyStr, "OutputPoolRequestedMinimumBufferCount") == 0 ||
            strcmp(keyStr, "MaximizePowerEfficiency") == 0 ||
            strcmp(keyStr, "ReducedResolutionDecode") == 0 ||
            strcmp(keyStr, "RequestedMVHEVCVideoLayerIDs") == 0) {
            err = 0;
        }
        wr.begin(kMsgDset, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, err);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgDmul: {
        wr.begin(kMsgDmul, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, 0);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgDsav: {
        wr.begin(kMsgDsav, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, 0);
        addPlsBody(wr, kKeyPro, "<dict/>");
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgDcan: {
        int32_t can = 0;
        const uint8_t *fds = nullptr; size_t fdsLen = 0;
        if (findPara(msg, msgLen, kKeyFds, &fds, &fdsLen)) {
            uint32_t fc = 0, fw = 0, fh = 0;
            if (parseFormatDesc(fds, fdsLen, &fc, &fw, &fh, nullptr, 0u, nullptr, nullptr)) {
                IOLockLock(mSessLock);
                VtpvSession *s = findSessionLocked(guestUUID);
                if (s && s->iris && s->codec == fc && s->width == fw && s->height == fh)
                    can = 1;
                IOLockUnlock(mSessLock);
            }
        }
        wr.begin(kMsgDcan, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyCan, can);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgDsta: {
        IOLockLock(mSessLock);
        VtpvSession *s = findSessionLocked(guestUUID);
        IOLockUnlock(mSessLock);
#if ELDEN_BUILD_MEDIA_DIAG
        const uint64_t requestUs = (s && s->startupDiag) ? nowUs() : 0u;
#endif
        int32_t err = kVTParameterErr;
        const uint8_t *fds = nullptr; size_t fdsLen = 0;
        if (s && findPara(msg, msgLen, kKeyFds, &fds, &fdsLen)) {
            uint8_t *extra = static_cast<uint8_t *>(IOMallocData(4096u));
            uint32_t fc = 0, fw = 0, fh = 0, extraLen = 0;
            uint8_t nalSz = 4u;
            if (extra &&
                parseFormatDesc(fds, fdsLen, &fc, &fw, &fh, extra, 4096u, &extraLen, &nalSz) &&
                (fc == kCodecAvc1 || fc == kCodecHvc1) && fw >= 64u && fh >= 64u) {
                /* Tear down any previous Iris handle on same UUID before re-opening */
                if (s->iris) {
                    EldenIrisDecSession *old = s->iris;
                    s->iris = nullptr;
                    elden_iris_dec_close(old);
                    dropAllOutstanding(s, false);
                }
                /* Evict idle sessions before opening so Iris's 4-session table never overflows. */
                evictIdleSessions(s);
                /* Populate callbacks imperatively (zero static __DATA pointer table!). */
                EldenIrisDecodeCallbacks cbs;
                cbs.alloc_output = vtpvCbAllocOutput;
                cbs.emit_frame = vtpvCbEmitFrame;
                cbs.discard_outputs = vtpvCbDiscardOutputs;
                cbs.drain_done = vtpvCbDrainDone;
                cbs.drop_frame = vtpvCbDropFrame;
                cbs.tick_timeouts = vtpvCbTickTimeouts;
                cbs.abort_waits = vtpvCbAbortWaits;

                __atomic_store_n(&s->irisAbort, 0u, __ATOMIC_RELEASE);
                EldenIrisDecSession *iris = nullptr;
#if ELDEN_BUILD_MEDIA_DIAG
                const uint64_t openBeginUs = s->startupDiag ? nowUs() : 0u;
#endif
                int rc = elden_iris_dec_open(fc, fw, fh, extra, extraLen, nalSz, &cbs, s, &iris);
#if ELDEN_BUILD_MEDIA_DIAG
                const uint64_t openDoneUs = openBeginUs ? nowUs() : 0u;
#endif
                if (rc == 0 && iris) {
                    IOLockLock(mSessLock);
                    s->codec = fc;
                    s->width = fw;
                    s->height = fh;
                    s->iris = iris;
                    s->lastInputUs = nowUs();
                    s->emittedCount = 0u;
                    s->syncReplyCount = 0u;
                    s->outstandingCount = 0u;
                    s->submittedCount = 0u;
#if ELDEN_BUILD_MEDIA_DIAG
                    s->diagSid = openBeginUs ? elden_iris_dec_diag_id(iris) : 0u;
                    s->diagInputs = 0u;
                    s->diagDbufs = 0u;
#endif
                    s->lastDemtRttUs = 0u;
                    s->demtSlowCount = 0u;
                    s->idleLogged = false;
                    IOLockUnlock(mSessLock);

                    /* Send mandatory H2G 'Dpba' BEFORE replying to 'dsta'!
                     * BytesPerRowAlignment=256 gives 1080p stride 2048 & portrait 1080 stride 1280 so
                     * p1_offset is both 4096-byte page aligned AND an exact stride multiple (zero-copy!). */
                    const uint32_t extBottom = ((fh + 31u) & ~31u) - fh;
                    char *pbaXml = reinterpret_cast<char *>(extra); /* reuse 4K heap buf */
                    formatNv12PbaXml(pbaXml, 1024u, fw, fh);
                    VtpvWriter pwr = { extra + 1024u, 2048u, 0u };
                    pwr.begin(kMsgDpba, 0u, guestUUID, 0u);
                    pwr.addPls(kKeyPba, pbaXml);
                    (void)enqueueH2G(extra + 1024u, (uint32_t)pwr.pos);
                    err = 0;
                    char cstr[5]; formatFourCC(fc, cstr);
                    IOLog("ELDEN-VTPV: 'dsta' OK proc=%s codec='%s' %ux%u extB=%u extra=%uB\n",
                          mProcName, cstr, fw, fh, extBottom, extraLen);
#if ELDEN_BUILD_MEDIA_DIAG
                    if (openBeginUs)
                        IOLog("ELDEN-VIDEO-START: phase=vt-start sid=%u atUs=%llu requestUs=%llu beginUs=%llu openDoneUs=%llu proc=%s codec=%s w=%u h=%u rc=0\n",
                              s->diagSid, (unsigned long long)nowUs(), (unsigned long long)requestUs, (unsigned long long)openBeginUs,
                              (unsigned long long)openDoneUs, mProcName, cstr, fw, fh);
#endif
                } else {
                    err = kVTCouldNotFindVideoDecoderErr;
                    IOLog("ELDEN-VTPV: 'dsta' iris open fail proc=%s %ux%u rc=%d\n", mProcName, fw, fh, rc);
#if ELDEN_BUILD_MEDIA_DIAG
                    if (openBeginUs)
                        IOLog("ELDEN-VIDEO-START: phase=vt-start sid=0 atUs=%llu requestUs=%llu beginUs=%llu openDoneUs=%llu proc=%s w=%u h=%u rc=%d\n",
                              (unsigned long long)nowUs(), (unsigned long long)requestUs, (unsigned long long)openBeginUs,
                              (unsigned long long)openDoneUs, mProcName, fw, fh, rc);
#endif
                }
            }
            if (extra) IOFreeData(extra, 4096u);
        }
        wr.begin(kMsgDsta, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, err);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgDfrm: {
        IOLockLock(mSessLock);
        VtpvSession *s = findSessionLocked(guestUUID);
        IOLockUnlock(mSessLock);
        uint64_t frameId = 0u;
        uint32_t decodeFlags = 0u;
        const uint8_t *sbf = nullptr;
        size_t sbfLen = 0u;
        const bool hasFrm = getParaS64(msg, msgLen, kKeyFrm, &frameId);
        const bool hasDfl = getParaU32(msg, msgLen, kKeyDfl, &decodeFlags);
        (void)findPara(msg, msgLen, kKeySbf, &sbf, &sbfLen);

        if (!s || !s->iris) {
            if (!(flags & kFlagHasMoreFrags)) {
                wr.begin(kMsgDfrm, kFlagH2GIsReply, guestUUID, replyId);
                wr.addS32(kKeyErr, kVTVideoDecoderBadDataErr);
                wr.addU32(kKeyInf, 2u);
                (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
            }
            return;
        }

        /* Fragment accumulation when HasMoreFragments (bit 4) is set or previously buffered */
        const uint8_t *fullSbf = sbf;
        size_t fullSbfLen = sbfLen;
        if ((flags & kFlagHasMoreFrags) || s->fragLen > 0u) {
            if (s->fragLen == 0u) {
                if (hasFrm) s->fragFrameId = frameId;
                if (hasDfl) s->fragDecodeFlags = decodeFlags;
            } else {
                if (!hasFrm) frameId = s->fragFrameId;
                if (!hasDfl) decodeFlags = s->fragDecodeFlags;
            }
            if (sbf && sbfLen > 0u) {
                const size_t need = s->fragLen + sbfLen;
                if (need <= kMaxFragBytes) {
                    if (need > s->fragCap) {
                        size_t ncap = need < 65536u ? 65536u : ((need + 65535u) & ~65535u);
                        if (ncap > kMaxFragBytes) ncap = kMaxFragBytes;
                        uint8_t *nb = static_cast<uint8_t *>(IOMallocData(ncap));
                        if (nb) {
                            if (s->fragBuf && s->fragLen) memcpy(nb, s->fragBuf, s->fragLen);
                            if (s->fragBuf) IOFreeData(s->fragBuf, s->fragCap);
                            s->fragBuf = nb;
                            s->fragCap = ncap;
                        }
                    }
                    if (s->fragBuf && need <= s->fragCap) {
                        memcpy(s->fragBuf + s->fragLen, sbf, sbfLen);
                        s->fragLen = need;
                    }
                }
            }
            if (flags & kFlagHasMoreFrags)
                return; /* Wait for final fragment before decoding & replying */
            fullSbf = s->fragBuf;
            fullSbfLen = s->fragLen;
        }

        const uint8_t *sdat = nullptr;
        uint32_t sdatLen = 0u;
        int32_t err = 0;
        const bool isAsync = (decodeFlags & 1u) != 0u;
        uint32_t infoFlags = isAsync ? 1u : 0u;
        int decRc = -999;
        bool deferredReply = false;
        if (extractSdatFromSbuf(fullSbf, fullSbfLen, &sdat, &sdatLen) && sdat && sdatLen > 0u) {
            const uint64_t now = nowUs();
#if ELDEN_BUILD_MEDIA_DIAG
            uint32_t diagInput = 0u, diagSid = 0u, diagOutstanding = 0u;
#endif
            IOLockLock(mSessLock);
            s->lastInputUs = now;
            s->idleLogged = false;
            if (s->outstandingCount < kMaxOutstanding) {
                s->outstanding[s->outstandingCount++] = { frameId, now, !isAsync };
#if ELDEN_BUILD_MEDIA_DIAG
            }
            if (s->startupDiag && s->diagInputs < ELDEN_IRIS_STARTDIAG_FRAMES) {
                diagInput = ++s->diagInputs;
                diagSid = s->diagSid;
                diagOutstanding = s->outstandingCount;
#endif
            }
            const bool hold = (!isAsync) || (s->outstandingCount > kAsyncInFlight);
            if (hold && s->syncReplyCount < kMaxSyncReplies) {
                s->syncReplies[s->syncReplyCount++] = { frameId, replyId, isAsync };
                deferredReply = true;
            }
            IOLockUnlock(mSessLock);

            decRc = elden_iris_dec_decode(s->iris, frameId, decodeFlags, sdat, sdatLen, &infoFlags);
#if ELDEN_BUILD_MEDIA_DIAG
            if (diagInput && (diagInput <= 8u || diagInput % 16u == 0u || decRc != 0))
                IOLog("ELDEN-VIDEO-START: phase=vt-input sid=%u atUs=%llu doneUs=%llu ordinal=%u frame=%llu rc=%d flags=%u outstanding=%u held=%u\n",
                      diagSid, (unsigned long long)now, (unsigned long long)nowUs(), diagInput,
                      (unsigned long long)frameId, decRc, decodeFlags, diagOutstanding, deferredReply ? 1u : 0u);
#endif
            if (decRc == 0) {
                IOLockLock(mSessLock);
                s->submittedCount++;
                IOLockUnlock(mSessLock);
            }
            if (decRc != 0) {
                /* Undo deferred tracking since frame was not queued into Iris. */
                IOLockLock(mSessLock);
                for (uint32_t i = 0; i < s->outstandingCount; ++i) {
                    if (s->outstanding[i].frameId == frameId) {
                        s->outstanding[i] = s->outstanding[--s->outstandingCount];
                        break;
                    }
                }
                if (deferredReply) {
                    for (uint32_t i = 0; i < s->syncReplyCount; ++i) {
                        if (s->syncReplies[i].replyId == replyId) {
                            s->syncReplies[i] = s->syncReplies[--s->syncReplyCount];
                            break;
                        }
                    }
                    deferredReply = false;
                }
                IOLockUnlock(mSessLock);

                if (decRc == -28) {
                    /* Backpressure safety net: hand over as dropped instead of fatal -12909. */
                    handOverDropped(s, frameId, !isAsync, false);
                    err = 0;
                    infoFlags = isAsync ? 1u : 0u;
                } else {
                    err = kVTVideoDecoderBadDataErr;
                    infoFlags = (isAsync ? 1u : 0u) | 2u;
                }
            }
        } else {
            err = kVTVideoDecoderBadDataErr;
            if (fullSbf && fullSbfLen >= 16u) {
                char a0[5], a1[5];
                formatFourCC(rdBe32(fullSbf + 4u), a0);
                formatFourCC(rdBe32(fullSbf + 12u), a1);
                IOLog("ELDEN-VTPV: 'dfrm' extractSdat FAIL sbfLen=%zu a0='%s'(%u) a1='%s'(%u)\n",
                      fullSbfLen, a0, rdBe32(fullSbf), a1, rdBe32(fullSbf + 8u));
            } else {
                IOLog("ELDEN-VTPV: 'dfrm' no ',sbf' (sbfLen=%zu msgLen=%zu)\n", fullSbfLen, msgLen);
            }
        }
        if (err != 0 || frameId <= 4u) {
            IOLog("ELDEN-VTPV: 'dfrm' frm=%llu dfl=0x%x sbf=%zu sdat=%u rc=%d err=%d inf=0x%x hold=%u\n",
                  (unsigned long long)frameId, decodeFlags, fullSbfLen, sdatLen, decRc, err, infoFlags,
                  deferredReply ? 1u : 0u);
        }
        s->fragLen = 0u;

        if (deferredReply)
            return;

        wr.begin(kMsgDfrm, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, err);
        wr.addU32(kKeyInf, infoFlags);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgDfin: {
        IOLockLock(mSessLock);
        VtpvSession *s = findSessionLocked(guestUUID);
        EldenIrisDecSession *iris = s ? s->iris : nullptr;
        IOLockUnlock(mSessLock);
        if (iris && elden_iris_dec_drain(iris, replyId) == 0) {
            /* Deferred to irisSessionWorker so sel3 returns immediately (zero G2H lock deadlock). */
            return;
        }
        wr.begin(kMsgDfin, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, 0);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgDinv: {
        IOLockLock(mSessLock);
        VtpvSession *s = findSessionLocked(guestUUID);
        IOLockUnlock(mSessLock);
        if (s) closeAndFreeSession(s);
        wr.begin(kMsgDinv, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, 0);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    /* ---------- Hardware Video Encoder Protocol ('+enc'..'einv') ---------- */
    case kMsgAddEnc: {
        int32_t codec = 0;
        (void)getParaS32(msg, msgLen, kKeyCod, &codec);
        const uint32_t ucodec = static_cast<uint32_t>(codec);
        int32_t err = 0;
        if (!elden_iris_encode_available() || (ucodec != kCodecAvc1 && ucodec != kCodecHvc1)) {
            err = kVTCouldNotFindVideoEncoderErr;
        } else {
#if ELDEN_BUILD_MEDIA_DIAG
            const bool coverDiag = coverDiagEnabled();
#endif
            IOLockLock(mSessLock);
            VtpvEncSession *es = allocEncSessionLocked(guestUUID);
            if (es) {
                memset(es, 0, sizeof(*es));
                es->inUse = true;
#if ELDEN_BUILD_MEDIA_DIAG
                es->coverDiag = coverDiag;
#endif
                es->uc = this;
                es->workerExited = true;
                memcpy(es->guestUUID, guestUUID, 16u);
                es->codecFourcc = ucodec;
                es->cfg.codec = (ucodec == kCodecHvc1)
                    ? ELDEN_IRIS_ENC_CODEC_HEVC : ELDEN_IRIS_ENC_CODEC_H264;
                es->cfg.fpsNum = 30u;
                es->cfg.fpsDen = 1u;
                es->cfg.bitrate = 4000000u;
                es->cfg.gopFrames = 60u;
                es->cfg.profile = (ucodec == kCodecHvc1)
                    ? ELDEN_IRIS_ENC_HEVC_PROF_MAIN : ELDEN_IRIS_ENC_H264_PROF_HIGH;
                es->cfg.rcMode = ELDEN_IRIS_ENC_RC_VBR_CFR;
                es->cfg.colorPrimaries = 2u;
                es->cfg.transferFn = 2u;
                es->cfg.ycbcrMatrix = 2u;
            } else {
                err = kVTCouldNotFindVideoEncoderErr;
            }
            IOLockUnlock(mSessLock);
        }
        wr.begin(kMsgAddEnc, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, err);
        wr.addU32(kKeyVer, 6u);
        addPlsBody(wr, kKeyHin, "<dict/>");
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        char cstr[5]; formatFourCC(ucodec, cstr);
        IOLog("ELDEN-VTPV: '+enc' proc=%s codec='%s' err=%d\n", mProcName, cstr, err);
        return;
    }

    case kMsgEsup: {
        char supXml[768];
        static const char kEncSupKeys[] =
            "AverageBitRate\0ExpectedFrameRate\0MaxKeyFrameInterval\0"
            "MaxKeyFrameIntervalDuration\0ProfileLevel\0AllowFrameReordering\0"
            "RealTime\0ConstantBitRate\0DataRateLimits\0ColorPrimaries\0"
            "TransferFunction\0YCbCrMatrix\0UsingHardwareAcceleratedVideoEncoder\0";
        int n = snprintf(supXml, sizeof(supXml), "%s<dict>", kXmlHead);
        for (const char *p = kEncSupKeys; *p; p += strlen(p) + 1u)
            n += snprintf(supXml + n, sizeof(supXml) - (size_t)n, "<key>%s</key><dict/>", p);
        snprintf(supXml + n, sizeof(supXml) - (size_t)n, "</dict>%s", kXmlTail);
        wr.begin(kMsgEsup, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, 0);
        wr.addPls(kKeySup, supXml);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgEcop: {
        const uint8_t *kp = nullptr; size_t kl = 0u;
        char keyStr[96] = {};
        if (findPara(msg, msgLen, kKeyKey, &kp, &kl))
            (void)extractPlistString(kp, kl, keyStr, sizeof(keyStr));
        IOLockLock(mSessLock);
        VtpvEncSession *es = findEncSessionLocked(guestUUID);
        EldenIrisEncConfig cfg = {};
        if (es) cfg = es->cfg;
        IOLockUnlock(mSessLock);

        wr.begin(kMsgEcop, kFlagH2GIsReply, guestUUID, replyId);
        char valXml[160] = {};
        if (strcmp(keyStr, "UsingHardwareAcceleratedVideoEncoder") == 0) {
            wr.addS32(kKeyErr, 0);
            addPlsBody(wr, kKeyVal, "<true/>");
        } else if (strcmp(keyStr, "AllowFrameReordering") == 0) {
            wr.addS32(kKeyErr, 0);
            addPlsBody(wr, kKeyVal, "<false/>");
        } else if (es && strcmp(keyStr, "AverageBitRate") == 0) {
            snprintf(valXml, sizeof(valXml), "%s<integer>%u</integer>%s", kXmlHead, cfg.bitrate, kXmlTail);
            wr.addS32(kKeyErr, 0);
            wr.addPls(kKeyVal, valXml);
        } else if (es && strcmp(keyStr, "ExpectedFrameRate") == 0) {
            snprintf(valXml, sizeof(valXml), "%s<integer>%u</integer>%s", kXmlHead, cfg.fpsNum ? cfg.fpsNum : 30u, kXmlTail);
            wr.addS32(kKeyErr, 0);
            wr.addPls(kKeyVal, valXml);
        } else if (es && strcmp(keyStr, "MaxKeyFrameInterval") == 0) {
            snprintf(valXml, sizeof(valXml), "%s<integer>%u</integer>%s", kXmlHead, cfg.gopFrames ? cfg.gopFrames : 60u, kXmlTail);
            wr.addS32(kKeyErr, 0);
            wr.addPls(kKeyVal, valXml);
        } else if (es && strcmp(keyStr, "RealTime") == 0) {
            wr.addS32(kKeyErr, 0);
            addPlsBody(wr, kKeyVal, cfg.realTime ? "<true/>" : "<false/>");
        } else if (es && strcmp(keyStr, "ConstantBitRate") == 0) {
            const bool cbr = (cfg.rcMode == ELDEN_IRIS_ENC_RC_CBR_CFR ||
                              cfg.rcMode == ELDEN_IRIS_ENC_RC_CBR_VFR);
            wr.addS32(kKeyErr, 0);
            addPlsBody(wr, kKeyVal, cbr ? "<true/>" : "<false/>");
        } else {
            wr.addS32(kKeyErr, kVTPropertyNotSupportedErr);
        }
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgEset: {
        const uint8_t *kp = nullptr, *vp = nullptr;
        size_t kl = 0u, vl = 0u;
        char keyStr[96] = {};
        if (findPara(msg, msgLen, kKeyKey, &kp, &kl))
            (void)extractPlistString(kp, kl, keyStr, sizeof(keyStr));
        (void)findPara(msg, msgLen, kKeyVal, &vp, &vl);

        int32_t err = kVTPropertyNotSupportedErr;
        uint32_t dynParam = 0u;
        uint64_t dynVal = 0u;
        EldenIrisEncSession *iris = nullptr;
        IOLockLock(mSessLock);
        VtpvEncSession *es = findEncSessionLocked(guestUUID);
        if (es) {
            err = applyEncPropPlist(es, keyStr, vp, vl, &dynParam, &dynVal);
            iris = es->iris;
        }
        IOLockUnlock(mSessLock);

        if (err == 0 && iris && dynParam != 0u)
            (void)elden_iris_encode_set_param(iris, dynParam, dynVal);

        wr.begin(kMsgEset, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, err);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgEmul: {
        const uint8_t *pro = nullptr;
        size_t proLen = 0u;
        if (findPara(msg, msgLen, kKeyPro, &pro, &proLen) && pro && proLen > 0u) {
            uint32_t dynParams[8] = {};
            uint64_t dynVals[8] = {};
            uint32_t dynCnt = 0u;
            EldenIrisEncSession *iris = nullptr;

            IOLockLock(mSessLock);
            VtpvEncSession *es = findEncSessionLocked(guestUUID);
            if (es) {
                iris = es->iris;
                BplistView bp;
                if (bp.init(pro, proLen)) {
                    uint64_t off = 0u;
                    if (bp.objOff(bp.topObj, &off) && (bp.buf[off] & 0xf0u) == 0xd0u) {
                        uint64_t cnt = 0u, pos = 0u;
                        if (bp.readCount(off, bp.buf[off], &cnt, &pos) &&
                            cnt <= (bp.offTbl - pos) / (2u * bp.refSize)) {
                            char kbuf[96], sbuf[96];
                            for (uint64_t i = 0u; i < cnt && i < 64u; ++i) {
                                const uint64_t kr = bp.readUIntBE(pos + i * bp.refSize, bp.refSize);
                                const uint64_t vr = bp.readUIntBE(pos + (cnt + i) * bp.refSize, bp.refSize);
                                if (!bp.getString(kr, kbuf, sizeof(kbuf))) continue;
                                int64_t iv = 0, p0 = 0, p1 = 0;
                                bool bv = false;
                                sbuf[0] = '\0';
                                const bool hi = bp.getInt64(vr, &iv);
                                const bool hb = bp.getBool(vr, &bv);
                                const bool hp = bp.getPairI64(vr, &p0, &p1);
                                (void)bp.getString(vr, sbuf, sizeof(sbuf));
                                uint32_t dp = 0u; uint64_t dv = 0u;
                                (void)applyEncPropParsed(es, kbuf, hi, iv, hb, bv, sbuf, hp, p0, p1, &dp, &dv);
                                if (dp && dynCnt < 8u) { dynParams[dynCnt] = dp; dynVals[dynCnt++] = dv; }
                            }
                        }
                    }
                } else {
                    const char *s = reinterpret_cast<const char *>(pro);
                    for (size_t i = 0u; i + 11u < proLen; ++i) {
                        if (memcmp(s + i, "<key>", 5) != 0) continue;
                        size_t ks = i + 5u, ke = ks;
                        while (ke < proLen && s[ke] != '<') ++ke;
                        if (ke + 6u > proLen || memcmp(s + ke, "</key>", 6) != 0) continue;
                        char kbuf[96];
                        size_t kl = ke - ks;
                        if (kl >= sizeof(kbuf)) kl = sizeof(kbuf) - 1u;
                        memcpy(kbuf, s + ks, kl);
                        kbuf[kl] = '\0';
                        size_t vs = ke + 6u;
                        size_t ve = vs;
                        while (ve + 5u < proLen && memcmp(s + ve, "<key>", 5) != 0 &&
                               memcmp(s + ve, "</dict>", 7) != 0) ++ve;
                        uint32_t dp = 0u; uint64_t dv = 0u;
                        (void)applyEncPropPlist(es, kbuf, pro + vs, ve - vs, &dp, &dv);
                        if (dp && dynCnt < 8u) { dynParams[dynCnt] = dp; dynVals[dynCnt++] = dv; }
                        i = ve > 0u ? ve - 1u : ve;
                    }
                }
            }
            IOLockUnlock(mSessLock);

            for (uint32_t i = 0u; iris && i < dynCnt; ++i)
                (void)elden_iris_encode_set_param(iris, dynParams[i], dynVals[i]);
        }
        wr.begin(kMsgEmul, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, 0);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgEsav: {
        wr.begin(kMsgEsav, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, 0);
        addPlsBody(wr, kKeyPro, "<dict/>");
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgEsta: {
        uint32_t fw = 0u, fh = 0u;
        int32_t err = kVTParameterErr;
        const bool gotWxh = getParaWxh(msg, msgLen, kKeyVdi, &fw, &fh);
        if (gotWxh && vtpvDimsValid(fw, fh)) {
            bool found = false;
            IOLockLock(mSessLock);
            VtpvEncSession *es = findEncSessionLocked(guestUUID);
            if (es) {
                es->cfg.width = fw;
                es->cfg.height = fh;
                found = true;
            }
            IOLockUnlock(mSessLock);

            if (found) {
                /* Send fire-and-forget H2G 'Epba' BEFORE replying to 'esta' (matches 'Dpba' and
                 * avoids deadlocking on guest's sel3 os_unfair_lock!). */
                char *pbaXml = static_cast<char *>(IOMallocData(1024u));
                uint8_t *pktBuf = static_cast<uint8_t *>(IOMallocData(2048u));
                if (pbaXml && pktBuf) {
                    const uint32_t extBottom = ((fh + 31u) & ~31u) - fh;
                    formatNv12PbaXml(pbaXml, 1024u, fw, fh);
                    VtpvWriter pwr = { pktBuf, 2048u, 0u };
                    pwr.begin(kMsgEpba, 0u, guestUUID, 0u);
                    pwr.addPls(kKeyPba, pbaXml);
                    (void)enqueueH2G(pktBuf, static_cast<uint32_t>(pwr.pos));
                    err = 0;
                    IOLog("ELDEN-VTPV: 'esta' OK proc=%s %ux%u extB=%u\n",
                          mProcName, fw, fh, extBottom);
                } else {
                    err = kVTVideoEncoderMalfunctionErr;
                }
                if (pktBuf) IOFreeData(pktBuf, 2048u);
                if (pbaXml) IOFreeData(pbaXml, 1024u);
            }
        }
        if (err != 0) {
            const uint32_t n = ++mEstaFailCount;
            if (n <= 8u || (n & (n - 1u)) == 0u) {
                IOLog("ELDEN-VTPV: 'esta' FAIL proc=%s ok=%u %ux%u err=%d n=%u\n",
                      mProcName, gotWxh ? 1u : 0u, fw, fh, err, n);
            }
        }
        wr.begin(kMsgEsta, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, err);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgEpfr: {
        IOLockLock(mSessLock);
        VtpvEncSession *es = findEncSessionLocked(guestUUID);
        IOLockUnlock(mSessLock);
        const int32_t err = (es && ensureEncIrisOpen(es)) ? 0 : kVTCouldNotFindVideoEncoderErr;
        wr.begin(kMsgEpfr, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, err);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgEfrm: {
        uint64_t frameId = 0u;
        EldenIrisCmTime pts = { 0, 1000000000, 1u, 0 };
        EldenIrisCmTime dur = { 33333333, 1000000000, 1u, 0 };
        (void)getParaS64(msg, msgLen, kKeyFrm, &frameId);
        (void)getParaCmTime(msg, msgLen, kKeyPts, &pts);
        (void)getParaCmTime(msg, msgLen, kKeyDur, &dur);

        bool forceKey = false;
        const uint8_t *fpr = nullptr; size_t fprLen = 0u;
        uint32_t fprTyp = 0u;
        if (findPara(msg, msgLen, kKeyFpr, &fpr, &fprLen, &fprTyp)) {
            /* Apple VideoToolbox kVTEncodeFrameOptionKey_ForceKeyFrame string value is
             * "EncoderForceKeyframe" (verified on iOS/macOS 27.x), with "ForceKeyFrame" fallback. */
            if (!extractPlistDictBool(fpr, fprLen, "EncoderForceKeyframe", &forceKey))
                (void)extractPlistDictBool(fpr, fprLen, "ForceKeyFrame", &forceKey);
        }

        const uint8_t *relUui = nullptr; size_t relUuiLen = 0u;
        if (!findPara(msg, msgLen, kKeyUui, &relUui, &relUuiLen) || relUuiLen < 16u)
            relUui = nullptr;

        IOLockLock(mSessLock);
        VtpvEncSession *es = findEncSessionLocked(guestUUID);
        IOLockUnlock(mSessLock);

        int32_t err = kVTVideoEncoderMalfunctionErr;
        uint32_t infoFlags = 0u;
        uint32_t subN = 0u, planes = 0u;
        uint64_t p0Str = 0u, p1Str = 0u, totB = 0u;
        if (es && ensureEncIrisOpen(es) && surf0 != 0u && mOwner) {
            OSObject *root = mOwner->getSurfaceRoot();
            OSObject *surf = root ? native_legacy_surface_lookup(root, surf0, mTask) : nullptr;
            IOMemoryDescriptor *mem = surf ? native_legacy_surface_descriptor(surf) : nullptr;
            if (surf && mem) {
                VtpvEncPending item = {};
                item.frameId = frameId;
                item.pts = pts;
                item.dur = dur;
                if (relUui) {
                    item.hasRelUui = true;
                    memcpy(item.relUui, relUui, 16u);
                }
                item.fin.surfaceId = surf0;
                item.fin.surface = surf; /* ownership transferred on enqueue */
                item.fin.memDesc = mem;
                item.fin.planes = native_legacy_surface_planes(surf);
                item.fin.p0Offset = native_legacy_surface_plane_offset(surf, 0u);
                item.fin.p0Stride = native_legacy_surface_plane_stride(surf, 0u);
                item.fin.p1Offset = (item.fin.planes >= 2u) ? native_legacy_surface_plane_offset(surf, 1u) : 0u;
                item.fin.p1Stride = (item.fin.planes >= 2u) ? native_legacy_surface_plane_stride(surf, 1u) : 0u;
                item.fin.totalBytes = mem->getLength();
                planes = item.fin.planes;
                p0Str = item.fin.p0Stride;
                p1Str = item.fin.p1Stride;
                totB = item.fin.totalBytes;
                if ((pts.flags & 1u) && pts.timescale > 0 && pts.value >= 0)
                    item.fin.ptsNs = (static_cast<uint64_t>(pts.value) * 1000000000ULL) /
                                     static_cast<uint64_t>(pts.timescale);
                else
                    item.fin.ptsNs = frameId * 33333333ULL;
                item.fin.forceKeyframe = forceKey ? 1u : 0u;

                bool queued = false;
                IOLockLock(mSessLock);
                if (es->inUse && !es->closing && es->workerStarted && es->pending &&
                    es->pendCount < kEncPendingCap) {
                    es->pending[es->pendTail] = item;
                    es->pendTail = (es->pendTail + 1u) % kEncPendingCap;
                    es->pendCount++;
                    subN = ++es->submittedCount;
                    thread_wakeup((event_t)&es->workerEv);
                    queued = true;
                }
                IOLockUnlock(mSessLock);

                if (queued) {
                    surf = nullptr; /* worker owns release */
                    err = 0;
                    infoFlags = 1u; /* kVTEncodeInfo_Asynchronous */
                }
            }
            if (surf) surf->release();
        }
        if (err != 0 || subN == 1u) {
            IOLog("ELDEN-VTPV: 'efrm' proc=%s f=%u surf=%u pl=%u str=%llu/%llu tot=%llu err=%d\n",
                  mProcName, subN, surf0, planes,
                  (unsigned long long)p0Str, (unsigned long long)p1Str,
                  (unsigned long long)totB, err);
        }

        wr.begin(kMsgEfrm, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, err);
        wr.addU32(kKeyInf, infoFlags);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgEcfr: {
        bool deferred = false;
        IOLockLock(mSessLock);
        VtpvEncSession *es = findEncSessionLocked(guestUUID);
        if (es && es->workerStarted && !es->closing && es->drainReplyCount < kMaxEncDrainReplies) {
            es->drainReplyIds[es->drainReplyCount++] = replyId;
            thread_wakeup((event_t)&es->workerEv);
            deferred = true;
        }
        IOLockUnlock(mSessLock);
        if (deferred) return;
        wr.begin(kMsgEcfr, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, 0);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgEinv: {
        IOLockLock(mSessLock);
        VtpvEncSession *es = findEncSessionLocked(guestUUID);
        IOLockUnlock(mSessLock);
        if (es) closeAndFreeEncSession(es);
        wr.begin(kMsgEinv, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, 0);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    case kMsgEsts:
    case kMsgDsts: {
        /* Iris VPU35 supports full-frame H.264/HEVC only; return stock Apple PV errno -12782
         * (kCMBaseObjectError_UnsupportedOperation) so VideoToolbox tile sessions cleanly fall
         * through to the next codec candidate (e.g. VCPHEVC.videocodec for HEIC tile snapshots). */
        static volatile uint32_t tileRefusals = 0u;
        const uint32_t n = __atomic_add_fetch(&tileRefusals, 1u, __ATOMIC_RELAXED);
        if (n <= 8u || (n & (n - 1u)) == 0u) {
            IOLog("ELDEN-VTPV: '%s' tile unsupported -> %d proc=%s n=%u\n",
                  (msgType == kMsgEsts) ? "ests" : "dsts",
                  kCMBaseObjectError_UnsupportedOperation, mProcName, n);
        }
        wr.begin(msgType, kFlagH2GIsReply, guestUUID, replyId);
        wr.addS32(kKeyErr, kCMBaseObjectError_UnsupportedOperation);
        (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        return;
    }

    default: {
        if (flags & kFlagG2HExpectsReply) {
            wr.begin(msgType, kFlagH2GIsReply, guestUUID, replyId);
            wr.addS32(kKeyErr, kVTCouldNotFindVideoDecoderErr);
            (void)enqueueH2G(replyBuf, (uint32_t)wr.pos);
        }
        return;
    }
    }
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::handleSendRaw(IOExternalMethodArguments *args)
{
    if (!args || args->scalarInputCount != 6 || args->scalarOutputCount < 1 || !mLock)
        return kIOReturnBadArgument;

    const uint64_t totalBytes = args->scalarInput[0];
    const uint32_t surf0 = static_cast<uint32_t>(args->scalarInput[1]);

    /* Fast Phase 0 path when Iris Phase 2 hardware decode is not active. */
    const bool hwReady = elden_iris_decode_ready();
    if (!hwReady) {
        uint8_t hdr[0x40] = {};
        IOLockLock(mLock);
        if (!mG2HBuf || totalBytes < 0x30u || totalBytes > mG2HSize) {
            IOLockUnlock(mLock);
            return kIOReturnBadArgument;
        }
        const void *kptr = mG2HBuf->getBytesNoCopy();
        const size_t cp = totalBytes < sizeof(hdr) ? (size_t)totalBytes : sizeof(hdr);
        if (kptr) memcpy(hdr, kptr, cp);
        else (void)mG2HBuf->readBytes(0, hdr, cp);
        IOLockUnlock(mLock);

        const uint32_t n = mOwner ? mOwner->nextSendCount() : 0u;
        if (n <= 12u || (n % 64u) == 0u) {
            char msgStr[5];
            formatFourCC(rdBe32(hdr + 8u), msgStr);
            IOLog("ELDEN-VTPV: sel3(phase0) #%u proc=%s bytes=%llu msg='%s'\n",
                  n, mProcName, (unsigned long long)totalBytes, msgStr);
        }
        args->scalarOutput[0] = static_cast<uint64_t>(static_cast<uint32_t>(kVTCouldNotFindVideoDecoderErr));
        args->scalarOutputCount = 1;
        return kIOReturnSuccess;
    }

    /* Phase 2: snapshot full G2H message out of mLock so H2G replies never deadlock! */
    uint8_t stackBuf[512];
    uint8_t *heapBuf = nullptr;
    uint8_t *msgBuf = stackBuf;
    if (totalBytes < 0x30u || totalBytes > kMaxFragBytes + 65536u)
        return kIOReturnBadArgument;
    if (totalBytes > sizeof(stackBuf)) {
        heapBuf = static_cast<uint8_t *>(IOMallocData((size_t)totalBytes));
        if (!heapBuf) return kIOReturnNoMemory;
        msgBuf = heapBuf;
    }

    IOLockLock(mLock);
    if (!mG2HBuf || totalBytes > mG2HSize) {
        IOLockUnlock(mLock);
        if (heapBuf) IOFreeData(heapBuf, (size_t)totalBytes);
        return kIOReturnBadArgument;
    }
    const void *kptr = mG2HBuf->getBytesNoCopy();
    if (kptr) {
        memcpy(msgBuf, kptr, (size_t)totalBytes);
    } else if (mG2HBuf->readBytes(0, msgBuf, (size_t)totalBytes) != (size_t)totalBytes) {
        IOLockUnlock(mLock);
        if (heapBuf) IOFreeData(heapBuf, (size_t)totalBytes);
        return kIOReturnNotReady;
    }
    IOLockUnlock(mLock);

    const uint32_t boxType = rdBe32(msgBuf + 4u);
    const uint32_t msgType = rdBe32(msgBuf + 8u);
    const uint32_t flags   = rdBe32(msgBuf + 12u);
    const uint64_t replyId = rdBe64(msgBuf + 32u);
    uint8_t guestUUID[16];
    memcpy(guestUUID, msgBuf + 16u, 16u);

    if (boxType != kBoxVtpv) {
        if (heapBuf) IOFreeData(heapBuf, (size_t)totalBytes);
        return kIOReturnBadArgument;
    }

    const uint32_t n = mOwner ? mOwner->nextSendCount() : 0u;
    if (n <= 24u || (n % 128u) == 0u) {
        char msgStr[5];
        formatFourCC(msgType, msgStr);
        IOLog("ELDEN-VTPV: sel3 #%u proc=%s bytes=%llu msg='%s' flags=0x%x surf0=%u\n",
              n, mProcName, (unsigned long long)totalBytes, msgStr, flags, surf0);
    }

    dispatchPhase2(msgBuf, (size_t)totalBytes, msgType, flags, guestUUID, replyId, surf0);

    if (heapBuf) IOFreeData(heapBuf, (size_t)totalBytes);
    args->scalarOutput[0] = 0u;
    args->scalarOutputCount = 1;
    return kIOReturnSuccess;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::externalMethod(
    uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    (void)dispatch;
    (void)target;
    (void)reference;
    switch (selector) {
    case 0: return handleUpdateBuffers(args);
    case 1:
    case 2: return handleUuid(selector, args);
    case 3: return handleSendRaw(args);
    case 4: return kIOReturnSuccess;
    default: return kIOReturnBadArgument;
    }
}

static AppleVideoToolboxParavirtualizationDriver *gPublishedVtpv = nullptr;

extern "C" bool elden_vtpv_publish(void)
{
    uint32_t enable = 1u;
    PE_parse_boot_argn("elden-vtpv", &enable, sizeof(enable));
    if (!enable)
        return true;
    if (__atomic_load_n(&gPublishedVtpv, __ATOMIC_ACQUIRE))
        return true;
    IOPlatformExpert *platform = IOService::getPlatform();
    if (!platform)
        return false;
    AppleVideoToolboxParavirtualizationDriver *drv =
        OSTypeAlloc(AppleVideoToolboxParavirtualizationDriver);
    if (!drv)
        return false;
    if (!drv->init() || !drv->attach(platform) || !drv->start(platform)) {
        drv->detach(platform);
        drv->release();
        return false;
    }
    __atomic_store_n(&gPublishedVtpv, drv, __ATOMIC_RELEASE);
    drv->release();
    return true;
}
