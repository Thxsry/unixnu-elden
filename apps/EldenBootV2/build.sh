#!/bin/bash
# Builds EldenBootV2.app and build/EldenBootV2.ipa for Lenovo Legion Y700 Gen 4 (TB322FC / 24B156).
# Pure POSIX loopback socket (127.0.0.1:8080), zero NSURLSession / ATS dependency, Airplane Mode safe.
set -euo pipefail
cd "$(dirname "$0")"

SDK=$(xcrun --sdk iphoneos --show-sdk-path)
ARCH=${ARCH:-arm64}
MIN_IOS=${MIN_IOS:-18.0}
BUNDLE_ID="org.unixnu.elden.boot.v2"
APP_NAME="EldenBootV2"

rm -rf build
mkdir -p "build/Payload/${APP_NAME}.app" "build/tools"
APP="build/Payload/${APP_NAME}.app"

# 1. Build native macOS CoreGraphics icon generator and render PNG icons.
xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror \
  -framework Foundation -framework CoreGraphics -framework ImageIO \
  tools/gen_icon_v2.m -o build/tools/gen_icon_v2
build/tools/gen_icon_v2 "$APP"

# 2. Cross-compile thin arm64 UIKit app (zero NSURLSession, pure POSIX loopback socket).
xcrun --sdk iphoneos clang -arch "$ARCH" -isysroot "$SDK" "-mios-version-min=${MIN_IOS}" \
  -fobjc-arc -O2 -Wall -Wextra -Werror \
  -framework UIKit -framework Foundation -framework QuartzCore -framework CoreGraphics \
  src/main.m \
  src/EldenLocalClient.m \
  src/EldenUIHelpers.m \
  src/EldenBootPowerVC.m \
  src/EldenHapticsLabVC.m \
  src/EldenHardwareStatusVC.m \
  -o "${APP}/${APP_NAME}"

# 3. Generate Info.plist (UIWindowScene, Portrait + Landscape, Dark/Light adaptive).
cat > "${APP}/Info.plist" <<PL
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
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
    <string>2.0</string>
    <key>CFBundleVersion</key>
    <string>2</string>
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
                    <string>EldenV2SceneDelegate</string>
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
codesign --verify --strict "${APP}"

# 5. Export build/EldenBootV2.app and build/EldenBootV2.ipa.
cp -R "${APP}" "build/${APP_NAME}.app"
codesign --verify --strict "build/${APP_NAME}.app"
(cd build && zip -qr "${APP_NAME}.ipa" Payload)

echo "=== Built ${PWD}/build/${APP_NAME}.app & ${PWD}/build/${APP_NAME}.ipa ==="
file "build/${APP_NAME}.app/${APP_NAME}"
codesign -dvvv "build/${APP_NAME}.app" 2>&1 | grep -E "Identifier=|CDHash=|Page size=|Hash type="
unzip -l "build/${APP_NAME}.ipa" | head -n 20
ls -lh "build/${APP_NAME}.ipa"
