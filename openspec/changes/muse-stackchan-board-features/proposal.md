# Proposal

## Why

`stackchan-upgrade-7-plan (2).md` §8 从 Muse 的 StackChan 板级列出四条本仓库缺失、值得照抄的固件能力：舵机没有堵转保护（持续堵转有烧舵机/伤结构风险）、没有卸力省电（舵机保持电流约 300–500 mA）、讲话时 LED 只有状态色而不随语音包络变化、LLM 只有零散的 `self.servo.*` / `self.led.*` 而没有语义化的身体命令。本变更把 §8 的四条落到固件侧，并按文档要求"先验后写"：先提供只读遥测工具确认 hub 的负载/电流读数可用，再写保护逻辑。

## What Changes

- **§8.1 堵转保护 + 动态收紧窗口**
  - 新增只读诊断工具 `self.servo.telemetry` → 每个舵机（yaw=ID1、pitch=ID2）的 `{pos, load, current, temp}`；无应答项为 -1 且视为"未知"，不得当堵转。
  - 以 100 ms 周期采样判定：仅当 `|goal − pos| > 8 raw` 才评估；连续 2 次有效采样位置变化 ≤ 1 raw 且（电流增量 ≥ 80 或负载增量 ≥ 150 或电流绝对值 ≥ 350 或负载绝对值 ≥ 650）→ 判定堵转。
  - 堵转时用当前位收紧该轴运行时窗口（`runtime_min/runtime_max`）并 hold 在该位，后续 `MoveTo` 目标被夹进收紧后的窗口；解除条件 = 目标反向回撤 ≥ 2° 或 5 秒无新堵转（写入 `STACKCHAN_CHANGES.md`）。
- **§8.2 卸力省电**（`EnableTorque` 首次启用）
  - 空闲（最近一次 MoveTo 结束 ≥ 1.4 s，开关 `servo_idle_release` 默认开、NVS 短键 `servo_idle_rel`）、进入省电/息屏/HUD 暂停、低电量（未充电且电量 ≤ 20% 或电池电压 ≤ 3500 mV）时对两个舵机卸力。
  - 恢复统一走 `MoveTo`：若已卸力，先 `EnableTorque(1,1)` + `EnableTorque(2,1)` 再写位置；退出省电时用 `MoveTo(last, last)` 回位并重新使能。
  - 低电量状态：卸力 + 灭灯，期间不驱动舵机；充电或恢复后解除。`Axp2101` 新增电池电压读取。
  - `self.behavior.get_config / set` 增加 `servo_idle_release` 布尔项并持久化。
- **§8.3 灯语**
  - Speaking 期间 LED 亮度随 `stackchan::OutputEnvelope()` 包络变化（复用现有包络通道，不新开通道、不碰 LVGL）；静音时保持最低可见亮度；非 Speaking 维持现有状态灯语义（聆听绿/待机灭）。
  - 手动灯（`led_manual_` 或 `self.body.lights` 持有 kLed）与低电量灭灯优先，不被包络覆盖；不照搬 Muse 上电时序。
- **§8.4 语义化身体命令**（旧工具全部保留）
  - `self.body.look(yaw, pitch, hold_s, move_ms)`：口径同 Muse（yaw -80..80、pitch -15..55），超界夹回硬件安全窗口（yaw ±45、pitch 5..60）并返回生效值与 `clamped`；`hold_s` 复用 `fx_arbiter` 的 kPose 租约（新来源 `body_look`），到期且 kPose 空闲时自动回中 `(0,30)`，被更高优先级抢占则不回中。
  - `self.body.gesture(name = nod|shake|look_around)`：走 `RequestAction` / 现有动画循环（新来源 `body_gesture`），`look_around` 为新增头部动作。
  - `self.body.lights(r, g, b, hold_s)`：设置手动灯色并申请 kLed 租约（新来源 `body_lights`），到期恢复自动灯；`self.led.set_color/turn_off/auto` 保留并会接管/释放该租约。

**Out of scope**：服务端 `data/tool_aliases.yaml` 的 `body.look / body.gesture / body.lights` 3 行（在服务器 VM，不在本仓库）；§9 的 Muse 全景项（回复选项选择器、崩溃上报、健康快照、说话手势等）另立变更；§8 开头标明"已有、不用抄"的 `MoveTo` 安全窗口与已有情绪灯/包络通道不改；"待机灭灯"现有 `led_updater_` 已具备，只保持并纳入优先规则。

红线（沿用文档 §0）：不新增 FreeRTOS 任务、不新增全屏缓冲、不动分区表/模型/资产、不引入新依赖；复用现有 20 ms 触摸轮询定时器回调做轻量维护 tick，I2C/UART 重活投递主线程。当前 `build/xiaozhi.bin` 4,149,280 B、ota_0 余 45,024 B，本方案预计新增 ≤ 5 KB。

## Capabilities

### New Capabilities

- `servo-stall-protection`: 舵机只读遥测工具、堵转检测判定、运行时安全窗口的动态收紧与解除。
- `servo-torque-power-save`: 空闲/省电/低电量下的舵机卸力、`MoveTo` 统一恢复、配置开关与低电量灭灯。
- `led-speech-envelope`: 说话期间 LED 亮度跟随语音包络；手动/低电量/非 Speaking 状态优先。
- `body-command-tools`: `self.body.look / gesture / lights` 语义化身体命令，含 `clamped` 与基于 fx_arbiter 租约的 `hold_s`。

### Modified Capabilities

（无；`openspec/specs/` 目前为空）

## Impact

- 固件修改：`main/boards/m5stack-core-s3/m5stack_core_s3.cc`（`StackChanServo` 遥测/堵转/扭矩、`BoardMaintenanceTick`、LED 包络、`RegisterBodyMcpTools`、`BehaviorCfg`）、`main/boards/m5stack-core-s3/fx_arbiter.cc`（注册表新增 `body_look` / `body_gesture` / `body_lights`）、`main/boards/common/axp2101.{h,cc}`（`GetBatteryVoltageMv`）；`STACKCHAN_CHANGES.md` 追加条目。
- 新增 MCP 工具：`self.servo.telemetry`（只读）、`self.body.look`、`self.body.gesture`、`self.body.lights`；`self.behavior.get_config/set` 增 `servo_idle_release`。
- 无新依赖、无分区表/模型/资产改动；无新增 FreeRTOS 任务。
- 风险：堵转阈值与负载/电流量纲需先用 `self.servo.telemetry` 在真机实测；卸力后头是否重力下垂需实测（下垂则默认关空闲卸力/仅保留省电卸力）；电池电压寄存器公式需实测校准，不达标时退回电量百分比判据。
