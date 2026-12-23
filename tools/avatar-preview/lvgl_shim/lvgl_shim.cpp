// 最小 LVGL host 兼容层实现（立即模式，4x4 超采样抗锯齿）。
// 只覆盖 shizhou_avatar.h / hud_renderer.cc / fx_arbiter.h 引用的符号；
// 渲染到 320x240 RGB565 小端缓冲，与真机画布格式一致。

#include "lvgl.h"
#include "esp_stubs.h"

#include <cmath>
#include <cstring>
#include <vector>
#include <algorithm>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

struct lv_obj_t {
    uint8_t* buf = nullptr;
    int32_t w = 0;
    int32_t h = 0;
};

struct lv_timer_t {
    lv_timer_cb_t cb = nullptr;
    uint32_t period_ms = 0;
    void* user_data = nullptr;
};

static uint32_t g_now_ms = 0;
static std::vector<lv_timer_t*> g_timers;

static inline uint16_t To565(lv_color_t c) {
    return (uint16_t)(((c.red & 0xF8) << 8) | ((c.green & 0xFC) << 3) | (c.blue >> 3));
}

// 与 hud_renderer.cc 的 Blend565 同式（cov 0..256）
static inline uint16_t Blend565(uint16_t dst, uint16_t src, int cov) {
    int dr = (dst >> 11) & 0x1F, dg = (dst >> 5) & 0x3F, db = dst & 0x1F;
    int sr = (src >> 11) & 0x1F, sg = (src >> 5) & 0x3F, sb = src & 0x1F;
    int r = dr + (((sr - dr) * cov) >> 8);
    int g = dg + (((sg - dg) * cov) >> 8);
    int b = db + (((sb - db) * cov) >> 8);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

template <typename Inside>
static void FillShape(lv_obj_t* obj, float bx0, float by0, float bx1, float by1,
                      uint16_t color, Inside inside) {
    if (!obj || !obj->buf) return;
    int x0 = (int)floorf(bx0), x1 = (int)ceilf(bx1) - 1;
    int y0 = (int)floorf(by0), y1 = (int)ceilf(by1) - 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > obj->w - 1) x1 = obj->w - 1;
    if (y1 > obj->h - 1) y1 = obj->h - 1;
    if (x1 < x0 || y1 < y0) return;
    uint16_t* buf = (uint16_t*)obj->buf;
    const int kSS = 4;  // 4x4 超采样
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            int cov = 0;
            for (int j = 0; j < kSS; j++) {
                const float py = (float)y + (j + 0.5f) / kSS;
                for (int i = 0; i < kSS; i++) {
                    const float px = (float)x + (i + 0.5f) / kSS;
                    if (inside(px, py)) cov++;
                }
            }
            if (cov <= 0) continue;
            const int c = cov * 256 / (kSS * kSS);
            uint16_t* p = &buf[(size_t)y * obj->w + x];
            *p = Blend565(*p, color, c);
        }
    }
}

static inline float NormDeg(float a) {
    a = fmodf(a, 360.0f);
    if (a < 0.0f) a += 360.0f;
    return a;
}

