#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build an IPA with a generated local video and compiled Metal library.

No install, device interaction, or mutation of external staging directories.
"""
from __future__ import annotations
import argparse
from pathlib import Path
import hashlib
import json
import plistlib
import shutil
import subprocess
import tempfile
import zipfile

SOURCE = Path(__file__).resolve().parent
BUNDLE_ID = "org.unixnu.EldenPowerBench"


def make_video(out: Path) -> dict:
    """Original procedural test pattern; no input media, audio or network."""
    ffmpeg = shutil.which("ffmpeg")
    ffprobe = shutil.which("ffprobe")
    if not ffmpeg or not ffprobe:
        raise SystemExit("Install ffmpeg/ffprobe locally to generate the original H.264 test clip.")
    # 65s is intentionally longer than the longest workload. No file loop
    # boundary or seek is introduced into the 60s steady playback window.
    subprocess.run([
        ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "error", "-f", "lavfi",
        "-i", "testsrc2=size=1920x1080:rate=30:duration=65",
        "-c:v", "libx264", "-preset", "veryfast", "-pix_fmt", "yuv420p",
        "-profile:v", "high", "-level:v", "4.0", "-g", "60", "-keyint_min", "60",
        "-sc_threshold", "0", "-b:v", "3500k", "-maxrate", "3500k", "-bufsize", "7000k",
        "-threads", "4", "-an", "-map_metadata", "-1", "-movflags", "+faststart", str(out),
    ], check=True)
    evidence = json.loads(subprocess.check_output([ffprobe, "-v", "error", "-show_streams", "-show_format",
                                                   "-of", "json", str(out)], text=True))
    streams = evidence["streams"]
    if len(streams) != 1:
        raise RuntimeError("Expected only the generated video stream")
    track = streams[0]
    if (track.get("codec_name"), track.get("width"), track.get("height"), track.get("avg_frame_rate")) != ("h264", 1920, 1080, "30/1"):
        raise RuntimeError(f"Unexpected video format: {track.get('codec_name')} {track.get('width')}x{track.get('height')}")
    duration = float(track["duration"])
    if duration < 64.9:
        raise RuntimeError(f"Video too short ({duration}s)")
    return {"codec": "h264", "width": 1920, "height": 1080, "fps": 30, "duration_s": duration,
            "bytes": out.stat().st_size, "sha256": hashlib.sha256(out.read_bytes()).hexdigest(),
            "source": "generated ffmpeg testsrc2, no input files", "frame_count": int(track.get("nb_frames", "0"))}


def build(out: Path) -> None:
    out = out.resolve()
    if out.exists():
        raise SystemExit(f"Output already exists: {out}")
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="elden-power-bench-") as temp:
        root = Path(temp)
        app = root / "Payload" / "EldenPowerBench.app"
        app.mkdir(parents=True)
        executable = app / "EldenPowerBench"
        sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
        subprocess.run(["xcrun", "--sdk", "iphoneos", "clang", "-arch", "arm64", "-isysroot", sdk,
                        "-mios-version-min=18.0", "-fobjc-arc", "-fmodules", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-Wno-deprecated-declarations",
                        str(SOURCE / "PowerBench.m"), "-o", str(executable),
                        "-framework", "Foundation", "-framework", "UIKit",
                        "-framework", "Metal", "-framework", "MetalKit",
                        "-framework", "QuartzCore", "-framework", "AVFoundation",
                        "-framework", "CoreMedia"], check=True)
        air = root / "Shaders.air"
        subprocess.run(["xcrun", "--sdk", "iphoneos", "metal", "-std=metal3.0",
                        "-mios-version-min=18.0", "-c", str(SOURCE / "Shaders.metal"), "-o", str(air)], check=True)
        subprocess.run(["xcrun", "--sdk", "iphoneos", "metallib", str(air), "-o", str(app / "default.metallib")], check=True)
        clip = make_video(app / "bench-1080p30.mp4")
        (app / "workload.json").write_text(json.dumps({"schema": 1, "video": clip, "metal_target_fps": 60,
                                                        "cpu_matrix_size": 32, "cpu_workers": [1, 4],
                                                        "scroll_pt_s": 900, "durations_s": [15, 30, 60]}, indent=2))
        orientation = ["UIInterfaceOrientationPortrait", "UIInterfaceOrientationPortraitUpsideDown",
                       "UIInterfaceOrientationLandscapeLeft", "UIInterfaceOrientationLandscapeRight"]
        (app / "Info.plist").write_bytes(plistlib.dumps({
            "CFBundleExecutable": executable.name, "CFBundleIdentifier": BUNDLE_ID,
            "CFBundleName": "EldenPowerBench", "CFBundleDisplayName": "Power Bench",
            "CFBundlePackageType": "APPL", "CFBundleShortVersionString": "1.1", "CFBundleVersion": "2",
            "CFBundleInfoDictionaryVersion": "6.0", "CFBundleSupportedPlatforms": ["iPhoneOS"],
            "LSRequiresIPhoneOS": True, "MinimumOSVersion": "18.0", "UIDeviceFamily": [1, 2],
            "UILaunchScreen": {}, "UISupportedInterfaceOrientations": orientation,
            "UISupportedInterfaceOrientations~ipad": orientation,
            "UIApplicationSceneManifest": {"UIApplicationSupportsMultipleScenes": False, "UISceneConfigurations": {
                "UIWindowSceneSessionRoleApplication": [{"UISceneConfigurationName": "Default", "UISceneDelegateClassName": "BenchScene"}]}},
        }))
        entitlements = root / "entitlements.plist"
        entitlements.write_bytes(plistlib.dumps({"application-identifier": "UNIXNU0000." + BUNDLE_ID}))
        subprocess.run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
                        "--entitlements", str(entitlements), str(app)], check=True)
        subprocess.run(["codesign", "--verify", "--strict", str(app)], check=True)
        with zipfile.ZipFile(out, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
            for file in sorted(app.rglob("*")):
                if file.is_file():
                    archive.write(file, file.relative_to(root))
    print(f"Built and signature-verified (not installed): {out}")
    print(json.dumps(clip, indent=2))


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--out", required=True, type=Path, help="New IPA path")
    build(p.parse_args().out)
