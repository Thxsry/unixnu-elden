/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11 verified streaming mode tables & CCI programming helpers
 * for TB322FC Rear Samsung S5KJNS and Front GalaxyCore GC08A8.
 *
 * Register sequences verbatim from TB322FC Linux drivers:
 *   - drivers/media/i2c/s5kjns.c (6 reset + 42 init + 277 4080x3072 mode regs)
 *   - drivers/media/i2c/gc08a8.c (265 init + 173 3264x2448 mode regs)
 * All tables are static const (__TEXT,__const): zero __DATA_rw footprint, zero FP/SIMD. */

#include "EldenCamModes.h"

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* ==================== Rear Samsung S5KJNS Register Tables ==================== */

static const EldenCamReg16 kS5kjnsResetRegs[] = {
    { 0x6028u, 0x4000u },
    { 0x0000u, 0x0001u },
    { 0x0000u, 0x38eeu },
    { 0x001eu, 0x000bu },
    { 0x6028u, 0x4000u },
    { 0x6010u, 0x0001u },
};

static const EldenCamReg16 kS5kjnsInitRegs[] = {
    { 0x6226u, 0x0001u },
    { 0x6028u, 0x2400u },
    { 0x602au, 0x35ccu },
    { 0x6f12u, 0x1c80u },
    { 0x6f12u, 0x0024u },
    { 0x6f12u, 0xa88cu },
    { 0x6f12u, 0x0024u },
    { 0x602au, 0x1354u },
    { 0x6f12u, 0x0100u },
    { 0x6f12u, 0x7017u },
    { 0x602au, 0x13b2u },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x1236u },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x1a0au },
    { 0x6f12u, 0x4c0au },
    { 0x602au, 0x2210u },
    { 0x6f12u, 0x3401u },
    { 0x602au, 0x2176u },
    { 0x6f12u, 0x6400u },
    { 0x602au, 0x222eu },
    { 0x6f12u, 0x0001u },
    { 0x602au, 0x06b6u },
    { 0x6f12u, 0x0a00u },
    { 0x602au, 0x06bcu },
    { 0x6f12u, 0x1001u },
    { 0x602au, 0x2140u },
    { 0x6f12u, 0x0101u },
    { 0x602au, 0x1a0eu },
    { 0x6f12u, 0x9600u },
    { 0x602au, 0x19fcu },
    { 0x6f12u, 0x0b00u },
    { 0x6028u, 0x4000u },
    { 0xf44eu, 0x0011u },
    { 0xf44cu, 0x0b0bu },
    { 0xf44au, 0x0006u },
    { 0x0118u, 0x0002u },
    { 0x011au, 0x0001u },
    { 0x0feau, 0x1940u },
    { 0x6028u, 0x4000u },
    { 0xb13au, 0x4000u },
    { 0xb134u, 0x0040u },
};

