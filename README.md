# UniXNU-iceland

<p align="center">
  <a href="#简体中文"><b>简体中文</b></a> &nbsp;|&nbsp; <a href="#english"><b>English</b></a>
</p>

---

## 简体中文

**一加平板 3 Pro（OnePlus Pad 3 Pro，`OPD2513` / `OP6547L1`）** 的纯源码 UniXNU Format 2 设备仓库，硬件平台为高通 **SM8850P（第五代骁龙 8 至尊版 / Snapdragon 8 Elite Gen 5）**、16 GB LPDDR5X 内存（配合 `uefi-iceland` 完整内存映射与 `vm16k` 补丁，macOS 可用约 `15 GiB`）、13.2 英寸 3392×2400 **60 / 90 / 120 / 144 Hz** 双 DSI 屏幕、UFS 4.1 与 Adreno 840 GPU，目标系统为 **macOS 27.3（`26C5035r`，`arm64e`）**。

> **严格零二进制规范**：本仓库**仅包含源码、设备树、内核补丁、ABI 元数据 JSON、构建脚本、配套工具源码与纯文本启动日志**。任何闭源固件（`.bin`/`.fw`/`.mbn`/`.tlv`/`.img`）、IPSW/DMG/AEA 镜像、kernelcache、Mach-O/ELF 二进制或编译产物均**不会**进入 Git 工作区或提交历史。

### 硬件基线（`OPD2513` / `OP6547L1`）

- **处理器与安全特性**：高通 `SM8850P`（Snapdragon 8 Elite Gen 5），8 核 Oryon V3（6×M `0x512f0021` + 2×P `0x513f0021`），硬件仅实现 4 KiB 页粒度（通过 `iceland-vm16k.patch` 适配 16 KiB 虚拟内存视图），支持 EL0/EL1 `APA3=5`（QARMA3 + `FEAT_FPAC`）与 `GPA3=1`
- **内存**：16 GB LPDDR5X（低段 + `High_RAM_Low1/Low2/High_RAM` 完整区间，macOS 可用约 `15 GiB`）
- **存储**：UFS 4.1（`ufshc@1d84000` / `ufsphy_mem@1d80000`，SMMU SID `0x60`），4096 B 扇区，独立 300.000 GiB `sda20`（`unixnu`）双系统分区
- **显卡（GPU）**：Adreno 840（`chip_id 0x44050a31`，`gen8_2_1`，18 MiB GMEM，6 CCU，3 Slice，`kgsl-3d0@3d00000`）
- **显示、外接 DP 与背光**：DPU 13.0（`9800000.qcom,mdss_mdp`），`XN251_P_D_A0024_vid` 3392×2400 @ **60 / 90 / 120 / 144 Hz**（4 层硬件合成 + UBWC 6.0 直扫），USB-C DisplayPort 外接输出，双路 `KTZ8869` I2C 背光芯片
- **触控与 USB-C**：联咏 `NT36536` 级联 SPI 触控（120 Hz）+ `MTCompactV7` 多指触控板 + SM8850P DWC3 USB-C（`AppleUSBXDCI` / `AppleUSBXHCI`）
- **音频与麦克风**：SM8850P ADSP / GLINK / AudioReach + 6 颗 NXP `TFA9866` 功放 + 原生麦克风输入（`IcelandMicHw.cpp`）+ `PadAudio` 均衡器插件
- **摄像头与视频硬解**：原生摄像头驱动框架（`package/camera/`）+ SM8850P Iris VPU 4.0 硬件视频解码（`package/video/`）
- **无线网络与蓝牙**：高通 `WCN7860` PCIe0 Wi-Fi 7 + QUP3 SE5 HS-UART 蓝牙（`/dev/cu.BLTH`）
- **电源与快充**：PSCI 1.0（单核 C4 空闲掉电与 OSI 深睡级联）、ARM SCMI PDP0/PDP1 调频、SOCCP PMIC GLINK BATTMGR/UCSI、双南芯 `SC8547D` + `WCD939x` SuperVOOC 67W 快充

### 目前已实现与最新改动

