// SPDX-License-Identifier: BSD-2-Clause-Patent
// The WiFi module's network side: the Ethernet interface the system routes through, the registry entries by which the wireless daemon and
// the network configuration find a wireless interface, and the Apple80211 requests (ioctls on that interface) the daemon uses to scan,
// join and read state. Nothing here talks to the radio: it calls the module's station interface (nw_abi.h) and turns what it answers into
// the structures the system's wireless framework reads.
//
// Layouts below are those the framework reads and writes; where a field's meaning is not known it is left zero. Every request is written
// to the log (type, direction, length) and a request that is not handled is refused, so which ones the framework needs shows in the log.
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <sys/kern_event.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_media.h>
#include <net/if_ether.h>
#include <net/kpi_interface.h>
#ifndef IFNET_SCHED_MODEL_NORMAL
#define IFNET_SCHED_MODEL_NORMAL 0
#endif
extern "C" {
#include <net/bpf.h>
}
#include <net/if_types.h>
#include <netinet/in.h>
#include <sys/kpi_mbuf.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <stdarg.h>
#include "nw_abi.h"
#include "nw_awdl_probe.h"
#include "nw_control_endpoint.h"
#include "WifiScan.h"
#include "WifiScanResult.h"
#include "WifiScanPolicy.h"

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
// macOS: en0 is ShengEthernet (an IOEthernetController of the original IONetworkingFamily, ShengEthernet.cpp), which carries this
// module's frames; the family's IONetworkInterface, IONetworkStack and IO80211 classes exist there, so none is defined here, and no
// ifnet of its own is made. The interface's ifnet exists once the network configuration has named it.
#define SHENG_WIFI_ETHERNET 1
extern "C" bool sheng_ethernet_wifi_attach(int (*output)(mbuf_t), int (*request)(unsigned long, void *),
                                           int (*kernelRequest)(unsigned long, void *, void *, uint32_t));
extern "C" void sheng_ethernet_wifi_link(bool up);
extern "C" ifnet_t sheng_ethernet_ifnet(void);
#else
#define SHENG_WIFI_ETHERNET 0
#endif
extern "C" void native_wifi_logf(int level, const char *fmt, ...);
extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size);
extern "C" void sheng_wifi_wake(void);   // WifiProbe.cpp: the WiFi thread sends the queued frame now
extern "C" int in6_domifattach(ifnet_t ifp);
extern "C" int in6_ifattach_aliasreq(ifnet_t ifp, ifnet_t altifp, void *ifra0);
extern "C" int in6_setscope(struct in6_addr *in6, ifnet_t ifp, uint32_t *ret_id);
extern "C" void nd6_cache_lladdr(ifnet_t ifp, struct in6_addr *from, char *lladdr, int lladdrlen, int type, int code, int *did_update);
#ifndef IFEF_LOCALNET_PRIVATE
#define IFEF_LOCALNET_PRIVATE 0x00020000u
#endif
#ifndef IFEF_AWDL
#define IFEF_AWDL 0x00100000u
#endif
#ifndef IFEF_NOACKPRI
#define IFEF_NOACKPRI 0x00200000u
#endif

#define SIOCSA80211 0x802869c8UL   // _IOW('i', 200, struct apple80211req)
#define SIOCGA80211 0xc02869c9UL   // _IOWR('i', 201, struct apple80211req)

// (the header declares it without C linkage; the symbol is the C one)
extern "C" int sheng_kev_post(struct kev_msg *) __asm__("_kev_post_msg");
extern "C" int boot_kthread_report(const char *name, char *out, unsigned size);   // BootUiTraceProbe.c
extern "C" unsigned boot_cpu_kick(char *out, unsigned size);                      // BootUiTraceProbe.c
extern "C" volatile uint32_t pagani_screen_state __attribute__((weak_import));
extern "C" uint32_t adreno830_screen_off(void) __attribute__((weak_import));
extern "C" void elden_pm_extend_dark_wake(uint32_t ms) __attribute__((weak_import));
extern "C" __attribute__((weak, noinline)) void elden_bind_ncc0(unsigned) {}

namespace {

struct apple80211req {
  char req_if_name[16];
  int32_t req_type;
  int32_t req_val;
  uint32_t req_len;
  uint32_t req_kernel;   // the layout's padding: nonzero when req_data is a kernel buffer (a user client's request); an ioctl clears it
  user_addr_t req_data;
};
static_assert(sizeof(apple80211req) == 40 && __builtin_offsetof(apple80211req, req_data) == 32, "request layout");

// request types
enum {
  kSsid = 1, kAuthType = 2, kCipherKey = 3, kChannel = 4, kPowerSave = 5, kTxPower = 7, kRate = 8, kBssid = 9, kScanReq = 10, kScanResult = 11,
  kCardCaps = 12, kState = 13, kPhyMode = 14, kOpMode = 15, kRssi = 16, kNoise = 17, kPower = 19, kAssociate = 20, kAssociateResult = 21,
  kDisassociate = 22, kSupportedChannels = 27, kLocale = 28, kDeauth = 29, kDriverVersion = 43, kHardwareVersion = 44, kCountryCode = 51,
  kRadioInfo = 54, kScanReqMultiple = 86, kScanCacheClear = 90, kVirtualIfCreate = 94, kVirtualIfDelete = 95,
  kVirtualIfRole = 96, kVirtualIfParent = 97, kCurrentNetwork = 103, kRssiBounds = 106, kChannelsInfo = 207,
  kHwSupportedChannels = 254, kAbortScan = 382, kVirtualIfState = 503,
};
// The scan request's type field (offset 0x34): 3 asks for the results already held; the framework reads them at once, without waiting
// for the scan-done event.
enum { kScanTypeCached = 3 };
// events
enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10 };
// results of an association, as the framework numbers them
enum { kAssocPending = 0, kAssocOk = 1, kAssocFailed = 2, kAssocTimeout = 9, kAssocBadKey = 21 };

// 24A446 _dispatchAsyncAssocEvent reads ten 52-byte AP records followed by
// result at 0x214 and its validity flag at 0x218. An empty event is unsafe.
struct assoc_event27 {
  uint8_t attempts[10][52];
  uint32_t reserved[2], reason, result, has_result;
};
static_assert(sizeof(assoc_event27) == 540 && __builtin_offsetof(assoc_event27, result) == 0x214 &&
              __builtin_offsetof(assoc_event27, has_result) == 0x218, "24A446 association event");

using channel = sheng_wifi_channel;
struct channels_list { uint32_t version, count; channel list[401]; uint32_t unused; };           // 4824 bytes
using scan_result = sheng_wifi_scan_result;                                                       // 0x8e8 bytes (WifiScanResult.h)
struct assoc_parameters {
  uint32_t ssid_length; uint8_t ssid[32]; uint8_t bssid[6], unused[2];
  uint32_t key_version, key_length, key_cipher; uint16_t key_flags, key_index; uint8_t key[64];
};
struct assoc_request {                                                                            // legacy: 592 bytes
  uint32_t version; uint16_t mode, auth_lower, auth_upper, unused;
  assoc_parameters network; uint8_t rest[0x250 - 0x88];
};
// 24A446 IO80211 __performAssociation uses 32-bit authentication fields. The network
// prefix moves by four bytes; the trailing fields also grow. Both requests use version 1.
struct assoc_request27 {                                                                          // 656 bytes
  uint32_t version; uint16_t mode, unused; uint32_t auth_lower, auth_upper;
  assoc_parameters network; uint8_t rest[0x290 - 0x8c];
};
struct link_event { uint8_t down, unused0[3]; int32_t rssi; uint16_t snr, noise; uint8_t unused1[4]; uint8_t involuntary, unused2[3]; uint32_t reason, subreason; uint8_t unused3[4]; };
static_assert(sizeof(scan_result) == SHENG_WIFI_SCAN_RESULT_BYTES && __builtin_offsetof(scan_result, ssid_length) == 0x60 &&
              __builtin_offsetof(scan_result, age_ms) == 0x84 && __builtin_offsetof(scan_result, elements) == SHENG_WIFI_SCAN_ELEMENTS &&
              __builtin_offsetof(scan_result, timestamp) == SHENG_WIFI_SCAN_TIMESTAMP, "scan result layout");
static_assert(sizeof(assoc_parameters) == 0x7c && __builtin_offsetof(assoc_parameters, key) == 0x3c &&
              __builtin_offsetof(assoc_parameters, key_length) == 0x30 &&
              __builtin_offsetof(assoc_parameters, key_cipher) == 0x34, "association network prefix");
static_assert(sizeof(assoc_request) == 592 && __builtin_offsetof(assoc_request, network) == 0x0c, "legacy association layout");
static_assert(sizeof(assoc_request27) == 656 && __builtin_offsetof(assoc_request27, network) == 0x10, "24A446 association layout");
static_assert(sizeof(channels_list) == 4824, "channel list layout");
static_assert(sizeof(link_event) == 32, "link event layout");

ifnet_t gIf;
uint8_t gMac[6];
lck_grp_t *gGrp;
lck_mtx_t *gLock;
bool gPower = true;
uint32_t gPowerSave = 1u;
bool gLinkSuppressed;   // hide the old station snapshot while an explicit disconnect drains
bool gKeepJoin;         // wifi-aj=2: the unattended test join owns the association; the wireless daemon's disconnects are not carried out
bool gKeyed;   // the last join used a passphrase
uint32_t gRxFrames, gRxErrors; int gRxLastError;
uint32_t gRxNoBuffer, gRxChains, gRxLongest;   // frames dropped for want of a buffer, frames that took a chain, the longest frame
mbuf_t gRxHead, gRxTail;
mbuf_t gRxSpare;         // spare packets of the batch being received (WiFi thread only)
mbuf_t gRxSpareParked;   // the same list between two batches: the next batch takes it back, the traffic thread frees it once receive is quiet
uint32_t gRxBulkAllocations, gRxAllocRetries;
uint32_t gRxPendingPackets, gRxPendingBytes, gRxBatches, gRxLargestBatch;
uint32_t gRxBatchSizes[7];   // batches of 1, 2-3, 4-7, 8-15, 16-31, 32-63 and 64 frames
uint32_t gTxRefused;         // frames the module's transmit queue did not take
uint32_t gTxInFlight;        // frames queued in Ath12kWifi awaiting transmit/release
uint32_t gTxStartKicks;      // if_start invocations
bool gLinkUp;                // cached station link state for TX pull / purge
// log-wifi=1: the time each stage of a received frame takes on the WiFi thread (mach time units) and the order of TCP segments.
bool gRxProfile;
struct { uint64_t alloc, copy, input; } gRxTime;
struct { unsigned count, kicks, cleared, longest; bool kicked; } gStall;   // input thread stalls (check_input)   // frames handed to the stack, refused ones and the last refusal
int gAssocResult = kAssocPending;
bool gAssocModern;
bool gJoinPending;
struct ScanClientCursor { pid_t pid; unsigned idx; uint32_t gen; uint64_t stamp; };
constexpr unsigned kScanCursorSlots = 16;
ScanClientCursor gScanCursors[kScanCursorSlots];
uint32_t gScanCursorGen = 1;
uint64_t gScanCursorTick = 0;
unsigned gScanning;

static unsigned &scan_cursor_for_caller() {
  const pid_t pid = proc_selfpid();
  const uint32_t gen = __atomic_load_n(&gScanCursorGen, __ATOMIC_ACQUIRE);
  const uint64_t tick = ++gScanCursorTick;
  unsigned freeSlot = kScanCursorSlots, lruSlot = 0;
  uint64_t lruStamp = UINT64_MAX;
  for (unsigned i = 0; i < kScanCursorSlots; ++i) {
    if (gScanCursors[i].pid == pid && gScanCursors[i].stamp != 0) {
      if (gScanCursors[i].gen != gen) { gScanCursors[i].idx = 0; gScanCursors[i].gen = gen; }
      gScanCursors[i].stamp = tick;
      return gScanCursors[i].idx;
    }
    if (gScanCursors[i].stamp == 0 && freeSlot == kScanCursorSlots) freeSlot = i;
    if (gScanCursors[i].stamp < lruStamp) { lruStamp = gScanCursors[i].stamp; lruSlot = i; }
  }
  const unsigned slot = (freeSlot < kScanCursorSlots) ? freeSlot : lruSlot;
  gScanCursors[slot] = { pid, 0, gen, tick };
  return gScanCursors[slot].idx;
}
// When the channels were last scanned on the air and since when the link is up (WifiScanPolicy.h), in ms of the clock that counts sleep.
sheng_wifi_air gAir;
uint64_t gLinkUpMs;
uint64_t continuous_ms() { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_continuous_time(), &ns); return ns / 1000000; }
bool gUserJoin;  // the wireless daemon joined, left or switched the radio itself: the unattended test join steps aside
uint32_t gLogged[256 / 32];

void log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void log(int level, const char *fmt, ...) {
  char line[160]; va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
  native_wifi_logf(level, "%s", line);
}

#if !SHENG_WIFI_ETHERNET
void push_uc_event(bool toAwdl, uint32_t code, const void *payload, uint16_t len);
#else
inline void push_uc_event(bool, uint32_t, const void *, uint16_t) {}
#endif

// ---- events to the framework: class IEEE 802.11 (6), subclass 1, data starting with the interface name ----
void post_event(uint32_t code, const void *payload, size_t length) {
  char name[16] = "en0";
  struct kev_msg msg; memset(&msg, 0, sizeof msg);
  msg.vendor_code = KEV_VENDOR_APPLE; msg.kev_class = 6; msg.kev_subclass = 1; msg.event_code = code;
  msg.dv[0].data_length = sizeof name; msg.dv[0].data_ptr = name;
  msg.dv[1].data_length = static_cast<uint32_t>(length); msg.dv[1].data_ptr = const_cast<void *>(payload);
  const int error = sheng_kev_post(&msg);
  push_uc_event(false, code, payload, static_cast<uint16_t>(length <= NW_AWDL_RING_MAX_PAYLOAD ? length : NW_AWDL_RING_MAX_PAYLOAD));
  if (code != kEvScanDone || error) log(6, "wifi-net: event %u bytes %u -> %d", code, static_cast<unsigned>(length), error);
}
// link state for the network configuration: the interface's flags and the stack's own link events
void post_link(bool up) {
  gLinkUpMs = up ? continuous_ms() : 0;
  __atomic_store_n(&gLinkUp, up, __ATOMIC_RELEASE);
#if SHENG_WIFI_ETHERNET
  sheng_ethernet_wifi_link(up);   // the family posts the link events and sets the interface's flags
#else
  if (!gIf) return;
  ifnet_set_flags(gIf, up ? IFF_RUNNING : 0, IFF_RUNNING);
  if (!up) ifnet_purge(gIf);
  struct { struct net_event_data data; } payload; memset(&payload, 0, sizeof payload);
  payload.data.if_family = IFNET_FAMILY_ETHERNET; payload.data.if_unit = 0; snprintf(payload.data.if_name, sizeof payload.data.if_name, "en");
  struct kev_msg msg; memset(&msg, 0, sizeof msg);
  msg.vendor_code = KEV_VENDOR_APPLE; msg.kev_class = KEV_NETWORK_CLASS; msg.kev_subclass = KEV_DL_SUBCLASS; msg.event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
  msg.dv[0].data_length = sizeof payload; msg.dv[0].data_ptr = &payload;
  sheng_kev_post(&msg);
  if (up) { ifnet_start(gIf); sheng_wifi_wake(); }
#endif
}

