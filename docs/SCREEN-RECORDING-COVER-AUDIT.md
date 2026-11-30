# Native screen recording / Photos cover audit

**Status: open. R42/R43 reproduce a native Photos missing-cover resource; R43 also exposes an intermittent tolerant image-generator seek failure.** A saved recording that plays but has a grey Photos cover is not automatically an encoder failure. Keep the system's ReplayKit capture, VideoToolbox encoder/decoder, AVFoundation asset handling and PhotoKit thumbnail generation; only change a lower-level compatibility path after a real failure is isolated. Do not generate a replacement poster or edit the photo library to hide the symptom.

## Existing hardware evidence (R38e)

The archived `r38e-screenrec/06_photos_library.jpg` and `06b_photos_videos_tab.jpg` show a grey cover with a cloud/availability glyph after saving a native recording. This reproduces the user's observation in the previously shipped recording implementation. The archived screenshots are only local evidence, not repository assets.

`r38e-screenrec/record_usb.log` contains the following distinct facts:

- `enc_open` succeeded for HEVC 1904x3040, 15 Mbps; the first frame contained a real sync/IDR access unit (53,420 bytes). `enc_close` reported 1,179 encoded frames.
- Three subsequent one-frame HEVC decoder sessions were opened with 104 bytes of decoder configuration and a four-byte NAL length. In each, the first input was the same-size sync access unit, and Iris reported an actual first output surface (9,338,880 bytes), 1904x3040, zero-copy. Two sessions closed with exactly one submitted and one emitted frame; the third was still open during the capture. This is evidence against a universally missing first keyframe, not proof of valid thumbnail pixels.
- `videocodecd` three single-frame `Demt` round-trips were reported as 55, 0 and 3 ms, with zero outstanding and held replies. The old fast-path telemetry does not report the guest error code. Native playback in `playback_live_usb.log` subsequently emitted more than 480 frames of the recording.

Do not infer an encoder configuration defect, a particular HEVC profile failure, or a Photos database defect solely from this evidence. A valid decoded output count does not prove the output data, the guest delivery status, or the final native thumbnail cache.

## R42 real-device result (fresh native recording)

The main hardware operator reproduced the grey cover on a fresh native 25.413 s recording, waited at least 30 s and confirmed the video can play. An earlier saved recording had acquired a real cover, so this is not yet evidence that Photos can never generate video covers.

- Native HEVC encoder session 5: 1904x3040, 15 Mbps, first IDR 50,704 bytes, 512 encoded frames on close. Subsequent decoder sessions 6–9 each requested that same-size first IDR, 104-byte config, and emitted a 1904x3040 zero-copy output (9,338,880 bytes). The newer independent video-start diagnostic confirms all four native guest replies succeeded (`why=replied guestErr=0 err=0 outstanding=0`). From incoming frame request to image ready was 65–75 ms; guest round-trip was approximately 57.8/0.7/4.1/0.7 ms. No missing first decode or guest delivery rejection explains these four requests.
- **Native PhotoKit cover:** nil, `PHPhotosErrorDomain/3303`; v2 displayed degraded/cloud/cancelled as zero but did not distinguish absent flags. The public installed iPhoneOS 27.2 SDK `Photos.framework/Headers/PHError.h` defines 3303 as `PHPhotosErrorMissingResource` (asset resource missing), not a codec, permission, invalid-resource-validation or network-required code. The same selected asset's native `requestAVAssetForVideo` returned the original asset successfully with no error; the clip was available locally. The probe used limited access to only the explicitly selected fresh recording.
- **Native original and PHPicker current representation:** both identify a 1904x3040 `hvc1` track, 25.413 s asset duration and 25.377 s video-track duration, track start 0. The independent native `AVAssetReader` decoded first NV12 (420v) image had Y min/max/mean 23/156/60 at PTS zero for both representations. The native `AVAssetImageGenerator` exact zero request succeeded for both, returning a non-uniform 160x256 image with grayscale min/max/mean 1/152/57; tolerant 0.25 s request also succeeded (actual time zero is within the requested tolerance). Aggregate signal establishes a real image, not bit-exact color correctness.
- The v2 probe originally attempted to examine only the first compressed `CMSampleBufferRef`. It reported zero *block-buffer* bytes, zero PTS and duration, invalid DTS. That is **inconclusive**, not a zero-byte real sync frame: the public CoreMedia SDK explicitly permits zero-sample marker buffers (`kCMSampleBufferAttachmentKey_EmptyMedia`, duration/end markers), and sample-reference buffers can have a NULL block buffer despite real sample sizes. The v3 probe now scans up to 32 buffers, reports known marker flags and actual sample count/size, and distinguishes compressed samples with data from file-reference samples, without printing reference URLs. The historical 50,704-byte first IDR actually submitted to Iris and successful exact-zero native image already show that a usable first access unit exists.

