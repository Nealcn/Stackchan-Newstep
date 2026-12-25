# StackChan 变更记录

按功能阶段追加条目。新条目加在最前面。

---

## [2026-12-25] §8 板级功能评审修订（D1–D5）

对应 openspec change `muse-board-features-review-fixes`。**只改 `main/boards/m5stack-core-s3/m5stack_core_s3.cc` + 本文件**；不新增/改名 MCP 工具与参数，不改阈值/卸力时机/灯语公式。

| 项 | 位置 | 修订 | 说明 |
|---|---|---|---|
| D1 | `StackChanServo::PollStall()` | **只 hold 堵转轴**：`hold_y = y_stall ? ys.pos : yaw_ax_.goal_raw`、`hold_p = p_stall ? ps.pos : pitch_ax_.goal_raw`；角度取 `y_stall ? (hold_y-460)*5/16 : last_yaw_`、`p_stall ? (hold_p-620)*5/16 : last_pitch_` | 修 bug：原实现任一轴堵转会把两轴都写回当前位，偏离 `servo-stall-protection` "让该轴停在该位置" 的要求；非堵转轴现保留 `goal_raw`/`last_yaw_`/`last_pitch_` |
| D2 | `M5StackCoreS3Board::IsLowBattCut()` / `batt_timer_` / `ServoRecoveryLoop` | `low_batt_cut_` **单一真值**：board 新增 `IsLowBattCut()`（`servo_ok_` 时读 `servo_.IsLowBattCut()`，否则读 board 本地标志），替换 `UpdateStatusLed`/`UpdateLedEnvelopeFrame`/`BoardMaintenanceTick`/`OnExitSleepMode` 的 board 标志读取；`batt_timer_` 边沿只在 `servo_ok_` 时调 `servo_.SetLowBattCut(low)`，否则只写本地回退标志；`ServoRecoveryLoop` 恢复时把本地标志同步给 servo 并清本地 | `!servo_ok_` 时 LED 灭灯仍需本地标志；消除两处状态混读与反向补写 |
| D3 | `ClampRuntimeLocked()` / 删除 `CheckStallTimeout()` / `BoardMaintenanceTick()` | 堵转 **5 s 超时解除并入 `ClampRuntimeLocked()`**，顺序固定为：超时解除（`reason=timeout`）→ 反向回撤 ≥2°（`reason=reverse`）→ 夹取；删除 `CheckStallTimeout()` 及 esp_timer 维护 tick 的调用 | 原 100 ms 超时检查在 esp_timer 任务里获取 `bus_mtx_`，而主线程 UART 事务（无应答最坏 4×30 ms）会长时间持锁 → 阻塞触摸轮询/定时器。现 `stalled`/窗口只被主线程锁内访问；**语义等价**：`stalled` 仅被 `ClampRuntimeLocked` 读取，每次 `MoveTo` 先判超时；无 `MoveTo` 时窗口不可观测 |
| D4 | `ToolCall()` / `PostMain()` / `RegisterBodyMcpTools()` / `RegisterActionMcpTools()` | `self.body.gesture` 直接映射 `(int)HeadAction`（nod=1、shake=2、look_around=4）；`PostMain` 的 `kOpGesture` 改 `switch ((HeadAction)a)`，未知值 `default: break`（不再兜底成 look_around）；`self.servo.telemetry` 注册移入 `RegisterBodyMcpTools()` 与 `ToolCall` 处理器相邻 | 消除同一动作两套编号（0/1/2 vs 1/2/3/4）与注册点/实现点分离 |
| D5 | `StackChanServo::WarnDue()` / `SetLedAll()` / `RestoreAutoLed()` | 限流告警 3 处（torque-on、MoveTo 无应答、torque-off）共用 `WarnDue(last_warn_us)`（3 s 节流，三处各自独立计数）；多份"填 12 灯 + `Py32SetLedFrame`"抽 `SetLedAll(uint16_t)`；`self.led.auto` 与 `kOpLedAuto` 共用 `RestoreAutoLed()` | 日志文案与失败日志保持不变 |

**验证（2026-12-25，临时探针验证后已移除，未入库）**：
- 编译通过；`xiaozhi.bin` = **0x3f79c0 = 4,160,192 B**（相对 4,160,240 B **-48 B**），`ota_0` 余 0x8640 = 34,368 B。
- D1 探针（注入假采样：yaw pos=450/load=700、pitch pos=690/load=0，目标 yaw=600/pitch=700）：
  `[fix] D1 yaw stalled=1 goal=450 | pitch stalled=0 goal=700 deg_delta=0` ✓。
- D3 探针：堵转后回拨 `stall_ms` 6 s → 先 `[stall] release axis=yaw reason=timeout`，`ClampRuntimeLocked(443)=443`、`stalled=0`；重新堵转后 `ClampRuntimeLocked(443)` → `reason=reverse`、`443`、`stalled=0` ✓（超时先于反向）。
- D4 探针：`gesture nod/shake/look_around` → `[anim] start 1` / `start 2` / `start 4`；`wave` → `invalid gesture: wave (valid: nod, shake, look_around)` 且无动画启动 ✓。
- 启动日志：`Add tool: self.servo.telemetry`（一次）+ `self.body.look/gesture/lights` 均注册 ✓。

---

