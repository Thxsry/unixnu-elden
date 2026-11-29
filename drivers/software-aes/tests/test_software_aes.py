#!/usr/bin/env python3
"""Host ASan+UBSan unit tests for SoftwareAES (upstream parity + RAII scrub + telemetry).

Cross-platform crypto oracle selection:
  1. macOS (default): Apple CommonCrypto (<CommonCrypto/CommonCryptor.h>, <CommonCrypto/CommonDigest.h>)
  2. Linux / POSIX with OpenSSL headers+libcrypto: OpenSSL EVP (<openssl/evp.h>, -lcrypto)
  3. Portable fallback: built-in FIPS-197 AES-128/192/256 CBC + FIPS-180-4 SHA-256 reference

Override explicitly via SOFTWARE_AES_TEST_BACKEND={commoncrypto,openssl,builtin}.
"""
from pathlib import Path
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

AES_DIR = Path(__file__).resolve().parents[1]

HARNESS_HEADERS = {
    'IOKit/IOService.h': r'''#pragma once
#include <cstddef>
#include <cstdint>
#include <new>

using IOReturn = int;
using IOOptionBits = unsigned;
using task_t = void *;
using mach_vm_address_t = uintptr_t;

constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnNoMemory = -536870211;
constexpr IOReturn kIOReturnBadArgument = -536870206;
constexpr IOReturn kIOReturnUnsupported = -536870201;
constexpr IOReturn kIOReturnIOError = -536870186;

extern size_t gLiveOsObjects;

class OSSymbol;
class OSObject {
public:
  virtual ~OSObject() = default;
  virtual void release() { delete this; }
  static void *operator new(size_t n) {
    void *p = ::operator new(n);
    ++gLiveOsObjects;
    return p;
  }
  static void operator delete(void *p) noexcept {
    if (p) --gLiveOsObjects;
    ::operator delete(p);
  }
  static void operator delete(void *p, size_t) noexcept {
    if (p) --gLiveOsObjects;
    ::operator delete(p);
  }
};

#define OSDeclareDefaultStructors(cls)
#define OSDefineMetaClassAndStructors(cls, super)
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)

class OSData : public OSObject {
  const uint8_t *ptr_;
  size_t len_;
public:
  OSData(const void *p, size_t n) : ptr_(static_cast<const uint8_t *>(p)), len_(n) {}
  void reset(const void *p, size_t n) {
    ptr_ = static_cast<const uint8_t *>(p);
    len_ = n;
  }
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
  alignas(8) uint8_t opaque[128];
};
void SHA256_Init(SHA256_CTX *ctx);
void SHA256_Update(SHA256_CTX *ctx, const void *data, size_t len);
void SHA256_Final(unsigned char digest[SHA256_DIGEST_LENGTH], SHA256_CTX *ctx);
''',
}

