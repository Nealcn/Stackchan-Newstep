# Design

## Context

来源：`stackchan-upgrade-7-plan (2).md` §8「从 muse-gadget-sdk 的 StackChan 板级抄四条（固件侧）」。仓库基线 `cac8df9`（上一个 change `avatar-fx-arbiter-vor-preview-describe` 已落地 fx_arbiter / VOR / 预览 / 自描述）。所有行号只是锚点，实现以符号名为准。

- **舵机栈**：`StackChanServo`（`m5stack_core_s3.cc`）包 `SCSCL bus_`（UART1 GPIO6/7 @1Mbps，`bus_mtx_` 保护单次事务）。`MoveTo(yaw, pitch, time_ms)` 是唯一写舵机漏斗：夹取 yaw ±45 / pitch 5..60 → `yaw_raw = 460 + yaw*16/5`、`pitch_raw = 620 + pitch*16/5`，`bus_.WritePos(1, yaw_raw, time_ms, 0)` / `WritePos(2, ...)`，更新 `last_yaw_/last_pitch_`、`last_move_end_ms_`（预计动作结束，SI12T 屏蔽与运动判定在用）、`last_settle_ms_`。写者：`FaceTracker::Track()`（100ms，MoveTo 150ms）、`IdleScanCb()`（10s 定时，MoveTo 3000）、`RunAnimLoop()`（nod/shake/tilt，含 `RequestAction`/pending 单槽）、`self.servo.pan/home`（直写 MoveTo，pan 2s 后 `SchedulePanRestore`）。
- **SCSCL 接口**：`EnableTorque(ID, Enable)`（`writeByte` → `Ack` 返回 1/0；Enable: 1 使能 / 0 关 / 2 阻尼），全仓**无调用者**；`FeedBack(ID)` 一次 `Read` 读 `SCSCL_PRESENT_POSITION_L(56)`..`SCSCL_PRESENT_CURRENT_H(70)` 共 15 字节进成员 `Mem[15]`，再 `ReadPos(-1)/ReadLoad(-1)/ReadTemper(-1)/ReadCurrent(-1)` 从缓存解码（`ReadLoad` 为带 sign bit10 的 11 位、`ReadCurrent` 带 sign bit15）；`readWord/readByte` 超时返回 -1（`SCSerial::IOTimeOut=30ms`）。`self.get_servo_state` 目前只读 yaw/pitch 的 `ReadPos`。
- **动效仲裁器 `fx_arbiter`**：7 字段 `kFace/kOverlay/kLook/kMouth/kPose/kLed/kRender`；注册表 11 项（`hud 90 / pet 70 / mcp_emotion 60 / tts_emotion 50 / mouth 50 / anim 40 / face_track 30 / idle_scan 10 / look_saccade 5 / internal 50 / restore 0`）；`Arbiter::Tick(now)` 目前只在 `LvglAvatar::OnTick()`（LVGL 任务，50ms）里调用；`kLed` 是保留位无写者；仲裁器没有"到期回调"，摸头到期恢复是 `LvglAvatar::OnTick` 里自己检查 `Holds(kFace,"pet")` 实现。
- **LED**：`Py32SetLedFrame(colors, 12)`（I2C 到 PY32，每灯 RGB565，两段寄存器写）。`led_updater_`（C++ 构造期注入到 `M5StackAvatarDisplay`）按设备状态出灯色：Speaking 橙 (255,120,0)、Listening 绿 (0,255,0)、其他灭；`led_manual_` 为真时直接返回；`SetStatus`（状态变化）与 `SetEmotion` 会调用它。另有 `self.led.set_color/turn_off/auto` 三个 MCP 工具直接写帧并置 `led_manual_`。无周期性 LED 刷新。
- **语音包络**：`stackchan::OutputEnvelope()`（`main/audio/output_envelope.h`）是唯一共享原子通道；`AudioService::AudioOutputTask` 每个播放块写一次 RMS 压缩包络（0..1），`HudRenderer` 经 `EnvelopeRef()` 每 50ms 读；包含静音低值（约 0.06）。
- **现有周期回调（不能新增 FreeRTOS 任务）**：`touchpad_timer_`（esp_timer 20ms → `PollTouchpad()`，与其它 esp_timer 共用 esp_timer 任务；代码注释明确禁止在 esp_timer 回调里做 UART I/O，会连带延迟触摸）；`si12t` 任务 100ms；`motion` 任务 100ms（依赖 BMI270 存在）；`face_track` 任务 100ms（依赖摄像头）。
- **省电**：`PowerSaveTimer(-1, 60, -1)`；`OnEnterSleepMode`（esp_timer 任务）里 `GetDisplay()->SetPowerSaveMode(true)`（内里 `ApplyHudCleanMode()` → `avatar_.SetPaused(hud && power_save_)`，HUD 暂停只在这一条路径发生）、背光 50、`servo_.PauseScan()`、LED 熄灭；`OnExitSleepMode` 置 `exit_sleep_pending_`、记唤醒抑制 2s，并 `Schedule` 主线程做 `SetPowerSaveMode(false)`、`RestoreBrightness()`、`ResumeScan()`、LED 恢复暖橙。`OnShutdownRequest` 为空。
- **BehaviorCfg**：NVS 命名空间 `behav`，键名受 NVS 15 字符上限约束（已有先例：JSON 字段 `touch_guard_skip_tracking` ↔ NVS 短键 `guard_track`）；`LoadBehaviorCfg/SaveBehaviorCfg/BehaviorCfgToJson` 与 `self.behavior.get_config/set` 配套。`batt_timer_` 每 60s 检查电池（当前只在 ≤15% 时提醒）。
- **电源**：`Axp2101` 只有 `GetBatteryLevel()`（读 0xA4 百分比）、`IsCharging()` 等，**没有电压读取**；`I2cDevice` 有 `protected ReadReg/ReadRegs`。
- **预算**：`build/xiaozhi.bin` = 4,149,280 B，`ota_0` 余 45,024 B；本方案预计 ≤5 KB。设备已连 COM4 可实测；MCP 控制面调用需要服务端 token（或由用户在 VM 端发起）。

