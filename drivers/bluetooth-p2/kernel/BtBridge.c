/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* WCN7861 H4 Stream Bridge for 24B156 Phase 2.
 * Compact string footprint (<= 160 B __cstring), zero static mutable state. */
#include "BtBridge.h"
#include "BtTlv.h"
#include "BtUtil.h"

enum {
    NoteConnect = 0,
    NoteRefused,
    NoteGone,
    NoteVsc,
    NoteReady,
    NoteUp,
    NoteRefusedCmd,
    NoteInitSlow,
    NoteGuard,
    NoteLeMask,
    NoteLeAdv,
};

enum {
    kRingMask              = PbBridgeRingBytes - 1,
    kRingFlagInternal      = 0x8000u,
    kRingFlagXlat          = 0x4000u,
    kRingLenMask           = 0x3fffu,
    kOpReadSupportedCmds   = 0x1002u,
    kOpLeSetEventMask      = 0x2001u,
    kOpLeSetRandAddr       = 0x2005u,
    kOpLeSetAdvParams      = 0x2006u,
    kOpLeReadAdvTxPower    = 0x2007u,
    kOpLeSetAdvData        = 0x2008u,
    kOpLeSetScanRspData    = 0x2009u,
    kOpLeSetAdvEnable      = 0x200au,
    kOpLeSetAdvSetRandAddr = 0x2035u,
    kOpLeSetExtAdvParams   = 0x2036u,
    kOpLeSetExtAdvData     = 0x2037u,
    kOpLeSetExtScanRspData = 0x2038u,
    kOpLeSetExtAdvEnable   = 0x2039u,
    kLeSubEvtAdvSetTerm    = 0x12u,
    kEvtConnComplete       = 0x03u,
    kEvtDisconnComplete    = 0x05u,
    kEvtSyncConnComplete   = 0x2cu,
    kAclHandleMax          = 0x0effu,
    kDebugHandleMasked     = PbDebugHandle & 0x0fffu,
};

/* Standard BLE 4.1-5.1 LE meta-event mask matching UniXNU/QcaBluetooth#6 (279e1ca):
 * bits 0-6 (4.0 base + Remote Conn Param Req + Data Length Change), bit 9 (Enhanced Conn Complete),
 * bits 11-15 (PHY Update, Extended Adv Report, Periodic Adv Sync/Report/Lost),
 * bits 17-18 (Adv Set Terminated / Scan Req Received), bit 23 (PAST Received). */
#define kBle5LeEventMask UINT64_C(0x0086fa7f)

static void lock(PbBridge *b) { b->io->lock(b->io->ctx, 1); }
static void unlock(PbBridge *b) { b->io->lock(b->io->ctx, 0); }
static uint64_t now_ms(PbBridge *b) { return b->io->now_ms(b->io->ctx); }

static uint32_t ring_used(const PbRing *r) { return r->tail - r->head; }
static uint32_t ring_free(const PbRing *r) { return PbBridgeRingBytes - ring_used(r); }
static void ring_clear(PbRing *r) { r->head = r->tail; }

static void ring_in(PbRing *r, const uint8_t *data, uint32_t bytes)
{
    for (uint32_t i = 0; i < bytes; ++i) r->data[r->tail++ & kRingMask] = data[i];
}

static int ring_put_flags(PbRing *r, const uint8_t *data, uint32_t bytes, uint16_t flags)
{
    if (bytes == 0 || bytes > PbH4FrameMax || ring_free(r) < bytes + 2u) return 0;
    const uint16_t hdr = (uint16_t)((bytes & kRingLenMask) | (flags & (uint16_t)(kRingFlagInternal | kRingFlagXlat)));
    const uint8_t sz[2] = { (uint8_t)hdr, (uint8_t)(hdr >> 8) };
    ring_in(r, sz, 2u);
    ring_in(r, data, bytes);
    return 1;
}

static int ring_put(PbRing *r, const uint8_t *data, uint32_t bytes)
{
    return ring_put_flags(r, data, bytes, 0u);
}

static uint32_t ring_peek_flags(const PbRing *r, uint8_t *out, uint16_t *flags_out)
{
    if (!ring_used(r)) {
        if (flags_out) *flags_out = 0u;
        return 0;
    }
    const uint16_t hdr = (uint16_t)((uint32_t)r->data[r->head & kRingMask] |
                                    ((uint32_t)r->data[(r->head + 1u) & kRingMask] << 8));
    const uint32_t bytes = (uint32_t)(hdr & kRingLenMask);
    if (flags_out) *flags_out = (uint16_t)(hdr & (uint16_t)(kRingFlagInternal | kRingFlagXlat));
    for (uint32_t i = 0; i < bytes; ++i) out[i] = r->data[(r->head + 2u + i) & kRingMask];
    return bytes;
}

static uint32_t ring_peek(const PbRing *r, uint8_t *out)
{
    return ring_peek_flags(r, out, NULL);
}

static void ring_drop(PbRing *r, uint32_t bytes) { r->head += bytes + 2u; }

static void clear_le_adv_state(PbBridge *b)
{
    pb_zero(b->le_rand_addr, sizeof(b->le_rand_addr));
    b->le_rand_addr_valid = 0u;
    b->le_adv_rand_dirty = 0u;
    b->le_adv_emulated = 0u;
    b->le_adv_handle_ready = 0u;
    b->le_adv_enabled = 0u;
    b->le_adv_tx_enabled = 0u;
    b->le_adv_scannable = 0u;
    b->le_adv_directed = 0u;
    b->le_adv_own_addr_type = 0u;
    b->xlat_adv_enable_pend = 0u;
    b->own_internal_op = 0u;
    b->xlat_wire_op = 0u;
    b->xlat_orig_op = 0u;
}

