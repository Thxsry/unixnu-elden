#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the source-only VideoCoverProbe IPA locally, without installing it."""

from __future__ import annotations

import argparse
from pathlib import Path
import plistlib
import subprocess
import tempfile
import zipfile

SOURCE = Path(__file__).resolve().with_name("VideoCoverProbe.m")
BUNDLE_ID = "org.unixnu.VideoCoverProbe"


def build(out: Path) -> None:
    out = out.resolve()
    if out.exists():
        raise SystemExit(f"Output already exists: {out}")
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="elden-video-cover-probe-") as temp:
        root = Path(temp)
        app = root / "Payload" / "VideoCoverProbe.app"
        app.mkdir(parents=True)
        executable = app / "VideoCoverProbe"
        sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
        cmd = ["xcrun", "--sdk", "iphoneos", "clang", "-arch", "arm64", "-isysroot", sdk,
               "-mios-version-min=18.0", "-fobjc-arc", "-fmodules", "-O1", "-Wall", "-Wextra",
               "-Werror", "-Wno-deprecated-declarations", str(SOURCE), "-o", str(executable)]
        for framework in ("Foundation", "UIKit", "Photos", "PhotosUI", "AVFoundation", "CoreMedia",
                          "CoreVideo", "CoreGraphics", "UniformTypeIdentifiers"):
            cmd += ["-framework", framework]
        subprocess.run(cmd, check=True)
        orientation = ["UIInterfaceOrientationPortrait", "UIInterfaceOrientationPortraitUpsideDown",
                       "UIInterfaceOrientationLandscapeLeft", "UIInterfaceOrientationLandscapeRight"]
        (app / "Info.plist").write_bytes(plistlib.dumps({
            "CFBundleExecutable": executable.name,
            "CFBundleIdentifier": BUNDLE_ID,
            "CFBundleName": "VideoCoverProbe",
            "CFBundleDisplayName": "Cover Probe",
            "CFBundlePackageType": "APPL",
            "CFBundleShortVersionString": "1.0",
            "CFBundleVersion": "4",
            "CFBundleInfoDictionaryVersion": "6.0",
            "CFBundleSupportedPlatforms": ["iPhoneOS"],
            "LSRequiresIPhoneOS": True,
            "MinimumOSVersion": "18.0",
            "UIDeviceFamily": [1, 2],
            "UILaunchScreen": {},
            "UISupportedInterfaceOrientations": orientation,
            "UISupportedInterfaceOrientations~ipad": orientation,
            "NSPhotoLibraryUsageDescription": "仅用于读取你选中的视频封面；不会保存、修改或上传相册内容。",
            "PHPhotoLibraryPreventAutomaticLimitedAccessAlert": True,
            "UIApplicationSceneManifest": {
                "UIApplicationSupportsMultipleScenes": False,
                "UISceneConfigurations": {
                    "UIWindowSceneSessionRoleApplication": [{
                        "UISceneConfigurationName": "Default",
                        "UISceneDelegateClassName": "ProbeScene",
                    }]
                },
            },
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
    print(f"Built read-only probe (not installed): {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path, help="New .ipa path")
    build(parser.parse_args().out)