## Goals / Non-Goals

**Goals:**

- 先上只读遥测（`self.servo.telemetry`）在真机实测 load/current 是否可用，再落堵转检测与动态窗口；保护覆盖**所有** `MoveTo` 写者（唯一漏斗），无应答永远按"未知"处理。
- 卸力/恢复集中到 `StackChanServo` 与 `MoveTo` 一个入口；空闲/省电/低电量三类触发都有明确退出路径；`servo_idle_release` 可配可持久化。
- 说话灯效复用 `OutputEnvelope()` 与既有 LED 路径，零 LVGL 改动、零新任务。
- `self.body.*` 三个语义化命令复用 `fx_arbiter` 租约表示 `hold_s`，不引入第二套计时器；旧工具全部保留。

**Non-Goals:**

- 不照搬 Muse 的 HAL/上电时序/更宽安全窗口；不改变 SCS 协议层、波特率、舵机 ID 与 `MoveTo` 现有 ±45 / 5..60 安全窗口数值。
- 不为堵转做自动救援/回退动作（仅收紧窗口 + hold + 日志 + 解除条件）。
- 不做 §8.4 的服务端 `tool_aliases.yaml` 3 行；不做 §9 的任何项；不改 HUD/表情渲染与 `lv_timer` 50ms 周期。
- 不给旧 `self.led.*` 工具新增 TTL（保持原语义：常驻手动，直到 auto/新命令）。

## Decisions

### D1 遥测：FeedBack 批量读 + 缓存解码

