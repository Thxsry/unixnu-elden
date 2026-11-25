/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean C ABI between AppleVideoToolboxParavirtualization (EldenVideoToolboxPV)
 * and SM8750 Iris VPU35 hardware video encode engine (EldenIris24B156).
 * Zero static __DATA; zero weak_import pointers. */
#ifndef ELDEN_IRIS_ENCODE_H
#define ELDEN_IRIS_ENCODE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EldenIrisEncSession EldenIrisEncSession;

/* Codec identifiers */
#define ELDEN_IRIS_ENC_CODEC_H264   1u
#define ELDEN_IRIS_ENC_CODEC_HEVC   2u

/* Rate-control modes (matching HFIv2 HFI_PROP_RATE_CONTROL enum values) */
#define ELDEN_IRIS_ENC_RC_VBR_CFR   0u
#define ELDEN_IRIS_ENC_RC_CBR_CFR   1u
#define ELDEN_IRIS_ENC_RC_CQ        2u
#define ELDEN_IRIS_ENC_RC_OFF       3u
#define ELDEN_IRIS_ENC_RC_CBR_VFR   4u
#define ELDEN_IRIS_ENC_RC_LOSSLESS  5u

/* HFIv2 H.264 profile enums */
#define ELDEN_IRIS_ENC_H264_PROF_BASELINE        0u
#define ELDEN_IRIS_ENC_H264_PROF_CONSTRAINED_BL  1u
#define ELDEN_IRIS_ENC_H264_PROF_MAIN            2u
#define ELDEN_IRIS_ENC_H264_PROF_HIGH            4u
#define ELDEN_IRIS_ENC_H264_PROF_CONSTRAINED_HI  17u

/* HFIv2 HEVC profile enums */
#define ELDEN_IRIS_ENC_HEVC_PROF_MAIN            0u

/* Dynamic parameter IDs for elden_iris_encode_set_param() */
#define ELDEN_IRIS_ENC_PARAM_BITRATE             1u /* bps */
#define ELDEN_IRIS_ENC_PARAM_PEAK_BITRATE        2u /* bps */
#define ELDEN_IRIS_ENC_PARAM_GOP_FRAMES          3u /* frames between IDRs */
#define ELDEN_IRIS_ENC_PARAM_FRAME_RATE_Q16      4u /* Q16.16 fps */
#define ELDEN_IRIS_ENC_PARAM_REQUEST_SYNC_FRAME  5u /* 1=no seq hdr, 2=prefix seq hdr */

typedef struct EldenIrisEncConfig {
    uint32_t codec;          /* ELDEN_IRIS_ENC_CODEC_H264 (1) or _HEVC (2) */
    uint32_t width;          /* Active display width in pixels */
    uint32_t height;         /* Active display height in pixels */
    uint32_t fpsNum;         /* Frame rate numerator (0 -> default 30) */
    uint32_t fpsDen;         /* Frame rate denominator (0 -> default 1) */
    uint32_t bitrate;        /* Average target bitrate in bps (0 -> default 4 Mbps) */
    uint32_t peakBitrate;    /* Peak bitrate in bps (0 -> auto) */
    uint32_t gopFrames;      /* Max keyframe interval in frames (0 -> default 60) */
    uint32_t profile;        /* HFI profile enum (H264: 0/1/2/4/17, HEVC: 0=Main) */
    uint32_t level;          /* HFI level enum (0 -> auto-select from resolution/fps) */
    uint32_t rcMode;         /* ELDEN_IRIS_ENC_RC_* (0=VBR_CFR, 1=CBR_CFR, ...) */
    uint32_t colorPrimaries; /* ITU-T H.273 / ISO 23091-4 colour_primaries (2=unspec) */
    uint32_t transferFn;     /* H.273 transfer_characteristics (2=unspec) */
    uint32_t ycbcrMatrix;    /* H.273 matrix_coefficients (2=unspec) */
    uint8_t  fullRange;      /* 0 = limited/video range, 1 = full range */
    uint8_t  realTime;       /* 0 = normal, 1 = real-time low-latency */
    uint8_t  reserved[2];
} EldenIrisEncConfig;

