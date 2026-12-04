/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_ABI_H
#define NATIVE_ADRENO_ABI_H
#include <stdint.h>

/* Versioned kernel/user-client wire ABI for the native Adreno driver. This is
 * NOT the Metal, IOKit or Turnip ABI and it does not describe an ioctl. The
 * IOKit service will copy exactly these fixed-size records across its external
 * methods. All fields are little endian; both participants are ARM64. Every
 * array is inside one fixed record so a caller cannot pass a length that
 * disagrees with the storage. Unknown versions, methods and flags are refused
 * rather than ignored. */
enum {
    NativeAdrenoAbiVersion = 2,
    NativeAdrenoAbiMaxBuffers = 128,   /* a frame's IBs in one submission (Turnip splits a larger one) */
    NativeAdrenoAbiMaxBoBytesShift = 30, /* 1GiB per object (was 28: 256MiB) */
    NativeAdrenoMethodQuery = 1,
    NativeAdrenoMethodBoAlloc = 2,
    NativeAdrenoMethodBoMap = 3,
    NativeAdrenoMethodBoFree = 4,
    NativeAdrenoMethodSubmit = 5,
    NativeAdrenoMethodWaitFence = 6,
    NativeAdrenoMethodGetTimestamp = 7,
    NativeAdrenoMethodGetStatus = 8,
    NativeAdrenoMethodSetMetadata = 9,
    NativeAdrenoMethodGetMetadata = 10,
    NativeAdrenoMethodCreateQueue = 11,
    NativeAdrenoMethodCloseQueue = 12,
    NativeAdrenoMethodBoCpuMap = 13,
    NativeAdrenoMethodBoCpuUnmap = 14,
    NativeAdrenoMethodGetDeviceInfo = 15,
    NativeAdrenoMethodBoImport = 16,
    NativeAdrenoMethodSetPriority = 17,
    NativeAdrenoMethodNote = 18,
    NativeAdrenoMethodSyncCreate = 19,
    NativeAdrenoMethodSyncDestroy = 20,
    NativeAdrenoMethodSyncExport = 21,
    NativeAdrenoMethodSyncImport = 22,
    NativeAdrenoMethodSyncWait = 23,
    NativeAdrenoMethodSyncSignal = 24,
    NativeAdrenoMethodSubmitSync = 25,
    NativeAdrenoMethodBoAssociateSurface = 26,
    NativeAdrenoMethodSubmitSurface = 27,
    NativeAdrenoMethodBoImportSurface = 28,
    NativeAdrenoAbiMetadataBytes = 64,
    NativeAdrenoAbiMaxQueues = 8,
    NativeAdrenoAbiMaxSyncPoints = 16
};
struct NativeAdrenoAbiParams {
    uint32_t abi_version;
    uint32_t input_bits;          /* GPU VA bits below 2^input_bits */
    uint32_t output_bits;         /* physical address bits */
    uint32_t flags;               /* NativeAdrenoParams* mask or zero */
    uint64_t max_bo_bytes;
};
enum {
    NativeAdrenoParamsHostImport = 1,  /* BoImport pins the caller's own pages (an IOSurface's) as a BO */
    NativeAdrenoParamsOwnedCoherent = 2, /* BOs are cacheable for the CPU and mapped write-back inner-shareable for the GPU (IO coherence) */
    NativeAdrenoParamsMemoryPressure = 4,  /* now: the system could not give the last user BO its memory; give cached BOs back */
    NativeAdrenoParamsSurfaceAssociation = 8, /* BoAssociateSurface verifies and records the imported BO's IOSurfaceID */
    NativeAdrenoParamsSurfaceSubmit = 16,     /* SubmitSurface tracks KMD-internal IOSurfaceID fences */
    NativeAdrenoParamsSurfaceBatch = 32,      /* SubmitSurface accepts up to 16 IOSurface accesses per submit */
    NativeAdrenoParamsAsyncTimeline = 64,     /* SyncWait supports NativeAdrenoSyncWaitRingOrdered + RB1 priority inheritance */
    NativeAdrenoParamsStatusPage = 128,       /* clientMemoryForType(NativeAdrenoStatusPageType) maps RO fence/status page */
    NativeAdrenoParamsSurfaceImport = 256     /* BoImportSurface imports + associates a task-visible IOSurface in one call */
};
struct NativeAdrenoAbiBoAlloc {
    uint64_t bytes;               /* 4KiB multiple, <= max_bo_bytes */
    uint32_t align_log2;          /* 12..24 */
    uint32_t contiguous;          /* 1 requires one raw physical span */
};
struct NativeAdrenoAbiBoAllocReply {
    uint64_t handle;              /* opaque to userspace, nonzero */
};
/* Pins [address, address + bytes) of the CALLING task and makes it a BO (reply: NativeAdrenoAbiBoAllocReply). The pages stay wired
 * until BoFree; they keep the caller's own CPU mapping and cache mode, so the caller cleans its caches before GPU use and invalidates
 * them after GPU writes (the GPU maps them non-cacheable). An imported BO has no CPU-map token. */