static const EldenCamReg16 kS5kjns4080x3072Regs[] = {
    { 0x6028u, 0x2400u },
    { 0x602au, 0x1a28u },
    { 0x6f12u, 0x4c00u },
    { 0x602au, 0x065au },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x139eu },
    { 0x6f12u, 0x0100u },
    { 0x602au, 0x139cu },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x13a0u },
    { 0x6f12u, 0x0a00u },
    { 0x6f12u, 0x0120u },
    { 0x602au, 0x2072u },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x1a64u },
    { 0x6f12u, 0x0301u },
    { 0x6f12u, 0xff00u },
    { 0x602au, 0x19e6u },
    { 0x6f12u, 0x0200u },
    { 0x602au, 0x1a30u },
    { 0x6f12u, 0x3401u },
    { 0x602au, 0x19f4u },
    { 0x6f12u, 0x0606u },
    { 0x602au, 0x19f8u },
    { 0x6f12u, 0x1010u },
    { 0x602au, 0x1b26u },
    { 0x6f12u, 0x6f80u },
    { 0x6f12u, 0xa060u },
    { 0x602au, 0x1a3cu },
    { 0x6f12u, 0x6207u },
    { 0x602au, 0x1a48u },
    { 0x6f12u, 0x6207u },
    { 0x602au, 0x1444u },
    { 0x6f12u, 0x2000u },
    { 0x6f12u, 0x2000u },
    { 0x602au, 0x144cu },
    { 0x6f12u, 0x3f00u },
    { 0x6f12u, 0x3f00u },
    { 0x602au, 0x7f6cu },
    { 0x6f12u, 0x0100u },
    { 0x6f12u, 0x2f00u },
    { 0x6f12u, 0xfa00u },
    { 0x6f12u, 0x2400u },
    { 0x6f12u, 0xe500u },
    { 0x602au, 0x0650u },
    { 0x6f12u, 0x0600u },
    { 0x602au, 0x0654u },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x1a46u },
    { 0x6f12u, 0x8a00u },
    { 0x602au, 0x1a52u },
    { 0x6f12u, 0xbf00u },
    { 0x602au, 0x0674u },
    { 0x6f12u, 0x0500u },
    { 0x6f12u, 0x0500u },
    { 0x6f12u, 0x0500u },
    { 0x6f12u, 0x0500u },
    { 0x602au, 0x0668u },
    { 0x6f12u, 0x0800u },
    { 0x6f12u, 0x0800u },
    { 0x6f12u, 0x0800u },
    { 0x6f12u, 0x0800u },
    { 0x602au, 0x0684u },
    { 0x6f12u, 0x4001u },
    { 0x602au, 0x0688u },
    { 0x6f12u, 0x4001u },
    { 0x602au, 0x147cu },
    { 0x6f12u, 0x1000u },
    { 0x602au, 0x1480u },
    { 0x6f12u, 0x1000u },
    { 0x602au, 0x19f6u },
    { 0x6f12u, 0x0904u },
    { 0x602au, 0x0812u },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x1a02u },
    { 0x6f12u, 0x1800u },
    { 0x602au, 0x2104u },
    { 0x6f12u, 0x0018u },
    { 0x602au, 0x2148u },
    { 0x6f12u, 0x0100u },
    { 0x602au, 0x2042u },
    { 0x6f12u, 0x1a00u },
    { 0x602au, 0x0874u },
    { 0x6f12u, 0x0100u },
    { 0x602au, 0x09c0u },
    { 0x6f12u, 0x2008u },
    { 0x602au, 0x09c4u },
    { 0x6f12u, 0x2000u },
    { 0x602au, 0x19feu },
    { 0x6f12u, 0x0e1cu },
    { 0x602au, 0x4d92u },
    { 0x6f12u, 0x0100u },
    { 0x602au, 0x8a88u },
    { 0x6f12u, 0x0100u },
    { 0x602au, 0x4d94u },
    { 0x6f12u, 0x0005u },
    { 0x6f12u, 0x000au },
    { 0x6f12u, 0x0010u },
    { 0x6f12u, 0x0810u },
    { 0x6f12u, 0x000au },
    { 0x6f12u, 0x0040u },
    { 0x6f12u, 0x0810u },
    { 0x6f12u, 0x0810u },
    { 0x6f12u, 0x8002u },
    { 0x6f12u, 0xfd03u },
    { 0x6f12u, 0x0010u },
    { 0x6f12u, 0x1510u },
    { 0x602au, 0x3570u },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x3574u },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x21e4u },
    { 0x6f12u, 0x0400u },
    { 0x602au, 0x21ecu },
    { 0x6f12u, 0x5000u },
    { 0x602au, 0x2080u },
    { 0x6f12u, 0x0101u },
    { 0x6f12u, 0xff00u },
    { 0x6f12u, 0x7f01u },
    { 0x6f12u, 0x0001u },
    { 0x6f12u, 0x8001u },
    { 0x6f12u, 0xd244u },
    { 0x6f12u, 0xd244u },
    { 0x6f12u, 0x14f4u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x20bau },
    { 0x6f12u, 0x121cu },
    { 0x6f12u, 0x111cu },
    { 0x6f12u, 0x54f4u },
    { 0x602au, 0x120eu },
    { 0x6f12u, 0x1000u },
    { 0x602au, 0x212eu },
    { 0x6f12u, 0x0200u },
    { 0x602au, 0x13aeu },
    { 0x6f12u, 0x0101u },
    { 0x602au, 0x0718u },
    { 0x6f12u, 0x0001u },
    { 0x602au, 0x0710u },
    { 0x6f12u, 0x0002u },
    { 0x6f12u, 0x0804u },
    { 0x6f12u, 0x0100u },
    { 0x602au, 0x1b5cu },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x0786u },
    { 0x6f12u, 0x7701u },
    { 0x602au, 0x2022u },
    { 0x6f12u, 0x0500u },
    { 0x6f12u, 0x0500u },
    { 0x602au, 0x1360u },
    { 0x6f12u, 0x0100u },
    { 0x602au, 0x1376u },
    { 0x6f12u, 0x0100u },
    { 0x6f12u, 0x6038u },
    { 0x6f12u, 0x7038u },
    { 0x6f12u, 0x8038u },
    { 0x602au, 0x1386u },
    { 0x6f12u, 0x0b00u },
    { 0x602au, 0x06fau },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x4a94u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x0a76u },
    { 0x6f12u, 0x1000u },
    { 0x602au, 0x0aeeu },
    { 0x6f12u, 0x1000u },
    { 0x602au, 0x0b66u },
    { 0x6f12u, 0x1000u },
    { 0x602au, 0x0bdeu },
    { 0x6f12u, 0x1000u },
    { 0x602au, 0x0be8u },
    { 0x6f12u, 0x3000u },
    { 0x6f12u, 0x3000u },
    { 0x602au, 0x0c56u },
    { 0x6f12u, 0x1000u },
    { 0x602au, 0x0c60u },
    { 0x6f12u, 0x3000u },
    { 0x6f12u, 0x3000u },
    { 0x602au, 0x0cb6u },
    { 0x6f12u, 0x0100u },
    { 0x602au, 0x0cf2u },
    { 0x6f12u, 0x0001u },
    { 0x602au, 0x0cf0u },
    { 0x6f12u, 0x0101u },
    { 0x602au, 0x11b8u },
    { 0x6f12u, 0x0100u },
    { 0x602au, 0x11f6u },
    { 0x6f12u, 0x0020u },
    { 0x602au, 0x4a74u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x218eu },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x2268u },
    { 0x6f12u, 0xf279u },
    { 0x602au, 0x5006u },
    { 0x6f12u, 0x0000u },
    { 0x602au, 0x500eu },
    { 0x6f12u, 0x0100u },
    { 0x602au, 0x4e70u },
    { 0x6f12u, 0x2062u },
    { 0x6f12u, 0x5501u },
    { 0x602au, 0x06dcu },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6f12u, 0x0000u },
    { 0x6028u, 0x4000u },
    { 0xf46au, 0xae80u },
    { 0x0344u, 0x0000u }, /* X_ADDR_START = 0 */
    { 0x0346u, 0x0000u }, /* Y_ADDR_START = 0 */
    { 0x0348u, 0x1fffu }, /* X_ADDR_END = 8191 */
    { 0x034au, 0x181fu }, /* Y_ADDR_END = 6175 */
    { 0x034cu, 0x0ff0u }, /* X_OUTPUT_SIZE = 4080 */
    { 0x034eu, 0x0c00u }, /* Y_OUTPUT_SIZE = 3072 */
    { 0x0350u, 0x0008u }, /* X_DIG_CROP_OFFSET = 8 */
    { 0x0352u, 0x0008u }, /* Y_DIG_CROP_OFFSET = 8 */
    { 0x0900u, 0x0122u }, /* 2x2 binning enabled */
    { 0x0380u, 0x0002u },
    { 0x0382u, 0x0002u },
    { 0x0384u, 0x0002u },
    { 0x0386u, 0x0002u },
    { 0x0110u, 0x1002u },
    { 0x0114u, 0x0301u }, /* 4-lane D-PHY */
    { 0x0116u, 0x3000u },
    { 0x0136u, 0x1300u }, /* EXCLK = 19.2 MHz */
    { 0x013eu, 0x00c8u },
    { 0x0300u, 0x0006u },
    { 0x0302u, 0x0001u },
    { 0x0304u, 0x0003u },
    { 0x0306u, 0x0083u },
    { 0x0308u, 0x0008u },
    { 0x030au, 0x0001u },
    { 0x030cu, 0x0000u },
    { 0x030eu, 0x0003u },
    { 0x0310u, 0x0069u },
    { 0x0312u, 0x0000u },
    { 0x080eu, 0x0000u },
    { 0x0340u, 0x0c70u }, /* VTS = 3184 */
    { 0x0342u, 0x16d0u }, /* HTS = 5840 */
    { 0x0702u, 0x0000u },
    { 0x0202u, 0x0bc0u }, /* Exposure = 3008 lines (31.43 ms @ 30 fps) */
    { 0x0200u, 0x0100u },
    { 0x0204u, 0x0100u }, /* Analog gain = 256 (8.0x, 1/32 steps) committed before 0x6226=0 */
    { 0x0d00u, 0x0101u },
    { 0x0d02u, 0x0101u },
    { 0x0d04u, 0x0102u },
    { 0x6226u, 0x0000u },
};

/* Derived centered 1920x1080 crop inside S5KJNS 2x2 binned native 8192x6176 array:
 *   - Keeps identical 672 MHz 4-lane D-PHY PLL & HTS=5840/VTS=3184 (30 fps) timing.
 *   - Even Bayer-aligned native crop: X=[2160..6031] (3872/2=1936 -> 8px crop -> 1920),
 *     Y=[1992..4183] (2192/2=1096 -> 8px crop -> 1080). Preserves SGRBG10 phase! */
static const EldenCamReg16 kS5kjns1920x1080OverrideRegs[] = {
    { 0x6028u, 0x4000u },
    { 0x0344u, 0x0870u }, /* X_ADDR_START = 2160 (multiple of 4 -> GRBG phase preserved) */
    { 0x0346u, 0x07c8u }, /* Y_ADDR_START = 1992 (multiple of 4 -> GRBG phase preserved) */
    { 0x0348u, 0x178fu }, /* X_ADDR_END   = 6031 (span = 3872 native px = 1936 binned) */
    { 0x034au, 0x1057u }, /* Y_ADDR_END   = 4183 (span = 2192 native px = 1096 binned) */
    { 0x034cu, 0x0780u }, /* X_OUTPUT_SIZE = 1920 */
    { 0x034eu, 0x0438u }, /* Y_OUTPUT_SIZE = 1080 */
    { 0x0350u, 0x0008u }, /* X_DIG_CROP_OFFSET = 8 */
    { 0x0352u, 0x0008u }, /* Y_DIG_CROP_OFFSET = 8 */
    { 0x0340u, 0x0c70u }, /* VTS = 3184 (30 fps) */
};

/* ==================== Front GalaxyCore GC08A8 Register Tables ==================== */

