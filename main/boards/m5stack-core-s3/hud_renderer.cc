#include "hud_renderer.h"

#include <esp_heap_caps.h>
#include <esp_log.h>

#include <cmath>
#include <cstring>

namespace stackchan_hud {

static const char* TAG = "Hud";

// 几何（画布 320x240，中心 160,120）
static constexpr int kRInner = 70;   // 内圆（点阵区）半径
static constexpr int kRArc = 87;     // 进度弧带中心半径
static constexpr int kRArcHalf = 7;   // 弧带半宽 -> 80..94
static constexpr int kRGuide = 98;    // 导引环半径
static constexpr int kRTickOut = 110; // 刻度带外缘
static constexpr int kRTickIn = 102;  // 刻度带内缘

std::atomic<float>& EnvelopeRef() {
    static std::atomic<float> env{0.0f};
    return env;
}

int HudRenderer::ISqrt(int v) {
    if (v <= 0) return 0;
    int x = 0;
    while ((x + 1) * (x + 1) <= v) ++x;
    return x;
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

    lv_canvas_finish_layer(canvas_, &layer);

    // 3) 回收画布缓冲里的静态层内容
    memcpy(static_, canvas_buf_, (size_t)w_ * h_ * 2);
}

void HudRenderer::BlitStaticAndClearDirty() {
    if (static_ == nullptr || canvas_buf_ == nullptr) return;

    const size_t row_bytes = (size_t)w_ * 2;
    const int r_in_arc = kRArc - kRArcHalf;   // 80
    const int r_out_arc = kRArc + kRArcHalf;  // 94

    for (int y = 0; y < h_; y++) {
        uint8_t* dst = canvas_buf_ + (size_t)y * row_bytes;
        const uint8_t* src = static_ + (size_t)y * row_bytes;
        // 整行从静态层搬入
        memcpy(dst, src, row_bytes);

        int dy = y - cy_;

        // 脏区一：内圆（点阵区）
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

        // 脏区二：弧带（外圆减内圆）
        if (dy >= -r_out_arc && dy <= r_out_arc) {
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
            if (lx1 >= lx0) memset(dst + (size_t)lx0 * 2, 0, (size_t)(lx1 - lx0 + 1) * 2);
            // 右段
            int rx0 = cx_ + dx_in;
            int rx1 = cx_ + dx_out;
            if (rx0 < 0) rx0 = 0;
            if (rx1 > w_ - 1) rx1 = w_ - 1;
            if (rx1 >= rx0) memset(dst + (size_t)rx0 * 2, 0, (size_t)(rx1 - rx0 + 1) * 2);
        }
    }
}

void HudRenderer::DrawDynamic(float env) {
    // 阶段 2/3 填充：8 段进度弧 + 中心辉光点阵。
    // 当前阶段（静态层）不绘制任何动态图元。
    (void)env;
}

void HudRenderer::Tick(float env) {
    if (!Ready()) return;

    // attack 快、release 慢：起音立刻跟上，停止后缓慢回落
    float target = env;
    if (target < 0.0f) target = 0.0f;
    if (target > 1.0f) target = 1.0f;
    env_ += (target - env_) * (target > env_ ? 0.35f : 0.08f);

    BlitStaticAndClearDirty();
    DrawDynamic(env_);
}

}  // namespace stackchan_hud
