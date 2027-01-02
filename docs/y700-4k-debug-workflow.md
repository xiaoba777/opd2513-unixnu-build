# Y700 4K TurnipMetal Mac/Windows 分工调试流程

本文档记录一加平板 3 Pro（`OPD2513`，`SM8850P` / Adreno 840 `0x44050a31`，槽位 `_a`，已解锁）在 `c2-turnipmetal-y700` 分支上（目标系统 `macos-27.3-26C5035r`）的 **Mac 构建 + Windows 外出调试** 标准流程，以及 R50–R56 的当前状态与下一步排障路线。

---

## 1. 总体分工（Mac 构建机 + Windows 调试机）

| 主机 | 职责 | 限制 / 说明 |
| --- | --- | --- |
| **Mac 构建机** | 修改源码、运行主机测试、编译 4K TurnipMetal 内核与全镜像 | 内核及运行时打包依赖 macOS Xcode / Apple Clang 工具链 |
| **Windows 调试机** | USB `fastboot boot`（仅 RAM 启动）、Android 导出 `rawdump`、SSH/VNC 进 macOS 抓日志与实机验收 | 原生 Windows 不可直接编译 XNU 内核/镜像 |

外出携带平板调试时，建议保持 Mac 构建机开机并配置远程访问（如 SSH / Tailscale）。如需出新版本（如 R57），在 Mac 构建完成后只需把约 **64 MB** 的 `boot-opd2513-embedded.img`（及 `SHA256SUMS`）传到 Windows 即可继续 `fastboot boot`。

---

## 2. 安全护栏（必须遵守）

- **仅 RAM 启动**：严禁执行 `fastboot flash`，所有测试一律使用 `fastboot boot <镜像>`。
- **保护原厂与持久分区**：严禁修改原厂 `boot_a`（锁定 SHA-256 `0459d38f...`）与 `/data/adb/macos`；未经单独确认不要改动 `/Library/GPUBundles`。
- **严禁轮询 `fastboot devices`**：执行 `adb reboot bootloader` 后静等约 **18 秒**，直接执行**单次** `fastboot boot`。
- **仓库零二进制与零凭据**：禁止把镜像、固件、rawdump、崩溃日志、密码或 token 写入 Git 仓库；保持仓库根目录默认 16 KiB `board.toml` 和 `configs/iceland_macos_defconfig` 不变。

---

### R73：区分应用恢复和显示故障

先查 `loginwindow` 的 `PersistentAppsSupport` 日志。此机曾在 `TALLogoutSavesState=0` 时仍读到 `previouslyRunningApps count:20`，并在两秒内启动多款应用。不要通过修改自动登录、锁屏保护或提高 GPU 频率来解决这个问题。

可用 `python3 scripts/sample-iceland-display.py user@tablet --seconds 30` 对照**相同的滚动区域**，采集端不产生动画。在 1696×1200 桌面上以 1100×830 窗口滚动，测试窗口后临时加不透明背景 / 移除 / 再加背景，稳态确认翻页分别为 118.71 / 59.97 / 119.98 帧/秒。三轮均为 120 Hz、GPU 826 MHz；提交和完成速率跟随翻页。不能把扫描频率或应用回调当作实际显示帧率；本对照也不能证明多窗口合成本身已修复。

仅在确认登录时恢复了不需要的测试窗口后，用平板桌面用户（非 root）从 Mac 执行：

```sh
ssh user@tablet '/bin/sh -s -- --preview' < scripts/trim-iceland-relaunch.sh
# 确认 omit 清单、保存工作；仅需下次启动减少恢复时才执行：
ssh user@tablet '/bin/sh -s -- --apply' < scripts/trim-iceland-relaunch.sh
# 撤回：用上一步 backup= 输出的实际文件名替换示例。
ssh user@tablet '/bin/sh -s -- --restore iceland-backup.XXXXXXXX' < scripts/trim-iceland-relaunch.sh
```

这是针对该系统版本的**一次性**清单调整，不会退出运行中的应用、删除文档或改动登录项。保留 UU、访达、终端及未知条目。写入前在同一用户容器中保留仅本人可读写的备份，恢复前也备份当前版本。系统随时可能重新生成清单，因此不要安装为登录钩子，不要在用户操作过程中运行。下次启动核对实际恢复数量，不只看脚本输出。

