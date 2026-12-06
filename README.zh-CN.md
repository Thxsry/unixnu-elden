# UniXNU-Elden — 联想拯救者 Y700 四代（`TB322FC` / `SM8750P`）原生运行 iPadOS 27.2.1（`24B156`）

<p align="center">
  <strong>高通骁龙 8 至尊版（SM8750P）原生 ARM64e iPadOS 27.2.1 开源板级、驱动、图形栈与工具链仓库</strong>
</p>

<p align="center">
  <a href="README.md">English</a> | <strong>简体中文</strong>
</p>

<p align="center">
  <a href="#项目简介">项目简介</a> ·
  <a href="#硬件点亮与实测状态矩阵">硬件矩阵</a> ·
  <a href="#metal-gpu-家族与能力支持状态">Metal 家族</a> ·
  <a href="#系统架构与启动链">架构图</a> ·
  <a href="#核心技术亮点">技术亮点</a> ·
  <a href="#快速开始固件提取与构建">构建指南</a> ·
  <a href="#致谢">致谢</a> ·
  <a href="#许可证">许可证</a>
</p>

---

## 项目简介

**UniXNU-Elden** 是面向 **联想拯救者 Y700 四代（`TB322FC` / 代号 `elden` / 骁龙 8 至尊版 `SM8750P` / Pakala）** 原生引导并运行 **iPadOS 27.2.1（`24B156`，`arm64e` PAC，4 KiB 原生 XNU + 预链接 `MH_FILESET`）** 的**纯源码**开源仓库。

- **目标硬件平台**：联想拯救者 Y700 四代（`TB322FC`），SM8750P（2× Prime + 6× Performance Oryon 核心），16 GiB LPDDR5X，8.8 英寸 CSOT `1904×3040` 120 Hz 10-bit 双 DSI LCD，Adreno 830 GPU（Gen8），UFS 4.0 + microSD（SDHC2），高通 WCN7861 Wi-Fi 7 与蓝牙，双艾为 AW88461 立体声功放 + WCD9395 双模拟麦克风，双艾为 AW86937 X 轴线性马达，高通 Iris VPU35，Hexagon ADSP/SSC 传感器中枢，联咏 Novatek NT36536 TDDI 触控芯片。
- **当前里程碑（`R42` — Safari / TestUFO 120.0 FPS 满帧锁定、真 120 Hz 慢滑防掉帧、ABI 28 `BoImportSurface`、`Light120` 832 MHz 稳态锁频与 R41 合成器/Turnip Tile-Cull 管线）**：生产版本（`ram-r42-cand5-prod.img`，`87.24 MiB`，55-kext `+FairPlayIOKit`，`40/64` text-fixups，`s2idle-auto=0`，`elden-dp=0`）实机累计验证 **41,546 次 GPU 提交零 panic、零 GPU/SMMU/GMU 故障、零恢复、零等待超时**，整合 **Rounds 41–42** 核心成果——**（1）Safari / TestUFO 120.0 FPS 满帧与 ABI 28 `BoImportSurface`（`drivers/adreno830/`、`gpu-metal/adreno-metal/`、`gpu-metal/mesa-patches/turnip-r42-bo-import-surface-and-s4-diag.patch`）**：新增 KMD ABI 28 `BoImportSurface`（`selector=10`，严格任务能力校验 + RO/OOM 隔离队列 + 128 槽表面围栏预留 + 跨环 RAW/WAR/WAW 依赖跟踪）及 Metal/Turnip IOSurface 导入缓存与作用域提示快路径，彻底消除逐帧 IOSurface 重复导入抖动（`dImp=0`、`dSurf=0`），将 Safari 稳态 CPU 大幅压低（`WebKit.GPU` `262.1 ms/s` `-57%`、`backboardd` `139.8 ms/s` `-73%`、`kernel_task` `43.9 ms/s` `-74%`）；实机达成 **`120.0 FPS`（`5,194 / 5,194` = 100.0% `<= 10.5 ms`，`p50 = 8.33 ms`，`p95 = 8.41 ms`，`max = 8.65 ms`，TestUFO 亮绿 `READY* | 120 fps | 120 Hz`）**，GPU 耗时 `p50 = 1.50 ms / p95 = 1.53 ms / max = 1.80 ms`；`A830Dcvs` `Light120` 稳态锁定 `832 MHz / bus=6`（0 退出、0 冗余调频）；功耗方面，较早的 R42 cand3 构建测得 Safari 120 Hz 稳态 `9.71 W` → 均值 `8.40 W`，但最终 cand5 这一轮全程在充电（`chg=1`），cand5 功耗尚待重新实测；**（2）真 120 Hz 慢滑与 R41 合成器 / Turnip / Metal2Vulkan 管线（`xnu-patches/elden-24b156-r41-compositor-prime.patch`、`gpu-metal/adreno-metal/bridge/patches/0128..0132`、`gpu-metal/mesa-patches/turnip-r41-*.patch`）**：XNU 为非内核用户态 `FIXPRI/RT` 线程（`backboardd` `CARenderServer` 及传播的 Metal 工作线程）恢复 Prime 大核（`PSET_AMP_P`）调度偏好，同时保持 `kernel_task` 与息屏待机严格留在 E 核集群；合入 `metal2vulkan` `0128..0132`（Sync2 与 imageblock 边界外提、旋转读别名与屏障、standing fold 及通用裁剪快路径守卫）与 Turnip `turnip-r41-p4-tile-cull-load-store-pred.patch`（A830 非 FDM tile 剔除与 load/store 谓词化），实机慢滑帧节拍（滑动中帧间隔 `<= 10.5 ms`）达成 **设置 `481/483`（99.6%，`p95 = 8.62 ms`）** 与 **哔哩哔哩 `393/408`（96.3%，`p95 = 9.18 ms`，13 个间隔 `> 16.7 ms`）**；KMD Phase 3 自适应 `postHiBudget` 节拍已编入但默认关闭（`elden-a830-adapt=0`）；同一轮的已知短板：控制中心模糊 `134/217`（61.8%）、地图 3D 平移 `14/110`（12.7%，1050 MHz 满频仍受 GPU 限制），以及充电时出现二级温控降频；完整继承 **Rounds 33–40**（120 Hz 录屏 `104.2 FPS` + Iris 2 MiB 分块 SMMU DMA、`0.54–0.56 W` 冷静待机 / `-99.5%` IPI 风暴修复、守卫式 `s2idle`、相机 Metal GPU Compute ISP `0.896 ms/帧` + 点击对焦 ROI、内置相机 + 天气 + App Store `sapd`、8.5 V 双马达、55-kext `+FairPlayIOKit` + `SoftwareAES`、多 SKU 双 GPT + `EldenSlotAb`、`EldenGpuSuiteV29` 137/137、`329/329` 原生 GLIR 与 `< 96 MiB` 精简 `RELEASE`）。

