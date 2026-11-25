/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C SM8750 VPU35 HFIv2 encoder sizing, property packet builders, Annex-B -> AVCC/HVCC
 * converter, ISO 14496-15 avcC/hvcC box builders, Base64 + VTPV 'sbuf' atom serializer,
 * and 'Eemt' 16 KiB fragmentation state machine.
 * Compiled standalone with -Oz -mgeneral-regs-only; ZERO static __DATA. */
#ifndef ELDEN_IRIS_ENC_HFI_H
#define ELDEN_IRIS_ENC_HFI_H

#include "EldenIrisEncode.h"
#include "EldenIrisHfi.h"
#include "EldenIrisRegs.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* HFIv2 encoder defines (also added to EldenIrisRegs.h via 0001-iris-encoder-session.patch;
 * guarded here so EldenIrisEncHfi compiles cleanly in standalone host unit tests). */
#ifndef IRIS_HFI_CODEC_ENC_AVC
#define IRIS_HFI_CODEC_ENC_AVC            2u
#endif
#ifndef IRIS_HFI_CODEC_ENC_HEVC
#define IRIS_HFI_CODEC_ENC_HEVC           4u
#endif
#ifndef IRIS_HFI_BUF_ARP
#define IRIS_HFI_BUF_ARP                  0x09u
#endif
#ifndef IRIS_HFI_BUF_VPSS
#define IRIS_HFI_BUF_VPSS                 0x0du
#endif
#ifndef IRIS_HFI_PAYLOAD_Q16
#define IRIS_HFI_PAYLOAD_Q16              0x08u
#endif
#ifndef IRIS_HFI_PROP_PIPE
#define IRIS_HFI_PROP_PIPE                0x0300010bu
#endif
#ifndef IRIS_HFI_PROP_FRAME_RATE
#define IRIS_HFI_PROP_FRAME_RATE          0x0300010cu
#endif
#ifndef IRIS_HFI_PROP_RATE_CONTROL
#define IRIS_HFI_PROP_RATE_CONTROL        0x0300012au
#endif
#ifndef IRIS_HFI_PROP_TIME_DELTA_RC
#define IRIS_HFI_PROP_TIME_DELTA_RC       0x0300012bu
#endif
#ifndef IRIS_HFI_PROP_CONTENT_ADAPTIVE_CODING
#define IRIS_HFI_PROP_CONTENT_ADAPTIVE_CODING 0x0300012cu
#endif
#ifndef IRIS_HFI_PROP_BITRATE_BOOST
#define IRIS_HFI_PROP_BITRATE_BOOST       0x0300012du
#endif
#ifndef IRIS_HFI_PROP_QP_PACKED
#define IRIS_HFI_PROP_QP_PACKED           0x0300012eu
#endif
#ifndef IRIS_HFI_PROP_MIN_QP_PACKED
#define IRIS_HFI_PROP_MIN_QP_PACKED       0x0300012fu
#endif
#ifndef IRIS_HFI_PROP_MAX_QP_PACKED
#define IRIS_HFI_PROP_MAX_QP_PACKED       0x03000130u
#endif
#ifndef IRIS_HFI_PROP_TOTAL_BITRATE
#define IRIS_HFI_PROP_TOTAL_BITRATE       0x0300013bu
#endif
#ifndef IRIS_HFI_PROP_REQ_SYNC_FRAME
#define IRIS_HFI_PROP_REQ_SYNC_FRAME      0x03000145u
#endif
#ifndef IRIS_HFI_PROP_MAX_GOP_FRAMES
#define IRIS_HFI_PROP_MAX_GOP_FRAMES      0x03000146u
#endif
#ifndef IRIS_HFI_PROP_MAX_B_FRAMES
#define IRIS_HFI_PROP_MAX_B_FRAMES        0x03000147u
#endif
#ifndef IRIS_HFI_PROP_SEQ_HEADER_MODE
#define IRIS_HFI_PROP_SEQ_HEADER_MODE     0x03000149u
#endif
#ifndef IRIS_HFI_PROP_VBV_DELAY
#define IRIS_HFI_PROP_VBV_DELAY           0x03000176u
#endif
#ifndef IRIS_HFI_PROP_RAW_RESOLUTION
#define IRIS_HFI_PROP_RAW_RESOLUTION      0x03000178u
#endif
#ifndef IRIS_HFI_PROP_TOTAL_PEAK_BITRATE
#define IRIS_HFI_PROP_TOTAL_PEAK_BITRATE  0x0300017cu
#endif
#ifndef IRIS_HFI_PROP_MAINTAIN_MIN_QUALITY
#define IRIS_HFI_PROP_MAINTAIN_MIN_QUALITY 0x0300017du
#endif

