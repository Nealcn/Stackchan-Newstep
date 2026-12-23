# StackChan 变更记录

按功能阶段追加条目。新条目加在最前面。

---

## [2026-12-23] 眼-颈协同（VOR）+ 眨眼/扫视过渡（#2）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `main/boards/m5stack-core-s3/m5stack_core_s3.cc` | `StackChanServo::LastYawDeg/LastPitchDeg` | 只读访问器，返回 `last_yaw_/last_pitch_`（MoveTo 更新） | — |
| 同上 | `FaceTracker::SetLookLeadCallback`、`Track()`、`M5StackAvatarDisplay::SetLookLead` | `Track()` 在 clamp 之后、`MoveTo` 之前计算 `dy=(yaw_-LastYawDeg())/45`、`dp=(pitch_-LastPitchDeg())/55` 并回调 `(-dy*0.9f, -dp*0.9f)`；板级构造函数/舵机恢复路径在 `Start()` 前注入回显 → `avatar_.SetLookLead`（只写原子） | `std::function` |
| `main/boards/m5stack-core-s3/shizhou_avatar.h` | `SetLookLead`、`OnTick`、`DrawEye`、`FillEllipse`、`SetGaze` | look 目标 clamp ±0.40、`look_until_ms_=now+300`、原子存储；`OnTick` 一阶趋近 0.35/50ms、300ms 后目标归零；`DrawEye` 对非 Thinking/Embarrassed/Glance 把 look 叠加到 gaze 后 clamp ±1.0（系数 3.0、r=8 不变 → 最大 ±3px）；眨眼改目标 + 一阶趋近 0.30/50ms，`DrawEye` 在 ratio≥0.15 时画竖向压扁椭圆（`FillEllipse` 基于 `FillRoundRect`）、否则 4px 横线，`BlinkAllowed()==false` 保持全开；扫视 `gaze_h_/gaze_v_` 拆目标/现值，一阶趋近 0.25/50ms；`SetGaze`（预览 `--gaze` 用） | `std::atomic` |

---

## [2026-12-23] 动效仲裁模型 fx_arbiter（#1）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `main/boards/m5stack-core-s3/fx_arbiter.h/.cc` | `fx::Arbiter`、`fx::ClaimOf()` | 字段位掩码 `kFace/kOverlay/kLook/kMouth/kPose/kLed/kRender`；每字段 `{owner, prio, expire_at}`；`Acquire` 原子全有或全无（空闲/过期/同源续租/高优先级抢占），成功刷新租约；高优先级抢占打 `[arb] <src> preempt <owner> field=0x..`；`Release`/`Tick`/`Holds`/`Owner`/`Status`；portMUX 短临界区，锁内不碰 LVGL/UART；注册表 11 项（9 个来源 + `internal`/`restore`）集中定义 | `freertos/FreeRTOS.h` |
| `main/boards/m5stack-core-s3/shizhou_avatar.h` | `OnTick`/`Draw`/`EnableHud`/`DisableHud`/`ApplyFace`/`StartSpeaking`/`StopSpeaking` | OnTick 开头 `Tick()` 回收租约；`Draw` 的 HUD 判定改 `Holds(kRender,"hud") && hud_.Ready()`；`EnableHud` 成功后 `Acquire("hud")`、`DisableHud` `Release("hud")`；`ApplyFace(src,e,o)` 申请 kFace+kOverlay 成功才写状态（`SetExpression/SetOverlay` 转调 `"internal"`）；`StartSpeaking(ms)` 申请 ttl=ms 的 `mouth`、`StopSpeaking` 释放，`speaking` 看 `Holds(kMouth,"mouth")`；随机扫视每 1500ms 先 `Acquire("look_saccade")` | `fx_arbiter.h` |
| `main/boards/m5stack-core-s3/m5stack_core_s3.cc` | `SetEmotionFrom`/`OnPetted`/`RequestAction`/`RunAnimLoop`/`FaceTracker::Track`/`Pause`/`IdleScanCb`/`RegisterFxMcpTools` | `SetEmotion`→`tts_emotion`(50)，MCP `self.face.set_emotion`→`mcp_emotion`(60)；摸头 `ApplyFace("pet", Loving, heart+blush)` 失败直接 return，`Tilt("pet")` 以 pet 身份申请 kPose，`OnTick` 发现 `!Holds(kFace,"pet")` 时 `ApplyFace("restore", prev...)` 恢复进入前表情；`RequestAction(a, src="anim")` 入口 `Acquire(ClaimOf(src))` 失败即不执行，pending 单槽存 `pending_src_`、覆盖打 `ESP_LOGW`，`RunAnimLoop` 结束 `Release(anim_src_)`；`FaceTracker::Track` 申请 `face_track`（失败 `no_move_count_++; return;`），`Pause()` 释放；`IdleScanCb` 用 `Acquire("idle_scan")` 取代 `anim_running_` 判断；新增只读工具 `self.fx.get_claims`（7 字段 owner + 剩余 ttl_ms，-1=常驻） | `fx_arbiter.h` |

