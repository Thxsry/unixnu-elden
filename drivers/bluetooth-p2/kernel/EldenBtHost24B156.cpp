// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) WCN7861 Bluetooth Phase 2 Host Adapter for iPadOS 27.2.1 (24B156).
// - Zero static C++ constructors; heap-allocates ALL runtime state via IOMallocZeroData.
// - Registers kern_control "com.apple.uart.sk.bluetooth" (SOCK_STREAM + no-op getopt/setopt).
// - Publishes IOService "bluetooth" under IOService::getPlatform() + DT properties.
// - Exports read-only SYSCTL_PROC kern.elden_bt_bootstrap (EldenBtBootStatus).
#include "EldenBtHost24B156.h"
#include "BtBridge.h"
#include "BtTlv.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/signal.h>
#include <sys/sysctl.h>
#include <string.h>

extern "C" void psignal(proc_t, int);
extern "C" uint32_t adreno830_screen_off(void) __attribute__((weak, noinline));

extern "C" __attribute__((weak, noinline)) uint32_t adreno830_screen_off(void)
{
    return 0u;
}

namespace {

static constexpr uint32_t kBtBaud = 8000000u;

struct HostState {
    PbBridge          bridge;
    PbBridgeIo        io;
    EldenWcnStartupIo uart;
    IOLock           *lock;
    kern_ctl_ref      ctl;
    IOService        *service;
    IORegistryEntry  *chosen;
    IORegistryEntry  *product;
    IORegistryEntry  *armBt;
    OSObject         *oldChosenAddr;
    OSObject         *oldProductLe;
    OSObject         *oldArmAddr;
    OSData           *addrProp;
    OSData           *leProp;
    int               clientPid;
    uint64_t          clientUid;
    uint32_t          clientUnit;
    uint32_t          kick;
    uint32_t          room;
    uint32_t          stopReq;
    uint32_t          withdrawing;
    /* Atomic seqlock-protected bootstrap status (zero static BSS). */
    uint32_t          seq;
    EldenBtBootStatus boot;
};

static HostState *gBtHost;

static uint64_t nowMs(void *)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

static uint64_t deadlineMs(unsigned ms)
{
    uint64_t d = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &d);
    return d;
}

static void bootWrite(HostState *h, uint32_t state, uint64_t epoch, uint16_t mfg,
                      uint16_t patch, int32_t err, const uint8_t writtenAddr[6])
{
    __atomic_add_fetch(&h->seq, 1u, __ATOMIC_ACQ_REL);
    h->boot.version = ELDEN_BT_BOOT_ABI_VERSION;
    h->boot.state = state;
    h->boot.manufacturer = mfg;
    h->boot.patch_version = patch;
    h->boot.error = err;
    h->boot.epoch = epoch;
    if (writtenAddr) memcpy(h->boot.bdaddr, writtenAddr, 6u);
    else memset(h->boot.bdaddr, 0, 6u);
    h->boot.reserved = 0;
    __atomic_add_fetch(&h->seq, 1u, __ATOMIC_RELEASE);
}

static void lockCb(void *p, int take)
{
    auto *h = static_cast<HostState *>(p);
    if (take) IOLockLock(h->lock);
    else IOLockUnlock(h->lock);
}

static int uartWriteCb(void *p, const uint8_t *data, uint32_t bytes, unsigned timeout)
{
    auto *h = static_cast<HostState *>(p);
    return h->uart.write(h->uart.context, data, bytes, timeout);
}

static uint32_t uartReadCb(void *p, uint8_t *data, uint32_t max)
{
    auto *h = static_cast<HostState *>(p);
    const size_t n = h->uart.read(h->uart.context, data, max);
    return n > max ? max + 1u : (uint32_t)n;
}

static int clientPutCb(void *p, uint32_t unit, const uint8_t *data, uint32_t bytes)
{
    auto *h = static_cast<HostState *>(p);
    const errno_t e = ctl_enqueuedata(h->ctl, unit, const_cast<uint8_t *>(data), bytes, 0);
    return !e ? 0 : (e == ENOBUFS || e == ENOMEM) ? 1 : -1;
}

static void kickCb(void *p)
{
    auto *h = static_cast<HostState *>(p);
    h->kick = 1u;
    IOLockWakeup(h->lock, &h->kick, true);
}