/* HFIv2 encoder property enum values */
#define IRIS_HFI_STAGE_1                  1u
#define IRIS_HFI_STAGE_2                  2u
#define IRIS_HFI_SEQ_HDR_SEPARATE         1u
#define IRIS_HFI_SEQ_HDR_JOINED_1ST       2u
#define IRIS_HFI_SEQ_HDR_PREFIX_WITH_SYNC 4u
#define IRIS_HFI_SYNC_FRAME_NO_SEQ_HDR    1u
#define IRIS_HFI_SYNC_FRAME_WITH_SEQ_HDR  2u
#define IRIS_HFI_ENC_COMV_COUNT           4u
#define IRIS_HFI_ENC_HOST_MAX_COUNT       64u
#define IRIS_HFI_ENC_BITSTREAM_COUNT      4u
#define IRIS_HFI_ENC_ARP_BYTES            204800u

/* VTPV 'Eemt' 16 KiB framing constants */
#define ELDEN_IRIS_VTPV_HDR_BYTES         0x30u
#define ELDEN_IRIS_EEMT_MAX_ENTRY         0x4000u
#define ELDEN_IRIS_EEMT_CHUNK_LIMIT       0x3f80u
#define ELDEN_IRIS_VTPV_FLAG_H2G_REPLY    0x02u
#define ELDEN_IRIS_VTPV_FLAG_MORE_FRAGS   0x10u

typedef struct EldenIrisEncBufSizes {
    uint32_t coded_w;         /* Alignment-padded width (16 H.264 / 32 HEVC) */
    uint32_t coded_h;         /* Alignment-padded height (16 H.264 / 32 HEVC) */
    uint32_t arp;             /* HFI_BUFFER_ARP (PORT_NONE, 204800 B) */
    uint32_t bin;             /* HFI_BUFFER_BIN (PORT_BITSTREAM) */
    uint32_t comv;            /* HFI_BUFFER_COMV (PORT_BITSTREAM) */
    uint32_t non_comv;        /* HFI_BUFFER_NON_COMV (PORT_BITSTREAM) */
    uint32_t line;            /* HFI_BUFFER_LINE (PORT_BITSTREAM, VPU33 VPSS formula) */
    uint32_t dpb;             /* HFI_BUFFER_DPB / SCRATCH_2 (PORT_BITSTREAM, 8-bit UBWC recon) */
    uint32_t bitstream;       /* Per-slot output HFI_BUFFER_BITSTREAM size */
    uint32_t bitstream_count; /* Output bitstream pool count (4) */
    uint32_t nv12_stride;     /* ALIGN(width, 128) */
    uint32_t nv12_scan_y;     /* ALIGN(height, 32) */
    uint32_t nv12_scan_uv;    /* nv12_scan_y / 2 */
    uint32_t nv12_size;       /* ALIGN(stride * (scan_y + scan_uv), 4096) */
} EldenIrisEncBufSizes;

