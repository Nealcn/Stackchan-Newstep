#include "hud_renderer.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>

#include <cmath>
#include <cstring>

namespace stackchan_hud {

static const char* TAG = "Hud";

// 几何（画布 320x240，中心 160,120）
static constexpr int kRInner = 70;    // 内圆（点阵区）半径
static constexpr int kRArc = 87;      // 进度弧带中心半径
static constexpr int kRArcHalf = 7;    // 弧带半宽 -> 80..94
static constexpr int kRGuide = 98;     // 导引环半径
static constexpr int kRTickOut = 110;  // 刻度带外缘
static constexpr int kRTickIn = 102;   // 刻度带内缘
static constexpr int kArcSegments = 8; // 进度弧分段数
static constexpr int kDotCount = 78;    // 中心点阵点数

// 固定相位 Bayer 4x4 抖动表（用于打散 RGB565 暗部色带）。
// 相位由坐标决定而非随机，否则每帧变化会产生闪烁。
static const uint8_t kBayer4[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};

// 调色板（RGB565）：青 -> 蓝绿 -> 白 -> 琥珀
struct Rgb565 { uint16_t v; };
static const Rgb565 kPalette[8] = {
    {0x07E0},  // 青
    {0x07FF},  // 天蓝
    {0xFFFF},  // 白
    {0xFD20},  // 琥珀
    {0x07D0},  // 蓝绿
    {0xBDF7},  // 淡青
    {0xFFE0},  // 黄
    {0x4A69},  // 暗青
};

// 点阵参数：r 归一化(0..255) / theta(0.1 度) / 调色板索引
struct DotSpec {
    uint8_t r;
    uint16_t theta;
    uint8_t color;
};

#include "dottable.inc"

// 三档高斯辉光贴片（预烘到内部 RAM 常量表，共 25+49+81 = 155 字节）
static int8_t s_glow5[25];
static int8_t s_glow7[49];
static int8_t s_glow9[81];

int HudRenderer::ISqrt(int v) {
    if (v <= 0) return 0;
    int x = 0;
    while ((x + 1) * (x + 1) <= v) ++x;
    return x;
}

void HudRenderer::BakeGlowPatches() {
    // 一维高斯核：中心权重最高，向外衰减
    auto bake = [](int n, int8_t* dst) {
        const double sigma = n / 4.0;
        const int c = n / 2;
        double max_w = 0.0;
        double w[9];
        for (int i = 0; i < n; i++) {
            double d = i - c;
            w[i] = exp(-(d * d) / (2.0 * sigma * sigma));
            if (w[i] > max_w) max_w = w[i];
        }
        for (int i = 0; i < n; i++) {
            int v = (int)(w[i] / max_w * 255.0 + 0.5);
            if (v > 255) v = 255;
            dst[i] = (int8_t)v;
        }
    };
    bake(5, s_glow5);
    bake(7, s_glow7);
    bake(9, s_glow9);
}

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

    // 1) 静态层清黑
    memset(static_, 0, (size_t)w_ * h_ * 2);

    // 2) 借画布画一次环，再从画布缓冲回收 —— 复用 LVGL 的圆弧/直线绘制，
    //    避免自己实现光栅化
    memcpy(canvas_buf_, static_, (size_t)w_ * h_ * 2);

    lv_layer_t layer;
    lv_canvas_init_layer(canvas_, &layer);

    const lv_color_t dim = lv_color_make(0x30, 0x38, 0x48);
    const lv_color_t tick = lv_color_make(0x50, 0x64, 0x82);

    // 导引环（细圆）
    {
        lv_draw_arc_dsc_t d;
        lv_draw_arc_dsc_init(&d);
        d.color = dim;
        d.opa = LV_OPA_COVER;
        d.width = 1;
        d.center.x = cx_;
        d.center.y = cy_;
        d.radius = kRGuide;
        d.start_angle = 0;
        d.end_angle = 360;
        lv_draw_arc(&layer, &d);
    }

