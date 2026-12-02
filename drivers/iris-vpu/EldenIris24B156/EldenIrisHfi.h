/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C HFI Gen2 queue table, non-coherent ring I/O, and SM8750 system init packets. */
#ifndef ELDEN_IRIS_HFI_H
#define ELDEN_IRIS_HFI_H

#include "EldenIrisRegs.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EldenIrisHfiOps {
    void *ctx;
    /* Barrier / cache maintenance for non-coherent UC_REGION rings (may be NULL if NC mapped). */
    void (*dcache_clean)(void *ctx, const void *addr, size_t len);
    void (*dcache_inval)(void *ctx, void *addr, size_t len);
    void (*mem_barrier)(void *ctx);
    void (*ring_doorbell)(void *ctx);
} EldenIrisHfiOps;

typedef struct EldenIrisHfiQueue {
    IrisHfiQueueHeader *qhdr;
    uint8_t            *ring;
    uint32_t            iova;
} EldenIrisHfiQueue;

typedef struct EldenIrisHfi {
    const EldenIrisHfiOps   *ops;
    uint8_t                 *uc_va;
    uint32_t                 uc_iova;
    IrisHfiQueueTableHeader *qtbl;
    uint8_t                 *sfr_va;
    EldenIrisHfiQueue        q[IRIS_HFI_NUM_QUEUES];
    uint32_t                 header_id;
    uint32_t                 packet_id;
} EldenIrisHfi;

typedef struct EldenIrisInitResp {
    uint8_t  init_done;
    uint8_t  init_ok;
    uint8_t  has_version;
    uint8_t  sys_error;
    uint32_t err_type;
    uint32_t err_flags;
    char     version[129];
} EldenIrisInitResp;

typedef struct EldenIrisSubcrParams {
    uint32_t bitstream_resolution;
    uint32_t crop_offsets[2];
    uint32_t bit_depth;
    uint32_t coded_frames;
    uint32_t fw_min_count;
    uint32_t pic_order_cnt;
    uint32_t profile;
    uint32_t level;
    uint32_t tier;
    uint32_t color_info;
    uint32_t film_grain;
    uint32_t super_block;
} EldenIrisSubcrParams;

#define ELDEN_IRIS_MSG_MAX_BUFS 16u

typedef struct EldenIrisSessEvents {
    uint32_t      session_id;
    uint8_t       sess_error;
    uint8_t       got_open;
    uint8_t       open_ok;
    uint8_t       got_start_in;
    uint8_t       got_start_out;
    uint8_t       start_ok;
    uint8_t       got_stop_in;
    uint8_t       got_stop_out;
    uint8_t       got_close;
    uint8_t       got_drain;
    uint8_t       got_drain_last;
    uint8_t       got_psc;
    uint8_t       got_opsc;
    uint8_t       got_psc_last;
    uint8_t       got_data_corrupt;
    uint8_t       got_no_output;
    uint32_t      err_type;
    uint32_t      err_flags;
    uint32_t      picture_type;
    uint32_t      num_bufs;
    uint32_t      buf_ports[ELDEN_IRIS_MSG_MAX_BUFS];
    IrisHfiBuffer bufs[ELDEN_IRIS_MSG_MAX_BUFS];
} EldenIrisSessEvents;

typedef struct EldenIrisVpuBufSizes {
    uint32_t bin;
    uint32_t comv;
    uint32_t non_comv;
    uint32_t line;
    uint32_t persist;
    uint32_t partial;
    uint32_t dpb;
    uint32_t dpb_10bit;
    uint32_t nv12_stride;
    uint32_t nv12_scan_y;
    uint32_t nv12_scan_uv;
    uint32_t nv12_size;
    uint32_t p010_stride;
    uint32_t p010_pixel_stride;
    uint32_t p010_scan_y;
    uint32_t p010_scan_uv;
    uint32_t p010_size;
} EldenIrisVpuBufSizes;

typedef enum EldenIrisPscAction {
    ELDEN_IRIS_PSC_REJECT_DIMS     = -22,
    ELDEN_IRIS_PSC_REJECT_BITDEPTH = -95,
    ELDEN_IRIS_PSC_FIRST_START     = 1,
    ELDEN_IRIS_PSC_RESUME_ONLY     = 2,
    ELDEN_IRIS_PSC_RECONFIG        = 3,
} EldenIrisPscAction;

typedef struct EldenIrisPscPlan {
    EldenIrisPscAction action;
    uint32_t coded_w;
    uint32_t coded_h;
    uint32_t disp_w;
    uint32_t disp_h;
    uint32_t fw_min;
    uint32_t dpb_count;
    uint8_t  is_10bit;
    uint8_t  notify_dpba;
} EldenIrisPscPlan;

