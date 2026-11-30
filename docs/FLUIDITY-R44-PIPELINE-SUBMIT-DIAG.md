# Independent userspace final-submit pipeline diagnostic

**Purpose.** R42's exact source-stage data show that the display's ready-to-kick delay is at most 47 µs, and that real RB0 fence waits and intervals without a new validated frame dominate the difficult transitions. This experiment observes the actual final work submission in the existing native Metal/Turnip path; it is not a rendering/scheduling policy improvement. R43's ordinary hardware regression still fails 31/40 heavy-motion captures, so the next measurement must retain all scenes, including Notification Center, Home rotation, wallpaper gallery and Bilibili.

## Source and opt-in

- `gpu-metal/mesa-patches/turnip-r42-pipeline-submit-diag.patch` is the 52nd patch in the pinned Mesa manifest. It adds a **separate** `tu_darwin_pipeline_ring_read` export. It does not change the existing full-diagnostic type-8 ring, SubmitSync, wait predicates, native fence targets, priority routing or admission, queue ownership, BO lifetimes, or completion callbacks.
- `NativeAdrenoMetalPlugin.mm` selects the mode with `/chosen/elden-pipeline-diag=1` (pack with `--chosen-u32 elden-pipeline-diag=1`) or `pipeline-diag=1` in the boot arguments. Only the native render server's process gets `SHENG_PIPELINE_DIAG=1`. With neither switch, no diagnostic allocation, thread, file or sample is produced. Full `diag=1` / `gpu-trace=1` takes precedence and uses its original path; do not enable it just to collect this test. Explicitly enabled unrelated diagnostic switches are independent.
- In `darwin_queue_submit`, the existing `rec.ns` is the real queue-submit entry. The successful final **nonempty work chunk** returns an actual tagged `reply.fence`; timestamp that success and record only after the entire existing queue submit, including timeline/binary signals, succeeds. A failed submit, zero/invalid fence, or a no-work signal reusing a previous fence does not become a new frame record. The final token is not guessed from a global fence counter. Multi-chunk submissions retain the exact final token and chunk/buffer counts; earlier chunk identities are not inferred.
- The new 64-byte observation wire contains queue entry, final work reply and full queue-return clock values, tagged fence, existing accumulated sync/call/space-wait observations, counts and flags. The 512-record ring is allocated once only when selected (~36 KiB). A contending writer drops its **diagnostic** sample rather than blocking the GPU queue; readers check the generation before and after atomically copying the payload. Ring overwrite and contention losses are explicitly accounted. No new kernel code, real-time log, per-frame file operation, per-frame RPC, or pass timestamp query.
- `NativeBridgeMetalFrontend.mm` starts a separate utility-priority writer after the real device open. Every 250 ms it reads at most 512 committed rows and batches writes to the existing `frames.trace` path. It does not activate the full frame writer, per-pass trace, runtime stages, allocation tracing or periodic telemetry table. File size is limited to 16 MiB (including a cap marker); the existing two-second durability cadence is used. File I/O is still a potential observation perturbation, so compare physical cadence and thermal behavior against the same binary with the switch off. No addresses or media content are written.

## Record format and attribution

This independent file uses the familiar 72-byte trace record layout, but type 0 has magic `0x50495045` (`PIPE`), version 3, uptime/wall-clock anchors, PID and the actual boot-session UUID when readable. Version 2 full diagnostic files are intentionally not accepted by the new parser. Type 8 uses:

| Field | Meaning |
|---|---|
| `t0`, `t1` | actual queue-submit entry uptime µs, ring publication sequence |
| `t2`, `t3` | successful final work reply uptime µs, full successful queue-submit return observation |
| `a` | exact tagged final work fence (RB0/1 flag plus seq31) |
| `b`, `c`, `d` | existing sync-wait interval, time in kernel submit RPCs, ring-space wait interval (µs); entire Vulkan submit, including any subsequent signal-only RPCs |
| `tid`, `tid2` | exact number of successful work chunks and indirect buffers |
| `cpu0` | compatible packed busy/chunks/buffers counters |
| `cpu1` | bit 0: cut inside a command stream; bit 1: additional signal-only calls followed the final work chunk |

Type 24 reports the next sequence cursor, cumulative overwritten/unavailable rows and cumulative writer-contention drops; bit 0 `a` signals file cap. A partial row or unexpected type is reported as invalid, not silently interpolated. The writer's file path is one of the existing render-server diagnostic paths (`.../com.apple.backboardd/m2v/frames.trace` or `/private/var/tmp/NativeAdrenoMetal.trace/frames.trace`).