## ⚠️ 合规声明与严格纯源码政策

**本仓库不包含任何专有二进制文件或闭源固件。**

- **不含任何 Apple 软件**：不包含 IPSW、`kernelcache`、`dyld_shared_cache`、OS/SystemOS/AppOS 镜像、Apple 系统框架/Mach-O 可执行文件，也不包含 APSL 原文 XNU 源码文件（`xnu-patches/` 仅包含统一差异 `.patch` 补丁）。
- **不含任何高通/联想/艾为/联咏私有固件**：不包含 `gen80000_*`、`aw882xx_acf.bin`、`novatek_ts_csot_3k_fw.bin`、`vpu35_4v.mbn`、`pack.bin`、厂商 UEFI PMIC DXE 二进制或预生成的 `EldenAdreno830MetalFirmware.h`。
- 构建可启动镜像前，**开发者必须自备官方 Apple iPadOS 27.2.1（`24B156`）IPSW，并从自己拥有的 Lenovo TB322FC 平板提取原厂固件**；构建脚本会在本地通过 [`manifests/firmware-hashes.json`](manifests/firmware-hashes.json) 对全部输入做 SHA-256 完整性校验。
- **设备端零提取只读加载**：WCN7861 Wi-Fi（`image/peach/*`）、WCN7861 蓝牙（`image/brh*`、`tmel_peach_20.elf`）和 Hexagon ADSP 固件在开机时自动探测当前活动 A/B 槽位，直接以**只读方式**从平板自身 UFS LUN 4 `modem_{a,b}` / `bluetooth_{a,b}` 分区读取（含非活动槽回退）。
- **刷机安全提示**：任何实验前请先完整备份原厂 `boot_a`、`vbmeta_a` 与 GPT 分区表，新编译镜像务必先通过无损 `fastboot boot ram.img`（内存启动）验证。

---

## 硬件点亮与实测状态矩阵