---

## [2026-12-23] host 预览工具 `tools/avatar-preview/`（#3）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `tools/avatar-preview/Makefile` | `all` / `clean` | host 直接编译固件同一份 `shizhou_avatar.h`、`hud_renderer.cc`、`fx_arbiter.cc`（不复制、不改写）；`CXX` 可覆盖（默认 g++，`-std=c++17`，补 `-DM_PI`） | GNU make、host C++17 编译器 |
| `tools/avatar-preview/preview.cpp` | `main()` | CLI `--expr/--overlay/--gaze/--speak/--hud/--frames/--tick-ms/--out/--dump80`；固定随机种子；输出 `frame_NNN.png`（stored deflate，无 zlib 依赖）+ 320×240 RGB565 raw；`--dump80` 输出与真机 `HudRenderer::DumpFrame` 载荷同构的 80×60 帧（8 字节头 + 4×4 平均） | `lvgl_shim` |
| `tools/avatar-preview/lvgl_shim/lvgl.h` / `lvgl_shim.cpp` | 全部 | 最小 LVGL host 兼容层：`shizhou_avatar.h` 的 22 个 `lv_*` + `hud_renderer.cc` 的 2 个 invalidate；立即模式光栅化到 RGB565（4×4 超采样）；虚拟时钟与 `lv_timer` 驱动 | 无 LVGL 本体依赖 |
| `tools/avatar-preview/lvgl_shim/esp_stubs.h` 等 | 桩头 | `heap_caps_malloc/free`、`esp_timer_get_time`、`ESP_LOG*`、`freertos/FreeRTOS.h`（portMUX 空操作）；`esp_heap_caps.h`/`esp_log.h`/`esp_timer.h` 为薄包装 | 标准库 |
| `tools/avatar-preview/README.md` | — | 用法、与真机同源说明、非权威离线预览定位、已知差异 | — |

另：为支持 `--gaze`，`shizhou_avatar.h` 新增 `LvglAvatar::SetGaze(h,v)`（固定基础视线并停止随机扫视；设备运行时不调用）。
`fx_arbiter.cc` 在 host 编译时经 shim 的 `freertos/FreeRTOS.h` 把临界区退化为空操作（单线程）。

---

## [2026-12-23] 设备自描述（#5 固件侧）

