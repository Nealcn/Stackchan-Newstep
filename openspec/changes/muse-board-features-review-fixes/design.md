# Design

## Context

基线：`9a9e10c`（`muse-stackchan-board-features` 已提交并烧录）。本次只修正该提交引入的代码问题，行为以既有 spec（`muse-stackchan-board-features/specs/*`）为准，不新增需求。相关代码全部在 `main/boards/m5stack-core-s3/m5stack_core_s3.cc`（约 3,185 行）。

当前关键状态（行号为锚点，以符号名为准）：

- 堵转状态 `AxisStall yaw_ax_/pitch_ax_`（`bus_mtx_` 保护）：判定在 `PollStall()`（138–154）、`EvalAxisLocked()`；窗口夹取/解除在 `ClampRuntimeLocked()`；超时解除在 `CheckStallTimeout()`（156–160）+ `ReleaseStallTimeoutLocked()`；`BoardMaintenanceTick()`（2708–2748，跑在 esp_timer 任务）每 100 ms 调用 `CheckStallTimeout()`，从而获取 `bus_mtx_`；而主线程在 `WriteGoalLocked()`（360–398）内持 `bus_mtx_` 做 UART 事务（已卸力时最坏 2×`EnableTorque` + 2×`WritePos` 各 30 ms 无应答超时 = 120 ms，正常有应答约 0.1–1 ms）。
- `low_batt_cut_` 两份：`StackChanServo`（486）与 `M5StackCoreS3Board`（1150）。`batt_timer_`（3093–3118）先写 board 标志再 `Schedule` 调 `servo_.SetLowBattCut(low)`；`ServoRecoveryLoop`（2499）反向补写；读取方混用 board 标志（`UpdateStatusLed`/`UpdateLedEnvelopeFrame`/`BoardMaintenanceTick`/`OnExitSleepMode`）与 `servo_.IsLowBattCut()`（`BoardMaintenanceTick` 的堵转采样/空闲卸力条件）。
- `PostMain`（2659–2706）的 `kOpGesture` 参数是 0/1/2（`ToolCall` 2018–2026 解析），而 `HeadAction` 是 `kNone=0,kNod=1,kShake=2,kTilt=3,kLookAround=4`（77）；`PostMain` 分派用 `if/else` 把任何非 0/1 值当 `look_around`。
- `self.servo.telemetry` 注册在 `RegisterActionMcpTools()`（2288–2293），处理器在 §8.4 区块的 `ToolCall()`（1975）里。
- 小重复：限流告警 3 处（366 / 379 / 458）；"填 12 灯 + `Py32SetLedFrame`" 多处（1589、1611、1814、1847、2470、2680）；`self.led.auto`（1836–1839）与 `kOpLedAuto`（2687–2690）仅差一行日志。

## Goals / Non-Goals

**Goals:**

- 修掉唯一偏离 spec 的功能 bug：堵转只 hold 堵转轴。
- 消除 esp_timer 任务对 `bus_mtx_` 的依赖（不锁、不做 I/O），保持 5 s 超时解除语义等价。
- `low_batt_cut_` 单一真值，且舵机初始化失败时 LED 保护仍生效。
- 统一动作编号，消除魔法数；注册点与处理器归位。
- 去重限流告警、LED 帧填充、自动灯恢复；固件体积不增。

**Non-Goals:**

- 不拆 `m5stack_core_s3.cc`（单 TU 结构债留给 `cleanup-dead-code-and-arch`，届时按 `.cc` 拆 `StackChanServo`/`FaceTracker`/LED/工具注册，而不是拆 board 类）。
- 不改 `fx_arbiter::kLed` 语义（仅 `body_lights` 申请）、不动 `body_look_active_`/`body_lights_active_` 双记账（到期检测需要状态记忆；留作后续评估）。
- 不回改堵转阈值、卸力时机、灯语公式、`hold_s` 语义；不改任何 MCP 工具名/参数/返回格式。
- 不改既有 `batt_timer_` 在 esp_timer 回调里直接读 I2C（`GetBatteryLevel`/`GetBatteryVoltageMv`）的做法——属既有代码，另行处理。

## Decisions

### D1 堵转只 hold 堵转轴（修 bug）

`PollStall()` 中只对 `EvalAxisLocked()` 返回 true 的轴使用 `s.pos` 作为 hold 位置；另一轴保留原 `goal_raw` 与 `last_yaw_/last_pitch_` 角度记录：

