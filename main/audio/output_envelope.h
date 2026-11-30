#ifndef AUDIO_OUTPUT_ENVELOPE_H
#define AUDIO_OUTPUT_ENVELOPE_H

#include <atomic>

namespace stackchan {

// 播报音量包络（0..1）。
//
// 写入方：音频输出任务（算出 PCM 的 RMS 后写入）。
// 读取方：显示层（每帧读取一次，做 attack/release 平滑）。
//
// 这是两个任务之间唯一的共享状态，刻意做成单个原子浮点：
// 音频任务绝不能碰 LVGL 或画布，否则会导致 Guru Meditation。
inline std::atomic<float>& OutputEnvelope() {
    static std::atomic<float> env{0.0f};
    return env;
}

}  // namespace stackchan

#endif  // AUDIO_OUTPUT_ENVELOPE_H