| 文件 | 位置 | 功能 | 依赖 |
|---|---|---|---|
| `main/mcp_server.h` / `main/mcp_server.cc` | `DeviceGuideText()`；`ParseMessage()` 的 `initialize` 分支 | MCP `initialize` 响应新增 `instructions` 字段（与 `self.device.describe` 的 `guide` 同一段文本）；改用 cJSON 构建保证转义；`serverInfo.name`（`BOARD_NAME`）与 `version`（`esp_app_get_description()->version`）不变 | cJSON |
| `main/boards/m5stack-core-s3/m5stack_core_s3.cc` | `RegisterDeviceDescribeMcpTool()`；构造函数调用 | 新增只读 MCP 工具 `self.device.describe`（无参数）：返回 `schema/device_family=neal-gadget/model_id=neal-stackchan-cores3/model_name/fw_version/ui{panel,width,height,modes}/caps[]/limits{yaw_deg,pitch_deg}/guide` + 运行期 `face_mode`。`caps` 严格用契约 9 个名称，`servo.pan_tilt`/`camera.gc0308` 按 `servo_ok_`/`camera_->IsOk()` 声明 | `esp_app_desc.h`、`DeviceGuideText()` |

契约以更新版文档「附三」（服务端 2026-12-23 已落地）为准：不改任何工具名、不接触服务端别名表。`face_mode` 取 `face_mode_hud_`（与 `self.screen.get_face_mode` 同源）。

---

## [2026-12-19] 唤醒词阈值 0.30 → 0.38，压掉 0.37 档误唤醒

**数据**（25 分钟抓包 `wake5.log` 及历史日志）：

| 类型 | prob |
|---|---|
| 误唤醒（人说话触发） | 0.369330 / 0.370808 / 0.371414 |
| 真人喊「土豆土豆」 | 0.381079 / 0.381783 / 0.385959 / 0.395854 / 0.401684 |

阈值 0.30 时误唤醒概率 0.369–0.371 全部越过；调到 **38（0.38）** 后误唤醒被挡，
真人喊话留有的最小余量约 0.001（0.381），偏紧。

**改动**：`CONFIG_CUSTOM_WAKE_WORD_THRESHOLD` 30 → 38（`sdkconfig.defaults`
与本地 `sdkconfig`）。阈值经 CMake 构建时写入 `generated_assets.bin` 的
`index.json`（`multinet_model.threshold`），**需整机烧录**才会生效。

**验证**：烧录后启动日志 `multinet detect threshold set to 0.380000`、
`[ww] init: model=mn6_cn threshold=0.38`。若发现漏唤醒，回调到 36–37 之间
（0.36/0.37 对 0.37 档误唤醒无法过滤，只有 38 是整数百分比里能分开两者的值）。

---

## [2026-12-19] 单击屏幕进入聆听补上 20 秒超时

**现象**：没喊唤醒词，人说话设备也会回答。

**定位**（25 分钟抓包 `wake5.log`，2026-12-01）：

- 单击屏幕（FT6336 单击 → `ToggleChatState` → `HandleToggleChatEvent` → `SetListeningMode`）
  这条路径**不设 `listening_start_time_`**，20 秒聆听超时兜底不生效。
  日志：`734605 idle -> listening`（前无唤醒词日志）→ 30 秒后
  `>> 对对对啊，嗯，这个地图…` 被转写并回答。
- 另有 3 次唤醒词误判（prob 0.369–0.371，阈值 0.30），以及回复后 20 秒连续聆听窗口
  （设计行为）。

**改动**：`Application::SetListeningMode` 统一设置 `listening_start_time_`，
覆盖单击/唤醒词进入聆听的所有入口。tts stop 路径本身已有计时，不受影响。

**验证**：编译通过；烧录后启动正常（WiFi/WS 连接 → idle）。单击屏幕后不应答应 20 秒回到待命。

---

## [2026-12-01] 修复待机时 SI12T 误触发导致的"自己被唤醒"

**现象**：没人喊它，设备却自己开始一轮对话（发"主人揉了揉土豆的头"给服务器，
LLM 回话并播报）。

**定位**（25 分钟串口抓取 + 原始寄存器探针，非推测）：

```
405145  si12t reg 0x10: 0x00 -> 0x15 (z0=1 z1=1 z2=1)   ← 三个区同时置位
405655  SI12T touch -> power-save local only
```

- **三个区同时跳非零**：真人摸头只会碰到一个区；多区同时置位是电容基线漂移的
  典型特征。8 次最常见跳变全是 z2 单区跳一下又回去（100–200ms），未达确认阈值。