static void waitRoomCb(void *p, unsigned ms)
{
    auto *h = static_cast<HostState *>(p);
    IOLockSleepDeadline(h->lock, &h->room, deadlineMs(ms), THREAD_UNINT);
}

static void wakeRoomCb(void *p)
{
    auto *h = static_cast<HostState *>(p);
    IOLockWakeup(h->lock, &h->room, false);
}

static void logCb(void *, const char *line)
{
    printf("%s\n", line);
}

static errno_t ctlConnect(kern_ctl_ref, struct sockaddr_ctl *sa, void **info)
{
    HostState *h = __atomic_load_n(&gBtHost, __ATOMIC_ACQUIRE);
    if (!h || __atomic_load_n(&h->withdrawing, __ATOMIC_ACQUIRE)) return ECONNREFUSED;
    const int pid = proc_selfpid();
    char name[32] = {};
    proc_name(pid, name, sizeof(name));
    if (strcmp(name, "bluetoothd") != 0) {
        printf("ELDEN-BT-P2: ctlConnect denied proc=%s pid=%d\n", name, pid);
        return EPERM;
    }
    proc_t p = proc_find(pid);
    if (!p) return ESRCH;
    const uint64_t uid = proc_uniqueid(p);
    proc_rele(p);
    if (!uid) return ESRCH;

    IOLockLock(h->lock);
    if (h->clientPid != 0) {
        const int curPid = h->clientPid;
        IOLockUnlock(h->lock);
        printf("ELDEN-BT-P2: ctlConnect busy pid=%d cur=%d\n", pid, curPid);
        return EBUSY;
    }
    h->clientPid = pid;
    h->clientUid = uid;
    h->clientUnit = sa->sc_unit;
    IOLockUnlock(h->lock);

    const int rc = pb_bridge_connect(&h->bridge, sa->sc_unit, pid);
    if (rc) {
        IOLockLock(h->lock);
        if (h->clientPid == pid && h->clientUid == uid && h->clientUnit == sa->sc_unit) {
            h->clientPid = 0;
            h->clientUid = 0;
            h->clientUnit = 0;
        }
        IOLockUnlock(h->lock);
        printf("ELDEN-BT-P2: ctlConnect failed pid=%d unit=%u rc=%d\n", pid, sa->sc_unit, rc);
        return rc == PbBridgeBusy ? EBUSY : ECONNREFUSED;
    }
    printf("ELDEN-BT-P2: ctlConnect OK pid=%d unit=%u\n", pid, sa->sc_unit);
    *info = h;
    return 0;
}

static errno_t ctlDisconnect(kern_ctl_ref, u_int32_t unit, void *info)
{
    auto *h = static_cast<HostState *>(info);
    if (!h) return 0;
    pb_bridge_disconnect(&h->bridge, unit);
    IOLockLock(h->lock);
    const uint32_t outPkts = h->bridge.packets_out;
    const uint32_t upFrms = h->bridge.frames_up;
    const uint32_t vscAns = h->bridge.vsc_answered;
    if (h->clientUnit == unit) {
        h->clientPid = 0;
        h->clientUid = 0;
        h->clientUnit = 0;
    }
    IOLockUnlock(h->lock);
    printf("ELDEN-BT-P2: ctlDisconnect unit=%u out=%u up=%u vsc=%u\n", unit, outPkts, upFrms, vscAns);
    return 0;
}

static errno_t ctlSend(kern_ctl_ref, u_int32_t unit, void *info, mbuf_t chain, int)
{
    auto *h = static_cast<HostState *>(info);
    if (!h || h != __atomic_load_n(&gBtHost, __ATOMIC_ACQUIRE)) {
        mbuf_freem(chain);
        return ENOTCONN;
    }
    IOLockLock(h->lock);
    const uint32_t before = h->bridge.tx_dropped;
    IOLockUnlock(h->lock);
    for (mbuf_t m = chain; m; m = mbuf_next(m)) {
        const size_t n = mbuf_len(m);
        if (n > UINT32_MAX) {
            mbuf_freem(chain);
            pb_bridge_fail(&h->bridge);
            return EMSGSIZE;
        }
        if (n) pb_bridge_write(&h->bridge, unit, static_cast<const uint8_t *>(mbuf_data(m)), (uint32_t)n);
    }
    mbuf_freem(chain);
    IOLockLock(h->lock);
    const bool bad = (h->bridge.tx_dropped != before) || (h->bridge.link == PbLinkDead);
    IOLockUnlock(h->lock);
    if (bad) {
        pb_bridge_fail(&h->bridge);
        return EIO;
    }
    return 0;
}