## [2026-12-25] 语义化身体命令 `self.body.*`（§8.4）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `main/boards/m5stack-core-s3/fx_arbiter.cc` | `kRegistry` | 新增 3 个来源：`body_look`（kPose，prio 45，Intent，ttl 由 hold_s 给）、`body_gesture`（kPose，prio 50，Intent，动画收尾 Release）、`body_lights`（kLed，prio 50，Intent，ttl 由 hold_s 给）。优先级：`pet 70 > body_gesture/body_lights 50 > body_look 45 > anim 40 > face_track 30 > idle_scan 10` | — |
| 同上 | `fx_arbiter.h` `kLed` 注释 | 灯环字段由"保留位"改为"body_lights 使用" | — |
| `main/boards/m5stack-core-s3/m5stack_core_s3.cc` | `RegisterBodyMcpTools()`、`ToolHandler()/ToolCall()` | 三个新工具共用一个 `std::function` 工厂（避免每个 lambda 类型各带一份 typeinfo/mangled name/manager/invoke）：<br>• `self.body.look(yaw, pitch, hold_s=2, move_ms=400)`：yaw/pitch 先按 Muse 口径夹回（-80..80 / -15..55），再夹回硬件安全窗口（yaw ±45 / pitch 5..60），返回 JSON 含生效值与 `clamped`；申请 `body_look` kPose 租约（ttl=hold_s×1000），失败返回 `{"ok":false,"error":"busy","owner":...}`；成功后投递主线程 `MoveTo`。<br>• `self.body.gesture(name = nod/shake/look_around)`：走 `RequestAction(..., "body_gesture")`，未知 name 返回错误串。<br>• `self.body.lights(r, g, b, hold_s=0)`：申请 `body_lights` kLed 租约，`led_manual_=true` 并发 12 灯帧；租约到期恢复自动灯。 | `fx_arbiter.h` |
| 同上 | `HeadAction::kLookAround = 4`、`StackChanServo::LookAround()`、`RunAnimLoop()` | 新增"张望"头部动作（左 20° → 右 20° → 回中，各段 MoveTo 350/300 ms）；诊断编号注释补 `4=look_around`；`self.get_servo_state` 的动作编号说明同步更新 | — |
| 同上 | `BoardMaintenanceTick()`（§8 维护 tick） | 每 100 ms 调 `Arbiter::Tick(lv_tick_get())`；`body_look_active_ && !Holds(kPose,"body_look")` → 清标志，仅当 `Owner(kPose)` 为空时回中 `(0,30)`（被 pet 抢占则不回中）；`body_lights_active_ && !Holds(kLed,"body_lights")` → 清标志，仅 owner 为空时 `led_manual_=false` + 刷新状态灯 | `fx_arbiter.h` |
| 同上 | `self.servo.pan` / `self.servo.home` / `self.led.set_color` / `self.led.turn_off` / `self.led.auto` | 旧工具接管语义：调用时 `Release("body_look")` / `Release("body_lights")` 并清活动标志，避免到期逻辑覆盖旧工具的操作 | — |
| 同上 | `PostMain(op, a, b, c)` | §8 新增的所有"投递主线程"动作（灯语刷新、body.look 移动、手势、灯色、回中、恢复自动灯、堵转采样、空闲卸力）共用一个 lambda 类型，统一 switch 分派 | — |

`hold_s` 语义：直接复用 `fx_arbiter` 的 kPose/kLed 租约 TTL，不引入第二个计时器；
`hold_s=0` 表示常驻（直到新的 look / 被抢占 / 被旧工具接管）。

---

## [2026-12-25] 说话灯语：LED 亮度随语音包络（§8.3）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `main/boards/m5stack-core-s3/m5stack_core_s3.cc` | `UpdateLedEnvelopeFrame()` | Speaking 期间每 80 ms 读 `stackchan::OutputEnvelope()`，取 `scale = 0.25 + 0.75×clamp(env,0,1)`，Speaking 基色 (255,120,0) 乘 scale 后发 12 灯帧。静音包络（≈0.06）→ scale≈0.295，保持最低可见亮度不熄灭 | `output_envelope.h` |
| 同上 | `BoardMaintenanceTick()` 每 4 tick（≈80 ms） | 仅在 `state==kDeviceStateSpeaking && !led_manual_ && !低电量 && py32_dev_` 且无挂起调度时投递主线程执行；`led_env_pending_` 原子位防堆积 | — |
| 同上 | `UpdateStatusLed(emotion)` | 原构造函数内的状态灯 lambda 抽为方法（非 Speaking → 聆听绿 / 待机灭）。手动灯（`led_manual_` / `body_lights` 持有 kLed）与低电量灭灯优先于包络调制 | — |
| 同上 | `self.led.set_color / turn_off / auto` | 保留原语义；调用时接管 `body_lights` 租约；`led.auto` 额外刷新一次状态灯颜色 | — |

实现边界：不调用 LVGL、不新建 FreeRTOS 任务、不新开音频→灯光通道（复用 `OutputEnvelope()` 原子）、
不改变 `lv_timer` 的 50 ms 周期。

---

