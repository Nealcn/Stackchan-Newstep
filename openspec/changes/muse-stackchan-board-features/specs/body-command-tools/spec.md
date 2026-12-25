# Spec Delta

## Purpose

为 LLM/脚本提供语义化的身体命令（看、手势、灯色），在角度超界与自动恢复上给出确定性行为，并复用现有动效仲裁器的租约与优先级。

## ADDED Requirements

### Requirement: self.body.look 角度与夹取反馈
设备 SHALL 提供 MCP 工具 `self.body.look`，参数 yaw、pitch、hold_s（默认 2）、move_ms（默认 400）；角度口径同 Muse（yaw -80..80、pitch -15..55），超界时 MUST 夹回硬件安全窗口（yaw ±45°、pitch 5..60°），并在返回 JSON 中给出最终生效的 yaw、pitch 与 `clamped`（发生过夹取为 true）。舵机不可用或被更高优先级占用时 MUST 返回错误且不移动舵机。

#### Scenario: 范围内
- **WHEN** 调用 `self.body.look` yaw=30 pitch=30
- **THEN** 返回 clamped=false，生效值 yaw=30 pitch=30，舵机转到目标

#### Scenario: 超界夹回
- **WHEN** 调用 `self.body.look` yaw=80 pitch=-15
- **THEN** 返回 clamped=true，最终生效值 yaw=45、pitch=5（硬件安全窗口内）

#### Scenario: 舵机不可用
- **WHEN** 舵机初始化失败（`servo_ok_` 为假）时调用 `self.body.look`
- **THEN** 返回 "servo not available" 错误且不动作

### Requirement: self.body.look hold 租约与自动回中
`self.body.look` SHALL 通过 fx 仲裁器新增来源 `body_look` 申请 kPose 租约（优先级高于表情联动 anim 与 face_track、低于 pet），TTL = hold_s×1000 ms（hold_s=0 表示不自动回中）。租约到期且 kPose 已空闲时 MUST 自动回中到 (0,30)；若 kPose 被更高优先级（如 pet）抢占则 MUST NOT 回中。look 持有期间人脸追踪与待机扫视不得抢占姿态。

#### Scenario: hold_s 到期回中
- **WHEN** 调用 look yaw=30 pitch=30 hold_s=2 且 2 秒内无新命令
- **THEN** 租约期间 `self.fx.get_claims` 的 pose owner=body_look，到期后自动回中 (0,30) 且 owner 清空

#### Scenario: 被摸头抢占
- **WHEN** body_look 持有 kPose 期间发生摸头（pet）
- **THEN** pet 抢占 kPose，body_look 到期后不执行回中

#### Scenario: 追踪与扫视让位
- **WHEN** body_look 持有 kPose 期间人脸追踪或待机扫视尝试移动
- **THEN** 被仲裁挡住不移动

### Requirement: self.body.gesture 语义化手势
设备 SHALL 提供 MCP 工具 `self.body.gesture(name)`，name 取值 `nod`、`shake`、`look_around`；前两者等价于现有点头/摇头动作，`look_around` 为一次左右张望后回中。动作 MUST 经现有动画排队/仲裁机制（来源 `body_gesture`，kPose）执行并在结束时恢复跟随/扫视；未知 name 或舵机不可用 MUST 返回错误。

#### Scenario: 点头/摇头
- **WHEN** 调用 `self.body.gesture` name=nod 或 name=shake
- **THEN** 触发既有对应头部动作，串口日志见 `[anim] start` 与结束日志

#### Scenario: 张望
- **WHEN** 调用 `self.body.gesture` name=look_around
- **THEN** 头部执行一次左→右→回中序列后结束并恢复跟随/扫视

#### Scenario: 非法参数或不可用
- **WHEN** name 为未知值或 `servo_ok_` 为假
- **THEN** 返回错误且不动作

### Requirement: self.body.lights 灯色与租约
设备 SHALL 提供 MCP 工具 `self.body.lights(r, g, b, hold_s)`（r/g/b 0..255，hold_s 默认 0），设置手动灯色并申请 fx 仲裁器 kLed 来源 `body_lights` 的租约（TTL = hold_s×1000 ms，0 为常驻）。租约到期且 kLed 空闲时 MUST 恢复自动灯模式；现有 `self.led.set_color / turn_off / auto` MUST 保留，并在被调用时接管（释放 `body_lights` 租约）。调用时若 kLed 被其他来源占用则 MUST 返回错误。

#### Scenario: 临时灯色到期恢复
- **WHEN** 调用 `self.body.lights` r=255 g=0 b=0 hold_s=3
- **THEN** `self.fx.get_claims` 的 led owner=body_lights、ttl≈3000；3 秒后恢复自动灯模式

#### Scenario: 常驻灯色
- **WHEN** hold_s=0
- **THEN** 保持手动色，直到 `self.led.auto`、`self.led.set_color` 或新的 `self.body.lights`

#### Scenario: 旧工具接管
- **WHEN** body_lights 持有期间调用 `self.led.auto`
- **THEN** 手动色解除且 body_lights 租约释放，不再被其到期逻辑覆盖
