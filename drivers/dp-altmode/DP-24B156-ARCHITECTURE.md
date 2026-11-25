# USB-C DisplayPort Alt-Mode & External Display Architecture on TB322FC (`elden`, SM8750P) / iPadOS 27.2.1 (`24B156`)

This document captures the hardware-verified TB322FC (`elden`, Lenovo Legion Y700 Gen 4, SM8750P) DisplayPort Alt-Mode pipeline and the binary-verified iPadOS `24B156` external display software stack, establishing the exact Phase 1 → Phase 2 path to publish a second `IOMobileFramebuffer` external display (Mirror / Extended Desktop / Stage Manager / 4K60 over USB-C DP) with **zero new donor kexts**.

---

## 1. Hardware-Verified TB322FC / SM8750P DisplayPort Alt-Mode Topology

Verified directly against `sm8750.dtsi`, `sm8750-lenovo-elden.dts`, `stock-elden.dts` (`fragment@50`), `phy-qcom-qmp-combo.c`, `dispcc-sm8750.c`, `gcc-sm8750.c`, `tcsrcc-sm8750.c`, `fsa4480.c`, and live Linux TB322FC DP bring-up logs (`DP-2026-10-06.md`, proving live `card0-DP-1` 2560×1440@180 output on TB322FC).

### 1.1 Port Assignment & External Mux/Redriver Audit

| Property | Long-Edge Port (`connector@0`, Landscape Side) | Short-Edge Port (`connector@1`, Portrait Bottom) |
|---|---|---|
| **USB Capabilities** | USB 3.2 Gen2x1 (10 Gbps) + USB 2.0 HS + PD | USB 2.0 HS only + PD |
| **DisplayPort Alt-Mode** | **YES — DP 1.4 up to HBR3 (8.1 Gbps × 4 lanes)** | **NO** (no SS/DP lanes wired) |
| **SuperSpeed / DP PHY** | **QMP v8 USB3+DP Combo PHY** (`usb_dp_qmpphy@0x088e8000`, `0x4000` B) | None |
| **External DP Retimer / Redriver** | **NONE** (direct QMP Combo PHY → USB-C receptacle TX/RX lanes; NXP **PTN3222DUK** at I2C5 `0x4f` is an **eUSB2 USB 2.0 HS-only** repeater, NOT a DP retimer) | None |
| **SBU / DP AUX± Switch** | **Fairchild/ON Semi FSA4480** at **I2C5 `0x43`** (`qupv3_se5_i2c@0x00a94000`, `vcc = vreg_bob1`) | FSA4480 (`fsa4480_sub`) at I2C5 `0x42` (audio/SBU only) |
| **Orientation Detection** | **TLMM GPIO 61** (`0x0f13d000`, `pmic-glink` `orientation-gpios`) + ADSP `PMIC_GLINK_OWNER_USBC_PAN` (`32780`) | ADSP `PMIC_GLINK` `connector@1` |
| **Type-C PD / Alt-Mode Negotiation** | ADSP-owned (`aw35615` + dual SMB1501 on ADSP private `i2c@106`), exposed to AP via GLINK `"PMIC_RTR_ADSP_APPS"` owner `32779` (`USBC` UCSI) & `32780` (`USBC_PAN`, `USBC_NOTIFY_IND = 0x16` carrying `port_idx`, `orientation`, `mux_ctrl` [0=none, 1=USB3, 2=DP4LN, 3=USB3+DP], `dp.{pin_assignment, hpd_state, hpd_irq}`) | Same GLINK channel (`port_idx = 1`) |

### 1.2 Exact SM8750P MMIO, IRQ, Clock, Power & SMMU Map