static const EldenCamReg8 kGc08a8InitRegs[] = {
    { 0x031cu, 0x60u }, { 0x0337u, 0x03u }, { 0x0335u, 0x51u }, { 0x0336u, 0x69u },
    { 0x0383u, 0xbbu }, { 0x031au, 0x00u }, { 0x0321u, 0x10u }, { 0x0327u, 0x03u },
    { 0x0325u, 0x40u }, { 0x0326u, 0x2cu }, { 0x0314u, 0x11u }, { 0x0315u, 0xd6u },
    { 0x0316u, 0x01u }, { 0x0334u, 0x40u }, { 0x0324u, 0x42u }, { 0x031cu, 0x00u },
    { 0x031cu, 0x9fu }, { 0x039au, 0x43u }, { 0x0084u, 0x30u }, { 0x02b3u, 0x08u },
    { 0x0057u, 0x0cu }, { 0x05c3u, 0x50u }, { 0x0311u, 0x90u }, { 0x05a0u, 0x02u },
    { 0x0074u, 0x0au }, { 0x0059u, 0x11u }, { 0x0070u, 0x05u }, { 0x0101u, 0x00u },
    { 0x0344u, 0x00u }, { 0x0345u, 0x06u }, { 0x0346u, 0x00u }, { 0x0347u, 0x04u },
    { 0x0348u, 0x0cu }, { 0x0349u, 0xd0u }, { 0x034au, 0x09u }, { 0x034bu, 0x9cu },
    { 0x0202u, 0x09u }, { 0x0203u, 0x08u }, { 0x0340u, 0x09u }, { 0x0341u, 0xf4u },
    { 0x0342u, 0x07u }, { 0x0343u, 0x22u }, { 0x0219u, 0x05u }, { 0x0226u, 0x00u },
    { 0x0227u, 0x28u }, { 0x0e0au, 0x00u }, { 0x0e0bu, 0x00u }, { 0x0e24u, 0x04u },
    { 0x0e25u, 0x04u }, { 0x0e26u, 0x00u }, { 0x0e27u, 0x10u }, { 0x0e01u, 0x74u },
    { 0x0e03u, 0x47u }, { 0x0e04u, 0x33u }, { 0x0e05u, 0x44u }, { 0x0e06u, 0x44u },
    { 0x0e0cu, 0x1eu }, { 0x0e17u, 0x3au }, { 0x0e18u, 0x3cu }, { 0x0e19u, 0x40u },
    { 0x0e1au, 0x42u }, { 0x0e28u, 0x21u }, { 0x0e2bu, 0x68u }, { 0x0e2cu, 0x0du },
    { 0x0e2du, 0x08u }, { 0x0e34u, 0xf4u }, { 0x0e35u, 0x44u }, { 0x0e36u, 0x07u },
    { 0x0e38u, 0x39u }, { 0x0210u, 0x13u }, { 0x0218u, 0x00u }, { 0x0241u, 0x88u },
    { 0x0e32u, 0x00u }, { 0x0e33u, 0x18u }, { 0x0e42u, 0x03u }, { 0x0e43u, 0x80u },
    { 0x0e44u, 0x04u }, { 0x0e45u, 0x00u }, { 0x0e4fu, 0x04u }, { 0x057au, 0x20u },
    { 0x0381u, 0x7cu }, { 0x0382u, 0x9bu }, { 0x0384u, 0xfbu }, { 0x0389u, 0x38u },
    { 0x038au, 0x03u }, { 0x0390u, 0x6au }, { 0x0391u, 0x0fu }, { 0x0392u, 0x60u },
    { 0x0393u, 0xc1u }, { 0x0396u, 0x3fu }, { 0x0398u, 0x22u }, { 0x031cu, 0x80u },
    { 0x03feu, 0x10u }, { 0x03feu, 0x00u }, { 0x031cu, 0x9fu }, { 0x03feu, 0x00u },
    { 0x03feu, 0x00u }, { 0x03feu, 0x00u }, { 0x03feu, 0x00u }, { 0x031cu, 0x80u },
    { 0x03feu, 0x10u }, { 0x03feu, 0x00u }, { 0x031cu, 0x9fu }, { 0x0360u, 0x01u },
    { 0x0360u, 0x00u }, { 0x0316u, 0x09u }, { 0x0a67u, 0x80u }, { 0x0313u, 0x00u },
    { 0x0a53u, 0x0eu }, { 0x0a65u, 0x17u }, { 0x0a68u, 0xa1u }, { 0x0a58u, 0x00u },
    { 0x0aceu, 0x0cu }, { 0x00a4u, 0x00u }, { 0x00a5u, 0x01u }, { 0x00a7u, 0x09u },
    { 0x00a8u, 0x9cu }, { 0x00a9u, 0x0cu }, { 0x00aau, 0xd0u }, { 0x0a8au, 0x00u },
    { 0x0a8bu, 0xe0u }, { 0x0a8cu, 0x13u }, { 0x0a8du, 0xe8u }, { 0x0a90u, 0x0au },
    { 0x0a91u, 0x10u }, { 0x0a92u, 0xf8u }, { 0x0a71u, 0xf2u }, { 0x0a72u, 0x12u },
    { 0x0a73u, 0x64u }, { 0x0a75u, 0x41u }, { 0x0a70u, 0x07u }, { 0x0313u, 0x80u },
    { 0x00a0u, 0x01u }, { 0x0080u, 0xd2u }, { 0x0081u, 0x3fu }, { 0x0087u, 0x51u },
    { 0x0089u, 0x03u }, { 0x009bu, 0x40u }, { 0x0096u, 0x81u }, { 0x0097u, 0x08u },
    { 0x05a0u, 0x82u }, { 0x05acu, 0x00u }, { 0x05adu, 0x01u }, { 0x05aeu, 0x00u },
    { 0x0800u, 0x0au }, { 0x0801u, 0x14u }, { 0x0802u, 0x28u }, { 0x0803u, 0x34u },
    { 0x0804u, 0x0eu }, { 0x0805u, 0x33u }, { 0x0806u, 0x03u }, { 0x0807u, 0x8au },
    { 0x0808u, 0x3eu }, { 0x0809u, 0x00u }, { 0x080au, 0x28u }, { 0x080bu, 0x03u },
    { 0x080cu, 0x1du }, { 0x080du, 0x03u }, { 0x080eu, 0x16u }, { 0x080fu, 0x03u },
    { 0x0810u, 0x10u }, { 0x0811u, 0x03u }, { 0x0812u, 0x00u }, { 0x0813u, 0x00u },
    { 0x0814u, 0x01u }, { 0x0815u, 0x00u }, { 0x0816u, 0x01u }, { 0x0817u, 0x00u },
    { 0x0818u, 0x00u }, { 0x0819u, 0x0au }, { 0x081au, 0x01u }, { 0x081bu, 0x6cu },
    { 0x081cu, 0x00u }, { 0x081du, 0x0bu }, { 0x081eu, 0x02u }, { 0x081fu, 0x00u },
    { 0x0820u, 0x00u }, { 0x0821u, 0x0cu }, { 0x0822u, 0x02u }, { 0x0823u, 0xd9u },
    { 0x0824u, 0x00u }, { 0x0825u, 0x0du }, { 0x0826u, 0x03u }, { 0x0827u, 0xf0u },
    { 0x0828u, 0x00u }, { 0x0829u, 0x0eu }, { 0x082au, 0x05u }, { 0x082bu, 0x94u },
    { 0x082cu, 0x09u }, { 0x082du, 0x6eu }, { 0x082eu, 0x07u }, { 0x082fu, 0xe6u },
    { 0x0830u, 0x10u }, { 0x0831u, 0x0eu }, { 0x0832u, 0x0bu }, { 0x0833u, 0x2cu },
    { 0x0834u, 0x14u }, { 0x0835u, 0xaeu }, { 0x0836u, 0x0fu }, { 0x0837u, 0xc4u },
    { 0x0838u, 0x18u }, { 0x0839u, 0x0eu }, { 0x05acu, 0x01u }, { 0x059au, 0x00u },
    { 0x059bu, 0x00u }, { 0x059cu, 0x01u }, { 0x0598u, 0x00u }, { 0x0597u, 0x14u },
    { 0x05abu, 0x09u }, { 0x05a4u, 0x02u }, { 0x05a3u, 0x05u }, { 0x05a0u, 0xc2u },
    { 0x0207u, 0xc4u }, { 0x0208u, 0x01u }, { 0x0209u, 0x78u }, { 0x0204u, 0x04u },
    { 0x0205u, 0x00u }, { 0x0040u, 0x22u }, { 0x0041u, 0x20u }, { 0x0043u, 0x10u },
    { 0x0044u, 0x00u }, { 0x0046u, 0x08u }, { 0x0047u, 0xf0u }, { 0x0048u, 0x0fu },
    { 0x004bu, 0x0fu }, { 0x004cu, 0x00u }, { 0x0050u, 0x5cu }, { 0x0051u, 0x44u },
    { 0x005bu, 0x03u }, { 0x00c0u, 0x00u }, { 0x00c1u, 0x80u }, { 0x00c2u, 0x31u },
    { 0x00c3u, 0x00u }, { 0x0460u, 0x04u }, { 0x0462u, 0x08u }, { 0x0464u, 0x0eu },
    { 0x0466u, 0x0au }, { 0x0468u, 0x12u }, { 0x046au, 0x12u }, { 0x046cu, 0x10u },
    { 0x046eu, 0x0cu }, { 0x0461u, 0x03u }, { 0x0463u, 0x03u }, { 0x0465u, 0x03u },
    { 0x0467u, 0x03u }, { 0x0469u, 0x04u }, { 0x046bu, 0x04u }, { 0x046du, 0x04u },
    { 0x046fu, 0x04u }, { 0x0470u, 0x04u }, { 0x0472u, 0x10u }, { 0x0474u, 0x26u },
    { 0x0476u, 0x38u }, { 0x0478u, 0x20u }, { 0x047au, 0x30u }, { 0x047cu, 0x38u },
    { 0x047eu, 0x60u }, { 0x0471u, 0x05u }, { 0x0473u, 0x05u }, { 0x0475u, 0x05u },
    { 0x0477u, 0x05u }, { 0x0479u, 0x04u }, { 0x047bu, 0x04u }, { 0x047du, 0x04u },
    { 0x047fu, 0x04u },
};

