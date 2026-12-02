#!/bin/bash
# Reproducible macOS host build for on-device sapd-ios (iOS arm64) and host sapd-host (darwin arm64).
# Uses ipatool v2.7.0 + Unicorn 2.1.4 (x86-only) with ipatool's iOS patch + 24B156 MAP_JIT cs_bypass fix.
set -euo pipefail

SAPD_ROOT="$(cd "$(dirname "$0")" && pwd)"
export PATH="$SAPD_ROOT/.tools/go/bin:/opt/homebrew/bin:$PATH"
export GOPATH="$SAPD_ROOT/.tools/gopath"
export GOMODCACHE="$SAPD_ROOT/.tools/gomodcache"
export GOCACHE="$SAPD_ROOT/.tools/gocache"

SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
HOST_SDK="$(xcrun --sdk macosx --show-sdk-path)"
CLANG="$(xcrun --sdk iphoneos -f clang)"
CLANGXX="$(xcrun --sdk iphoneos -f clang++)"
AR="$(xcrun -f ar)"
RANLIB="$(xcrun -f ranlib)"
INSTALL_NAME_TOOL="$(xcrun -f install_name_tool)"
JOBS="$(sysctl -n hw.ncpu)"

WORK="$SAPD_ROOT/work"
OUT="$SAPD_ROOT/out"
mkdir -p "$WORK" "$OUT/sap-cache/apple-assets-v2"

# 1. Verify CoreFP assets exist & copy into out/sap-cache/apple-assets-v2
HOST_ASSET_CACHE="$HOME/Library/Caches/ipatool/sap/apple-assets-v2"
for f in CommerceKit CommerceCore CoreFP CoreFP.icxs; do
  if [ ! -f "$HOST_ASSET_CACHE/$f" ]; then
    echo "Missing $HOST_ASSET_CACHE/$f — running sap-assets..."
    (cd "$WORK/ipatool" && go run ./cmd/sap-assets)
    break
  fi
done
for f in CommerceKit CommerceCore CoreFP CoreFP.icxs; do
  cp -f "$HOST_ASSET_CACHE/$f" "$OUT/sap-cache/apple-assets-v2/$f"
done

# 2. Place our sapd main.go into ipatool/cmd/sapd
mkdir -p "$WORK/ipatool/cmd/sapd"
cp -f "$SAPD_ROOT/src/main.go" "$WORK/ipatool/cmd/sapd/main.go"

# 3. Prepare clean patched Unicorn 2.1.4 tree for iOS arm64
UNI_SRC="$WORK/unicorn-2.1.4-ios"
rm -rf "$UNI_SRC" "$WORK/build-unicorn-ios"
mkdir -p "$UNI_SRC"
tar -xzf "$WORK/unicorn-2.1.4.tar.gz" --strip-components=1 -C "$UNI_SRC"
patch -d "$UNI_SRC" -p1 < "$WORK/ipatool/tools/patches/unicorn-ios.patch"

# Apply 24B156 stock XNU + AMFI MAP_JIT fix:
# On stock 24B156 XNU vm_fault.c, anonymous pages mapped PROT_EXEC without vm_map_entry.used_for_jit
# trigger cs_invalid_page() -> SIGKILL. Adding MAP_JIT (authorized by dynamic-codesigning entitlement
# in 24B156 AMFI _proc_check_map_anon) sets used_for_jit=true -> cs_bypass=true, while still toggling
# W^X cleanly via mprotect() (no Apple-only SPRR/APRR instructions on Qualcomm SM8750 Oryon!).
python3 - "$UNI_SRC/qemu/accel/tcg/translate-all.c" <<'PY'
import sys
from pathlib import Path
p = Path(sys.argv[1])
txt = p.read_text()
old = """    buf = mmap(NULL, size, prot, flags, -1, 0);
    if (buf == MAP_FAILED) {
        return NULL;
    }"""
new = """#if defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__) && defined(MAP_JIT)
    /* 24B156 stock XNU/AMFI: MAP_JIT marks vm_map_entry.used_for_jit -> cs_bypass=true in vm_fault.
     * Keep prot=PROT_READ|PROT_WRITE and toggle via mprotect() (safe on non-APRR SM8750 Oryon). */
    buf = mmap(NULL, size, prot, flags | MAP_JIT, -1, 0);
    if (buf == MAP_FAILED) {
        buf = mmap(NULL, size, prot, flags, -1, 0);
    }
#else
    buf = mmap(NULL, size, prot, flags, -1, 0);
#endif
    if (buf == MAP_FAILED) {
        return NULL;
    }"""
