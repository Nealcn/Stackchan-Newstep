# Tasks

## 1. §8.1 舵机遥测与堵转保护

- [x] 1.1 `StackChanServo` 新增遥测读取（`bus_mtx_` 内对 ID1/ID2 各一次 `FeedBack(id)` → 用 `ReadPos(-1)/ReadLoad(-1)/ReadTemper(-1)/ReadCurrent(-1)` 从 `Mem` 解码；失败该轴四项 -1），并注册只读 MCP 工具 `self.servo.telemetry`（无参数，返回 `{"yaw":{pos,load,current,temp},"pitch":{...}}`；`!servo_ok_` 返回与 `self.get_servo_state` 一致的错误串；只读不改状态）。验证：`idf.py build` 通过；工具注册日志出现 `Add tool: self.servo.telemetry`
- [x] 1.2 真机实测（先验后写 gate）：烧录后调用 `self.servo.telemetry`，分别记录静止、正常移动、手动轻挡舵机时的 pos/load/current/temp；确认 hub 的 `ReadLoad`/`ReadCurrent` 有真实变化、无应答时为 -1 且未被当判据。验证：把实测读数写进 `STACKCHAN_CHANGES.md`；若读数为常量 0/-1，停下报告，不进入 1.3
- [x] 1.3 `StackChanServo` 加入堵转状态与判定：常量 `STALL_MIN_TARGET_DELTA_RAW=8 / STALL_MAX_POS_DELTA_RAW=1 / STALL_CURRENT_RISE_THRESH=80 / STALL_LOAD_RISE_THRESH=150 / STALL_CURRENT_ABS_THRESH=350 / STALL_LOAD_ABS_THRESH=650 / STALL_CONFIRM_SAMPLES=2`；`PollStall()` 在 `bus_mtx_` 内按"无应答清零、`|goal-pos|>8` 才评估、连续 2 次有效采样"判定，判堵时收紧 `runtime_min_raw_/runtime_max_raw_`、写当前位 hold 并打 `[stall]` 告警日志；把 `MoveTo` 的写总线抽为 `WriteGoalLocked()` 并加入 raw 级运行时窗口夹取；`CheckStallTimeout()` 实现 5 秒超时解除与反向回撤 ≥2° 解除（带 `[stall] release` 日志）。验证：编译通过；host 断言/日志检查判定与解除逻辑（可临时用单测或注入假采样）
- [x] 1.4 `BoardMaintenanceTick()` 接入 `touchpad_timer_`（`InitializeFt6336TouchPad` 的 20ms 回调里 `PollTouchpad(); BoardMaintenanceTick();`）：每 5 tick（100ms）在"动作在飞或刚结束（`now-last_move_end <= 150` 或 `IsAnimating()`）"时 `Application::Schedule` 到主线程执行 `servo_.PollStall()`；每 100ms 调 `servo_.CheckStallTimeout(now_ms)`。验证：编译通过；动作期间日志/采样节拍约 100ms（不刷屏），空闲无采样
- [x] 1.5 在 `STACKCHAN_CHANGES.md` 追加 8.1 条目（文件/位置/功能/依赖 + 解除条件 + 实测读数/阈值结论）。验证：条目存在且符号名正确

## 2. §8.2 卸力省电