- **内存与 XNU 12377 补丁（`series` 共 18 个激活补丁）**
  - 新增 `iceland-vm16k.patch`（配合 `uefi-iceland` 完整 16 GB 内存映射与 `ICELAND_VM16K=1`），将 macOS 可用内存提升至约 `15 GiB`。
  - 新增 `iceland-ccidx-cache-info.patch`（CCIDX 缓存信息）、`iceland-edge-prefer-p-cluster.patch`（交互调度优先 P 核）、`iceland-armv8-crypto-ext.patch`（ARMv8 加密扩展）。
  - 保留原有 4K 39-bit VA、EL1 5 组 PAC、`arm64e` PTMF WorkLoop、Block Descriptor PAC、动态 `unixnu` GPT、Slot B 切回 Android、平台休眠、低电量模式、关机 watchdog 修复及 `rawdump` 持久日志。
- **显示、4 层硬件合成与多档动态刷新率（DFPS）**
  - `IcelandDpuDirect.cpp` 与 `NativeLegacyDisplay.cpp` 补齐 DPU 13.0 **4 层硬件合成**与 UBWC 6.0 零拷贝直扫，支持 **60 / 90 / 120 / 144 Hz** 实时动态刷新率切换，可通过 `IcelandBacklight.cpp`（`dpu-dfps-set`）及平板控制台直接调节。
  - 支持 USB-C DisplayPort 外接显示输出与双路 `KTZ8869` 原生背光控制。
- **CPU / GPU 调频、温控曲线与深睡功耗优化**
  - 重构 `IcelandCpuFreqProbe.cpp` 与 `IcelandGpuPower.cpp` 的 DVFS 与温控降频曲线，新增 **4 档性能模式**（`perf-mode`）与**温控解锁开关**（`thermal-unlock`）。
  - 集成日用调频 V2 策略（`IcelandCpuPolicy.h`、`IcelandGpuPolicy.h`）、内屏 DPU 确认翻页与刷新率反馈、SM8850P PDP-SCMI v4 描述符解析及 `PadMonitor` 限频原因/时长遥测；主机回归测试见 `bash scripts/test-gpu-policy.sh`，说明与验收清单见 [docs/gpu-daily.md](docs/gpu-daily.md)。
  - 修复开机与休眠亮屏瞬间功耗飙升问题；配合 `ArmCpu` 的 PSCI 单核 C4 空闲与 OSI 深睡级联，在 `IcelandBatteryProbe.cpp` 中新增 `PerfMode`、`ThermalUnlock`、`PsciIdleTotal`、`PsciIdleFails`、`SleepPsciEntries`、`SleepPsciDepth` 等实时遥测项。
  - 支持原生 SOCCP 电池监控、SuperVOOC 67W 息屏待机快充与 PSCI 开关机（避免 OnePlus XBL 900E）。
- **显卡、音频、无线与外设**
  - Adreno 840 实机内核驱动 + 纯 `UniXNU/NativeMetal`（`AGXAccelerator`，零 Vulkan / 零 LLVM）驱动 `WindowServer` 渲染。
  - 6 颗 `TFA9866` 扬声器功放 + 原生麦克风 + `PadAudio` 均衡器；`NT36536` 120 Hz 触控滤波、`MTCompactV7` 触控板、DWC3 USB-C、`WCN7860` Wi-Fi 7（WPA2/WPA3 与 5 GHz DFS）及低延迟 BLE HID。
  - 原生摄像头框架（`package/camera/`）、Iris VPU 4.0 视频硬解（`package/video/`）、`MinimalAppleACM` 与只读 `SysCfg`。
- **平板端配套工具源码（`tools/`）**
  - `tools/PadMonitor/`：平板控制台（性能模式、温控解锁、60/90/120/144 Hz 刷新率切换、CPU/GPU/电池/PSCI 遥测与音频 EQ）。
  - `tools/PadAudio/`：音频均衡器配置头与 CoreAudio 插件源码。
  - `tools/PadFpsHud/`：实时帧率浮窗工具。
  - `tools/PadSwitchAndroid/`：在 macOS 内一键切回 Android（Slot B）。

