/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Binary-compatible header for prelinked com.apple.driver.usb.AppleUSBXHCI on iPadOS 27.2.1 (24B156, arm64e PAC).
 *
 * Extracted directly from donor kernelcache.im4p.decompressed (sha256 26766ede82411644...)
 * and verified against apple-usb-xhci-24B156.json:
 *   sizeof(IOService)    == 0x88
 *   sizeof(AppleUSBXHCI) == 0xf88 (3,976 bytes)
 *   vtable VA            == 0xfffffe000844b1a0 (323 slots: 168 IOService + 155 introduced; 0 pure)
 *
 * Verified override slots for SM8750P (TB322FC / elden) DWC3 xHCI:
 *   slot 188: XHCI_DESIRED_POWER -> opaque188_29286() [div 0x4c77]
 *   slot 315: XHCI_READ64        -> opaque315_6067(void *, uint32_t) [div 0xe26f]
 *   slot 317: XHCI_WRITE64       -> opaque317_150564(void *, uint32_t, uint64_t) [div 0x6089]
 */
#pragma once

#include <IOKit/IOService.h>
#include <stdint.h>

#define XHCI_DESIRED_POWER   opaque188_29286
#define XHCI_READ64          opaque315_6067
#define XHCI_WRITE64         opaque317_150564