    // 刻度带：60 根，每 6 根加长一根
    {
        lv_draw_line_dsc_t d;
        lv_draw_line_dsc_init(&d);
        d.color = tick;
        d.opa = LV_OPA_COVER;
        d.width = 1;
        for (int i = 0; i < 60; i++) {
            double ang = i * 6.0 * M_PI / 180.0;
            double ca = cos(ang), sa = sin(ang);
            int r_out = kRTickOut;
            int r_in = (i % 6 == 0) ? kRTickIn - 4 : kRTickIn;
            d.p1.x = (float)(cx_ + ca * r_in);
            d.p1.y = (float)(cy_ + sa * r_in);
            d.p2.x = (float)(cx_ + ca * r_out);
            d.p2.y = (float)(cy_ + sa * r_out);
            lv_draw_line(&layer, &d);
        }
    }

    // 弧的"轨道"：8 段的未填充部分也要可见，否则安静时看起来只有一圈刻度。
    // 轨道画进静态层，每帧由脏区恢复带回来，不需要重复绘制。
    {
        const float seg_span = 360.0f / kArcSegments;
        const float gap_deg = 6.0f;
        lv_color_t track = lv_color_make(0x1E, 0x28, 0x34);
        for (int s = 0; s < kArcSegments; s++) {
            lv_draw_arc_dsc_t d;
            lv_draw_arc_dsc_init(&d);
            d.color = track;
            d.opa = LV_OPA_COVER;
            d.width = kRArcHalf * 2;
            d.center.x = cx_;
            d.center.y = cy_;
            d.radius = kRArc;
            // 与动态弧同一角度约定：12 点方向起，顺时针，段间留缺口
            d.start_angle = (int16_t)(-90.0f + s * seg_span + gap_deg * 0.5f);
            d.end_angle = (int16_t)(-90.0f + (s + 1) * seg_span - gap_deg * 0.5f);
            d.rounded = 1;
            lv_draw_arc(&layer, &d);
        }
    }

    lv_canvas_finish_layer(canvas_, &layer);

    // 3) 回收画布缓冲里的静态层内容
    memcpy(static_, canvas_buf_, (size_t)w_ * h_ * 2);
}

void HudRenderer::BlitStaticAndClearDirty() {
    if (static_ == nullptr || canvas_buf_ == nullptr) return;

    // 动态图元只出现在内圆（点阵）与弧带（进度弧）内。
    // 内圆在静态层是纯黑，直接涂黑即可；
    // 弧带在静态层有"轨道"，必须从静态层恢复而不是涂黑，
    // 否则每帧都会把轨道擦掉。
    const size_t row_bytes = (size_t)w_ * 2;
    const int r_in_arc = kRArc - kRArcHalf;   // 80
    const int r_out_arc = kRArc + kRArcHalf;  // 94

    for (int y = 0; y < h_; y++) {
        int dy = y - cy_;
        if (dy < -r_out_arc || dy > r_out_arc) continue;  // 该行完全不在脏区

        uint8_t* dst = canvas_buf_ + (size_t)y * row_bytes;
        const uint8_t* src = static_ + (size_t)y * row_bytes;

        // 脏区一：内圆（点阵区）—— 静态层此处为黑
        if (dy >= -kRInner && dy <= kRInner) {
            int dx = ISqrt(kRInner * kRInner - dy * dy);
            int x0 = cx_ - dx;
            int x1 = cx_ + dx;
            if (x0 < 0) x0 = 0;
            if (x1 > w_ - 1) x1 = w_ - 1;
            if (x1 >= x0) {
                memset(dst + (size_t)x0 * 2, 0, (size_t)(x1 - x0 + 1) * 2);
            }
        }

        // 脏区二：弧带（外圆减内圆）—— 从静态层恢复，带回轨道
        {
            int dx_out = ISqrt(r_out_arc * r_out_arc - dy * dy);
            int dx_in = 0;
            if (dy >= -r_in_arc && dy <= r_in_arc) {
                dx_in = ISqrt(r_in_arc * r_in_arc - dy * dy);
            }
            // 左段
            int lx0 = cx_ - dx_out;
            int lx1 = cx_ - dx_in;
            if (lx0 < 0) lx0 = 0;
            if (lx1 > w_ - 1) lx1 = w_ - 1;
            if (lx1 >= lx0) {
                memcpy(dst + (size_t)lx0 * 2, src + (size_t)lx0 * 2, (size_t)(lx1 - lx0 + 1) * 2);
            }
            // 右段
            int rx0 = cx_ + dx_in;
            int rx1 = cx_ + dx_out;
            if (rx0 < 0) rx0 = 0;
            if (rx1 > w_ - 1) rx1 = w_ - 1;
            if (rx1 >= rx0) {
                memcpy(dst + (size_t)rx0 * 2, src + (size_t)rx0 * 2, (size_t)(rx1 - rx0 + 1) * 2);
            }
        }
    }
}