void post_link_down(bool involuntary, int reason) {
  post_link(false);
  link_event ev{}; ev.down = 1; ev.involuntary = involuntary; ev.reason = static_cast<uint32_t>(reason);
  post_event(kEvLinkChanged, &ev, sizeof ev);
  post_event(kEvSsidChanged, nullptr, 0); post_event(kEvBssidChanged, nullptr, 0);
}
void post_association_result() {
  if (gAssocModern) {
    assoc_event27 event{}; event.result = gAssocResult; event.has_result = 1;
    nw_wifi_status current; nw_wifi_status_get(&current);
    memcpy(event.attempts[0], current.bssid, 6);
    post_event(kEvAssocDone, &event, sizeof event);
  } else post_event(kEvAssocDone, nullptr, 0);
}
void disconnect_user() {
  // The unattended test join (wifi-aj=2) keeps its network: the wireless daemon, which did not make this association, asks to
  // leave it within seconds (run108: joined three times, "link lost: reason 3" four times, no address).
  if (gKeepJoin) { log(6, "wifi-net: a disconnect request is not carried out (wifi-aj=2)"); return; }
  const bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
  gUserJoin = true; gLinkSuppressed = true; gAssocResult = kAssocFailed;
  nw_wifi_disconnect();
  sheng_wifi_wake();
  // A requested disconnect suppresses the station's link_lost callback. Notify
  // both BSD and Apple80211 here, before asynchronous firmware teardown completes.
  log(6, "wifi-net: explicit link down");
  post_link_down(false, 0);
  if (pending) post_association_result();
}
int drain_disconnect() {
  disconnect_user(); sheng_wifi_wake();
  // Ioctls run on the requesting process, independently of the station worker.
  // Do not replace its one-slot DISCONNECT request with CONNECT before teardown.
  for (unsigned waited = 0; waited < 2000; waited += 10) {
    nw_wifi_status current; nw_wifi_status_get(&current);
    if (current.state < NW_STA_AUTH) return 0;
    IOSleep(10);
  }
  log(4, "wifi-net: disconnect did not drain within 2000 ms");
  return ETIMEDOUT;
}
void visible_status(nw_wifi_status &st) {
  nw_wifi_status_get(&st);
  if (!gPower || gLinkSuppressed) {
    st.state = NW_STA_IDLE; st.ssid_len = 0; memset(st.ssid, 0, sizeof st.ssid);
    memset(st.bssid, 0, sizeof st.bssid); st.freq_mhz = 0; st.signal_dbm = 0;
  }
}

// ---- what the module tells us ----
void on_scan_done() { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); __atomic_fetch_add(&gScanCursorGen, 1u, __ATOMIC_RELEASE); post_event(kEvScanDone, nullptr, 0); }
// A scan answered from the cache finishes after the time a short scan takes: answered at once, the daemon asks again straight away.
thread_call_t gCachedScan;
void cached_scan_done(thread_call_param_t, thread_call_param_t) { on_scan_done(); }
void on_connect_done(int result) {
  if (!gPower || gLinkSuppressed) {
    log(6, "wifi-net: ignore join completion after explicit disconnect: %d", result);
    return;
  }
  nw_wifi_status snapshot; nw_wifi_status_get(&snapshot);
  if (result == NW_RES_OK && snapshot.state != NW_STA_UP) {
    log(6, "wifi-net: ignore authorization without an active link"); return;
  }
  gAssocResult = result == NW_RES_OK ? kAssocOk : result == NW_RES_BAD_KEY ? kAssocBadKey : result == NW_RES_TIMEOUT ? kAssocTimeout : kAssocFailed;
  const bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
  log(6, "wifi-net: join finished: module result %d", result);
  post_link(result == NW_RES_OK);
  if (result == NW_RES_OK) {
    post_event(kEvSsidChanged, nullptr, 0); post_event(kEvBssidChanged, nullptr, 0);
    nw_wifi_status st; nw_wifi_status_get(&st);
    link_event ev; memset(&ev, 0, sizeof ev); ev.rssi = st.signal_dbm; ev.noise = static_cast<uint16_t>(-95); ev.snr = st.signal_dbm > -95 ? st.signal_dbm + 95 : 0;
    post_event(kEvLinkChanged, &ev, sizeof ev);
  }
  if (pending) post_association_result();
}
void on_link_lost(int reason) {
  log(6, "wifi-net: link lost: reason %d", reason);
  gAssocResult = kAssocFailed;
  post_link_down(true, reason);
}
void on_link_update(const nw_wifi_status *status) {
  if (!gPower || gLinkSuppressed || status->state != NW_STA_UP || status->signal_dbm >= 0) return;
  link_event event{}; event.rssi = status->signal_dbm;
  event.noise = static_cast<uint16_t>(-95); event.snr = status->signal_dbm > -95 ? status->signal_dbm + 95 : 0;
  post_event(kEvLinkChanged, &event, sizeof event);
}
// What the address configuration exchanges, as it crosses the interface: DHCP messages (type, transaction, offered address) and ARP, the first
// ones of each direction, and per-kind counts for the traffic line.
struct Kinds { uint32_t arp, ip4, dhcp, ip6, other; } gKindsIn, gKindsOut;
void note_frame(const uint8_t *e, size_t n, bool out) {
  Kinds &k = out ? gKindsOut : gKindsIn; const unsigned type = n >= 14 ? (e[12] << 8 | e[13]) : 0; const char *dir = out ? "out" : "in";
  if (type == 0x0806) {
    k.arp++; static unsigned shown[2];
    if (n >= 42 && (gRxProfile || shown[out] < 4)) { ++shown[out]; log(6, "wifi-net: arp %s op %u %u.%u.%u.%u asks %u.%u.%u.%u", dir, e[21], e[28], e[29], e[30], e[31], e[38], e[39], e[40], e[41]); }
    return; }
  if (type == 0x86dd) { k.ip6++; return; }
  if (type != 0x0800 || n < 34) { k.other++; return; }
  k.ip4++;
  /* Round 39: Slide Dark Wake hold (+5 s, rate-limited to 500 ms) on unicast IPv4 RX/TX while screen is off
   * so active ping/HTTP/SSH/APNs exchanges complete cleanly without mid-request S2Idle re-entry. */
  if (!(e[0] & 1u) && adreno830_screen_off && adreno830_screen_off() != 0u && elden_pm_extend_dark_wake) {
    static volatile uint64_t sLastDarkWakeExtTicks = 0;
    uint64_t cnt = 0, frq = 0;
    __asm__ volatile("mrs %0, cntvct_el0\n\tmrs %1, cntfrq_el0" : "=r"(cnt), "=r"(frq));
    const uint64_t interval = frq ? (frq / 2ull) : 9600000ull; /* 500 ms */
    const uint64_t prev = __atomic_load_n(&sLastDarkWakeExtTicks, __ATOMIC_RELAXED);
    if (prev == 0 || cnt - prev >= interval) {
      __atomic_store_n(&sLastDarkWakeExtTicks, cnt, __ATOMIC_RELAXED);
      elden_pm_extend_dark_wake(5000u);
    }
  }
  const uint8_t *ip = e + 14; const unsigned ihl = (ip[0] & 15) * 4;
  if (ip[9] != 17 || n < 14 + ihl + 8) return;
  const uint8_t *udp = ip + ihl; const unsigned sp = udp[0] << 8 | udp[1], dp = udp[2] << 8 | udp[3];
  if (!((sp == 67 || sp == 68) && (dp == 67 || dp == 68))) return;
  k.dhcp++; const uint8_t *b = udp + 8; const size_t bl = n - (b - e); unsigned msg = 0;
  for (size_t o = 240; bl >= 240 && o + 2 <= bl && b[o] != 255; o += b[o] ? 2 + b[o + 1] : 1) if (b[o] == 53 && o + 2 < bl) { msg = b[o + 2]; break; }
  static unsigned shown[2]; if (shown[out]++ < 24 && bl >= 240)
    log(6, "wifi-net: dhcp %s type %u xid %02x%02x%02x%02x flags %02x%02x to %02x:%02x:%02x:%02x:%02x:%02x yiaddr %u.%u.%u.%u", dir, msg, b[4], b[5], b[6], b[7], b[10], b[11],
        e[0], e[1], e[2], e[3], e[4], e[5], b[16], b[17], b[18], b[19]);
  // An offer or acknowledgement: the network settings the server hands out (mask, router, name servers, lease), to tell a server that
  // gives no IPv4 name server from a client that drops one.
  if (out || (msg != 2 && msg != 5)) return;
  char opts[124]; int at = 0;   // fits the 160-byte log line
  for (size_t o = 240; o + 2 <= bl && b[o] != 255 && at >= 0 && at < static_cast<int>(sizeof opts) - 24; o += b[o] ? 2 + b[o + 1] : 1) {
    if (!b[o]) continue;
    const unsigned code = b[o], len = b[o + 1]; const uint8_t *v = b + o + 2;
    if (o + 2 + len > bl) break;
    if ((code == 1 || code == 3 || code == 6 || code == 54) && len >= 4)
      for (unsigned i = 0; i + 4 <= len && at < static_cast<int>(sizeof opts) - 24; i += 4)
        at += snprintf(opts + at, sizeof opts - at, " %u=%u.%u.%u.%u", code, v[i], v[i + 1], v[i + 2], v[i + 3]);
    else if (code == 51 && len == 4) at += snprintf(opts + at, sizeof opts - at, " 51=%u", v[0] << 24 | v[1] << 16 | v[2] << 8 | v[3]);
    else at += snprintf(opts + at, sizeof opts - at, " %u", code);
  }
  log(6, "wifi-net: dhcp %s type %u options%s", dir, msg, opts);
}
// Receive measurements (log-wifi=1; nothing is read or counted without it).
inline uint64_t rx_now() { return gRxProfile ? mach_absolute_time() : 0; }
// Whether TCP segments reach the stack in sequence order, and how old a gap in the sequence is when its first byte arrives. A frame the
// radio delivered late (a retry inside the block acknowledgement window) follows within milliseconds; a segment lost before the radio,
// or dropped on this board, comes back with the sender's retransmission a round trip later. Flows are told apart by a hash of the
// source address and the ports; the eight most recent are followed, and of each only its oldest open gap.
struct TcpFlow { uint32_t key, next, gap, stamp; uint64_t opened; };
struct { uint32_t inOrder, ahead, late, clock, closed[5]; TcpFlow flow[8]; } gTcp;
void note_order(const uint8_t *e, size_t n) {
  if (n < 14 + 20 + 20) return;
  const unsigned type = e[12] << 8 | e[13]; const uint8_t *ip = e + 14, *tcp; uint32_t key; unsigned payload;
  if (type == 0x0800) {
    const unsigned ihl = (ip[0] & 15) * 4, total = ip[2] << 8 | ip[3];
    if (ip[0] >> 4 != 4 || ihl < 20 || ip[9] != 6 || (ip[6] & 0x3f) || ip[7] || n < 14 + ihl + 20) return;   // TCP, not a fragment
    tcp = ip + ihl; const unsigned header = ihl + (tcp[12] >> 4) * 4;
    if (total < header) return;
    payload = total - header; memcpy(&key, ip + 12, 4);
  } else if (type == 0x86dd) {
    const unsigned length = ip[4] << 8 | ip[5];
    if (ip[0] >> 4 != 6 || ip[6] != 6 || n < 14 + 40 + 20) return;   // TCP right after the fixed header
    tcp = ip + 40; const unsigned header = (tcp[12] >> 4) * 4;
    if (length < header) return;
    payload = length - header; memcpy(&key, ip + 20, 4);
  } else return;
  if (!payload) return;
  uint32_t ports; memcpy(&ports, tcp, 4); key = (key ^ ports) * 2654435761u; if (!key) key = 1;
  const uint32_t seq = static_cast<uint32_t>(tcp[4]) << 24 | tcp[5] << 16 | tcp[6] << 8 | tcp[7], end = seq + payload;
  TcpFlow *flow = nullptr, *oldest = &gTcp.flow[0];
  for (TcpFlow &f : gTcp.flow) {
    if (f.key == key) { flow = &f; break; }
    if (static_cast<int32_t>(f.stamp - oldest->stamp) < 0) oldest = &f;
  }
  const uint32_t stamp = ++gTcp.clock;
  if (!flow) { *oldest = TcpFlow{key, end, 0, stamp, 0}; return; }
  flow->stamp = stamp;
  const int32_t ahead = static_cast<int32_t>(seq - flow->next);
  if (ahead == 0) { gTcp.inOrder++; flow->next = end; return; }
  if (ahead > 0) {   // sequence space was skipped: a gap opens
    gTcp.ahead++;
    if (!flow->opened) { flow->opened = mach_absolute_time(); flow->gap = flow->next; }
    flow->next = end; return;
  }
  gTcp.late++;       // below the highest byte seen: a late or repeated segment
  if (flow->opened && static_cast<int32_t>(seq - flow->gap) <= 0 && static_cast<int32_t>(end - flow->gap) > 0) {
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - flow->opened, &ns);
    gTcp.closed[ns < 2000000 ? 0 : ns < 10000000 ? 1 : ns < 50000000 ? 2 : ns < 150000000 ? 3 : 4]++;
    flow->opened = 0;
  }
  if (static_cast<int32_t>(end - flow->next) > 0) flow->next = end;
}
void free_rx_list(mbuf_t list) {
  while (list) {
    mbuf_t packet = list; list = mbuf_nextpkt(packet);
    mbuf_setnextpkt(packet, nullptr); mbuf_freem(packet);
  }
}
// The traffic thread, once a second: spare packets that no batch took back during that second go back to the system.
void age_rx_spares() {
  static uint32_t seen;
  const uint32_t batches = gRxBatches;
  if (batches == seen) free_rx_list(__atomic_exchange_n(&gRxSpareParked, static_cast<mbuf_t>(nullptr), __ATOMIC_ACQ_REL));
  seen = batches;
}
void flush_rx() {
  if (gRxHead) {
    mbuf_t packets = gRxHead; const uint32_t count = gRxPendingPackets, bytes = gRxPendingBytes;
    gRxHead = gRxTail = nullptr; gRxPendingPackets = gRxPendingBytes = 0;
    struct ifnet_stat_increment_param inc{}; inc.packets_in = count; inc.bytes_in = bytes;
    const uint64_t began = rx_now();
    const errno_t error = ifnet_input(gIf, packets, &inc);
    gRxTime.input += rx_now() - began;
    gRxBatches++; if (count > gRxLargestBatch) gRxLargestBatch = count;
    gRxBatchSizes[count >= 64 ? 6 : count >= 32 ? 5 : count >= 16 ? 4 : count >= 8 ? 3 : count >= 4 ? 2 : count >= 2 ? 1 : 0]++;
    if (error) { gRxErrors += count; gRxLastError = error; } else gRxFrames += count;
  }
  // The spare packets of a refill (at most 15) wait for the next batch instead of being freed and allocated again around every
  // batch of a few frames. They are parked where the traffic thread finds them: it frees them when a second passes without a batch.
  if (gRxSpare) {
    free_rx_list(__atomic_exchange_n(&gRxSpareParked, gRxSpare, __ATOMIC_ACQ_REL));
    gRxSpare = nullptr;
  }
}
mbuf_t allocate_rx(size_t length) {
  if (length <= 2048) {
    if (!gRxSpare) gRxSpare = __atomic_exchange_n(&gRxSpareParked, static_cast<mbuf_t>(nullptr), __ATOMIC_ACQ_REL);
    if (!gRxSpare) {
      unsigned chunks = 1;
      if (!mbuf_allocpacket_list(16, MBUF_DONTWAIT, 2048, &chunks, &gRxSpare)) gRxBulkAllocations++;
    }
    if (gRxSpare) {
      mbuf_t packet = gRxSpare; gRxSpare = mbuf_nextpkt(packet);
      mbuf_setnextpkt(packet, nullptr); return packet;
    }
  }
  mbuf_t packet = nullptr;
  if (mbuf_allocpacket(MBUF_DONTWAIT, length, nullptr, &packet)) return nullptr;
  return packet;
}
void note_packet(void *context, size_t length, nw_packet_reader reader, bool out) {
  uint8_t header[64]; const size_t peek = length < sizeof(header) ? length : sizeof(header);
  if (reader(context, 0, header, peek)) return;
  bool dhcp = false;
  if (peek >= 42 && header[12] == 8 && header[13] == 0 && header[23] == 17) {
    const unsigned offset = 14 + (header[14] & 15) * 4;
    if (offset + 4 <= peek) {
      const unsigned source = header[offset] << 8 | header[offset + 1], destination = header[offset + 2] << 8 | header[offset + 3];
      dhcp = (source == 67 || source == 68) && (destination == 67 || destination == 68);
    }
  }
  if (dhcp && length <= 2000) {
    uint8_t frame[2000]; if (!reader(context, 0, frame, length)) note_frame(frame, length, out);
  } else note_frame(header, peek, out);
}
void on_rx_packet_csum(void *context, size_t length, nw_packet_reader reader, uint32_t rx_csum_flags) {
#if SHENG_WIFI_ETHERNET
  if (!gIf) gIf = sheng_ethernet_ifnet();
#endif
  if (!gIf || length < 14) return;
  // Two bytes ahead of the Ethernet header put the IP header on a 4-byte boundary. The packet may come back as a chain (a frame larger
  // than one cluster, or no large cluster free): each buffer gets only what fits in it. Setting the whole length on the first one (as
  // before) let the stack read past that buffer's end (i469: a data abort in m_copydata reading across a page).
  enum : size_t { Align = 2 };
  const uint64_t began = rx_now();
  mbuf_t m = allocate_rx(length + Align);
  if (!m && gRxHead) {
    // Hand already received packets to the input thread before retrying once.
    flush_rx(); gRxAllocRetries++; m = allocate_rx(length + Align);
  }
  if (!m) { gRxNoBuffer++; return; }
  const uint64_t allocated = rx_now();
  if (length > gRxLongest) gRxLongest = static_cast<uint32_t>(length);
  if (mbuf_next(m)) gRxChains++;
  size_t done = 0; bool first = true;
  for (mbuf_t n = m; n; n = mbuf_next(n)) {
    size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
    if (first) { if (room < Align + 14) break; mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + Align, 0); room -= Align; }
    const size_t take = length - done < room ? length - done : room;
    if (reader(context, done, mbuf_data(n), take)) { done = 0; break; }
    mbuf_setlen(n, take); done += take; first = false;
  }
  if (done != length) { gRxNoBuffer++; mbuf_freem(m); return; }
  gRxTime.alloc += allocated - began; gRxTime.copy += rx_now() - allocated;
  // What the frame is, read from the copy and not a second time from the module's buffer: that one is device memory, which this
  // board maps uncached for the CPU. The first buffer holds the whole frame unless it took a chain.
  const uint8_t *frame = static_cast<const uint8_t *>(mbuf_data(m)); const size_t held = mbuf_len(m);
  note_frame(frame, held, false);
  if (gRxProfile) note_order(frame, held);
  uint32_t csumVal = 0;
  const uint32_t csumDid = sheng_wifi_rx_csum_performed(frame, held, rx_csum_flags, &csumVal);
  if (csumDid) mbuf_set_csum_performed(m, static_cast<mbuf_csum_performed_flags_t>(csumDid), csumVal);
  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, gIf);
  // XNU's ifnet_input() does not tap BPF for raw ifnet drivers; deliver full L2 frames so
  // IPConfiguration's ARPClient (router reachability & ACD) and DHCPClient receive replies on /dev/bpf*.
  bpf_tap_in(gIf, DLT_EN10MB, m, nullptr, 0);
  mbuf_pkthdr_setheader(m, mbuf_data(m)); mbuf_adj(m, 14);   // the stack wants the Ethernet header apart from the payload
  mbuf_setnextpkt(m, nullptr);
  if (gRxTail) mbuf_setnextpkt(gRxTail, m); else gRxHead = m;
  gRxTail = m; gRxPendingPackets++; gRxPendingBytes += static_cast<uint32_t>(length);
  if (gRxPendingPackets >= 64) flush_rx();
}
void on_rx_packet(void *context, size_t length, nw_packet_reader reader) { on_rx_packet_csum(context, length, reader, 0u); }
int flat_read(void *context, size_t offset, void *destination, size_t length) { memcpy(destination, static_cast<uint8_t *>(context) + offset, length); return 0; }
void on_rx(const uint8_t *eth, size_t length) { on_rx_packet(const_cast<uint8_t *>(eth), length, flat_read); }
const struct nw_wifi_events gEvents = { on_scan_done, on_connect_done, on_link_lost, on_rx, flush_rx, on_rx_packet, on_link_update, on_rx_packet_csum };