class AppleUSBXHCI : public IOService {
    OSDeclareAbstractStructors(AppleUSBXHCI)

protected:
    /* Exact 24B156 AppleUSBXHCI member storage (0xf88 - 0x88 = 0xf00 bytes). */
    unsigned char _xhci_reserved[0xf88 - sizeof(IOService)];

public:
    /* All 24 non-meta/dtor IOService overrides present in 24B156 AppleUSBXHCI vtable (slots 0..167). */
    void free() override;                                                                                        /* slot  14 (0xedc5) */
    bool init(OSDictionary *properties = nullptr) override;                                                      /* slot  21 (0x43aa) */
    IOReturn setProperties(OSObject *properties) override;                                                       /* slot  44 (0x7c85) */
    bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) override;                          /* slot  77 (0x4577) */
    void systemWillShutdown(IOOptionBits specifier) override;                                                    /* slot  79 (0x1a4e) */
    void registerService(IOOptionBits options = 0) override;                                                     /* slot  84 (0x7d59) */
    bool start(IOService *provider) override;                                                                    /* slot  86 (0x3c68) */
    void stop(IOService *provider) override;                                                                     /* slot  87 (0xb085) */
    bool open(IOService *forClient, IOOptionBits options = 0, void *arg = nullptr) override;                     /* slot  88 (0x4529) */
    void close(IOService *forClient, IOOptionBits options = 0) override;                                         /* slot  89 (0x639f) */
    bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) override;                             /* slot  91 (0x55eb) */
    void handleClose(IOService *forClient, IOOptionBits options) override;                                       /* slot  92 (0xe933) */
    bool handleIsOpen(const IOService *forClient) const override;                                                /* slot  93 (0xaec3) */
    bool terminate(IOOptionBits options = 0) override;                                                           /* slot  94 (0x5ec5) */
    bool matchPropertyTable(OSDictionary *table, SInt32 *score) override;                                        /* slot 101 (0xa27f) */
    bool attach(IOService *provider) override;                                                                   /* slot 108 (0x9be9) */
    IOWorkLoop *getWorkLoop() const override;                                                                    /* slot 111 (0x638e) */
    IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;                       /* slot 132 (0x7f14) */
    void PMstop() override;                                                                                      /* slot 145 (0xa343) */
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;                     /* slot 155 (0x699e) */
    unsigned long maxCapabilityForDomainState(IOPMPowerFlags domainState) override;                              /* slot 156 (0x2b52) */
    unsigned long initialPowerStateForDomainState(IOPMPowerFlags domainState) override;                          /* slot 157 (0xf40e) */
    IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) override; /* slot 159 (0xf88) */
    IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) override; /* slot 160 (0x8700) */

    /* All 155 introduced virtual slots (168..322), exact arm64e PAC diversities verified against 24B156 KC. */
    virtual void opaque168_23073();                                                /* slot 168 (0x6065) */
    virtual void opaque169_8913();                                                 /* slot 169 (0x8739) */
    virtual void opaque170_74405();                                                /* slot 170 (0xbf88) */
    virtual void opaque171_36960();                                                /* slot 171 (0x7aa3) */
    virtual void opaque172_96712();                                                /* slot 172 (0xf231) */
    virtual void opaque173_109771();                                               /* slot 173 (0x8698) */
    virtual void opaque174_16327();                                                /* slot 174 (0x170b) */
    virtual void opaque175_26741();                                                /* slot 175 (0x66d4) */
    virtual void opaque176_208090();                                               /* slot 176 (0xe07d) */
    virtual void opaque177_106614();                                               /* slot 177 (0x4f67) */
    virtual void opaque178_35697();                                                /* slot 178 (0xdc7c) */
    virtual void opaque179_109683();                                               /* slot 179 (0xef32) */
    virtual void opaque180_6714();                                                 /* slot 180 (0xf753) */
    virtual void opaque181_21850();                                                /* slot 181 (0x4812) */
    virtual void opaque182_21354();                                                /* slot 182 (0xe947) */
    virtual void opaque183_47509();                                                /* slot 183 (0x772e) */
    virtual void opaque184_9879();                                                 /* slot 184 (0x1ce8) */
    virtual void opaque185_53103();                                                /* slot 185 (0xf06d) */
    virtual void opaque186_56308();                                                /* slot 186 (0xb1f) */
    virtual void opaque187_82820();                                                /* slot 187 (0x6414) */
    virtual uint32_t opaque188_29286();                                            /* slot 188 (0x4c77)  [XHCI_DESIRED_POWER] */
    virtual void opaque189_41268();                                                /* slot 189 (0xb039) */
    virtual void opaque190_16539();                                                /* slot 190 (0x9966) */
    virtual void opaque191_90259();                                                /* slot 191 (0x4138) */
    virtual void opaque192_88517();                                                /* slot 192 (0x919e) */
    virtual void opaque193_27448();                                                /* slot 193 (0x8346) */
    virtual void opaque194_38801();                                                /* slot 194 (0xc314) */
    virtual void opaque195_66967();                                                /* slot 195 (0x327) */
    virtual void opaque196_48037();                                                /* slot 196 (0xb5b0) */
    virtual void opaque197_122473();                                               /* slot 197 (0x1c4d) */
    virtual void opaque198_3102();                                                 /* slot 198 (0xe65f) */
    virtual void opaque199_119487();                                               /* slot 199 (0x9a6a) */
    virtual void opaque200_24545();                                                /* slot 200 (0xe570) */
    virtual void opaque201_26739();                                                /* slot 201 (0xd645) */
    virtual void opaque202_90512();                                                /* slot 202 (0x8ee0) */
    virtual void opaque203_12345();                                                /* slot 203 (0x4900) */
    virtual void opaque204_24782();                                                /* slot 204 (0x9497) */
    virtual void opaque205_76776();                                                /* slot 205 (0x1759) */
    virtual void opaque206_59365();                                                /* slot 206 (0xafbd) */
    virtual void opaque207_30273();                                                /* slot 207 (0x3958) */
    virtual void opaque208_3686();                                                 /* slot 208 (0xbb6e) */
    virtual void opaque209_35465();                                                /* slot 209 (0x637e) */
    virtual void opaque210_94157();                                                /* slot 210 (0x2acd) */
    virtual void opaque211_40();                                                   /* slot 211 (0x6283) */
    virtual void opaque212_30285();                                                /* slot 212 (0x50bc) */
    virtual void opaque213_86096();                                                /* slot 213 (0xbb0d) */
    virtual void opaque214_51549();                                                /* slot 214 (0x353f) */
    virtual void opaque215_47400();                                                /* slot 215 (0xb0dc) */
    virtual void opaque216_1789();                                                 /* slot 216 (0xa6ba) */
    virtual void opaque217_3167();                                                 /* slot 217 (0xf2cb) */
    virtual void opaque218_27848();                                                /* slot 218 (0x4c95) */
    virtual void opaque219_90742();                                                /* slot 219 (0x1071) */
    virtual void opaque220_15712();                                                /* slot 220 (0x3105) */
    virtual void opaque221_24828();                                                /* slot 221 (0x16e0) */
    virtual void opaque222_136765();                                               /* slot 222 (0x634a) */
    virtual void opaque223_36361();                                                /* slot 223 (0x59ff) */
    virtual void opaque224_21868();                                                /* slot 224 (0x11c1) */
    virtual void opaque225_159327();                                               /* slot 225 (0x3239) */
    virtual void opaque226_50053();                                                /* slot 226 (0xd49b) */
    virtual void opaque227_65653();                                                /* slot 227 (0xf31f) */
    virtual void opaque228_230926();                                               /* slot 228 (0x5d25) */
    virtual void opaque229_116568();                                               /* slot 229 (0xe375) */
    virtual void opaque230_60797();                                                /* slot 230 (0xd872) */
    virtual void opaque231_10567();                                                /* slot 231 (0xcbe1) */
    virtual void opaque232_69337();                                                /* slot 232 (0x6263) */
    virtual void opaque233_32992();                                                /* slot 233 (0x3dc9) */
    virtual void opaque234_18681();                                                /* slot 234 (0x64a0) */
    virtual void opaque235_63248();                                                /* slot 235 (0x3089) */
    virtual void opaque236_38152();                                                /* slot 236 (0x8c14) */
    virtual void opaque237_69352();                                                /* slot 237 (0x4dd9) */
    virtual void opaque238_168854();                                               /* slot 238 (0x9873) */
    virtual void opaque239_4821();                                                 /* slot 239 (0x5a71) */
    virtual void opaque240_17393();                                                /* slot 240 (0x27a5) */
    virtual void opaque241_37259();                                                /* slot 241 (0x41b3) */
    virtual void opaque242_422();                                                  /* slot 242 (0x3b6f) */
    virtual void opaque243_46007();                                                /* slot 243 (0xf318) */
    virtual void opaque244_35836();                                                /* slot 244 (0x3928) */
    virtual void opaque245_264778();                                               /* slot 245 (0xadbc) */
    virtual void opaque246_139010();                                               /* slot 246 (0x373e) */
    virtual void opaque247_63192();                                                /* slot 247 (0xdc07) */
    virtual void opaque248_83903();                                                /* slot 248 (0x75b9) */
    virtual void opaque249_81074();                                                /* slot 249 (0x8a33) */
    virtual void opaque250_204682();                                               /* slot 250 (0x639b) */
    virtual void opaque251_10948();                                                /* slot 251 (0x8851) */
    virtual void opaque252_20517();                                                /* slot 252 (0x1b1c) */
    virtual void opaque253_20283();                                                /* slot 253 (0x460f) */
    virtual void opaque254_29509();                                                /* slot 254 (0x392e) */
    virtual void opaque255_20368();                                                /* slot 255 (0x31cc) */
    virtual void opaque256_20316();                                                /* slot 256 (0x80d8) */
    virtual void opaque257_22524();                                                /* slot 257 (0x728e) */
    virtual void opaque258_57260();                                                /* slot 258 (0x3b70) */
    virtual void opaque259_160917();                                               /* slot 259 (0xa179) */
    virtual void opaque260_153117();                                               /* slot 260 (0xbc13) */
    virtual void opaque261_78014();                                                /* slot 261 (0x2700) */
    virtual void opaque262_74948();                                                /* slot 262 (0x39c8) */
    virtual void opaque263_67249();                                                /* slot 263 (0x4824) */
    virtual void opaque264_119545();                                               /* slot 264 (0x2fe) */
    virtual void opaque265_5932();                                                 /* slot 265 (0x9f9c) */
    virtual void opaque266_96186();                                                /* slot 266 (0xa631) */
    virtual void opaque267_22379();                                                /* slot 267 (0xca8d) */
    virtual void opaque268_27567();                                                /* slot 268 (0x30c3) */
    virtual void opaque269_250422();                                               /* slot 269 (0x21c5) */
    virtual void opaque270_50718();                                                /* slot 270 (0xd5d5) */
    virtual void opaque271_47541();                                                /* slot 271 (0xad34) */
    virtual void opaque272_4896();                                                 /* slot 272 (0xf823) */
    virtual void opaque273_41372();                                                /* slot 273 (0xefe8) */
    virtual void opaque274_49104();                                                /* slot 274 (0x9d8d) */
    virtual void opaque275_32581();                                                /* slot 275 (0x7a56) */
    virtual void opaque276_47141();                                                /* slot 276 (0x53dd) */
    virtual void opaque277_64323();                                                /* slot 277 (0xc4b4) */
    virtual void opaque278_29215();                                                /* slot 278 (0x1374) */
    virtual void opaque279_14658();                                                /* slot 279 (0xada) */
    virtual void opaque280_84442();                                                /* slot 280 (0x251b) */
    virtual void opaque281_145127();                                               /* slot 281 (0xa731) */
    virtual void opaque282_45867();                                                /* slot 282 (0x43dc) */
    virtual void opaque283_8160();                                                 /* slot 283 (0x8271) */
    virtual void opaque284_92653();                                                /* slot 284 (0xc64f) */
    virtual void opaque285_40396();                                                /* slot 285 (0x8baa) */
    virtual void opaque286_299349();                                               /* slot 286 (0x6a76) */
    virtual void opaque287_4678();                                                 /* slot 287 (0x6921) */
    virtual void opaque288_41375();                                                /* slot 288 (0x33c5) */
    virtual void opaque289_148465();                                               /* slot 289 (0xcc70) */
    virtual void opaque290_15984();                                                /* slot 290 (0xe369) */
    virtual void opaque291_76670();                                                /* slot 291 (0x4133) */
    virtual void opaque292_27704();                                                /* slot 292 (0xd926) */
    virtual void opaque293_508();                                                  /* slot 293 (0xcd64) */
    virtual void opaque294_60888();                                                /* slot 294 (0xed5) */
    virtual void opaque295_131051();                                               /* slot 295 (0x847a) */
    virtual void opaque296_44206();                                                /* slot 296 (0x33a3) */
    virtual void opaque297_51951();                                                /* slot 297 (0x7295) */
    virtual void opaque298_183281();                                               /* slot 298 (0x30d1) */
    virtual void opaque299_31050();                                                /* slot 299 (0x8065) */
    virtual void opaque300_61116();                                                /* slot 300 (0x9f4e) */
    virtual void opaque301_30626();                                                /* slot 301 (0x1944) */
    virtual void opaque302_89798();                                                /* slot 302 (0xf765) */
    virtual void opaque303_24878();                                                /* slot 303 (0x7e6b) */
    virtual void opaque304_9628();                                                 /* slot 304 (0x6f86) */
    virtual void opaque305_72407();                                                /* slot 305 (0x4233) */
    virtual void opaque306_56003();                                                /* slot 306 (0x663c) */
    virtual void opaque307_32676();                                                /* slot 307 (0xc837) */
    virtual void opaque308_30447();                                                /* slot 308 (0xd667) */
    virtual void opaque309_18419();                                                /* slot 309 (0x6f9a) */
    virtual void opaque310_103885();                                               /* slot 310 (0x8bbf) */
    virtual void opaque311_73461();                                                /* slot 311 (0x23d7) */
    virtual void opaque312_85243();                                                /* slot 312 (0xe87d) */
    virtual void opaque313_81771();                                                /* slot 313 (0x8e81) */
    virtual void opaque314_15313();                                                /* slot 314 (0xf0a1) */
    virtual uint64_t opaque315_6067(void *,uint32_t);                              /* slot 315 (0xe26f)  [XHCI_READ64] */
    virtual void opaque316_172761();                                               /* slot 316 (0xcf44) */
    virtual void opaque317_150564(void *,uint32_t,uint64_t);                       /* slot 317 (0x6089)  [XHCI_WRITE64] */
    virtual void opaque318_38334();                                                /* slot 318 (0xefc8) */
    virtual void opaque319_253396();                                               /* slot 319 (0xb0b1) */
    virtual void opaque320_1463();                                                 /* slot 320 (0x705) */
    virtual void opaque321_33142();                                                /* slot 321 (0x992a) */
    virtual void opaque322_12600();                                                /* slot 322 (0xc0b7) */
};

static_assert(sizeof(AppleUSBXHCI) == 0xf88, "AppleUSBXHCI 24B156 instance_size mismatch");
