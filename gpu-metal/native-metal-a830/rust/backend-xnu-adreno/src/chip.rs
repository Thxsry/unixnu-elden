//! Adreno hardware chip profiles (`A740` Gen7 and `A830` Gen8 Phase 0 stub).
//!
//! Values are pinned directly to Mesa `85fda3b36405` (`src/freedreno/common/freedreno_devices.py`)
//! and the Elden SM8750 / Adreno 830 KMD (`A830Regs.h`, `Adreno830Start.cpp`).
//!
//! Note: Live PM4 submission on Adreno 830 (`0x44050000`) remains gated off in
//! `XnuAdrenoBackend::new` until Phase 1 (`pm4-a830` + Gen8 `air-to-nir`) is implemented.

use native_metal_schema::{
    ADRENO740_CHIP_ID, ADRENO740_GMEM_BASE, ADRENO740_GMEM_BYTES, ADRENO740_HIGHEST_BANK_BIT,
    ADRENO740_MACROTILE_MODE, ADRENO740_UBWC_SWIZZLE, ADRENO740_UBWC_VERSION,
    ADRENO740_UCHE_TRAP_BASE, ADRENO830_CHIP_ID, ADRENO830_CHIP_ID_KGSL, ADRENO830_GMEM_BASE,
    ADRENO830_GMEM_BYTES, ADRENO830_HIGHEST_BANK_BIT, ADRENO830_MACROTILE_MODE, ADRENO830_NUM_CCU,
    ADRENO830_NUM_SLICES, ADRENO830_TILE_ALIGN_H, ADRENO830_TILE_ALIGN_W, ADRENO830_TILE_MAX_H,
    ADRENO830_TILE_MAX_W, ADRENO830_UBWC_SWIZZLE, ADRENO830_UBWC_VERSION,
    ADRENO830_UCHE_TRAP_BASE, ADRENO830_VA_SIZE_DEFAULT, ADRENO830_VA_START_DEFAULT,
};

use crate::abi::{device_flags, NativeAdrenoAbiDeviceInfo};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AdrenoGeneration {
    Gen7,
    Gen8,
}

/// Static architecture facts and silicon errata flags per Adreno target.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct AdrenoChipProfile {
    pub name: &'static str,
    pub chip_id: u32,
    pub generation: AdrenoGeneration,
    pub gmem_base: u64,
    pub gmem_bytes: u32,
    pub uche_trap_base: u64,
    pub num_ccu: u32,
    pub num_slices: u32,
    pub tile_align_w: u32,
    pub tile_align_h: u32,
    pub tile_max_w: u32,
    pub tile_max_h: u32,
    pub ubwc_version: u32,
    pub highest_bank_bit: u32,
    pub ubwc_swizzle: u32,
    pub macrotile_mode: u32,
    /// `a7xx_gen3` / `a8xx_base`: shader immediates live in shader BO preamble rather than CP_LOAD_STATE6.
    pub load_shader_consts_via_preamble: bool,
    /// `a8xx_base`: A830 uses dual-wave dispatch instead of THREAD128 (`DOUBLE_THREADSIZE`).
    pub supports_double_threadsize: bool,
    /// `a8xx_gen1` errata `QCTDD10982019`: double per-wave private memory allocation size.
    pub qctdd10982019_double_pvtmem_size: bool,
    /// `a8xx_gen1`: requires SALU integer narrowing workaround in `ir3`.
    pub has_salu_int_narrowing_quirk: bool,
    /// Whether live PM4 emission is implemented and verified for this chip in the current build.
    pub pm4_backend_ready: bool,
}

pub const ADRENO740_PROFILE: AdrenoChipProfile = AdrenoChipProfile {
    name: "Adreno 740",
    chip_id: ADRENO740_CHIP_ID,
    generation: AdrenoGeneration::Gen7,
    gmem_base: ADRENO740_GMEM_BASE,
    gmem_bytes: ADRENO740_GMEM_BYTES,
    uche_trap_base: ADRENO740_UCHE_TRAP_BASE,
    num_ccu: 4,
    num_slices: 1,
    tile_align_w: 96,
    tile_align_h: 32,
    tile_max_w: 2016,
    tile_max_h: 2032,
    ubwc_version: ADRENO740_UBWC_VERSION,
    highest_bank_bit: ADRENO740_HIGHEST_BANK_BIT,
    ubwc_swizzle: ADRENO740_UBWC_SWIZZLE,
    macrotile_mode: ADRENO740_MACROTILE_MODE,
    load_shader_consts_via_preamble: false,
    supports_double_threadsize: true,
    qctdd10982019_double_pvtmem_size: false,
    has_salu_int_narrowing_quirk: false,
    pm4_backend_ready: true,
};