| 子系统 | 硬件 / 芯片 | 状态 | 实测成果与关键参数 |
| --- | --- | --- | --- |
| **显示与背光** | CSOT `1904×3040` 120 Hz LCD + AW99706 + 双 DSI | ✅ 已实测验证 | 原生 **1:1 `1904×3040 @2x`**（`952×1520 pt`，绕过 QSEED4，通过 `CA_FP16_MIN_HEADROOM` 保持 32-bit `BGRA8`，保留 10-bit P3 回退 `fb-half=2`），GPU Direct-Flip 零拷贝直扫（`elden-direct-flip=2`），**Round 38e 原生 iPadOS 录屏 GPU 克隆通路**（`colorRemapMode=0`/`remapMode=0` + `CA_DISABLE_DISPLAY_SCALING` + `isYCbCrDestWrapper` 去旋转），**可选 QSEED4 `2D_4X4 + dir_en`（`0x4011`、`dw=0xd9`，`LM0==LM1` 逐位 MISR CRC 验证零中缝偏移）**，**SM8750 硬件 DPU Auto-AVR（`120 ↔ 60 Hz`，`vsync_dt=16665 µs`、`ur=0`、零 DCS，1.5 s 触控静默与稳态视频防误降门控）**，DPU12 硬件 VBlank 中断，AW99706 背光实时调节 + `CoreBrightness` `SyncDBV=false` 唤醒修复 + 20 ms COR 瞬态故障复检（3/3 轮息屏/亮屏亮度精确恢复、零 `-1003` 错误、75,279 项主机模型验证），双 DSI 真息屏/亮屏（`0x28`/`0x10` ↔ `0x11`/`0x29`，`elden-dsi-sleep=2`）+ Round 23 显示 Level A 断电与 `mmcx.lvl` 共享仲裁 |
| **GPU 与图形栈** | 高通 Adreno 830（Gen8） | ✅ 已实测验证 | 全局 `supportsFamily:` 声明 **`Apple1`–`Apple5` 与 `Common1`–`Common3`**（按项接入 Apple6–9/Metal3 特性）/ Vulkan（Turnip）/ OpenGL ES（GLIR）/ MPSGraph；**`turnip-r35b-a830-errata-and-fixes.patch`（16/16 项上游 Mesa Gen8/A830 勘误与错误修复）** + `AdrenoMetal#76` IOSurface `useCount` 去重 + A830 KMD 空 `vm_`/`submit_` 防崩溃守卫 + **Round 38d `28 ms` 旋转壁纸节拍（`MercuryPosterExtension` 提交翻倍 `+17..+18`/次旋转，0 replay/overdue）**；`EldenGpuSuiteV29` **137 PASS / 0 FAIL / 0 TIMEOUT**（`329/329` 100% 原生 GLIR），**86.57%–86.81%** 14 场景 120 Hz 与哔哩哔哩 **`91.1% <=10.5 ms`**（R38c 滚动调频 708 横屏帧）/ **`94.5%–96.7%`** 120 Hz，L0 双环抢占 `100%`，IFPC（>92%）+ 完整 `GPU_CX` 断电（`elden-a830-pwr=11`）；完整差异审计见 [`docs/METAL-GAP-AUDIT-24B156.md`](docs/METAL-GAP-AUDIT-24B156.md) |
| **触控屏** | 联咏 Novatek NT36536 TDDI（SPI4 + GSI/SE-DMA） | ✅ 已实测验证 | 原生 `IOHIDEventService` 多点触控，固件 SHA-256 校验，双窗口 `>640 Hz` 中断风暴熔断 + **`thread_call` 异步 TDDI 唤醒（亮屏延迟 `-230 ms`）** + 无竞态休眠屏障（`errors=0`、`storms=0`） |
| **Wi-Fi 7** | 高通 WCN7861（`ath12k` / Peach PCIe） | ✅ 已实测验证 | SM8750P PCIe Gen3×2 + MHI + QRTR + 4K SMMU + `wpa_supplicant 2.12` + 原生 CoreWiFi 集成（`wifi=3`），**`Ath12kWifi` PR #9/#13（`61c3fac` WPA3-SAE + TKIP + passphrase）与 Open PR #14（单 skb 刷新、`IFF_ALLMULTI`、1536B 热点 IE）**，硬件 TX/RX CSUM 卸载、6 GHz + 5 GHz DFS、低时延 SRNG（`5.79–6.90 ms` ping、`354–392 Mbps` TX），直接只读加载 UFS LUN 4 `modem_a` 固件，WMI STA 省电 + PCIe0 L1/L1SS + 主线 `ath12k` WoWLAN / MHI `M3` |
| **音频输出与录音** | 双艾为 AW88461 功放 + WCD9395 双模拟麦克风 | ✅ 已实测验证 | 原生 CoreAudio `IOAudio2Device`（197/197 PAC 虚表审计通过），AudioReach SPF + SoundWire2 v2.1，精确 `+4800` 帧 ZeroTimeStamp 节拍，日间校准音量曲线（`-36..0 dB`，`elden-audio=3`），AMIC1+AMIC4 双麦录音（`24,000/24,000` 帧实测 `rerr=0`，原厂 `gain=12` / `+18 dB`，TX Macro `4 Hz` HPF 与 `SEC7`/`SWR_AMIC` 补齐、Round 22 空闲麦克风/SoundWire 休眠按需唤醒，`audiomxd` 零用户态补丁原生同时映射输出 `id=1` 与输入 `id=2`） |
| **全套传感器** | Hexagon ADSP/SSC FastRPC（6 轴 IMU、光感、霍尔、指南针、距离） | ✅ 已实测验证 | 6 路原生 `IOHIDEventService`（100 Hz 加速度计/陀螺仪、环境光 ALS、皮套霍尔、50 Hz `QMC6308` 指南针、门控 `mn78xxx` 距离传感器，`elden-sns=2`），219/219 PAC 虚表审计通过，**`locationd` 与 CoreMotion 零崩溃**（动态 100/200 Hz 采样率切换正常） |
| **双 X 轴线性马达** | 双艾为 AW86937 X 轴 LRA（左 `0x5A` / 右 `0x5B`） | ✅ 已实测验证 | 双通道 GENI I2C6 触觉引擎（**Round 38d：8.5 V 原厂升压上限 `PLAYCFG1=0x0f`、精确 170.2 Hz 谐振 146 B RAM 波形、双马达相位对齐 `arm`-then-`GO`、CONT `DRV2_LVL`/`TRACK_EN=1`/`D2S_GAIN=2`，RAM+CONT 零故障**，两步 STOP）+ 原生 **设置 → 声音与触感 UI**（`EldenHapticsSettings.dylib` + `EldenHapticsSpringBoard.m` + 本地回环 UDP `127.0.0.1:18081` 调度 + `kern.elden_haptics` + 12 种语义波形） |
| **硬件视频解码与编码** | 高通 Iris VPU35（`vpu35_4v.mbn`） | ✅ 已实测验证 | 零拷贝 H.264 & HEVC 硬件解码（`iris=2`，**退出提速 `-1,000 ms`**：`HEVC 91.9 ms`、`H.264 383.9 ms`、`0` 慢退出）与硬件编码（`EldenIrisEncHfi` + `EldenVideoToolboxPV` `'encs'..'einv'`、`VBR_CFR` + 按码率缩放 `QP_PACKED`）**全部实机通过**：**Round 38e 原生 iPadOS 录屏 53 秒竖屏 `1904×3040` HEVC 15 Mbps 硬编码（`encoded=1179`，L5.2/6.0 最高 `2304×4096`）+ 照片 App 零拷贝硬解回放（`480+` 帧）横竖屏逐像素清晰**，1080p H.264 **124.8 fps**（PSNR Y=59.4 dB）、1080p HEVC **141.2 fps**（PSNR Y=68.3 dB）、4K HEVC **33.0 fps**，码率与强制 IDR 跟踪 **2,446 → 9,626 kbps（`96.3%` 精度，5/5 IDR，0 固件报错）** |
| **存储与 microSD** | UFS 4.0 LUN 0 + SDHC2 microSD + `com.apple.filesystems.lifs` | ✅ UFS / 🟡 SD | UFS 4.0 校验只读 OS/SystemOS/AppOS + 持久化 APFS Data（`data-persist=2`、`data-fua=1`、**通用 `elden_data_store_qualified()`**、**6 路 bounce 缓冲 + 64 MiB `.vroot` 缓存 + 6 线程并行 `cs_native4k_prepare`**，冷启缩短 ~30 s 至 **`82.97–83.95 s`**，含 SM8750 UFS 4.0 Auto-Hibern8 + Round 26 **9/9 时钟门控 `off=0x1ff` / `on=0x1ff`**）；`EldenSdBlockDevice`（190/190 PAC，6/6 单测）+ 原生 `lifs` 已预链接（待实卡测试） |
| **按键、电池与功耗** | PMIC PON / 音量键 / GLINK 电池 / RTC 自动校准 / 待机低功耗 | ✅ 已实测验证 | 实体电源/音量±键（`elden-btns=2`，5 秒三键进 Fastboot），PMIC GLINK 双电芯遥测（`batt=3`，即时 `batt` CLI，正负过零死区 `gate=0`），**RTC 永久自动重锚**（`_PESetUTCTimeOfDay` 弱钩子，零 `assetsd.plist` 修改），分簇温控与 **R38c 120 Hz 滚动调频**（`cpugov=3`：修复 `act1_until` 优先级倒置、1500 ms 惯性滑动保持、`ncc0=3532 MHz` / `ncc1=3801 MHz`，启动峰值 **`70.4–73.7 °C`**，`0 tier=2`，`0` SCMI 报错），Round 20–26D 双轨功耗优化（`2.497 W` → **`0.248 W` / `47 mA @ 5.271 V`**，Oryon PSCI 1.1 `C4/CL5/SS3` + APSS RSC DRV-2 `SLEEP_TCS`/`WAKE_TCS` + ADSP SMP2P `sleepstate=0x1000` + 原厂 iPadOS 27 `IOPMrootDomain` S2Idle + WoWLAN/MHI `M3`） |
| **用户态、FairPlay 与脱机启动** | AppSync（`v37`）+ `SoftwareAES`（`0x899`/`0x89c`/`0x8a4`）+ `FairPlayIOKit` + `EldenBootV2` + 精简 `RELEASE` | ✅ DEV / 🟡 REL | **Round 37 生产交付（`ram-r37-prod.img`，`87.75 MiB`，SHA-256 `b172e5ec...`）**：**55-kext 预链接**（`+com.apple.driver.FairPlayIOKit`，`missing=0`、`stubbed=5`）、`SoftwareAES`（`drivers/software-aes/`，`a842930`，RAII 擦除、零 FP/SIMD、16 桶直方图与 `native_aes_format_diag`，2/2 ASan/UBSan 通过），支持 UID0 派生 `0x899`/`0x89c`/`0x8a4` 并拒绝 `0xbb8`/`0x8a1`；鉴权 **`GET /fairplay`** 实机验证 **`0x899=1, 0x89c=2, 0x8a4=3, 0xbb8=2`**（0 panic / 0 GPU fault / 0 replay / 2 轮息屏亮屏）；`launchd-hw-policy`（`disabled=3`）、ADT `/chosen/vmm-hide`、`XnuPrelink#8`（78/78 单测）、`33/64` text-fixups、`--no-wallpaper-png` 原厂 HEIC 壁纸、原生 ADT 机型名、令牌加固 `unixnu-appinstd`（`v37`）、XNU `MNT_UNION` `/` fsid 统一、3 标签页 `EldenBootV2`、UEFI v2（`timeout = 2`）、`< 96 MiB` `RELEASE` |
| **蓝牙** | 高通 WCN7861（GENI UART14 8 Mbps + H4/TLV + `bluetoothd`） | ✅ 已实测验证 | Phase 1 `stage=16` Peach 2.0 + Phase 2 `com.apple.uart.sk.bluetooth` 内核桥接（`BtBridge.c` 合入 **`QcaBluetooth#6` BLE 5.x `0x0086fa7f` LE 事件掩码**）+ IBS UART 休眠 + `elden-bluetool` XPC 垫片 + 20 条 24B156 `bluetoothd` text-fixups（`drivers/bluetooth-p2/`）**已实机通过**（`ELDEN-BT-P2: READY`、`kern.elden_bt_bootstrap` 通过、控制中心开关与设置蓝牙实机发现/配对） |
| **USB-C Host OTG (`xHCI`)** | SM8750P DWC3 + GPIO 29 多路复用 + `PTN3222DUK` + `AppleUSBXHCI` | 🟡 P1+P2 已审计 | Phase 1（`drivers/usbc-host/`，9,822 断言）+ Phase 2（`drivers/usbc-host-p2/`）：原生 `EldenUsbXhciDevice : AppleUSBXHCI`（**323/323** PAC 虚表槽位校验）、Type-C GLINK UCSI 角色/正反插仲裁、APPS SMMU CB3 1:1 DMA、`0001-usb-host-kernel-exports.patch`（`--fuzz=0`）、`RELEASE` 隔离预链（`closure=55` 含 `FairPlayIOKit` + `lifs`，`missing=0, stubbed=5`），449/449 ASan/UBSan 断言 |
| **USB-C DP Alt-Mode** | SM8750P QMP v8 Combo PHY + MDSS DP0 + `FSA4480` | 🟡 Phase 1 已审计 | 纯 C11 QMP v8 Combo PHY + MDSS DP0 AUX/E-DDC EDID/CTA-861 解析 + DP 1.4 CR/EQ 链路训练 + 纯整数 MSA/TU（`drivers/dp-altmode/`，7,131 条 ASan/UBSan 断言，`16 B __DATA_rw`，0 ctors/FP）+ 免新增 kext 双 `IOMobileFramebufferLegacy` / DPU `INTF_0` Phase 2 架构蓝图（`DP-24B156-ARCHITECTURE.md`） |
| **前后双摄** | `WL2868C` + `CCI0/1` + `CSIPHY` v2.4.0 + `CSID-980`/`IFE` RDI + `S5KJNS`/`GC08A8` | ✅ 实机 RDI + P3 CMIO | **Round 38b 实机验证 3 槽 4 KiB 严格 SMMU 隔离 DMA 池 + P3 CMIO（`drivers/camera-p2/`、`drivers/camera-p3/`）：** SM8750 `CSIPHY3/4` v2.4.0 + `CSID-980` + `VFE-gen4` RDI DMA（underrun AUP 影子槽回收）+ **3 槽 4 KiB 严格 SMMU 隔离 DMA 池（`0x10000000` / `0x12000000` / `0x14000000`，每槽 17 MiB 保护空洞，零 `vm_page_find_contiguous` 分配）**，后置 `S5KJNS`（`position=1`）与前置 `GC08A8`（`position=2`）AVFoundation 独立 uniqueID 经 `rear -> front -> rear` + 2 轮息屏亮屏实测通过（`0.59s–0.75s`、`underruns=0`、`pool_allocs=3`，含 `elden_disp_mm0_set` `weak_import` 与 `TITAN_TOP`/`HF_AXI`/`SF_AXI` 完整下电拆解） |

