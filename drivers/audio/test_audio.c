/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for EldenAudio24B156 (AW88461, I2C9/GCC/TLMM/SMMU, AudioReach GPR, tone & -12 dBFS limiter). */
#include "EldenAw88461.h"
#include "EldenAudioHw.h"
#include "EldenAudioReach.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- Mock AW88461 codec ---------------- */

struct MockAw {
    uint16_t regs[2][128];
    bool in_reset[2];
    int reset_pulses[2];
    int soft_resets[2];
    int pll_polls[2];
    bool inject_fault;
};

static int mock_aw_idx(uint8_t addr)
{
    if (addr == ELDEN_AW88461_LEFT_ADDR) return 0;
    if (addr == ELDEN_AW88461_RIGHT_ADDR) return 1;
    return -1;
}

static int mock_aw_read16(void *ctx, uint8_t addr, uint8_t reg, uint16_t *val)
{
    struct MockAw *m = (struct MockAw *)ctx;
    int idx = mock_aw_idx(addr);
    if (idx < 0 || m->in_reset[idx] || reg >= 128u) return -5;
    if (reg == AW88461_REG_SYSST) {
        uint16_t sc = m->regs[idx][AW88461_REG_SYSCTRL];
        uint16_t st = 0;
        if (!(sc & AW88461_PWDN)) {
            if (++m->pll_polls[idx] >= 2) st |= AW88461_PLL_LOCK;
        }
        if (!(sc & AW88461_AMPPD)) {
            st |= AW88461_BOOST_READY;
        }
        if (m->inject_fault) st |= (1u << 11); /* UVLO/OVP fault */
        *val = st;
        return 0;
    }
    *val = m->regs[idx][reg];
    return 0;
}

static int mock_aw_write16(void *ctx, uint8_t addr, uint8_t reg, uint16_t val)
{
    struct MockAw *m = (struct MockAw *)ctx;
    int idx = mock_aw_idx(addr);
    if (idx < 0 || m->in_reset[idx] || reg >= 128u) return -5;
    if (reg == AW88461_REG_ID && val == AW88461_SOFT_RESET) {
        ++m->soft_resets[idx];
        return 0;
    }
    m->regs[idx][reg] = val;
    return 0;
}

static int mock_aw_reset(void *ctx, uint8_t ch, bool assert_reset)
{
    struct MockAw *m = (struct MockAw *)ctx;
    assert(ch < 2u);
    if (assert_reset) ++m->reset_pulses[ch];
    m->in_reset[ch] = assert_reset;
    if (!assert_reset) {
        m->regs[ch][AW88461_REG_ID] = AW88461_CHIP_ID;
        m->pll_polls[ch] = 0;
    }
    return 0;
}

static void mock_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }

static void test_aw88461_lifecycle(void)
{
    struct MockAw m;
    memset(&m, 0, sizeof(m));
    const EldenAwIo io = { &m, mock_aw_read16, mock_aw_write16, mock_aw_reset, mock_delay };
    EldenAwAmp left, right;

    assert(elden_aw88461_probe_and_load(&left,  &io, ELDEN_AW88461_LEFT_ADDR,  0) == 0);
    assert(elden_aw88461_probe_and_load(&right, &io, ELDEN_AW88461_RIGHT_ADDR, 1) == 0);
    assert(left.chip_id == AW88461_CHIP_ID && right.chip_id == AW88461_CHIP_ID);
    assert(m.reset_pulses[0] == 1 && m.reset_pulses[1] == 1);
    assert(m.soft_resets[0] == 1 && m.soft_resets[1] == 1);
    /* Verify Left vs Right I2SCTRL1 upper channel select bits preserved while [9:0]=0x0008 (48k S16_LE). */
    assert(left.last_i2sctrl1  == 0x2408u);
    assert(right.last_i2sctrl1 == 0x2808u);
    assert(m.regs[0][0x07] == 0x0000u && m.regs[1][0x07] == 0x0111u);
    assert(m.regs[0][0x08] == 0x4550u && m.regs[1][0x08] == 0x4558u);
    assert(m.regs[0][0x12] == 0x0fdbu && m.regs[1][0x12] == 0x0fdcu);
    assert(m.regs[0][AW88461_REG_SYSINTM] == 0xffffu);
    assert((m.regs[0][AW88461_REG_SYSCTRL] & (AW88461_PWDN | AW88461_AMPPD | AW88461_HMUTE | AW88461_ULS_HMUTE)) ==
           (AW88461_PWDN | AW88461_AMPPD | AW88461_HMUTE | AW88461_ULS_HMUTE));
    assert((m.regs[0][AW88461_REG_SYSCTRL] & AW88461_TXEN) == 0u);
    assert((m.regs[0][AW88461_REG_SYSCTRL2] & AW88461_VOLUME_MASK) == 1023u);
    assert(left.profile_volume == 0x000bu && left.profile_txen == AW88461_TXEN);

    /* Power up both amps (noise gate bit 0 = 1 in reg 0x5e -> does not require SWITCHING bit 8). */
    assert(elden_aw88461_start(&left,  900) == 0);
    assert(elden_aw88461_start(&right, 900) == 0);
    assert(left.powered && right.powered);
    assert((m.regs[0][AW88461_REG_SYSCTRL] & (AW88461_PWDN | AW88461_AMPPD | AW88461_HMUTE | AW88461_ULS_HMUTE)) == 0u);
    assert((m.regs[0][AW88461_REG_SYSCTRL] & AW88461_TXEN) == AW88461_TXEN);
    /* target atten = profile_volume(11) + (1023 - 900) = 134 */
    assert((m.regs[0][AW88461_REG_SYSCTRL2] & AW88461_VOLUME_MASK) == 134u);

    /* Click-free stop */
    assert(elden_aw88461_stop(&left) == 0);
    assert(elden_aw88461_stop(&right) == 0);
    assert(!left.powered && !right.powered);
    assert((m.regs[0][AW88461_REG_SYSCTRL] & (AW88461_PWDN | AW88461_AMPPD | AW88461_HMUTE | AW88461_ULS_HMUTE)) ==
           (AW88461_PWDN | AW88461_AMPPD | AW88461_HMUTE | AW88461_ULS_HMUTE));
    assert((m.regs[0][AW88461_REG_SYSCTRL2] & AW88461_VOLUME_MASK) == 1023u);

    /* Fault bit must hard-reset amp and quarantine it */
    m.inject_fault = true;
    assert(elden_aw88461_start(&left, 900) == -5);
    assert(left.faulted && !left.powered && m.in_reset[0]);
}

/* ---------------- Mock SM8750 GCC / TLMM / SMMU ---------------- */

struct MockHw {
    uint32_t gcc_vote;
    uint32_t gcc_rcg_cmd;
    uint32_t gcc_rcg_cfg;
    uint32_t pin_ctl[EldenAudWinCount];
    uint32_t pin_io[EldenAudWinCount];
    uint32_t smr[128];
    uint32_t s2cr[128];
    uint32_t cbar[83];
    uint32_t cba2r[83];
    uint32_t cb_sctlr[83];
    uint32_t se_fw;
    uint32_t se_clk;
    uint32_t se_scl;
    uint32_t se_irq_en;
    int gcc_locked;
    int bank_writes;
    int low_slot_writes;
};

static uint32_t mock_hw_rd(void *ctx, enum EldenAudWin w, uint32_t off)
{
    struct MockHw *m = (struct MockHw *)ctx;
    if (w == EldenAudWinGcc) {
        if (off == ELDEN_AUD_GCC_VOTE) return m->gcc_vote;
        if (off == ELDEN_AUD_GCC_RCG_CMD) return m->gcc_rcg_cmd;
        if (off == ELDEN_AUD_GCC_RCG_CFG) return m->gcc_rcg_cfg;
        return 0u; /* all branch CBCRs unhalted */
    }
    if (w == EldenAudWinSe) {
        if (off == GENI_FW_REVISION) return m->se_fw;
        if (off == GENI_CLK_CFG) return m->se_clk;
        if (off == GENI_SCL_COUNTERS) return m->se_scl;
        if (off == GENI_SE_IRQ_EN) return m->se_irq_en;
        return 0u;
    }
    if (w == EldenAudWinSmmu) {
        if (off == 0x20u) return (1u << 30) | 132u; /* IDR0: SMS + 132 groups */
        if (off == 0x24u) return (5u << 28) | 83u;  /* IDR1: 64 global pages (1<<(5+1)), 83 banks */
        if (off == 0x28u) return (1u << 12) | (5u << 8) | (5u << 4) | 5u; /* IDR2: PTFS + 48-bit IAS/OAS/UBS */
        if (off >= 0x800u && off < 0x800u + 4u * 128u) return m->smr[(off - 0x800u) / 4u];
        if (off >= 0xc00u && off < 0xc00u + 4u * 128u) return m->s2cr[(off - 0xc00u) / 4u];
        if (off >= 0x1000u && off < 0x1000u + 4u * 83u) return m->cbar[(off - 0x1000u) / 4u];
        if (off >= 0x1800u && off < 0x1800u + 4u * 83u) return m->cba2r[(off - 0x1800u) / 4u];
        if (off >= 64u * 4096u) {
            uint32_t bank = (off - 64u * 4096u) / 4096u;
            if (bank < 83u && (off & 4095u) == 0u) return m->cb_sctlr[bank];
        }
        return 0u;
    }
    if (off == 0u) return m->pin_ctl[w];
    if (off == 4u) return m->pin_io[w];
    return 0u;
}