typedef struct EldenIrisEncNaluInfo {
    uint32_t avcc_len;   /* Output AVCC/HVCC payload length (parameter sets stripped) */
    uint32_t nal_count;  /* Total NALUs scanned in input */
    uint8_t  is_keyframe;/* 1 if IDR (H.264 type 5) or IRAP IDR/CRA (HEVC types 19/20/21) */
    uint8_t  has_vps;
    uint8_t  has_sps;
    uint8_t  has_pps;
    uint32_t vps_off;    /* Offset of VPS NALU bytes (past start code) inside src */
    uint32_t vps_len;
    uint32_t sps_off;    /* Offset of SPS NALU bytes (past start code) inside src */
    uint32_t sps_len;
    uint32_t pps_off;    /* Offset of PPS NALU bytes (past start code) inside src */
    uint32_t pps_len;
} EldenIrisEncNaluInfo;

typedef struct EldenIrisCmTime {
    int64_t  value;
    int32_t  timescale;
    uint32_t flags;
    int64_t  epoch;
} EldenIrisCmTime;

typedef struct EldenIrisSampleTiming {
    EldenIrisCmTime duration;
    EldenIrisCmTime pts;
    EldenIrisCmTime dts;
} EldenIrisSampleTiming;

typedef struct EldenIrisSbufParams {
    uint32_t              codec;        /* ELDEN_IRIS_ENC_CODEC_H264 or _HEVC */
    uint32_t              width;
    uint32_t              height;
    uint8_t               include_fdsc; /* 1 on first frame / parameter-set change */
    uint8_t               is_keyframe;  /* 1 = sync frame, 0 = emit 'sary' NotSync=true */
    const uint8_t        *config_box;   /* ISO 14496-15 avcC or hvcC box payload */
    uint32_t              config_len;
    const uint8_t        *sdat;         /* 4-byte-BE length-prefixed AVCC/HVCC NALUs */
    uint32_t              sdat_len;
    EldenIrisSampleTiming timing;       /* 72-byte LE CMSampleTimingInfo */
} EldenIrisSbufParams;

typedef struct EldenIrisEemtChunker {
    uint8_t        guest_uuid[16];
    uint64_t       frame_id;
    int32_t        err;
    uint32_t       encode_info_flags;
    uint8_t        has_release_uuid;
    uint8_t        release_uuid[16];
    const uint8_t *sbuf;
    uint32_t       sbuf_len;
    uint32_t       offset;
    uint32_t       chunk_idx;
    uint8_t        done;
} EldenIrisEemtChunker;

/* 1. Exact SM8750 VPU35 (num_vpp_pipe=4, iris_vpu33_buf_size) encoder buffer sizing.
 *    Returns 0 on success, -22 on invalid parameters. */
int elden_iris_vpu35_enc_buf_sizes(uint32_t hfi_codec, uint32_t width, uint32_t height,
                                   uint32_t stage, uint32_t rc_mode,
                                   EldenIrisEncBufSizes *out);

/* 2. Pack HFI_PROP_SIGNAL_COLOR_INFO 32-bit word (matches Linux iris_hfi_gen2_set_colorspace). */
uint32_t elden_iris_enc_pack_color_info(uint32_t primaries, uint32_t transfer,
                                        uint32_t matrix, uint8_t full_range);

/* Auto-select HFI stage (STAGE_1 for CBR, STAGE_2 for VBR/other) and default HFI level. */
uint32_t elden_iris_enc_select_stage(uint32_t rc_mode);
uint32_t elden_iris_enc_default_level(uint32_t codec, uint32_t width, uint32_t height,
                                      uint32_t fps_num, uint32_t fps_den);
uint32_t elden_iris_enc_fps_q16(uint32_t fps_num, uint32_t fps_den);

/* 3. HFIv2 encoder property packet builders (return packet bytes written, or 0 on error).
 *    Each builder writes a complete IrisHfiHeader + N IrisHfiPackets into buf[0..cap-1]. */
uint32_t elden_iris_enc_hfi_build_port_none(EldenIrisHfi *hfi, uint32_t session_id,
                                            const EldenIrisEncConfig *cfg,
                                            void *buf, uint32_t cap);