HARNESS_MAIN = r'''
#ifndef SOFTWARE_AES_TEST_BACKEND
#  if defined(__APPLE__)
#    define SOFTWARE_AES_TEST_BACKEND 1
#  elif defined(__has_include) && __has_include(<openssl/evp.h>)
#    define SOFTWARE_AES_TEST_BACKEND 2
#  else
#    define SOFTWARE_AES_TEST_BACKEND 3
#  endif
#endif

#if SOFTWARE_AES_TEST_BACKEND == 1
#  include <CommonCrypto/CommonCryptor.h>
#  include <CommonCrypto/CommonDigest.h>
#  define SOFTWARE_AES_BACKEND_NAME "CommonCrypto"
#elif SOFTWARE_AES_TEST_BACKEND == 2
#  include <openssl/evp.h>
#  define SOFTWARE_AES_BACKEND_NAME "OpenSSL-EVP"
#elif SOFTWARE_AES_TEST_BACKEND == 3
#  define SOFTWARE_AES_BACKEND_NAME "Builtin-FIPS197-SHA256"
#else
#  error "Unsupported SOFTWARE_AES_TEST_BACKEND"
#endif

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
size_t gLiveOsObjects = 0;
size_t gLiveEvpCtxs = 0;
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
  // Real IOKit getProperty() returns a non-retained pointer owned by the registry entry.
  static OSData sChipIdProp(nullptr, 0);
  sChipIdProp.reset(gChipIdBytes.data(), gChipIdBytes.size());
  return &sChipIdProp;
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

// ==================== Portable Reference Crypto Backend ====================

#if SOFTWARE_AES_TEST_BACKEND == 1

static bool ref_aes_cbc(bool encrypt, const unsigned char *key, size_t key_len,
                        const unsigned char iv[16], const unsigned char *in, size_t bytes,
                        unsigned char *out) {
  size_t moved = 0;
  CCCryptorStatus st = CCCrypt(encrypt ? kCCEncrypt : kCCDecrypt, kCCAlgorithmAES, 0,
                               key, key_len, iv, in, bytes, out, bytes, &moved);
  return st == kCCSuccess && moved == bytes;
}

static_assert(sizeof(CC_SHA256_CTX) <= sizeof(SHA256_CTX), "CC_SHA256_CTX fits");
void SHA256_Init(SHA256_CTX *ctx) {
  std::memset(ctx->opaque, 0, sizeof(ctx->opaque));
  CC_SHA256_Init(reinterpret_cast<CC_SHA256_CTX *>(ctx->opaque));
}
void SHA256_Update(SHA256_CTX *ctx, const void *data, size_t len) {
  CC_SHA256_Update(reinterpret_cast<CC_SHA256_CTX *>(ctx->opaque), data, static_cast<CC_LONG>(len));
}
void SHA256_Final(unsigned char digest[SHA256_DIGEST_LENGTH], SHA256_CTX *ctx) {
  CC_SHA256_Final(digest, reinterpret_cast<CC_SHA256_CTX *>(ctx->opaque));
}

static void ref_sha256_two(const void *a, size_t alen, const void *b, size_t blen,
                           unsigned char digest[SHA256_DIGEST_LENGTH]) {
  CC_SHA256_CTX cctx;
  CC_SHA256_Init(&cctx);
  if (alen) CC_SHA256_Update(&cctx, a, static_cast<CC_LONG>(alen));
  if (blen) CC_SHA256_Update(&cctx, b, static_cast<CC_LONG>(blen));
  CC_SHA256_Final(digest, &cctx);
}

#elif SOFTWARE_AES_TEST_BACKEND == 2

static bool ref_aes_cbc(bool encrypt, const unsigned char *key, size_t key_len,
                        const unsigned char iv[16], const unsigned char *in, size_t bytes,
                        unsigned char *out) {
  const EVP_CIPHER *cipher = nullptr;
  if (key_len == 16) cipher = EVP_aes_128_cbc();
  else if (key_len == 24) cipher = EVP_aes_192_cbc();
  else if (key_len == 32) cipher = EVP_aes_256_cbc();
  else return false;
  if ((bytes % 16) != 0) return false;

  EVP_CIPHER_CTX *cctx = EVP_CIPHER_CTX_new();
  if (!cctx) return false;
  ++gLiveEvpCtxs;
  int ok = encrypt
    ? EVP_EncryptInit_ex(cctx, cipher, nullptr, key, iv)
    : EVP_DecryptInit_ex(cctx, cipher, nullptr, key, iv);
  if (ok == 1) ok = EVP_CIPHER_CTX_set_padding(cctx, 0);
  int outl1 = 0;
  int outl2 = 0;
  if (ok == 1 && bytes > 0) {
    ok = encrypt
      ? EVP_EncryptUpdate(cctx, out, &outl1, in, static_cast<int>(bytes))
      : EVP_DecryptUpdate(cctx, out, &outl1, in, static_cast<int>(bytes));
  }
  if (ok == 1) {
    ok = encrypt
      ? EVP_EncryptFinal_ex(cctx, out + outl1, &outl2)
      : EVP_DecryptFinal_ex(cctx, out + outl1, &outl2);
  }
  EVP_CIPHER_CTX_free(cctx);
  --gLiveEvpCtxs;
  return ok == 1 && static_cast<size_t>(outl1 + outl2) == bytes;
}

static_assert(sizeof(EVP_MD_CTX *) <= sizeof(SHA256_CTX), "EVP_MD_CTX* fits");
void SHA256_Init(SHA256_CTX *ctx) {
  std::memset(ctx->opaque, 0, sizeof(ctx->opaque));
  EVP_MD_CTX *m = EVP_MD_CTX_new();
  assert(m != nullptr);
  ++gLiveEvpCtxs;
  assert(EVP_DigestInit_ex(m, EVP_sha256(), nullptr) == 1);
  std::memcpy(ctx->opaque, &m, sizeof(m));
}
void SHA256_Update(SHA256_CTX *ctx, const void *data, size_t len) {
  EVP_MD_CTX *m = nullptr;
  std::memcpy(&m, ctx->opaque, sizeof(m));
  assert(m != nullptr);
  assert(EVP_DigestUpdate(m, data, len) == 1);
}
void SHA256_Final(unsigned char digest[SHA256_DIGEST_LENGTH], SHA256_CTX *ctx) {
  EVP_MD_CTX *m = nullptr;
  std::memcpy(&m, ctx->opaque, sizeof(m));
  assert(m != nullptr);
  unsigned int dlen = 0;
  assert(EVP_DigestFinal_ex(m, digest, &dlen) == 1 && dlen == SHA256_DIGEST_LENGTH);
  EVP_MD_CTX_free(m);
  --gLiveEvpCtxs;
  std::memset(ctx->opaque, 0, sizeof(ctx->opaque));
}

static void ref_sha256_two(const void *a, size_t alen, const void *b, size_t blen,
                           unsigned char digest[SHA256_DIGEST_LENGTH]) {
  EVP_MD_CTX *m = EVP_MD_CTX_new();
  assert(m != nullptr);
  ++gLiveEvpCtxs;
  assert(EVP_DigestInit_ex(m, EVP_sha256(), nullptr) == 1);
  if (alen) assert(EVP_DigestUpdate(m, a, alen) == 1);
  if (blen) assert(EVP_DigestUpdate(m, b, blen) == 1);
  unsigned int dlen = 0;
  assert(EVP_DigestFinal_ex(m, digest, &dlen) == 1 && dlen == SHA256_DIGEST_LENGTH);
  EVP_MD_CTX_free(m);
  --gLiveEvpCtxs;
}

#elif SOFTWARE_AES_TEST_BACKEND == 3

// Self-contained FIPS-197 AES-128/192/256 CBC reference implementation (test oracle only).
static const uint8_t kAesSbox[256] = {
  0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
  0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
  0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
  0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
  0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
  0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
  0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
  0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
  0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
  0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
  0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
  0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
  0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
  0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
  0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
  0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

static const uint8_t kAesInvSbox[256] = {
  0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
  0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
  0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
  0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
  0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
  0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
  0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
  0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
  0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
  0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
  0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
  0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
  0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
  0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
  0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
  0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
};

static const uint8_t kAesRcon[11] = {
  0x00,0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36
};

static inline uint8_t aes_xtime(uint8_t x) {
  return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

static inline uint8_t aes_gmul(uint8_t a, uint8_t b) {
  uint8_t p = 0;
  for (int i = 0; i < 8; ++i) {
    if (b & 1u) p ^= a;
    a = aes_xtime(a);
    b >>= 1;
  }
  return p;
}

static int aes_expand_key(const uint8_t *key, size_t key_len, uint8_t rk[240]) {
  size_t nk = 0, nr = 0;
  if (key_len == 16) { nk = 4; nr = 10; }
  else if (key_len == 24) { nk = 6; nr = 12; }
  else if (key_len == 32) { nk = 8; nr = 14; }
  else return 0;

  std::memcpy(rk, key, key_len);
  const size_t total_words = 4 * (nr + 1);
  for (size_t i = nk; i < total_words; ++i) {
    uint8_t temp[4];
    std::memcpy(temp, rk + (i - 1) * 4, 4);
    if ((i % nk) == 0) {
      uint8_t t = temp[0];
      temp[0] = kAesSbox[temp[1]] ^ kAesRcon[i / nk];
      temp[1] = kAesSbox[temp[2]];
      temp[2] = kAesSbox[temp[3]];
      temp[3] = kAesSbox[t];
    } else if (nk > 6 && (i % nk) == 4) {
      for (int j = 0; j < 4; ++j) temp[j] = kAesSbox[temp[j]];
    }
    for (int j = 0; j < 4; ++j) {
      rk[i * 4 + j] = rk[(i - nk) * 4 + j] ^ temp[j];
    }
  }
  return static_cast<int>(nr);
}

static void aes_add_round_key(uint8_t s[16], const uint8_t *rk) {
  for (int i = 0; i < 16; ++i) s[i] ^= rk[i];
}

static void aes_encrypt_block(const uint8_t in[16], uint8_t out[16], const uint8_t *rk, int nr) {
  uint8_t s[16];
  std::memcpy(s, in, 16);
  aes_add_round_key(s, rk);
  for (int r = 1; r <= nr; ++r) {
    for (int i = 0; i < 16; ++i) s[i] = kAesSbox[s[i]];
    uint8_t t;
    t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
    t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
    t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
    if (r < nr) {
      for (int c = 0; c < 4; ++c) {
        uint8_t *col = s + c * 4;
        uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        col[0] = aes_gmul(a0, 2) ^ aes_gmul(a1, 3) ^ a2 ^ a3;
        col[1] = a0 ^ aes_gmul(a1, 2) ^ aes_gmul(a2, 3) ^ a3;
        col[2] = a0 ^ a1 ^ aes_gmul(a2, 2) ^ aes_gmul(a3, 3);
        col[3] = aes_gmul(a0, 3) ^ a1 ^ a2 ^ aes_gmul(a3, 2);
      }
    }
    aes_add_round_key(s, rk + r * 16);
  }
  std::memcpy(out, s, 16);
}

static void aes_decrypt_block(const uint8_t in[16], uint8_t out[16], const uint8_t *rk, int nr) {
  uint8_t s[16];
  std::memcpy(s, in, 16);
  aes_add_round_key(s, rk + nr * 16);
  for (int r = nr - 1; r >= 0; --r) {
    uint8_t t;
    t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
    t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
    t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;
    for (int i = 0; i < 16; ++i) s[i] = kAesInvSbox[s[i]];
    aes_add_round_key(s, rk + r * 16);
    if (r > 0) {
      for (int c = 0; c < 4; ++c) {
        uint8_t *col = s + c * 4;
        uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        col[0] = aes_gmul(a0, 14) ^ aes_gmul(a1, 11) ^ aes_gmul(a2, 13) ^ aes_gmul(a3, 9);
        col[1] = aes_gmul(a0, 9) ^ aes_gmul(a1, 14) ^ aes_gmul(a2, 11) ^ aes_gmul(a3, 13);
        col[2] = aes_gmul(a0, 13) ^ aes_gmul(a1, 9) ^ aes_gmul(a2, 14) ^ aes_gmul(a3, 11);
        col[3] = aes_gmul(a0, 11) ^ aes_gmul(a1, 13) ^ aes_gmul(a2, 9) ^ aes_gmul(a3, 14);
      }
    }
  }
  std::memcpy(out, s, 16);
}

static bool ref_aes_cbc(bool encrypt, const unsigned char *key, size_t key_len,
                        const unsigned char iv[16], const unsigned char *in, size_t bytes,
                        unsigned char *out) {
  if ((bytes % 16) != 0) return false;
  uint8_t rk[240];
  int nr = aes_expand_key(key, key_len, rk);
  if (nr == 0) return false;
  uint8_t chain[16];
  std::memcpy(chain, iv, 16);
  for (size_t off = 0; off < bytes; off += 16) {
    uint8_t blk[16];
    std::memcpy(blk, in + off, 16);
    if (encrypt) {
      for (int i = 0; i < 16; ++i) blk[i] ^= chain[i];
      aes_encrypt_block(blk, chain, rk, nr);
      std::memcpy(out + off, chain, 16);
    } else {
      uint8_t dec[16];
      aes_decrypt_block(blk, dec, rk, nr);
      for (int i = 0; i < 16; ++i) out[off + i] = dec[i] ^ chain[i];
      std::memcpy(chain, blk, 16);
    }
  }
  return true;
}

// Self-contained FIPS-180-4 SHA-256 reference implementation (test oracle only).
struct BuiltinSha256State {
  uint32_t h[8];
  uint64_t total_bytes;
  uint8_t buf[64];
  size_t buf_len;
};
static_assert(sizeof(BuiltinSha256State) <= sizeof(SHA256_CTX), "BuiltinSha256State fits");

static const uint32_t kSha256K[64] = {
  0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
  0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
  0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
  0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
  0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
  0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
  0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
  0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u,
};

static inline uint32_t sha_rotr(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }

static void sha256_compress(uint32_t h[8], const uint8_t blk[64]) {
  uint32_t w[64];
  for (int i = 0; i < 16; ++i) {
    w[i] = (static_cast<uint32_t>(blk[i * 4]) << 24) |
           (static_cast<uint32_t>(blk[i * 4 + 1]) << 16) |
           (static_cast<uint32_t>(blk[i * 4 + 2]) << 8) |
           static_cast<uint32_t>(blk[i * 4 + 3]);
  }
  for (int i = 16; i < 64; ++i) {
    uint32_t s0 = sha_rotr(w[i - 15], 7) ^ sha_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = sha_rotr(w[i - 2], 17) ^ sha_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
  uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
  for (int i = 0; i < 64; ++i) {
    uint32_t S1 = sha_rotr(e, 6) ^ sha_rotr(e, 11) ^ sha_rotr(e, 25);
    uint32_t ch = (e & f) ^ ((~e) & g);
    uint32_t t1 = hh + S1 + ch + kSha256K[i] + w[i];
    uint32_t S0 = sha_rotr(a, 2) ^ sha_rotr(a, 13) ^ sha_rotr(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + maj;
    hh = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  h[0] += a; h[1] += b; h[2] += c; h[3] += d;
  h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void SHA256_Init(SHA256_CTX *ctx) {
  BuiltinSha256State st = {};
  st.h[0] = 0x6a09e667u; st.h[1] = 0xbb67ae85u; st.h[2] = 0x3c6ef372u; st.h[3] = 0xa54ff53au;
  st.h[4] = 0x510e527fu; st.h[5] = 0x9b05688cu; st.h[6] = 0x1f83d9abu; st.h[7] = 0x5be0cd19u;
  std::memset(ctx->opaque, 0, sizeof(ctx->opaque));
  std::memcpy(ctx->opaque, &st, sizeof(st));
}

void SHA256_Update(SHA256_CTX *ctx, const void *data, size_t len) {
  BuiltinSha256State st;
  std::memcpy(&st, ctx->opaque, sizeof(st));
  const auto *p = static_cast<const uint8_t *>(data);
  st.total_bytes += len;
  while (len > 0) {
    size_t take = std::min(len, static_cast<size_t>(64) - st.buf_len);
    std::memcpy(st.buf + st.buf_len, p, take);
    st.buf_len += take;
    p += take;
    len -= take;
    if (st.buf_len == 64) {
      sha256_compress(st.h, st.buf);
      st.buf_len = 0;
    }
  }
  std::memcpy(ctx->opaque, &st, sizeof(st));
}

void SHA256_Final(unsigned char digest[SHA256_DIGEST_LENGTH], SHA256_CTX *ctx) {
  BuiltinSha256State st;
  std::memcpy(&st, ctx->opaque, sizeof(st));
  uint64_t total_bits = st.total_bytes * 8u;
  st.buf[st.buf_len++] = 0x80u;
  if (st.buf_len > 56) {
    std::memset(st.buf + st.buf_len, 0, 64 - st.buf_len);
    sha256_compress(st.h, st.buf);
    st.buf_len = 0;
  }
  std::memset(st.buf + st.buf_len, 0, 56 - st.buf_len);
  for (int i = 0; i < 8; ++i) {
    st.buf[56 + i] = static_cast<uint8_t>((total_bits >> (56 - i * 8)) & 0xffu);
  }
  sha256_compress(st.h, st.buf);
  for (int i = 0; i < 8; ++i) {
    digest[i * 4 + 0] = static_cast<uint8_t>((st.h[i] >> 24) & 0xffu);
    digest[i * 4 + 1] = static_cast<uint8_t>((st.h[i] >> 16) & 0xffu);
    digest[i * 4 + 2] = static_cast<uint8_t>((st.h[i] >> 8) & 0xffu);
    digest[i * 4 + 3] = static_cast<uint8_t>(st.h[i] & 0xffu);
  }
  std::memset(ctx->opaque, 0, sizeof(ctx->opaque));
}

static void ref_sha256_two(const void *a, size_t alen, const void *b, size_t blen,
                           unsigned char digest[SHA256_DIGEST_LENGTH]) {
  SHA256_CTX ctx;
  SHA256_Init(&ctx);
  if (alen) SHA256_Update(&ctx, a, alen);
  if (blen) SHA256_Update(&ctx, b, blen);
  SHA256_Final(digest, &ctx);
}

#endif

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
  return ref_aes_cbc(true, reinterpret_cast<const unsigned char *>(ctx->rk),
                     static_cast<size_t>(ctx->nr), iv, in, static_cast<size_t>(num_blk) * 16, out) ? 0 : -1;
}
int aes_decrypt_cbc(const unsigned char *in, const unsigned char *iv, unsigned num_blk,
                    unsigned char *out, const aes_decrypt_ctx *ctx) {
  return ref_aes_cbc(false, reinterpret_cast<const unsigned char *>(ctx->rk),
                     static_cast<size_t>(ctx->nr), iv, in, static_cast<size_t>(num_blk) * 16, out) ? 0 : -1;
}

static void verifyNistOracleVectors() {
  // FIPS-197 Appendix C.1 (AES-128) & C.3 (AES-256)
  const unsigned char zeroIv[16] = {};
  const unsigned char pt[16] = {
    0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff
  };
  const unsigned char k128[16] = {
    0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f
  };
  const unsigned char exp128[16] = {
    0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a
  };
  unsigned char out[32] = {};
  assert(ref_aes_cbc(true, k128, 16, zeroIv, pt, 16, out));
  assert(std::memcmp(out, exp128, 16) == 0);
  assert(ref_aes_cbc(false, k128, 16, zeroIv, out, 16, out)); // in-place decrypt check
  assert(std::memcmp(out, pt, 16) == 0);

  const unsigned char k256[32] = {
    0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,
    0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18,0x19,0x1a,0x1b,0x1c,0x1d,0x1e,0x1f
  };
  const unsigned char exp256[16] = {
    0x8e,0xa2,0xb7,0xca,0x51,0x67,0x45,0xbf,0xea,0xfc,0x49,0x90,0x4b,0x49,0x60,0x89
  };
  assert(ref_aes_cbc(true, k256, 32, zeroIv, pt, 16, out));
  assert(std::memcmp(out, exp256, 16) == 0);
  assert(ref_aes_cbc(false, k256, 32, zeroIv, out, 16, out));
  assert(std::memcmp(out, pt, 16) == 0);

  // NIST SP 800-38A F.2.1 (AES-128-CBC 2 blocks)
  const unsigned char spKey[16] = {
    0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c
  };
  const unsigned char spIv[16] = {
    0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f
  };
  const unsigned char spPt[32] = {
    0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
    0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51
  };
  const unsigned char spCt[32] = {
    0x76,0x49,0xab,0xac,0x81,0x19,0xb2,0x46,0xce,0xe9,0x8e,0x9b,0x12,0xe9,0x19,0x7d,
    0x50,0x86,0xcb,0x9b,0x50,0x72,0x19,0xee,0x95,0xdb,0x11,0x3a,0x91,0x76,0x78,0xb2
  };
  assert(ref_aes_cbc(true, spKey, 16, spIv, spPt, 32, out));
  assert(std::memcmp(out, spCt, 32) == 0);
  assert(ref_aes_cbc(false, spKey, 16, spIv, out, 32, out));
  assert(std::memcmp(out, spPt, 32) == 0);

  // FIPS-180-4 SHA-256("abc")
  unsigned char d[SHA256_DIGEST_LENGTH] = {};
  const unsigned char expSha[32] = {
    0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
    0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
  };
  ref_sha256_two("ab", 2, "c", 1, d);
  assert(std::memcmp(d, expSha, 32) == 0);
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
  verifyNistOracleVectors();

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
  const char label899[] = "UniXNU software AES key 0x899";
  ref_sha256_two(label899, sizeof(label899), &kChip, sizeof(kChip), expectedDigest899);
  std::vector<uint8_t> refCipher899(plain.size());
  assert(ref_aes_cbc(true, expectedDigest899, 16, ivOrig.bytes,
                     plain.data(), plain.size(), refCipher899.data()));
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
    assert(ref_aes_cbc(true, expectedDigest899, 16, zeroIv,
                       plain.data(), 64, refNullIv.data()));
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
  assert(gLiveAllocs == 0 && gActivePrepares == 0 && gLiveOsObjects == 0 && gLiveEvpCtxs == 0);
  std::printf("PASS: SoftwareAES full host ASan/UBSan suite (backend=%s)\n", SOFTWARE_AES_BACKEND_NAME);
  return 0;
}
'''


