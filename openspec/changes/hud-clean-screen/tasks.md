# Tasks

## 1. 显示层：HUD 纯净模式

- [x] 1.1 `LcdDisplay` 新增 `SetHudCleanMode(bool on)`：进入时保存 `hide_subtitle_` 并置 true、隐藏 `status_bar_` 与 `bottom_bar_`；退出时恢复原值，并按「未全局隐藏且有内容」恢复底部条。验证：编译通过，且 face 模式下调用 `SetHudCleanMode(false)` 后状态文字、通知、字幕表现与改动前一致
- [ ] 1.2 确认 HUD 模式下 `SetStatus` / `ShowNotification` / `SetChatMessage` 不会把文字重新显示、不产生错误。验证：HUD 期间触发一次状态变化与一条通知，屏幕无文字出现，串口无新增 error/warn

## 2. 渲染层：暂停与时间补偿

- [x] 2.1 `LvglAvatar` 新增 `SetPaused(bool)`，`OnTick()` 在暂停时直接返回，不绘制。验证：暂停后间隔 2 秒抓两次帧（帧转储或 ASCII 转储），画布内容完全一致
- [ ] 2.2 `HudRenderer` 新增 `SetPaused(bool)`：暂停时记录时刻，恢复时把暂停时长补偿进 `start_us_`。验证：暂停 10 秒再恢复，恢复后第一帧的弧填充比例与暂停前最后一帧相差不超过一个帧步进（DebugArcProfile 对比）

## 3. 板级接线

- [x] 3.1 `M5StackAvatarDisplay` 新增 `ApplyHudCleanMode()`，在 `SetHudMode()` 与 `TryInitAvatar()` 的 `EnableHud()` 成功处调用。验证：运行期 MCP 切换与开机 NVS=`hud` 两条路径都进入纯净模式
- [x] 3.2 `M5StackAvatarDisplay` override `SetPowerSaveMode(bool)`：维护 `power_save_`，按 `power_save_ && HudMode()` 调 `avatar_.SetPaused()`。验证：face/hud × 醒/睡 四种组合行为正确（face 睡眠表现照旧，hud 睡眠冻结）

## 4. 摸头只做本地反馈（HUD 模式）

- [ ] 4.1 按实际 HUD 模式（`avatar_.HudMode()`，不用请求态）在 SI12T 摸头路径抑制 `SendUserMessage`，保留 `OnPetted()`、日志、确认帧数与冷却。验证：HUD 下摸头无服务器消息（不进入聆听/播报），歪头与灯照常；`face` 下仍发送随机语料
- [ ] 4.2 FT6336 长按摸头路径同样抑制消息，保留 `pet_triggered_` 与抬起早退。验证：HUD 下长按摸头不发消息、不额外触发滑动；`face` 下行为不变
- [ ] 4.3 回归触摸手势：HUD 下滑动、单击、双击仍按原逻辑发送状态切换消息。验证：逐项操作确认状态切换正常

## 5. 实机验证与回归

- [ ] 5.1 HUD 模式：顶栏图标（网络/电量/静音）可见，顶部状态文字与底部聊天字幕不可见；播报一段语音确认字幕不出现。验证：肉眼观察 + 串口无异常日志
- [ ] 5.2 切回 `face`：状态文字、临时通知、聊天字幕按进入 HUD 前的状态恢复，表情与舵机正常。验证：MCP 切回后逐项观察
- [ ] 5.3 空闲 60 秒：HUD 画面冻结、背光降到 50%、舵机停扫、灯环熄灭；触摸唤醒后 HUD 继续且无肉眼可见跳变。验证：秒表计时 + 肉眼观察
- [ ] 5.4 省电期间通过 MCP 切到 HUD：HUD 以冻结态呈现，设备退出省电后恢复刷新。验证：先等设备进入省电，再切模式并触摸唤醒
- [ ] 5.5 回归：`face` 模式下的省电/唤醒、状态文字、通知、字幕、表情均与变更前一致；HUD 模式连续运行 30 分钟无复位、无内存持续下降。验证：串口日志采样（`Hud:` 帧耗时、`free sram/psram`）
- [ ] 5.6 摸头端到端：HUD 下摸头无 TTS 回复且歪头/灯有反应；`face` 下摸头仍会说话。验证：连服务器实测，观察串口与扬声器

## 6. 文档与归档准备

- [x] 6.1 在 `STACKCHAN_CHANGES.md` 追加本次变更条目（纯净模式 + 省电冻结 + 摸头本地化 + 验证结论），验证文件存在且条目日期/文件路径正确
- [ ] 6.2 勾选本变更已完成的任务，并确认归档顺序：先归档 `add-hud-avatar-renderer`，再归档本变更

## Workflow follow-up

- 归档顺序由 6.2 保证；若 `add-hud-avatar-renderer` 尚未归档，本变更保持 in-progress，不要先归档。
