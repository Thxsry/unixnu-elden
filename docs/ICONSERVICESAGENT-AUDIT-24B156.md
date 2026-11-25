# Forensic Audit Report: `iconservicesagent` Health on Lenovo Legion Y700 Gen 4 (`elden` / iPadOS 27.2.1 `24B156`)

**Date:** 2026-11-25  
**Scope:** Forensic review of all 520 historical boot archives (`root-1` → `root-483`), 24B156 entitlements & `IconServices.framework` internals, and `NativeAdrenoMetal` (`v28-bundle`) source code.

---

## 1. Executive Verdict

**`iconservicesagent` is no longer crashing or crash-looping (`0 / 126` crashes, `0 / 126` jetsam kills, `0 / 126` GPU/Metal errors since `v22a4`), BUT it has been chronically degraded on 100% of boots through `v28b`/`v29` — and historically it WAS severely broken across multiple eras.**

| Era | Roots / Builds | `iconservicesagent` Status | Exact Failure / Evidence |
|---|---|---|---|
| **1. Early bring-up (pre-GPU / pre-vnode fix)** | `root-39..45`, `root-64`, `root-84` | **Jetsam-killed in loops (`root-64`)** | `cam/root-64-aks/usb.log`: killed **6+ times** (`pid=223, 519, 587, 2810, 6788, 11773`) with `rv=0x9 sig=9 ns=1 code=0x3` (`JETSAM_REASON_MEMORY_PERPROCESSLIMIT`) during `Initiating vnode jetsam`. |
| **2. Metal bring-up pre-kobj-grant** | `root-135..315b` (`v1..v19`), plus brief regression `root-345..346` (`v22a/v22a2`) | **BROKEN Metal (`no-device`)** | `cam/root-314b-v19-icons-diag/usb.log:3169`, `logs/root-345-v22a/usb.log`: `ELDEN-METAL-TEXT: iconservicesagent no-device device: Vulkan(VkResultCode(-5))` (`VK_ERROR_MEMORY_MAP_FAILED`). Seatbelt `temporary-sandbox` denied `MIG 2863` (`io_connect_map_memory_into_task`, `kr=0x35`). Fell back to CPU; Settings `电池` & `密码` (`CUIEncapsulatedVectorGlyph` + `CIAppleSmithGossettScale`) rendered blank `#FFFFFF` tiles. |
| **3. Post-kobj-grant, pre-`EntryNotFound` / pre-per-process-VM** | `root-316..347` (`v19-wifi3..v22a3`) | **Metal working, noisy shader lookup errors + 1 OOM death (`root-321`)** | `ELDEN-KOBJ-GRANT: proc=iconservicesagent id=2863 kr=0x35` unblocked Metal (`opens=2 ref=0 closes=1 hangs=0`). Logged `EntryNotFound { requested: "_asgDownH"/"_asgDownV", available: 233 }` until `MTLLibraryErrorFunctionNotFound` fix; `root-321` hit `VK_ERROR_OUT_OF_DEVICE_MEMORY` (`pid=204 -> 389`). |
| **4. Modern builds (`v22a4` → `v28b`, `root-348..481`, 126 boots)** | `root-348..481` | **STABLE PROCESS (0 crashes/exits/hangs/GPU errors), BUT CHRONICALLY DEGRADED** | 126/126 boots: **0 crashes**, **0 jetsam kills**, **0 Metal errors**, **0 hangs** (`opens=2 ref=0 closes=1 hangs=0`, IOVA peak `290M–382M`, idle CPU `0.2 ms`). **HOWEVER, two chronic abnormalities persist on every boot:**<br>1. **100% cold Metal shader cache on every boot (`0x6821` = `_CS_DARWIN_USER_TEMP_DIR`, wiped by `dirs_cleaner`)** + dead shared system cache (`SDb tries 6- 5- 4K`), causing **4–8.2 s blank grey Settings icons**, **>100% CPU spikes (`1024.8 ms/s`)**, and **49 slow `backboardd` swaps**.<br>2. **32-thread `EXC_RESOURCE` high-watermark violations on 69/126 boots (54.8%)**, including `v27` (`root-472`) and `v28`/`v28b` (`root-474..480`). |