static void acl_clear(PbBridge *b)
{
    pb_zero(b->acl_handles, sizeof(b->acl_handles));
    __atomic_store_n(&b->acl_count, 0u, __ATOMIC_RELEASE);
}

static void acl_add(PbBridge *b, uint16_t handle)
{
    if (handle > kAclHandleMax || handle == kDebugHandleMasked) return;
    for (uint32_t i = 0; i < b->acl_count; ++i) {
        if (b->acl_handles[i] == handle) return;
    }
    if (b->acl_count < PbBridgeMaxAclHandles) {
        b->acl_handles[b->acl_count] = handle;
        __atomic_store_n(&b->acl_count, b->acl_count + 1u, __ATOMIC_RELEASE);
    }
}

static void acl_remove(PbBridge *b, uint16_t handle)
{
    for (uint32_t i = 0; i < b->acl_count; ++i) {
        if (b->acl_handles[i] == handle) {
            const uint32_t last = b->acl_count - 1u;
            b->acl_handles[i] = b->acl_handles[last];
            b->acl_handles[last] = 0u;
            __atomic_store_n(&b->acl_count, last, __ATOMIC_RELEASE);
            return;
        }
    }
}

static void snoop_acl_event(PbBridge *b, const uint8_t *f, uint32_t bytes)
{
    if (f[0] != PbH4Evt || bytes < 6u) return;
    const uint8_t evt = f[1];
    if (evt == kEvtConnComplete || evt == kEvtSyncConnComplete) {
        if (f[3] == 0u) {
            const uint16_t handle = (uint16_t)((f[4] | ((uint16_t)f[5] << 8)) & 0x0fffu);
            acl_add(b, handle);
        }
    } else if (evt == kEvtDisconnComplete) {
        if (f[3] == 0u) {
            const uint16_t handle = (uint16_t)((f[4] | ((uint16_t)f[5] << 8)) & 0x0fffu);
            acl_remove(b, handle);
        }
    }
}

static uint16_t xlat_legacy_op(uint16_t wire_op)
{
    switch (wire_op) {
    case kOpLeSetExtAdvParams:   return kOpLeSetAdvParams;
    case kOpLeSetExtAdvData:     return kOpLeSetAdvData;
    case kOpLeSetExtScanRspData: return kOpLeSetScanRspData;
    case kOpLeSetExtAdvEnable:   return kOpLeSetAdvEnable;
    default:                     return 0u;
    }
}

static void note(PbBridge *b, uint32_t kind, uint32_t a, uint32_t c)
{
    if (b->note_tail - b->note_head == PbBridgeNotes) {
        b->notes_lost++;
        return;
    }
    PbBridgeNote *n = &b->notes[b->note_tail++ % PbBridgeNotes];
    n->kind = kind;
    n->a = a;
    n->b = c;
}

static void say(PbBridge *b, const PbBridgeNote *n)
{
    if (!b->io->log) return;
    static const char kTags[] = "crgvurxigme"; /* compact tag per note kind */
    char line[128];
    PbText t;
    pb_text_start(&t, line, sizeof(line));
    pb_text_str(&t, "BTB:");
    pb_text_char(&t, n->kind < 11u ? kTags[n->kind] : '?');
    if (n->kind == NoteVsc || n->kind == NoteRefusedCmd) {
        pb_text_kx(&t, "op", n->a);
        pb_text_kx(&t, "v", n->b);
    } else if (n->kind == NoteLeMask || n->kind == NoteLeAdv) {
        pb_text_kx(&t, "a", n->a);
        pb_text_kx(&t, "b", n->b);
    } else {
        pb_text_kd(&t, "a", n->a);
        pb_text_kd(&t, "b", n->b);
    }
    if (n->kind == NoteGuard || n->kind == NoteGone) {
        for (unsigned i = PbBridgeRecent; i > 0; --i) {
            if (b->recent_count < i) continue;
            pb_text_char(&t, ' ');
            pb_text_hex(&t, b->recent[(b->recent_count - i) % PbBridgeRecent]);
        }
    }
    b->io->log(b->io->ctx, line);
}

static void report(PbBridge *b)
{
    for (;;) {
        lock(b);
        if (b->note_head == b->note_tail) {
            unlock(b);
            return;
        }
        const PbBridgeNote n = b->notes[b->note_head++ % PbBridgeNotes];
        unlock(b);
        say(b, &n);
    }
}

static void trip(PbBridge *b, unsigned why)
{
    if (b->guard) return;
    b->guard = (uint8_t)why;
    b->link = PbLinkDead;
    b->kill_pid = (why != PbGuardDown && b->client) ? b->pid : 0;
    acl_clear(b);
    ring_clear(&b->to_uart);
    note(b, NoteGuard, why, b->pending);
    if (b->io->wake_room) b->io->wake_room(b->io->ctx);
    if (b->io->kick) b->io->kick(b->io->ctx);
}

static void flush_client(PbBridge *b)
{
    while (ring_used(&b->to_client)) {
        if (!b->client) {
            ring_clear(&b->to_client);
            return;
        }
        const uint32_t bytes = ring_peek(&b->to_client, b->scratch);
        const int rc = b->io->client_put(b->io->ctx, b->unit, b->scratch, bytes);
        if (rc > 0) {
            b->put_full++;
            return;
        }
        ring_drop(&b->to_client, bytes);
        if (rc < 0) b->put_lost++;
        else b->frames_up++;
    }
}