struct NativeAdrenoAbiBoImport {
    uint64_t address;             /* 4KiB aligned */
    uint64_t bytes;               /* 4KiB multiple, <= max_bo_bytes */
};
struct NativeAdrenoAbiBoImportSurface {
    uint32_t surface_id;          /* IOSurface visible to the calling task */
    uint32_t reserved;            /* zero */
    uint64_t bytes;               /* 4KiB multiple, == IOSurface descriptor length */
};
#ifdef __cplusplus
static_assert(sizeof(NativeAdrenoAbiBoImportSurface) == 16, "NativeAdrenoAbiBoImportSurface wire size");
static_assert(__builtin_offsetof(NativeAdrenoAbiBoImportSurface, surface_id) == 0, "surface_id offset");
static_assert(__builtin_offsetof(NativeAdrenoAbiBoImportSurface, reserved) == 4, "reserved offset");
static_assert(__builtin_offsetof(NativeAdrenoAbiBoImportSurface, bytes) == 8, "bytes offset");
#endif
struct NativeAdrenoAbiBoAssociateSurface {
    uint64_t handle;              /* live task-imported BO */
    uint32_t surface_id;          /* IOSurface visible to the calling task */
    uint32_t reserved;            /* zero */
};
struct NativeAdrenoAbiBoMap {
    uint64_t handle;
    uint64_t iova;                /* 4KiB aligned, inside the mounted aperture */
    uint32_t permissions;         /* bit0 read, bit1 write; read required */
    uint32_t writeback;           /* 0 normal non-coherent, 1 WB/WA */
    uint32_t shareability;        /* 2 outer, 3 inner */
    uint32_t reserved;            /* zero */
};
struct NativeAdrenoAbiBoMapReply {
    uint64_t iova;
};
struct NativeAdrenoAbiBoFree {
    uint64_t handle;
};
struct NativeAdrenoAbiSubmitBuffer {
    uint64_t handle;
    uint64_t iova;
    uint64_t bytes;               /* 4-byte multiple, dword count = bytes/4 */
};
struct NativeAdrenoAbiSubmit {
    uint32_t buffer_count;        /* 1..NativeAdrenoAbiMaxBuffers */
    uint32_t reserved;            /* zero */
    uint64_t queue;               /* open queue; 0 is created by open() */
    uint64_t wait_fence;          /* zero or an earlier fence of this client */
    uint64_t wait_timeout_ns;     /* used only when wait_fence is nonzero */
    NativeAdrenoAbiSubmitBuffer buffers[NativeAdrenoAbiMaxBuffers];
};
struct NativeAdrenoAbiMetadata {
    uint64_t handle;              /* object identity */
    uint32_t bytes;               /* set: length; get: requested capacity */
    uint32_t reserved;            /* zero */
    char text[NativeAdrenoAbiMetadataBytes]; /* raw bytes, not NUL terminated */
};
struct NativeAdrenoAbiSubmitReply {
    uint64_t fence;               /* nonzero CP timestamp value */
};
struct NativeAdrenoAbiWaitFence {
    uint64_t fence;
    uint64_t timeout_ns;          /* 0 polls once */
};
struct NativeAdrenoAbiTimestamp {
    uint64_t ticks;               /* GPU always-on counter value */
};
struct NativeAdrenoAbiBoCpuMap {
    uint64_t handle;
};
struct NativeAdrenoAbiBoCpuMapReply {
    uint32_t token;               /* clientMemoryForType selector */
    uint32_t reserved;            /* zero */
    uint64_t bytes;               /* bytes the mapping covers */
};
struct NativeAdrenoAbiBoCpuUnmap {
    uint64_t handle;
    uint32_t token;               /* exactly the token returned by map */
    uint32_t reserved;            /* zero */
};
struct NativeAdrenoAbiPriority {
    uint32_t foreground;          /* 0..5, 3 refused */
    uint32_t background;          /* 0..5 */
};
enum { NativeAdrenoNoteWords = 30, NativeAdrenoNotePass = 1, NativeAdrenoNotePipeline = 2 };
struct NativeAdrenoAbiNote {
    uint32_t kind;
    uint32_t count;               /* words used, <= NativeAdrenoNoteWords */
    uint32_t words[NativeAdrenoNoteWords];
};
/* Kernel-backed timeline sync objects (methods 19..25, cross-process via IKOT_IOKIT_IDENT Mach port). */
enum {
    NativeAdrenoSyncWaitAny = 1,
    NativeAdrenoSyncWaitAvailable = 2,
    NativeAdrenoSyncWaitRingOrdered = 4,      /* met once completed OR promised on caller's target ring (no cross-ring hazard) */
    NativeAdrenoSubmitSyncNoWork = 1
};
struct NativeAdrenoAbiSyncCreate {
    uint64_t initial_value;
    uint32_t flags;
    uint32_t reserved;
};
struct NativeAdrenoAbiSyncHandle {
    uint64_t handle;
};
struct NativeAdrenoAbiSyncPort {
    uint32_t port_name;           /* mach_port_name_t */
    uint32_t reserved;
};
struct NativeAdrenoAbiSyncPoint {
    uint64_t handle;
    uint64_t value;
};
struct NativeAdrenoAbiSyncWait {
    uint32_t count;
    uint32_t flags;               /* NativeAdrenoSyncWait* */
    uint64_t timeout_ns;
    NativeAdrenoAbiSyncPoint points[NativeAdrenoAbiMaxSyncPoints];
};
struct NativeAdrenoAbiSyncWaitReply {
    uint32_t status;              /* 0 met, 1 timeout */
    uint32_t first;               /* WAIT_ANY: index met */
    uint64_t values[NativeAdrenoAbiMaxSyncPoints];
};
struct NativeAdrenoAbiSubmitSync {
    uint32_t signal_count;
    uint32_t flags;               /* NativeAdrenoSubmitSyncNoWork */
    NativeAdrenoAbiSyncPoint signals[NativeAdrenoAbiMaxSyncPoints];
    NativeAdrenoAbiSubmit submit;
};
enum {
    NativeAdrenoAbiSurfaceRead = 1,
    NativeAdrenoAbiSurfaceWrite = 2,
    NativeAdrenoAbiMaxSurfaceAccesses = 16
};
struct NativeAdrenoAbiSurfaceAccess {
    uint64_t handle;
    uint64_t offset;
    uint64_t bytes;
    uint32_t access;
    uint32_t reserved;
};
struct NativeAdrenoAbiSubmitSurface {
    NativeAdrenoAbiSubmitSync batch;
    NativeAdrenoAbiSurfaceAccess surface;
};
struct NativeAdrenoAbiSubmitSurfaceBatch {
    NativeAdrenoAbiSubmitSync batch;
    uint32_t access_count;
    uint32_t reserved;
    NativeAdrenoAbiSurfaceAccess accesses[NativeAdrenoAbiMaxSurfaceAccesses];
};
struct NativeAdrenoAbiQueue {
    uint64_t queue;               /* zero for create, an open id for close */
};
struct NativeAdrenoAbiQueueReply {
    uint64_t queue;               /* nonzero id of the created queue */
};
struct NativeAdrenoAbiStatus {
    uint64_t faults;              /* monotonic; change means context lost */
    uint64_t suspends;            /* monotonic suspend/reset count */
};
/* Shared read-only 4 KiB status & dual-ring fence page mapped via clientMemoryForType(NativeAdrenoStatusPageType).
 * Allows userspace lock-free fence completion polls and zero-trap status checks when no fault/recovery occurred. */
