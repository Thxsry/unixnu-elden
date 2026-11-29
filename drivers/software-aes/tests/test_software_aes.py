#!/usr/bin/env python3
"""Host ASan+UBSan unit tests for SoftwareAES (upstream parity + RAII scrub + telemetry)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

AES_DIR = Path(__file__).resolve().parents[1]

HARNESS_HEADERS = {
    'IOKit/IOService.h': r'''#pragma once
#include <cstddef>
#include <cstdint>

using IOReturn = int;
using IOOptionBits = unsigned;
using task_t = void *;
using mach_vm_address_t = uintptr_t;

constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnNoMemory = -536870211;
constexpr IOReturn kIOReturnBadArgument = -536870206;
constexpr IOReturn kIOReturnUnsupported = -536870201;
constexpr IOReturn kIOReturnIOError = -536870186;

class OSSymbol;
class OSObject {
public:
  virtual ~OSObject() = default;
  virtual void release() { delete this; }
};

#define OSDeclareDefaultStructors(cls)
#define OSDefineMetaClassAndStructors(cls, super)
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)

class OSData : public OSObject {
  const uint8_t *ptr_;
  size_t len_;
public:
  OSData(const void *p, size_t n) : ptr_(static_cast<const uint8_t *>(p)), len_(n) {}
  size_t getLength() const { return len_; }
  const void *getBytesNoCopy() const { return ptr_; }
};

class IORegistryPlane {};
extern const IORegistryPlane *gIODTPlane;

class IORegistryEntry : public OSObject {
public:
  static IORegistryEntry *fromPath(const char *path, const IORegistryPlane *plane = nullptr);
  virtual OSObject *getProperty(const char *key) const;
};

class IOWorkLoop;
class alignas(8) IOService : public IORegistryEntry {
public:
  bool started = false;
  bool registered = false;
  bool softwareKeysOnly = false;
private:
  uint8_t pad_[0x88 - sizeof(IORegistryEntry) - 8]{};
public:
  virtual bool start(IOService *) { started = true; return true; }
  virtual IOWorkLoop *getWorkLoop() const { return nullptr; }
  virtual IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
  void setProperty(const char *key, bool val);
  void registerService() { registered = true; }
};
''',
    'IOKit/IOMemoryDescriptor.h': r'''#pragma once
#include <IOKit/IOService.h>
#include <algorithm>
#include <cstring>
#include <vector>

enum IODirection : int { kIODirectionNone = 0, kIODirectionIn = 1, kIODirectionOut = 2, kIODirectionInOut = 3 };

extern IOReturn gInjectPrepareFailCount;
extern int gPrepareCountdown;
extern bool gInjectReadShort;
extern bool gInjectWriteShort;
extern int gActivePrepares;

class IOMemoryDescriptor : public OSObject {
protected:
  uint8_t *external_ = nullptr;
  std::vector<uint8_t> owned_;
  size_t length_ = 0;
  bool prepared_ = false;
public:
  static IOMemoryDescriptor *withAddressRange(mach_vm_address_t addr, size_t len, int, task_t) {
    auto *d = new IOMemoryDescriptor();
    d->external_ = reinterpret_cast<uint8_t *>(addr);
    d->length_ = len;
    return d;
  }
  size_t getLength() const { return length_; }
  IOReturn prepare() {
    if (gPrepareCountdown > 0) {
      --gPrepareCountdown;
      if (gPrepareCountdown == 0) return kIOReturnIOError;
    }
    prepared_ = true;
    ++gActivePrepares;
    return kIOReturnSuccess;
  }
  void complete() {
    if (prepared_) {
      prepared_ = false;
      --gActivePrepares;
    }
  }
  size_t readBytes(size_t offset, void *dst, size_t count) {
    if (gInjectReadShort) return count > 0 ? count - 1 : 0;
    if (offset > length_) return 0;
    size_t n = std::min(count, length_ - offset);
    const uint8_t *base = external_ ? external_ : owned_.data();
    if (n) std::memcpy(dst, base + offset, n);
    return n;
  }
  size_t writeBytes(size_t offset, const void *src, size_t count) {
    if (gInjectWriteShort) return count > 0 ? count - 1 : 0;
    if (offset > length_) return 0;
    size_t n = std::min(count, length_ - offset);
    uint8_t *base = external_ ? external_ : owned_.data();
    if (n) std::memcpy(base + offset, src, n);
    return n;
  }
};
''',
    'IOKit/IOBufferMemoryDescriptor.h': r'''#pragma once
#include <IOKit/IOMemoryDescriptor.h>

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
  static IOBufferMemoryDescriptor *withCapacity(size_t cap, int) {
    auto *d = new IOBufferMemoryDescriptor();
    d->owned_.assign(cap, 0);
    d->length_ = cap;
    return d;
  }
};
''',
    'IOKit/IOLib.h': r'''#pragma once
#include <cstdlib>
#include <cstdint>

extern bool gInjectMallocFail;
extern size_t gLiveAllocs;
inline void *IOMalloc(size_t n) {
  if (gInjectMallocFail) return nullptr;
  void *p = std::malloc(n);
  if (p) ++gLiveAllocs;
  return p;
}
inline void IOFree(void *p, size_t) {
  if (p) {
    --gLiveAllocs;
    std::free(p);
  }
}
inline uint64_t mach_absolute_time() { static uint64_t t = 100; t += 25; return t; }
''',
    'IOKit/IODeviceTreeSupport.h': r'''#pragma once
#include <IOKit/IOService.h>
''',
    'kern/task.h': r'''#pragma once
#include <IOKit/IOService.h>
extern task_t kernel_task;
''',
    'corecrypto/cc.h': r'''#pragma once
#include <cstddef>
extern size_t gCcClearLastLen;
extern size_t gCcClearKeyDataCount;
extern size_t gCcClearBufferCount;
extern size_t gCcClearScheduleCount;
extern size_t gCcClearIvCount;
inline void cc_clear(size_t len, void *dst) {
  gCcClearLastLen = len;
  if (len == 40) ++gCcClearKeyDataCount;
  if (len == 4096) ++gCcClearBufferCount;
  if (len == 244) ++gCcClearScheduleCount;
  if (len == 16) ++gCcClearIvCount;
  volatile unsigned char *p = static_cast<volatile unsigned char *>(dst);
  while (len--) *p++ = 0;
}
''',
    'libkern/crypto/crypto_internal.h': r'''#pragma once
struct crypto_functions {
  void *ccaes_cbc_encrypt;
  void *ccaes_cbc_decrypt;
};
extern const crypto_functions *g_crypto_funcs;
''',
    'libkern/crypto/aes.h': r'''#pragma once
#include <cstdint>
struct aes_encrypt_ctx { uint32_t rk[60]; int nr; };
struct aes_decrypt_ctx { uint32_t rk[60]; int nr; };
extern size_t gKeyExpandCalls;
int aes_encrypt_key(const unsigned char *key, int key_len, aes_encrypt_ctx *ctx);
int aes_decrypt_key(const unsigned char *key, int key_len, aes_decrypt_ctx *ctx);
int aes_encrypt_cbc(const unsigned char *in, const unsigned char *iv, unsigned num_blk,
                    unsigned char *out, const aes_encrypt_ctx *ctx);
int aes_decrypt_cbc(const unsigned char *in, const unsigned char *iv, unsigned num_blk,
                    unsigned char *out, const aes_decrypt_ctx *ctx);
''',
    'libkern/crypto/sha2.h': r'''#pragma once
#include <cstddef>
#include <cstdint>
constexpr size_t SHA256_DIGEST_LENGTH = 32;
struct SHA256_CTX {
  uint32_t state[8];
  uint64_t bitcount;
  uint8_t buffer[64];
};
void SHA256_Init(SHA256_CTX *ctx);
void SHA256_Update(SHA256_CTX *ctx, const void *data, size_t len);
void SHA256_Final(unsigned char digest[SHA256_DIGEST_LENGTH], SHA256_CTX *ctx);
''',
}

HARNESS_MAIN = r'''
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "NativeAES.cpp"

size_t gCcClearLastLen = 0;
size_t gCcClearKeyDataCount = 0;
size_t gCcClearBufferCount = 0;
size_t gCcClearScheduleCount = 0;
size_t gCcClearIvCount = 0;
size_t gKeyExpandCalls = 0;
bool gInjectMallocFail = false;
size_t gLiveAllocs = 0;
IOReturn gInjectPrepareFailCount = 0;
int gPrepareCountdown = 0;
bool gInjectReadShort = false;
bool gInjectWriteShort = false;
int gActivePrepares = 0;

static_assert(sizeof(IOAESKeyData) == 40, "IOAESKeyData size matches cc_clear probe");
static_assert(sizeof(AESKeySchedule) == 244, "AESKeySchedule size matches cc_clear probe");

static int dummy_cbc_fn = 1;
static const crypto_functions kCryptoFuncs = { &dummy_cbc_fn, &dummy_cbc_fn };
const crypto_functions *g_crypto_funcs = &kCryptoFuncs;
const IORegistryPlane *gIODTPlane = reinterpret_cast<const IORegistryPlane *>(1);
static int dummy_kernel_task = 1;
task_t kernel_task = &dummy_kernel_task;

static std::vector<uint8_t> gChipIdBytes;
static bool gChosenPresent = true;

IORegistryEntry *IORegistryEntry::fromPath(const char *path, const IORegistryPlane *) {
  if (!gChosenPresent || std::strcmp(path, "/chosen") != 0) return nullptr;
  return new IORegistryEntry();
}

OSObject *IORegistryEntry::getProperty(const char *key) const {
  if (std::strcmp(key, "unique-chip-id") != 0 || gChipIdBytes.empty()) return nullptr;
  return new OSData(gChipIdBytes.data(), gChipIdBytes.size());
}

void IOService::setProperty(const char *key, bool val) {
  if (std::strcmp(key, "NativeAESSoftwareKeysOnly") == 0) softwareKeysOnly = val;
}

#if defined(NATIVE_AES_DARWIN26) && NATIVE_AES_DARWIN26
const char *IOCryptoAccelerator::getAlgorithmName() { return "AES"; }
#endif
bool IOAESAccelerator::start(IOService *p) { return IOService::start(p); }
IOWorkLoop *IOAESAccelerator::getWorkLoop() const { return nullptr; }
IOReturn IOAESAccelerator::callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
const char *IOAESAccelerator::getAlgorithmName() { return "AES"; }
IOReturn IOAESAccelerator::performAES(void *, void *, task_t, unsigned long long, IOAESIV *, IOAESOperation, IOAESKeyData *, IOAESCompletion, void *) { return kIOReturnUnsupported; }
IOReturn IOAESAccelerator::performAES(IOMemoryDescriptor *, IOMemoryDescriptor *, unsigned long long, IOAESIV *, IOAESOperation, IOAESKeyData *, unsigned long long, unsigned long long, IOAESCompletion, void *) { return kIOReturnUnsupported; }
bool IOAESAccelerator::isKeySupported(unsigned) { return false; }
unsigned IOAESAccelerator::getSupportedOptions() { return 0; }
IOReturn IOAESAccelerator::performAESQuantum(IOAESAcceleratorCommand *) { return kIOReturnUnsupported; }
void IOAESAccelerator::completeAESQuantum(IOAESAcceleratorCommand *) {}
IOReturn IOAESAccelerator::performImmediateAES(IOAESAcceleratorCommand *) { return kIOReturnUnsupported; }
void IOAESAccelerator::disableHardwareKey(unsigned) {}
void IOAESAccelerator::createSpecialKeys() {}
IOReturn IOAESAccelerator::_queueLocked(IOAESAcceleratorCommand *) { return kIOReturnUnsupported; }
void IOAESAccelerator::_startCommand() {}
void IOAESAccelerator::_completeAES(IOAESAcceleratorCommand *) {}

int aes_encrypt_key(const unsigned char *key, int key_len, aes_encrypt_ctx *ctx) {
  ++gKeyExpandCalls;
  if (key_len != 16 && key_len != 24 && key_len != 32) return -1;
  std::memset(ctx, 0, sizeof(*ctx));
  std::memcpy(ctx->rk, key, static_cast<size_t>(key_len));
  ctx->nr = key_len;
  return 0;
}
int aes_decrypt_key(const unsigned char *key, int key_len, aes_decrypt_ctx *ctx) {
  ++gKeyExpandCalls;
  if (key_len != 16 && key_len != 24 && key_len != 32) return -1;
  std::memset(ctx, 0, sizeof(*ctx));
  std::memcpy(ctx->rk, key, static_cast<size_t>(key_len));
  ctx->nr = key_len;
  return 0;
}
int aes_encrypt_cbc(const unsigned char *in, const unsigned char *iv, unsigned num_blk,
                    unsigned char *out, const aes_encrypt_ctx *ctx) {
  size_t moved = 0;
  CCCryptorStatus st = CCCrypt(kCCEncrypt, kCCAlgorithmAES, 0, ctx->rk, static_cast<size_t>(ctx->nr),
                               iv, in, static_cast<size_t>(num_blk) * 16, out, static_cast<size_t>(num_blk) * 16, &moved);
  return st == kCCSuccess && moved == static_cast<size_t>(num_blk) * 16 ? 0 : -1;
}
int aes_decrypt_cbc(const unsigned char *in, const unsigned char *iv, unsigned num_blk,
                    unsigned char *out, const aes_decrypt_ctx *ctx) {
  size_t moved = 0;
  CCCryptorStatus st = CCCrypt(kCCDecrypt, kCCAlgorithmAES, 0, ctx->rk, static_cast<size_t>(ctx->nr),
                               iv, in, static_cast<size_t>(num_blk) * 16, out, static_cast<size_t>(num_blk) * 16, &moved);
  return st == kCCSuccess && moved == static_cast<size_t>(num_blk) * 16 ? 0 : -1;
}

static_assert(sizeof(CC_SHA256_CTX) <= 128, "CC_SHA256 fits");
void SHA256_Init(SHA256_CTX *ctx) { CC_SHA256_Init(reinterpret_cast<CC_SHA256_CTX *>(ctx)); }
void SHA256_Update(SHA256_CTX *ctx, const void *data, size_t len) {
  CC_SHA256_Update(reinterpret_cast<CC_SHA256_CTX *>(ctx), data, static_cast<CC_LONG>(len));
}
void SHA256_Final(unsigned char digest[SHA256_DIGEST_LENGTH], SHA256_CTX *ctx) {
  CC_SHA256_Final(digest, reinterpret_cast<CC_SHA256_CTX *>(ctx));
}

static void setChipU64(uint64_t v) {
  gChosenPresent = true;
  gChipIdBytes.resize(8);
  std::memcpy(gChipIdBytes.data(), &v, 8);
}

static uint32_t findHistCount(uint32_t selector) {
  for (uint32_t i = 0; i < kNativeAesUnsupportedHistBuckets; ++i) {
    if (native_aes_unsupported_hist_selector[i] == selector)
      return native_aes_unsupported_hist_count[i];
  }
  return 0;
}

int main() {
  auto *provider = new NativeAES();
  IOService dummyProvider;
  assert(provider->start(&dummyProvider));
  assert(native_aes_kat_status == 1);
  assert(native_aes_interface_status == 1);
  assert(native_aes_registered == 1);
  assert(provider->softwareKeysOnly);
  assert(std::strcmp(provider->getAlgorithmName(), "AES-CBC") == 0);
  assert(gLiveAllocs == 0 && gActivePrepares == 0);

  // Post-KAT telemetry must be completely clean (no synthetic KAT 2001 pollution)
  assert(native_aes_completed == 0);
  assert(native_aes_raw_key_uses == 0);
  assert(native_aes_unsupported_key == 0);
  assert(native_aes_last_unsupported_selector == 0);
  assert(native_aes_unsupported_ring_head == 0);
  assert(native_aes_unsupported_hist_overflow == 0);
  assert(native_aes_probe_unsupported_count == 0);
  assert(native_aes_last_probe_unsupported_selector == 0);
  for (uint32_t i = 0; i < kNativeAesUnsupportedRingSize; ++i) {
    assert(native_aes_unsupported_ring[i] == 0);
    assert(native_aes_unsupported_hist_selector[i] == 0);
    assert(native_aes_unsupported_hist_count[i] == 0);
  }
  {
    char diag[512] = {};
    size_t n = native_aes_format_diag(diag, sizeof(diag), 7, "SpringBoard,fairplayd.A2");
    assert(n > 0 && n < sizeof(diag));
    assert(std::strstr(diag, "aes_registered=1") != nullptr);
    assert(std::strstr(diag, "unsupported_hist=none") != nullptr);
    assert(std::strstr(diag, "vmm_hide_hits=7") != nullptr);
    assert(std::strstr(diag, "vmm_hide=SpringBoard,fairplayd.A2") != nullptr);
    // Small-buffer truncation safety under ASan
    char tiny[24] = {};
    size_t tn = native_aes_format_diag(tiny, sizeof(tiny), 0, nullptr);
    assert(tn == sizeof(tiny) - 1 && tiny[sizeof(tiny) - 1] == '\0');
  }

  // Selector support matrix without unique-chip-id + probe telemetry check
  assert(provider->isKeySupported(0));
  assert(native_aes_probe_unsupported_count == 0);
  assert(!provider->isKeySupported(0x899));
  assert(native_aes_probe_unsupported_count == 1 && native_aes_last_probe_unsupported_selector == 0x899);
  assert(!provider->isKeySupported(0x8a4));
  assert(native_aes_probe_unsupported_count == 2 && native_aes_last_probe_unsupported_selector == 0x8a4);
  assert(!provider->isKeySupported(0x8a1));
  assert(!provider->isKeySupported(0x89c));
  assert(!provider->isKeySupported(0x89d));
  assert(!provider->isKeySupported(0x8a3));
  assert(!provider->isKeySupported(1000));
  assert(!provider->isKeySupported(1001));
  assert(!provider->isKeySupported(2000));
  assert(!provider->isKeySupported(2001));
  assert(native_aes_probe_unsupported_count == 10 && native_aes_last_probe_unsupported_selector == 2001);

  // Valid chip ID enables 0x899, 0x89c, and 0x8a4; GID, descrambler (0xbb8), and other selectors stay refused
  const uint64_t kChip = 0x1122334455667788ULL;
  setChipU64(kChip);
  assert(provider->isKeySupported(0x899));
  assert(provider->isKeySupported(0x89c));
  assert(provider->isKeySupported(0x8a4));
  assert(!provider->isKeySupported(0x8a1));
  assert(!provider->isKeySupported(0xbb8));
  assert(!provider->isKeySupported(0x89d));
  assert(!provider->isKeySupported(0x8a3));
  assert(!provider->isKeySupported(0x899u | 0x80000000u));

  // Multi-chunk (> 8 KiB = 3 chunks) test verifying single key schedule expansion per performAES()
  std::vector<uint8_t> plain(9024), cipher899(9024), roundtrip(9024), cipher8a4(9024);
  for (size_t i = 0; i < plain.size(); ++i) plain[i] = static_cast<uint8_t>((i * 37 + 11) & 0xff);

  IOAESIV iv = {}, ivOrig = {};
  for (unsigned i = 0; i < 16; ++i) ivOrig.bytes[i] = static_cast<unsigned char>(0xa0 + i);
  iv = ivOrig;

  IOAESKeyData key899 = {};
  key899.bits = 128;
  key899.selector = 0x899;
  uint32_t before899 = native_aes_fairplay_key_uses;
  size_t expandsBefore = gKeyExpandCalls;
  assert(provider->performAES(plain.data(), cipher899.data(), kernel_task, plain.size(),
                              &iv, IOAESEncrypt, &key899, nullptr, nullptr) == kIOReturnSuccess);
  assert(native_aes_fairplay_key_uses == before899 + 1);
  assert(gKeyExpandCalls == expandsBefore + 1); // 1 expansion for 3 chunks (9024 B)!
  assert(std::memcmp(iv.bytes, cipher899.data() + plain.size() - 16, 16) == 0);

  // Exact key formula check for 0x899
  unsigned char expectedDigest899[32];
  {
    CC_SHA256_CTX cctx;
    CC_SHA256_Init(&cctx);
    const char label899[] = "UniXNU software AES key 0x899";
    CC_SHA256_Update(&cctx, label899, sizeof(label899));
    CC_SHA256_Update(&cctx, &kChip, sizeof(kChip));
    CC_SHA256_Final(expectedDigest899, &cctx);
  }
  std::vector<uint8_t> refCipher899(plain.size());
  size_t moved = 0;
  assert(CCCrypt(kCCEncrypt, kCCAlgorithmAES, 0, expectedDigest899, 16, ivOrig.bytes,
                 plain.data(), plain.size(), refCipher899.data(), refCipher899.size(), &moved) == kCCSuccess);
  assert(cipher899 == refCipher899);

  // Decrypt roundtrip with 0x899
  iv = ivOrig;
  assert(provider->performAES(cipher899.data(), roundtrip.data(), kernel_task, plain.size(),
                              &iv, IOAESDecrypt, &key899, nullptr, nullptr) == kIOReturnSuccess);
  assert(roundtrip == plain);
  assert(native_aes_fairplay_key_uses == before899 + 2);

  // 0x89c (UID0-derived secondary FairPlay key) derivation, roundtrip & domain separation
  std::vector<uint8_t> cipher89c(9024);
  IOAESKeyData key89c = {};
  key89c.bits = 128;
  key89c.selector = 0x89c;
  iv = ivOrig;
  uint32_t before89c = native_aes_fairplay_89c_uses;
  assert(provider->performAES(plain.data(), cipher89c.data(), kernel_task, plain.size(),
                              &iv, IOAESEncrypt, &key89c, nullptr, nullptr) == kIOReturnSuccess);
  assert(native_aes_fairplay_89c_uses == before89c + 1);
  assert(cipher89c != cipher899);
  iv = ivOrig;
  assert(provider->performAES(cipher89c.data(), roundtrip.data(), kernel_task, plain.size(),
                              &iv, IOAESDecrypt, &key89c, nullptr, nullptr) == kIOReturnSuccess);
  assert(roundtrip == plain);

  // 0x8a4 derivation & domain separation
  IOAESKeyData key8a4 = {};
  key8a4.bits = 128;
  key8a4.selector = 0x8a4;
  iv = ivOrig;
  uint32_t before8a4 = native_aes_nonce_key_uses;
  assert(provider->performAES(plain.data(), cipher8a4.data(), kernel_task, plain.size(),
                              &iv, IOAESEncrypt, &key8a4, nullptr, nullptr) == kIOReturnSuccess);
  assert(native_aes_nonce_key_uses == before8a4 + 1);
  assert(cipher8a4 != cipher899);
  assert(cipher8a4 != cipher89c);

  // Raw-key (selector == 0) counter test
  IOAESKeyData rawKey = {256, {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
                               17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32}, 0};
  std::vector<uint8_t> rawOut(64);
  uint32_t rawBefore = native_aes_raw_key_uses;
  iv = ivOrig;
  assert(provider->performAES(plain.data(), rawOut.data(), kernel_task, 64,
                              &iv, IOAESEncrypt, &rawKey, nullptr, nullptr) == kIOReturnSuccess);
  assert(native_aes_raw_key_uses == rawBefore + 1);

  // Zero-leak RAII scrubbing on ALL error return paths after deriving 0x899:
  std::vector<uint8_t> untouched(64, 0x5a);
  const std::vector<uint8_t> sentinel(64, 0x5a);
  auto *inDesc = IOMemoryDescriptor::withAddressRange(reinterpret_cast<mach_vm_address_t>(plain.data()), 64, kIODirectionOut, kernel_task);
  auto *outDesc = IOMemoryDescriptor::withAddressRange(reinterpret_cast<mach_vm_address_t>(untouched.data()), 64, kIODirectionIn, kernel_task);

  // (a) Offset overflow -> kIOReturnBadArgument
  size_t keyClears = gCcClearKeyDataCount;
  assert(provider->performAES(inDesc, outDesc, 64, &iv, IOAESEncrypt, &key899, 128, 0, nullptr, nullptr) == kIOReturnBadArgument);
  assert(gCcClearKeyDataCount == keyClears + 1);

  // (b) IOMalloc failure -> kIOReturnNoMemory
  keyClears = gCcClearKeyDataCount;
  gInjectMallocFail = true;
  assert(provider->performAES(inDesc, outDesc, 64, &iv, IOAESEncrypt, &key899, 0, 0, nullptr, nullptr) == kIOReturnNoMemory);
  gInjectMallocFail = false;
  assert(gCcClearKeyDataCount == keyClears + 1 && gLiveAllocs == 0 && gActivePrepares == 0);

  // (c) input->prepare() failure -> kIOReturnIOError, scrubs derived & frees buffer
  keyClears = gCcClearKeyDataCount;
  size_t bufClears = gCcClearBufferCount;
  gPrepareCountdown = 1;
  assert(provider->performAES(inDesc, outDesc, 64, &iv, IOAESEncrypt, &key899, 0, 0, nullptr, nullptr) == kIOReturnIOError);
  assert(gCcClearKeyDataCount == keyClears + 1 && gCcClearBufferCount == bufClears + 1);
  assert(gLiveAllocs == 0 && gActivePrepares == 0);

  // (d) output->prepare() failure -> completes input, frees/scrubs buffer & derived
  keyClears = gCcClearKeyDataCount;
  bufClears = gCcClearBufferCount;
  gPrepareCountdown = 2;
  assert(provider->performAES(inDesc, outDesc, 64, &iv, IOAESEncrypt, &key899, 0, 0, nullptr, nullptr) == kIOReturnIOError);
  assert(gCcClearKeyDataCount == keyClears + 1 && gCcClearBufferCount == bufClears + 1);
  assert(gLiveAllocs == 0 && gActivePrepares == 0);

  // (e) readBytes / writeBytes short -> scrubs schedule, IV, buffer, derived, completes both descriptors
  keyClears = gCcClearKeyDataCount;
  bufClears = gCcClearBufferCount;
  size_t schedClears = gCcClearScheduleCount;
  size_t ivClears = gCcClearIvCount;
  gInjectWriteShort = true;
  assert(provider->performAES(inDesc, outDesc, 64, &iv, IOAESEncrypt, &key899, 0, 0, nullptr, nullptr) == kIOReturnIOError);
  gInjectWriteShort = false;
  assert(gCcClearKeyDataCount == keyClears + 1);
  assert(gCcClearBufferCount == bufClears + 1);
  assert(gCcClearScheduleCount == schedClears + 1);
  assert(gCcClearIvCount >= ivClears + 2); // chaining + nextIV
  assert(gLiveAllocs == 0 && gActivePrepares == 0);

  // (f) Unsupported operation with valid derived selector -> scrubs derived
  keyClears = gCcClearKeyDataCount;
  assert(provider->performAES(inDesc, outDesc, 64, &iv, static_cast<IOAESOperation>(99), &key899, 0, 0, nullptr, nullptr) == kIOReturnUnsupported);
  assert(gCcClearKeyDataCount == keyClears + 1);

  inDesc->release();
  outDesc->release();

  // Telemetry ring, histogram deduplication, ring wrap-around (>16), and histogram overflow (>16 distinct)
  const uint32_t seq[] = {
    0xbb8, 0x89d, 0xbb8, 0x8a1, 0x8a3, 0x89d, 0xbb8, 1000, 1001, 2000, 2001,
    0x839, 0x83a, 0x83b, 0x83c, 0x83d, 0x89b, 0x8a0, 0xc1c, 0xc1e, 0xfa0
  };
  // 21 events, 18 distinct selectors -> 16 in histogram (up to 0xc1c) + 2 overflow (0xc1e, 0xfa0), ring holds last 16!
  IOAESKeyData unsupKey = {};
  unsupKey.bits = 128;
  uint32_t unsupBefore = native_aes_unsupported_key;
  for (uint32_t s : seq) {
    unsupKey.selector = s;
    assert(provider->performAES(plain.data(), untouched.data(), kernel_task, 64,
                                &iv, IOAESEncrypt, &unsupKey, nullptr, nullptr) == kIOReturnUnsupported);
  }
  assert(untouched == sentinel);
  assert(native_aes_unsupported_key == unsupBefore + 21);
  assert(native_aes_last_unsupported_selector == 0xfa0);
  assert(native_aes_unsupported_ring_head == 21);
  assert(findHistCount(0xbb8) == 3);
  assert(findHistCount(0x89d) == 2);
  assert(findHistCount(0x8a1) == 1);
  assert(findHistCount(0x8a3) == 1);
  assert(findHistCount(2001) == 1);
  assert(findHistCount(0xc1c) == 1);
  assert(findHistCount(0xc1e) == 0);
  assert(findHistCount(0xfa0) == 0);
  assert(native_aes_unsupported_hist_overflow == 2);
  // Verify ring slot for the last entry (index 20 % 16 = 4 -> 0xfa0, index 19 % 16 = 3 -> 0xc1e)
  assert(native_aes_unsupported_ring[20 % kNativeAesUnsupportedRingSize] == 0xfa0);
  assert(native_aes_unsupported_ring[19 % kNativeAesUnsupportedRingSize] == 0xc1e);

  // Chip ID missing / zero / short must refuse 0x899 and record it in telemetry
  setChipU64(0);
  assert(!provider->isKeySupported(0x899));
  assert(provider->performAES(plain.data(), untouched.data(), kernel_task, 64,
                              &iv, IOAESEncrypt, &key899, nullptr, nullptr) == kIOReturnUnsupported);
  assert(native_aes_last_unsupported_selector == 0x899);
  assert(native_aes_unsupported_hist_overflow == 3);

  gChipIdBytes.assign(4, 0x11);
  assert(!provider->isKeySupported(0x899));
  gChosenPresent = false;
  assert(!provider->isKeySupported(0x899));

  // Non-128-bit 0x899 refused
  setChipU64(kChip);
  IOAESKeyData wide899 = {};
  wide899.bits = 256;
  wide899.selector = 0x899;
  assert(provider->performAES(plain.data(), untouched.data(), kernel_task, 64,
                              &iv, IOAESEncrypt, &wide899, nullptr, nullptr) == kIOReturnUnsupported);

  // Stock IOAESAccelerator ABI parity checks:
  // (1) iv == nullptr uses all-zero 16-byte IV without writeback
  {
    std::vector<uint8_t> nullIvCipher(64), nullIvPlain(64), refNullIv(64);
    unsigned char zeroIv[16] = {};
    assert(provider->performAES(plain.data(), nullIvCipher.data(), kernel_task, 64,
                                nullptr, IOAESEncrypt, &key899, nullptr, nullptr) == kIOReturnSuccess);
    size_t m2 = 0;
    assert(CCCrypt(kCCEncrypt, kCCAlgorithmAES, 0, expectedDigest899, 16, zeroIv,
                   plain.data(), 64, refNullIv.data(), refNullIv.size(), &m2) == kCCSuccess);
    assert(nullIvCipher == refNullIv);
    assert(provider->performAES(nullIvCipher.data(), nullIvPlain.data(), kernel_task, 64,
                                nullptr, IOAESDecrypt, &key899, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(nullIvPlain.data(), plain.data(), 64) == 0);
  }
  // (2) key->bits == 0 accepted for 0x899/0x89c/0x8a4; bit-31 wrapped flag refused per stock IOCryptoAcceleratorFamily
  {
    IOAESKeyData zeroBits899 = {};
    zeroBits899.bits = 0;
    zeroBits899.selector = 0x899u;
    std::vector<uint8_t> outZB(64);
    iv = ivOrig;
    assert(provider->performAES(plain.data(), outZB.data(), kernel_task, 64,
                                &iv, IOAESEncrypt, &zeroBits899, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(outZB.data(), refCipher899.data(), 64) == 0);

    IOAESKeyData wrapped899 = {};
    wrapped899.bits = 128;
    wrapped899.selector = 0x899u | 0x80000000u;
    assert(provider->performAES(plain.data(), untouched.data(), kernel_task, 64,
                                &iv, IOAESEncrypt, &wrapped899, nullptr, nullptr) == kIOReturnUnsupported);

    IOAESKeyData zeroBitsUnsup = {};
    zeroBitsUnsup.bits = 0;
    zeroBitsUnsup.selector = 0x8a1u;
    uint32_t hist8a1Before = findHistCount(0x8a1u);
    assert(provider->performAES(plain.data(), untouched.data(), kernel_task, 64,
                                &iv, IOAESEncrypt, &zeroBitsUnsup, nullptr, nullptr) == kIOReturnUnsupported);
    assert(findHistCount(0x8a1u) == hist8a1Before + 1);
  }
  // (3) Verify native_aes_format_diag formats live histogram entries & overflow accurately
  {
    char diag[768] = {};
    size_t n = native_aes_format_diag(diag, sizeof(diag), 42, "fairplayd.A2");
    assert(n > 0 && n < sizeof(diag));
    assert(std::strstr(diag, "fairplay_0x89c_uses=2") != nullptr);
    assert(std::strstr(diag, "unsupported_hist=0xbb8:3,0x89d:2") != nullptr);
    assert(std::strstr(diag, "0x8a1:2") != nullptr);
    assert(std::strstr(diag, "hist_overflow=") != nullptr);
    assert(std::strstr(diag, "probe_unsupported=") != nullptr);
    assert(std::strstr(diag, "vmm_hide_hits=42") != nullptr);
  }

  provider->release();
  assert(gLiveAllocs == 0 && gActivePrepares == 0);
  std::puts("PASS: SoftwareAES full host ASan/UBSan suite");
  return 0;
}
'''


class SoftwareAesBranchTests(unittest.TestCase):
    def _run_mode(self, darwin26: int):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            for rel, content in HARNESS_HEADERS.items():
                target = tmp_path / 'include' / rel
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(content)
            harness_cpp = tmp_path / 'harness.cpp'
            harness_cpp.write_text(HARNESS_MAIN)
            exe = tmp_path / f'software-aes-test-d26-{darwin26}'
            cmd = [
                'clang++', '-std=c++17', '-O1', '-g',
                '-Wall', '-Wextra', '-Werror', '-Wno-unused-private-field',
                '-fsanitize=address,undefined',
                f'-DNATIVE_AES_DARWIN26={darwin26}',
                '-I', str(tmp_path / 'include'),
                '-I', str(AES_DIR),
                str(harness_cpp),
                '-o', str(exe),
            ]
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, f'compile (DARWIN26={darwin26}) failed:\n{build.stderr}')
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f'run (DARWIN26={darwin26}) failed:\n{run.stdout}\n{run.stderr}')
            self.assertIn('PASS: SoftwareAES full host ASan/UBSan suite', run.stdout)

    def test_darwin26_abi_full_suite(self):
        self._run_mode(1)

    def test_legacy_abi_full_suite(self):
        self._run_mode(0)


if __name__ == '__main__':
    unittest.main()
