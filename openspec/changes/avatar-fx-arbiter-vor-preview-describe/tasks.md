# Tasks

## 1. 设备自描述（固件侧，#5）

- [x] 1.1 `main/mcp_server.cc` 的 `initialize` 响应加入 `instructions` 字段（与 describe 的 `guide` 同一段文本，用 cJSON 构建保证转义），`serverInfo.name`（BOARD_NAME）与 `version` 不变。验证：编译通过；MCP 客户端完成 `initialize` 后响应里能看到 `instructions`，且 `name`/`version` 与改动前一致
- [x] 1.2 板级注册 `self.device.describe`（普通 `AddTool`，无参数），返回 JSON：`schema`、`device_family="neal-gadget"`、`model_id="neal-stackchan-cores3"`、`model_name`、`fw_version`（`esp_app_get_description()->version`）、`ui{panel:"ili9342",width:320,height:240,modes:["face","hud"]}`、`caps[]`、`limits{yaw_deg:[-45,45],pitch_deg:[5,60]}`、`guide`、`face_mode`；`caps` 只用契约 9 个名称，`servo.pan_tilt`/`camera.gc0308` 按 `servo_ok_`/摄像头状态声明。验证：`tools/call self.device.describe` 返回含上述字段的 JSON，`caps` 元素都在固定集合内，HUD 模式下 `face_mode=="hud"`
- [x] 1.3 在 `STACKCHAN_CHANGES.md` 追加本组条目（文件/位置/功能/依赖）。验证：条目存在且路径与符号名正确

## 2. 眼-颈协同（VOR）与眨眼/扫视过渡（#2）

- [x] 2.1 `StackChanServo` 新增 `LastYawDeg()/LastPitchDeg()`（读 `last_yaw_/last_pitch_`）。验证：编译通过，追踪时读到的值与 `self.get_servo_state` 的 yaw/pitch 一致
- [x] 2.2 `FaceTracker` 增加 look-lead 回调注入（`SetLookLeadCallback`），`Track()` 在 `yaw_/pitch_` clamp 之后、`MoveTo` 之前计算 `dy=(yaw_-LastYawDeg())/45`、`dp=(pitch_-LastPitchDeg())/55` 并回调 `(-dy*0.9f, -dp*0.9f)`；板级把它接到显示层 → `LvglAvatar::SetLookLead`。验证：编译通过；手在镜头前左右晃时能看到眼睛先于头偏移
- [x] 2.3 `LvglAvatar::SetLookLead(h,v)`（目标 clamp ±0.40、`look_until_ms_=now+300`、原子存储）+ `OnTick` 一阶趋近 0.35/50ms + 300ms 后目标归零；`DrawEye` 对非 Thinking/Embarrassed/Glance 的表情把 look 叠加到 gaze 后 clamp ±1.0，偏移系数 3.0、`r=8` 不变（最大 ±3px）。验证：编译通过；实机/预览确认偏移 ≤3px、固定视线表情语义不变
- [x] 2.4 眨眼过渡：`OnTick` 改用目标+一阶趋近（0.30/50ms）取代 1.0/0.0 跳变；`DrawEye` 在 `eye_open_ratio_>=0.15` 时把默认眼睛画成竖向压扁椭圆（新增 `FillEllipse`，基于 `FillRoundRect`，不逐像素），否则走 4px 横线；`BlinkAllowed()==false` 保持全开。验证：编译通过；临时打印 ratio 或用帧转储能看到 0<ratio<1 的半闭帧
- [x] 2.5 扫视过渡：`gaze_h_/gaze_v_` 拆为 target/现值，`OnTick` 一阶趋近 0.25/50ms；随机目标仍每 1500ms 换。验证：编译通过，视线无瞬跳；`GetGazeOverride` 语义不变
- [x] 2.6 在 `STACKCHAN_CHANGES.md` 追加本组条目。验证：条目存在

## 3. 动效仲裁模型（#1）

