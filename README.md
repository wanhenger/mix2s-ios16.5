# 小米 MIX 2S · iOS 16.5

为小米 MIX 2S（`polaris`，骁龙 845）移植 iOS 16.5（`20F66`）。项目基于 HakiOS 和 XNU，采用 UEFI 引导，屏幕配置为 1080 × 2160、3 倍缩放。

> **刷机前请先备份。** 首次安装或转换分区布局会清空 Android、其他系统及原有 iOS 数据。GitHub 的 **Download ZIP** 只提供本页列出的源码和组件，无法直接刷入手机。

## 修复与可用功能

以下为同一台 MIX 2S 的分阶段实测结果，汇总本次及此前修复。最新服务修复与性能试验提供源码，仓库预编译组件及原完整线刷包尚未全部更新。

| 功能 | 修复与可用情况 |
| --- | --- |
| 锁屏音乐 | 修复卡片不显示和白色空卡片。网易云、QQ 音乐可显示封面、标题与进度，暂停/继续及部分切歌已验证，当前为临时启动验证。 |
| 专注模式 | 修复服务缺失和到期不自动关闭，开关与定时关闭已验证。 |
| 闹钟 | 修复无法保存闹钟，新增、读取、启用和删除可用。 |
| 本机序列号 | 可读取并使用手机自身序列号，安装与恢复时核对设备身份。 |
| 手电筒 | 修复亮度调节无效和偶尔不亮，四档亮度与连续开关可用。 |
| 锁屏与壁纸 | 数字密码设置、解锁和照片壁纸保存可用，修复时钟及小组件显示异常。 |
| 桌面与输入 | 修正键盘和控制中心布局，数字/符号切换、图标拖动及大小调整可用。 |
| 分享与相册 | 修复分享面板空白和复制粘贴异常，相机预览、截图和相册可用。 |
| 充电与待机 | 修复偶发不充电、充电状态刷新慢和熄屏高负载，关闭白色呼吸灯。熄屏关核、低频及按键/定时唤醒已验证。 |
| 屏幕与传感器 | 自动亮度、自动旋转、指南针、自动熄屏和按键唤醒可用。 |
| Wi-Fi 与蓝牙 | 修复 Wi-Fi 开关和蓝牙名称显示异常，Wi-Fi 联网及重启后首次解锁自动重连已验证。 |
| 蜂窝数据与热点 | 归属网 LTE 数据可用，个人热点已测试单台设备接入；热点与普通 Wi-Fi 需切换使用。 |
| 性能优化（试验） | 增加按需调频与渲染策略试验，平均帧率略有改善，仍有长帧，尚未达到稳定 60 FPS。 |

通话、短信、闹钟到点响铃和整机续航改善尚未验证；锁屏音乐进度拖动与部分切歌仍待验证。锁屏密码提供软件锁屏，不加密数据分区。休眠目前为保留主核的轻休眠，未实现整机深睡。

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
| [scripts](scripts/) | Windows 安装脚本、设备检查工具和[完整包清单](scripts/manifest.json) |

这是针对 `polaris` 的组件和源码选集。构建完整系统还需要上游工程、对应工具链、设备固件和自行取得的系统文件。仓库没有打包 Apple IPSW、系统分区、个性化启动镜像或完整线刷包。上游对 Adreno 630 初始化表的组合授权仍有保留，因此这里也未分发合并内核。

## 校验下载内容

在仓库根目录运行以下命令。校验只读取本地文件，无需连接手机。需要 Node.js 18 或更高版本。

```sh
node scripts/verify-repo.cjs
```

在 Linux 上也可以运行 `sha256sum -c SHA256SUMS`。[SHA256SUMS](SHA256SUMS) 覆盖仓库中除自身以外的所有发布文件。

## 已有完整线刷包时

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
