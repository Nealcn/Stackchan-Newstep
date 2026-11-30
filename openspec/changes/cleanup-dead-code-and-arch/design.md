# Design

## Context

- 本 fork 仅保留两个板目录：`main/boards/m5stack-core-s3/`（实际使用）与 `main/boards/common/`（公共基类）。
- 构建配置为 `esp32s3`、`CONFIG_USE_AUDIO_PROCESSOR=y`、自定义唤醒词、热点配网；`CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING`、`CONFIG_USE_AUDIO_DEBUGGER`、`CONFIG_USE_WECHAT_MESSAGE_STYLE` 均未启用。
- 审计依据：源码引用图、`main/CMakeLists.txt` 的 `file(GLOB)` 选择、最终 ELF 的 `nm --defined-only` 符号表、map 文件与各 `.obj` 体积。
- 关键事实：`main` 组件使用 `WHOLE_ARCHIVE` 链接，但 `--gc-sections` 仍会剥离不可达代码；因此“编译但不可达”的模块消耗的是构建时间与产物体积，而非镜像 flash。
- 已落地的第一批删除把镜像从 `0x3f6b90` 降到 `0x3f0980`（−25,872 字节），证明 WHOLE_ARCHIVE 下仍存在可回收的镜像占用。

## Goals / Non-Goals

**Goals:**

- 清空单板构建中所有不可实例化的源文件与构建分支。
- 修复已审计确认、可在正常使用中触发的运行时缺陷。
- 把固件余量恢复到可安全继续开发与 OTA 的水平。
- 在不改变行为的前提下拆分超长文件，降低后续维护成本。

**Non-Goals:**

- 不改变设备状态机的迁移语义（`Connecting → Speaking` 等）。
- 不调整 `Settings` 在 NVS 写入失败时的处理策略。
- 不重构协议层、音频算法或 LVGL 渲染逻辑。
- 不引入新板型、不恢复已删除的红外功能。

## Decisions

**D1：不可达模块一律删除，不用 `#ifdef` 屏蔽。**
本 fork 只有一个板目录，被删模块在可预见范围内不会重新启用；git 历史可完整恢复。用 `#ifdef` 保留会让构建配置继续承担 100+ 个板型分支的维护成本。

**D2：保留 `sdkconfig.defaults.esp32s3`。**
该文件不是孤儿：ESP-IDF 按 target 自动加载 `sdkconfig.defaults.<target>`，当前 `sdkconfig` 中 `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=3` 等值即来自它，并覆盖了 `sdkconfig.defaults` 中的同名项。仓库卫生审计曾将其判为孤儿，属误判。

**D3：开机 I²C 扫描改为 Kconfig 调试开关。**
新增 `CONFIG_STACKCHAN_I2C_DETECT`（默认 `n`），同时包裹 `I2cDetect()` 的实现与调用。保留诊断能力，默认路径零成本。

**D4：音频互斥沿用上游同族实现。**
`cores3_audio_codec` 是 `box_audio_codec` 的派生副本，后者在 `Read`/`Write` 中使用 `std::lock_guard<std::mutex>`；本次按同一模式补齐，避免自创同步机制。读、写分属不同任务且无嵌套调用，不存在递归加锁风险。

**D5：保留 `main/boards/common/blufi.*`。**
该模块当前不参与编译，对镜像零成本；它是 `CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING` 对应的可选配网路径。删除它会移除一个仍可启用的构建选项，收益仅为仓库整洁，故保留。声波配网（acoustic）则不同：其唯一调用点已随功能被移除，因此连同 Kconfig 选项一并删除。

**D6：删除 `emote_display`、`Twemoji32/64`、`RgbLcdDisplay`/`MipiLcdDisplay`。**
四者在最终 ELF 中均为 0 符号，且本板从不实例化；`assets.bin` 中的表情集合以运行时数据加载，不依赖这些 C++ 类。删除后同步移除 `assets.cc` 中恒为 `nullptr` 的 `dynamic_cast` 分支。

**D7：`AudioDebugger` 保留类，条件编译调用点。**
`CONFIG_USE_AUDIO_DEBUGGER` 是有效的上游调试功能；默认关闭时不应在音频热路径上每次分配并调用空实现。用同一宏包裹 `audio_service.cc` 中的分配与 `Feed()` 调用，开关打开时行为不变。

