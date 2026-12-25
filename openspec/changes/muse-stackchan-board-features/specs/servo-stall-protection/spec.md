# Spec Delta

## Purpose

为舵机提供只读遥测与堵转保护：发生堵转时及时收紧该轴运行时安全窗口并停止继续施力，同时把总线无应答当作未知而非堵转，避免烧舵机与结构损伤。

## ADDED Requirements

### Requirement: 只读舵机遥测工具
设备 SHALL 提供只读 MCP 工具 `self.servo.telemetry`（无参数），返回 yaw（ID 1）与 pitch（ID 2）两个舵机的 `{pos, load, current, temp}` 原始读数 JSON；读取不得改变舵机目标位置、扭矩或运行时限位。总线无应答的舵机各项 MUST 为 -1 并视为"未知"，不得以 0 代替。

#### Scenario: 两个舵机正常应答
- **WHEN** 调用 `self.servo.telemetry` 且两个舵机总线应答正常
- **THEN** 返回 JSON 同时包含 yaw 与 pitch 的 pos、load、current、temp 数值，且均不为 -1

#### Scenario: 总线无应答
- **WHEN** 调用 `self.servo.telemetry` 且其中一个舵机无应答
- **THEN** 该舵机的 pos/load/current/temp 均为 -1，另一个舵机的读数不受影响，且工具不报告堵转

#### Scenario: 舵机不可用
- **WHEN** 舵机初始化失败（`servo_ok_` 为假）时调用 `self.servo.telemetry`
- **THEN** 返回与现有舵机工具一致的 "servo not available" 错误串

### Requirement: 堵转检测判定
仅当该轴 `|goal − pos| > 8 raw` 时才评估堵转。连续 2 次有效采样（间隔约 100 ms）满足"位置变化 ≤ 1 raw"且"（电流增量 ≥ 80 或负载增量 ≥ 150 或 |current| ≥ 350 或 |load| ≥ 650）"时 SHALL 判定该轴堵转。位置无应答（`ReadPos == -1`）的采样 MUST 视为未知：不计入确认、清零连续计数、不触发堵转。

#### Scenario: 正常移动不误报
- **WHEN** 舵机正在向目标移动且位置持续变化（相邻采样位置差 > 1 raw）
- **THEN** 不判定堵转，也不收紧限位

#### Scenario: 持续堵转触发保护
- **WHEN** 目标与位置差 > 8 raw，且连续 2 次有效采样位置变化 ≤ 1 raw 并满足电流/负载判据
- **THEN** 判定该轴堵转并记录包含轴、位置、目标、电流、负载的告警日志

#### Scenario: 采样无应答不算堵转
- **WHEN** 评估期间读到 `ReadPos == -1`（总线无应答）
- **THEN** 该次采样视为未知，连续确认计数清零，不触发堵转判定

### Requirement: 堵转后动态收紧运行时窗口
判定某轴堵转时，系统 SHALL 用该轴当前位置收紧运行时允许范围（目标在正方向 → 上限收紧到当前位置；负方向 → 下限收紧到当前位置），并让目标停在该位置（hold）。此后所有 `MoveTo` 对该轴的目标 MUST 先夹进收紧后的窗口再下发；初始窗口为 yaw ±45°、pitch 5..60° 对应的 raw 范围。

#### Scenario: 堵转后目标被夹进收紧窗口
- **WHEN** yaw 在 +30° 处堵转并被收紧上限后，再有写者请求 yaw +40°
- **THEN** 实际下发的目标被夹在收紧后的上限（不超出堵转位置），不再向堵转方向施力

#### Scenario: 未堵转时窗口不变
- **WHEN** 从未发生堵转
- **THEN** 允许范围保持 yaw ±45°、pitch 5..60° 不变

### Requirement: 收紧窗口的解除
收紧后的运行时窗口 SHALL 在以下任一条件满足时解除并恢复该轴初始窗口：新目标沿堵转反方向回撤 ≥ 2°；或距上次堵转 ≥ 5 秒且期间无新堵转。解除 MUST 记录日志。

#### Scenario: 反向回撤解除
- **WHEN** 某轴上限被收紧在 +30° 后，新目标为 +20°（反向回撤 ≥ 2°）
- **THEN** 该轴窗口恢复为初始范围，新目标按原窗口生效

#### Scenario: 超时解除
- **WHEN** 某轴堵转收紧后 5 秒内无新堵转且未收到反向回撤
- **THEN** 该轴窗口自动恢复为初始范围