`StackChanServo` 新增 `Telemetry ReadTelemetry()`（或按轴两个结构）：在 `bus_mtx_` 内对 ID1/ID2 各调一次 `bus_.FeedBack(id)`；成功（==15）则用 `ReadPos(-1)/ReadLoad(-1)/ReadTemper(-1)/ReadCurrent(-1)` 从 `Mem` 解码出 `{pos, load, current, temp}`，失败则该轴四项全 -1。工具 `self.servo.telemetry` 在 `RegisterActionMcpTools` 注册（无参数，回调内直接读，`!servo_ok_` 时返回 `"servo not available (UART init failed)"`，与 `self.get_servo_state` 一致），返回 cJSON：

```json
{"yaw":{"pos":406,"load":12,"current":-20,"temp":31},"pitch":{"pos":730,"load":0,"current":0,"temp":30}}
```

理由：一次事务拿齐四项（4 次独立 `readWord` 在无应答时最坏 4×30ms）。备选：逐项 `ReadPos/ReadLoad/...` —— 事务多且共享 `Mem`/`Err`，不取。**只读**：不动 `last_*`、不写串口指令。

### D2 堵转判定与采样驱动

常量照抄 Muse：`STALL_MIN_TARGET_DELTA_RAW=8`、`STALL_MAX_POS_DELTA_RAW=1`、`STALL_CURRENT_RISE_THRESH=80`、`STALL_LOAD_RISE_THRESH=150`、`STALL_CURRENT_ABS_THRESH=350`、`STALL_LOAD_ABS_THRESH=650`、`STALL_CONFIRM_SAMPLES=2`，采样周期 100ms。

- 状态（`StackChanServo` 内，全部在 `bus_mtx_` 下访问）：每轴 `goal_raw_`、`last_pos_raw_`、`last_cur_`、`last_load_`、`confirm_`、`stalled_`、`stall_pos_raw_`、`stall_dir_`、`stall_ms_`、`runtime_min_raw_`、`runtime_max_raw_`。初始窗口 raw：yaw 316..604，pitch 636..812（即 ±45 / 5..60 的换算值）。
- `PollStall()`（`bus_mtx_` 内）：对两轴各自 `FeedBack(id)` → 失败/-1：`confirm_=0`、跳过（**未知不算堵转**，且打断"连续"）。成功则解码；若 `|goal_raw_ - pos| <= 8` → `confirm_=0` 跳过；否则比较本次与上次有效采样：`|pos - last_pos| <= 1` 且（`cur - last_cur >= 80` 或 `load - last_load >= 150` 或 `|cur| >= 350` 或 `|load| >= 650`）→ `confirm_++`，否则 `confirm_=0`；`confirm_ >= 2` → 判堵转（见 D3）。随后刷新 `last_*`。
- **采样驱动**：复用既有 20ms `touchpad_timer_` 回调（`InitializeFt6336TouchPad` 里加调 `BoardMaintenanceTick()`），每 5 个 tick（100ms）且 `servo_ok_` 且"有动作在飞或刚结束"（`now_ms - LastMoveEndMs() <= 150 || IsAnimating()`，`now_ms - last_move_end` 为负有符号判断）时，`Application::GetInstance().Schedule([this]{ servo_.PollStall(); })` 在主线程执行 UART 读取。
  - 偏离说明：文档写"放动画循环 100ms 一次"；但 `RunAnimLoop` 只覆盖 nod/shake/tilt，追踪/扫视/`body.look` 的 `MoveTo` 不经它。为了让**所有**写者都受保护，采样由既有 20ms 定时器按 100ms 节拍触发、UART 读取投递主线程（不在 esp_timer 回调里做 UART，避免延迟触摸——沿用 `IdleScanCb` 既有做法），不新增任务、不改 `lv_timer`。
