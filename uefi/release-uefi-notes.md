# Stripped Release UEFI Composition (`SILICIUM_UEFI-release.fd`)

The offline RELEASE UEFI firmware image (`4,194,304` bytes) is built from pinned `mu_wide_platforms` (`PakalaPkg` / `lenovo-y700g4`) + `UniXNUPkg` + `DarwinBoot` with the text-only overlays in `uefi/overlays/` and patches in `uefi/patches/uefi/`:

- **Included modules:**
  - `UniXNU` (`9b665204-a133-47a2-9396-9e2b370a4e25`) — with `elden-fastboot-menu-action.patch` (native `"Reboot to Fastboot"` menu entry via PSCI `SYSTEM_RESET2`).
  - `UniXNUDxe` (`29b950cf-586d-49ea-9d71-f88645ccdaf6`)
  - `DarwinBoot` (`1b64af87-8415-4b57-9b16-680d70913b9f`) — with AppOS loader support and outside-memory adoption.
  - `EldenPayloadDxe` (`8c2f0d5e-41b7-4e63-9a2d-5f6b8c1e3a70`) — embedded FAT16 payload channel without debug handoff watchdog.
  - `ButtonsDxe` (`5bd181db-0487-4f1a-ae73-820e165611b3`) — volume-key boot menu navigation.
- **Intentionally omitted modules:** `EldenRamDiskDxe`, `UniXNURamDiskDxe`, `UFSDxe`, and phase-1 test payloads.
- **Proprietary vendor DXE policy:** No Qualcomm/OEM `.efi` binaries are shipped in `uefi/overlays/`. Extract the required PMIC DXE from your own TB322FC `uefi_a` partition and verify its SHA-256 against `manifests/firmware-hashes.json` (`vendor_blobs.uefi_pmic_dxe`) before building EDK2.
