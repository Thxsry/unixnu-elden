/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Elden TB322FC (SM8750P) Sensors Phase 1 — Zero-Risk Read-Only ADSP IPCRTR/QRTR
 * + QMI Service Locator (0x40) + APPS SMMU Top-Bank & compute-cb@4 SID Survey.
 *
 * Strictly boot-arg gated (`sns=1` or higher; default OFF).
 * Zero SMMU writes, zero FastRPC attach (no #692 risk), zero PMIC writes,
 * and heap-allocated QcomQrtr to preserve 24B156 prelink __DATA slack. */
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "QcomQrtr.h"
#include "SensorsSsc.h"
#include "ShengAdsp.h"
void elden_adsp_glink_snapshot(uint32_t *unknown_opens, char *names, size_t names_cap);
void elden_sensors_phase1_start(void);
}

namespace {

constexpr uint32_t kLocalNode = 1u;
constexpr uint32_t kLocatorPort = 1u;
constexpr uint32_t kSscClientPort = 2u;
constexpr uint32_t kSscClientSvc = 400u; /* 0x190 SNS_CLIENT_SVC_ID */

constexpr uint64_t kAppsSmmuBase = 0x15000000ull;
constexpr uint64_t kAppsSmmuSize = 0x100000ull;
constexpr uint32_t kSmmuSlots = 132u;
constexpr uint32_t kSmmuBanks = 83u;
constexpr uint32_t kSmmuCb0Off = 0x80000u;

static const char *const kAudio[] = {"avs/audio", nullptr};
static const char *const kGps[] = {"gps/gps_service", nullptr};
static const QcomPdDomain kDomains[] = {
    {"msm/adsp/audio_pd", 74, kAudio},
    {"msm/adsp/root_pd", 74, nullptr},
    {"msm/adsp/charger_pd", 74, nullptr},
    {"msm/adsp/sensor_pd", 74, nullptr},
    {"msm/cdsp/root_pd", 76, nullptr},
    {"msm/modem/root_pd", 180, kGps},
};

struct Phase1State {
    QcomQrtr qrtr;
    ShengAdspChannel *ch;
    volatile uint32_t linkUps;
    volatile uint32_t linkDowns;
    volatile uint32_t locReqs;
    volatile uint32_t locAns;
    volatile uint32_t locLogged;
    volatile uint32_t sscRx;
    volatile uint32_t sscLogged;
};

static Phase1State *gSns;
static volatile uint32_t gSnsStarted;

int qrtrSendCb(void *, const uint8_t *packet, uint32_t length)
{
    if (!gSns || !gSns->ch) return -1;
    return sheng_adsp_send(gSns->ch, packet, length) ? -1 : 0;
}

void locatorCb(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
               const uint8_t *data, uint32_t length)
{
    if (!gSns) return;
    __atomic_fetch_add(&gSns->locReqs, 1u, __ATOMIC_RELAXED);
    char svcName[65] = {};
    QcomQmiMessage m = {};
    uint32_t size = 0;
    if (!qcom_qmi_parse(data, length, &m)) {
        const uint8_t *name = qcom_qmi_tlv(&m, 0x01, &size);
        if (name && size) {
            const uint32_t n = size < 64u ? size : 64u;
            memcpy(svcName, name, n);
            svcName[n] = 0;
        }
    }
    uint8_t answer[480];
    const uint32_t n = qcom_servloc_answer(kDomains, (unsigned)(sizeof(kDomains) / sizeof(kDomains[0])),
                                           data, length, answer, sizeof(answer));
    int sendRc = -1;
    if (n) {
        sendRc = qcom_qrtr_send_data(q, port, node, from, answer, n);
        if (!sendRc) __atomic_fetch_add(&gSns->locAns, 1u, __ATOMIC_RELAXED);
    }
    if (__atomic_fetch_add(&gSns->locLogged, 1u, __ATOMIC_RELAXED) < 16u) {
        printf("ELDEN-SNS-P1: servloc from=%u:%u msg=0x%x req=\"%s\" ans=%uB rc=%d\n",
               node, from, (unsigned)m.message, svcName[0] ? svcName : "?", n, sendRc);
    }
}

void sscClientCb(void *, QcomQrtr *, uint32_t, uint32_t node, uint32_t from,
                 const uint8_t *data, uint32_t length)
{
    if (!gSns) return;
    __atomic_fetch_add(&gSns->sscRx, 1u, __ATOMIC_RELAXED);
    SscQmi m = {};
    if (ssc_qmi_parse(data, length, &m) != 0) {
        if (__atomic_fetch_add(&gSns->sscLogged, 1u, __ATOMIC_RELAXED) < 48u)
            printf("ELDEN-SNS-SSC: bad qmi from=%u:%u len=%u\n", node, from, length);
        return;
    }
    if (m.type == SSC_QMI_RESPONSE && m.message == SSC_QMI_REQ) {
        SscResponse r = {};
        int rc = ssc_qmi_response(&m, &r);
        if (__atomic_fetch_add(&gSns->sscLogged, 1u, __ATOMIC_RELAXED) < 48u) {
            printf("ELDEN-SNS-SSC: resp txn=%u rc=%d res=%u err=%u cli=(%d:%llu) st=(%d:%u)\n",
                   (unsigned)m.transaction, rc, (unsigned)r.result, (unsigned)r.error,
                   r.has_client, (unsigned long long)r.client_id, r.has_status, (unsigned)r.status);
        }
        return;
    }
    if (m.type == SSC_QMI_INDICATION && (m.message == SSC_QMI_REPORT || m.message == SSC_QMI_JUMBO_REPORT)) {
        int hasCli = 0;
        uint64_t cliId = 0;
        const uint8_t *evMsg = nullptr;
        uint32_t evLen = 0;
        if (ssc_qmi_report(&m, &hasCli, &cliId, &evMsg, &evLen) != 0) {
            if (__atomic_fetch_add(&gSns->sscLogged, 1u, __ATOMIC_RELAXED) < 48u)
                printf("ELDEN-SNS-SSC: bad report msg=0x%x len=%u\n", (unsigned)m.message, length);
            return;
        }
        SscEvents evs = {};
        if (ssc_events_open(&evs, evMsg, evLen) != 0) {
            if (__atomic_fetch_add(&gSns->sscLogged, 1u, __ATOMIC_RELAXED) < 48u)
                printf("ELDEN-SNS-SSC: bad event_msg len=%u\n", evLen);
            return;
        }
        SscEvent ev = {};
        while (ssc_events_next(&evs, &ev) == 1) {
            if (__atomic_fetch_add(&gSns->sscLogged, 1u, __ATOMIC_RELAXED) >= 48u)
                break;
            if (ev.msg_id == SSC_MSG_SUID_EVENT) {
                SscSuidEvent se = {};
                int prc = ssc_parse_suid_event(ev.payload, ev.length, &se);
                printf("ELDEN-SNS-SSC: suid prc=%d type=\"%s\" count=%u more=%u first=%016llx:%016llx\n",
                       prc, se.data_type, se.count, se.more,
                       se.count ? (unsigned long long)se.suid[0].high : 0ull,
                       se.count ? (unsigned long long)se.suid[0].low : 0ull);
            } else if (ev.msg_id == SSC_MSG_SUID_DONE_EVENT) {
                printf("ELDEN-SNS-SSC: suid_done len=%u\n", ev.length);
            } else {
                printf("ELDEN-SNS-SSC: ev msg_id=%u len=%u\n", ev.msg_id, ev.length);
            }
        }
        return;
    }
    if (__atomic_fetch_add(&gSns->sscLogged, 1u, __ATOMIC_RELAXED) < 48u) {
        printf("ELDEN-SNS-SSC: qmi from=%u:%u type=%u msg=0x%x len=%u\n",
               node, from, (unsigned)m.type, (unsigned)m.message, length);
    }
}

void probeSscSuidsReadOnly()
{
    if (!gSns) return;
    const int idx = qcom_qrtr_find_remote(&gSns->qrtr, kSscClientSvc);
    if (idx < 0) {
        printf("ELDEN-SNS-SSC: svc400 not present yet; skipping SUID probe\n");
        return;
    }
    const uint32_t node = gSns->qrtr.remote[idx].node;
    const uint32_t port = gSns->qrtr.remote[idx].port;
    static const char *const kTypes[] = {
        "accel", "gyro", "ambient_light", "proximity", "mag", "hall", "suid", ""
    };
    uint32_t sent = 0;
    for (unsigned i = 0; i < sizeof(kTypes) / sizeof(kTypes[0]); ++i) {
        uint8_t payload[64];
        uint8_t req[128];
        uint8_t qmi[192];
        const uint32_t plen = ssc_build_suid_req(payload, sizeof(payload), kTypes[i], 0, 1);
        const uint32_t rlen = plen ? ssc_build_request(req, sizeof(req), &ssc_suid_lookup, SSC_MSG_SUID_REQ,
                                                       SSC_DELIVERY_WAKEUP, payload, plen, -1) : 0u;
        const uint32_t qlen = rlen ? ssc_build_qmi_request(qmi, sizeof(qmi), (uint16_t)(i + 1u), req, rlen, 0) : 0u;
        int rc = qlen ? qcom_qrtr_send_data(&gSns->qrtr, kSscClientPort, node, port, qmi, qlen) : -2;
        if (rc == 0) ++sent;
        else printf("ELDEN-SNS-SSC: send failed type=\"%s\" qlen=%u rc=%d\n", kTypes[i], qlen, rc);
        IOSleep(100);
    }
    printf("ELDEN-SNS-SSC: probe sent=%u/%u to=%u:%u rx_so_far=%u\n",
           sent, (unsigned)(sizeof(kTypes) / sizeof(kTypes[0])), node, port,
           __atomic_load_n(&gSns->sscRx, __ATOMIC_RELAXED));
}

void ipcrtrStateCb(void *, int up)
{
    if (!gSns) return;
    if (up) {
        const uint32_t ups = __atomic_fetch_add(&gSns->linkUps, 1u, __ATOMIC_RELAXED) + 1u;
        gSns->qrtr.hello_sent = 0;
        gSns->qrtr.hello_received = 0;
        gSns->qrtr.remote_count = 0;
        gSns->qrtr.remote_node = QCOM_QRTR_NODE_BROADCAST;
        qcom_qrtr_start(&gSns->qrtr);
        printf("ELDEN-SNS-P1: ipcrtr UP count=%u hello_sent=%u\n", ups, (unsigned)gSns->qrtr.hello_sent);
    } else {
        const uint32_t downs = __atomic_fetch_add(&gSns->linkDowns, 1u, __ATOMIC_RELAXED) + 1u;
        printf("ELDEN-SNS-P1: ipcrtr DOWN count=%u\n", downs);
    }
}

void ipcrtrRecvCb(void *, const uint8_t *data, uint32_t length)
{
    if (!gSns) return;
    (void)qcom_qrtr_receive(&gSns->qrtr, data, length);
}

inline uint32_t smmuRd32(volatile const uint8_t *base, uint32_t off)
{
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}

void surveyAppsSmmuReadOnly()
{
    IODeviceMemory *mem = IODeviceMemory::withRange(kAppsSmmuBase, kAppsSmmuSize);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    if (!map || !map->getVirtualAddress()) {
        if (map) map->release();
        printf("ELDEN-SNS-P1: smmu map failed\n");
        return;
    }
    volatile const uint8_t *va = reinterpret_cast<volatile const uint8_t *>(map->getVirtualAddress());
    const uint32_t cr0 = smmuRd32(va, 0x00u);
    const uint32_t id0 = smmuRd32(va, 0x20u);
    const uint32_t id1 = smmuRd32(va, 0x24u);
    const uint32_t id2 = smmuRd32(va, 0x28u);
    const uint32_t gfsr = smmuRd32(va, 0x48u);

    uint32_t activeSmrs = 0, freeSmrs = 0, cb4HitMask = 0;
    char smrBuf[220] = {};
    size_t smrAt = 0;
    static const uint32_t kCb4Sids[4] = {0x1004u, 0x1044u, 0x1064u, 0x1084u};
    for (uint32_t i = 0; i < kSmmuSlots; ++i) {
        const uint32_t smr = smmuRd32(va, 0x800u + 4u * i);
        const uint32_t s2cr = smmuRd32(va, 0xc00u + 4u * i);
        if (smr & 0x80000000u) {
            ++activeSmrs;
            const uint32_t sid = smr & 0x7fffu;
            for (unsigned k = 0; k < 4u; ++k) {
                if (sid == kCb4Sids[k]) cb4HitMask |= (1u << k);
            }
            if (smrAt + 24u < sizeof(smrBuf)) {
                int w = snprintf(smrBuf + smrAt, sizeof(smrBuf) - smrAt, "%s%u:%x->%x",
                                 smrAt ? " " : "", i, sid, s2cr & 0xffu);
                if (w > 0) smrAt += (size_t)w;
            }
        } else if (smr == 0u) {
            ++freeSmrs;
        }
    }

    uint32_t activeBanks = 0, topCleanMask = 0;
    char bankBuf[180] = {};
    size_t bankAt = 0;
    for (uint32_t i = 0; i < kSmmuBanks; ++i) {
        const uint32_t cbar = smmuRd32(va, 0x1000u + 4u * i);
        const uint32_t cba2r = smmuRd32(va, 0x1800u + 4u * i);
        const uint32_t sctlr = smmuRd32(va, kSmmuCb0Off + 0x1000u * i);
        const uint32_t fsr = smmuRd32(va, kSmmuCb0Off + 0x1000u * i + 0x58u);
        const bool clean = (cbar == 0u && cba2r == 0u && !(sctlr & 1u) && !(fsr & 0xc00001feu));
        if (i >= 79u && i <= 82u && clean) topCleanMask |= (1u << (i - 79u));
        if (!clean) {
            ++activeBanks;
            if (bankAt + 24u < sizeof(bankBuf)) {
                int w = snprintf(bankBuf + bankAt, sizeof(bankBuf) - bankAt, "%s%u(%x/%x)",
                                 bankAt ? " " : "", i, sctlr & 1u, cbar & 0xffu);
                if (w > 0) bankAt += (size_t)w;
            }
        }
    }

    map->release();
    printf("ELDEN-SNS-P1: smmu cr0=%08x id=%08x/%08x/%08x gfsr=%08x smr=(act=%u free=%u cb4_hit=0x%x) banks=(act=%u top79..82_clean=0x%x)\n",
           cr0, id0, id1, id2, gfsr, activeSmrs, freeSmrs, cb4HitMask, activeBanks, topCleanMask);
    printf("ELDEN-SNS-P1: smmu_smrs=[%s]\n", smrBuf);
    printf("ELDEN-SNS-P1: smmu_banks=[%s]\n", bankBuf);
}

void logQrtrStatus(const char *tag)
{
    if (!gSns) return;
    const QcomQrtr &q = gSns->qrtr;
    char svcs[192] = {};
    size_t at = 0;
    const uint32_t n = q.remote_count <= QCOM_QRTR_MAX_REMOTE ? q.remote_count : QCOM_QRTR_MAX_REMOTE;
    for (uint32_t i = 0; i < n && at + 18u < sizeof(svcs); ++i) {
        int w = snprintf(svcs + at, sizeof(svcs) - at, "%s%x:%x@%u:%u",
                         at ? " " : "", q.remote[i].service, q.remote[i].instance,
                         q.remote[i].node, q.remote[i].port);
        if (w > 0) at += (size_t)w;
    }
    const int sscIdx = qcom_qrtr_find_remote(&q, kSscClientSvc);
    const uint32_t sscNode = sscIdx >= 0 ? q.remote[sscIdx].node : 0u;
    const uint32_t sscPort = sscIdx >= 0 ? q.remote[sscIdx].port : 0u;
    uint32_t unk = 0;
    char unkNames[96] = {};
    elden_adsp_glink_snapshot(&unk, unkNames, sizeof(unkNames));
    printf("ELDEN-SNS-P1: qrtr[%s] hello=%u rnode=%u rx=%u data=%u bad=%u tx=%u loc=(%u/%u) remote=%u ssc400=%d(%u:%u)\n",
           tag, (unsigned)q.hello_received, q.remote_node, q.rx_packets, q.rx_data, q.rx_bad,
           q.tx_packets, gSns->locReqs, gSns->locAns, n, sscIdx, sscNode, sscPort);
    printf("ELDEN-SNS-P1: svcs[%s]=[%s]\n", tag, svcs);
    printf("ELDEN-SNS-P1: glink[%s] unknown_opens=%u names=[%s]\n", tag, unk, unkNames);
}

void surveyThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "elden-sns-p1");
    IOSleep(3000);
    surveyAppsSmmuReadOnly();
    IOSleep(2000);
    logQrtrStatus("t5s");
    probeSscSuidsReadOnly();
    IOSleep(9000);
    logQrtrStatus("t15s");
    IOSleep(15000);
    logQrtrStatus("t30s");
    thread_terminate(current_thread());
}

} // namespace

