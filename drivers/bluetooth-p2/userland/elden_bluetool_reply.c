/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure testable bootstrap state evaluation & 25s polling for elden-bluetool (24B156). */
#include "elden_bluetool_reply.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static int addr_matches(const char *text, const uint8_t addr[6])
{
    bool same = true;
    for (unsigned i = 0; i < 6u; ++i) {
        if (!text[0] || !text[1]) return EINVAL;
        const int hi = hex_nibble(text[0]);
        const int lo = hex_nibble(text[1]);
        if (hi < 0 || lo < 0) return EINVAL;
        if (((hi << 4) | lo) != addr[i]) same = false;
        const char sep = (i == 5u) ? '\0' : ':';
        if (text[2] != sep) return EINVAL;
        if (i != 5u) text += 3;
    }
    return same ? 0 : EADDRNOTAVAIL;
}

static bool valid_identity(const EldenBtBootStatus *s)
{
    unsigned nz = 0u, not_ff = 0u;
    for (unsigned i = 0; i < 6u; ++i) {
        nz |= s->bdaddr[i];
        not_ff |= (uint8_t)(s->bdaddr[i] ^ 0xffu);
    }
    return s->manufacturer == ELDEN_BT_QCA_MANUFACTURER &&
           s->patch_version != 0u && nz != 0u && not_ff != 0u;
}

EldenBlueToolReply elden_bluetool_eval(const char *msg_id,
                                       const char *script,
                                       const char *requested_addr,
                                       const EldenBtBootStatus *s,
                                       size_t bytes,
                                       int read_errno)
{
    const EldenBlueToolReply fail_notsup = { ENOTSUP, false, 0, 0 };
    if (!msg_id || strcmp(msg_id, "RunBuiltinScript") != 0) return fail_notsup;
    if (!script || (strcmp(script, "boot") != 0 &&
                    strcmp(script, "init") != 0 &&
                    strcmp(script, "deepsleep") != 0)) {
        return (EldenBlueToolReply){ EINVAL, false, 0, 0 };
    }
    if (read_errno) return (EldenBlueToolReply){ read_errno, false, 0, 0 };
    if (!s || bytes != sizeof(*s) || s->version != ELDEN_BT_BOOT_ABI_VERSION ||
        s->reserved != 0u || s->state > EldenBtBootFailed) {
        return (EldenBlueToolReply){ EPROTO, false, 0, 0 };
    }

    const bool has_id = valid_identity(s);

    if (strcmp(script, "deepsleep") == 0) {
        if (s->state == EldenBtBootOff) {
            return (EldenBlueToolReply){ 0, false, 0, 0 };
        }
        return (EldenBlueToolReply){ ENOTSUP, false, 0, 0 };
    }

    if (s->state == EldenBtBootStarting) {
        return (EldenBlueToolReply){ EAGAIN, false, 0, 0 };
    }
    if (s->state == EldenBtBootFailed) {
        return (EldenBlueToolReply){ EIO, false, 0, 0 };
    }
    if (s->state == EldenBtBootOff) {
        return (EldenBlueToolReply){ ENETDOWN, false, 0, 0 };
    }

    /* EldenBtBootReady */
    if (!has_id) return (EldenBlueToolReply){ EPROTO, false, 0, 0 };
    if (requested_addr) {
        const int mrc = addr_matches(requested_addr, s->bdaddr);
        if (mrc) return (EldenBlueToolReply){ mrc, false, 0, 0 };
    }
    return (EldenBlueToolReply){ 0, true, s->manufacturer, s->patch_version };
}

EldenBlueToolReply elden_bluetool_poll(const char *msg_id,
                                       const char *script,
                                       const char *requested_addr,
                                       EldenBlueToolReadFn read_fn,
                                       EldenBlueToolSleepFn sleep_fn,
                                       void *ctx,
                                       unsigned step_ms,
                                       unsigned max_wait_ms,
                                       EldenBtBootStatus *last_status)
{
    if (!read_fn) return (EldenBlueToolReply){ EINVAL, false, 0, 0 };
    if (step_ms == 0u) step_ms = EldenBlueToolPollStepMs;

    unsigned waited = 0u;
    for (;;) {
        EldenBtBootStatus st = {0};
        size_t bytes = sizeof(st);
        const int rerr = read_fn(ctx, &st, &bytes);
        if (last_status) *last_status = st;
        const EldenBlueToolReply r = elden_bluetool_eval(msg_id, script, requested_addr, &st, bytes, rerr);
        if (r.error != EAGAIN) return r;
        if (waited >= max_wait_ms) return (EldenBlueToolReply){ ETIMEDOUT, false, 0, 0 };
        const unsigned dt = (max_wait_ms - waited < step_ms) ? (max_wait_ms - waited) : step_ms;
        if (sleep_fn) sleep_fn(ctx, dt);
        waited += dt;
    }
}

size_t elden_bluetool_format_firmware(char *dst, size_t cap, uint16_t patch_version)
{
    if (!dst || cap == 0u) return 0u;
    const int n = snprintf(dst, cap, "WCN7861 patch 0x%04x", (unsigned)patch_version);
    if (n < 0 || (size_t)n >= cap) return 0u;
    return (size_t)n;
}