## [2026-12-25] 舵机卸力省电（§8.2）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `main/boards/m5stack-core-s3/m5stack_core_s3.cc` | `StackChanServo::torque_released_ / low_batt_cut_`、`ReleaseTorque(reason)`、`SetLowBattCut(bool)`、`IsTorqueReleased()/IsLowBattCut()` | 扭矩状态与开关。`WriteGoalLocked()` 入口：`low_batt_cut_` 时直接 return（不写总线）；`torque_released_` 时先 `EnableTorque(1,1)` + `EnableTorque(2,1)` 再写位置（无应答只限流告警）。`ReleaseTorque` 在 `bus_mtx_` 内关两路扭矩、置标志、已释放时不重复发送 | `SCSCL.h`（`EnableTorque`） |
| 同上 | `BoardMaintenanceTick()` 每 100 ms | 空闲卸力触发：`servo_idle_release && !IsTorqueReleased() && !IsAnimating() && now - LastMoveEndMs() >= 1400` → 投递主线程 `ReleaseTorque("idle")`；日志 `[servo] torque off (idle)` | — |
| 同上 | `InitializePowerSaveTimer()` `OnEnterSleepMode` | 省电/息屏（含 HUD 暂停）时投递主线程 `ReleaseTorque("power_save")`，**不额外发送位置移动指令** | — |
| 同上 | `InitializePowerSaveTimer()` `OnExitSleepMode` | 退出省电后主线程块：`ResumeScan()` 之后若 `IsTorqueReleased()` 则 `MoveTo(LastYawDeg(), LastPitchDeg(), 200)` 回位（先使能扭矩再写位） | — |
| 同上 | `batt_timer_` 回调（60 s） | 低电量判据：`!charging && (level>0 && level<=20 \|\| volt_mv>0 && volt_mv<=3500)`；边沿触发 `SetLowBattCut(true)` + 灭灯，解除时 `SetLowBattCut(false)` + 刷新状态灯。日志 `[batt] level=%d%% charging=%d volt=%dmV low=%d` | — |
| 同上 | `IdleScanCb` | 低电量期间跳过待机扫视（不写总线） | — |
| `main/boards/common/axp2101.h/.cc` | `GetBatteryVoltageMv()` | 新增电池电压读取：`ReadRegs(0x34, buf, 2)` → `((buf[0] & 0x3F) << 8) | buf[1]`，读取失败返回 -1（-1 时不参与低电量判据，可退回纯百分比） | `i2c_device.h` |
| 同上 | `BehaviorCfg` / `LoadBehaviorCfg` / `SaveBehaviorCfg` / `BehaviorCfgToJson` / `self.behavior.get_config` / `self.behavior.set` | 新增布尔项 `servo_idle_release`（默认 true）。**NVS 短键 `servo_idle_rel`**（14 字符，守 NVS 15 字符上限；JSON 字段名仍是 `servo_idle_release`，沿用 `guard_track` ↔ `touch_guard_skip_tracking` 先例） | `settings.h` |

低电量保护语义：卸力 + 灭灯 + `MoveTo` 跳过不写总线；充电或电量/电压恢复后解除并恢复正常灯控与舵机行为。

**真机实测（2026-12-25）**：
- 空闲 1.4 s 后串口出现 `[servo] torque off (idle)`（多次复现）；卸力态下 `MoveTo` 后 `IsTorqueReleased()` 归 0（自动重新使能）。
- **卸力下垂结论**：4 个姿态（yaw 0 / pitch 55、30、5，以及 yaw 45 / pitch 30）各卸力保持 4 s，
  位置读数变化均为 `0 raw`（0.00°）→ **本机无重力下垂**，`servo_idle_release` 保持默认 `true`。
- **电池电压校准**：`GetBatteryVoltageMv()` 读数 `4157 / 4156 mV`，对应 `level=100% charging=0`，
  与满电 ~4.2 V 吻合 → 电压寄存器（0x34/0x35）公式可用，低电量 `≤3500 mV` 判据按设计生效。
- 省电/息屏路径：`PowerSaveTimer` 60 s 进入省电时，因空闲卸力已在 1.4 s 前完成，`power_save` 卸力
  为幂等 no-op（不重复发命令）；将 `servo_idle_release=false` 后实测看到 `[servo] torque off (power_save)`，
  唤醒（`Exiting power save mode`）后 `MoveTo(last)` 回位并重新使能扭矩（`IsTorqueReleased()` 归 0）。
- 压力/回归：连续 30 次 `body.look / gesture / lights` 调用（含动画排队覆盖/忽略重复）无 panic、无泄漏；
  空闲运行 3.5 分钟 0 panic、0 次 `[stall]` 误报、PSRAM 恒定（3,676,560 B，min 3,375,460 B）。

---

## [2026-12-25] 舵机堵转保护 + 运行时窗口动态收紧（§8.1）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `main/boards/m5stack-core-s3/m5stack_core_s3.cc` | `StackChanServo::ReadTelemetry()` / `ReadAxisLocked()` | 只读遥测：`bus_mtx_` 内对 ID1/ID2 各一次 `FeedBack(id)`（一次事务读 15 字节），用 `ReadPos(-1)/ReadLoad(-1)/ReadTemper(-1)/ReadCurrent(-1)` 从 `Mem` 解码；该轴无应答时四项全 -1（未知），绝不以 0 代替 | `SCSCL.h` |
| 同上 | `self.servo.telemetry` MCP 工具 | 只读、无参数，返回 `{"yaw":{"pos","load","current","temp"},"pitch":{...}}`；`!servo_ok_` 时返回与 `self.get_servo_state` 一致的 "servo not available (UART init failed)" 错误串 | `mcp_server.h` |
| 同上 | `PollStall()` / `EvalAxisLocked()` / `ClampRuntimeLocked()` / `CheckStallTimeout()` / `ReleaseStallTimeoutLocked()` | 堵转判定与窗口收紧（详见下） | — |
| 同上 | `MoveTo()` / `WriteGoalLocked()` | `MoveTo` 抽出总线写为 `WriteGoalLocked()`（低电量跳过 / 卸力态先使能扭矩）；写位前按该轴运行时窗口夹取 raw，被夹改时按生效 raw 反算 `last_yaw_/last_pitch_` | — |
| 同上 | `BoardMaintenanceTick()` | 每 100 ms 在"动作在飞或刚结束（`now - last_move_end <= 150` 或 `IsAnimating()`）"时投递主线程执行 `PollStall()`；每 100 ms 调 `CheckStallTimeout(now_ms)`。采样只在动作期间发生，空闲不采样 | — |

**判定阈值**（照抄 Muse `hal_servo.cpp`）：`STALL_MIN_TARGET_DELTA_RAW=8`、`STALL_MAX_POS_DELTA_RAW=1`、
`STALL_CURRENT_RISE_THRESH=80`、`STALL_LOAD_RISE_THRESH=150`、`STALL_CURRENT_ABS_THRESH=350`、
`STALL_LOAD_ABS_THRESH=650`、`STALL_CONFIRM_SAMPLES=2`；采样周期 100 ms。