// ---- the interface ----
int mbuf_read(void *context, size_t offset, void *destination, size_t length) { return mbuf_copydata(static_cast<mbuf_t>(context), offset, length, destination); }
void mbuf_release(void *context) {
  mbuf_freem(static_cast<mbuf_t>(context));
  __atomic_sub_fetch(&gTxInFlight, 1u, __ATOMIC_ACQ_REL);
}
#if SHENG_WIFI_ETHERNET
errno_t if_output(ifnet_t, mbuf_t m) {
  size_t length = mbuf_pkthdr_len(m);
  if (length >= 14 && length <= 2000) {
    bpf_tap_out(gIf, DLT_EN10MB, m, nullptr, 0);
    // The frame's kind, read in place when its first buffer holds all of it (an acknowledgement does).
    if (mbuf_len(m) >= length) note_frame(static_cast<const uint8_t *>(mbuf_data(m)), length, true);
    else note_packet(m, length, mbuf_read, true);
    __atomic_add_fetch(&gTxInFlight, 1u, __ATOMIC_ACQ_REL);
    // A refused frame is counted (the traffic line shows the count); the first ones are also written out.
    if (nw_wifi_tx_packet(m, length, mbuf_read, mbuf_release)) {
      __atomic_sub_fetch(&gTxInFlight, 1u, __ATOMIC_ACQ_REL);
      if (gTxRefused++ < 8) log(6, "wifi-net: a frame was dropped (queue full)");
    } else {
      ifnet_stat_increment_out(gIf, 1, static_cast<uint32_t>(length), 0); sheng_wifi_wake(); return 0;
    }
  }
  mbuf_freem(m);
  return 0;
}
int ethernet_output(mbuf_t m) { return if_output(gIf, m); }
#else
void if_start(ifnet_t) {
  __atomic_add_fetch(&gTxStartKicks, 1u, __ATOMIC_RELAXED);
  sheng_wifi_wake();
}
#endif
void if_event_stub(ifnet_t, const struct kev_msg *) {}

// ---- Apple80211 ----
void fill_channel(channel &c, uint32_t mhz, uint32_t nw_flags = 0u) {
  c.version = 1;
  uint32_t ch = 0, fl = 0;
  if (sheng_wifi_mhz_to_channel(mhz, nw_flags, &ch, &fl) == 0) {
    c.channel = ch;
    c.flags = fl;
  } else {
    c.channel = 0;
    c.flags = 0;
  }
}
// The time the network was heard goes out with the record: now on the clock that counts sleep, less the age (WifiScanResult.h).
void fill_result(scan_result &r, const nw_bss_info &b, uint32_t requestBytes) {
  memset(&r, 0, sizeof r); r.version = 1; fill_channel(r.ch, b.freq_mhz); r.noise_known = 1; r.noise = -95; r.rssi = b.signal_dbm; r.snr = b.signal_dbm + 95;
  r.beacon_interval = b.beacon_int; r.capability = b.caps; memcpy(r.bssid, b.bssid, 6); r.ssid_length = b.ssid_len; memcpy(r.ssid, b.ssid, 32);
  uint64_t now = 0; absolutetime_to_nanoseconds(mach_continuous_time(), &now);
  sheng_wifi_scan_result_stamp(&r, b.ie, b.ie_len, b.age_ms, now, requestBytes);
  r.rate_count = 0;
}
int copy_out(const apple80211req &rq, const void *src, size_t size) {
  if (rq.req_len == 0 || !rq.req_data) return EINVAL;
  const size_t n = rq.req_len < size ? rq.req_len : size;
  if (rq.req_kernel) { memcpy(reinterpret_cast<void *>(rq.req_data), src, n); return 0; }
  return copyout(src, rq.req_data, n);
}
// A get that gives no buffer takes a single value in req_val; one with a buffer gets {version, value}.
int answer_value(apple80211req &rq, uint32_t value) {
  if (rq.req_len == 0 || !rq.req_data) { rq.req_val = static_cast<int32_t>(value); return 0; }
  const uint32_t w[2] = { 1, value }; return copy_out(rq, w, sizeof w);
}
// The raw bytes, their length in req_len.
int answer_bytes(apple80211req &rq, const void *src, uint32_t size) {
  if (!rq.req_data) return EINVAL;
  const uint32_t n = rq.req_len < size ? rq.req_len : size; rq.req_len = size;
  // A request the kernel made (the user client's) carries a kernel buffer: copyout refuses it with EFAULT.
  if (rq.req_kernel) { memcpy(reinterpret_cast<void *>(rq.req_data), src, n); return 0; }
  return copyout(src, rq.req_data, n);
}
int copy_in(const apple80211req &rq, void *dst, size_t size) {
  if (!rq.req_data) return EINVAL;
  memset(dst, 0, size);
  const size_t n = rq.req_len < size ? rq.req_len : size;
  if (rq.req_kernel) { memcpy(dst, reinterpret_cast<const void *>(rq.req_data), n); return 0; }
  return copyin(rq.req_data, dst, n);
}
int copy_association(const apple80211req &rq, assoc_parameters &out) {
  // Select only an observed wire layout, never infer it from credential contents.
  if (rq.req_len != sizeof(assoc_request) && rq.req_len != sizeof(assoc_request27)) {
    log(4, "wifi-net: unsupported association layout: %u bytes", rq.req_len);
    return EINVAL;
  }
  union { assoc_request legacy; assoc_request27 current; } wire;
  int error = copy_in(rq, &wire, sizeof wire);
  if (!error) {
    if (rq.req_len == sizeof(assoc_request27)) {
      if (wire.current.version != 1) error = EINVAL;
      else { out = wire.current.network; log(6, "wifi-net: join auth lower %x upper %x", wire.current.auth_lower, wire.current.auth_upper); }
    } else {
      if (wire.legacy.version != 1) error = EINVAL;
      else { out = wire.legacy.network; log(6, "wifi-net: join auth lower %x upper %x", wire.legacy.auth_lower, wire.legacy.auth_upper); }
    }
  }
  memset(&wire, 0, sizeof wire);
  return error;
}
unsigned gResultsShown;
// The regulatory country as the access points announce it (802.11d: the Country element, id 7, of the strongest network that has one), else "XX".
void country(char cc[3]) {
  cc[0] = 'X'; cc[1] = 'X'; cc[2] = 0; int best = -200; nw_bss_info b;
  for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i) {
    if (nw_wifi_bss_get(i, &b) || b.signal_dbm <= best) continue;
    for (unsigned o = 0; o + 2 <= b.ie_len && o + 2 + b.ie[o + 1] <= b.ie_len; o += 2 + b.ie[o + 1])
      if (b.ie[o] == 7 && b.ie[o + 1] >= 2 && b.ie[o + 2] >= 'A' && b.ie[o + 2] <= 'Z' && b.ie[o + 3] >= 'A' && b.ie[o + 3] <= 'Z') {
        cc[0] = static_cast<char>(b.ie[o + 2]); cc[1] = static_cast<char>(b.ie[o + 3]); best = b.signal_dbm; break; }
  }
}
int map_state(unsigned s) { switch (s) { case NW_STA_SCANNING: return 1; case NW_STA_AUTH: return 2; case NW_STA_ASSOC: case NW_STA_KEYS: return 3; case NW_STA_UP: return 4; default: return 0; } }

#if !SHENG_WIFI_ETHERNET
inline void push_awdl_event(uint32_t code, const void *payload, uint16_t len) { push_uc_event(true, code, payload, len); }
void copy_awdl_mac(uint8_t out[6]);
#else
inline void push_awdl_event(uint32_t, const void *, uint16_t) {}
inline void copy_awdl_mac(uint8_t out[6]) {
  memcpy(out, gMac, 6);
  out[0] = static_cast<uint8_t>((out[0] | 0x02u) & ~0x01u);
  out[5] ^= 0x01u;
}
#endif

