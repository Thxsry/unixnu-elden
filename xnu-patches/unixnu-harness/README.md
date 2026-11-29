<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# UniXNU Harness Delta (`ipados-27.2.1-24B156`)

This directory captures the clean-room local changes applied on top of upstream [`UniXNU/UniXNU`](https://github.com/UniXNU/UniXNU) (`563595abedfdfa413ad583b66b6176d82007e633`) to build and prelink the iPadOS 27.2.1 (`24B156`, `arm64e`) kernel for Lenovo Legion Y700 Gen 4 (`elden` / `TB322FC`):

- `unixnu-24b156-harness.patch`:
  - Raises `CS_TEXT_FIXUP_MAX` from `32` to `64` in `patches/xnu/native-text-fixup.patch` and `patches/xnu-12377/native-text-fixup.patch` (required by the 33+ runtime code-signing text fixups on 24B156).
  - Adds `ipados-27.2.1-24B156` to `GopFramebuffer` and `AppleKeyStoreState` `os_abi` lists in `components.toml`.
  - Updates `scripts/build-fileset-release-reference.py` (`XNU_KERNEL_CHAINED_FIXUPS=1` and `elden_`/`adreno830_`/`pagani_` reference stubs).
  - Compiles `NativeUfs.cpp` with `-Oz` in `scripts/build-sheng-source-storage.py` so the 55-kext `+FairPlayIOKit` prelink stays within `__TEXT_EXEC = 0xb90000`.
  - Updates `scripts/build-xnu-4k-baseline.sh` (`ELDEN_EARLY_OWNER_MANIFEST`, `OWNER_UNION_SYSTEMOS`, `-DELDEN_PID1_CACHE_UFS_COUNTERS=1`, and `XNU_EXTRA_LD_ARCHIVE_DEPS`).
  - Updates `scripts/unixnu/{components,kernel,profiles}.py` to support board `source_files` overrides and `native_only` profile gating.
- `profiles/os/ipados-27.2.1-24B156/`:
  - Complete OS profile (`profile.toml`, `configs/ipados.config`, `patches/xnu/series`, and 6 unified XNU 12377.121.6 compatibility patches).
- `scripts/policies/ipados-27.2.1-24B156/`:
  - `prelink-regression.json` plus `OS/verification.json` and `SystemOS/verification.json` metadata.
  - Note: binary `manifest.header.bin` and `trusted-key.bin` policy headers are intentionally excluded from this source-only repository and are generated locally from the user's own iPadOS 27.2.1 (`24B156`) IPSW via `UniXNU/VerifiedRoot`.

## Applying to an Upstream UniXNU Checkout

```bash
cd /path/to/UniXNU
git checkout 563595abedfdfa413ad583b66b6176d82007e633
git apply /path/to/unixnu-elden/xnu-patches/unixnu-harness/unixnu-24b156-harness.patch
cp -R /path/to/unixnu-elden/xnu-patches/unixnu-harness/profiles/os/ipados-27.2.1-24B156 profiles/os/
cp -R /path/to/unixnu-elden/xnu-patches/unixnu-harness/scripts/policies/ipados-27.2.1-24B156 scripts/policies/
```