static int room_for(PbBridge *b, PbRing *r, uint32_t bytes)
{
    const uint64_t until = now_ms(b) + PbBridgeRoomMs;
    while (ring_free(r) < bytes + 2u) {
        if (!b->client || b->link == PbLinkDead || now_ms(b) >= until) return 0;
        b->io->wait_room(b->io->ctx, PbBridgeWaitStepMs);
        if (r == &b->to_client) flush_client(b);
    }
    return 1;
}

static void answer(PbBridge *b, const uint8_t *reply, uint32_t bytes)
{
    if (room_for(b, &b->to_client, bytes) && ring_put(&b->to_client, reply, bytes))
        flush_client(b);
    else
        b->tx_dropped++;
}

static void remember_vsc(PbBridge *b, uint16_t opcode)
{
    b->vsc_answered++;
    for (uint32_t i = 0; i < b->vsc_kinds; ++i)
        if (b->vsc[i] == opcode) return;
    if (b->vsc_kinds < PbBridgeVscMax) b->vsc[b->vsc_kinds++] = opcode;
    note(b, NoteVsc, opcode, b->vsc_kinds);
}

static void stack_ready(PbBridge *b, uint64_t now)
{
    if (!b->client) return;
    b->ready = 1u;
    b->failed_starts = 0;
    if (!b->ready_noted) {
        b->ready_noted = 1u;
        note(b, NoteReady, (uint32_t)(now - b->connected_at), 0u);
    }
}

static int is_explicit_qca_vsc(uint16_t op)
{
    return op == PbOpEdl || op == PbOpAddOn || op == PbOpLog;
}

