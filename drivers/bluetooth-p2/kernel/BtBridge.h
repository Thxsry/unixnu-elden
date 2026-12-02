/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* WCN7861 H4 Stream Bridge between com.apple.uart.sk.bluetooth kern_control and UART14 GENI.
 *
 * Design notes (24B156 Phase 2):
 *  - Pure C state machine: zero MMIO/XNU calls, zero static mutable state (heap-owned by host).
 *  - TX: slices arbitrary stream writes into H4 packets (CMD/ACL/SCO). Residual Apple vendor-specific
 *    OGF 0x3f commands receive an immediate local Command Complete status 0x01 (Unknown HCI Command)
 *    on the client thread to prevent 15s VSC stall aborts in bluetoothd (with optional pass_qca_vsc
 *    gate for explicit QCA EDL/diag opcodes if ever enabled).
 *  - RX: frames UART bytes, handles IBS 0xFD->0xFC/0xFE at frame boundaries, drops 0x34 peripheral
 *    events, 0xFF vendor events, and ACL debug handle 0x2edc, and applies RFR backpressure when
 *    to_client ring headroom drops below PbBridgeReadRoom.
 *  - Non-fatal init tracker: 24B156 skips optional 0x0c5b when SUPPORT[18]&0x08==0, so init
 *    tracking NEVER false-trips PbGuardInit; real hardware/protocol faults still trip cleanly. */
#ifndef ELDEN_BT_BRIDGE_H
#define ELDEN_BT_BRIDGE_H

#include <stdint.h>
#include "BtH4.h"
#include "BtIbs.h"

