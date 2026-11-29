# Multi-SKU Provisioning Guide — TB322FC (`elden`) iPadOS 27.2.1 (`24B156`)

> **Strict Source-Only Policy:** This repository contains source code, patches, tooling, and integrity manifests only. **ZERO Apple, Qualcomm, Lenovo, Awinic, or Novatek binaries are redistributed.** You must supply your own official Apple iPadOS 27.2.1 (`24B156`) Restore IPSW and vendor firmware extracted from your own Lenovo Legion Y700 Gen 4 (`TB322FC`).

This guide walks an external developer through safely provisioning a stock Android **Lenovo Legion Y700 Gen 4 (`TB322FC`)** across all factory RAM/storage SKUs (`12 GB + 256 GB`, `16 GB + 512 GB`, `16 GB + 1 TB`) to boot iPadOS 27.2.1 (`24B156`, `arm64e`) with verified read-only UFS root windows (`SHNGROOT`) and a dynamic, multi-unit persistent APFS `Data` store (`SHNGDATA`).

For building the kernel, GPU stack, UEFI firmware, and `ram.img` itself, see [`docs/BUILD-GUIDE.md`](BUILD-GUIDE.md).

---

## Hardware & SKU Compatibility Matrix

Target SoC: **Qualcomm Snapdragon 8 Elite (`SM8750P` / Pakala)**  
Reference Stock Android Baseline: **ZUXOS `1.5.10.259` (Android 15)**  
UFS LUN 0 Logical Block Size: **`4096` bytes**

| TB322FC SKU | RAM (`LPDDR5X`) | Reference LUN 0 Last LBA | Reference `userdata` LBA Range (4 KiB) | Reference `userdata` Capacity | Auto-Max `Data` (`log-reserve=0`) | Auto-Max `Data` (`log-reserve=1024`) | Status |
| --- | --- | --- | --- | --- | --- | --- | --- |
| **`12 GB + 256 GB`** | 12 GiB | `60,900,000` | `5,972,392 .. 60,899,995` | ~209.53 GiB | **194 GiB** | **193 GiB** | Supported (measure exact LUN 0 GPT on your unit) |
| **`16 GB + 512 GB`** | 16 GiB | `123,400,000` | `5,972,392 .. 123,399,995` | ~447.95 GiB | **432 GiB** | **431 GiB** | Supported (measure exact LUN 0 GPT on your unit) |
| **`16 GB + 1 TB`** | 16 GiB | `248,838,143` | `5,972,392 .. 248,838,138` | ~926.46 GiB | **911 GiB** | **910 GiB** | Reference bring-up unit |

> **Important Notes on SKU Differences:**
> 1. **Measure your own UFS geometry:** UFS 4.0 LUN 0 total sector counts vary slightly across NAND suppliers (SK Hynix, Samsung, Micron, Kioxia) even within the same nominal SKU. Always run `tools/calc_sku_layout.py` against your own tablet's `sgdisk -p /dev/block/sda` or `parted /dev/block/sda unit s print` output before sizing the persistent APFS Data seed.
> 2. **12 GiB vs. 16 GiB RAM & Per-Unit Identity:** With `uefi/patches/darwinboot/elden-ledger-and-appos.patch`, `DarwinBoot` computes the actual UEFI top of usable RAM (`0xb_0000_0000` on 12 GB vs `0xc_0000_0000` on 16 GB), clamps `WindowSize` (`Args->MemorySize`) down on a 2 MiB boundary (`0x37fe00000` -> `0x27fe00000` on 12 GB) so XNU never maps unpopulated PA `[0xb_0000_0000, 0xc_0000_0000)`, and dynamically trims `/chosen/dram-size` (`0xb_8000_0000` -> `0xa_8000_0000`) while keeping 16 GB units at the exact `0x37fe00000` window. When packing, set `ELDEN_SKU_RAM_GB=12` (or `--memory-class 7` / `--product-u32 device-perf-memory-class=7`) for 12 GB SKUs (vs `8` on 16 GB), and ALWAYS supply a per-unit `--unique-chip-id <hex64>` (`ELDEN_UNIQUE_CHIP_ID`) so each tablet gets a unique Wi-Fi MAC, Bluetooth `BD_ADDR`, MobileGestalt `UDID`, and `SoftwareAES` local key.
> 3. **Runtime Multi-SKU Safety Gate (`ShengUfs/EldenDataWindow.h`):** `NativeUfs` does **not** hardcode single-unit GPT hashes or fixed 1 TB LBAs. Before opening any persistent write window (`data-persist=2`), the kernel independently enforces three fail-closed invariants:
>    - **Invariant 1 (Dual-GPT CRC32):** Primary GPT (LBA `1`) and Backup GPT (LBA `lunLastLba`) headers and entry arrays must have valid IEEE 802.3 CRC32s, matching Disk GUIDs/geometry, and byte-identical entry tables.
>    - **Invariant 2 (Unique `userdata` + `SHNGROOT` Self-Checksum):** All GPT entries must be non-overlapping; `userdata` must be unique; and LBA `userdataFirst` must carry an intact `SHNGROOT` v1/v2 superblock whose 4,064-byte SHA-256 matches bytes `4064..4095`.
>    - **Invariant 3 (Non-Overlapping Tail Window + SCSI Write Gate):** The persistent `Data` tail window (`[data_first_lba, userdataLast + 1 - reserve_blocks)`) must remain strictly `>= 4 MiB` (`1,024` 4 KiB blocks) above the end of `SHNGROOT` and within 32-bit SCSI LBA bounds. Every runtime SCSI command is gated to LUN 0 `WRITE(10)` with FUA (`0x08`) inside `[data_first_lba, data_end_lba)` or `SYNCHRONIZE CACHE(10)` (`0x35`).

