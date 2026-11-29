# Stripped Release UEFI Composition (`SILICIUM_UEFI-release.fd`)

The offline RELEASE UEFI firmware image (`4,194,304` bytes) is built from pinned `mu_wide_platforms` (`PakalaPkg` / `lenovo-y700g4`) + `UniXNUPkg` + `DarwinBoot` with the text-only overlays in `uefi/overlays/` and patches in `uefi/patches/uefi/`:

- **Included modules:**
  - `UniXNU` (`9b665204-a133-47a2-9396-9e2b370a4e25`) — with `elden-fastboot-menu-action.patch` (native `"Reboot to Fastboot"` menu entry via PSCI `SYSTEM_RESET2`).
  - `UniXNUDxe` (`29b950cf-586d-49ea-9d71-f88645ccdaf6`)
  - `DarwinBoot` (`1b64af87-8415-4b57-9b16-680d70913b9f`) — with AppOS loader support and outside-memory adoption.
  - `EldenPayloadDxe` (`8c2f0d5e-41b7-4e63-9a2d-5f6b8c1e3a70`) — embedded FAT16 payload channel without debug handoff watchdog.
  - `ButtonsDxe` (`5bd181db-0487-4f1a-ae73-820e165611b3`) — volume-key boot menu navigation.
- **Intentionally omitted modules:** `EldenRamDiskDxe`, `UniXNURamDiskDxe`, `UFSDxe`, and phase-1 test payloads.
- **Proprietary vendor DXE policy:** No Qualcomm/OEM `.efi` binaries are shipped in `uefi/overlays/`. To extract `PmicDxeLA.efi` (`274,432` bytes, SHA-256 `e34f2478c1719c5c53fe25255b6d6ec0a20ca544eade294b83e86185f861694a`) from your own TB322FC:
  1. Read-only dump the stock `uefi_a` partition from your device (`dd if=/dev/block/by-name/uefi_a of=uefi_a.img` or via EDL/fastboot backup).
  2. Open `uefi_a.img` with `UEFITool` (`UEFIExtract`) or `uefi-firmware-parser` (`uefi-firmware-parser -e -o uefi_fv_out uefi_a.img`) to unpack the embedded Qualcomm UEFI Firmware Volume (FV) and locate the `PmicDxe` / `PmicDxeLA` PE32 (`PE32 image section`) payload.
  3. Verify the extracted binary matches `manifests/firmware-hashes.json` (`vendor_blobs.uefi_pmic_dxe`, `python3 tools/extract-vendor-fw.py --dump-dir <dir>`).
  4. Place the verified binary at `Platforms/PakalaPkg/Device/lenovo-y700g4/PatchedBinaries/PmicDxeLA.efi` (referenced by `PmicDxeLa.inf`; on case-sensitive Linux filesystems ensure the filename matches `PmicDxeLa.inf`) before invoking `uefi/scripts/build_phase2_firmware.py` / `build_direct_edk2.py`.
- **DarwinBoot delta:** Apply `uefi/patches/darwinboot/elden-ledger-and-appos.patch` onto upstream `UniXNU/DarwinBoot` (`5243c68`) before building EDK2 to enable the SHA-384-pinned 16 MiB `Cryptex1,AppOS` loader and memory ledger guards.