**D8：文档清理以“删除上游遗留、标注历史文档”为界。**
`README_zh.md`、`README_ja.md` 与仅被其引用的 `docs/v1/`、`docs/mcp-based-graph.jpg` 属于上游多板介绍，直接删除；`docs/开发计划.md` 等红外时代的规划文档保留但在文首加历史横幅，因为它们记录了真实的决策过程。

**D9：板型收敛保留唯一可解析分支。**
`scripts/release.py` 通过解析 `main/CMakeLists.txt` 中的 `if(CONFIG_BOARD_TYPE_...)` 与 `set(BOARD_TYPE "...")` 来定位板型配置。收敛时必须保留 `CONFIG_BOARD_TYPE_M5STACK_CORE_S3` 分支的原始结构，删除其余 146 个 `elseif` 分支；Kconfig 中同样保留该选项及其依赖，删除其余板型选项与不可达子菜单。

**D10：超长文件拆分采用“纯移动”策略。**
`m5stack_core_s3.cc` 的 avatar 渲染器、MCP 工具注册与外设驱动拆分时不改写逻辑、不重命名符号、不调整初始化顺序；以符号集合与镜像尺寸作为等价性证据。任何需要改动逻辑的整理都推迟到单独变更。

**D11：修复假超时必须连带审查依赖它的判据。**
用 pong 刷新 `last_incoming_time_` 修掉了「常在线通道空闲 120s 被误判超时」，但 `CanEnterSleepMode()` 原本以 `!IsAudioChannelOpened()` 作为休眠判据 —— 而那条路径**正是靠这个假超时才能通过**，修掉后设备永远睡不着。这是典型的「修 A 暴露依赖 A 的 B」。教训：修掉一个被多方依赖的假象时，必须检索该假象的所有消费者，把「假象被依赖」的地方一并改成真实判据。此处改用 `tts_start_pending_`（推送刚到、音频还在路上的瞬态），语义上对应「会话进行中」，而非「通道开着」。

**D12：唤醒词阈值必须以实测概率分布为依据。**
实测真实喊话的概率值仅 0.386~0.402，而原阈值 0.20 余量不足一倍，普通语音容易越过。阈值调整不靠猜测，而是先从日志采集 `prob=` 样本，再据此选择有明确余量的值。同时定位到更根本的缺陷：`Stop()` 未清理 MultiNet 内部滑动窗口状态，导致普通语音被续接成唤醒词命中 —— 阈值调整只是缓解，状态清理才是根因修复。

## Risks / Trade-offs

- **删除被间接引用的符号导致链接失败** → 每次删除后立即执行 `idf.py build`；失败即回滚该组。
- **Kconfig 大规模删减引入语法/依赖错误** → 修改后先 `idf.py reconfigure` 再全量构建；检查 `CONFIG_BOARD_TYPE_M5STACK_CORE_S3=y` 仍生效。
- **拆分引入行为漂移** → 仅移动代码；对比拆分前后的 `nm` 符号集合与镜像尺寸，差异应可解释。
- **构建通过但真机行为异常** → 每阶段末尾执行冒烟清单（开机、唤醒、对话、触摸、舵机、拍照、OTA 检查）。
- **删除文档丢失信息** → 被删文档均可从 git 历史恢复；不可恢复的决策记录改为加横幅保留。
- **修掉一个被依赖的假象引发连锁故障** → 见 D11；修复假超时后必须检索其全部消费者，逐个改为真实判据，并做真机验证（本次靠真机日志发现设备无法休眠，而非构建期可见）。

## Migration Plan

1. 核验已落地改动并记录基线（镜像尺寸 + ELF 符号快照）。
2. 清理剩余不可达模块，构建并记录尺寸变化。
3. 仓库卫生清理，单独提交，便于审阅。
4. 运行时缺陷修复，按缺陷逐条提交，每条附构建验证。
5. 构建配置收敛，先小范围验证 `release.py` 与 `idf.py reconfigure`。
6. 架构拆分，最后执行，保持纯移动。
7. 全量构建 + 真机冒烟，确认镜像余量与行为。
8. 回滚策略：每阶段独立提交，任一阶段异常可按提交粒度回退，不影响前序阶段。

## Open Questions

（无。所有会影响任务拆分的决策已在上文确定。）