int apple80211(bool set, apple80211req &rq) {
  nw_wifi_status st; visible_status(st);
  const int type = rq.req_type;
  // (not on the stack: the largest answer is 4824 bytes)
  union Out { uint8_t raw[5120]; channels_list chans; scan_result res; };
  Out *outp = static_cast<Out *>(IOMallocData(sizeof(Out)));
  if (!outp) return ENOMEM;
  memset(outp, 0, sizeof(Out));
  struct Free { Out *p; ~Free() { IOFreeData(p, sizeof(Out)); } } freeOut{outp};
  Out &out = *outp;
  uint32_t *w = reinterpret_cast<uint32_t *>(out.raw);
  if (set) {
    switch (type) {
    case kPower: {
      uint32_t in[6]; if (copy_in(rq, in, sizeof in)) return EFAULT;
      gUserJoin = true; gPower = in[2] != 0;
      log(6, "wifi-net: power set %u", in[2]);
      if (!gPower) {
        if (gCachedScan) thread_call_cancel(gCachedScan);
        __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);
        disconnect_user();
        nw_wifi_power(false);
        sheng_wifi_wake();
        IOSleep(120);
      } else {
        if (gCachedScan) thread_call_cancel(gCachedScan);
        gLinkSuppressed = false;
        gAssocResult = kAssocPending;
        memset(&gAir, 0, sizeof gAir);
        __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);
        nw_wifi_power(true);
        sheng_wifi_wake();
        IOSleep(200);
      }
      post_event(kEvPowerChanged, nullptr, 0);
      return 0;
    }
    case kScanReq: case kScanReqMultiple: {
      if (!gPower) return ENETDOWN;
      if (gLinkSuppressed) {
        nw_wifi_status current; nw_wifi_status_get(&current);
        if (current.state >= NW_STA_AUTH) return EBUSY; // preserve pending teardown
      }
      // The channels asked for go with it (WifiScan.h sheng_wifi_scan_frequencies): every band took longer than the scan is waited for.
      uint32_t ssidLength = 0, scanType = 0, frequencies = 0, mhz[SHENG_WIFI_SCAN_FREQUENCIES]; const uint8_t *ssid = nullptr;
      if (type == kScanReq) {
        const uint32_t copied = SHENG_WIFI_SCAN_ONE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;
        if (copy_in(rq, out.raw, copied)) return EFAULT;
        memcpy(&ssidLength, out.raw + 16, 4); ssid = out.raw + 20; memcpy(&scanType, out.raw + 0x34, 4);
        frequencies = sheng_wifi_scan_frequencies(out.raw, rq.req_len < copied ? rq.req_len : copied, SHENG_WIFI_SCAN_ONE_CHANNEL_COUNT,
                                                  SHENG_WIFI_SCAN_ONE_CHANNELS, mhz);
      } else {
        // Names the networks (WifiScan.h): what airportd sends for a saved network it counts as hidden. The names stay in out.raw,
        // behind the channels read.
        const uint32_t copied = SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;
        static_assert(0x600 >= SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY &&
                      0x600 + sizeof(sheng_wifi_scan_multiple) <= sizeof(Out), "parsed names fit behind the request");
        if (copy_in(rq, out.raw, copied)) return EFAULT;
        sheng_wifi_scan_multiple *names = reinterpret_cast<sheng_wifi_scan_multiple *>(out.raw + 0x600);
        const uint32_t held = rq.req_len < copied ? rq.req_len : copied;
        const int bad = sheng_wifi_scan_multiple_parse(out.raw, held, names);
        if (!bad) frequencies = sheng_wifi_scan_frequencies(out.raw, held, SHENG_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, SHENG_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
        if (bad) return EINVAL;
        scanType = names->scan_type; sheng_wifi_scan_multiple_target(names, &ssid, &ssidLength);
      }
      { static unsigned said; if (said++ < 24) log(6, "wifi-net: scan request: scan type %u, ssid length %u, freqs %u, %d networks held", scanType, ssidLength, frequencies, nw_wifi_bss_count()); }
      // Stock 24B156 IO80211 _Apple80211ScanAsync sets scanInProgress = 1 and waits for
      // kEvScanDone (10) even for kScanTypeCached (3). Complete asynchronously after 5 ms so
      // _Apple80211ScanAsync finishes arming scanInProgress before kEvScanDone arrives.
      if (scanType == kScanTypeCached && nw_wifi_bss_count() > 0) {
        if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);
        gScanning = 1; scan_cursor_for_caller() = 0; gResultsShown = 24;
        uint64_t at; clock_interval_to_deadline(5, kMillisecondScale, &at);
        thread_call_enter_delayed(gCachedScan, at);
        return 0;
      }
      // A join under way or a new link keeps the channel: off it the access point's handshake frames and the DHCP answers are missed. On
      // a settled link the scan goes on the air unless its channels were just there (WifiScanPolicy.h). Otherwise the daemon gets the
      // held results.
      const uint64_t now = continuous_ms();
      if (st.state != NW_STA_UP) gLinkUpMs = 0; else if (!gLinkUpMs) gLinkUpMs = now;
      const sheng_wifi_link link = st.state == NW_STA_UP ? ShengWifiLinkUp : st.state >= NW_STA_AUTH ? ShengWifiLinkJoining : ShengWifiLinkNone;
      if (!sheng_wifi_scan_on_air(&gAir, link, now - gLinkUpMs, nw_wifi_bss_count() > 0, mhz, frequencies, now)) {
        if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);
        static unsigned answered; if (++answered <= 8 || answered % 64 == 0) log(6, "wifi-net: scan %u while joined: answered from the cache", answered);
        gScanning = 1; scan_cursor_for_caller() = 0; gResultsShown = 24; uint64_t at; clock_interval_to_deadline(50, kMillisecondScale, &at); thread_call_enter_delayed(gCachedScan, at); return 0; }
      // (a request that meets a scan under way is merged into it by the module, and its own channels may not be visited)
      const bool merged = __atomic_load_n(&gScanning, __ATOMIC_ACQUIRE) != 0;
      gScanning = 1; scan_cursor_for_caller() = 0; gResultsShown = link == ShengWifiLinkNone ? 0 : 24;
      int result = nw_wifi_scan_frequencies(ssid && ssidLength && ssidLength <= 32 ? ssid : nullptr,
                                            ssid && ssidLength <= 32 ? ssidLength : 0,
                                            frequencies ? mhz : nullptr, frequencies);
      if (result) { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); return ENETDOWN; }
      if (!merged) sheng_wifi_air_mark(&gAir, mhz, frequencies, now);
      sheng_wifi_wake(); return 0; }
    case kAssociate: {
      assoc_parameters a{};
      struct Clear { assoc_parameters &p; ~Clear() { memset(&p, 0, sizeof p); } } clear{a};
      int error = copy_association(rq, a); if (error) return error;
      if (!a.ssid_length || a.ssid_length > 32 || a.key_length > 64) return EINVAL;
      // The station accepts open networks, WPA passphrases and a 32-byte PMK.
      // Do not silently interpret an unknown cipher as a password or an open network.
      if (a.key_length && !((a.key_cipher == 6 && a.key_length == 32) ||
                            (a.key_cipher == 10 && a.key_length >= 8 && a.key_length <= 63))) return EINVAL;
      const bool hasBssid = (a.bssid[0] | a.bssid[1] | a.bssid[2] | a.bssid[3] | a.bssid[4] | a.bssid[5]) != 0;
      const bool hasKey = a.key_length != 0 && a.key_length <= 64;
      if (!gPower) return ENETDOWN;
      // Consult the physical snapshot too: a just-requested disconnect may not
      // have drained yet, even though getters already report the link as down.
      nw_wifi_status current; nw_wifi_status_get(&current);
      if (current.state >= NW_STA_AUTH) {
        // A matching name does not authenticate the supplied credential.
        // Each explicit request must obtain its own authorization result.
        log(6, "wifi-net: switching network: draining state %u", current.state);
        int error = drain_disconnect(); if (error) return error;
        if (!gPower) return ENETDOWN;
      }
      char pass[65]; memset(pass, 0, sizeof pass); if (hasKey) memcpy(pass, a.key, a.key_length);
      // cipher 6: the daemon already derived the pairwise master key (32 bytes); the module takes it as 64 hex digits
      unsigned keyLength = a.key_length;
      if (hasKey && a.key_cipher == 6 && a.key_length == 32) { static const char hex[] = "0123456789abcdef"; for (int i = 0; i < 32; i++) { pass[2 * i] = hex[a.key[i] >> 4]; pass[2 * i + 1] = hex[a.key[i] & 15]; } keyLength = 64; }
      gAssocResult = kAssocPending; gAssocModern = rq.req_len == sizeof(assoc_request27);
      gUserJoin = true; gLinkSuppressed = false;
      __atomic_store_n(&gJoinPending, true, __ATOMIC_RELEASE);
      log(6, "wifi-net: join: layout %u, ssid length %u, bssid given %d, key length %u cipher %u", rq.req_len, a.ssid_length, hasBssid, a.key_length, a.key_cipher);
      gKeyed = hasKey; int r = nw_wifi_connect(a.ssid, a.ssid_length, hasBssid ? a.bssid : nullptr, hasKey ? pass : nullptr, hasKey ? keyLength : 0);
      if (!r) sheng_wifi_wake();
      else { gAssocResult = kAssocFailed; __atomic_store_n(&gJoinPending, false, __ATOMIC_RELEASE); }
      memset(pass, 0, sizeof pass); memset(&a, 0, sizeof a);
      return r ? EINVAL : 0; }
    case kDisassociate: case kDeauth: log(6, "wifi-net: leave"); disconnect_user(); return 0;
    case kPowerSave: {
      uint32_t reqMode = rq.req_val ? 1u : 0u;
      if (rq.req_len >= 8 && rq.req_data) {
        uint32_t in[2] = {};
        if (!copy_in(rq, in, sizeof in)) reqMode = in[1] ? 1u : 0u;
      }
      const bool screenOff = (&pagani_screen_state != nullptr) &&
                             ((__atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u);
      const uint32_t eff = screenOff ? 1u : reqMode;
      gPowerSave = eff;
      static unsigned psLogged;
      if (psLogged++ < 16) log(6, "wifi-net: power save set req=%u eff=%u (screenOff=%u)", reqMode, eff, screenOff ? 1u : 0u);
      nw_wifi_set_power_save(eff ? 1 : 0, screenOff ? 100 : 80);
      sheng_wifi_wake();
      return 0;
    }
    case kVirtualIfCreate: {
      uint8_t buf[32];
      if (copy_in(rq, buf, sizeof buf)) return EFAULT;
      uint32_t role = 0;
      memcpy(&role, buf + 0x0c, 4);
      if (role != 6u) return EOPNOTSUPP;
      copy_awdl_mac(buf + 0x04);
      memset(buf + 0x10, 0, 16);
      strlcpy(reinterpret_cast<char *>(buf + 0x10), "awdl0", 16);
      return copy_out(rq, buf, sizeof buf);
    }
    case kVirtualIfDelete:
      return 0;
    case kVirtualIfState: {
      uint32_t in[5];
      if (!copy_in(rq, in, sizeof in) && in[0] == 1u && in[1] == 6u) push_awdl_event(46u, nullptr, 0u);
      return 0;
    }
    case kScanCacheClear: case kLocale: case kCountryCode: case kAuthType: case kCipherKey:
    case 473: case 481: case 483: case 485: case 512: case 564: case 566: case 572: case 582:
      return 0;
    case kAbortScan: {
      if (gCachedScan && thread_call_cancel(gCachedScan)) on_scan_done();
      nw_wifi_abort_scan();
      sheng_wifi_wake();
      return 0;
    }
    default: return EOPNOTSUPP;
    }
  }
  switch (type) {
  case kPower: w[0] = 1; w[1] = 1; w[2] = gPower ? 1 : 0; return copy_out(rq, w, 24);
  case kState: return answer_value(rq, static_cast<uint32_t>(gPower ? map_state(st.state) : 0));
  case kOpMode: return answer_value(rq, 1);   // station
  case kAuthType: w[0] = 1; w[1] = 1; w[2] = gKeyed ? 0x10 : 0; w[3] = 0; return copy_out(rq, w, 16);   // {version, lower: open system, upper: WPA2 personal, extension}
  case kPowerSave: return answer_value(rq, gPowerSave);
  case kCardCaps: {
    sheng_wifi_caps_fill(out.raw);
    const uint32_t n = (rq.req_len && rq.req_len < SHENG_WIFI_CAPS_BYTES) ? rq.req_len : SHENG_WIFI_CAPS_BYTES;
    return answer_bytes(rq, out.raw, n);
  }
  case kVirtualIfRole: return answer_value(rq, 0u);   // Infrastructure
  case kPhyMode: w[0] = 1; w[1] = SHENG_WIFI_PHY_SUPPORTED_MASK; w[2] = st.state == NW_STA_UP ? sheng_wifi_apple_phymode(st.phy_mode, st.freq_mhz) : 0; return copy_out(rq, w, 12);
  case kSsid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.ssid, st.ssid_len);
  case kBssid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.bssid, 6);
  case kChannel: if (st.state < NW_STA_AUTH) return ENOENT; w[0] = 1; fill_channel(*reinterpret_cast<channel *>(out.raw + 4), st.freq_mhz); return copy_out(rq, w, 16);
  case kRssi: case kNoise: {   // {version, radios, unit (0: dBm), per chain[4], aggregate, extension per chain[4], its aggregate}
    if (type == kRssi && st.state != NW_STA_UP) return ENOENT;
    const uint32_t v = static_cast<uint32_t>(type == kRssi ? static_cast<int32_t>(st.signal_dbm) : -95);
    w[0] = 1; w[1] = 1; w[2] = 0; for (int i = 3; i < 13; i++) w[i] = v; return copy_out(rq, w, 13 * 4); }
  case kRssiBounds: {   // {version, rssi_min, rssi_max, rssi_threshold} (16 bytes; prevents wifid +7 dBm auto-join sentinel)
    const int32_t bounds[4] = { 1, -100, 0, -85 };
    return copy_out(rq, bounds, sizeof bounds); }
  case kRate: return answer_value(rq, st.state == NW_STA_UP ? st.tx_rate_100kbps / 10 : 0);
  case kTxPower: return answer_value(rq, 15);
  case kDriverVersion: case kHardwareVersion: { const char *v = type == kDriverVersion ? "nativewifi 1" : "WCN7861"; strlcpy(reinterpret_cast<char *>(out.raw), v, 256); return copy_out(rq, out.raw, 256); }
  case kCountryCode: { char cc[3]; country(cc); return answer_bytes(rq, cc, 3); }   // the two letters and a NUL (the daemon asks with a 3-byte buffer)
  case kAssociateResult: return answer_value(rq, static_cast<uint32_t>(gAssocResult));
  case kSupportedChannels: case kHwSupportedChannels: {
    out.chans.version = 1; unsigned n = 0;
    nw_channel_info live[256];
    const int liveCount = nw_wifi_supported_channels(live, sizeof(live) / sizeof(live[0]));
    if (liveCount > 0) {
      for (int i = 0; i < liveCount && n < 401u; ++i) {
        channel c{};
        fill_channel(c, live[i].freq_mhz, live[i].flags);
        if (c.channel) out.chans.list[n++] = c;
      }
    } else {
      /* Fallback before wiphy finishes init: 2.4 GHz (1..13), 5 GHz (36..165 incl. DFS 52..144),
       * and 6 GHz PSC channels (5..229). */
      static const uint16_t fallback[] = {
        2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
        5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320,
        5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700, 5720,
        5745, 5765, 5785, 5805, 5825,
        5975, 6055, 6135, 6215, 6295, 6375, 6455, 6535, 6615, 6695, 6775, 6855, 6935, 7015, 7095
      };
      for (uint16_t f : fallback) {
        if (n >= 401u) break;
        channel c{};
        fill_channel(c, f, 0u);
        if (c.channel) out.chans.list[n++] = c;
      }
    }
    out.chans.count = n; return copy_out(rq, &out.chans, sizeof out.chans); }
  case kScanResult: {
    // A held network that has not been heard for a minute is passed over (WifiScanPolicy.h).
    // Per-PID scan cursor prevents wifid / Settings / locationd from clobbering each other's scan iteration.
    nw_bss_info b; const int count = nw_wifi_bss_count();
    unsigned &cursor = scan_cursor_for_caller();
    do {
      if (cursor >= static_cast<unsigned>(count) || nw_wifi_bss_get(static_cast<int>(cursor), &b)) { cursor = 0; return EIO; }   // after the last record
      cursor++;
    } while (sheng_wifi_held_stale(b.age_ms));
    fill_result(out.res, b, rq.req_len);
    if (gResultsShown < 24) { ++gResultsShown; log(6, "wifi-net: scan result %u: %u MHz, %d dBm, %.*s", cursor, b.freq_mhz, b.signal_dbm, b.ssid_len, reinterpret_cast<const char *>(b.ssid)); }
    return copy_out(rq, &out.res, sizeof out.res); }
  case kCurrentNetwork: {
    if (st.state < NW_STA_ASSOC) return ENOENT;
    nw_bss_info b; const int count = nw_wifi_bss_count();
    for (int i = 0; i < count; i++) if (!nw_wifi_bss_get(i, &b) && !memcmp(b.bssid, st.bssid, 6)) {
      fill_result(out.res, b, rq.req_len); out.res.rssi = st.signal_dbm;
      out.res.snr = st.signal_dbm > -95 && st.signal_dbm < 0 ? st.signal_dbm + 95 : 0;
      return copy_out(rq, &out.res, sizeof out.res);
    }
    return ENOENT; }
  default: return EOPNOTSUPP;
  }
}

// if_ioctl's interface argument for a request whose data is a kernel buffer (wifi_kernel_request).
static const ifnet_t kKernelRequest = reinterpret_cast<ifnet_t>(static_cast<uintptr_t>(1));
errno_t if_ioctl(ifnet_t ifp, unsigned long cmd, void *data) {
  switch (cmd) {
  case SIOCGA80211: case SIOCSA80211: {
    apple80211req *rq = static_cast<apple80211req *>(data);
    if (ifp != kKernelRequest) rq->req_kernel = 0;   // the caller of an ioctl owns those bytes
    const uint32_t len = rq->req_len; const int32_t val = rq->req_val;
    int e = apple80211(cmd == SIOCSA80211, *rq);
    // every request with its answer, for the first few hundred; then a type's first one only
    static unsigned shown; const int type = rq->req_type; const bool first = type >= 0 && type < 256 && !(gLogged[type / 32] & (1u << (type % 32)));
    if (type >= 0 && type < 256) gLogged[type / 32] |= 1u << (type % 32);
    const bool joinState = type == kAssociate || type == kAssociateResult || type == kAuthType || type == kState || type == kDisassociate;
    if (joinState) {
      nw_wifi_status current; visible_status(current);
      log(6, "wifi-net: state op %d %c ret %d sta %u pending %u res %d rssi %d", type,
          cmd == SIOCSA80211 ? 'S' : 'G', e, current.state,
          __atomic_load_n(&gJoinPending, __ATOMIC_ACQUIRE), gAssocResult, current.signal_dbm);
    }
    // (uc: through the interface's user client, which hands the caller this result; ioctl: the caller sees -1 and errno)
    // Log each ioctl type's first observation and join-state transitions; full per-request trace requires log-wifi=1.
    if (gRxProfile || first || joinState) { ++shown; log(6, "wifi-net: request %u: %s type %d %s len %u val %d -> %d (len %u val %d)", shown, ifp == kKernelRequest ? "uc" : "ioctl", type, cmd == SIOCSA80211 ? "set" : "get", len, val, e, rq->req_len, rq->req_val); }
    return e;
  }
  case SIOCGIFMEDIA: {
    struct ifmediareq *m = static_cast<struct ifmediareq *>(data);
    nw_wifi_status st; visible_status(st);
    // the framework lists wireless interfaces by this media type
    m->ifm_current = IFM_IEEE80211 | IFM_AUTO; m->ifm_mask = 0; m->ifm_status = IFM_AVALID | (st.state == NW_STA_UP ? IFM_ACTIVE : 0);
    m->ifm_active = IFM_IEEE80211 | IFM_AUTO; m->ifm_count = 1;
    return 0;
  }
  case SIOCGIFDEVMTU: {
    struct ifreq *ifr = static_cast<struct ifreq *>(data);
    ifr->ifr_devmtu.ifdm_current = 1500;
    ifr->ifr_devmtu.ifdm_min = 68;
    ifr->ifr_devmtu.ifdm_max = 1500;
    return 0;
  }
  case SIOCSIFFLAGS: case SIOCSIFMTU: case SIOCADDMULTI: case SIOCDELMULTI: case SIOCSIFADDR: case SIOCDIFADDR: case SIOCSIFMEDIA: return 0;
  default: { static unsigned said; if (said++ < 16) log(6, "wifi-net: interface request %lx not handled", cmd); return EOPNOTSUPP; }
  }
}

// ---- registry entries (see the top of the file in the build: the classes are registered late) ----
}  // namespace
#if !SHENG_WIFI_ETHERNET