---

## 2. Hard Evidence from Historical Logs & Screenshots

### 2.1 Aggregate Health (`root-348` → `root-481`, 126 boots)
- **Unexpected exits / crashes (`ELDEN_EXIT`)**: **`0 / 126`**
- **Memory high-watermark crossings**: **`0 / 126`** (`phone-gpu-client-memlimits.patch` floors `iconservicesagent` inactive limit to `512 MB`, `err=0`)
- **Metal refusals / hangs / errors**: **`0 / 126`** (`ELDEN-METAL-CLIENT: iconservicesagent opens=2 ref=0 closes=1 slot=6 peak=290M..382M last=00000000 hangs=0`; `peak` is GPU IOVA VA window peak, not RAM RSS)
- **Seatbelt Mach kobject grant**: `zzwd-native-adreno-kobj-map-memory.patch` cleanly grants both `MIG 2863` (`IOConnectMapMemory64`) and `MIG 2864` (`IOConnectUnmapMemory64`)
- **Thread high-watermark crossings**: **`69 / 126` boots (54.8%)** — e.g. `root-478-v28b-full/usb.log`, `root-479-v28b-mic2/usb.log:1751`, `root-480-v28b-tddi-6cycles/usb.log:1686`:
  ```text
  process iconservicesagen[208] crossed thread count high watermark (32), EXC_RESOURCE suppressed, internal diagnostics disabled.
  ```
  (Before Metal was enabled in `iconservicesagent`, `cam/root-300-v17-boot2/usb.log` showed only `ELDEN_THR 200 iconservicesagent threads=10` and `0` warnings.)

### 2.2 Smoking Gun #1: `ELDEN-METAL-MARKS` Proves Wiped Temp Dir Shader Cache (`0x6821`) on 100% of Boots
In `NativeAdrenoMetalPlugin.mm:336`, every non-`backboardd` client emits `0x6820 + chosen`:
- `0x6822`: `~/Library/Caches/org.unixnu.metal`
- `0x6823`: `MTLGetShaderCachePath()`
- `0x6820`: `_CS_DARWIN_USER_CACHE_DIR/com.apple.metal/m2v`
- `0x6824`: `/private/var/mobile/Library/Caches/com.apple.metal/m2v`
- **`0x6821`: `_CS_DARWIN_USER_TEMP_DIR/m2v` (WIPED ON EVERY REBOOT BY `dirs_cleaner`!)**

Every boot from `root-415` through `root-476` (`v28b`):
```text
cam/root-473-v28-cold/usb.log:1930:
  ELDEN-METAL-MARKS: 6821 6821 6821 6814 6802 6803 6821 6700 6701 6702 6710 6711 6712 6715 6722 6720
  ELDEN-METAL-ROW: 35 SD ry/Caches/com.apple.backboardd/m2v files 26654 138M v1 6 | opens 52 prev 295EDECD != 54
  ELDEN-METAL-ROW: 36 SDb tries 6- 5- 4K

cam/root-476-v28b-warm/usb.log:2327:
  ELDEN-METAL-MARKS: 6821 6821 6821 6814 6802 6803 6821 6700 6701 6702 6710 6711 6712 6715 6722 6720
  ELDEN-METAL-ROW: 36 SD ry/Caches/com.apple.backboardd/m2v files 31025 161M v1 7 | opens 55 prev A6F9D81E != 0F
  ELDEN-METAL-ROW: 37 SDb tries 6- 5- 4K
```
- `backboardd` persists its own cache (`0x6814`, `31,025 files / 161 MB`), but `6-` confirms `/private/var/mobile/Library/Caches/com.apple.metal/org.unixnu.system` was NEVER created (`backboardd.sb` denies `mkdir`).
- **ALL 4** boot-time non-`backboardd` Metal clients (`cameracaptured`, `iconservicesagent`, `SpringBoard`, `MercuryPosterExtension`) fall all the way through to **`0x6821` (`_CS_DARWIN_USER_TEMP_DIR/m2v`)**.
- `dirs_cleaner` wipes user temp dirs on every boot (`logs/root-472-v27-dayaudio-snr/usb.log:1003`), wiping **both** `iconservicesagent`'s `m2v`/`ir3` Vulkan pipeline cache **and** its `native-metal-shaders/*.reply` (`NSC1`) CoreImage DAG cache on every reboot.