### Prerequisites

1. **Unlocked Bootloader:**
   - Enable *Developer Options → OEM Unlocking* and *USB Debugging* in stock ZUXOS Android.
   - Reboot into bootloader (`adb reboot bootloader`) and complete Lenovo's official unlock flow (`fastboot flashing unlock`).
   - **Warning:** Unlocking the bootloader performs a factory wipe of Android `userdata`. Back up personal Android files first.
2. **Active A/B Slot Support (`_a` / `_b`) & ZUXOS OTA Tolerance:**
   - Check your active Android slot in fastboot:
     ```bash
     fastboot getvar current-slot
     ```
   - `NativeUfs` (`drivers/ufs/EldenSlotAb.h`) automatically inspects the LUN 4 GPT active attribute bit on `boot_a` / `boot_b` (`ELDEN-UFS: active_slot=_a` or `_b`) and resolves `modem` / `bluetooth` via `native_ufs_part_find_ab()` (preferring the active slot and falling back to the inactive slot if absent).
   - The on-device loaders (`EldenWifi24B156`, `EldenBtUfsFirmware`, `AdspFirmware24B156`) and build-time/runtime loaders (`Adreno830Start`, `EldenIris24B156`, `EldenTouchProbe`) also tolerate non-reference ZUXOS OTA firmware revisions while preserving structural/ELF/Novatek checksum checks and Qualcomm TZ PAS authentication.
   - **Action:** Still back up **both** `_a` and `_b` slots in Step 0, and always confirm `fastboot getvar current-slot` before permanently flashing `boot_<slot>`.
3. **Host Tools:**
   - **macOS** (required for APFS `hdiutil`/`diskutil` seed creation, `aea` IPSW decryption, and Xcode/LLVM kernel builds), Android `platform-tools` (`adb`, `fastboot`), `python3` (3.11+), `sgdisk` (on-device recovery or host), and `mtools`.

---

## Step 0: Mandatory Full Stock Backup

**Do NOT write to `userdata`, `boot_a`, or any GPT sector until you have a verified offline backup of your tablet's factory partitions.**

The `persist` partition on LUN 0 holds irreplaceable, unit-unique factory calibration data (sensor trim offsets, Wi-Fi/Bluetooth MAC addresses, and DRM/Widevine keys). No public firmware package can recreate a lost `persist` partition.

### Partitions to Back Up

| Partition(s) | UFS LUN | Why Backup Is Mandatory |
| --- | --- | --- |
| `gpt-primary.bin` + `gpt-backup.bin` + `sgdisk -p` | LUN 0 | Exact factory partition table & `userdata` LBA geometry |
| `persist` | LUN 0 | Unit-unique sensor calibration, wireless MACs, factory trim |
| `proinfo`, `lenovolock`, `metadata` | LUN 0 | Device identity and Android F2FS encryption metadata |
| `modem_a`, `modem_b` | LUN 4 | WCN7861 Wi-Fi 7 (`image/peach/*`) & Hexagon ADSP split-MDT firmware |
| `bluetooth_a`, `bluetooth_b` | LUN 4 | WCN7861 Bluetooth (`image/brh*`) firmware |
| `uefi_a`, `uefi_b` | LUN 4 | Stock Qualcomm UEFI FV (source of `uefi_pmic_dxe`) |
| `boot_a`, `boot_b`, `vbmeta_a`, `vbmeta_b`, `recovery_a`, `recovery_b` | LUN 4 | Required for clean rollback to stock Android |

### Option A: Root ADB Backup from Compatible Recovery (TWRP)

Boot a compatible TB322FC recovery image via RAM boot (`fastboot boot recovery.img`), disable MTP, unmount `/data` and `/metadata`, and pull raw partition images to an external backup directory:

```bash
BACKUP_DIR="./tb322fc-stock-backup"
mkdir -p "$BACKUP_DIR"

# 1. Capture human-readable GPT geometry (4096-byte sectors) and raw primary/backup GPT
adb shell "sgdisk -p /dev/block/sda" > "$BACKUP_DIR/lun0-gpt.txt"
adb shell "parted -m /dev/block/sda unit s print" > "$BACKUP_DIR/lun0-parted.txt"
adb exec-out "dd if=/dev/block/sda bs=4096 count=6 2>/dev/null" > "$BACKUP_DIR/gpt-primary.bin"

TOTAL_SECTORS=$(adb shell "blockdev --getsize64 /dev/block/sda" | tr -d '\r')
TOTAL_4K=$((TOTAL_SECTORS / 4096))
adb exec-out "dd if=/dev/block/sda bs=4096 skip=$((TOTAL_4K - 5)) count=5 2>/dev/null" > "$BACKUP_DIR/gpt-backup.bin"

# 2. Back up critical stock partitions (both _a and _b slots)
for part in \
  persist proinfo lenovolock metadata \
  modem_a modem_b bluetooth_a bluetooth_b uefi_a uefi_b \
  boot_a boot_b vbmeta_a vbmeta_b recovery_a recovery_b; do
  echo "Backing up ${part}..."
  adb exec-out "dd if=/dev/block/by-name/${part} bs=1048576 2>/dev/null" > "$BACKUP_DIR/${part}.img"
  EXP=$(adb shell "blockdev --getsize64 /dev/block/by-name/${part}" | tr -d '\r')
  GOT=$(wc -c < "$BACKUP_DIR/${part}.img" | tr -d ' ')
  if [ "$GOT" != "$EXP" ]; then
    echo "ERROR: size mismatch for ${part} (got ${GOT}, expected ${EXP})" >&2
    exit 1
  fi
done

# 3. Record SHA-256 checksums for offline verification
(cd "$BACKUP_DIR" && shasum -a 256 *.img *.bin *.txt > SHA256SUMS.txt)
```

