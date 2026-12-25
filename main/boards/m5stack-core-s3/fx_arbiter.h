#ifndef FX_ARBITER_H
#define FX_ARBITER_H

#include <cstdint>

#include "freertos/FreeRTOS.h"

namespace fx {

// 动效字段（design.md D1）：同一位掩码里每一位对应一个可被占用的视觉/运动字段。
enum Field : uint16_t {
    kFace    = 1u << 0,   // 脸部表情
    kOverlay = 1u << 1,   // 表情叠加（爱心眼/泪/腮红等）
    kLook    = 1u << 2,   // 视线
    kMouth   = 1u << 3,   // 嘴型
    kPose    = 1u << 4,   // 头颈姿态（舵机）
    kLed     = 1u << 5,   // 灯环（body_lights 使用）
    kRender  = 1u << 6,   // 渲染层（HUD / 表情脸）
};

enum class Phase : uint8_t {
    Perception = 10,
    Affect = 20,
    Intent = 30,
    Motor = 40,
    Render = 50,
};

struct Claim {
    const char* src;    // 必须为静态生命周期字符串（注册表名 / 字符串字面量）
    uint16_t fields;    // Field 位掩码
    int8_t prio;        // 大者胜；同 prio 先到先得
    Phase phase;        // 注册表元数据（诊断/文档；排序只看 prio）
    uint32_t ttl_ms;    // 0 = 常驻（直到显式 Release 或被更高优先级抢占）
};

// 字段当前状态（诊断用）。
struct FieldStatus {
    const char* owner;    // "" = 空闲
    int32_t ttl_left_ms;  // <0 = 常驻；0 = 空闲或已到期
};

// 注册表模板：按来源名取统一的 fields/prio/ttl（注册表集中在 fx_arbiter.cc）。
// 未知来源返回 fields == 0 的 claim，Acquire 会直接失败。
Claim ClaimOf(const char* src);

// 字段级仲裁器：优先级 + 租约，不引入调度器。
// 线程安全：所有状态读写在 portMUX 短临界区内（不碰 LVGL、不碰 UART）。
class Arbiter {
public:
    static Arbiter& Get();

    // 原子全有或全无：c.fields 的每一位都可拿（空闲 / 已过期 / 同源续租 /
    // 高优先级抢占）才写入并返回 true；任意一位被挡住 → 整条失败且不改任何字段。
    // 成功即刷新 expire_at（同源续租）。抢占时在临界区外打
    //   ESP_LOGI("Fx", "[arb] <src> preempt <owner> field=0x..")
    bool Acquire(const Claim& c, uint32_t now_ms);
    // 释放该来源名下的全部字段。
    void Release(const char* src, uint32_t now_ms);
    // 回收已过期租约；由 LvglAvatar::OnTick 每 50 ms 调一次。
    void Tick(uint32_t now_ms);
    bool Holds(Field f, const char* src) const;
    const char* Owner(Field f) const;
    FieldStatus Status(Field f, uint32_t now_ms) const;

private:
    struct Slot {
        const char* owner = nullptr;
        int8_t prio = 0;
        uint32_t expire_at = 0;  // 0 = 不自动过期
    };
    static int IndexOf(Field f);

    Slot slots_[7];
    mutable portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
};

}  // namespace fx

#endif  // FX_ARBITER_H