更详细的寄存器地址、boot-args 与 `/chosen` 属性说明请参见 [`docs/HARDWARE-MATRIX.md`](docs/HARDWARE-MATRIX.md)。

---

## Metal GPU 家族与能力支持状态

`NativeAdrenoMetal`（`gpu-metal/adreno-metal/bridge/NativeMetalObjects.rs` 中的 `TARGET_FAMILIES`）坚持如实声明全局支持的 GPU 家族，同时按项开放 Turnip 与 `metal2vulkan` 已实现的更高家族能力：

| Metal 家族 / 能力层级 | `supportsFamily:` 状态 | 说明与实测证据 |
| --- | --- | --- |
| **`Apple1`、`Apple2`、`Apple3`** | ✅ 全局声明 | 完整 TBDR 可编程混合（`[[color(n)]]`）、ICB、Heap、`MTLEvent`/`MTLSharedEvent`、ASTC LDR、ETC2/EAC、YCbCr |
| **`Apple4`、`Apple5`** | ✅ 全局声明 | 协同 Compute Imageblock（iPadOS 27 Liquid Glass 渲染 Pass 减少 53%）、Stitched Functions、Pull-Model 插值、Query Texture LOD；`supportsTileShaders` 默认 `NO`（需 `metal-tile=1` 开启）以避免昂贵的 Pass 拆分拷贝 |
| **`Common1`、`Common2`、`Common3`** | ✅ 全局声明 | 跨家族限额与能力位已验证（`EldenGpuSuiteV29` `137/137`、`web/webgpu-native` **PASS**） |
| **部分 `Apple6`–`Apple9` / `Metal3` 单项能力** | ✅ 按项接入 | `ArgumentBuffersTier2`（`maxArgumentBufferSamplerCount = 65535`）、`supportsBCTextureCompression`（BC1–7）、`supports32BitMSAA`、`supports32BitFloatFiltering`、`supportsDynamicLibraries`、`supportsFunctionPointers`、`MTLRasterizationRateMap`、`supportsSIMDGroup`、`maxFramebufferStorageBits = 512`、ASTC HDR |
| **全局 `Apple6`–`Apple9`、`Metal3`、`Metal4`** | ❌ 暂未全局声明 | 受限于尚未实现的 `MTLResidencySet`、`MTLIOCommandQueue`、`MTLCounterSampleBuffer`、硬件光追 `MTLAccelerationStructure` 管线、通用片元 Raster Order Groups（`VK_EXT_fragment_shader_interlock`）与 `MTL4*` API（详见 [`docs/METAL-GAP-AUDIT-24B156.md`](docs/METAL-GAP-AUDIT-24B156.md)） |