R73 对照：同一镜像、测试程序、默认回调和无遮罩的大窗口，调整前 2 轮为 59.87、68.52 帧/秒，调整后 3 轮为 119.42、120.07、119.98 帧/秒（按驱动毫秒时间戳计算，短窗口可能略高于 120）。登录日志确认本次实际恢复 3 项；两次到 SSH 都约 64 秒，精简后的开机采样峰值仍为 82.6°C。应用也可能由其他机制启动；不要把此结果外推到同时重开大量窗口时的性能。

## 3. Windows 端环境准备

1. 安装 **Google Platform Tools**（将 `adb` / `fastboot` 加入 `PATH`）。
2. 安装 **OnePlus / Qualcomm USB 驱动**，确认平板进入 fastboot 后，设备管理器中能正常识别 `Android Bootloader Interface`（无感叹号）。
3. 建议拷走以下 4 个已构建的 64 MB 镜像（共约 256 MB）及对应的 `SHA256SUMS`：

| 版本 | 提交 | 用途说明 | `boot-opd2513-embedded.img` SHA-256 | `kernel.macho` SHA-256 |
| --- | --- | --- | --- | --- |
| **R53** | `33f876e` | 已知可进桌面保底镜像（用于回退取 APFS 崩溃日志） | `604796694901100fe5e284c8fec2eb1f202c125e2cdcbab5d84d691a844e78b6` | `7ad4a90c1c386d533f6fef7f0b331c1ffd2b7fecd1365ff55b1f326c7057caa4` |
| **R54** | `582eda6` | 4K 用户态 16K VM/ASLR 对齐 + `FairPlayIdentity` + `vmm-hide`（下一步二分优先测） | `3f1dff96653f359aae7bfd0db04ecbc88cbceb8aa2b2655ccaec73605136e1b7` | `57145dee28fba978a8b4e7e9572f5937f3985eec1df247ade6612351fd146b1a` |
| **R55** | `0fa58cf` | R54 + `baldur-gpu-need=1` 与 `validation_disables=0x11040` | `5211093adfbe07537f732ccd8a1197abaa53883b730f817d0a80553f61dd1a26` | `c7f28718c385dcc99603ded3cfa0304999af8fce08c56e0feb42bf49b6cace4c` |
| **R56** | `8422e28` | R55 + APPS SMMU 锁、ADSP/Video SCM 锁、modem 固件缓存锁与音频重试/诊断 | `1ed8824d94f6ef52a0eefc3ff045ac58d356099bd95a831efe31d338c3f1c72e` | `a9d16e6e6b596be73d2f973980733ff10852a198942e91f5d911a1c7b7d9af7a` |

---

## 4. Windows 端标准调试步骤（PowerShell）

### 步骤 A：先备份 `rawdump`（务必在下一次 `fastboot boot` 前执行）

PowerShell 中**不要**使用 `adb exec-out ... > file`（会破坏二进制编码），请先写到 `/sdcard` 再 `adb pull`：

```powershell
adb shell "su -c 'dd if=/dev/block/by-name/rawdump of=/sdcard/rawdump.bin bs=1048576 count=8'"
adb pull /sdcard/rawdump.bin .\rawdump-r56.bin
```

用 Python 3 校验 `OPD2513LOG01` 头并提取文本日志到 `panic-body-full.txt`：

```powershell
python -c "
import pathlib, sys
src = pathlib.Path(r'.\rawdump-r56.bin')
dst = pathlib.Path(r'.\panic-body-full.txt')
data = src.read_bytes()
print('raw_bytes=', len(data), 'magic=', data[:16])
if len(data) < 4096 or not data.startswith(b'OPD2513LOG01'):
    raise SystemExit('invalid rawdump header')
body = data[4096:]
nul = body.find(b'\x00')
if nul >= 0:
    body = body[:nul]
dst.write_bytes(body)
print('body_bytes=', len(body), 'lines=', len(body.decode('utf-8', 'replace').splitlines()))
"
```

### 步骤 B：校验镜像并 RAM 启动

```powershell
Get-FileHash -Algorithm SHA256 .\boot-opd2513-embedded.img
adb reboot bootloader
Start-Sleep -Seconds 18
fastboot boot .\boot-opd2513-embedded.img
```

