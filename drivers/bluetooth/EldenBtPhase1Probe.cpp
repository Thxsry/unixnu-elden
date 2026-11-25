/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (SM8750P) WCN7861 Bluetooth Phase 1 bring-up probe for iPadOS 27.2.1 (24B156).
 *
 * Invariants:
 *   - 100% inert unless /chosen elden-bt >= 1 OR boot-arg elden-bt >= 1.
 *   - ZERO static C++ constructors; heap-allocates all runtime state via IOMallocZeroData.
 *   - 100% read-only UFS LUN 4 access (bluetooth_a/b & modem_a/b); zero UFS writes.
 *   - Mode 1 performs zero PMIC/SPMI/AOSS/RPMh/TLMM/GCC/UART touches.
 *   - Mode 2/3 acquires Bluetooth power through shared WCN owner (WcnSharedPowerApi.h),
 *     coexisting safely with live Wi-Fi, runs UART14 8 Mbps download + HCI bring-up,
 *     and logs `ELDEN-BT: READY ver=... bdaddr=...`. */
#include "EldenBtPhase1Probe.h"
#include "EldenBtUfsFirmware.h"
#include "WcnSharedPowerApi.h"
#include "UartBackend.h"
#include "Wcn7861Startup.h"
#include "Wcn7861Hci.h"
#include "BtTlv.h"
#include "EldenBtHost24B156.h"

#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>

extern "C" {
extern volatile int native_owner_data_status;
__attribute__((weak)) extern volatile int32_t native_adsp_stats[16];
__attribute__((weak)) extern volatile int32_t elden_wifi_stats[12];
extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst) __attribute__((weak_import));
}

namespace {

volatile uint32_t gBtStarted;

struct BtPhase1State {
    unsigned            mode;
    EldenBtUfsLoader    loader;
    EldenBtVerifyReport report;
    uint8_t            *blobs[EldenBtBlobCount];
    size_t              blobLens[EldenBtBlobCount];
    EldenWcnStartup     startup;
    EldenWcnHci         hci;
    uint64_t            epoch;
    void               *uartHandle;
    uint8_t             bdaddr[6];
};

unsigned readConfigU32(const char *key, unsigned fallback)
{
    unsigned v = fallback;
    DTEntry chosen = nullptr;
    if (key && SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess && chosen) {
        const void *prop = nullptr;
        unsigned int size = 0;
        if (SecureDTGetProperty(chosen, key, &prop, &size) == kSuccess && prop && size >= sizeof(uint32_t)) {
            uint32_t raw = 0;
            memcpy(&raw, prop, sizeof(raw));
            return (unsigned)raw;
        }
    }
    if (key && PE_parse_boot_argn(key, &v, sizeof(v))) return v;
    return fallback;
}

uint64_t readUniqueChipSeed(void)
{
    uint64_t seed = 0;
    DTEntry chosen = nullptr;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess && chosen) {
        const void *prop = nullptr;
        unsigned int size = 0;
        if (SecureDTGetProperty(chosen, "unique-chip-id", &prop, &size) == kSuccess &&
            prop && size >= sizeof(seed)) {
            memcpy(&seed, prop, sizeof(seed));
        }
    }
    if (!seed) seed = 0x5442333232464301ull;
    return seed;
}

int ufsFindCb(void *, const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
    return native_ufs_part_find ? native_ufs_part_find(name, lun, first, blocks) : 0;
}

int ufsReadCb(void *, uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
    return native_ufs_part_read ? native_ufs_part_read(lun, lba, blocks, dst) : 0;
}

void *fwAllocCb(void *, size_t bytes)
{
    return bytes ? IOMallocData(bytes) : nullptr;
}

void fwFreeCb(void *, void *ptr, size_t bytes)
{
    if (ptr && bytes) IOFreeData(ptr, bytes);
}

void logPartInfo(const char *label, const EldenBtPartInfo &pi, uint8_t ok)
{
    printf("ELDEN-BT: %s part=%s ok=%u lun=%u lba=%llu blks=%llu bps=%u clus=%u(%u) fat=%u\n",
           label, pi.part_name[0] ? pi.part_name : "-", (unsigned)ok, pi.lun,
           (unsigned long long)pi.first_lba, (unsigned long long)pi.blocks,
           pi.sector_bytes, pi.cluster_bytes, pi.clusters, (unsigned)pi.fat_bits);
}

