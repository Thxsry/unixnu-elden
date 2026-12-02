/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual X-Axis Haptics (2x AW86937) Phase 2 sysctl & IOService registry bridge for 24B156.
 *
 * Safety & footprint invariants:
 *   - 0 static C++ constructors (__mod_init_func = 0, no OSMetaClass subclassing).
 *   - 0 FP/SIMD instructions (-mgeneral-regs-only, pure integer timing & formatting).
 *   - Minimal mutable static state: single pointer gP2 (8 B in __DATA,__bss); all runtime
 *     state heap-allocated via IOMallocZeroData ONLY when Phase 1 probe succeeds.
 *   - Strict authorization on writes: requires root (kauth_cred_issuser) OR entitlement
 *     "com.elden.haptics.control" (IOTaskHasEntitlement); unprivileged callers get EPERM.
 *   - Strict lock ordering: qLock and hwLock are NEVER nested (zero deadlock hazard).
 *   - Non-blocking sysctl writes: validates + charges sliding-window thermal budget + wakes
 *     the existing Phase 1 haptics thread; mandatory 2-step STOP on every pulse and on "stop". */

#include "EldenHapticsSysctl.h"
#include "EldenHapticsPatterns.h"

#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <string.h>

extern "C" int elden_haptics_hw_set_active(int active) __attribute__((weak_import));

namespace {

static constexpr uint32_t kHapticsAbiVersion = 2u;
static constexpr char kHapticsEntitlement[] = "com.elden.haptics.control";
static constexpr char kAudiomxdEntitlement[] = "com.apple.private.audio.driver-host";

struct HapticsP2State {
    IOLock              *qLock;
    IOLock              *hwLock;
    EldenAw86937        *left;
    EldenAw86937        *right;
    IOService           *service;

    EldenHapticsBudget   budget;
    EldenHapticsSequence pending;

    uint32_t             hasPending;
    volatile uint32_t    cancelReq;
    volatile uint32_t    stopThread;

    uint8_t              mode;
    uint8_t              playMode;
    uint8_t              readyMask;
    uint8_t              lastPattern;

