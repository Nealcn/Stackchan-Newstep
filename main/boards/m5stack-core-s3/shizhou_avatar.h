#ifndef SHIZHOU_AVATAR_H
#define SHIZHOU_AVATAR_H

#include <lvgl.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <atomic>

#include "hud_renderer.h"
#include "fx_arbiter.h"

namespace shizhou_avatar {

enum class Expression {
    Neutral, Happy, Angry, Sad, Sleepy,
    Loving, Crying,
    Kissy, Cool, Confident,
    Shocked, Thinking, Surprised, Confused,
    Embarrassed, Silly, Winking, Laughing, Funny, Relaxed, Delicious,
    Dizzy, Drool, StarEyes, Tongue, Yawn, Fuming,
    Glance          // 眼神示意: 斜眼提示"有情况"
};

struct Overlay {
    bool tear = false;
    bool heart_eyes = false;
    bool kiss_heart = false;
    bool cheek_blush = false;
    bool cool_glasses = false;
    bool excl_mark = false;
    bool think_bubble = false;
    bool star_burst = false;
    bool wave_squiggle = false;
    bool drool = false;
    bool laugh_lines = false;
    bool question_mark = false;
    bool zzz = false;
};

class LvglAvatar {
public:
    LvglAvatar() = default;
    ~LvglAvatar() { Destroy(); }

