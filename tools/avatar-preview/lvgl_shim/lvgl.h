#ifndef LVGL_SHIM_H
#define LVGL_SHIM_H

// 最小 LVGL host 兼容层：只覆盖固件渲染源码实际引用的符号
// （shizhou_avatar.h 的 22 个 lv_* + hud_renderer.cc 的 2 个 invalidate）。
// 立即模式光栅化：lv_draw_* 直接写 lv_canvas_set_buffer 给的那块 RGB565 缓冲。

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

#include "esp_stubs.h"  // heap_caps_malloc/free 等（真机上经 lvgl.h/ESP 头传递可见）

#ifdef __cplusplus
extern "C" {
#endif

typedef struct lv_obj_t lv_obj_t;
typedef struct lv_timer_t lv_timer_t;
typedef void (*lv_timer_cb_t)(lv_timer_t*);

typedef struct { uint8_t red, green, blue; } lv_color_t;
typedef struct { int32_t x1, y1, x2, y2; } lv_area_t;
typedef struct { float x, y; } lv_point_precise_t;
typedef struct { int32_t x, y; } lv_point_t;

#define LV_COLOR_FORMAT_RGB565 0
#define LV_ALIGN_TOP_LEFT 0
#define LV_OBJ_FLAG_SCROLLABLE 0
#define LV_OPA_COVER 255
#define LV_RADIUS_CIRCLE 0x7FFF

static inline lv_color_t lv_color_make(uint8_t r, uint8_t g, uint8_t b) {
    lv_color_t c;
    c.red = r;
    c.green = g;
    c.blue = b;
    return c;
}

typedef struct {
    lv_color_t bg_color;
    uint8_t bg_opa;
    int32_t radius;
    int32_t border_width;
} lv_draw_rect_dsc_t;

typedef struct {
    lv_color_t color;
    uint8_t opa;
    int32_t width;
    lv_point_precise_t p1, p2;
    uint8_t round_start;
    uint8_t round_end;
} lv_draw_line_dsc_t;

typedef struct {
    lv_point_precise_t p[3];
    lv_color_t color;
    uint8_t opa;
} lv_draw_triangle_dsc_t;

typedef struct {
    lv_color_t color;
    uint8_t opa;
    int32_t width;
    lv_point_t center;
    int32_t radius;
    int32_t start_angle;
    int32_t end_angle;
    uint8_t rounded;
} lv_draw_arc_dsc_t;

// Canvas 图层（shim 立即模式：图元直接写到 canvas 的真实缓冲）
typedef struct {
    lv_obj_t* canvas;
} lv_layer_t;

void lv_draw_rect_dsc_init(lv_draw_rect_dsc_t* d);
void lv_draw_line_dsc_init(lv_draw_line_dsc_t* d);
void lv_draw_triangle_dsc_init(lv_draw_triangle_dsc_t* d);
void lv_draw_arc_dsc_init(lv_draw_arc_dsc_t* d);

void lv_draw_rect(lv_layer_t* layer, const lv_draw_rect_dsc_t* dsc, const lv_area_t* coords);
void lv_draw_line(lv_layer_t* layer, const lv_draw_line_dsc_t* dsc);
void lv_draw_triangle(lv_layer_t* layer, const lv_draw_triangle_dsc_t* dsc);
void lv_draw_arc(lv_layer_t* layer, const lv_draw_arc_dsc_t* dsc);

lv_obj_t* lv_canvas_create(lv_obj_t* parent);
void lv_canvas_set_buffer(lv_obj_t* canvas, void* buf, int32_t w, int32_t h, int32_t color_format);
void lv_canvas_fill_bg(lv_obj_t* canvas, lv_color_t color, uint8_t opa);
void lv_canvas_init_layer(lv_obj_t* canvas, lv_layer_t* layer);
void lv_canvas_finish_layer(lv_obj_t* canvas, lv_layer_t* layer);

void lv_obj_align(lv_obj_t* obj, int align, int32_t x_ofs, int32_t y_ofs);
void lv_obj_clear_flag(lv_obj_t* obj, uint32_t flag);
void lv_obj_move_background(lv_obj_t* obj);
void lv_obj_delete(lv_obj_t* obj);
void lv_obj_invalidate(lv_obj_t* obj);
void lv_obj_invalidate_area(lv_obj_t* obj, const lv_area_t* area);

lv_timer_t* lv_timer_create(lv_timer_cb_t cb, uint32_t period_ms, void* user_data);
void lv_timer_delete(lv_timer_t* timer);
void* lv_timer_get_user_data(lv_timer_t* timer);

uint32_t lv_tick_get(void);

// ---- host 预览专用（仅 lvgl_shim.cpp 实现，固件不调用）----
void lv_shim_set_time_ms(uint32_t ms);  // 设置虚拟时钟（lv_tick_get / esp_timer_get_time）
void lv_shim_run_timers(void);          // 触发所有已注册 lv_timer 回调一次

#ifdef __cplusplus
}
#endif

#endif  // LVGL_SHIM_H
