#include "fx_arbiter.h"

#include <cstring>
#include <esp_log.h>

namespace fx {
namespace {

const char* TAG = "Fx";

// 注册表（design.md D1）：新增动效来源必须在此登记一行。
// ttl_ms = 0 表示常驻（直到显式 Release 或被更高优先级抢占）。
const Claim kRegistry[] = {
    // src            fields                                        prio  phase            ttl_ms
    {"hud",          kRender,                                       90, Phase::Render,   0},
    {"pet",          kFace | kOverlay | kLook | kPose,              70, Phase::Affect,   1500},
    {"mcp_emotion",  kFace | kOverlay,                              60, Phase::Affect,   0},
    {"tts_emotion",  kFace | kOverlay,                              50, Phase::Affect,   0},
    {"mouth",        kMouth,                                        50, Phase::Affect,   0},  // ttl 由 StartSpeaking(ms) 给
    {"body_gesture", kPose,                                         50, Phase::Intent,   0},  // RunAnimLoop 收尾 Release
    {"body_look",    kPose,                                         45, Phase::Intent,   0},  // ttl 由 hold_s 给
    {"body_lights",  kLed,                                          50, Phase::Intent,   0},  // ttl 由 hold_s 给
    {"anim",         kPose,                                         40, Phase::Intent,   0},  // RunAnimLoop 收尾 Release
    {"face_track",   kPose | kLook,                                 30, Phase::Intent,   400},  // 每 100 ms 续租
    {"idle_scan",    kPose,                                         10, Phase::Motor,    3000},
    {"look_saccade", kLook,                                         5,  Phase::Motor,    0},
    // 兼容旧 SetExpression/SetOverlay 调用点的别名（prio/ttl 同 tts_emotion）
    {"internal",     kFace | kOverlay,                              50, Phase::Affect,   0},
    // 摸头租约到期后恢复进入前的表情/叠加：最低优先级——若期间已有新表情
    // 持有则 Acquire 失败，直接放弃（以新表情为准）。
    {"restore",      kFace | kOverlay,                              0,  Phase::Affect,   0},
};

inline bool IsExpired(uint32_t expire_at, uint32_t now_ms) {
    return expire_at != 0 && (int32_t)(now_ms - expire_at) >= 0;
}

}  // namespace

Claim ClaimOf(const char* src) {
    if (src != nullptr) {
        for (const auto& c : kRegistry) {
            if (strcmp(c.src, src) == 0) return c;
        }
    }
    return Claim{src, 0, 0, Phase::Motor, 0};
}

Arbiter& Arbiter::Get() {
    static Arbiter instance;
    return instance;
}

int Arbiter::IndexOf(Field f) {
    const uint16_t v = (uint16_t)f;
    for (int i = 0; i < 7; i++) {
        if (v == (uint16_t)(1u << i)) return i;
    }
    return -1;
}

bool Arbiter::Acquire(const Claim& c, uint32_t now_ms) {
    if (c.src == nullptr || c.fields == 0) return false;

    // 被抢占的字段（临界区外再打日志，锁内不碰 UART）
    const char* preempt_owner[7];
    uint16_t preempt_bits[7];
    int preempt_n = 0;

    bool ok = false;
    portENTER_CRITICAL(&mux_);
    // 第一遍：评估全部字段；任意一位被挡住 → 整条失败、不改任何字段
    bool blocked = false;
    for (int i = 0; i < 7; i++) {
        const uint16_t bit = (uint16_t)(1u << i);
        if (!(c.fields & bit)) continue;
        const Slot& s = slots_[i];
        if (s.owner == nullptr || IsExpired(s.expire_at, now_ms) ||
            strcmp(s.owner, c.src) == 0) {
            continue;  // 空闲 / 已过期（视同空闲）/ 同源续租
        }
        if (c.prio > s.prio) continue;  // 高优先级可抢占
        blocked = true;
        break;
    }
    if (!blocked) {
        // 第二遍：写入（首占 / 续租 / 抢占）
        for (int i = 0; i < 7; i++) {
            const uint16_t bit = (uint16_t)(1u << i);
            if (!(c.fields & bit)) continue;
            Slot& s = slots_[i];
            const bool preempt = s.owner != nullptr && !IsExpired(s.expire_at, now_ms) &&
                                 strcmp(s.owner, c.src) != 0;
            if (preempt) {
                preempt_owner[preempt_n] = s.owner;
                preempt_bits[preempt_n] = bit;
                preempt_n++;
            }
            s.owner = c.src;
            s.prio = c.prio;
            s.expire_at = c.ttl_ms ? now_ms + c.ttl_ms : 0;
        }
        ok = true;
    }
    portEXIT_CRITICAL(&mux_);

    if (ok) {
        for (int i = 0; i < preempt_n; i++) {
            ESP_LOGI(TAG, "[arb] %s preempt %s field=0x%02x", c.src, preempt_owner[i],
                     (unsigned)preempt_bits[i]);
        }
    }
    return ok;
}

void Arbiter::Release(const char* src, uint32_t now_ms) {
    (void)now_ms;
    if (src == nullptr) return;
    portENTER_CRITICAL(&mux_);
    for (int i = 0; i < 7; i++) {
        if (slots_[i].owner != nullptr && strcmp(slots_[i].owner, src) == 0) {
            slots_[i] = Slot{};
        }
    }
    portEXIT_CRITICAL(&mux_);
}

void Arbiter::Tick(uint32_t now_ms) {
    portENTER_CRITICAL(&mux_);
    for (int i = 0; i < 7; i++) {
        if (slots_[i].owner != nullptr && IsExpired(slots_[i].expire_at, now_ms)) {
            slots_[i] = Slot{};
        }
    }
    portEXIT_CRITICAL(&mux_);
}

bool Arbiter::Holds(Field f, const char* src) const {
    const int i = IndexOf(f);
    if (i < 0 || src == nullptr) return false;
    bool holds = false;
    portENTER_CRITICAL(&mux_);
    holds = slots_[i].owner != nullptr && strcmp(slots_[i].owner, src) == 0;
    portEXIT_CRITICAL(&mux_);
    return holds;
}

const char* Arbiter::Owner(Field f) const {
    const int i = IndexOf(f);
    if (i < 0) return "";
    const char* owner = "";
    portENTER_CRITICAL(&mux_);
    if (slots_[i].owner != nullptr) owner = slots_[i].owner;
    portEXIT_CRITICAL(&mux_);
    return owner;
}

FieldStatus Arbiter::Status(Field f, uint32_t now_ms) const {
    FieldStatus out{"", 0};
    const int i = IndexOf(f);
    if (i < 0) return out;
    portENTER_CRITICAL(&mux_);
    const Slot& s = slots_[i];
    if (s.owner != nullptr) {
        if (s.expire_at == 0) {
            out.owner = s.owner;
            out.ttl_left_ms = -1;  // 常驻
        } else {
            const int32_t left = (int32_t)(s.expire_at - now_ms);
            if (left > 0) {
                out.owner = s.owner;
                out.ttl_left_ms = left;
            }
            // left <= 0：已到期但尚未被 Tick 回收，视同空闲
        }
    }
    portEXIT_CRITICAL(&mux_);
    return out;
}

}  // namespace fx
