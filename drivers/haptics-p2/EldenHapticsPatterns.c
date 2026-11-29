/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual X-Axis Haptics (2x AW86937) Phase 2 semantic pattern engine & command parser.
 * Pure integer C11, zero FP/SIMD, zero static mutable globals (all tables const in __TEXT,__const). */
#include "EldenHapticsPatterns.h"
#include <string.h>

typedef struct {
    uint8_t gain;
    uint8_t duration_ms;
    uint8_t ram_loops;
    uint8_t gap_after_ms;
    uint8_t ch_mask;
    uint8_t prefer_ram;
} PatternStepSpec;

typedef struct {
    const char     *name;
    uint8_t         step_count;
    PatternStepSpec steps[ELDEN_HAPTICS_MAX_STEPS];
} PatternSpec;

/* All pattern tables live strictly in read-only __TEXT,__const.
 * Tuned for the 170.2 Hz resonant inline RAM waveform (5.875 ms/cycle) and default 75% user strength:
 * every step obeys gain <= 0x7f, duration_ms <= 30, ram_loops <= 4, total_active <= 58 ms. */
static const PatternSpec kPatterns[ELDEN_HAPTIC_PATTERN_COUNT] = {
    [ELDEN_HAPTIC_NONE] = { "none", 0u, {{0}} },
    [ELDEN_HAPTIC_SELECTION] = {
        "selection", 1u, {
            { 0x58u, 12u, 1u,  0u, ELDEN_HAPTICS_CH_BOTH, 1u },
        }
    },
    [ELDEN_HAPTIC_IMPACT_LIGHT] = {
        "light", 1u, {
            { 0x64u, 14u, 1u,  0u, ELDEN_HAPTICS_CH_BOTH, 1u },
        }
    },
    [ELDEN_HAPTIC_IMPACT_MEDIUM] = {
        "medium", 1u, {
            { 0x70u, 20u, 2u,  0u, ELDEN_HAPTICS_CH_BOTH, 1u },
        }
    },
    [ELDEN_HAPTIC_IMPACT_HEAVY] = {
        "heavy", 1u, {
            { 0x7fu, 30u, 4u,  0u, ELDEN_HAPTICS_CH_BOTH, 1u },
        }
    },
    [ELDEN_HAPTIC_IMPACT_RIGID] = {
        "rigid", 1u, {
            { 0x7fu, 14u, 1u,  0u, ELDEN_HAPTICS_CH_BOTH, 1u },
        }
    },
    [ELDEN_HAPTIC_IMPACT_SOFT] = {
        "soft", 1u, {
            { 0x68u, 24u, 3u,  0u, ELDEN_HAPTICS_CH_BOTH, 0u },
        }
    },
    [ELDEN_HAPTIC_NOTIFY_SUCCESS] = {
        "success", 2u, {
            { 0x64u, 14u, 1u, 65u, ELDEN_HAPTICS_CH_BOTH, 1u },
            { 0x7fu, 24u, 3u,  0u, ELDEN_HAPTICS_CH_BOTH, 1u },
        }
    },
    [ELDEN_HAPTIC_NOTIFY_WARNING] = {
        "warning", 2u, {
            { 0x78u, 20u, 2u, 90u, ELDEN_HAPTICS_CH_BOTH, 1u },
            { 0x64u, 14u, 1u,  0u, ELDEN_HAPTICS_CH_BOTH, 1u },
        }
    },
    [ELDEN_HAPTIC_NOTIFY_ERROR] = {
        "error", 3u, {
            { 0x6cu, 14u, 1u, 45u, ELDEN_HAPTICS_CH_BOTH, 1u },
            { 0x72u, 14u, 1u, 45u, ELDEN_HAPTICS_CH_BOTH, 1u },
            { 0x7fu, 30u, 4u,  0u, ELDEN_HAPTICS_CH_BOTH, 1u },
        }
    },
    [ELDEN_HAPTIC_TAP_LEFT] = {
        "left", 1u, {
            { 0x78u, 20u, 2u,  0u, ELDEN_HAPTICS_CH_LEFT, 1u },
        }
    },
    [ELDEN_HAPTIC_TAP_RIGHT] = {
        "right", 1u, {
            { 0x78u, 20u, 2u,  0u, ELDEN_HAPTICS_CH_RIGHT, 1u },
        }
    },
    [ELDEN_HAPTIC_STEREO_SWEEP] = {
        "sweep", 2u, {
            { 0x74u, 20u, 2u, 55u, ELDEN_HAPTICS_CH_LEFT,  1u },
            { 0x74u, 20u, 2u,  0u, ELDEN_HAPTICS_CH_RIGHT, 1u },
        }
    },
    [ELDEN_HAPTIC_CUSTOM] = { "custom", 0u, {{0}} },
};