// RGB565 加法混合（注意 565 的位宽：R5 G6 B5）
static inline uint16_t Add565(uint16_t dst, uint16_t src, int k) {
    int r = ((dst >> 11) & 0x1F) + (((src >> 11) & 0x1F) * k >> 8);
    int g = ((dst >> 5) & 0x3F) + (((src >> 5) & 0x3F) * k >> 8);
    int b = (dst & 0x1F) + (((src & 0x1F) * k) >> 8);
    if (r > 31) r = 31;
    if (g > 63) g = 63;
    if (b > 31) b = 31;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

void HudRenderer::DrawDots(float env) {
    if (canvas_buf_ == nullptr) return;

    // 点阵慢转：每帧转 0.35 度
    float rot = (float)(tick_ % 1030) * 0.35f;
    // 包络越大点越靠外、越亮。外扩上限必须留在内圆以内，
    // 否则点阵会侵入弧带，与进度弧叠在一起糊成一片。
    // 基准亮度不能太低：0.25 时在实机屏幕上几乎看不见，实测后提到 0.45。
    float spread = 1.0f + env * 0.12f;
    float bright = 0.45f + env * 0.55f;

    // 贴片档位：包络越大用越大的核
    int level = (env < 0.30f) ? 0 : ((env < 0.60f) ? 1 : 2);
    const int8_t* patch = (level == 0) ? s_glow5 : ((level == 1) ? s_glow7 : s_glow9);
    int n = (level == 0) ? 5 : ((level == 1) ? 7 : 9);

    for (int i = 0; i < kDotCount; i++) {
        const DotSpec& d = kDotTable[i];
        float rr = ((float)d.r / 255.0f) * kRInner * spread;
        float th = ((float)d.theta / 10.0f + rot) * M_PI / 180.0f;
        int px = cx_ + (int)(rr * cos(th));
        int py = cy_ + (int)(rr * sin(th));

        uint16_t color = kPalette[d.color & 0x07].v;
        int c = n / 2;

        for (int yy = 0; yy < n; yy++) {
            int dy = yy - c;
            for (int xx = 0; xx < n; xx++) {
                int dx = xx - c;
                int x = px + dx;
                int y = py + dy;
                if (x < 0 || x >= w_ || y < 0 || y >= h_) continue;
                int w = patch[yy * n + xx];
                if (w <= 0) continue;
                int k = (int)(w * bright);
                // 固定相位抖动：量化前加一个坐标相关的偏移，打散暗部色带
                int dd = kBayer4[((y & 3) << 2) | (x & 3)] - 8;
                k += (int)(dd * bright * 0.25f);
                if (k < 0) k = 0;
                if (k > 255) k = 255;
                uint16_t* px = &((uint16_t*)canvas_buf_)[(size_t)y * w_ + x];
                *px = Add565(*px, color, k);
            }
        }
    }
}

// 直接写一个不透明像素（RGB565）。
// 用 16 位整写而非两次字节写：PSRAM 上字节写是读改写，慢一倍以上。
static inline void PutPixel(uint8_t* fb, int w, int h, int x, int y, uint16_t c) {
    if ((unsigned)x >= (unsigned)w || (unsigned)y >= (unsigned)h) return;
    ((uint16_t*)fb)[(size_t)y * w + x] = c;
}

void HudRenderer::DrawArcs(float env) {
    if (canvas_buf_ == nullptr) return;

    // 8 段弧：包络越大推进越多。每段占 45 度，段间留 6 度缺口。
    //
    // 不用 lv_draw_arc：宽度 14 的圆弧经 LVGL 图层混合后单帧要 ~30ms，
    // 远超预算。这里按角度步进画径向线段（内缘到外缘），是纯整数像素写入。
    const float advance = env * kArcSegments;
    const float seg_span = 360.0f / kArcSegments;
    const float gap_deg = 6.0f;
    const int r_in = kRArc - kRArcHalf;
    const int r_out = kRArc + kRArcHalf;

    for (int s = 0; s < kArcSegments; s++) {
        float filled = advance - s;
        if (filled <= 0.0f) break;
        if (filled > 1.0f) filled = 1.0f;

        // 从 12 点方向顺时针展开。屏幕坐标 y 向下，12 点对应 -90 度，
        // 角度增大即为顺时针。
        float start = -90.0f + s * seg_span + gap_deg * 0.5f;
        float span = (seg_span - gap_deg) * filled;
        uint16_t color = kPalette[s & 0x07].v;

        // 按半径逐圈绘制：每个半径上取"弧长 ≈ 1px"的角度步长，
        // 使每个像素只被写一次（径向填充会让相邻角度步重复覆盖同一批像素）。
        // 角度推进用增量旋转（每像素 4 乘 2 加），不用 sinf/cosf ——
        // 逐像素三角函数在 ESP32-S3 上会让单帧从 2ms 涨到 15ms。
        for (int r = r_in; r <= r_out; r++) {
            const float step_deg = 57.2958f / (float)r;   // 1px 弧长对应的角度
            const float step_rad = step_deg * (float)M_PI / 180.0f;
            const float dc = cosf(step_rad);
            const float ds = sinf(step_rad);
            float ca = cosf(start * (float)M_PI / 180.0f);
            float sa = sinf(start * (float)M_PI / 180.0f);
            const int steps = (int)(span / step_deg);
            for (int i = 0; i <= steps; i++) {
                PutPixel(canvas_buf_, w_, h_,
                         cx_ + (int)(r * ca), cy_ + (int)(r * sa), color);
                // 顺时针：角度增大 -> 旋转 +(step)
                float nca = ca * dc - sa * ds;
                float nsa = sa * dc + ca * ds;
                ca = nca;
                sa = nsa;
            }
        }
    }
}

#ifdef CONFIG_STACKCHAN_DEBUG_ASCII_DUMP
void HudRenderer::DebugArcProfile() {
    if (canvas_buf_ == nullptr) return;
    int bins[36] = {0};
    for (int y = cy_ - kRArc - kRArcHalf; y <= cy_ + kRArc + kRArcHalf; y++) {
        for (int x = cx_ - kRArc - kRArcHalf; x <= cx_ + kRArc + kRArcHalf; x++) {
            if (x < 0 || x >= w_ || y < 0 || y >= h_) continue;
            int dx = x - cx_, dy = y - cy_;
            int d2 = dx * dx + dy * dy;
            int ri = kRArc - kRArcHalf, ro = kRArc + kRArcHalf;
            if (d2 < ri * ri || d2 > ro * ro) continue;
            uint16_t p = ((uint16_t*)canvas_buf_)[(size_t)y * w_ + x];
            if (p == 0) continue;
            // atan2 用查表替代：这里只在调试路径运行，直接调用可接受
            float ang = atan2f((float)dy, (float)dx) * 180.0f / (float)M_PI;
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

void HudRenderer::Tick(float env) {
    if (!Ready()) return;

    // attack 快、release 慢：起音立刻跟上，停止后缓慢回落
    float target = env;
    if (target < 0.0f) target = 0.0f;
    if (target > 1.0f) target = 1.0f;
    env_ += (target - env_) * (target > env_ ? 0.35f : 0.08f);
    tick_++;

    int64_t t0 = esp_timer_get_time();

    BlitStaticAndClearDirty();
    DrawArcs(env_);
    DrawDots(env_);

    // 关键：这些图元是直接写进画布缓冲的，LVGL 并不知道内容变了。
    // 必须主动失效一次，否则屏幕永远停在初始化时渲染的那一帧
    // （表现为只看得见静态刻度环，弧与点阵完全不出现）。
    // 只失效动态区所在的方形，避免整屏重推。
    {
        const int r = kRArc + kRArcHalf;
        lv_area_t inv = { cx_ - r, cy_ - r, cx_ + r, cy_ + r };
        lv_obj_invalidate_area(canvas_, &inv);
    }

    int64_t cost_us = esp_timer_get_time() - t0;
    // 每 20 帧（1 秒）输出一次耗时，避免刷屏
    if (tick_ % 20 == 0) {
        ESP_LOGI(TAG, "frame %u: %d us (env=%.2f)", (unsigned)tick_, (int)cost_us, env_);
    }
}

}  // namespace stackchan_hud
