# Design

## Context

本仓库是固件侧（`M5Stack CoreS3` 板）。基线：`stackchan-upgrade-7-plan.md` 写的是 `9b29747`，当前 HEAD 是 `0310dd5`（多 4 个提交：点阵调参、SI12T 误触修复、聆听超时、唤醒词阈值），文档里的行号会漂移，**以符号名为锚**；文档已确认这些提交未改动本文涉及的符号语义。

当前与本文相关的代码状态（2026-12-23 读自源码）：

- 动效写者：`FaceTracker::Track()`（`m5stack_core_s3.cc`，100 ms 一轮，`servo_->MoveTo(yaw, pitch, 150)`，`Track` 跑在 `face_track` 任务里）；`StackChanServo::IdleScanCb`（10 s 定时器，`Schedule` 后 `MoveTo(rand, rand, 3000)`）；`StackChanServo::RequestAction`（`anim_mtx_` 下 `anim_running_` 闩锁 + 单槽 `pending_action_`；`xTaskCreatePinnedToCore` 起 `RunAnimLoop`，开头 `tracker_->Pause(false)` + `PauseScan()`）；`M5StackAvatarDisplay::OnPetted`（直接 `avatar_.SetExpression(Loving)`/`SetOverlay` + `Schedule` 里 `servo_->Tilt()`）；`M5StackAvatarDisplay::SetEmotion`（直接 `avatar_.SetExpression/SetOverlay` + `Schedule` 里 `Nod()/Shake()`）；`M5StackAvatarDisplay::SetChatMessage` → `LvglAvatar::StartSpeaking(ms)`。
- 现有局部仲裁：`RequestAction` 的同动作去重 + 单槽 pending；`IdleScanCb` 的 `!scan_running_ || anim_running_`；`RunAnimLoop` 的 `tracker_->Pause(false)`；`bus_mtx_` 只保单次 SCS 帧不交错。
- `LvglAvatar`（`shizhou_avatar.h`）：`OnTick()` 50 ms，`Draw()` 在 `hud_mode_ && hud_.Ready()` 时走 `hud_.Tick()` 并 return；`DrawEye()` 的偏移 `(int)(gaze * 3.0f)`，半径 `r=8`；眨眼 `eye_open_ratio_` 在 1.0/0.0 间二值跳变；扫视每 1500 ms 直接换 `gaze_h_/gaze_v_`，无过渡；`GetGazeOverride()` 对 Thinking/Embarrassed 返回固定值。
- `StackChanServo` 已有 `last_yaw_/last_pitch_`（`MoveTo` 更新），但没有只读访问器。
- `M5StackAvatarDisplay::SetEmotion` 被两条路共用：协议 `llm` 消息的 `emotion` 字段与板级 MCP 工具 `self.face.set_emotion`（它调 `display_->SetEmotion`）。两者今天无法在 `SetEmotion` 内部区分来源。
- HUD 可在两个入口被启用：`SetHudMode(true)` 与开机 `TryInitAvatar()` 里直接 `avatar_.EnableHud()`（绕过 `SetHudMode`）。
- `main/mcp_server.cc` 的 `initialize` 响应只有 `protocolVersion/capabilities/serverInfo{name:BOARD_NAME, version:app_desc->version}`。
- `main/CMakeLists.txt` 用 `file(GLOB boards/${MANUFACTURER}/${BOARD_TYPE}/*.cc ...)` 收源文件（无 `CONFIGURE_DEPENDS`）→ **新增 .cc 必须重跑 CMake**（`idf.py reconfigure`）。
- 更新版文档「附三」：服务端 #4/#5 服务端侧/#6/#7 已实装；`self.device.describe` 的字段名与 `caps` 的 9 个名称是对接契约。
- 约束（红线）：不新增 FreeRTOS 任务、不改 `lv_timer` 的 50 ms 周期、不新增全屏缓冲、不动分区表/model/assets、不删旧渲染层、不引入新依赖。`build/xiaozhi.bin` 当前 4,144,224 B，`ota_0` 4,194,304 B → 余 **50,080 B**。

## Goals / Non-Goals

**Goals:**