*(Optional)* If you want to restore your exact existing Android installation later without a factory wipe, also back up `userdata` alongside `metadata` while `/data` is unmounted (`dd if=/dev/block/by-name/userdata bs=1048576`).

### Option B: Qualcomm EDL (9008) Fallback

If root recovery ADB is unavailable, you may read the same partitions read-only using an EDL client (`edl`) with a compatible SM8750 firehose loader (`edl printgpt --lun=0`, `edl r persist persist.img --lun=0`, `edl r modem_a modem_a.img --lun=4`, etc.). Always verify byte sizes and SHA-256 digests before proceeding.

---

## Step 1: Extract Your Device's Own Stock Firmware Blobs

While your TB322FC is running stock Android (or from your Step 0 local partition dumps), extract the vendor firmware files required at build time:

### 1.1 GPU, Audio, Touch, Video & UEFI Blobs

```bash
export ELDEN_FW_DIR="$PWD/local-inputs/firmware"

# Inspect required device paths & SHA-256 expectations
python3 tools/extract-vendor-fw.py --print-commands

# Pull read-only over adb from stock Android (or use --dump-dir /path/to/local/dump)
python3 tools/extract-vendor-fw.py --adb --out-dir "$ELDEN_FW_DIR"

# Generate build-time Adreno 830 header (git-ignored) and verify static vendor blobs
python3 tools/gen-firmware-headers.py \
  --fw-dir "$ELDEN_FW_DIR" \
  --out drivers/adreno830/EldenAdreno830MetalFirmware.h \
  --check-vendor
```

- Extract `PmicDxeLA.efi` (`uefi_pmic_dxe`) PE32 section from your Step 0 `uefi_a.img` Firmware Volume (using UEFITool or `uefi-firmware-parser`), verify it against `manifests/firmware-hashes.json`, and stage it into `Platforms/PakalaPkg/Device/lenovo-y700g4/PatchedBinaries/PmicDxeLA.efi` when building `SILICIUM_UEFI-release-v2.fd`.
- **No extraction needed for Wi-Fi 7 / Bluetooth / ADSP:** At XNU boot time, `NativeUfs` detects the active Android A/B slot (`EldenSlotAb.h`) and reads `image/peach/*`, `image/brh*`, `image/tmel_peach_20.elf`, and `image/adsp*.bNN` strictly **read-only** from your tablet's active-slot UFS LUN 4 `modem_{a,b}` / `bluetooth_{a,b}` partitions (with inactive-slot fallback and ZUXOS OTA revision tolerance).

### 1.2 Unit-Specific Sensor Calibration (`pack-sensors-sscpack.py`)

The Hexagon ADSP/SSC sensor hub driver (`drivers/sensors/EldenSscPackFs.c`) mounts a read-only `SSCPACK1` archive (`sensors/pack.bin`) with an in-RAM writable overlay for `/mnt/vendor/persist/sensors/`.

Because `/mnt/vendor/persist/sensors/` stores **per-unit factory sensor calibration** (accelerometer/gyroscope bias, ALS/proximity/Hall calibration, and `/sys/devices/soc0` hardware descriptors), you should assemble `pack.bin` from **your own tablet** rather than reusing another unit's dump:

```bash
SENSOR_SRC="./local-inputs/sensor-dump"
mkdir -p "$SENSOR_SRC"

# Pull read-only sensor configs, per-unit calibration, and soc0 descriptors from stock Android / recovery
adb shell "tar -cf - -C / vendor/etc/sensors" > "$SENSOR_SRC/vendor-etc-sensors.tar"
adb shell "tar -cf - -C / mnt/vendor/persist/sensors" > "$SENSOR_SRC/persist-sensors.tar"
adb shell "for f in chip_family family hw_platform machine platform_subtype platform_subtype_id revision soc_id; do \
  printf '%s=%s\n' \"\$f\" \"\$(cat /sys/devices/soc0/\$f 2>/dev/null)\"; done" > "$SENSOR_SRC/soc0.txt"

# Assemble your unit's SSCPACK1 pack.bin
python3 tools/pack-sensors-sscpack.py \
  --vendor-tar "$SENSOR_SRC/vendor-etc-sensors.tar" \
  --persist-tar "$SENSOR_SRC/persist-sensors.tar" \
  --soc0 "$SENSOR_SRC/soc0.txt" \
  --out "$ELDEN_FW_DIR/pack.bin"

# Verify SSCPACK1 header magic
head -c 8 "$ELDEN_FW_DIR/pack.bin" && echo
```