```cpp
if (y_stall || p_stall) {
    int hold_y = y_stall ? ys.pos : yaw_ax_.goal_raw;
    int hold_p = p_stall ? ps.pos : pitch_ax_.goal_raw;
    int deg_y  = y_stall ? (hold_y - 460) * 5 / 16 : last_yaw_;
    int deg_p  = p_stall ? (hold_p - 620) * 5 / 16 : last_pitch_;
    WriteGoalLocked(hold_y, hold_p, deg_y, deg_p, 200);
}
```

- `y_stall` 为真时 `ys.ok` 必为真（`EvalAxisLocked` 对 `!s.ok` 直接返回 false），无需再判 `ok`。
- 非堵转轴被以原目标重发一次 `WritePos`（`time_ms=200`），语义等于"不动"；不改其 `goal_raw`、`last_yaw_/last_pitch_`。
- 备选：只写堵转轴（改 `WriteGoalLocked` 支持单轴）——需要改动共享写出口和 `last_*` 记录，复杂度高、收益小，不取。

### D2 `low_batt_cut_` 单一真值

- **权威值**：`servo_ok_` 为真时以 `StackChanServo::low_batt_cut_` 为准；`!servo_ok_` 时（舵机初始化失败）以 board 的本地标志为准（LED 路径仍要灭灯）。
- Board 新增 helper：
  ```cpp
  bool IsLowBattCut() const { return servo_ok_ ? servo_.IsLowBattCut() : low_batt_cut_.load(); }
  ```
  所有 board 侧读取改用它：`UpdateStatusLed`、`UpdateLedEnvelopeFrame`、`BoardMaintenanceTick`（灯语条件）、`OnExitSleepMode`（恢复暖橙条件）。
- `batt_timer_` 边沿检测改为 `low != self->IsLowBattCut()`；边沿时：
  - `servo_ok_` → 只调 `servo_.SetLowBattCut(low)`（board 本地标志不再写，除非 `!servo_ok_`）；
  - `!servo_ok_` → 只写 board 本地 `low_batt_cut_`。
  LED 的灭灯/恢复逻辑按 `low` 直接执行（不依赖标志回读）。
- `ServoRecoveryLoop`：舵机恢复成功、`servo_ok_=true` 之前若 board 本地标志为 true（低电量期间舵机没就绪），调用 `servo_.SetLowBattCut(true)` 并清本地标志（`low_batt_cut_ = false`），之后由 servo 单一真值接管。
- 备选：把标志完全移到 board 并给 servo 传参——要改 `WriteGoalLocked`/`PollStall`/`IdleScanCb` 等多处签名，且 servo 内部逻辑本身就依赖它，不取。
- 已知窗口：`!servo_ok_` 期间 board 本地标志生效；恢复瞬间完成同步（单线程主线程路径），无跨任务竞态。

### D3 stall 超时检查并入 `ClampRuntimeLocked`，esp_timer 不碰 `bus_mtx_`

- 删除 `CheckStallTimeout()` 及 `BoardMaintenanceTick()` 中对它的调用；`ReleaseStallTimeoutLocked()` 保留为 `ClampRuntimeLocked()` 的第一步（同锁内、主线程）。
- `ClampRuntimeLocked(AxisStall& ax, int raw, const char* name)` 内部顺序固定为：
  1. `now_ms = esp_timer_get_time()/1000`，**超时解除**：`stalled && now_ms - stall_ms >= 5000` → `stalled=false`、恢复初始窗口、`confirm=0`、打 `[stall] release axis=%s reason=timeout`；
  2. **反向回撤解除**：`stalled && (raw - stall_pos_raw) * stall_dir <= -7` → 同上（`reason=reverse`）；
  3. **夹取**：`raw` 夹进 `[raw_min, raw_max]`。
- `MoveTo()` 每次对两轴各调一次 `ClampRuntimeLocked`，因此任何目标下发前都会先做过期判定。
- 语义等价性（已核对）：`stalled`/窗口只被 `ClampRuntimeLocked`（读）、`EvalAxisLocked`（写）、`ReleaseStallTimeoutLocked`（写）访问；`EvalAxisLocked` 只在 `PollStall` 里调用，而 `PollStall` 只在"动作在飞或刚结束 150 ms 内"运行，必然紧跟在某个 `MoveTo` 之后，因此超时解除在下次 `PollStall` 之前已经被 `MoveTo` 的夹取路径处理。无 `MoveTo` 时窗口值无人读取，延迟到下次 `MoveTo` 不可观测。
- 结果：`BoardMaintenanceTick` 不再获取 `bus_mtx_`（只读 atomic：`IsLowBattCut/LastMoveEndMs/IsAnimating/IsTorqueReleased`），消除了 esp_timer 任务阻塞与优先级反转。
- 备选：把 `stalled/stall_ms/raw_*` 改 `std::atomic` 在锁外判断——仍需处理多字段一致性（超时要改 `raw_min/max`），且 `ClampRuntimeLocked` 的读取仍与写竞争，复杂度高，不取。