确认输出 `Sending 'boot.img' ... OKAY` 与 `Booting ... OKAY`，不要执行 `fastboot flash`。

### 步骤 C：macOS 启动后 SSH 巡检与抓取崩溃日志

等待约 **75 秒**（若首次未通，可再等约 35 秒重试），确认平板与 Windows 在同一局域网后登录：

```powershell
ssh unixnu@<平板IP>
# 登录密码见本地记录（不要写入仓库或脚本）
```

建议依次采集以下只读输出：

```sh
uptime
ioreg -r -c BaldurGpu -l | grep BaldurGpuStage
sysctl kern.baldur_gpu
ioreg -rd1 -c IOPlatformExpertDevice | grep -E "IOPlatformSerialNumber|serial-number|mlb-serial-number"
sysctl kern.hv_vmm_present
ls -lt /Library/Logs/DiagnosticReports/ ~/Library/Logs/DiagnosticReports/ | head -n 30
sudo dmesg | grep -iE "iceland-audio|iceland-adsp|HAL diag|cpufreq.*live"
```

如需把崩溃报告拉回 Windows 分析，可使用 `scp`（目标放在仓库外目录）：

```powershell
scp "unixnu@<平板IP>:/Library/Logs/DiagnosticReports/*.ips" .\crash-reports\
```

### R66：区分 GPU 停滞和桌面空闲

在持续切换窗口时，每隔 5 秒对照以下输出。若 `completed` 长时间不变且 WindowServer 的 `unfinished` 持续积压，即便 `issued == completed`、`lost=0` 也不能判定正常。桌面空闲时不增长则是正常现象。

```sh
ioreg -r -c BaldurGpu -d 1 -l -w 0 | awk '/"baldur-gpu-ring" =/'
sysctl -n machdep.sm8750_gpu_memory
sysctl kern.baldur_gpu.restart_armed kern.baldur_gpu.restarting
```

重启后在 `rawdump` 中对照 `[baldur-progress]` 的 `retired` 和 `[fb]` 的直接翻帧计数（前 200 秒为 `dir`，之后为 `flips`，最多记录 30 分钟）。仅 `vsync` 增长不能证明画面有更新。`[baldur-recovery] watching=1 recovery=1` 只表示已启用监控，实际恢复要查看 `result=`。本测试配置启用了 60 秒重启兜底，GPU 无法恢复时系统可能自动重启。

### 步骤 D：异常卡死 / 发热 / SSH 超时处理

1. 长按电源键强制重启回到 Android。
2. 立即按**步骤 A** 导出当次 `rawdump` 并保存（避免被下一次启动覆盖）。
3. 若需要读取 APFS 持久化崩溃报告，使用保底镜像 **R53** 执行单次 `fastboot boot` 进入 macOS，再按**步骤 C** 拉取 `/Library/Logs/DiagnosticReports/`。

---

## 5. 当前进度与下一步排障路线（R50–R56）

### 近期提交概览（`c2-turnipmetal-y700`）

| 版本 | 提交 | 主要变更 |
| --- | --- | --- |
| **R50** | `0ffe194` | 启用 4K CS hash cache 并恢复 `no-lc=1` |
| **R51** | `47414e5` | 将 `BaldurGpu` / `TurnipMetal` 启动日志镜像至 `rawdump` |
| **R52** | `6d449c6` | 修复 ADSP / `BaldurGpu` 的 QMP 与 RSC IRQ 37 交接 |
| **R53** | `33f876e` | single-ring 模式下跳过 `GpuBufferRecord` 分配；**已知可进桌面（GPU 已发布，无声）** |
| **R54** | `582eda6` | 4K 用户态 16K VM/ASLR 对齐（`iceland-4k-user-16k-align.patch`）+ `FairPlayIdentity` + `vmm-hide`（`iceland-builtin-boot-args.patch`） |
| **R55** | `0fa58cf` | 在内置 boot-args 中启用 `baldur-gpu-need=1` 与 `validation_disables=0x11040` |
| **R56** | `8422e28` | 串行化 APPS SMMU、ADSP/Video SCM、modem 固件缓存锁，并增加音频启动重试与诊断 |

> 注：R54 与 R55 尚未单独在真机启动，R56 是首个同时包含 R54+R55+R56 改动的上机镜像。