## R43 ordinary-image retest (same selected recording; v4 local-only)

The main hardware operator reran the v4 probe on the **same** R42 recording under the ordinary R43 image, with PHPicker file comparison and PhotoKit network access disabled. The local textual screenshot `r43-wrap-normal-boot/cover-v4-report-native.jpg` and `ui.log` establish:

- Exactly one public resource (`PHAssetResourceTypeVideo = 2`, as defined in the public SDK `Photos.framework/Headers/PhotosTypes.h`), UTI `public.mpeg-4`, size 18,852,724 bytes, 1904x3040. This list does **not** enumerate private thumbnail derivatives. Both high-quality 256-pixel and fast 128-pixel native PhotoKit cover requests returned nil with `PHPhotosErrorDomain/3303`; no underlying error chain was supplied. `degraded=0`, while cloud and cancelled flags were absent/unknown, **not** proof of false. The native original asset request still succeeded locally without error. Failure is therefore reproduced across these two requested sizes/quality modes and across R42/R43; it is not merely one high-quality-size cache miss or a new asset that cannot be read.
- The first `AVAssetReader` compressed-output buffer was **non-coded** (zero samples, zero sample/block bytes, ready, PTS zero, duration zero). All reported known marker flags were false, so do not identify it specifically as an empty edit. The next buffer, ordinal 2, was the actual sync coded sample: sample count 1, sample and block sizes both 50,704 bytes, ready, not a file reference, PTS and DTS zero, duration 35/600 s (~58 ms), no trim attachments. This resolves the misleading v2 zero-byte-first-buffer reading and matches the R42 hardware encoder/decoder IDR bytes.
- Native decoded first NV12 at PTS zero again had Y min/max/mean 23/156/60; exact-zero `AVAssetImageGenerator` again succeeded, 160x256, grayscale min/max/mean 1/152/57. **However, the subsequent tolerant 0.25 s request failed** (no image, invalid actual time) with `AVFoundationErrorDomain/-11800 -> NSOSStatusErrorDomain/-12792`. In R42 the same tolerant request succeeded for both native original and PHPicker representation. Do not claim all native frame-generation/seek paths are stable. Local iPhoneOS 27.2 SDK `AVFoundation.framework/Headers/AVError.h` defines -11800 as `AVErrorUnknown`. An offline search of the installed iPhoneOS and macOS 27.2 SDK headers/interfaces and available R42/R43 USB logs found no authoritative public symbolic name or root-cause interpretation for the underlying -12792. Preserve its raw domain/code; it is not evidence for a particular VideoToolbox, filesystem or format error.
- R43 ordinary USB log shows three 1904x3040 HEVC decoder sessions all with the first 50,704-byte IDR and actual first output: session 1 closed with 5 submitted/5 emitted, sessions 2 and 3 each 1/1. This is useful hardware evidence, but the ordinary image lacks the opt-in stage/guest-error timestamps, and the log does not identify which session maps to each image-generator request or contain the -12792. A decoded frame count does not prove the tolerant image result was delivered or converted successfully.