| Hardware Block | Base PA & Size | Key Sub-Windows / Offsets / Details |
|---|---|---|
| **MDSS Top (`mdss@ae00000`)** | `0x0ae00000` (`0x1000`) | `MDSS_HW_INTR_STATUS` `+0x10` (bit 0 = MDP, bit 4 = DSI0, bit 5 = DSI1, **bit 12 = DP0**). Shared **GIC_SPI 83 → INTID 115** (level-high). |
| **MDSS DPU (`mdss_mdp@ae01000`)** | `0x0ae01000` | Internal dual-DSI panel consumes `CTL0` (`0x0ae16000`), `VIG0`/`VIG1`, `LM0`/`LM1`, `PP0`/`PP1`, `DSC0`, `INTF_1`/`INTF_2`. **DPU `INTF_0` (`0x0ae35000`, MDP `+0x34000`, `dpu_intf0_out` → `mdss_dp0_in`) is completely free**, along with `CTL1..5`, `VIG2..3`, `DMA0..5`, `LM2..7`, `PP2..7`. |
| **Apps SMMU (`apps_smmu@15000000`)** | `0x15000000` | `mdss_mdp` uses **SID `0x800` mask `0x2`** (covers `0x800` & `0x802`, `iommus = <&apps_smmu 0x800 0x2>`). `mdss_dp0` performs no DMA of its own — all pixel fetch DMA is executed by DPU SSPPs through the already-configured display SMMU context bank (`elden_dpu_map`). |
| **MDSS DP0 (`mdss_dp0@af54000`)** | 5 MMIO windows (`qcom,sm8750-dp`, `qcom,sm8650-dp`) | • **`DP_AHB`**: `0x0af54000` (`0x104` B) — version, sw_reset, phy_ctrl, clk_ctrl, intr_status 0..4<br>• **`DP_AUX`**: `0x0af54200` (`0xc0` B) — HPD ctrl/status/reftimer + AUX FIFO/trans_ctrl/limits/status<br>• **`DP_LINK`**: `0x0af55000` (`0x770` B) — mainlink ctrl/state/cfg, MVID/NVID, timing MSA, TU/valid boundary, lane map<br>• **`DP_P0`**: `0x0af56000` (`0x9c` B) — stream 0 timing engine, INTF_CONFIG (`DATABUS_WIDEN` / 4PPC), TPG/BIST<br>• **`DP_P1`**: `0x0af57000` (`0x9c` B) — stream 1 (MST)<br>• **IRQ**: `interrupts-extended = <&mdss 12>` (bit 12 of `0x0ae00010` → GIC INTID 115).<br>• **Power domain**: `RPMHPD_MMCX` (OPP levels: 270 MHz `LOW_SVS`, 540 MHz `SVS_L1`, 810 MHz `NOM`). |
| **QMP v8 USB3+DP Combo PHY (`usb_dp_qmpphy@88e8000`)** | `0x088e8000` (`0x4000`) | `qmp_combo_offsets_v8`:<br>• **`COM`**: `+0x0000` (`QPHY_V3_DP_COM_*`: mode, sw_reset, pwrdn, swi, typec_ctrl, reset_ovrd)<br>• **`USB3_PCS`**: `+0x1e00` (`QPHY_V8_PCS_POWER_DOWN_CONTROL` `+0x040`)<br>• **`DP_SERDES`**: `+0x3000` (`0x088eb000` = `stock-elden.dts` `sde_dp_pll@88eb000`, uses `qmp_v6_dp_serdes_tbl` + RBR/HBR/HBR2/HBR3 tables, `QSERDES_V8_COM_CMN_STATUS 0x2c8`, `QSERDES_V8_COM_C_READY_STATUS 0x2f0`)<br>• **`DP_TXA`**: `+0x3400` and **`DP_TXB`**: `+0x3800` (`qmp_v6_dp_tx_tbl`, `qmp_dp_v6_*` RBR/HBR and `qmp_dp_v5_*` HBR2/HBR3 swing/pre-emphasis tables — verified byte-for-byte identical to `stock-elden.dts` `fragment@50`)<br>• **`DP_PHY`**: `+0x3c00` (`QSERDES_DP_PHY_CFG 0x10`, `PD_CTL 0x18`, `MODE 0x1c`, `AUX_CFG0..9 0x20..0x44`, `VCO_DIV 0x70`, `TX0_TX1_LANE_CTL 0x78`, `TX2_TX3_LANE_CTL 0x9c`, `QSERDES_V6_DP_PHY_STATUS 0xe4`).<br>• **Supplies**: `vdda-phy = vreg_l3g_1p2` (`"ldog3"`), `vdda-pll = vreg_l2d_0p88` (`"ldod2"`). |
| **DISP_CC (`dispcc@af00000`)** | `0x0af00000` (`0x20000`) | • `MDSS_GDSC` `0x9000`, `DISP_CC_MDSS_CORE_BCR` `0x8000`<br>• `DISP_CC_MDSS_AHB_CLK` CBCR `0x80b0` (RCG2 `0x8360`)<br>• `DPTX0_LINK_CLK` CBCR `0x804c`, `DPTX0_USB_ROUTER_LINK_INTF_CLK` `0x8050`, `DPTX0_LINK_INTF_CLK` `0x8054`, `DPTX0_CRYPTO_CLK` `0x8058`, `DPTX0_PIXEL0_CLK` `0x805c`, `DPTX0_PIXEL1_CLK` `0x8060`, `DPTX0_AUX_CLK` `0x8064`<br>• `DPTX0_LINK_CLK_SRC` RCG2 `0x81e8` (parent_map_8: `0=BI_TCXO, 1=DP0_PHY_PLL_LINK_CLK`), `LINK_DIV` `0x8200`<br>• `DPTX0_PIXEL0_CLK_SRC` RCG2 `0x8204` (`mnd_width=16`, parent_map_5: `0=BI_TCXO, 1=DP0_LINK, 2=DP0_VCO_DIV`), `PIXEL1_CLK_SRC` `0x821c`<br>• `DPTX0_AUX_CLK_SRC` RCG2 `0x8234` (parent_map_0: `0=BI_TCXO` 19.2 MHz). |
| **GCC (`0x00100000`) & TCSRCC (`0x0f204008`)** | `0x00100000` / `0x0f204008` | • `GCC_USB3_PHY_PRIM_BCR` `0x50000`, `GCC_USB3_DP_PHY_PRIM_BCR` `0x50008`, `GCC_USB3_PHY_GDSC` `0x50018`<br>• `GCC_USB3_PRIM_PHY_AUX_CLK` `0x39064`, `COM_AUX` `0x39068`, `PIPE` `0x3906c`, `GCC_DISP_HF_AXI_CLK` `0x27008`<br>• `TCSR_USB3_CLKREF_EN` `0x0f204008 + 0x3000 = 0x0f207008` (bit 0). |