assert txt.count(old) == 1, "alloc_code_gen_buffer mmap anchor not found"
p.write_text(txt.replace(old, new, 1))
print("Patched translate-all.c with 24B156 MAP_JIT cs_bypass support")
PY

# 4. Build compiler wrappers for iOS arm64 (deployment target 16.5; -Os for tight size)
mkdir -p "$WORK/bin"
cat > "$WORK/bin/ios-clang" <<EOF
#!/bin/sh
exec "$CLANG" -target arm64-apple-ios16.5 -isysroot "$SDK" -Qunused-arguments "\$@"
EOF
cat > "$WORK/bin/ios-clang++" <<EOF
#!/bin/sh
exec "$CLANGXX" -target arm64-apple-ios16.5 -isysroot "$SDK" -Qunused-arguments "\$@"
EOF
chmod +x "$WORK/bin/ios-clang" "$WORK/bin/ios-clang++"

echo "=== Building Unicorn 2.1.4 static lib (x86-only) for iOS arm64 ==="
cmake -S "$UNI_SRC" -B "$WORK/build-unicorn-ios" -G Ninja \
  -DCMAKE_SYSTEM_NAME=Darwin \
  -DCMAKE_SYSTEM_PROCESSOR=arm64 \
  -DCMAKE_OSX_SYSROOT="$SDK" \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=16.5 \
  -DCMAKE_C_COMPILER="$WORK/bin/ios-clang" \
  -DCMAKE_CXX_COMPILER="$WORK/bin/ios-clang++" \
  -DCMAKE_AR="$AR" \
  -DCMAKE_RANLIB="$RANLIB" \
  -DCMAKE_INSTALL_NAME_TOOL="$INSTALL_NAME_TOOL" \
  -DCMAKE_BUILD_TYPE=MinSizeRel \
  -DBUILD_SHARED_LIBS=OFF \
  -DUNICORN_ARCH=x86 \
  -DUNICORN_BUILD_TESTS=OFF \
  -DUNICORN_INSTALL=OFF
cmake --build "$WORK/build-unicorn-ios" --parallel "$JOBS"

ls -lh "$WORK/build-unicorn-ios/libunicorn.a"

# 5. Build sapd-ios (arm64) statically linking libunicorn.a
echo "=== Building sapd-ios (ios/arm64) ==="
(
  cd "$WORK/ipatool"
  CGO_ENABLED=1 GOOS=ios GOARCH=arm64 \
    CC="$WORK/bin/ios-clang" \
    CGO_CFLAGS="-Os" \
    CGO_LDFLAGS="-Wl,-force_load,$WORK/build-unicorn-ios/libunicorn.a -Wl,-export_dynamic -framework CoreFoundation -framework IOKit" \
    go build -trimpath -ldflags='-s -w' -o "$OUT/sapd-ios" ./cmd/sapd
)

# 6. 4K SHA-256 ad-hoc sign sapd-ios with entitlements matching 24B156 AMFI static trustcache
codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 --timestamp=none \
  --identifier org.unixnu.elden.sapd \
  --entitlements "$SAPD_ROOT/src/sapd-ent.plist" \
  "$OUT/sapd-ios"

# 7. Build native macOS host test binary sapd-host (darwin/arm64)
echo "=== Building sapd-host (darwin/arm64) ==="
(
  cd "$WORK/ipatool"
  CGO_ENABLED=1 GOOS=darwin GOARCH=arm64 \
    go build -trimpath -ldflags='-s -w' -o "$OUT/sapd-host" ./cmd/sapd
)

echo "=== Build verification ==="
file "$OUT/sapd-ios" "$OUT/sapd-host"
otool -L "$OUT/sapd-ios"
codesign --verify --strict "$OUT/sapd-ios"
codesign -dv --verbose=4 --entitlements :- "$OUT/sapd-ios" 2>&1
ls -la "$OUT/sapd-ios" "$OUT/sapd-host" "$OUT/sap-cache/apple-assets-v2/"
