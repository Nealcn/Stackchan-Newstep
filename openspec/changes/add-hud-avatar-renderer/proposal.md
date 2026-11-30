# Proposal

## Why

设备当前的视觉表达只有程序化「表情脸」：26 种预设表情以图元实时绘制，刻画的是**离散情绪**。但它无法表达「设备正在说话」这一连续状态——说话时屏幕内容与待机时没有本质区别，且表情脸偏卡通，与机身机械感不匹配。

新增一个**环形 HUD 渲染层**（静态刻度环 + 8 段进度弧 + 中心辉光点阵 + 语音包络驱动），提供与仪表/雷达同源的视觉语言：说话时随音量起伏、点阵随包络呼吸。它与现有表情脸**并存**、可运行时切换，不替换任何现有能力。

之所以现在做，是因为刚刚完成的项目整理（`cleanup-dead-code-and-arch`）已经把固件余量、构建配置与真机验证流程理顺，此刻是引入图形渲染这类高风险改动的合适起点；且改动被严格限制在显示层，不触碰协议、音频管线、舵机、状态机与分区表——最坏情况可退回原表情脸。

## What Changes

新增独立渲染器 `HudRenderer`，分四阶段交付，每阶段单独烧录、单独验收、单独回滚：

- **阶段 0（基线测量）**：加入周期性内存日志，测量改动前的 PSRAM 曲线与复位基线。基线不平则不进入阶段 1。
- **阶段 1（静态层）**：刻度环 + 导引环，静态层开机绘制一次；每帧只重画脏区（内圆 + 弧带，约全屏 32%）。
- **阶段 2（弧与点阵）**：8 段进度弧 + 78 点中心辉光；预烘高斯贴片、固定相位抖动抗色带。
- **阶段 3（语音包络）**：音频任务只算 RMS 写入原子变量，渲染侧读取并做 attack/release 平滑。
- **阶段 4（模式切换）**：`face | hud | auto` 三态持久化，MCP 工具 `self.screen.set_face_mode` 切换；`auto` 模式下收到表情指令时短暂切回表情脸。

**明确不做**：不动 `srmodels.bin` 与 model 分区、不动字库、不改 LVGL 定时器周期（保持 50ms/20fps）、不新增 FreeRTOS 任务、不引入第三方渲染库、不删除现有表情渲染器。

**BREAKING**：无。现有 MCP 工具 `self.face.set_emotion` 的语义与对外接口保持不变。

## Capabilities

### New Capabilities

- `hud-avatar-renderer`: 环形 HUD 渲染层的绘制行为、资源归属、线程边界，以及与现有表情脸的并存与切换契约。

### Modified Capabilities

（无。现有在途变更 `cleanup-dead-code-and-arch` 的能力路径为 `device-runtime-integrity` 与 `firmware-build-budget`，本变更不改变其需求；`ota_0` 余量因新增代码下降属实现结果而非需求变更。）

## Impact

**代码**

- 新增 `main/boards/m5stack-core-s3/hud_renderer.{h,cc}`
- 修改 `main/boards/m5stack-core-s3/shizhou_avatar.h`：暴露 canvas 访问器、接入 HUD tick
- 修改 `main/boards/m5stack-core-s3/m5stack_core_s3.cc`：HUD 初始化挂接、`self.screen.set_face_mode` 工具、基线日志
- 修改 `main/audio/audio_service.cc`：播报路径计算 RMS 包络

**资源**

- 新增 PSRAM 约 153.6 KB（静态层缓冲）
- 新增代码约 400 行（估 15–25 KB 机器码）

**与既有方案的偏差**（均已在本机代码中核实）

| 项 | 方案文档 | 实际情况 |
|---|---|---|
| 表情渲染类位置 | `m5stack_core_s3.cc` | `shizhou_avatar.h`（整理阶段已拆出） |
| canvas 缓冲类型 | `uint16_t*` | `uint8_t*`（LVGL RGB565 原始字节） |
| 阶段 0 日志挂点 | `M5StackCoreS3Board::Start()` | 该方法不存在，板类在构造函数内完成初始化 |
| `ota_0` 可用余量 | 113,824 B | 60,640 B（整理阶段修复占用了一部分），仍可容纳预估的 15–25 KB |
| 变更记录文件 | `STACKCHAN_CHANGES.md` | 该文件不存在，沿用仓库既有约定 `BUGFIX.md` |

**风险面**

- 帧预算：SPI 满帧 30.7ms @40MHz，50ms 周期内留给渲染约 19ms
- 线程边界：音频任务绝不允许触碰 LVGL 或画布缓冲
- 内存：静态层分配失败必须降级退回表情脸，不得崩溃