Analyze a file and exact display-stage USB capture **from the same boot**:

```sh
python3 -B tools/elden_pipeline_submit.py /path/to/frames.trace \
  --capture /path/to/heavy-scene-capture --boot-uuid <recorded-boot-uuid> \
  --out /path/to/pipeline-submit.json
```

The optional UUID argument rejects a stale export; if not supplied the report explicitly marks the boot identity unverified. The parser reuses the exact direct-source/swap linkage, requires a known RB0 target equal to the validated submitted token and real observed fence progress, and joins a unique matching final submission token. It reports missing, ambiguous, inconsistent and non-RB0 identities separately. Validation can occur **before the userspace final RPC reply** because the kernel may publish its accepted fence before returning to userspace; signed intervals retain that fact. A final reply is not a hardware execution duration. A matching global RB0 target still does not prove which IOSurface dependency or Metal CB caused it. This first stage does not add CB-creation/encoding, timeline-to-CB mapping, or per-kernel-job hardware stamps; those remain separate proposals in `FLUIDITY-SYSTEM-PIPELINE-AUDIT.md`.

## Build verification and independent handoff artifact

The complete 52-patch manifest was replayed from local pinned Mesa `85fda3b36405bcaea8bffc64aa4f2651dc90770d` across all 40 touched paths and reversed to **byte-identical** original files. The pipeline TU/header from that replay exactly matched the actual isolated compile inputs. Real arm64e iOS 27.2 Mesa `tu_knl_darwin.cc`, Metal frontend and plugin object builds passed; the existing Mesa macro-redefinition warning did not change. The host test extracts the actual new Mesa header from its patch and checks overwrite/invalid/no-work handling, 100,000 competing-writer publications, coherent atomic record generations, the 64/72-byte ABI and boot UUID. Separate offline tests verify loss/truncation, exact target matching, absent/duplicate/non-RB0 samples and signed RPC/validation chronology. All 3 new tests and all 6 existing system-pipeline tests passed.

For the immediate experimental bundle, the previously qualified R41/R43 link inputs were reused **without changing their directory**. First, the published R41 incremental link recipe and its original adaptive `tu_cmd_buffer-r41.o` recreated the historical R41 Turnip dylib **byte-for-byte** (SHA-256 `8eb86621895e103bca969653ee5cf724474dddc3280d1aac26a338053a55b40b`). Replacing only the new `tu_knl_darwin` object generated the isolated diagnostic dylib SHA-256 `6e13cf546550482a403d6342d96f83821411c342754c14ceca374146dd667a84`, with explicit incremental source/object/link hashes in its `builtin-build-profile.json`; this is not a claim of a fresh whole-tree build identity.

The previous R41 plugin-stage's two frontend/plugin sources matched the repository's pre-change versions byte-for-byte. The private copy received only the two modified sources and new `PipelineSubmitTrace.h`, the new dylib, and the same SHA-verified Rust bridge runtime `0e34664f19012a79b3a98ebfef19d806`. The established `build-adreno-metal-plugin.py --target ios27 --no-replay` ran in that private stage with the qualified bridge manifest, completed smoke-shader validation, Rust PAC rewriting (15,947 `blr`, 2,375 `br`, zero `x30` residual), weak-import binding, 4 KiB owner signing and strict signature verification. The final dylib exports `_tu_darwin_pipeline_ring_read`; both plugin and dylib are arm64e.

Local handoff (not committed binaries):

```text
logs/r42-userspace-pipeline-diag/plugin-stage/build/adreno-metal-plugin27/
  NativeAdrenoMetal.bundle
  trust.json
  adrenoprobed
```

The saved `gpu-build.json` inside the bundle has the actual new Turnip UUID `240c69f2b4b33d0fa2b6168ab2ffa0f9` and the incremental provenance. CDHashes are plugin `86724e539fbe215014164b8151f0f14ebc773553`, Turnip `b913cfdb5536cb7d45021f2b43cd1a598edf1b0d`, daemon `f681ef8cdd8cfd01fc3999be39615d8c371ba7a6`. Build logs, object/patch hashes, baseline reproduction and signature verification are under the same local experiment directory. No existing source stage, boot image or device was modified.

For a clean public-source build, use all 52 patches and pinned `build-turnip-darwin.py --target ios27`, stage the new `PipelineSubmitTrace.h` alongside the two `.mm` files, then run the established bridge/plugin builder. The compiler build profile includes the new Mesa header among its source extras; any exact-source builtin shader pack must be regenerated for the new source identity, rather than relabeling an old pack.