---

## 2. Binary-Verified iPadOS `24B156` External Display Software Stack

Audited directly from:
- Donor kernelcache: `<LOCAL_INPUTS>/ipados-27.2.1-24B156/decompressed/kernelcache.im4p.decompressed` (SHA-256 `26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4`, 308 fileset entries).
- Active build profile: `<ELDEN_REPO>/drivers/prelink-upstream/profiles/os/ipados-27.2.1-24B156/profile.toml`.
- Live legacy framebuffer ABI & driver: `legacy-display-24B156.json`, `build-legacy-display-24b156.py`, `NativeLegacyDisplay.cpp`.
- Mounted iPadOS `24B156` rootfs: `<OS_ROOT_MOUNT>/` (`backboardd`, `SpringBoard`, `IOMobileFramebuffer.framework`, `QuartzCore.framework`, `FrontBoard.framework`).

### 2.1 Kernel Kext Inventory: Prelinked vs Donor-Only

| Bundle Identifier | Status in `24B156` | Size (Bytes) | Non-KPI Dependencies | Role & Verdict |
|---|---|---|---|---|
| `com.apple.iokit.IOMobileGraphicsFamily` | **ALREADY PRELINKED** | `336,232` | `AppleARMPlatform`, `AppleM2ScalerCSCDriver`, `AMFI`, `IOAVFamily`, `IOSurface` | Provides `IOMobileFramebufferLegacy` (`instance_size = 0x1de0`, vtable `0xfffffe00083836e8`), `IOMobileFramebufferUserClient` (dispatch table `0xfffffe000837f578`, `0x65` selectors), and `IOAVHandler`. **USE THIS.** |
| `com.apple.iokit.IOAVFamily` | **ALREADY PRELINKED** | `765,568` | `AppleARMPlatform`, `AppleAudioClockLibs`, `AppleIISController`, `IOAudio2Family`, `IOCECFamily`, `IOHDCPFamily`, `Libm` | Provides `IOAVController`, `IOAVService` (with EDID/CTA-861/DisplayID parser), `IOAVVideoInterface`, `IOAVAudioInterface`, `IOAVVideoTimingElement`, `IOAVVideoColorElement`. **USE THIS** (or directly bind `IOAVVideoTimingElement::withData` & `IOAVVideoColorElement::withCapabilities`). |
| `com.apple.iokit.IOHDCPFamily` | **ALREADY PRELINKED** | `94,811` | *(KPI-only)* | Provides `IOHDCP1TransmitterAuthSession`, `IOHDCP2DPTransmitterAuthSession`, `IOHDCPInterface`. Already prelinked for Phase 3 HDCP if ever needed. |
| `com.apple.iokit.IOCECFamily` | **ALREADY PRELINKED** | `18,014` | *(KPI-only)* | Provides `IOCECService` / `IOCECUserClient`. Already prelinked. |
| `com.apple.iokit.IOMobileGraphicsFamily-DCP` | Donor-only | `243,112` | `AppleDCP`, `RTBuddy`, `IOSlaveProcessor`, ... | **DO NOT PRELINK** — requires Apple Silicon DCP coprocessor firmware. |
| `com.apple.driver.AppleMobileDispH17G-DCP` | Donor-only | `465,169` | `AppleDCP`, `AppleSEPManager`, `RTBuddy`, `AppleDisplayManager`, ... | **DO NOT PRELINK** — matches `disp0/dispext0..1,t8142` via DCP mailbox. |
| `com.apple.iokit.IODisplayPortFamily` | Donor-only | `539,912` | `IOAVFamily`, `IOAccessoryManager`, `IOCECFamily`, `IOHDCPFamily`, `IOPortFamily` | **DO NOT PRELINK** — tied to Apple `IOAccessoryManager` / `IOPortFamily`. |
| `com.apple.driver.AppleDPTX` | Donor-only | `317,892` | `IODisplayPortFamily`, `IOAVFamily`, `IOHDCPFamily` | **DO NOT PRELINK** — drives Apple proprietary DPTX MMIO, not SM8750 MDSS DP0. |
| `com.apple.driver.AppleDisplayCrossbar` | Donor-only | `410,920` | `AppleTypeCPhy`, `IOThunderboltFamily`, `IOAccessoryManager`, `IOPortFamily` | **DO NOT PRELINK** — drives Apple ATC Type-C crossbar. |