**Current fault boundary:** native recording, original-resource read, actual first sync sample, first native NV12 decode and exact-zero video-to-image conversion succeeded in both observed runs; the native PhotoKit thumbnail resource request repeatedly fails with MissingResource. R43 separately shows that tolerant seeking/generation is not uniformly reliable. Whether the tolerant failure contributes to the missing derivative is **unproven**. It would be premature to replace the encoder, force a different IDR, synthesize a cover, or assume all decoder/AVFoundation paths are healthy. The evidence does not identify which Photos derivative generation/registration operation failed (or was deferred), any specific private Photos database/file/daemon, or an iCloud cause.

Next read-only investigation: choose a known-good control recording explicitly, confirm repeated high/fast native cover retrieval, and compare repeated exact-zero and tolerant seeks in a fresh native generator instance versus the existing sequential request, on the same problem asset, with bounded stage/guest-error telemetry. A separate tolerant-seek failure should be reproducible and phase-correlated before linking it to thumbnail generation. If the same asset acquires a normal native cover later, record the elapsed time/foreground/background condition and repeat the fresh recording test. If resource failures persist, inspect the native derivative generation/service and resource-ingest lifecycle using targeted allowed system logs; do not change Photos content, bypass permission enforcement or force custom thumbnails.

## Read-only native Cover Probe

The source-only `apps/VideoCoverProbe` application deliberately examines **one user-selected video** and reports just status, media metadata and small aggregate luminance statistics. It has no network client/uploader, Photos writes, media browser enumeration, asset identifier or path logging, and never displays media pixel content. **Current v4 default is local-only:** PhotoKit requests explicitly disallow network access, and the app does not request a file from PHPicker. The native system picker UI still manages its own presentation, outside the app's control. The optional, default-off file-representation comparison must be explicitly enabled because PHPicker can retrieve the selected resource through iCloud; use only a freshly recorded local clip. In that optional mode its selected representation is temporarily copied inside the application's sandbox (maximum 512 MiB), then removed when the test completes. Any leftover probe-owned temporary files from a prior interrupted run are cleaned on launch. No original asset is modified.

Build locally with the installed Xcode SDK (the build script only creates a new IPA; it does not install anything):

```sh
python3 -B apps/VideoCoverProbe/build.py --out /tmp/VideoCoverProbe.ipa
```

On the one physical tablet (coordinated by the main hardware operator):

1. Use the stock Control Center screen-recording action to capture a short, 5–10 s recording of the Home or Settings screen (no private content). Save using the system action. Confirm the Photos video opens and whether the cover is grey. Reopen Photos after 15–30 s and record if the cover appears. Do not delete or modify existing user assets.
2. Install the probe through the existing authorized application installation mechanism. Open **Cover Probe**. Since PhotoKit exposes a read/write authorization level rather than a read-only one, allow **limited access to the selected recording only** for the default local-only test. The probe never calls a PhotoKit write API or changes a selected asset. Leave the optional PHPicker file-comparison switch off unless intentionally comparing a local file; selecting through PHPicker by itself does not grant PhotoKit access.
3. Tap **选择一段录屏 / 视频**, select the newly recorded clip, then allow the report to finish. The current v4 report checks native PhotoKit covers in two quality/size requests (`requestImageForAsset`, no network), public original/edited media resource metadata, and original asset (`requestAVAssetForVideo`, no network) if authorized. Only with the explicit optional switch does it separately examine the native PHPicker current movie representation. The original asset is the stronger evidence, because an exported/adjusted representation may differ. Missing PhotoKit info flags are reported as unknown, not false.
4. For each native AVAsset, the report checks the video track, coded dimensions, duration, first actual compressed sample sync flag/PTS/DTS/duration and any preceding marker buffers, one native decoded NV12 frame, and `AVAssetImageGenerator` at exact time zero, actual first coded PTS (if different), and a tolerant 0.25 s poster-style seek. Only aggregate brightness is displayed; this is a signal check, not a proof of color fidelity. Save a screenshot of the textual report, not the library or clip.
5. Repeat with a known good ordinary local video (if available and explicitly selected) and a short fresh screen recording in the other orientation. Capture subsequent Home motion, thermal and GPU memory state as separate regressions. The diagnostic intentionally exercises native video decode; do not measure it concurrently with a thermal baseline or fluidity capture.

