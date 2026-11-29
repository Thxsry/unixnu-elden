# SoftwareAES Plan for iPadOS 27.2.1 (`24B156`) on SM8750 Oryon (`elden`)

Branch: `feat/ipados27-sm8750` (based on `UniXNU/SoftwareAES` `main` @ `e060206f91`).

## 1. Stock iPadOS 27.2.1 (`24B156`) `IOAESAccelerator` ABI & Call-Site Audit

### 1.1 ABI Contract (`OriginalAESABI.h` + `NATIVE_AES_DARWIN26=1`)
- Donor kernelcache: `ipados-27.2.1-24B156` (`kernelcache.im4p.decompressed`, SHA-256 `26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4`).
- `com.apple.iokit.IOCryptoAcceleratorFamily` UUID: `942f46f2a040366188f2a50f98f9a25f`.
- Class sizes: `sizeof(IOService) == 0x88`, `sizeof(IOCryptoAccelerator) == 0x88`, `sizeof(IOAESAccelerator) == 0x120`, `sizeof(IOAESIV) == 16`, `sizeof(IOAESKeyData) == 40` (`bits@0`, `bytes@4`, `selector@36`).
- Vtable parity: **181** PAC-authenticated vtable slots (`__ZTV9NativeAES`), with `IOCryptoAccelerator::getAlgorithmName()` declared on the parent class (`-DNATIVE_AES_DARWIN26=1`, slot 168, PAC diversifier `0x6497`).
- Late-registration build: `build-elden-24b156-aes.py` strips `__DATA,__mod_init_func` and globalizes `__GLOBAL__sub_I_NativeAES.cpp` so `NativeAES` registers after prelinked `IOCryptoAcceleratorFamily`. Therefore `NativeAES.cpp` MUST emit **only** the single IOKit `OSDefineMetaClassAndStructors` constructor and **zero** extra static C++ constructors.

### 1.2 Exhaustive 308-Kext Call-Site Survey (`24B156`)
PAC-diversifier scanning of all 308 kexts in `kernelcache.im4p.decompressed` (`performAES` slots `0x17dc` / `0xfa90`, `isKeySupported` `0x7a10`, `getSupportedOptions` `0x191b`) proves **only five kernel modules** invoke `IOAESAccelerator`:

| Kext / Daemon | Entry Point / Call Sites | Selectors Used | Role in iPadOS 27.2.1 |
|---|---|---|---|
| `com.apple.security.AppleImage4` | `0xfffffe000906fdd0` -> `0xfffffe0009070040` | `0x8a4` (128-bit) | Boot & cryptex nonce entangling; panics if `0x8a4` fails |
| `com.apple.security.Image4` | `0xfffffe000aa42394` -> `0xfffffe000aa424cc` | `0x8a4` (128-bit) | Nonce magazine slot entangling |
| `com.apple.driver.AppleMobileApNonce` | `0xfffffe00092693c0` -> `0xfffffe0009269410` | `0x8a3` (128-bit) | Legacy AP nonce entangling (`generateNonce`) |
| `com.apple.driver.FairPlayIOKit` | 18 `performAES` calls (`0x9cb5c74`–`0x9cb7d84`) | `0x899`, `0x89d`, `0x8a1` (+ caller-supplied / `0x89c` observed on macOS 27.3) | Local state wrap for `adid` (`/private/var/db/adi`) & `fairplayd.A2` (`/private/var/db/fpsd`), Anisette / Apple ID provisioning |
| `com.apple.iokit.IOCryptoAcceleratorFamily` | `createSpecialKeys`, `IOAESAcceleratorUserClient`, `_internalTest` | `0x0`, `0x839` (FDR entitlement), `1000/1001/2000/2001`, `0xc1e` | Base family & user client dispatch |
| `com.apple.filesystems.apfs` | **0** `IOAESAccelerator` calls | None (`device accelerated crypto: 0`) | Unencrypted volumes; uses `corecrypto` XTS directly when software-encrypted |
| `com.apple.driver.AppleSEPKeyStore` | **0** `IOAESAccelerator` calls | None (SEP IPC, not `IOAESAccelerator`) | Handled via `AppleKeyStoreState` / `keybagd` / `akd` |

Userspace daemons verified in `/tmp/elden-24b156-os`:
- `adid`, `fairplayd.A2`, `fairplaydeviceidentityd`: talk to `FairPlayIOKit` and read `kern.hv_vmm_present` (must be included in `vmm-hide` / `/chosen/vmm-hide` — note iPadOS binary name is `fairplayd.A2`, **not** macOS `fairplayd`!).
- `keybagd`, `akd`: talk to `AppleKeyStore` / Anisette (`adid`).

### 1.3 Complete `AppleS8000AES` Special-Key Table (`24B156`, 13 entries @ `0xfffffe000bb300c8`)