static void mock_hw_wr(void *ctx, enum EldenAudWin w, uint32_t off, uint32_t val)
{
    struct MockHw *m = (struct MockHw *)ctx;
    if (w == EldenAudWinGcc) {
        if (off == ELDEN_AUD_GCC_VOTE) { assert(m->gcc_locked == 1); m->gcc_vote = val; }
        else if (off == ELDEN_AUD_GCC_RCG_CMD) m->gcc_rcg_cmd = val & ~1u;
        else if (off == ELDEN_AUD_GCC_RCG_CFG) m->gcc_rcg_cfg = val;
        return;
    }
    if (w == EldenAudWinSe) {
        if (off == GENI_CLK_CFG) m->se_clk = val;
        else if (off == GENI_SCL_COUNTERS) m->se_scl = val;
        else if (off == GENI_SE_IRQ_EN) m->se_irq_en = val;
        return;
    }
    if (w == EldenAudWinSmmu) {
        if (off >= 0x800u && off < 0x800u + 4u * 128u) {
            uint32_t idx = (off - 0x800u) / 4u;
            if (idx < ELDEN_AUD_SMMU_MIN_SLOT) ++m->low_slot_writes;
            m->smr[idx] = val;
        } else if (off >= 0xc00u && off < 0xc00u + 4u * 128u) {
            uint32_t idx = (off - 0xc00u) / 4u;
            if (idx < ELDEN_AUD_SMMU_MIN_SLOT) ++m->low_slot_writes;
            m->s2cr[idx] = val;
        } else {
            ++m->bank_writes;
        }
        return;
    }
    if (off == 0u) m->pin_ctl[w] = val;
    else if (off == 4u) m->pin_io[w] = val;
}

static int mock_gcc_lock(void *ctx, bool acq)
{
    struct MockHw *m = (struct MockHw *)ctx;
    if (acq) { assert(m->gcc_locked == 0); m->gcc_locked = 1; }
    else     { assert(m->gcc_locked == 1); m->gcc_locked = 0; }
    return 0;
}