    uint32_t             playedCount;
    uint32_t             errorCount;
    int32_t              lastError;
};

static HapticsP2State *gP2;

static uint64_t nowMs(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

static void sleepMsCb(void *, unsigned ms)
{
    if (ms > 0u) {
        IOSleep(ms);
    }
}

static bool callerAuthorized(void)
{
    if (kauth_cred_issuser(kauth_cred_get())) {
        return true;
    }
    task_t task = current_task();
    return IOTaskHasEntitlement(task, kHapticsEntitlement) != FALSE ||
           IOTaskHasEntitlement(task, kAudiomxdEntitlement) != FALSE;
}

static void publishIoService(HapticsP2State *p2)
{
    static const char kSvcName[] = "EldenHaptics";
    static const char kDevType[] = "haptics";
    static const char kSysctlName[] = "kern.elden_haptics";

    IOService *parent = IOService::getPlatform();
    if (!parent) return;

    IOService *node = new IOService;
    if (!node || !node->init()) {
        if (node) node->release();
        return;
    }

    node->setName(kSvcName);
    const uint32_t ver = kHapticsAbiVersion;
    const uint32_t ch = (uint32_t)p2->readyMask;
    const uint32_t maxMv = ELDEN_HAPTICS_MAX_BOOST_MV;
    const uint32_t cidL = (p2->left && p2->left->probed) ? (uint32_t)p2->left->chip_id : 0u;
    const uint32_t cidR = (p2->right && p2->right->probed) ? (uint32_t)p2->right->chip_id : 0u;

    bool ok = node->setProperty("name", const_cast<char *>(kSvcName), sizeof(kSvcName)) &&
              node->setProperty("device_type", kDevType) &&
              node->setProperty("elden-haptics-sysctl", kSysctlName) &&
              node->setProperty("elden-haptics-version", (unsigned long long)ver, 32u) &&
              node->setProperty("elden-haptics-channels", (unsigned long long)ch, 32u) &&
              node->setProperty("elden-haptics-max-boost-mv", (unsigned long long)maxMv, 32u) &&
              node->setProperty("left-chip-id", (unsigned long long)cidL, 32u) &&
              node->setProperty("right-chip-id", (unsigned long long)cidR, 32u) &&
              node->attach(parent);
    if (ok && !node->start(parent)) {
        node->detach(parent);
        ok = false;
    }
    if (!ok) {
        node->release();
        return;
    }

    p2->service = node;
    node->registerService();
}

static int queueRequest(HapticsP2State *p2, const EldenHapticsRequest *req)
{
    if (!p2 || !p2->qLock || !req) return -EINVAL;
    if (p2->readyMask == 0u) return -ENODEV;

    if (req->cmd_kind == ELDEN_HAPTIC_CMD_SET_PLAY) {
        if (req->play_mode > ELDEN_HAPTICS_PLAY_FORCE_CONT) return -EINVAL;
        IOLockLock(p2->qLock);
        p2->playMode = req->play_mode;
        IOLockUnlock(p2->qLock);
        return 0;
    }

    if (req->cmd_kind == ELDEN_HAPTIC_CMD_STOP) {
        return elden_haptics_stop_all();
    }

    EldenHapticsSequence seq;
    int rc = elden_haptics_build_sequence(req, &seq);
    if (rc != 0) return rc;

    IOLockLock(p2->qLock);
    if (__atomic_load_n(&p2->stopThread, __ATOMIC_ACQUIRE) != 0u) {
        IOLockUnlock(p2->qLock);
        return -ENODEV;
    }
    rc = elden_haptics_budget_charge(&p2->budget, nowMs(), seq.total_active_ms);
    if (rc == 0) {
        p2->pending = seq;
        p2->hasPending = 1u;
        IOLockWakeup(p2->qLock, &p2->hasPending, true);
    }
    IOLockUnlock(p2->qLock);
    return rc;
}

static int formatStatus(char *buf, size_t cap)
{
    HapticsP2State *p2 = __atomic_load_n(&gP2, __ATOMIC_ACQUIRE);
    if (!p2 || !p2->qLock) {
        return snprintf(buf, cap, "v=%u ready=0 mode=0 play=0 L=0 R=0 played=0 throttled=0 err=0",
                        (unsigned)kHapticsAbiVersion);
    }

    IOLockLock(p2->qLock);
    const unsigned mode = p2->mode;
    const unsigned play = p2->playMode;
    const unsigned ready = p2->readyMask;
    const unsigned played = p2->playedCount;
    const unsigned throttled = p2->budget.throttled;
    const unsigned errs = p2->errorCount;
    const int lastErr = p2->lastError;
    const char *lastPat = elden_haptics_pattern_name(p2->lastPattern);
    const unsigned lReady = (ready & ELDEN_HAPTICS_CH_LEFT) ? 1u : 0u;
    const unsigned rReady = (ready & ELDEN_HAPTICS_CH_RIGHT) ? 1u : 0u;
    const unsigned lId = (lReady && p2->left) ? (unsigned)p2->left->chip_id : 0u;
    const unsigned rId = (rReady && p2->right) ? (unsigned)p2->right->chip_id : 0u;
    const unsigned lRam = (lReady && p2->left && p2->left->ram_loaded) ? 1u : 0u;
    const unsigned rRam = (rReady && p2->right && p2->right->ram_loaded) ? 1u : 0u;
    const unsigned lFlt = (lReady && p2->left && p2->left->faulted) ? 1u : 0u;
    const unsigned rFlt = (rReady && p2->right && p2->right->faulted) ? 1u : 0u;
    IOLockUnlock(p2->qLock);

    return snprintf(buf, cap,
                    "v=%u ready=%u mode=%u play=%u L=%u(0x%x,ram=%u,flt=%u) R=%u(0x%x,ram=%u,flt=%u) "
                    "played=%u throttled=%u err=%u last=%s rc=%d",
                    (unsigned)kHapticsAbiVersion, ready, mode, play,
                    lReady, lId, lRam, lFlt,
                    rReady, rId, rRam, rFlt,
                    played, throttled, errs, lastPat, lastErr);
}

static int sysctlHaptics SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char status[192];
    int slen = formatStatus(status, sizeof(status));
    if (slen < 0) return EIO;
    size_t outLen = ((size_t)slen < sizeof(status)) ? (size_t)slen + 1u : sizeof(status);
    status[sizeof(status) - 1u] = '\0';

    int error = SYSCTL_OUT(req, status, outLen);
    if (error || req->newptr == USER_ADDR_NULL) {
        return error;
    }

    if (!callerAuthorized()) {
        return EPERM;
    }

    if (req->newlen == 0u || req->newlen > 64u) {
        return EINVAL;
    }

    char cmd[65];
    memset(cmd, 0, sizeof(cmd));
    error = SYSCTL_IN(req, cmd, req->newlen);
    if (error) {
        return error;
    }
    cmd[req->newlen] = '\0';

    EldenHapticsRequest parsed;
    if (elden_haptics_parse_cmd(cmd, req->newlen, &parsed) != 0) {
        return EINVAL;
    }

    HapticsP2State *p2 = __atomic_load_n(&gP2, __ATOMIC_ACQUIRE);
    if (!p2) {
        return ENODEV;
    }

    int rc = queueRequest(p2, &parsed);
    return (rc < 0) ? -rc : rc;
}

} // namespace