- **D3 动态窗口与解除**：
  - `MoveTo`：先按现有规则夹 deg，再换算 raw，再夹进 `[runtime_min_raw_, runtime_max_raw_]`；若 raw 被运行时窗口夹改，则按生效 raw 反算 `last_yaw_/last_pitch_`（`(raw-base)*5/16`，只影响收紧情形，正常路径保留原 deg 记录）。若该轴 `stalled_` 且本次请求相对 `stall_pos_raw_` 向反方向回撤 ≥2°（raw 差 ≥7）→ 解除：恢复初始窗口、`stalled_=false`，打 `ESP_LOGI("Servo", "[stall] release axis=%s reason=reverse")`。
  - `PollStall` 判堵：`dir = goal>pos ? +1 : -1`；`dir>0` → `runtime_max_raw_=pos`，`dir<0` → `runtime_min_raw_=pos`；记 `stalled_/stall_pos_raw_/stall_ms_`；打 `ESP_LOGW("Servo", "[stall] axis=%s pos=%d goal=%d cur=%d load=%d limit=%d")`；随后在**同一把锁内**用抽出的 `WriteGoalLocked(raw_yaw, raw_pitch, 200)`（`MoveTo` 与 `PollStall` 共用，写 `WritePos` 并更新 `last_*`/`last_move_end_ms_`/`last_settle_ms_`）把目标写为当前位（hold），不再向堵转方向施力。
  - 超时解除：`BoardMaintenanceTick` 每 100ms 调 `servo_.CheckStallTimeout(now_ms)`（`bus_mtx_` 内无 I/O）：`stalled_ && now_ms - stall_ms_ >= 5000` → 恢复初始窗口 + `[stall] release axis=%s reason=timeout`。
  - 解除条件选择理由：反向回撤立即让开，超时兜底避免永久锁死窗口；若障碍仍在，再次靠近会重新触发堵转并收紧。

### D4 卸力省电与恢复

- `StackChanServo` 增加 `bool torque_released_`（`bus_mtx_` 保护）、`bool low_batt_cut_`（`bus_mtx_` 保护）+ 只读快照 `IsTorqueReleased()/IsLowBattCut()`：
  - `WriteGoalLocked()` 第一行：`if (low_batt_cut_) return;`（不写位置，不更新 last_*，不占总线）；若 `torque_released_`：先 `bus_.EnableTorque(1,1); bus_.EnableTorque(2,1);`（无应答只打限流 warn，继续）并清 `torque_released_=false`，再写位置。**恢复统一走 MoveTo**。
  - `ReleaseTorque(reason)`：`bus_mtx_` 内若已释放直接返回；调 `EnableTorque(1,0)`、`EnableTorque(2,0)`；无论 Ack 结果都置 `torque_released_=true`（避免每个周期重发），失败打限流 warn；成功打 `ESP_LOGI("Servo", "[servo] torque off (%s)")`。`SetLowBattCut(bool on)`：置 `low_batt_cut_`；on 时内部调 `ReleaseTorque("low_batt")`（同锁内合并），off 时仅清标志（下次 MoveTo 自动重新使能）。
