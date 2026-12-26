# 专注模式与锁屏音乐

补齐启动覆盖目录中遗漏的原生服务，修复专注模式无法正常工作、定时后不自动关闭，以及锁屏音乐卡片缺失或显示白色的问题。

将三个 `stage-*-services.py` 脚本放入上游 `userland/`，在已接入 `timer-services.patch` 的构建入口应用 `focus-music-services.patch`。脚本读取自行取得的匹配系统文件，保留原生服务事件与配置，不包含 Apple 程序或原生 plist。原预编译组件和完整线刷包尚未更新。

- 专注模式：开启、关闭及两次独立的到期自动关闭测试通过，已安装并验证正常启动。
- 锁屏音乐：网易云、QQ 音乐的封面、标题、进度显示和暂停/继续已验证；QQ 上一首/下一首、网易云下一首已验证。正式候选通过临时启动，尚未永久安装。
- 进度拖动结果、网易云上一首尚未完整验证；仍有画面伪影，不能据此认定显示问题全部解决。

离线检查：`python3 src/userland/tests/test-focus-services.py`、`python3 src/userland/tests/test-alarm-services.py`、`python3 src/userland/tests/test-liveactivities-services.py`。
