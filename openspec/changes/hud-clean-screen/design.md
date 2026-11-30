# Design

## Context

- HUD 画布由 `LvglAvatar` 持有，创建后被 `lv_obj_move_background` 压到最底层；`LcdDisplay` 的 `top_bar_`（图标）、`status_bar_`（透明文字容器）、`bottom_bar_`（聊天字幕）都叠在它上面，所以 HUD 上能看到文字。
- `status_bar_` 内含 `status_label_`（常驻状态）与 `notification_label_`（临时通知）。`LvglDisplay::SetStatus` / `ShowNotification` 每次都会 `lv_obj_remove_flag(..., LV_OBJ_FLAG_HIDDEN)` 重新显示标签——逐个标签隐藏会被随时推翻。
- 聊天字幕已有开关：`LcdDisplay::SetChatMessage` 只在 `!hide_subtitle_` 时才显示 `bottom_bar_`，`SetHideSubtitle(bool)` 可立即生效。
- 省电由板级 `PowerSaveTimer(-1, 60, -1)` 驱动：`OnEnterSleepMode` 里调用 `GetDisplay()->SetPowerSaveMode(true)`、背光降到 50、舵机停扫、灯灭；触摸触发 `SetPowerSaveLevel(PERFORMANCE)` → `WakeUp()` → `OnExitSleepMode`。
- `LvglDisplay::SetPowerSaveMode` 目前只做 `SetChatMessage("system","")` + `SetEmotion("sleepy")`；HUD 忽略表情，所以画面继续动。
- HUD 有两个启用入口：运行期 MCP 的 `M5StackAvatarDisplay::SetHudMode(true)`，以及开机 `TryInitAvatar()` 里直接 `avatar_.EnableHud()`。
- 摸头有两个来源：SI12T 头部触摸（7 条随机语料池 + `SendUserMessage`）与 FT6336 屏幕长按摸头（固定语料 + `SendUserMessage`）。`OnPetted()` 本身只做本地表情、歪头与情绪灯，不碰服务器。
- FT6336 的按下—移动—抬起状态机里，命中摸头后 `pet_triggered_` 会消费抬起事件，摸头不会额外触发滑动手势；SI12T 有独立的确认帧数与冷却。

## Goals / Non-Goals

**Goals:**

- HUD 模式下一眼是纯仪表盘：除顶栏图标外不出现任何文字。
- 省电时 HUD 画面冻结、触摸唤醒后从原相位继续。
- HUD 下摸头只做本地反应，不再把设备拉进一次对话。
- 所有改动可逆：切回表情脸后 UI 与省电行为与变更前一致。

**Non-Goals:**

- 不改省电阈值（60 s）、背光策略、舵机与灯环的省电逻辑。
- 不改通知内容/时长，不改 `SetStatus`、`SetChatMessage` 的对外语义。
- 不隐藏低电量弹窗（独立对象，走自己的告警路径）。
- 不做 `auto` 表情模式。
- 不改摸头判定阈值、冷却、语料池，也不改触摸手势的语义。

## Decisions

### D1. 隐藏 `status_bar_` 容器，而不是逐个标签

`status_label_` / `notification_label_` 会被 `SetStatus` / `ShowNotification` 反复 `lv_obj_remove_flag`，逐个隐藏必然被推翻；隐藏父容器 `status_bar_` 则不受子标签标志影响，标签内容照常更新、只是不可见。顶栏图标在 `top_bar_`，是兄弟节点，保持可见。

落点：`LcdDisplay` 新增 `SetHudCleanMode(bool on)`，在 `DisplayLockGuard` 内切换 `status_bar_` 的 `LV_OBJ_FLAG_HIDDEN`。

### D2. 聊天字幕复用 `hide_subtitle_`，保存/恢复用户设置

进入 HUD 时把 `hide_subtitle_` 存入 `saved_hide_subtitle_` 并置 true、隐藏 `bottom_bar_`；退出时恢复原值，并按「未隐藏且当前有内容」决定 `bottom_bar_` 是否重新显示。这样 HUD 期间新到的字幕不会把底部条弹出来（`SetChatMessage` 已尊重该标志），退出后也不会覆盖用户原本的字幕偏好。