- 触发点：
  1. **空闲 1.4s**：`BoardMaintenanceTick` 每 100ms 检查 `beh.servo_idle_release && !IsTorqueReleased() && !IsAnimating()` 且 `now_ms - LastMoveEndMs() >= 1400` → `Schedule` 主线程 `servo_.ReleaseTorque("idle")`（首次读 `BehaviorCfg` 经 `SnapshotBehavior()`）。默认 `servo_idle_release = true`（**风险实测后确认**：若真机卸力后头明显下垂，把默认值改 false，只保留省电/低电量卸力——单行改动，在任务里作为 gate）。
  2. **省电/息屏/HUD 暂停**：在 `power_save_timer_->OnEnterSleepMode` 回调里（已有 `SetPowerSaveMode(true)` + `PauseScan()` 旁）追加 `Application::GetInstance().Schedule([this]{ if (servo_ok_) servo_.ReleaseTorque("power_save"); });`（esp_timer 回调不做 UART）。HUD 暂停只随 `power_save_` 发生（`ApplyHudCleanMode`），同一条路径覆盖。`OnExitSleepMode` 的主线程 `Schedule` 块在 `ResumeScan()` 后追加：若 `servo_.IsTorqueReleased()` → `servo_.MoveTo(servo_.LastYawDeg(), servo_.LastPitchDeg(), 200)`（先使能扭矩再回位；唤醒抑制 2s 覆盖本次 settle）。
  3. **低电量**：`batt_timer_`（60s）回调扩展：读 `GetBatteryLevel(level, charging, discharging)` 与 `pmic_->GetBatteryVoltageMv()`；`low = !charging && ((level > 0 && level <= 20) || (volt_mv > 0 && volt_mv <= 3500))`；边沿变化时置原子 `low_batt_cut_` 并 `Schedule` 主线程：进低电量 → `servo_.SetLowBattCut(true)` + 灭灯（`Py32SetLedFrame(off)`，并让 `led_updater_`/包络调制看到标志后跳过）；解除 → `servo_.SetLowBattCut(false)` + `led_updater_("")` 刷新当前状态灯。低电量期间 `IdleScanCb` 的 `Schedule` lambda 检查 `IsLowBattCut()` 直接 return（不打 scan 日志）。
  - 电池电压：`Axp2101` 增 `int GetBatteryVoltageMv()`：`ReadRegs(0x34, buf, 2)` → `((buf[0] & 0x3F) << 8) | buf[1]`，失败返回 -1。任务里先在真机把读数记入日志与已知电量交叉核对；若公式不准则仅用百分比判据（设计上 `volt_mv > 0` 才参与，天然可降级）。
- `BehaviorCfg`：`bool servo_idle_release = true;`；NVS 短键 **`servo_idle_rel`**（14 字符，守 15 上限；不要用文档字面的 `servo_idle_release` 直接当键）；`Load/Save/ToJson` 与 `self.behavior.set` 加 `Property("servo_idle_release", kPropertyTypeBoolean, false)` 并处理 `provided()`；日志行补该字段。
- 备选：立即释放后不再管——被下次 `MoveTo` 重新使能就会失效（空闲扫视每 10s 一次），因此保留"卸力后下次 MoveTo 自动使能"并在低电量时跳过 MoveTo；备选"用独立 esp_timer 做空闲检查"——在 esp_timer 任务里仍要 Schedule，反而多一个 timer，不取。

### D5 LED 包络调制

- 复用 `stackchan::OutputEnvelope()`（`m5stack_core_s3.cc` 已间接包含 `output_envelope.h`；可直接用 `stackchan_hud::EnvelopeRef()` 同源）：
  - `BoardMaintenanceTick` 每 4 个 tick（≈80ms）：若 `state == kDeviceStateSpeaking && !led_manual_ && !low_batt && py32_dev_` 且没有挂起的调度（`led_env_pending_` 原子防堆积）→ `Schedule` 主线程 `UpdateLedEnvelopeFrame()`；lambda 内**重新检查**上述条件，读 `env = stackchan::OutputEnvelope().load(relaxed)`，取 `scale = 0.25f + 0.75f * clamp(env,0,1)`，把 Speaking 基色 (255,120,0) 乘 scale 后 `Rgb888To565` 填 12 灯发帧。静音 env≈0.06 → scale≈0.295（不熄灭）；高包络接近全亮。
  - `led_updater_` lambda 行为保持（非 Speaking 的状态色/灭灯不变；Speaking 仍先给基色，随后 80ms 内由包络接管）；在 lambda 开头加 `if (low_batt) return;`；低电量边沿时直接发灭帧。
  - 离开 Speaking（`SetStatus` → `led_updater_("")`）已重置为状态色；`UpdateLedEnvelopeFrame` 的条件检查确保不会在非 Speaking 写帧。
- 不动 `LvglAvatar`/`LvglDisplay`/`lv_timer`；不新开通道；I2C 写发生在主线程（由既有 20ms 定时器的轻量调度触发），esp_timer 回调里不做 I2C。

### D6 `self.body.*` 与仲裁器扩展

`fx_arbiter.cc` 注册表新增 3 个来源（集中定义，调用点用 `ClaimOf`）：