static int translate_le_adv_tx(PbBridge *b, uint16_t op, const uint8_t *p, uint32_t bytes)
{
    if (op == kOpLeSetRandAddr && bytes == 10u && p[3] == 6u) {
        pb_copy(b->le_rand_addr, &p[4], 6u);
        b->le_rand_addr_valid = 1u;
        b->le_adv_rand_dirty = 1u;
        return 0; /* pass 0x2005 through untouched */
    }
    if (op == kOpLeSetExtAdvParams && bytes >= 5u && p[4] == 0u) {
        /* Client is taking native ownership of handle 0; stop legacy emulation on handle 0. */
        b->le_adv_emulated = 0u;
        b->le_adv_handle_ready = 0u;
        b->le_adv_enabled = 0u;
        b->le_adv_tx_enabled = 0u;
        return 0;
    }
    if (op == kOpLeReadAdvTxPower && bytes == 4u && p[3] == 0u) {
        const uint8_t rsp[8] = { PbH4Evt, PbEvtCommandComplete, 5u, 1u, 0x07u, 0x20u, 0x00u, 0x00u };
        b->le_adv_xlat++;
        answer(b, rsp, sizeof(rsp));
        return 1;
    }
    if (op == kOpLeSetAdvParams && bytes == 19u && p[3] == 15u) {
        if (b->link == PbLinkDead) {
            b->tx_dropped++;
            return 1;
        }
        /* Reserve room atomically for optional pre-disable (6+2) + 0x2036 (29+2) before enqueuing. */
        if (!room_for(b, &b->to_uart, 8u + 29u)) {
            b->tx_dropped++;
            return 1;
        }
        if (b->le_adv_enabled || b->le_adv_tx_enabled ||
            (b->xlat_wire_op == kOpLeSetExtAdvEnable && b->xlat_adv_enable_pend)) {
            const uint8_t dis[6] = { PbH4Cmd, 0x39u, 0x20u, 0x02u, 0x00u, 0x00u };
            (void)ring_put_flags(&b->to_uart, dis, sizeof(dis), kRingFlagInternal);
            b->le_adv_enabled = 0u;
            b->le_adv_tx_enabled = 0u;
        }
        uint16_t props = 0x0010u;
        uint8_t scannable = 0u;
        uint8_t directed = 0u;
        switch (p[8]) {
        case 0x00u: props = 0x0013u; scannable = 1u; break; /* ADV_IND */
        case 0x01u: props = 0x001du; directed  = 1u; break; /* ADV_DIRECT_IND HDC */
        case 0x02u: props = 0x0012u; scannable = 1u; break; /* ADV_SCAN_IND */
        case 0x03u: props = 0x0010u; break;                 /* ADV_NONCONN_IND */
        case 0x04u: props = 0x0015u; directed  = 1u; break; /* ADV_DIRECT_IND LDC */
        default:    props = 0x0010u; break;
        }
        uint32_t int_min = (uint32_t)p[4] | ((uint32_t)p[5] << 8);
        uint32_t int_max = (uint32_t)p[6] | ((uint32_t)p[7] << 8);
        if (!directed && int_min < 0x20u) int_min = 0x20u;
        if (int_max < int_min) int_max = int_min;

        uint8_t cmd[29];
        cmd[0]  = PbH4Cmd;
        cmd[1]  = 0x36u;
        cmd[2]  = 0x20u;
        cmd[3]  = 25u;
        cmd[4]  = 0x00u;                                /* Advertising_Handle = 0 */
        cmd[5]  = (uint8_t)props;
        cmd[6]  = (uint8_t)(props >> 8);
        cmd[7]  = (uint8_t)int_min;
        cmd[8]  = (uint8_t)(int_min >> 8);
        cmd[9]  = 0x00u;
        cmd[10] = (uint8_t)int_max;
        cmd[11] = (uint8_t)(int_max >> 8);
        cmd[12] = 0x00u;
        cmd[13] = (p[17] & 0x07u) ? (uint8_t)(p[17] & 0x07u) : 0x07u;
        cmd[14] = p[9];                                 /* Own_Address_Type */
        cmd[15] = p[10];                                /* Peer_Address_Type */
        pb_copy(&cmd[16], &p[11], 6u);                  /* Peer_Address */
        cmd[22] = p[18];                                /* Filter_Policy */
        cmd[23] = 0x7fu;                                /* Tx_Power = no preference */
        cmd[24] = 0x01u;                                /* Primary_PHY = LE 1M */
        cmd[25] = 0x00u;                                /* Secondary_Max_Skip = 0 */
        cmd[26] = 0x01u;                                /* Secondary_PHY = LE 1M */
        cmd[27] = 0x00u;                                /* Advertising_SID = 0 */
        cmd[28] = 0x00u;                                /* Scan_Req_Notify = 0 */

        if (ring_put_flags(&b->to_uart, cmd, sizeof(cmd), kRingFlagXlat)) {
            b->le_adv_emulated = 1u;
            b->le_adv_scannable = scannable;
            b->le_adv_directed = directed;
            b->le_adv_own_addr_type = p[9];
            b->le_adv_rand_dirty = b->le_rand_addr_valid;
            b->le_adv_xlat++;
            b->io->kick(b->io->ctx);
        } else {
            b->tx_dropped++;
        }
        return 1;
    }
    if (op == kOpLeSetAdvData && bytes == 36u && p[3] == 32u) {
        if (!b->le_adv_emulated || b->le_adv_directed) {
            const uint8_t rsp[7] = { PbH4Evt, PbEvtCommandComplete, 4u, 1u, 0x08u, 0x20u, 0x00u };
            b->le_adv_xlat++;
            answer(b, rsp, sizeof(rsp));
            return 1;
        }
        if (b->link == PbLinkDead) {
            b->tx_dropped++;
            return 1;
        }
        const uint8_t len = p[4] <= 31u ? p[4] : 31u;
        uint8_t cmd[40];
        cmd[0] = PbH4Cmd;
        cmd[1] = 0x37u;
        cmd[2] = 0x20u;
        cmd[3] = (uint8_t)(4u + len);
        cmd[4] = 0x00u; /* Handle = 0 */
        cmd[5] = 0x03u; /* Operation = Complete */
        cmd[6] = 0x01u; /* Fragment_Preference = Minimize */
        cmd[7] = len;
        if (len) pb_copy(&cmd[8], &p[5], len);
        const uint32_t out_len = 8u + len;
        if (room_for(b, &b->to_uart, out_len) && ring_put_flags(&b->to_uart, cmd, out_len, kRingFlagXlat)) {
            b->le_adv_xlat++;
            b->io->kick(b->io->ctx);
        } else {
            b->tx_dropped++;
        }
        return 1;
    }
    if (op == kOpLeSetScanRspData && bytes == 36u && p[3] == 32u) {
        if (!b->le_adv_emulated || !b->le_adv_scannable) {
            const uint8_t rsp[7] = { PbH4Evt, PbEvtCommandComplete, 4u, 1u, 0x09u, 0x20u, 0x00u };
            b->le_adv_xlat++;
            answer(b, rsp, sizeof(rsp));
            return 1;
        }
        if (b->link == PbLinkDead) {
            b->tx_dropped++;
            return 1;
        }
        const uint8_t len = p[4] <= 31u ? p[4] : 31u;
        uint8_t cmd[40];
        cmd[0] = PbH4Cmd;
        cmd[1] = 0x38u;
        cmd[2] = 0x20u;
        cmd[3] = (uint8_t)(4u + len);
        cmd[4] = 0x00u; /* Handle = 0 */
        cmd[5] = 0x03u; /* Operation = Complete */
        cmd[6] = 0x01u; /* Fragment_Preference = Minimize */
        cmd[7] = len;
        if (len) pb_copy(&cmd[8], &p[5], len);
        const uint32_t out_len = 8u + len;
        if (room_for(b, &b->to_uart, out_len) && ring_put_flags(&b->to_uart, cmd, out_len, kRingFlagXlat)) {
            b->le_adv_xlat++;
            b->io->kick(b->io->ctx);
        } else {
            b->tx_dropped++;
        }
        return 1;
    }
    if (op == kOpLeSetAdvEnable && bytes == 5u && p[3] == 1u) {
        if (p[4] == 0x00u) {
            if (b->link == PbLinkDead) {
                b->tx_dropped++;
                return 1;
            }
            const uint8_t cmd[6] = { PbH4Cmd, 0x39u, 0x20u, 0x02u, 0x00u, 0x00u };
            if (room_for(b, &b->to_uart, sizeof(cmd)) &&
                ring_put_flags(&b->to_uart, cmd, sizeof(cmd), kRingFlagXlat)) {
                b->le_adv_tx_enabled = 0u;
                b->le_adv_xlat++;
                b->io->kick(b->io->ctx);
            } else {
                b->tx_dropped++;
            }
            return 1;
        }
        if (p[4] == 0x01u) {
            if (b->link == PbLinkDead) {
                b->tx_dropped++;
                return 1;
            }
            /* Reserve room atomically for optional 0x2035 (11+2) + 0x2039(1) (10+2). */
            if (!room_for(b, &b->to_uart, 13u + 10u)) {
                b->tx_dropped++;
                return 1;
            }
            if (b->le_rand_addr_valid && b->le_adv_rand_dirty &&
                (b->le_adv_own_addr_type == 1u || b->le_adv_own_addr_type == 3u)) {
                uint8_t raddr[11];
                raddr[0] = PbH4Cmd;
                raddr[1] = 0x35u;
                raddr[2] = 0x20u;
                raddr[3] = 0x07u;
                raddr[4] = 0x00u; /* Handle = 0 */
                pb_copy(&raddr[5], b->le_rand_addr, 6u);
                (void)ring_put_flags(&b->to_uart, raddr, sizeof(raddr), kRingFlagInternal);
                b->le_adv_rand_dirty = 0u;
            }
            const uint8_t en[10] = { PbH4Cmd, 0x39u, 0x20u, 0x06u, 0x01u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u };
            if (ring_put_flags(&b->to_uart, en, sizeof(en), kRingFlagXlat)) {
                b->le_adv_tx_enabled = 1u;
                b->le_adv_xlat++;
                b->io->kick(b->io->ctx);
            } else {
                b->tx_dropped++;
            }
            return 1;
        }
    }
    return 0;
}

