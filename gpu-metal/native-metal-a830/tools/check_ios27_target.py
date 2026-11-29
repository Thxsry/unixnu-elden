#!/usr/bin/env python3
"""Host & `arm64e-apple-ios27.0` verification suite for `feat/a830-ipados27` (Phase 0 + Phase 1).

Verifies:
  1. Frozen cross-language schemas (`tools/verify_schemas.py`)
  2. Pinned Mesa `85fda3b36405` XML header bit-exact reproducibility (`tools/verify_mesa_pin.py`, 14 headers incl. `a8xx_*`)
  3. C++ `compiler-shim`, `pm4-a740`, C11 headers (incl. `pm4_a830/descriptors_a830.h`), and zero-Mesa `air-to-nir`
  4. `pm4-a830` ASan/UBSan tests + `cffdump` (`0x44050000`) decode assertions
  5. Live `air-to-nir` (`chip_id = 0x44050000`) compute/vertex/fragment compile + `ir3-disasm -c 44050000`
     verification against patched host Mesa `85fda3b36405` (when host Mesa build is present)
  6. Host Rust tests across all Darwin-native crates with `-D warnings`
  7. `arm64e-apple-ios` (`IPHONEOS_DEPLOYMENT_TARGET=27.0`) `cargo check` for core crates
     (`native-metal-schema`, `metal-plan`, `backend-xnu-adreno`, `native-metal-v2-ffi`)
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_MESA_ROOT = REPO_ROOT / "build/mesa-host-85fda3b36405"


def run(cmd: list[str], env: dict[str, str] | None = None) -> None:
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, cwd=REPO_ROOT, env=env, check=True)


def run_cpp_unit_tests_portable() -> None:
    """Run C++ ASan/UBSan unit tests (compiler-shim + pm4-a740) without requiring Linux paths."""
    with tempfile.TemporaryDirectory(prefix="nm_phase1_cpp_") as td:
        td_path = Path(td)

        # 1. compiler-shim C++ test + pure C11 header check
        shim_dir = REPO_ROOT / "cpp/compiler-shim"
        shim_bin = td_path / "compiler_shim_test"
        run([
            "g++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            f"-I{REPO_ROOT / 'schema/include'}",
            f"-I{shim_dir / 'include'}",
            str(shim_dir / "src/compiler_shim.cpp"),
            str(shim_dir / "tests/compiler_shim_test.cpp"),
            "-o", str(shim_bin),
        ])
        run([str(shim_bin)])

        c_check = td_path / "c11_cabi_check.c"
        c_check.write_text(
            '#include "native_metal/resource_contract.h"\n'
            '#include "compiler_shim/compiler_shim_cabi.h"\n'
            '#include "pm4_a740/pm4_a740_cabi.h"\n'
            '#include "pm4_a740/descriptors_a740.h"\n'
            '#include "pm4_a740/gmem_a740.h"\n'
            '#include "pm4_a740/ubwc_a740.h"\n'
            '#include "pm4_a830/descriptors_a830.h"\n'
            'int main(void) { return (NM_ADRENO830_CHIP_ID == 0x44050000u && NM_A830_BINDLESS_DESC_BYTES == 64u) ? 0 : 1; }\n'
        )
        run([
            "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            f"-I{REPO_ROOT / 'schema/include'}",
            f"-I{shim_dir / 'include'}",
            f"-I{REPO_ROOT / 'cpp/pm4-a740/include'}",
            f"-I{REPO_ROOT / 'cpp/pm4-a830/include'}",
            str(c_check), "-c", "-o", str(td_path / "c11_cabi_check.o"),
        ])

        # 2. pm4-a740 C++ ASan/UBSan test
        pm4_dir = REPO_ROOT / "cpp/pm4-a740"
        pm4_bin = td_path / "pm4_a740_test"
        run([
            "g++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            f"-I{REPO_ROOT / 'schema/include'}",
            f"-I{pm4_dir / 'include'}",
            f"-I{pm4_dir / 'third_party/mesa-registers/generated'}",
            str(pm4_dir / "src/ib_writer.cpp"),
            str(pm4_dir / "src/descriptors_a740.cpp"),
            str(pm4_dir / "src/ubwc_a740.cpp"),
            str(pm4_dir / "src/gmem_a740.cpp"),
            str(pm4_dir / "src/sysmem_3d.cpp"),
            str(pm4_dir / "src/emitter.cpp"),
            str(pm4_dir / "tests/pm4_a740_test.cpp"),
            "-o", str(pm4_bin),
        ])
        run([str(pm4_bin), str(td_path / "pm4_a740_test.rd")])

        # 3. air-to-nir zero-Mesa C ABI & cache compile check
        air_dir = REPO_ROOT / "cpp/air-to-nir"
        for src in ("air_to_nir_cabi.cpp", "air_cache.cpp"):
            run([
                "g++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-c",
                f"-I{air_dir / 'include'}",
                f"-I{air_dir / 'src'}",
                str(air_dir / "src" / src),
                "-o", str(td_path / f"{src}.o"),
            ])


def check_ios27_rust(toolchain: str, target_dir: Path) -> None:
    sdk = subprocess.check_output(
        ["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True
    ).strip()
    print(f"Detected iPhoneOS SDK: {sdk}", flush=True)

    objcopy = next(
        (
            p
            for p in [
                "/opt/homebrew/opt/llvm/bin/llvm-objcopy",
                shutil.which("llvm-objcopy") or "",
            ]
            if p and Path(p).is_file()
        ),
        None,
    )
    print(f"Detected llvm-objcopy: {objcopy or 'MISSING'}", flush=True)
    if not objcopy:
        raise SystemExit("llvm-objcopy is required for arm64e PAC symbol renames")

    env = dict(
        os.environ,
        IPHONEOS_DEPLOYMENT_TARGET="27.0",
        MACOSX_DEPLOYMENT_TARGET="14.0",
        RUSTC_BOOTSTRAP="1",
        RUSTFLAGS="-D warnings",
    )
    cargo = shutil.which("cargo") or str(Path.home() / ".cargo/bin/cargo")
    cmd = [
        cargo,
        f"+{toolchain}",
        "-Z",
        "build-std=std,panic_unwind",
        "check",
        "--target",
        "arm64e-apple-ios",
        "--target-dir",
        str(target_dir),
        "-p",
        "native-metal-schema",
        "-p",
        "metal-plan",
        "-p",
        "backend-xnu-adreno",
        "-p",
        "native-metal-v2-ffi",
    ]
    run(cmd, env=env)
    print("PASS: arm64e-apple-ios27.0 cargo check green for all 4 core Rust crates", flush=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--toolchain", default="1.98.0", help="Rust toolchain for -Z build-std")
    ap.add_argument("--skip-host", action="store_true", help="Skip host verification checks")
    ap.add_argument("--skip-ios", action="store_true", help="Skip arm64e-apple-ios cargo check")
    ap.add_argument("--require-mesa-host", action="store_true",
                    help="Fail if host Mesa build (ir3-disasm/cffdump/libfreedreno_ir3.a) is absent")
    ap.add_argument("--mesa-root", type=Path, default=DEFAULT_MESA_ROOT,
                    help="Host Mesa build root (created by tools/build_mesa_host.py)")
    args = ap.parse_args()

    mesa_build = args.mesa_root / "build"
    has_mesa_host = (
        (mesa_build / "src/freedreno/ir3/libfreedreno_ir3.a").is_file()
        and (mesa_build / "src/freedreno/isa/ir3-disasm").is_file()
        and (mesa_build / "src/freedreno/decode/cffdump").is_file()
    )
    if args.require_mesa_host and not has_mesa_host:
        raise SystemExit(
            f"ERROR: Host Mesa build missing under {args.mesa_root}; run tools/build_mesa_host.py first"
        )

    if not args.skip_host:
        print("=== [1/6] Frozen Schema Verification ===", flush=True)
        run([sys.executable, "tools/verify_schemas.py"])

        print("=== [2/6] Mesa Pin Verification (14/14 incl. a8xx_*) ===", flush=True)
        run([sys.executable, "tools/verify_mesa_pin.py"])

        print("=== [3/6] Portable C++ ASan/UBSan & Zero-Mesa AIR Compile Checks ===", flush=True)
        run_cpp_unit_tests_portable()

        print("=== [4/6] pm4-a830 ASan/UBSan & cffdump (0x44050000) Decode Checks ===", flush=True)
        pm4_cmd = [sys.executable, "cpp/pm4-a830/tools/run_pm4_a830_tests.py"]
        if has_mesa_host:
            pm4_cmd += [
                "--cffdump", str(mesa_build / "src/freedreno/decode/cffdump"),
                "--require-cffdump",
            ]
        run(pm4_cmd)

        print("=== [5/6] air-to-nir A830 (0x44050000) + ir3-disasm Verification ===", flush=True)
        if has_mesa_host:
            run([
                sys.executable,
                "cpp/air-to-nir/tools/run_a830_air_tests.py",
                "--mesa-src", str(args.mesa_root / "src"),
                "--mesa-build", str(mesa_build),
            ])
        else:
            print(
                f"WARN: Host Mesa build not found at {args.mesa_root}; "
                "run `python3 tools/build_mesa_host.py` to enable live A830 IR3 compile tests",
                flush=True,
            )

        print("=== [6/6] Host Rust Tests (-D warnings) ===", flush=True)
        env = dict(os.environ, RUSTFLAGS="-D warnings")
        run([
            "cargo", "test",
            "-p", "native-metal-schema",
            "-p", "metal-plan",
            "-p", "backend-xnu-adreno",
            "-p", "native-metal-v2-ffi",
            "-p", "harness-host",
        ], env=env)

    if not args.skip_ios:
        print("=== [iOS 27] arm64e-apple-ios27.0 Rust Core Target Check ===", flush=True)
        check_ios27_rust(args.toolchain, REPO_ROOT / "target-ios27-check")

    print("PASS: Phase 0 + Phase 1 A830/iPadOS 27.2.1 verification suite all green!", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