- **原装触点键盘与触控板（PR #2 / PR #10）**：合入 @takasugl 提交的 `package/pogo/` 驱动，支持 opt-in 原装触点键盘/触控板（`pogo-kbd=4`）以及合盖休眠、开盖唤醒、背光恢复和中断修复（`pogo-w=1`）。

### 致谢（Acknowledgements）

感谢以下开源项目、组织与开发者对本项目提供的代码参考、上游基础与贡献：

- **UniXNU 组织及核心仓库**（`UniXNU`、`NativeMetal`、`ArmCpu`、`UniXNU-sheng`、`uefi-iceland`）：@rponeawa、@bluseliu50、@Jelly10086、@zus12873、@xVanTuring、@breezeczz、@Allenwdk、@xwsjjctz、@smeng9、@witheredAd、@superman32432432、@YF-97
- **`PiPiGaui/UniXNU-baldur`**：@PiPiGaui（参考 `iceland-vm16k.patch` 的 VM16K 实现）
- **`lenzhang/UniXNU-xiaomipad8pro`（`UniXNU-piano`）**：@lenzhang（参考 DP 与摄像头实现）
- **原装触点键盘 / 触控板及合盖休眠唤醒（PR #2 / PR #10）**：@takasugl（`package/pogo/`）
- **其他参考与上游项目**：
  - `UniXNU-sm8850-common`：SM8850P 平台公共 SoC 定义、设备树与基础补丁（本地 `feeds.toml` 依赖源）
  - `UniXNU-caihong`（@breezeczz）：参考 `PadCamera.cpp`（commit `9977d5de`）中的 SmartSens 摄像头驱动与寄存器探测逻辑
  - `UniXNU-xiaomi17u`（@u0er）：参考 CSID RDI 状态位定义（`package/camera/IcelandCameraStream.h`）
  - `MinimalAppleACM`（@TongHuaQWQ）：提供 `package/acm/` 最小化软件上下文服务（BSD-2-Clause-Patent），用于 `coreauthd` / 系统设置授权弹窗
  - `Project-Silicium/Mu-Silicium`（@Robotix22、@N1kroks、@Daniel224455、@index986、@Statzar、@halal-beef、@Kernel357）：`uefi-iceland` 的上游 UEFI 固件基座
  - `apple-oss-distributions`（@AppleOSSDistributions）：提供 XNU、`IOHIDFamily`、`IOStorageFamily`、`IONetworkingFamily` 等开源基础组件
  - `blacktop/ipsw`（@blacktop）：提供 IPSW 解包与 AEA 固件解密工具链

### 子系统支持状态

详细硬件参数与实机验证记录见 [porting.toml](porting.toml)（由 CI 自动校验）。

| 子系统 | 状态 | 核心进展 |
| --- | --- | --- |
| 存储 | `device-verified` | SM8850P UFS 4.1，300 GiB `sda20 unixnu` 动态 GPT、持久 APFS 数据卷、Slot B 回切 |
| 内存与内核 | `device-verified` | 16 GB 完整内存映射 + `iceland-vm16k.patch`（约 `15 GiB` 可用）、18 个 XNU 12377 补丁 |
| 显卡（GPU） | `device-verified` | Adreno 840 内核驱动 + 纯 `UniXNU/NativeMetal`（`AGXAccelerator`）、DCVS 与温控曲线 |
| 显示与外接 | `device-verified` | 3392×2400 DPU 13.0 **4 层硬件合成 + UBWC 6.0 直扫** + **60/90/120/144 Hz DFPS** + 双 `KTZ8869` 背光 + USB-C DP |
| 输入与 USB | `device-verified` | `NT36536` 120 Hz 触控 + `MTCompactV7` 触控板 + DWC3 `AppleUSBXDCI`/`AppleUSBXHCI` |
| 音频与麦克风 | `device-verified` | ADSP/GLINK + 6× `TFA9866` 低音 EQ + 原生麦克风 + `PadAudio` 插件 |
| 摄像头与视频 | `implemented` | 原生摄像头子系统（`package/camera/`）+ Iris VPU 4.0 视频硬解（`package/video/`） |
| 网络与蓝牙 | `device-verified` | `WCN7860` PCIe0 Wi-Fi 7（WPA2/WPA3、5 GHz DFS、40/80 MHz）+ BLE 低延迟 HID |
| 电源、休眠与快充 | `device-verified` | PSCI 单核 C4 与 OSI 深睡级联、4 档性能模式与温控解锁、防开机/亮屏功耗尖峰、SOCCP 电池与 SuperVOOC 67W |
| 配套应用 | `device-verified` | `tools/` 下的 `PadMonitor`、`PadAudio`、`PadFpsHud`、`PadSwitchAndroid` 纯源码 |