namespace {

struct apple80211_uc_ioctl_hdr {
  uint32_t ioctl_cmd;             // +0x0000: SIOCGA80211 or SIOCSA80211
  uint32_t data_len;              // +0x0004: payload bytes in inline_data
};
static constexpr uint32_t kUcInlineSmall = 0x3c00u;
static constexpr uint32_t kUcInlineLarge = 0x3c000u;
static constexpr uint32_t kUcReqOffSmall = sizeof(apple80211_uc_ioctl_hdr) + kUcInlineSmall;
static constexpr uint32_t kUcReqOffLarge = sizeof(apple80211_uc_ioctl_hdr) + kUcInlineLarge;
static_assert(sizeof(apple80211_uc_ioctl_hdr) == 8u &&
              kUcReqOffSmall == 0x3c08u && kUcReqOffSmall + sizeof(apple80211req) == 0x3c30u &&
              kUcReqOffLarge == 0x3c008u && kUcReqOffLarge + sizeof(apple80211req) == 0x3c030u,
              "uc ioctl layout");
static_assert(sizeof(nw_awdl_ring_hdr) == 0x30 &&
              __builtin_offsetof(nw_awdl_ring_hdr, payload_len) == 0x18 &&
              __builtin_offsetof(nw_awdl_ring_hdr, event_code) == 0x1c &&
              __builtin_offsetof(nw_awdl_ring_hdr, ifname) == 0x20, "ring hdr layout");

static constexpr unsigned kMaxUcClients = 32u;
static constexpr unsigned kMaxAwdlPeers = 8u;
static ifnet_t gAwdlIf = nullptr;
static uint8_t gAwdlMac[6];
static uint8_t gAwdlPeers[kMaxAwdlPeers][6];
static unsigned gAwdlPeerCount;
static uint32_t gAwdlOperMode = 1u;
static uint8_t gAwdlP2pOpts[16];
static unsigned gAwdlIoctlShown;

int awdl_apple80211(bool set, apple80211req &rq);

}  // namespace

class IO80211APIUserClient : public IOUserClient {
  OSDeclareDefaultStructors(IO80211APIUserClient);
 private:
  bool isAwdl_;
  bool ringArmed_;
  bool hasAsyncRef_;
  uint16_t seq_;
  IOBufferMemoryDescriptor *ringMem_;
  IOBufferMemoryDescriptor *metaMem_;
  OSAsyncReference64 asyncRef_;

  void detachClient();
  static IOReturn writeOut(IOExternalMethodArguments *args, const void *src, uint32_t len);
  IOReturn handleIoctl(IOExternalMethodArguments *args, bool isLarge);
 public:
  static constexpr uint32_t kRingSize = 32768u;
  bool initWithAwdl(task_t task, void *security, UInt32 type, bool isAwdl);
  bool isAwdl() const { return isAwdl_; }
  bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
  void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
  IOReturn clientClose() APPLE_KEXT_OVERRIDE;
  void free() APPLE_KEXT_OVERRIDE;
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                          IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
  void pushEventLocked(uint32_t code, const char *ifname, const void *payload, uint16_t len,
                       uint64_t ts_sec, uint64_t ts_usec);
};
OSDefineMetaClassAndStructors(IO80211APIUserClient, IOUserClient);

namespace {
static IO80211APIUserClient *gUcClients[kMaxUcClients];

void push_uc_event(bool toAwdl, uint32_t code, const void *payload, uint16_t len) {
  if (!gLock) return;
  clock_sec_t sec = 0; clock_usec_t usec = 0;
  clock_get_calendar_microtime(&sec, &usec);
  const char *ifname = toAwdl ? "awdl0" : "en0";
  lck_mtx_lock(gLock);
  for (unsigned i = 0; i < kMaxUcClients; ++i) {
    if (gUcClients[i] && gUcClients[i]->isAwdl() == toAwdl)
      gUcClients[i]->pushEventLocked(code, ifname, payload, len, static_cast<uint64_t>(sec), static_cast<uint64_t>(usec));
  }
  lck_mtx_unlock(gLock);
}

void copy_awdl_mac(uint8_t out[6]) {
  if (gAwdlIf) {
    memcpy(out, gAwdlMac, 6);
  } else {
    memcpy(out, gMac, 6);
    out[0] = static_cast<uint8_t>((out[0] | 0x02u) & ~0x01u);
    out[5] ^= 0x01u;
  }
}
}  // namespace

bool IO80211APIUserClient::initWithAwdl(task_t task, void *security, UInt32 type, bool isAwdl) {
  if (!IOUserClient::initWithTask(task, security, type)) return false;
  isAwdl_ = isAwdl;
  ringArmed_ = false;
  hasAsyncRef_ = false;
  seq_ = 0;
  ringMem_ = nullptr;
  metaMem_ = nullptr;
  memset(asyncRef_, 0, sizeof asyncRef_);
  return true;
}

bool IO80211APIUserClient::start(IOService *provider) {
  if (!IOUserClient::start(provider)) return false;
  setProperty("NativeSandboxGrantAll", kOSBooleanTrue);
  const IOOptionBits memOpts =
      static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
  ringMem_ = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, memOpts, kRingSize, page_size);
  metaMem_ = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, memOpts, page_size, page_size);
  if (!ringMem_ || !metaMem_) {
    OSSafeReleaseNULL(ringMem_);
    OSSafeReleaseNULL(metaMem_);
    return false;
  }
  memset(ringMem_->getBytesNoCopy(), 0, kRingSize);
  memset(metaMem_->getBytesNoCopy(), 0, page_size);
  if (gLock) {
    lck_mtx_lock(gLock);
    for (unsigned i = 0; i < kMaxUcClients; ++i) {
      if (!gUcClients[i]) { gUcClients[i] = this; break; }
    }
    lck_mtx_unlock(gLock);
  }
  return true;
}

void IO80211APIUserClient::detachClient() {
  OSAsyncReference64 oldRef{};
  bool releaseRef = false;
  if (gLock) lck_mtx_lock(gLock);
  for (unsigned i = 0; i < kMaxUcClients; ++i) {
    if (gUcClients[i] == this) gUcClients[i] = nullptr;
  }
  ringArmed_ = false;
  if (hasAsyncRef_) {
    memcpy(oldRef, asyncRef_, sizeof oldRef);
    memset(asyncRef_, 0, sizeof asyncRef_);
    hasAsyncRef_ = false;
    releaseRef = true;
  }
  if (gLock) lck_mtx_unlock(gLock);
  if (releaseRef) releaseAsyncReference64(oldRef);
}

void IO80211APIUserClient::stop(IOService *provider) {
  detachClient();
  IOUserClient::stop(provider);
}

IOReturn IO80211APIUserClient::clientClose() {
  detachClient();
  terminate();
  return kIOReturnSuccess;
}

void IO80211APIUserClient::free() {
  detachClient();
  OSSafeReleaseNULL(ringMem_);
  OSSafeReleaseNULL(metaMem_);
  IOUserClient::free();
}

IOReturn IO80211APIUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
  if (!memory) return kIOReturnBadArgument;
  IOBufferMemoryDescriptor *m = nullptr;
  if (type == 1u) {
    m = ringMem_;
    if (options) *options = kIOMapReadOnly;
  } else if (type == 2u) {
    m = metaMem_;
    if (options) *options = 0;
  } else {
    return kIOReturnBadArgument;
  }
  if (!m) return kIOReturnNoMemory;
  m->retain();
  *memory = m;
  return kIOReturnSuccess;
}

void IO80211APIUserClient::pushEventLocked(uint32_t code, const char *ifname, const void *payload, uint16_t len,
                                           uint64_t ts_sec, uint64_t ts_usec) {
  if (!ringArmed_ || !ringMem_ || !metaMem_) return;
  uint8_t *ring = static_cast<uint8_t *>(ringMem_->getBytesNoCopy());
  nw_awdl_ring_meta *meta = static_cast<nw_awdl_ring_meta *>(metaMem_->getBytesNoCopy());
  if (!ring || !meta) return;
  if (nw_awdl_ring_push(ring, kRingSize, meta, &seq_, ts_sec, ts_usec, code, ifname, payload, len) == 0 && hasAsyncRef_) {
    (void)sendAsyncResult64WithOptions(asyncRef_, kIOReturnSuccess, nullptr, 0, kIOUserNotifyOptionCanDrop);
  }
}

IOReturn IO80211APIUserClient::writeOut(IOExternalMethodArguments *args, const void *src, uint32_t len) {
  if (args->structureOutputDescriptor) {
    const uint32_t cap = static_cast<uint32_t>(args->structureOutputDescriptor->getLength());
    const uint32_t n = len < cap ? len : cap;
    IOReturn pr = args->structureOutputDescriptor->prepare(kIODirectionIn);
    if (pr != kIOReturnSuccess) return pr;
    const IOByteCount put = n ? args->structureOutputDescriptor->writeBytes(0, src, n) : 0;
    args->structureOutputDescriptor->complete(kIODirectionIn);
    if (put < n) return kIOReturnError;
    args->structureOutputDescriptorSize = n;
    return kIOReturnSuccess;
  }
  if (args->structureOutput) {
    const uint32_t n = len < args->structureOutputSize ? len : args->structureOutputSize;
    if (n) memcpy(args->structureOutput, src, n);
    args->structureOutputSize = n;
    return kIOReturnSuccess;
  }
  return kIOReturnSuccess;
}

IOReturn IO80211APIUserClient::handleIoctl(IOExternalMethodArguments *args, bool isLarge) {
  const uint32_t maxInline = isLarge ? kUcInlineLarge : kUcInlineSmall;
  const uint32_t reqOff = isLarge ? kUcReqOffLarge : kUcReqOffSmall;
  const uint32_t minInLen = reqOff + static_cast<uint32_t>(sizeof(apple80211req));

  IOMemoryDescriptor *inDesc = args->structureInputDescriptor;
  const uint8_t *inPtr = static_cast<const uint8_t *>(args->structureInput);
  bool descPrepared = false;
  struct CompleteDesc {
    IOMemoryDescriptor *d;
    bool *prepared;
    ~CompleteDesc() { if (d && *prepared) d->complete(kIODirectionOut); }
  } finishIn{inDesc, &descPrepared};

  if (inDesc) {
    if (inDesc->getLength() < minInLen) return kIOReturnBadArgument;
    IOReturn pr = inDesc->prepare(kIODirectionOut);
    if (pr != kIOReturnSuccess) return pr;
    descPrepared = true;
  } else if (!inPtr || args->structureInputSize < minInLen) {
    return kIOReturnBadArgument;
  }

  auto readIn = [inDesc, inPtr](uint32_t off, void *dst, uint32_t len) -> bool {
    if (len == 0u) return true;
    if (inDesc) return inDesc->readBytes(off, dst, len) == len;
    memcpy(dst, inPtr + off, len);
    return true;
  };

  apple80211_uc_ioctl_hdr hdr{};
  apple80211req rq{};
  if (!readIn(0u, &hdr, sizeof hdr) || !readIn(reqOff, &rq, sizeof rq))
    return kIOReturnBadArgument;

  if (hdr.ioctl_cmd != SIOCGA80211 && hdr.ioctl_cmd != SIOCSA80211) return kIOReturnBadArgument;
  const bool isSet = (hdr.ioctl_cmd == SIOCSA80211);
  const uint32_t outCap = args->structureOutputDescriptor
                              ? static_cast<uint32_t>(args->structureOutputDescriptor->getLength())
                              : args->structureOutputSize;

  rq.req_kernel = 1;
  // IO80211 _Apple80211IOCTLGetWrapper leaves rq.req_len == 0:
  // - Scalar GET (req_len == 0 || !req_data): data_len == 0 and outCap == 4 (&req_val).
  // - Buffer GET (incl. BindToInterfaceWithService IOC 43 with outCap == 0x180): data_len == req_len or outCap.
  const bool isScalarGet = (!isSet) && (hdr.data_len == 0u) && (rq.req_len == 0u) && (outCap == 4u);
  uint32_t eff = 0u;
  if (!isScalarGet) {
    eff = isSet ? (rq.req_len ? rq.req_len : hdr.data_len)
                : (rq.req_len ? rq.req_len : (hdr.data_len ? hdr.data_len : outCap));
    if (eff > maxInline) eff = maxInline;
  }

  uint8_t *buf = nullptr;
  struct FreeBuf {
    uint8_t *p;
    uint32_t sz;
    ~FreeBuf() { if (p && sz) IOFreeData(p, sz); }
  } freeBuf{nullptr, 0u};

  if (eff > 0u) {
    buf = static_cast<uint8_t *>(IOMallocData(eff));
    if (!buf) return kIOReturnNoMemory;
    freeBuf.p = buf;
    freeBuf.sz = eff;
    memset(buf, 0, eff);
    const uint32_t copyInLen = isSet ? eff : (hdr.data_len < eff ? hdr.data_len : eff);
    if (copyInLen > 0u && !readIn(static_cast<uint32_t>(sizeof hdr), buf, copyInLen))
      return kIOReturnBadArgument;
    rq.req_len = eff;
    rq.req_data = reinterpret_cast<user_addr_t>(buf);
  } else {
    rq.req_len = 0u;
    rq.req_data = 0;
  }

  if (descPrepared) {
    inDesc->complete(kIODirectionOut);
    descPrepared = false;
  }

  const bool toAwdl = isAwdl_ || (strncmp(rq.req_if_name, "awdl", 4) == 0);
  const int e = toAwdl ? awdl_apple80211(isSet, rq) : if_ioctl(kKernelRequest, hdr.ioctl_cmd, &rq);
  if (e != 0) return static_cast<IOReturn>(e);

  if (isScalarGet) {
    int32_t v = rq.req_val;
    return writeOut(args, &v, sizeof v);
  }
  if (outCap > 0u && buf && eff > 0u) {
    uint32_t n = rq.req_len ? rq.req_len : outCap;
    if (n > eff) n = eff;
    if (n > outCap) n = outCap;
    return writeOut(args, buf, n);
  }
  return kIOReturnSuccess;
}

IOReturn IO80211APIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                              IOExternalMethodDispatch *, OSObject *, void *) {
  if (!args) return kIOReturnBadArgument;
  switch (selector) {
  case 0u:
    return handleIoctl(args, false);
  case 1u: {  // useIOUCWhenPossible (BindToInterfaceWithService)
    const uint8_t one = 1u;
    return writeOut(args, &one, sizeof one);
  }
  case 2u: {  // async event notification port + callback registration
    if (args->asyncWakePort == MACH_PORT_NULL || !args->asyncReference || args->asyncReferenceCount < 1u)
      return kIOReturnBadArgument;
    OSAsyncReference64 oldRef{};
    bool releaseOld = false;
    clock_sec_t sec = 0; clock_usec_t usec = 0;
    clock_get_calendar_microtime(&sec, &usec);
    unsigned peerCount = 0u;
    if (gLock) lck_mtx_lock(gLock);
    if (hasAsyncRef_) {
      memcpy(oldRef, asyncRef_, sizeof oldRef);
      releaseOld = true;
    }
    memset(asyncRef_, 0, sizeof asyncRef_);
    const uint32_t cnt = args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count;
    memcpy(asyncRef_, args->asyncReference, cnt * sizeof(io_user_reference_t));
    hasAsyncRef_ = true;
    ringArmed_ = true;
    if (isAwdl_ && gAwdlIf) {
      peerCount = gAwdlPeerCount;
      pushEventLocked(46u, "awdl0", nullptr, 0u, static_cast<uint64_t>(sec), static_cast<uint64_t>(usec));
      for (unsigned i = 0; i < gAwdlPeerCount; ++i) {
        uint8_t ev[68];
        memset(ev, 0, sizeof ev);
        memcpy(ev, gAwdlPeers[i], 6);
        const uint32_t present = 1u;
        memcpy(ev + 8, &present, 4);
        pushEventLocked(47u, "awdl0", ev, sizeof ev, static_cast<uint64_t>(sec), static_cast<uint64_t>(usec));
      }
    }
    if (gLock) lck_mtx_unlock(gLock);
    if (releaseOld) releaseAsyncReference64(oldRef);
    static unsigned sel2Logged;
    if (sel2Logged++ < 32u)
      log(6, "wifi-net: user client %s armed event ring (sel 2, peers=%u)", isAwdl_ ? "awdl0" : "en0", peerCount);
    return kIOReturnSuccess;
  }
  case 3u: {  // arm event delivery
    if (gLock) lck_mtx_lock(gLock);
    ringArmed_ = true;
    if (gLock) lck_mtx_unlock(gLock);
    static unsigned sel3Logged;
    if (sel3Logged++ < 32u)
      log(6, "wifi-net: user client %s armed event ring (sel 3)", isAwdl_ ? "awdl0" : "en0");
    return kIOReturnSuccess;
  }
  case 5u: {  // ring buffer supported (EventMonitoringInitIOUC)
    const uint8_t one = 1u;
    return writeOut(args, &one, sizeof one);
  }
  case 6u:
    return handleIoctl(args, true);
  case 7u: {  // isDKSupported (BindToInterfaceWithService)
    const uint8_t zero = 0u;
    return writeOut(args, &zero, sizeof zero);
  }
  default:
    return kIOReturnUnsupported;
  }
}