static void from_client_packet(PbBridge *b)
{
    uint8_t *p = b->from_client.buf;
    const uint32_t bytes = b->from_client.have;
    uint8_t reply[16];
    uint32_t reply_bytes = 0;
    uint16_t vendor = 0;

    if (p[0] == PbH4Cmd) {
        const uint16_t op = (uint16_t)(p[1] | ((uint16_t)p[2] << 8));
        b->recent[b->recent_count++ % PbBridgeRecent] = op;
        if (op == kOpLeSetEventMask && bytes == 12u && p[3] == 8u) {
            uint64_t mask = 0;
            for (unsigned i = 0; i < 8u; ++i)
                mask |= (uint64_t)p[4u + i] << (8u * i);
            const uint64_t expanded = mask | kBle5LeEventMask;
            if (expanded != mask) {
                for (unsigned i = 0; i < 8u; ++i)
                    p[4u + i] = (uint8_t)(expanded >> (8u * i));
                if (!b->le_mask_noted) {
                    b->le_mask_noted = 1u;
                    note(b, NoteLeMask, (uint32_t)mask, (uint32_t)expanded);
                }
            }
        }
        if (translate_le_adv_tx(b, op, p, bytes)) return;
        if (b->pass_qca_vsc && is_explicit_qca_vsc(op)) {
            if (b->link == PbLinkDead) {
                b->tx_dropped++;
            } else if (room_for(b, &b->to_uart, bytes) && ring_put(&b->to_uart, p, bytes)) {
                b->io->kick(b->io->ctx);
            } else {
                b->tx_dropped++;
            }
            return;
        }
    }

    const int verdict = pb_h4_filter_tx(p, bytes, reply, &reply_bytes, &vendor);
    if (verdict == PbFilterAnswered) {
        remember_vsc(b, vendor);
        answer(b, reply, reply_bytes);
    } else if (verdict != PbFilterPass || b->link == PbLinkDead) {
        b->tx_dropped++;
    } else if (room_for(b, &b->to_uart, bytes) && ring_put(&b->to_uart, p, bytes)) {
        b->io->kick(b->io->ctx);
    } else {
        b->tx_dropped++;
    }
}

static void after_write(PbBridge *b, uint64_t now, uint32_t bytes, uint16_t out_flags)
{
    b->packets_out++;
    const uint8_t *p = b->out;
    if (p[0] != PbH4Cmd) return;
    const uint16_t opcode = (uint16_t)(p[1] | ((uint16_t)p[2] << 8));
    if (opcode == PbOpHostCompleted) return;
    if (!b->pending) b->pending_at = now;
    b->pending++;
    b->pending_opcode = opcode;
    b->own_internal_op = 0u;
    b->xlat_wire_op = 0u;
    b->xlat_orig_op = 0u;
    b->xlat_adv_enable_pend = 0u;
    if (out_flags & kRingFlagInternal) {
        b->own_internal_op = opcode;
    } else if (out_flags & kRingFlagXlat) {
        b->xlat_wire_op = opcode;
        b->xlat_orig_op = xlat_legacy_op(opcode);
        if (opcode == kOpLeSetExtAdvEnable && bytes >= 5u) {
            b->xlat_adv_enable_pend = p[4] ? 1u : 0u;
        }
    }
}