> **Note on `pack.bin` SHA-256:** Static `/vendor/firmware/*` blobs (`gen80000_*`, `aw882xx_acf.bin`, `novatek_ts_csot_3k_fw.bin`, `vpu35_4v.mbn`) are identical across all TB322FC units running ZUXOS `1.5.10.259` and MUST match `manifests/firmware-hashes.json` bit-for-bit. Your unit-built `pack.bin` includes your own unit's factory calibration from `persist`, so its SHA-256 will legitimately differ from the reference unit recorded in `manifests/firmware-hashes.json`; pass your own `pack.bin` via `--sensors-pack "$ELDEN_FW_DIR/pack.bin"`.

---

## Step 2: Obtain Donor iPadOS 27.2.1 (`24B156`) IPSW & Assemble `SHNGROOT` Root Image

1. **Acquire the official donor IPSW locally:**
   - Obtain the official Apple Restore IPSW for **`iPad17,3` (`j820ap`) — iPadOS `27.2.1` (`24B156`)** (`iPad17,1,iPad17,2,iPad17,3,iPad17,4_27.2.1_24B156_Restore.ipsw`).
   - Verify its byte length and SHA-256 locally against `manifests/firmware-hashes.json` (`apple_ipados_24b156.ipsw`).
   - Place the IPSW in `./local-inputs/ipados-27.2.1-24B156/` (git-ignored).

2. **Understand the `SHNGROOT` v2 & `AppOS` layout:**
   `userdata-root.img` sits at the very start of LUN 0 `userdata` (`userdata_first`). Its format (parsed by `ShengUfs/RootLayout.h` and verified by `ShengUfs/EldenDataWindow.h`) is:

   ```text
   0x000000  SHNGROOT superblock (4096 B, little-endian), zero-padded to 1 MiB:
               [0..7]     Magic "SHNGROOT"
               [8..11]    u32 version (1 = windows only; 2 = windows + .vroot objects)
               [12..15]   u32 entry_count (v1: 1..4; v2: 1..8)
               [16..23]   u64 image_bytes (4096-byte aligned total SHNGROOT image size)
               [24..]     entry_count x 128 B descriptors:
                            name[32], offset(u64), size(u64), block_size(u32), flags(u32), sha256[32], reserved[40]
                            - Block windows:  block_size=512,  flags=1 ("OS", "SystemOS")
                            - Kernel objects: block_size=4096, flags=3 ("OS.vroot", "SystemOS.vroot")
               [4064..4095] SHA-256 self-checksum covering bytes 0..4063
   0x100000  Window "OS"             (unchanged IPSW OS raw disk image, 1 MiB aligned)
   ...       Window "SystemOS"       (unchanged IPSW Cryptex1,SystemOS raw image, 1 MiB aligned)
   ...       Object "OS.vroot"       (4 KiB block SHA-256 table for OS, 1 MiB aligned)
   ...       Object "SystemOS.vroot" (4 KiB block SHA-256 table for SystemOS, 1 MiB aligned)
   ```

   - **Where `AppOS` lives:** On `24B156`, `Cryptex1,AppOS` (16 MiB, mounted at `/System/Cryptexes/App`) is **not** stored as a UFS `userdata` window. Instead, it is staged inside the boot payload FAT volume as `EFI/UniXNU/Payloads/kernel.macho.appos` (`DarwinBoot` verifies its SHA-384 against the `BuildManifest.plist` pin and maps it via `/chosen/memory-map/AppOS` for `NativeRamBlock`/`EldenAppOS`).

3. **Generate owner-signed VerifiedRoot policies (`OS.vroot` & `SystemOS.vroot`):**
   Using your UniXNU checkout (with macOS `hdiutil` and `aea`/`ipsw` tools for AEA-encrypted 27.x DMGs):

   ```bash
   # Extract/decrypt OS and SystemOS disk images from your local 24B156 IPSW,
   # then sign their 4 KiB block hash tables with your local owner RSA-3072 key.
   # Use the OS and SystemOS Volume UUIDs recorded in profiles/os/ipados-27.2.1-24B156/profile.toml.
   python3 "$ELDEN_UNIXNU_DIR/scripts/make-root-policies.py" \
     --tree "$ELDEN_STAGE_DIR/tree" \
     --output "$ELDEN_STAGE_DIR/policies/ipados-27.2.1-24B156" \
     --window "OS=/path/to/decrypted-OS.raw:<OS_VOLUME_UUID>" \
     --window "SystemOS=/path/to/decrypted-SystemOS.raw:<SYSTEMOS_VOLUME_UUID>"
   ```

   This creates:
   - Compact 544-byte signed headers (`manifest.header.bin` + `trusted-key.bin`) bundled into `kernel.macho.vroot` inside the boot image (`CONFIG_XNU_SOURCE_STORAGE_TABLES="userdata"`).
   - Full 4 KiB block SHA-256 tables (`hashes.bin`) at `build/verified-root-OS/hashes.bin` (~77 MiB) and `build/verified-root-SystemOS/hashes.bin` (~49 MiB).