void releaseBlobs(BtPhase1State *st)
{
    for (unsigned i = 0; i < EldenBtBlobCount; ++i) {
        if (st->blobs[i]) {
            elden_bt_fw_release(st->blobs[i], st->blobLens[i]);
            st->blobs[i] = nullptr;
            st->blobLens[i] = 0;
        }
    }
}

void waitCoexistencePeers(void)
{
    unsigned battMode = 0;
    if (PE_parse_boot_argn("batt", &battMode, sizeof(battMode)) && battMode == 3u) {
        for (unsigned w = 0; w < 80u; ++w) {
            int32_t st = __atomic_load_n(&native_adsp_stats[0], __ATOMIC_ACQUIRE);
            if (st >= 11 || st < 0) break;
            IOSleep(100);
        }
        IOSleep(300);
    }
    unsigned wifiMode = 0;
    if (PE_parse_boot_argn("wifi", &wifiMode, sizeof(wifiMode)) && wifiMode >= 1u) {
        for (unsigned w = 0; w < 150u; ++w) {
            if (__atomic_load_n(&elden_wifi_stats[0], __ATOMIC_ACQUIRE) != 0) break;
            IOSleep(100);
        }
        /* Wait for Peach BHIe amss20.bin download + MISSION MODE + QMI OL-CPR (~1.5-2.5 s after PCIe L0)
         * before acquiring shared WCN BT power / UART14 so Wi-Fi OL-CPR never sees -EAGAIN and WCN7861
         * is out of SBL before BT wake. */
        IOSleep(3500);
    }
}