- **全部发生在省电期间**：进省电时背光 70→50、灯环灭，清醒时一次都没出现。
- 之前怀疑的舵机扰动与追踪器竞争都被日志排除：误判前 113 秒完全静默，
  且 `FaceTrack: Resumed` 是 `OnPetted()` 的**后果**（`OnPetted` 先调
  `SetActiveLocked(true)` → `Resume()`，日志行打在 `SI12T touch` 之前）。

**改动**：

| 改动 | 位置 | 作用 |
|---|---|---|
| 省电态摸头只做本地反应，不发服务器 | SI12T 路径 | 直接堵住症状 |
| 追踪器恢复后 1 秒内不判定触摸 | `FaceTracker::Resume()` 记 `resume_ms_` | 堵住"刚恢复"竞态 |
| 追踪期判定改用"追踪器已恢复" | `IsTrackerResumed()` 取代 `IsTracking()` | 原语义是"人脸正在动"，追踪刚恢复时为 false → 保护落空 |
| 原始寄存器探针 | `si12t reg 0x10` 日志 | 读数一变就打一条，复现时可直接判定是单区还是多区 |

省电态下摸头仍会**唤醒设备**（`power_save_timer_->WakeUp()`），只是不再发起对话。

**实测**：25 分钟抓取中复现 3 次误触发，全部走 `power-save local only`，
`SendUserText` 计数 0 —— 没有一次服务器往返。0 panic、0 Guru；
PSRAM 末 8 个采样跨度 1 KB（3576024–3577108），无泄漏。

---

## [2026-12-01] 点阵密度与说话跳动幅度调整

- 点阵 78 → 60（实机观感偏密）；`scripts/gen_hud_dots.py` 同步改为 60，表已重新生成
- 包络外扩系数 0.30 → 0.55；外扩上限 60 → 62（9x9 贴片最远 66，仍在脏区清理半径 68 内，
  距内圈导引环 70 留 3px）
- 帧耗时 9.8 ms → 9.5 ms（点更少）

---

## [2026-12-01] HUD 纯净模式、省电冻结与摸头本地化（hud-clean-screen）

- **HUD 模式隐藏文字**：`LcdDisplay::SetHudCleanMode(bool)` 隐藏 `status_bar_`
  （常驻状态 + 临时通知）与底部聊天字幕，保留顶栏图标；退出时恢复进入前的字幕设置。
  必须隐藏容器而非逐个子标签：`SetStatus` / `ShowNotification` 每次都会重新显示子标签。
  `SetActiveLocked` 增加守卫，防止状态变化时把 `status_bar_` 重新显示出来。
- **省电冻结**：`M5StackAvatarDisplay::SetPowerSaveMode` 维护 `power_save_`，
  HUD 模式下暂停 `LvglAvatar` 的帧刷新；`HudRenderer::SetPaused` 在恢复时补偿暂停时长，
  弧与点阵从原相位继续。`face` 模式行为不变。
- **摸头本地化（仅 HUD）**：SI12T 与 FT6336 两处摸头在 HUD 下不再 `SendUserMessage`，
  保留 `OnPetted()`（歪头 + 情绪灯；爱心表情被 HUD 覆盖不可见）。
  `pet_triggered_`、冷却与手势状态机不变，滑动/单击/双击照常。
- **统一入口**：`ApplyHudCleanMode()` 覆盖 `SetHudMode`、开机 `TryInitAvatar`、
  `SetPowerSaveMode` 三个入口；判定用 `avatar_.HudMode()`（实际渲染状态，不看请求态）。

### 验证

| 项 | 结果 |
|---|---|
| 编译 / 烧录 | 通过，启动无 panic |
| 开机 NVS=hud | 日志 `HUD clean mode: 1`，HUD 帧耗时 ~9.8 ms |
| 省电进入 | `Enabling power save mode` 之后 Hud 帧计数停止（画面冻结），背光 50% |
| 文字隐藏 / 唤醒恢复 / 摸头 / 手势回归 | 待实机目视与触摸复核 |