**判定规则**：仅当 `|goal − pos| > 8 raw` 才评估；连续 2 次有效采样满足"位置变化 ≤ 1 raw"且
"（电流增量 ≥ 80 或负载增量 ≥ 150 或 |电流| ≥ 350 或 |负载| ≥ 650）"判堵转；
**读不到位置（`ReadPos == -1`）视为未知**：不计入确认、清零连续计数、绝不触发堵转。

**收紧与解除**：判堵时以当前位置收紧该轴运行时窗口（正向堵 → 上限收到当前位置；负向 → 下限），
并在同一把锁内把目标 hold 在该位（不再向堵转方向施力）；此后所有 `MoveTo` 目标被夹进收紧后的窗口。
解除条件（自定，写在此处）：**① 目标反向回撤 ≥ 2°（raw 差 ≥ 7）立即解除**（恢复初始窗口，
日志 `[stall] release axis=… reason=reverse`）；**② 距上次堵转 ≥ 5 秒且无新堵转自动解除**
（`reason=timeout`）。初始窗口 = yaw ±45°（raw 316..604）、pitch 5..60°（raw 636..812）。

**真机实测（`self.servo.telemetry`，2026-12-25）**：

| 状态 | yaw pos | yaw load | yaw current | yaw temp |
|---|---|---|---|---|
| 静止保持 | 458 | -45 | **0** | 24 |
| 移动中（`MoveTo` 800 ms） | 406→586 | -150 ~ +180 | **0** | 25 |
| 卸力后（torque off） | 458 | 0 | **0** | 24 |

结论：本机 hub 的 `ReadLoad` 有真实变化（保持 -45 / 移动 -150..+180 / 卸力归 0），
`ReadTemper` 23–25 °C 正常，`ReadPos` 正常；
**`ReadCurrent` 恒为 0 —— 该 hub 不返回电流读数**。因此堵转判据实际依赖 `load` 分支
（增量 ≥ 150 / 绝对值 ≥ 650），`current` 分支保留但在本机恒不触发；无应答时四项 -1 且被当作未知。

---

## [2026-12-23] 眼-颈协同（VOR）+ 眨眼/扫视过渡（#2）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `main/boards/m5stack-core-s3/m5stack_core_s3.cc` | `StackChanServo::LastYawDeg/LastPitchDeg` | 只读访问器，返回 `last_yaw_/last_pitch_`（MoveTo 更新） | — |
| 同上 | `FaceTracker::SetLookLeadCallback`、`Track()`、`M5StackAvatarDisplay::SetLookLead` | `Track()` 在 clamp 之后、`MoveTo` 之前计算 `dy=(yaw_-LastYawDeg())/45`、`dp=(pitch_-LastPitchDeg())/55` 并回调 `(-dy*0.9f, -dp*0.9f)`；板级构造函数/舵机恢复路径在 `Start()` 前注入回显 → `avatar_.SetLookLead`（只写原子） | `std::function` |
| `main/boards/m5stack-core-s3/shizhou_avatar.h` | `SetLookLead`、`OnTick`、`DrawEye`、`FillEllipse`、`SetGaze` | look 目标 clamp ±0.40、`look_until_ms_=now+300`、原子存储；`OnTick` 一阶趋近 0.35/50ms、300ms 后目标归零；`DrawEye` 对非 Thinking/Embarrassed/Glance 把 look 叠加到 gaze 后 clamp ±1.0（系数 3.0、r=8 不变 → 最大 ±3px）；眨眼改目标 + 一阶趋近 0.30/50ms，`DrawEye` 在 ratio≥0.15 时画竖向压扁椭圆（`FillEllipse` 基于 `FillRoundRect`）、否则 4px 横线，`BlinkAllowed()==false` 保持全开；扫视 `gaze_h_/gaze_v_` 拆目标/现值，一阶趋近 0.25/50ms；`SetGaze`（预览 `--gaze` 用） | `std::atomic` |

---

## [2026-12-23] 动效仲裁模型 fx_arbiter（#1）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `main/boards/m5stack-core-s3/fx_arbiter.h/.cc` | `fx::Arbiter`、`fx::ClaimOf()` | 字段位掩码 `kFace/kOverlay/kLook/kMouth/kPose/kLed/kRender`；每字段 `{owner, prio, expire_at}`；`Acquire` 原子全有或全无（空闲/过期/同源续租/高优先级抢占），成功刷新租约；高优先级抢占打 `[arb] <src> preempt <owner> field=0x..`；`Release`/`Tick`/`Holds`/`Owner`/`Status`；portMUX 短临界区，锁内不碰 LVGL/UART；注册表 11 项（9 个来源 + `internal`/`restore`）集中定义 | `freertos/FreeRTOS.h` |
| `main/boards/m5stack-core-s3/shizhou_avatar.h` | `OnTick`/`Draw`/`EnableHud`/`DisableHud`/`ApplyFace`/`StartSpeaking`/`StopSpeaking` | OnTick 开头 `Tick()` 回收租约；`Draw` 的 HUD 判定改 `Holds(kRender,"hud") && hud_.Ready()`；`EnableHud` 成功后 `Acquire("hud")`、`DisableHud` `Release("hud")`；`ApplyFace(src,e,o)` 申请 kFace+kOverlay 成功才写状态（`SetExpression/SetOverlay` 转调 `"internal"`）；`StartSpeaking(ms)` 申请 ttl=ms 的 `mouth`、`StopSpeaking` 释放，`speaking` 看 `Holds(kMouth,"mouth")`；随机扫视每 1500ms 先 `Acquire("look_saccade")` | `fx_arbiter.h` |
| `main/boards/m5stack-core-s3/m5stack_core_s3.cc` | `SetEmotionFrom`/`OnPetted`/`RequestAction`/`RunAnimLoop`/`FaceTracker::Track`/`Pause`/`IdleScanCb`/`RegisterFxMcpTools` | `SetEmotion`→`tts_emotion`(50)，MCP `self.face.set_emotion`→`mcp_emotion`(60)；摸头 `ApplyFace("pet", Loving, heart+blush)` 失败直接 return，`Tilt("pet")` 以 pet 身份申请 kPose，`OnTick` 发现 `!Holds(kFace,"pet")` 时 `ApplyFace("restore", prev...)` 恢复进入前表情；`RequestAction(a, src="anim")` 入口 `Acquire(ClaimOf(src))` 失败即不执行，pending 单槽存 `pending_src_`、覆盖打 `ESP_LOGW`，`RunAnimLoop` 结束 `Release(anim_src_)`；`FaceTracker::Track` 申请 `face_track`（失败 `no_move_count_++; return;`），`Pause()` 释放；`IdleScanCb` 用 `Acquire("idle_scan")` 取代 `anim_running_` 判断；新增只读工具 `self.fx.get_claims`（7 字段 owner + 剩余 ttl_ms，-1=常驻） | `fx_arbiter.h` |

