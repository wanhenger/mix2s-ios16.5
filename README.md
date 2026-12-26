# 小米 MIX 2S · iOS 16.5

为小米 MIX 2S（`polaris`，骁龙 845）移植 iOS 16.5（`20F66`）。项目基于 HakiOS 和 XNU，采用 UEFI 引导，屏幕配置为 1080 × 2160、3 倍缩放。

> **刷机前请先备份。** 首次安装或转换分区布局会清空 Android、其他系统及原有 iOS 数据。GitHub 的 **Download ZIP** 只提供本页列出的源码和组件，无法直接刷入手机。

## 🎉 本次重点更新

### 🔋 原生休眠与功耗优化

- 实现 iOS 原生电源管理与轻休眠
- 实现熄屏自动关闭6个CPU核心
- 亮屏后自动恢复核心运行
- 支持低负载自动降频
- 支持电源键唤醒及系统定时唤醒
- 修复熄屏后CPU持续高负载问题
- 优化熄屏后传感器运行频率
- 修复快速亮灭屏可能出现的触摸异常

### 🎵 锁屏音乐控件

- 修复播放音乐后锁屏不显示音乐卡片
- 修复锁屏音乐卡片白屏问题
- 支持显示歌曲封面、名称及播放进度
- 支持锁屏暂停、继续播放及切歌
- 已实测网易云音乐、QQ音乐

### 🌙 专注模式

- 恢复iOS原生专注模式服务
- 修复专注模式无法开启的问题
- 修复定时结束后无法自动关闭的问题

### ⏰ 原生闹钟

- 修复无法添加和保存闹钟
- 支持新增、读取、启用及删除闹钟
- 恢复原生时钟后台服务

### 📶 蜂窝网络与无线网络

- 实现SIM卡识别及4G LTE数据上网
- 实现个人热点共享蜂窝网络
- 支持热点密码修改
- 支持Wi-Fi联网及自动重连
- 修复Wi-Fi开关异常
- 优化网络拥堵时的应用及网页连接速度
- 修复蓝牙搜索设备只显示地址的问题

### 📷 相机与手电筒

- 支持系统相机实时预览
- 修复抖音拍摄界面黑屏
- 优化1080P竖屏画面旋转及预览流畅度
- 修复手电筒偶发无法开启
- 实现控制中心手电筒四档亮度调节

### 🔐 锁屏与个性化

- 支持原生数字密码锁屏
- 修复数字密码输入面板
- 支持自定义照片壁纸
- 保留iOS 16原版内置壁纸库
- 修复锁屏时钟重影、错位及闪烁
- 修复锁屏小组件显示异常

### 📱 系统交互与基础功能

- 1080×2160原生分辨率，3倍缩放
- Adreno 630 GPU硬件加速
- 支持桌面图标拖动及大小调整
- 修复控制中心布局
- 修复键盘数字及符号切换
- 修复系统分享面板空白
- 修复文字复制、粘贴异常
- 支持系统截图及相册
- 支持自动亮度、自动旋转、指南针
- 支持自动熄屏及按键唤醒
- 自动读取并使用手机自身序列号

### ⚡ 充电与电源管理

- 修复插入充电器偶发不充电
- 修复充电状态显示延迟
- 修复电量100%与99%反复跳变
- 关闭机身白色呼吸灯

## 💻 全新通用完整线刷包

本次重新制作了完整离线线刷包，新用户无需安装任何旧版本。

- 6GB/8GB运存版本通用
- 根据实际存储容量自动分配空间
- 自带刷机工具及完整系统镜像
- 支持Windows一键线刷
- 自动识别设备及分区布局
- 自动读取本机序列号、Wi-Fi地址及传感器校准数据
- 支持兼容版本保留数据升级
- 支持刷机中断后继续安装
- 支持文件完整性校验
- 支持脱离电脑独立启动

## ⚠️ 目前已知问题

