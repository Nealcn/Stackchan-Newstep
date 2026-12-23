# Spec Delta

## Purpose

让设备通过 MCP 自描述其形态、能力、限位与使用指引，服务端与脚本不再依赖硬编码的设备身份与工具名。

## ADDED Requirements

### Requirement: MCP 握手返回 instructions
MCP `initialize` 响应 SHALL 包含 `instructions` 字段（面向调用方的使用指引，与自描述中的 `guide` 同一段文本）；`serverInfo.name`（BOARD_NAME）与 `serverInfo.version` 的含义 SHALL 保持不变。

#### Scenario: initialize 响应含 instructions
- **WHEN** MCP 客户端发送 `initialize`
- **THEN** 响应包含 `protocolVersion`、`capabilities`、`serverInfo` 与 `instructions`
- **AND** `serverInfo.name` 与 `serverInfo.version` 与改动前一致

### Requirement: 设备自描述工具
设备 SHALL 提供只读 MCP 工具 `self.device.describe`（无参数），返回一段 JSON 字符串，包含契约字段 `schema`、`device_family`、`model_id`、`model_name`、`fw_version`、`ui`（`panel`、`width`、`height`、`modes`）、`caps`、`limits`（`yaw_deg`、`pitch_deg`）、`guide`，并附带运行期字段 `face_mode`（face / hud）。`device_family` SHALL 为 `neal-gadget`，`model_id` SHALL 为 `neal-stackchan-cores3`。

#### Scenario: 返回字段完整
- **WHEN** 调用 `self.device.describe`
- **THEN** 返回的 JSON 含上述全部契约字段与 `face_mode`
- **AND** `limits.yaw_deg` 为 [-45, 45]、`limits.pitch_deg` 为 [5, 60]、`ui.width` 为 320、`ui.height` 为 240、`ui.panel` 为 ili9342、`ui.modes` 含 face 与 hud

#### Scenario: model_id 符合规则
- **WHEN** 检查返回的 `model_id`
- **THEN** 为 `neal-stackchan-cores3`，只含小写字母、数字与连字符且长度在 1 到 64 之间

#### Scenario: caps 名称符合服务端契约
- **WHEN** 检查返回的 `caps` 数组
- **THEN** 每个元素都属于固定集合：`servo.pan_tilt`、`camera.gc0308`、`touch.head_si12t`、`touch.screen_ft6336`、`imu.bmi270`、`audio.play`、`audio.mic`、`ui.panel`、`ui.modes`
- **AND** 不出现集合之外的名称

### Requirement: 自描述反映运行期状态
自描述中与运行期相关的信息 SHALL 与实际状态一致：`face_mode` 反映当前显示模式，`fw_version` 为当前固件版本，`caps` 中与硬件可用性相关的项反映舵机与摄像头当前是否可用。

#### Scenario: 当前为 HUD 模式
- **WHEN** 设备处于 HUD 模式时调用 `self.device.describe`
- **THEN** 返回的 `face_mode` 与设备当前模式一致

#### Scenario: 舵机或摄像头不可用
- **WHEN** 舵机初始化失败或摄像头不可用
- **THEN** 自描述的 `caps` 中不声明对应能力（`servo.pan_tilt` / `camera.gc0308`）
