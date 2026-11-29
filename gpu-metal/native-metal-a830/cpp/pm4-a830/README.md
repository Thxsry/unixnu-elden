# `cpp/pm4-a830` — Adreno 830 (`0x44050000`, Gen8 `a8xx_gen1`) Descriptors & PM4 Emitter

Directly `#include`s pinned upstream Mesa `85fda3b36405bcaea8bffc64aa4f2651dc90770d` generated headers
(`a8xx_descriptors.xml.h`, `a8xx_enums.xml.h`, `a6xx-pack.xml.h`, `adreno-pm4-pack.xml.h`, `a6xx.xml.h`,
`adreno_pm4.xml.h`, verified bit-exact by `tools/verify_mesa_pin.py`).

## Phase 1 Gen8 / Adreno 830 Coverage
- **Gen8 64-byte Bindless Descriptors (`descriptors_a830.h`, `descriptors_a830.cpp`)**:
  - Single-plane textures (`A8XX_TEX_MEMOBJ_0..9`, 64B-aligned base VA, bit-unit `TEX_LINE_OFFSET`, `MIN_LINE_OFFSET`, `ARRAY_SLICE_OFFSET`, `MIN_LOD_CLAMP`, `MUTABLEEN`)
  - **UBWC 5.0** textures (`FLAG`, `FLAG_LO`/`FLAG_HI`, `FLAG_BUFFER_PITCH`, `FLAG_ARRAY_PITCH`, `FLAG_BUFFER_LOGW`/`LOGH`, macrotile `TILE6_3`, forced `WZYX` swap)
  - **Multi-plane YCbCr** (`420v` / `420f` / `P010` with `BASE_Y`/`BASE_U`/`BASE_V`, `UV_OFFSET_{H,V}`, `UV_PITCH`, `TILE_ALL` cleared, matching Elden `turnip-r35b`)
  - **SSBO & Typed Texture Buffers (`DESC_BUFFER`)**: `A8XX_TEX_MEMOBJ_2_NUM_ELEMENTS(elements)` (Elden `turnip-r35b` fix)
  - **UBO Descriptors**: `A6XX_UBO_0/1`
  - **Gen8 Samplers (`A8XX_TEX_SAMP_0..3`)**: `MIPFILTER_LINEAR_NEAR`, `MIPMAPING_DIS`, `FASTBORDERCOLOREN`
- **Gen8 `<A8XX>` PM4 Emitter (`pm4_a830.hpp`, `pm4_a830.cpp`)**:
  - IB1 preamble with `a8xx_base_raw_magic_regs`, dual-thread `CP_SET_THREAD_BOTH` → `CP_SET_THREAD_BR | CONCURRENT_BIN_DISABLE`, `A8XX_CP_SET_MARKER`
  - `A6XX_SP_CS_BINDLESS_INVALIDATE(1)` / `A6XX_SP_GFX_BINDLESS_INVALIDATE(1)` (drops `SP_UPDATE_CNTL` on A8XX)
  - `CP_ALWAYS_ON_COUNTER(A8XX)` (`0x08e7`), `CP_SCRATCH_PIPE_REG(A8XX)` (`0x0830`), WFI before `CP_REG_RMW` (`turnip-r35b`)
  - Compute pipeline + dispatch (single-wave `THREAD64`, `QCTDD10982019` 2× per-wave pvtmem per-SP sizing, direct & indirect dispatch)
  - A2D Blit / Copy / Clear (UBWC 5.0 + linear, `CP_MEM_TO_MEM`, `CP_MEM_WRITE`, `CP_BLIT`)
  - 3D Pipeline, Sysmem & 12 MiB GMEM / 6-CCU / 3-Slice / VPC (`VPC_POS_BUF_GMEM_*`, `VPC_BV_POS_BUF_GMEM_*`, `TPL1_BIN_SIZE`, `TPL1_A2D_BIN_SIZE`, `SP_BIN_SIZE`, `RB_MRT_GMEM_DIMENSION`, `SP_MRT_BLEND_CNTL`, `RB_PS_CNTL`, `GRAS_RAST_CNTL`, `GRAS_SU_STEREO_CNTL`, `PC_VS_INPUT_CNTL`, `RB_VIEWPORT_ZCLAMP_{MIN,MAX}[0..15]`, `RB_DEPTH_CNTL.O_DEPTH_01_CLAMP_EN`, zeroed `SP_{HS,DS,GS}_BASE`, Gen8 indirect draw chunk splitting)
  - Mesa `.rd` export (`RD_CHIP_ID = 0x44050000`) verified cleanly by `cffdump`.
