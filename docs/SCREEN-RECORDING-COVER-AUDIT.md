# Native screen recording / Photos cover audit

**Status: open, diagnostic ready.** A saved recording that plays but has a grey Photos cover is not automatically an encoder failure. Keep the system's ReplayKit capture, VideoToolbox encoder/decoder, AVFoundation asset handling and PhotoKit thumbnail generation; only change a lower-level compatibility path after a real failure is isolated. Do not generate a replacement poster or edit the photo library to hide the symptom.

## Existing hardware evidence (R38e)

The archived `r38e-screenrec/06_photos_library.jpg` and `06b_photos_videos_tab.jpg` show a grey cover with a cloud/availability glyph after saving a native recording. This reproduces the user's observation in the previously shipped recording implementation. The archived screenshots are only local evidence, not repository assets.

`r38e-screenrec/record_usb.log` contains the following distinct facts:

- `enc_open` succeeded for HEVC 1904x3040, 15 Mbps; the first frame contained a real sync/IDR access unit (53,420 bytes). `enc_close` reported 1,179 encoded frames.
- Three subsequent one-frame HEVC decoder sessions were opened with 104 bytes of decoder configuration and a four-byte NAL length. In each, the first input was the same-size sync access unit, and Iris reported an actual first output surface (9,338,880 bytes), 1904x3040, zero-copy. Two sessions closed with exactly one submitted and one emitted frame; the third was still open during the capture. This is evidence against a universally missing first keyframe, not proof of valid thumbnail pixels.
- `videocodecd` three single-frame `Demt` round-trips were reported as 55, 0 and 3 ms, with zero outstanding and held replies. The old fast-path telemetry does not report the guest error code. Native playback in `playback_live_usb.log` subsequently emitted more than 480 frames of the recording.

Do not infer an encoder configuration defect, a particular HEVC profile failure, or a Photos database defect solely from this evidence. A valid decoded output count does not prove the output data, the guest delivery status, or the final native thumbnail cache.

## Read-only native Cover Probe

The source-only `apps/VideoCoverProbe` application deliberately examines **one user-selected video** and reports just status, media metadata and small aggregate luminance statistics. It has no network uploader, Photos writes, media browser enumeration, asset identifier or path logging, and never displays media pixel content. Its selected PHPicker representation is temporarily copied inside the application's sandbox (maximum 512 MiB), then removed when the test completes. Any leftover probe-owned temporary files from a prior interrupted run are cleaned on launch. No original asset is modified. PhotoKit requests do not allow network retrieval; the system's native PHPicker may retrieve the selected representation, so use a newly recorded local clip for this test.

Build locally with the installed Xcode SDK (the build script only creates a new IPA; it does not install anything):

```sh
python3 -B apps/VideoCoverProbe/build.py --out /tmp/VideoCoverProbe.ipa
```

On the one physical tablet (coordinated by the main hardware operator):

1. Use the stock Control Center screen-recording action to capture a short, 5–10 s recording of the Home or Settings screen (no private content). Save using the system action. Confirm the Photos video opens and whether the cover is grey. Reopen Photos after 15–30 s and record if the cover appears. Do not delete or modify existing user assets.
2. Install the probe through the existing authorized application installation mechanism. Open **Cover Probe**. The optional PhotoKit permission is for a direct native cover comparison only. Since PhotoKit exposes a read/write authorization level rather than a read-only one, allow **limited access to the selected recording only** if desired. The probe never calls a PhotoKit write API. Selection through PHPicker works without granting broad library access, but the PhotoKit comparison would be unavailable.
3. Tap **选择一段录屏 / 视频**, select the newly recorded clip, then allow the report to finish. The report checks the native PhotoKit cover (`requestImageForAsset`, no network) and original asset (`requestAVAssetForVideo`, no network) if authorized, and separately examines the native PHPicker current movie representation. The original asset is the stronger evidence, because an exported/adjusted representation may differ.
4. For each native AVAsset, the report checks the video track, coded dimensions, duration, first compressed sample sync flag/PTS/DTS/duration, one native decoded NV12 frame, and `AVAssetImageGenerator` at exact time zero, actual first PTS, and a tolerant 0.25 s poster-style seek. Only aggregate brightness is displayed; this is a signal check, not a proof of color fidelity. Save a screenshot of the textual report, not the library or clip.
5. Repeat with a known good ordinary local video (if available and explicitly selected) and a short fresh screen recording in the other orientation. Capture subsequent Home motion, thermal and GPU memory state as separate regressions. The diagnostic intentionally exercises native video decode; do not measure it concurrently with a thermal baseline or fluidity capture.

Interpret the result in stages:

| Observation | Next root-cause branch |
|---|---|
| Compressed sample absent, not sync, invalid timing, or no proper track | Inspect native recording sample/asset creation, then VTPV `Eemt` timing, format description and sync attachment. A first-frame issue must reproduce on the actual file, not a guess from the cover. |
| Compressed sample is healthy but decoded NV12 absent or uniformly incorrect | Inspect Iris decode first-output publication, IOSurface contents, and VTPV `Demt` guest delivery; compare an ordinary clip. |
| Native decoded NV12 is good but image-generator exact time zero fails, actual first PTS succeeds | Investigate track start, edit/timing metadata and native poster-time semantics. Do not invent a replacement poster time. |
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

The tool retains uncertainty (no `native_cover_verified` PASS based on logs), does not correlate unlabelled concurrent legacy VTPV rows to an arbitrary Iris session, and emits no media data. The R38e historical capture yielded one first-sync encode, three first-sync decoder/output sessions, and two one-frame session closes. The new native probe compiled and signed on the Mac using the installed iOS SDK; the VTPV diagnostic compiled in an isolated arm64e XNU object build. Neither has yet been claimed as a device fix. The actual native cover gate remains open until the operator verifies the stock Photos thumbnail on the tablet.