Interpret the result in stages:

| Observation | Next root-cause branch |
|---|---|
| Compressed sample absent, not sync, invalid timing, or no proper track | Inspect native recording sample/asset creation, then VTPV `Eemt` timing, format description and sync attachment. A first-frame issue must reproduce on the actual file, not a guess from the cover. |
| Compressed sample is healthy but decoded NV12 absent or uniformly incorrect | Inspect Iris decode first-output publication, IOSurface contents, and VTPV `Demt` guest delivery; compare an ordinary clip. |
| Native decoded NV12 is good but image-generator exact time zero fails, actual first PTS succeeds | Investigate track start, edit/timing metadata and native poster-time semantics. Do not invent a replacement poster time. |
| Native decoded NV12 and exact-zero image succeed, but a repeated tolerant seek fails | Compare native generator lifetime/seek behavior, timestamps and decoder guest-delivery stages in a matched repeat. Do not use exact-zero success alone as a stability PASS or infer causal relation with a missing Photos derivative. |
| Native decoded NV12 is good but image-generator output fails or has bad signal at both requests | Inspect native video-to-image conversion (format/IOSurface/GPU), not the hardware encoder. |
| Both native AVAsset paths generate a valid image but PhotoKit cover is nil/cloud/error | Inspect native local Photos resource availability and thumbnail ingest/cache. Do not re-encode the file merely to fix the UI. |
| PhotoKit returns a high-quality cover but the stock Photos UI remains grey | Inspect native Photos UI/cache consumption and compositor presentation. |

If the probe cannot select/read the asset or the operating system reports a permission or resource availability error, record that explicitly as inconclusive. A successful `AVAssetImageGenerator` alone cannot close the Photos cover gate.

## Optional low-volume VTPV telemetry

This diagnostic requires a separate image compiled with `ELDEN_BUILD_MEDIA_DIAG=1` (the release builder selects it for `IRIS_COVER_DIAG=1`) and then the default-off `elden-iris-coverdiag=1` boot argument. Normal images completely omit the additional diagnostic code/state, so the boot flag by itself has no effect. Both the Iris and VTPV archive members must be rebuilt together with the same compile flag. It enables a first-encode (`Eemt`) timing/config/sync/guest-reply row, first decoded `Demt` guest reply/error and latency, and decode `Dfin` completion row. No media payloads, UUIDs, or paths are emitted. It neither changes encoder properties nor skips the existing native synchronization or image ownership. In the separately compiled image the runtime diagnostics can be independently disabled by omitting the boot argument.

Summarize a one-boot USB capture using:

```sh
python3 -B tools/elden_screenrec_diag.py --log path/to/usb.log --out /tmp/cover-report.json
python3 -B -m unittest discover -s tools -p test_elden_screenrec_diag.py -v
```

The tool retains uncertainty (no `native_cover_verified` PASS based on logs), does not correlate unlabelled concurrent legacy VTPV rows to an arbitrary Iris session, and emits no media data. The R38e historical capture yielded one first-sync encode, three first-sync decoder/output sessions, and two one-frame session closes. The native probe compiled and signed on the Mac using the installed iOS SDK; both v2 (R42) and the enhanced v4 local-only build (R43, with v3's non-coded-buffer fix and expanded native resource diagnostics) were exercised on the actual tablet as described above. The VTPV diagnostic compiled in an isolated arm64e XNU object build. The new local host test uses real CoreMedia marker and coded sample buffers and checks NotSync/reference classification under ASan/UBSan:

```sh
xcrun --sdk macosx clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
    apps/VideoCoverProbe/test_sample_info.c -framework CoreMedia -framework CoreFoundation \
    -o /tmp/test-cover-probe-sample-info
/tmp/test-cover-probe-sample-info
```

The actual native cover gate remains open until the operator verifies the stock Photos thumbnail on the tablet. No capture, encoder, decoder or Photos behavior was replaced by a custom workaround.
