#ifndef HUD_RENDERER_H
#define HUD_RENDERER_H

#include <lvgl.h>

#include <atomic>
#include <cstdint>

#include "output_envelope.h"   // 音频层与显示层共享的包络通道

namespace stackchan_hud {

// 语音包络的跨线程通道（实现在音频层，两侧共用同一个原子变量）。
//
// 硬约束：音频任务只允许向这里写一个浮点数；显示线程只允许读。
// 任何一侧都不得借此访问画布或调用绘制接口 —— LVGL 非线程安全，
// 违反即表现为 Guru Meditation。
inline std::atomic<float>& EnvelopeRef() { return stackchan::OutputEnvelope(); }

// 环形 HUD 渲染器：静态刻度环 + 导引环 + 8 段进度弧 + 中心辉光点阵。
//
// 资源归属：复用表情渲染器已分配的那块全屏画布与其缓冲，HUD 只额外
// 持有自己的静态层缓冲。因此不存在第二块全屏画布。
class HudRenderer {
public:
    ~HudRenderer() { Release(); }

    // 初始化：接管既有画布，额外分配一张静态层缓冲。
    // 任一分配失败都会返回 false，调用方据此退回表情脸，不得崩溃。
    bool Init(lv_obj_t* canvas, uint8_t* canvas_buf, int w, int h);

    void Release();

    bool Ready() const { return canvas_ != nullptr && static_ != nullptr; }

    // 绘制一帧。env 为 0..1 的语音包络。
    // 只允许在显示线程（LVGL 定时器回调）内调用。
    void Tick(float env);

#ifdef CONFIG_STACKCHAN_DEBUG_ASCII_DUMP
    // 调试：统计弧带内亮像素的角度分布（36 个 10 度分箱），
    // 用于核对进度弧的起点、方向与填充比例。只读画布，不改内容。
    void DebugArcProfile();
#endif

private:
    // 静态层：开机绘制一次，此后每帧整行搬入画布
    void RenderStaticRing();
    // 把静态层逐行搬入画布缓冲，再把脏区（内圆 + 弧带）清成背景色
    void BlitStaticAndClearDirty();
    // 动态层：8 段进度弧（LVGL 图层）+ 中心辉光点阵（直接写缓冲）
    void DrawArcs(float env);
    void DrawDots(float env);
    // 预烘三档高斯辉光贴片到内部 RAM 常量表
    static void BakeGlowPatches();

    // 整数平方根（脏区跨度计算用；不用浮点，逐行调用 240 次）
    static int ISqrt(int v);

    lv_obj_t* canvas_ = nullptr;
    uint8_t*  canvas_buf_ = nullptr;  // 画布原始像素缓冲（RGB565）
    uint8_t*  static_ = nullptr;      // 静态层缓冲（RGB565，与画布同尺寸）
    int w_ = 320;
    int h_ = 240;
    int cx_ = 160;
    int cy_ = 120;
    float env_ = 0.0f;
    uint32_t tick_ = 0;      // 帧计数，用于点阵慢转
    float progress_ = 0.0f;  // 8 段弧的整体推进量 0..1
};

}  // namespace stackchan_hud

#endif  // HUD_RENDERER_H