/* Initialize QTBL (456 B header + 3 x 1 MiB rings) and SFR header word (0x1000) inside uc_va. */
int elden_iris_hfi_init(EldenIrisHfi *hfi, uint8_t *uc_va, uint32_t uc_iova,
                        uint64_t cookie, const EldenIrisHfiOps *ops);

/* Build HFI_CMD_INIT + 7 SM8750 UBWC 5.0 properties into buf (capacity >= 320 B). Returns bytes. */
uint32_t elden_iris_hfi_build_sys_init(EldenIrisHfi *hfi, void *buf, uint32_t cap);

/* Build HFI_PROP_IMAGE_VERSION GET_PROPERTY message into buf (capacity >= 64 B). Returns bytes. */
uint32_t elden_iris_hfi_build_image_version(EldenIrisHfi *hfi, void *buf, uint32_t cap);

/* Build HFI_PROP_INTRA_FRAME_POWER_COLLAPSE message into buf (capacity >= 68 B). Returns bytes. */
uint32_t elden_iris_hfi_build_intra_pc(EldenIrisHfi *hfi, uint32_t enable, void *buf, uint32_t cap);

/* Build HFI_CMD_POWER_COLLAPSE message into buf (capacity >= 64 B). Returns bytes. */
uint32_t elden_iris_hfi_build_sys_pc_prep(EldenIrisHfi *hfi, void *buf, uint32_t cap);

/* Phase 2 session command / property builders (return total packet bytes or 0 on error). */
uint32_t elden_iris_hfi_build_sess_open(EldenIrisHfi *hfi, uint32_t session_id, void *buf, uint32_t cap);
uint32_t elden_iris_hfi_build_sess_cmd(EldenIrisHfi *hfi, uint32_t session_id,
                                       uint32_t cmd, uint32_t flags, uint32_t port,
                                       uint32_t payload_info, const void *payload, uint32_t payload_bytes,
                                       void *buf, uint32_t cap);
uint32_t elden_iris_hfi_build_subscribe_psc(EldenIrisHfi *hfi, uint32_t session_id,
                                            uint32_t hfi_codec, uint32_t port,
                                            void *buf, uint32_t cap);
uint32_t elden_iris_hfi_build_subscribe_prop(EldenIrisHfi *hfi, uint32_t session_id,
                                             uint32_t hfi_codec, uint32_t port,
                                             void *buf, uint32_t cap);
uint32_t elden_iris_hfi_build_buffer(EldenIrisHfi *hfi, uint32_t session_id,
                                     uint32_t port, uint32_t pkt_flags,
                                     const IrisHfiBuffer *hb, void *buf, uint32_t cap);

/* Push packet onto CMDQ and ring CPU_IC_SOFTINT doorbell. Returns 0 or negative errno. */
int elden_iris_hfi_cmd_send(EldenIrisHfi *hfi, const void *pkt, uint32_t pkt_bytes);

/* Pop one packet from queue qid (IRIS_HFI_Q_MSG or IRIS_HFI_Q_DBG). Returns bytes (>0), 0 if empty, <0 on error. */
int elden_iris_hfi_queue_pop(EldenIrisHfi *hfi, uint32_t qid, void *out_buf, uint32_t cap);

/* Parse one MSGQ response message (IrisHfiHeader + N IrisHfiPackets) and update resp. */
void elden_iris_hfi_parse_msg(const void *msg_buf, uint32_t msg_bytes, EldenIrisInitResp *resp);

/* Parse one session MSGQ response in Linux priority order (errors -> info -> props -> cmds). */
void elden_iris_hfi_parse_sess_msg(const void *msg_buf, uint32_t msg_bytes,
                                   EldenIrisSubcrParams *subcr, EldenIrisSessEvents *ev);

/* Compute exact SM8750 VPU35 (num_vpp_pipes=4, split-mode OPB NV12/P010 + QC08C/QC10C DPB) buffer sizes.
 * elden_iris_vpu35_buf_sizes defaults to 8-bit, non-DRAP (backwards compatible). */
void elden_iris_vpu35_buf_sizes(uint32_t hfi_codec, uint32_t width, uint32_t height,
                                uint32_t fw_min_count, EldenIrisVpuBufSizes *out);
void elden_iris_vpu35_buf_sizes_ex(uint32_t hfi_codec, uint32_t width, uint32_t height,
                                   uint32_t fw_min_count, int is_10bit, int drap_enabled,
                                   EldenIrisVpuBufSizes *out);