---

## [2026-12-23] host 预览工具 `tools/avatar-preview/`（#3）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `tools/avatar-preview/Makefile` | `all` / `clean` | host 直接编译固件同一份 `shizhou_avatar.h`、`hud_renderer.cc`、`fx_arbiter.cc`（不复制、不改写）；`CXX` 可覆盖（默认 g++，`-std=c++17`，补 `-DM_PI`） | GNU make、host C++17 编译器 |
| `tools/avatar-preview/preview.cpp` | `main()` | CLI `--expr/--overlay/--gaze/--speak/--hud/--frames/--tick-ms/--out/--dump80`；固定随机种子；输出 `frame_NNN.png`（stored deflate，无 zlib 依赖）+ 320×240 RGB565 raw；`--dump80` 输出与真机 `HudRenderer::DumpFrame` 载荷同构的 80×60 帧（8 字节头 + 4×4 平均） | `lvgl_shim` |
| `tools/avatar-preview/lvgl_shim/lvgl.h` / `lvgl_shim.cpp` | 全部 | 最小 LVGL host 兼容层：`shizhou_avatar.h` 的 22 个 `lv_*` + `hud_renderer.cc` 的 2 个 invalidate；立即模式光栅化到 RGB565（4×4 超采样）；虚拟时钟与 `lv_timer` 驱动 | 无 LVGL 本体依赖 |
| `tools/avatar-preview/lvgl_shim/esp_stubs.h` 等 | 桩头 | `heap_caps_malloc/free`、`esp_timer_get_time`、`ESP_LOG*`、`freertos/FreeRTOS.h`（portMUX 空操作）；`esp_heap_caps.h`/`esp_log.h`/`esp_timer.h` 为薄包装 | 标准库 |
| `tools/avatar-preview/README.md` | — | 用法、与真机同源说明、非权威离线预览定位、已知差异 | — |

另：为支持 `--gaze`，`shizhou_avatar.h` 新增 `LvglAvatar::SetGaze(h,v)`（固定基础视线并停止随机扫视；设备运行时不调用）。
`fx_arbiter.cc` 在 host 编译时经 shim 的 `freertos/FreeRTOS.h` 把临界区退化为空操作（单线程）。

---

## [2026-12-23] 设备自描述（#5 固件侧）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `main/mcp_server.h` / `main/mcp_server.cc` | `DeviceGuideText()`；`ParseMessage()` 的 `initialize` 分支 | MCP `initialize` 响应新增 `instructions` 字段（与 `self.device.describe` 的 `guide` 同一段文本）；改用 cJSON 构建保证转义；`serverInfo.name`（`BOARD_NAME`）与 `version`（`esp_app_get_description()->version`）不变 | cJSON |
| `main/boards/m5stack-core-s3/m5stack_core_s3.cc` | `RegisterDeviceDescribeMcpTool()`；构造函数调用 | 新增只读 MCP 工具 `self.device.describe`（无参数）：返回 `schema/device_family=neal-gadget/model_id=neal-stackchan-cores3/model_name/fw_version/ui{panel,width,height,modes}/caps[]/limits{yaw_deg,pitch_deg}/guide` + 运行期 `face_mode`。`caps` 严格用契约 9 个名称，`servo.pan_tilt`/`camera.gc0308` 按 `servo_ok_`/`camera_->IsOk()` 声明 | `esp_app_desc.h`、`DeviceGuideText()` |

契约以更新版文档「附三」（服务端 2026-12-23 已落地）为准：不改任何工具名、不接触服务端别名表。`face_mode` 取 `face_mode_hud_`（与 `self.screen.get_face_mode` 同源）。

---

## [2026-12-19] 唤醒词阈值 0.30 → 0.38，压掉 0.37 档误唤醒

**数据**（25 分钟抓包 `wake5.log` 及历史日志）：

| 类型 | prob |
|---|---|
| 误唤醒（人说话触发） | 0.369330 / 0.370808 / 0.371414 |
| 真人喊「土豆土豆」 | 0.381079 / 0.381783 / 0.385959 / 0.395854 / 0.401684 |

阈值 0.30 时误唤醒概率 0.369–0.371 全部越过；调到 **38（0.38）** 后误唤醒被挡，
真人喊话留有的最小余量约 0.001（0.381），偏紧。

**改动**：`CONFIG_CUSTOM_WAKE_WORD_THRESHOLD` 30 → 38（`sdkconfig.defaults`
与本地 `sdkconfig`）。阈值经 CMake 构建时写入 `generated_assets.bin` 的
`index.json`（`multinet_model.threshold`），**需整机烧录**才会生效。

**验证**：烧录后启动日志 `multinet detect threshold set to 0.380000`、
`[ww] init: model=mn6_cn threshold=0.38`。若发现漏唤醒，回调到 36–37 之间
（0.36/0.37 对 0.37 档误唤醒无法过滤，只有 38 是整数百分比里能分开两者的值）。