class IO80211Controller : public IOService { OSDeclareDefaultStructors(IO80211Controller); };
OSDefineMetaClassAndStructors(IO80211Controller, IOService);
class IONetworkInterface : public IOService { OSDeclareDefaultStructors(IONetworkInterface); };
OSDefineMetaClassAndStructors(IONetworkInterface, IOService);
// SCNetworkInterfaceCopyAll / configd InterfaceNamer / IPConfiguration match IONetworkInterface,
// while wifid / wifip2pd match IO80211Interface. Inherit IO80211Interface from IONetworkInterface so
// configd creates the en0 NetworkService and runs DHCP when link comes up, and offer IO80211APIUserClient
// on both en0 and awdl0.
class IO80211Interface : public IONetworkInterface {
  OSDeclareDefaultStructors(IO80211Interface);
 public:
  bool isAwdl_;
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *, IOUserClient **handler) APPLE_KEXT_OVERRIDE {
    if (!handler) return kIOReturnBadArgument;
    IO80211APIUserClient *client = OSTypeAlloc(IO80211APIUserClient);
    if (!client || !client->initWithAwdl(task, security, type, isAwdl_)) {
      OSSafeReleaseNULL(client);
      return kIOReturnNoMemory;
    }
    if (!client->attach(this)) { client->release(); return kIOReturnError; }
    if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
    static unsigned opened;
    if (opened++ < 32u) log(6, "wifi-net: user client opened on %s (type %u)", isAwdl_ ? "awdl0" : "en0", static_cast<unsigned>(type));
    *handler = client;
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(IO80211Interface, IONetworkInterface);

class IONetworkStackUserClient : public IOUserClient {
  OSDeclareDefaultStructors(IONetworkStackUserClient);
 public:
  IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE {
    static unsigned said;
    if (said++ < 16) {
      char text[200] = "?";
      if (OSSerialize *s = OSSerialize::withCapacity(512)) {
        if (properties && properties->serialize(s)) strlcpy(text, s->text(), sizeof text);
        s->release();
      }
      log(6, "wifi-net: network stack command %s", text);
    }
    return kIOReturnSuccess;
  }
  IOReturn clientClose() APPLE_KEXT_OVERRIDE { terminate(); return kIOReturnSuccess; }
};
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);

class IONetworkStack : public IOService {
  OSDeclareDefaultStructors(IONetworkStack);
 public:
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *, IOUserClient **handler) APPLE_KEXT_OVERRIDE {
    IONetworkStackUserClient *client = OSTypeAlloc(IONetworkStackUserClient);
    if (!client || !client->initWithTask(task, security, type)) { OSSafeReleaseNULL(client); return kIOReturnNoMemory; }
    if (!client->attach(this)) { client->release(); return kIOReturnError; }
    if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
    log(6, "wifi-net: the network stack was opened (type %u)", static_cast<unsigned>(type));
    *handler = client; return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(IONetworkStack, IOService);

namespace {

IOService *publish(IOService *service, IOService *provider, const char *name) {
  if (!service || !service->attach(provider)) { OSSafeReleaseNULL(service); return nullptr; }
  service->setName(name);
  if (!service->start(provider)) { service->detach(provider); service->release(); return nullptr; }
  service->registerService();
  return service;
}
static IO80211Controller *gController = nullptr;

static void publish_iface(IO80211Controller *ctrl, const char *ifname, const char *prefix, const char *role,
                          const char *svc, bool primary, const uint8_t mac[6]) {
  IO80211Interface *w = OSTypeAlloc(IO80211Interface);
  if (!ctrl || !w || !w->init()) { OSSafeReleaseNULL(w); return; }
  w->isAwdl_ = !primary;
  w->setProperty("IOInterfaceName", ifname); w->setProperty("BSD Name", ifname); w->setProperty("IOInterfaceNamePrefix", prefix);
  if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(IFT_ETHER), 32)) { w->setProperty("IOInterfaceType", n); n->release(); }
  if (OSNumber *n = OSNumber::withNumber(0ULL, 32)) { w->setProperty("IOInterfaceUnit", n); n->release(); }
  if (mac) {
    if (OSData *md = OSData::withBytes(mac, 6)) { w->setProperty("IOMACAddress", md); md->release(); }
  }
  w->setProperty("IOBuiltin", true);
  if (primary) {
    w->setProperty("IOPrimaryInterface", true);
  } else {
    w->setProperty("IO80211VirtualInterfaceRole", role);
  }
  w->setProperty("IO80211InterfaceRole", role);
  w->setProperty("IOUserClientClass", "IO80211APIUserClient");
  w->setProperty("NativeSandboxGrantAll", kOSBooleanTrue);
  if (publish(w, ctrl, svc)) w->release();
}

void publish_registry(const char *ifname) {
  IOService *platform = IOService::getPlatform();
  if (IONetworkStack *stack = OSTypeAlloc(IONetworkStack)) {
    if (!stack->init() || !publish(stack, platform, "IONetworkStack")) log(3, "wifi-net: the network stack service did not start"); else stack->release();
  }
  IO80211Controller *controller = OSTypeAlloc(IO80211Controller);
  if (!platform || !controller || !controller->init()) { OSSafeReleaseNULL(controller); return; }
  if (OSData *mac = OSData::withBytes(gMac, 6)) { controller->setProperty("IOMACAddress", mac); mac->release(); }
  controller->setProperty("IOBuiltin", true);
  controller = static_cast<IO80211Controller *>(publish(controller, platform, "EldenWLANController"));
  if (!controller) return;
  publish_iface(controller, ifname, "en", "Infrastructure", "EldenWLAN", true, gMac);
  gController = controller;
}

static ifnet_t attach_wifi_ifnet(const char *name, uint32_t mtu, uint64_t baud, ifnet_offload_t offload, uint32_t eflags,
                                 ifnet_start_func startFn, ifnet_ioctl_func ioctlFn, const uint8_t mac[6]) {
  static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
  struct ifnet_init_eparams p; memset(&p, 0, sizeof p);
  p.ver = IFNET_INIT_CURRENT_VERSION; p.len = sizeof p; p.flags = IFNET_INIT_NX_NOAUTO;
  p.name = name; p.family = IFNET_FAMILY_ETHERNET; p.subfamily = IFNET_SUBFAMILY_WIFI; p.type = IFT_ETHER;
  p.start = startFn; p.output_sched_model = IFNET_SCHED_MODEL_NORMAL; p.sndq_maxlen = eflags ? 256 : 1024;
  p.demux = ether_demux; p.add_proto = ether_add_proto; p.del_proto = ether_del_proto;
  p.check_multi = ether_check_multi; p.framer = ether_frameout;
  p.ioctl = ioctlFn; p.event = if_event_stub; p.broadcast_addr = bcast; p.broadcast_len = 6;
  ifnet_t ifp = nullptr;
  if (ifnet_allocate_extended(&p, &ifp) || !ifp) return nullptr;
  ifnet_set_mtu(ifp, mtu);
  ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
  ifnet_set_baudrate(ifp, baud); ifnet_set_hdrlen(ifp, 14); ifnet_set_addrlen(ifp, 6);
  (void)ifnet_set_offload(ifp, offload);
  if (eflags) ifnet_set_eflags(ifp, eflags, eflags);
  if (ifnet_attach(ifp, nullptr)) { ifnet_release(ifp); return nullptr; }
  ifnet_set_lladdr(ifp, mac, 6);
  (void)bpf_attach(ifp, DLT_EN10MB, 14, nullptr, nullptr);
  return ifp;
}

/* ---- Native XNU awdl0 interface backed by WCN7861 nw_awdl_probe ---- */
static void awdl_start(ifnet_t) {
  nw_wifi_awdl_probe_set(NW_AWDL_CMD_DEMAND_PULSE);
  sheng_wifi_wake();
}

int awdl_apple80211(bool set, apple80211req &rq) {
  const int t = rq.req_type;
  if (gAwdlIoctlShown < 32u) {
    gAwdlIoctlShown++;
    log(6, "ELDEN-AWDL-PROBE: io %c t=%d l=%u", set ? 'S' : 'G', t, rq.req_len);
  }
  if (set) {
    switch (t) {
    case 120: {  // APPLE80211_IOC_AWDL_PEER_SERVICE_REQUEST
      if (rq.req_len < 20u || !rq.req_data) return EINVAL;
      const uint32_t copyLen = rq.req_len <= 4096u ? rq.req_len : 4096u;
      uint8_t *buf = static_cast<uint8_t *>(IOMallocData(copyLen));
      if (!buf) return ENOMEM;
      struct FreeBuf { uint8_t *p; uint32_t sz; ~FreeBuf() { IOFreeData(p, sz); } } freeBuf{buf, copyLen};
      if (copy_in(rq, buf, copyLen)) return EFAULT;
      const uint8_t is_remove = buf[0x0a];
      const uint16_t dlen = nw_awdl_rd16_le(buf + 0x10);
      if (20u + static_cast<uint32_t>(dlen) > copyLen) return EINVAL;
      const uint8_t op = dlen ? buf[20] : 0u;
      const uint16_t klen = dlen >= 3u ? nw_awdl_rd16_le(buf + 21) : 0u;
      const uint16_t vlen = (op == 2u && dlen >= 5u) ? nw_awdl_rd16_le(buf + 23) : 0u;
      log(6, "ELDEN-AWDL-PROBE: svc120 rm=%u op=%u klen=%u vlen=%u", is_remove, op, klen, vlen);
      const int rc = nw_wifi_awdl_service_req(is_remove, dlen ? (buf + 20) : nullptr, dlen);
      if (!rc) sheng_wifi_wake();
      if (rc == -ENOMEM) return ENOMEM;
      return rc ? EINVAL : 0;
    }
    case 217: {  // APPLE80211_IOC_AWDL_OPER_MODE
      uint32_t in[2];
      if (!copy_in(rq, in, sizeof in)) {
        gAwdlOperMode = in[1];
        nw_wifi_awdl_probe_set(in[1] ? NW_AWDL_CMD_OPER_ON : NW_AWDL_CMD_OPER_OFF);
        sheng_wifi_wake();
      }
      return 0;
    }
    case 389: {  // APPLE80211_IOC_USERSPACE_P2P_OPTIONS
      if (rq.req_len >= sizeof(gAwdlP2pOpts) && rq.req_data) (void)copy_in(rq, gAwdlP2pOpts, sizeof gAwdlP2pOpts);
      return 0;
    }
    case 503: {  // APPLE80211_IOC_VIRTUAL_IF_STATE
      uint32_t in[5];
      if (!copy_in(rq, in, sizeof in) && in[0] == 1u) {
        nw_wifi_awdl_probe_set(NW_AWDL_CMD_DEMAND_PULSE);
        sheng_wifi_wake();
        push_awdl_event(46u, nullptr, 0u);
      }
      return 0;
    }
    case 19: case 95: case 163: case 164: case 229: case 415: case 417:
    case 450: case 451: case 466: case 558: case 566: case 570: case 598:
    default:
      return 0;
    }
  }
  switch (t) {
  case 12: {  // APPLE80211_IOC_CARD_CAPABILITIES
    uint8_t caps[SHENG_WIFI_CAPS_BYTES];
    sheng_wifi_caps_fill(caps);
    const uint32_t n = (rq.req_len && rq.req_len < SHENG_WIFI_CAPS_BYTES) ? rq.req_len : SHENG_WIFI_CAPS_BYTES;
    return answer_bytes(rq, caps, n);
  }
  case 19: {  // APPLE80211_IOC_POWER
    if (rq.req_len == 0u || !rq.req_data) { rq.req_val = 1; return 0; }
    const uint32_t pwr[6] = { 1u, 1u, 1u, 0u, 0u, 0u };
    return copy_out(rq, pwr, sizeof pwr);
  }
  case 43: {  // APPLE80211_IOC_DRIVER_VERSION
    char ver[256]; memset(ver, 0, sizeof ver);
    strlcpy(ver, "elden-awdl 1", sizeof ver);
    return copy_out(rq, ver, sizeof ver);
  }
  case 51: {  // APPLE80211_IOC_COUNTRY_CODE
    static const char cc[3] = { 'C', 'N', 0 };
    return answer_bytes(rq, cc, 3u);
  }
  case 96:    // APPLE80211_IOC_VIRTUAL_IF_ROLE
    return answer_value(rq, 6u);  // APPLE80211_VIF_AWDL
  case 97: {  // APPLE80211_IOC_VIRTUAL_IF_PARENT
    char par[16]; memset(par, 0, sizeof par);
    strlcpy(par, "en0", sizeof par);
    return copy_out(rq, par, sizeof par);
  }
  case 117: { // APPLE80211_IOC_AWDL_SYNC_ENABLED
    rq.req_val = 1;
    if (rq.req_len == 0u || !rq.req_data) return 0;
    const uint32_t sync[3] = { 1u, 1u, 0u };
    return copy_out(rq, sync, sizeof sync);
  }
  case 129: { // APPLE80211_IOC_AWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE (400B)
    uint8_t *z = static_cast<uint8_t *>(IOMallocData(400u));
    if (!z) return ENOMEM;
    struct FreeZ { uint8_t *p; ~FreeZ() { IOFreeData(p, 400u); } } freeZ{z};
    memset(z, 0, 400u);
    const uint32_t ver = 1u;
    uint32_t ch = NW_AWDL_CH_2G_6, chFlags = NW_AWDL_FLAGS_2G;
    nw_wifi_awdl_get_channel(&ch, &chFlags);
    memcpy(z + 0x00, &ver, 4);
    z[0x04] = 3u;   // step_count = 3
    z[0x05] = 16u;  // length = 16
    z[0x06] = 1u;   // encoding = 1 (12B apple80211_channel array at +0x0c)
    for (unsigned i = 0; i < 16u; ++i) {
      channel c{ 1u, ch, chFlags };
      memcpy(z + 0x0c + i * sizeof(channel), &c, sizeof(channel));
    }
    return copy_out(rq, z, 400u);
  }
  case 148: { // APPLE80211_IOC_AWDL_STRATEGY
    const uint32_t s[6] = { 1u, 0u, 0u, 0u, 0u, 0u };
    return copy_out(rq, s, sizeof s);
  }
  case 217: { // APPLE80211_IOC_AWDL_OPER_MODE
    const uint32_t m[2] = { 0u, gAwdlOperMode };
    return copy_out(rq, m, sizeof m);
  }
  case 223:   // APPLE80211_IOC_AWDL_STATISTICS (3752B)
  case 343: { // APPLE80211_IOC_AWDL_LOW_LATENCY_STATISTICS (4024B)
    const uint32_t sz = (t == 223) ? 3752u : 4024u;
    uint8_t *z = static_cast<uint8_t *>(IOMallocData(sz));
    if (!z) return ENOMEM;
    struct FreeZ { uint8_t *p; uint32_t s; ~FreeZ() { IOFreeData(p, s); } } freeZ{z, sz};
    memset(z, 0, sz);
    const uint32_t ver = 1u;
    memcpy(z, &ver, 4);
    return copy_out(rq, z, sz);
  }
  case 244: { // APPLE80211_IOC_AWDL_PREFERRED_CHANNELS
    uint32_t chNum = NW_AWDL_CH_2G_6, chFlags = NW_AWDL_FLAGS_2G;
    nw_wifi_awdl_get_channel(&chNum, &chFlags);
    const uint32_t ch[3] = { 1u, chNum, chFlags };
    return copy_out(rq, ch, sizeof ch);
  }
  case 389: { // APPLE80211_IOC_USERSPACE_P2P_OPTIONS (16B)
    uint8_t out[16];
    memcpy(out, gAwdlP2pOpts, sizeof out);
    if ((out[0] | out[1] | out[2] | out[3]) == 0u) out[0] = 1u;
    return copy_out(rq, out, sizeof out);
  }
  default:
    return EOPNOTSUPP;
  }
}