4. **Assemble `userdata-root.img` (`SHNGROOT` v2):**
   Update your board's `[userdata]` `first_lba` / `last_lba` to match your Step 0 GPT dump, preview with `--dry-run`, then build:

   ```bash
   # Preview window sizes and partition capacity (writes nothing)
   (cd "$ELDEN_UNIXNU_DIR" && ./unixnu build userdata \
     --os ipados-27.2.1-24B156 \
     -D "$ELDEN_BOARD_DIR" \
     --ipsw "$ELDEN_IPSW_DIR/iPad17,1,iPad17,2,iPad17,3,iPad17,4_27.2.1_24B156_Restore.ipsw" \
     --object "OS.vroot=$ELDEN_STAGE_DIR/tree/build/verified-root-OS/hashes.bin" \
     --object "SystemOS.vroot=$ELDEN_STAGE_DIR/tree/build/verified-root-SystemOS/hashes.bin" \
     --dry-run)

   # Build SHNGROOT v2 userdata-root.img (~15.14 GiB / 16,256,073,728 bytes) + userdata-root.json
   (cd "$ELDEN_UNIXNU_DIR" && ./unixnu build userdata \
     --os ipados-27.2.1-24B156 \
     -D "$ELDEN_BOARD_DIR" \
     --ipsw "$ELDEN_IPSW_DIR/iPad17,1,iPad17,2,iPad17,3,iPad17,4_27.2.1_24B156_Restore.ipsw" \
     --object "OS.vroot=$ELDEN_STAGE_DIR/tree/build/verified-root-OS/hashes.bin" \
     --object "SystemOS.vroot=$ELDEN_STAGE_DIR/tree/build/verified-root-SystemOS/hashes.bin")
   ```

---

## Step 3: Compute Your SKU's Safe UFS Tail Layout (`tools/calc_sku_layout.py`)

The persistent APFS `Data` store (`RamBlock/PersistOverlay.h`) is a copy-on-write 4 KiB page overlay anchored at the **end** of `userdata`, directly below the optional `log-reserve` region:

```text
userdata_first ──► [ SHNGROOT v2 (image_blocks) ]
                   [ Mandatory Guard Band: >= 1,024 blocks (4 MiB) ]
                   [ Optional Free Headroom ]
data_first_lba ──► [ Block 0: SHNGDATA v1 header (4096 B, magic + pages + seed SHA-256 + CRC32) ]
                   [ Blocks 1 .. B: Presence bitmap, B = ceil(data_pages / 32768) ]
                   [ Blocks B+1 .. B+data_pages: Persistent APFS Data pages ]
tail_end_lba   ──► [ Optional Log Reserve: log_reserve_mib * 256 blocks (default 0 for max Data) ]
userdata_last+1
```

Where `data_blocks = persist::windowBlocks(data_pages) = 1 + ceil(data_pages / 32768) + data_pages`, and `data_first_lba = userdata_last + 1 - reserve_blocks - data_blocks`.

### Run `tools/calc_sku_layout.py` Against Your Device's Real GPT Dump (Recommended)

```bash
# Parse your Step 0 sgdisk -p output and userdata-root.json (auto-computes max safe whole GiB)
python3 tools/calc_sku_layout.py \
  --from-sgdisk ./tb322fc-stock-backup/lun0-gpt.txt \
  --root-image-json "$ELDEN_STAGE_DIR/out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/userdata/userdata-root.json" \
  --log-reserve-mib 0

# Or parse parted -m / parted human unit s print output:
python3 tools/calc_sku_layout.py \
  --from-parted ./tb322fc-stock-backup/lun0-parted.txt \
  --root-image-bytes 16256073728 \
  --log-reserve-mib 0

# Emit machine-readable JSON for build scripts:
python3 tools/calc_sku_layout.py --from-sgdisk ./tb322fc-stock-backup/lun0-gpt.txt --json
```

### Reference Presets (Planning Before Capture)

```bash
python3 tools/calc_sku_layout.py --sku 256gb --log-reserve-mib 0     # Auto-max: 194 GiB
python3 tools/calc_sku_layout.py --sku 512gb --log-reserve-mib 0     # Auto-max: 432 GiB
python3 tools/calc_sku_layout.py --sku 1tb   --log-reserve-mib 0     # Auto-max: 911 GiB -> data_first_lba=10017666, data_blocks=238820473
python3 tools/calc_sku_layout.py --sku 256gb --log-reserve-mib 1024  # With 1 GiB kernel log reserve: 193 GiB
```

> **CRITICAL:** Never change `--log-reserve-mib` or `--data-gib` after your first persistent boot without intending to re-initialize `Data`. Both values determine `data_first_lba` and `SHNGDATA` identity (`pages` + seed SHA-256). If either changes on a later boot, `NativeRamBlock` refuses to overwrite your existing data (`native_data_persist_state=7`, `Kept`) and boots ephemerally from the seed until you restore the original parameters or pass `data-reset=1`.

---

## Step 4: Provision `userdata` (`SHNGROOT` + Persistent APFS Data Tail) & Configure `data-persist=2`

### 4.1 Create & Size Your Immutable First-Install APFS Data Seed (macOS)

On UniXNU, the boot payload embeds a compact, sparse-packed APFS base seed (`Payloads/scratch-data.img`, format `DBRDISK1`). Only nonzero APFS metadata pages are stored inside the boot image (a few megabytes), while its logical container capacity equals your chosen `data_gib` GiB from Step 3.

1. **Create the base seed once** from a read-only mount of your decrypted 24B156 `OS` volume (requires `sudo` on macOS to preserve APFS file ownership):
   ```bash
   sudo python3 "$ELDEN_UNIXNU_DIR/scripts/make-data-seed.py" \
     /Volumes/iPadOS_24B156_OS \
     ./local-inputs/data-seed-base.dbr \
     --gib 3 \
     --build 24B156 \
     --skip-setup
   ```
