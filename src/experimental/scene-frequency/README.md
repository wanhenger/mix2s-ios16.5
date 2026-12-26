# 场景调频与渲染优化（试验）

本目录保存已完成临时启动验证的 scn06 源码覆盖层，独立于仓库原有稳定源码。加入按负载降频、交互短时提频、帧耗时反馈和低优先级任务调度。温控、熄屏和传感器失效保护保留。

接入时先应用仓库现有的 `src/xnu/polaris-standby-sched.patch`，再在 XNU 源码根目录应用 `interactive-sched.patch`；其余文件按相对路径覆盖上游。策略头文件需与既有驱动构建流程一起放入 `bsd/dev/`。不能只替换 CPU 驱动而遗漏调度器及显示反馈。

在原有已验证的 slp13 启动参数基础上，试验配置使用 `cpufreq_interactive=3 cpufreq_scene_touch=2400 cpufreq_frame=1 adreno_perf=7 metal_gmem=1 metal_gmem_draws=0`。这些参数选择现有 GPU 渲染路径，未改变 GPU 固件、电压或档位表。

同机四轮对比中，桌面和负一屏平均帧率略有改善，部分长帧指标变差，尚未达到稳定 60 FPS。通过五次睡眠/唤醒和无诊断组件启动检查；仅作 RAM 临时试验，未作为永久安装版本，也未验证整机续航。

离线测试需要 Linux、Python 3 和带 ASan/UBSan 的 Clang：

```sh
python3 src/experimental/scene-frequency/tests/test-frame-feedback.py
```

测试执行实际调频函数，覆盖交互门槛、超时回落、温控、熄屏和传感器异常，不连接手机。未选中的后续试验不包含在本目录。