**Key Conclusion:** **0 new donor kexts** are required for Phase 2 external display! `IOMobileGraphicsFamily`, `IOAVFamily`, `IOHDCPFamily`, and `IOCECFamily` are **all already prelinked** in our `24B156` kernelcache.

### 2.2 Exact `IOMobileFramebufferLegacy` External Display ABI (`24B156`)

From `legacy-display-24B156.json` (`__TEXT_EXEC` `0xfffffe000a2ca8d0..0xfffffe000a2edafc`, `vtable = 0xfffffe00083836e8`, `instance_size = 0x1de0`) and `IOMobileGraphicsFamily` `__TEXT` strings:

1. **Primary vs External Discrimination**:
   - `IOMobileFramebufferLegacy::isMainDisplay()` is **vtable slot 186** (`PAC diversity = discriminator("_ZN25IOMobileFramebufferLegacy20isMainDisplay_177863Ev")`).
   - Primary internal panel (`NativeLegacyDisplay` instance #0) returns `true`.
   - External DP display (`EldenDpDisplay : IOMobileFramebufferLegacy`, instance #1) returns **`false`**!
   - `IOMobileGraphicsFamily` explicitly supports multiple external display instances (`%s fId %u second_external %d powerstate %d fdisplaytype %d`, `allow ext disp off`, `return success for ext disp on`, `HPD = %d, DPLink = %d, TimingEnable = %d`).
2. **Dynamic Resolution, Refresh Rate & Hotplug Lifecycle**:
   - `getDisplayDimensions(uint32_t *w, uint32_t *h)` (**slot 261**) + `installBootDimensions(w, h)` (`this+7152`, `this+7156`): populated dynamically from the sink's parsed EDID preferred DTD (e.g., `1920x1080`, `2560x1440`, `3840x2160`).
   - `getRefreshAttributes(uint64_t *words, bool fixed)` (**slot 319**) + `setDisplayRefreshProperties()` (`0xfffffe000a2ea904`): publishes `IOMFBDisplayRefresh` with the monitor's exact VSync interval (e.g., 60 Hz = `(1<<32)/60`, or 120 Hz = `(1<<32)/120`).
   - `vsync_notify()` (`0xfffffe000a2e6730`): driven directly by **DPU `INTF_0` VSYNC IRQ** (`TOP0 INTR 0x0ae01014` **bit 25** = `INTF_0` VSYNC, **bit 24** = `INTF_0` underrun; shared MDSS GIC INTID 115), completely independent of internal DSI `INTF_1`/`INTF_2` (bits 27/29)!
   - `startHardware()` (**slot 305**), `applyStateRequest()` (**slot 375**, `0xfffffe000a2e6e38`), `eldenRequestDisplayPower()` (**slot 241**, `0xfffffe000a2e7024`): announce powered-on state when DP Mainlink is active and handle display sleep/wake cleanly.
   - **Hotplug (`hotPlug_notify`)**: `IOMobileFramebufferLegacy` / `IOMobileFramebufferAP` notifies `IOMobileFramebufferUserClient` clients via `hotPlug_notify(display, connected)` (1 on DP HPD plug + successful Link Training, 0 on HPD unplug). Because `NativeLegacyDisplay.cpp` already demonstrates publishing `DisplayAttributes`, `Transport`, `TimingElements` (`IOAVVideoTimingElement::withData`), `ColorElements` (`IOAVVideoColorElement::withCapabilities`), `IOMFBNumLayers = { MaxNumLayers = 1 }`, `IOMFBMaxSrcPixels`, `IOMFBScalingLimits`, and `IOMFBUUID` on the framebuffer service, Phase 2 can reuse the exact same pattern with `Transport = { Upstream = "DisplayPort", Downstream = "DisplayPort" }` and the real sink EDID timings!
   - **Alternative deeper integration via `IOAVHandler`**: `IOMobileGraphicsFamily` already embeds `IOAVHandler` (`IOAVHandler.cpp`), which binds an `IOMobileFramebufferLegacy` to an `IOAVVideoInterface` (`prepareLink`, `startLink`, `didStartLink`, `completeLink`, `willStopLink`, `stopLink`, `linkShutdown_gated`) and lets `IOAVService` parse raw EDID blocks into `TimingElements`/`ColorElements`. However, for initial Phase 2 bring-up, directly subclassing `IOMobileFramebufferLegacy` (a second `NativeLegacyDisplay`-style instance with `isMainDisplay() == false`, populated from our freestanding `EldenDpAux` EDID parser + `IOAVVideoTimingElement`/`IOAVVideoColorElement` properties) avoids reverse-engineering `IOAVVideoInterface`'s internal vtable and guarantees **zero new kexts**.

### 2.3 iPadOS `24B156` Userland Path (BackBoard → QuartzCore → FrontBoard / SpringBoard Stage Manager)

Verified against `<OS_ROOT_MOUNT>/` and `display/re-quartzcore/FINDINGS.md`:

```
SM8750P MDSS DP0 (0x0af54000) + QMP PHY (0x088e8000) + DPU INTF_0 (0x0ae35000)
        │  EDID + DP 1.4 Link Training + INTF_0 VSYNC IRQ (TOP0 bit 25)
        ▼
EldenDpDisplay : IOMobileFramebufferLegacy   (isMainDisplay() == false)
  • Registers in IORegistry with:
      DisplayAttributes, TimingElements, ColorElements, Transport="DisplayPort",
      IOMFBDisplayRefresh, IOMFBNumLayers={MaxNumLayers=1}, IOMFBSupportsICC=false
  • Fires hotPlug_notify(1) on connect / hotPlug_notify(0) on disconnect
        │
        ▼  IOKit matching + IOMobileFramebufferUserClient (IOMobileFramebuffer.framework v343.0.0)
backboardd (/usr/libexec/backboardd)
  • Mach services: com.apple.CARenderServer, com.apple.backboard.display.services
  • QuartzCore CARenderServer creates a second IOMFBDisplay (this[0x75bf]==1, non-primary)
  • BKDisplayController + BKDisplayCloneMirroringManager track display geometry & mirror state
        │
        ▼  CADisplay / FBSDisplayMonitor (FrontBoard.framework)
SpringBoard (System/Library/CoreServices/SpringBoard.app)
  • Receives FBSDisplayConfiguration for the external CADisplay
  • Defaults to Mirror mode (BKDisplayCloneMirroringManager) when no external keyboard/mouse
    is attached, OR enables **Stage Manager / Extended Desktop (Chamois)** automatically when
    pointer + keyboard are present (enabled by our USB-C Host OTG / Bluetooth HID stacks!)
```

### 2.4 Critical Pixel-Format & DPU 12.0 Zero-Copy Scanout Constraints (`24B156`)

From `re-quartzcore/FINDINGS.md` (`IOMFBDisplay::framebuffer_pixel_format()` at QuartzCore `0x18434cff4`) and `display/dpu-reference/REFERENCE.md`:

1. **Keep External Display SDR 8-bit `BGRA` in Phase 2 (Avoid `RGhA` FP16 Overhead)**:
   - QuartzCore forces `RGhA` (64-bit FP16) whenever `this[0x75bf] == 1` (external display) **AND** `external-HDR` (`SupportsPQEOTF = true`) is advertised, OR when `IsVirtualDevice` (`kern.hv_vmm_present != 0`) is true.
   - To guarantee QuartzCore renders directly into **32-bit `BGRA` (`0x42475241`)** — which DPU 12.0 scans out natively with **zero CPU/GPU conversion pass** — the external `IOMobileFramebufferLegacy` instance MUST publish:
     - `IOMFBSupportsICC = false`
     - `SupportsPQEOTF = false` (Phase 2 SDR; HDR10 / Display P3 10-bit `ARGB2101010` via DPU DX format `0x277ff` deferred to Phase 3)
     - `IOMFBCompressionSupport` and `IOMFBRGBMultiPlaneSupportKey` omitted/false
     - `IOMFBNumLayers = { MaxNumLayers = 1 }` (prevents `backboardd` from attempting `IOSurfaceAccelerator` multi-layer detach!)
2. **Independent DPU 12.0 Scanout Pipe for External 4K60**:
   - Internal panel (`1904×3040@120` dual-DSI) owns `CTL0`, `VIG0`+`VIG1`, `LM0`+`LM1`, `PP0`+`PP1`, `DSC0`, `INTF_1`+`INTF_2`.
   - External DP (`up to 3840×2160@60`) gets a **100% non-overlapping DPU 12.0 pipeline**:
     - **Control path**: `CTL1` (`0x0ae17000`, `INTF_ACTIVE = BIT(0)`, `INTF_MASTER = 0`).
     - **Source pipes**: `DMA0` (or `VIG2` for single-pipe up to 2560px wide, `VIG2`+`VIG3` dual-LM split for 3840px 4K60 if exceeding single LM width — SM8750 DPU 12.0 `max_mixer_width = 2560`, so **4K60 uses `LM2`+`LM3` + `PP2`+`PP3` + `MERGE_3D_1` → `INTF_0`**, while **1080p60 / 1440p60 uses single `VIG2` → `LM2` → `PP2` → `INTF_0`**!).
     - **Widebus / 4PPC**: `stock-elden.dts` enables `qcom,widebus-enable` and `qcom,4ppc-enable` on `mdss_dp0`; `MMSS_DP_INTF_CONFIG` (`DP_P0 + 0x14`) sets `DP_INTF_CONFIG_DATABUS_WIDEN` (`BIT(4)`).
     - **SMMU IOVA Window**: All external framebuffer IOSurfaces are mapped into a separate slice of the existing `apps_smmu` SID `0x800` identity/IOVA page table via `elden_dpu_map` (32-bit IOVA `< 4 GiB`), with per-display flip latches serialized on `CTL1_FLUSH` (`0x0ae17018`) and `INTF_0` VSYNC (`0x0ae01014` bit 25).

---

## 3. Phased Implementation Plan

| Phase | Scope | Status |
|---|---|---|
| **Phase 1 (This Deliverable)** | Hardware-verified register map (`EldenDpRegs.h`), freestanding QMP v8 Combo PHY DP bring-up (`EldenDpPhy.c`), MDSS DP AUX native DPCD + I2C-over-AUX E-DDC + pure-integer EDID 1.4 / CTA-861 parser (`EldenDpAux.c`), DP 1.4 CR+EQ Link Training with rate/lane fallback & zero-FP integer MSA/TU/MVID math (`EldenDpLink.c`), inert-by-default XNU/IOKit probe (`EldenDpProbe.cpp`), host ASan/UBSan test suite & `arm64e` Mach-O audit (`test_and_audit.py`). | **COMPLETE & HOST-VERIFIED** |
| **Phase 2A: Live ADSP Alt-Mode + FSA4480 + AUX/EDID** | Wire `EldenBattery24B156` `"PMIC_RTR_ADSP_APPS"` `USBC_PAN` (`owner 32780`, `USBC_NOTIFY_IND = 0x16`) + I2C5 `FSA4480 @ 0x43` SBU mux + RPMh `ldog3`/`ldod2`/`MMCX` + `DISP_CC` `DPTX0_*` clocks into `EldenDpProbe`. Verify live monitor EDID + DP 1.4 Link Training + `DP_P0` TPG checkered test pattern on real monitor! | Ready next |
| **Phase 2B: Second `IOMobileFramebufferLegacy` + DPU `INTF_0` Scanout** | Instantiate `EldenDpDisplay : IOMobileFramebufferLegacy` (`isMainDisplay() == false`), allocate `CTL1` + `VIG2`/`VIG3` + `LM2`/`LM3` + `PP2`/`PP3` → `INTF_0` (`0x0ae35000`), wire `INTF_0` VSYNC IRQ (bit 25) to `vsync_notify()`, fire `hotPlug_notify(1/0)`, and verify Mirror + Stage Manager 1080p60/1440p60/4K60 output on iPadOS `24B156`. | Ready after 2A |
| **Phase 3 (Optional): DP Audio, 10-bit Display P3 / HDR10, 120 Hz** | Enable `MMSS_DP_AUDIO_*` SDP / `IOAVAudioInterface`, 10 bpc `ARGB2101010` (`SRC_FORMAT=0x277ff`), VSC SDP colorimetry / HDR static metadata, and HBR3 4-lane 1440p120 / 4K60 10-bit. | Future |