- 通话、短信尚未完整验证
- 目前实现的是轻休眠，整机深度休眠及续航仍需完善
- 部分场景存在掉帧及画面显示异常
- 部分第三方应用可能存在兼容性问题
- 天文壁纸存在显示兼容问题
- 锁屏音乐进度拖动等部分操作仍待验证
- 闹钟设置已修复，到点响铃仍待验证
- 个人热点目前仅验证单台设备连接
- Wi-Fi与个人热点无法同时使用
- 8GB版本目前最多使用6GiB内存
- 锁屏密码暂不提供数据分区加密
- USB重连偶尔可能出现异常

## 📦 刷机包信息

**适用机型：** 小米 MIX 2S（polaris）\
**系统版本：** iOS 16.5（20F66）\
**更新日期：** 2026.12.26\
**处理器：** 骁龙845\
**刷入方式：** Windows x64电脑线刷\
**刷机包：** HakiOS-MIX2S-20261226-Universal-Full.zip



首次刷入需要解锁BL，会清空手机全部系统及数据，请务必提前备份。通用包已完成离线校验，其他设备首次完整刷入仍待实测。



目前依然属于实验性移植，建议使用闲置设备体验，暂不推荐作为主力机

---

源码接入与验证范围：[专注模式和锁屏音乐](src/userland/FOCUS-MUSIC.md) · [闹钟](src/userland/TIMER-SERVICES.md) · [轻休眠](src/devices/polaris/NATIVE-IDLE.md) · [性能试验](src/experimental/scene-frequency/README.md)。

## 仓库内容

| 目录 | 内容 |
| --- | --- |
| [payloads](payloads/) | ARM64 引导程序 `loader.efi`、启动参数和内核版本标识 |
| [userland](userland/) | 按 `/polaris` 目录结构存放的 19 个用户态组件，包括相机、显示、亮度、传感器、无线网络和存储组件 |
| [src/cam](src/cam/) | 相机采集、软件 ISP、预览、拍照、H.264 视频和音频处理 |
| [src/devices/polaris/drivers](src/devices/polaris/drivers/) | 相机、闪光灯、触摸、按键与背光驱动 |
| [src/devices/polaris/network](src/devices/polaris/network/) | 蜂窝数据、Wi-Fi 与个人热点驱动、设置页面、网络服务和回归测试 |
| [src/drivers](src/drivers/) · [src/xnu](src/xnu/) | 电源、输入、存储、Wi-Fi、音频和显示相关内核源码 |
| [src/hakios-metal](src/hakios-metal/) | Adreno 图形渲染、计算、纹理和命令提交代码 |
| [src/userland](src/userland/) · [src/xnuloader](src/xnuloader/) | 锁屏、壁纸、分享、系统设置、传感器、充电显示及引导程序源码 |
| [src/experimental](src/experimental/) | 单独保存的场景调频与渲染优化试验源码及离线测试 |
| [scripts](scripts/) | Windows 安装脚本、设备检查工具和[2026.12.24 旧版完整包清单](scripts/manifest.json) |

这是针对 `polaris` 的组件和源码选集。构建完整系统还需要上游工程、对应工具链、设备固件和自行取得的系统文件。仓库没有打包 Apple IPSW、系统分区、个性化启动镜像或完整线刷包。上游对 Adreno 630 初始化表的组合授权仍有保留，因此这里也未分发合并内核。

## 校验仓库文件

在仓库根目录运行以下命令。校验只读取本地文件，无需连接手机。需要 Node.js 18 或更高版本。

```sh
node scripts/verify-repo.cjs
```

在 Linux 上也可以运行 `sha256sum -c SHA256SUMS`。[SHA256SUMS](SHA256SUMS) 覆盖仓库中除自身以外的所有发布文件。

## 旧版安装说明（仅适用于 2026.12.24 完整包）

> 2026.12.26 通用包请使用包内自带的安装脚本和使用说明。请勿混用下方旧版脚本、镜像或校验值。

本仓库的安装脚本使用 `HakiOS-MIX2S-20261224-Full.zip` 的原始镜像，内核标识为 `set24d`。如已单独取得该文件，可先在 PowerShell 中核对原始 ZIP 的 SHA-256。