---

## 系统架构与启动链

```text
原厂高通 ABL (boot_a / fastboot boot)
  └─▶ BootShim + SILICIUM_UEFI-release-v2 (EDK2 / Project Mu / PakalaPkg)
        ├─▶ EldenPayloadDxe（挂载内嵌 FAT32 载荷，无需 Android ramdisk）
        ├─▶ UniXNU 启动菜单（2 秒倒计时，防卡键保护，内置原生 "Reboot to Fastboot" 选项）
        └─▶ DarwinBoot（校验 Mach-O、ADT、TrustCache 并退出 BootServices）
              └─▶ 4 KiB ARM64e XNU 内核 + 预链接 24B156 MH_FILESET（55 个原厂 kext：USB-Host + lifs + FairPlayIOKit）
                    ├─▶ ShengUfs (UFS 4.0 LUN 0, AH8 + 64 MiB .vroot) -> 校验只读 OS / SystemOS / AppOS + APFS Data
                    ├─▶ Adreno 830 内核 + Metal2Vulkan (Apple1..5 + GLIR) + Mesa Turnip（120 Hz P3 直扫）
                    ├─▶ NT36536 TDDI 触控（SPI4 SE-DMA + 异步唤醒 + 双 DSI 休眠唤醒）与 PMIC 实体按键（三键 Fastboot）
                    ├─▶ WCN7861 Wi-Fi 7（PCIe/MHI/ath12k L1SS + CoreWiFi）与蓝牙（UART14 IBS，LUN 4 只读固件）
                    ├─▶ AudioReach + 双 AW88461 扬声器 + WCD9395 双麦（CoreAudio IOAudio2Device）
                    ├─▶ Hexagon ADSP/SSC FastRPC（6 路 IOHIDEventService 传感器）+ 双 AW86937 马达
                    ├─▶ 高通 Iris VPU35 硬编硬解 + 前后双摄 RDI + SDHC2 microSD / LIFS
                    └─▶ AppSync 动态 TrustCache + 默认仅回环 appinstd + EldenBootV2.app
```