static int command_answered(PbBridge *b, uint8_t *f, uint32_t *bytes_io, uint64_t now)
{
    const uint32_t bytes = *bytes_io;
    uint16_t opcode = 0;
    uint8_t status = 0;
    int is_cc = 0;
    if (f[0] != PbH4Evt) return 0;
    if (f[1] == PbEvtCommandComplete) {
        if (bytes < 6u) { trip(b, PbGuardCommand); return 1; }
        opcode = (uint16_t)(f[4] | ((uint16_t)f[5] << 8));
        if (bytes >= 7u) status = f[6];
        else if (opcode == PbOpErroneousData || opcode == PbOpReset) {
            trip(b, PbGuardCommand);
            return 1;
        }
        is_cc = 1;
    } else if (f[1] == PbEvtCommandStatus) {
        if (bytes < 7u) { trip(b, PbGuardCommand); return 1; }
        opcode = (uint16_t)(f[5] | ((uint16_t)f[6] << 8));
        status = f[3];
    } else {
        return 0;
    }

    if (!opcode) return 0; /* Opcode 0 = credit-only notification */

    if (status && b->refused_logged < PbBridgeLogRefusals) {
        b->refused_logged++;
        note(b, NoteRefusedCmd, opcode, status);
    }

    if (!b->pending || b->pending_opcode != opcode) return 1; /* stale reply */
    b->pending_at = now;

    if (b->own_internal_op && opcode == b->own_internal_op) {
        if (opcode == kOpLeSetExtAdvEnable && is_cc && !status) {
            b->le_adv_enabled = 0u;
        }
        b->own_internal_op = 0u;
        if (b->pending) b->pending--;
        return 1;
    }

    if (b->xlat_wire_op && opcode == b->xlat_wire_op) {
        const uint16_t orig = b->xlat_orig_op;
        const uint8_t en_pend = b->xlat_adv_enable_pend;
        b->xlat_wire_op = 0u;
        b->xlat_orig_op = 0u;
        b->xlat_adv_enable_pend = 0u;
        if (is_cc && !status) {
            if (opcode == kOpLeSetExtAdvParams) {
                b->le_adv_handle_ready = 1u;
                if (!(b->le_adv_noted & 1u)) {
                    b->le_adv_noted |= 1u;
                    note(b, NoteLeAdv, orig, opcode);
                }
            } else if (opcode == kOpLeSetExtAdvEnable) {
                b->le_adv_enabled = en_pend;
                if (en_pend && !(b->le_adv_noted & 2u)) {
                    b->le_adv_noted |= 2u;
                    note(b, NoteLeAdv, orig, opcode);
                }
            }
        }
        if (is_cc) {
            f[4] = (uint8_t)orig;
            f[5] = (uint8_t)(orig >> 8);
            if (opcode == kOpLeSetExtAdvParams && bytes >= 8u) {
                f[2] = 4u;
                *bytes_io = 7u;
            }
        } else {
            f[5] = (uint8_t)orig;
            f[6] = (uint8_t)(orig >> 8);
        }
        if (b->pending) b->pending--;
        return 0;
    }

    if (opcode == PbOpReset) {
        b->pending = 0;
        clear_le_adv_state(b);
        acl_clear(b);
        if (b->own_reset) {
            b->own_reset = 0;
            return 1;
        }
        if (!status && is_cc) b->saw_reset = 1u;
    } else {
        if (!status && is_cc) {
            /* Non-fatal 24B156 init readiness: 0x0c5b may be skipped when SUPPORT[18]&0x08==0,
             * so mark ready once standard post-reset queries (0x1002/0x1009) or 0x0c5b succeed. */
            if (opcode == PbOpErroneousData ||
                (b->saw_reset && (opcode == PbOpBdAddr || opcode == kOpReadSupportedCmds))) {
                stack_ready(b, now);
            }
        }
        if (b->pending) b->pending--;
    }
    return 0;
}

static void on_frame(PbBridge *b, uint8_t *f, uint32_t bytes, uint64_t now)
{
    b->frames_in++;
    if (pb_frame_crashed(f, bytes)) {
        trip(b, PbGuardCrash);
        return;
    }
    if (b->le_adv_emulated && f[0] == PbH4Evt && f[1] == PbEvtLeMeta &&
        bytes >= 6u && f[3] == kLeSubEvtAdvSetTerm && f[5] == 0u) {
        b->le_adv_enabled = 0u;
        b->le_adv_tx_enabled = 0u;
        b->frames_dropped++;
        return;
    }
    snoop_acl_event(b, f, bytes);
    const int own = command_answered(b, f, &bytes, now);
    const int verdict = pb_h4_filter_rx(f, bytes);
    if (verdict == PbFilterDrop) {
        b->frames_dropped++;
    } else if (verdict != PbFilterPass) {
        b->frames_bad++;
    } else if (!b->client || own) {
        b->frames_no_client++;
    } else if (!ring_put(&b->to_client, f, bytes)) {
        b->up_full++;
    }
}

static void feed(PbBridge *b, const uint8_t *data, uint32_t bytes, uint64_t now)
{
    for (uint32_t i = 0; i < bytes && b->link == PbLinkUp; ++i) {
        const int r = pb_h4_rx_byte(&b->rx, data[i]);
        if (r == PbH4Ibs) {
            if (pb_ibs_rx(&b->ibs, b->rx.buf[0], now) & PbIbsSendAck) b->ack_due = 1u;
        } else if (r == PbH4Frame) {
            on_frame(b, b->rx.buf, b->rx.have, now);
        }
    }
    flush_client(b);
}

static void check_guards(PbBridge *b, uint64_t now)
{
    if (b->pending && now >= b->pending_at + PbBridgeCommandMs) trip(b, PbGuardCommand);
    const uint64_t from = b->connected_at > b->up_at ? b->connected_at : b->up_at;
    /* Advisory-only init check: NEVER false-trip PbGuardInit on 24B156 when 0x0c5b is skipped. */
    if (b->client && !b->ready && !b->init_slow_noted && now >= from + PbBridgeInitMs) {
        b->init_slow_noted = 1u;
        note(b, NoteInitSlow, (uint32_t)(now - from), b->packets_out);
    }
    if (b->failed_starts >= PbBridgeFailedStarts) trip(b, PbGuardStarts);
}