typedef struct EldenIrisEncFrameIn {
    uint32_t       surfaceId;     /* Guest IOSurfaceID (0 if using raw yBuf/uvBuf) */
    void          *surface;       /* Optional retained OSObject* (IOSurface*) */
    void          *memDesc;       /* Optional IOMemoryDescriptor* of IOSurface */
    uint32_t       planes;        /* Surface plane count (expect 2 for NV12) */
    uint64_t       p0Offset;      /* Plane 0 (Y) byte offset */
    uint64_t       p0Stride;      /* Plane 0 (Y) bytes per row */
    uint64_t       p1Offset;      /* Plane 1 (UV) byte offset */
    uint64_t       p1Stride;      /* Plane 1 (UV) bytes per row */
    uint64_t       totalBytes;    /* IOMemoryDescriptor::getLength() */
    const uint8_t *yBuf;          /* Raw NV12 Y plane pointer (used when memDesc == NULL) */
    const uint8_t *uvBuf;         /* Raw NV12 UV plane pointer (used when memDesc == NULL) */
    uint32_t       strideY;       /* Raw Y bytes per row */
    uint32_t       strideUV;      /* Raw UV bytes per row */
    uint32_t       scanlineY;     /* Raw Y scanlines (>= height) */
    uint64_t       ptsNs;         /* Presentation timestamp in nanoseconds */
    uint8_t        forceKeyframe; /* 1 = request IDR with prefix parameter sets */
    uint8_t        reserved[7];
} EldenIrisEncFrameIn;

typedef struct EldenIrisEncFrameOut {
    uint8_t *outBuf;       /* Caller buffer for encoded AVCC/HVCC (or Annex-B if outAnnexB=1) */
    uint32_t outCap;       /* Capacity of outBuf in bytes */
    uint32_t outLen;       /* Encoded payload length written into outBuf */
    uint8_t *configBuf;    /* Optional caller buffer for ISO 14496-15 avcC/hvcC box */
    uint32_t configCap;    /* Capacity of configBuf in bytes */
    uint32_t configLen;    /* Bytes written into configBuf (nonzero when config emitted) */
    uint64_t ptsNs;        /* Echoed PTS from firmware output buffer */
    uint32_t hfiFlags;     /* Raw HFI output buffer flags */
    uint32_t pictureType;  /* HFI picture type property if reported */
    uint8_t  isKeyframe;   /* 1 = IDR/IRAP keyframe, 0 = non-sync frame */
    uint8_t  outAnnexB;    /* Input option: 0 = 4B-BE AVCC/HVCC (default), 1 = raw Annex-B */
    uint8_t  reserved[2];
} EldenIrisEncFrameOut;

/* Returns true iff Iris Phase 2 dispatcher is live and `elden-iris-enc` is enabled (default 1). */
bool elden_iris_encode_available(void);

/* Open and start a hardware H.264 or HEVC encode session on SM8750 Iris VPU35.
 * Returns 0 on success or negative errno. */
int elden_iris_encode_open(const EldenIrisEncConfig *cfg, EldenIrisEncSession **out_sess);

/* Dynamically update a live encoder session parameter (bitrate, peak bitrate, GOP, sync frame).
 * Returns 0 on success or negative errno. */
int elden_iris_encode_set_param(EldenIrisEncSession *sess, uint32_t param_id, uint64_t value);

/* Synchronously encode one NV12 frame into AVCC/HVCC (or Annex-B) + optional avcC/hvcC box.
 * Returns 0 on success or negative errno. */
int elden_iris_encode_frame(EldenIrisEncSession *sess,
                            const EldenIrisEncFrameIn *in,
                            EldenIrisEncFrameOut *out);

/* Drain any buffered frames in the Iris encoder and resume for subsequent encoding.
 * Returns 0 on success or negative errno. */
int elden_iris_encode_drain(EldenIrisEncSession *sess);

/* Stop PORT_RAW & PORT_BITSTREAM, close HFI session, and free all CB8 DMA buffers. */
void elden_iris_encode_close(EldenIrisEncSession *sess);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_IRIS_ENCODE_H */
