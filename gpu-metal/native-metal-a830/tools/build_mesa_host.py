#!/usr/bin/env python3
"""Reproducible macOS/Linux host build of pinned Mesa 85fda3b36405 compiler & decode tools.

Builds ONLY static compiler archives (libfreedreno_ir3.a, libnir.a, libir3encode.a,
libir3decode.a, libfreedreno_common.a, libisaspec.a, libcompiler.a, libmesa_util*.a,
libblake3.a) plus `ir3-disasm` and `cffdump` — ZERO Vulkan/Turnip/OpenGL/LLVM runtime.

Applies the clean, reproducible patches stored in `patches/000*.patch` (Elden's 3 proven
Adreno 830 IR3/common fixes + Darwin standalone freedreno tools host build patch).
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

MESA_COMMIT = "85fda3b36405bcaea8bffc64aa4f2651dc90770d"
REPO_ROOT = Path(__file__).resolve().parents[1]

DEFAULT_LOCAL_MESA_REPOS = [
    REPO_ROOT.parent / "pubfast-userspace/.cache/mesa-work",
    REPO_ROOT.parent / "metal-userspace/.cache/mesa-work",
]

DEFAULT_PYTHON_VENVS = [
    REPO_ROOT / "build/.mesa-venv/bin",
    REPO_ROOT.parent / "pubfast-userspace/.cache/mesa-venv/bin",
    REPO_ROOT.parent / "metal-userspace/.cache/mesa-venv/bin",
]

NINJA_TARGETS = [
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/compiler/nir/libnir.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
    "src/freedreno/isa/ir3-disasm",
    "src/freedreno/decode/cffdump",
]


def find_local_mesa_git(user_repo: str | None) -> Path | None:
    cands = [Path(user_repo)] if user_repo else []
    cands.extend(DEFAULT_LOCAL_MESA_REPOS)
    for p in cands:
        if (p / ".git").exists():
            res = subprocess.run(
                ["git", "-C", str(p), "cat-file", "-t", MESA_COMMIT],
                capture_output=True,
                text=True,
            )
            if res.returncode == 0 and res.stdout.strip() == "commit":
                return p
    return None


def build_env() -> dict[str, str]:
    env = dict(os.environ)
    path_prefix: list[str] = []
    # Use Homebrew bison (> 2.3 required for -Wcounterexamples), but keep Apple /usr/bin/flex
    # because Homebrew flex 2.6.5 injects `#define _POSIX_C_SOURCE 1` which hides Darwin Dl_info/dladdr.
    for cand in ("/opt/homebrew/opt/bison/bin",):
        if Path(cand).is_dir():
            path_prefix.append(cand)
    for venv_bin in DEFAULT_PYTHON_VENVS:
        py = venv_bin / "python3"
        if py.is_file():
            chk = subprocess.run(
                [str(py), "-c", "import mako, yaml"],
                capture_output=True,
            )
            if chk.returncode == 0:
                path_prefix.append(str(venv_bin))
                break
    if path_prefix:
        env["PATH"] = ":".join(path_prefix) + ":" + env.get("PATH", "")

    pkg_paths: list[str] = []
    for cand in (
        "/opt/homebrew/opt/libarchive/lib/pkgconfig",
        "/opt/homebrew/opt/libxml2/lib/pkgconfig",
    ):
        if Path(cand).is_dir():
            pkg_paths.append(cand)
    if pkg_paths:
        existing = env.get("PKG_CONFIG_PATH", "")
        env["PKG_CONFIG_PATH"] = ":".join(pkg_paths + ([existing] if existing else []))
    return env


def run(cmd: list[str], env: dict[str, str], cwd: Path | None = None) -> None:
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, env=env, cwd=cwd, check=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "--out-root",
        default=str(REPO_ROOT / "build/mesa-host-85fda3b36405"),
        help="Output root holding src/ and build/ (gitignored)",
    )
    ap.add_argument(
        "--mesa-git",
        default=None,
        help="Read-only local git clone containing Mesa commit 85fda3b36405",
    )
    ap.add_argument(
        "--clean",
        action="store_true",
        help="Wipe existing src/ and build/ before extracting and configuring",
    )
    args = ap.parse_args()

    out_root = Path(args.out_root).resolve()
    src_dir = out_root / "src"
    bld_dir = out_root / "build"
    stamp = out_root / ".patches_applied"
    patches = sorted((REPO_ROOT / "patches").glob("000*.patch"))
    if not patches:
        raise SystemExit(f"No patches found in {REPO_ROOT / 'patches'}")

    env = build_env()

    if args.clean or not stamp.is_file():
        if src_dir.exists():
            shutil.rmtree(src_dir)
        if bld_dir.exists():
            shutil.rmtree(bld_dir)
        src_dir.mkdir(parents=True, exist_ok=True)

        mesa_git = find_local_mesa_git(args.mesa_git)
        if not mesa_git:
            raise SystemExit(
                f"Could not locate local git repo containing Mesa commit {MESA_COMMIT}. "
                "Pass --mesa-git <path>."
            )
        print(f"Extracting clean Mesa {MESA_COMMIT} from {mesa_git} (read-only)...", flush=True)
        archive = subprocess.Popen(
            ["git", "-C", str(mesa_git), "archive", MESA_COMMIT],
            stdout=subprocess.PIPE,
        )
        untar = subprocess.Popen(
            ["tar", "-x", "-C", str(src_dir)],
            stdin=archive.stdout,
        )
        assert archive.stdout is not None
        archive.stdout.close()
        if untar.wait() != 0 or archive.wait() != 0:
            raise SystemExit("git archive / tar extraction failed")

        for p in patches:
            print(f"Applying {p.name}...", flush=True)
            with p.open("rb") as pf:
                subprocess.run(["patch", "-d", str(src_dir), "-p1"], stdin=pf, check=True)
        stamp.write_text("\n".join(p.name for p in patches) + "\n")

    if not (bld_dir / "build.ninja").is_file():
        run(
            [
                "meson",
                "setup",
                str(bld_dir),
                str(src_dir),
                "-Dbuildtype=release",
                "-Dgallium-drivers=",
                "-Dvulkan-drivers=",
                "-Dfreedreno-kmds=",
                "-Dplatforms=",
                "-Dglx=disabled",
                "-Degl=disabled",
                "-Dgbm=disabled",
                "-Dopengl=false",
                "-Dgles1=disabled",
                "-Dgles2=disabled",
                "-Dllvm=disabled",
                "-Dxmlconfig=disabled",
                "-Dshader-cache=enabled",
                "-Dtools=freedreno",
                "-Dbuild-tests=false",
                "-Dvideo-codecs=",
                "-Dvulkan-layers=",
            ],
            env=env,
        )

    run(["ninja", "-C", str(bld_dir), *NINJA_TARGETS], env=env)

    # Sanity-check ir3-disasm with Adreno 830 chip_id 0x44050000 and cffdump executable
    ir3_disasm = bld_dir / "src/freedreno/isa/ir3-disasm"
    cffdump = bld_dir / "src/freedreno/decode/cffdump"
    res = subprocess.run(
        [str(ir3_disasm), "-c", "44050000", "-x", "0300000000000000"],
        capture_output=True,
        text=True,
        check=True,
    )
    if "end" not in res.stdout:
        raise SystemExit(f"Unexpected ir3-disasm output:\n{res.stdout}")
    if not cffdump.is_file():
        raise SystemExit(f"Missing cffdump binary at {cffdump}")

    print("\nPASS: Host Mesa 85fda3b36405 compiler libs + decode tools built cleanly!")
    for rel in (
        "src/freedreno/ir3/libfreedreno_ir3.a",
        "src/compiler/nir/libnir.a",
        "src/freedreno/isa/ir3-disasm",
        "src/freedreno/decode/cffdump",
    ):
        p = bld_dir / rel
        print(f"  {p} ({p.stat().st_size:,} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
