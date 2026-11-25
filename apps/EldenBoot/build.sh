#!/bin/bash
# Builds EldenBoot.app and EldenBoot.ipa for Lenovo Legion Y700 Gen 4 (TB322FC / 24B156).
# Uses thin arm64 matching our proven 24B156 AppSync sideloaded apps (EldenGpuSuite, EldenHello),
# because appsync_should_clear_platform clears CS_PLATFORM_BINARY on user .app bundles.
# Override ARCH=arm64e if testing with -arm64e_preview_abi.
set -euo pipefail
cd "$(dirname "$0")"

SDK=$(xcrun --sdk iphoneos --show-sdk-path)
ARCH=${ARCH:-arm64}
MIN_IOS=${MIN_IOS:-18.0}
BUNDLE_ID="org.unixnu.elden.boot"
APP_NAME="EldenBoot"

rm -rf build
mkdir -p "build/Payload/${APP_NAME}.app" "build/tools"
APP="build/Payload/${APP_NAME}.app"

# 1. Build native macOS CoreGraphics icon generator and render crisp PNG app icons.
xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror \
  -framework Foundation -framework CoreGraphics -framework ImageIO \
  tools/gen_icon.m -o build/tools/gen_icon
build/tools/gen_icon "$APP"

# 2. Cross-compile native iPadOS UIKit app (zero NSURLSession, pure POSIX loopback socket).
xcrun --sdk iphoneos clang -arch "$ARCH" -isysroot "$SDK" "-mios-version-min=${MIN_IOS}" \
  -fobjc-arc -O2 -Wall -Wextra -Werror \
  -framework UIKit -framework Foundation -framework QuartzCore -framework CoreGraphics \
  src/main.m src/EldenLocalClient.m src/EldenBootViewController.m \
  -o "${APP}/${APP_NAME}"

# 3. Generate Info.plist (UIWindowScene, Portrait + Landscape, Dark/Light adaptive, Local Networking).
cat > "${APP}/Info.plist" <<PL
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleDisplayName</key>
    <string>${APP_NAME}</string>
    <key>CFBundleExecutable</key>
    <string>${APP_NAME}</string>
    <key>CFBundleIdentifier</key>
    <string>${BUNDLE_ID}</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>${APP_NAME}</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>CFBundleSupportedPlatforms</key>
    <array>
        <string>iPhoneOS</string>
    </array>
    <key>CFBundleIconFiles</key>
    <array>
        <string>AppIcon76x76@2x~ipad.png</string>
        <string>AppIcon83.5x83.5@2x~ipad.png</string>
        <string>AppIcon60x60@2x.png</string>
        <string>AppIcon60x60@3x.png</string>
    </array>
    <key>CFBundleIcons</key>
    <dict>
        <key>CFBundlePrimaryIcon</key>
        <dict>
            <key>CFBundleIconFiles</key>
            <array>
                <string>AppIcon60x60@2x.png</string>
                <string>AppIcon60x60@3x.png</string>
            </array>
            <key>UIPrerenderedIcon</key>
            <true/>
        </dict>
    </dict>
    <key>CFBundleIcons~ipad</key>
    <dict>
        <key>CFBundlePrimaryIcon</key>
        <dict>
            <key>CFBundleIconFiles</key>
            <array>
                <string>AppIcon76x76@2x~ipad.png</string>
                <string>AppIcon83.5x83.5@2x~ipad.png</string>
                <string>AppIcon60x60@2x.png</string>
                <string>AppIcon60x60@3x.png</string>
            </array>
            <key>UIPrerenderedIcon</key>
            <true/>
        </dict>
    </dict>
    <key>LSRequiresIPhoneOS</key>
    <true/>
    <key>MinimumOSVersion</key>
    <string>${MIN_IOS}</string>
    <key>UIDeviceFamily</key>
    <array>
        <integer>1</integer>
        <integer>2</integer>
    </array>
    <key>UILaunchScreen</key>
    <dict/>
    <key>UISupportedInterfaceOrientations</key>
    <array>
        <string>UIInterfaceOrientationPortrait</string>
        <string>UIInterfaceOrientationPortraitUpsideDown</string>
        <string>UIInterfaceOrientationLandscapeLeft</string>
        <string>UIInterfaceOrientationLandscapeRight</string>
    </array>
    <key>UISupportedInterfaceOrientations~ipad</key>
    <array>
        <string>UIInterfaceOrientationPortrait</string>
        <string>UIInterfaceOrientationPortraitUpsideDown</string>
        <string>UIInterfaceOrientationLandscapeLeft</string>
        <string>UIInterfaceOrientationLandscapeRight</string>
    </array>
    <key>NSAppTransportSecurity</key>
    <dict>
        <key>NSAllowsLocalNetworking</key>
        <true/>
    </dict>
    <key>NSLocalNetworkUsageDescription</key>
    <string>通过本机回环接口 (127.0.0.1:8080) 查询系统状态并触发安全重启。</string>
    <key>UIApplicationSceneManifest</key>
    <dict>
        <key>UIApplicationSupportsMultipleScenes</key>
        <false/>
        <key>UISceneConfigurations</key>
        <dict>
            <key>UIWindowSceneSessionRoleApplication</key>
            <array>
                <dict>
                    <key>UISceneConfigurationName</key>
                    <string>Default</string>
                    <key>UISceneDelegateClassName</key>
                    <string>EldenSceneDelegate</string>
                </dict>
            </array>
        </dict>
    </dict>
</dict>
</plist>
PL
plutil -lint "${APP}/Info.plist" >/dev/null

# 4. Ad-hoc sign bundle (4 KiB pages, SHA-256, entitlements matching bundle ID).
codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 \
  --identifier "${BUNDLE_ID}" --entitlements ent.plist "${APP}"
codesign -vv --strict "${APP}"

# 5. Export both build/EldenBoot.app and build/EldenBoot.ipa.
cp -R "${APP}" "build/${APP_NAME}.app"
codesign -vv --strict "build/${APP_NAME}.app"
(cd build && zip -qr "${APP_NAME}.ipa" Payload)

echo "=== Built ${PWD}/build/${APP_NAME}.app & ${PWD}/build/${APP_NAME}.ipa ==="
file "build/${APP_NAME}.app/${APP_NAME}"
otool -L "build/${APP_NAME}.app/${APP_NAME}"
ls -lh "build/${APP_NAME}.ipa"