static errno_t awdl_ioctl(ifnet_t, unsigned long cmd, void *data) {
  if (cmd == SIOCGIFMEDIA) {
    struct ifmediareq *m = static_cast<struct ifmediareq *>(data);
    m->ifm_current = m->ifm_active = IFM_IEEE80211 | IFM_AUTO;
    m->ifm_mask = 0; m->ifm_status = IFM_AVALID | IFM_ACTIVE; m->ifm_count = 1;
    return 0;
  }
  if (cmd == SIOCGIFDEVMTU) {
    struct ifreq *ifr = static_cast<struct ifreq *>(data);
    ifr->ifr_devmtu.ifdm_current = 1400;
    ifr->ifr_devmtu.ifdm_min = 68;
    ifr->ifr_devmtu.ifdm_max = 1400;
    return 0;
  }
  if (cmd == SIOCGA80211 || cmd == SIOCSA80211) {
    apple80211req *rq = static_cast<apple80211req *>(data);
    rq->req_kernel = 0;
    return awdl_apple80211(cmd == SIOCSA80211, *rq);
  }
  return (cmd & 0x40000000UL) ? EOPNOTSUPP : 0;
}

static void awdl_on_start(const uint8_t mac[6]) {
  if (gAwdlIf) return;
  memcpy(gAwdlMac, mac, 6);
  /* Publish IO80211Interface ("awdl0", IO80211VirtualInterfaceRole="AirLink") in IORegistry
   * BEFORE attaching the BSD ifnet so mDNSResponder's PF_ROUTE UpdateInterfaceList lookup
   * immediately resolves AWDLInterfaceID without racing, and set IFEF_LOCALNET_PRIVATE (bit 17)
   * + IFEF_NOACKPRI alongside IFEF_AWDL so AddInterfaceToList marks awdl0 as D2DInterface=1. */
  publish_iface(gController, "awdl0", "awdl", "AirLink", "EldenAWDL", false, mac);
  const uint32_t awdlEflags = IFEF_AWDL | IFEF_LOCALNET_PRIVATE | IFEF_NOACKPRI;
  ifnet_t ifp = attach_wifi_ifnet("awdl", 1400, 150000000ULL, static_cast<ifnet_offload_t>(0), awdlEflags, awdl_start, awdl_ioctl, mac);
  if (!ifp) return;
  ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
  const int e1 = in6_domifattach(ifp);
  const int e2 = in6_ifattach_aliasreq(ifp, nullptr, nullptr);
  gAwdlIf = ifp;
  log(6, "ELDEN-AWDL-PROBE: awdl0 READY e1=%d e2=%d eflags=0x%x fe80::%02x%02x:%02xff:fe%02x:%02x%02x",
      e1, e2, awdlEflags, mac[0] ^ 0x02u, mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void awdl_on_peer(const uint8_t mac[6]) {
  if (!gAwdlIf) return;
  struct in6_addr ip6; memset(&ip6, 0, sizeof ip6);
  ip6.s6_addr[0] = 0xfe; ip6.s6_addr[1] = 0x80;
  memcpy(&ip6.s6_addr[8], mac, 3); ip6.s6_addr[8] ^= 0x02u;
  ip6.s6_addr[11] = 0xff; ip6.s6_addr[12] = 0xfe;
  memcpy(&ip6.s6_addr[13], mac + 3, 3);
  (void)in6_setscope(&ip6, gAwdlIf, nullptr);
  nd6_cache_lladdr(gAwdlIf, &ip6, reinterpret_cast<char *>(const_cast<uint8_t *>(mac)), 6, 136, 0, nullptr);

  if (gLock) {
    lck_mtx_lock(gLock);
    bool seen = false;
    for (unsigned i = 0; i < gAwdlPeerCount; ++i) {
      if (memcmp(gAwdlPeers[i], mac, 6) == 0) { seen = true; break; }
    }
    if (!seen) {
      const unsigned slot = gAwdlPeerCount < kMaxAwdlPeers ? gAwdlPeerCount++ : 0u;
      memcpy(gAwdlPeers[slot], mac, 6);
    }
    lck_mtx_unlock(gLock);
  }
  uint8_t ev[68];
  memset(ev, 0, sizeof ev);
  memcpy(ev, mac, 6);
  const uint32_t present = 1u;
  memcpy(ev + 8, &present, 4);
  push_awdl_event(47u, ev, sizeof ev);
}

static void awdl_on_action_rx(const uint8_t sa[6], const uint8_t bssid[6], const uint8_t *body, uint32_t body_len) {
  if (!gAwdlIf || !body || body_len == 0u) return;
  const uint32_t maxBody = NW_AWDL_RING_MAX_PAYLOAD - 0x48u;
  if (body_len > maxBody) body_len = maxBody;
  const uint32_t total = 0x48u + body_len;
  uint8_t *buf = static_cast<uint8_t *>(IOMallocData(total));
  if (!buf) return;
  memset(buf, 0, 0x48u);
  memcpy(buf + 0x00, sa, 6);
  memcpy(buf + 0x06, bssid, 6);
  uint32_t ch = NW_AWDL_CH_2G_6, chFlags = NW_AWDL_FLAGS_2G;
  nw_wifi_awdl_get_channel(&ch, &chFlags);
  const int32_t flen = static_cast<int32_t>(body_len);
  memcpy(buf + 0x10, &ch, 4);
  memcpy(buf + 0x14, &chFlags, 4);
  memcpy(buf + 0x40, &flen, 4);
  memcpy(buf + 0x48, body, body_len);
  push_awdl_event(48u, buf, static_cast<uint16_t>(total));
  IOFreeData(buf, total);
}

static void awdl_on_rx(const uint8_t da[6], const uint8_t sa[6], const uint8_t *ip6, uint32_t ip6_len) {
  if (!gAwdlIf || ip6_len < 40 || ip6_len > 1480) return;
  const size_t length = 14u + ip6_len;
  mbuf_t m = allocate_rx(length + 2u);
  if (!m) return;
  uint8_t *dst = static_cast<uint8_t *>(mbuf_data(m)) + 2u;
  mbuf_setdata(m, dst, length);
  memcpy(dst, da, 6); memcpy(dst + 6, sa, 6); dst[12] = 0x86; dst[13] = 0xdd;
  memcpy(dst + 14, ip6, ip6_len);
  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, gAwdlIf);
  bpf_tap_in(gAwdlIf, DLT_EN10MB, m, nullptr, 0);
  mbuf_pkthdr_setheader(m, dst); mbuf_adj(m, 14);
  struct ifnet_stat_increment_param inc{}; inc.packets_in = 1; inc.bytes_in = length;
  if (ifnet_input(gAwdlIf, m, &inc) != 0) mbuf_freem(m);
}

static void awdl_pull_tx() {
  if (!gAwdlIf) return;
  mbuf_t m = nullptr;
  uint8_t buf[1424];
  for (int i = 0; i < 32 && ifnet_dequeue(gAwdlIf, &m) == 0 && m; i++, m = nullptr) {
    const size_t plen = mbuf_pkthdr_len(m);
    if (plen >= 54u && plen <= 1414u && mbuf_copydata(m, 0, plen, buf) == 0) {
      bpf_tap_out(gAwdlIf, DLT_EN10MB, m, nullptr, 0);
      (void)nw_wifi_awdl_tx_eth(buf, static_cast<uint32_t>(plen));
    }
    mbuf_freem(m);
  }
}

static const struct nw_awdl_ops gAwdlOps = { awdl_on_start, awdl_on_peer, awdl_on_rx, awdl_pull_tx, awdl_on_action_rx };

}  // namespace
#endif  // !SHENG_WIFI_ETHERNET
namespace {

// en0's IPv4 addresses and packet counts, for the log.
void log_traffic() {
  if (!gIf) return;
  char text[64] = "none"; ifaddr_t *list = nullptr;
  if (!ifnet_get_address_list_family(gIf, &list, AF_INET) && list) {
    if (list[0]) { struct sockaddr_in a; memset(&a, 0, sizeof a);
      if (!ifaddr_address(list[0], reinterpret_cast<struct sockaddr *>(&a), sizeof a)) { const uint8_t *b = reinterpret_cast<const uint8_t *>(&a.sin_addr); snprintf(text, sizeof text, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]); } }
    ifnet_free_address_list(list); }
  struct ifnet_stats_param stats; memset(&stats, 0, sizeof stats); ifnet_stat(gIf, &stats);
  char tx[160]; nw_wifi_tx_reasons(tx, sizeof tx);
  log(6, "wifi-net: en0 address %s, packets in %llu out %llu; frames to the stack %u, refused %u (last %d)", text, static_cast<unsigned long long>(stats.packets_in),
      static_cast<unsigned long long>(stats.packets_out), gRxFrames, gRxErrors, gRxLastError);
  log(6, "wifi-net: tx %s", tx);
  log(6, "wifi-net: in arp %u ip4 %u dhcp %u ip6 %u other %u", gKindsIn.arp, gKindsIn.ip4, gKindsIn.dhcp, gKindsIn.ip6, gKindsIn.other);
  log(6, "wifi-net: out arp %u ip4 %u dhcp %u ip6 %u other %u", gKindsOut.arp, gKindsOut.ip4, gKindsOut.dhcp, gKindsOut.ip6, gKindsOut.other);
  log(6, "wifi-net: input stalls %u, kicks %u, cleared after a kick %u, longest %u s", gStall.count, gStall.kicks, gStall.cleared, gStall.longest);
  log(6, "wifi-net: rx no buffer %u, chained %u, longest frame %u; tx refused %u", gRxNoBuffer, gRxChains, gRxLongest, gTxRefused);
  log(6, "wifi-net: rx batches %u largest %u", gRxBatches, gRxLargestBatch);
  log(6, "wifi-net: batch 1:%u 2:%u 4:%u 8:%u 16:%u 32:%u 64:%u", gRxBatchSizes[0], gRxBatchSizes[1], gRxBatchSizes[2], gRxBatchSizes[3],
      gRxBatchSizes[4], gRxBatchSizes[5], gRxBatchSizes[6]);
  if (gRxProfile) {
    // Of the WiFi thread's time (WifiProbe's "worker ... active-permille"): what this side of a received frame takes.
    uint64_t alloc = 0, copy = 0, input = 0;
    absolutetime_to_nanoseconds(gRxTime.alloc, &alloc); absolutetime_to_nanoseconds(gRxTime.copy, &copy); absolutetime_to_nanoseconds(gRxTime.input, &input);
    log(6, "wifi-net: rx time ms: buffers %llu copy %llu input %llu", static_cast<unsigned long long>(alloc / 1000000),
        static_cast<unsigned long long>(copy / 1000000), static_cast<unsigned long long>(input / 1000000));
    log(6, "wifi-net: tcp segments in order %u, ahead of a gap %u, late %u", gTcp.inOrder, gTcp.ahead, gTcp.late);
    log(6, "wifi-net: tcp gaps closed after <2ms %u <10ms %u <50ms %u <150ms %u more %u", gTcp.closed[0], gTcp.closed[1], gTcp.closed[2],
        gTcp.closed[3], gTcp.closed[4]);
    // Where the interface's input thread stands at this moment (its frames are those of its last switch away from a processor).
    char where[240];
    if (!boot_kthread_report("dlil_input_en0", where, sizeof where))
      for (size_t at = 0, n = strlen(where); at < n; at += 80) log(6, "wifi-net: input at %u: %.80s", static_cast<unsigned>(at / 80), where + at);
  }
  nw_buffer_stats buffers{}; nw_wifi_buffer_stats_get(&buffers);
  log(6, "wifi-net: buffers live %llu peak %llu dma-alloc %llu failed %llu",
      static_cast<unsigned long long>(buffers.live_dma), static_cast<unsigned long long>(buffers.peak_dma),
      static_cast<unsigned long long>(buffers.dma_allocations), static_cast<unsigned long long>(buffers.allocation_failures));
  log(6, "wifi-net: buffers clones %llu cow %llu expand %llu copied-bytes %llu",
      static_cast<unsigned long long>(buffers.clones), static_cast<unsigned long long>(buffers.cow),
      static_cast<unsigned long long>(buffers.expansions), static_cast<unsigned long long>(buffers.copied_bytes));
  log(6, "wifi-net: dma pool hits %llu misses %llu cached %llu bytes in %llu blocks",
      static_cast<unsigned long long>(buffers.pool_hits), static_cast<unsigned long long>(buffers.pool_misses),
      static_cast<unsigned long long>(buffers.pool_cached_bytes), static_cast<unsigned long long>(buffers.pool_cached_blocks));
  log(6, "wifi-net: rx bulk allocations %u pressure retries %u", gRxBulkAllocations, gRxAllocRetries);
}

// The interface's input thread made runnable and then never run while frames kept coming (i468: from 231 s on, a priority 81 thread with no
// stack, so the DHCP answers never reached the client and the lease was lost). Checked every second: on a stall where that thread is, and
// every processor asked to check its ASTs again, which is what a preemption signal that never arrived would have done.
void check_input() {
  static uint64_t lastIn; static uint32_t lastFrames; static unsigned stalled;
  struct ifnet_stats_param stats; memset(&stats, 0, sizeof stats); ifnet_stat(gIf, &stats);
  const bool moving = stats.packets_in != lastIn, offered = gRxFrames != lastFrames;
  lastIn = stats.packets_in; lastFrames = gRxFrames;
  if (moving) {
    if (stalled) { if (gStall.kicked) gStall.cleared++; log(6, "wifi-net: input moves again after %u s%s", stalled, gStall.kicked ? " and a kick" : ""); }
    stalled = 0; gStall.kicked = false; return;
  }
  if (!offered) return;   // nothing new handed over: an idle link, not a stall
  if (++stalled > gStall.longest) gStall.longest = stalled;
  if (stalled == 1) gStall.count++;
  if (stalled > 3) return;   // reported and kicked twice; the per-ten-seconds line keeps the counts
  char where[240];
  if (boot_kthread_report("dlil_input_en0", where, sizeof where)) log(6, "wifi-net: input thread not found");
  else for (size_t at = 0, n = strlen(where); at < n; at += 90) log(6, "wifi-net: input thread %u: %.90s", static_cast<unsigned>(at / 90), where + at);
  if (stalled < 2) return;   // one quiet second can be a slow thread
  char cpus[240]; const unsigned sent = boot_cpu_kick(cpus, sizeof cpus); gStall.kicks++; gStall.kicked = true;
  for (size_t at = 0, n = strlen(cpus); at < n; at += 90) log(6, "wifi-net: kick %u (%u sent) %u: %.90s", gStall.kicks, sent, static_cast<unsigned>(at / 90), cpus + at);
}

// IOKit's busy services: the network configuration waits for IOKit to be quiet before it names interfaces, and the wireless daemon waits
// for that. Logged each round until the registry is quiet once; leaves first (a busy service whose children are all quiet).
void log_busy() {
  static bool quietSeen; if (quietSeen) return;
  IOService *root = IOService::getServiceRoot(); if (!root) return;
  const UInt32 busy = root->getBusyState();
  if (!busy) { quietSeen = true; log(6, "wifi-net: IOKit is quiet"); return; }
  char line[110]; int at = snprintf(line, sizeof line, "wifi-net: IOKit busy %u:", static_cast<unsigned>(busy)); unsigned shown = 0;
  if (IORegistryIterator *it = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively)) {
    while (OSObject *o = it->getNextObject()) {
      IOService *svc = OSDynamicCast(IOService, o); if (!svc || !svc->getBusyState()) continue;
      bool busyChild = false;
      if (OSIterator *ch = svc->getChildIterator(gIOServicePlane)) { while (OSObject *c = ch->getNextObject()) { IOService *cs = OSDynamicCast(IOService, c); if (cs && cs->getBusyState()) { busyChild = true; break; } } ch->release(); }
      if (busyChild) continue;
      if (at < static_cast<int>(sizeof line) - 2) at += snprintf(line + at, sizeof line - at, " %s(%s)", svc->getName(), svc->getMetaClass()->getClassName());
      if (++shown >= 6) break;
    }
    it->release();
  }
  log(6, "%s", line);
}