extern "C" {

int64_t esp_timer_get_time(void) {
    return (int64_t)g_now_ms * 1000;
}

// ---- 虚拟时钟 / 定时器驱动 ----

void lv_shim_set_time_ms(uint32_t ms) { g_now_ms = ms; }

void lv_shim_run_timers(void) {
    std::vector<lv_timer_t*> snapshot = g_timers;
    for (lv_timer_t* t : snapshot) {
        if (std::find(g_timers.begin(), g_timers.end(), t) == g_timers.end()) continue;
        if (t->cb) t->cb(t);
    }
}

uint32_t lv_tick_get(void) { return g_now_ms; }

lv_timer_t* lv_timer_create(lv_timer_cb_t cb, uint32_t period_ms, void* user_data) {
    lv_timer_t* t = new lv_timer_t();
    t->cb = cb;
    t->period_ms = period_ms;
    t->user_data = user_data;
    g_timers.push_back(t);
    return t;
}

void lv_timer_delete(lv_timer_t* timer) {
    if (!timer) return;
    auto it = std::find(g_timers.begin(), g_timers.end(), timer);
    if (it != g_timers.end()) g_timers.erase(it);
    delete timer;
}

void* lv_timer_get_user_data(lv_timer_t* timer) {
    return timer ? timer->user_data : nullptr;
}

// ---- 画布 / 对象 ----

lv_obj_t* lv_canvas_create(lv_obj_t* parent) {
    (void)parent;
    return new lv_obj_t();
}

void lv_canvas_set_buffer(lv_obj_t* canvas, void* buf, int32_t w, int32_t h, int32_t color_format) {
    (void)color_format;  // 仅支持 LV_COLOR_FORMAT_RGB565
    if (!canvas) return;
    canvas->buf = (uint8_t*)buf;
    canvas->w = w;
    canvas->h = h;
}

void lv_canvas_fill_bg(lv_obj_t* canvas, lv_color_t color, uint8_t opa) {
    if (!canvas || !canvas->buf || opa == 0) return;
    const uint16_t c = To565(color);
    uint16_t* buf = (uint16_t*)canvas->buf;
    const size_t n = (size_t)canvas->w * (size_t)canvas->h;
    for (size_t i = 0; i < n; i++) buf[i] = c;
}

void lv_canvas_init_layer(lv_obj_t* canvas, lv_layer_t* layer) {
    if (layer) layer->canvas = canvas;
}

void lv_canvas_finish_layer(lv_obj_t* canvas, lv_layer_t* layer) {
    (void)canvas;
    (void)layer;
}

void lv_obj_align(lv_obj_t* obj, int align, int32_t x_ofs, int32_t y_ofs) {
    (void)obj; (void)align; (void)x_ofs; (void)y_ofs;
}

void lv_obj_clear_flag(lv_obj_t* obj, uint32_t flag) { (void)obj; (void)flag; }
void lv_obj_move_background(lv_obj_t* obj) { (void)obj; }

void lv_obj_delete(lv_obj_t* obj) { delete obj; }

void lv_obj_invalidate(lv_obj_t* obj) { (void)obj; }
void lv_obj_invalidate_area(lv_obj_t* obj, const lv_area_t* area) { (void)obj; (void)area; }

// ---- 绘制描述符初始化 ----

void lv_draw_rect_dsc_init(lv_draw_rect_dsc_t* d) { if (d) memset(d, 0, sizeof(*d)); }
void lv_draw_line_dsc_init(lv_draw_line_dsc_t* d) { if (d) memset(d, 0, sizeof(*d)); }
void lv_draw_triangle_dsc_init(lv_draw_triangle_dsc_t* d) { if (d) memset(d, 0, sizeof(*d)); }
void lv_draw_arc_dsc_init(lv_draw_arc_dsc_t* d) { if (d) memset(d, 0, sizeof(*d)); }

// ---- 图元 ----

void lv_draw_rect(lv_layer_t* layer, const lv_draw_rect_dsc_t* d, const lv_area_t* coords) {
    if (!layer || !layer->canvas || !d || !coords || d->bg_opa == 0) return;
    lv_obj_t* obj = layer->canvas;
    const float x1 = (float)coords->x1;
    const float y1 = (float)coords->y1;
    const float x2 = (float)coords->x2 + 1.0f;
    const float y2 = (float)coords->y2 + 1.0f;
    const float w = x2 - x1, h = y2 - y1;
    if (w <= 0.0f || h <= 0.0f) return;

    const float maxr = (w < h ? w : h) * 0.5f;
    float r = (d->radius == LV_RADIUS_CIRCLE) ? maxr : (float)d->radius;
    if (r < 0.0f) r = 0.0f;
    if (r > maxr) r = maxr;

    const uint16_t color = To565(d->bg_color);
    if (r <= 0.0f) {
        FillShape(obj, x1, y1, x2, y2, color, [=](float px, float py) {
            return px >= x1 && px <= x2 && py >= y1 && py <= y2;
        });
        return;
    }
    // 圆角矩形：到内缩矩形 [x1+r, x2-r] x [y1+r, y2-r] 的距离 <= r
    const float ix1 = x1 + r, ix2 = x2 - r, iy1 = y1 + r, iy2 = y2 - r;
    FillShape(obj, x1, y1, x2, y2, color, [=](float px, float py) {
        if (px < x1 || px > x2 || py < y1 || py > y2) return false;
        const float dx = px < ix1 ? ix1 - px : (px > ix2 ? px - ix2 : 0.0f);
        const float dy = py < iy1 ? iy1 - py : (py > iy2 ? py - iy2 : 0.0f);
        return dx * dx + dy * dy <= r * r;
    });
}

void lv_draw_line(lv_layer_t* layer, const lv_draw_line_dsc_t* d) {
    if (!layer || !layer->canvas || !d || d->opa == 0) return;
    lv_obj_t* obj = layer->canvas;
    const float ax = d->p1.x, ay = d->p1.y;
    const float bx = d->p2.x, by = d->p2.y;
    const float dx = bx - ax, dy = by - ay;
    const float len2 = dx * dx + dy * dy;
    const float hw = (d->width < 1 ? 1 : (float)d->width) * 0.5f;
    const float pad = hw + 1.0f;
    const uint16_t color = To565(d->color);
    const bool round_start = d->round_start != 0;
    const bool round_end = d->round_end != 0;

    FillShape(obj, (ax < bx ? ax : bx) - pad, (ay < by ? ay : by) - pad,
              (ax > bx ? ax : bx) + pad, (ay > by ? ay : by) + pad, color,
              [=](float px, float py) {
        const float vx = px - ax, vy = py - ay;
        const float t = (len2 > 0.0f) ? (vx * dx + vy * dy) / len2 : 0.0f;
        if (t < 0.0f) {
            if (!round_start) return false;
            return vx * vx + vy * vy <= hw * hw;
        }
        if (t > 1.0f) {
            if (!round_end) return false;
            const float ux = px - bx, uy = py - by;
            return ux * ux + uy * uy <= hw * hw;
        }
        const float ox = px - (ax + t * dx), oy = py - (ay + t * dy);
        return ox * ox + oy * oy <= hw * hw;
    });
}

void lv_draw_triangle(lv_layer_t* layer, const lv_draw_triangle_dsc_t* d) {
    if (!layer || !layer->canvas || !d || d->opa == 0) return;
    lv_obj_t* obj = layer->canvas;
    const float x0 = d->p[0].x, y0 = d->p[0].y;
    const float x1 = d->p[1].x, y1 = d->p[1].y;
    const float x2 = d->p[2].x, y2 = d->p[2].y;
    const float minx = std::min(x0, std::min(x1, x2));
    const float maxx = std::max(x0, std::max(x1, x2));
    const float miny = std::min(y0, std::min(y1, y2));
    const float maxy = std::max(y0, std::max(y1, y2));
    const uint16_t color = To565(d->color);

    FillShape(obj, minx, miny, maxx, maxy, color, [=](float px, float py) {
        const float e0 = (x1 - x0) * (py - y0) - (y1 - y0) * (px - x0);
        const float e1 = (x2 - x1) * (py - y1) - (y2 - y1) * (px - x1);
        const float e2 = (x0 - x2) * (py - y2) - (y0 - y2) * (px - x2);
        const bool neg = e0 < 0.0f || e1 < 0.0f || e2 < 0.0f;
        const bool pos = e0 > 0.0f || e1 > 0.0f || e2 > 0.0f;
        return !(neg && pos);
    });
}

void lv_draw_arc(lv_layer_t* layer, const lv_draw_arc_dsc_t* d) {
    if (!layer || !layer->canvas || !d || d->opa == 0) return;
    lv_obj_t* obj = layer->canvas;
    const float cx = (float)d->center.x, cy = (float)d->center.y;
    const float r = (float)d->radius;
    const float hw = (d->width < 1 ? 1 : (float)d->width) * 0.5f;
    float sweep = (float)(d->end_angle - d->start_angle);
    while (sweep < 0.0f) sweep += 360.0f;
    if (sweep > 360.0f) sweep = 360.0f;
    const float a0 = NormDeg((float)d->start_angle);
    const float a0r = a0 * (float)M_PI / 180.0f;
    const float a1r = (a0 + sweep) * (float)M_PI / 180.0f;
    const float ex0 = cx + r * cosf(a0r), ey0 = cy + r * sinf(a0r);
    const float ex1 = cx + r * cosf(a1r), ey1 = cy + r * sinf(a1r);
    const bool rounded = d->rounded != 0;
    const uint16_t color = To565(d->color);
    const float pad = r + hw + 1.0f;
    const float r_in = r - hw, r_out = r + hw;

    FillShape(obj, cx - pad, cy - pad, cx + pad, cy + pad, color, [=](float px, float py) {
        const float dx = px - cx, dy = py - cy;
        const float dist = sqrtf(dx * dx + dy * dy);
        if (dist >= r_in && dist <= r_out) {
            float ang = atan2f(dy, dx) * 180.0f / (float)M_PI;
            if (ang < 0.0f) ang += 360.0f;
            float rel = ang - a0;
            if (rel < 0.0f) rel += 360.0f;
            if (rel <= sweep) return true;
        }
        if (rounded) {
            const float c0x = px - ex0, c0y = py - ey0;
            const float c1x = px - ex1, c1y = py - ey1;
            if (c0x * c0x + c0y * c0y <= hw * hw) return true;
            if (c1x * c1x + c1y * c1y <= hw * hw) return true;
        }
        return false;
    });
}

}  // extern "C"