---

## [2026-12-19] 单击屏幕进入聆听补上 20 秒超时

**现象**：没喊唤醒词，人说话设备也会回答。

**定位**（25 分钟抓包 `wake5.log`，2026-12-01）：

- 单击屏幕（FT6336 单击 → `ToggleChatState` → `HandleToggleChatEvent` → `SetListeningMode`）
  这条路径**不设 `listening_start_time_`**，20 秒聆听超时兜底不生效。
  日志：`734605 idle -> listening`（前无唤醒词日志）→ 30 秒后
  `>> 对对对啊，嗯，这个地图…` 被转写并回答。
- 另有 3 次唤醒词误判（prob 0.369–0.371，阈值 0.30），以及回复后 20 秒连续聆听窗口
  （设计行为）。

**改动**：`Application::SetListeningMode` 统一设置 `listening_start_time_`，
覆盖单击/唤醒词进入聆听的所有入口。tts stop 路径本身已有计时，不受影响。

**验证**：编译通过；烧录后启动正常（WiFi/WS 连接 → idle）。单击屏幕后不应答应 20 秒回到待命。

---

## [2026-12-01] 修复待机时 SI12T 误触发导致的"自己被唤醒"

**现象**：没人喊它，设备却自己开始一轮对话（发"主人揉了揉土豆的头"给服务器，
LLM 回话并播报）。

**定位**（25 分钟串口抓取 + 原始寄存器探针，非推测）：

```
405145  si12t reg 0x10: 0x00 -> 0x15 (z0=1 z1=1 z2=1)   ← 三个区同时置位
405655  SI12T touch -> power-save local only
```

- **三个区同时跳非零**：真人摸头只会碰到一个区；多区同时置位是电容基线漂移的
  典型特征。8 次最常见跳变全是 z2 单区跳一下又回去（100–200ms），未达确认阈值。
- **全部发生在省电期间**：进省电时背光 70→50、灯环灭，清醒时一次都没出现。
- 之前怀疑的舵机扰动与追踪器竞争都被日志排除：误判前 113 秒完全静默，
  且 `FaceTrack: Resumed` 是 `OnPetted()` 的**后果**（`OnPetted` 先调
  `SetActiveLocked(true)` → `Resume()`，日志行打在 `SI12T touch` 之前）。

**改动**：

| 改动 | 位置 | 作用 |
|---|---|---|
| 省电态摸头只做本地反应，不发服务器 | SI12T 路径 | 直接堵住症状 |
| 追踪器恢复后 1 秒内不判定触摸 | `FaceTracker::Resume()` 记 `resume_ms_` | 堵住"刚恢复"竞态 |
| 追踪期判定改用"追踪器已恢复" | `IsTrackerResumed()` 取代 `IsTracking()` | 原语义是"人脸正在动"，追踪刚恢复时为 false → 保护落空 |
| 原始寄存器探针 | `si12t reg 0x10` 日志 | 读数一变就打一条，复现时可直接判定是单区还是多区 |

省电态下摸头仍会**唤醒设备**（`power_save_timer_->WakeUp()`），只是不再发起对话。

**实测**：25 分钟抓取中复现 3 次误触发，全部走 `power-save local only`，
`SendUserText` 计数 0 —— 没有一次服务器往返。0 panic、0 Guru；
PSRAM 末 8 个采样跨度 1 KB（3576024–3577108），无泄漏。

---

## [2026-12-01] 点阵密度与说话跳动幅度调整

- 点阵 78 → 60（实机观感偏密）；`scripts/gen_hud_dots.py` 同步改为 60，表已重新生成
- 包络外扩系数 0.30 → 0.55；外扩上限 60 → 62（9x9 贴片最远 66，仍在脏区清理半径 68 内，
  距内圈导引环 70 留 3px）
- 帧耗时 9.8 ms → 9.5 ms（点更少）

---

## [2026-12-01] HUD 纯净模式、省电冻结与摸头本地化（hud-clean-screen）

- **HUD 模式隐藏文字**：`LcdDisplay::SetHudCleanMode(bool)` 隐藏 `status_bar_`
  （常驻状态 + 临时通知）与底部聊天字幕，保留顶栏图标；退出时恢复进入前的字幕设置。
  必须隐藏容器而非逐个子标签：`SetStatus` / `ShowNotification` 每次都会重新显示子标签。
  `SetActiveLocked` 增加守卫，防止状态变化时把 `status_bar_` 重新显示出来。
- **省电冻结**：`M5StackAvatarDisplay::SetPowerSaveMode` 维护 `power_save_`，
  HUD 模式下暂停 `LvglAvatar` 的帧刷新；`HudRenderer::SetPaused` 在恢复时补偿暂停时长，
  弧与点阵从原相位继续。`face` 模式行为不变。
- **摸头本地化（仅 HUD）**：SI12T 与 FT6336 两处摸头在 HUD 下不再 `SendUserMessage`，
  保留 `OnPetted()`（歪头 + 情绪灯；爱心表情被 HUD 覆盖不可见）。
  `pet_triggered_`、冷却与手势状态机不变，滑动/单击/双击照常。
- **统一入口**：`ApplyHudCleanMode()` 覆盖 `SetHudMode`、开机 `TryInitAvatar`、
  `SetPowerSaveMode` 三个入口；判定用 `avatar_.HudMode()`（实际渲染状态，不看请求态）。

### 验证

| 项 | 结果 |
|---|---|
| 编译 / 烧录 | 通过，启动无 panic |
| 开机 NVS=hud | 日志 `HUD clean mode: 1`，HUD 帧耗时 ~9.8 ms |
| 省电进入 | `Enabling power save mode` 之后 Hud 帧计数停止（画面冻结），背光 50% |
| 文字隐藏 / 唤醒恢复 / 摸头 / 手势回归 | 待实机目视与触摸复核 |

---

