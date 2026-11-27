# System Architecture — UniXNU-Elden (TB322FC / SM8750P)

## 1. Boot Chain

```text
Qualcomm ABL (Fastboot / boot_a <= 96 MiB)
  └── Android Boot Image v4 (ram.img)
        ├── BootShim (AArch64 entry stub, uefi/overlays/mu_wide_platforms/BootShim)
        ├── SILICIUM_UEFI-release.fd (EDK2 / mu_wide_platforms PakalaPkg)
        │     ├── ButtonsDxe (volume-key menu navigation)
        │     ├── EldenPayloadDxe (embedded LZ4/FAT16 payload volume)
        │     ├── UniXNU + UniXNUDxe (boot menu + native PSCI "Reboot to Fastboot")
        │     └── DarwinBoot (ADT assembly, DRAM window + outside-memory adoption, AppOS loader)
        └── Embedded FAT16 Payload (payload.img)
              ├── EFI/UniXNU/unixnu.toml
              ├── Payloads/kernel.macho (RELEASE_ARM64_BCM2837 prelinked MH_FILESET)
              ├── Payloads/scratch-data.img
              └── Userspace addons (NativeAdrenoMetal.bundle, Turnip, wpa_supplicant, AppSync, pack.bin, vpu35_4v.mbn)
```

## 2. XNU arm64e 4 KiB Kernel & Patch Architecture (`xnu-patches/`)

The kernel runs Apple's `xnu-12377` base patched with the curated 108-patch `arm64e-console-series` plus 2 release patches (`release/0001-release-xnu-compat.patch`, `release/0002-offline-reboot-and-keepalive.patch`):

- **47-bit User VA on 4 KiB pages:** Keeps PAC signature bits above iOS/iPadOS 27 Objective-C `ISA_MASK`.
- **16 GiB DRAM Adoption:** 48-page bootstrap tables + `/chosen/darwinboot-memory-excluded` holes + `/chosen/darwinboot-memory-outside` adoption + 16 GiB zone map VA budget.
- **Darwin 27 / 24B156 ABI Compatibility:** `posix_spawnattr` iOS 27 layout, `vm_statistics64` REV6 (416 B), `EVFILT_WORKLOOP` discover-only bit `0x200`, `security.mac.lockdown_mode_state_public` sysctl, 32 KiB-aligned kernel stacks for stock AMFI DER validation.
- **Storage & Mount Topology:** Read-only UFS LUN 0 verified `OS` + union `SystemOS` + AuthAPFS-authorized `AppOS` + deterministic RFC 4122 v5 `ATTR_VOL_UUID` bindfs graft for `/System/Cryptexes/OS` + persistent APFS `Data` with xattr-backed data-protection class emulation.
- **Offline Reliability:** `PE_halt_restart` + `kern.elden_reboot_action` PSCI reset to fastboot, hardware watchdog keepalive (`elden-wdog-keepalive=1`), and progressive TSENS-coupled CPU DVFS (`cpugov=3`).

## 3. Graphics & Display Pipeline

```text
iPadOS Apps / SpringBoard / QuartzCore / CoreAnimation / MPSGraph
  ├── Metal / GLES / CoreAnimation
  │     └── NativeAdrenoMetal.bundle (MIT)
  │           ├── NativeBridgeMetalFrontend (.mm) — Apple4 compute imageblock + IOSurface scanout
  │           ├── metal2vulkan (Rust, GPL-2.0+/LGPL-3.0+) — AIR/GLIR -> SPIR-V (patches 0065..0096)
  │           └── libvulkan_freedreno.dylib (Mesa Turnip, MIT, 37 Darwin KMD patches)
  ├── IOGPUFamily / NativeAdreno UserClient (PAC-audited vtables, zero-copy IOConnectMapMemory64)
  ├── drivers/adreno830 (MIT) — GMU/HFI, 4K Stage-1 SMMU, ZAP, IFPC, fast-ramp DCVS
  └── drivers/backlight-lcd — GPU direct-flip 10-bit P3 scanout + Dual-DSI sleep/wake + AW99706
```

## 4. Peripheral & DSP Subsystems

- **Audio (`drivers/audio/`):** `EldenAudioDevice` subclasses stock `IOAudio2Device` with build-time PAC vtable verification (197/197 slots), routing PCM over AudioReach + SoundWire to dual AW88461 Smart PAs and capturing from WCD9395 dual analog microphones.
- **Sensors (`drivers/sensors/`):** `EldenFastRpc` + `EldenSensorsSmmu` + `EldenSscPackFs` communicate with the Hexagon ADSP/SSC using the stock sensor registry (`pack.bin`) and publish 6 native `IOHIDEventService` classes.
- **Connectivity (`drivers/wifi/`, `drivers/bluetooth/`):** Shared WCN7861 power sequencing (`WcnSharedPower`) coordinates PCIe Wi-Fi 7 (`ath12k`/MHI/QRTR) and GENI UART Bluetooth (Phase 1), reading vendor firmware strictly read-only from UFS LUN 4 stock partitions (`modem_a`, `bluetooth_a`) with SHA-256 verification.
- **Video & Storage (`drivers/iris-vpu/`, `drivers/sdcard/`):** Iris VPU35 hardware decode exposes H.264/HEVC decoding to VideoToolbox, while SDHC2 exposes removable microSD storage to stock `com.apple.filesystems.lifs`.