### D4 动作编号与工具注册归位

- `ToolCall` 的 `kToolBodyGesture`：`name` → `(int)HeadAction`（`nod`→1、`shake`→2、`look_around`→4），`PostMain(kOpGesture, (int)action)`。
- `PostMain` 的 `kOpGesture` 分支改 `switch ((HeadAction)a)`，三个合法值分别调 `Nod/Shake/LookAround("body_gesture")`，`default: break`（非法值不动作，不再兜底成 `look_around`）。注释同步为 `a=HeadAction 值（1=nod 2=shake 4=look_around）`。
- `self.servo.telemetry` 的注册从 `RegisterActionMcpTools()` 移到 `RegisterBodyMcpTools()`（与同文件 §8 区块的 `ToolCall` 处理器相邻），区块注释改为"§8 新增 MCP 工具（self.servo.telemetry + self.body.*）"；工具名、描述、参数、返回与注册时机（构造期）均不变。

### D5 小重复清理

- **限流告警**：在 `StackChanServo` 内加静态 helper
  ```cpp
  static bool WarnDue(int64_t& last_warn_us) {
      int64_t now = esp_timer_get_time();
      if (now - last_warn_us <= 3000000LL) return false;
      last_warn_us = now;
      return true;
  }
  ```
  三处改为 `static int64_t last_warn_us = 0; if (WarnDue(last_warn_us)) ESP_LOGW(...)`；仍保持三个独立计数（torque-on / MoveTo 无应答 / torque-off 互不抑制）。
- **LED 帧**：board 内新增
  ```cpp
  bool SetLedAll(uint16_t rgb565) {
      uint16_t colors[12];
      for (int i = 0; i < 12; i++) colors[i] = rgb565;
      return Py32SetLedFrame(colors, 12);
  }
  ```
  替换 `UpdateStatusLed`（含灭灯 `SetLedAll(0)`）、`UpdateLedEnvelopeFrame`、`self.led.set_color`、`self.led.turn_off`、`kOpLedColor`、`OnEnterSleepMode` 灭灯、`OnExitSleepMode` 暖橙等处的重复填帧代码。注意保持原有 `ok` 返回值被记录错误日志（`UpdateStatusLed`）。
- **自动灯恢复**：新增 `void RestoreAutoLed() { led_manual_ = false; UpdateStatusLed(""); }`；`self.led.auto` 在 `Release("body_lights")`/清标志后调用它，`kOpLedAuto` 直接调用它。

### D6 记录与验证

- `STACKCHAN_CHANGES.md` 追加 2026-12-25 评审修订条目（修复点、超时解除改为"下次 MoveTo 前判定"的说明、低电量单真值规则、验证结论）。
- 验证：`idf.py build` 通过；`xiaozhi.bin` 体积不增（核对相对 4,160,240 B 增量 ≤0 或微小）；烧录启动日志无 panic、4 个新工具仍注册；用临时探针/单测复核堵转假采样（只 hold 堵转轴）、5 s 超时解除顺序（超时→反向→夹取）、低电量路径与 LED 去重后行为不变（探针验证后移除，不入库）。

## Risks / Trade-offs

- [只 hold 堵转轴后另一轴仍在按原目标运动] → 符合 spec；原 `WriteGoalLocked` 仍同时写两轴（非堵转轴原目标重发），无额外状态。
- [超时解除从 100 ms 周期变为"下次 MoveTo 时"] → 已核对 `stalled` 读者只有 `ClampRuntimeLocked`；无 MoveTo 时窗口不可观测；解除顺序固定为超时→反向→夹取，避免刚到期又因反向判断误走 reverse 分支。
- [`!servo_ok_` 回退标志与恢复同步] → 只在 `batt_timer_` 边沿与 `ServoRecoveryLoop` 两处写，均在单线程路径/主线程块内；恢复时先 `SetLowBattCut(true)` 再清本地标志。
- [去重改动触碰 LED/告警多点] → 逐个替换并保持返回值/日志文案不变（`UpdateStatusLed` 的 `[led] ... FAILED` 仍需保留）；编译 + 真机验证。
- [体积] → 去重后预计略降；若 `ota_0` 余量异常（当前 34,064 B）立即停下报告。

## Migration Plan

- 单次提交在 `main`（基线 `9a9e10c`），无 NVS/协议/工具名变化；回滚即 revert 本次提交（回到 `9a9e10c`）。
- 不需要重新配网/清 NVS；烧录 `xiaozhi.bin`（0x410000）即可。
