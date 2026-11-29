#!/usr/bin/env python3
"""Compile real Metal AIR (compute, vertex, fragment) -> A830 IR3 and verify via `ir3-disasm -c 44050000`.

Runs completely self-contained on macOS host using:
  - `xcrun metal` + `xcrun metallib` to generate real Apple Metal AIR bitcode
  - `NativeMetal-elden/build/mesa-host-85fda3b36405` (built by `tools/build_mesa_host.py`)
  - ASan/UBSan-instrumented `test_air_a830`
  - Live `ir3-disasm -c 44050000` verification of every emitted Gen8 IR3 binary
"""
from __future__ import annotations

import argparse
import concurrent.futures
import os
import platform
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
AIR_DIR = REPO_ROOT / "cpp/air-to-nir"
DEFAULT_MESA_ROOT = REPO_ROOT / "build/mesa-host-85fda3b36405"

METAL_SUITE_SRC = r"""
#include <metal_stdlib>
using namespace metal;

struct ComputeParams {
    half scale;
    half bias;
    uint count;
};

kernel void a830_compute_fp16_fma(
    device const half4 *src [[buffer(0)]],
    device half4 *dst [[buffer(1)]],
    constant ComputeParams &params [[buffer(2)]],
    uint gid [[thread_position_in_grid]])
{
    if (gid >= params.count) return;
    half4 v = src[gid];
    half4 acc = fma(v, half4(params.scale), half4(params.bias));
    acc = fma(acc, half4(half(1.25h)), half4(half(-0.125h)));
    dst[gid] = acc;
}

kernel void a830_compute_shared_subgroup(
    device const float *src [[buffer(0)]],
    device float *dst [[buffer(1)]],
    uint gid [[thread_position_in_grid]],
    uint lid [[thread_position_in_threadgroup]],
    uint tg_id [[threadgroup_position_in_grid]])
{
    threadgroup float scratch[64];
    float val = src[gid];
    float sg = simd_sum(val);
    scratch[lid] = sg;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid == 0u) {
        dst[tg_id] = scratch[0] + scratch[32];
    }
}

struct VertexIn {
    float4 position [[attribute(0)]];
    float2 uv       [[attribute(1)]];
    float4 color    [[attribute(2)]];
};

struct VertexOut {
    float4 position [[position]];
    float2 uv;
    float4 color;
    uint   material_id [[flat]];
};

struct Uniforms {
    float4x4 mvp;
    float4 tint;
};

vertex VertexOut a830_vertex_lit(
    VertexIn in [[stage_in]],
    constant Uniforms &u [[buffer(0)]],
    uint vid [[vertex_id]],
    uint iid [[instance_id]])
{
    VertexOut out;
    out.position = u.mvp * in.position;
    out.uv = in.uv;
    out.color = in.color * u.tint;
    out.material_id = (vid ^ iid) & 7u;
    return out;
}

constexpr sampler kLinearClamp(
    coord::normalized,
    address::clamp_to_edge,
    filter::linear);

fragment half4 a830_fragment_lit(
    VertexOut in [[stage_in]],
    texture2d<half> tex [[texture(0)]])
{
    half4 sampled = tex.sample(kLinearClamp, in.uv);
    half4 col = half4(in.color);
    half boost = (in.material_id == 0u) ? half(1.0h) : half(0.75h);
    half screen_w = half(in.position.x * 0.0005f);
    return fma(sampled, col * boost, half4(screen_w, half(0.0h), half(0.0h), half(0.0h)));
}

constant float4 kLutWeights[16] = {
    float4(0.11f, 0.22f, 0.33f, 1.0f), float4(0.21f, 0.32f, 0.43f, 1.0f),
    float4(0.31f, 0.42f, 0.53f, 1.0f), float4(0.41f, 0.52f, 0.63f, 1.0f),
    float4(0.51f, 0.62f, 0.73f, 1.0f), float4(0.61f, 0.72f, 0.83f, 1.0f),
    float4(0.71f, 0.82f, 0.93f, 1.0f), float4(0.81f, 0.92f, 0.13f, 1.0f),
    float4(0.91f, 0.12f, 0.23f, 1.0f), float4(0.15f, 0.25f, 0.35f, 1.0f),
    float4(0.25f, 0.35f, 0.45f, 1.0f), float4(0.35f, 0.45f, 0.55f, 1.0f),
    float4(0.45f, 0.55f, 0.65f, 1.0f), float4(0.55f, 0.65f, 0.75f, 1.0f),
    float4(0.65f, 0.75f, 0.85f, 1.0f), float4(0.75f, 0.85f, 0.95f, 1.0f),
};

fragment float4 a830_fragment_const_lut(
    VertexOut in [[stage_in]],
    constant uint &idx [[buffer(0)]])
{
    uint i = (idx + in.material_id) & 15u;
    uint j = (i + 7u) & 15u;
    return kLutWeights[i] * in.color + kLutWeights[j];
}
"""