- 一个不引入调度器的字段级仲裁契约（优先级 + 租约），8 个接入点全部走同一套规则，冲突有确定结果、可经 `self.fx.get_claims` 观察。
- 眼先头后（look lead）、眨眼半闭过渡、扫视平滑过渡，且不改变固定视线表情语义。
- host 直接编译固件同一份渲染源码出图，可导出与真机转储同规格的 80×60 帧做对比。
- 固件侧按「附三」契约提供 `self.device.describe` 与 `initialize.instructions`，不改任何工具名。

**Non-Goals:**

- 服务端 #4/#6/#7、#5 服务端侧（已落地，不在本仓库）。
- 不引入 ECS、不重写 `LvglAvatar` 的 26 个表情绘制分支、不改 `r=8` 的几何。
- 不做两槽 pending 队列（保留单槽 + warn 日志，最小改动档）。
- 不做人脸识别；不做 `auto` 表情模式；不改唤醒词/触摸/聆听逻辑。

## Decisions

### D1 仲裁器：字段位掩码 + 每字段三元组（owner/prio/expire）+ 租约

`fx_arbiter.{h,cc}`：

- `Field : uint16_t` 位掩码：`kFace|kOverlay|kLook|kMouth|kPose|kLed|kRender`；`Phase` 仅作注册表元数据（排序由 `prio` 决定，`phase` 只用于诊断/文档）。
- 表项 `{const char* owner; int8_t prio; uint32_t expire_at;}`；`expire_at == 0` 表示不自动过期（`ttl_ms == 0`）。
- `Acquire(c, now)` 在一个 `portMUX_TYPE` 短临界区内**原子全有或全无**地评估 `c.fields` 的每一位：空 / 已过期 / 同一 src 视为可拿；否则 `c.prio > 持有者 prio` 才抢占；任意一位被挡住 → 整条 claim 失败且不改任何字段。成功则写入 owner/prio，`expire_at = ttl ? now + ttl : 0`（即续租）。
- 抢占在临界区外打 `ESP_LOGI("Fx", "[arb] %s preempt %s field=0x%02x", src, old_owner, bits)`（验收 grep 它）。
- `Release(src, now)` 释放该 src 名下全部字段；`Tick(now)` 回收 `expire_at != 0 && now >= expire_at` 的字段；`Holds(f, src)` 判 owner；`Owner(f)` 返回 `""` 或名字。`Tick` 由 `LvglAvatar::OnTick()` 每 50 ms 调一次。
- 统一时钟 `lv_tick_get()`（`FaceTracker::Track` 在别的任务里只读取这个 32 位计数器，可接受；`Tick` 统一在主线程做回收）。
- 锁内不碰 LVGL、不碰 UART；`src` 一律是字符串字面量（静态生命周期）。

**注册表**（`src` 名即日志/诊断里的名字；集中在 `fx_arbiter.cc` 定义成常量表，调用点只传 src 名，经 `ClaimOf(src)` 取 prio/ttl/fields，避免在各调用点重复写数字）：

| src | fields | phase | prio | ttl ms | 备注 |
|---|---|---|---|---|---|
| `hud` | kRender | Render | 90 | 0 | 常驻 |
| `pet` | kFace+kOverlay+kLook+kPose | Affect | 70 | 1500 | 到期自动恢复进入前的表情/叠加 |
| `mcp_emotion` | kFace+kOverlay | Affect | 60 | 0 | `self.face.set_emotion` 路径 |
| `tts_emotion` | kFace+kOverlay | Affect | 50 | 0 | `SetEmotion`（协议 llm/emotion、Alert 等） |
| `mouth` | kMouth | Affect | 50 | 说话时长 | `StartSpeaking(ms)` 给 |
| `anim` | kPose | Intent | 40 | 0 | 经 `RequestAction` 触发的头部动作；`RunAnimLoop` 收尾 Release |
| `face_track` | kPose+kLook | Intent | 30 | 400 | 每 100 ms 续租 |
| `idle_scan` | kPose | Motor | 10 | 3000 | 待机扫视 |
| `look_saccade` | kLook | Motor | 5 | 0 | 随机视线扫视 |

> 文档注册表里的 `expr_pose` 与接入点 5 的 `"anim"` 是同一来源；本文统一叫 `anim`（表情联动 nod/shake 与摸头的倾斜都走 `RequestAction`）。`kLed` 字段留作保留位，本期无写者。

### D2 接入点（逐个；按当前符号锚定）