SYSCTL_PROC(_kern, OID_AUTO, elden_haptics,
            CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
            nullptr, 0, sysctlHaptics, "A",
            "haptics");

extern "C" int elden_haptics_p2_publish(void *hw_lock,
                                        EldenAw86937 *left,
                                        EldenAw86937 *right,
                                        bool left_ready,
                                        bool right_ready,
                                        unsigned mode,
                                        unsigned play_mode)
{
    if (!hw_lock || (!left_ready && !right_ready)) return -EINVAL;
    if (__atomic_load_n(&gP2, __ATOMIC_ACQUIRE) != nullptr) return -EBUSY;

    auto *p2 = static_cast<HapticsP2State *>(IOMallocZeroData(sizeof(HapticsP2State)));
    if (!p2) return -ENOMEM;

    p2->qLock = IOLockAlloc();
    if (!p2->qLock) {
        IOFreeData(p2, sizeof(*p2));
        return -ENOMEM;
    }

    p2->hwLock = static_cast<IOLock *>(hw_lock);
    p2->left = left_ready ? left : nullptr;
    p2->right = right_ready ? right : nullptr;
    p2->readyMask = (uint8_t)((left_ready ? ELDEN_HAPTICS_CH_LEFT : 0u) |
                              (right_ready ? ELDEN_HAPTICS_CH_RIGHT : 0u));
    p2->mode = (uint8_t)(mode > 255u ? 255u : mode);
    p2->playMode = (uint8_t)(play_mode > ELDEN_HAPTICS_PLAY_FORCE_CONT
                                 ? ELDEN_HAPTICS_PLAY_AUTO_CONT
                                 : play_mode);

    publishIoService(p2);

    HapticsP2State *expect = nullptr;
    if (!__atomic_compare_exchange_n(&gP2, &expect, p2, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (p2->service) {
            p2->service->terminate(kIOServiceRequired | kIOServiceSynchronous);
            p2->service->release();
            p2->service = nullptr;
        }
        IOLockFree(p2->qLock);
        IOFreeData(p2, sizeof(*p2));
        return -EBUSY;
    }

    printf("ELDEN-HAPTICS-P2: READY sysctl=kern.elden_haptics svc=%u ch=%#x play=%u\n",
           p2->service ? 1u : 0u, (unsigned)p2->readyMask, (unsigned)p2->playMode);
    return 0;
}

extern "C" void elden_haptics_p2_run(void)
{
    HapticsP2State *p2 = __atomic_load_n(&gP2, __ATOMIC_ACQUIRE);
    if (!p2 || !p2->qLock || !p2->hwLock) return;

    for (;;) {
        EldenHapticsSequence seq;
        uint8_t pm = ELDEN_HAPTICS_PLAY_AUTO_CONT;

        IOLockLock(p2->qLock);
        while (!p2->hasPending && __atomic_load_n(&p2->stopThread, __ATOMIC_ACQUIRE) == 0u) {
            IOLockSleep(p2->qLock, &p2->hasPending, THREAD_UNINT);
        }
        if (__atomic_load_n(&p2->stopThread, __ATOMIC_ACQUIRE) != 0u) {
            IOLockUnlock(p2->qLock);
            break;
        }
        seq = p2->pending;
        pm = p2->playMode;
        p2->hasPending = 0u;
        __atomic_store_n(&p2->cancelReq, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(p2->qLock);

        IOLockLock(p2->hwLock);
        int clkRc = (&elden_haptics_hw_set_active != nullptr) ? elden_haptics_hw_set_active(1) : 0;
        int rc = (clkRc == 0)
            ? elden_haptics_play_sequence(p2->left, p2->right, &seq, pm,
                                          sleepMsCb, nullptr, &p2->cancelReq)
            : clkRc;
        if (&elden_haptics_hw_set_active != nullptr) {
            (void)elden_haptics_hw_set_active(0);
        }
        IOLockUnlock(p2->hwLock);

        IOLockLock(p2->qLock);
        p2->lastPattern = seq.pattern;
        p2->lastError = rc;
        if (rc == 0) {
            ++p2->playedCount;
        } else {
            ++p2->errorCount;
        }
        IOLockUnlock(p2->qLock);
    }
}

extern "C" void elden_haptics_p2_shutdown(void)
{
    HapticsP2State *p2 = __atomic_load_n(&gP2, __ATOMIC_ACQUIRE);
    if (!p2 || !p2->qLock) return;
    __atomic_store_n(&p2->cancelReq, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&p2->stopThread, 1u, __ATOMIC_RELEASE);
    IOLockLock(p2->qLock);
    p2->hasPending = 0u;
    IOLockWakeup(p2->qLock, &p2->hasPending, true);
    IOLockUnlock(p2->qLock);
}

extern "C" int elden_haptics_trigger_pattern(uint8_t pattern,
                                             uint8_t intensity,
                                             int8_t balance,
                                             uint8_t channel_mask)
{
    HapticsP2State *p2 = __atomic_load_n(&gP2, __ATOMIC_ACQUIRE);
    if (!p2) return -ENODEV;

    EldenHapticsRequest req = {};
    req.cmd_kind = ELDEN_HAPTIC_CMD_PLAY;
    req.pattern = pattern;
    req.intensity = intensity;
    req.balance = balance;
    req.channel_mask = channel_mask;
    return queueRequest(p2, &req);
}

extern "C" int elden_haptics_trigger_system_sound(uint32_t sound_id, uint8_t intensity, int8_t balance)
{
    uint8_t pat = elden_haptics_from_system_sound(sound_id);
    if (pat == ELDEN_HAPTIC_NONE) return -EINVAL;
    return elden_haptics_trigger_pattern(pat, intensity, balance, 0u);
}

extern "C" int elden_haptics_stop_all(void)
{
    HapticsP2State *p2 = __atomic_load_n(&gP2, __ATOMIC_ACQUIRE);
    if (!p2 || !p2->qLock || !p2->hwLock) return -ENODEV;

    __atomic_store_n(&p2->cancelReq, 1u, __ATOMIC_RELEASE);
    IOLockLock(p2->qLock);
    p2->hasPending = 0u;
    IOLockUnlock(p2->qLock);

    int rc = 0;
    IOLockLock(p2->hwLock);
    int clkRc = (&elden_haptics_hw_set_active != nullptr) ? elden_haptics_hw_set_active(1) : 0;
    if (clkRc != 0) {
        rc = clkRc;
    } else {
        if (p2->left && p2->left->probed) {
            int s = elden_aw86937_stop(p2->left);
            if (rc == 0) rc = s;
        }
        if (p2->right && p2->right->probed) {
            int s = elden_aw86937_stop(p2->right);
            if (rc == 0) rc = s;
        }
    }
    if (&elden_haptics_hw_set_active != nullptr) {
        (void)elden_haptics_hw_set_active(0);
    }
    IOLockUnlock(p2->hwLock);
    return rc;
}