```powershell
Get-FileHash -Algorithm SHA256 -LiteralPath .\HakiOS-MIX2S-20261224-Full.zip
```

```text
6634ff3ff168b2011a4a15967632638a598758864a8f4013bededf50453d0e8c
```

1. 确认设备为已解锁的 MIX 2S，使用 Windows x64 电脑并备份全部数据。完整解压线刷包，在**解压后的完整包目录**运行 `校验文件.cmd`。
2. 只连接一台手机，进入 Fastboot，运行 `只读检查.cmd`。检查设备型号、分区布局和安装模式。预检结束后手机会停在 Recovery。
3. 确认结果符合预期后，运行完整包中的 `一键刷入.cmd`。只有安装器识别到兼容的全空间布局时，才可输入 `UPDATE` 保留 Data。若出现 `ERASE-ALL-` 提示，继续操作会清空数据。
4. 遇到中断请保留原包和 `sessions` 目录。使用同一台电脑和手机运行 `继续未完成安装.cmd`，按提示核对恢复条件。

安装器从目标手机读取 Wi-Fi 地址、RTC 和传感器配置。请勿直接刷入 `loader.efi` 或通用启动模板，也不要混用其他机型、版本或分区布局的文件。第二台设备的首次完整安装尚未验证，USB 重连也可能中断安装。

### 使用本机序列号

原 ZIP 内的脚本仍会使用原引导程序。要使用新版，请在**本仓库根目录**打开 PowerShell，把下方路径换成已解压并校验过的原完整包目录。保留原包不动，使用仓库脚本代替上面的 `只读检查.cmd` 和 `一键刷入.cmd`。

```powershell
$env:HAKIOS_PACKAGE_ROOT = 'D:\HakiOS-MIX2S-20261224-Full'
node scripts/full-installer-charging.cjs --verify
node scripts/full-installer-charging.cjs --check
```

确认安装模式和备份后，运行 `node scripts/full-installer-charging.cjs --install`。首次安装仍会清空数据，兼容布局可选 `UPDATE`。中断后用同一版脚本和原包执行 `node scripts/full-installer-charging.cjs --resume`。旧版安装会话请使用原版脚本恢复。

安装器核对 Fastboot 和 Recovery 的序列号，并把本机值保存在个性化 Boot 的 `device.serial` 条目中。开机时优先使用 UFS 读数，固件未提供该接口时使用此条目。USB 控制通道仍名为 `xnuloader`，可用 `node scripts/usb-control.cjs status` 查看本机序列号。请勿分享个性化 Boot、备份或 `sessions` 目录。序列号变化可能影响依赖设备标识的应用。

离线测试可运行 `node scripts/test-device-serial.cjs`。设置上述环境变量后还会在内存中测试原版启动模板的个性化流程。Linux 下运行 `python3 src/devices/polaris/tests/test-board-serial.py` 可检查 UFS 取值与回退逻辑。

## 开发与来源

上游基线为 [Luoxueowo/hakios-xnu-kernel](https://github.com/Luoxueowo/hakios-xnu-kernel/tree/07d583c71859fe07caa384254e8105dc495b8998)，内核基于 `xnu-8796.121.2`。

[壁纸与分享补丁](src/userland/wallpaper-sharing.patch)适用于上游工程根目录，[待机调度补丁](src/xnu/polaris-standby-sched.patch)适用于 XNU 源码根目录。配套源码位于 `src/`，离线测试见[设备测试](src/devices/polaris/tests/)、[网络测试](src/devices/polaris/network/tests/)和[界面测试](src/userland/tests/)。

在装有 Bash、Python 3、Clang 和 LLD 的 Linux 环境中，可用占位设备树检查引导程序能否编译。该命令生成的文件仅供编译检查，无法引导 iOS。

```sh
cd src/xnuloader
PLACEHOLDER=1 ./build.sh
```

各部分的来源和许可见 [NOTICE](NOTICE)、[LICENSE](LICENSE) 与 [LICENSE.APSL](LICENSE.APSL)。本项目为非官方移植，仅供开发与研究。