static uint8_t scale_u8_pct(uint8_t base, unsigned pct, uint8_t max_val)
{
    if (base == 0u || pct == 0u) return 0u;
    if (pct > 100u) pct = 100u;
    unsigned v = ((unsigned)base * pct + 50u) / 100u;
    if (v == 0u) v = 1u;
    if (v > (unsigned)max_val) v = (unsigned)max_val;
    return (uint8_t)v;
}

static void apply_stereo_balance(uint8_t base_gain,
                                 uint8_t step_mask,
                                 uint8_t req_mask,
                                 uint8_t intensity,
                                 int8_t balance,
                                 uint8_t *out_l,
                                 uint8_t *out_r)
{
    const unsigned eff_intensity = (intensity == 0u) ? 100u : (intensity > 100u ? 100u : (unsigned)intensity);
    const uint8_t eff_mask = (req_mask != 0u) ? (uint8_t)(req_mask & ELDEN_HAPTICS_CH_BOTH) : step_mask;
    int bal = (int)balance;
    if (bal < -100) bal = -100;
    if (bal > 100)  bal = 100;

    unsigned pct_l = eff_intensity;
    unsigned pct_r = eff_intensity;
    if (bal < 0) {
        /* Panned left: attenuate right channel linearly to 0 at -100. */
        unsigned r_weight = (unsigned)(100 + bal);
        pct_r = (eff_intensity * r_weight + 50u) / 100u;
        if (r_weight == 0u) pct_r = 0u;
    } else if (bal > 0) {
        /* Panned right: attenuate left channel linearly to 0 at +100. */
        unsigned l_weight = (unsigned)(100 - bal);
        pct_l = (eff_intensity * l_weight + 50u) / 100u;
        if (l_weight == 0u) pct_l = 0u;
    }

    *out_l = (eff_mask & ELDEN_HAPTICS_CH_LEFT)
                 ? scale_u8_pct(base_gain, pct_l, AW86937_CONT_DRV1_LVL_MAX)
                 : 0u;
    *out_r = (eff_mask & ELDEN_HAPTICS_CH_RIGHT)
                 ? scale_u8_pct(base_gain, pct_r, AW86937_CONT_DRV1_LVL_MAX)
                 : 0u;
}

uint8_t elden_haptics_from_system_sound(uint32_t sound_id)
{
    switch (sound_id) {
    case 1104u: /* Keyboard Tock */
    case 1157u: /* Selection tick */
        return ELDEN_HAPTIC_SELECTION;
    case 1519u: /* kSystemSoundID_Peek */
        return ELDEN_HAPTIC_IMPACT_LIGHT;
    case 1520u: /* kSystemSoundID_Pop */
        return ELDEN_HAPTIC_IMPACT_MEDIUM;
    case 1521u: /* kSystemSoundID_Cancelled / TryAgain */
        return ELDEN_HAPTIC_NOTIFY_ERROR;
    case 1407u: /* Confirmation chime */
    case 1522u: /* Success feedback */
        return ELDEN_HAPTIC_NOTIFY_SUCCESS;
    case 4095u: /* kSystemSoundID_Vibrate */
        return ELDEN_HAPTIC_IMPACT_HEAVY;
    default:
        return ELDEN_HAPTIC_NONE;
    }
}

const char *elden_haptics_pattern_name(uint8_t pattern)
{
    if (pattern >= ELDEN_HAPTIC_PATTERN_COUNT || !kPatterns[pattern].name) {
        return "none";
    }
    return kPatterns[pattern].name;
}