/* No-op setopt/getopt so bluetoothd termios / TIOCGETA / TIOCSETA probes succeed. */
static errno_t ctlSetopt(kern_ctl_ref, u_int32_t, void *, int, void *, size_t)
{
    return 0;
}

static errno_t ctlGetopt(kern_ctl_ref, u_int32_t, void *, int, void *data, size_t *len)
{
    if (data && len && *len) memset(data, 0, *len);
    return 0;
}

static bool registerCtl(HostState *h)
{
    kern_ctl_reg r = {};
    strlcpy(r.ctl_name, "com.apple.uart.sk.bluetooth", sizeof(r.ctl_name));
    r.ctl_flags = CTL_FLAG_REG_SOCK_STREAM;
    r.ctl_sendsize = 8192;
    r.ctl_recvsize = 65536;
    r.ctl_connect = ctlConnect;
    r.ctl_disconnect = ctlDisconnect;
    r.ctl_send = ctlSend;
    r.ctl_setopt = ctlSetopt;
    r.ctl_getopt = ctlGetopt;
    return ctl_register(&r, &h->ctl) == 0;
}

static void restoreProp(IORegistryEntry *e, const char *k, OSObject *cur, OSObject *old)
{
    if (!e || !cur || e->getProperty(k) != cur) return;
    if (old) e->setProperty(k, old);
    else e->removeProperty(k);
}

static bool publishRegistry(HostState *h, const uint8_t writtenAddr[6])
{
    static const char kBt[] = "bluetooth";
    static const char kMac[] = "local-mac-address";
    static const char kEnc[] = "transport-encoding";
    static const char kSpd[] = "transport-speed";
    static const char kChMac[] = "mac-address-bluetooth0";
    static const char kLe[] = "bluetooth-le";

    uint32_t one = 1u;
    uint32_t baud = kBtBaud;
    uint8_t mac[6] = {};
    memcpy(mac, writtenAddr, 6u);

    h->addrProp = OSData::withBytes(mac, 6u);
    h->leProp = OSData::withBytes(&one, 4u);
    if (!h->addrProp || !h->leProp) return false;

    h->chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (h->chosen) {
        h->oldChosenAddr = h->chosen->getProperty(kChMac);
        if (h->oldChosenAddr) h->oldChosenAddr->retain();
        h->chosen->setProperty(kChMac, h->addrProp);
    }

    h->product = IORegistryEntry::fromPath("/product", gIODTPlane);
    if (h->product) {
        h->oldProductLe = h->product->getProperty(kLe);
        if (h->oldProductLe) h->oldProductLe->retain();
        if (!h->oldProductLe) h->product->setProperty(kLe, h->leProp);
    }

    h->armBt = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
    if (h->armBt) {
        h->oldArmAddr = h->armBt->getProperty(kMac);
        if (h->oldArmAddr) h->oldArmAddr->retain();
        h->armBt->setProperty(kMac, h->addrProp);
        if (!h->armBt->getProperty(kEnc)) h->armBt->setProperty(kEnc, &one, 4u);
        if (!h->armBt->getProperty(kSpd)) h->armBt->setProperty(kSpd, &baud, 4u);
    }

    IOService *parent = IOService::getPlatform();
    IOService *node = new IOService;
    if (!node || !parent || !node->init()) {
        if (node) node->release();
        return false;
    }
    node->setName(kBt);
    bool ok = node->setProperty("name", const_cast<char *>(kBt), sizeof(kBt)) &&
              node->setProperty("device_type", kBt) &&
              node->setProperty(kMac, mac, 6u) &&
              node->setProperty(kEnc, &one, 4u) &&
              node->setProperty(kSpd, &baud, 4u) &&
              node->attach(parent);
    if (ok && !node->start(parent)) {
        node->detach(parent);
        ok = false;
    }
    if (!ok) {
        node->release();
        return false;
    }
    h->service = node;
    node->registerService();
    return true;
}