### 仓库目录结构

| 路径 | 说明 |
| --- | --- |
| `board.toml` | Format 2 板级配置、组件清单、`userdata` 分区 LBA、ADT 覆写与启动负载配置 |
| `porting.toml` | 结构化 UniXNU 移植记录（由 `.github/workflows/porting-record.yml` 自动校验） |
| `feeds.toml` | SoC 源定义（`sm8850` 指向本地 `../UniXNU-sm8850-common`） |
| `configs/iceland_macos_defconfig` | 面向 `macos-27.3-26C5035r` 的内核默认配置（含 `ICELAND_VM16K=1`） |
| `profiles/y700-4k/` | 可选 Y700 A840 4K TurnipMetal-only 主机 profile、内核/全镜像构建说明及全镜像 wrapper；默认 16 KiB NativeMetal 配置不变 |
| `dts/iceland.dts` | OPD2513 16 GB 内存分段、保留内存与外设设备树 |
| `patches/xnu-12377/` | 板级 XNU 12377 补丁（`series` 激活 18 个） |
| `scripts/` | 便携式 UniXNU 归档构建封装脚本（`build-iceland-*.py`） |
| `package/` | 板级内核驱动（`acm/`、`adreno840/`、`audio/`、`bluetooth/`、`camera/`、`common/`、`dp/`、`power/`、`touch/`、`usb/`、`video/`、`wifi/`）与 ABI 元数据 |
| `tools/` | 平板端 macOS 配套工具纯源码（`PadMonitor`、`PadAudio`、`PadFpsHud`、`PadSwitchAndroid`） |
| `proprietary-files.txt` | 需从本机原厂分区自行提取的闭源固件路径清单（永不入库） |
| `evidence/` | 纯文本实机验证日志 |
| `unixnu.lock` | 锁定的上游参考源码提交哈希 |

### 安装与部署教程

#### 1. 准备设备与主机环境

- **设备**：一加平板 3 Pro（`OPD2513`），已解锁 Bootloader；建议在 Android 侧安装 Root / KernelSU，并提前备份原厂 `boot_a`、`boot_b`、`init_boot` 分区镜像。
- **主机**：Linux 或 Windows + WSL2，安装 `adb`、`fastboot`、Python 3、Git 及 UniXNU 所需交叉编译工具链，准备对应版本的 **macOS 27.3（`26C5035r`）IPSW**。
- **拉取同级关联仓库**（放在同一上级目录，如 `checkouts/`）：
  - `UniXNU`（上游构建系统、系统配置与核心组件）
  - `UniXNU-iceland`（本仓库）
  - `UniXNU-sm8850-common`（SM8850P SoC 定义与补丁）
  - `UniXNU-sheng`（共享高通 GENI / GLINK / AudioReach / DWC3 / Wi-Fi / 蓝牙源码）
  - `NativeMetal`（含 Adreno 840 支持的 `NativeAdrenoMetal.bundle`，`iceland/a840-main` 分支）
  - `uefi-iceland`（OPD2513 Mu-Silicium UEFI 固件，`iceland` 分支）

#### 2. 提取本机闭源固件（严格留在本地）

按 [proprietary-files.txt](proprietary-files.txt) 从你自己的设备原厂分区提取所需闭源固件，放到本地工作目录（切勿提交到 Git）：