### D3. 统一入口 `ApplyHudCleanMode()`

`M5StackAvatarDisplay` 增加私有 `ApplyHudCleanMode()`：根据 `avatar_.HudMode()` 调 `SetHudCleanMode(hud_on)`，再按 `power_save_ && hud_on` 更新暂停。三个调用点：

- `SetHudMode(bool on)`（运行期切换）
- `TryInitAvatar()` 中 `EnableHud()` 成功之后（开机恢复，注意这条路径绕过了 `SetHudMode`）
- `SetPowerSaveMode(bool on)`（省电状态变化）

避免在多个入口重复拼装可见性逻辑，防止开机路径漏掉。

### D4. 暂停用标志位，不用 `lv_timer_pause`

`LvglAvatar` 增加 `SetPaused(bool)`，`OnTick()` 开头早退。不暂停 LVGL 定时器本体：省电期间每 50 ms 一次空回调的代价可忽略，而 `lv_timer_pause` 涉及定时器生命周期与版本差异，收益不成比例。

### D5. 暂停时间补偿

`HudRenderer::Tick` 用 `start_us_` 推算动画相位；若直接冻结，唤醒瞬间弧与点会跳到"时间已经过去"的位置。`HudRenderer::SetPaused(bool)` 在暂停时记录 `paused_us_`，恢复时把这段时长加到 `start_us_` 上，使动画从暂停前的相位继续。连续多次暂停/恢复可叠加，`paused_us_` 归零表示未暂停。

### D6. 省电期间切到 HUD 也是暂停态

`power_save_` 由 `M5StackAvatarDisplay` 持有。`SetHudMode(true)` 时若 `power_save_` 为真，`ApplyHudCleanMode()` 会把 HUD 保持在暂停态，直到 `SetPowerSaveMode(false)`。

### D7. 摸头只抑制消息，不改手势状态机

两处摸头触发点只在 `SendUserMessage` 前加 HUD 模式判断：`OnPetted()`、SI12T 的确认帧数与冷却、FT6336 的 `pet_triggered_` 与抬起早退全部保持原样。这样 HUD 下的摸头仍按原逻辑消费触摸，不会漏出一次滑动切换，只是不再把语料发给服务器。

落点：SI12T 路径（`PollSi12t` 的触摸循环）与 FT6336 路径（`PollTouchpad` 的长按分支）各加一个 `if (!hud_active)` 判断。

### D8. 用实际渲染模式判定，而不是请求状态

判定用 `avatar_.HudMode()`（渲染器真正处于 HUD），而不是 `hud_mode_requested_`。否则 HUD 静态层分配失败退回表情脸时，摸头会被误判为 HUD 而不说话，用户看到的是表情脸却失去了语音反馈。

## Risks / Trade-offs

- [HUD 期间看不到"聆听中"等状态提示] → 这是产品选择（用户明确只要图标）；顶栏图标仍在，且服务端/舵机行为不变。
- [暂停只覆盖 HUD，表情脸的省电表现不变] → 有意为之，符合验收要求；表情脸在省电时仍靠 `sleepy` 表情提示。
- [恢复字幕时若用户在原设置之外改过字幕偏好会被覆盖] → 目前没有其它入口会改 `hide_subtitle_`，风险为零；若将来新增，改为查询式恢复。
- [省电冻结时 LVGL 仍在刷新其它层] → HUD 画布不再 invalidate，实际只省了渲染与 SPI；其它层本来就几乎静止。
- [HUD 下摸头的爱心表情被 HUD 覆盖] → 可见的本地反馈只剩歪头与情绪灯，符合"安静"的产品选择；若之后要给 HUD 加摸头动效，另开变更扩 `hud_renderer`。
- [两个变更都改 `hud-avatar-renderer` 能力] → 归档顺序必须是先 `add-hud-avatar-renderer`（创建主 spec），再归档本变更；否则主 spec 的 Purpose 会留 TBD。

## Migration Plan

- 无数据迁移，NVS 键值不变。
- 回滚：单次提交可 revert；运行时把 `face_mode` 切回 `face` 即回到旧表现，暂停逻辑只作用于 HUD 路径。

## Open Questions

（无）
