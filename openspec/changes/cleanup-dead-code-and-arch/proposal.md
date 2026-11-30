# Proposal

## Why

本仓库是 xiaozhi-esp32 多板基线的单板定制分支，只服务 M5Stack Core S3（StackChan K151）。但源码树与构建系统仍保留上游的多板、多编解码器、多显示实现：审计确认 49 个源文件在本板永不实例化（最终 ELF 中 0 个符号，`--gc-sections` 已全部剥离），`main/CMakeLists.txt` 仍有 146 个板型分支，`main/Kconfig.projbuild` 仍有 147 个板型选项，而固件分区一度只剩 1% 余量（约 37 KB）。

与此同时，审计在活跃代码中发现了若干可触发的运行时缺陷：开机无条件扫描全部 128 个 I²C 地址（最坏 +25 秒启动并刷屏）、PY32 I²C 设备句柄重复注册、音频采集与播放共用 I²S 却缺少互斥、显示对象析构路径重复释放、定时器回调可能落在已销毁对象上。

这些遗留物不改变功能，只增加编译时间、扩大维护面，并把真实缺陷掩盖在噪声里。现在清理的收益是：恢复固件余量、缩短构建时间、降低后续改动与 OTA 的回归风险，并为项目建立第一份可验证的规范基线。

## What Changes

**已完成（已在工作区落地但尚未提交，随本变更一并交付）**

- 删除 49 个本板永不实例化的源文件：7 个音频编解码器、3 个 LED 驱动、13 个 `boards/common` 板级/外设模块、`oled_display`、`lamp_controller.h`。
- 同步裁剪 `main/CMakeLists.txt`，移除上述条目及悬空的条件编译块。
- 移除 `USE_ACOUSTIC_WIFI_PROVISIONING` 配置项及其唯一实现调用点。
- 收窄 `.gitignore`：不再忽略 `.github/` 与 `dependencies.lock`；忽略 `.memory/`、`.claude/`、`.scratch/`、构建产物、编辑器残留与系统垃圾文件。
- 缺陷修复：开机 I²C 扫描改为默认关闭的 `CONFIG_STACKCHAN_I2C_DETECT`；`InitializePy32LedDevice()` 幂等化；CoreS3 音频编解码器补上与同族实现一致的 `data_if_mutex_`。
- 构建验证：`xiaozhi.bin` 从 `0x3f6b90` 降至 `0x3f0980`（−25,872 字节），`ota_0` 余量由 1% 升至 2%。

**已完成（第二批）**

- 清理剩余“编译但不可达”的模块：`emote_display`、`emoji_collection` 中的 `Twemoji32/64`、`lcd_display` 中的 `RgbLcdDisplay`/`MipiLcdDisplay`。
- 仓库卫生：移除上游遗留的 `README_zh.md`/`README_ja.md` 与仅被其引用的 `docs/v1/`、`docs/mcp-based-graph.jpg`；移除未启用的 `partitions/v2/`；把红外时代的过期规划文档标注为历史；清理随声波配网一起废弃的脚本。
- 运行时缺陷修复：`~LcdDisplay` 重复释放、`subtitle_timer_` 悬空回调、`protocol_` 跨任务释放后访问、`BehaviorCfg` 数据竞争、`McpServer::tools_` 并发遍历、跨任务非原子标志、`Camera` 缺少虚析构、`HttpClient` 析构竞态导致的 Interrupt WDT 重启循环。
- 触摸误触修复：FT6336 长按改用净位移、I²C 读失败跳过该帧、区分“舵机动作结束”与“电容基线稳定”、播报期间不判定摸头、人脸跟踪期守卫改用真实跟随标志。
- 唤醒词误触修复：`Stop()` 清理 MultiNet 内部窗口状态、结果遍历不再漏记录、阈值 0.20 → 0.30。
- 常在线通道修复：`IsTimeout()` 去掉日志副作用，改用 pong 刷新存活时间。
- 构建配置收敛：146 个板型分支与 147 个板型选项收敛为唯一 `M5Stack Core S3`，`scripts/release.py` 仍可解析。
- 架构拆分（行为不变）：`shizhou_avatar` 渲染器与板级驱动拆出为独立文件；清理 `lcd_display.cc` 中未启用的 WeChat 消息样式分支。

**待完成**

- 真机冒烟验证：完整对话、触摸互动、舵机动作、拍照存卡、OTA 检查，确认无崩溃与误触。
- 板级 MCP 工具注册迁出（需先为 `M5StackCoreS3Board` 建立声明头文件，属结构性重构）。

**不在本次范围**

- 状态机语义变更（例如允许 `Connecting → Speaking`）与 `Settings` 失败路径策略调整——两者都会改变可观察行为，需单独提案与批准。
- 新功能、协议变更、硬件适配、OTA 服务器切换。

## Capabilities

### New Capabilities

- `device-runtime-integrity`: 启动时延有界、外设初始化幂等、音频采集/播放并发安全、显示与协议对象生命周期安全。
- `firmware-build-budget`: 固件镜像适配 `ota_0` 分区并保留升级余量；构建只纳入当前板卡实际使用的源码。

### Modified Capabilities

（无。项目此前没有已归档的主规范。）

## Impact

- **代码**：`main/`——已删 49 个文件；待处理 `display/emote_display.*`、`display/lvgl_display/emoji_collection.*`、`display/lcd_display.*`、`audio/audio_service.cc`、`audio/processors/audio_debugger.*`。
- **构建**：`main/CMakeLists.txt`、`main/Kconfig.projbuild`、`.gitignore`；`dependencies.lock` 改为纳入版本控制。
- **文档与仓容**：`README_zh.md`、`README_ja.md`、`docs/v1/`、`docs/mcp-based-graph.jpg`、`partitions/v2/`、`scripts/acoustic_check/` 等。
- **运行时**：不改变对外语音交互、MCP 工具集合与硬件行为；仅移除开机调试扫描并修复缺陷路径。
- **验证**：每次改动后 `idf.py build` 必须通过；用 `nm --defined-only` 对比 ELF 符号集合，确认删除项为 0、保留项不变；真机冒烟覆盖开机、唤醒、对话、触摸、舵机、拍照。