int elden_haptics_build_sequence(const EldenHapticsRequest *req, EldenHapticsSequence *out)
{
    if (!req || !out) return -22;
    if (req->cmd_kind != ELDEN_HAPTIC_CMD_PLAY) return -22;
    if (req->pattern == ELDEN_HAPTIC_NONE || req->pattern >= ELDEN_HAPTIC_PATTERN_COUNT) return -22;
    if (req->channel_mask > ELDEN_HAPTICS_CH_BOTH) return -22;

    memset(out, 0, sizeof(*out));
    out->pattern = req->pattern;

    uint16_t active_ms = 0u;
    uint16_t wall_ms = 0u;

    if (req->pattern == ELDEN_HAPTIC_CUSTOM) {
        uint8_t gain = (req->custom_gain == 0u) ? 0x70u : req->custom_gain;
        if (gain > AW86937_CONT_DRV1_LVL_MAX) gain = AW86937_CONT_DRV1_LVL_MAX;
        uint8_t dur = (req->custom_ms == 0u) ? 20u : req->custom_ms;
        if (dur < ELDEN_HAPTICS_MIN_STEP_MS) dur = ELDEN_HAPTICS_MIN_STEP_MS;
        if (dur > ELDEN_HAPTICS_MAX_STEP_MS) dur = ELDEN_HAPTICS_MAX_STEP_MS;

        EldenHapticsStep *s = &out->steps[0];
        apply_stereo_balance(gain, ELDEN_HAPTICS_CH_BOTH, req->channel_mask,
                             req->intensity, req->balance, &s->gain_l, &s->gain_r);
        if (s->gain_l == 0u && s->gain_r == 0u) return -22;
        s->duration_ms = dur;
        /* Approximate 5.875 ms/cycle (170.2 Hz) for RAM loops (bounded 0..4). */
        unsigned loops = (dur >= 12u) ? ((unsigned)dur / 6u - 1u) : 0u;
        if (loops > ELDEN_HAPTICS_MAX_RAM_LOOPS) loops = ELDEN_HAPTICS_MAX_RAM_LOOPS;
        s->ram_loops = (uint8_t)loops;
        s->gap_after_ms = 0u;
        s->prefer_ram = (dur <= 24u) ? 1u : 0u;
        out->step_count = 1u;
        out->total_active_ms = dur;
        out->total_wall_ms = dur;
        return 0;
    }

    const PatternSpec *spec = &kPatterns[req->pattern];
    if (spec->step_count == 0u || spec->step_count > ELDEN_HAPTICS_MAX_STEPS) return -22;

    uint8_t emitted = 0u;
    for (uint8_t i = 0u; i < spec->step_count; ++i) {
        const PatternStepSpec *ps = &spec->steps[i];
        EldenHapticsStep *dst = &out->steps[emitted];

        uint8_t gl = 0u, gr = 0u;
        apply_stereo_balance(ps->gain, ps->ch_mask, req->channel_mask,
                             req->intensity, req->balance, &gl, &gr);
        if (gl == 0u && gr == 0u) {
            continue; /* Step muted by caller channel mask / balance */
        }

        uint8_t dur = ps->duration_ms;
        if (dur < ELDEN_HAPTICS_MIN_STEP_MS) dur = ELDEN_HAPTICS_MIN_STEP_MS;
        if (dur > ELDEN_HAPTICS_MAX_STEP_MS) dur = ELDEN_HAPTICS_MAX_STEP_MS;
        if ((unsigned)active_ms + (unsigned)dur > ELDEN_HAPTICS_MAX_ACTIVE_MS) {
            unsigned avail = (active_ms < ELDEN_HAPTICS_MAX_ACTIVE_MS)
                                 ? (ELDEN_HAPTICS_MAX_ACTIVE_MS - active_ms)
                                 : 0u;
            if (avail < ELDEN_HAPTICS_MIN_STEP_MS) break;
            dur = (uint8_t)avail;
        }

        uint8_t loops = ps->ram_loops;
        if (loops > ELDEN_HAPTICS_MAX_RAM_LOOPS) loops = ELDEN_HAPTICS_MAX_RAM_LOOPS;

        uint8_t gap = (i + 1u < spec->step_count) ? ps->gap_after_ms : 0u;
        if (gap > ELDEN_HAPTICS_MAX_GAP_MS) gap = ELDEN_HAPTICS_MAX_GAP_MS;
        if ((unsigned)wall_ms + (unsigned)dur + (unsigned)gap > ELDEN_HAPTICS_MAX_TOTAL_MS) {
            unsigned rem = (wall_ms + dur < ELDEN_HAPTICS_MAX_TOTAL_MS)
                               ? (ELDEN_HAPTICS_MAX_TOTAL_MS - (wall_ms + dur))
                               : 0u;
            gap = (uint8_t)(rem > ELDEN_HAPTICS_MAX_GAP_MS ? ELDEN_HAPTICS_MAX_GAP_MS : rem);
        }

        dst->gain_l = gl;
        dst->gain_r = gr;
        dst->duration_ms = dur;
        dst->ram_loops = loops;
        dst->gap_after_ms = gap;
        dst->prefer_ram = ps->prefer_ram ? 1u : 0u;

        active_ms = (uint16_t)(active_ms + dur);
        wall_ms = (uint16_t)(wall_ms + dur + gap);
        ++emitted;
    }

    if (emitted == 0u) return -22;
    /* Final emitted step never carries a trailing silence gap. */
    if (out->steps[emitted - 1u].gap_after_ms != 0u) {
        wall_ms = (uint16_t)(wall_ms - out->steps[emitted - 1u].gap_after_ms);
        out->steps[emitted - 1u].gap_after_ms = 0u;
    }
    out->step_count = emitted;
    out->total_active_ms = active_ms;
    out->total_wall_ms = wall_ms;
    return 0;
}