void pb_bridge_init(PbBridge *b, const PbBridgeIo *io, const uint8_t address[6])
{
    pb_zero(b, sizeof(*b));
    b->io = io;
    b->link = PbLinkStarting;
    if (address) pb_copy(b->address, address, 6u);
    pb_h4_rx_reset(&b->rx);
    pb_h4_tx_reset(&b->from_client);
    pb_ibs_init(&b->ibs, PbIbsTriesHal, 0);
}

void pb_bridge_set_ibs_sleep(PbBridge *b, int enabled)
{
    if (!b) return;
    lock(b);
    b->ibs.sleep_enabled = enabled ? 1u : 0u;
    if (b->ibs.sleep_enabled && b->ibs.tx == PbIbsAwake && !b->ibs.idle_at) {
        b->ibs.idle_at = now_ms(b) + PbIbsIdleMs;
    }
    unlock(b);
}

int pb_bridge_connect(PbBridge *b, uint32_t unit, int pid)
{
    int rc = PbBridgeOk;
    lock(b);
    if (b->link == PbLinkDead) {
        b->refused++;
        note(b, NoteRefused, (uint32_t)pid, 0u);
        rc = PbBridgeRefused;
    } else if (b->client || b->pending || b->own_reset || ring_used(&b->to_uart)) {
        rc = PbBridgeBusy;
    } else {
        b->client = 1u;
        b->unit = unit;
        b->pid = pid;
        b->ready = b->ready_noted = b->init_slow_noted = b->saw_reset = b->le_mask_noted = b->le_adv_noted = 0u;
        clear_le_adv_state(b);
        acl_clear(b);
        b->connected_at = now_ms(b);
        b->connections++;
        pb_h4_tx_reset(&b->from_client);
        ring_clear(&b->to_client);
        if (b->logged_connections < PbBridgeLogConnections) {
            b->logged_connections++;
            note(b, NoteConnect, (uint32_t)pid, unit);
        }
    }
    unlock(b);
    report(b);
    return rc;
}

void pb_bridge_disconnect(PbBridge *b, uint32_t unit)
{
    static const uint8_t kReset[4] = { PbH4Cmd, (uint8_t)PbOpReset, (uint8_t)(PbOpReset >> 8), 0 };
    lock(b);
    if (!b->client || b->unit != unit) {
        unlock(b);
        return;
    }
    b->client = 0u;
    b->le_adv_noted = 0u;
    clear_le_adv_state(b);
    acl_clear(b);
    ring_clear(&b->to_client);
    ring_clear(&b->to_uart);
    if (b->link == PbLinkUp) {
        if (!b->ready) b->failed_starts++;
        b->own_reset = (uint8_t)ring_put(&b->to_uart, kReset, sizeof(kReset));
        b->io->kick(b->io->ctx);
    }
    if (b->logged_connections < PbBridgeLogConnections)
        note(b, NoteGone, b->ready, b->failed_starts);
    b->io->wake_room(b->io->ctx);
    unlock(b);
    report(b);
}

void pb_bridge_write(PbBridge *b, uint32_t unit, const uint8_t *data, uint32_t bytes)
{
    lock(b);
    for (uint32_t i = 0; i < bytes && b->client && b->unit == unit; ++i) {
        if (pb_h4_tx_byte(&b->from_client, data[i]) == PbH4Frame)
            from_client_packet(b);
    }
    unlock(b);
    report(b);
}

void pb_bridge_up(PbBridge *b, const PbH4Rx *rx, const uint8_t *rest, uint32_t rest_bytes)
{
    lock(b);
    if (b->link == PbLinkStarting) {
        const uint64_t now = now_ms(b);
        if (rx) b->rx = *rx;
        b->link = PbLinkUp;
        b->up_at = b->active_at = now;
        b->ibs.tx = PbIbsAwake;
        b->ibs.idle_at = now + PbIbsIdleMs;
        note(b, NoteUp, ring_used(&b->to_uart), b->client);
        if (rest && rest_bytes) feed(b, rest, rest_bytes, now);
        b->io->kick(b->io->ctx);
    }
    unlock(b);
    report(b);
}

void pb_bridge_down(PbBridge *b)
{
    lock(b);
    trip(b, PbGuardDown);
    unlock(b);
    report(b);
}

void pb_bridge_fail(PbBridge *b)
{
    if (!b || !b->io) return;
    lock(b);
    trip(b, PbGuardBringup);
    unlock(b);
    report(b);
}

void pb_bridge_mark_ready(PbBridge *b)
{
    lock(b);
    if (b->client && b->link == PbLinkUp) stack_ready(b, now_ms(b));
    unlock(b);
    report(b);
}

int pb_bridge_quiesce_ibs(PbBridge *b)
{
    if (!b || !b->io) return PbBridgeStop;
    lock(b);
    if (b->link != PbLinkUp) {
        unlock(b);
        return PbBridgeStop;
    }
    const unsigned act = pb_ibs_force_sleep(&b->ibs);
    unlock(b);
    if (act & PbIbsSendSleep) {
        const uint8_t byte = PbIbsSleep;
        const int rc = b->io->uart_write(b->io->ctx, &byte, 1u, PbBridgeWriteMs);
        if (rc) {
            lock(b);
            trip(b, PbGuardWrite);
            unlock(b);
            report(b);
            return PbBridgeStop;
        }
        return 1;
    }
    return 0;
}

uint32_t pb_bridge_acl_active(const PbBridge *b)
{
    return b ? __atomic_load_n(&b->acl_count, __ATOMIC_ACQUIRE) : 0u;
}