---

## 核心技术亮点

1. **零白名单 Adreno 830 全栈图形加速**：按进程 4K Stage-1 SMMU TTBR0 隔离、硬件 I/O 一致性、快升频 DCVS、防共振低优先级 GPU 限流、全局 `Apple1`–`Apple5` + 协同 Compute Imageblock（iPadOS 27 Liquid Glass 渲染 Pass 减少 53%）、`329/329`（100%）原生 GLIR OpenGL ES 转译，以及 Adreno IFPC + 完整 `GPU_CX` 断电折叠。
2. **息屏待机深度省电工程（`2.497 W` → `0.248 W`，-90.1%）**：覆盖 GPU `GPU_CX` 断电、Wi-Fi WMI STA PS + PCIe0 L1SS/MHI M2 + 主线 `ath12k` WoWLAN / `mac80211` PM / MHI `M3`、UFS 4.0 Auto-Hibern8、音频空闲休眠 + 蓝牙 IBS、显示 Level A 断电与 `mmcx.lvl` 共享仲裁、SM8750 Oryon PSCI 1.1 分层休眠（`C4/CL5/SS3`）、APSS RSC DRV-2 `SLEEP_TCS`/`WAKE_TCS` 与原厂 iPadOS 27 `IOPMrootDomain` S2Idle 系统休眠（`47 mA @ 5.271 V`，`spikes_total=0 @ 625 µs`）。
3. **双 DSI 与异步 TDDI 触控电源管理**：`EldenLcd24B156` 与 `EldenTouchProbe` 在 `DSI 0x28/0x10` ↔ `0x11/0x29` 期间严格同步——息屏前屏蔽 GPIO 162 中断并安全停靠，亮屏时先恢复显示与背光、后台经 SE-DMA 异步重传 SHA-256 校验固件（亮屏延迟 `-230 ms`，`errors=0`、`storms=0`）。
4. **原生 CoreAudio 全双工音频（扬声器 + 双麦克风）**：精确 `+4800` 帧 ZeroTimeStamp 节拍完全契合 `HALS_IORawClock::Update`，I2C9 双 AW88461 功放 + AudioReach 播放通路，配合 SoundWire2 v2.1 WCD9395 AMIC1+AMIC4 + AudioReach 录音通路，`audiomxd` 无需任何用户态补丁即可原生同时打开输出 `id=1` 与输入 `id=2`。
5. **三重脱机返回 Fastboot 安全兜底**：
   - **桌面一键 App（`apps/EldenBootV2/`）**：纯 POSIX 本地回环 `127.0.0.1:8080`（飞行模式/断网可用）调用安全加固版 `unixnu-appinstd` → root 专属 `kern.elden_reboot_action` sysctl → 先执行 APFS 同步卸载 `reboot_kernel()`，再经 PSCI `SYSTEM_RESET2` 写入 bootloader cookie 重启至 Fastboot。
   - **硬件组合键兜底**：`EldenButtonsProbe` 支持连续长按 `电源 + 音量+ + 音量-` 5 秒直接触发 APFS 同步重启至 Fastboot。
   - **UEFI 菜单兜底**：开机 2 秒防卡键 UniXNU 菜单内置 `"Reboot to Fastboot"` 原生动作（`uefi/patches/`）。

