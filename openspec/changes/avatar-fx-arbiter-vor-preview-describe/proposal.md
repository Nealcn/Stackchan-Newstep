# Proposal

## Why

固件里现在有六条动效写者（人脸跟随、表情联动头部动作、摸头、待机扫视、渲染、TTS 嘴型）各自直接写共享状态，彼此没有仲裁契约：点头时摸头会截胡、摸头表情没人恢复、HUD 模式下表情被吞掉、单槽 pending 动作会互相覆盖。眼睛与头部也脱节——头转时眼不动、眨眼只有开/闭两态、扫视瞬跳。同时，"会画同一张脸"的代码在固件与离线预览里各有一套，改真机参数预览不跟。最后，设备 MCP 握手响应只有 name/version，没有能力与形态信息，服务端与脚本只能靠硬编码。

## What Changes

来自 `stackchan-upgrade-7-plan.md` 的**本仓库可落地部分**（#1、#2、#3、#5 固件侧）：

- **#1 动效仲裁模型**：新增 `main/boards/m5stack-core-s3/fx_arbiter.{h,cc}`——字段（kFace/kOverlay/kLook/kMouth/kPose/kLed/kRender）+ 优先级 + 租约（TTL）+ 抢占日志；8 个写者/渲染入口接入（`LvglAvatar::OnTick`/`Draw`、`ApplyFace`、`SetEmotion`、`OnPetted`、`RequestAction`、`FaceTracker::Track`、`IdleScanCb`、`SetHudMode`、`StartSpeaking`/`StopSpeaking`）；新增只读 MCP 工具 `self.fx.get_claims`。
- **#2 眼-颈协同 VOR**：`StackChanServo` 暴露 `LastYawDeg/LastPitchDeg`；`FaceTracker` 把"头还要走多少"以 `SetLookLead` 注入 avatar；`OnTick` 一阶趋近 + 300 ms 保持；眨眼改目标+一阶趋近并新增 `FillEllipse` 半闭态；随机扫视加平滑过渡。`Thinking/Embarrassed/Glance` 的固定视线语义不变。
- **#3 单一源渲染器**：新增 `tools/avatar-preview/`（Makefile + preview.cpp + lvgl_shim），host 直接编译固件同一份 `shizhou_avatar.h` / `hud_renderer.cc`，输出 PNG + RGB565 raw，可逐像素对比。**固件渲染代码零改动**。
- **#5 设备自描述（固件侧）**：`McpServer::initialize` 响应加 `instructions`（MCP 原生字段，`serverInfo.name/version` 不变）；新增 `self.device.describe` 工具返回 JSON 自描述（`schema`/`device_family=neal-gadget`/`model_id=neal-stackchan-cores3`/`fw_version`/`ui`/`caps`/`limits`/`guide` + 运行期 `face_mode`）。`caps` 名称固定为服务端别名表已配置的 9 个：`servo.pan_tilt`、`camera.gc0308`、`touch.head_si12t`、`touch.screen_ft6336`、`imu.bmi270`、`audio.play`、`audio.mic`、`ui.panel`、`ui.modes`。

**Out of scope（本仓库不实现）**：文档 #4 社交问候状态机、#6 工具名称映射表、#7 SOUL.md ToM 三条、#5 的服务器侧——据更新版文档「附三」这些已于 2026-12-23 在服务端实装并验证，本仓库只按附三契约实现固件侧（不改任何工具名、不接触别名表）。

红线（沿用文档）：不新增 FreeRTOS 任务、不改 `lv_timer` 的 50 ms 周期、不新增全屏缓冲、不动分区表/model/assets 分区、不删旧渲染层、不引入新依赖。

## Capabilities

### New Capabilities

- `avatar-fx-arbitration`: 固件内多条动效写者对共享视觉/运动字段的仲裁契约——字段所有权、优先级、租约、抢占与诊断。
- `avatar-eye-neck-vor`: 眼-颈协同（眼先头后）、眨眼半闭过渡、扫视平滑过渡的视觉行为。
- `avatar-preview-toolchain`: host 端直接编译固件同一份渲染源码出图，作为视觉改动的验收工具。
- `device-self-description`: MCP 握手携带 `instructions`，并暴露设备自描述 JSON（能力/形态/限位）。

### Modified Capabilities

（无；`openspec/specs/` 目前为空）

## Impact

- 固件新增：`main/boards/m5stack-core-s3/fx_arbiter.{h,cc}`、`tools/avatar-preview/{Makefile,preview.cpp,lvgl_shim/}`、`main/boards/m5stack-core-s3/mcp_server.cc` 的 initialize 扩字段。
- 固件修改：`main/boards/m5stack-core-s3/m5stack_core_s3.cc`（StackChanServo / FaceTracker / M5StackAvatarDisplay 的 8 处接入）、`main/boards/m5stack-core-s3/shizhou_avatar.h`（ApplyFace / look lead / blink / saccade / Draw 仲裁判定）。
- 新增只读 MCP 工具：`self.fx.get_claims`、`self.device.describe`。
- app 分区余量：当前 `build/xiaozhi.bin` 4,144,224 B，ota_0 余 **50,080 B**；本方案新增 ≤5 KB，在余量内。
- 无新依赖、无分区表/模型/资产改动。
