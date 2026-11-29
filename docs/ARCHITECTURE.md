# System Architecture — UniXNU-Elden (TB322FC / SM8750P)

## 1. Boot Chain

```text
Qualcomm ABL (Fastboot / boot_a <= 96 MiB)
  └── Android Boot Image v4 (ram.img)
        ├── BootShim (AArch64 entry stub, uefi/overlays/mu_wide_platforms/BootShim)
        ├── SILICIUM_UEFI-release-v2.fd (EDK2 / mu_wide_platforms PakalaPkg)
        │     ├── ButtonsDxe (volume-key menu navigation + stuck-key resilience)
        │     ├── EldenPayloadDxe (embedded FAT32 payload volume)
        │     ├── UniXNU + UniXNUDxe (2 s boot menu + native PSCI "Reboot to Fastboot")
        │     └── DarwinBoot (ADT assembly, DRAM window + outside-memory adoption, AppOS loader)
        └── Embedded FAT32 Payload (payload.img)
              ├── EFI/UniXNU/unixnu.toml (timeout = 2)
              ├── Payloads/kernel.macho (RELEASE_ARM64_BCM2837 prelinked 55-kext MH_FILESET: +FairPlayIOKit)
              ├── Payloads/scratch-data.img
              └── Userspace addons (NativeAdrenoMetal.bundle, Turnip, wpa_supplicant, AppSync, pack.bin, vpu35_4v.mbn)
```

## 2. XNU arm64e 4 KiB Kernel & Patch Architecture (`xnu-patches/`)

The kernel runs Apple's `xnu-12377` base patched with the curated 110-patch `arm64e-console-series` plus 2 release patches (`release/0001-release-xnu-compat.patch`, `release/0002-offline-reboot-and-keepalive.patch`):

- **47-bit User VA on 4 KiB pages:** Keeps PAC signature bits above iOS/iPadOS 27 Objective-C `ISA_MASK`.
- **16 GiB DRAM Adoption:** 48-page bootstrap tables + `/chosen/darwinboot-memory-excluded` holes + `/chosen/darwinboot-memory-outside` adoption + 16 GiB zone map VA budget.
- **Darwin 27 / 24B156 ABI Compatibility:** `posix_spawnattr` iOS 27 layout, `vm_statistics64` REV6 (416 B), `EVFILT_WORKLOOP` discover-only bit `0x200`, `security.mac.lockdown_mode_state_public` sysctl, 32 KiB-aligned kernel stacks for stock AMFI DER validation, and NECP signing-id policy retry.
- **Storage & Mount Topology:** Read-only UFS LUN 0 verified `OS` + union `SystemOS` (with `MNT_UNION` `/` fsid/devid/vol-UUID unification and 64 MiB `.vroot` cache + 6-worker parallel `cs_native4k_prepare`) + AuthAPFS-authorized `AppOS` + deterministic RFC 4122 v5 `ATTR_VOL_UUID` bindfs graft for `/System/Cryptexes/OS` + persistent APFS `Data` with xattr-backed data-protection class emulation.
- **Power & Offline Reliability:** `PE_halt_restart` + `kern.elden_reboot_action` PSCI reset to fastboot, hardware watchdog keepalive (`elden-wdog-keepalive=1`), progressive TSENS-coupled CPU DVFS (`cpugov=3`), permanent RTC auto-reanchor, and SM8750 Oryon PSCI 1.1 hierarchical idle (`C4/CL5/SS3`).

## 3. Graphics & Display Pipeline

```text
iPadOS Apps / SpringBoard / QuartzCore / CoreAnimation / MPSGraph
  ├── Metal / GLES / CoreAnimation
  │     ├── NativeAdrenoMetal.bundle (v1 prod default, MIT)
  │     │     ├── NativeBridgeMetalFrontend (.mm) — Apple1..Apple5 + compute imageblock + scanoutSeedBump
  │     │     ├── metal2vulkan (Rust, GPL-2.0+/LGPL-3.0+) — AIR/GLIR -> SPIR-V (patches 0065..0117)
  │     │     └── libvulkan_freedreno.dylib (Mesa Turnip, MIT, 49 Darwin KMD patches incl. R35b 16/16 A830 errata)
  │     ├── Staged Runtime v2 (gpu-metal/adreno-metal-v2/, opt-in USE_GPU_V2=1; portrait live-verified, landscape awaiting rotation!=0)
  │     └── Staged NativeMetal A830 (gpu-metal/native-metal-a830/, MIT; Phase 1 7/7 green: a8xx_*, air-to-nir, pm4-a830)
  ├── IOGPUFamily / NativeAdreno UserClient (PAC-audited vtables, zero-copy IOConnectMapMemory64)
  ├── drivers/adreno830 (MIT) — GMU/HFI, 4K Stage-1 SMMU, ZAP, IFPC + full GPU_CX collapse, fast-ramp DCVS
  └── drivers/backlight-lcd — GPU direct-flip 10-bit P3 scanout + Dual-DSI sleep/wake + Display Level A + AW99706
```

## 4. Peripheral & DSP Subsystems

- **Audio (`drivers/audio/`):** `EldenAudioDevice` subclasses stock `IOAudio2Device` with build-time PAC vtable verification (197/197 slots), routing PCM over AudioReach + SoundWire to dual AW88461 Smart PAs and capturing from WCD9395 dual analog microphones with idle TX suspend.
- **Sensors (`drivers/sensors/`):** `EldenFastRpc` + `EldenSensorsSmmu` + `EldenSscPackFs` communicate with the Hexagon ADSP/SSC using the stock sensor registry (`pack.bin`) and publish 6 native `IOHIDEventService` classes.
- **Connectivity (`drivers/wifi/`, `drivers/bluetooth/`, `drivers/bluetooth-p2/`):** Shared WCN7861 power sequencing (`WcnSharedPower`) coordinates PCIe Wi-Fi 7 (`ath12k`/MHI/QRTR + WMI PS + PCIe0 L1SS/MHI M2) and GENI UART Bluetooth (Phase 1 + Phase 2 `com.apple.uart.sk.bluetooth` + IBS sleep), reading vendor firmware strictly read-only from UFS LUN 4 stock partitions (`modem_a`, `bluetooth_a`) with SHA-256 verification.
- **Video, Cameras, USB-Host & Storage (`drivers/iris-vpu/`, `drivers/camera*`, `drivers/usbc-host*`, `drivers/sdcard/`):** Iris VPU35 exposes H.264/HEVC hardware decode & encode to VideoToolbox; Dual Camera Phase 2 captures live RAW10 RDI DMA frames via `CSIPHY3/4` + `CSID-980`/`IFE`; `EldenUsbXhciDevice` bridges `AppleUSBXHCI`; SDHC2 exposes removable microSD storage to prelinked stock `com.apple.filesystems.lifs`.
