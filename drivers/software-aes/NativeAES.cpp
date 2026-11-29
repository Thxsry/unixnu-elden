// SPDX-License-Identifier: BSD-2-Clause-Patent
#if defined(__clang__) && defined(KERNEL) && defined(__arm64__)
#pragma clang attribute push(__attribute__((target("nofp,nosimd"))), apply_to = function)
#endif
#include "OriginalAESABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/crypto/aes.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wextern-c-compat"
#include <libkern/crypto/crypto_internal.h>
#pragma clang diagnostic pop
#include <corecrypto/cc.h>
#include <kern/task.h>
#include <libkern/crypto/sha2.h>
#include <IOKit/IODeviceTreeSupport.h>
#if !defined(KERNEL)
#include <cstdio>
#endif

#if defined(__clang__) && defined(KERNEL) && defined(__arm64__)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

#if defined(__has_attribute) && __has_attribute(minsize)
#define NATIVE_AES_MINSIZE __attribute__((minsize))
#define NATIVE_AES_COLD __attribute__((noinline, minsize))
#else
#define NATIVE_AES_MINSIZE
#define NATIVE_AES_COLD
#endif

enum : uint32_t {
  kNativeAesUnsupportedRingSize = 16,
  kNativeAesUnsupportedHistBuckets = 16,
};

extern "C" {
volatile uint32_t native_aes_kat_status = 0;
volatile uint32_t native_aes_registered = 0;
volatile uint32_t native_aes_interface_status = 0;
volatile uint32_t native_aes_completed = 0;
volatile uint32_t native_aes_unsupported_key = 0;
volatile uint32_t native_aes_last_unsupported_selector = 0;
volatile uint32_t native_aes_nonce_key_uses = 0;
volatile uint32_t native_aes_fairplay_key_uses = 0;
volatile uint32_t native_aes_fairplay_89c_uses = 0;
// Completed raw-key (selector == 0) requests and total completed bytes / mach_absolute_time ticks.
volatile uint32_t native_aes_raw_key_uses = 0;
volatile uint64_t native_aes_bytes = 0, native_aes_ticks = 0;
// Lock-free unsupported-selector telemetry (reset after start-up KAT so only live post-boot requests appear):
// - ring: chronological log of the last 16 refused selectors (write cursor: native_aes_unsupported_ring_head).
// - hist: per-selector deduplicated counts for up to 16 distinct refused selectors (+ overflow count).
// - probe: unsupported selectors queried via isKeySupported() even if performAES() is never invoked.
volatile uint32_t native_aes_unsupported_ring[kNativeAesUnsupportedRingSize] = {};
volatile uint32_t native_aes_unsupported_ring_head = 0;
volatile uint32_t native_aes_unsupported_hist_selector[kNativeAesUnsupportedHistBuckets] = {};
volatile uint32_t native_aes_unsupported_hist_count[kNativeAesUnsupportedHistBuckets] = {};
volatile uint32_t native_aes_unsupported_hist_overflow = 0;
volatile uint32_t native_aes_probe_unsupported_count = 0;
volatile uint32_t native_aes_last_probe_unsupported_selector = 0;

size_t native_aes_format_diag(char *buf, size_t cap, uint32_t vmmHideHits, const char *vmmHide);
}

// Per-device UID0-parented selectors verified from 24B156 AppleS8000AES specialKeyTable (parent 2000):
//   0x899 (2201): FairPlayIOKit local state wrapping (/private/var/db/adi, /private/var/db/fpsd)
//   0x89c (2204): FairPlayIOKit secondary UID0-derived local key (entry [1], parent 2000)
//   0x8a4 (2212): AppleImage4/Image4 boot nonce entangling
// On Apple hardware all three descend from per-device UID0 (unknown to Apple servers); this board has no
// Apple UID key, so domain-separated SHA-256 keys are derived from /chosen/unique-chip-id
// (NativeAESSoftwareKeysOnly = true). Hardware FairPlay descrambler selectors (0xbb8/3000, 0xc1c/3100,
// 0xc1e/3102 — also refused by stock IOCryptoAcceleratorFamily when kern.hv_vmm_present != 0), GID1
// (0x8a1, parent 1001), and raw hardware keys (1000/1001/2000/2001) stay unsupported and are recorded.
enum : uint32_t {
  kFairPlayLocalKeySelector = 0x899,
  kFairPlaySecondaryKeySelector = 0x89c,
  kNonceEntangleSelector = 0x8a4,
};
static const char kFairPlayKeyLabel[] = "UniXNU software AES key 0x899";
static const char kFairPlay89cKeyLabel[] = "UniXNU software AES key 0x89c";
static const char kNonceKeyLabel[] = "UniXNU software AES key 0x8a4";

