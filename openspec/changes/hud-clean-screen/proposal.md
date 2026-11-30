# Proposal

## Why

HUD 是整屏的环形仪表盘，但顶部状态文字（连接中 / 聆听中 / 临时通知）和底部聊天字幕仍然叠在环形画面上，破坏"仪表盘"观感；HUD 模式下只需要保留顶栏图标（WiFi / 电量 / 静音），不需要任何文字。

另外，设备空闲 60 秒会进入省电（背光 50%、舵机停扫、灯灭）。省电原本靠 `SetEmotion("sleepy")` 给出"睡着了"的视觉提示，而 HUD 忽略表情，画面继续以 20fps 动画——看起来像根本没休眠，还白白占用 CPU 与 SPI 带宽。

还有一处交互破坏：HUD 模式下摸头会把"主人摸了摸土豆的头"等语料发给服务器，触发 LLM 回复与 TTS——安静的仪表盘被摸一下就开口说话，既打断氛围，也把本地互动变成了对话轮次。

## What Changes

- HUD 模式下隐藏顶部状态文字层（`status_label_` 的常驻状态文字与 `notification_label_` 的临时通知），保留顶栏图标与低电量弹窗。
- HUD 模式下隐藏底部聊天字幕（复用现有 `SetHideSubtitle` 语义）；切回表情脸时恢复进入 HUD 前的字幕设置。
- 进入省电时暂停 HUD 帧刷新（画面冻结在最后一帧），触摸唤醒后恢复动画；`face` 模式的行为完全不变。
- `SetStatus` / `ShowNotification` / `SetChatMessage` 的语义不变：内容照常更新，只是 HUD 模式下不可见，切回表情脸后立即正确显示。
- HUD 模式下摸头只保留本地反馈（表情、歪头、情绪灯），不再向服务器发送用户消息；`face` 模式行为不变。SI12T 头部触摸与 FT6336 屏幕长按两处都覆盖，滑动/单击/双击等手势的状态切换不受影响。

## Capabilities

### New Capabilities

（无）

### Modified Capabilities

- `hud-avatar-renderer`: 新增三条行为要求——HUD 模式下隐藏状态文字与聊天字幕（保留顶栏图标）；省电时暂停 HUD 渲染并在唤醒后恢复；HUD 模式下摸头不触发服务器消息。

## Impact

- `main/display/lcd_display.{h,cc}`：新增 HUD 纯净模式开关（状态文字层可见性 + 字幕设置的保存/恢复）。
- `main/boards/m5stack-core-s3/m5stack_core_s3.cc`：`M5StackAvatarDisplay` 在 `SetHudMode`、开机 `TryInitAvatar` 与 `SetPowerSaveMode` 三处驱动上述开关与暂停。
- `main/boards/m5stack-core-s3/shizhou_avatar.h`：`LvglAvatar` 增加暂停/恢复，并对 HUD 时间轴做暂停补偿。
- `main/boards/m5stack-core-s3/m5stack_core_s3.cc`：SI12T 与 FT6336 两处摸头触发点按实际 HUD 模式抑制 `SendUserMessage`，`pet_triggered_`、冷却与手势状态机不动。
- 不改协议、音频管线、舵机、分区表；不新增内存分配。