#ifdef __cplusplus
extern "C" {
#endif

enum PbLink {
    PbLinkStarting = 0,
    PbLinkUp       = 1,
    PbLinkDead     = 2,
};

enum PbGuard {
    PbGuardNone    = 0,
    PbGuardBringup = 1,
    PbGuardWrite   = 2,
    PbGuardCommand = 3,
    PbGuardCrash   = 4,
    PbGuardInit    = 5, /* Non-fatal advisory note on 24B156; never kills link */
    PbGuardStarts  = 6,
    PbGuardDown    = 7, /* Controlled host teardown via pb_bridge_down() */
};

enum {
    PbBridgeOk      =  0,
    PbBridgeBusy    = -1,
    PbBridgeRefused = -2,
    PbBridgeStop    = -1,
};

enum {
    PbBridgeRingBytes      = 16384, /* Power of 2 */
    PbBridgeReadRoom       = 4096,
    PbBridgeReadRounds     = 8,
    PbBridgeCommandMs      = 4000,
    PbBridgeInitMs         = 30000,
    PbBridgeFailedStarts   = 5,
    PbBridgeWriteMs        = 1000,
    PbBridgeRoomMs         = 1000,
    PbBridgeWaitStepMs     = 50,
    PbBridgeActiveMs       = 64,
    PbBridgeBusyPollMs     = 1,
    PbBridgeAclPollMs      = 4,
    PbBridgeIdlePollMs     = 16,
    PbBridgeScreenOffPollMs = 120,
    PbBridgeNoClientPollMs = 100,
    PbBridgeDarkEventPollMs = 2000,
    PbBridgeMaxAclHandles  = 16,
    PbBridgeTxBurstMax     = 4,
    PbBridgeVscMax         = 64,
    PbBridgeRecent         = 16,
    PbBridgeNotes          = 32,
    PbBridgeLogConnections = 32,
    PbBridgeLogRefusals    = 16,
};

typedef struct {
    void     *ctx;
    void     (*lock)(void *ctx, int take);
    uint64_t (*now_ms)(void *ctx);
    int      (*uart_write)(void *ctx, const uint8_t *data, uint32_t bytes, unsigned timeout_ms);
    uint32_t (*uart_read)(void *ctx, uint8_t *data, uint32_t max);
    int      (*client_put)(void *ctx, uint32_t unit, const uint8_t *data, uint32_t bytes);
    void     (*kick)(void *ctx);
    void     (*wait_room)(void *ctx, unsigned ms);
    void     (*wake_room)(void *ctx);
    void     (*log)(void *ctx, const char *line);
} PbBridgeIo;

typedef struct {
    uint32_t head;
    uint32_t tail;
    uint8_t  data[PbBridgeRingBytes];
} PbRing;

typedef struct {
    uint32_t kind;
    uint32_t a;
    uint32_t b;
} PbBridgeNote;

typedef struct {
    const PbBridgeIo *io;
    uint8_t  link;
    uint8_t  guard;
    uint8_t  client;
    uint8_t  ready;
    uint8_t  ready_noted;
    uint8_t  init_slow_noted;
    uint8_t  ack_due;
    uint8_t  own_reset;
    uint8_t  pass_qca_vsc;          /* Default 0: reject all OGF 0x3f locally; 1: allow explicit QCA EDL opcodes */
    uint8_t  saw_reset;
    uint8_t  le_mask_noted;         /* Logged once per connection when 0x2001 LE Event Mask is expanded */
    uint8_t  le_adv_noted;          /* Bit0: first 0x2006->0x2036 CC logged; Bit1: first 0x200a(1)->0x2039(1) CC logged */
    uint8_t  le_rand_addr[6];       /* Cached HCI_LE_Set_Random_Address (0x2005) for 0x2035 handle-0 sync */
    uint8_t  le_rand_addr_valid;
    uint8_t  le_adv_rand_dirty;
    uint8_t  le_adv_emulated;
    uint8_t  le_adv_handle_ready;
    uint8_t  le_adv_enabled;
    uint8_t  le_adv_tx_enabled;
    uint8_t  le_adv_scannable;
    uint8_t  le_adv_directed;
    uint8_t  le_adv_own_addr_type;
    uint8_t  xlat_adv_enable_pend;
    uint16_t own_internal_op;
    uint16_t xlat_wire_op;
    uint16_t xlat_orig_op;
    uint32_t unit;
    int      pid;
    int      kill_pid;
    uint64_t connected_at;
    uint64_t up_at;
    uint64_t pending_at;
    uint64_t active_at;
    uint16_t pending_opcode;
    uint32_t pending;
    uint32_t failed_starts;
    uint8_t  address[6];
    PbH4Tx   from_client;
    PbH4Rx   rx;
    PbIbs    ibs;
    PbRing   to_uart;
    PbRing   to_client;
    uint8_t  scratch[PbH4FrameMax];
    uint8_t  out[PbH4FrameMax];
    uint8_t  in[256];
    uint16_t recent[PbBridgeRecent];
    uint32_t recent_count;
    uint16_t vsc[PbBridgeVscMax];
    uint32_t vsc_kinds;
    uint32_t vsc_answered;
    PbBridgeNote notes[PbBridgeNotes];
    uint32_t note_head;
    uint32_t note_tail;
    uint32_t notes_lost;
    uint32_t connections;
    uint32_t refused;
    uint32_t logged_connections;
    uint32_t refused_logged;
    uint32_t packets_out;
    uint32_t frames_in;
    uint32_t frames_up;
    uint32_t frames_dropped;
    uint32_t frames_bad;
    uint32_t frames_no_client;
    uint32_t put_full;
    uint32_t put_lost;
    uint32_t tx_dropped;
    uint32_t rx_paused;
    uint32_t up_full;
    uint32_t le_adv_xlat;
    uint16_t acl_handles[PbBridgeMaxAclHandles];
    uint32_t acl_count;
} PbBridge;

void pb_bridge_init(PbBridge *b, const PbBridgeIo *io, const uint8_t address[6]);
void pb_bridge_set_ibs_sleep(PbBridge *b, int enabled);
int  pb_bridge_connect(PbBridge *b, uint32_t unit, int pid);
void pb_bridge_disconnect(PbBridge *b, uint32_t unit);
void pb_bridge_write(PbBridge *b, uint32_t unit, const uint8_t *data, uint32_t bytes);
void pb_bridge_up(PbBridge *b, const PbH4Rx *rx, const uint8_t *rest, uint32_t rest_bytes);
void pb_bridge_down(PbBridge *b);
void pb_bridge_fail(PbBridge *b);
void pb_bridge_mark_ready(PbBridge *b);
int  pb_bridge_quiesce_ibs(PbBridge *b);
uint32_t pb_bridge_acl_active(const PbBridge *b);
int  pb_bridge_step(PbBridge *b);

static inline int pb_bridge_effective_sleep_ms(int step_ms, int screen_off)
{
    if (step_ms == PbBridgeIdlePollMs && screen_off) {
        return PbBridgeScreenOffPollMs;
    }
    return step_ms;
}

static inline int pb_bridge_dark_sleep_ms(int step_ms, int screen_off, int ibs_asleep, int irq_ready)
{
    if ((step_ms == PbBridgeIdlePollMs || step_ms == PbBridgeNoClientPollMs) &&
        screen_off && ibs_asleep && irq_ready) {
        return PbBridgeDarkEventPollMs;
    }
    return pb_bridge_effective_sleep_ms(step_ms, (screen_off || ibs_asleep) ? 1 : 0);
}

static inline int pb_bridge_sleep_ms(int step_ms, int screen_off, int ibs_asleep,
                                     int irq_ready, int acl_active)
{
    if (acl_active > 0) {
        /* Active BR/EDR ACL/SCO link (e.g. A2DP audio): never drop into 120ms/2000ms
         * dark poll that starves HCI 0x13 Number Of Completed Packets credits. */
        if (step_ms == PbBridgeIdlePollMs) {
            return PbBridgeAclPollMs;
        }
        return step_ms;
    }
    return pb_bridge_dark_sleep_ms(step_ms, screen_off, ibs_asleep, irq_ready);
}

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_BT_BRIDGE_H */