---

## [2026-12-01] 环形 HUD 按 hud2 规格重做（阶段 3 修正）

参照外部规格 `hud2-spec.md` 重写视觉层（几何、分层、调色板、节奏全部按文档数值）：

| 层 | 内容 |
|---|---|
| 静态 | 导引环 109.5 / 94.5 / 93 / 70；外刻度 180 根（每 2°，亮暗交替，每 15 根加长到 97..109）；内刻度 120 根（每 3°，更暗更短）；8 段弧槽 |
| 弧 | 中心线 87、宽 5（84.5..89.5），每段 32°、缝隙 13°，起点 −83°，8 色调色板；进度 `0.28+0.68·(0.5+0.5·sin(0.9t+i·0.9))`，不再由包络直接驱动 |
| 点阵 | 78 点，`r=sqrt(U(0.08,1))·60` 极坐标分布，8 色，5/7/9 三档高斯辉光加法叠加，缓慢公转（约 63 s 一圈） |
| 涟漪 | `env>0.35` 时 220 点暗环，半径 31.5→70 荡出 |

静态层改为自写光栅化（环形/径向刻度/圆弧带都带抗锯齿），不再借 LVGL 画刻度：
300 根刻度用 `lv_draw_line` 启动时开销大且无法控制 1.1/1.5 px 的线宽。

### 两个真 bug

1. **辉光核用 `int8_t` 存 0..255 权重**：中心权重 255 变成 −1，被
   `if (wgt <= 0) continue` 当成无覆盖跳过 —— 每个点画出来是空心方块，
   实测中心亮度为 0、四周反而更亮。改 `uint8_t` 后中心亮度 16 → 65，
   剖面恢复为单调衰减的高斯。
2. **串口转储被换行转换改写**：工程开了 `CONFIG_NEWLIB_STDOUT_LINE_ENDING_CRLF`，
   newlib 会把 stdout 里每个 0x0A 扩写成 0x0D 0x0A。表现是固定丢两块：
   一块数据里含 0x0A，另一块的**块序号 10 本身就是 0x0A**，块头被改写成
   0x0D 0x0A 后整块消失。改为 base64 + 十六进制头部的全 ASCII 分块
   （`H3` magic，每块 384 字节 / 512 字符，自带序号、总块数、XOR）。

### 验证

| 项 | 结果 |
|---|---|
| 帧还原 | 160×120 抓包 101/101 块校验通过（修 CRLF 问题后 0 坏块） |
| 点数剖面 | 中心 65 / 上下 43,16 / 左右 29,30 —— 单调衰减，无空心 |
| 几何 | 8 段弧起止角、13° 缝隙、四条导引环、内外刻度带均与规格一致 |
| 帧耗时 | 11.9 ms（env≈0.06）/ 11.9 ms（env≈0.55），峰值 15–18 ms，仍在 50 ms 周期内 |
| 复位 | 0 次 panic |

> 真实语音下的高包络表现（点阵外扩 30%、涟漪）仍待实际对话复核。

---

## [2026-11-30] 环形 HUD 表情渲染层（阶段 3）

- **新增**：`main/audio/output_envelope.h` —— 音频层与显示层共享的包络通道
- **修改**：`audio_service.cc` 在 `codec_->OutputData()` 之前计算 PCM 的 RMS 并写入原子变量

### 分层处理

包络通道放在 `main/audio/` 而不是板级目录：音频层不应反向依赖板级头文件。
`hud_renderer.h` 里的 `EnvelopeRef()` 改为转发到 `stackchan::OutputEnvelope()`，
两侧共用同一个函数内静态对象。

### 硬约束（已复核）

音频任务里**只有**一次原子写：不调用 LVGL、不接触画布、不加锁、不做 I/O。
RMS 计算是 ~960 次乘加，相对编解码可忽略。

### 实测后修正（实机看不到弧与点阵）