static void test_hw_i2c_pins_and_smmu(void)
{
    struct MockHw m;
    memset(&m, 0, sizeof(m));
    /* Backlight (BIT 6) already voted common + BIT 6; cold SE1 has clk=0 scl=0; GPIO4/5 have egpio present. */
    m.gcc_vote = (1u << 6); /* test that common gets added and preserved on release because BIT 6 is live! */
    m.se_fw = (GENI_PROTO_I2C << 8) | 0x02u;
    m.pin_ctl[EldenAudWinPinSda] = ELDEN_TLMM_EGPIO_PRESENT;
    m.pin_ctl[EldenAudWinPinScl] = ELDEN_TLMM_EGPIO_PRESENT;

    /* Populate boot SMMU: slot 0 = UFS 0x60 -> CB0 (bypass), slots 1..7 occupied, slot 8 = Wi-Fi 0x1401. */
    m.cbar[0] = 0x10000u; m.cba2r[0] = 1u; m.cb_sctlr[0] = 0u;
    m.smr[0] = 0x80000060u; m.s2cr[0] = 0u;
    for (unsigned i = 1; i <= 7; ++i) { m.smr[i] = 0x80000800u + i; m.s2cr[i] = 2u; }
    /* Leave slot 8 empty too to verify min_slot >= 9 guard STILL skips slot 8! */

    const EldenAudHwIo io = { &m, mock_hw_rd, mock_hw_wr, mock_delay, mock_gcc_lock };
    EldenAudHw hw;
    assert(elden_aud_hw_i2c_init(&hw, &io) == 0);
    assert((m.gcc_vote & (ELDEN_AUD_GCC_COMMON | ELDEN_AUD_GCC_SE1_VOTE | (1u << 6))) ==
           (ELDEN_AUD_GCC_COMMON | ELDEN_AUD_GCC_SE1_VOTE | (1u << 6)));
    assert(m.se_clk == ELDEN_GENI_I2C_CLK_CFG);
    assert(m.se_scl == ELDEN_GENI_I2C_SCL_400K);
    assert(m.se_irq_en == 0u); /* poll mode keeps GIC line masked */
    assert((m.pin_ctl[EldenAudWinPinSda] & ELDEN_TLMM_EGPIO_ENABLE) != 0u);

    /* Reset pin ACTIVE LOW check */
    assert(elden_aud_hw_set_reset(&hw, 0, true) == 0 && m.pin_io[EldenAudWinPinRstL] == 0u);
    assert(elden_aud_hw_set_reset(&hw, 0, false) == 0 && m.pin_io[EldenAudWinPinRstL] == ELDEN_TLMM_IO_OUT);

    /* MI2S SD1 pins: func 1, 8 mA (drive=3), no pull */
    assert(elden_aud_hw_set_mi2s_pins(&hw, true) == 0);
    assert(((m.pin_ctl[EldenAudWinPinSd1] >> ELDEN_TLMM_FUNC_SHIFT) & 15u) == 1u);
    assert(((m.pin_ctl[EldenAudWinPinSd1] >> ELDEN_TLMM_DRIVE_SHIFT) & 7u) == 3u);

    /* SMMU map must land on slots 9,10,11,12 (skipping slot 8!), target CB0, zero bank writes. */
    assert(elden_aud_hw_smmu_map_audio(&hw, 0x90000000ull, ELDEN_AUD_DMA_BYTES) == 0);
    assert(m.bank_writes == 0 && m.low_slot_writes == 0);
    assert(hw.smmu_bank == 0u);
    assert(hw.smmu_slots[0] == 9u && hw.smmu_slots[1] == 10u && hw.smmu_slots[2] == 11u && hw.smmu_slots[3] == 12u);
    assert(m.smr[9] == 0x80001001u && m.s2cr[9] == 0u);
    assert(m.smr[12] == 0x80001081u && m.s2cr[12] == 0u);

    /* Second map call must idempotently reuse slots 9..12 */
    assert(elden_aud_hw_smmu_map_audio(&hw, 0x90000000ull, ELDEN_AUD_DMA_BYTES) == 0);
    assert(hw.smmu_reused[0] && hw.smmu_reused[3]);

    /* Release I2C9 GCC votes: must clear BIT(5) while PRESERVING common 0x0f because backlight BIT(6) is set! */
    assert(elden_aud_hw_i2c_release(&hw) == 0);
    assert((m.gcc_vote & ELDEN_AUD_GCC_SE1_VOTE) == 0u);
    assert((m.gcc_vote & ELDEN_AUD_GCC_COMMON) == ELDEN_AUD_GCC_COMMON);
    assert((m.gcc_vote & (1u << 6)) == (1u << 6));
}