static const EldenCamReg8 kGc08a83264x2448Regs[] = {
    { 0x031cu, 0x60u }, { 0x0337u, 0x03u }, { 0x0335u, 0x51u }, { 0x0336u, 0x69u },
    { 0x0383u, 0xbbu }, { 0x031au, 0x00u }, { 0x0321u, 0x10u }, { 0x0327u, 0x03u },
    { 0x0325u, 0x40u }, { 0x0326u, 0x2cu }, { 0x0314u, 0x11u }, { 0x0315u, 0xd6u },
    { 0x0316u, 0x01u }, { 0x0334u, 0x40u }, { 0x0324u, 0x42u }, { 0x031cu, 0x00u },
    { 0x031cu, 0x9fu }, { 0x0344u, 0x00u }, { 0x0345u, 0x06u }, { 0x0346u, 0x00u },
    { 0x0347u, 0x04u }, { 0x0348u, 0x0cu }, { 0x0349u, 0xd0u }, { 0x034au, 0x09u },
    { 0x034bu, 0x9cu }, { 0x0202u, 0x09u }, { 0x0203u, 0x08u }, { 0x0340u, 0x09u },
    { 0x0341u, 0xf4u }, { 0x0342u, 0x07u }, { 0x0343u, 0x22u }, { 0x0226u, 0x00u },
    { 0x0227u, 0x28u }, { 0x0e38u, 0x39u }, { 0x0210u, 0x13u }, { 0x0218u, 0x00u },
    { 0x0241u, 0x88u }, { 0x0392u, 0x60u }, { 0x031cu, 0x80u }, { 0x03feu, 0x10u },
    { 0x03feu, 0x00u }, { 0x031cu, 0x9fu }, { 0x03feu, 0x00u }, { 0x03feu, 0x00u },
    { 0x03feu, 0x00u }, { 0x03feu, 0x00u }, { 0x031cu, 0x80u }, { 0x03feu, 0x10u },
    { 0x03feu, 0x00u }, { 0x031cu, 0x9fu }, { 0x00a2u, 0x00u }, { 0x00a3u, 0x00u },
    { 0x00abu, 0x00u }, { 0x00acu, 0x00u }, { 0x05a0u, 0x82u }, { 0x05acu, 0x00u },
    { 0x05adu, 0x01u }, { 0x05aeu, 0x00u }, { 0x0800u, 0x0au }, { 0x0801u, 0x14u },
    { 0x0802u, 0x28u }, { 0x0803u, 0x34u }, { 0x0804u, 0x0eu }, { 0x0805u, 0x33u },
    { 0x0806u, 0x03u }, { 0x0807u, 0x8au }, { 0x0808u, 0x3eu }, { 0x0809u, 0x00u },
    { 0x080au, 0x28u }, { 0x080bu, 0x03u }, { 0x080cu, 0x1du }, { 0x080du, 0x03u },
    { 0x080eu, 0x16u }, { 0x080fu, 0x03u }, { 0x0810u, 0x10u }, { 0x0811u, 0x03u },
    { 0x0812u, 0x00u }, { 0x0813u, 0x00u }, { 0x0814u, 0x01u }, { 0x0815u, 0x00u },
    { 0x0816u, 0x01u }, { 0x0817u, 0x00u }, { 0x0818u, 0x00u }, { 0x0819u, 0x0au },
    { 0x081au, 0x01u }, { 0x081bu, 0x6cu }, { 0x081cu, 0x00u }, { 0x081du, 0x0bu },
    { 0x081eu, 0x02u }, { 0x081fu, 0x00u }, { 0x0820u, 0x00u }, { 0x0821u, 0x0cu },
    { 0x0822u, 0x02u }, { 0x0823u, 0xd9u }, { 0x0824u, 0x00u }, { 0x0825u, 0x0du },
    { 0x0826u, 0x03u }, { 0x0827u, 0xf0u }, { 0x0828u, 0x00u }, { 0x0829u, 0x0eu },
    { 0x082au, 0x05u }, { 0x082bu, 0x94u }, { 0x082cu, 0x09u }, { 0x082du, 0x6eu },
    { 0x082eu, 0x07u }, { 0x082fu, 0xe6u }, { 0x0830u, 0x10u }, { 0x0831u, 0x0eu },
    { 0x0832u, 0x0bu }, { 0x0833u, 0x2cu }, { 0x0834u, 0x14u }, { 0x0835u, 0xaeu },
    { 0x0836u, 0x0fu }, { 0x0837u, 0xc4u }, { 0x0838u, 0x18u }, { 0x0839u, 0x0eu },
    { 0x05acu, 0x01u }, { 0x059au, 0x00u }, { 0x059bu, 0x00u }, { 0x059cu, 0x01u },
    { 0x0598u, 0x00u }, { 0x0597u, 0x14u }, { 0x05abu, 0x09u }, { 0x05a4u, 0x02u },
    { 0x05a3u, 0x05u }, { 0x05a0u, 0xc2u }, { 0x0207u, 0xc4u }, { 0x0204u, 0x04u },
    { 0x0205u, 0x00u }, { 0x0050u, 0x5cu }, { 0x0051u, 0x44u }, { 0x009au, 0x00u },
    { 0x0351u, 0x00u }, { 0x0352u, 0x06u }, { 0x0353u, 0x00u }, { 0x0354u, 0x08u },
    { 0x034cu, 0x0cu }, { 0x034du, 0xc0u }, /* X_OUTPUT_SIZE = 3264 */
    { 0x034eu, 0x09u }, { 0x034fu, 0x90u }, /* Y_OUTPUT_SIZE = 2448 */
    { 0x0114u, 0x03u }, /* 4 lanes */
    { 0x0180u, 0x65u }, { 0x0181u, 0xf0u }, { 0x0185u, 0x01u }, { 0x0115u, 0x30u },
    { 0x011bu, 0x12u }, { 0x011cu, 0x12u }, { 0x0121u, 0x06u }, { 0x0122u, 0x06u },
    { 0x0123u, 0x15u }, { 0x0124u, 0x01u }, { 0x0125u, 0x13u }, { 0x0126u, 0x08u },
    { 0x0129u, 0x06u }, { 0x012au, 0x08u }, { 0x012bu, 0x08u }, { 0x0a73u, 0x60u },
    { 0x0a70u, 0x11u }, { 0x0313u, 0x80u }, { 0x0affu, 0x00u }, { 0x0affu, 0x00u },
    { 0x0affu, 0x00u }, { 0x0affu, 0x00u }, { 0x0affu, 0x00u }, { 0x0affu, 0x00u },
    { 0x0affu, 0x00u }, { 0x0affu, 0x00u }, { 0x0a70u, 0x00u }, { 0x00a4u, 0x80u },
    { 0x0316u, 0x01u }, { 0x0a67u, 0x00u }, { 0x0084u, 0x10u }, { 0x0102u, 0x09u },
};

