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
- **当前里程碑（`DEV v32` + Round 33 攻坚：全局 120 Hz 旋转 Standing/屏障/CPU 保底、Wi-Fi 7 低时延满速与第三方 App 哔哩哔哩 96% 120 Hz 实机认证）**：已在 `24B156` 原生 **1:1 `1904×3040 @2x`（`952×1520 pt`、绕过 QSEED4、零拷贝 DirectFlip、32-bit `BGRA8`）** 下达成 **86.57%–86.81% 14 场景全局 120 Hz 交互流畅度**（R33b `1,534/1,767 = 86.81%`、R33c `1,489/1,720 = 86.57%`，其中 `page-prev` **`100.0%`（`86/86`，`drop=0`）**、`app-scroll-up` **`100.0%`（`179/179`，`drop=0`）**、`page-prev-2` **`98.8%`**、`app-scroll-down` **`97.5%`**、`notification-close` **`93.4%`**、`control-center-open` **`88.6%`**、`wp_settings_open` **`100.0%`（`119.7 fps`）**、`wp_gallery_scroll_dn1` **`92.3%`（`111.5 fps`）**，且**第三方应用哔哩哔哩首页冷/热滚动达 `94.5%–96.7%` 120 Hz**，较基线 `76.2%–84.6%` 跃升 +15%），核心来自 **Round 33 全链路延迟与吞吐优化**：（1）**`metal2vulkan` `0116` + `0117` + `NativeMetalObjects.rs` + Turnip `tu_cmd_buffer.cc` Fix #3C**：仅合成进程启用 `ContainmentPolicy::UnsafeOff`、`ExternalGuarded` 旋转扫描输出豁免 `reaches_unnamed`/`waitForEvent`/`waitForFence`（`clear_unguarded()`）与尾部信号批次失效 + 折叠编码器纯图像屏障精简 + `TU_ACCESS_CCHE_READ` 精确门控（消除控制中心/应用切换多余 `CP_CCHE_INVALIDATE` 与 `RotateImageLoad`，零画面伪影）；（2）**XNU `cpugov` 活跃翻页亮屏保底（`elden-24b156-r31-fluidity-power.patch`）与 A830 触控/动画期 RB0 保护**：杜绝滚动中 Prime 核掉回 `1,017 MHz`，同时完整保留静态 `768 MHz` 与息屏低功耗；（3）**WCN7861 Wi-Fi 7 数据面与低延迟专项调优**：硬件 TX/RX 校验和卸载（`0001`/`0002`）、6 GHz + 5 GHz DFS、真实 `WCN7861`/`11ax`/`11be` PHY 模式、`HAL_SRNG_INT_TIMER_THRESHOLD_RX=100µs`/`TX=250µs`、亮屏 `ps=0/100ms`（严格保留息屏 `ps=1/100ms` + `floor=2->1` 待机）、`60 s` 亮屏空闲退让 → **250 ms 空闲唤醒 ping 由 `352.8 ms` 降至 `6.23–6.90 ms`（最大 `9.15 ms`，0% 丢包），10 ms 活跃 ping 由 `16.41 ms`（最大 `140.6 ms`）降至 `5.79 ms`（最大 `7.96 ms`），局域网 TX 峰值 `354–392 Mbps`，`rx_err=0 tx_ref=0 nobuf=0 stalls=0`**；叠加 **Round 32L 一次性根治 10 项用户体感与全量日志审计问题**：（1）**P0 触控（`76.7 万–211 万`次 `-71` 通信错误 + `839 Hz` 中断风暴）**：`EldenTouchProbe.cpp` 双窗口 `>640 Hz` 风暴熔断与协议退避恢复 → **`errors=0 (last 0 rec=0), storms=0, svc ok=1661 fail=0`**；（2）**P0 GPU 双环（`233 ms` RB1 周期震荡）**：单滞回 + 硬件 Always-On GPU 时间戳 + `120 ms` `orient_active`/`touch_protect` 节流 + `14.0/15.5 ms` `isSuperHeavyLocked()` 标定 → **`submits=17777, retired=17780, preempt 2419/2419 (100.0%), wait-timeouts=0, faults=0, recoveries=0`**；（3）**P1 显示长尾（`94.836 ms` `slow_latch`）**：`NativeLegacyDisplay.cpp` `CTL_FLUSH` 串行化 + `150 ms` 驻留 + `<2800` 扫描线守卫 → `14,081` 次翻页 **`latch-max-us=8369`（`8.37 ms`）**、`ELDEN-ROT-DISP=0`；（4）**P1 Pipeline 缓存（`866` 次 Miss + `46,657` 文件启动遍历）**：免遍历快路径 → **`V cache hit842 miss0 wr0`（`100.0%`）**；（5）**P2 `SpringBoard` 冷启 `BLS` 看门狗重启 + AW99706 物理背光失效**：`build_appsync_24b156.py` 编入 `BacklightMode.m` + `EldenDisplayCompat.m` 与 ABI 断言 → **`SB-EXIT=0`，`3,071` 次实时 `ELDEN_LCD setProperties`**；（6）**P1 `1,828 ms` 壁纸同步等待与 `backboardd` `RM sys auto`**：Turnip `tu-bo-reaper` 异步 BO 回收（`turnip-r32l-async-bo-reap.patch`）+ `tu_autotune` Tiled GMEM + 仅 `>=4 Mpx` 重载 CB 拆分 + `96/48 MiB` 客户端 BO 缓存（`turnip-r32l-gmem-and-bo-cache.patch`）+ A830 **256 MiB 连续 WB 一致性 BO 池**（`pooled=1217, peak=255`）→ **`RM gmem 136,038`（`98.7%` GMEM）、`lazy backed=0`**；（7）**设置→墙纸反复重载与加载失败**：`EldenWallpaperGallery.h` 串行 descriptor→fetch + `EldenVideoToolboxPV.cpp` `'ests'` `-12782` + 4 解码线程 → 3/3 次秒开零失败；（8）**壁纸设置 Liquid Glass 时钟字体粗细滑块不跟手**：`0115-v33-r32l-clock-clear-and-pool.patch`（`memory.rs` `88 MiB / 2 blocks`、`recycle.rs` `most(0)` 根除 13× 内存碎片、`texture.rs`/`render.rs`/`submit.rs` 跳过全部 5 个 Pass 的冗余 `FirstMove` 清屏）+ `MTLDispatchTypeConcurrent` / `memoryBarrierWithScope:` → **`71.5–74.2 FPS`、`<=20 ms = 91.9%`、`max = 24.8 ms`**（追平透明度滑块 `24.9 ms`）；（9）**锁屏旋转时钟缩放仅 2–3 帧跳变 → 连贯动画**：**`21` 帧连续 Liquid Glass 缩放旋转（`38.0 FPS / max 76.8 ms`）**且彻底消除 `150 ms` 限频；叠加 R32K **壁纸设置/图库/全屏自定编辑器流畅度优化**（`wp_settings_open` `100.0% <=12.5 ms`、`wp_gallery_scroll_dn1` `maxAll` `-87.3%`、`wp_carousel_next1` `-91.2%`、`RM other` `-99.9%`、`N no-copy remapped=0`、`0` 内存 `EXC_RESOURCE`）及 R32J **锁屏/主屏四向壁纸 100% 锁步旋转**（免沙盒 `0x41476ffe` `EldenMetalFlags`、跨环 `RB1 → RB0` 原子同步握手、`ROT_DIAG=1` 微秒诊断与 `tools/elden-capture-rotdiag.py`），核心归功于 **Adreno 830 Level-0 双环硬件抢占（`A830Preempt`，`2,419/2,419` 切换 `100.0%`，`drop0=0, drop1=0, to=0, faults=0, recoveries=0`）**、**`0111`–`0113` `m60` 旋转扫描输出帧内读取重定向**（`end_touches` 削减 **99.85%** `8,156 → 12–19`，`11,817–12,493` 次旋转读取重定向，旋转回拷像素量削减 **2.33–2.65×** 至严格 `1.000×` 整屏/帧，最大提交延迟骤降 **40×** `3,040 ms → 75 ms`）、**后台 `PrimeShaders` 静默退让（手势期间 CPU `2,651 ms → 0 ms`）**、**Turnip A830 `PixelFormatView` UBWC（`TU_MUTABLE_UBWC`）+ 224/96 MiB `TUC` BO 缓存 + `0109`–`0110` 补丁 + 零白名单物理自适应调度与 `1050 MHz / bus=7` 低温触控瞬时升频**、**AppSync 4096 槽 CDHash 哈希表**（完整保留 52 个预装 Apple 应用的 `CS_PLATFORM_BINARY`）、**SM8750 硬件 DPU Auto-AVR（`120 ↔ 60 Hz`，`vsync_dt=16665 µs`、`ur=0`、动画期防误降 60 Hz）**、**全链路零报错启动卫生**（`panic=0`、`apfs_trim_to_prev_fsize=0`、`AppleImage4: slot[d1ma]=0`、`WebKit W+X=0`、`EncoderOpen=0`、`ufs_timeout=0`）、**APFS 提交提速 5.6×（`11.2 ms → 1.72–1.99 ms`）**、**日常亮屏与深睡待机双轨降功耗**（SM8750 UFS 9/9 时钟门控 `off=0x1ff` + ADSP SMP2P `sleepstate=0x1000`、1400 万+ 临界区 `spikes_total=0 @ 625 µs`、亮屏 PSCI 1.1 Silver `C4` + Prime `CL5` / 熄屏全开 `C4/CL5/SS3`、`cpugov=3` 日常稳居 `384–960 MHz / 30–34 °C`、**>92–97.6% 亮屏 GPU GX IFPC 驻留 + 熄屏完整 `GPU_CX` 断电折叠（`screenOff=1, cxOn=0, wakeUs=33.6–37.5 ms, recoveries=0`）**、Wi-Fi 动态 STA PS `0 ms` 亮屏 / `100 ms` 息屏 + 息屏 PCIe0 `floor=2->1`、传感器按需 `ReportInterval=0` 暂停 + 方案 A 无损 ALS 去重，息屏联网待机由 `2.497 W` 降至 **`0.248 W`（`47 mA @ 5.271 V`，-90.1%）** + 原厂 `IOPMrootDomain` S2Idle / `ath12k` WoWLAN MHI `M3`）、**前后双摄 Phase 2 实机硬件 RDI DMA 出帧**（`S5KJNS` 13MP + `GC08A8` 8MP 连续 3/3 次启动 `err=0 var>0`）、**冷启提速 ~30 s（`82.97–83.95 s`）**、**RTC 永久自动校准跨重启闭环**、**TDDI 触控异步唤醒（`-230 ms`）**、**Iris VPU35 解码退出提速 12×**（1080p 硬编回环 `124.8 / 141.2 fps`，码率精度 `96.3%`）、**`EldenGpuSuiteV29` 137 PASS / 0 FAIL / 0 TIMEOUT**（`glsl-corpus-bili` **`329/329` 100% 原生 GLIR**）、**0 内存水位告警**、Wi-Fi 7、蓝牙 Phase 2、CoreAudio 立体声（`volMax=960` / `+6 dB` 峰值）+ `24,000/24,000` 双麦录音、6 路传感器、双线性马达、54-kext USB-C Host OTG + `lifs`、安全加固 `unixnu-appinstd` 与精简 `RELEASE_ARM64_BCM2837` 镜像架构。

