# avatar-preview — host 端同源渲染预览

**定位：非权威的离线预览工具。** 它直接编译固件同一份渲染源码（`shizhou_avatar.h` /
`hud_renderer.cc` / `fx_arbiter.cc`），用来在烧录前快速看表情 / HUD / 叠加 / 眨眼 /
扫视的效果，并与真机帧转储做对比；真机才是最终权威（LVGL 真实渲染与屏幕色彩以实机为准）。

## 为什么同源

- 编译输入就是固件的三个文件（`../../main/boards/m5stack-core-s3/`），**不复制、不改写**：
  ```make
  SRCS := preview.cpp lvgl_shim/lvgl_shim.cpp \
          ../../main/boards/m5stack-core-s3/hud_renderer.cc \
          ../../main/boards/m5stack-core-s3/fx_arbiter.cc
  ```
- 固件渲染代码里的 LVGL 调用由 `lvgl_shim/` 提供最小 host 实现（只覆盖
  `shizhou_avatar.h` 的 22 个 `lv_*` + `hud_renderer.cc` 的 2 个 `invalidate`，
  立即模式光栅化到 320×240 RGB565 缓冲，4×4 超采样近似抗锯齿）；
  `esp_heap_caps.h` / `esp_log.h` / `esp_timer.h` / `freertos/FreeRTOS.h` 是桩头，
  统一转到 `lvgl_shim/esp_stubs.h`（内存走 stdlib，时间走虚拟时钟，日志默认静默）。
- 改一处固件渲染参数后重新 `make`，预览输出随之变化 —— 证明编的是同一份源码。

## 构建

需要 host C++17 工具链（默认 `g++`）与 GNU make：

```sh
cd tools/avatar-preview
make                       # 产出 preview / preview.exe
# 或指定编译器（任何支持 -std=c++17 的都可以）：
make CXX="zig c++"
```

`lvgl_shim/lvgl.h` 与 `esp_stubs.h` 在 include 路径最前面，因此固件源码里的
`<lvgl.h>` 等会解析到 shim；`-I ../../main/audio` 供 `output_envelope.h`。

## 用法

```sh
./preview --expr neutral --frames 1 --out out/
./preview --expr happy --overlay star_burst --gaze 0.5,-0.3 --frames 1 --out out/
./preview --hud --frames 1 --out out/
./preview --expr laughing --speak 1200 --frames 40 --tick-ms 50 --out seq/
./preview --expr neutral --frames 1 --dump80 --out out/
```

| 选项 | 说明 |
|---|---|
| `--expr <name>` | 表情名（与 `MapEmotion` 一致：neutral/happy/sad/.../glance，默认 neutral） |
| `--overlay a,b` | 叠加元素：tear, heart_eyes, kiss_heart, cheek_blush, cool_glasses, excl_mark, think_bubble, star_burst, wave_squiggle, drool, laugh_lines, question_mark, zzz |
| `--gaze h,v` | 基础视线（-1..1）；调用 `LvglAvatar::SetGaze` 固定视线并停止随机扫视 |
| `--speak <ms>` | 说话嘴型持续时间；`StartSpeaking(ms)`（同时申请 `mouth` 仲裁租约） |
| `--hud` | 启用环形 HUD（`EnableHud()`，与真机同一入口，申请 `hud` 渲染字段） |
| `--frames N` | 输出帧数（默认 1） |
| `--tick-ms MS` | 每帧推进的虚拟时间（默认 50，与固件 50 ms `lv_timer` 一致） |
| `--out DIR` | 输出目录（默认 `out`） |
| `--dump80` | 额外导出 80×60 降采样帧，格式与真机 `CONFIG_STACKCHAN_DEBUG_FRAME_DUMP` 相同 |

### 输出文件

| 文件 | 说明 |
|---|---|
| `frame_NNN.png` | 320×240 RGB888 PNG（内部用 stored deflate 写出，无 zlib 依赖） |
| `frame_NNN.rgb` | 320×240 RGB565 小端、行优先（与真机画布缓冲同格式，153600 字节） |
| `frame_NNN_80x60.bin` | 仅 `--dump80`：8 字节头（`u16 w, u16 h, u16 dw, u16 dh` 小端）+ 80×60 RGB565 小端像素（4×4 平均，与真机 `HudRenderer::DumpFrame` 载荷逐字节同构） |

随机数用固定种子（`srand(1)`），同样的参数与帧序列输出可复现（口型/眨眼/扫视的随机序列固定）。

## 与真机帧转储对比

真机打开 `CONFIG_STACKCHAN_DEBUG_FRAME_DUMP`（HUD 模式下每 150 帧经串口输出 H3 base64
分块），解码后的 payload 就是上面的 `frame_NNN_80x60.bin` 格式；对同参数（HUD、相同帧序）
的预览输出逐像素/分区比较即可。布局、分区应一致；边缘抗锯齿（shim 的 4×4 超采样 vs LVGL
的 AA 算法）与字体/主题叠加可能有少量像素差异，属于预期。

## 已知差异（为什么"非权威"）

- 只实现固件实际用到的 LVGL 子集：`lv_draw_rect/line/triangle/arc` 与画布/定时器/对象基础
  接口；没有图层合成、裁剪栈、阴影等完整 LVGL 能力。
- 圆角矩形/圆用解析距离判定 + 4×4 超采样，与 LVGL 的扫描线 AA 在边缘 1 px 内可能有差异。
- 描边线端点为平头或圆头按 `round_start/round_end` 近似；圆弧端点的圆帽用端点半圆近似。
- 没有真实屏幕（ILI9342 颜色/亮度/背光）与顶栏/状态文字 —— 这里只渲染 320×240 的表情/HUD 画布。
- 没有摄像头、舵机、真实时间：`lv_tick_get()` / `esp_timer_get_time()` 是虚拟时钟，
  `SetLookLead` 等运行期输入由调用方（CLI/测试）提供。