enum {
    NativeAdrenoStatusPageMagic = 0x41383353u, /* 'A83S' */
    NativeAdrenoStatusPageVersion = 1,
    NativeAdrenoStatusPageType = 0x53544154u   /* 'STAT' */
};
struct NativeAdrenoAbiStatusPage {
    uint32_t magic;               /* NativeAdrenoStatusPageMagic */
    uint32_t version;             /* NativeAdrenoStatusPageVersion */
    uint32_t rb0_completed;       /* latest completed RB0 31-bit seqno */
    uint32_t rb1_completed;       /* latest completed RB1 31-bit seqno */
    uint32_t fault_seq;           /* monotonic global fault sequence (triggers per-client GetStatus check) */
    uint32_t suspend_seq;         /* monotonic global suspend/recovery sequence */
    uint32_t device_lost;         /* 0 live, non-zero permanently lost */
    uint32_t flags;               /* reserved (0) */
};
/* Fixed facts of the mounted GPU that the Vulkan driver needs and cannot derive: all come from the board code, which takes
 * them from the pinned sources (a6xx catalog, UBWC config, the programmed UCHE ranges), never from a guess. */
enum {
    NativeAdrenoDeviceClientIova = 1,     /* flags: the client chooses BO addresses (BoMap iova) */
    NativeAdrenoDeviceCachedCoherent = 2  /* flags: unused until IO-coherent BO memory exists */
};
struct NativeAdrenoAbiDeviceInfo {
    uint32_t chip_id;             /* ADRENO_CHIPID, e.g. 0x43050a01 */
    uint32_t gmem_bytes;
    uint64_t gmem_base;           /* UCHE GMEM window start (GPU address) */
    uint64_t uche_trap_base;
    uint64_t va_start;            /* first GPU address the client may map */
    uint64_t va_size;
    uint32_t highest_bank_bit;
    uint32_t ubwc_swizzle;        /* bit0 level 1, bit1 level 2, bit2 level 3 */
    uint32_t macrotile_mode;      /* 0 four channel, 1 eight channel */
    uint32_t ubwc_version;        /* encoder version, 4 for UBWC 4.0 */
    uint32_t flags;
    uint32_t reserved;            /* zero */
};
#if defined(__cplusplus)
static_assert(sizeof(NativeAdrenoAbiDeviceInfo) == 64, "ABI device info layout");
static_assert(sizeof(NativeAdrenoAbiParams) == 24, "ABI params layout");
static_assert(sizeof(NativeAdrenoAbiBoAlloc) == 16, "ABI alloc layout");
static_assert(sizeof(NativeAdrenoAbiBoMap) == 32, "ABI map layout");
static_assert(sizeof(NativeAdrenoAbiBoImport) == 16, "ABI import layout");
static_assert(sizeof(NativeAdrenoAbiBoAssociateSurface) == 16, "ABI surface association layout");
static_assert(sizeof(NativeAdrenoAbiSubmitBuffer) == 24, "ABI buffer layout");
static_assert(sizeof(NativeAdrenoAbiSubmit) == 32 + 24 * NativeAdrenoAbiMaxBuffers, "ABI submit layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuMap) == 8, "ABI cpu map layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuMapReply) == 16, "ABI cpu map reply layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuUnmap) == 16, "ABI cpu unmap layout");
static_assert(sizeof(NativeAdrenoAbiQueue) == 8, "ABI queue layout");
static_assert(sizeof(NativeAdrenoAbiQueueReply) == 8, "ABI queue reply layout");
static_assert(sizeof(NativeAdrenoAbiMetadata) == 80, "ABI metadata layout");
static_assert(sizeof(NativeAdrenoAbiWaitFence) == 16, "ABI wait layout");
static_assert(sizeof(NativeAdrenoAbiTimestamp) == 8, "ABI timestamp layout");
static_assert(sizeof(NativeAdrenoAbiStatus) == 16, "ABI status layout");
static_assert(sizeof(NativeAdrenoAbiStatusPage) == 32, "ABI status page layout");
static_assert(sizeof(NativeAdrenoAbiPriority) == 8, "ABI priority layout");
static_assert(sizeof(NativeAdrenoAbiNote) == 128, "ABI note layout");
static_assert(sizeof(NativeAdrenoAbiSyncCreate) == 16, "ABI sync create layout");
static_assert(sizeof(NativeAdrenoAbiSyncHandle) == 8, "ABI sync handle layout");
static_assert(sizeof(NativeAdrenoAbiSyncPort) == 8, "ABI sync port layout");
static_assert(sizeof(NativeAdrenoAbiSyncPoint) == 16, "ABI sync point layout");
static_assert(sizeof(NativeAdrenoAbiSyncWait) == 272, "ABI sync wait layout");
static_assert(sizeof(NativeAdrenoAbiSyncWaitReply) == 136, "ABI sync wait reply layout");
static_assert(sizeof(NativeAdrenoAbiSubmitSync) == 3368, "ABI submit sync layout");
static_assert(sizeof(NativeAdrenoAbiSurfaceAccess) == 32, "ABI surface access layout");
static_assert(sizeof(NativeAdrenoAbiSubmitSurface) == 3400, "ABI submit surface layout");
static_assert(sizeof(NativeAdrenoAbiSubmitSurfaceBatch) == 3888, "ABI submit surface batch layout");
#endif
#endif