1. **`LvglAvatar::OnTick()`**（`shizhou_avatar.h::OnTick`）：`if (paused_) return;` 之后、其余逻辑之前调 `fx::Arbiter::Get().Tick(lv_tick_get())`。
2. **`LvglAvatar::Draw()`**：`if (hud_mode_ && hud_.Ready())` → `if (fx::Arbiter::Get().Holds(fx::kRender, "hud") && hud_.Ready())`。
   配合 `LvglAvatar::EnableHud()` / `DisableHud()`：`EnableHud()` 在 `hud_.Init` 成功后 `Acquire("hud")`，`DisableHud()` 里 `Release("hud")`。放在 `EnableHud/DisableHud` 而不是 `SetHudMode`，是因为开机 `TryInitAvatar()` 直接调 `avatar_.EnableHud()`（绕过 `SetHudMode`）。`hud_mode_` 成员保留（`HudMode()` 仍用它），`Draw()` 的 HUD 分支改看 `Holds`。
3. **`LvglAvatar::ApplyFace(const char* src, Expression e, const Overlay& o)`**：新方法，`Acquire(ClaimOf(src), now)` 成功才写 `expression_/overlay_`，返回 bool。`SetExpression/SetOverlay` 保留，转调 `ApplyFace("internal", ...)`（`internal` 为兼容别名：prio 50、ttl 0，字段 kFace+kOverlay；现有调用点迁移后基本不再使用）。
4. **`M5StackAvatarDisplay::SetEmotion()`**：表情设置改走 `avatar_.ApplyFace("tts_emotion", MapEmotion(e), OverlayFor(e))`；其余副作用（舵机 nod/shake 的 `Schedule`、LED、`HideEmojiBoxLocked`、sleepy 时暂停跟随/扫视）不变。HUD 激活时仍照常调用（状态照存）。`self.face.set_emotion` 工具改为调用新增的 `SetEmotionFrom("mcp_emotion", emotion)`（`SetEmotion` 内部即 `SetEmotionFrom("tts_emotion", ...)`），使 MCP 能压过 TTS。
5. **`M5StackAvatarDisplay::OnPetted()`**：先 `Acquire(ClaimOf("pet"), now)`；失败则直接 return（被更高优先级挡住时不进摸头）。成功后记下进入前的 `expression_/overlay_`（记录在 `LvglAvatar` 内，`ApplyFace("pet", ...)` 首次进入 pet 时保存），再 `ApplyFace("pet", Loving, heart+blush)`。`Schedule` 里的 `servo_->Tilt()` 以 `pet` 身份申请 kPose（见 D3）。
6. **`StackChanServo::RequestAction(HeadAction a, const char* src = "anim")`**：入口处 `if (!fx::Arbiter::Get().Acquire(ClaimOf(src), now)) return;`；`RunAnimLoop` 结束（含连锁 pending 跑完）时 `Release(anim_src_)`。`pending_action_` 保留单槽，但把 pending 的来源一并存下（`pending_src_`）；覆盖时打 `ESP_LOGW("Servo", "[anim] pending 覆盖 %d → %d", ...)`。`Nod()/Shake()` 默认 `"anim"`；`Tilt()` 增加默认参数（见 D3）。
7. **`FaceTracker::Track()`**：在 `if (!tracking_)` 之前（`count >= 8` 之后）`if (!fx::Arbiter::Get().Acquire(ClaimOf("face_track"), lv_tick_get())) { no_move_count_++; return; }`；`FaceTracker::Pause()` 里 `Release("face_track")`。`looking/tracking_` 逻辑保留。
8. **`StackChanServo::IdleScanCb`** 的 `Schedule` lambda 里：保留 `!scan_running_` 判断，用 `Acquire(ClaimOf("idle_scan"), now)` 失败即 return 取代 `anim_running_` 判断（`anim_running_` 仍留给 `IsAnimating()`）。
9. **`LvglAvatar::StartSpeaking(ms)` / `StopSpeaking()`**：`StartSpeaking` → `Acquire` 一个 ttl=ms 的 `mouth` claim（并保留 `speaking_until_ms_` 供既有逻辑）；`StopSpeaking` → `Release("mouth")`。`OnTick` 的 `speaking` 布尔改用 `Holds(fx::kMouth, "mouth")`。
10. **`LvglAvatar::OnTick` 随机扫视**（`SaccadeEnabled()` 分支）：每 1500 ms 时先 `Acquire(ClaimOf("look_saccade"), now)`，成功才换随机目标（见 D7）。
11. **诊断工具**：板级注册 `self.fx.get_claims`（普通 `AddTool`，无参数），返回 7 个字段各自的 `owner` 与剩余 ttl 毫秒数（JSON 字符串）。