uint32_t elden_iris_enc_hfi_build_port_raw(EldenIrisHfi *hfi, uint32_t session_id,
                                           const EldenIrisEncConfig *cfg,
                                           uint32_t nv12_stride, uint32_t nv12_scan_y,
                                           void *buf, uint32_t cap);

uint32_t elden_iris_enc_hfi_build_port_bitstream(EldenIrisHfi *hfi, uint32_t session_id,
                                                 const EldenIrisEncConfig *cfg,
                                                 void *buf, uint32_t cap);
uint32_t elden_iris_enc_hfi_build_rc_caps(EldenIrisHfi *hfi, uint32_t session_id,
                                          const EldenIrisEncConfig *cfg,
                                          void *buf, uint32_t cap);

uint32_t elden_iris_enc_hfi_build_comv_count(EldenIrisHfi *hfi, uint32_t session_id,
                                             uint32_t comv_count,
                                             void *buf, uint32_t cap);

uint32_t elden_iris_enc_hfi_build_dyn_param(EldenIrisHfi *hfi, uint32_t session_id,
                                            uint32_t param_id, uint64_t value,
                                            void *buf, uint32_t cap);

/* 4. Annex-B -> 4-byte-BE length-prefixed AVCC/HVCC converter & parameter-set extractor.
 *    Handles 3-byte (00 00 01) and 4-byte (00 00 00 01) start codes; strips SPS/PPS (H.264)
 *    and VPS/SPS/PPS (HEVC) from dst while recording their offsets/lengths in info.
 *    Returns 0 on success, negative errno on error/overflow. */
int elden_iris_enc_annexb_to_avcc(uint32_t codec, const uint8_t *src, uint32_t src_len,
                                  uint8_t *dst, uint32_t dst_cap,
                                  EldenIrisEncNaluInfo *info);

/* 5. RBSP emulation-prevention (00 00 03 -> 00 00) unescaper & ISO 14496-15 avcC/hvcC builders.
 *    Return bytes written (>0), or 0 on malformed input / insufficient cap. */
uint32_t elden_iris_enc_rbsp_unescape(const uint8_t *nal, uint32_t nal_len,
                                      uint8_t *rbsp, uint32_t rbsp_cap);

uint32_t elden_iris_enc_build_avcc(const uint8_t *sps, uint32_t sps_len,
                                   const uint8_t *pps, uint32_t pps_len,
                                   uint8_t *out, uint32_t cap);

uint32_t elden_iris_enc_build_hvcc(const uint8_t *vps, uint32_t vps_len,
                                   const uint8_t *sps, uint32_t sps_len,
                                   const uint8_t *pps, uint32_t pps_len,
                                   uint8_t *out, uint32_t cap);

/* 6. Compact Base64 encoder (no newlines, NUL-terminated). Returns chars written (excl NUL), or 0 on overflow. */
uint32_t elden_iris_enc_base64(const uint8_t *src, uint32_t src_len,
                               char *dst, uint32_t dst_cap);

/* 7. VTPV serialized 'sbuf' atom builder (returns total bytes written, or 0 on error/overflow). */
uint32_t elden_iris_enc_build_sbuf(const EldenIrisSbufParams *p, uint8_t *out, uint32_t cap);

/* 8. VTPV 'Eemt' 16 KiB fragmentation state machine.
 *    init returns 0 or negative errno; next returns packet bytes (>0), or 0 when done/error. */
int elden_iris_enc_eemt_init(EldenIrisEemtChunker *ch,
                             const uint8_t guest_uuid[16],
                             uint64_t frame_id,
                             int32_t err,
                             uint32_t encode_info_flags,
                             const uint8_t *release_uuid,
                             const uint8_t *sbuf,
                             uint32_t sbuf_len);

uint32_t elden_iris_enc_eemt_next(EldenIrisEemtChunker *ch,
                                  uint64_t final_reply_id,
                                  uint8_t *out_pkt,
                                  uint32_t out_cap,
                                  uint8_t *out_is_final);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_IRIS_ENC_HFI_H */