### 待定位问题 1：R56 冻屏与高负载发热

- 现象：R56 启动后停留在黑屏 + 屏幕键盘界面，机身发热，SSH 超时。
- `rawdump` 关键证据：`BaldurGpuStage=GpuPublished` 成功且 Wi-Fi 已关联，但 `[fb]` 在 `t=15s`（frame 91）后不再更新；`ReportCrashService` 退出 11+ 次，`system_profiler` 退出 20+ 次，CPU 持续高负载至 ~71°C。
- **二分步骤**：
  1. 先按步骤 A 备份目前留在平板中的 R56 `rawdump`。
  2. RAM 启动 **R54**：
     - 若 **R54 正常进桌面**：说明冻屏引入于 **R55 或 R56**。直接 SSH 拉取 R56 崩溃报告定位根因，并可再单测 **R55** 缩小范围。
     - 若 **R54 同样冻屏**：说明根因在 **R54**（优先检查 `iceland-4k-user-16k-align.patch`、`FairPlayIdentity` 或 `vmm-hide`）。改用保底镜像 **R53** 启动以拉取崩溃报告。

### 待定位问题 2：ADSP 冷启动崩溃导致无声

- 现象：R53 无声（`wr=0/0`），R56 `rawdump` 显示 SMMU 4/4、QMP、RPMh 与 PAS 36/1 均通过，但 ADSP 启动约 6.2 秒后报：
  ```text
  SMP2P READY failed ... text='crash: SFR Init: wdog or kernel error suspected.'
  ```
- 后续安排：待冻屏问题二分修复后，对照 R50/R52 成功路径继续排查 ADSP 冷启动崩溃与 SMP2P 握手，并顺带清理 `package/audio/IcelandAdspProbe.cpp` 中重复的 `#define adspLog`。

---

## 6. Mac 构建机端编译与回传流程（用于后续 R57+）

### 准备工具链 `PATH`

```sh
export PATH="/opt/homebrew/opt/python@3.13/libexec/bin:/opt/homebrew/opt/rustup/bin:/opt/homebrew/bin:$PATH"
```

### 运行主机回归测试

```sh
cd /path/to/opd2513-unixnu-build
bash scripts/test-gpu-policy.sh
bash package/turnipmetal/tests/run-kernel-host.sh --single-ring
```

> `--single-ring` 可在 macOS 上单独运行。它模拟 GMU 丢弃写入，检查单物理环提交与完成处理是否使用同一把锁，并覆盖重试成功和超时两条路径。不带参数的完整套件仍需在 Linux 上运行，因为 macOS 上的页统计模型不准确。

### 构建 4K TurnipMetal 内核

> **不要提前创建空的 `--board-dir`**，`scripts/build-iceland-y700-kernel.py` 会自行创建 worktree。

```sh
python3 scripts/build-iceland-y700-kernel.py \
  --core-dir /path/to/UniXNU \
  --board-dir /path/to/new-board-worktree \
  --clx-header /path/to/A840ClxOpd.h \
  --ath12k-objs /path/to/ath12k-objs \
  --out /path/to/out-root \
  --target DEBUG
```

### 构建全镜像并校验

```sh
python3 scripts/build-iceland-y700-full-image.py \
  --core-dir /path/to/UniXNU \
  --board-dir /path/to/new-board-worktree \
  --out-root /path/to/out-root \
  --target DEBUG \
  --uefi /path/to/uefi-iceland \
  --seed /path/to/data-seed.dbr \
  --runtime-base /path/to/y700-runtime-base-4k \
  --turnipmetal-bundle /path/to/TurnipMetal.bundle \
  --turnipmetal-metadata /path/to/TurnipMetal.json \
  --gpu-firmware-dir /path/to/gpu-fw \
  --avb-wrapper /path/to/wrap-opd2513-avb96.py \
  --out /path/to/dist-y700-rXX \
  --skip-ipsw-fetch

cd /path/to/dist-y700-rXX && shasum -a 256 -c SHA256SUMS
```

### 回传 Windows 调试机

只需传回启动镜像与校验文件（无需拷贝整套构建产物）：

```sh
scp /path/to/dist-y700-rXX/boot-opd2513-embedded.img /path/to/dist-y700-rXX/SHA256SUMS <user>@<windows-host>:<target-dir>/
```