int pb_bridge_step(PbBridge *b)
{
    const PbBridgeIo *io = b->io;
    int moved = 0;
    for (unsigned tx_round = 0; tx_round < PbBridgeTxBurstMax; ++tx_round) {
        uint8_t wake_ibs = 0;
        uint16_t out_flags = 0u;
        uint32_t bytes = 0u;
        int can_burst = 0;
        lock(b);
        if (b->link != PbLinkUp) {
            const int stop = (b->link == PbLinkDead);
            unlock(b);
            if (tx_round == 0u) return stop ? PbBridgeStop : PbBridgeIdlePollMs;
            break;
        }
        bytes = ring_peek_flags(&b->to_uart, b->out, &out_flags);
        if (tx_round > 0u && (!bytes || b->out[0] != PbH4Acl || !b->acl_count)) {
            bytes = 0u;
        }
        if (bytes && b->out[0] == PbH4Cmd && b->pending &&
            (uint16_t)(b->out[1] | ((uint16_t)b->out[2] << 8)) != PbOpHostCompleted) {
            bytes = 0u;
        }
        if (bytes && b->ibs.sleep_enabled) {
            const unsigned act = pb_ibs_want_tx(&b->ibs, now_ms(b));
            if (act & PbIbsSendWake) {
                wake_ibs = PbIbsWake;
                bytes = 0u;
            } else if (!(act & PbIbsTxReady)) {
                bytes = 0u;
            }
        }
        if (bytes) {
            can_burst = (b->out[0] == PbH4Acl && b->acl_count > 0u);
            ring_drop(&b->to_uart, bytes);
            io->wake_room(io->ctx);
        }
        unlock(b);

        if (wake_ibs) {
            const int rc = io->uart_write(io->ctx, &wake_ibs, 1u, PbBridgeWriteMs);
            if (rc) {
                lock(b);
                trip(b, PbGuardWrite);
                unlock(b);
            }
            moved = 1;
            break;
        }
        if (!bytes) break;
        const int rc = io->uart_write(io->ctx, b->out, bytes, PbBridgeWriteMs);
        const uint64_t now = now_ms(b);
        lock(b);
        if (rc) trip(b, PbGuardWrite);
        else {
            after_write(b, now, bytes, out_flags);
            if (b->ibs.sleep_enabled) pb_ibs_tx_done(&b->ibs, now);
        }
        unlock(b);
        moved = 1;
        if (rc || !can_burst) break;
    }

    for (unsigned round = 0; round < PbBridgeReadRounds; ++round) {
        lock(b);
        const int stopped = (b->link != PbLinkUp);
        const int room = (ring_free(&b->to_client) >= PbBridgeReadRoom);
        if (!stopped && !room) {
            b->rx_paused++;
            flush_client(b);
        }
        unlock(b);
        if (stopped || !room) break;
        const uint32_t got = io->uart_read(io->ctx, b->in, (uint32_t)sizeof(b->in));
        if (got > (uint32_t)sizeof(b->in)) {
            lock(b);
            trip(b, PbGuardWrite);
            unlock(b);
            break;
        }
        if (!got) break;
        const uint64_t now = now_ms(b);
        lock(b);
        feed(b, b->in, got, now);
        const int ack = b->ack_due;
        b->ack_due = 0;
        unlock(b);
        moved = 1;
        if (ack) {
            const uint8_t byte = PbIbsWakeAck;
            const int rc = io->uart_write(io->ctx, &byte, 1u, PbBridgeWriteMs);
            if (rc) {
                lock(b);
                trip(b, PbGuardWrite);
                unlock(b);
            }
        }
    }

    uint8_t tick_ibs = 0;
    const uint64_t now = now_ms(b);
    lock(b);
    if (b->link == PbLinkUp && b->ibs.sleep_enabled) {
        if (b->ibs.tx == PbIbsWaking) {
            const unsigned tact = pb_ibs_tick(&b->ibs, now);
            if (tact & PbIbsSendWake) tick_ibs = PbIbsWake;
            else if (tact & PbIbsFailed) {
                /* Never deadlock BT TX if peer ignores IBS wake: fall back to awake mode. */
                b->ibs.sleep_enabled = 0u;
                b->ibs.tx = PbIbsAwake;
            }
        } else if (b->ibs.tx == PbIbsAwake && !ring_used(&b->to_uart) && !b->pending) {
            const unsigned tact = pb_ibs_tick(&b->ibs, now);
            if (tact & PbIbsSendSleep) tick_ibs = PbIbsSleep;
        }
    }
    unlock(b);
    if (tick_ibs) {
        const int rc = io->uart_write(io->ctx, &tick_ibs, 1u, PbBridgeWriteMs);
        if (rc) {
            lock(b);
            trip(b, PbGuardWrite);
            unlock(b);
        }
    }

    int sleep_ms;
    lock(b);
    if (moved) b->active_at = now;
    flush_client(b);
    if (b->link == PbLinkUp) check_guards(b, now);
    if (b->link != PbLinkUp) sleep_ms = PbBridgeStop;
    else if (b->ibs.sleep_enabled && b->ibs.tx == PbIbsWaking) sleep_ms = PbBridgeBusyPollMs;
    else if (ring_used(&b->to_uart)) sleep_ms = b->pending ? PbBridgeBusyPollMs : 0;
    else if (b->pending || now < b->active_at + PbBridgeActiveMs) sleep_ms = PbBridgeBusyPollMs;
    else sleep_ms = b->client ? PbBridgeIdlePollMs : PbBridgeNoClientPollMs;
    unlock(b);
    report(b);
    return sleep_ms;
}