- GPU 固件目录 `ICELAND_GPU_FW_DIR`（默认 `<workspace>/inputs/gpu-fw`）：`gen80200_{gmu.bin,sqe.fw,aqe.fw,zap.mbn}`
- 触控固件：`<workspace>/inputs/touch-fw/FW_NT36536_HUAXING.img`
- 可选环境变量覆盖：`ICELAND_MACOS_SDK`、`ICELAND_ATH12K_OBJS_DIR`、`UNIXNU_OUT`

#### 3. 准备 UFS 双系统分区与 macOS 系统卷

1. 在平板 UFS 4.1 闪存上划出独立的 `unixnu` 分区（本基线为 `sda20`，约 `300 GiB`；驱动支持通过 `iceland-dynamic-unixnu-gpt.patch` 动态查找 `unixnu` 分区名，避免写死分区号）。
2. 使用 `UniXNU` 工具链将 `macos-27.3-26C5035r` 系统镜像写入该分区，生成只读系统卷（`OS`/`SystemOS`/`App`）与持久化 APFS `Data` 卷，并将编译好的 `NativeAdrenoMetal.bundle` 等用户态组件部署到对应目录。

#### 4. 配置、校验并编译启动镜像

```sh
cd ../UniXNU
./unixnu defconfig iceland_macos_defconfig -D ../UniXNU-iceland
./unixnu fetch
./unixnu status --json
./unixnu tree
python3 scripts/porting-record.py check --device ../UniXNU-iceland
./unixnu build kernel --out <out-dir>
```

如需构建可选的 Y700 A840 4K TurnipMetal-only 主机 profile，请按
[profiles/y700-4k/README.md](profiles/y700-4k/README.md) 使用
`scripts/build-iceland-y700-kernel.py` 构建内核；完整 payload/boot 镜像阶段现由 `scripts/build-iceland-y700-full-image.py` 封装（用法见该 README）。该 profile 会在独立 Git worktree 中物化，不会改动默认 16 KiB NativeMetal 的 `board.toml` 或 defconfig。R42 已用 GPU TSENS 遥测桥接重建 4K 内核以及 host payload、`boot.img`、96 MiB AVB 镜像和 TurnipMetal-only addon；R43 增加了带输入和产物校验的主机 wrapper，R44 首次用该 wrapper 完整重建主机镜像并生成当前主机候选（内核、addon 和 trust 与 R42 相同，UEFI 固件重新生成）。R44 随后在明确许可下用 `fastboot boot` 做过一次 RAM-only 首启（R47），但在 launchd 初始 exec 阶段因 `OS_REASON_EXEC`/`SECURITY_POLICY` 失败并自动复位回 Android；尚无成功的 macOS、GPU/Metal 或 Maps/热验证，任何进一步设备测试仍需明确许可。详见 [profiles/y700-4k/DEVICE_VALIDATION.md](profiles/y700-4k/DEVICE_VALIDATION.md)。

#### 5. 首次启动验证与双系统固化

1. **先用 `fastboot boot` 非破坏性验证**（不要直接覆盖原厂分区）：
   ```sh
   adb reboot bootloader
   fastboot boot <out-dir>/boot.img
   ```
   确认能够正常进入 macOS 桌面，且屏幕刷新率、触控、Wi-Fi、电源遥测均正常。
2. **（可选）Android 侧免电脑双系统切换**：将验证通过的 `boot.img` 封装为 96 MiB AVB 1.0 镜像，同步至 Android 侧 `/data/adb/macos/boot-macos-opd2513.img`（配合 KernelSU 双系统切换模块），即可在 Android 中直接切入 macOS；在 macOS 中可通过 `PadSwitchAndroid` 切回 Android（Slot B）。

#### 6. 编译并安装平板端配套工具（`tools/`）

```sh
# 平板控制台、帧率浮窗、一键切回 Android
python3 tools/PadMonitor/build.py
python3 tools/PadFpsHud/build.py
python3 tools/PadSwitchAndroid/build.py

# 音频均衡器插件（按需）
bash tools/PadAudio/build.sh
```

