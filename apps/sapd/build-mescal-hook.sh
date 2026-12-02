#!/bin/bash
# Build & verify /usr/lib/EldenMescalHook.dylib (arm64e-apple-ios27.0) + run macOS host tests.
set -euo pipefail

SAPD_ROOT="$(cd "$(dirname "$0")" && pwd)"
SRC="$SAPD_ROOT/src/EldenMescalHook.m"
OUT="$SAPD_ROOT/out"
WORK="$SAPD_ROOT/work"
mkdir -p "$OUT" "$WORK"

SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
HOST_SDK="$(xcrun --sdk macosx --show-sdk-path)"

echo "=== 1. Building EldenMescalHook.dylib (arm64e-apple-ios27.0) ==="
xcrun clang \
  -target arm64e-apple-ios27.0 \
  -isysroot "$SDK" \
  -fobjc-arc -O2 -Wall -Wextra -Werror \
  -dynamiclib \
  -framework Foundation \
  -install_name /usr/lib/EldenMescalHook.dylib \
  -Wl,-compatibility_version,1.0.0 \
  -Wl,-current_version,1.0.0 \
  -Wl,-no_warn_inits \
  "$SRC" \
  -o "$OUT/EldenMescalHook.dylib"

codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 --timestamp=none \
  --identifier org.unixnu.elden.mescal \
  "$OUT/EldenMescalHook.dylib"

echo "=== 2. Verifying iOS EldenMescalHook.dylib ==="
file "$OUT/EldenMescalHook.dylib"
otool -L "$OUT/EldenMescalHook.dylib"
if otool -L "$OUT/EldenMescalHook.dylib" | grep -q "UIKit\|AppleMediaServices\|NetworkServiceProxy"; then
  echo "ERROR: unexpected link dependency in EldenMescalHook.dylib!" >&2
  exit 1
fi
codesign --verify --strict "$OUT/EldenMescalHook.dylib"
codesign -dv --verbose=4 "$OUT/EldenMescalHook.dylib" 2>&1 | grep -E "^(Identifier|Format|Page size|Hash type|CDHash)"
ls -la "$OUT/EldenMescalHook.dylib"

echo "=== 3. Building & running macOS host test suite (online + offline + non-allowlisted) ==="
xcrun clang \
  -isysroot "$HOST_SDK" \
  -fobjc-arc -O2 -Wall -Wextra -Werror \
  -dynamiclib \
  -Wl,-no_warn_inits \
  -framework Foundation \
  "$SRC" \
  -o "$WORK/EldenMescalHook-host.dylib"

# Link test-mescal-hook against AppleMediaServices (matching Weather, weatherd, AppStore, appstored, itunesstored)
# while leaving NetworkServiceProxy soft-linked (NOT linked) to verify EldenMescalHook hooks it before main()!
xcrun clang \
  -isysroot "$HOST_SDK" \
  -fobjc-arc -O2 -Wall -Wextra -Werror \
  -framework Foundation \
  -F"$HOST_SDK/System/Library/PrivateFrameworks" \
  -F/System/Library/PrivateFrameworks \
  -framework AppleMediaServices \
  "$SAPD_ROOT/src/test-mescal-hook.m" \
  -o "$WORK/test-mescal-hook"

# Launch sapd-host on port 18099 for online test
SAPD_ADDR="127.0.0.1:18099" "$OUT/sapd-host" >"$WORK/sapd-hook-test.log" 2>&1 &
SAPD_PID=$!
trap 'kill $SAPD_PID 2>/dev/null || true; wait $SAPD_PID 2>/dev/null || true' EXIT

for i in $(seq 1 30); do
  if curl -fsS http://127.0.0.1:18099/health >/dev/null 2>&1; then
    break
  fi
  sleep 0.2
done

# Test A: Online hooks (with lazy dlopen of AppleMediaServices + NetworkServiceProxy!)
DYLD_INSERT_LIBRARIES="$WORK/EldenMescalHook-host.dylib" \
  ELDEN_MESCAL_FORCE_ENABLE=1 \
  ELDEN_SAPD_PORT=18099 \
  TEST_MODE=online \
  "$WORK/test-mescal-hook"

# Stop sapd-host and test B: Offline fast-fail (<500ms, zero hang!)
kill "$SAPD_PID" 2>/dev/null || true
wait "$SAPD_PID" 2>/dev/null || true
trap - EXIT

DYLD_INSERT_LIBRARIES="$WORK/EldenMescalHook-host.dylib" \
  ELDEN_MESCAL_FORCE_ENABLE=1 \
  ELDEN_SAPD_PORT=18099 \
  TEST_MODE=offline \
  "$WORK/test-mescal-hook"

# Test C: Non-allowlisted process (no ELDEN_MESCAL_FORCE_ENABLE -> must NOT hook anything!)
xcrun clang -isysroot "$HOST_SDK" -fobjc-arc -framework Foundation -x objective-c - -o "$WORK/test-inert" <<'EOF'
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#include <assert.h>
#include <stdio.h>
int main(void) {
    dlopen("/System/Library/PrivateFrameworks/AppleMediaServices.framework/AppleMediaServices", RTLD_NOW);
    Class fp = objc_getClass("AMSMescalFairPlay");
    Method m = class_getInstanceMethod(fp, sel_registerName("isComplete"));
    IMP imp = method_getImplementation(m);
    Dl_info info;
    assert(dladdr((void *)imp, &info) != 0);
    assert(strstr(info.dli_fname, "EldenMescalHook") == NULL);
    printf("PASS [inert] Non-allowlisted process left completely untouched (%s)\n", info.dli_fname);
    return 0;
}
EOF
DYLD_INSERT_LIBRARIES="$WORK/EldenMescalHook-host.dylib" "$WORK/test-inert"

echo "=== ALL EldenMescalHook TESTS PASSED! ==="