2. **Grow the APFS container to your exact SKU `data_gib`** reported by `tools/calc_sku_layout.py` (for example `194` on 256 GB, `432` on 512 GB, or `911` on 1 TB):
   ```bash
   DATA_GIB=194  # Replace with the exact data_gib computed by calc_sku_layout.py for your unit!
   python3 "$ELDEN_UNIXNU_DIR/scripts/seed-data-grow.py" \
     --gib "$DATA_GIB" \
     ./local-inputs/data-seed-base.dbr \
     "./local-inputs/data-seed-${DATA_GIB}g.dbr"
   ```
   **Back up `data-seed-${DATA_GIB}g.dbr` permanently!** Every future kernel build for this installation MUST reuse this exact `.dbr` file so its APFS Data Volume UUID and seed SHA-256 remain identical.

3. **Extract your seed's APFS Data Volume UUID and bind `CONFIG_XNU_OWNER_DATA_VOLUME_UUID`:**
   ```bash
   python3 - "$ELDEN_UNIXNU_DIR" "./local-inputs/data-seed-${DATA_GIB}g.dbr" <<'PY'
   import importlib.util, sys
   from pathlib import Path
   unixnu, seed = Path(sys.argv[1]), Path(sys.argv[2])
   spec = importlib.util.spec_from_file_location('runtime', unixnu / 'scripts/unixnu/runtime.py')
   mod = importlib.util.module_from_spec(spec)
   spec.loader.exec_module(mod)
   print("DATA_VOLUME_UUID =", mod.seed_uuid(unixnu, seed))
   PY
   ```
   Record that UUID in `local.toml` (`device.data_volume_uuid = "<YOUR-DATA-UUID>"`) or export `ELDEN_DATA_UUID="<YOUR-DATA-UUID>"` so `configs/elden-ufs_ipados27_display_defconfig` sets `CONFIG_XNU_OWNER_DATA_VOLUME_UUID` before compiling XNU. Never commit your real UUID to version control.

   Rebuild the kernel, FAT payload (embedding your `data-seed-${DATA_GIB}g.dbr` as `Payloads/scratch-data.img` plus `kernel.macho.appos` and `sensors/pack.bin`), and `ram.img` following [`docs/BUILD-GUIDE.md`](BUILD-GUIDE.md).

### 4.2 Flash `SHNGROOT` (`userdata-root.img`) Safely onto `userdata`

> **WARNING:** Flashing `userdata` overwrites the Android `/data` partition. Confirm your Step 0 backups are verified and that `fastboot devices` lists only the intended TB322FC tablet.

#### Method 1: Fastboot (Recommended)

`fastboot flash userdata` automatically splits raw images larger than `max-download-size` into sparse transfer chunks and writes starting at `userdata_first` without touching the LUN 0 GPT or the tail region:

```bash
fastboot devices
fastboot getvar current-slot          # Confirm active slot (expected: a)
fastboot getvar partition-size:userdata
fastboot flash userdata "$ELDEN_STAGE_DIR/out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/userdata/userdata-root.img"
fastboot reboot bootloader
```

**NEVER run `fastboot -w` or `fastboot format userdata` after flashing `userdata-root.img`** — formatting overwrites LBA `userdata_first` with an Android filesystem and destroys `SHNGROOT`.

#### Method 2: Recovery `dd` (Alternative)

From compatible recovery with `/data` unmounted:

```bash
adb shell "cat /proc/mounts | grep -i userdata"  # Must return empty
cat userdata-root.img | adb shell "dd of=/dev/block/by-name/userdata bs=4194304 conv=fsync"
# Verify SHNGROOT magic at LBA userdata_first and Dual-GPT health
adb shell "dd if=/dev/block/by-name/userdata bs=4096 count=1 2>/dev/null | head -c 8"  # Must print SHNGROOT
adb shell "sgdisk -v /dev/block/sda"
```

### 4.3 Boot-Args & First-Boot vs. Subsequent-Boot Configuration

`EFI/UniXNU/unixnu.toml` passes kernel boot arguments to XNU. Key storage and persistence arguments:

| Boot Argument / Property | Value | Purpose |
| --- | --- | --- |
| `native-source-storage=1` | `1` | Enables public-source `IOBlockStorageDevice` adapter + `NativeUfs` + `NativeRamBlock` |
| `native-ufs-root=1` | `1` | Publishes verified read-only `OS` and `SystemOS` windows from LUN 0 `userdata` `SHNGROOT` |
| ADT `/chosen/root-matching` | `root_match_volume_uuid` | Selects the verified `OS` APFS volume by UUID (no hardcoded `rootdev=diskXsY` required) |
| `CONFIG_XNU_OWNER_DATA_VOLUME_UUID` | Your seed UUID | Compile-time pin matching the APFS `Data` volume inside `Payloads/scratch-data.img` |
| `data-persist=<0\|1\|2>` | `0` off / `1` RO audit / `2` RW | `1` verifies Dual-GPT + `SHNGROOT` + tail read-only; `2` authorizes persistent tail writes |
| `data-fua=1` | `1` | Write-through SCSI `WRITE(10)` FUA (or crash-consistent write-back with 5 s flush when ADT `/chosen` `elden-data-wb=1`) |
| `log-reserve=<MiB>` | `0` (recommended) or `1024` | Reserves `<MiB>` at end of `userdata` for kernel log/export; MUST match `calc_sku_layout.py --log-reserve-mib` |
| `data-reset=1` | **First boot ONLY** | Formats/initializes `SHNGDATA` header + cleared bitmap on the tail window (`state=3`, `Fresh`). Use `2` to run Setup Assistant. **Remove after first boot!** |
| `elden-data-audit=1` | Optional diagnostic | Prints `ELDEN_DATA_AUDIT identity=verified ...` on boot console without writing |
| `elden-software-aes=1` | `1` | Enables `SoftwareAES` (`0x899`/`0x89c`/`0x8a4`) + `FairPlayIOKit` support |
| `elden-usb-early=1 elden-wdog-keepalive=1 elden-panic-fastboot=1` | `1` | Polled USB CDC console (`ELDEN-XNU`), watchdog keepalive, and automatic panic return to fastboot |