def _find_compiler() -> tuple[str, bool]:
    """Return (compiler_path, is_clang)."""
    clang = shutil.which('clang++')
    if clang:
        return clang, True
    gxx = shutil.which('g++')
    if gxx:
        return gxx, False
    raise RuntimeError('No C++17 compiler (clang++ or g++) found in PATH')


def _probe_openssl(compiler: str) -> tuple[list[str], list[str]] | None:
    """Probe whether OpenSSL EVP headers & libcrypto compile and link cleanly."""
    candidates: list[tuple[list[str], list[str]]] = []
    if shutil.which('pkg-config'):
        pc = subprocess.run(['pkg-config', '--cflags', '--libs', 'libcrypto'], capture_output=True, text=True)
        if pc.returncode == 0 and pc.stdout.strip():
            tokens = shlex.split(pc.stdout)
            cflags = [t for t in tokens if not t.startswith(('-l', '-L', '-Wl,'))]
            libs = [t for t in tokens if t.startswith(('-l', '-L', '-Wl,'))]
            candidates.append((cflags, libs))
    candidates.append(([], ['-lcrypto']))

    probe_src = (
        '#include <openssl/evp.h>\n'
        'int main() { return EVP_aes_128_cbc() && EVP_sha256() ? 0 : 1; }\n'
    )
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'probe.cpp'
        exe = Path(tmp) / 'probe'
        src.write_text(probe_src)
        for cflags, libs in candidates:
            cmd = [compiler, '-std=c++17', *cflags, str(src), '-o', str(exe), *libs]
            res = subprocess.run(cmd, capture_output=True, text=True)
            if res.returncode == 0:
                return cflags, libs
    return None


