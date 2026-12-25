# Proposal

## Why

`muse-stackchan-board-features`（提交 `9a9e10c`）落地后经逐条评审，发现一处偏离 spec 的功能性 bug（堵转时误把另一轴也 hold）、一处并发架构问题（esp_timer 任务获取主线程 UART 事务持有的 `bus_mtx_`）、一处双真值冗余（`low_batt_cut_` 在 board 与 servo 各存一份）、两套动作编号（`PostMain` 的 0/1/2 与 `HeadAction` 的 1/2/3/4）以及若干小重复。这些都在本次刚新增的代码里，趁上下文最新一并修正，避免后续基于错误行为继续叠加功能。

## What Changes

- **堵转只 hold 堵转轴**（修 bug，对齐 `servo-stall-protection` 既有要求）：`PollStall()` 判定某轴堵转时只把该轴目标写为当前位置；另一轴保留原 `goal_raw`，不再被拽停在半路。
- **`low_batt_cut_` 单一真值**：以 `StackChanServo::low_batt_cut_` 为准；board 侧 `IsLowBattCut()` 在 `servo_ok_` 时读 `servo_.IsLowBattCut()`，`!servo_ok_`（舵机初始化失败）时回退 board 本地标志（LED 路径仍可用）；删除重复状态与 `ServoRecoveryLoop` 的反向补写。
- **stall 状态原子化，`CheckStallTimeout` 锁外判断**：`stalled` / `stall_ms` / 窗口字段不再要求 esp_timer 任务取 `bus_mtx_`；`BoardMaintenanceTick` 中的 100 ms 超时检查不再与主线程 UART 事务（最坏 4×30 ms）争锁。语义保持"距上次堵转 ≥5 s 自动解除"，解除顺序为超时解除 → 反向回撤解除 → 窗口夹取。
- **动作编号统一**：`PostMain` 的 gesture 分派直接使用 `HeadAction` 枚举值（1=nod / 2=shake / 4=look_around）并 `switch`，未知值不再被兜底当成 `look_around`；`self.servo.telemetry` 的注册与处理器归位到同一区块（行为不变，仅可读性）。
- **小重复清理**：三处限流告警（`WriteGoalLocked` torque-on / MoveTo 无应答、`ReleaseTorqueLocked`）抽成 throttled-warn helper；多份"填 12 灯 + `Py32SetLedFrame`"抽 `FillLedFrame(uint16_t)`；`self.led.auto` 与 `kOpLedAuto` 共用恢复自动灯的函数。
- **记录**：`STACKCHAN_CHANGES.md` 追加本次修订条目（含修复点、行为差异、验证结果）。

**Out of scope**：不拆 `m5stack_core_s3.cc` 单 TU 巨型文件（留给 `cleanup-dead-code-and-arch`）；不碰 `fx_arbiter` 的 `kLed` 语义；不动 `body_look_active_`/`body_lights_active_` 双记账（到期检测需要状态记忆，留待后续再评估）；不新增/改名任何 MCP 工具或参数；不改变堵转阈值、卸力时机、灯语亮度公式、`hold_s` 语义；不改 `batt_timer_` 在 esp_timer 回调里做 I2C 的既有做法（既有代码，另行处理）。

## Capabilities

### New Capabilities

（无：本次为 bug fix + 行为保持的内部重构，不新增需求；`servo-stall-protection` 等要求的期望行为已由前一个 change 定义，本次实现对齐它。）

### Modified Capabilities

（无）

> 本 change 在 `.openspec.yaml` 设置 `skip_specs: true`：所有修正后的行为与 `muse-stackchan-board-features` 既有 spec 的要求一致，不改变任何 requirement 文本。

## Impact

- 代码：仅 `main/boards/m5stack-core-s3/m5stack_core_s3.cc`；文档 `STACKCHAN_CHANGES.md`。
- 无 API/协议/MCP 工具/参数/配置项变化；无 NVS 变化；无新任务、无 LVGL 改动。
- 固件体积预计略降（去重后），需重新编译核对 `xiaozhi.bin` 与 `ota_0` 余量（当前 4,160,240 B / 余 34,064 B）。
- 验证需在真机复测：堵转假采样注入（仅 hold 堵转轴）、旧工具与 body 命令回归、启动日志无 panic。