#### Safe 3-Stage Persistence Activation Sequence

1. **Stage A — Read-Only Verification Boot (Zero Writes):**
   Temporarily boot `ram-audit.img` with `data-persist=1 log-reserve=0 elden-data-audit=1` (no `data-reset`). Confirm on the USB CDC serial console:
   ```text
   ELDEN_DATA_AUDIT identity=verified why=ok lun_last=<LUN_LAST> userdata=<FIRST>..<END> avail_blocks=<AVAIL> ...
   ```
   If `identity=rejected` appears, **stop and inspect the logged reason** (e.g., primary/backup GPT mismatch or `SHNGROOT` checksum error) before enabling writes.

2. **Stage B — One-Time First-Install Tail Initialization (`data-reset=1`):**
   Boot ONCE with `data-persist=2 data-fua=1 log-reserve=0 data-reset=1` via `fastboot boot`.
   - `NativeUfs` verifies Dual-GPT + `SHNGROOT` + tail bounds and logs:
     `NativeUfs: Elden Data tail verified mode=2 lba=<data_first_lba> blocks=<data_blocks> lun_last=<lun0_last_lba>`
   - `NativeRamBlock` clears the tail bitmap in bulk, syncs, writes the `SHNGDATA` v1 header binding your seed's page count + SHA-256 (`native_data_persist_state=3`, `Fresh`), and mounts `/private/var` read-write.
   - Because `elden_gpu_system_prepare()` intentionally skips system-addon installation while `data-reset` is set, reboot cleanly back to fastboot once the console confirms `SHNGDATA` initialization completed.

3. **Stage C — Normal Persistent Daily Boots (Remove `data-reset=1`!):**
   Every subsequent boot uses your standard `unixnu.toml` **without** `data-reset`:
   `data-persist=2 data-fua=1 log-reserve=0` (with `/chosen` `elden-data-wb=1`).
   - `NativeRamBlock` verifies `SHNGDATA` magic, CRC32, `pages`, and seed SHA-256, then resumes directly from UFS (`native_data_persist_state=2`, `Resumed`).
   - Installed apps, settings, Wi-Fi credentials, and persistent Metal shader caches survive cold reboots.

---

## Step 5: Non-Destructive First Boot & Post-Boot Verification

### 5.1 Non-Destructive RAM Boot (`fastboot boot`)

Always test a new or modified `ram.img` via RAM boot before ever touching `boot_a`:

```bash
fastboot devices
fastboot boot out/24b156-release/ram.img
```

Attach a USB-C cable to your host Mac to observe the early USB CDC serial console (`/dev/cu.usbmodemELDEN_XNU1`, VID:PID `1209:7004`):

```bash
python3 tools/elden-usb-control.py capture --out ./first-boot-usb.log
```

Confirm these key boot checkpoints in `first-boot-usb.log`:
- `NativeUfs: Elden Data tail verified mode=2 lba=<EXPECTED_LBA> blocks=<EXPECTED_BLOCKS>` (matching `tools/calc_sku_layout.py`!)
- `ELDEN-UFS: active_slot=_a` (or `_b`) and `ELDEN-UFS: part_ab modem -> modem_<slot>`
- `ELDEN_APPOS: stage=6 status=0 rollback=0`
- `ELDEN_AES: start=1 kat=1 interface=1`
- `ELDEN-BT-P2: READY`
- 3-slot 4 KiB strict-SMMU-isolated Camera DMA pool (`0x10000000` / `0x12000000` / `0x14000000`, `pool_allocs=3`, zero `vm_page_find_contiguous` failures)
- iPadOS Lock Screen / Home Screen renders at 120 Hz on the CSOT 1904×3040 panel with responsive touch, Wi-Fi 7, audio, and sensors.

### 5.2 Automated End-to-End Hardware Audit (`tools/daily_driver_audit.py`)

Once booted and connected to your local Wi-Fi network (with `unixnu-appinstd` token configured):

```bash
# Replace 192.0.2.10 with your tablet's actual LAN IP and supply your local bearer token
python3 tools/daily_driver_audit.py \
  --host 192.0.2.10 \
  --token "<YOUR_APPINSTD_TOKEN>" \
  --serial /dev/cu.usbmodemELDEN_XNU1 \
  --out-dir ./audit-first-boot

# Or run over Wi-Fi HTTP only without USB serial attached:
python3 tools/daily_driver_audit.py \
  --host 192.0.2.10 \
  --token "<YOUR_APPINSTD_TOKEN>" \
  --no-serial \
  --out-dir ./audit-first-boot
```