// Compact 1-line steady-state heartbeat when healthy (avoids 12-line 10s console flooding).
void log_traffic_brief(const nw_buffer_stats &buffers) {
  if (!gIf) return;
  char text[64] = "none"; ifaddr_t *list = nullptr;
  if (!ifnet_get_address_list_family(gIf, &list, AF_INET) && list) {
    if (list[0]) { struct sockaddr_in a; memset(&a, 0, sizeof a);
      if (!ifaddr_address(list[0], reinterpret_cast<struct sockaddr *>(&a), sizeof a)) { const uint8_t *b = reinterpret_cast<const uint8_t *>(&a.sin_addr); snprintf(text, sizeof text, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]); } }
    ifnet_free_address_list(list); }
  struct ifnet_stats_param stats; memset(&stats, 0, sizeof stats); ifnet_stat(gIf, &stats);
  log(6, "wifi-net: en0 %s in=%llu out=%llu rx_err=%u tx_ref=%u nobuf=%u stalls=%u live=%llu fail=%llu",
      text, static_cast<unsigned long long>(stats.packets_in), static_cast<unsigned long long>(stats.packets_out),
      gRxErrors, gTxRefused, gRxNoBuffer, gStall.count,
      static_cast<unsigned long long>(buffers.live_dma), static_cast<unsigned long long>(buffers.allocation_failures));
}

// While joined, log full stats on initial join or any anomaly, and a compact 1-line heartbeat every 60 s (log-wifi=1 keeps full 10 s output).
void trafficLog(void *, wait_result_t) {
  thread_set_thread_name(current_thread(), "elden-wifi-log");
  elden_bind_ncc0(5);
  uint32_t diagnostics = 0; PE_parse_boot_argn("log-wifi", &diagnostics, sizeof diagnostics);
  bool firstUpLogged = false;
  uint32_t lastErr = 0, lastNoBuf = 0, lastTxRef = 0, lastStalls = 0;
  uint64_t lastAllocFail = 0;
  for (unsigned second = 1;;) {
    const bool screenOff = (&pagani_screen_state != nullptr) &&
                           ((__atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u);
    const unsigned step = (!diagnostics && firstUpLogged && screenOff) ? 5u : 1u;
    IOSleep(step * 1000u);
    second += step;
    nw_wifi_status st; nw_wifi_status_get(&st);
    age_rx_spares();
#if SHENG_WIFI_ETHERNET
    if (!gIf) { gIf = sheng_ethernet_ifnet(); if (!gIf) continue; }
#endif
    if (diagnostics && second % 10 == 0) {
      nw_control_stats control{}; nw_wifi_control_stats_get(&control);
      log(6, "wifi-net: control session %llu opened %llu closed %llu", static_cast<unsigned long long>(control.active_session),
          static_cast<unsigned long long>(control.connections), static_cast<unsigned long long>(control.disconnections));
      log(6, "wifi-net: control rx %u tx %u accepted %llu dispatched %llu last %u status %u", control.rx_items, control.tx_items,
          static_cast<unsigned long long>(control.accepted), static_cast<unsigned long long>(control.dispatched), control.last_operation, control.last_status);
    }
    if (st.state != NW_STA_UP) { firstUpLogged = false; continue; }
    check_input();
    if (diagnostics) {
      if (second % 10 == 0) log_traffic();
    } else if (second % 10 == 0) {
      nw_buffer_stats buffers{}; nw_wifi_buffer_stats_get(&buffers);
      const bool anomaly = (gRxErrors != lastErr) || (gRxNoBuffer != lastNoBuf) ||
                           (gTxRefused != lastTxRef) || (gStall.count != lastStalls) ||
                           (buffers.allocation_failures != lastAllocFail);
      if (!firstUpLogged || anomaly) {
        firstUpLogged = true;
        lastErr = gRxErrors; lastNoBuf = gRxNoBuffer; lastTxRef = gTxRefused;
        lastStalls = gStall.count; lastAllocFail = buffers.allocation_failures;
        log_traffic();
      } else if (second % 60 == 0) {
        log_traffic_brief(buffers);
      }
    }
  }
}

// Unattended testing: when the firmware container holds a file named join.txt (the network name on the first line, the key on the second) the
// board joins that network by itself once a scan has found it, with the call the wireless daemon's join makes. Without the file nothing happens.
void autoJoin(void *, wait_result_t) {
  char ssid[33] = {}, psk[65] = {};
  const uint8_t *file = nullptr; size_t length = 0;
  if (sheng_wifi_file("join.txt", &file, &length) || !file || !length) { thread_terminate(current_thread()); return; }
  { size_t i = 0, o = 0; while (i < length && file[i] != '\n' && o < 32) ssid[o++] = static_cast<char>(file[i++]);
    while (i < length && file[i] != '\n') ++i; ++i; o = 0;
    while (i < length && file[i] != '\n' && o < 64) psk[o++] = static_cast<char>(file[i++]); }
  const bool hasPsk = psk[0] != 0; const size_t sl = strlen(ssid), pl = strlen(psk);
  uint32_t mode = 0; PE_parse_boot_argn("wifi-aj", &mode, sizeof mode);
  const bool keep = mode == 2;
  gKeepJoin = keep;
  log(6, "wifi-net: auto join of a network with a %zu byte name and a %zu byte key", sl, pl);
  for (unsigned round = 0; round < 40; ++round) {
    IOSleep(3000);
    log_busy();
    // wifi-aj=2 keeps joining beside the wireless daemon: an unattended run needs the network before that daemon can join one.
    if (gUserJoin && !keep) { log(6, "wifi-net: auto join stops: the wireless daemon took over"); break; }
    nw_wifi_status st; nw_wifi_status_get(&st);
    if (st.state == NW_STA_UP) continue;   // the traffic thread logs the address and the packets
    if (st.state >= NW_STA_AUTH) continue;
    bool found = false; nw_bss_info b;
    for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i)
      if (!nw_wifi_bss_get(i, &b) && b.ssid_len == sl && !memcmp(b.ssid, ssid, sl)) { found = true; break; }
    log(6, "wifi-net: auto join round %u: %d networks seen, wanted one %s", round, nw_wifi_bss_count(), found ? "found" : "not found");
    if (found) { gKeyed = hasPsk; const int r = nw_wifi_connect(reinterpret_cast<const uint8_t *>(ssid), sl, nullptr, hasPsk ? psk : nullptr, hasPsk ? pl : 0); log(6, "wifi-net: auto join requested: %d", r); }
    else nw_wifi_scan(nullptr, 0);
  }
  memset(psk, 0, sizeof psk);
  thread_terminate(current_thread());
}

}  // namespace

// Return en0's primary IPv4 address in network byte order (0 if none), for WoWLAN ARP offload.
extern "C" uint32_t sheng_wifi_net_get_ipv4(void) {
  if (!gIf) return 0u;
  uint32_t addr = 0u;
  ifaddr_t *list = nullptr;
  if (!ifnet_get_address_list_family(gIf, &list, AF_INET) && list) {
    if (list[0]) {
      struct sockaddr_in a;
      memset(&a, 0, sizeof a);
      if (!ifaddr_address(list[0], reinterpret_cast<struct sockaddr *>(&a), sizeof a))
        addr = a.sin_addr.s_addr;
    }
    ifnet_free_address_list(list);
  }
  return addr;
}

// Pull a bounded batch of TX packets from XNU's classq/FQ-CoDel send queue on the Wi-Fi worker thread.
extern "C" bool sheng_wifi_net_pull_tx(void) {
#if SHENG_WIFI_ETHERNET
  return false;
#else
  if (!gIf || !__atomic_load_n(&gLinkUp, __ATOMIC_ACQUIRE)) return false;
  static constexpr uint32_t kTxInFlightCap = 512u;
  static constexpr uint32_t kTxBatchMax = 64u;
  const uint32_t inflight = __atomic_load_n(&gTxInFlight, __ATOMIC_ACQUIRE);
  if (inflight >= kTxInFlightCap) return false;
  const uint32_t room = kTxInFlightCap - inflight;
  const uint32_t budget = room < kTxBatchMax ? room : kTxBatchMax;
  mbuf_t head = nullptr, tail = nullptr;
  u_int32_t cnt = 0, len = 0;
  if (ifnet_dequeue_multi(gIf, budget, &head, &tail, &cnt, &len) != 0 || !head) return false;
  bool queued = false;
  while (head) {
    mbuf_t m = head;
    head = mbuf_nextpkt(m);
    mbuf_setnextpkt(m, nullptr);
    const size_t length = mbuf_pkthdr_len(m);
    if (length >= 14 && length <= 2000) {
      bpf_tap_out(gIf, DLT_EN10MB, m, nullptr, 0);
      if (mbuf_len(m) >= length) note_frame(static_cast<const uint8_t *>(mbuf_data(m)), length, true);
      else note_packet(m, length, mbuf_read, true);
      mbuf_csum_request_flags_t csumReq = 0;
      u_int32_t csumVal = 0;
      (void)mbuf_get_csum_requested(m, &csumReq, &csumVal);
      const uint32_t nwCsum = sheng_wifi_tx_csum_flags(static_cast<uint32_t>(csumReq));
      __atomic_add_fetch(&gTxInFlight, 1u, __ATOMIC_ACQ_REL);
      if (nw_wifi_tx_packet_csum(m, length, mbuf_read, mbuf_release, nwCsum) == 0) {
        ifnet_stat_increment_out(gIf, 1, static_cast<uint32_t>(length), 0);
        queued = true;
        continue;
      }
      __atomic_sub_fetch(&gTxInFlight, 1u, __ATOMIC_ACQ_REL);
      if (gTxRefused++ < 8) log(6, "wifi-net: a frame was dropped (queue full)");
    }
    mbuf_freem(m);
  }
  return queued;
#endif
}

// Rows for the board log (none before the network side started): what the receive path handed to the stack, the sizes of its
// batches and, with log-wifi=1, where its time on the WiFi thread went and in which order TCP segments arrived (note_order).
extern "C" unsigned sheng_wifi_rx_rows(char rows[][120], unsigned max) {
  unsigned n = 0;
  if (!gGrp) return 0;
  if (n < max) snprintf(rows[n++], 120, "frames %u refused %u/%d nobuf %u batches %u refills %u retries %u chained %u tx-refused %u", gRxFrames, gRxErrors,
                        gRxLastError, gRxNoBuffer, gRxBatches, gRxBulkAllocations, gRxAllocRetries, gRxChains, gTxRefused);
  if (n < max) snprintf(rows[n++], 120, "batch 1:%u 2:%u 4:%u 8:%u 16:%u 32:%u 64:%u", gRxBatchSizes[0], gRxBatchSizes[1], gRxBatchSizes[2],
                        gRxBatchSizes[3], gRxBatchSizes[4], gRxBatchSizes[5], gRxBatchSizes[6]);
  if (!gRxProfile) return n;
  uint64_t alloc = 0, copy = 0, input = 0;
  absolutetime_to_nanoseconds(gRxTime.alloc, &alloc); absolutetime_to_nanoseconds(gRxTime.copy, &copy); absolutetime_to_nanoseconds(gRxTime.input, &input);
  if (n < max) snprintf(rows[n++], 120, "time ms buffers %llu copy %llu input %llu | tcp in-order %u ahead %u late %u", static_cast<unsigned long long>(alloc / 1000000),
                        static_cast<unsigned long long>(copy / 1000000), static_cast<unsigned long long>(input / 1000000), gTcp.inOrder, gTcp.ahead, gTcp.late);
  if (n < max) snprintf(rows[n++], 120, "tcp gaps closed after <2ms %u <10ms %u <50ms %u <150ms %u more %u", gTcp.closed[0], gTcp.closed[1], gTcp.closed[2],
                        gTcp.closed[3], gTcp.closed[4]);
  return n;
}

// Called once the module has a station interface and a hardware address.
extern "C" void sheng_wifi_net_start(const uint8_t mac[6]) {
  if (gIf) return;
#if SHENG_WIFI_ETHERNET
  if (gGrp) return;   // the ifnet comes later there
#endif
  memcpy(gMac, mac, 6);
  gGrp = lck_grp_alloc_init("wifi-net", LCK_GRP_ATTR_NULL); gLock = lck_mtx_alloc_init(gGrp, LCK_ATTR_NULL);
  { uint32_t diagnostics = 0; PE_parse_boot_argn("log-wifi", &diagnostics, sizeof diagnostics); gRxProfile = diagnostics != 0; }
#if SHENG_WIFI_ETHERNET
  (void)if_event_stub;
  // ShengEthernet starts with the late probes, long before the module's firmware is up; it is waited for a little all the same.
  // Its interface hands the wireless framework's Apple80211 requests to the same handler as the module's own interface elsewhere.
  int (*const request)(unsigned long, void *) = [](unsigned long cmd, void *data) -> int { return if_ioctl(nullptr, cmd, data); };
  // The same request from the interface's user client: the 40-byte request and its data in a kernel buffer of `capacity` bytes.
  int (*const kernelRequest)(unsigned long, void *, void *, uint32_t) = [](unsigned long cmd, void *req, void *buffer, uint32_t capacity) -> int {
    if (cmd != SIOCGA80211 && cmd != SIOCSA80211) return EOPNOTSUPP;
    apple80211req rq; memcpy(&rq, req, sizeof rq);
    rq.req_kernel = 1; rq.req_data = reinterpret_cast<user_addr_t>(buffer);
    if (rq.req_len > capacity) rq.req_len = capacity;
    if (!rq.req_len) rq.req_data = 0;
    const int e = if_ioctl(kKernelRequest, cmd, &rq);
    static_cast<apple80211req *>(req)->req_val = rq.req_val; static_cast<apple80211req *>(req)->req_len = rq.req_len;
    return e;
  };
  bool attached = false;
  for (unsigned waited = 0; !(attached = sheng_ethernet_wifi_attach(ethernet_output, request, kernelRequest)) && waited < 30000; waited += 100) IOSleep(100);
  if (!attached) { log(3, "wifi-net: no Ethernet controller (ethernet=1) to carry the module's frames"); return; }
  gIf = sheng_ethernet_ifnet();
  nw_wifi_set_events(&gEvents);
  { uint32_t aj = 0; PE_parse_boot_argn("wifi-aj", &aj, sizeof aj);
    thread_t t = nullptr; if (aj && kernel_thread_start(autoJoin, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
    t = nullptr; if (kernel_thread_start(trafficLog, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t); }
  log(6, "wifi-net: carried by en0 (ShengEthernet), hardware address %02x:%02x:%02x:%02x:%02x:%02x, ifnet %s", mac[0], mac[1], mac[2], mac[3],
      mac[4], mac[5], gIf ? "attached" : "not yet named");
#else
  const ifnet_offload_t offload = static_cast<ifnet_offload_t>(
      IFNET_CSUM_IP | IFNET_CSUM_TCP | IFNET_CSUM_UDP | IFNET_CSUM_TCPIPV6 | IFNET_CSUM_UDPIPV6);
  ifnet_t ifp = attach_wifi_ifnet("en", 1500, 2400000000ULL, offload, 0, if_start, if_ioctl, mac);
  if (!ifp) { log(3, "wifi-net: ifnet attach failed"); return; }
  gIf = ifp; ifnet_set_flags(ifp, IFF_UP, IFF_UP);
  nw_wifi_set_events(&gEvents);
  nw_wifi_awdl_set_ops(&gAwdlOps);
  publish_registry("en0");
  // Unattended test credentials are used only with an explicit opt-in.
  { uint32_t aj = 0; PE_parse_boot_argn("wifi-aj", &aj, sizeof aj);
    thread_t t = nullptr; if (aj && kernel_thread_start(autoJoin, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
    t = nullptr; if (kernel_thread_start(trafficLog, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t); }
  log(6, "wifi-net: en0 is up, hardware address %02x:%02x:%02x:%02x:%02x:%02x, capabilities 0x%x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
      ifnet_capabilities_enabled(ifp));
#endif
}