**线程模型**：仲裁表自保线程安全（portMUX）；触碰 LVGL 的写（`ApplyFace`、`StartSpeaking`）仍走既有路径（`DisplayLockGuard` 或主线程 `Schedule`），不改动 `OnPetted`/`SetEmotion` 的既有调用线程；`FaceTracker::Track`（独立任务）只调仲裁器的 Acquire/Release，不碰 LVGL。

### D3 摸头的 kPose 自锁问题 → 摸头的 Tilt 以 `pet` 身份申请

文档注册表把 `kPose` 划给 `pet`（70, 1500 ms），而 `RequestAction` 以 `anim`（40）申请 `kPose`。若照字面实现，`OnPetted` 先拿了 `kPose`（70），随后 `Schedule` 里的 `Tilt()` 以 40 去申请会被自己挡住，歪头不会发生。

决策：`RequestAction` 增加来源参数（默认 `"anim"`）；`StackChanServo::Tilt()` 增加可选来源参数；`OnPetted` 调 `Tilt("pet")`。这样：

- 摸头期间 `kPose` 的 owner 是 `pet`（同源续租成功），TTS 的 nod/shake（`anim`, 40）与 `face_track`（30）、`idle_scan`（10）都被挡住；
- `RunAnimLoop` 结束按 `anim_src_` 释放（pet 的倾斜结束时 `Release("pet")`，同时清掉 pet 名下可能尚存的字段；此时 1500 ms 通常已过）。

### D4 摸头到期恢复

`LvglAvatar` 内保存 `pet_saved_expr_ / pet_saved_overlay_ / pet_active_`：`ApplyFace("pet", ...)` 首次进入时记下当前 `expression_/overlay_`；`OnTick()` 在 `Tick()` 之后检查 `pet_active_ && !Holds(fx::kFace, "pet")` → `pet_active_ = false` 并 `ApplyFace("restore", pet_saved_expr_, pet_saved_overlay_)`。`restore` 用最低优先级（0）、ttl 0：pet 过期后字段没人持有 → 能拿到；之后 `tts_emotion`（50）可再抢占它；若期间有 `mcp_emotion` 重新拿到，`restore` 失败即放弃（以新表情为准）。**不再直接写 `SetExpression`。**

### D5 眼-颈协同（look lead）

- `StackChanServo` 增加 `LastYawDeg()/LastPitchDeg()`（返回 `last_yaw_/last_pitch_`，现有成员）。
- `FaceTracker` 增加 `SetLookLeadCallback(std::function<void(float,float)>)`；`Track()` 在 `yaw_/pitch_` clamp 之后、`MoveTo` 之前计算：
  `dy = (yaw_ - servo_->LastYawDeg()) / 45.0f; dp = (pitch_ - servo_->LastPitchDeg()) / 55.0f; cb(-dy * 0.9f, -dp * 0.9f)`（符号按文档）。
- `LvglAvatar::SetLookLead(h, v)`：目标值 clamp 到 ±0.40，`look_until_ms_ = lv_tick_get() + 300`；用 `std::atomic<float>` 存目标（FaceTracker 任务写、LVGL 任务读）。`OnTick()`：`now > look_until_ms_` → 目标归零；`look_h_ += (target - look_h_) * 0.35f`（v 同）。
- `DrawEye()`：`GetGazeOverride(&gh,&gv)` 之后，**非** Thinking/Embarrassed/Glance 时 `gh = clamp(gh + look_h_, -1, 1)`、`gv` 同；`off_x = (int)(gh * 3.0f)` 系数不变、`r=8` 不变 → 最大偏移 3 px = 37.5% 半径（≤ 40% 硬约束）。文档给的二选一（系数 3.0→5.0 或 r→9）未采用：前者等价于 3.0（5.0×0.6），后者要改 26 个表情分支共用的 r。
- 板级把 `face_tracker_.SetLookLeadCallback(...)` 接到显示层的 `SetLookLead`（显示层再加一个转发到 `avatar_.SetLookLead` 的薄方法）。
- 追踪 `MoveTo` 时长 150→220 ms 属可选调参，不进本期必做项。