Review `./audit-first-boot/REPORT.md` and `report.json` to confirm `0` P0/P1 blockers across all 14 subsystem categories (Auth, FairPlay/SoftwareAES, 120 Hz Display & Rotation, Buttons & Audio, Haptics, Dual Cameras, Wi-Fi 7, Bluetooth/Battery/Sensors/Apps, Dark Sleep/Wake cycles, and Memory/PID stability).

### 5.3 Optional: Permanent Offline Boot-Slot Flashing (`boot_a`)

**Only** flash `boot_a` after `fastboot boot ram.img` passes `tools/daily_driver_audit.py` cleanly AND you have verified all three prerequisites below:

1. **Image size check:** `ram.img` MUST be `<= 100,663,296` bytes (`96.00 MiB`, the TB322FC `boot_a` partition size).
2. **Active slot check:** `fastboot getvar current-slot` returns `a` (and your Step 0 `boot_a.img` backup is stored safely offline).
3. **Offline Fastboot Escape Hatch Verification:** Confirm your image includes all three independent recovery paths back to fastboot without a PC:
   - `EldenBootV2.app` one-tap reboot over loopback `127.0.0.1:8080`,
   - Hardware 5-second continuous `Power + Vol+ + Vol-` hold (`elden-btns=2`), and
   - 2-second UEFI boot menu (`SILICIUM_UEFI-release-v2.fd`, stuck-key resilient) `"Reboot to Fastboot"` action.

```bash
RAM_IMG="out/24b156-release/ram.img"
test "$(wc -c < "$RAM_IMG")" -le 100663296
fastboot flash boot_a "$RAM_IMG"
fastboot reboot
```

---

## Step 6: Full Rollback / Return to Stock Android Procedure

You can return your TB322FC to 100% stock ZUXOS Android at any time using your Step 0 backups.

### 6.1 Enter Fastboot

Use any of the three fastboot triggers:
- Tap **Reboot to Fastboot** in `EldenBootV2.app`, OR
- Hold `Power + Vol+ + Vol-` for 5 seconds, OR
- Select **Reboot to Fastboot** in the 2-second UEFI menu (or cold-boot holding `Vol-`).

### 6.2 Restore Stock Boot Chain (`boot_a`, `vbmeta_a`, `recovery_a`)

```bash
BACKUP_DIR="./tb322fc-stock-backup"
(cd "$BACKUP_DIR" && shasum -a 256 -c SHA256SUMS.txt)

fastboot set_active a
fastboot flash boot_a "$BACKUP_DIR/boot_a.img"
fastboot flash vbmeta_a "$BACKUP_DIR/vbmeta_a.img"
fastboot flash recovery_a "$BACKUP_DIR/recovery_a.img"
```

*(If you ever modified `_b` slot partitions, flash `boot_b`, `vbmeta_b`, and `recovery_b` from `$BACKUP_DIR` as well.)*

### 6.3 Restore or Clean-Format `userdata`

Because `userdata` currently holds `SHNGROOT` + `SHNGDATA`, stock Android cannot boot until `userdata` is restored or reformatted:

- **Option A — Clean Stock Android Factory Reset (Fastest):**
  ```bash
  fastboot erase metadata
  fastboot format userdata
  fastboot reboot
  ```
  Stock Android recovery/init will format an encrypted F2FS `/data` volume on first boot and start ZUXOS Setup.

- **Option B — Exact Bit-for-Bit Restore of Previous Android State (if backed up in Step 0):**
  Boot compatible recovery (`fastboot boot "$BACKUP_DIR/recovery_a.img"` or TWRP), ensure `/data` and `/metadata` are unmounted, and restore **both** `metadata.img` and `userdata.img` together (they are cryptographically paired; restoring only one will not decrypt):
  ```bash
  cat "$BACKUP_DIR/metadata.img" | adb shell "dd of=/dev/block/by-name/metadata bs=1048576 conv=fsync"
  cat "$BACKUP_DIR/userdata.img" | adb shell "dd of=/dev/block/by-name/userdata bs=1048576 conv=fsync"
  adb reboot
  ```

### 6.4 Emergency GPT Repair (Only If LUN 0 GPT Was Altered)

`ShengUfs` never writes to GPT sectors (and refuses writes if GPT CRCs do not match). If an external tool ever corrupted LUN 0 GPT, restore in UEFI **backup-first** order from recovery ADB or EDL:

```bash
# 1. Restore Backup GPT at end of LUN 0 first
TOTAL_4K=$(( $(adb shell "blockdev --getsize64 /dev/block/sda" | tr -d '\r') / 4096 ))
cat "$BACKUP_DIR/gpt-backup.bin" | adb shell "dd of=/dev/block/sda bs=4096 seek=$((TOTAL_4K - 5)) count=5 conv=fsync"
# 2. Restore Primary GPT at LBA 0..5 second
cat "$BACKUP_DIR/gpt-primary.bin" | adb shell "dd of=/dev/block/sda bs=4096 seek=0 count=6 conv=fsync"
# 3. Verify Dual-GPT CRC32 consistency before rebooting
adb shell "sgdisk -v /dev/block/sda"
```

After rebooting into stock Android, verify `persist`, Wi-Fi, Bluetooth, and sensors operate normally. You may optionally relock the bootloader **only** after verifying 100% stock signed partitions across both slots (`boot`, `vbmeta`, `recovery`, `super`, `modem`, `bluetooth`, `uefi`).