    bool Init(lv_obj_t* parent, int w, int h) {
        if (canvas_) return true;
        w_ = w; h_ = h;
        size_t bytes = (size_t)w * h * 2;
        buf_ = (uint8_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
        if (!buf_) return false;
        canvas_ = lv_canvas_create(parent);
        lv_canvas_set_buffer(canvas_, buf_, w, h, LV_COLOR_FORMAT_RGB565);
        lv_obj_align(canvas_, LV_ALIGN_TOP_LEFT, 0, 0);
        lv_obj_clear_flag(canvas_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_move_background(canvas_);
        timer_ = lv_timer_create(&LvglAvatar::TimerCb, 50, this);
        next_blink_ms_ = 3000;
        last_saccade_ms_ = 0;
        Draw();
        return true;
    }

    void Destroy() {
        if (timer_) { lv_timer_delete(timer_); timer_ = nullptr; }
        if (canvas_) { lv_obj_delete(canvas_); canvas_ = nullptr; }
        if (buf_)   { heap_caps_free(buf_); buf_ = nullptr; }
    }

    bool IsReady() const { return canvas_ != nullptr; }

    // HUD 渲染层复用本类已分配的那块画布与缓冲，不另开全屏画布
    lv_obj_t* Canvas() const { return canvas_; }
    uint8_t* CanvasBuf() const { return buf_; }

    // 切换到环形 HUD。返回 false 表示 HUD 初始化失败（静态层分配不成功），
    // 此时保留表情脸，不崩溃也不重试。
    bool EnableHud() {
        if (!canvas_ || !buf_) return false;
        if (!hud_.Ready() && !hud_.Init(canvas_, buf_, w_, h_)) return false;
        hud_mode_ = true;
        // 渲染层归属（仲裁器）：Draw() 以 Holds(kRender,"hud") 判定走 HUD；
        // 开机 TryInitAvatar 与 SetHudMode 两条入口都经这里，不会漏
        fx::Arbiter::Get().Acquire(fx::ClaimOf("hud"), lv_tick_get());
        return true;
    }

    void DisableHud() {
        hud_mode_ = false;
        fx::Arbiter::Get().Release("hud", lv_tick_get());
    }
    bool HudMode() const { return hud_mode_; }

    // 暂停/恢复整帧刷新（省电时用）。暂停期间 OnTick 直接返回、不重绘；
    // HUD 会把暂停时长从动画时间轴里扣掉，恢复后从原相位继续。
    void SetPaused(bool paused) {
        if (paused == paused_) return;
        paused_ = paused;
        hud_.SetPaused(paused);
    }
    bool Paused() const { return paused_; }

    // 表情写入统一入口（仲裁器）：先申请 kFace|kOverlay，成功才改写状态。
    // src 取注册表名（"pet"/"mcp_emotion"/"tts_emotion"/"internal"/"restore"...），
    // 被更高优先级持有者挡住时返回 false 且不改任何状态。
    bool ApplyFace(const char* src, Expression e, const Overlay& o) {
        if (!fx::Arbiter::Get().Acquire(fx::ClaimOf(src), lv_tick_get())) return false;
        if (strcmp(src, "pet") == 0 && !pet_active_) {
            // 首次进入摸头：记下进入前的表情/叠加，租约到期后由 OnTick 恢复
            pet_saved_expr_ = expression_;
            pet_saved_overlay_ = overlay_;
            pet_active_ = true;
        }
        expression_ = e;
        overlay_ = o;
        return true;
    }
    // 兼容旧调用点：走 "internal" 来源（prio 50）
    void SetExpression(Expression e) { ApplyFace("internal", e, overlay_); }
    void SetOverlay(const Overlay& o) { ApplyFace("internal", expression_, o); }

    void StartSpeaking(uint32_t duration_ms) {
        speaking_until_ms_ = lv_tick_get() + duration_ms;
        fx::Claim c = fx::ClaimOf("mouth");
        c.ttl_ms = duration_ms;  // 租约 = 说话时长
        fx::Arbiter::Get().Acquire(c, lv_tick_get());
    }
    void StopSpeaking() {
        speaking_until_ms_ = 0;
        fx::Arbiter::Get().Release("mouth", lv_tick_get());
    }

    // 眼-颈协同（VOR）：头部还需转动的量映射成眼睛偏移目标；300 ms 无新请求自动归零。
    // 可从非 LVGL 线程（FaceTracker 任务）调用：只写原子，不碰画布。
    void SetLookLead(float h, float v) {
        if (h > 0.40f) h = 0.40f; else if (h < -0.40f) h = -0.40f;
        if (v > 0.40f) v = 0.40f; else if (v < -0.40f) v = -0.40f;
        look_target_h_.store(h, std::memory_order_relaxed);
        look_target_v_.store(v, std::memory_order_relaxed);
        look_until_ms_.store(lv_tick_get() + 300, std::memory_order_relaxed);
    }

    // 调试/预览用（tools/avatar-preview 的 --gaze）：固定基础视线并停止随机扫视。
    // 设备运行时不调用。
    void SetGaze(float h, float v) {
        if (h > 1.0f) h = 1.0f; else if (h < -1.0f) h = -1.0f;
        if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
        gaze_target_h_ = h;
        gaze_target_v_ = v;
        gaze_h_ = h;
        gaze_v_ = v;
        gaze_locked_ = true;
    }

    // 调试用：把画布按亮度栅格化成 ASCII 输出到串口，
    // 用于在没有摄像头的情况下确认画面内容。由 CONFIG_STACKCHAN_DEBUG_ASCII_DUMP 门控。
#ifdef CONFIG_STACKCHAN_DEBUG_ASCII_DUMP
    void DumpAscii() {
        if (!buf_ || !canvas_) return;
        static const char kRamp[] = " .:-=+*#%@";
        const int step_x = 4, step_y = 4;
        char line[128];
        for (int y = 0; y < h_; y += step_y) {
            int n = 0;
            for (int x = 0; x < w_ && n < 120; x += step_x) {
                size_t off = ((size_t)y * w_ + x) * 2;
                uint16_t p = (uint16_t)(buf_[off] | (buf_[off + 1] << 8));
                int r = (p >> 11) & 0x1F;
                int g = (p >> 5) & 0x3F;
                int b = p & 0x1F;
                int lum = (r * 2 + g * 3 + b) / 6;   // 0..31
                int idx = lum * 9 / 32;
                if (idx > 9) idx = 9;
                line[n++] = kRamp[idx];
            }
            line[n] = '\0';
            ESP_LOGI(TAG, "|%s|", line);
        }
    }
#endif  // CONFIG_STACKCHAN_DEBUG_ASCII_DUMP

private:
    static void TimerCb(lv_timer_t* t) {
        static_cast<LvglAvatar*>(lv_timer_get_user_data(t))->OnTick();
    }

    void UpdateBreathParams() {
        breath_amp_ = 3.0f;
        breath_period_steps_ = 100;
        breath_paused_ = false;
        switch (expression_) {
            case Expression::Relaxed:
                breath_amp_ = 7.0f;
                breath_period_steps_ = 160;
                break;
            case Expression::Shocked:
                breath_paused_ = true;
                break;
            default: break;
        }
    }

    bool BlinkAllowed() const {
        switch (expression_) {
            case Expression::Cool:
            case Expression::Confident:
            case Expression::Shocked:
            case Expression::Winking:
            case Expression::Kissy:
            case Expression::Glance:      // 眼神示意: 不眨眼, 保持"斜看"的语义
                return false;
            default:
                return true;
        }
    }

    bool SlowBlink() const {
        return expression_ == Expression::Thinking || expression_ == Expression::Relaxed;
    }

    bool SaccadeEnabled() const {
        switch (expression_) {
            case Expression::Cool:
            case Expression::Confident:
            case Expression::Shocked:
            case Expression::Thinking:
            case Expression::Embarrassed:
            case Expression::Winking:
            case Expression::Glance:      // 眼神示意: 固定斜视方向, 不要随机扫视
                return false;
            default:
                return true;
        }
    }

    void GetGazeOverride(float* gh, float* gv) const {
        switch (expression_) {
            case Expression::Thinking:
                *gh = 0; *gv = -1.0f; break;
            case Expression::Embarrassed:
                *gh = 0; *gv = 0.7f; break;
            default:
                *gh = gaze_h_; *gv = gaze_v_;
        }
    }

    void OnTick() {
        if (paused_) return;  // 省电暂停：不重绘，画面保持最后一帧
        fx::Arbiter::Get().Tick(lv_tick_get());  // 租约回收（50 ms 一次）
        tick_count_++;
        uint32_t now = lv_tick_get();

        UpdateBreathParams();
        if (breath_paused_) {
            breath_ = 0;
        } else {
            breath_ = sinf((tick_count_ % breath_period_steps_) * 2.0f * 3.14159265f / breath_period_steps_);
        }

        // 摸头租约到期（或字段被抢走）→ 恢复进入摸头前的表情/叠加。
        // restore 以最低优先级申请：期间若已有新表情持有则失败放弃。
        if (pet_active_ && !fx::Arbiter::Get().Holds(fx::kFace, "pet")) {
            pet_active_ = false;
            ApplyFace("restore", pet_saved_expr_, pet_saved_overlay_);
        }

        // 眼-颈协同（VOR）：look 目标 300 ms 无新请求后归零，每帧一阶趋近 0.35
        float look_target_h = 0.0f, look_target_v = 0.0f;
        if ((int32_t)(now - look_until_ms_.load(std::memory_order_relaxed)) < 0) {
            look_target_h = look_target_h_.load(std::memory_order_relaxed);
            look_target_v = look_target_v_.load(std::memory_order_relaxed);
        }
        look_h_ += (look_target_h - look_h_) * 0.35f;
        look_v_ += (look_target_v - look_v_) * 0.35f;

        // 眨眼：目标 + 一阶趋近（0.30 / 50 ms）取代 1.0/0.0 跳变；区间保持不变
        if (BlinkAllowed()) {
            if (now >= next_blink_ms_) {
                uint32_t mult = SlowBlink() ? 2 : 1;
                if (eye_closed_) {
                    next_blink_ms_ = now + mult * (2500 + (rand() % 2000));
                    eye_closed_ = false;
                } else {
                    next_blink_ms_ = now + 150 + (rand() % 200);
                    eye_closed_ = true;
                }
            }
            const float target = eye_closed_ ? 0.0f : 1.0f;
            eye_open_ratio_ += (target - eye_open_ratio_) * 0.30f;
            if (eye_open_ratio_ < 0.001f) eye_open_ratio_ = 0.0f;
            if (eye_open_ratio_ > 0.999f) eye_open_ratio_ = 1.0f;
        } else {
            eye_open_ratio_ = 1.0f;
            eye_closed_ = false;
        }

        // 扫视：每 1500 ms 换目标，先拿 kLook（look_saccade 最低优先级，
        // face_track 持有时不抢）；目标由 gaze_ 一阶趋近（0.25 / 50 ms），不再瞬跳
        if (!gaze_locked_ && SaccadeEnabled() && now - last_saccade_ms_ > 1500) {
            if (fx::Arbiter::Get().Acquire(fx::ClaimOf("look_saccade"), now)) {
                gaze_target_h_ = (rand() % 21 - 10) / 10.0f;
                gaze_target_v_ = (rand() % 21 - 10) / 10.0f;
            }
            last_saccade_ms_ = now;
        }
        gaze_h_ += (gaze_target_h_ - gaze_h_) * 0.25f;
        gaze_v_ += (gaze_target_v_ - gaze_v_) * 0.25f;

        bool speaking = fx::Arbiter::Get().Holds(fx::kMouth, "mouth");
        if (!speaking && speaking_until_ms_ != 0) speaking_until_ms_ = 0;
        if (speaking) {
            mouth_open_ = 0.2f + (rand() % 80) / 100.0f;
        } else {
            mouth_open_ = 0.0f;
        }

        Draw();
    }

    void Draw() {
        if (!canvas_) return;

        // HUD 模式：整帧交给环形 HUD 渲染器（它复用同一块画布）。
        // 判定看仲裁器归属：EnableHud 分配失败回落表情脸时 Holds 为假。
        if (fx::Arbiter::Get().Holds(fx::kRender, "hud") && hud_.Ready()) {
            hud_.Tick(stackchan_hud::EnvelopeRef().load(std::memory_order_relaxed));
#ifdef CONFIG_STACKCHAN_DEBUG_ASCII_DUMP
            // 必须在本线程（LVGL 任务）内转储，跨线程读画布会拿到画到一半的帧
            if (++dump_tick_ % 100 == 0) { DumpAscii(); hud_.DebugArcProfile(); }
#endif
            return;
        }

        const lv_color_t bg = lv_color_make(0x00, 0x00, 0x00);
        const lv_color_t fg = lv_color_make(0xFF, 0xFF, 0xFF);

        lv_canvas_fill_bg(canvas_, bg, LV_OPA_COVER);
        lv_layer_t layer;
        lv_canvas_init_layer(canvas_, &layer);

        DrawMouth(&layer, fg, bg);
        DrawEye(&layer, fg, bg, false);
        DrawEye(&layer, fg, bg, true);
        if (expression_ == Expression::Glance) DrawBrows(&layer, fg);
        DrawOverlay(&layer, fg, bg);

        lv_canvas_finish_layer(canvas_, &layer);
    }

    void FillRect(lv_layer_t* layer, int x, int y, int w, int h, lv_color_t c) {
        if (w <= 0 || h <= 0) return;
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = c;
        d.bg_opa = LV_OPA_COVER;
        d.radius = 0;
        d.border_width = 0;
        lv_area_t a = {x, y, x + w - 1, y + h - 1};
        lv_draw_rect(layer, &d, &a);
    }

    void FillCircle(lv_layer_t* layer, int cx, int cy, int r, lv_color_t c) {
        if (r <= 0) return;
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = c;
        d.bg_opa = LV_OPA_COVER;
        d.radius = LV_RADIUS_CIRCLE;
        d.border_width = 0;
        lv_area_t a = {cx - r, cy - r, cx + r - 1, cy + r - 1};
        lv_draw_rect(layer, &d, &a);
    }

    void FillTriangle(lv_layer_t* layer, int x0, int y0, int x1, int y1, int x2, int y2, lv_color_t c) {
        lv_draw_triangle_dsc_t d;
        lv_draw_triangle_dsc_init(&d);
        d.p[0].x = (float)x0; d.p[0].y = (float)y0;
        d.p[1].x = (float)x1; d.p[1].y = (float)y1;
        d.p[2].x = (float)x2; d.p[2].y = (float)y2;
        d.color = c;
        d.opa = LV_OPA_COVER;
        lv_draw_triangle(layer, &d);
    }

    // 竖向压扁椭圆（半闭眼）：基于 FillRoundRect，不逐像素。
    // rx==ry 时即圆，ry<rx 为胶囊形（视觉上即半闭眼）。
    void FillEllipse(lv_layer_t* layer, int cx, int cy, int rx, int ry, lv_color_t c) {
        if (rx <= 0 || ry <= 0) return;
        FillRoundRect(layer, cx - rx, cy - ry, rx * 2, ry * 2, rx < ry ? rx : ry, c);
    }

    void FillRoundRect(lv_layer_t* layer, int x, int y, int w, int h, int radius, lv_color_t c) {
        if (w <= 0 || h <= 0) return;
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = c;
        d.bg_opa = LV_OPA_COVER;
        d.radius = radius;
        d.border_width = 0;
        lv_area_t a = {x, y, x + w - 1, y + h - 1};
        lv_draw_rect(layer, &d, &a);
    }

    void DrawArc(lv_layer_t* layer, int cx, int cy, int r, int start_deg, int end_deg, int width, lv_color_t c, bool rounded = false) {
        lv_draw_arc_dsc_t d;
        lv_draw_arc_dsc_init(&d);
        d.color = c;
        d.opa = LV_OPA_COVER;
        d.width = width;
        d.center.x = cx;
        d.center.y = cy;
        d.radius = r;
        d.start_angle = start_deg;
        d.end_angle = end_deg;
        d.rounded = rounded ? 1 : 0;
        lv_draw_arc(layer, &d);
    }

    void DrawLine(lv_layer_t* layer, int x1, int y1, int x2, int y2, int width, bool round, lv_color_t c) {
        lv_draw_line_dsc_t d;
        lv_draw_line_dsc_init(&d);
        d.color = c;
        d.opa = LV_OPA_COVER;
        d.width = width;
        d.round_start = round ? 1 : 0;
        d.round_end = round ? 1 : 0;
        d.p1.x = (float)x1; d.p1.y = (float)y1;
        d.p2.x = (float)x2; d.p2.y = (float)y2;
        lv_draw_line(layer, &d);
    }

    // 眼神示意(Glance)专用图元: 两条眉毛 —— 睁眼侧高挑、眯眼侧微挑
    void DrawBrows(lv_layer_t* layer, lv_color_t c) {
        DrawLine(layer, 230 - 10, 96 - 18 + 6, 230 + 10, 96 - 18 - 6, 3, true, c);
        DrawLine(layer,  90 - 10, 93 - 15 + 2,  90 + 10, 93 - 15 - 2, 3, true, c);
    }

    void DrawMouth(lv_layer_t* layer, lv_color_t fg, lv_color_t bg) {
        const int cx = 163;
        const int cy = 148 + (int)(breath_ * 3.0f);
        const int y_off = (int)(breath_ * 2.0f);

        switch (expression_) {
            case Expression::Cool:
                DrawLine(layer, cx - 12, cy + y_off + 2, cx + 12, cy + y_off, 3, true, fg);
                return;
            case Expression::Confident:
                DrawLine(layer, cx - 14, cy + y_off + 3, cx + 14, cy + y_off, 3, true, fg);
                return;
            case Expression::Silly:
                DrawLine(layer, cx - 13, cy + y_off + 4, cx + 13, cy + y_off, 3, true, fg);
                return;
            case Expression::Embarrassed:
                DrawLine(layer, cx - 12, cy + y_off, cx + 12, cy + y_off, 3, true, fg);
                return;
            case Expression::Kissy: {
                int my = cy + y_off;
                DrawArc(layer, cx, my - 6, 6, 270, 450, 3, fg, false);
                DrawArc(layer, cx, my + 6, 6, 270, 450, 3, fg, false);
                FillCircle(layer, cx, my, 2, fg);
                return;
            }
            case Expression::Winking:
                DrawArc(layer, cx, cy + y_off - 5, 12, 0, 180, 3, fg);
                return;
            case Expression::Laughing: {
                int y_top = cy + y_off - 28;
                FillRoundRect(layer, cx - 40, y_top, 80, 30, 12, fg);
                return;
            }
            case Expression::Funny:
                FillRoundRect(layer, cx - 25, cy + y_off - 10, 50, 20, 8, fg);
                return;
            case Expression::Relaxed:
                DrawLine(layer, cx - 20, cy + y_off, cx + 20, cy + y_off, 4, true, fg);
                return;
            case Expression::Delicious: {
                int h = 4 + (int)((60 - 4) * 0.3f);
                int w = 50 + (int)((90 - 50) * 0.7f);
                FillRoundRect(layer, cx - w / 2, cy + y_off - h / 2, w, h, 7, fg);
                return;
            }
            case Expression::Shocked: {
                FillRoundRect(layer, cx - 25, cy + y_off - 30, 50, 60, 10, fg);
                return;
            }
            case Expression::Surprised: {
                int h = 4 + (int)((60 - 4) * 0.5f);
                int w = 50 + (int)((90 - 50) * 0.5f);
                FillRoundRect(layer, cx - w / 2, cy + y_off - h / 2, w, h, 12, fg);
                return;
            }
            case Expression::Thinking: {
                DrawLine(layer, cx - 15, cy + y_off, cx + 15, cy + y_off, 3, true, fg);
                return;
            }
            case Expression::Confused: {
                DrawLine(layer, cx - 15, cy + y_off, cx + 15, cy + y_off + 2, 3, true, fg);
                return;
            }
            case Expression::Dizzy: {
                // 晕眩: 歪斜嘴
                DrawLine(layer, cx - 15, cy + y_off + 6, cx + 15, cy + y_off - 2, 3, true, fg);
                return;
            }
            case Expression::Drool: {
                // 流口水: 小嘴 + 垂涎
                DrawLine(layer, cx - 8, cy + y_off, cx + 8, cy + y_off, 3, true, fg);
                const lv_color_t blue = lv_color_make(0x60, 0xC0, 0xFF);
                DrawLine(layer, cx + 10, cy + y_off + 2, cx + 10, cy + y_off + 9, 2, true, blue);
                FillCircle(layer, cx + 10, cy + y_off + 12, 4, blue);
                return;
            }
            case Expression::StarEyes: {
                // 星星眼: 上弯微笑嘴
                DrawArc(layer, cx, cy + y_off + 4, 14, 20, 160, 3, fg, false);
                return;
            }
            case Expression::Tongue: {
                // 吐舌: 张嘴 + 红舌
                FillRoundRect(layer, cx - 18, cy + y_off - 6, 36, 16, 6, fg);
                const lv_color_t red = lv_color_make(0xFF, 0x50, 0x70);
                FillRoundRect(layer, cx - 8, cy + y_off + 4, 16, 14, 7, red);
                return;
            }
            case Expression::Yawn: {
                // 打哈欠: 大张嘴
                int h = 4 + (int)((60 - 4) * 0.9f);
                FillRoundRect(layer, cx - 28, cy + y_off - h / 2, 56, h, 20, fg);
                return;
            }
            case Expression::Fuming: {
                // 生气: 下弯嘴
                DrawArc(layer, cx, cy + y_off + 6, 12, 200, 340, 3, fg, false);
                return;
            }
            case Expression::Glance: {
                // 眼神示意: 单边含蓄笑(嘴角微挑)
                DrawLine(layer, cx - 18, cy + y_off + 4, cx + 15, cy + y_off - 3, 3, true, fg);
                return;
            }
            default: {
                int h = 4 + (int)((60 - 4) * mouth_open_);
                int w = 50 + (int)((90 - 50) * (1.0f - mouth_open_));
                int radius = (int)(mouth_open_ * 10);
                FillRoundRect(layer, cx - w / 2, cy + y_off - h / 2, w, h, radius, fg);
                return;
            }
        }
    }

    void DrawEye(lv_layer_t* layer, lv_color_t fg, lv_color_t bg, bool is_left) {
        if (expression_ == Expression::Cool) return;

        const int cx_base = is_left ? 230 : 90;
        const int cy_base_y = is_left ? 96 : 93;
        const int cy = cy_base_y + (int)(breath_ * 3.0f);

        float gh, gv;
        GetGazeOverride(&gh, &gv);
        // 眼-颈协同（VOR）：look lead 叠加在基础视线之上，合成后 clamp ±1.0
        // （偏移系数 3.0、r=8 不变 → 最大 ±3 px = 37.5% 半径 ≤ 40%）。
        // 固定视线表情（Thinking / Embarrassed / Glance）语义优先，不受 look lead 影响。
        if (expression_ != Expression::Thinking && expression_ != Expression::Embarrassed &&
            expression_ != Expression::Glance) {
            gh += look_h_;
            gv += look_v_;
            if (gh > 1.0f) gh = 1.0f; else if (gh < -1.0f) gh = -1.0f;
            if (gv > 1.0f) gv = 1.0f; else if (gv < -1.0f) gv = -1.0f;
        }
        const int off_x = (int)(gh * 3.0f);
        const int off_y = (int)(gv * 3.0f);

        if (overlay_.heart_eyes) {
            const lv_color_t red = lv_color_make(0xFF, 0x40, 0x70);
            int hcx = cx_base + off_x;
            int hcy = cy + off_y;
            FillCircle(layer, hcx - 6, hcy - 3, 7, red);
            FillCircle(layer, hcx + 6, hcy - 3, 7, red);
            FillTriangle(layer, hcx - 12, hcy + 1, hcx + 12, hcy + 1, hcx, hcy + 13, red);
            return;
        }

        if (expression_ == Expression::Shocked) {
            FillCircle(layer, cx_base, cy, 13, fg);
            FillCircle(layer, cx_base, cy, 3, bg);
            return;
        }

        if (expression_ == Expression::Dizzy) {
            // 晕眩: 同心圆漩涡眼
            FillCircle(layer, cx_base + off_x, cy + off_y, 9, fg);
            FillCircle(layer, cx_base + off_x, cy + off_y, 5, bg);
            FillCircle(layer, cx_base + off_x, cy + off_y, 2, fg);
            return;
        }

        if (expression_ == Expression::StarEyes) {
            // 星星眼: 四角星
            int sx = cx_base + off_x, sy = cy + off_y;
            FillTriangle(layer, sx - 8, sy, sx + 8, sy, sx, sy - 12, fg);
            FillTriangle(layer, sx - 8, sy, sx + 8, sy, sx, sy + 12, fg);
            FillTriangle(layer, sx, sy - 8, sx, sy + 8, sx - 12, sy, fg);
            FillTriangle(layer, sx, sy - 8, sx, sy + 8, sx + 12, sy, fg);
            FillCircle(layer, sx, sy, 3, fg);
            return;
        }

        if (expression_ == Expression::Yawn) {
            // 打哈欠: 眯眼(上弯弧)
            DrawArc(layer, cx_base, cy, 9, 200, 340, 3, fg, false);
            return;
        }

        if (expression_ == Expression::Fuming) {
            // 生气: 眯眼 + 眼珠下移
            DrawArc(layer, cx_base, cy, 8, 200, 340, 3, fg, false);
            FillCircle(layer, cx_base + off_x, cy + off_y + 3, 3, fg);
            return;
        }

        if (expression_ == Expression::Surprised) {
            FillCircle(layer, cx_base, cy, 10, fg);
            return;
        }

        if (expression_ == Expression::Confused) {
            int r = is_left ? 8 : 6;
            FillCircle(layer, cx_base + off_x, cy + off_y, r, fg);
            return;
        }

        if (expression_ == Expression::Winking) {
            if (is_left) {
                DrawLine(layer, cx_base + 8, cy - 4, cx_base - 8, cy, 5, true, fg);
                DrawLine(layer, cx_base - 8, cy, cx_base + 8, cy + 4, 5, true, fg);
            } else {
                FillCircle(layer, cx_base, cy, 8, fg);
            }
            return;
        }

        if (expression_ == Expression::Silly) {
            int r = 8;
            FillCircle(layer, cx_base + off_x, cy + off_y, r, fg);
            int x0 = cx_base + off_x - r;
            int y0 = cy + off_y;
            int w = r * 2 + 4;
            int h = r + 2;
            if (!is_left) h += 2;
            FillCircle(layer, cx_base + off_x, cy + off_y, (int)(r / 1.5f), bg);
            FillRect(layer, x0, y0, w, h, bg);
            return;
        }

        if (expression_ == Expression::Laughing) {
            int r = 8;
            FillCircle(layer, cx_base + off_x, cy + off_y, r, fg);
            int x0 = cx_base + off_x - r - 2;
            int y0 = cy + off_y;
            int w = r * 2 + 8;
            int h = r + 4;
            FillCircle(layer, cx_base + off_x, cy + off_y, (int)(r / 1.5f), bg);
            FillRect(layer, x0, y0, w, h, bg);
            return;
        }

        if (expression_ == Expression::Sleepy) {
            if (is_left) {
                DrawLine(layer, cx_base - 8 + off_x, cy - 2 + off_y,
                                cx_base + 8 + off_x, cy + 2 + off_y, 4, true, fg);
            } else {
                DrawLine(layer, cx_base - 8 + off_x, cy + 2 + off_y,
                                cx_base + 8 + off_x, cy - 2 + off_y, 4, true, fg);
            }
            return;
        }

        if (expression_ == Expression::Relaxed) {
            int r = 8;
            FillCircle(layer, cx_base + off_x, cy + off_y, r, fg);
            int x0 = cx_base + off_x - r - 1;
            int y0 = cy + off_y - 1;
            int w = r * 2 + 6;
            int h = r + 3;
            FillCircle(layer, cx_base + off_x, cy + off_y, (int)(r / 1.5f), bg);
            FillRect(layer, x0, y0, w, h, bg);
            return;
        }

        if (expression_ == Expression::Glance) {
            // 眼神示意(方案C): 一只眼斜看(黑瞳孔偏向一侧), 另一只眼眯成弧
            if (is_left) {
                FillCircle(layer, cx_base, cy, 10, fg);
                FillCircle(layer, cx_base + 4, cy + 1, 4, bg);
            } else {
                DrawArc(layer, cx_base, cy - 1, 9, 200, 340, 3, fg, false);
            }
            return;
        }

        const int r = 8;

        if (eye_open_ratio_ >= 0.15f) {
            // 默认眼睛按开合度画竖向压扁椭圆（半闭态），ratio=1 时即原来的圆
            int ry = (int)lroundf(r * eye_open_ratio_);
            if (ry < 1) ry = 1;
            FillEllipse(layer, cx_base + off_x, cy + off_y, r, ry, fg);

            if (expression_ == Expression::Angry || expression_ == Expression::Sad || expression_ == Expression::Crying) {
                int x0 = cx_base + off_x - r;
                int y0 = cy + off_y - r;
                int x1 = x0 + r * 2;
                int y1 = y0;
                bool sad = (expression_ == Expression::Sad || expression_ == Expression::Crying);
                int x2 = ((!is_left) != (!sad)) ? x0 : x1;
                int y2 = y0 + r;
                FillTriangle(layer, x0, y0, x1, y1, x2, y2, bg);
            }

            if (expression_ == Expression::Happy
                || expression_ == Expression::Kissy || expression_ == Expression::Funny
                || expression_ == Expression::Delicious) {
                FillCircle(layer, cx_base + off_x, cy + off_y, r + 2, bg);
                DrawArc(layer, cx_base + off_x, cy + off_y + r,
                        r, 180, 360, 3, fg, true);
            }
        } else {
            FillRect(layer, cx_base - r + off_x, cy - 2 + off_y, r * 2, 4, fg);
        }
    }

    void DrawOverlay(lv_layer_t* layer, lv_color_t fg, lv_color_t bg) {
        if (expression_ == Expression::Fuming) {
            // 生气冒烟: 头顶三缕烟(上升小弧)
            for (int i = 0; i < 3; i++) {
                int sx = 142 + i * 20;
                int sy = 56 - i * 10;
                DrawArc(layer, sx, sy, 8, 180, 360, 2, fg, false);
                DrawArc(layer, sx + 12, sy - 8, 5, 180, 360, 2, fg, false);
            }
        }

        if (overlay_.tear) {
            const lv_color_t blue = lv_color_make(0x40, 0xA0, 0xFF);
            int tx = 90;
            int ty = 115 + (int)(breath_ * 3.0f);
            FillCircle(layer, tx, ty, 7, blue);
            FillTriangle(layer, tx - 6, ty - 2, tx + 6, ty - 2, tx, ty - 15, blue);
        }

        if (overlay_.cheek_blush) {
            const lv_color_t pink = lv_color_make(0xFF, 0x64, 0x82);
            for (int i = 0; i < 3; i++) {
                int x_start = 47 + i * 8;
                int x_end = x_start + 6;
                DrawLine(layer, x_start, 138, x_end, 130, 3, true, pink);
            }
            for (int i = 0; i < 3; i++) {
                int x_start = 251 + i * 8;
                int x_end = x_start + 6;
                DrawLine(layer, x_start, 138, x_end, 130, 3, true, pink);
            }
        }

        if (overlay_.cool_glasses) {
            FillRoundRect(layer, 85, 84, 50, 24, 5, fg);
            FillRoundRect(layer, 185, 84, 50, 24, 5, fg);
            DrawLine(layer, 85, 84, 235, 84, 2, false, fg);
        }

        if (overlay_.excl_mark) {
            DrawLine(layer, 291, 50, 291, 68, 4, true, fg);
            FillCircle(layer, 291, 76, 2, fg);
        }

        if (overlay_.think_bubble) {
            FillRoundRect(layer, 245, 47, 50, 25, 12, fg);
            FillCircle(layer, 258, 60, 3, bg);
            FillCircle(layer, 270, 60, 3, bg);
            FillCircle(layer, 282, 60, 3, bg);
            FillCircle(layer, 273, 85, 6, fg);
            FillCircle(layer, 258, 110, 4, fg);
        }

        if (overlay_.star_burst) {
            const int cx_s = 290, cy_s = 60;
            FillRect(layer, cx_s - 3, cy_s - 3, 6, 6, fg);
            FillTriangle(layer, cx_s, cy_s - 18, cx_s - 3, cy_s - 3, cx_s + 3, cy_s - 3, fg);
            FillTriangle(layer, cx_s, cy_s + 18, cx_s - 3, cy_s + 3, cx_s + 3, cy_s + 3, fg);
            FillTriangle(layer, cx_s - 18, cy_s, cx_s - 3, cy_s - 3, cx_s - 3, cy_s + 3, fg);
            FillTriangle(layer, cx_s + 18, cy_s, cx_s + 3, cy_s - 3, cx_s + 3, cy_s + 3, fg);
        }

        if (overlay_.wave_squiggle) {
            DrawLine(layer, 148, 28, 154, 24, 2, true, fg);
            DrawLine(layer, 154, 24, 160, 28, 2, true, fg);
            DrawLine(layer, 160, 28, 166, 24, 2, true, fg);
            DrawLine(layer, 166, 24, 172, 28, 2, true, fg);
        }

        if (overlay_.drool) {
            const lv_color_t blue = lv_color_make(0x40, 0xA0, 0xFF);
            int dx = 143;
            int dy = 168 + (int)(breath_ * 3.0f);
            FillCircle(layer, dx, dy, 4, blue);
            FillTriangle(layer, dx - 3, dy - 2, dx + 3, dy - 2, dx, dy - 8, blue);
        }

        if (overlay_.laugh_lines) {
            DrawLine(layer, 210, 150, 220, 142, 3, true, fg);
            DrawLine(layer, 218, 156, 228, 148, 3, true, fg);
        }

        if (overlay_.question_mark) {
            DrawArc(layer, 290, 50, 7, 180, 90, 4, fg, true);
            FillCircle(layer, 290, 67, 3, fg);
        }

        if (overlay_.zzz) {
            auto draw_z = [&](int cx_z, int cy_z, int size, int w) {
                int h = size / 2;
                DrawLine(layer, cx_z - h, cy_z - h, cx_z + h, cy_z - h, w, false, fg);
                DrawLine(layer, cx_z + h, cy_z - h, cx_z - h, cy_z + h, w, false, fg);
                DrawLine(layer, cx_z - h, cy_z + h, cx_z + h, cy_z + h, w, false, fg);
            };
            draw_z(258, 80, 8, 2);
            draw_z(270, 70, 10, 3);
            draw_z(286, 55, 14, 3);
        }

        if (overlay_.kiss_heart) {
            const lv_color_t red = lv_color_make(0xFF, 0x40, 0x70);
            int hx = 195;
            int hy = 130;
            FillCircle(layer, hx - 3, hy - 1, 4, red);
            FillCircle(layer, hx + 3, hy - 1, 4, red);
            FillTriangle(layer, hx - 6, hy + 1, hx + 6, hy + 1, hx, hy + 8, red);
        }
    }

    lv_obj_t* canvas_ = nullptr;
    uint8_t* buf_ = nullptr;
    lv_timer_t* timer_ = nullptr;
    int w_ = 320, h_ = 240;

    // 环形 HUD（与表情脸共用同一块画布）
    stackchan_hud::HudRenderer hud_;
    bool hud_mode_ = false;
    bool paused_ = false;  // 省电暂停：OnTick 不重绘
#ifdef CONFIG_STACKCHAN_DEBUG_ASCII_DUMP
    uint32_t dump_tick_ = 0;
#endif

    Expression expression_ = Expression::Neutral;
    Overlay overlay_;
    // 摸头恢复：进入摸头前记录的表情/叠加（design.md D4）
    Expression pet_saved_expr_ = Expression::Neutral;
    Overlay pet_saved_overlay_;
    bool pet_active_ = false;

    uint32_t tick_count_ = 0;
    uint32_t next_blink_ms_ = 0;
    uint32_t last_saccade_ms_ = 0;
    uint32_t speaking_until_ms_ = 0;
    bool eye_closed_ = false;
    float eye_open_ratio_ = 1.0f;
    float mouth_open_ = 0.0f;
    float breath_ = 0.0f;
    float gaze_h_ = 0.0f;
    float gaze_v_ = 0.0f;
    float gaze_target_h_ = 0.0f;
    float gaze_target_v_ = 0.0f;
    bool gaze_locked_ = false;  // 调试/预览 SetGaze 后停止随机扫视

    // 眼-颈协同（VOR）：FaceTracker 任务写目标（原子），LVGL 任务 OnTick 读
    std::atomic<float> look_target_h_{0.0f};
    std::atomic<float> look_target_v_{0.0f};
    std::atomic<uint32_t> look_until_ms_{0};
    float look_h_ = 0.0f;
    float look_v_ = 0.0f;

    float breath_amp_ = 3.0f;
    uint32_t breath_period_steps_ = 100;
    bool breath_paused_ = false;
};

static Expression MapEmotion(const char* e) {
    if (!e) return Expression::Neutral;
    if (!strcmp(e, "neutral"))     return Expression::Neutral;
    if (!strcmp(e, "happy"))       return Expression::Happy;
    if (!strcmp(e, "laughing"))    return Expression::Laughing;
    if (!strcmp(e, "funny"))       return Expression::Funny;
    if (!strcmp(e, "sad"))         return Expression::Sad;
    if (!strcmp(e, "crying"))      return Expression::Crying;
    if (!strcmp(e, "angry"))       return Expression::Angry;
    if (!strcmp(e, "loving"))      return Expression::Loving;
    if (!strcmp(e, "embarrassed")) return Expression::Embarrassed;
    if (!strcmp(e, "surprised"))   return Expression::Surprised;
    if (!strcmp(e, "shocked"))     return Expression::Shocked;
    if (!strcmp(e, "thinking"))    return Expression::Thinking;
    if (!strcmp(e, "winking"))     return Expression::Winking;
    if (!strcmp(e, "cool"))        return Expression::Cool;
    if (!strcmp(e, "relaxed"))     return Expression::Relaxed;
    if (!strcmp(e, "delicious"))   return Expression::Delicious;
    if (!strcmp(e, "kissy"))       return Expression::Kissy;
    if (!strcmp(e, "confident"))   return Expression::Confident;
    if (!strcmp(e, "sleepy"))      return Expression::Sleepy;
    if (!strcmp(e, "silly"))       return Expression::Silly;
    if (!strcmp(e, "confused"))    return Expression::Confused;
    if (!strcmp(e, "dizzy"))       return Expression::Dizzy;
    if (!strcmp(e, "drool"))       return Expression::Drool;
    if (!strcmp(e, "stareyes"))    return Expression::StarEyes;
    if (!strcmp(e, "tongue"))      return Expression::Tongue;
    if (!strcmp(e, "yawn"))        return Expression::Yawn;
    if (!strcmp(e, "fuming"))      return Expression::Fuming;
    if (!strcmp(e, "glance"))      return Expression::Glance;
    return Expression::Neutral;
}

static Overlay OverlayFor(const char* e) {
    Overlay o;
    if (!e) return o;
    if (!strcmp(e, "crying"))      o.tear = true;
    if (!strcmp(e, "loving"))      o.heart_eyes = true;
    if (!strcmp(e, "kissy"))       o.kiss_heart = true;
    if (!strcmp(e, "embarrassed")) o.cheek_blush = true;
    if (!strcmp(e, "cool"))        o.cool_glasses = true;
    if (!strcmp(e, "shocked"))     o.excl_mark = true;
    if (!strcmp(e, "thinking"))    o.think_bubble = true;
    if (!strcmp(e, "surprised"))   o.star_burst = true;
    // silly: no overlay
    if (!strcmp(e, "delicious"))   o.drool = true;
    if (!strcmp(e, "confused"))    o.question_mark = true;
    if (!strcmp(e, "sleepy"))      o.zzz = true;
    return o;
}

}  // namespace shizhou_avatar

#endif  // SHIZHOU_AVATAR_H