## [2026-12-01] 环形 HUD 按 hud2 规格重做（阶段 3 修正）

参照外部规格 `hud2-spec.md` 重写视觉层（几何、分层、调色板、节奏全部按文档数值）：

| 层 | 内容 |
|---|---|
| 静态 | 导引环 109.5 / 94.5 / 93 / 70；外刻度 180 根（每 2°，亮暗交替，每 15 根加长到 97..109）；内刻度 120 根（每 3°，更暗更短）；8 段弧槽 |
| 弧 | 中心线 87、宽 5（84.5..89.5），每段 32°、缝隙 13°，起点 −83°，8 色调色板；进度 `0.28+0.68·(0.5+0.5·sin(0.9t+i·0.9))`，不再由包络直接驱动 |
| 点阵 | 78 点，`r=sqrt(U(0.08,1))·60` 极坐标分布，8 色，5/7/9 三档高斯辉光加法叠加，缓慢公转（约 63 s 一圈） |
| 涟漪 | `env>0.35` 时 220 点暗环，半径 31.5→70 荡出 |

静态层改为自写光栅化（环形/径向刻度/圆弧带都带抗锯齿），不再借 LVGL 画刻度：
300 根刻度用 `lv_draw_line` 启动时开销大且无法控制 1.1/1.5 px 的线宽。

### 两个真 bug

1. **辉光核用 `int8_t` 存 0..255 权重**：中心权重 255 变成 −1，被
   `if (wgt <= 0) continue` 当成无覆盖跳过 —— 每个点画出来是空心方块，
   实测中心亮度为 0、四周反而更亮。改 `uint8_t` 后中心亮度 16 → 65，
   剖面恢复为单调衰减的高斯。
2. **串口转储被换行转换改写**：工程开了 `CONFIG_NEWLIB_STDOUT_LINE_ENDING_CRLF`，
   newlib 会把 stdout 里每个 0x0A 扩写成 0x0D 0x0A。表现是固定丢两块：
   一块数据里含 0x0A，另一块的**块序号 10 本身就是 0x0A**，块头被改写成
   0x0D 0x0A 后整块消失。改为 base64 + 十六进制头部的全 ASCII 分块
   （`H3` magic，每块 384 字节 / 512 字符，自带序号、总块数、XOR）。

### 验证

| 项 | 结果 |
|---|---|
| 帧还原 | 160×120 抓包 101/101 块校验通过（修 CRLF 问题后 0 坏块） |
| 点数剖面 | 中心 65 / 上下 43,16 / 左右 29,30 —— 单调衰减，无空心 |
| 几何 | 8 段弧起止角、13° 缝隙、四条导引环、内外刻度带均与规格一致 |
| 帧耗时 | 11.9 ms（env≈0.06）/ 11.9 ms（env≈0.55），峰值 15–18 ms，仍在 50 ms 周期内 |
| 复位 | 0 次 panic |

> 真实语音下的高包络表现（点阵外扩 30%、涟漪）仍待实际对话复核。

---

## [2026-11-30] 环形 HUD 表情渲染层（阶段 3）

- **新增**：`main/audio/output_envelope.h` —— 音频层与显示层共享的包络通道
- **修改**：`audio_service.cc` 在 `codec_->OutputData()` 之前计算 PCM 的 RMS 并写入原子变量

### 分层处理

包络通道放在 `main/audio/` 而不是板级目录：音频层不应反向依赖板级头文件。
`hud_renderer.h` 里的 `EnvelopeRef()` 改为转发到 `stackchan::OutputEnvelope()`，
两侧共用同一个函数内静态对象。

### 硬约束（已复核）

音频任务里**只有**一次原子写：不调用 LVGL、不接触画布、不加锁、不做 I/O。
RMS 计算是 ~960 次乘加，相对编解码可忽略。

### 实测后修正（实机看不到弧与点阵）

首版上机后用户反馈"只看到圈和文字"。实测包络峰值只有 **0.17**，三处都不可见：

| 问题 | 修正 |
|---|---|
| RMS 线性映射太保守，语音 RMS 仅 0.02~0.20 | 改为 `sqrt(rms) * 1.8` 感知映射（0.17 → 0.66） |
| 点阵基准亮度 0.25，实机几乎看不见 | 提到 0.45 |
| 未填充的弧段完全不可见，安静时只剩刻度环 | 在静态层绘制 8 段"轨道"，脏区从静态层恢复而非涂黑 |

### 关键缺陷：画布未失效，屏幕停在首帧

用户反馈"轨道的弧和点阵都没有"。根因不在绘制，而在**没有通知 LVGL 重绘**：
HUD 把图元直接写进画布缓冲，绕过了 LVGL 的绘制管线。静态刻度环能看见，
是因为它在初始化时通过 `lv_canvas_init_layer/finish_layer` 走过一次 LVGL 渲染；
之后每帧的直接写入从未失效，屏幕就永远停在那一帧。

修复：`Tick()` 末尾对动态区所在方形调用一次 `lv_obj_invalidate_area()`。
这是整轮排查里最贵的一课 —— 前面调包络映射、亮度、轨道都只是"让缓冲区里的
内容更好看"，但用户根本看不到缓冲区。

### 验证

| 项 | 结果 |
|---|---|
| 包络链路 | 开机提示音播放时 HUD 读到 `env=0.10 / 0.02`（接入前恒为 0） |
| 轨道可见性 | ASCII 转储确认整圈 8 段轨道连续可见 |
| 屏幕刷新 | `lv_obj_invalidate_area` 每帧失效动态区，0 panic，帧耗时 13-14ms |
| 音频链路 | 播放期间无 audio/I2S/codec 报错 |
| 复位 | 0 次 panic |
| 帧耗时 | 播报期间 7.1–11.3 ms（随系统负载波动） |