/* Derived 1632x1224 2x2 binned preview override for GC08A8 (same 336 MHz 4-lane D-PHY).
 * Enables horizontal/vertical 2x2 binning (0x0210/0x0218) and updates output window 0x034c..0x034f
 * & crop start 0x0351..0x0354 while keeping VTS=2548 (30 fps) and SRGGB10 Bayer phase intact. */
static const EldenCamReg8 kGc08a81632x1224OverrideRegs[] = {
    { 0x0210u, 0x53u }, /* Enable 2x2 binning mode */
    { 0x0218u, 0x02u }, /* Vertical subsampling/binning */
    { 0x0351u, 0x00u },
    { 0x0352u, 0x04u }, /* Y start offset */
    { 0x0353u, 0x00u },
    { 0x0354u, 0x04u }, /* X start offset */
    { 0x034cu, 0x06u }, /* X_OUTPUT_SIZE_HI = 1632 (0x0660) */
    { 0x034du, 0x60u }, /* X_OUTPUT_SIZE_LO */
    { 0x034eu, 0x04u }, /* Y_OUTPUT_SIZE_HI = 1224 (0x04c8) */
    { 0x034fu, 0xc8u }, /* Y_OUTPUT_SIZE_LO */
    { 0x0340u, 0x09u }, /* VTS = 2548 (0x09f4, 30 fps) */
    { 0x0341u, 0xf4u },
};

/* ==================== Canonical Mode Table ==================== */