- [x] 2.1 `StackChanServo` 增加 `torque_released_`/`low_batt_cut_` 与 `ReleaseTorque(reason)`、`SetLowBattCut(bool)`、`IsTorqueReleased()/IsLowBattCut()`；`WriteGoalLocked()` 入口：`low_batt_cut_` 时直接 return，`torque_released_` 时先 `EnableTorque(1,1)`+`EnableTorque(2,1)` 再写位；`ReleaseTorque` 在 `bus_mtx_` 内关两路扭矩、置标志、限流告警并在成功时打 `[servo] torque off (...)`。验证：编译通过；日志与状态可查
- [x] 2.2 接入触发点：① 维护 tick 每 100ms 检查 `beh.servo_idle_release && !IsTorqueReleased() && !IsAnimating() && now-LastMoveEndMs()>=1400` → `Schedule` 主线程 `ReleaseTorque("idle")`；② `OnEnterSleepMode` 里 `Schedule` 主线程 `ReleaseTorque("power_save")`，`OnExitSleepMode` 主线程块在 `ResumeScan()` 后若 `IsTorqueReleased()` 则 `MoveTo(LastYawDeg(), LastPitchDeg(), 200)` 回位；③ `batt_timer_` 回调扩展低电量判据（未充电且 ≤20% 或 `pmic_->GetBatteryVoltageMv()` ≤3500mV，`>0` 才参与），边沿触发 `SetLowBattCut(true)` + 灭灯 / 解除后刷新灯控，`IdleScanCb` 低电量时跳过；`Axp2101::GetBatteryVoltageMv()` 读寄存器 0x34/0x35（失败返回 -1）。验证：编译通过；日志出现 `torque off (idle/power_save)` 与恢复
- [x] 2.3 `BehaviorCfg` 新增 `bool servo_idle_release = true`（NVS 短键 `servo_idle_rel`，≤15 字符）：`Load/Save/BehaviorCfgToJson` 与 `self.behavior.get_config/set` 对应字段/属性（`provided()` 处理）；日志行补字段。验证：编译通过；`get_config` 返回含 `servo_idle_release`，`set false` 后重启仍为 false
- [x] 2.4 真机实测：空闲 1.4s 后串口 `[servo] torque off (idle)`、下一次 `MoveTo`（如待机扫视/追踪）自动恢复；**观察卸力后头部是否因重力下垂**——若明显下垂，把 `servo_idle_release` 默认值改 false（只保留省电/低电量卸力）并把结论写进 `STACKCHAN_CHANGES.md`；进入省电/息屏看到 `torque off (power_save)`、唤醒后回位；记录电池电压读数与电量/充电状态核对。验证：串口日志 + 肉眼观察 + `STACKCHAN_CHANGES.md` 记录
- [x] 2.5 在 `STACKCHAN_CHANGES.md` 追加 8.2 条目（含 NVS 键名 `servo_idle_rel`、触发/解除、下垂结论、电压校准）。验证：条目存在

## 3. §8.3 灯语

- [x] 3.1 维护 tick 每 4 tick（≈80ms）在 `state==kDeviceStateSpeaking && !led_manual_ && !IsLowBattCut() && py32_dev_` 且无挂起调度时 `Schedule` 主线程 `UpdateLedEnvelopeFrame()`：重新检查条件后读 `stackchan::OutputEnvelope()`，`scale=0.25f+0.75f*clamp(env,0,1)`，Speaking 基色 (255,120,0) 乘 scale 发 12 灯帧；`led_manual_`/低电量优先；离开 Speaking 自动停止；不调用 LVGL、不新建任务/通道。验证：编译通过；代码审查无 LVGL 调用与任务创建
- [x] 3.2 真机验证：让设备说话（对话播报/或 `self.face.set_emotion` 的 TTS）观察 LED 亮度随音量起伏、静音保持最低可见亮度、说话结束后回到状态灯；`self.led.set_color` 手动色期间不被包络覆盖；待机灭灯、聆听绿不变。验证：肉眼观察 + 说明结果
- [x] 3.3 在 `STACKCHAN_CHANGES.md` 追加 8.3 条目。验证：条目存在

## 4. §8.4 语义化身体命令 `self.body.*`