| src | fields | prio | phase | ttl | 备注 |
|---|---|---|---|---|---|
| `body_look` | kPose | 45 | Intent | 由 hold_s 给 | 高于 `anim`(40)，低于 `pet`(70) |
| `body_gesture` | kPose | 50 | Intent | 0 | `RequestAction(...,"body_gesture")`，动画收尾 Release（沿用 `anim_src_` 机制） |
| `body_lights` | kLed | 50 | Intent | 由 hold_s 给 | 首个 kLed 写者 |

- **`self.body.look(yaw, pitch, hold_s=2, move_ms=400)`**（`RegisterBodyMcpTools`，构造期无条件注册）：
  - Property：`yaw` int（范围放宽 -360..360，必填）、`pitch` int（-180..180，必填）——宽范围让超界值进回调而不是被 MCP 层直接报错；`hold_s` int 默认 2（0..300）、`move_ms` int 默认 400（50..3000）。
  - 回调：`!servo_ok_` → `"servo not available"`。夹取两步：先按 Muse 口径 `clamp(yaw,-80,80)`、`clamp(pitch,-15,55)`，再按硬件安全窗口 `clamp(...,-45,45)`、`clamp(...,5,60)` → 最终 yaw∈[-45,45]、pitch∈[5,55]；`clamped = (eff_yaw != yaw) || (eff_pitch != pitch)`。`Claim c = ClaimOf("body_look"); c.ttl_ms = hold_s * 1000;` `Acquire(c, lv_tick_get())` 失败 → 返回 `{"ok":false,"error":"busy","owner":"<Owner(kPose)>"}`。成功 → `body_look_active_=true`，`Schedule` 到主线程 `servo_.MoveTo(eff_yaw, eff_pitch, move_ms)`，返回 `{"ok":true,"yaw":eff_yaw,"pitch":eff_pitch,"clamped":...,"hold_s":...,"move_ms":...}`。
  - 租约语义：TTL 从 Acquire 起算 `hold_s×1000`（`hold_s=0` → ttl 0 常驻，直到新的 look / 被抢占 / 被旧 pan/home 接管）；同源再次 look 续租并改目标；`body_look` 持有 kPose 时 `face_track`(30)/`idle_scan`(10)/`anim`(40) 的 Acquire 全部失败（自然让位）；`pet`(70) 可抢占。
  - 自动回中：`BoardMaintenanceTick` 每 100ms 检查 `body_look_active_ && !fx::Arbiter::Get().Holds(fx::kPose, "body_look")` → 清 `body_look_active_`；仅当 `Owner(kPose)` 为空（自然到期/被 Release）时 `Schedule` 主线程 `servo_.MoveTo(0, 30, 600)` + 日志 `[body] look hold expired -> center`；若 owner 是别人（如 pet 抢占、body_gesture 执行中）则**不回中**。
  - 兼容：旧 `self.servo.pan` / `self.servo.home` 回调里加 `fx::Arbiter::Get().Release("body_look", lv_tick_get())`（它们直写 MoveTo、不经仲裁，释放避免 look 到期后回中覆盖 pan）。旧 `self.servo.nod/shake` 保持走 `anim`(40)：body_look 持有期间会被挡（显式身体命令优先），可用 `self.body.gesture`(50) 或摸头(70) 抢占——记录在工具描述/文档里。