> 真实语音的高包络值需实际对话验证；本次因 OTA 服务器一度不可达、
> 设备卡在激活阶段，改用开机提示音完成了链路验证。

---

## [2026-11-30] 环形 HUD 表情渲染层（阶段 2）

- **新增**：8 段进度弧 + 78 点中心辉光点阵 + 三档高斯贴片 + 固定相位 Bayer 抖动
- **文件**：`hud_renderer.{h,cc}`、`dottable.inc`（78 点黄金角螺旋参数表，234 字节）

### 三处必须记下的性能/正确性教训

1. **不要整屏从静态层搬运**。首版每帧 `memcpy` 150KB（PSRAM→PSRAM）耗时 **18ms**，
   超出帧预算。动态图元只在内圆与弧带内，而静态层在这两块本来就是纯黑，
   改为只清脏区（~48KB memset）后降到 6.6ms。
2. **不要用 `lv_draw_arc` 画宽 14 的弧**。8 段圆弧经 LVGL 图层混合单帧要 **30–36ms**。
   改为直接写像素的径向绘制后降到 ~8ms。
3. **不要在逐像素循环里调用 `sinf/cosf`**。逐半径的逐像素三角函数会让单帧涨到
   15–21ms；改为增量旋转（每像素 4 乘 2 加，每半径仅 2 次三角函数）后回到 ~8ms。
4. **ASCII 转储必须与绘制同线程**。跨线程（esp_timer 任务读、LVGL 任务写）
   读到的是画到一半的帧，表现为画面破碎；已改为在 LVGL 回调内转储。

### 几何正确性（数值验证）

用 `DebugArcProfile()` 统计弧带内亮像素的角度分布（36×10° 分箱）：

| 注入包络 | 填充比例 | 直方图 | 判定 |
|---|---|---|---|
| 0.75 | 6/8 段 = 270° | `999999999999999999.........999999999` | 填充区从 −90° 连续到 +180°，缺口 90°，**完全吻合** |

- 弧起点：12 点方向（屏幕坐标 −90°），角度增大即顺时针
- 段间留 6° 缺口，8 段均分 45°
- 点阵外扩上限收紧到 1.12 倍，避免高包络时越界侵入弧带

### 帧耗时（含调试转储）

| 场景 | 耗时 |
|---|---|
| env≈0.2 | 7.1 ms |
| env≈0.8 | 8.7 ms |
| 转储帧（每 100 帧） | +4 ms 左右 |

SPI 满帧 30.7ms + 渲染 8.7ms ≈ 39.4ms，仍在 50ms 周期内。

---

## [2026-11-30] 环形 HUD 表情渲染层（阶段 0 / 阶段 1）

- **文件**：`main/boards/m5stack-core-s3/hud_renderer.{h,cc}`（新增）
  `main/boards/m5stack-core-s3/shizhou_avatar.h`（画布访问器 + 模式分流）
  `main/boards/m5stack-core-s3/m5stack_core_s3.cc`（挂接 + MCP 工具 + 基线日志）
  `main/audio/audio_service.cc`（阶段 3 才接入语音包络）
- **位置**：`LvglAvatar::Init()` 传入既有画布；`LvglAvatar::Draw()` 按模式分流
- **功能**：环形 HUD（静态刻度环 + 导引环；阶段 2 起加 8 段弧与 78 点阵，阶段 3 接语音包络）
- **依赖**：复用现有 320×240 RGB565 画布，**不另开第二块全屏画布**；
  额外新增 153,600 B PSRAM 静态层
- **开关**：NVS `display/face_mode`（`face` / `hud`）+ MCP 工具 `self.screen.set_face_mode`
- **风险**：帧率 / 内存 / 线程（绘制只在显示线程，音频任务仅写原子包络值）

### 阶段 0：内存基线（30 分钟，60 个采样点）

| 指标 | 数值 | 判定 |
|---|---|---|
| PSRAM 剩余（稳态平台，末 13 采样） | 3,577,288，跨度 **1,312 B** | 优于 ±4 KB 要求 |
| PSRAM 历史最小值 | 3,375,536，**全程 60 采样取值唯一** | 未创新低，无泄漏 |
| 内部 RAM 剩余（稳态） | 38,843..40,727，跨度 1,884 B | 正常波动 |
| 复位 / Guru Meditation | 0 / 0 | 稳定 |

曲线中出现的台阶（−78 KB / +24 KB / −51 KB / +42 KB / −44 KB）与
`FaceTrack: Resumed`（对话开始）在时间上成对出现，属对话期临时分配，非单调下滑。

### 阶段 1：静态层

- **镜像**：`0x3f1420`（阶段 0）→ `0x3f2600`（含 HUD），HUD 代码占 **4,576 B**
- **ota_0 余量**：60,384 B → 55,808 B
- **PSRAM**：静态层分配后剩余 3,523,108（较基线 −155,476 B = 静态层 153,600 B + 开销）
- **渲染验证**：通过 `CONFIG_STACKCHAN_DEBUG_ASCII_DUMP` 把画布转储为 ASCII 核对
  - 每帧 43 个非空采样点，**角向间隔中位数 6.0°** → 恰好 60 根刻度
  - 半径 93..112（刻度带设计值 102..110，采样量化误差）
  - 中心区域为空（阶段 1 无点阵，符合预期）
- **回归**：切回 face 模式后 PSRAM 回到 3,677,672（与基线差 ~900 B，在噪声内），静态层正确释放；
  触摸 / 舵机 / 语音 / WS 连接均正常

### 新增调试开关

| Kconfig | 默认 | 用途 |
|---|---|---|
| `CONFIG_STACKCHAN_DEBUG_ASCII_DUMP` | n | 周期把画布转储为 ASCII 栅格到串口，便于无摄像头核对画面 |
| `CONFIG_STACKCHAN_I2C_DETECT` | n | 开机扫描全部 I²C 地址（原有，本次随基线测量一并整理） |

---