## ⚠️ 合规声明与严格纯源码政策

**本仓库不包含任何专有二进制文件或闭源固件。**

- **不含任何 Apple 软件**：不包含 IPSW、`kernelcache`、`dyld_shared_cache`、OS/SystemOS/AppOS 镜像、Apple 系统框架/Mach-O 可执行文件，也不包含 APSL 原文 XNU 源码文件（`xnu-patches/` 仅包含统一差异 `.patch` 补丁）。
- **不含任何高通/联想/艾为/联咏私有固件**：不包含 `gen80000_*`、`aw882xx_acf.bin`、`novatek_ts_csot_3k_fw.bin`、`vpu35_4v.mbn`、`pack.bin`、厂商 UEFI PMIC DXE 二进制或预生成的 `EldenAdreno830MetalFirmware.h`。
- 构建可启动镜像前，**开发者必须自备官方 Apple iPadOS 27.2.1（`24B156`）IPSW，并从自己拥有的 Lenovo TB322FC 平板提取原厂固件**；构建脚本会在本地通过 [`manifests/firmware-hashes.json`](manifests/firmware-hashes.json) 对全部输入做 SHA-256 完整性校验。
- **设备端零提取只读加载**：WCN7861 Wi-Fi（`image/peach/*`）、WCN7861 蓝牙（`image/brh*`、`tmel_peach_20.elf`）和 Hexagon ADSP 固件在开机时直接以**只读方式**从平板自身 UFS LUN 4 `modem_a` / `bluetooth_a` 分区读取并校验 SHA-256。
- **刷机安全提示**：任何实验前请先完整备份原厂 `boot_a`、`vbmeta_a` 与 GPT 分区表，新编译镜像务必先通过无损 `fastboot boot ram.img`（内存启动）验证。