首版上机后用户反馈"只看到圈和文字"。实测包络峰值只有 **0.17**，三处都不可见：

| 问题 | 修正 |
|---|---|
| RMS 线性映射太保守，语音 RMS 仅 0.02~0.20 | 改为 `sqrt(rms) * 1.8` 感知映射（0.17 → 0.66） |
| 点阵基准亮度 0.25，实机几乎看不见 | 提到 0.45 |
| 未填充的弧段完全不可见，安静时只剩刻度环 | 在静态层绘制 8 段"轨道"，脏区从静态层恢复而非涂黑 |

### 关键缺陷：画布未失效，屏幕停在首帧

用户反馈"轨道的弧和点阵都没有"。根因不在绘制，而在**没有通知 LVGL 重绘**：
HUD 把图元直接写进画布缓冲，绕过了 LVGL 的绘制管线。静态刻度环能看见，
是因为它在初始化时通过 `lv_canvas_init_layer/finish_layer` 走过一次 LVGL 渲染；
之后每帧的直接写入从未失效，屏幕就永远停在那一帧。

修复：`Tick()` 末尾对动态区所在方形调用一次 `lv_obj_invalidate_area()`。
这是整轮排查里最贵的一课 —— 前面调包络映射、亮度、轨道都只是"让缓冲区里的
内容更好看"，但用户根本看不到缓冲区。

### 验证

| 项 | 结果 |
|---|---|
| 包络链路 | 开机提示音播放时 HUD 读到 `env=0.10 / 0.02`（接入前恒为 0） |
| 轨道可见性 | ASCII 转储确认整圈 8 段轨道连续可见 |
| 屏幕刷新 | `lv_obj_invalidate_area` 每帧失效动态区，0 panic，帧耗时 13-14ms |
| 音频链路 | 播放期间无 audio/I2S/codec 报错 |
| 复位 | 0 次 panic |
| 帧耗时 | 播报期间 7.1–11.3 ms（随系统负载波动） |

> 真实语音的高包络值需实际对话验证；本次因 OTA 服务器一度不可达、
> 设备卡在激活阶段，改用开机提示音完成了链路验证。

---

## [2026-11-30] 环形 HUD 表情渲染层（阶段 2）

- **新增**：8 段进度弧 + 78 点中心辉光点阵 + 三档高斯贴片 + 固定相位 Bayer 抖动
- **文件**：`hud_renderer.{h,cc}`、`dottable.inc`（78 点黄金角螺旋参数表，234 字节）

### 三处必须记下的性能/正确性教训

1. **不要整屏从静态层搬运**。首版每帧 `memcpy` 150KB（PSRAM→PSRAM）耗时 **18ms**，
   超出帧预算。动态图元只在内圆与弧带内，而静态层在这两块本来就是纯黑，
   改为只清脏区（~48KB memset）后降到 6.6ms。
2. **不要用 `lv_draw_arc` 画宽 14 的弧**。8 段圆弧经 LVGL 图层混合单帧要 **30–36ms**。
   改为直接写像素的径向绘制后降到 ~8ms。
3. **不要在逐像素循环里调用 `sinf/cosf`**。逐半径的逐像素三角函数会让单帧涨到
   15–21ms；改为增量旋转（每像素 4 乘 2 加，每半径仅 2 次三角函数）后回到 ~8ms。
4. **ASCII 转储必须与绘制同线程**。跨线程（esp_timer 任务读、LVGL 任务写）
   读到的是画到一半的帧，表现为画面破碎；已改为在 LVGL 回调内转储。

### 几何正确性（数值验证）

用 `DebugArcProfile()` 统计弧带内亮像素的角度分布（36×10° 分箱）：

| 注入包络 | 填充比例 | 直方图 | 判定 |
|---|---|---|---|
| 0.75 | 6/8 段 = 270° | `999999999999999999.........999999999` | 填充区从 −90° 连续到 +180°，缺口 90°，**完全吻合** |