| Selector | Decimal | Parent Key | Scope | `SoftwareAES` Policy (`feat/ipados27-sm8750`) |
|---|---|---|---|---|
| `0x0` | 0 | Caller-provided | Software AES-CBC (128/192/256-bit) | **Supported** (`native_aes_raw_key_uses`) |
| `0x8a4` | 2212 | `2000` (UID0) | Per-device UID-derived (`AppleImage4`/`Image4` boot nonce) | **Supported** (SHA-256 of `"UniXNU software AES key 0x8a4\0" \|\| le64(unique-chip-id)`, `native_aes_nonce_key_uses`) |
| `0x899` | 2201 | `2000` (UID0) | Per-device UID-derived (`FairPlayIOKit` ADI/FPSD local state wrap) | **Supported** (SHA-256 of `"UniXNU software AES key 0x899\0" \|\| le64(unique-chip-id)`, `native_aes_fairplay_key_uses`) |
| `0x89c` | 2204 | `2000` (UID0) | Per-device UID-derived (`FairPlayIOKit`; live-verified on 24B156 in Round 37) | **Supported (Round 37)** (SHA-256 of `"UniXNU software AES key 0x89c\0" \|\| le64(unique-chip-id)`, `native_aes_fairplay_0x89c_key_uses`) |
| `0x89d` | 2205 | `2000` (UID0) | Per-device UID-derived (`FairPlayIOKit` 24B156 call sites `0x9cb6054`/`0x9cb64d4`/`0x9cb6e18`) | **Refused & logged** — highest-priority candidate if live 24B156 FairPlay/Anisette requests it |
| `0x8a3` | 2211 | `2000` (UID0) | Per-device UID-derived (`AppleMobileApNonce` AP nonce entangling) | **Refused & logged** — candidate only if `AppleMobileApNonce` is prelinked and blocks |
| `0x839` | 2105 | `2000` (UID0) | Per-device UID-derived (FDR key handle, entitlement-gated) | **Refused & logged** |
| `0x83a`–`0x83d`, `0x89b`, `0x8a0` | 2106–2208 | `2000` (UID0) | Platform / legacy per-device UID-derived | **Refused & logged** |
| `0x8a1` | 2209 | `1001` (GID1) | **Shared chip-family GID1 key** (`FairPlayIOKit`) | **Permanently refused** — fabricating a GID key produces wrong plaintext instead of clean `kIOReturnUnsupported` |
| `1000`, `1001` | `0x3e8`, `0x3e9` | Hardware GID0/GID1 | Shared Apple silicon factory keys | **Permanently refused** |
| `2000`, `2001` | `0x7d0`, `0x7d1` | Hardware UID0/UID1 | Raw device UID keys | **Permanently refused** |
| `3000`, `3100`, `3102`, `4000..4003` | `0xbb8`, `0xc1c`, `0xc1e`, `0xfa0..0xfa3` | Hardware slots | SoC hardware-only key slots | **Permanently refused** |

## 2. Crypto Performance & SM8750 Oryon `FEAT_AES` vs Qualcomm QCE/ICE/QTEE

### 2.1 Verified Kernel `corecrypto` Dispatch in 24B156
1. `NativeAES.cpp` delegates AES-CBC to XNU `aes_encrypt_key`/`aes_encrypt_cbc`/`aes_decrypt_key`/`aes_decrypt_cbc` (`g_crypto_funcs->ccaes_cbc_encrypt` / `ccaes_cbc_decrypt`) and SHA-256 key derivation to `SHA256_Init`/`Update`/`Final` (`g_crypto_funcs->ccsha256_di`).
2. Although `libcorecrypto_kernel_noasm.a` (`-DCC_USE_ASM=0`) is built as a bootstrap fallback, `source-corecrypto14-bootstrap.patch` explicitly starts stock prelinked **`com.apple.kec.corecrypto` v27.0** exclusively whenever it is present in the boot kernel collection (confirmed on live `elden` boot logs: `Apple corecrypto Module v27.0 ... all tests PASSED (21 ms)`).
3. Stock `com.apple.kec.corecrypto` in 24B156 contains **892 `aese`**, **144 `aesd`**, **810 `aesmc`**, **103 `aesimc`**, **24 `sha256h`**, **24 `sha256h2`**, **16 `sha256su0`**, and **16 `sha256su1`** instructions, and probes `ID_AA64ISAR0_EL1` (`FEAT_SHA512`/`FEAT_SHA3`) + `ID_AA64PFR0_EL1` (`FEAT_DIT`) at boot (`0xfffffe000ac7ce0c`).
4. **SM8750 Oryon v2 cores** implement ARMv8.2+ Crypto Extensions (`FEAT_AES`, `FEAT_PMULL`, `FEAT_SHA1`, `FEAT_SHA256`, `FEAT_SHA512`, `FEAT_SHA3`, `FEAT_DIT`) directly in the CPU execution pipeline.
5. **Key-schedule optimization in this branch**: `NativeAES::performAES()` now expands the AES round keys **once per request** instead of once per 4096-byte chunk, eliminating redundant key expansion on multi-page buffers while keeping full RAII `cc_clear` scrubbing.