extern "C" void elden_sensors_phase1_start(void)
{
    /* Defer IPCRTR to ELDEN-SNS-P2 whenever /chosen elden-sns >= 2 or elden-sns/sns >= 2. */
    DTEntry chosen = nullptr;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess && chosen) {
        const void *prop = nullptr;
        unsigned int size = 0;
        if (SecureDTGetProperty(chosen, "elden-sns", &prop, &size) == kSuccess &&
            prop && size >= sizeof(uint32_t)) {
            uint32_t chosenMode = 0;
            memcpy(&chosenMode, prop, sizeof(chosenMode));
            if (chosenMode >= 2u) return;
        }
    }
    unsigned eldenMode = 0;
    if (PE_parse_boot_argn("elden-sns", &eldenMode, sizeof(eldenMode)) && eldenMode >= 2u) return;

    unsigned mode = 0;
    if (!PE_parse_boot_argn("sns", &mode, sizeof(mode)) || mode != 1u) return;
    if (__atomic_exchange_n(&gSnsStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    gSns = static_cast<Phase1State *>(IOMallocZeroData(sizeof(Phase1State)));
    if (!gSns) {
        printf("ELDEN-SNS-P1: alloc failed\n");
        return;
    }
    qcom_qrtr_init(&gSns->qrtr, kLocalNode, qrtrSendCb, nullptr);
    qcom_qrtr_add_service(&gSns->qrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, kLocatorPort, locatorCb, nullptr);
    qcom_qrtr_add_service(&gSns->qrtr, 0u, 0u, kSscClientPort, sscClientCb, nullptr);

    static const ShengAdspClient kIpcrtrClient = {ipcrtrStateCb, ipcrtrRecvCb};
    for (unsigned i = 0; i < 60 && !gSns->ch; ++i) {
        gSns->ch = sheng_adsp_channel("IPCRTR", 2048u, 12u, 0, &kIpcrtrClient, nullptr);
        if (!gSns->ch) IOSleep(100);
    }
    printf("ELDEN-SNS-P1: mode=%u ipcrtr_reg=%d\n", mode, gSns->ch ? 1 : 0);

    thread_t t = nullptr;
    if (kernel_thread_start(surveyThread, nullptr, &t) == KERN_SUCCESS)
        thread_deallocate(t);
}