void runBtPhase1(unsigned mode)
{
    for (unsigned i = 0; i < 120u && __atomic_load_n(&native_owner_data_status, __ATOMIC_ACQUIRE) != 0; ++i)
        IOSleep(250);
    IOSleep(1000);

    auto *st = static_cast<BtPhase1State *>(IOMallocZeroData(sizeof(BtPhase1State)));
    if (!st) {
        printf("ELDEN-BT: state alloc failed\n");
        return;
    }
    st->mode = mode;
    if (mode == 4u && elden_bt_p2_begin() != 0) {
        IOFreeData(st, sizeof(*st));
        return;
    }

    const EldenBtUfsIo ufsIo = { nullptr, ufsFindCb, ufsReadCb, fwAllocCb, fwFreeCb };
    elden_bt_ufs_init(&st->loader, &ufsIo);

    if (mode == 1u) {
        const int vrc = elden_bt_ufs_verify_all(&st->loader, &st->report);
        logPartInfo("bt", st->report.parts[EldenBtPartBluetooth], st->report.part_ok[EldenBtPartBluetooth]);
        logPartInfo("modem", st->report.parts[EldenBtPartModem], st->report.part_ok[EldenBtPartModem]);
        if (vrc == EldenBtFwOk) {
            printf("ELDEN-BT: fw_check 5/5 OK peri=%zu+%zu tmel=%zu bt=%zu+%zu\n",
                   st->report.blob_size[EldenBtBlobPeriFw], st->report.blob_size[EldenBtBlobPeriNv],
                   st->report.blob_size[EldenBtBlobTmel],
                   st->report.blob_size[EldenBtBlobBtFw], st->report.blob_size[EldenBtBlobBtNv]);
        } else {
            printf("ELDEN-BT: fw_check %u/5 FAIL rc=%d rcs=%d,%d,%d,%d,%d\n",
                   st->report.verified_count, vrc,
                   st->report.blob_rc[0], st->report.blob_rc[1], st->report.blob_rc[2],
                   st->report.blob_rc[3], st->report.blob_rc[4]);
        }
        IOFreeData(st, sizeof(*st));
        return;
    }

    /* Mode 2 / 3: verify and retain all 5 blobs in RAM via elden_bt_fw_read before touching hardware. */
    elden_bt_fw_bind(&st->loader);
    static const char *const kBlobNames[EldenBtBlobCount] = {
        "image/brhperifw20.tlv",
        "image/brhperinv20.bin",
        "image/tmel_peach_20.elf",
        "image/brhbtfw20.tlv",
        "image/brhbtnv20.bin",
    };
    unsigned loaded = 0;
    int rc = 0;
    for (unsigned i = 0; i < EldenBtBlobCount; ++i) {
        int brc = elden_bt_fw_read(kBlobNames[i], &st->blobs[i], &st->blobLens[i]);
        st->report.blob_rc[i] = brc;
        st->report.blob_size[i] = st->blobLens[i];
        if (!brc) ++loaded;
        else if (!rc) rc = brc;
    }
    EldenBtPartInfo btInfo = {}, modemInfo = {};
    const uint8_t btOk = (elden_bt_ufs_mount(&st->loader, EldenBtPartBluetooth, &btInfo) == 0) ? 1u : 0u;
    const uint8_t modemOk = (elden_bt_ufs_mount(&st->loader, EldenBtPartModem, &modemInfo) == 0) ? 1u : 0u;
    logPartInfo("bt", btInfo, btOk);
    logPartInfo("modem", modemInfo, modemOk);
    if (rc || loaded != EldenBtBlobCount) {
        printf("ELDEN-BT: fw_check %u/5 FAIL rc=%d rcs=%d,%d,%d,%d,%d\n",
               loaded, rc, st->report.blob_rc[0], st->report.blob_rc[1], st->report.blob_rc[2],
               st->report.blob_rc[3], st->report.blob_rc[4]);
        releaseBlobs(st);
        elden_bt_fw_bind(nullptr);
        if (mode == 4u) elden_bt_p2_fail(rc ? rc : -EIO);
        IOFreeData(st, sizeof(*st));
        return;
    }
    printf("ELDEN-BT: fw_check 5/5 OK peri=%zu+%zu tmel=%zu bt=%zu+%zu\n",
           st->blobLens[0], st->blobLens[1], st->blobLens[2], st->blobLens[3], st->blobLens[4]);

    /* Pure firmware format preflight + per-device BD_ADDR derivation before any power/UART write. */
    EldenWcnHciFirmware fwMeta = {};
    rc = elden_wcn_hci_firmware_prepare(&fwMeta,
                                        st->blobs[EldenBtBlobBtFw], st->blobLens[EldenBtBlobBtFw],
                                        st->blobs[EldenBtBlobBtNv], st->blobLens[EldenBtBlobBtNv]);
    if (rc || !pb_bdaddr_from_seed(readUniqueChipSeed(), st->bdaddr)) {
        printf("ELDEN-BT: preflight fail rc=%d\n", rc);
        releaseBlobs(st);
        elden_bt_fw_bind(nullptr);
        if (mode == 4u) elden_bt_p2_fail(rc ? rc : -EINVAL);
        IOFreeData(st, sizeof(*st));
        return;
    }
    if (memcmp(st->bdaddr, fwMeta.nvm_address, 6) == 0) st->bdaddr[0] ^= 1u;

    waitCoexistencePeers();

    EldenWcnStartupIo uartIo = {};
    rc = elden_wcn_bt_acquire(&st->epoch);
    printf("ELDEN-BT: power acquire rc=%d epoch=%llu\n", rc, (unsigned long long)st->epoch);
    if (!rc) {
        rc = elden_wcn_uart_backend_open(st->epoch, &uartIo, &st->uartHandle);
    }
    if (!rc) {
        rc = elden_wcn_startup_prepare(&st->startup, &uartIo,
                                       st->blobs[EldenBtBlobPeriFw], st->blobLens[EldenBtBlobPeriFw],
                                       st->blobs[EldenBtBlobPeriNv], st->blobLens[EldenBtBlobPeriNv],
                                       st->blobs[EldenBtBlobTmel],   st->blobLens[EldenBtBlobTmel]);
    }
    if (!rc) rc = elden_wcn_startup_run(&st->startup);
    printf("ELDEN-BT: startup rc=%d stage=%u baud=%u prod=%08x rom=%04x soc=%08x\n",
           rc, st->startup.stage, st->startup.baud,
           st->startup.identity.product, st->startup.identity.rom, st->startup.identity.soc);

    if (!rc) {
        rc = elden_wcn_hci_prepare(&st->hci, &st->startup,
                                   st->blobs[EldenBtBlobBtFw], st->blobLens[EldenBtBlobBtFw],
                                   st->blobs[EldenBtBlobBtNv], st->blobLens[EldenBtBlobBtNv],
                                   st->bdaddr);
    }
    if (!rc) rc = elden_wcn_hci_run(&st->hci);

    if (!rc && st->hci.ready) {
        const uint16_t hciRev = (uint16_t)st->hci.local_version[1] | ((uint16_t)st->hci.local_version[2] << 8);
        const uint16_t mfg    = (uint16_t)st->hci.local_version[4] | ((uint16_t)st->hci.local_version[5] << 8);
        const uint16_t lmpSub = (uint16_t)st->hci.local_version[6] | ((uint16_t)st->hci.local_version[7] << 8);
        uint8_t written[6] = {};
        pb_bdaddr_written(st->hci.local_address, written);
        printf("ELDEN-BT: READY ver=hci:%02x/%04x,lmp:%02x/%04x,mfg:%04x,patch:%04x bdaddr=%02x:%02x:%02x:%02x:%02x:%02x segs=%u acks=%u\n",
               st->hci.local_version[0], hciRev, st->hci.local_version[3], lmpSub, mfg,
               st->hci.reported_patch,
               written[0], written[1], written[2], written[3], written[4], written[5],
               st->hci.segments, st->hci.acks);
    } else {
        const uint8_t *hb = st->startup.h4.buf;
        PbEdlVersion ev = {};
        const int evOk = (pb_edl_version(hb, st->startup.h4.have, &ev) == 0);
        printf("ELDEN-BT: hci fail rc=%d stage=%u ready=%u patch=%04x segs=%u h4=%u hdr=%02x%02x%02x%02x%02x%02x%02x f7=%02x f8=%02x\n",
               rc, st->hci.stage, (unsigned)st->hci.ready, st->hci.reported_patch, st->hci.segments,
               st->startup.h4.have,
               st->startup.h4.have > 0 ? hb[0] : 0xffu, st->startup.h4.have > 1 ? hb[1] : 0xffu,
               st->startup.h4.have > 2 ? hb[2] : 0xffu, st->startup.h4.have > 3 ? hb[3] : 0xffu,
               st->startup.h4.have > 4 ? hb[4] : 0xffu, st->startup.h4.have > 5 ? hb[5] : 0xffu,
               st->startup.h4.have > 6 ? hb[6] : 0xffu,
               st->startup.h4.have > 7 ? hb[7] : 0xffu, st->startup.h4.have > 8 ? hb[8] : 0xffu);
        (void)ev; (void)evOk;
    }

    releaseBlobs(st);
    elden_bt_fw_bind(nullptr);

    if (!rc && st->hci.ready && mode == 4u) {
        const uint16_t mfg = (uint16_t)st->hci.local_version[4] | ((uint16_t)st->hci.local_version[5] << 8);
        const uint8_t *rest = st->startup.receive + st->startup.position;
        const size_t restLen = st->startup.received > st->startup.position
                                   ? (st->startup.received - st->startup.position)
                                   : 0u;
        rc = elden_bt_p2_publish(&uartIo, st->epoch, mfg, st->hci.reported_patch,
                                 st->hci.local_address, &st->startup.h4, rest, restLen);
        if (!rc) {
            elden_bt_p2_run();
        }
    } else if (mode == 4u) {
        elden_bt_p2_fail(rc ? rc : -EIO);
    } else if (!rc && st->hci.ready && mode == 3u) {
        printf("ELDEN-BT: parked ready epoch=%llu\n", (unsigned long long)st->epoch);
        return;
    }

    int stopRc = st->epoch ? elden_wcn_bt_stop(st->epoch) : 0;
    int uartRc = (!stopRc && st->uartHandle) ? elden_wcn_uart_backend_close(st->uartHandle) : stopRc;
    printf("ELDEN-BT: stop pwr=%d uart=%d\n", stopRc, uartRc);
    if (!stopRc && !uartRc) {
        IOFreeData(st, sizeof(*st));
    }
}

void btWorker(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "elden-bt-p1");
    runBtPhase1((unsigned)(uintptr_t)arg);
    thread_terminate(current_thread());
}

} // namespace

extern "C" void elden_bt_probe(void)
{
    unsigned mode = readConfigU32("elden-bt", 0u);
    if (mode == 0u || mode > 4u) return; /* 100% inert by default */
    if (__atomic_exchange_n(&gBtStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    thread_t thr = THREAD_NULL;
    kern_return_t kr = kernel_thread_start(btWorker, (void *)(uintptr_t)mode, &thr);
    if (kr == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        printf("ELDEN-BT: thread start failed kr=%d\n", (int)kr);
    }
}