struct DerivedKeySpec {
  uint32_t selector;
  const char *label;
  size_t labelBytes;
  volatile uint32_t *counter;
};
static const DerivedKeySpec kDerivedKeys[] = {
  {kFairPlayLocalKeySelector, kFairPlayKeyLabel, sizeof(kFairPlayKeyLabel), &native_aes_fairplay_key_uses},
  {kFairPlaySecondaryKeySelector, kFairPlay89cKeyLabel, sizeof(kFairPlay89cKeyLabel), &native_aes_fairplay_89c_uses},
  {kNonceEntangleSelector, kNonceKeyLabel, sizeof(kNonceKeyLabel), &native_aes_nonce_key_uses},
};

static NATIVE_AES_MINSIZE const DerivedKeySpec *findDerivedKey(uint32_t selector)
{
  for (const auto &spec : kDerivedKeys) {
    if (spec.selector == selector) return &spec;
  }
  return nullptr;
}

struct StackScrubber {
  void *ptr;
  size_t len;
  ~StackScrubber() { cc_clear(len, ptr); }
};

struct BufferScrubber {
  unsigned char *ptr;
  ~BufferScrubber() {
    if (ptr) {
      cc_clear(4096, ptr);
      IOFree(ptr, 4096);
    }
  }
};

struct PreparedDescriptor {
  IOMemoryDescriptor *desc;
  ~PreparedDescriptor() {
    if (desc) desc->complete();
  }
};

// When out == nullptr, probes whether a non-zero /chosen/unique-chip-id is present.
static NATIVE_AES_COLD bool derivedDeviceKey(const char *label, size_t labelBytes, IOAESKeyData *out)
{
  uint64_t chip = 0;
  if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
    OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
    if (id && id->getLength() >= sizeof(chip)) memcpy(&chip, id->getBytesNoCopy(), sizeof(chip));
    chosen->release();
  }
  if (!chip) return false;
  if (!out) return true;
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256_CTX context;
  SHA256_Init(&context);
  SHA256_Update(&context, label, labelBytes);
  SHA256_Update(&context, &chip, sizeof(chip));
  SHA256_Final(digest, &context);
  memset(out, 0, sizeof(*out));
  out->bits = 128;
  memcpy(out->bytes, digest, 16);
  cc_clear(sizeof(digest), digest);
  cc_clear(sizeof(context), &context);
  cc_clear(sizeof(chip), &chip);
  return true;
}