static const EldenCamModeDesc kCamModes[EldenCamModeCount] = {
    [EldenCamModeS5kjns4080x3072] = {
        .mode_id             = EldenCamModeS5kjns4080x3072,
        .sensor_id           = EldenCamSensorRearS5kjns,
        .name                = "s5kjns-4080x3072-raw10-30fps",
        .cci_index           = ELDEN_S5KJNS_CCI_INDEX,
        .cci_master          = ELDEN_S5KJNS_CCI_MASTER,
        .i2c_addr            = ELDEN_S5KJNS_I2C_ADDR,
        .csiphy_id           = 3u,
        .num_data_lanes      = 4u,
        .sensor_lanes        = { 1u, 2u, 3u, 4u },
        .csi2_dt             = ELDEN_CSI2_DT_RAW10,
        .bpp                 = 10u,
        .bayer_order         = EldenBayerGRBG,
        .rotation_deg        = 90u,
        .orientation         = 1u,
        .width               = ELDEN_S5KJNS_FULL_WIDTH,
        .height              = ELDEN_S5KJNS_FULL_HEIGHT,
        .hts                 = ELDEN_S5KJNS_FULL_HTS,
        .vts                 = ELDEN_S5KJNS_FULL_VTS,
        .fps                 = 30u,
        .link_freq_hz        = ELDEN_S5KJNS_LINK_FREQ_HZ,
        .pixel_rate_hz       = ELDEN_S5KJNS_PIXEL_RATE_HZ,
        .exposure_min        = ELDEN_S5KJNS_EXPOSURE_MIN,
        .exposure_margin     = ELDEN_S5KJNS_EXPOSURE_MARGIN,
        .exposure_default    = ELDEN_S5KJNS_EXPOSURE_DEFAULT,
        .gain_min            = ELDEN_S5KJNS_GAIN_MIN,
        .gain_max            = ELDEN_S5KJNS_GAIN_MAX,
        .gain_default        = ELDEN_S5KJNS_GAIN_DEFAULT,
        .black_level_10b     = 64u,
        .uses_reg16_val      = true,
        .silicon_verified    = true,
        .post_reset_delay_us = ELDEN_S5KJNS_RESET_DELAY_US,
        .reset_seq16         = kS5kjnsResetRegs,
        .reset_seq16_count   = ARRAY_LEN(kS5kjnsResetRegs),
        .init_seq16          = kS5kjnsInitRegs,
        .init_seq16_count    = ARRAY_LEN(kS5kjnsInitRegs),
        .mode_seq16          = kS5kjns4080x3072Regs,
        .mode_seq16_count    = ARRAY_LEN(kS5kjns4080x3072Regs),
        .override_seq16      = NULL,
        .override_seq16_count = 0u,
        .init_seq8           = NULL,
        .init_seq8_count     = 0u,
        .mode_seq8           = NULL,
        .mode_seq8_count     = 0u,
        .override_seq8       = NULL,
        .override_seq8_count = 0u,
    },
    [EldenCamModeS5kjns1920x1080] = {
        .mode_id             = EldenCamModeS5kjns1920x1080,
        .sensor_id           = EldenCamSensorRearS5kjns,
        .name                = "s5kjns-1920x1080-raw10-30fps",
        .cci_index           = ELDEN_S5KJNS_CCI_INDEX,
        .cci_master          = ELDEN_S5KJNS_CCI_MASTER,
        .i2c_addr            = ELDEN_S5KJNS_I2C_ADDR,
        .csiphy_id           = 3u,
        .num_data_lanes      = 4u,
        .sensor_lanes        = { 1u, 2u, 3u, 4u },
        .csi2_dt             = ELDEN_CSI2_DT_RAW10,
        .bpp                 = 10u,
        .bayer_order         = EldenBayerGRBG,
        .rotation_deg        = 90u,
        .orientation         = 1u,
        .width               = ELDEN_S5KJNS_PREVIEW_WIDTH,
        .height              = ELDEN_S5KJNS_PREVIEW_HEIGHT,
        .hts                 = ELDEN_S5KJNS_FULL_HTS,
        .vts                 = ELDEN_S5KJNS_FULL_VTS,
        .fps                 = 30u,
        .link_freq_hz        = ELDEN_S5KJNS_LINK_FREQ_HZ,
        .pixel_rate_hz       = ELDEN_S5KJNS_PIXEL_RATE_HZ,
        .exposure_min        = ELDEN_S5KJNS_EXPOSURE_MIN,
        .exposure_margin     = ELDEN_S5KJNS_EXPOSURE_MARGIN,
        .exposure_default    = ELDEN_S5KJNS_EXPOSURE_DEFAULT,
        .gain_min            = ELDEN_S5KJNS_GAIN_MIN,
        .gain_max            = ELDEN_S5KJNS_GAIN_MAX,
        .gain_default        = ELDEN_S5KJNS_GAIN_DEFAULT,
        .black_level_10b     = 64u,
        .uses_reg16_val      = true,
        .silicon_verified    = false,
        .post_reset_delay_us = ELDEN_S5KJNS_RESET_DELAY_US,
        .reset_seq16         = kS5kjnsResetRegs,
        .reset_seq16_count   = ARRAY_LEN(kS5kjnsResetRegs),
        .init_seq16          = kS5kjnsInitRegs,
        .init_seq16_count    = ARRAY_LEN(kS5kjnsInitRegs),
        .mode_seq16          = kS5kjns4080x3072Regs,
        .mode_seq16_count    = ARRAY_LEN(kS5kjns4080x3072Regs),
        .override_seq16      = kS5kjns1920x1080OverrideRegs,
        .override_seq16_count = ARRAY_LEN(kS5kjns1920x1080OverrideRegs),
        .init_seq8           = NULL,
        .init_seq8_count     = 0u,
        .mode_seq8           = NULL,
        .mode_seq8_count     = 0u,
        .override_seq8       = NULL,
        .override_seq8_count = 0u,
    },
    [EldenCamModeGc08a8_3264x2448] = {
        .mode_id             = EldenCamModeGc08a8_3264x2448,
        .sensor_id           = EldenCamSensorFrontGc08a8,
        .name                = "gc08a8-3264x2448-raw10-30fps",
        .cci_index           = ELDEN_GC08A8_CCI_INDEX,
        .cci_master          = ELDEN_GC08A8_CCI_MASTER,
        .i2c_addr            = ELDEN_GC08A8_I2C_ADDR,
        .csiphy_id           = 4u,
        .num_data_lanes      = 4u,
        .sensor_lanes        = { 1u, 2u, 3u, 4u },
        .csi2_dt             = ELDEN_CSI2_DT_RAW10,
        .bpp                 = 10u,
        .bayer_order         = EldenBayerRGGB,
        .rotation_deg        = 270u,
        .orientation         = 0u,
        .width               = ELDEN_GC08A8_FULL_WIDTH,
        .height              = ELDEN_GC08A8_FULL_HEIGHT,
        .hts                 = ELDEN_GC08A8_FULL_HTS,
        .vts                 = ELDEN_GC08A8_FULL_VTS,
        .fps                 = 30u,
        .link_freq_hz        = ELDEN_GC08A8_LINK_FREQ_HZ,
        .pixel_rate_hz       = ELDEN_GC08A8_PIXEL_RATE_HZ,
        .exposure_min        = ELDEN_GC08A8_EXPOSURE_MIN,
        .exposure_margin     = ELDEN_GC08A8_EXPOSURE_MARGIN,
        .exposure_default    = ELDEN_GC08A8_EXPOSURE_DEFAULT,
        .gain_min            = ELDEN_GC08A8_GAIN_MIN,
        .gain_max            = ELDEN_GC08A8_GAIN_MAX,
        .gain_default        = ELDEN_GC08A8_GAIN_DEFAULT,
        .black_level_10b     = 64u,
        .uses_reg16_val      = false,
        .silicon_verified    = true,
        .post_reset_delay_us = 0u,
        .reset_seq16         = NULL,
        .reset_seq16_count   = 0u,
        .init_seq16          = NULL,
        .init_seq16_count    = 0u,
        .mode_seq16          = NULL,
        .mode_seq16_count    = 0u,
        .override_seq16      = NULL,
        .override_seq16_count = 0u,
        .init_seq8           = kGc08a8InitRegs,
        .init_seq8_count     = ARRAY_LEN(kGc08a8InitRegs),
        .mode_seq8           = kGc08a83264x2448Regs,
        .mode_seq8_count     = ARRAY_LEN(kGc08a83264x2448Regs),
        .override_seq8       = NULL,
        .override_seq8_count = 0u,
    },
    [EldenCamModeGc08a8_1632x1224] = {
        .mode_id             = EldenCamModeGc08a8_1632x1224,
        .sensor_id           = EldenCamSensorFrontGc08a8,
        .name                = "gc08a8-1632x1224-raw10-30fps",
        .cci_index           = ELDEN_GC08A8_CCI_INDEX,
        .cci_master          = ELDEN_GC08A8_CCI_MASTER,
        .i2c_addr            = ELDEN_GC08A8_I2C_ADDR,
        .csiphy_id           = 4u,
        .num_data_lanes      = 4u,
        .sensor_lanes        = { 1u, 2u, 3u, 4u },
        .csi2_dt             = ELDEN_CSI2_DT_RAW10,
        .bpp                 = 10u,
        .bayer_order         = EldenBayerRGGB,
        .rotation_deg        = 270u,
        .orientation         = 0u,
        .width               = ELDEN_GC08A8_PREVIEW_WIDTH,
        .height              = ELDEN_GC08A8_PREVIEW_HEIGHT,
        .hts                 = ELDEN_GC08A8_FULL_HTS,
        .vts                 = ELDEN_GC08A8_FULL_VTS,
        .fps                 = 30u,
        .link_freq_hz        = ELDEN_GC08A8_LINK_FREQ_HZ,
        .pixel_rate_hz       = ELDEN_GC08A8_PIXEL_RATE_HZ,
        .exposure_min        = ELDEN_GC08A8_EXPOSURE_MIN,
        .exposure_margin     = ELDEN_GC08A8_EXPOSURE_MARGIN,
        .exposure_default    = ELDEN_GC08A8_EXPOSURE_DEFAULT,
        .gain_min            = ELDEN_GC08A8_GAIN_MIN,
        .gain_max            = ELDEN_GC08A8_GAIN_MAX,
        .gain_default        = ELDEN_GC08A8_GAIN_DEFAULT,
        .black_level_10b     = 64u,
        .uses_reg16_val      = false,
        .silicon_verified    = false,
        .post_reset_delay_us = 0u,
        .reset_seq16         = NULL,
        .reset_seq16_count   = 0u,
        .init_seq16          = NULL,
        .init_seq16_count    = 0u,
        .mode_seq16          = NULL,
        .mode_seq16_count    = 0u,
        .override_seq16      = NULL,
        .override_seq16_count = 0u,
        .init_seq8           = kGc08a8InitRegs,
        .init_seq8_count     = ARRAY_LEN(kGc08a8InitRegs),
        .mode_seq8           = kGc08a83264x2448Regs,
        .mode_seq8_count     = ARRAY_LEN(kGc08a83264x2448Regs),
        .override_seq8       = kGc08a81632x1224OverrideRegs,
        .override_seq8_count = ARRAY_LEN(kGc08a81632x1224OverrideRegs),
    },
};