## Next physical validation (not yet performed)

1. Use the independently built **fixed authenticated export-only derivative** below; do not enable full `diag=1` to compensate for the actual empty source-storage exporter. The new AppSync derivative is built and signed, but live endpoint access and physical file retrieval still require qualification on its separate diagnostic payload.
2. Make an isolated RAM payload with the same ordinary rendering mode and policy. Use the compact kernel display-stage compilation/runtime opt-ins and the separate pipeline switch. Confirm the existing fixed linker/ABI and signing requirements; do not change a trust policy or re-enable low-priority GPU throttling merely for collection.
3. Run the established 20 motion scenes twice, and compare identical bundle with pipeline switch off/on. Keep the actual panel CRC cadence metric and drag-specific Bilibili sample. After each capture, retain exact `ELDEN-STAGE2` rows and inspect loss. Collect the binary file after the last scenario and use the parser above. Require useful exact-fence coverage, and investigate missing final tokens before interpreting latency: older/non-final chunk or absent file data are not GPU stalls.
4. Use measured queue entry/application sync/kernel call/space waits to distinguish producer/post-retire holes from successful admission. Long time after a final reply still requires the next independent real hardware job timestamp experiment; do not alter native retire/fence synchronisation based on it alone.

### Current export availability and independent fixed-path derivative

The actual board builder `scripts/build-sheng-source-storage.py` (staged) explicitly falls back to the SHA-verified `backups-pre-v23c3/sheng-source-storage-v32/libShengSourceStorage.a` when the original `BootLog.c` was pruned. That archive's SHA-256 is `0dc16b85f2dc6104f7c3cca9bef87b593ae95c74643a8e7253c235d55ce4a1a6`. Both the backup and the current stage's `build/sheng-source-storage/BootDiagExport.o` are 336-byte empty objects (only `ltmp0`). The archive exports none of `boot_diag_scan`, `boot_diag_stream`, or `boot_log_export`; `BootLog.o` exports the tick and status only. Thus the **real currently linked implementation does not supply the upstream file exporter**. The readable local reference `refs-sm8750/code002-2_piano-macos-unixnu/package/{BootLog.c,BootDiagExport.c}` is not the actual current source. Its full diagnostic export requires `diag=1` and would wrap fixed/directory-selected files in `M2VCACH1` within `SHEXR001` (log v4 `diag_first`/`diag_bytes`), with these same three frames.trace paths. That reference is not a reason to restore broad file reads, use its `IO_NOAUTH` behavior, or turn on full diagnostics in this experiment.

**Implemented minimal retrieval:** an **isolated export-only AppSync v38 derivative**, with a single read-only fixed `GET /pipeline/trace` endpoint, called once by the authorized host **after** all sampling ends. It has no changes to the kernel text budget or to the already signed pipeline bundle. The existing `apps/AppSync/unixnu-appinstd.m` central bearer gate (the `!hasValidToken && !allowLoopbackRelayWrite` check) precedes the binary `/shot` response and `/relay`; `build-appsync-v37.py` already asserts its new authenticated route lands after this gate. The independent `build-appsync-pipeline-export.py` reconstructs that exact daemon and inserts the compile-gated route after the same gate, with the existing `sendResponse`/`writeAll`. Token, loopback/LAN policy, `/local/*`, `/relay`, entitlements and service lifetime are unchanged. The optional endpoint is absent from the ordinary overlay. It accepts no file-path, filename, offset, directory, URL or caller-supplied read target. No auth exemption, permission change, shell command or privileged filesystem remount.

- Only the three exact `frames.trace` writer paths above are eligible. Open read-only using the daemon's existing authorized credentials, no-follow path traversal, and require a regular, non-aliased, correctly owned file without group/other write permission. Do not enlarge daemon filesystem permissions if access is denied. Reject symlink/other file types, oversized files (>16 MiB), or absent files. A previously created older 0644 trace can retain that mode on truncation; no permission rewrite is necessary for a read-only diagnostic file.
- Read a bounded snapshot of complete 72-byte records after the last capture and a quiet writer turn (at least its 250 ms period). Validate type 0/magic `PIPE`/version 3, the embedded actual boot UUID against the daemon's own `kern.bootsessionuuid`, and require that all other rows are type 8 or 24. Refuse stale/full/non-PIPE data. Do not return bytes from any rejected file. A partial tail or read/truncation race is reported explicitly; retry the fixed request after capture, rather than fabricating or filling bytes. If more than one fixed path contains a current valid capture, report ambiguity and retain the prior file choice evidence instead of joining a guessed one.
- Use the existing authenticated binary HTTP response (`application/octet-stream`, exact `Content-Length`, `Cache-Control: no-store`). Bound the snapshot to 16 MiB and stream or return that one validated immutable snapshot; no persistent writes or arbitrary path expansion. A host SHA-256 and parser record counts/boot identity retain evidence. Keep the bearer token in the existing authorized client flow; do not print/record the token with the capture.
- Host tests verified the reconstructed source's central authentication gate precedes the optional exact route, non-GET and query/body refusal branches are present, and the helper returns a byte-exact fixed trace while rejecting stale boot, non-PIPE row, partial/oversized files, group/world-writable files, final/intermediate symlinks and hardlinks. The real HTTP 401/405/400/409/200 responses and existing AppSync endpoint regression remain live-device checks. Never call the endpoint while collecting panel cadence or power.