/* Validate Iris VPU35 landscape & portrait 4K dimensions (w,h in [64..4096], w*h <= 4096*2304). */
int elden_iris_dims_valid(uint32_t width, uint32_t height);

/* Check whether a 2-plane IOSurface matches Iris linear NV12 (8-bit) or P010 (10-bit) zero-copy
 * alignment and ELDEN_IRIS_OUT_SLOT_SIZE (32 MiB) constraints. Returns 1 on match, 0 otherwise. */
int elden_iris_surface_matches_zc(uint32_t planes, uint64_t p0_offset, uint64_t p0_stride,
                                  uint64_t p1_offset, uint64_t p1_stride, uint64_t total_bytes,
                                  uint32_t width, uint32_t height, int is_10bit,
                                  uint32_t *out_stride, uint32_t *out_pixel_stride,
                                  uint32_t *out_scan_y, uint32_t *out_size);

/* Compute the PSC / mid-stream ABR transition plan from subscribed firmware parameters.
 * Returns plan->action (positive enum on accept, negative errno on reject). */
int elden_iris_psc_plan(uint32_t hfi_codec, const EldenIrisSubcrParams *sp,
                        uint32_t init_w, uint32_t init_h,
                        uint32_t cur_coded_w, uint32_t cur_coded_h,
                        uint32_t cur_disp_w, uint32_t cur_disp_h,
                        int cur_is_10bit, uint32_t cur_fw_min, uint32_t cur_dpb_count,
                        int output_started, uint32_t max_dpb_slots,
                        EldenIrisPscPlan *plan);

/* Parse ISO BMFF 'avcC' or 'hvcC' record into Annex-B extradata + nal_len_size (1..4).
 * Returns Annex-B bytes written (>0), or 0 on malformed/overflow. */
uint32_t elden_iris_parse_avcc(const uint8_t *avcc, uint32_t len,
                               uint8_t *out_annexb, uint32_t cap, uint8_t *out_nal_len_size);
uint32_t elden_iris_parse_hvcc(const uint8_t *hvcc, uint32_t len,
                               uint8_t *out_annexb, uint32_t cap, uint8_t *out_nal_len_size);

/* Inspect ISO BMFF 'hvcC' record to determine bit depth (8, 10, or 12 for >10-bit). */
uint8_t elden_iris_hvcc_bit_depth(const uint8_t *hvcc, uint32_t len);

/* Check whether an 'hvcC' configuration is hardware-supported by SM8750 Iris VPU35
 * (4:2:0 chroma, 8-bit Main or 10-bit Main10; rejects 12-bit and 4:2:2/4:4:4 cleanly). */
int elden_iris_hvcc_is_supported(const uint8_t *hvcc, uint32_t len, uint8_t *out_bit_depth);

/* Parse ISO BMFF 'vpcC' (FullBox v1 or raw 8-byte payload) -> profile (0..3) and bit depth (8/10/12).
 * Returns 1 on success, 0 on malformed/unsupported. */
int elden_iris_parse_vpcc(const uint8_t *vpcc, uint32_t len,
                          uint8_t *out_profile, uint8_t *out_bit_depth);

/* Parse ISO BMFF 'av1C' record -> profile, bit depth (8/10/12), and optional configOBUs.
 * Returns 1 on success, 0 on malformed/unsupported. */
int elden_iris_parse_av1c(const uint8_t *av1c, uint32_t len,
                          uint8_t *out_profile, uint8_t *out_bit_depth,
                          uint8_t *out_config_obus, uint32_t cap, uint32_t *out_obu_len);

/* Convert length-prefixed AVCC/HVCC sample into Annex-B (00 00 00 01 prefixed), or pass raw
 * VP9 frame / AV1 OBU payloads straight through (optionally prepending AV1 configOBUs).
 * Sets *out_is_idr if an IDR/IRAP/keyframe was observed. Returns bytes written or 0 on error. */
uint32_t elden_iris_nalu_to_annexb(uint32_t hfi_codec, uint8_t nal_len_size,
                                   const uint8_t *src, uint32_t src_len,
                                   const uint8_t *extradata, uint32_t extradata_len,
                                   int force_extradata, int prepend_on_idr,
                                   uint8_t *dst, uint32_t dst_cap, int *out_is_idr);

/* Format a DBGQ packet into printable ASCII string (returns length, 0 if empty). */
size_t elden_iris_hfi_format_dbg(const void *dbg_buf, uint32_t dbg_bytes,
                                 uint32_t *out_level, char *out_str, size_t out_cap);

/* Read null-terminated SFR failure string from SFR buffer (returns length). */
size_t elden_iris_hfi_read_sfr(EldenIrisHfi *hfi, char *out_str, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_IRIS_HFI_H */