- **`self.body.gesture(name)`**：Property `name` string 必填。`!servo_ok_` → `"servo not available"`；`nod` → `Schedule servo_.Nod("body_gesture")`；`shake` → `servo_.Shake("body_gesture")`；`look_around` → 新增 `StackChanServo::LookAround(const char* src = "anim") { RequestAction(HeadAction::kLookAround, src); }`；未知 name → 返回列出合法值的错误串。新增 `HeadAction::kLookAround = 4`，`RunAnimLoop` 分支：`MoveTo(y-20, p, 350); delay 450; MoveTo(y+20, p, 350); delay 450; MoveTo(y, p, 300); delay 350;`（`y/p` 取执行时 `last_yaw_/last_pitch_`，MoveTo 负责夹取；结束走既有 `OnAnimDone` 恢复跟随/扫视、`Release(src)`）。`CurrentAction/PendingAction` 诊断编号注释补 `4=look_around`。
- **`self.body.lights(r, g, b, hold_s=0)`**：Property `r/g/b` int 必填 0..255、`hold_s` int 默认 0（0..3600）。`!py32_dev_` → 返回 `"led not available"`。`Claim c = ClaimOf("body_lights"); c.ttl_ms = hold_s * 1000;` `Acquire` 失败 → 返回 busy JSON/错误（带 owner）。成功 → `body_lights_active_=true`、`Schedule` 主线程：`led_manual_=true`，12 灯填 `Rgb888To565(r,g,b)` 发帧。到期检查（同 100ms 维护 tick）：`body_lights_active_ && !Holds(kLed,"body_lights")` → 清标志；`Owner(kLed)` 为空 → `Schedule` 主线程 `led_manual_=false; led_updater_("");`（恢复当前状态灯/自动灯）。旧 `self.led.set_color/turn_off/auto` 在写之前 `Release("body_lights", lv_tick_get())` 并清 `body_lights_active_`（接管语义）；`led.auto` 保持既有输出并额外刷新一次灯色。
- **为什么用既有 tick + 标志而不是新钩子**：`Arbiter::Tick` 只在 `LvglAvatar::OnTick`（依赖 avatar 画布分配成功）里跑；把 `Arbiter::Tick(lv_tick_get())` 也放进 `BoardMaintenanceTick`（每 100ms，portMUX 内仅几条指令）即可保证即使 avatar 不可用，`body_look` / `body_lights` TTL 仍按时回收；到期动作由维护 tick 检 `Holds/Owner` 后 `Schedule` 到主线程，不需改动 `fx_arbiter` 或 `shizhou_avatar.h`。

### D7 维护 tick 汇总（`BoardMaintenanceTick`）

放在 `M5StackCoreS3Board`，由 `InitializeFt6336TouchPad()` 创建的 20ms `touchpad_timer_` 回调调用（`board->PollTouchpad(); board->BoardMaintenanceTick();`），不改其周期、不建任务。内部用成员 `uint32_t maint_tick_`：

- 每 tick（20ms）：无（或仅计数）。
- 每 5 tick（100ms）：`fx::Arbiter::Get().Tick(lv_tick_get())`；`servo_.CheckStallTimeout(now_ms)`；body_look / body_lights 到期检查（见 D6）；空闲卸力检查（见 D4）；堵转采样调度（见 D2）。
- 每 4 tick（80ms）：Speaking LED 包络调度（见 D5）。
- 所有会碰 UART/I2C/较大工作的动作只在条件边沿 `Schedule` 到主线程（`led_env_pending_`、`body_look_active_` 等标志防重复排队）。`Schedule` 前先判断 `Application` 已构造（由 `main` 先 `Application::GetInstance()` 再 `board` 构造，实际安全；投递 lambda 内再检查 `servo_ok_/py32_dev_` 等状态）。

### D8 工具注册与返回风格

- `RegisterBodyMcpTools()` 在构造期无条件调用（与 `RegisterDeviceDescribeMcpTool/RegisterFxMcpTools` 同处），旧 `self.servo.*`/`self.led.*` 原样保留；`self.servo.telemetry` 加在 `RegisterActionMcpTools`（与 `self.get_servo_state` 邻近）。
- 新工具 `look` 返回 JSON 字符串（含 clamped，便于 LLM 知道被夹）；`gesture`/`lights` 成功返回 `true`、失败返回错误字符串（与旧工具风格一致）。

## Risks / Trade-offs