将生成的 `.app` 复制到平板 macOS 的 `/Applications/` 目录即可使用；后续更新内核时，请始终先通过 `fastboot boot` 实机验证无误，再替换日常使用的启动镜像。

---

## English

Source-only UniXNU Format 2 device repository for **OnePlus Pad 3 Pro** (`OPD2513` / `OP6547L1`, Qualcomm **SM8850P / Snapdragon 8 Elite Gen 5**, 16 GB LPDDR5X RAM with ~`15 GiB` usable in macOS via `uefi-iceland` full memory map and `vm16k`, 3392×2400 **60 / 90 / 120 / 144 Hz** dual-DSI panel, UFS 4.1, Adreno 840), targeting **macOS 27.3 (`26C5035r`, `arm64e`)**.

> **Zero-Binaries Policy**: This repository contains **source code, device trees, kernel patches, ABI metadata JSON, build scripts, companion tool sources, and plain-text logs only**. No proprietary firmware blobs (`.bin`/`.fw`/`.mbn`/`.tlv`/`.img`), IPSW/DMG/AEA files, kernelcaches, Mach-O/ELF binaries, or compiled archives are stored in Git or Git history.

### Hardware Baseline (`OPD2513` / `OP6547L1`)

- **SoC & Security**: Qualcomm `SM8850P` (Snapdragon 8 Elite Gen 5), 8-core Oryon V3 (6×M `0x512f0021` + 2×P `0x513f0021`), 4 KiB HW page granule with 16 KiB VM view (`iceland-vm16k.patch`), EL0/EL1 `APA3=5` (QARMA3 + `FEAT_FPAC`), `GPA3=1`
- **Memory**: 16 GB LPDDR5X (full `High_RAM_Low1/Low2/High_RAM` mapping via `uefi-iceland`, ~`15 GiB` usable in macOS)
- **Storage**: UFS 4.1 (`ufshc@1d84000`, SMMU SID `0x60`), 4096 B sectors, dedicated 300.000 GiB `sda20` (`unixnu`) dual-boot partition
- **GPU**: Adreno 840 (`chip_id 0x44050a31`, `gen8_2_1`, 18 MiB GMEM, 6 CCU, 3 Slice) + pure `UniXNU/NativeMetal` (`AGXAccelerator`)
- **Display, External DP & Backlight**: DPU 13.0 (`XN251_P_D_A0024_vid`, 3392×2400 @ **60 / 90 / 120 / 144 Hz**, 4-layer HW composition + UBWC 6.0 direct scanout), USB-C DisplayPort, dual `KTZ8869` I2C backlight
- **Input, Audio, Video, Wireless & Power**: `NT36536` 120 Hz SPI touch, `MTCompactV7` trackpad, DWC3 USB-C, ADSP/GLINK + 6× `TFA9866` + native mic + `PadAudio` EQ, native camera & Iris VPU 4.0 decode, `WCN7860` Wi-Fi 7 & BLE HID, PSCI C4/OSI deep sleep, SCMI DVFS, SOCCP battery & SuperVOOC 67W

### Implemented & Recent Updates

