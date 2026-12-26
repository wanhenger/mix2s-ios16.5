# 原生闹钟设置

Polaris 启动盘覆盖了系统的 LaunchDaemons 目录。缺少 `com.apple.mobiletimerd.plist` 时，系统卷上虽然有原生程序，时钟应用仍无法连接闹钟服务。

将 `stage-timer-services.py` 放入上游 `userland/`，在已包含分享服务的构建入口应用 `timer-services.patch`。脚本从自行取得的 iOS 16.5 系统文件生成启动盘服务配置；不分发 Apple 的程序或配置文件，不修改闹钟数据库。它保留原生启动、时间变化及解锁事件，重启时可加载已有闹钟。

执行 `python3 src/userland/tests/test-timer-services.py` 可离线检查服务配置保持完整、重复构建一致，以及程序缺失时拒绝生成配置。

该源码修复已在 MIX 2S 临时启动中得到用户确认，闹钟设置恢复。到点响铃和关机唤醒尚未验证。仓库内原完整包和预编译组件未包含此项修复，需要重新构建启动盘。