/* ---------------- AudioReach GPR wire format + tone + -12 dBFS limiter ---------------- */

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void test_audioreach_gpr_and_dsp(void)
{
    uint8_t buf[ELDEN_GPR_MAX_PACKET];

    /* 1. Verify SM8750 downstream ports: APM=3, PRM=7, Data=0x2001 */
    uint32_t n = elden_ar_get_spf_state(buf, sizeof(buf), 42u);
    assert(n == 24u && rd_le32(buf + 8) == 3u && rd_le32(buf + 12) == 1u && rd_le32(buf + 16) == 42u &&
           rd_le32(buf + 20) == ELDEN_AR_OP_GET_SPF_STATE);

    n = elden_ar_prm_sec_mi2s_clk(buf, sizeof(buf), 43u, ELDEN_AUD_IBIT_HZ);
    assert(n > 24u && rd_le32(buf + 8) == 7u && rd_le32(buf + 12) == 2u && rd_le32(buf + 20) == ELDEN_AR_OP_PRM_REQUEST);

    n = elden_ar_open_speaker_be(buf, sizeof(buf), 44u);
    assert(n > 24u && n <= ELDEN_GPR_MAX_PACKET && rd_le32(buf + 8) == 3u && rd_le32(buf + 20) == ELDEN_AR_OP_GRAPH_OPEN);

    n = elden_ar_config_speaker_be(buf, sizeof(buf), 45u);
    assert(n > 24u && n <= ELDEN_GPR_MAX_PACKET && rd_le32(buf + 8) == 3u);

    n = elden_ar_open_playback_fe(buf, sizeof(buf), 46u);
    assert(n > 24u && n <= ELDEN_GPR_MAX_PACKET && rd_le32(buf + 8) == 3u);

    n = elden_ar_config_playback_fe(buf, sizeof(buf), 47u);
    assert(n > 24u && n <= ELDEN_GPR_MAX_PACKET && rd_le32(buf + 8) == 3u);

    n = elden_ar_config_playback_shmem(buf, sizeof(buf), 48u);
    assert(n > 24u && n <= ELDEN_GPR_MAX_PACKET && rd_le32(buf + 8) == 0x2001u && rd_le32(buf + 12) == ELDEN_AR_IID_PLAY_SHMEM);

    uint64_t dsp_addr = elden_ar_dsp_addr(0x91234000ull, ELDEN_AUD_PRIMARY_SID);
    assert(dsp_addr == 0x191234000ull);
    n = elden_ar_mem_map(buf, sizeof(buf), 49u, dsp_addr, ELDEN_AUD_DMA_BYTES);
    assert(n > 24u && rd_le32(buf + 8) == 3u && rd_le32(buf + 20) == ELDEN_AR_OP_MEM_MAP);

    n = elden_ar_write_buf(buf, sizeof(buf), 50u, dsp_addr, 0xdeadbeefu, ELDEN_AUD_PERIOD_BYTES);
    assert(n == 68u && rd_le32(buf + 8) == 0x2001u && rd_le32(buf + 12) == ELDEN_AR_IID_PLAY_SHMEM &&
           rd_le32(buf + 20) == ELDEN_AR_OP_WRITE);

    /* 2. Parse synthetic SPF_STATE and WRITE_DONE replies */
    uint8_t rep_raw[40];
    memset(rep_raw, 0, sizeof(rep_raw));
    uint32_t rsize = 28u;
    rep_raw[0] = (uint8_t)((6u << 4) | 0u);
    rep_raw[1] = (uint8_t)(rsize & 0xffu);
    rep_raw[8] = 1u; rep_raw[12] = 3u; rep_raw[16] = 42u;
    rep_raw[20] = 0x07u; rep_raw[21] = 0x10u; rep_raw[22] = 0x00u; rep_raw[23] = 0x02u;
    rep_raw[24] = 1u;
    EldenArReply rep;
    assert(elden_ar_parse_reply(rep_raw, rsize, &rep) == EldenArSpfState);
    assert(rep.token == 42u && rep.status == 1u);

    /* 3. Tone generator: verify Left-only isolation and exact 440 Hz zero-crossing rate */
    EldenTone tone;
    elden_tone_init(&tone, 440u, 100u, 30u, EldenToneLeft);
    int16_t pcm[4800 * 2];
    elden_tone_fill(&tone, pcm, 4800u);
    assert(elden_tone_done(&tone));
    int32_t max_l = 0, max_r = 0;
    int zc = 0;
    for (unsigned i = 0; i < 4800u; ++i) {
        int32_t al = abs(pcm[2*i]), ar = abs(pcm[2*i+1]);
        if (al > max_l) max_l = al;
        if (ar > max_r) max_r = ar;
        if (i > 0 && pcm[2*(i-1)] <= 0 && pcm[2*i] > 0) ++zc;
    }
    assert(max_r == 0);
    assert(max_l >= 1000 && max_l <= 1050); /* -30 dBFS = ~1036 */
    assert(zc >= 43 && zc <= 45);           /* 440 Hz * 0.1 s = 44 rising zero crossings */

    /* 4. -12 dBFS look-ahead peak limiter: feed full-scale 0 dBFS sine and verify output never exceeds ceiling (8231) with 0 clamps */
    EldenLimiter lim;
    elden_limiter_init(&lim, 12u);
    elden_tone_init(&tone, 1000u, 100u, 0u, EldenToneStereo);
    int16_t out[4800 * 2];
    elden_tone_fill(&tone, pcm, 4800u);
    elden_limiter_run(&lim, pcm, out, 4800u);
    assert(lim.clamps == 0u);
    assert(lim.peak_in >= 32700u);
    assert(lim.peak_out <= (uint32_t)lim.ceiling && lim.peak_out >= (uint32_t)lim.ceiling - 10u);
    assert(lim.limited > 0u);
}

int main(void)
{
    test_aw88461_lifecycle();
    test_hw_i2c_pins_and_smmu();
    test_audioreach_gpr_and_dsp();
    printf("PASS: test_audio (all 3 suites OK: AW88461, I2C9/GCC/TLMM/SMMU, AudioReach/Tone/Limiter)\n");
    return 0;
}