- [x] 4.1 `fx_arbiter.cc` 注册表新增 3 个来源：`body_look`(kPose, prio 45, Intent)、`body_gesture`(kPose, prio 50, Intent)、`body_lights`(kLed, prio 50, Intent)；验证：编译通过；`ClaimOf` 可取到；`self.fx.get_claims` 可显示这些 owner
- [x] 4.2 `HeadAction::kLookAround = 4` + `StackChanServo::LookAround(const char* src = "anim")` + `RunAnimLoop` 分支（左 20°→右 20°→回中，MoveTo 负责夹取；结束走既有 `OnAnimDone` 与 `Release(src)`）；诊断注释补 `4=look_around`。验证：编译通过；`self.body.gesture look_around` 串口见 `[anim] start 4` 与 `end`
- [x] 4.3 `RegisterBodyMcpTools()`（构造期无条件注册）：`self.body.look(yaw,pitch,hold_s=2,move_ms=400)`（宽范围 Property，回调内按 Muse 口径夹回再夹回硬件窗口 ±45 / 5..60，返回含 `clamped` 的 JSON；申请 `body_look` kPose 租约 ttl=hold_s*1000，失败返回 busy+owner，成功 `Schedule` MoveTo）；`self.body.gesture(name)`（nod/shake/look_around，走 `RequestAction(...,"body_gesture")`，未知/不可用返回错误）；`self.body.lights(r,g,b,hold_s=0)`（申请 `body_lights` kLed 租约，`led_manual_=true` + 发帧，失败返回错误）；旧 `self.servo.pan/home` 回调释放 `body_look`，旧 `self.led.*` 释放 `body_lights`（`led.auto` 额外刷新一次灯色）。验证：编译通过；工具注册日志出现 `self.body.look/gesture/lights`
- [x] 4.4 维护 tick 到期处理：每 100ms 调 `fx::Arbiter::Get().Tick(lv_tick_get())`；`body_look_active_ && !Holds(kPose,"body_look")` → 清标志，仅 `Owner(kPose)==""` 时 `Schedule` 主线程 `servo_.MoveTo(0,30,600)` 回中并打日志；`body_lights_active_ && !Holds(kLed,"body_lights")` → 清标志，仅 owner 为空时 `Schedule` `led_manual_=false; led_updater_("");`。验证：编译通过；host 行为测试可用（参考上一 change 的临时 harness 方式验证 owner/TTL/回中）
- [ ] 4.5 真机 MCP 验证：`self.body.look yaw=30 pitch=30 hold_s=2` → 返回 clamped=false、`self.fx.get_claims` 中 pose owner=body_look、ttl≈2000，2s 后自动回中 (0,30)；`yaw=80 pitch=-15` → clamped=true、最终 45/5；`self.body.gesture nod/shake/look_around` → `[anim] start` 正常且结束恢复；`self.body.lights r=255 g=0 b=0 hold_s=3` → `get_claims` led owner=body_lights ttl≈3000，3s 后自动灯；`self.led.auto` 能接管；`self.servo.nod/shake/home`、`self.face.set_emotion` 旧功能回归正常。验证：MCP 返回 + 串口日志 + 肉眼
- [x] 4.6 在 `STACKCHAN_CHANGES.md` 追加 8.4 条目（含三个工具参数/返回/默认 hold_s、仲裁优先级、旧工具兼容说明）。验证：条目存在

## 5. 集成验证

- [x] 5.1 整机编译烧录：启动日志无 panic/异常重启；确认新工具注册（`self.servo.telemetry`、`self.body.look/gesture/lights`）与旧工具（`self.device.describe`、`self.fx.get_claims`、`self.face.set_emotion` 等）齐全。验证：串口启动日志
- [ ] 5.2 体积：`build/xiaozhi.bin` 相对基线 4,149,280 B 增长 ≤ 5 KB，`ota_0` 余量 > 0（当前余 45,024 B）；超出则收紧工具描述/复用代码后重测。验证：`ls -l build/xiaozhi.bin`
- [x] 5.3 稳定性：空闲运行 ≥2 分钟观察 `torque off/on` 周期正常、无堵转误报、采样不刷屏；连续调用 `self.body.look`/`gesture`/`lights` 各 10 次 + `self.servo.nod/shake` 回归，PSRAM/heap 不下降、无重启。验证：串口 `heap` 采样 + 0 panic
- [x] 5.4 文档与收尾：`STACKCHAN_CHANGES.md` 4 个条目齐全（含解除条件、实测读数/阈值、下垂结论、电压校准、NVS 短键）；工作区无临时输出。验证：条目与 `git status` 检查

## Workflow follow-up

- 归档顺序：本变更的 4 个新 capability 与既有 in-progress changes 无共享 capability，可独立归档。
- 服务端 `data/tool_aliases.yaml` 增加 `body.look / body.gesture / body.lights` 3 行由用户在服务器侧执行（不在本仓库）。
- §9 的 Muse 全景项（回复选项选择器、结构化崩溃上报、设备健康快照、说话程序化手势等）另立 change。