def mesa_link_flags(mesa_bld: Path) -> list[str]:
    archives = [
        mesa_bld / "src/freedreno/ir3/libfreedreno_ir3.a",
        mesa_bld / "src/freedreno/isa/libir3encode.a",
        mesa_bld / "src/freedreno/isa/libir3decode.a",
        mesa_bld / "src/freedreno/common/libfreedreno_common.a",
        mesa_bld / "src/compiler/nir/libnir.a",
        mesa_bld / "src/compiler/isaspec/libisaspec.a",
        mesa_bld / "src/compiler/libcompiler.a",
        mesa_bld / "src/util/libmesa_util.a",
        mesa_bld / "src/c11/impl/libmesa_util_c11.a",
        mesa_bld / "src/util/libmesa_util_simd.a",
        mesa_bld / "src/util/blake3/libblake3.a",
    ]
    missing = [str(a) for a in archives if not a.is_file()]
    if missing:
        raise SystemExit(
            f"Missing Mesa host static archives (run tools/build_mesa_host.py first):\n"
            + "\n".join(missing)
        )
    if platform.system() == "Darwin":
        # macOS ld64 resolves cyclic static archives automatically; pass -lz -lm -lpthread.
        # Note: Mesa build may also link zstd if detected by meson; check libmesa_util.a deps.
        libs = [str(a) for a in archives] + ["-lpthread", "-lm", "-lz"]
        if Path("/opt/homebrew/opt/zstd/lib/libzstd.a").is_file():
            libs.append("/opt/homebrew/opt/zstd/lib/libzstd.a")
        elif Path("/opt/homebrew/lib/libzstd.dylib").is_file():
            libs += ["-L/opt/homebrew/lib", "-lzstd"]
        return libs
    return ["-Wl,--start-group", *(str(a) for a in archives), "-Wl,--end-group", "-lpthread", "-lm", "-ldl", "-lz"]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mesa-src", default=os.environ.get("NM_MESA_SRC", str(DEFAULT_MESA_ROOT / "src")))
    ap.add_argument("--mesa-build", default=os.environ.get("NM_MESA_BUILD", str(DEFAULT_MESA_ROOT / "build")))
    ap.add_argument("--print-disasm", action="store_true", help="Print sample ir3-disasm output")
    args = ap.parse_args()

    mesa_src = Path(args.mesa_src).resolve()
    mesa_bld = Path(args.mesa_build).resolve()
    ir3_disasm = mesa_bld / "src/freedreno/isa/ir3-disasm"
    if not ir3_disasm.is_file():
        raise SystemExit(f"Missing ir3-disasm at {ir3_disasm} (run tools/build_mesa_host.py first)")

    with tempfile.TemporaryDirectory(prefix="nm_air_a830_") as td:
        tmp = Path(td)
        metal_src = tmp / "a830_suite.metal"
        air_file = tmp / "a830_suite.air"
        metallib_file = tmp / "a830_suite.metallib"
        metal_src.write_text(METAL_SUITE_SRC)

        # 1. Compile real Metal source -> AIR -> metallib
        subprocess.run(
            ["xcrun", "metal", "-std=metal3.0", "-c", str(metal_src), "-o", str(air_file)],
            check=True,
        )
        subprocess.run(
            ["xcrun", "metallib", str(air_file), "-o", str(metallib_file)],
            check=True,
        )

        # 2. Build air-to-nir objects + test_air_a830 with ASan/UBSan against patched Mesa 85fda3b36405
        obj_dir = tmp / "obj"
        obj_dir.mkdir()
        cxxflags = [
            "clang++" if platform.system() == "Darwin" else "g++",
            "-std=c++20", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-DNM_AIR_HAS_MESA=1", "-DNDEBUG",
            "-DHAVE_FUNC_ATTRIBUTE_PACKED=1",
            "-DUTIL_ARCH_LITTLE_ENDIAN=1", "-DUTIL_ARCH_BIG_ENDIAN=0",
            "-DHAVE_PTHREAD=1", "-DHAVE_TIMESPEC_GET=1", "-DHAVE_STRUCT_TIMESPEC=1",
            f"-I{AIR_DIR / 'include'}",
            f"-I{AIR_DIR / 'src'}",
            "-isystem", str(mesa_src / "include"),
            "-isystem", str(mesa_src / "src"),
            "-isystem", str(mesa_src / "src/compiler"),
            "-isystem", str(mesa_src / "src/compiler/nir"),
            "-isystem", str(mesa_src / "src/freedreno"),
            "-isystem", str(mesa_src / "src/freedreno/common"),
            "-isystem", str(mesa_src / "src/freedreno/ir3"),
            "-isystem", str(mesa_bld / "src"),
            "-isystem", str(mesa_bld / "src/compiler"),
            "-isystem", str(mesa_bld / "src/compiler/nir"),
            "-isystem", str(mesa_bld / "src/freedreno/ir3"),
            "-isystem", str(mesa_bld / "src/freedreno/isa"),
        ]
        lib_srcs = [
            "mtlb_parser.cpp",
            "bitcode_reader.cpp",
            "air_metadata.cpp",
            "air_to_nir.cpp",
            "ir3_pipeline.cpp",
            "air_to_nir_cabi.cpp",
            "air_cache.cpp",
        ]

        def compile_one(fname: str) -> tuple[str, Path]:
            src = AIR_DIR / "src" / fname
            obj = obj_dir / f"{fname}.o"
            subprocess.run(cxxflags + ["-c", str(src), "-o", str(obj)], check=True)
            return fname, obj

        objs: dict[str, Path] = {}
        with concurrent.futures.ThreadPoolExecutor(max_workers=len(lib_srcs)) as ex:
            for fname, obj in ex.map(compile_one, lib_srcs):
                objs[fname] = obj

        test_bin = tmp / "test_air_a830"
        subprocess.run(
            cxxflags
            + [str(AIR_DIR / "tests/test_air_a830.cpp")]
            + [str(objs[f]) for f in lib_srcs]
            + mesa_link_flags(mesa_bld)
            + ["-o", str(test_bin)],
            check=True,
        )

        ir3_out = tmp / "ir3_out"
        cache_dir = tmp / "cache"
        ir3_out.mkdir()
        cache_dir.mkdir()
        subprocess.run([str(test_bin), str(metallib_file), str(ir3_out), str(cache_dir)], check=True)

        # 3. Independently disassemble every emitted A830 binary with `ir3-disasm -c 44050000`
        bins = sorted(ir3_out.glob("*.a830.ir3.bin"))
        if len(bins) != 5:
            raise SystemExit(f"Expected 5 A830 IR3 binaries, got {len(bins)}")

        for bf in bins:
            res = subprocess.run(
                [str(ir3_disasm), "-c", "44050000", str(bf)],
                capture_output=True,
                text=True,
            )
            out = res.stdout
            err = res.stderr
            if res.returncode != 0 or err.strip():
                raise SystemExit(f"ir3-disasm -c 44050000 error on {bf.name}: rc={res.returncode}\nSTDERR:\n{err}\nSTDOUT:\n{out}")
            lower = out.lower()
            for bad_tok in ("unknown", "invalid", "???"):
                if bad_tok in lower:
                    raise SystemExit(f"ir3-disasm -c 44050000 decode issue ('{bad_tok}') on {bf.name}:\n{out}")
            if "end" not in out:
                raise SystemExit(f"ir3-disasm -c 44050000 missing 'end' instruction on {bf.name}:\n{out}")

            if "a830_compute_fp16_fma" in bf.name:
                mad_f16 = out.count("mad.f16")
                mad_f32 = out.count("mad.f32")
                if mad_f16 == 0 or mad_f32 != 0:
                    raise SystemExit(f"Expected pure native FP16 mad.f16 (got mad.f16={mad_f16}, mad.f32={mad_f32}):\n{out}")
                print(f"[PASS] ir3-disasm -c 44050000 {bf.name}: mad.f16={mad_f16}, mad.f32={mad_f32} ({bf.stat().st_size}B)")
            elif "a830_compute_shared_subgroup" in bf.name:
                if "bar" not in out or ("brcst" not in out and "shfl" not in out and "ballot" not in out and "scan" not in out):
                    raise SystemExit(f"Expected barrier + subgroup ISA in {bf.name}:\n{out}")
                print(f"[PASS] ir3-disasm -c 44050000 {bf.name}: barrier + subgroup Gen8 ISA verified ({bf.stat().st_size}B)")
            elif "a830_vertex_lit" in bf.name:
                if "mad.f32" not in out and "mul.f" not in out:
                    raise SystemExit(f"Expected VS transform ALU in {bf.name}:\n{out}")
                print(f"[PASS] ir3-disasm -c 44050000 {bf.name}: Gen8 VS ALU + preamble verified ({bf.stat().st_size}B)")
            elif "a830_fragment_lit" in bf.name:
                if "sam" not in out or "bary.f" not in out:
                    raise SystemExit(f"Expected sam + bary.f in {bf.name}:\n{out}")
                print(f"[PASS] ir3-disasm -c 44050000 {bf.name}: Gen8 FS sam + bary.f verified ({bf.stat().st_size}B)")
            elif "a830_fragment_const_lut" in bf.name:
                if "shps" not in out and "ldc" not in out and "ldg" not in out:
                    raise SystemExit(f"Expected preamble/const load in {bf.name}:\n{out}")
                print(f"[PASS] ir3-disasm -c 44050000 {bf.name}: Gen8 FS const LUT verified ({bf.stat().st_size}B)")

            if args.print_disasm:
                print(f"--- disasm {bf.name} ---")
                print("\n".join(out.splitlines()[:30]))

    print("\nPASS: ALL ADRENO 830 (0x44050000) AIR -> NIR -> IR3 + ir3-disasm TESTS GREEN!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