### 2.3 Smoking Gun #2: Visual & Timing Proof (4–8.2 s Blank Settings Icons & >100% CPU Spike Even on Boot #52+)
- **`logs/root-472-v27-dayaudio-snr/02-settings.jpg`** (Boot #52+): **26 of 33 visible Settings icons** are blank grey rounded-square placeholders on open; **`02b-sounds.jpg`** seconds later shows **18/18 sidebar icons** rendered cleanly.
- **`logs/root-446-v24d-nc/usb.log`** & **`panel-scenario-app-open-settings.jpg`** (Boot #30): **22 of 33 icons blank** on open; `iconservicesagent` remained continuously active (`bg=2`, `L10409 → L11065`) for **8.2 seconds** across **`+1,342` GPU submits** (`4736 → 6078`), causing **49 slow `backboardd` swaps** (`gpu=8.5–14.3 ms`, `latch=12.4–21.4 ms`, 120 Hz → ~60 Hz during Settings launch).
- **`logs/root-350-v22a4-10bit-fb2/usb.log:11822`**: `ELDEN-TOP: proc pid=207 tot=1024.8ms (u=664 s=360) iconservicesagent` — **#1 CPU consumer on the device (>100% of one core, 68× `Preferences` itself)** during cold shader compilation (vs `0.2 ms` idle).

---

## 3. Root-Cause Analysis

### 3.1 Root Cause #1: 4-Stage Non-Recursive `mkdir` / Sandbox Bug in `NativeAdrenoMetalPlugin.mm` (`clientDevice()`)
`inputs-elden/iconservicesagent.original` (`temporary-sandbox`) has explicit `com.apple.security.exception.files.absolute-path.read-write` grants for:
- `/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/`
- `/private/var/mobile/Library/Caches/com.apple.iconservicesagent/`
- `/private/var/mobile/Library/Caches/com.apple.metal/`
- `/private/var/mobile/Library/Caches/com.apple.metalfe/`
- `/private/var/tmp/`

Yet `clientDevice()` (`NativeAdrenoMetalPlugin.mm:253-317`, order `{2, 3, 0, 4, 1}`) fails candidates `2, 3, 0, 4` on every boot:
1. **`i = 2` (`~/Library/Caches/org.unixnu.metal`)**: Denied by `sandbox_check`.
2. **`i = 3` (`MTLGetShaderCachePath()`)**: Calls single-level `mkdir(candidates[3], 0700)` without creating missing parent directories (`<C>/<bundle_id>` or `com.apple.IconsCache/__METAL_CACHE__`) → **`ENOENT`**.
3. **`i = 0` (`_CS_DARWIN_USER_CACHE_DIR`)**: Unlike `deviceForPort():656` (which calls `mkdir(candidates[0], 0700)` first), `clientDevice():297` **omitted `mkdir(candidates[0], 0700)`** before appending `com.apple.metal` → **`ENOENT`** on 100% of boots.
4. **`i = 4` (`/private/var/mobile/Library/Caches/com.apple.metal/`)**: Never creates parent `/private/var/mobile/Library/Caches/com.apple.metal` (`ENOENT` because `backboardd` was denied creating it), uses a flat single-UID `m2v` dir (`0700`), and never checks `/private/var/mobile/Library/Caches/com.apple.<progname>/m2v`.
5. **`i = 1` (`_CS_DARWIN_USER_TEMP_DIR`)**: Succeeds (`0x6821`), wiped on every boot by `dirs_cleaner`.
6. **Compounding factor**: `NBCompilePool.h:108` serializes all CoreImage `newLibraryWithStitchedDescriptor:` requests on a single `nb-msl-worker` thread (`mslLane_.workerCount = 1`).

### 3.2 Root Cause #2: 32-Thread High-Watermark Violations (`54.8%` of boots)
`NativeAdrenoMetal` adds ~10–11 persistent threads (`1 × nb-msl-worker` [16 MiB stack] + `4 × nb-pipe-worker` [4 × 8 MiB stack] + `5–6` `m2v`/encode/watchdog threads) on top of `iconservicesagent`'s ~10 stock threads, causing concurrent GCD icon bursts to exceed XNU's 32-thread watermark (`EXC_RESOURCE`).

### 3.3 Subsystems Audited & Cleared
- `UniqueDeviceID` (ECID-derived deterministic UDID), `lsd` DB (`bindfs` RFC 4122 v5 `ATTR_VOL_UUID`), `AppSync`, `ELDEN-KOBJ-GRANT` (`2863`/`2864`), `phone-gpu-client-memlimits.patch` (`512 MB`), and `cpugov` are all healthy.
- `vcb#1005.1` (`s19 RGhA 124x124 f115 c00000000 m0`) is a normal intermediate input layer composited into non-zero `136×136` output `s22` (`cdb3bdb3b m187`).
- Generic white wireframe Dock icon in `root-472/01-home.jpg` is `EldenGpuSuite`, which omits `CFBundleIcons` in its `Info.plist`.

---

## 4. Concrete Offline Fix Plan (`NativeAdrenoMetalPlugin.mm` + `NBCompilePool.h`)

1. **Add recursive `mkdirP(path, mode)` in `NativeAdrenoMetalPlugin.mm` and fix `clientDevice()`**:
   - Fix `i = 0` (`_CS_DARWIN_USER_CACHE_DIR`): `mkdirP(candidates[0], 0700)` before appending `com.apple.metal/m2v`.
   - Fix `i = 3` (`MTLGetShaderCachePath()`): `mkdirP(candidates[3], 0700)` recursively before `m2v`.
   - Add per-process persistent candidate `/private/var/mobile/Library/Caches/com.apple.<progname>/m2v` (gated by `SANDBOX_CHECK_NO_REPORT`), explicitly permitted by `iconservicesagent`'s read-write entitlement.
   - Fix `i = 4`: `mkdirP("/private/var/mobile/Library/Caches/com.apple.metal", 0755)` + per-process/per-UID subdir `.../com.apple.metal/<progname>-<uid>/m2v` (`0700`) so different UIDs never collide.
2. **Reduce `NBCompilePool.h` `kPipeWorkers` from `4` → `2` for non-render-server clients**: saves 2 threads + 16 MiB stack VA per client and keeps `iconservicesagent` below the 32-thread watermark.

---

## 5. Live Verification Commands (Once Device Is Reconnected)

```bash
ps -M -o pid,ppid,uid,gid,pcpu,rss,vsz,etime,comm -p $(pgrep iconservicesagent)
launchctl print system/com.apple.iconservices.iconservicesagent | grep -E "state|pid|runs|last exit|jetsam|active count"
ls -la /var/mobile/Library/Logs/CrashReporter/ | grep -i iconservice
lsof -p $(pgrep iconservicesagent) 2>/dev/null | grep -iE "m2v|metal|ir3|IconsCache|isdata"
ls -la /private/var/mobile/Library/Caches/com.apple.iconservicesagent /private/var/mobile/Library/Caches/com.apple.metal 2>&1
ls -laR /private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/com.apple.IconsCache/ | head -n 60
log show --last 5m --predicate 'process == "iconservicesagent" OR subsystem BEGINSWITH "com.apple.iconservices"' --style compact | tail -n 120
```
