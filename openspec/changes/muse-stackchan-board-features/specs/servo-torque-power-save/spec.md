# Spec Delta

## Purpose

在空闲、省电/息屏与低电量时对舵机卸力以节省保持电流（约 300–500 mA），并在需要动作时自动恢复扭矩，保持原有位置与安全语义。

## ADDED Requirements

### Requirement: 空闲自动卸力与恢复
当 `servo_idle_release` 开关开启时，舵机最近一次 `MoveTo` 动作结束后经过约 1.4 s 仍无新指令，系统 SHALL 对两个舵机卸力（关闭扭矩）。此后任何 `MoveTo` MUST 先重新使能两个舵机的扭矩再写位置，并保持原有夹取、位置记录与动作时长语义；已处于卸力状态时重复请求 MUST 不重复发送卸力命令。

#### Scenario: 空闲 1.4 秒卸力
- **WHEN** 一次 `MoveTo` 动作结束 ≥ 1.4 s 无新指令且 `servo_idle_release` 开启
- **THEN** 两个舵机的扭矩被关闭（EnableTorque off），并记录日志

#### Scenario: 开关关闭不因空闲卸力
- **WHEN** `servo_idle_release` 为 false 且空闲超过 1.4 s
- **THEN** 不因空闲而卸力（省电/低电量路径不受此开关影响）

#### Scenario: 卸力状态下 MoveTo 自动恢复
- **WHEN** 舵机处于卸力状态时调用 `MoveTo`
- **THEN** 先 `EnableTorque(1,1)` 与 `EnableTorque(2,1)` 再写目标位置；若总线无应答则限流告警但不破坏原有位置记录语义

### Requirement: 省电/息屏/HUD 暂停时卸力
进入省电（息屏，含 HUD 暂停）时系统 SHALL 对两个舵机卸力，且 MUST NOT 额外发送位置移动指令；退出省电后 SHALL 通过 `MoveTo` 把头部恢复到卸力前最后的目标位置并重新使能扭矩。关机回调 MUST NOT 写舵机。

#### Scenario: 进入省电卸力
- **WHEN** 设备进入省电休眠（`SetPowerSaveMode(true)` / HUD 暂停）
- **THEN** 舵机执行卸力且不发送新的位置指令

#### Scenario: 退出省电回位
- **WHEN** 设备退出省电休眠
- **THEN** 调度一次 `MoveTo` 回到卸力前最后的目标位置，并在写位前重新使能扭矩

### Requirement: 低电量卸力灭灯
未充电且电量 ≤ 20% 或电池电压 ≤ 3500 mV 时，系统 SHALL 卸力并熄灭灯环，且在低电量条件持续期间 MUST NOT 驱动舵机（`MoveTo` 不写总线）；开始充电或电量/电压恢复后解除并恢复正常灯控与舵机行为。

#### Scenario: 低电量触发保护
- **WHEN** 放电中电量 ≤ 20% 或电池电压 ≤ 3500 mV
- **THEN** 舵机卸力、灯环熄灭，后续 `MoveTo` 被跳过不写总线

#### Scenario: 低电量解除
- **WHEN** 开始充电或电量 > 20% 且电压 > 3500 mV
- **THEN** 低电量保护解除，灯控与舵机动作恢复，并记录解除日志

### Requirement: 卸力配置开关
行为配置 SHALL 新增布尔项 `servo_idle_release`（持久化在 NVS `behav` 命名空间，键名长度 ≤ 15 字符），`self.behavior.get_config` 的返回 MUST 包含该字段，`self.behavior.set` MUST 可更新并持久化，重启后保持。

#### Scenario: 读取默认配置
- **WHEN** 调用 `self.behavior.get_config`
- **THEN** 返回的 JSON 包含 `servo_idle_release` 布尔字段

#### Scenario: 修改并持久化
- **WHEN** 调用 `self.behavior.set` 把 `servo_idle_release` 设为 false 并重启设备
- **THEN** 重启后 `self.behavior.get_config` 仍返回 false