---

## 仓库目录结构

| 路径 | 内容说明 |
| --- | --- |
| [`xnu-patches/`](xnu-patches/) | 精简后的 124 个活跃 `arm64e-console-series` XNU 补丁 + 2 个脱机 `release/` 补丁（仅统一差异，不含任何苹果源码文件） |
| [`drivers/`](drivers/) | 原生内核驱动：`adreno830`、`armcpu`、`audio`、`backlight-lcd`、`battery`、`bluetooth`、`bluetooth-p2`、`buttons`、`camera`、`camera-p2`、`camera-p3`、`dp-altmode`、`haptics`、`haptics-p2`、`iris-vpu`、`sdcard`、`sensors`、`software-aes`、`touch`、`ufs`、`usb`、`usbc-host`、`usbc-host-p2`、`wifi` |
| [`kits/`](kits/) | `XnuPrelink/` — `MH_FILESET` 预链接器、PR #8 符号内部偏移 `addend` 支持及 78 项回归单元测试 |
| [`gpu-metal/`](gpu-metal/) | `adreno-metal/` 生产 v1 增量源码 + 66 个 `metal2vulkan` 补丁 `0065..0132`、`adreno-metal-v2/` Runtime v2 预演（`KERN_DENIED 53` 修复、V2 3 槽直扫、竖屏原型）、`native-metal-a830/` Phase 1（`99a4e14`，7/7 全绿）、`mesa-patches/`（57 个 Turnip Darwin 补丁，含 R35b 16/16 A830 勘误、R41 tile-cull/load-store 谓词化与 R42 ABI 28 `BoImportSurface`）与 `patches/0001-metal-client-persistent-cache-and-threads.patch` |
| [`uefi/`](uefi/) | `EldenPayloadDxe`、`EldenPayloadLoader`、`EldenRamDiskDxe`、`EldenUfsStage2`、UEFI `"Reboot to Fastboot"` 与防卡键补丁及纯文本覆盖层 |
| [`apps/`](apps/) | `EldenBoot` / `EldenBootV2`（3 标签页原生 UIKit 启动/马达/硬件状态工具）、`EldenGpuSuiteV29`（Iris VPU35 硬编与 v29–v32 硬件测试源码）与 `AppSync`（`unixnu-appinst`、`unixnu-appinstd` 与回环/安全构建脚本） |
| [`soc/sm8750/`](soc/sm8750/) & [`dts/`](dts/) | SM8750P SoC 头文件、RPMh/CmdDB/SMMU/GPU 功耗辅助模块与 TB322FC 设备树 |
| [`configs/`](configs/) | 脱敏后的 `elden-ufs_ipados27_display_defconfig` 与脱机 `unixnu.toml.release.example`（`timeout = 2`） |
| [`manifests/`](manifests/) | `firmware-hashes.json` — 全部必需 Apple IPSW 与 TB322FC 厂商固件的精确字节数与 SHA-256 清单 |
| [`tools/`](tools/) | `extract-vendor-fw.py`、`gen-firmware-headers.py`、`calc_sku_layout.py`、`daily_driver_audit.py`、`ci-audit.py`、`build-release.sh`、`pack_elden_system_gpu.py` 与主机控制/抓图工具 |
| [`docs/`](docs/) | `PROVISIONING-GUIDE.md`、`BUILD-GUIDE.md`、`HARDWARE-MATRIX.md`、`ARCHITECTURE.md`、`METAL-GAP-AUDIT-24B156.md` 与 `ICONSERVICESAGENT-AUDIT-24B156.md` |
| [`LICENSES/`](LICENSES/) | 完整 SPDX 许可证全文、`APSL-2.0-BOUNDARY.md` 与 `SUBSYSTEM-LICENSES.md` 分目录许可证溯源矩阵 |

---

## 快速开始：固件提取与构建

1. **复制并填写本地配置模板**（`local.toml` 已被 `.gitignore` 忽略）：
   ```bash
   cp local.toml.example local.toml
   # 填写本地 UniXNU 仓库路径、官方 24B156 IPSW 路径、固件目录以及你自己的 APFS Data 分区 UUID
   ```

2. **从你自己的 TB322FC 平板提取并校验原厂固件**：
   ```bash
   # 查看只读 adb 提取命令
   python3 tools/extract-vendor-fw.py --print-commands

   # 从本地固件转储目录校验并整理到 ./local-inputs/firmware
   python3 tools/extract-vendor-fw.py --dump-dir /path/to/your/tb322fc-dump --out-dir ./local-inputs/firmware
   ```

