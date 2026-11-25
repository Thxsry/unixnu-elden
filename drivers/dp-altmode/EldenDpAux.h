/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P MDSS DP AUX Channel Engine + E-DDC Reader + Pure-Integer EDID 1.4 / CTA-861 Parser.
 * Pure freestanding C11; zero floating-point; zero mutable global state. */
#ifndef ELDEN_DP_AUX_H
#define ELDEN_DP_AUX_H

#include "EldenDpRegs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_DP_AUX_MAX_CHUNK          16u
#define ELDEN_DP_AUX_MAX_DEFER_RETRIES  7u
#define ELDEN_DP_EDID_BLOCK_BYTES       128u
#define ELDEN_DP_EDID_MAX_BLOCKS        4u
#define ELDEN_DP_EDID_MAX_MODES         12u
#define ELDEN_DP_EDID_MAX_VICS          32u
#define ELDEN_DP_EDID_I2C_ADDR          0x50u
#define ELDEN_DP_EDDC_SEG_I2C_ADDR      0x30u

/* Colorimetry & HDR static metadata flags (from CTA-861 Colorimetry & HDR DB + EDID CIE). */
#define ELDEN_EDID_COLOR_DISPLAY_P3     (1u << 0)
#define ELDEN_EDID_COLOR_BT2020_RGB     (1u << 1)
#define ELDEN_EDID_COLOR_BT2020_YCC     (1u << 2)
#define ELDEN_EDID_COLOR_DCI_P3_CTA     (1u << 3)
#define ELDEN_EDID_COLOR_DCI_P3_CIE     (1u << 4)

#define ELDEN_EDID_HDR_EOTF_SDR         (1u << 0)
#define ELDEN_EDID_HDR_EOTF_HDR         (1u << 1)
#define ELDEN_EDID_HDR_EOTF_PQ          (1u << 2) /* SMPTE ST 2084 (HDR10) */
#define ELDEN_EDID_HDR_EOTF_HLG         (1u << 3)

typedef struct EldenDpVideoMode {
    uint32_t pixel_clock_khz; /* Exact pixel clock in kHz (DTD word * 10) */
    uint16_t h_active;
    uint16_t h_blank;
    uint16_t h_front_porch;
    uint16_t h_sync_width;
    uint16_t h_back_porch;
    uint16_t h_total;
    uint16_t v_active;
    uint16_t v_blank;
    uint16_t v_front_porch;
    uint16_t v_sync_width;
    uint16_t v_back_porch;
    uint16_t v_total;
    uint32_t refresh_mhz;     /* Pure-integer milli-Hz, e.g. 60000 for 60.000 Hz */
    uint16_t refresh_hz;      /* Rounded integer Hz */
    uint8_t  h_sync_pos;      /* 1 = positive sync polarity, 0 = negative */
    uint8_t  v_sync_pos;      /* 1 = positive sync polarity, 0 = negative */
    uint8_t  interlaced;
} EldenDpVideoMode;

typedef struct EldenDpEdidInfo {
    char     manufacturer[4];     /* 3-letter PNP ID + NUL */
    char     monitor_name[14];    /* Up to 13 ASCII chars + NUL from 0xFC descriptor */
    uint16_t product_code;
    uint32_t serial_number;
    uint8_t  mfg_week;
    uint16_t mfg_year;
    uint8_t  edid_version;
    uint8_t  edid_revision;
    uint8_t  digital_input;
    uint8_t  color_bit_depth;     /* 6, 8, 10, 12, 14, 16 (0 if unspecified) */
    uint8_t  width_cm;
    uint8_t  height_cm;
    uint8_t  extension_blocks;
    uint8_t  blocks_parsed;
    /* 10-bit CIE 1931 chromaticity coordinates (0..1023 == 0.0..0.999). */
    uint16_t red_x, red_y;
    uint16_t green_x, green_y;
    uint16_t blue_x, blue_y;
    uint16_t white_x, white_y;
    /* Range limits (0xFD descriptor, 0 if absent). */
    uint8_t  min_v_hz;
    uint8_t  max_v_hz;
    uint16_t max_pclk_mhz;
    /* CTA-861 capabilities. */
    uint8_t  cta_present;
    uint8_t  cta_revision;
    uint8_t  basic_audio;
    uint8_t  ycbcr444;
    uint8_t  ycbcr422;
    uint32_t color_flags;         /* ELDEN_EDID_COLOR_* */
    uint8_t  hdr_present;
    uint8_t  hdr_eotf_mask;       /* ELDEN_EDID_HDR_EOTF_* */
    uint8_t  hdr_sm_type_mask;
    uint8_t  hdr_max_luminance;   /* Raw CTA-861 code */
    uint8_t  hdr_max_frame_avg;   /* Raw CTA-861 code */
    uint8_t  hdr_min_luminance;   /* Raw CTA-861 code */
    uint8_t  vic_count;
    uint8_t  vics[ELDEN_DP_EDID_MAX_VICS];
    /* Parsed Detailed Timing Descriptors (base block + CTA-861 extension). */
    uint8_t  mode_count;
    uint8_t  preferred_mode_idx;
    EldenDpVideoMode modes[ELDEN_DP_EDID_MAX_MODES];
} EldenDpEdidInfo;

/* Initialize/enable MDSS DP AUX controller (timeout/limits + reset + enable). */
int elden_dp_aux_init(EldenDpHw *hw);

/* Reset AUX controller state machine (1 ms reset pulse per dp_aux.c). */
void elden_dp_aux_reset(EldenDpHw *hw);

/* Disable AUX controller cleanly. */
void elden_dp_aux_disable(EldenDpHw *hw);

/* Read current HPD state (DP_HPD_STATE_DISCONNECTED / PENDING / CONNECTED). */
uint32_t elden_dp_aux_read_hpd_state(const EldenDpHw *hw);

/* Native AUX DPCD read/write (automatically chunked <= 16 B with AUX_DEFER retries). */
int elden_dp_aux_dpcd_read(EldenDpHw *hw, uint32_t dpcd_addr, uint8_t *buf, size_t len);
int elden_dp_aux_dpcd_write(EldenDpHw *hw, uint32_t dpcd_addr, const uint8_t *buf, size_t len);
int elden_dp_aux_dpcd_readb(EldenDpHw *hw, uint32_t dpcd_addr, uint8_t *val);
int elden_dp_aux_dpcd_writeb(EldenDpHw *hw, uint32_t dpcd_addr, uint8_t val);

/* Read a single 128-byte EDID block via I2C-over-AUX (0x30 E-DDC segment + 0x50 EDID offset). */
int elden_dp_aux_read_edid_block(EldenDpHw *hw, uint8_t block_idx, uint8_t out128[ELDEN_DP_EDID_BLOCK_BYTES]);

/* Read base EDID + all CTA/extension blocks (up to max_blocks <= ELDEN_DP_EDID_MAX_BLOCKS). */
int elden_dp_aux_read_edid(EldenDpHw *hw,
                           uint8_t *out_buf,
                           uint8_t max_blocks,
                           uint8_t *out_blocks_read);

/* Validate 8-bit modulo-256 EDID checksum on a 128-byte block. */
bool elden_dp_edid_checksum_ok(const uint8_t block[ELDEN_DP_EDID_BLOCK_BYTES]);

/* Pure-integer EDID 1.4 + CTA-861 parser (zero FP). */
int elden_dp_edid_parse(const uint8_t *raw, size_t len, EldenDpEdidInfo *out);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_DP_AUX_H */