static int write_seq16(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                       const EldenCamReg16 *seq, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        int rc = elden_cci_write_reg16_val16(cci, master, addr7, seq[i].reg, seq[i].val);
        if (rc != 0) return rc;
    }
    return 0;
}

static int write_seq8(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                      const EldenCamReg8 *seq, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        int rc = elden_cci_write_reg16_val8(cci, master, addr7, seq[i].reg, seq[i].val);
        if (rc != 0) return rc;
    }
    return 0;
}

static int write_grouped_u16(EldenCamCci *cci, const EldenCamModeDesc *mode,
                             uint16_t reg_hi, uint16_t value)
{
    int rc = 0;
    if (mode->sensor_id == EldenCamSensorRearS5kjns) {
        rc = elden_cci_write_reg16_val16(cci, mode->cci_master, mode->i2c_addr,
                                         ELDEN_S5KJNS_REG_PAGE_SEL, ELDEN_S5KJNS_PAGE_DIRECT);
        if (rc != 0) return rc;
    }

    const uint16_t gh_reg = (mode->sensor_id == EldenCamSensorRearS5kjns)
                                ? ELDEN_S5KJNS_REG_GROUP_HOLD
                                : ELDEN_GC08A8_REG_GROUP_HOLD;
    rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr, gh_reg, 0x01u);
    if (rc == 0) {
        rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                        reg_hi, (uint8_t)(value >> 8));
    }
    if (rc == 0) {
        rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                        (uint16_t)(reg_hi + 1u), (uint8_t)(value & 0xffu));
    }
    /* Always release group hold even if a register write failed (matches Linux driver). */
    const int release_rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                                      gh_reg, 0x00u);
    return (rc != 0) ? rc : release_rc;
}

const EldenCamModeDesc *elden_cam_mode_get(enum EldenCamModeId id)
{
    if ((unsigned)id >= (unsigned)EldenCamModeCount) return NULL;
    return &kCamModes[id];
}

int elden_cam_mode_apply(EldenCamCci *cci, const EldenCamModeDesc *mode,
                         void (*delay_us)(void *ctx, unsigned us), void *delay_ctx)
{
    if (!cci || !mode || !cci->initialized) return -22;

    if (mode->uses_reg16_val) {
        if (mode->reset_seq16 && mode->reset_seq16_count > 0u) {
            int rc = write_seq16(cci, mode->cci_master, mode->i2c_addr,
                                 mode->reset_seq16, mode->reset_seq16_count);
            if (rc != 0) return rc;
            if (mode->post_reset_delay_us > 0u && delay_us) {
                delay_us(delay_ctx, mode->post_reset_delay_us);
            }
        }
        if (mode->init_seq16 && mode->init_seq16_count > 0u) {
            int rc = write_seq16(cci, mode->cci_master, mode->i2c_addr,
                                 mode->init_seq16, mode->init_seq16_count);
            if (rc != 0) return rc;
        }
        if (mode->mode_seq16 && mode->mode_seq16_count > 0u) {
            int rc = write_seq16(cci, mode->cci_master, mode->i2c_addr,
                                 mode->mode_seq16, mode->mode_seq16_count);
            if (rc != 0) return rc;
        }
        if (mode->override_seq16 && mode->override_seq16_count > 0u) {
            int rc = write_seq16(cci, mode->cci_master, mode->i2c_addr,
                                 mode->override_seq16, mode->override_seq16_count);
            if (rc != 0) return rc;
        }
    } else {
        if (mode->init_seq8 && mode->init_seq8_count > 0u) {
            int rc = write_seq8(cci, mode->cci_master, mode->i2c_addr,
                                mode->init_seq8, mode->init_seq8_count);
            if (rc != 0) return rc;
        }
        if (mode->mode_seq8 && mode->mode_seq8_count > 0u) {
            int rc = write_seq8(cci, mode->cci_master, mode->i2c_addr,
                                mode->mode_seq8, mode->mode_seq8_count);
            if (rc != 0) return rc;
        }
        if (mode->override_seq8 && mode->override_seq8_count > 0u) {
            int rc = write_seq8(cci, mode->cci_master, mode->i2c_addr,
                                mode->override_seq8, mode->override_seq8_count);
            if (rc != 0) return rc;
        }
    }

    return elden_cam_mode_set_exposure_gain(cci, mode, mode->vts,
                                            mode->exposure_default, mode->gain_default,
                                            NULL, NULL, NULL);
}

int elden_cam_mode_set_stream(EldenCamCci *cci, const EldenCamModeDesc *mode, bool enable)
{
    if (!cci || !mode || !cci->initialized) return -22;

    if (mode->sensor_id == EldenCamSensorRearS5kjns) {
        int rc = elden_cci_write_reg16_val16(cci, mode->cci_master, mode->i2c_addr,
                                             ELDEN_S5KJNS_REG_PAGE_SEL, ELDEN_S5KJNS_PAGE_DIRECT);
        if (rc != 0) return rc;
        if (enable) {
            return elden_cci_write_reg16_val16(cci, mode->cci_master, mode->i2c_addr,
                                               ELDEN_S5KJNS_REG_STREAM, 0x0100u);
        }
        return elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                          ELDEN_S5KJNS_REG_STREAM, 0x00u);
    }

    if (mode->sensor_id == EldenCamSensorFrontGc08a8) {
        return elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                          ELDEN_GC08A8_REG_STREAM, enable ? 0x01u : 0x00u);
    }

    return -22;
}

int elden_cam_mode_set_exposure(EldenCamCci *cci, const EldenCamModeDesc *mode,
                                uint32_t vts_active, uint32_t lines, uint32_t *applied_out)
{
    if (!cci || !mode || !cci->initialized) return -22;

    const uint32_t eff_vts = (vts_active >= mode->height + mode->exposure_margin)
                                 ? vts_active
                                 : mode->vts;
    uint32_t max_exp = (eff_vts > mode->exposure_margin)
                           ? (eff_vts - mode->exposure_margin)
                           : mode->exposure_min;
    if (max_exp > 0xffffu) max_exp = 0xffffu;
    if (max_exp < mode->exposure_min) max_exp = mode->exposure_min;

    uint32_t clamped = lines;
    if (clamped < mode->exposure_min) clamped = mode->exposure_min;
    if (clamped > max_exp) clamped = max_exp;

    const uint16_t reg = (mode->sensor_id == EldenCamSensorRearS5kjns)
                             ? ELDEN_S5KJNS_REG_EXPOSURE
                             : ELDEN_GC08A8_REG_EXPOSURE_HI;
    int rc = write_grouped_u16(cci, mode, reg, (uint16_t)clamped);
    if (rc == 0 && applied_out) *applied_out = clamped;
    return rc;
}

int elden_cam_mode_set_analog_gain(EldenCamCci *cci, const EldenCamModeDesc *mode,
                                   uint32_t gain_code, uint32_t *applied_out)
{
    if (!cci || !mode || !cci->initialized) return -22;

    uint32_t clamped = gain_code;
    if (clamped < mode->gain_min) clamped = mode->gain_min;
    if (clamped > mode->gain_max) clamped = mode->gain_max;
    if (clamped > 0xffffu) clamped = 0xffffu;

    const uint16_t reg = (mode->sensor_id == EldenCamSensorRearS5kjns)
                             ? ELDEN_S5KJNS_REG_ANALOG_GAIN
                             : ELDEN_GC08A8_REG_ANALOG_GAIN_HI;
    int rc = write_grouped_u16(cci, mode, reg, (uint16_t)clamped);
    if (rc == 0 && applied_out) *applied_out = clamped;
    return rc;
}