static NATIVE_AES_COLD void recordUnsupportedSelector(uint32_t selector)
{
  __atomic_store_n(&native_aes_last_unsupported_selector, selector, __ATOMIC_RELAXED);
  const uint32_t slot = __atomic_fetch_add(&native_aes_unsupported_ring_head, 1, __ATOMIC_RELAXED) &
                        (kNativeAesUnsupportedRingSize - 1);
  __atomic_store_n(&native_aes_unsupported_ring[slot], selector, __ATOMIC_RELAXED);
  for (uint32_t i = 0; i < kNativeAesUnsupportedHistBuckets; ++i) {
    uint32_t cur = __atomic_load_n(&native_aes_unsupported_hist_selector[i], __ATOMIC_ACQUIRE);
    if (cur == 0) {
      __atomic_compare_exchange_n(&native_aes_unsupported_hist_selector[i], &cur, selector,
                                  false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    if (cur == 0 || cur == selector) {
      __atomic_fetch_add(&native_aes_unsupported_hist_count[i], 1, __ATOMIC_RELAXED);
      return;
    }
  }
  __atomic_fetch_add(&native_aes_unsupported_hist_overflow, 1, __ATOMIC_RELAXED);
}

static NATIVE_AES_COLD void resetPostKatTelemetry()
{
  __atomic_store_n(&native_aes_completed, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&native_aes_raw_key_uses, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&native_aes_bytes, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&native_aes_ticks, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&native_aes_unsupported_key, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&native_aes_last_unsupported_selector, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&native_aes_unsupported_ring_head, 0, __ATOMIC_RELAXED);
  for (uint32_t i = 0; i < kNativeAesUnsupportedRingSize; ++i) {
    __atomic_store_n(&native_aes_unsupported_ring[i], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&native_aes_unsupported_hist_selector[i], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&native_aes_unsupported_hist_count[i], 0, __ATOMIC_RELAXED);
  }
  __atomic_store_n(&native_aes_unsupported_hist_overflow, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&native_aes_probe_unsupported_count, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&native_aes_last_probe_unsupported_selector, 0, __ATOMIC_RELAXED);
}

static NATIVE_AES_COLD size_t clampAppend(size_t cap, size_t off, int n)
{
  if (n <= 0 || off >= cap) return off;
  size_t add = static_cast<size_t>(n);
  return add < cap - off ? off + add : cap - 1;
}

extern "C" NATIVE_AES_COLD size_t native_aes_format_diag(char *buf, size_t cap,
                                                         uint32_t vmmHideHits, const char *vmmHide)
{
  if (!buf || cap == 0) return 0;
  static const struct { const char *fmt; volatile uint32_t *ptr; } kFields[] = {
    {"aes_registered=%u ", &native_aes_registered},
    {"completed=%u ", &native_aes_completed},
    {"raw_uses=%u ", &native_aes_raw_key_uses},
    {"fairplay_0x899_uses=%u ", &native_aes_fairplay_key_uses},
    {"fairplay_0x89c_uses=%u ", &native_aes_fairplay_89c_uses},
    {"nonce_0x8a4_uses=%u ", &native_aes_nonce_key_uses},
    {"unsupported_uses=%u ", &native_aes_unsupported_key},
    {"last_unsupported_selector=0x%x ", &native_aes_last_unsupported_selector},
    {"hist_overflow=%u ", &native_aes_unsupported_hist_overflow},
    {"probe_unsupported=%u ", &native_aes_probe_unsupported_count},
    {"last_probe_selector=0x%x ", &native_aes_last_probe_unsupported_selector},
  };
  size_t off = 0;
  for (const auto &f : kFields) {
    off = clampAppend(cap, off, snprintf(buf + off, cap - off, f.fmt,
                                         __atomic_load_n(f.ptr, __ATOMIC_RELAXED)));
  }
  off = clampAppend(cap, off, snprintf(buf + off, cap - off, "unsupported_hist="));
  bool any = false;
  for (uint32_t i = 0; i < kNativeAesUnsupportedHistBuckets; ++i) {
    uint32_t sel = __atomic_load_n(&native_aes_unsupported_hist_selector[i], __ATOMIC_ACQUIRE);
    uint32_t cnt = __atomic_load_n(&native_aes_unsupported_hist_count[i], __ATOMIC_RELAXED);
    if (sel && cnt) {
      off = clampAppend(cap, off, snprintf(buf + off, cap - off, "%s0x%x:%u", any ? "," : "", sel, cnt));
      any = true;
    }
  }
  return clampAppend(cap, off, snprintf(buf + off, cap - off, "%s vmm_hide_hits=%u vmm_hide=%s\n",
                                        any ? "" : "none", vmmHideHits,
                                        (vmmHide && vmmHide[0]) ? vmmHide : "none"));
}

class NativeAES final : public IOAESAccelerator {
  OSDeclareDefaultStructors(NativeAES)
public:
  bool start(IOService *) override;
  IOWorkLoop *getWorkLoop() const override { return IOService::getWorkLoop(); }
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d) override {
    return IOService::callPlatformFunction(name, wait, a, b, c, d);
  }
  const char *getAlgorithmName() override { return "AES-CBC"; }
  bool isKeySupported(unsigned selector) override {
    const uint32_t masked = selector & 0x7fffffffu;
    if (masked == 0) return true;
    if ((selector & 0x80000000u) == 0 && findDerivedKey(selector) &&
        derivedDeviceKey(nullptr, 0, nullptr)) {
      return true;
    }
    __atomic_store_n(&native_aes_last_probe_unsupported_selector, selector, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_aes_probe_unsupported_count, 1, __ATOMIC_RELAXED);
    return false;
  }
  unsigned getSupportedOptions() override { return 1; }
  IOReturn performAES(void *, void *, task_t, unsigned long long, IOAESIV *,
                     IOAESOperation, IOAESKeyData *, IOAESCompletion, void *) override;
  IOReturn performAES(IOMemoryDescriptor *, IOMemoryDescriptor *, unsigned long long,
                     IOAESIV *, IOAESOperation, IOAESKeyData *, unsigned long long,
                     unsigned long long, IOAESCompletion, void *) override;
};
OSDefineMetaClassAndStructors(NativeAES, IOAESAccelerator)

union AESKeySchedule {
  aes_encrypt_ctx encrypt;
  aes_decrypt_ctx decrypt;
};

static NATIVE_AES_MINSIZE int initKeySchedule(const IOAESKeyData &key, IOAESOperation operation,
                                              AESKeySchedule *schedule)
{
  if (operation == IOAESDecrypt) {
    return aes_decrypt_key(key.bytes, static_cast<int>(key.bits / 8), &schedule->decrypt);
  }
  return aes_encrypt_key(key.bytes, static_cast<int>(key.bits / 8), &schedule->encrypt);
}

// No padding, hidden device keys, or change to the registered corecrypto modes.
static NATIVE_AES_MINSIZE int cbcBlocks(const unsigned char *input, unsigned char *output, size_t bytes,
                                        unsigned char iv[16], AESKeySchedule *schedule, IOAESOperation operation)
{
  unsigned char nextIV[16];
  int result;
  if (operation == IOAESDecrypt) {
    memcpy(nextIV, input + bytes - 16, 16);
    result = aes_decrypt_cbc(input, iv, static_cast<unsigned>(bytes / 16), output, &schedule->decrypt);
  } else {
    result = aes_encrypt_cbc(input, iv, static_cast<unsigned>(bytes / 16), output, &schedule->encrypt);
    if (!result) memcpy(nextIV, output + bytes - 16, 16);
  }
  if (!result) memcpy(iv, nextIV, 16);
  cc_clear(sizeof(nextIV), nextIV);
  return result;
}

static const unsigned char kKatIV[16] = {
  0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f};

static NATIVE_AES_COLD bool katPtrCheck(NativeAES *provider, const unsigned char *in, unsigned char *out,
                                        size_t len, IOAESIV *iv, const IOAESKeyData *key,
                                        IOAESOperation op, const unsigned char *exp)
{
  memcpy(iv->bytes, kKatIV, 16);
  return !provider->performAES(const_cast<unsigned char *>(in), out, kernel_task, len,
                               iv, op, const_cast<IOAESKeyData *>(key), nullptr, nullptr) &&
         !memcmp(out, exp, len);
}

// NIST SP800-38A F.2.1/F.2.2 (128/192/256-bit CBC, split/in-place decrypt, IOMD offsets, callback, rejection).
static NATIVE_AES_COLD bool knownAnswerTest(NativeAES *provider)
{
  static const unsigned char input[64] = {
    0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
    0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
    0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11,0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,
    0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10};
  static const unsigned char expected[64] = {
    0x76,0x49,0xab,0xac,0x81,0x19,0xb2,0x46,0xce,0xe9,0x8e,0x9b,0x12,0xe9,0x19,0x7d,
    0x50,0x86,0xcb,0x9b,0x50,0x72,0x19,0xee,0x95,0xdb,0x11,0x3a,0x91,0x76,0x78,0xb2,
    0x73,0xbe,0xd6,0xb8,0xe3,0xc1,0x74,0x3b,0x71,0x16,0xe6,0x9e,0x22,0x22,0x95,0x16,
    0x3f,0xf1,0xca,0xa1,0x68,0x1f,0xac,0x09,0x12,0x0e,0xca,0x30,0x75,0x86,0xe1,0xa7};
  static const IOAESKeyData kKatKey128 = {128, {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
                                                0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c}, 0};
  static const IOAESKeyData wideKeys[2] = {
    {192, {0x8e,0x73,0xb0,0xf7,0xda,0x0e,0x64,0x52,0xc8,0x10,0xf3,0x2b,0x80,0x90,0x79,0xe5,
           0x62,0xf8,0xea,0xd2,0x52,0x2c,0x6b,0x7b}, 0},
    {256, {0x60,0x3d,0xeb,0x10,0x15,0xca,0x71,0xbe,0x2b,0x73,0xae,0xf0,0x85,0x7d,0x77,0x81,
           0x1f,0x35,0x2c,0x07,0x3b,0x61,0x08,0xd7,0x2d,0x98,0x10,0xa3,0x09,0x14,0xdf,0xf4}, 0}};
  static const unsigned char wideExpected[2][16] = {
    {0x4f,0x02,0x1d,0xb2,0x43,0xbc,0x63,0x3d,0x71,0x78,0x18,0x3a,0x9f,0xa0,0x71,0xe8},
    {0xf5,0x8c,0x4c,0x04,0xd6,0xe5,0xf1,0xba,0x77,0x9e,0xab,0xfb,0x5f,0x7b,0xfb,0xd6}};
  IOAESKeyData key = kKatKey128;
  IOAESIV publicIV;
  unsigned char output[64];
  bool result = katPtrCheck(provider, input, output, 64, &publicIV, &key, IOAESEncrypt, expected) &&
                !memcmp(publicIV.bytes, expected + 48, 16);
  memcpy(publicIV.bytes, kKatIV, 16);
  result = result &&
           !provider->performAES(output, output, kernel_task, 16, &publicIV, IOAESDecrypt, &key, nullptr, nullptr) &&
           !provider->performAES(output + 16, output + 16, kernel_task, 48, &publicIV, IOAESDecrypt, &key, nullptr, nullptr) &&
           !memcmp(output, input, 64) && !memcmp(publicIV.bytes, expected + 48, 16);
  for (unsigned n = 0; n < 2; ++n) {
    result = result &&
             katPtrCheck(provider, input, output, 16, &publicIV, &wideKeys[n], IOAESEncrypt, wideExpected[n]) &&
             katPtrCheck(provider, output, output, 16, &publicIV, &wideKeys[n], IOAESDecrypt, input);
  }
  IOBufferMemoryDescriptor *source = IOBufferMemoryDescriptor::withCapacity(128, kIODirectionInOut);
  IOBufferMemoryDescriptor *destination = IOBufferMemoryDescriptor::withCapacity(128, kIODirectionInOut);
  memcpy(publicIV.bytes, kKatIV, 16);
  struct Completion { unsigned count; int status; } completion = {};
  auto callback = [](void *argument, int status) {
    Completion *state = static_cast<Completion *>(argument);
    state->count++;
    state->status = status;
  };
  bool interface = source && destination && source->writeBytes(16, input, 64) == 64 &&
    !provider->performAES(source, destination, 64, &publicIV, IOAESEncrypt, &key, 16, 32, callback, &completion) &&
    destination->readBytes(32, output, 64) == 64 && !memcmp(output, expected, 64) &&
    !memcmp(publicIV.bytes, expected + 48, 16) && completion.count == 1 && completion.status == 0;
  key.selector = 2001; // Original hardware-key selector, deliberately unsupported.
  interface = interface && provider->performAES(source, destination, 64, &publicIV,
    IOAESEncrypt, &key, 16, 32, callback, &completion) == kIOReturnUnsupported && completion.count == 1 &&
    destination->readBytes(32, output, 64) == 64 && !memcmp(output, expected, 64) &&
    !memcmp(publicIV.bytes, expected + 48, 16) && !provider->isKeySupported(key.selector);
  key.selector = 0;
  interface = interface && provider->performAES(source, destination, 64, &publicIV,
    IOAESEncrypt, &key, 16, 80, callback, &completion) == kIOReturnBadArgument && completion.count == 1;
  native_aes_interface_status = interface ? 1 : 2;
  if (source) source->release();
  if (destination) destination->release();
  cc_clear(sizeof(key), &key);
  cc_clear(sizeof(output), output);
  return result && interface;
}

bool NativeAES::start(IOService *provider)
{
  if (!g_crypto_funcs || !g_crypto_funcs->ccaes_cbc_encrypt || !g_crypto_funcs->ccaes_cbc_decrypt ||
      !IOService::start(provider)) return false;
  native_aes_kat_status = knownAnswerTest(this) ? 1 : 2;
  if (native_aes_kat_status != 1) return false;
  resetPostKatTelemetry();
  setProperty("NativeAESSoftwareKeysOnly", true);
  native_aes_registered = 1;
  registerService();
  return true;
}

IOReturn NativeAES::performAES(IOMemoryDescriptor *input, IOMemoryDescriptor *output,
                               unsigned long long bytes, IOAESIV *iv, IOAESOperation operation,
                               IOAESKeyData *key, unsigned long long inputOffset,
                               unsigned long long outputOffset, IOAESCompletion callback, void *refcon)
{
  if (!input || !output || !key || !bytes || (bytes & 15)) return kIOReturnBadArgument;
  const uint32_t rawSelector = key->selector;
  const uint32_t selector = rawSelector & 0x7fffffffu;
  const bool isRawKey = (selector == 0);
  if (isRawKey && key->bits != 128 && key->bits != 192 && key->bits != 256) return kIOReturnBadArgument;
  IOAESKeyData derived = {};
  StackScrubber derivedScrubber{&derived, sizeof(derived)};
  bool resolved = isRawKey;
  if (!isRawKey && (rawSelector & 0x80000000u) == 0 && (key->bits == 0 || key->bits == 128)) {
    if (const DerivedKeySpec *spec = findDerivedKey(selector)) {
      if (derivedDeviceKey(spec->label, spec->labelBytes, &derived)) {
        __atomic_fetch_add(spec->counter, 1, __ATOMIC_RELAXED);
        key = &derived;
        resolved = true;
      }
    }
  }
  if (!resolved || (operation != IOAESEncrypt && operation != IOAESDecrypt)) {
    if (!resolved) recordUnsupportedSelector(rawSelector);
    __atomic_fetch_add(&native_aes_unsupported_key, 1, __ATOMIC_RELAXED);
    return kIOReturnUnsupported;
  }
  const unsigned long long inLen = input->getLength();
  const unsigned long long outLen = output->getLength();
  if (inputOffset > inLen || bytes > inLen - inputOffset ||
      outputOffset > outLen || bytes > outLen - outputOffset) return kIOReturnBadArgument;
  const uint64_t entered = mach_absolute_time();
  IOReturn result = kIOReturnNoMemory;
  bool prepared = false;
  {
    BufferScrubber buffer{static_cast<unsigned char *>(IOMalloc(4096))};
    PreparedDescriptor preparedInput{nullptr};
    PreparedDescriptor preparedOutput{nullptr};
    if (buffer.ptr && (result = input->prepare()) == kIOReturnSuccess) {
      preparedInput.desc = input;
      if ((result = output->prepare()) == kIOReturnSuccess) {
        preparedOutput.desc = output;
        prepared = true;
        AESKeySchedule schedule = {};
        StackScrubber scheduleScrubber{&schedule, sizeof(schedule)};
        unsigned char chaining[16] = {};
        StackScrubber chainingScrubber{chaining, sizeof(chaining)};
        if (iv) memcpy(chaining, iv->bytes, 16);
        if (initKeySchedule(*key, operation, &schedule)) {
          result = kIOReturnIOError;
        } else {
          for (unsigned long long done = 0; done < bytes; ) {
            size_t count = static_cast<size_t>(bytes - done > 4096 ? 4096 : bytes - done);
            if (input->readBytes(inputOffset + done, buffer.ptr, count) != count ||
                cbcBlocks(buffer.ptr, buffer.ptr, count, chaining, &schedule, operation) ||
                output->writeBytes(outputOffset + done, buffer.ptr, count) != count) {
              result = kIOReturnIOError;
              break;
            }
            done += count;
          }
        }
        if (!result) {
          if (iv) memcpy(iv->bytes, chaining, 16);
          __atomic_fetch_add(&native_aes_completed, 1, __ATOMIC_RELAXED);
          if (isRawKey) __atomic_fetch_add(&native_aes_raw_key_uses, 1, __ATOMIC_RELAXED);
          __atomic_fetch_add(&native_aes_bytes, bytes, __ATOMIC_RELAXED);
          __atomic_fetch_add(&native_aes_ticks, mach_absolute_time() - entered, __ATOMIC_RELAXED);
        }
      }
    }
  }
  if (prepared && callback) {
    callback(refcon, result);
    return kIOReturnSuccess;
  }
  return result;
}

IOReturn NativeAES::performAES(void *input, void *output, task_t task, unsigned long long bytes,
                               IOAESIV *iv, IOAESOperation operation, IOAESKeyData *key,
                               IOAESCompletion callback, void *refcon)
{
  if (!task || !input || !output || !bytes) return kIOReturnBadArgument;
  IOMemoryDescriptor *source = IOMemoryDescriptor::withAddressRange(
      reinterpret_cast<mach_vm_address_t>(input), bytes, kIODirectionOut, task);
  IOMemoryDescriptor *destination = IOMemoryDescriptor::withAddressRange(
      reinterpret_cast<mach_vm_address_t>(output), bytes, kIODirectionIn, task);
  IOReturn result = kIOReturnNoMemory;
  if (source && destination) {
    result = performAES(source, destination, bytes, iv, operation, key, 0, 0, callback, refcon);
  }
  if (source) source->release();
  if (destination) destination->release();
  return result;
}

#if defined(__clang__) && defined(KERNEL) && defined(__arm64__)
#pragma clang attribute pop
#pragma clang attribute pop
#endif
