#include "hud_renderer.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>

#include <cmath>
#include <cstdio>
#include <cstring>

namespace stackchan_hud {

static const char* TAG = "Hud";

// ---------------------------------------------------------------------------
// 几何（hud2 规格第 2 节）：半径一律写死为像素值，不按屏幕比例换算。
//
//   导引环  109.5 / 94.5 / 93 / 70
//   外刻度  101..108（宽 1.5），每 15 根加长到 97..109（宽 2.0）
//   内刻度  88.5..94（宽 1.1，比外刻度暗）
//   进度弧  中心线 87、宽 5（84.5..89.5），8 段，每段 32°，段间 13° 缝
//   点阵    半径上限 60（内圈 R=70 以内）
// ---------------------------------------------------------------------------
static constexpr int kRArc = 87;
static constexpr int kArcSegments = 8;
static constexpr int kDotCount = 60;  // 规格 78；实机偏密，按用户反馈减到 60
static constexpr float kArcStartDeg = -83.0f;  // 第 0 段起点，0° = 正右，顺时针为正
static constexpr float kArcSegDeg = 45.0f;     // 相邻段起点间隔
static constexpr float kArcSpanDeg = 32.0f;    // 每段自身跨度（不是 45°）
static constexpr float kArcHalfW = 2.0f;       // 半宽：AA 覆盖 84.5..89.5
// 点阵外扩上限：规格 60；为放大说话时的跳动幅度放宽到 62，
// 9x9 贴片最远到 66，仍在脏区清理半径（68）以内，距内圈导引环（70）留 3px。
static constexpr float kDotMaxRadius = 62.0f;
static constexpr float kDeg2Rad = 0.01745329252f;

// 调色板（RGB565，规格第 5 节）。8 段弧与点阵共用，颜色按索引取。
static const uint16_t kPalette[8] = {
    0xFAD9,  // 0 粉紫  #FF5AC8
    0x7EFF,  // 1 青蓝  #78DCFF
    0x97EF,  // 2 绿    #96FF78
    0xFEEF,  // 3 暖黄  #FFDC78
    0xFCAB,  // 4 橙    #FF965A
    0xBC7F,  // 5 紫    #BE8CFF
    0x5F9A,  // 6 水绿  #5AF0D2
    0xFB72,  // 7 玫红  #FF6E96
};

static constexpr uint16_t kTickBright = 0xD71D;  // #D7E4F0
static constexpr uint16_t kTickDim    = 0x7C73;  // #788C9E
static constexpr uint16_t kTickInner  = 0x4B0E;  // #4E6070
static constexpr uint16_t kGuideRing  = 0x4AED;  // #465C6E
static constexpr uint16_t kRing93     = 0x2167;  // #222E3A
static constexpr uint16_t kArcGroove  = 0x1905;  // #1C222C
static constexpr uint16_t kInnerRing  = 0x322B;  // #344658
static constexpr uint16_t kRipple     = 0x1905;  // #1A212E（很暗，只是"荡一下"）

// 点阵参数：theta10 (0.1°) / r4 (0.25px) / 相位 b / 尺寸档 s / 调色板索引
struct DotSpec {
    uint16_t theta10;
    uint8_t r4;
    uint8_t b;
    uint8_t s;
    uint8_t color;
};  // 2+1+1+1+1 = 6 字节，天然 2 字节对齐，无填充

#include "dottable.inc"

// 三档高斯辉光贴片（预烘到内部 RAM 常量表，共 25+49+81 = 155 字节）
// 权重是 0..255，必须用 uint8_t：用 int8_t 时中心权重 255 会变成 -1，
// 被绘制循环当成"无覆盖"跳过，点会画成空心方块。
static uint8_t s_glow5[25];
static uint8_t s_glow7[49];
static uint8_t s_glow9[81];

// ---------------------------------------------------------------------------
// 像素混合
// ---------------------------------------------------------------------------

// RGB565 不透明混合：cov 0..256（256 = 完全替换）
static inline uint16_t Blend565(uint16_t dst, uint16_t src, int cov) {
    const int dr = (dst >> 11) & 0x1F, dg = (dst >> 5) & 0x3F, db = dst & 0x1F;
    const int sr = (src >> 11) & 0x1F, sg = (src >> 5) & 0x3F, sb = src & 0x1F;
    int r = dr + (((sr - dr) * cov) >> 8);
    int g = dg + (((sg - dg) * cov) >> 8);
    int b = db + (((sb - db) * cov) >> 8);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

// RGB565 加法混合（注意 565 的位宽：R5 G6 B5）。k 允许 >255，靠饱和裁剪。
static inline uint16_t Add565(uint16_t dst, uint16_t src, int k) {
    int r = ((dst >> 11) & 0x1F) + ((((src >> 11) & 0x1F) * k) >> 8);
    int g = ((dst >> 5) & 0x3F) + ((((src >> 5) & 0x3F) * k) >> 8);
    int b = (dst & 0x1F) + (((src & 0x1F) * k) >> 8);
    if (r > 31) r = 31;
    if (g > 63) g = 63;
    if (b > 31) b = 31;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

// ---------------------------------------------------------------------------
// 静态层光栅化（只在开机时跑一次，允许用浮点）
// ---------------------------------------------------------------------------

static void PaintRing(uint16_t* buf, int w, int h, int cx, int cy,
                      float radius, float width, uint16_t color) {
    const float half = width * 0.5f;
    const float rr = radius + half + 1.0f;
    int x0 = cx - (int)ceilf(rr), x1 = cx + (int)ceilf(rr);
    int y0 = cy - (int)ceilf(rr), y1 = cy + (int)ceilf(rr);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w - 1) x1 = w - 1;
    if (y1 > h - 1) y1 = h - 1;

    for (int y = y0; y <= y1; y++) {
        const int dy = y - cy;
        for (int x = x0; x <= x1; x++) {
            const int dx = x - cx;
            const float d = sqrtf((float)(dx * dx + dy * dy));
            float cov = half + 0.5f - fabsf(d - radius);
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            buf[(size_t)y * w + x] = Blend565(buf[(size_t)y * w + x], color,
                                              (int)(cov * 256.0f));
        }
    }
}

// 径向刻度线：从 r0 到 r1 的一段，宽 width，带抗锯齿
static void PaintTick(uint16_t* buf, int w, int h, int cx, int cy,
                      float ang_deg, float r0, float r1, float width,
                      uint16_t color) {
    const float ca = cosf(ang_deg * kDeg2Rad);
    const float sa = sinf(ang_deg * kDeg2Rad);
    const float half = width * 0.5f;
    const float nx = -sa, ny = ca;  // 法向

    // 包围盒：矩形四个角
    const float ax = ca * r0, ay = sa * r0;
    const float bx = ca * r1, by = sa * r1;
    float minx = fminf(fminf(ax - nx * half, ax + nx * half),
                       fminf(bx - nx * half, bx + nx * half));
    float maxx = fmaxf(fmaxf(ax - nx * half, ax + nx * half),
                       fmaxf(bx - nx * half, bx + nx * half));
    float miny = fminf(fminf(ay - ny * half, ay + ny * half),
                       fminf(by - ny * half, by + ny * half));
    float maxy = fmaxf(fmaxf(ay - ny * half, ay + ny * half),
                       fmaxf(by - ny * half, by + ny * half));

    int x0 = cx + (int)floorf(minx) - 1, x1 = cx + (int)ceilf(maxx) + 1;
    int y0 = cy + (int)floorf(miny) - 1, y1 = cy + (int)ceilf(maxy) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w - 1) x1 = w - 1;
    if (y1 > h - 1) y1 = h - 1;

    for (int y = y0; y <= y1; y++) {
        const float dy = (float)(y - cy);
        for (int x = x0; x <= x1; x++) {
            const float dx = (float)(x - cx);
            const float t = dx * ca + dy * sa;   // 沿半径方向
            if (t < r0 - 0.5f || t > r1 + 0.5f) continue;
            const float p = fabsf(-dx * sa + dy * ca);  // 到中心线的距离
            float cov_w = half + 0.5f - p;
            if (cov_w <= 0.0f) continue;
            float cov_l = fminf(t - r0 + 0.5f, r1 - t + 0.5f);
            if (cov_l <= 0.0f) continue;
            if (cov_w > 1.0f) cov_w = 1.0f;
            if (cov_l > 1.0f) cov_l = 1.0f;
            buf[(size_t)y * w + x] = Blend565(
                buf[(size_t)y * w + x], color, (int)(cov_w * cov_l * 256.0f));
        }
    }
}

// 圆弧带：中心线 radius、半宽 half_w，角度区间 [a0, a1]（度，跨度 < 180）
static void PaintArc(uint16_t* buf, int w, int h, int cx, int cy,
                     float radius, float half_w, float a0, float a1,
                     uint16_t color) {
    if (!(a1 > a0)) return;
    const float ca0 = cosf(a0 * kDeg2Rad), sa0 = sinf(a0 * kDeg2Rad);
    const float ca1 = cosf(a1 * kDeg2Rad), sa1 = sinf(a1 * kDeg2Rad);
    const float r_in = radius - half_w - 1.0f;
    const float r_out = radius + half_w + 1.0f;
    const float r_in2 = r_in * r_in, r_out2 = r_out * r_out;

    // 包围盒：两端内外缘四点 + 扇区跨过的坐标轴极点
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    auto add = [&](float x, float y) {
        if (x < minx) minx = x;
        if (x > maxx) maxx = x;
        if (y < miny) miny = y;
        if (y > maxy) maxy = y;
    };
    add(ca0 * r_out, sa0 * r_out);
    add(ca0 * r_in, sa0 * r_in);
    add(ca1 * r_out, sa1 * r_out);
    add(ca1 * r_in, sa1 * r_in);
    for (int k = 0; k < 4; k++) {
        const float a = k * 90.0f * kDeg2Rad;
        const float c = cosf(a), s = sinf(a);
        if (ca0 * s - sa0 * c < 0.0f) continue;  // sin(a - a0) < 0
        if (ca1 * s - sa1 * c > 0.0f) continue;  // sin(a - a1) > 0
        add(c * r_out, s * r_out);
        break;
    }

    int x0 = cx + (int)floorf(minx) - 1, x1 = cx + (int)ceilf(maxx) + 1;
    int y0 = cy + (int)floorf(miny) - 1, y1 = cy + (int)ceilf(maxy) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w - 1) x1 = w - 1;
    if (y1 > h - 1) y1 = h - 1;