- **Memory & XNU 12377 Patches (18 active in `series`)**: Added `iceland-vm16k.patch` (`ICELAND_VM16K=1`, ~`15 GiB` usable with `uefi-iceland`), `iceland-ccidx-cache-info.patch`, `iceland-edge-prefer-p-cluster.patch`, and `iceland-armv8-crypto-ext.patch` alongside the existing 4K 39-bit VA, PAC, dynamic `unixnu` GPT, Slot B switch, sleep, and shutdown patches.
- **Display & DFPS**: Added DPU 13.0 **4-layer hardware composition**, UBWC 6.0 direct scanout, and live **60 / 90 / 120 / 144 Hz** DFPS switching (`dpu-dfps-set` in `IcelandBacklight.cpp`), plus USB-C DisplayPort and dual `KTZ8869` backlight.
- **CPU/GPU DVFS, Thermal & Power**: Reworked CPU/GPU DVFS and thermal curves (`IcelandCpuFreqProbe.cpp`, `IcelandGpuPower.cpp`) with **4 performance modes** (`perf-mode`) and **thermal unlock** (`thermal-unlock`); integrated daily V2 policies (`IcelandCpuPolicy.h`, `IcelandGpuPolicy.h`), internal-panel DPU flip/refresh-rate feedback, SM8850P PDP-SCMI v4 descriptor decoding, and `PadMonitor` cap-reason telemetry (host tests: `bash scripts/test-gpu-policy.sh`, notes: [docs/gpu-daily.md](docs/gpu-daily.md)); fixed boot and wake-from-sleep power spikes; exposed `PerfMode`, `ThermalUnlock`, `PsciIdleTotal`, `PsciIdleFails`, `SleepPsciEntries`, and `SleepPsciDepth` telemetry in `IcelandBatteryProbe.cpp`.
- **Companion Tools (`tools/`)**: Added pure source for `PadMonitor` (control panel for perf modes, thermal unlock, 60/90/120/144 Hz DFPS, live telemetry, and audio EQ), `PadAudio` (CoreAudio EQ plugin), `PadFpsHud` (FPS overlay), and `PadSwitchAndroid` (one-click reboot to Android Slot B).