### D6 眨眼过渡

- `OnTick()`：`now >= next_blink_ms_` 时翻转目标 `eye_closed_` 并排下一时刻（保持现有 2500–4500 ms / 150–350 ms 区间）；之后每帧 `eye_open_ratio_ += (target - eye_open_ratio_) * 0.30f`。`BlinkAllowed() == false` 时仍强制 `eye_open_ratio_ = 1.0f`、`eye_closed_ = false`。
- `DrawEye()`：把 `if (eye_open_ratio_ > 0)` 改为 `if (eye_open_ratio_ >= 0.15f)`；默认眼睛的 `FillCircle(..., r, fg)` 改画竖向压扁椭圆 `FillEllipse(cx + off_x, cy + off_y, r, max(1, round(r * ratio)), fg)`；其余表情分支保持。`FillEllipse` 用 `FillRoundRect(layer, cx-rx, cy-ry, 2*rx, 2*ry, min(rx, ry), c)` 实现（无逐像素循环；ry==rx 时即圆；ry<rx 为胶囊形，视觉上即半闭眼）。文档建议的「两段 DrawArc + 中线 FillRect」效果等价，圆角矩形写法更短且不会因 rx/ry 比值出现拼缝。

### D7 扫视平滑过渡

- 新增 `gaze_target_h_/gaze_target_v_`；`OnTick()` 每帧 `gaze_h_ += (gaze_target_h_ - gaze_h_) * 0.25f`（v 同）。
- 随机目标仍每 1500 ms 换，但换之前先 `Acquire(ClaimOf("look_saccade"), now)`，成功才改 target（这样 `face_track`（30）持着 `kLook` 时随机扫视不会抢）。
- `GetGazeOverride()` 对 Thinking/Embarrassed 返回固定值、Glance 不随机扫视的语义完全不动。

### D8 host 预览工具 `tools/avatar-preview/`

```
tools/avatar-preview/
├── Makefile
├── preview.cpp
├── README.md
└── lvgl_shim/
    ├── lvgl.h          # 类型/常量/22 个 lv_* 声明 + invalidate
    ├── lvgl_shim.cpp   # 立即模式光栅化到 320×240 RGB565 缓冲
    └── esp_stubs.h     # heap_caps_malloc/free、esp_timer_get_time、ESP_LOG*
```

- 编译：`g++ -O2 -std=c++17 -I lvgl_shim -I ../../main/boards/m5stack-core-s3 -I ../../main/audio preview.cpp ../../main/boards/m5stack-core-s3/hud_renderer.cc lvgl_shim/lvgl_shim.cpp`。
- shim 必须提供的能力（已 grep 过）：`shizhou_avatar.h` 的 22 个 `lv_*` 符号 + `hud_renderer.cc` 的 `lv_obj_invalidate_area`/`lv_obj_invalidate`；`lv_canvas_set_buffer` 记下缓冲，`lv_draw_rect/triangle/line/arc` 直接光栅化进该缓冲；`lv_tick_get()` 返回虚拟毫秒（preview 推进 `--tick-ms`），`lv_timer_create` 记录回调、由 preview 每帧触发（avatar 的 50 ms 定时器）。
- `hud_renderer.cc` 的 `esp_timer_get_time()`、`heap_caps_malloc/free`、`ESP_LOGI` 由 `esp_stubs.h` 提供。
- CLI：`--expr <name>`、`--overlay a,b`、`--gaze h,v`、`--speak <ms>`、`--hud`、`--frames N`、`--tick-ms MS`、`--out DIR`、`--dump80`。`--gaze` 经 `LvglAvatar::SetGaze(h,v)`（为预览新增的公开方法：固定基础视线并停止随机扫视；设备运行时不调用）。
- 输出：`frame_NNN.png` + `frame_NNN.rgb`（320×240 RGB565 小端行优先）。PNG 写手为独立 ~40 行（stored deflate，无 zlib 依赖）。另提供 `--dump80` 导出 80×60（与真机 `CONFIG_STACKCHAN_DEBUG_FRAME_DUMP` 相同的 4×4 平均降采样、RGB565 小端），用于和真机抓到的 H3 分块解码结果直接对比。
- 不动固件源码：`shizhou_avatar.h` / `hud_renderer.cc` 零改动即编过。

### D9 设备自描述（固件侧，按「附三」契约）

