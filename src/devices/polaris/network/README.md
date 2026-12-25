# MIX 2S 蜂窝数据与个人热点

本目录收录 `net004` 的蜂窝数据与个人热点源码，以及 `wsp02` 的 Wi-Fi 发送队列优化，适用于 `polaris` 和 iOS 16.5（20F66）。仓库根目录的预编译组件与完整包说明仍对应 `set24d`。要在手机上使用新功能，需要将这里的驱动和用户态组件一起集成到匹配的 HakiOS 工程。

## 使用与限制

1. 在“设置 → 蜂窝网络”中手动打开“蜂窝数据”。系统在 SIM 已注册到归属网且分组服务可用时请求 IPv4 会话。测试可能产生流量费用。
2. 手机显示“已获取 IPv4 地址”后，打开“设置 → 个人热点 → 允许其他人加入”。开启热点会断开手机原来的 Wi-Fi 连接。
3. 在另一台设备上选择 `MIX 2S`，输入个人热点页显示的密码。目前支持一台设备、2.4 GHz、WPA2 和 IPv4。关闭热点后可以修改密码。
4. 关闭蜂窝数据或失去上行连接时，手机会停止共享。热点退出可能需要几秒。重启后数据与热点均默认关闭，网络服务每次启动会生成新密码。

2026 年 12 月 25 日，在一台 MIX 2S 上手动验证了普通 Wi-Fi 收发、归属网 LTE 数据、热点启停和单台客户端共享。客户端完成 WPA2 认证、取得 DHCP 租约，手机收到了该客户端的 IPv4 回包。同一镜像写入启动分区后，正常启动、Wi-Fi 连接、LTE 注册和默认关闭状态均已复核。未测试多设备共享或其他运营商。本次不涉及通话功能验证。

## 代码入口

| 位置 | 作用 |
| --- | --- |
| [drivers/modem](drivers/modem/) | 通过独立的 WDS 客户端申请数据会话。IPA 将蜂窝流量送到 `en1`，热点网关负责 DHCP、ARP 和 IPv4 地址转换。 |
| [drivers/wifi](drivers/wifi/) | 串行处理 Wi-Fi 客户端和热点之间的模式切换，维护连接与断开状态。 |
| [ath10k](ath10k/) · [build-ap.py](build-ap.py) | 将热点广播、WPA2 握手和数据收发接入 WCN3990 驱动，并在撤钥超时后清理旧引用。 |
| [userland](userland/) · [LaunchDaemons](LaunchDaemons/) | 设置页通过本地套接字请求 `mobile-netd` 操作开关。服务检查调用方，并通过 IPConfiguration 配置 `en1`。 |
| [tests](tests/) | 在主机上回放数据会话、IPA、DHCP、Wi-Fi 队列拥塞、热点模式切换及转发场景。 |

初始化 IPA 时，驱动从发出请求起计算 30 秒超时，并只读映射经过范围检查的共享过滤表。`mobile-dhcp.m` 使用 MIG 回复端口请求 DHCP。排查时可以分别检查 `en1` 配置、热点租约和 IPv4 回包。客户端通过认证仅表示无线连接已建立。

## 离线测试

在 Linux 或 WSL 的仓库根目录运行以下命令。需要 Python 3、Clang 和 AddressSanitizer、UndefinedBehaviorSanitizer 运行库。测试使用临时目录和模拟系统接口，无需连接手机、SIM 卡或固件。

```sh
python3 -B src/devices/polaris/network/tests/run.py
```

这些测试覆盖协议处理和状态切换。完整的无线固件启动、WPA2 握手及运营商接入仍需在目标设备上验证。

## 接入已有构建环境

在仓库根目录设置 `NET`，并创建独立输出目录。`WIRELESS_TREE` 指向已准备好 WCN3990、ath10k、XNU 和构建工具的外部源码树。若普通 Wi-Fi 的修改尚未合入，可给 `build-ap.py` 增加 `--station-overlay` 参数并指定含 `wifi/` 与 `xnu-deps/build/ath10k/src/` 的覆盖目录。

```sh
NET="$PWD/src/devices/polaris/network"
OUT="$(mktemp -d)"
python3 -B "$NET/build-ap.py" "$WIRELESS_TREE" "$OUT/wireless"
```

按 [modem/conf](drivers/modem/conf) 注册驱动，将 `drivers/` 下的覆盖文件合入匹配的内核树。同步 `polaris_ipa_path.h` 到 XNU 的 `bsd/dev/`，并在内核构建中使用新生成的 `ath10k.o`。`hakios.ipa-firmware.c` 需要从目标设备的固件单独准备。本仓库未提供固件、校准数据或完整内核。

用户态构建需要带 `xnu-env.sh` 的 HakiOS 工程、iPhoneOS 16.5 SDK、Theos 和 `ldid`。设置 `HAKIOS_TREE` 和 `THEOS` 后，在同一终端运行以下命令。

```sh
cp -R "$NET/userland" "$OUT/userland-source"
(cd "$HAKIOS_TREE" && bash "$NET/userland/build-mobile.sh" "$THEOS" "$OUT")
```

将 `cellular.dylib`、`mobile-netd` 和 [启动配置](LaunchDaemons/org.hakios.mobile-netd.plist) 分别放入目标文件系统的 `/polaris/cellular.dylib`、`/polaris/bin/mobile-netd` 和 `/polaris/LaunchDaemons/`。设置页依赖已有的 Preferences 加载配置。打包时需要保持程序执行权限和启动配置的所有者、权限正确。