- **Pogo Keyboard & Trackpad (PR #2 / PR #10)**: Merged @takasugl's `package/pogo/` driver with opt-in keyboard/trackpad support (`pogo-kbd=4`) and lid cover sleep/wake, lighting restore, and IRQ fixes (`pogo-w=1`).

### Acknowledgements

Thanks to the following open-source projects, organizations, and contributors whose upstream work, references, and pull requests made this port possible:

- **UniXNU Organization & Core Repos** (`UniXNU`, `NativeMetal`, `ArmCpu`, `UniXNU-sheng`, `uefi-iceland`): @rponeawa, @bluseliu50, @Jelly10086, @zus12873, @xVanTuring, @breezeczz, @Allenwdk, @xwsjjctz, @smeng9, @witheredAd, @superman32432432, @YF-97
- **`PiPiGaui/UniXNU-baldur`**: @PiPiGaui (VM16K reference for `iceland-vm16k.patch`)
- **`lenzhang/UniXNU-xiaomipad8pro` (`UniXNU-piano`)**: @lenzhang (DP and camera references)
- **Pogo Keyboard / Trackpad & Cover Sleep/Wake (PR #2 / PR #10)**: @takasugl (`package/pogo/`)
- **Other References & Upstream Projects**:
  - `UniXNU-sm8850-common`: Shared SM8850P SoC definitions, device tree, and base patches (local feed in `feeds.toml`)
  - `UniXNU-caihong` (@breezeczz): Reference for SmartSens camera driver and register probing from `PadCamera.cpp` (`9977d5de`)
  - `UniXNU-xiaomi17u` (@u0er): Reference for CSID RDI status bit definitions (`package/camera/IcelandCameraStream.h`)
  - `MinimalAppleACM` (@TongHuaQWQ): Minimal software context service in `package/acm/` (BSD-2-Clause-Patent) for `coreauthd` / System Settings authorization sheets
  - `Project-Silicium/Mu-Silicium` (@Robotix22, @N1kroks, @Daniel224455, @index986, @Statzar, @halal-beef, @Kernel357): Upstream UEFI firmware foundation for `uefi-iceland`
  - `apple-oss-distributions` (@AppleOSSDistributions): Upstream open-source Darwin components (`xnu`, `IOHIDFamily`, `IOStorageFamily`, `IONetworkingFamily`)
  - `blacktop/ipsw` (@blacktop): IPSW extraction and AEA decryption tooling

### Installation & Deployment Guide

1. **Prerequisites & Companion Checkouts**
   - Unlock the bootloader on your OnePlus Pad 3 Pro (`OPD2513`) and back up stock `boot_a`, `boot_b`, and `init_boot` first. Root / KernelSU on Android is recommended for PC-free dual-boot switching.
   - Prepare a Linux or Windows + WSL2 host with `adb`, `fastboot`, Python 3, Git, the UniXNU toolchain, and a **macOS 27.3 (`26C5035r`) IPSW**.
   - Place companion repositories side-by-side under the same parent directory (e.g., `checkouts/`): `UniXNU`, `UniXNU-iceland`, `UniXNU-sm8850-common`, `UniXNU-sheng`, `NativeMetal` (`iceland/a840-main`), and `uefi-iceland` (`iceland`).
2. **Extract Local Proprietary Firmware (Never Commit to Git)**
   - Extract device blobs per [proprietary-files.txt](proprietary-files.txt) into your local workspace: `ICELAND_GPU_FW_DIR` (`gen80200_{gmu.bin,sqe.fw,aqe.fw,zap.mbn}`) and `<workspace>/inputs/touch-fw/FW_NT36536_HUAXING.img`.
3. **Prepare UFS Dual-Boot Partition & macOS Volumes**
   - Provision a dedicated `unixnu` partition on UFS 4.1 (reference layout: `sda20`, ~`300 GiB`; located dynamically by name via `iceland-dynamic-unixnu-gpt.patch`).
   - Deploy `macos-27.3-26C5035r` (`OS`/`SystemOS`/`App` + persistent APFS `Data`) and userland `NativeAdrenoMetal.bundle` using the `UniXNU` tooling.
4. **Configure, Validate & Build Kernel**
   ```sh
   cd ../UniXNU
   ./unixnu defconfig iceland_macos_defconfig -D ../UniXNU-iceland
   ./unixnu fetch
   ./unixnu status --json
   ./unixnu tree
   python3 scripts/porting-record.py check --device ../UniXNU-iceland
   ./unixnu build kernel --out <out-dir>
   ```

   To build the opt-in Y700 A840 4K TurnipMetal-only host profile, use [profiles/y700-4k/README.md](profiles/y700-4k/README.md) and `scripts/build-iceland-y700-kernel.py` for the kernel; the full payload and boot image stage is wrapped by `scripts/build-iceland-y700-full-image.py` (usage in that README). It materializes the profile in a separate Git worktree and leaves the default 16 KiB NativeMetal `board.toml` and defconfig untouched. R42 rebuilt the 4K kernel with the GPU TSENS telemetry bridge and regenerated the host payload, `boot.img`, the 96 MiB AVB image and the TurnipMetal-only addon; R43 added the committed wrapper with input/output validation, and R44 ran it end to end to produce the current host candidate (same kernel, addon and trust as R42; regenerated UEFI firmware). R44 was later RAM-booted once (R47) with explicit approval and failed at the initial launchd exec with `OS_REASON_EXEC`/`SECURITY_POLICY`; it then reset to Android. No successful macOS, GPU/Metal, or Maps/thermal test has run. Any further device test needs explicit approval first. See [profiles/y700-4k/DEVICE_VALIDATION.md](profiles/y700-4k/DEVICE_VALIDATION.md).

5. **Test Boot & Dual-Boot Setup**
   - Always test new builds non-destructively via fastboot first:
     ```sh
     adb reboot bootloader
     fastboot boot <out-dir>/boot.img
     ```
   - Optional: wrap the verified `boot.img` as a 96 MiB AVB 1.0 image and place it at `/data/adb/macos/boot-macos-opd2513.img` on Android (with a KernelSU dual-boot switcher) to boot macOS without a PC; use `PadSwitchAndroid` inside macOS to reboot back to Android (Slot B).
6. **Build Companion macOS Tools (`tools/`)**
   ```sh
   python3 tools/PadMonitor/build.py
   python3 tools/PadFpsHud/build.py
   python3 tools/PadSwitchAndroid/build.py
   bash tools/PadAudio/build.sh
   ```
   Copy the resulting `.app` bundles to `/Applications/` on the tablet.

## License

This repository is licensed under the **BSD-2-Clause-Patent** license (`SPDX-License-Identifier: BSD-2-Clause-Patent`), matching upstream UniXNU. See [`LICENSE`](LICENSE) for the full license text.