- `main/mcp_server.cc` 的 `initialize` 分支：用 cJSON 构建响应对象，加入 `"instructions"`（与 describe 的 `guide` 同一文本）；`serverInfo.name` 保持 `BOARD_NAME`、`version` 保持 `app_desc->version`（字段不变）。
- 板级新增 `self.device.describe`（普通 `AddTool`，无参数），返回 JSON 字符串（实现用 `snprintf` 模板拼装：字段固定且文本无需转义，较 cJSON 省代码以守 5 KB 体积预算；输出字段与下方契约一致）：
  `schema:"1"`（数字 1）、`device_family:"neal-gadget"`、`model_id:"neal-stackchan-cores3"`、`model_name:"StackChan (CoreS3 + K151 servo)"`、`fw_version`（`esp_app_get_description()->version`）、`ui:{panel:"ili9342", width:320, height:240, modes:["face","hud"]}`、`caps:[...]`、`limits:{yaw_deg:[-45,45], pitch_deg:[5,60]}`、`guide`、以及运行期附加字段 `face_mode:"face"|"hud"`。
  - `caps` 名称只用契约集合的 9 个：`servo.pan_tilt`（`servo_ok_` 为真时才声明）、`camera.gc0308`（`camera_ && camera_->IsOk()` 才声明）、`touch.head_si12t`、`touch.screen_ft6336`、`imu.bmi270`、`audio.play`、`audio.mic`、`ui.panel`、`ui.modes`。
  - 不把 `caps` 做成工具存在性探测；不做参数校验/别名解析（别名是服务端的事）。
- 契约里没列 `face_mode`——作为**附加字段**提供（正文 §5.3 要求字段反映运行期 `face_mode_hud_`，服务端 `/mcp/devices` 也展示 `face_mode`）；服务端忽略未知字段，无副作用。

## Risks / Trade-offs

- [摸头 kPose 与 anim 抢锁，歪头被自己挡住] → D3：摸头的 `Tilt` 以 `pet` 身份申请 kPose（同源续租）。
- [`mcp_emotion` 租约 0 常驻，一旦 MCP 设过表情，`tts_emotion`(50) 永远压不过] → 文档注册表如此；若实机发现服务端情绪表情不再变化，在下一轮进入 Listening 时 `Release("mcp_emotion")` 或给它有限 ttl（单点改动，契约不变）。
- [随机扫视 `look_saccade` 拿 kLook 后 ttl 0 常驻] → `face_track`(30)/`pet`(70) 随时可抢占；抢占后它下次 1500 ms 再试。
- [启用 HUD 的判定改看 `Holds(kRender,"hud")`] → `EnableHud()` 失败（分配失败）不 Acquire → `Holds` 为假 → 仍画表情脸；与 `hud_mode_` 回落一致。
- [仲裁临界区在多任务间共享] → `portMUX` 内只有表项读写（十几条指令），绝不调 LVGL/UART；`src` 指针均为静态字面量。
- [新增 .cc 不进 GLOB] → 实施时跑 `idf.py reconfigure`（或替换 CMake 缓存后重编）再 build。
- [describe 的 `caps` 随运行期变化（舵机/摄像头）] → 服务端可能缓存到缺项版本；重连或重取会刷新；如需更稳，可在 `servo_ok_` 恢复后再拉一次（服务端侧，不在本期）。
- [app 分区余量 50,080 B，新增 ≤5 KB] → 编译后核对 `build/xiaozhi.bin` 增量与 ota_0 余量。
- [host shim 与真实 LVGL 的抗锯齿细节不同] → 对比时看布局/形状/分区误差，容忍边缘抗锯齿差异。
- [文档行号相对基线漂移] → 一律以函数名为锚；本 Design 的行号引用按当前 HEAD 核对过。

## Migration Plan

- 不涉及数据迁移、NVS 键、分区表。
- 实施顺序（沿用文档建议，本仓库可落地部分）：**#5 固件侧 → #2 → #1 → #3**（预览工具放最后，作为前两项的验收工具）。
- 回滚：每项独立提交；出问题按提交 revert 即可，各特性互不依赖（#1 的 `fx_arbiter` 可单独 revert，其余回退到直接写）。
- 烧录后按 tasks.md 第 5 组的验收步骤核对；把结论补进 `STACKCHAN_CHANGES.md`。
