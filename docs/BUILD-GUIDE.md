# Reproducible Build Guide — TB322FC (`elden`) iPadOS 27.2.1 (24B156)

> **Reminder:** This repository contains source code, patches, and SHA-256 manifests only. You must supply your own official Apple iPadOS 27.2.1 (24B156) IPSW and vendor firmware extracted from your own Lenovo Legion Y700 Gen 4 (TB322FC).
>
> **Multi-SKU Device Provisioning (12 GB + 256 GB / 16 GB + 512 GB / 16 GB + 1 TB):** For mandatory stock backups, UFS LUN 0 `SHNGROOT` + `SHNGDATA` tail sizing (`tools/calc_sku_layout.py`), first-boot persistence activation, `tools/daily_driver_audit.py`, and full rollback to stock Android, see [`docs/PROVISIONING-GUIDE.md`](PROVISIONING-GUIDE.md).

## 1. Host Prerequisites

- **macOS** (Apple Silicon or Intel) with **Xcode 27.2** (`iPhoneOS27.2.sdk` & `MacOSX.sdk`, including `ld-classic` for arm64e kernel linking and `xcrun -sdk iphoneos metal`/`metallib` for Metal shaders)
- **Homebrew LLVM 20** (`clang`, `lld`, `llvm-objcopy`, `llvm-ar`) + **LLVM 21+ `llvm-as`** (for AIR / bitcode assembly in `AdrenoMetal` / `NativeMetal`), `python3` (3.11+), `dtc`, `mtools` (`mcopy`), `bison` (3.7+), `glslang` (`glslangValidator`), `meson` + `ninja` (for Mesa Turnip)
- **Rust `+1.98.0`** toolchain with **`rust-src`** component (`rustup component add rust-src`, required for `-Z build-std` arm64e iOS 27 `metal2vulkan` / `NativeMetal` builds)
- Upstream checkouts pinned in [`manifests/upstream-pins.json`](../manifests/upstream-pins.json), [`configs/unixnu.lock`](../configs/unixnu.lock), and `gpu-metal/adreno-metal/UPSTREAM-PIN.json`:
  - `UniXNU` @ `563595ab` (arm64e iPadOS 27.x build harness + `xnu-patches/unixnu-harness/`)
  - `mu_wide_platforms` @ `3e1d0520` (EDK2 PakalaPkg UEFI base) + `edk2` (`microsoft/mu_basecore` @ `cfb93724`)
  - `AdrenoMetal` @ `c9ebd2fb` + `metal2vulkan` @ `46e7cc96`
  - `mesa` @ `85fda3b36405bcaea8bffc64aa4f2651dc90770d`
  - `Ath12kWifi` @ `28de7b91` (with PR #9/#13/`61c3fac` + PR #14)

## 2. Prepare Your Local Inputs (Git-Ignored)

### 2.1 Apple iPadOS 27.2.1 (24B156) IPSW
1. Download the official IPSW `iPad17,1,iPad17,2,iPad17,3,iPad17,4_27.2.1_24B156_Restore.ipsw` for `iPad17,3` (`j820ap`).
2. Verify its SHA-256 matches `manifests/firmware-hashes.json` (`apple_ipados_24b156.ipsw.sha256`).
3. Extract `kernelcache.release.ipad17` (`kernelcache.im4p`) and decompress it to `kernelcache.im4p.decompressed` (verify SHA-256 against `apple_ipados_24b156.kernelcache_decompressed`).

### 2.2 TB322FC Vendor Firmware
Extract the required firmware files read-only from your own TB322FC device (reference baseline ZUXOS `1.5.10.259`; newer/older ZUXOS versions are tolerated with structural header validation — ELF magic for `.mbn`/`.elf`, `SSCPACK1` for `pack.bin`, Awinic ACF header, PE/COFF `.efi`, and non-empty size bounds — while emitting a warning if a digest differs from `1.5.10.259`; pass `--strict-hashes` or `STRICT_FW_HASHES=1` to require bit-exact `1.5.10.259` digests):

```bash
# View required extraction paths & reference SHA-256 expectations
python3 tools/extract-vendor-fw.py --print-commands

# Stage and validate from a local dump directory into ./local-inputs/firmware/
python3 tools/extract-vendor-fw.py --dump-dir /path/to/your/tb322fc-dump --out-dir ./local-inputs/firmware
```

### 2.3 Generate Build-Time Firmware Headers
Generate `drivers/adreno830/EldenAdreno830MetalFirmware.h` locally (git-ignored):

```bash
export ELDEN_FW_DIR="$PWD/local-inputs/firmware"
python3 tools/gen-firmware-headers.py   --fw-dir "$ELDEN_FW_DIR"   --out drivers/adreno830/EldenAdreno830MetalFirmware.h   --check-vendor
```

Optional AW88461 profile regeneration/verification from `aw882xx_acf.bin`:

```bash
python3 tools/gen-firmware-headers.py   --aw88461-acf "$ELDEN_FW_DIR/aw882xx_acf.bin"   --verify-aw88461 drivers/audio/EldenAw88461Profile.h
```

Optional sensors `SSCPACK1` pack assembly from your own TB322FC Android `/vendor/etc/sensors/`, `/mnt/vendor/persist/sensors/`, `/vendor/dsp/adsp/`, and `/sys/devices/soc0/`:

```bash
python3 tools/pack-sensors-sscpack.py \
  --vendor-sensors /path/to/vendor-etc-sensors \
  --persist-sensors /path/to/persist-sensors \
  --adsp-dsp /path/to/vendor-dsp-adsp \
  --soc0 /path/to/soc0 \
  --out "$ELDEN_FW_DIR/pack.bin"
```

## 3. Configure `local.toml`, Multi-SKU Identity & Defconfig

1. Copy `local.toml.example` → `local.toml` and populate your local directories.
2. In `local.toml` under `[device]` (or via environment variables):
   - Set `data_volume_uuid` (`ELDEN_DATA_UUID`) to your own APFS Data volume UUID on TB322FC UFS LUN 0 (never commit your real UUID).
   - **Per-unit `/chosen/unique-chip-id` (P1-1):** Generate and set a unique 64-bit hex `unique_chip_id` (`ELDEN_UNIQUE_CHIP_ID`, e.g. `0x$(openssl rand -hex 8)`) so `tools/pack_elden_system_gpu.py --unique-chip-id <hex64>` writes a unit-unique `/chosen/unique-chip-id` in the ADT. Every unit derives its Wi-Fi MAC, Bluetooth `BD_ADDR`, MobileGestalt `UDID`, and `SoftwareAES` local keys (`0x899`/`0x89c`/`0x8a4`) from this property.
   - **12 GB vs 16 GB RAM SKU (P1-3):** Set `sku_ram_gb = 12` (`ELDEN_SKU_RAM_GB=12`) on 12 GB TB322FC units to pass `--memory-class 7` (`--product-u32 device-perf-memory-class=7`), or leave `sku_ram_gb = 16` (`8`) on 16 GB units.
3. Compute your tablet's UFS LUN 0 `SHNGROOT` + `SHNGDATA` tail geometry with `python3 tools/calc_sku_layout.py --from-sgdisk <lun0-gpt.txt>` (see [`docs/PROVISIONING-GUIDE.md`](PROVISIONING-GUIDE.md)). `pack_elden_system_gpu.py` accepts any 4096-byte-aligned Data seed `>= 3 GiB` (covering 256 GB ~194 GiB, 512 GB ~432 GiB, and 1 TB ~911 GiB SKUs).
4. In your staged copy of `configs/elden-ufs_ipados27_display_defconfig`, replace the placeholder `CONFIG_XNU_OWNER_DATA_VOLUME_UUID="00000000-0000-0000-0000-000000000000"` with your own APFS Data volume UUID on TB322FC UFS LUN 0.

## 4. Build Userspace GPU Stack (`gpu-metal/`)

1. Apply all listed 52 `gpu-metal/mesa-patches/*.patch` patches listed in `gpu-metal/mesa-patches/adreno-compiler-inputs.json` (including `turnip-r35b-a830-errata-and-fixes.patch`) onto Mesa `85fda3b36405bcaea8bffc64aa4f2651dc90770d` (validated by `mesa_patch_identity.py`) and build `libvulkan_freedreno.dylib` via `build-turnip-darwin.py --target ios27`. The optional independent final-submit trace (`PIPELINE_DIAG=1`, with a freshly linked 52-patch plugin) remains off by default; it is not the heavy full diagnostic. See `FLUIDITY-R44-PIPELINE-SUBMIT-DIAG.md` for the current retrieval limitation and validation.
2. Compile `gpu-metal/adreno-metal/shaders/scanout_scale.metal` to `ScanoutScaleMetallib.h` via `tools/gen-scanout-metallib-header.sh` (`xcrun -sdk iphoneos metal` → `metallib` → `kScanoutScaleMetallib[]`).
3. Apply `gpu-metal/adreno-metal/bridge/patches/0065..0117` (51 patches) on top of `metal2vulkan` (`46e7cc96` + upstream `0063`–`0064`) and build `NativeAdrenoMetal.bundle` via `build-adreno-metal-bridge.py` and `build-adreno-metal-plugin.py` (production default `USE_GPU_V2=0`).
4. Optional next-wave GPU tracks:
   - **`AdrenoMetal` Runtime v2 portrait prototype (`gpu-metal/adreno-metal-v2/`):** see `READINESS-REPORT.md`, `build-v2-stage.py`, and `patches/` (`USE_GPU_V2=1` opt-in; portrait `rotation == 0` verified, landscape awaiting upstream `rotation != 0`).
   - **`NativeMetal` A830 direct driver (`gpu-metal/native-metal-a830/`):** apply `patches/feat-a830-ipados27-phase1-delta.patch` onto `UniXNU/NativeMetal` (`ed1ac63`) and run `python3 tools/check_ios27_target.py --require-mesa-host` (7/7 PASS).

## 5. Build UEFI Firmware (`uefi/`)

1. Overlay `uefi/overlays/` and `uefi/drivers/` onto pinned `mu_wide_platforms` + `UniXNUPkg` and apply `uefi/patches/uefi/*.patch` (including `0003-uefi-stuck-key-resilience.patch`).
2. Apply `uefi/patches/darwinboot/elden-ledger-and-appos.patch` onto upstream `UniXNU/DarwinBoot` (`5243c68`). This enables `WindowSize.h` up to 16 GiB (`0x400000000ULL`), the SHA-384-pinned 16 MiB `Cryptex1,AppOS` loader, and **12 GB RAM top-of-RAM trimming**: on 12 GB TB322FC units (high DDR ending at `0xb_0000_0000`, 10 GiB high + 2 GiB low, vs `0xc_0000_0000` on 16 GB), `DarwinBoot` clamps `WindowSize` (`Args->MemorySize`) down on a 2 MiB boundary (`0x37fe00000` → `0x27fe00000`) and updates `/chosen/dram-size` (`0xb_8000_0000` → `0xa_8000_0000`) so XNU's `start.s` never maps unpopulated PA `[0xb_0000_0000, 0xc_0000_0000)`, while 16 GB units retain the exact `0x37fe00000` window.
3. Place your own verified `uefi_pmic_dxe` blob (see `manifests/firmware-hashes.json`) into the local git-ignored `PatchedBinaries/` directory during EDK2 build.
4. Build `SILICIUM_UEFI-release-v2.fd` (includes `UniXNU` fastboot action + stuck-key resilience, `DarwinBoot` AppOS loader + 12 GB RAM trim, `EldenPayloadDxe`, and `ButtonsDxe`; excludes `EldenRamDiskDxe` and `UFSDxe`).

## 6. Build Stripped RELEASE Kernel & Boot Image

1. Stage XNU with the 117-patch `xnu-patches/arm64e-console-series` plus `xnu-patches/release/0001-release-xnu-compat.patch` and `0002-offline-reboot-and-keepalive.patch`.
2. Compile `drivers/adreno830/` (`libEldenAdreno830Metal.a`), `drivers/wifi/` (`libEldenAth12kPeach-24b156.a`), and `drivers/build-elden-buttons-audio-24b156.py` (Buttons + Audio + Sensors + Haptics + Bluetooth + USB-Host + Camera P1/P2/P3 + DP + microSD).
3. Run [`tools/build-release.sh`](../tools/build-release.sh) (test inputs first with `--dry-run`, or use [`tools/build-v37.sh`](../tools/build-v37.sh) for DEV v37 parity with `USE_GPU_V2=0` default), which invokes UniXNU `defconfig` → `build kernel` (`XNU_KERNEL_CONFIG=RELEASE`, `--local-module SoftwareAES=drivers/software-aes`, `--local-module XnuPrelink=kits/XnuPrelink`) → `prelink` (55-kext USB-Host + `lifs` + `com.apple.driver.FairPlayIOKit`, `missing=0`, `stubbed=5`) → `tools/pack_elden_system_gpu.py` (35/64 text-fixups incl. 2 Camera P1 DSC fixups + `--no-wallpaper-png` + `--memory-class <7|8>` + `--unique-chip-id <hex64>` + `/product` flags + ADT `/chosen/vmm-hide=<list>` + `unixnu.toml` with `elden-software-aes=1` and `timeout = 2`) → `build_phase2_image.py` and enforces the `<= 100,663,296` B (96 MiB) `boot_a/boot_b` active-slot limit.

## 7. Build Optional Companion Apps (`apps/`)

```bash
# Native UIKit one-tap fastboot utility (outputs build/EldenBoot.ipa, git-ignored)
bash apps/EldenBoot/build.sh
```

## 8. Safe Device Testing

Always validate new builds via RAM boot first:

```bash
fastboot boot out/24b156-release/ram.img
```

Before opening a pull request or publishing any changes, run:

```bash
python3 tools/ci-audit.py
```
