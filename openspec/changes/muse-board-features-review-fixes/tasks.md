# Tasks

## 1. 堵转只 hold 堵转轴（D1）

- [x] 1.1 `PollStall()` 改为仅 hold 堵转轴：`hold_y = y_stall ? ys.pos : yaw_ax_.goal_raw`、`hold_p = p_stall ? ps.pos : pitch_ax_.goal_raw`，角度取 `y_stall ? (hold_y-460)*5/16 : last_yaw_`、`p_stall ? (hold_p-620)*5/16 : last_pitch_`；验证：`idf.py build` 通过；非堵转轴的 `goal_raw`/`last_yaw_`/`last_pitch_` 不被改动
- [x] 1.2 临时探针注入假采样验证：yaw 堵转（pos 不动 + load 高）后仅 yaw 目标被 hold 到当前位置，pitch 保持原目标 raw；验证后移除探针
- [x] 1.3 `STACKCHAN_CHANGES.md` 的 2026-12-25 评审修订条目记录 D1（只 hold 堵转轴）

## 2. `low_batt_cut_` 单一真值（D2）

- [x] 2.1 Board 新增 `bool IsLowBattCut() const { return servo_ok_ ? servo_.IsLowBattCut() : low_batt_cut_.load(); }`，替换 board 侧直接 `low_batt_cut_.load()` 的读取点（`UpdateStatusLed`、`UpdateLedEnvelopeFrame`、`BoardMaintenanceTick` 灯语条件、`OnExitSleepMode` 暖橙条件）；验证：编译通过；grep 确认这些位置不再直接读 board 标志
- [x] 2.2 `batt_timer_` 边沿判定改用 `IsLowBattCut()`：`servo_ok_` 时只调 `servo_.SetLowBattCut(low)`，否则只写 board 本地 `low_batt_cut_`；LED 灭/恢复按 `low` 直接执行；`ServoRecoveryLoop` 成功路径若本地标志为 true 则 `servo_.SetLowBattCut(true)` 并清本地标志；验证：编译通过 + 代码审查路径无双重写入
- [x] 2.3 `STACKCHAN_CHANGES.md` 修订条目记录 D2（单一真值规则与 `!servo_ok_` 回退）

## 3. stall 超时并入 `ClampRuntimeLocked`，esp_timer 不锁 `bus_mtx_`（D3）

- [x] 3.1 `ClampRuntimeLocked()` 内按顺序执行：超时解除（`stalled && now_ms - stall_ms >= 5000` → 恢复初始窗口、`confirm=0`、`[stall] release ... reason=timeout`）→ 反向回撤解除（`reason=reverse`）→ 夹取；删除 `CheckStallTimeout()` 及 `BoardMaintenanceTick()` 中对它的调用；验证：编译通过；`BoardMaintenanceTick()` 内无 `bus_mtx_`/`CheckStallTimeout` 调用，仅原子读
- [x] 3.2 临时探针验证：堵转后目标不再下发时，下一次 `MoveTo` 先超时解除再按初始窗口生效（`stall release reason=timeout` 先于任何 `reason=reverse`）；反向回撤仍立即解除；验证后移除探针
- [x] 3.3 `STACKCHAN_CHANGES.md` 修订条目记录 D3（超时解除改为"下次 MoveTo 前判定"及等价性说明）

## 4. 动作编号统一与 telemetry 归位（D4）

- [x] 4.1 `ToolCall()` 的 `kToolBodyGesture` 将 name 映射为 `(int)HeadAction`（nod=1、shake=2、look_around=4）；`PostMain()` 的 `kOpGesture` 改 `switch ((HeadAction)a)`，`default: break`；更新注释；验证：编译通过；`gesture` 三个值分别产生 `[anim] start 1/2/4`，非法值不触发动作
- [x] 4.2 将 `self.servo.telemetry` 的 `AddTool` 注册从 `RegisterActionMcpTools()` 移到 `RegisterBodyMcpTools()`（与 `ToolCall` 处理器相邻），区块注释改为"§8 新增 MCP 工具（self.servo.telemetry + self.body.*）"；验证：编译通过；启动日志仍有 `Add tool: self.servo.telemetry` 与 `self.body.*`
- [x] 4.3 `STACKCHAN_CHANGES.md` 修订条目记录 D4（编号统一、注册点归位）

## 5. 小重复清理（D5）

- [x] 5.1 新增 `StackChanServo::WarnDue(int64_t& last_warn_us)`（3 s 节流），替换 `WriteGoalLocked` 两处与 `ReleaseTorqueLocked` 一处的重复告警代码，保持三处独立计数与日志文案不变；验证：编译通过 + 日志文案未变
- [x] 5.2 新增 Board `SetLedAll(uint16_t rgb565)` 并替换 `UpdateStatusLed`、`UpdateLedEnvelopeFrame`、`self.led.set_color`、`self.led.turn_off`、`kOpLedColor`、`OnEnterSleepMode`、`OnExitSleepMode` 的重复填帧；新增 `RestoreAutoLed()` 供 `self.led.auto` 与 `kOpLedAuto` 共用；验证：编译通过；`UpdateStatusLed` 的失败日志保留
- [x] 5.3 `STACKCHAN_CHANGES.md` 修订条目记录 D5（去重项清单）

## 6. 集成验证

- [x] 6.1 `idf.py build` 通过；记录 `build/xiaozhi.bin` 体积（应 ≤ 4,160,240 B 基线）与 `ota_0` 余量（>0）
- [x] 6.2 烧录后启动日志无 panic；`self.servo.telemetry`、`self.body.look/gesture/lights` 与旧工具全部注册；空闲 1.4 s 出现 `[servo] torque off (idle)`
- [x] 6.3 回归：`body.look` 租约/回中、`body.lights` 到期自动灯、`body.gesture` 三动作、`self.led.auto` 接管、`self.servo.pan/home` 接管 `body_look` 均正常；空闲运行 ≥2 分钟无 `[stall]` 误报
- [x] 6.4 工作区无临时探针代码/输出；`git status` 仅含预期文件（`m5stack_core_s3.cc`、`STACKCHAN_CHANGES.md`、openspec change 目录）

## Workflow follow-up

- 结构拆分（单 TU `m5stack_core_s3.cc` 拆为 servo/led/face 等 `.cc`）、`fx_arbiter::kLed` 语义、`body_look_active_/body_lights_active_` 双记账评估留给 `cleanup-dead-code-and-arch`。
- 完成后按项目节奏提交推送，并在真机复测后归档。