int elden_cam_mode_set_vts(EldenCamCci *cci, const EldenCamModeDesc *mode,
                           uint32_t vts, uint32_t *applied_out)
{
    if (!cci || !mode || !cci->initialized) return -22;

    const uint32_t min_vts = mode->height + mode->exposure_margin;
    uint32_t clamped = vts;
    if (clamped < min_vts) clamped = min_vts;
    if (clamped > 0xffffu) clamped = 0xffffu;

    const uint16_t reg = (mode->sensor_id == EldenCamSensorRearS5kjns)
                             ? ELDEN_S5KJNS_REG_VTS
                             : ELDEN_GC08A8_REG_VTS_HI;
    int rc = write_grouped_u16(cci, mode, reg, (uint16_t)clamped);
    if (rc == 0 && applied_out) *applied_out = clamped;
    return rc;
}

int elden_cam_mode_set_exposure_gain(EldenCamCci *cci, const EldenCamModeDesc *mode,
                                     uint32_t vts_opt, uint32_t lines, uint32_t gain_code,
                                     uint32_t *applied_vts_out,
                                     uint32_t *applied_exp_out,
                                     uint32_t *applied_gain_out)
{
    if (!cci || !mode || !cci->initialized) return -22;

    const uint32_t min_vts = mode->height + mode->exposure_margin;
    uint32_t eff_vts = mode->vts;
    bool write_vts = false;
    if (vts_opt != 0u) {
        eff_vts = vts_opt;
        if (eff_vts < min_vts) eff_vts = min_vts;
        if (eff_vts > 0xffffu) eff_vts = 0xffffu;
        write_vts = true;
    }

    uint32_t max_exp = (eff_vts > mode->exposure_margin)
                           ? (eff_vts - mode->exposure_margin)
                           : mode->exposure_min;
    if (max_exp > 0xffffu) max_exp = 0xffffu;
    if (max_exp < mode->exposure_min) max_exp = mode->exposure_min;

    uint32_t clamped_exp = lines;
    if (clamped_exp < mode->exposure_min) clamped_exp = mode->exposure_min;
    if (clamped_exp > max_exp) clamped_exp = max_exp;

    uint32_t clamped_gain = gain_code;
    if (clamped_gain < mode->gain_min) clamped_gain = mode->gain_min;
    if (clamped_gain > mode->gain_max) clamped_gain = mode->gain_max;
    if (clamped_gain > 0xffffu) clamped_gain = 0xffffu;

    int rc = 0;
    if (mode->sensor_id == EldenCamSensorRearS5kjns) {
        rc = elden_cci_write_reg16_val16(cci, mode->cci_master, mode->i2c_addr,
                                         ELDEN_S5KJNS_REG_PAGE_SEL, ELDEN_S5KJNS_PAGE_DIRECT);
        if (rc != 0) return rc;
    }

    const uint16_t gh_reg = (mode->sensor_id == EldenCamSensorRearS5kjns)
                                ? ELDEN_S5KJNS_REG_GROUP_HOLD
                                : ELDEN_GC08A8_REG_GROUP_HOLD;
    const uint16_t vts_reg = (mode->sensor_id == EldenCamSensorRearS5kjns)
                                 ? ELDEN_S5KJNS_REG_VTS
                                 : ELDEN_GC08A8_REG_VTS_HI;
    const uint16_t exp_reg = (mode->sensor_id == EldenCamSensorRearS5kjns)
                                 ? ELDEN_S5KJNS_REG_EXPOSURE
                                 : ELDEN_GC08A8_REG_EXPOSURE_HI;
    const uint16_t gain_reg = (mode->sensor_id == EldenCamSensorRearS5kjns)
                                  ? ELDEN_S5KJNS_REG_ANALOG_GAIN
                                  : ELDEN_GC08A8_REG_ANALOG_GAIN_HI;

    rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr, gh_reg, 0x01u);
    if (rc == 0 && write_vts) {
        rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                        vts_reg, (uint8_t)(eff_vts >> 8));
        if (rc == 0) {
            rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                            (uint16_t)(vts_reg + 1u), (uint8_t)(eff_vts & 0xffu));
        }
    }
    if (rc == 0) {
        rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                        exp_reg, (uint8_t)(clamped_exp >> 8));
    }
    if (rc == 0) {
        rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                        (uint16_t)(exp_reg + 1u), (uint8_t)(clamped_exp & 0xffu));
    }
    if (rc == 0) {
        rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                        gain_reg, (uint8_t)(clamped_gain >> 8));
    }
    if (rc == 0) {
        rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                        (uint16_t)(gain_reg + 1u), (uint8_t)(clamped_gain & 0xffu));
    }
    /* Always release group hold even if a write failed. */
    const int release_rc = elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                                      gh_reg, 0x00u);
    if (rc == 0 && release_rc == 0) {
        if (applied_vts_out) *applied_vts_out = eff_vts;
        if (applied_exp_out) *applied_exp_out = clamped_exp;
        if (applied_gain_out) *applied_gain_out = clamped_gain;
    }
    return (rc != 0) ? rc : release_rc;
}

int elden_cam_mode_read_exposure_gain(EldenCamCci *cci, const EldenCamModeDesc *mode,
                                      uint16_t *exp_out, uint16_t *gain_out)
{
    if (!cci || !mode || !cci->initialized) return -22;
    if (mode->sensor_id == EldenCamSensorRearS5kjns) {
        int rc = elden_cci_write_reg16_val16(cci, mode->cci_master, mode->i2c_addr,
                                             ELDEN_S5KJNS_REG_PAGE_SEL, ELDEN_S5KJNS_PAGE_DIRECT);
        if (rc != 0) return rc;
    }
    const uint16_t exp_reg = (mode->sensor_id == EldenCamSensorRearS5kjns)
                                 ? ELDEN_S5KJNS_REG_EXPOSURE
                                 : ELDEN_GC08A8_REG_EXPOSURE_HI;
    const uint16_t gain_reg = (mode->sensor_id == EldenCamSensorRearS5kjns)
                                  ? ELDEN_S5KJNS_REG_ANALOG_GAIN
                                  : ELDEN_GC08A8_REG_ANALOG_GAIN_HI;
    if (exp_out) {
        int rc = elden_cci_read_reg16_val16(cci, mode->cci_master, mode->i2c_addr, exp_reg, exp_out);
        if (rc != 0) return rc;
    }
    if (gain_out) {
        int rc = elden_cci_read_reg16_val16(cci, mode->cci_master, mode->i2c_addr, gain_reg, gain_out);
        if (rc != 0) return rc;
    }
    return 0;
}

int elden_cam_mode_set_test_pattern(EldenCamCci *cci, const EldenCamModeDesc *mode,
                                    enum EldenCamTestPattern pattern)
{
    if (!cci || !mode || !cci->initialized) return -22;
    if (mode->sensor_id != EldenCamSensorRearS5kjns) return -95; /* EOPNOTSUPP on GC08A8 */
    if ((unsigned)pattern > (unsigned)EldenCamTestPatternPn9) return -22;

    int rc = elden_cci_write_reg16_val16(cci, mode->cci_master, mode->i2c_addr,
                                         ELDEN_S5KJNS_REG_PAGE_SEL, ELDEN_S5KJNS_PAGE_DIRECT);
    if (rc != 0) return rc;
    return elden_cci_write_reg16_val8(cci, mode->cci_master, mode->i2c_addr,
                                      ELDEN_S5KJNS_REG_TEST_PATTERN, (uint8_t)pattern);
}