static void retractAll(HostState *h, int errCode)
{
    __atomic_store_n(&h->withdrawing, 1u, __ATOMIC_RELEASE);
    bootWrite(h, EldenBtBootFailed, h->boot.epoch, 0, 0, errCode, nullptr);
    restoreProp(h->chosen, "mac-address-bluetooth0", h->addrProp, h->oldChosenAddr);
    restoreProp(h->product, "bluetooth-le", h->leProp, h->oldProductLe);
    restoreProp(h->armBt, "local-mac-address", h->addrProp, h->oldArmAddr);
    if (h->service) {
        h->service->terminate(kIOServiceRequired | kIOServiceSynchronous);
        h->service->release();
        h->service = nullptr;
    }
    IOLockLock(h->lock);
    const int cpid = h->clientPid;
    const uint64_t cuid = h->clientUid;
    h->clientPid = 0;
    h->clientUid = 0;
    h->clientUnit = 0;
    const int kpid = h->bridge.kill_pid;
    IOLockUnlock(h->lock);
    if (kpid > 0 && kpid == cpid && cuid) {
        proc_t p = proc_find(kpid);
        if (p) {
            if (proc_uniqueid(p) == cuid) psignal(p, SIGKILL);
            proc_rele(p);
        }
    }
    if (h->ctl && ctl_deregister(h->ctl) == 0) h->ctl = nullptr;
}

static int sysctlBootstrap SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    EldenBtBootStatus snap = {};
    snap.version = ELDEN_BT_BOOT_ABI_VERSION;
    snap.state = EldenBtBootOff;

    HostState *h = __atomic_load_n(&gBtHost, __ATOMIC_ACQUIRE);
    if (!h) return SYSCTL_OUT(req, &snap, sizeof(snap));

    for (unsigned attempt = 0; attempt < 8u; ++attempt) {
        const uint32_t s0 = __atomic_load_n(&h->seq, __ATOMIC_ACQUIRE);
        if (s0 & 1u) continue;
        snap = h->boot;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (s0 == __atomic_load_n(&h->seq, __ATOMIC_ACQUIRE))
            return SYSCTL_OUT(req, &snap, sizeof(snap));
    }
    return EAGAIN;
}

} // namespace

SYSCTL_PROC(_kern, OID_AUTO, elden_bt_bootstrap, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
            nullptr, 0, sysctlBootstrap, "S,EldenBtBootStatus", "bt");