### 2.2 Why Qualcomm QCE / ICE / QTEE Are NOT Needed for `IOAESAccelerator`
- **Throughput & latency**: Oryon CPU `aese`/`aesd`/`aesmc`/`aesimc` achieves multi-GB/s in-register with sub-microsecond latency and zero DMA/cache-flush overhead. `IOAESAccelerator` requests on Darwin (nonce entangling, FairPlay local state wrap) are typically 16 bytes to a few KiB — offloading them to Qualcomm Crypto Engine (QCE) over BAM DMA + SMMU + IRQ would be **10–100x slower** due to MMIO/DMA setup latency alone.
- **TrustZone / QTEE complexity**: On retail SM8750 firmware, QCE/QTEE key pipes are governed by Qualcomm TZ/QTEE hypervisor ownership and SMC calls, which cannot emulate Apple's proprietary GID/UID factory keys anyway.
- **Inline Crypto Engine (ICE)**: Qualcomm UFS ICE is strictly a block-layer inline XTS engine tied to the UFS host controller (`ShengUfs`), completely orthogonal to `IOAESAccelerator` (and 24B156 APFS mounts unencrypted with `device accelerated crypto: 0`).
- **Conclusion**: In-CPU ARMv8.2 `FEAT_AES` via stock `com.apple.kec.corecrypto` is strictly optimal for `IOAESAccelerator` on SM8750.

## 3. Live-Silicon Verification Steps (iPadOS 27.2.1 `24B156` on `elden`)

1. **Build & ABI gate**:
   - Point `--local-module SoftwareAES=drivers/software-aes` in the board build when ready to test on hardware.
   - Confirm `build-elden-24b156-aes.py` reports `Verified 181 authenticated slots and 10 original-function bindings`.
   - Ensure `vmm-hide` includes `fairplayd.A2` (iPadOS process name), `adid`, `fairplaydeviceidentityd`, and `akd`.
2. **Expose ring & histogram in board sysctl** (optional follow-up in board patch `elden-24b156-vmm-user-sysctl.patch`):
   - Extend `kern.unixnu_fairplay_diag` to format `native_aes_unsupported_hist_selector[0..15]`, `native_aes_unsupported_hist_count[0..15]`, `native_aes_unsupported_ring_head`, and `native_aes_probe_unsupported_count` / `native_aes_last_probe_unsupported_selector`.
3. **Live boot checklist**:
   - Verify `native_aes_kat_status == 1`, `native_aes_interface_status == 1`, `native_aes_registered == 1`.
   - Verify post-KAT unsupported histogram starts empty (`unsupported_ring_head == 0`, `last_unsupported_selector == 0`).
   - Prelink `FairPlayIOKit` + sign into Apple ID / trigger Anisette (`adid` + `fairplayd.A2` + `akd`).
   - Capture the full unsupported-selector histogram:
     - Confirm `native_aes_fairplay_key_uses > 0` (`0x899`) and `native_aes_nonce_key_uses >= 0` (`0x8a4`).
     - Record exact counts for `0x89c`, `0x89d`, `0x8a3`, `0x8a1`, or any previously unseen selector.
     - Only promote a UID-parented (`2000`) selector (`0x89d` / `0x89c` / `0x8a3`) to a domain-separated SHA-256 derivation if live telemetry proves a concrete daemon failure caused by its refusal. Never emulate `0x8a1` or raw GID/UID selectors.

## 4. Round 37 Live-Silicon Verification Results (`ram-r37-prod.img`)

- Live authenticated `GET /fairplay` (`kern.unixnu_fairplay_diag` via `native_aes_format_diag`) confirmed:
  - `0x899` (FairPlay local wrap): **1** (`native_aes_fairplay_key_uses=1`)
  - `0x89c` (FairPlay UID0-parented key): **2** (`native_aes_fairplay_0x89c_key_uses=2`)
  - `0x8a4` (AppleImage4/Image4 boot nonce): **3** (`native_aes_nonce_key_uses=3`)
  - `0xbb8` (hardware descrambler slot 3000): **2 refused** in unsupported histogram (`0xbb8:2`); `0x8a1` (GID1) remains permanently refused.
- `0` panics, `0` GPU faults, `0` replays, `2/2` dark sleep/wake cycles, `0` FP/SIMD instructions, `__TEXT_EXEC <= 0xb90000`.