Build the optional derivative, explicitly and into a new directory:

```sh
python3 -B apps/AppSync/build-appsync-pipeline-export.py \
  --enable-pipeline-export --base-overlay /path/to/out-24b156-v38 \
  --camera-headers /path/to/camera-p3 --output /path/to/v38-pipeline-export
```

The actual v38 daemon is byte-identical to v37 (SHA-256 `fb86ddd1522d07d7c418605618c9cba2f35ef493174072ff38e31d40479f90ec`). Reconstructing the repository's base/RC4 patch and all eight v30–v37 source enhancers, compiling with the existing iOS arm64e flags, and signing with the identical entitlement plist reproduces all original Mach-O executable bytes, including load commands and linkedit, except the 16-byte linker UUID and the consequent code signature. The normalized executable identity SHA-256 is `17f104e27a65dd4ea888839adfb6dfa2c41d2c5ff9d663560f08c16b369fa43c`; the builder refuses any other difference. It then compiles only the optional route (`ELDEN_PIPE_EXPORT=1`), verifies the same entitlements/signature page and hash type, and copies the v38 overlay into the new directory. Only `libexec/unixnu-appinstd` and its three manifest identity references change; the source overlay remains byte-identical. No ordinary builder or service was edited.

Local handoff for a separate diagnostic pack: `logs/r44-pipeline-export/out-24b156-v38-pipeline-export` (the `APPSYNC_OVERRIDE` directory). New daemon SHA-256 `d8827cf036d1a49c9537adeea1fd5a685737e1e20732a7eceb25ed7a28614308`, CDHash `60845fd91c5a49932eb0ea2e385258be7f397074`, 200,272 bytes; signatures and overlay manifest verification passed. The sibling `.provenance.json` records baseline/source/header hashes, the unchanged-entitlement check and the exact two changed files. Use the existing authorized token in the HTTP `X-Token` or bearer header, not a query parameter (the route permits no parameters), and save only the returned binary if status is 200 and length is complete. Do not log tokens. Wait until the capture finishes before transfer. The host tests (`test_elden_pipeline_export.py`) and actual private daemon build/sign passed; the derivative was not installed or run on the device by this workstream.

An alternative is a strictly post-capture, explicitly triggered local relay export by the writer; the source `/relay` currently allows only bounded loopback POST (4 MiB body, 16 MiB aggregate) and token-authenticated GET. Binary-to-text chunking, shared cap, and the need for an after-capture trigger make that materially less simple than the fixed binary GET. Do **not** send relay telemetry continuously while measuring, alter its token, or add an unauthenticated file-read mechanism. Until the new signed fixed endpoint passes the independent physical read check, the pipeline bundle's **physical data retrieval remains unverified**.

The main hardware operator subsequently integrated the signed plugin and compact stage driver with the optional GPU submission trace into a separate RAM payload (`r43-pipeline-diag`, SHA256 `6dcfcf3c8a20df74a59ae4cb573645f3e032eed2f262e778d92a3308f2394a57`). Fixed layout, prelink and packed IOGPUFamily ABI passed, image 92,045,312 B. A further strictly fixed, authenticated trace-export-only option is needed before any actual GPU submission file can be claimed captured. No default runtime behavior or frequency is changed.


The isolated combined payload has now actually booted on the tablet. The packed audit confirms `elden-pipeline-diag=1` and the 14-scene smoke completed with 3 PASS / 11 FAIL, weighted 87.48% <=10.5ms, 19 gaps >=50ms, zero missing panel samples and zero GPU health failures. Real compact display stage records were emitted, with zero lost in the sampled final reports. This is smoke/stability evidence only: the extracted PIPE v3 file is not yet available, so do not assert its writer actually produced records or join a GPU job. An authenticated fixed export test is required; the ordinary image is unchanged. Raw local `r43-pipeline-diag-smoke`.