- [hub 的 `ReadLoad/ReadCurrent` 可能恒 0/无效] → 任务顺序强制先落 `self.servo.telemetry` 并实测；若读数无效，停下报告，不写堵转逻辑（阈值需按实测标定）。
- [堵转误判/漏判（阈值照抄 Muse、量纲可能不同）] → 常量为集中 `constexpr` 便于调；确认样本 2、无应答清零；只在 `|goal-pos|>8` 时评估；真机实测时观察 `[stall]` 与 `telemetry` 日志再定稿。
- [采样在主线程读 UART：总线无应答时每次 FeedBack 最坏阻塞 30ms×2] → 仅在动作进行中采样（100ms 一次），并限制持续窗口；无应答即清零不重复惩罚；可接受（与 `self.get_servo_state` 同级）。
- [卸力后头因重力下垂] → 先实测；若下垂明显，把 `servo_idle_release` 默认值改 false（空闲不卸力），仅保留省电/息屏（不可见）与低电量卸力；文档要求写进 `STACKCHAN_CHANGES.md`。
- [低电量卸力被后续 MoveTo 重新使能] → `low_batt_cut_` 在 `MoveTo` 入口直接 return，且 `IdleScanCb` 跳过；恢复后才放行。
- [电池电压寄存器公式不确认] → `GetBatteryVoltageMv` 失败返回 -1，判据仅在 `>0` 时参与；任务里打印实测值核对，必要时只用百分比。
- [NVS 键名超长写失败] → 用 `servo_idle_rel`（14 字符），JSON 名保留 `servo_idle_release`（沿用 `guard_track` 先例）。
- [`body_look` 常驻（hold_s=0）挡住 `self.servo.nod`（anim 40）] → 属仲裁预期（显式 look 45 > 自动 anim 40）；可用 `self.body.gesture`(50)/摸头(70)/新 look 解除；工具描述写清 hold_s 默认 2s。
- [旧 `self.servo.pan/home` 绕过仲裁与 body_look 冲突] → 在两者回调里 Release `body_look`；到期回中只在 `Owner(kPose)==""` 时执行。
- [LED 80ms I2C 写与触摸轮询/其它 I2C 竞争] → 写发生在主线程（Schedule），esp_timer 回调只做轻量调度；不加锁竞争（I2C 驱动自带总线锁）；若非 Speaking/手动/低电量即停，开机空闲无额外 I2C 流量。
- [体积预算 45,024 B] → 新代码预计 ≤5 KB（遥测 ~0.5K、堵转 ~1K、卸力 ~0.6K、LED ~0.4K、body 工具 ~1.5K、日志串若干）；编译后核对 `build/xiaozhi.bin` 增量与 ota_0 余量，超预算再收紧描述/复用代码。

## Migration Plan

- 无数据迁移、无 NVS 键改名；新增 `behav/servo_idle_rel` 默认 true（首次 `SaveBehaviorCfg` 后落盘）。
- 实施顺序（按"先验后写"）：**8.1 telemetry → 真机实测（`self.servo.telemetry` 读 load/current/temp）→ 8.1 堵转检测+动态窗口 → 8.2 卸力（含实测下垂与电压）→ 8.3 灯语 → 8.4 body 命令**；每步独立可编译、可提交，`STACKCHAN_CHANGES.md` 记录位置/功能/依赖/解除条件与实测结论。
- 回滚：按提交 revert；各功能彼此独立（堵转与卸力同在 `StackChanServo` 但互不依赖；body 工具依赖 fx_arbiter 新增 3 个注册项，revert 一起回退即可）。
- 烧录后核对：启动日志含新工具注册、`heap/psram` 无异常、`[servo] torque off/on`、`[stall]`、LED 灯效、旧 MCP 工具回归。

## Open Questions

- `ReadLoad/ReadCurrent` 在本机 hub 上的量纲与静默值（靠 `self.servo.telemetry` 实测后标定；不改变本设计的接口与任务拆分）。
- 卸力后头部是否下垂（实测决定 `servo_idle_release` 默认值；不改变接口与任务拆分）。
- AXP2101 VBAT ADC 寄存器读数与真实电压的偏差（实测校准；不回退百分比判据路径）。
