# Spec Delta

## Purpose

让灯环在设备说话时随共享语音包络明暗呼吸，同时保证手动灯色、低电量灭灯与非说话状态灯语义优先。

## ADDED Requirements

### Requirement: 说话时亮度随语音包络
当设备处于 Speaking 且灯环未被手动控制（`led_manual_` 为假、`body_lights` 未持有 kLed）且不处于低电量灭灯时，灯环 SHALL 约每 80 ms 依据共享的 `stackchan::OutputEnvelope()` 更新一次亮度：颜色保持 Speaking 状态色，亮度因子随包络单调升高，包络为静音低值时 MUST 保持不熄灭的最低可见亮度。实现 MUST NOT 新建音频到灯光的通道。

#### Scenario: 说话包络变化
- **WHEN** 说话期间语音包络升高
- **THEN** LED 亮度随之升高；包络回落后亮度随之回落

#### Scenario: 静音不熄灭
- **WHEN** 说话期间包络为低值（静音）
- **THEN** LED 仍保持最低可见亮度（不全灭）

#### Scenario: 停止说话离开 Speaking
- **WHEN** 设备离开 Speaking 状态进入待机或聆听
- **THEN** 停止包络调制，灯环回到该状态原有颜色语义（待机灭、聆听绿）

### Requirement: 非说话状态与优先级
非 Speaking 状态 SHALL 维持现有状态灯语义（聆听绿、其余按现有规则、待机灭）；手动灯（`led_manual_` 或 `body_lights` 持有 kLed）与低电量灭灯 MUST 优先于包络调制，不被覆盖。

#### Scenario: 待机与聆听保持现状
- **WHEN** 设备不在 Speaking
- **THEN** 灯环按现有状态色显示（聆听绿、待机灭），无包络调制

#### Scenario: 手动色优先
- **WHEN** `led_manual_` 为真（如 `self.led.set_color` 或 `self.body.lights` 生效）且设备处于 Speaking
- **THEN** 包络调制不覆盖手动颜色

#### Scenario: 低电量灭灯优先
- **WHEN** 低电量灭灯生效且设备处于 Speaking
- **THEN** LED 保持熄灭

### Requirement: 实现边界
LED 包络调制 SHALL 复用既有 LED 控制路径与既有周期回调调度，MUST NOT 调用 LVGL/渲染接口、MUST NOT 新增 FreeRTOS 任务，也不改变 `lv_timer` 的 50 ms 周期。

#### Scenario: 边界检查
- **WHEN** 审查实现
- **THEN** 新逻辑不触碰 LVGL API、不创建任务，且 `lv_timer` 50 ms 周期不变
