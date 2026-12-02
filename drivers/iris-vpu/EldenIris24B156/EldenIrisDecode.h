/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean C bridge between AppleVideoToolboxParavirtualization (EldenVideoToolboxPV)
 * and SM8750 Iris VPU35 hardware decode engine (EldenIris24B156).
 * Zero static __DATA; zero weak_import pointers. */
#ifndef ELDEN_IRIS_DECODE_H
#define ELDEN_IRIS_DECODE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EldenIrisDecSession EldenIrisDecSession;

/* Output IOSurface geometry populated by VTPV's alloc_output ('Dbuf') callback. */
typedef struct EldenIrisOutputSurface {
    void     *surface;       /* Retained OSObject* (IOSurface*); released via emit/discard cb */
    void     *mem_desc;      /* IOMemoryDescriptor* from native_legacy_surface_descriptor */
    uint8_t   uuid[16];      /* 16-byte CFUUID token returned by guest 'Dbuf' reply */
    uint32_t  surface_id;    /* Guest IOSurfaceID */
    uint32_t  planes;        /* Expect 2 for NV12 ('420v'/'420f') */
    uint64_t  p0_offset;     /* Plane 0 byte offset */
    uint64_t  p0_stride;     /* Plane 0 bytes per row */
    uint64_t  p1_offset;     /* Plane 1 byte offset */
    uint64_t  p1_stride;     /* Plane 1 bytes per row */
    uint64_t  total_bytes;   /* IOMemoryDescriptor::getLength() */
} EldenIrisOutputSurface;

/* Callbacks provided by VTPV per session (populated imperatively on stack/heap, NOT static const). */
typedef struct EldenIrisDecodeCallbacks {
    int  (*alloc_output)(void *cb_ctx, uint64_t hint_frame_id, EldenIrisOutputSurface *out);
    void (*emit_frame)(void *cb_ctx, uint64_t frame_id, const uint8_t uuid[16],
                       int32_t err, uint32_t info_flags, void *surface);
    void (*discard_outputs)(void *cb_ctx, const uint8_t *uuids, uint32_t count, void **surfaces);
    void (*drain_done)(void *cb_ctx, uint64_t reply_id, int32_t err);
    void (*drop_frame)(void *cb_ctx, uint64_t frame_id);
    void (*tick_timeouts)(void *cb_ctx);
    /* Called by elden_iris_dec_close before it waits for the session worker: makes the worker's
     * in-flight and later guest round-trips (alloc_output / emit_frame) return immediately. */
    void (*abort_waits)(void *cb_ctx);
    /* Optional: called on mid-stream ABR resolution or bit-depth change (late PSC) BEFORE
     * allocating fresh guest IOSurfaces so VTPV can emit an updated H2G 'Dpba' dictionary. */
    void (*reconfigure_output)(void *cb_ctx, uint32_t disp_w, uint32_t disp_h, bool is_10bit);
} EldenIrisDecodeCallbacks;

/* Returns true iff boot-arg `iris >= 2`, Phase 1 HFI init succeeded, and dispatcher is live. */
bool elden_iris_decode_ready(void);

/* Lock-free active state check for S2Idle / dark-SS3 power management:
 * returns 1 while Iris VPU35 is powered or has an open/opening session, else 0. */
int elden_iris_is_active(void);

/* Multi-client RPMh MMCX / MM0 arbiters (Display=0x01, Iris=0x02, Camera=0x04 for MMCX;
 * Display=0x01, Camera=0x02 for MM0). */
int elden_mmcx_set_vote(uint32_t client_bit, uint32_t vlvl);
int elden_mm0_set_vote(uint32_t client_bit, int active);
int elden_disp_mm0_set(int active);

/* Open a hardware H.264 ('avc1'), HEVC ('hvc1', Main & Main10/P010), VP9 ('vp09'),
 * or AV1 ('av01') decode session and start input port.
 * For AVC/HEVC, `extradata` is Annex-B formatted [VPS/]SPS/PPS and `nal_len_size` is 1..4.
 * For VP9/AV1, `extradata` is optional (AV1 configOBUs) and `nal_len_size` is ignored.
 * Returns 0 on success or negative errno. */
int elden_iris_dec_open(uint32_t codec_fourcc, uint32_t width, uint32_t height,
                        const uint8_t *extradata, uint32_t extradata_len, uint8_t nal_len_size,
                        const EldenIrisDecodeCallbacks *cbs, void *cb_ctx,
                        EldenIrisDecSession **out_sess);

/* Update extradata (Annex-B) mid-stream if 'fdsc' changed SPS/PPS. */
int elden_iris_dec_update_extradata(EldenIrisDecSession *sess,
                                    const uint8_t *extradata, uint32_t extradata_len,
                                    uint8_t nal_len_size);

/* Submit one compressed AVCC/HVCC access unit for hardware decode.
 * decode_flags bit 0 = kVTDecodeFrame_EnableAsynchronousDecompression.
 * Sets *out_info_flags (0 for sync emitted, 1 for async queued, 2 for dropped).
 * Returns 0 on success or negative errno. */
int elden_iris_dec_decode(EldenIrisDecSession *sess, uint64_t frame_id, uint32_t decode_flags,
                          const uint8_t *avcc_data, uint32_t avcc_len, uint32_t *out_info_flags);

/* Drain all delayed/reordered frames in Iris DPB ('dfin') asynchronously without blocking sel3.
 * Returns 1 if nothing to drain (caller should reply immediately), 0 if deferred (cbs.drain_done
 * will be invoked once drain & all emit_frame callbacks finish), or negative errno. */
int elden_iris_dec_drain(EldenIrisDecSession *sess, uint64_t reply_id);

/* Stop & close Iris session, release CB8 mappings and discard any unused output surfaces. */
void elden_iris_dec_close(EldenIrisDecSession *sess);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_IRIS_DECODE_H */