    for (int y = y0; y <= y1; y++) {
        const int dy = y - cy;
        for (int x = x0; x <= x1; x++) {
            const int dx = x - cx;
            const float d2 = (float)(dx * dx + dy * dy);
            if (d2 < r_in2 || d2 > r_out2) continue;
            // 扇区判据：sin(theta-a0) >= 0 且 sin(theta-a1) <= 0
            if (ca0 * dy - sa0 * dx < 0.0f) continue;
            if (ca1 * dy - sa1 * dx > 0.0f) continue;
            const float d = sqrtf(d2);
            float cov = half_w + 0.5f - fabsf(d - radius);
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            buf[(size_t)y * w + x] = Blend565(buf[(size_t)y * w + x], color,
                                              (int)(cov * 256.0f));
        }
    }
}

// 把一行里 [x0, x1] 从静态层拷回画布（越界自动裁剪）
static inline void CopySpan(uint8_t* dst, const uint8_t* src, int w,
                            int x0, int x1) {
    if (x0 < 0) x0 = 0;
    if (x1 > w - 1) x1 = w - 1;
    if (x1 < x0) return;
    memcpy(dst + (size_t)x0 * 2, src + (size_t)x0 * 2, (size_t)(x1 - x0 + 1) * 2);
}

int HudRenderer::ISqrt(int v) {
    if (v <= 0) return 0;
    int x = 0;
    while ((x + 1) * (x + 1) <= v) ++x;
    return x;
}