3. **在本地生成构建期固件头文件**（自动对照 `manifests/firmware-hashes.json` 校验 SHA-256）：
   ```bash
   export ELDEN_FW_DIR="$PWD/local-inputs/firmware"
   python3 tools/gen-firmware-headers.py      --fw-dir "$ELDEN_FW_DIR"      --out drivers/adreno830/EldenAdreno830MetalFirmware.h      --check-vendor
   ```

4. **提交或发布前运行仓库脱敏与安全自检**：
   ```bash
   python3 tools/ci-audit.py
   ```

5. **多 SKU 部署、编译与无损内存启动测试**：多 SKU（12/16 GB 内存、256 GB/512 GB/1 TB UFS）备份、布局计算（`tools/calc_sku_layout.py`）与回滚步骤请参阅 [`docs/PROVISIONING-GUIDE.md`](docs/PROVISIONING-GUIDE.md)，构建与打包请参阅 [`docs/BUILD-GUIDE.md`](docs/BUILD-GUIDE.md)；先执行 `tools/build-release.sh --dry-run` 预检，务必优先使用 `fastboot boot ram.img` 验证，并可通过 `tools/daily_driver_audit.py` 运行 14 大类日常可用性体检。

---

## 致谢

本项目站在众多卓越开源项目、工程师与逆向社区的肩膀之上，在此向所有上游项目与贡献者致以最诚挚的感谢：

- **[UniXNU](https://github.com/UniXNU) / DarwinBoot / [TAY0123/UNIXNU_elden](https://github.com/TAY0123/UNIXNU_elden)** — 提供核心 4 KiB ARM64e XNU 引导架构、`XnuPrelink` `MH_FILESET` 预链接器、`DarwinBoot` UEFI 加载器、`ShengUfs` 存储架构、`AdrenoMetal` / `NativeBridgeMetalFrontend` 图形桥接框架、`PaganiBt` 以及早期 Elden 板级适配基础。
- **[Project Silicium](https://github.com/Project-Silicium) / `mu_wide_platforms` / [Project Mu](https://microsoft.github.io/mu/) / [TianoCore EDK2](https://github.com/tianocore/edk2)** — 提供高通骁龙 / Pakala（`SM8750`）UEFI 固件底层框架（`SILICIUM_UEFI`）。
- **[Mesa3D](https://mesa3d.org/) / Freedreno 与 Turnip 贡献者** — 提供高通 Adreno 8xx（`Gen8` / Adreno 830）开源 Vulkan 驱动。
- **`metal2vulkan` 与着色器编译生态** — 提供 Metal 到 Vulkan 的核心转译管线，支撑 Adreno 上的 Metal、OpenGL ES（GLIR）与 MPSGraph 运行。
- **[Asahi Linux (`m1n1`)](https://github.com/AsahiLinux/m1n1)** — 提供早期轮询式 DWC3 USB CDC 串口控制台实现（`MIT`，许可文件保留在 `xnu-patches/elden-24b156-usb-console.LICENSE.m1n1` 与 `drivers/usb/LICENSE.m1n1`）。
- **[Linux Kernel](https://kernel.org/) 与高通开源维护者** — 提供 `ath12k` / `mac80211` / `mhi` / `qrtr`（WCN7861 Wi-Fi 7）、`drivers/media/platform/qcom/iris`（VPU35 HFIv2）、`drivers/bluetooth/btqca.c`（WCN7861 蓝牙）、`drivers/gpu/drm/msm`（Adreno 830 / GMU / DPU12 / DSI）、`sound/soc/qcom`（AudioReach / WCD9395 / SoundWire）、`Awinic`（`aw88461` / `aw86937` / `aw99706`）和 `Novatek`（`NT36536`）的硬件文档与驱动参考。
- **Armada TB322FC / 拯救者 Y700 四代开源社区（`GEEKiDoS`、`h0cheung` 及各位贡献者）** — 提供 TB322FC 设备树、板级适配及 WCN7861 外设初始化等关键参考。
- **[`hexagonrpc`](https://github.com/Linux-for-Qualcomm-Mobile/hexagonrpc) 与 PostmarketOS / Qualcomm Linux Mobile 社区** — 提供 Hexagon ADSP FastRPC 与 SSC 传感器注册表协议参考。
- **`wpa_supplicant`（Jouni Malinen / hostap）**、**`ldid`（Saurik / Procursus）**、**`libplist`（libimobiledevice）** 与 **OpenSSL** — 提供用户态 Wi-Fi 认证与本地代码签名工具链基础。
- **Apple Open Source（XNU / APSL-2.0）** — 开源 Darwin XNU 内核。

---

## 许可证

本仓库顶层代码、构建工具、文档与原创 Elden 板级/驱动代码采用 **BSD-2-Clause-Patent** 许可证（见 [`LICENSE`](LICENSE)）。各独立子系统保留其各自的上游 SPDX 许可证（`MIT`、`GPL-2.0-only`、`GPL-3.0-only`、`GPL-3.0-or-later`、`LGPL-3.0-or-later`，以及 `xnu-patches/` 中针对 XNU 统一差异补丁的 `APSL-2.0` 边界）。

完整的分目录许可证与代码溯源清单请参见 [`LICENSES/SUBSYSTEM-LICENSES.md`](LICENSES/SUBSYSTEM-LICENSES.md) 与 [`LICENSES/APSL-2.0-BOUNDARY.md`](LICENSES/APSL-2.0-BOUNDARY.md)。