def _select_backend(compiler: str) -> tuple[int, list[str], list[str]]:
    """Return (backend_id, extra_cflags, extra_libs)."""
    override = os.environ.get('SOFTWARE_AES_TEST_BACKEND', '').strip().lower()
    if override == 'commoncrypto':
        return 1, [], []
    if override == 'openssl':
        found = _probe_openssl(compiler)
        if found is None:
            raise RuntimeError('SOFTWARE_AES_TEST_BACKEND=openssl requested, but OpenSSL EVP/libcrypto not available')
        return 2, found[0], found[1]
    if override == 'builtin':
        return 3, [], []
    if override:
        raise ValueError(f'Unknown SOFTWARE_AES_TEST_BACKEND={override!r}')

    if sys.platform == 'darwin':
        return 1, [], []
    found = _probe_openssl(compiler)
    if found is not None:
        return 2, found[0], found[1]
    return 3, [], []


class SoftwareAesBranchTests(unittest.TestCase):
    def _run_mode(self, darwin26: int):
        compiler, is_clang = _find_compiler()
        backend_id, extra_cflags, extra_libs = _select_backend(compiler)
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            for rel, content in HARNESS_HEADERS.items():
                target = tmp_path / 'include' / rel
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(content)
            harness_cpp = tmp_path / 'harness.cpp'
            harness_cpp.write_text(HARNESS_MAIN)
            exe = tmp_path / f'software-aes-test-d26-{darwin26}'
            warn_flags = ['-Wall', '-Wextra', '-Werror']
            warn_flags.append('-Wno-unused-private-field' if is_clang else '-Wno-unknown-pragmas')
            cmd = [
                compiler, '-std=c++17', '-O1', '-g',
                *warn_flags,
                '-fsanitize=address,undefined',
                f'-DNATIVE_AES_DARWIN26={darwin26}',
                f'-DSOFTWARE_AES_TEST_BACKEND={backend_id}',
                *extra_cflags,
                '-I', str(tmp_path / 'include'),
                '-I', str(AES_DIR),
                str(harness_cpp),
                '-o', str(exe),
                *extra_libs,
            ]
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, f'compile (DARWIN26={darwin26}, backend={backend_id}) failed:\n{build.stderr}')
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f'run (DARWIN26={darwin26}, backend={backend_id}) failed:\n{run.stdout}\n{run.stderr}')
            self.assertIn('PASS: SoftwareAES full host ASan/UBSan suite', run.stdout)

    def test_darwin26_abi_full_suite(self):
        self._run_mode(1)

    def test_legacy_abi_full_suite(self):
        self._run_mode(0)


if __name__ == '__main__':
    unittest.main()