void HudRenderer::BakeGlowPatches() {
    // 二维高斯核，σ 取规格给定值（5px→1.25 / 7px→1.55 / 9px→2.05）
    auto bake = [](int n, float sigma, uint8_t* dst) {
        const float c = (n - 1) * 0.5f;
        const float inv = 1.0f / (2.0f * sigma * sigma);
        for (int yy = 0; yy < n; yy++) {
            for (int xx = 0; xx < n; xx++) {
                const float dx = xx - c, dy = yy - c;
                const float v = expf(-(dx * dx + dy * dy) * inv);
                int q = (int)(v * 255.0f + 0.5f);
                if (q > 255) q = 255;
                if (q < 0) q = 0;
                dst[yy * n + xx] = (uint8_t)q;
            }
        }
    };
    bake(5, 1.25f, s_glow5);
    bake(7, 1.55f, s_glow7);
    bake(9, 2.05f, s_glow9);
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

bool HudRenderer::Init(lv_obj_t* canvas, uint8_t* canvas_buf, int w, int h) {
    if (canvas == nullptr || canvas_buf == nullptr || w <= 0 || h <= 0) {
        return false;
    }
    if (canvas_ != nullptr) return true;  // 已初始化

    canvas_ = canvas;
    canvas_buf_ = canvas_buf;
    w_ = w;
    h_ = h;
    cx_ = w / 2;
    cy_ = h / 2;

    // 静态层：与画布同尺寸同格式（RGB565，2 字节/像素）
    size_t bytes = (size_t)w * h * 2;
    static_ = (uint8_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (static_ == nullptr) {
        ESP_LOGE(TAG, "static layer alloc failed (%u bytes), keep face mode", (unsigned)bytes);
        canvas_ = nullptr;
        canvas_buf_ = nullptr;
        return false;  // 降级：退回表情脸，不重试
    }

    BakeGlowPatches();
    RenderStaticRing();
    start_us_ = 0;
    ESP_LOGI(TAG, "init ok: canvas %dx%d, static layer %u bytes", w, h, (unsigned)bytes);
    return true;
}

void HudRenderer::Release() {
    if (static_ != nullptr) {
        heap_caps_free(static_);
        static_ = nullptr;
    }
    canvas_ = nullptr;
    canvas_buf_ = nullptr;
}

void HudRenderer::RenderStaticRing() {
    if (static_ == nullptr || canvas_buf_ == nullptr) return;

    memset(static_, 0, (size_t)w_ * h_ * 2);
    uint16_t* buf = (uint16_t*)static_;

    // 第 1 层：四条导引环（最外层两条一样色，93 更暗，70 是点阵区内圈）
    PaintRing(buf, w_, h_, cx_, cy_, 109.5f, 1.4f, kGuideRing);
    PaintRing(buf, w_, h_, cx_, cy_, 94.5f, 1.4f, kGuideRing);
    PaintRing(buf, w_, h_, cx_, cy_, 93.0f, 1.0f, kRing93);
    PaintRing(buf, w_, h_, cx_, cy_, 70.0f, 1.2f, kInnerRing);

    // 外刻度：180 根，每 2° 一根；亮暗交替，每 15 根加长
    // 全部等长纯白是规格点名的典型画错，别简化。
    for (int i = 0; i < 180; i++) {
        const float ang = i * 2.0f;
        if (i % 15 == 0) {
            PaintTick(buf, w_, h_, cx_, cy_, ang, 97.0f, 109.0f, 2.0f, kTickBright);
        } else {
            PaintTick(buf, w_, h_, cx_, cy_, ang, 101.0f, 108.0f, 1.5f,
                      (i & 1) ? kTickDim : kTickBright);
        }
    }

    // 内刻度：120 根，每 3° 一根，比外刻度更暗更短
    for (int i = 0; i < 120; i++) {
        PaintTick(buf, w_, h_, cx_, cy_, i * 3.0f, 88.5f, 94.0f, 1.1f, kTickInner);
    }

    // 第 2 层：8 段弧槽（静态）。动态层只覆盖填充部分，未填充部分由它显形。
    for (int s = 0; s < kArcSegments; s++) {
        const float a0 = kArcStartDeg + s * kArcSegDeg;
        PaintArc(buf, w_, h_, cx_, cy_, (float)kRArc, kArcHalfW,
                 a0, a0 + kArcSpanDeg, kArcGroove);
    }

    // 首帧直接可见（此后每帧只恢复脏区）
    memcpy(canvas_buf_, static_, (size_t)w_ * h_ * 2);
    lv_obj_invalidate(canvas_);
}

void HudRenderer::BlitStaticAndClearDirty() {
    if (static_ == nullptr || canvas_buf_ == nullptr) return;

    // 动态图元只出现在两个环带内：
    //   A. 点阵 + 涟漪：半径 <= 70。静态层此处纯黑，直接清黑；
    //      但 R=70 的内圈导引环必须保留 → [68,71] 环带从静态层恢复。
    //   B. 弧带 [84,90]：静态层有弧槽，必须从静态层恢复，不能清黑。
    const size_t row_bytes = (size_t)w_ * 2;
    const int kClearR = 68;
    const int kRingIn = 68, kRingOut = 71;
    const int kArcIn = 84, kArcOut = 90;

    for (int y = 0; y < h_; y++) {
        const int dy = y - cy_;
        if (dy < -kArcOut || dy > kArcOut) continue;

        uint8_t* dst = canvas_buf_ + (size_t)y * row_bytes;
        const uint8_t* src = static_ + (size_t)y * row_bytes;

        // A1. 内圆清黑
        if (dy >= -kClearR && dy <= kClearR) {
            const int dx = ISqrt(kClearR * kClearR - dy * dy);
            int x0 = cx_ - dx, x1 = cx_ + dx;
            if (x0 < 0) x0 = 0;
            if (x1 > w_ - 1) x1 = w_ - 1;
            if (x1 >= x0) memset(dst + (size_t)x0 * 2, 0, (size_t)(x1 - x0 + 1) * 2);
        }

        // A2/B. 环带恢复：内径以内不动，内径到外径之间整段从静态层拷回
        const int bands[2][2] = {{kRingIn, kRingOut}, {kArcIn, kArcOut}};
        for (int b = 0; b < 2; b++) {
            const int r_in = bands[b][0], r_out = bands[b][1];
            if (dy < -r_out || dy > r_out) continue;
            const int d_out = ISqrt(r_out * r_out - dy * dy);
            if (dy < -r_in || dy > r_in) {
                // 该行完全在环带内，是一个整段
                CopySpan(dst, src, w_, cx_ - d_out, cx_ + d_out);
            } else {
                const int d_in = ISqrt(r_in * r_in - dy * dy);
                // 向里多拷 1px：宁可多拷也不能漏（漏了就会留下上一帧的残影）
                CopySpan(dst, src, w_, cx_ - d_out, cx_ - d_in + 1);
                CopySpan(dst, src, w_, cx_ + d_in - 1, cx_ + d_out);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// 动态层
// ---------------------------------------------------------------------------

void HudRenderer::DrawArcs(float t) {
    if (canvas_buf_ == nullptr) return;
    uint16_t* buf = (uint16_t*)canvas_buf_;

    // 每段独立呼吸：prog_i = 0.28 + 0.68 * (0.5 + 0.5*sin(t*0.9 + i*0.9))
    // 周期约 7 秒，28%~96% 之间摆动。这是"仪表盘呼吸"，不是示波器。
    for (int i = 0; i < kArcSegments; i++) {
        const float prog = 0.28f + 0.68f *
                           (0.5f + 0.5f * sinf(t * 0.9f + i * 0.9f));
        const float a0 = kArcStartDeg + i * kArcSegDeg;
        PaintArc(buf, w_, h_, cx_, cy_, (float)kRArc, kArcHalfW,
                 a0, a0 + kArcSpanDeg * prog, kPalette[i]);
    }
}

void HudRenderer::DrawDots(float t, float env) {
    if (canvas_buf_ == nullptr) return;
    uint16_t* buf = (uint16_t*)canvas_buf_;
    const float base = 0.30f + 0.62f * env;  // 包络决定基础亮度

    for (int i = 0; i < kDotCount; i++) {
        const DotSpec& d = kDotTable[i];
        const float b = d.b * (1.0f / 255.0f);
        const float sz = 0.7f + d.s * (0.65f / 255.0f);

        // 半径随包络外扩（最多 +55%，实机观感比规格的 +30% 更"跳"），
        // 但绝不越过 kDotMaxRadius
        float r = d.r4 * 0.25f *
                  (1.0f + 0.55f * env * (0.6f + 0.4f * sinf(t * 3.0f + b * 6.0f)));
        if (r > kDotMaxRadius) r = kDotMaxRadius;
        // 缓慢公转：约 63 秒一圈，不是快速旋转
        const float th = d.theta10 * 0.1f + 0.10f * t * (0.4f + b);
        const float tw = 0.55f + 0.45f * sinf(t * 4.0f + b * 9.0f);
        const float k = base * (0.55f + 0.45f * tw) * sz;

        const int px = cx_ + (int)lroundf(r * cosf(th * kDeg2Rad));
        const int py = cy_ + (int)lroundf(r * sinf(th * kDeg2Rad));

        // 贴片档位：高包络 + 大点时用 9x9，其余按尺寸分档
        int n;
        const uint8_t* patch;
        if (env > 0.6f && sz > 1.1f) {
            n = 9; patch = s_glow9;
        } else if (sz > 0.9f) {
            n = 7; patch = s_glow7;
        } else {
            n = 5; patch = s_glow5;
        }

        const int c = n / 2;
        const int kk = (int)(k * 255.0f);
        if (kk <= 0) continue;
        for (int yy = 0; yy < n; yy++) {
            const int y = py + yy - c;
            if (y < 0 || y >= h_) continue;
            for (int xx = 0; xx < n; xx++) {
                const int x = px + xx - c;
                if (x < 0 || x >= w_) continue;
                const int wgt = patch[yy * n + xx];
                if (wgt <= 0) continue;
                const int add = (wgt * kk) >> 8;
                if (add <= 0) continue;
                uint16_t* p = &buf[(size_t)y * w_ + x];
                *p = Add565(*p, kPalette[d.color & 7], add);
            }
        }
    }
}

void HudRenderer::DrawRipple(float t, float env) {
    // 音节涟漪：env>0.35 才出现，一圈很暗的点，半径从 31.5 荡到 70
    if (env <= 0.35f || canvas_buf_ == nullptr) return;
    float u = t * 1.7f;
    u -= floorf(u);
    const float r = 70.0f * (0.45f + 0.55f * u);
    const int k = (int)(env * 255.0f);
    if (k <= 0) return;

    uint16_t* buf = (uint16_t*)canvas_buf_;
    const float step = 2.0f * (float)M_PI / 220.0f;
    const float dc = cosf(step), ds = sinf(step);
    float c = 1.0f, s = 0.0f;
    for (int i = 0; i < 220; i++) {
        const int x = cx_ + (int)lroundf(r * c);
        const int y = cy_ + (int)lroundf(r * s);
        if ((unsigned)x < (unsigned)w_ && (unsigned)y < (unsigned)h_) {
            uint16_t* p = &buf[(size_t)y * w_ + x];
            *p = Add565(*p, kRipple, k);
        }
        const float nc = c * dc - s * ds;
        const float ns = s * dc + c * ds;
        c = nc;
        s = ns;
    }
}

// ---------------------------------------------------------------------------
// 调试
// ---------------------------------------------------------------------------

#ifdef CONFIG_STACKCHAN_DEBUG_FRAME_DUMP
static const char kB64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void HudRenderer::DumpFrame() {
    if (canvas_buf_ == nullptr) return;

    // 4x4 平均降采样到 80x60。
    //
    // 整帧一次写出会被日志插进中间（stdout 按 1KB 分段写，其它任务在两次
    // write 之间插入日志），导致主机侧校验失败。这里改成固定大小的小块，
    // 每块自带序号/总块数/长度/XOR：被插坏的那块直接丢弃，其余块照样能
    // 拼起来，必要时等下一次转储补齐。
    const int kDown = 4;
    const int dw = w_ / kDown, dh = h_ / kDown;
    // 8 字节头：画布宽高 + 降采样后宽高
    const uint32_t len = 8 + (uint32_t)(dw * dh * 2);
    static uint8_t* payload = nullptr;
    if (payload == nullptr) {
        payload = (uint8_t*)heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
        if (payload == nullptr) return;
    }

    payload[0] = (uint8_t)(w_ & 0xFF);
    payload[1] = (uint8_t)(w_ >> 8);
    payload[2] = (uint8_t)(h_ & 0xFF);
    payload[3] = (uint8_t)(h_ >> 8);
    payload[4] = (uint8_t)(dw & 0xFF);
    payload[5] = (uint8_t)(dw >> 8);
    payload[6] = (uint8_t)(dh & 0xFF);
    payload[7] = (uint8_t)(dh >> 8);

    const uint16_t* src = (const uint16_t*)canvas_buf_;
    uint32_t o = 8;
    for (int y = 0; y < dh; y++) {
        for (int x = 0; x < dw; x++) {
            int r = 0, g = 0, b = 0;
            for (int dy = 0; dy < kDown; dy++) {
                for (int dx = 0; dx < kDown; dx++) {
                    uint16_t p = src[(size_t)(y * kDown + dy) * w_ + (x * kDown + dx)];
                    r += (p >> 11) & 0x1F;
                    g += (p >> 5) & 0x3F;
                    b += p & 0x1F;
                }
            }
            const int n = kDown * kDown;
            uint16_t q = (uint16_t)(((r / n) << 11) | ((g / n) << 5) | (b / n));
            payload[o++] = (uint8_t)(q & 0xFF);
            payload[o++] = (uint8_t)(q >> 8);
        }
    }

    // ---- 分块格式（全 ASCII，见下）----
    //
    // 不能用原始二进制写 stdout：工程开了 CONFIG_NEWLIB_STDOUT_LINE_ENDING_CRLF，
    // newlib 会把每个 0x0A 扩写成 0x0D 0x0A。实测两块稳定损坏：
    // 一块的数据里含 0x0A，另一块的序号本身就是 10 = 0x0A。
    // 所以整块先 base64 编码，头部字段用十六进制，保证流里不出现 0x0A/0x0D。
    //
    // 块格式：'H''3' | seq(2 hex) | total(2 hex) | n(4 hex) | base64(n 字节) | xor(2 hex)
    // 各块的 base64 解码后按 seq 拼接即为 [u16 w | u16 h | RGB565 像素...]。
    // 每块必须一次 fwrite 写出（小于 1KB 时不会被分段），否则日志会插进块中间。
    static uint8_t* txbuf = nullptr;
    const uint32_t kRaw = 384;               // 每块原始字节数 → 512 个 base64 字符
    const uint32_t kTxMax = 10 + 512 + 2;    // 头部 10 + base64 + xor 2
    if (txbuf == nullptr) {
        txbuf = (uint8_t*)heap_caps_malloc(kTxMax, MALLOC_CAP_SPIRAM);
        if (txbuf == nullptr) return;
    }
    char* tx = (char*)txbuf;

    auto hex2 = [](char* p, uint32_t v) {
        static const char* kHex = "0123456789abcdef";
        p[0] = kHex[(v >> 4) & 0xF];
        p[1] = kHex[v & 0xF];
    };

    const uint32_t total = (len + kRaw - 1) / kRaw;
    // 直接写串口：不能用 ESP_LOGI（会插入时间戳并转义）。
    esp_log_level_set("*", ESP_LOG_NONE);
    for (uint32_t seq = 0; seq < total; seq++) {
        const uint32_t off = seq * kRaw;
        uint32_t n = len - off;
        if (n > kRaw) n = kRaw;

        tx[0] = 'H';
        tx[1] = '3';
        hex2(tx + 2, seq);
        hex2(tx + 4, total);
        hex2(tx + 6, (n >> 8) & 0xFF);
        hex2(tx + 8, n & 0xFF);

        char* out = tx + 10;
        uint8_t x = (uint8_t)(seq ^ total ^ (n & 0xFF) ^ ((n >> 8) & 0xFF));
        uint32_t i = 0;
        while (i + 2 < n) {
            const uint32_t v = ((uint32_t)payload[off + i] << 16) |
                               ((uint32_t)payload[off + i + 1] << 8) |
                               payload[off + i + 2];
            x ^= payload[off + i] ^ payload[off + i + 1] ^ payload[off + i + 2];
            *out++ = kB64[(v >> 18) & 63];
            *out++ = kB64[(v >> 12) & 63];
            *out++ = kB64[(v >> 6) & 63];
            *out++ = kB64[v & 63];
            i += 3;
        }
        if (i < n) {
            uint32_t v = (uint32_t)payload[off + i] << 16;
            x ^= payload[off + i];
            if (i + 1 < n) {
                v |= (uint32_t)payload[off + i + 1] << 8;
                x ^= payload[off + i + 1];
            }
            *out++ = kB64[(v >> 18) & 63];
            *out++ = kB64[(v >> 12) & 63];
            *out++ = (i + 1 < n) ? kB64[(v >> 6) & 63] : '=';
            *out++ = '=';
        }
        hex2(out, x);
        out += 2;

        fwrite(tx, 1, (size_t)(out - tx), stdout);
        fflush(stdout);
    }
    esp_log_level_set("*", ESP_LOG_INFO);
}
#endif

#ifdef CONFIG_STACKCHAN_DEBUG_ASCII_DUMP
void HudRenderer::DebugArcProfile() {
    if (canvas_buf_ == nullptr) return;
    // 只统计"亮于心"的像素：弧槽 #1C222C 亮度低，不会被计入。
    // 弧槽有抗锯齿边缘，用颜色相等判断会误伤，这里用通道阈值。
    int bins[36] = {0};
    const int r_in = kRArc - (int)kArcHalfW - 1;
    const int r_out = kRArc + (int)kArcHalfW + 1;
    for (int y = cy_ - r_out; y <= cy_ + r_out; y++) {
        if (y < 0 || y >= h_) continue;
        for (int x = cx_ - r_out; x <= cx_ + r_out; x++) {
            if (x < 0 || x >= w_) continue;
            const int dx = x - cx_, dy = y - cy_;
            const int d2 = dx * dx + dy * dy;
            if (d2 < r_in * r_in || d2 > r_out * r_out) continue;
            const uint16_t p = ((uint16_t*)canvas_buf_)[(size_t)y * w_ + x];
            if (((p >> 11) & 0x1F) <= 6 && ((p >> 5) & 0x3F) <= 12 &&
                (p & 0x1F) <= 6) {
                continue;
            }
            const float ang = atan2f((float)dy, (float)dx) * 180.0f / (float)M_PI;
            int b = (int)((ang + 360.0f) / 10.0f) % 36;
            bins[b]++;
        }
    }
    char line[128];
    int n = 0;
    for (int i = 0; i < 36 && n < 110; i++) {
        line[n++] = (bins[i] > 0) ? (char)('0' + (bins[i] > 9 ? 9 : bins[i])) : '.';
    }
    line[n] = '\0';
    ESP_LOGI(TAG, "arc profile (-180..180, 10deg/bin): %s", line);
}
#endif

// ---------------------------------------------------------------------------
// 每帧
// ---------------------------------------------------------------------------

void HudRenderer::SetPaused(bool paused) {
    if (paused) {
        if (paused_us_ == 0) paused_us_ = esp_timer_get_time();
        return;
    }
    if (paused_us_ != 0) {
        // 暂停期间没有 Tick，动画时间 t 不能把这段算进去，否则唤醒瞬间
        // 弧与点会跳到"时间已经过去"的位置。把暂停时长加进起点即可。
        if (start_us_ != 0) start_us_ += esp_timer_get_time() - paused_us_;
        paused_us_ = 0;
    }
}

void HudRenderer::Tick(float env) {
    if (!Ready()) return;

    // 静音时 env 停在 0.06 附近：归零会让点阵彻底死掉（规格第 4 节）。
    // attack 快、release 慢：起音立刻跟上，停止后缓慢回落。
    float target = env;
    if (target < 0.06f) target = 0.06f;
    if (target > 1.0f) target = 1.0f;
    env_ += (target - env_) * (target > env_ ? 0.35f : 0.08f);
    tick_++;

    const int64_t now = esp_timer_get_time();
    if (start_us_ == 0) start_us_ = now;
    const float t = (float)(now - start_us_) * 1e-6f;

    int64_t t0 = esp_timer_get_time();

    BlitStaticAndClearDirty();
    DrawArcs(t);
    DrawDots(t, env_);
    DrawRipple(t, env_);

    // 关键：这些图元是直接写进画布缓冲的，LVGL 并不知道内容变了。
    // 必须主动失效一次，否则屏幕永远停在初始化时渲染的那一帧
    // （表现为只看得见静态刻度环，弧与点阵完全不出现）。
    // 只失效动态区所在的方形（弧带外缘 90），避免整屏重推。
    {
        const int r = 91;
        lv_area_t inv = { cx_ - r, cy_ - r, cx_ + r, cy_ + r };
        lv_obj_invalidate_area(canvas_, &inv);
    }

#ifdef CONFIG_STACKCHAN_DEBUG_FRAME_DUMP
    // 每 150 帧（7.5 秒）转储一帧；转储会阻塞显示线程数秒，仅用于调试
    if (tick_ % 150 == 0) DumpFrame();
#endif

    const int64_t cost_us = esp_timer_get_time() - t0;
    // 每 20 帧（1 秒）输出一次耗时，避免刷屏
    if (tick_ % 20 == 0) {
        ESP_LOGI(TAG, "frame %u: %d us (env=%.2f)", (unsigned)tick_, (int)cost_us, env_);
    }
}

}  // namespace stackchan_hud