- 弧起点：12 点方向（屏幕坐标 −90°），角度增大即顺时针
- 段间留 6° 缺口，8 段均分 45°
- 点阵外扩上限收紧到 1.12 倍，避免高包络时越界侵入弧带

### 帧耗时（含调试转储）

| 场景 | 耗时 |
|---|---|
| env≈0.2 | 7.1 ms |
| env≈0.8 | 8.7 ms |
| 转储帧（每 100 帧） | +4 ms 左右 |

SPI 满帧 30.7ms + 渲染 8.7ms ≈ 39.4ms，仍在 50ms 周期内。

---

## [2026-11-30] 环形 HUD 表情渲染层（阶段 0 / 阶段 1）

- **文件**：`main/boards/m5stack-core-s3/hud_renderer.{h,cc}`（新增）
  `main/boards/m5stack-core-s3/shizhou_avatar.h`（画布访问器 + 模式分流）
  `main/boards/m5stack-core-s3/m5stack_core_s3.cc`（挂接 + MCP 工具 + 基线日志）
  `main/audio/audio_service.cc`（阶段 3 才接入语音包络）
- **位置**：`LvglAvatar::Init()` 传入既有画布；`LvglAvatar::Draw()` 按模式分流
- **功能**：环形 HUD（静态刻度环 + 导引环；阶段 2 起加 8 段弧与 78 点阵，阶段 3 接语音包络）
- **依赖**：复用现有 320×240 RGB565 画布，**不另开第二块全屏画布**；
  额外新增 153,600 B PSRAM 静态层
- **开关**：NVS `display/face_mode`（`face` / `hud`）+ MCP 工具 `self.screen.set_face_mode`
- **风险**：帧率 / 内存 / 线程（绘制只在显示线程，音频任务仅写原子包络值）

### 阶段 0：内存基线（30 分钟，60 个采样点）

| 指标 | 数值 | 判定 |
|---|---|---|
| PSRAM 剩余（稳态平台，末 13 采样） | 3,577,288，跨度 **1,312 B** | 优于 ±4 KB 要求 |
| PSRAM 历史最小值 | 3,375,536，**全程 60 采样取值唯一** | 未创新低，无泄漏 |
| 内部 RAM 剩余（稳态） | 38,843..40,727，跨度 1,884 B | 正常波动 |
| 复位 / Guru Meditation | 0 / 0 | 稳定 |

曲线中出现的台阶（−78 KB / +24 KB / −51 KB / +42 KB / −44 KB）与
`FaceTrack: Resumed`（对话开始）在时间上成对出现，属对话期临时分配，非单调下滑。

### 阶段 1：静态层

- **镜像**：`0x3f1420`（阶段 0）→ `0x3f2600`（含 HUD），HUD 代码占 **4,576 B**
- **ota_0 余量**：60,384 B → 55,808 B
- **PSRAM**：静态层分配后剩余 3,523,108（较基线 −155,476 B = 静态层 153,600 B + 开销）
- **渲染验证**：通过 `CONFIG_STACKCHAN_DEBUG_ASCII_DUMP` 把画布转储为 ASCII 核对
  - 每帧 43 个非空采样点，**角向间隔中位数 6.0°** → 恰好 60 根刻度
  - 半径 93..112（刻度带设计值 102..110，采样量化误差）
  - 中心区域为空（阶段 1 无点阵，符合预期）
- **回归**：切回 face 模式后 PSRAM 回到 3,677,672（与基线差 ~900 B，在噪声内），静态层正确释放；
  触摸 / 舵机 / 语音 / WS 连接均正常

### 新增调试开关

| Kconfig | 默认 | 用途 |
|---|---|---|
| `CONFIG_STACKCHAN_DEBUG_ASCII_DUMP` | n | 周期把画布转储为 ASCII 栅格到串口，便于无摄像头核对画面 |
| `CONFIG_STACKCHAN_I2C_DETECT` | n | 开机扫描全部 I²C 地址（原有，本次随基线测量一并整理） |

---