---

## 硬件点亮与实测状态矩阵

| 子系统 | 硬件 / 芯片 | 状态 | 实测成果与关键参数 |
| --- | --- | --- | --- |
| **显示与背光** | CSOT `1904×3040` 120 Hz LCD + AW99706 + 双 DSI | ✅ 已实测验证 | 原生 **1:1 `1904×3040 @2x`**（`952×1520 pt`，绕过 QSEED4，通过 `CA_FP16_MIN_HEADROOM` 保持 32-bit `BGRA8`，保留 10-bit P3 回退 `fb-half=2`），GPU Direct-Flip 零拷贝直扫（`elden-direct-flip=2`），**可选 QSEED4 `2D_4X4 + dir_en`（`0x4011`、`dw=0xd9`，`LM0==LM1` 逐位 MISR CRC 验证零中缝偏移）**，**SM8750 硬件 DPU Auto-AVR（`120 ↔ 60 Hz`，`vsync_dt=16665 µs`、`ur=0`、零 DCS，1.5 s 触控静默与稳态视频防误降门控）**，DPU12 硬件 VBlank 中断，AW99706 背光实时调节 + `CoreBrightness` `SyncDBV=false` 唤醒修复 + 20 ms COR 瞬态故障复检（3/3 轮息屏/亮屏亮度精确恢复、零 `-1003` 错误、75,279 项主机模型验证），双 DSI 真息屏/亮屏（`0x28`/`0x10` ↔ `0x11`/`0x29`，`elden-dsi-sleep=2`）+ Round 23 显示 Level A 断电与 `mmcx.lvl` 共享仲裁 |
| **GPU 与图形栈** | 高通 Adreno 830（Gen8） | ✅ 已实测验证 | 全局 `supportsFamily:` 声明 **`Apple1`–`Apple5` 与 `Common1`–`Common3`**（同时按项接入 BC1–7 压缩、32-bit MSAA、动态库、可见函数表、`MTLRasterizationRateMap`、ArgumentBuffers Tier 2、`supportsSIMDGroup`、`web/webgpu-native` **PASS**）/ Vulkan（Turnip）/ OpenGL ES（GLIR）/ MPSGraph；`EldenGpuSuiteV29`（`Root-516`）：**137 PASS / 0 FAIL / 0 TIMEOUT**（`1024 MB` 大缓冲、`4,672 MiB` 峰值压测、`bili-video-blur-fbo` 4×4 暗块高斯模糊 `221 vs 19`、`glsl-corpus-bili` **`329/329` 链接 / `329` 原生 GLIR = `100%`、`0` GLVM 回退**），**0 内存水位告警**（`SpringBoard` `144–157 MB`），**Round 28–32I（`v32p-bundle` + L0 硬件抢占 + `0111`–`0112` `m60` 旋转 Pass-Run 解锁）**：Turnip `TU_MUTABLE_UBWC`（`PixelFormatView`）、192/96 MiB `TUC` BO 缓存（`turnip-r32-tuc-cache-fixes.patch`）、`0109`–`0112` 旋转读取重定向（`end_touches` **-99.85%** `8,156 → 12–19`，`11,817–12,493` 次重定向，回拷流量 **-2.33–2.65×** 至 `1.000×` 整屏/帧）、`PrimeShaders` 后台静默（`2,651 ms → 0 ms`）、**L0 双环硬件抢占（`252/252`–`343/343 = 100%`，`drop0=0, to=0, faults=0`）** + 零白名单 `>9 ms` EMA 前台节流 + **`1050 MHz / bus=7` 低温触控瞬时升频** → 原生 1:1 `1904×3040` 下 **85.19%–85.49% 14 场景** 120 Hz 流畅度（`page-prev-2` **`97.7%`**、`notif-close` **`93.4%`**、`app-scroll-up` **`92.5%`**、`cc-open` **`88.9%`**、`notif-open` **`69.2%`**、`cc-close` **`65.4%`** `maxgap=16.7 ms`），IFPC（>92%）+ 完整 `GPU_CX` 断电（`elden-a830-pwr=11`，`screenOff=1, cxOn=0, wakeUs=36.9 ms, recoveries=0`），共享着色器缓存 `m2v-sys`；完整 Metal 3/3.2/4 差异审计见 [`docs/METAL-GAP-AUDIT-24B156.md`](docs/METAL-GAP-AUDIT-24B156.md) |
| **触控屏** | 联咏 Novatek NT36536 TDDI（SPI4 + GSI/SE-DMA） | ✅ 已实测验证 | 原生 `IOHIDEventService` 多点触控，固件 SHA-256 校验，**`thread_call` 异步 TDDI 唤醒（亮屏延迟 `-230 ms`）** + 无竞态休眠屏障已实机验收（`Root-513`：亮屏与背光先就绪，后台 SE-DMA 重传固件 `errors=0`、`storms=0`） |
| **Wi-Fi 7** | 高通 WCN7861（`ath12k` / Peach PCIe） | ✅ 已实测验证 | SM8750P PCIe Gen3×2 + MHI + QRTR + 4K SMMU + `wpa_supplicant 2.12` + 原生 CoreWiFi 集成（`wifi=3`），自动连接与满格信号图标，直接只读加载 UFS LUN 4 `modem_a` 固件，Round 21–24C4b WMI STA 省电 + PCIe0 ASPM L1/L1SS + MHI M2 + 主线 `ath12k` WoWLAN / `mac80211` PM / MHI `M3` 休眠唤醒（`ps_sync=1`，5/5 M3 + 30/30 ping + 11/11 HTTP `/health` 全过，`INTID 172/240` PME/WAKE# 防风暴守卫） |
| **音频输出与录音** | 双艾为 AW88461 功放 + WCD9395 双模拟麦克风 | ✅ 已实测验证 | 原生 CoreAudio `IOAudio2Device`（197/197 PAC 虚表审计通过），AudioReach SPF + SoundWire2 v2.1，精确 `+4800` 帧 ZeroTimeStamp 节拍，日间校准音量曲线（`-36..0 dB`，`elden-audio=3`），AMIC1+AMIC4 双麦录音（`24,000/24,000` 帧实测 `rerr=0`，原厂 `gain=12` / `+18 dB`，TX Macro `4 Hz` HPF 与 `SEC7`/`SWR_AMIC` 补齐、Round 22 空闲麦克风/SoundWire 休眠按需唤醒，`audiomxd` 零用户态补丁原生同时映射输出 `id=1` 与输入 `id=2`） |
| **全套传感器** | Hexagon ADSP/SSC FastRPC（6 轴 IMU、光感、霍尔、指南针、距离） | ✅ 已实测验证 | 6 路原生 `IOHIDEventService`（100 Hz 加速度计/陀螺仪、环境光 ALS、皮套霍尔、50 Hz `QMC6308` 指南针、门控 `mn78xxx` 距离传感器，`elden-sns=2`），219/219 PAC 虚表审计通过，**`locationd` 与 CoreMotion 零崩溃**（动态 100/200 Hz 采样率切换正常） |
| **双 X 轴线性马达** | 双艾为 AW86937 X 轴 LRA（左 `0x5A` / 右 `0x5B`） | ✅ P1 / 🟡 P2 | 双通道 GENI I2C6 触觉引擎已实机点亮（`+23.6~29.1 dB` SNR，7.0 V 上限，强制两步 STOP）；Phase 2 `kern.elden_haptics` sysctl + 12 种语义波形与 Apple `SystemSoundID` 映射（`drivers/haptics-p2/`）已完成 ASan/UBSan 与 `arm64e` 审计（`8 B __DATA_rw`） |
| **硬件视频解码与编码** | 高通 Iris VPU35（`vpu35_4v.mbn`） | ✅ 已实测验证 | 零拷贝 H.264 & HEVC 硬件解码（`iris=2`，**退出提速 `-1,000 ms`**：`HEVC 91.9 ms`、`H.264 383.9 ms`、`0` 慢退出）与硬件编码（`EldenIrisEncHfi` + `EldenVideoToolboxPV` `'encs'..'einv'`、`VBR_CFR` + 按码率缩放 `QP_PACKED`）**全部实机通过**（`Root-515`）：1080p H.264 **124.8 fps** 回环（`243.6 ms`，PSNR Y=59.4 dB）、1080p HEVC **141.2 fps** 回环（`230.7 ms`，PSNR Y=68.3 dB）、4K HEVC **33.0 fps**，码率与强制 IDR 跟踪 **2,446 → 9,626 kbps（目标精度 `96.3%`，5/5 IDR，0 固件报错）** |
| **存储与 microSD** | UFS 4.0 LUN 0 + SDHC2 microSD + `com.apple.filesystems.lifs` | ✅ UFS / 🟡 SD | UFS 4.0 校验只读 OS/SystemOS/AppOS + 持久化 APFS Data（`data-persist=2`、`data-fua=1`，**6 路 bounce 缓冲 + 64 MiB `.vroot` 缓存 + 6 线程并行 `cs_native4k_prepare`**，冷启缩短 ~30 s 至 **`82.97–83.95 s`**，含 SM8750 UFS 4.0 Auto-Hibern8 + Round 26 **9/9 时钟门控 `off=0x1ff` / `on=0x1ff`**）；`EldenSdBlockDevice`（190/190 PAC，6/6 单测）+ 原生 `lifs` 已预链接（待实卡测试） |
| **按键、电池与功耗** | PMIC PON / 音量键 / GLINK 电池 / RTC 自动校准 / 待机低功耗 | ✅ 已实测验证 | 实体电源/音量±键（`elden-btns=2`，5 秒三键进 Fastboot），PMIC GLINK 双电芯遥测（`batt=3`，即时 `batt` CLI，正负过零死区 `gate=0`），**RTC 永久自动重锚**（`_PESetUTCTimeOfDay` 弱钩子跨 `Root-514 → Root-515` 重启实证），分簇温控调频（`cpugov=3`：启动峰值 **`70.4–73.7 °C`**，`0 tier=2`，`0` SCMI 报错），Round 20–26D 双轨功耗优化（`2.497 W` → **`0.248 W` / `47 mA @ 5.271 V`**，Oryon PSCI 1.1 `C4/CL5/SS3` + APSS RSC DRV-2 `SLEEP_TCS`/`WAKE_TCS` + ADSP SMP2P `sleepstate=0x1000` + 原厂 iPadOS 27 `IOPMrootDomain` S2Idle + WoWLAN/MHI `M3`） |
| **用户态与脱机启动** | AppSync + `EldenDisplayCompat` + `EldenBootV2` + XNU VFS 根卷统一 + 精简 `RELEASE` + UEFI v2 | ✅ DEV / 🟡 REL | 动态按 CDHash 信任侧载应用（`bindfs` 精确收窄至 `SpringBoard.app`，完整恢复 56 个原厂 `.lproj`），**`EldenDisplayCompat.m` 精确 `UIScreen.nativeBounds`**（`1520×2432 @2x`、`120 Hz`），**零报错启动卫生**（`AppleImage4: slot[d1ma]=0`、`WebKit W+X=0`、`apfs_trim_to_prev_fsize=0`）；安全加固 `unixnu-appinstd`（串口隐藏令牌、本地回环 `GET /local/token`、RELEASE 默认仅回环）；**XNU `MNT_UNION` `/` 根卷 fsid/devid/UUID 统一补丁（`elden-24b156-v32-union-root-fsid.patch`）+ 持久 Metal 客户端着色器缓存**：在 **100% 原厂未改 `iconservicesagent`** 下冷启首帧 32/32 设置图标瞬出（`Root-542..545`）；3 标签页 `EldenBootV2` + UEFI v2 防卡键菜单（`timeout = 2`，`"Reboot to Fastboot"`，9/9 场景）+ 精简 `RELEASE`（`< 96 MiB` `boot_a`，`missing=0`） |
| **蓝牙** | 高通 WCN7861（GENI UART14 8 Mbps + H4/TLV + `bluetoothd`） | ✅ 已实测验证 | Phase 1 `stage=16` Peach 2.0 已修复 + Phase 2 `com.apple.uart.sk.bluetooth` 内核桥接 + Round 22 IBS UART 休眠 + `elden-bluetool` XPC 垫片 + 20 条 24B156 `bluetoothd` text-fixups（`drivers/bluetooth-p2/`）**已实机通过**（`ELDEN-BT-P2: READY`、`kern.elden_bt_bootstrap` 通过、控制中心开关与设置蓝牙可真实发现/互联 Mac） |
| **USB-C Host OTG (`xHCI`)** | SM8750P DWC3 + GPIO 29 多路复用 + `PTN3222DUK` + `AppleUSBXHCI` | 🟡 P1+P2 已审计 | Phase 1（`drivers/usbc-host/`，9,822 断言）+ Phase 2（`drivers/usbc-host-p2/`）：原生 `EldenUsbXhciDevice : AppleUSBXHCI`（**323/323** PAC 虚表槽位校验）、Type-C GLINK UCSI 角色/正反插仲裁、APPS SMMU CB3 1:1 DMA、`0001-usb-host-kernel-exports.patch`（`--fuzz=0`）、`RELEASE` 隔离预链（`closure=54, missing=0, stubbed=5`，gzip 增量仅 `+15 KiB`），449/449 ASan/UBSan 断言 |
| **USB-C DP Alt-Mode** | SM8750P QMP v8 Combo PHY + MDSS DP0 + `FSA4480` | 🟡 Phase 1 已审计 | 纯 C11 QMP v8 Combo PHY + MDSS DP0 AUX/E-DDC EDID/CTA-861 解析 + DP 1.4 CR/EQ 链路训练 + 纯整数 MSA/TU（`drivers/dp-altmode/`，7,131 条 ASan/UBSan 断言，`16 B __DATA_rw`，0 ctors/FP）+ 免新增 kext 双 `IOMobileFramebufferLegacy` / DPU `INTF_0` Phase 2 架构蓝图（`DP-24B156-ARCHITECTURE.md`） |
| **前后双摄** | `WL2868C` + `CCI0/1` + `CSIPHY` v2.4.0 + `CSID-980`/`IFE` RDI + `S5KJNS`/`GC08A8` | ✅ 实机 RDI 出帧 | **首次实机硬件 DMA 出帧验收（`Root-513/514/515`，连续 3/3 次启动）：** SM8750 `CSIPHY3/4` v2.4.0 + `CSID-980` RDI 中断位修复 + `VFE-gen4` RDI DMA + 常驻 APPS SMMU CB78 捕获前后双摄真实 RAW10 硬件帧——后置 `S5KJNS`（`4080×3072`，`ok=1 frames=4 sof=4 eof=4 err=0 var=93..140`）、前置 `GC08A8`（`3264×2448`，`ok=1 frames=4 sof=4 eof=4 err=0 var=154807..166675`），零 Panic/SError；配套零补丁 `CMIOExtension` 架构蓝图（`CAMERA-24B156-IOS-BRIDGE.md`） |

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
              └─▶ 4 KiB ARM64e XNU 内核 + 预链接 24B156 MH_FILESET（54 个原厂 kext：USB-Host + lifs）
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
| [`xnu-patches/`](xnu-patches/) | 精简后的 120 个活跃 `arm64e-console-series` XNU 补丁 + 2 个脱机 `release/` 补丁（仅统一差异，不含任何苹果源码文件） |
| [`drivers/`](drivers/) | 原生内核驱动：`adreno830`、`armcpu`、`audio`、`backlight-lcd`、`battery`、`bluetooth`、`bluetooth-p2`、`buttons`、`camera`、`camera-p2`、`dp-altmode`、`haptics`、`haptics-p2`、`iris-vpu`、`sdcard`、`sensors`、`touch`、`ufs`、`usb`、`usbc-host`、`usbc-host-p2`、`wifi` |
| [`gpu-metal/`](gpu-metal/) | `adreno-metal/` 本地增量源码 + 46 个 `metal2vulkan` 补丁 `0065..0112`、`mesa-patches/`（42 个 Turnip Darwin 补丁）与 `patches/0001-metal-client-persistent-cache-and-threads.patch` |
| [`uefi/`](uefi/) | `EldenPayloadDxe`、`EldenPayloadLoader`、`EldenRamDiskDxe`、`EldenUfsStage2`、UEFI `"Reboot to Fastboot"` 与防卡键补丁及纯文本覆盖层 |
| [`apps/`](apps/) | `EldenBoot` / `EldenBootV2`（3 标签页原生 UIKit 启动/马达/硬件状态工具）、`EldenGpuSuiteV29`（Iris VPU35 硬编与 v29–v32 硬件测试源码）与 `AppSync`（`unixnu-appinst`、`unixnu-appinstd` 与回环/安全构建脚本） |
| [`soc/sm8750/`](soc/sm8750/) & [`dts/`](dts/) | SM8750P SoC 头文件、RPMh/CmdDB/SMMU/GPU 功耗辅助模块与 TB322FC 设备树 |
| [`configs/`](configs/) | 脱敏后的 `elden-ufs_ipados27_display_defconfig` 与脱机 `unixnu.toml.release.example`（`timeout = 2`） |
| [`manifests/`](manifests/) | `firmware-hashes.json` — 全部必需 Apple IPSW 与 TB322FC 厂商固件的精确字节数与 SHA-256 清单 |
| [`tools/`](tools/) | `extract-vendor-fw.py`、`gen-firmware-headers.py`、`ci-audit.py`、`build-release.sh`、`pack_elden_system_gpu.py` 与主机控制/抓图工具 |
| [`docs/`](docs/) | `HARDWARE-MATRIX.md`、`BUILD-GUIDE.md`、`ARCHITECTURE.md`、`METAL-GAP-AUDIT-24B156.md` 与 `ICONSERVICESAGENT-AUDIT-24B156.md` |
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

5. **编译与无损内存启动测试**：详细构建与打包步骤请查阅 [`docs/BUILD-GUIDE.md`](docs/BUILD-GUIDE.md)，先执行 `tools/build-release.sh --dry-run` 预检，务必优先使用 `fastboot boot ram.img` 验证。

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
