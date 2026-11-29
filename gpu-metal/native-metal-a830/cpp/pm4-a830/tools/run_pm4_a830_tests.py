#!/usr/bin/env python3
"""Build & run `pm4-a830` ASan/UBSan tests and verify A830 (`0x44050000`) PM4 via `cffdump`.

Verifies:
  1. Pure C11 header check for `pm4_a830/descriptors_a830.h` (`-Wall -Wextra -Werror`)
  2. C++20 ASan/UBSan test binary (`descriptors_a830.cpp`, `pm4_a830.cpp`, `pm4_a830_test.cpp`)
     emitting both `compute_blit_a830.rd` and `graphics_3d_a830.rd` with `RD_CHIP_ID = 0x44050000`
  3. Full `cffdump --no-color` decode of both `.rd` streams against pinned Mesa `85fda3b36405`,
     asserting zero malformed/unknown packet errors and validating every expected Gen8/A830
     register, erratum, and packet token in the decoded stream.
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
PM4_A830_DIR = REPO_ROOT / "cpp/pm4-a830"
PM4_A740_DIR = REPO_ROOT / "cpp/pm4-a740"
DEFAULT_CFFDUMP = (
    REPO_ROOT / "build/mesa-host-85fda3b36405/build/src/freedreno/decode/cffdump"
)

FORBIDDEN_CFFDUMP_PATTERNS = [
    re.compile(r"\bcould not\b", re.IGNORECASE),
    re.compile(r"\bmalformed\b", re.IGNORECASE),
    re.compile(r"\bunhandled\b", re.IGNORECASE),
    re.compile(r"\btruncat", re.IGNORECASE),
    re.compile(r"\?\?\?"),
    re.compile(r"\bunknown opcode\b", re.IGNORECASE),
    re.compile(r"\bunknown pkt\b", re.IGNORECASE),
    re.compile(r"\binvalid pkt\b", re.IGNORECASE),
    re.compile(r"^\s*write\s+0x[0-9a-f]+\b", re.IGNORECASE | re.MULTILINE),
]

REQUIRED_COMPUTE_BLIT_TOKENS = [
    "chip_id: 0x44050000",
    "GRAS_BIN_FOVEAT_XY_FDM[0].OFFSET",
    "GRAS_BIN_FOVEAT_XY_FDM[0x5].OFFSET",
    "RB_LB_PARAM_LIMIT: { PRIMALLOCTHRESHOLD = 7 }",
    "opcode: CP_CONTEXT_REG_BUNCH",
    "SP_CS_CNTL_0: { THREADSIZE = THREAD64",
    "SP_CS_BASE: 0x20010000",
    "SP_CS_PVT_MEM_SIZE: { TOTALPVTMEMSIZE = 0x400000 | PERWAVEMEMLAYOUT }",
    "SP_CS_WGE_CNTL: { LINEARLOCALIDREGID = r63.x | THREADSIZE = THREAD128 | WORKGROUPRASTORDERZFIRSTEN | WGTILEWIDTH = 0x4 | WGTILEHEIGHT = 0x11 }",
    "SP_PS_WAVE_CNTL: { 0 }",
    "SP_CS_WIE_CNTL_1: { LINEARLOCALIDREGID = r63.x | THREADSIZE = THREAD128 | WORKITEMRASTORDER = WORKITEMRASTORDER_TILED }",
    "SP_CS_HYSTERESIS: { 0 }",
    "SP_CS_BINDLESS_BASE[0].DESCRIPTOR: { DESC_SIZE = BINDLESS_DESCRIPTOR_64B | ADDR = 0x20020000 }",
    "SP_CS_BINDLESS_INVALIDATE: 0x1",
    "SP_CS_NDRANGE_0: { KERNELDIM = 3 | LOCALSIZEX = 63",
    "SP_CS_NDRANGE_7: { LOCALSIZEX = 63",
    "opcode: CP_EXEC_CS (33)",
    "opcode: CP_EXEC_CS_INDIRECT (41)",
    "rmw CP_SCRATCH_PIPE[0].REG",
    "base register: CP_ALWAYS_ON_COUNTER",
    "opcode: CP_MEM_TO_MEM (73)",
    "opcode: CP_MEM_WRITE (3d)",
    "MODE = RM6_BLIT2DSCALE",
    "RB_A2D_BLT_CNTL:",
    "GRAS_A2D_BLT_CNTL:",
    "SP_A2D_OUTPUT_INFO: { IFMT_TYPE = OUTPUT_IFMT_2D_FLOAT | COLOR_FORMAT = FMT6_8_8_8_8_UNORM | MASK = 0xf }",
    "TPL1_A2D_SRC_TEXTURE_INFO:",
    "opcode: CP_BLIT (2c)",
]

REQUIRED_GRAPHICS_3D_TOKENS = [
    "chip_id: 0x44050000",
    "MODE = RM6_DIRECT_RENDER",
    "RB_CCU_CACHE_CNTL: { COLOR_OFFSET = 0x9f0000 | COLOR_CACHE_SIZE = CCU_CACHE_SIZE_FULL | DEPTH_OFFSET = 0x870000 | DEPTH_CACHE_SIZE = CCU_CACHE_SIZE_FULL }",
    "VPC_ATTR_BUF_GMEM_BASE: 0xb10000",
    "VPC_POS_BUF_GMEM_BASE: 0xab0000",
    "VPC_BV_POS_BUF_GMEM_BASE: 0xbd0000",
    "RB_BUFFER_CNTL: { RT0_SYSMEM }",
    "SP_VS_BASE: 0x20100000",
    "SP_HS_BASE: 0",
    "SP_DS_BASE: 0",
    "SP_GS_BASE: 0",
    "SP_PS_BASE: 0x20110000",
    "SP_PS_CNTL_0: { THREADSIZE = THREAD64",
    "RB_PS_CNTL: { PIXLODENABLE | LODPIXMASK }",
    "PC_VS_INPUT_CNTL: { INSTR_CNT = 3 | SIDEBAND_CNT = 2 }",
    "VPC_VS_CNTL: { STRIDE_IN_VPC = 13 | POSITIONLOC = 0 | PSIZELOC = 255",
    "VPC_PS_CNTL: { NUMNONPOSVAR = 9 | PRIMIDLOC = 255 | VARYING | VIEWIDLOC = 255 }",
    "GRAS_SU_STEREO_CNTL: { 0 }",
    "GRAS_RAST_CNTL: { MODE = POLYMODE6_TRIANGLES }",
    "RB_DEPTH_CNTL: { Z_TEST_ENABLE | Z_WRITE_ENABLE | ZFUNC = FUNC_LEQUAL | Z_CLAMP_ENABLE | Z_READ_ENABLE | O_DEPTH_01_CLAMP_EN }",
    "RB_MRT[0].CONTROL: { COLOR_BLEND_EN | ALPHA_BLEND_EN | ROP_CODE = ROP_COPY | COMPONENT_ENABLE = 0xf }",
    "SP_MRT_BLEND_CNTL[0].REG: { COLOR_BLEND_EN | ALPHA_BLEND_EN | COMPONENT_WRITE_MASK = 0xf }",
    "SP_GFX_BINDLESS_BASE[0].DESCRIPTOR: { DESC_SIZE = BINDLESS_DESCRIPTOR_64B | ADDR = 0x20020000 }",
    "SP_GFX_BINDLESS_INVALIDATE: 0x1",
    "RB_VIEWPORT_ZCLAMP_MIN[0].REG: 0.000000",
    "RB_VIEWPORT_ZCLAMP_MAX[0].REG: 1.000000",
    "opcode: CP_DRAW_INDX_OFFSET (38)",
    "opcode: CP_DRAW_INDIRECT_MULTI (2a)",
    "DRAW_COUNT = 65535",
    "DRAW_COUNT = 4465",
    "RB_CCU_CACHE_CNTL: { COLOR_OFFSET = 0xb4c000 | COLOR_CACHE_SIZE = CCU_CACHE_SIZE_EIGHTH | DEPTH_OFFSET = 0x9cc000 | DEPTH_CACHE_SIZE = CCU_CACHE_SIZE_FULL }",
    "TPL1_BIN_SIZE: { BINW = 960 | BINH = 512 }",
    "SP_BIN_SIZE: { BINW = 960 | BINH = 512 }",
    "RB_MRT_GMEM_DIMENSION[0].REG: { WIDTH = 960 | HEIGHT = 512 }",
    "MODE = RM6_BIN_RENDER_START | USES_GMEM",
    "RB_CLEAR_TARGET: { CLEAR_MODE = CLEAR_MODE_GMEM }",
    "TYPE = BLIT_EVENT_CLEAR",
    "MODE = RM6_BIN_RESOLVE | USES_GMEM",
    "TYPE = BLIT_EVENT_STORE",
    "event CCU_END_RESOLVE_GROUP",
    "MODE = RM6_BIN_RENDER_END | USES_GMEM",
]


def run(cmd: list[str]) -> None:
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, cwd=REPO_ROOT, check=True)


def verify_cffdump(cffdump: Path, rd_path: Path, required_tokens: list[str], label: str) -> int:
    res = subprocess.run(
        [str(cffdump), "--no-color", str(rd_path)],
        capture_output=True,
        text=True,
        check=True,
    )
    out = res.stdout
    if res.stderr.strip():
        raise AssertionError(f"cffdump stderr non-empty for {label}:\n{res.stderr}")
    for pat in FORBIDDEN_CFFDUMP_PATTERNS:
        m = pat.search(out)
        if m:
            raise AssertionError(
                f"Forbidden cffdump pattern {pat.pattern!r} matched in {label}: {m.group(0)!r}"
            )
    missing = [tok for tok in required_tokens if tok not in out]
    if missing:
        raise AssertionError(f"Missing expected A830 tokens in {label}:\n  " + "\n  ".join(missing))

    # Count decoded packet/register lines for visibility
    pkts = len(re.findall(r"^\t\topcode: ", out, re.MULTILINE))
    writes = len(re.findall(r"^\t\twrite ", out, re.MULTILINE))
    print(
        f"  PASS cffdump[{label}]: 0 errors, {pkts} PKT7 packets, {writes} PKT4 writes, "
        f"{len(required_tokens)}/{len(required_tokens)} A830 tokens verified",
        flush=True,
    )
    return len(required_tokens)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "--cffdump",
        type=Path,
        default=Path(os.environ.get("NM_CFFDUMP", str(DEFAULT_CFFDUMP))),
        help="Path to host cffdump binary",
    )
    ap.add_argument(
        "--require-cffdump",
        action="store_true",
        help="Fail if cffdump binary is missing",
    )
    args = ap.parse_args()

    with tempfile.TemporaryDirectory(prefix="nm_pm4_a830_") as td:
        td_path = Path(td)

        # 1. Pure C11 header check
        c_check = td_path / "c11_a830_check.c"
        c_check.write_text(
            '#include "native_metal/command_batch.h"\n'
            '#include "pm4_a830/descriptors_a830.h"\n'
            'int main(void) { return (NM_A830_BINDLESS_DESC_BYTES == 64u) ? 0 : 1; }\n'
        )
        run([
            "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            f"-I{REPO_ROOT / 'schema/include'}",
            f"-I{PM4_A830_DIR / 'include'}",
            str(c_check), "-c", "-o", str(td_path / "c11_a830_check.o"),
        ])

        # 2. C++20 ASan/UBSan test binary
        test_bin = td_path / "pm4_a830_test"
        run([
            "clang++", "-std=c++20", "-O2", "-g",
            "-Wall", "-Wextra", "-Wno-missing-field-initializers", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            f"-I{REPO_ROOT / 'schema/include'}",
            f"-I{PM4_A830_DIR / 'include'}",
            f"-I{PM4_A740_DIR / 'include'}",
            f"-I{PM4_A740_DIR / 'third_party/mesa-registers/generated'}",
            str(PM4_A740_DIR / "src/ib_writer.cpp"),
            str(PM4_A830_DIR / "src/descriptors_a830.cpp"),
            str(PM4_A830_DIR / "src/pm4_a830.cpp"),
            str(PM4_A830_DIR / "tests/pm4_a830_test.cpp"),
            "-o", str(test_bin),
        ])

        compute_rd = td_path / "compute_blit_a830.rd"
        gfx_rd = td_path / "graphics_3d_a830.rd"
        run([str(test_bin), str(compute_rd), str(gfx_rd)])

        # 3. Verify both streams with host cffdump (`chip_id = 0x44050000`)
        if args.cffdump.is_file():
            n1 = verify_cffdump(args.cffdump, compute_rd, REQUIRED_COMPUTE_BLIT_TOKENS, "compute_blit_a830")
            n2 = verify_cffdump(args.cffdump, gfx_rd, REQUIRED_GRAPHICS_3D_TOKENS, "graphics_3d_a830")
            print(
                f"PASS: pm4-a830 C11 + ASan/UBSan + cffdump(0x44050000) "
                f"({n1 + n2}/{n1 + n2} decode assertions green)",
                flush=True,
            )
        else:
            msg = f"cffdump not found at {args.cffdump}"
            if args.require_cffdump:
                raise SystemExit(f"ERROR: {msg}")
            print(f"WARN: {msg}; skipped cffdump decode step", flush=True)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