static bool parse_i32_token(const char *s, size_t len, int32_t *out)
{
    if (!s || len == 0u || len > 11u) return false;
    size_t i = 0u;
    bool neg = false;
    if (s[0] == '-') {
        neg = true;
        i = 1u;
    } else if (s[0] == '+') {
        i = 1u;
    }
    if (i >= len) return false;

    uint32_t base = 10u;
    if (!neg && len - i > 2u && s[i] == '0' && (s[i + 1u] == 'x' || s[i + 1u] == 'X')) {
        base = 16u;
        i += 2u;
        if (i >= len) return false;
    }

    uint64_t acc = 0u;
    for (; i < len; ++i) {
        char c = s[i];
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (base == 16u && c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
        else if (base == 16u && c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else return false;
        acc = acc * base + d;
        if (acc > 0x7fffffffULL) return false;
    }

    *out = neg ? -(int32_t)acc : (int32_t)acc;
    return true;
}

static bool eq_ci(const char *a, size_t alen, const char *lit)
{
    size_t llen = strlen(lit);
    if (alen != llen) return false;
    for (size_t i = 0u; i < alen; ++i) {
        char ca = a[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (ca != lit[i]) return false;
    }
    return true;
}

int elden_haptics_parse_cmd(const char *cmd, size_t len, EldenHapticsRequest *out)
{
    if (!cmd || !out) return -22;
    /* Strip trailing NULs and ASCII whitespace, plus leading whitespace. */
    while (len > 0u && (cmd[len - 1u] == '\0' || cmd[len - 1u] == '\n' ||
                        cmd[len - 1u] == '\r' || cmd[len - 1u] == ' ' || cmd[len - 1u] == '\t')) {
        --len;
    }
    while (len > 0u && (*cmd == ' ' || *cmd == '\t')) {
        ++cmd;
        --len;
    }
    if (len == 0u || len > 63u) return -22;

    /* Split on ':' into at most 5 tokens (reject extra tokens). */
    const char *tok[5];
    size_t tlen[5];
    unsigned ntok = 0u;
    size_t pos = 0u;
    while (pos <= len) {
        if (ntok >= 5u) return -22;
        size_t start = pos;
        while (pos < len && cmd[pos] != ':') ++pos;
        tok[ntok] = cmd + start;
        tlen[ntok] = pos - start;
        ++ntok;
        if (pos >= len) break;
        ++pos; /* consume ':' */
    }
    if (ntok == 0u || tlen[0] == 0u) return -22;

    memset(out, 0, sizeof(*out));

    /* Control commands: "stop" and "play:<0|1|2>". */
    if (eq_ci(tok[0], tlen[0], "stop")) {
        if (ntok != 1u) return -22;
        out->cmd_kind = ELDEN_HAPTIC_CMD_STOP;
        return 0;
    }
    if (eq_ci(tok[0], tlen[0], "play")) {
        int32_t pm = 0;
        if (ntok != 2u || !parse_i32_token(tok[1], tlen[1], &pm) || pm < 0 || pm > 2) return -22;
        out->cmd_kind = ELDEN_HAPTIC_CMD_SET_PLAY;
        out->play_mode = (uint8_t)pm;
        return 0;
    }

    out->cmd_kind = ELDEN_HAPTIC_CMD_PLAY;

    /* Custom bounded pulse: "custom:<gain>[:<ms>[:<balance>[:<mask>]]]". */
    if (eq_ci(tok[0], tlen[0], "custom")) {
        if (ntok < 2u || ntok > 5u) return -22;
        int32_t gain = 0, ms = 18, bal = 0, mask = 0;
        if (!parse_i32_token(tok[1], tlen[1], &gain) || gain < 1 || gain > (int32_t)AW86937_CONT_DRV1_LVL_MAX) {
            return -22;
        }
        if (ntok >= 3u && tlen[2] > 0u) {
            if (!parse_i32_token(tok[2], tlen[2], &ms) || ms < (int32_t)ELDEN_HAPTICS_MIN_STEP_MS ||
                ms > (int32_t)ELDEN_HAPTICS_MAX_STEP_MS) {
                return -22;
            }
        }
        if (ntok >= 4u && tlen[3] > 0u) {
            if (!parse_i32_token(tok[3], tlen[3], &bal) || bal < -100 || bal > 100) return -22;
        }
        if (ntok >= 5u && tlen[4] > 0u) {
            if (!parse_i32_token(tok[4], tlen[4], &mask) || mask < 0 || mask > (int32_t)ELDEN_HAPTICS_CH_BOTH) {
                return -22;
            }
        }
        out->pattern = ELDEN_HAPTIC_CUSTOM;
        out->custom_gain = (uint8_t)gain;
        out->custom_ms = (uint8_t)ms;
        out->balance = (int8_t)bal;
        out->channel_mask = (uint8_t)mask;
        return 0;
    }

    /* Apple AudioServicesSystemSoundID: "sys:<sound_id>[:<intensity>[:<balance>]]". */
    unsigned opt_idx = 1u;
    if (eq_ci(tok[0], tlen[0], "sys")) {
        if (ntok < 2u || ntok > 4u) return -22;
        int32_t sid = 0;
        if (!parse_i32_token(tok[1], tlen[1], &sid) || sid <= 0) return -22;
        uint8_t pat = elden_haptics_from_system_sound((uint32_t)sid);
        if (pat == ELDEN_HAPTIC_NONE) return -22;
        out->pattern = pat;
        opt_idx = 2u;
    } else {
        /* Named semantic intent OR numeric pattern ID (1..12). */
        uint8_t found = ELDEN_HAPTIC_NONE;
        for (uint8_t p = 1u; p < ELDEN_HAPTIC_CUSTOM; ++p) {
            if (kPatterns[p].name && eq_ci(tok[0], tlen[0], kPatterns[p].name)) {
                found = p;
                break;
            }
        }
        if (found == ELDEN_HAPTIC_NONE) {
            int32_t id = 0;
            if (!parse_i32_token(tok[0], tlen[0], &id) || id < 1 || id >= (int32_t)ELDEN_HAPTIC_CUSTOM) {
                return -22;
            }
            found = (uint8_t)id;
        }
        out->pattern = found;
        opt_idx = 1u;
    }

    if (ntok > opt_idx + 3u) return -22;
    if (ntok > opt_idx && tlen[opt_idx] > 0u) {
        int32_t inten = 0;
        if (!parse_i32_token(tok[opt_idx], tlen[opt_idx], &inten) || inten < 0 || inten > 100) return -22;
        out->intensity = (uint8_t)inten;
    }
    if (ntok > opt_idx + 1u && tlen[opt_idx + 1u] > 0u) {
        int32_t bal = 0;
        if (!parse_i32_token(tok[opt_idx + 1u], tlen[opt_idx + 1u], &bal) || bal < -100 || bal > 100) return -22;
        out->balance = (int8_t)bal;
    }
    if (ntok > opt_idx + 2u && tlen[opt_idx + 2u] > 0u) {
        int32_t mask = 0;
        if (!parse_i32_token(tok[opt_idx + 2u], tlen[opt_idx + 2u], &mask) ||
            mask < 0 || mask > (int32_t)ELDEN_HAPTICS_CH_BOTH) {
            return -22;
        }
        out->channel_mask = (uint8_t)mask;
    }

    return 0;
}

int elden_haptics_budget_charge(EldenHapticsBudget *budget, uint64_t now_ms, uint16_t active_ms)
{
    if (!budget || active_ms == 0u || active_ms > ELDEN_HAPTICS_MAX_ACTIVE_MS) return -22;

    if (budget->accepted > 0u && now_ms >= budget->last_trigger_ms &&
        (now_ms - budget->last_trigger_ms) < ELDEN_HAPTICS_COOLDOWN_MS) {
        ++budget->throttled;
        return -11; /* -EAGAIN: cooldown active */
    }

    if (budget->window_start_ms == 0u || now_ms < budget->window_start_ms ||
        (now_ms - budget->window_start_ms) >= ELDEN_HAPTICS_BUDGET_WINDOW_MS) {
        budget->window_start_ms = now_ms;
        budget->window_active_ms = 0u;
    }

    if (budget->window_active_ms + (uint32_t)active_ms > ELDEN_HAPTICS_BUDGET_MAX_MS) {
        ++budget->throttled;
        return -11; /* -EAGAIN: thermal/duty-cycle budget exceeded */
    }

    budget->window_active_ms += (uint32_t)active_ms;
    budget->last_trigger_ms = now_ms;
    ++budget->accepted;
    return 0;
}

int elden_haptics_play_sequence(EldenAw86937 *left,
                                EldenAw86937 *right,
                                const EldenHapticsSequence *seq,
                                uint8_t play_mode,
                                void (*sleep_ms)(void *ctx, unsigned ms),
                                void *sleep_ctx,
                                const volatile uint32_t *cancel_flag)
{
    if (!seq || !sleep_ms || seq->step_count == 0u || seq->step_count > ELDEN_HAPTICS_MAX_STEPS) {
        return -22;
    }
    if (seq->total_active_ms > ELDEN_HAPTICS_MAX_ACTIVE_MS ||
        seq->total_wall_ms > ELDEN_HAPTICS_MAX_TOTAL_MS) {
        return -22;
    }

    bool any_played = false;
    uint32_t cumulative_active = 0u;

    for (uint8_t i = 0u; i < seq->step_count; ++i) {
        if (cancel_flag && __atomic_load_n(cancel_flag, __ATOMIC_ACQUIRE) != 0u) {
            return -4; /* -EINTR */
        }

        const EldenHapticsStep *st = &seq->steps[i];
        const bool use_l = (left != NULL && left->probed && !left->faulted && st->gain_l > 0u);
        const bool use_r = (right != NULL && right->probed && !right->faulted && st->gain_r > 0u);
        if (!use_l && !use_r) {
            continue;
        }
        any_played = true;

        uint8_t dur = st->duration_ms;
        if (dur < ELDEN_HAPTICS_MIN_STEP_MS) dur = ELDEN_HAPTICS_MIN_STEP_MS;
        if (dur > ELDEN_HAPTICS_MAX_STEP_MS) dur = ELDEN_HAPTICS_MAX_STEP_MS;
        if (cumulative_active + dur > ELDEN_HAPTICS_MAX_ACTIVE_MS) {
            break;
        }
        cumulative_active += dur;

        uint8_t loops = (st->ram_loops > ELDEN_HAPTICS_MAX_RAM_LOOPS)
                            ? ELDEN_HAPTICS_MAX_RAM_LOOPS
                            : st->ram_loops;

        bool want_ram = false;
        if (play_mode == ELDEN_HAPTICS_PLAY_PREFER_RAM) {
            want_ram = true;
        } else if (play_mode == ELDEN_HAPTICS_PLAY_AUTO_CONT) {
            want_ram = (st->prefer_ram != 0u);
        }
        const bool use_ram = want_ram &&
                             (!use_l || left->ram_loaded) &&
                             (!use_r || right->ram_loaded);

        int rc_l = 0, rc_r = 0;
        bool armed_l = false, armed_r = false;
        bool started_l = false, started_r = false;

        /* Phase 1: Arm active motors first so all I2C register setup finishes before GO. */
        if (use_ram) {
            if (use_l) {
                uint8_t g = (st->gain_l > AW86937_RAM_GAIN_MAX) ? AW86937_RAM_GAIN_MAX : st->gain_l;
                rc_l = elden_aw86937_ram_arm(left, g, loops);
                armed_l = (rc_l == 0);
            }
            if (use_r) {
                uint8_t g = (st->gain_r > AW86937_RAM_GAIN_MAX) ? AW86937_RAM_GAIN_MAX : st->gain_r;
                rc_r = elden_aw86937_ram_arm(right, g, loops);
                armed_r = (rc_r == 0);
            }
        } else {
            if (use_l) {
                uint8_t g = (st->gain_l > AW86937_CONT_DRV1_LVL_MAX) ? AW86937_CONT_DRV1_LVL_MAX : st->gain_l;
                rc_l = elden_aw86937_cont_arm(left, g);
                armed_l = (rc_l == 0);
            }
            if (use_r) {
                uint8_t g = (st->gain_r > AW86937_CONT_DRV1_LVL_MAX) ? AW86937_CONT_DRV1_LVL_MAX : st->gain_r;
                rc_r = elden_aw86937_cont_arm(right, g);
                armed_r = (rc_r == 0);
            }
        }

        /* Phase 2: Issue PLAYCFG4 GO back-to-back (~0.1 ms L/R skew = ~6 deg at 170 Hz). */
        if ((!use_l || armed_l) && (!use_r || armed_r)) {
            if (armed_l) {
                rc_l = elden_aw86937_go(left);
                started_l = (rc_l == 0);
            }
            if (armed_r) {
                rc_r = elden_aw86937_go(right);
                started_r = (rc_r == 0);
            }
        }

        /* Poll SYSINT/GLBRD5 in 5 ms slices; abort immediately on cancel or hardware fault. */
        bool canceled = false;
        unsigned rem = dur;
        while (rem > 0u && (started_l || started_r)) {
            if (cancel_flag && __atomic_load_n(cancel_flag, __ATOMIC_ACQUIRE) != 0u) {
                canceled = true;
                break;
            }
            unsigned slice = (rem > 5u) ? 5u : rem;
            sleep_ms(sleep_ctx, slice);
            rem -= slice;

            bool done_l = !started_l;
            bool done_r = !started_r;
            if (started_l && rc_l == 0) {
                uint8_t glb = 0xffu, sint = 0u;
                int chk = elden_aw86937_check_status(left, &glb, &sint);
                if (chk != 0) {
                    rc_l = chk;
                    break;
                }
                if (use_ram && ((sint & AW86937_SYSINT_DONEI) ||
                                (glb & AW86937_GLBRD5_STATE_MASK) == AW86937_GLBRD5_STANDBY)) {
                    done_l = true;
                }
            }
            if (started_r && rc_r == 0) {
                uint8_t glb = 0xffu, sint = 0u;
                int chk = elden_aw86937_check_status(right, &glb, &sint);
                if (chk != 0) {
                    rc_r = chk;
                    break;
                }
                if (use_ram && ((sint & AW86937_SYSINT_DONEI) ||
                                (glb & AW86937_GLBRD5_STATE_MASK) == AW86937_GLBRD5_STANDBY)) {
                    done_r = true;
                }
            }
            if (use_ram && done_l && done_r) {
                break;
            }
        }

        /* Mandatory AW86937 2-step STOP + post-stop status verify on EVERY active channel. */
        if (use_l) {
            int sl = elden_aw86937_stop(left);
            if (rc_l == 0) rc_l = sl;
            int cl = elden_aw86937_check_status(left, NULL, NULL);
            if (rc_l == 0) rc_l = cl;
        }
        if (use_r) {
            int sr = elden_aw86937_stop(right);
            if (rc_r == 0) rc_r = sr;
            int cr = elden_aw86937_check_status(right, NULL, NULL);
            if (rc_r == 0) rc_r = cr;
        }

        if (canceled) return -4;
        if (rc_l != 0) return rc_l;
        if (rc_r != 0) return rc_r;

        /* Inter-step silence gap (poll cancel in 10 ms slices). */
        if (i + 1u < seq->step_count && st->gap_after_ms > 0u) {
            unsigned gap = (st->gap_after_ms > ELDEN_HAPTICS_MAX_GAP_MS)
                               ? ELDEN_HAPTICS_MAX_GAP_MS
                               : (unsigned)st->gap_after_ms;
            while (gap > 0u) {
                if (cancel_flag && __atomic_load_n(cancel_flag, __ATOMIC_ACQUIRE) != 0u) {
                    return -4;
                }
                unsigned slice = (gap > 10u) ? 10u : gap;
                sleep_ms(sleep_ctx, slice);
                gap -= slice;
            }
        }
    }

    return any_played ? 0 : -19;
}