pub const ADRENO830_PROFILE: AdrenoChipProfile = AdrenoChipProfile {
    name: "Adreno 830",
    chip_id: ADRENO830_CHIP_ID,
    generation: AdrenoGeneration::Gen8,
    gmem_base: ADRENO830_GMEM_BASE,
    gmem_bytes: ADRENO830_GMEM_BYTES,
    uche_trap_base: ADRENO830_UCHE_TRAP_BASE,
    num_ccu: ADRENO830_NUM_CCU,
    num_slices: ADRENO830_NUM_SLICES,
    tile_align_w: ADRENO830_TILE_ALIGN_W,
    tile_align_h: ADRENO830_TILE_ALIGN_H,
    tile_max_w: ADRENO830_TILE_MAX_W,
    tile_max_h: ADRENO830_TILE_MAX_H,
    ubwc_version: ADRENO830_UBWC_VERSION,
    highest_bank_bit: ADRENO830_HIGHEST_BANK_BIT,
    ubwc_swizzle: ADRENO830_UBWC_SWIZZLE,
    macrotile_mode: ADRENO830_MACROTILE_MODE,
    load_shader_consts_via_preamble: true,
    supports_double_threadsize: false,
    qctdd10982019_double_pvtmem_size: true,
    has_salu_int_narrowing_quirk: true,
    pm4_backend_ready: false,
};

#[inline]
pub const fn is_adreno830_chip_id(chip_id: u32) -> bool {
    chip_id == ADRENO830_CHIP_ID || chip_id == ADRENO830_CHIP_ID_KGSL
}

#[inline]
pub const fn lookup_chip_profile(chip_id: u32) -> Option<&'static AdrenoChipProfile> {
    if chip_id == ADRENO740_CHIP_ID {
        Some(&ADRENO740_PROFILE)
    } else if is_adreno830_chip_id(chip_id) {
        Some(&ADRENO830_PROFILE)
    } else {
        None
    }
}

/// Phase 0 reference `NativeAdrenoAbiDeviceInfo` matching Elden SM8750 / Adreno 830 KMD
/// (`Adreno830Start.cpp` + `EldenAdreno830MetalBoard.cpp` with `elden-a830-metal=232`).
#[must_use]
pub const fn a830_device_info_stub() -> NativeAdrenoAbiDeviceInfo {
    NativeAdrenoAbiDeviceInfo {
        chip_id: ADRENO830_CHIP_ID,
        gmem_bytes: ADRENO830_GMEM_BYTES,
        gmem_base: ADRENO830_GMEM_BASE,
        uche_trap_base: ADRENO830_UCHE_TRAP_BASE,
        va_start: ADRENO830_VA_START_DEFAULT,
        va_size: ADRENO830_VA_SIZE_DEFAULT,
        highest_bank_bit: ADRENO830_HIGHEST_BANK_BIT,
        ubwc_swizzle: ADRENO830_UBWC_SWIZZLE,
        macrotile_mode: ADRENO830_MACROTILE_MODE,
        ubwc_version: ADRENO830_UBWC_VERSION,
        flags: device_flags::CLIENT_IOVA | device_flags::CACHED_COHERENT,
        reserved: 0,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn phase0_a830_profile_and_device_info_invariants() {
        let p7 = lookup_chip_profile(ADRENO740_CHIP_ID).expect("A740 profile");
        assert_eq!(p7.generation, AdrenoGeneration::Gen7);
        assert!(p7.pm4_backend_ready);
        assert!(!p7.load_shader_consts_via_preamble);

        let p8 = lookup_chip_profile(ADRENO830_CHIP_ID).expect("A830 profile");
        assert_eq!(lookup_chip_profile(ADRENO830_CHIP_ID_KGSL), Some(p8));
        assert_eq!(p8.generation, AdrenoGeneration::Gen8);
        assert_eq!(p8.gmem_bytes, 12 * 1024 * 1024);
        assert_eq!(p8.gmem_base % (64 * 1024 * 1024), 0);
        assert_eq!(p8.num_ccu, 6);
        assert_eq!(p8.num_slices, 3);
        assert_eq!(p8.ubwc_version, 5);
        assert!(p8.load_shader_consts_via_preamble);
        assert!(!p8.supports_double_threadsize);
        assert!(p8.qctdd10982019_double_pvtmem_size);
        assert!(p8.has_salu_int_narrowing_quirk);
        assert!(!p8.pm4_backend_ready);
        assert_eq!(lookup_chip_profile(0xDEAD_BEEF), None);

        let info = a830_device_info_stub();
        assert_eq!(info.chip_id, 0x4405_0000);
        assert_eq!(info.gmem_base, 0x0400_0000);
        assert_eq!(info.gmem_bytes, 0x00C0_0000);
        assert!(info.gmem_base + u64::from(info.gmem_bytes) <= info.va_start);
        assert_eq!(info.ubwc_version, 5);
        assert_eq!(info.highest_bank_bit, 16);
        assert_eq!(info.ubwc_swizzle, 6);
        assert_eq!(info.macrotile_mode, 1);
        assert_eq!(info.reserved, 0);
    }
}