- [x] 3.1 新增 `main/boards/m5stack-core-s3/fx_arbiter.{h,cc}`：`Field`/`Phase`/`Claim`/`Arbiter`（`Acquire/Release/Tick/Holds/Owner`），portMUX 短临界区，同源续租，高优先级抢占并打 `[arb] <src> preempt <owner> field=0x..` 日志；注册表 9 个来源集中定义。验证：`idf.py reconfigure`（GLOB 收进新 .cc）后 `idf.py build` 通过
- [x] 3.2 `LvglAvatar::OnTick` 开头（`paused_` 判断之后）调 `Arbiter::Tick(lv_tick_get())`；`Draw()` 的 HUD 判定改为 `Holds(kRender,"hud") && hud_.Ready()`；`EnableHud()` 成功后 `Acquire("hud")`、`DisableHud()` 里 `Release("hud")`（覆盖开机 `TryInitAvatar` 与 `SetHudMode` 两条路径）。验证：HUD 模式正常显示、切回 face 后走表情脸；分配失败回落表情脸时 `Holds` 为假
- [x] 3.3 `LvglAvatar::ApplyFace(src, e, o)`（`Acquire` 成功才改 `expression_/overlay_`）；`SetExpression/SetOverlay` 转调 `ApplyFace("internal", ...)`；`M5StackAvatarDisplay::SetEmotion` 走 `tts_emotion`，新增 `SetEmotionFrom(src, emotion)` 让 `self.face.set_emotion` 走 `mcp_emotion`。验证：`self.fx.get_claims`/日志中 kFace 的 Owner 随来源正确
- [x] 3.4 摸头：`OnPetted` 先 `Acquire(ClaimOf("pet"))`（失败直接 return），成功则在 `LvglAvatar` 记下进入前表情/叠加并 `ApplyFace("pet", Loving, heart+blush)`；`OnTick` 在 `Tick()` 后发现 `!Holds(kFace,"pet")` 时 `ApplyFace("restore", prev...)` 恢复；`Tilt` 以 `"pet"` 身份申请 kPose（`RequestAction`/`Tilt` 增加来源参数）。验证：`self.fx.get_claims` 1.5s 内 kFace/kOverlay Owner=pet，之后自动恢复原表情；`[arb] pet preempt ...` 有日志且歪头发生
- [x] 3.5 `StackChanServo::RequestAction` 入口 `Acquire(ClaimOf(src))`（默认 `"anim"`，kPose 40），失败即 return；`RunAnimLoop` 结束按 `anim_src_` 调 `Release`；pending 单槽保留并把来源一并存下，覆盖时打 warn 日志。验证：`self.servo.nod` 仍有 `[anim] start 1` 并行；忙时排队日志在；覆盖时出现 warn
- [x] 3.6 `FaceTracker::Track` 在 `if (!tracking_)` 之前 `Acquire(ClaimOf("face_track"))`（失败 `no_move_count_++; return;`），`Pause()` 里 `Release("face_track")`；`IdleScanCb` 的 `Schedule` 里用 `Acquire(ClaimOf("idle_scan"))` 取代 `anim_running_` 判断（保留 `!scan_running_`）；随机扫视每 1500ms 先 `Acquire(ClaimOf("look_saccade"))` 再换目标。验证：Listening 时 `self.fx.get_claims` 的 kPose Owner=face_track，非 idle_scan
- [x] 3.7 板级注册只读 MCP 工具 `self.fx.get_claims`（7 个字段各自的 owner + 剩余 ttl ms，JSON 字符串）。验证：调用返回 7 个字段的结果
- [x] 3.8 在 `STACKCHAN_CHANGES.md` 追加本组条目。验证：条目存在

## 4. host 预览工具 `tools/avatar-preview/`（#3）

- [x] 4.1 新建 `tools/avatar-preview/lvgl_shim/`（`lvgl.h` + shim 实现：`shizhou_avatar.h` 的 22 个 `lv_*` 符号 + hud_renderer 的 2 个 invalidate + `esp_stubs.h`：`heap_caps_malloc/free`、`esp_timer_get_time`、`ESP_LOG*`）。验证：最小用例（构造 `LvglAvatar` + `Draw`）可编译链接
- [x] 4.2 `tools/avatar-preview/Makefile` + `preview.cpp`：CLI `--expr --overlay --gaze --speak --hud --frames --tick-ms --out`，输出 `frame_NNN.png` + 320×240 RGB565 raw，`--dump80` 导出 80×60（4×4 平均）对比帧。验证：`make` 成功并产出 PNG 与 raw
- [x] 4.3 对比验证：`--expr neutral --frames 1 --dump80` 得到的 80×60 帧与真机 `CONFIG_STACKCHAN_DEBUG_FRAME_DUMP` 转储解码结果一致（布局/分区差异在阈值内）；改一处固件渲染参数重新 `make` 后输出随之变化。验证：两次输出不同，对比通过
- [x] 4.4 写 `tools/avatar-preview/README.md`（用法、与真机同源说明、非权威离线预览的定位）并在 `STACKCHAN_CHANGES.md` 记本组条目。验证：README 存在且其中命令可运行；条目存在

## 5. 集成验证

- [ ] 5.1 MCP 回归：`self.face.set_emotion happy` → `[anim] start 1` 且点头；`self.servo.nod/shake/home` 正常。验证：串口日志与肉眼观察
- [ ] 5.2 摸头场景：点头途中摸头 → 有 `[arb] pet preempt` 日志；`self.fx.get_claims` 1.5s 后回到进入前表情/叠加。验证：日志 + 工具返回 + 肉眼
- [ ] 5.3 HUD 切换：`self.screen.set_face_mode face` 后显示最后一次 `SetEmotion` 的表情；HUD 模式下 `self.fx.get_claims` 的 kRender Owner=hud。验证：肉眼 + 工具返回
- [ ] 5.4 稳定性：连打 20 次 `self.face.set_emotion` + `self.servo.shake` ×10 后 PSRAM 不下降、无重启。验证：串口日志 `free sram`/`psram` 采样与 0 panic
- [x] 5.5 体积：`build/xiaozhi.bin` 相对基线 4,144,224 B 增长 ≤5 KB，ota_0 余量 > 0。验证：`ls -l build/xiaozhi.bin`
- [ ] 5.6 自描述联调：`self.device.describe` 的返回与服务端「附三」契约一致（字段名、9 个 caps 名称、limits、model_id）。验证：与契约 JSON 逐字段对照

## Workflow follow-up

- 归档顺序：本变更的 spec 与既有 in-progress 变更无共享 capability，可独立归档。
- 服务端 #4/#5srv/#6/#7 已落地（2026-12-23，见更新版文档附三）；本变更只覆盖固件侧与 host 预览。