The export-only AppSync derivative was integrated into another independent RAM test payload (`r43-pipeline-export`, SHA256 `22fedc2956dd39c10c28ff2b97f5b71c0005d842bfabddef9849e977140a1a2f`; 92,045,312 B). Fixed kernel layout, prelink and packed ABI again passed. This is a diagnostic test image only; original v38 AppSync and normal RAM payloads were preserved. The actual endpoint is subject to a post-boot authenticated/fixed-file regression; no boot or trace runtime success is claimed from the build alone.


## Actual same-boot export and exact-fence results (12 scenes)

The isolated fixed-export payload RAM-booted successfully. Real device route regression: missing token HTTP 401, authenticated request with extra query HTTP 400, POST HTTP 405, authenticated unparameterized GET HTTP 200. Initial current-boot file 38,376 B / 533 rows; after the 12 timed UI/gallery/Bilibili captures the same-boot file was 242,712 B / 3,371 rows. No screenshots or export requests during timed captures. The server checks the live boot UUID; the independent offline parser's optional externally supplied UUID flag was left false because there is no separate UUID collection, rather than self-asserting the header identity. It parsed 3,370 actual work submits, with **zero invalid/trailing/overwritten/contention dropped/sequence gaps**, no cap.

All **1,391/1,391** exact linked direct display records matched one actual final work fence in the trace; zero missing, unknown, contradictory or ambiguous tokens. None were multi-chunk or additional signal-only calls in these matched samples. Maximum observed kernel-call duration 402us, sync-wait maximum 17us, and ring-space wait zero in every joined record. Scene P95 in milliseconds:

| Scene | Matched | Submit entry → final reply | Final reply → actual fence observed | Validation after reply |
|---|---:|---:|---:|---:|
| Home stress | 253 | 0.024 | 2.949 | 0.113 |
| Spotlight open | 122 | 0.042 | 9.641 | 0.193 |
| Spotlight close | 60 | 0.275 | 11.682 | 0.153 |
| Notification open | 84 | 0.116 | 22.787 | 0.176 |
| Notification close | 137 | 0.082 | 14.873 | 0.139 |
| Home landscape | 33 | 0.278 | 22.925 | 0.126 |
| Home portrait | 31 | 0.053 | 27.872 | 0.093 |
| Wallpaper gallery open | 46 | 0.304 | 30.941 | 0.218 |
| Wallpaper gallery close | 17 | 0.409 | 42.982 | 0.248 |
| Bilibili stress / forward / back | 183 / 212 / 213 | 0.044 / 0.043 / 0.040 | 6.430 / 5.808 / 5.738 | 0.195 / 0.203 / 0.268 |

Thus the successful submit/admission RPC and ring-space wait are not the dominant multi-millisecond delays in these measured transition and gallery scenes; the major wait is **after actual successful final admission**, before real fence observation. This interval still includes dependency/ring ordering, hardware execution, and observation; it is not a direct GPU execution measurement. Separately R42 exact stage traces showed producer holes after the previous native retirement. A next revision must correlate real accepted tagged GPU job and HW start/end/retirement to split the post-admission interval—do not invent early completion, force GPU frequency, or flatten native resource lifetimes.

The 12 diagnostic motion captures had 2 PASS / 10 FAIL, weighted 79.81% <=10.5ms, 12 gaps >=50ms, 688 missed refreshes, zero panel sample or GPU health errors (raw local `r43-pipeline-export-live`, `r43-pipeline-export-boot`). In the previous 14-scene diagnostic smoke, sampled cumulative Tier3+ rose 14→35 and boot peak Prime reached 101.1C; normal 40-scene sampled Tier3+ rose 0→6 and Prime peak 93.8C. The present 12-scene sample ended at 1 Tier3+, Prime peak 86.1C. Different boot/content/temperature states prohibit a causal conclusion; observer I/O and diagnostic perturbation must be measured in repeated same-binary off/on runs. Neither ordinary nor diagnostic build is a full fluidity pass. No frequency, temperature threshold, or native resolution changed.

After capture the tablet was RAM-booted back to the R43 ordinary wrap-only image. The existing authenticated `/health` returned 200 and the diagnostic-only trace endpoint returned 404, confirming the ordinary service was restored. Native AppSync screenshot 1904×3040: the first post-orientation capture showed a transient Dock band, the settled repeat was visually intact; this is a capture/transition observation, not proof of a physical scanout defect or resolution change. Leave the visual transition gate open. No production partition was flashed.