extern "C" int elden_bt_p2_begin(void)
{
    if (__atomic_load_n(&gBtHost, __ATOMIC_ACQUIRE)) return -EBUSY;
    auto *h = static_cast<HostState *>(IOMallocZeroData(sizeof(HostState)));
    if (!h) return -ENOMEM;
    h->lock = IOLockAlloc();
    if (!h->lock) {
        IOFreeData(h, sizeof(*h));
        return -ENOMEM;
    }
    bootWrite(h, EldenBtBootStarting, 0, 0, 0, 0, nullptr);
    HostState *expect = nullptr;
    if (!__atomic_compare_exchange_n(&gBtHost, &expect, h, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(h->lock);
        IOFreeData(h, sizeof(*h));
        return -EBUSY;
    }
    return 0;
}

extern "C" int elden_bt_p2_publish(const EldenWcnStartupIo *uart, uint64_t epoch,
                                   uint16_t manufacturer, uint16_t patch_version,
                                   const uint8_t wire_address[6],
                                   const PbH4Rx *rx, const uint8_t *rest, size_t rest_bytes)
{
    HostState *h = __atomic_load_n(&gBtHost, __ATOMIC_ACQUIRE);
    if (!h || !uart || !uart->write || !uart->read || !wire_address || !rx ||
        rest_bytes > 512u || (rest_bytes && !rest)) {
        return -EINVAL;
    }
    uint8_t written[6] = {};
    pb_bdaddr_written(wire_address, written);

    h->uart = *uart;
    h->io = { h, lockCb, nowMs, uartWriteCb, uartReadCb, clientPutCb, kickCb, waitRoomCb, wakeRoomCb, logCb };
    pb_bridge_init(&h->bridge, &h->io, wire_address);
    unsigned ibsEn = 1u;
    (void)PE_parse_boot_argn("elden-bt-ibs", &ibsEn, sizeof(ibsEn));
    pb_bridge_set_ibs_sleep(&h->bridge, ibsEn != 0u ? 1 : 0);
    pb_bridge_up(&h->bridge, rx, rest, (uint32_t)rest_bytes);

    if (!registerCtl(h) || !publishRegistry(h, written)) {
        pb_bridge_fail(&h->bridge);
        retractAll(h, -ENODEV);
        return -ENODEV;
    }
    bootWrite(h, EldenBtBootReady, epoch, manufacturer, patch_version, 0, written);
    printf("ELDEN-BT-P2: READY ctl=1 svc=1 patch=%04x ibs=%u\n", (unsigned)patch_version, ibsEn ? 1u : 0u);
    return 0;
}

extern "C" void elden_bt_p2_run(void)
{
    HostState *h = __atomic_load_n(&gBtHost, __ATOMIC_ACQUIRE);
    if (!h) return;
    bool loggedFirstIbsSleep = false;
    bool loggedFirstIbsWake = false;
    for (;;) {
        if (__atomic_load_n(&h->stopReq, __ATOMIC_ACQUIRE)) {
            pb_bridge_down(&h->bridge);
            break;
        }
        const int rawMs = pb_bridge_step(&h->bridge);
        if (rawMs < 0) break;
        if (!loggedFirstIbsSleep && h->bridge.ibs.sleeps_sent > 0u) {
            loggedFirstIbsSleep = true;
            printf("ELDEN-BT-IBS: %s %u/%u/%u/%u\n", "sleep",
                   h->bridge.ibs.sleeps_sent, h->bridge.ibs.wakes_sent,
                   h->bridge.ibs.acks_seen, h->bridge.ibs.failures);
        }
        if (!loggedFirstIbsWake && h->bridge.ibs.acks_seen > 0u) {
            loggedFirstIbsWake = true;
            printf("ELDEN-BT-IBS: %s %u/%u/%u/%u\n", "wake",
                   h->bridge.ibs.sleeps_sent, h->bridge.ibs.wakes_sent,
                   h->bridge.ibs.acks_seen, h->bridge.ibs.failures);
        }
        const bool ibsAsleep = (h->bridge.ibs.sleep_enabled != 0u &&
                                h->bridge.ibs.tx == PbIbsAsleep &&
                                h->bridge.ibs.peer_awake == 0u);
        const int ms = pb_bridge_effective_sleep_ms(rawMs, (adreno830_screen_off() != 0u || ibsAsleep) ? 1 : 0);
        if (ms > 0) {
            IOLockLock(h->lock);
            if (!h->kick && !__atomic_load_n(&h->stopReq, __ATOMIC_ACQUIRE))
                IOLockSleepDeadline(h->lock, &h->kick, deadlineMs((unsigned)ms), THREAD_UNINT);
            h->kick = 0;
            IOLockUnlock(h->lock);
        }
    }
    const int err = h->bridge.guard ? -(int)h->bridge.guard : -EIO;
    retractAll(h, err);
    printf("ELDEN-BT-P2: stop g=%u out=%u up=%u vsc=%u ibs=%u/%u/%u/%u\n",
           h->bridge.guard, h->bridge.packets_out, h->bridge.frames_up, h->bridge.vsc_answered,
           h->bridge.ibs.sleeps_sent, h->bridge.ibs.wakes_sent, h->bridge.ibs.acks_seen, h->bridge.ibs.failures);
}

extern "C" void elden_bt_p2_stop(void)
{
    HostState *h = __atomic_load_n(&gBtHost, __ATOMIC_ACQUIRE);
    if (!h) return;
    __atomic_store_n(&h->stopReq, 1u, __ATOMIC_RELEASE);
    IOLockLock(h->lock);
    h->kick = 1u;
    IOLockWakeup(h->lock, &h->kick, true);
    IOLockUnlock(h->lock);
}

extern "C" void elden_bt_p2_fail(int error)
{
    HostState *h = __atomic_load_n(&gBtHost, __ATOMIC_ACQUIRE);
    if (!h) return;
    if (h->bridge.io) pb_bridge_fail(&h->bridge);
    retractAll(h, error ? error : -EIO);
}

extern "C" unsigned elden_bt_p2_state(void)
{
    HostState *h = __atomic_load_n(&gBtHost, __ATOMIC_ACQUIRE);
    return h ? __atomic_load_n(&h->boot.state, __ATOMIC_ACQUIRE) : EldenBtBootOff;
}
