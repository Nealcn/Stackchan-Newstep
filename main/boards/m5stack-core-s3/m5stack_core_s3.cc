#include "wifi_board.h"
#include "cores3_audio_codec.h"
#include "display/lcd_display.h"
#include "application.h"
#include "config.h"
#include "power_save_timer.h"
#include "i2c_device.h"
#include "axp2101.h"
#include "mcp_server.h"
#include "fx_arbiter.h"
#include "output_envelope.h"
#include "settings.h"
#include "sd/sd_card.h"
#include "sd/sd_photo.h"
#include <esp_lvgl_port.h>

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <cJSON.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_ili9341.h>
#include <esp_app_desc.h>
#include <esp_timer.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include "esp_sntp.h"
#include "esp_video.h"
#include "lvgl.h"
#include <mutex>       // std::mutex: 舵机动画/总线互斥
#include <atomic>      // 跨任务标志
#include <functional>
#include "SCSCL.h"
#include "i2c_bus.h"
#include "bmi270_api.h"
#include "bmi2.h"

// BMI270 SDK 在 .a 里有这些 public 符号但头文件未暴露——自己声明用来绕过 bmi270_sensor_create 硬编码 0x68 的限制
extern "C" {
    int8_t bmi270_init(struct bmi2_dev *dev);
    extern const uint8_t bmi270_config_file[];
}

// BMI270 自定义 I2C read/write（地址 0x69）
static int8_t Bmi270I2cRead(uint8_t reg_addr, uint8_t *data, uint32_t len, void *intf_ptr) {
    auto dev = (i2c_master_dev_handle_t)intf_ptr;
    return i2c_master_transmit_receive(dev, &reg_addr, 1, data, len, 200) == ESP_OK ? 0 : -1;
}

static int8_t Bmi270I2cWrite(uint8_t reg_addr, const uint8_t *data, uint32_t len, void *intf_ptr) {
    static uint8_t big_buf[8300];  // BMI270 config blob ~8KB
    if (len + 1 > sizeof(big_buf)) return -1;
    auto dev = (i2c_master_dev_handle_t)intf_ptr;
    big_buf[0] = reg_addr;
    memcpy(big_buf + 1, data, len);
    return i2c_master_transmit(dev, big_buf, len + 1, 500) == ESP_OK ? 0 : -1;
}

static void Bmi270DelayUs(uint32_t period_us, void *intf_ptr) {
    if (period_us < 1000) {
        esp_rom_delay_us(period_us);
    } else {
        vTaskDelay(pdMS_TO_TICKS((period_us + 999) / 1000));
    }
}

#define TAG "M5StackCoreS3Board"

class FaceTracker;

// 头部动作类型: RequestAction 的排队单位(诊断编号 0=无 1=nod 2=shake 3=tilt 4=look_around)
enum class HeadAction { kNone = 0, kNod, kShake, kTilt, kLookAround };

// 舵机停下后, 电容触摸基线仍会继续漂移所需的额外静默期(ms)。
// 与舵机动作时长 time_ms 无关: time_ms 只是"舵机走完动作要多久"。
constexpr uint32_t kServoBaselineSettleMs = 800;

class StackChanServo {
public:
    // 只读遥测（§8.1）：无应答轴各项 -1（未知，不可当堵转判据）
    struct ServoReading { int pos = -1, load = -1, current = -1, temp = -1; };
    struct Telemetry { ServoReading yaw, pitch; };

    bool Begin() {
        if (!bus_.begin(UART_NUM_1, 1000000, 6, 7)) {
            ESP_LOGE("Servo", "SCS bus begin failed");
            return false;
        }
        ESP_LOGI("Servo", "SCS bus init OK on UART1 GPIO6/7 @1Mbps");
        MoveTo(0, 30, 1500);

        esp_timer_create_args_t args = {};
        args.callback = &StackChanServo::IdleScanCb;
        args.arg = this;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "servo_idle";
        args.skip_unhandled_events = true;
        esp_timer_create(&args, &idle_timer_);
        esp_timer_start_periodic(idle_timer_, 10000000);  // 待机扫视间隔 10s（用户设定）
        scan_running_ = true;
        return true;
    }

    void MoveTo(int yaw_deg, int pitch_deg, int time_ms) {
        if (yaw_deg < -45) yaw_deg = -45;
        if (yaw_deg > 45) yaw_deg = 45;
        if (pitch_deg < 5) pitch_deg = 5;
        if (pitch_deg > 60) pitch_deg = 60;
        int yaw_pos = 460 + yaw_deg * 16 / 5;
        int pitch_pos = 620 + pitch_deg * 16 / 5;
        // 互斥: 动画任务/人脸跟随/待机扫视 三条并发写者, 无锁会导致串口帧交错→舵机丢包
        std::lock_guard<std::mutex> lk(bus_mtx_);
        // 堵转收紧后的运行时窗口（含反向回撤解除）。仅在被夹改时反算生效角度记录。
        int yaw_eff = ClampRuntimeLocked(yaw_ax_, yaw_pos, "yaw");
        int pitch_eff = ClampRuntimeLocked(pitch_ax_, pitch_pos, "pitch");
        if (yaw_eff != yaw_pos) yaw_deg = (yaw_eff - 460) * 5 / 16;
        if (pitch_eff != pitch_pos) pitch_deg = (pitch_eff - 620) * 5 / 16;
        WriteGoalLocked(yaw_eff, pitch_eff, yaw_deg, pitch_deg, time_ms);
    }

    // 只读遥测：每轴一次 FeedBack 批量读 15 字节再解码；不写总线、不改状态
    Telemetry ReadTelemetry() {
        Telemetry t;
        std::lock_guard<std::mutex> lk(bus_mtx_);
        Sample y = ReadAxisLocked(1);
        Sample p = ReadAxisLocked(2);
        t.yaw = {y.pos, y.load, y.cur, y.temp};
        t.pitch = {p.pos, p.load, p.cur, p.temp};
        return t;
    }

    // 堵转采样（主线程调用，bus_mtx_ 内）：无应答/目标差≤8 不评估；连续 2 次有效采样判定
    void PollStall() {
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        std::lock_guard<std::mutex> lk(bus_mtx_);
        if (low_batt_cut_.load()) return;
        Sample ys = ReadAxisLocked(1);
        Sample ps = ReadAxisLocked(2);
        bool y_stall = EvalAxisLocked(yaw_ax_, ys, now_ms, "yaw");
        bool p_stall = EvalAxisLocked(pitch_ax_, ps, now_ms, "pitch");
        if (y_stall || p_stall) {
            // hold 在当前位，不再向堵转方向施力（同锁内走统一写位出口）
            int hold_y = ys.ok ? ys.pos : yaw_ax_.goal_raw;
            int hold_p = ps.ok ? ps.pos : pitch_ax_.goal_raw;
            WriteGoalLocked(hold_y, hold_p, (hold_y - 460) * 5 / 16,
                            (hold_p - 620) * 5 / 16, 200);
        }
    }

    // 堵转超时解除（5s 无新堵转）：只动状态、不做总线 I/O
    void CheckStallTimeout(uint32_t now_ms) {
        std::lock_guard<std::mutex> lk(bus_mtx_);
        ReleaseStallTimeoutLocked(yaw_ax_, "yaw", now_ms);
        ReleaseStallTimeoutLocked(pitch_ax_, "pitch", now_ms);
    }

    // 扭矩开关状态（§8.2）与卸力/低电量保护
    bool IsTorqueReleased() const { return torque_released_.load(); }
    bool IsLowBattCut() const { return low_batt_cut_.load(); }
    void ReleaseTorque(const char* reason) {
        std::lock_guard<std::mutex> lk(bus_mtx_);
        ReleaseTorqueLocked(reason);
    }
    // true: 卸力且 MoveTo 跳过不写总线；false: 解除（下次 MoveTo 自动重新使能）
    void SetLowBattCut(bool on) {
        std::lock_guard<std::mutex> lk(bus_mtx_);
        if (on) {
            low_batt_cut_ = true;
            ReleaseTorqueLocked("low_batt");
        } else if (low_batt_cut_.exchange(false)) {
            ESP_LOGI("Servo", "[servo] low_batt cut released");
        }
    }

    void PauseScan() {
        if (scan_running_ && idle_timer_) {
            esp_timer_stop(idle_timer_);
            scan_running_ = false;
        }
    }

    void ResumeScan() {
        if (!scan_running_ && idle_timer_) {
            esp_timer_start_periodic(idle_timer_, 10000000);  // 待机扫视间隔 10s（用户设定）
            scan_running_ = true;
        }
    }

    void Center() { MoveTo(0, 30, 600); }

    void SetFaceTracker(FaceTracker* ft) { tracker_ = ft; }

    void Nod(const char* src = "anim")   { RequestAction(HeadAction::kNod, src); }
    void Shake(const char* src = "anim") { RequestAction(HeadAction::kShake, src); }
    void Tilt(const char* src = "anim")  { RequestAction(HeadAction::kTilt, src); }
    void LookAround(const char* src = "anim") { RequestAction(HeadAction::kLookAround, src); }

    bool IsAnimating() const { return anim_running_; }
    // 最近一次下发（MoveTo 记录）的 yaw/pitch，眼-颈协同取"头还要走多少"用
    int LastYawDeg() const { return last_yaw_; }
    int LastPitchDeg() const { return last_pitch_; }
    // 预计动作结束时刻(ms, 32 位回绕安全); 0 = 启动后尚未动作
    uint32_t LastMoveEndMs() const { return last_move_end_ms_; }
    // 舵机停下后电容基线稳定时刻(ms, 32 位回绕安全); 0 = 启动后尚未动作
    uint32_t LastSettleMs() const { return last_settle_ms_; }
    // 人脸跟随是否处于活动状态（需要 FaceTracker 完整类型，定义在类外）
    bool IsTracking() const;
    // 追踪器是否处于跟随状态（已 Resume 未 Pause）
    bool IsTrackerResumed() const;
    // 距上次追踪器 Resume() 的毫秒数；从未恢复过返回很大值
    uint32_t MsSinceTrackerResume() const;
    // 诊断: 当前动作/排队动作(0=无 1=nod 2=shake 3=tilt 4=look_around), 供 self.get_servo_state
    int CurrentAction() const { return (int)anim_action_; }
    int PendingAction() const { return (int)pending_action_; }

    // 动画收尾钩子(由 board 注入 RestoreFaceTracker, 按设备状态恢复跟随/扫视);
    // 仅允许构造期注入一次——动画任务在 core1 读取, 运行期改会数据竞争
    void SetAnimDoneHook(std::function<void()> fn) { on_anim_done_ = std::move(fn); }

    // 诊断用: 读舵机原始位置(无应答返回 -1)。每事务加锁(不跨 vTaskDelay)
    int ReadYawPos()   { std::lock_guard<std::mutex> lk(bus_mtx_); return bus_.ReadPos(1); }
    int ReadPitchPos() { std::lock_guard<std::mutex> lk(bus_mtx_); return bus_.ReadPos(2); }
    // 诊断用: Ping 指定 ID(应答返回 >=0, 无应答 -1), 用于扫总线
    int PingServo(int id) { std::lock_guard<std::mutex> lk(bus_mtx_); return bus_.Ping((u8)id); }
    int ReadPosOf(int id) { std::lock_guard<std::mutex> lk(bus_mtx_); return bus_.ReadPos(id); }

private:
    static void IdleScanCb(void* arg) {
        auto* self = static_cast<StackChanServo*>(arg);
        // 定时器回调与 20ms 触摸轮询共用 esp_timer 任务: 不在这里做 UART I/O(会连带延迟触摸),
        // 投递到主线程执行
        Application::GetInstance().Schedule([self]() {
            // 暂停中跳过；动画/跟随/摸头是否占着姿态字段由仲裁器判定（idle_scan 最低优先级 10）
            if (!self->scan_running_ || self->low_batt_cut_.load()) return;
            if (!fx::Arbiter::Get().Acquire(fx::ClaimOf("idle_scan"), lv_tick_get())) return;
            int yaw = (rand() % 51) - 25;
            int pitch = 25 + (rand() % 11);
            ESP_LOGI("Servo", "[scan] 待机扫视 yaw=%d pitch=%d", yaw, pitch);
            self->MoveTo(yaw, pitch, 3000);  // 扫视动作 3s 走完（用户设定）
        });
    }

    // 请求一次头部动作: 忙则同动作去重、异动作记 pending(动画结束后补做一次)。
    // pending 与闩锁复位必须同临界区, 否则补做动作会被永久搁浅
    // src: 仲裁来源名（默认 "anim"；摸头的倾斜传 "pet" 以与 pet 的 kPose 同源续租）
    void RequestAction(HeadAction a, const char* src = "anim") {
        if (!fx::Arbiter::Get().Acquire(fx::ClaimOf(src), lv_tick_get())) {
            // 被更高优先级持有者（如正在摸头）挡住 → 本次动作不执行
            return;
        }
        bool start = false;
        bool replaced = false;
        HeadAction replaced_old = HeadAction::kNone;
        {
            std::lock_guard<std::mutex> lk(anim_mtx_);
            if (anim_running_) {
                if (a != anim_action_ && a != pending_action_) {
                    if (pending_action_ != HeadAction::kNone) {
                        replaced = true;
                        replaced_old = pending_action_;
                    }
                    pending_action_ = a;
                    pending_src_ = src;
                    ESP_LOGI("Servo", "[anim] 忙(%d) → 动作 %d 排队补做", (int)anim_action_, (int)a);
                } else {
                    ESP_LOGI("Servo", "[anim] 忙(%d) → 忽略重复动作 %d", (int)anim_action_, (int)a);
                }
            } else {
                anim_running_ = true;
                anim_action_ = a;
                anim_src_ = src;
                start = true;
            }
        }
        if (replaced) {
            ESP_LOGW("Servo", "[anim] pending 覆盖 %d → %d", (int)replaced_old, (int)a);
        }
        if (!start) return;
        ESP_LOGI("Servo", "[anim] start %d", (int)a);
        // 锁外建任务(xTaskCreate 会分配内存/可能阻塞)
        if (xTaskCreatePinnedToCore(AnimTaskFunc, "servo_anim", 3072, this, 2, nullptr, 1) != pdPASS) {
            {
                std::lock_guard<std::mutex> lk(anim_mtx_);
                anim_running_ = false;
                anim_action_ = HeadAction::kNone;
                pending_action_ = HeadAction::kNone;
                anim_src_ = "anim";
                pending_src_ = "anim";
            }
            ESP_LOGE("Servo", "[anim] 动画任务创建失败, 闩锁已复位");
            fx::Arbiter::Get().Release(src, lv_tick_get());  // 释放本次申请的姿态字段
            OnAnimDone();  // 失败路径同样恢复跟随/扫视
        }
    }

    static void AnimTaskFunc(void* arg) {
        static_cast<StackChanServo*>(arg)->RunAnimLoop();
        vTaskDelete(nullptr);
    }

    // 这两个函数需要 FaceTracker 的完整类型, 定义放在 FaceTracker 类之后(类外)
    void RunAnimLoop();
    void OnAnimDone();

    // ---- 堵转保护（§8.1）状态与判定 ----
    struct AxisStall {
        int goal_raw = 0;
        int last_pos_raw = -1;
        int last_cur = 0, last_load = 0;
        int confirm = 0;
        bool stalled = false;
        int stall_pos_raw = 0, stall_dir = 0;
        uint32_t stall_ms = 0;
        int raw_min, raw_max, init_min, init_max;
        AxisStall(int mn, int mx) : raw_min(mn), raw_max(mx), init_min(mn), init_max(mx) {}
    };
    struct Sample { int pos = -1, cur = -1, load = -1, temp = -1; bool ok = false; };
    static constexpr int kStallMinTargetDeltaRaw = 8;
    static constexpr int kStallMaxPosDeltaRaw = 1;
    static constexpr int kStallCurrentRise = 80;
    static constexpr int kStallLoadRise = 150;
    static constexpr int kStallCurrentAbs = 350;
    static constexpr int kStallLoadAbs = 650;
    static constexpr int kStallConfirmSamples = 2;
    static constexpr uint32_t kStallTimeoutMs = 5000;

    // bus_mtx_ 内：一次 FeedBack 批量读并解码；无应答返回 ok=false（各项 -1）
    Sample ReadAxisLocked(int id) {
        Sample s;
        if (bus_.FeedBack(id) <= 0) return s;
        s.pos = bus_.ReadPos(-1);
        s.cur = bus_.ReadCurrent(-1);
        s.load = bus_.ReadLoad(-1);
        s.temp = bus_.ReadTemper(-1);
        s.ok = (s.pos >= 0);
        if (!s.ok) s.cur = s.load = s.temp = -1;
        return s;
    }

    // 运行时窗口夹取（bus_mtx_ 内）：stalled 时反向回撤 ≥2°（raw 差 ≥7）立即解除
    int ClampRuntimeLocked(AxisStall& ax, int raw, const char* name) {
        if (ax.stalled && (raw - ax.stall_pos_raw) * ax.stall_dir <= -7) {
            ax.stalled = false;
            ax.raw_min = ax.init_min;
            ax.raw_max = ax.init_max;
            ax.confirm = 0;
            ESP_LOGI("Servo", "[stall] release axis=%s reason=reverse", name);
        }
        if (raw < ax.raw_min) raw = ax.raw_min;
        if (raw > ax.raw_max) raw = ax.raw_max;
        return raw;
    }

    // 写两轴目标（bus_mtx_ 内）：低电量跳过；卸力态先使能扭矩再写位
    void WriteGoalLocked(int yaw_pos, int pitch_pos, int yaw_deg, int pitch_deg, int time_ms) {
        if (low_batt_cut_.load()) return;
        if (torque_released_.load()) {
            int e1 = bus_.EnableTorque(1, 1);
            int e2 = bus_.EnableTorque(2, 1);
            if (e1 <= 0 || e2 <= 0) {
                static int64_t last_warn_us = 0;
                int64_t now_us = esp_timer_get_time();
                if (now_us - last_warn_us > 3000000LL) {
                    last_warn_us = now_us;
                    ESP_LOGW("Servo", "[servo] torque on 无应答 (r=%d,%d)", e1, e2);
                }
            }
            torque_released_ = false;
        }
        int r1 = bus_.WritePos(1, yaw_pos, time_ms, 0);
        int r2 = bus_.WritePos(2, pitch_pos, time_ms, 0);
        if (r1 <= 0 || r2 <= 0) {
            // 限流告警(3s): 指令发出但无应答 = 舵机未上电/接线/ID/波特率问题
            static int64_t last_warn_us = 0;
            int64_t now_us = esp_timer_get_time();
            if (now_us - last_warn_us > 3000000LL) {
                last_warn_us = now_us;
                ESP_LOGW("Servo", "[bus] MoveTo 无应答 yaw=%d pitch=%d (r=%d,%d)", yaw_deg,
                         pitch_deg, r1, r2);
            }
        }
        // 记录最后一次实际下发的位置, 供动画取基准(避免用陈旧的 tracker 值把脑袋拽回)
        last_yaw_ = yaw_deg;
        last_pitch_ = pitch_deg;
        yaw_ax_.goal_raw = yaw_pos;
        pitch_ax_.goal_raw = pitch_pos;
        // 预计动作结束时刻: SI12T 触摸判定据此屏蔽（覆盖移动全程 + 尾部）
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        last_move_end_ms_ = now_ms + (uint32_t)time_ms;
        // 电容触摸基线稳定时刻: 舵机停下后基线仍会漂移, 需要额外的静默期。
        // 与"动作结束时刻"语义不同(time_ms 只是舵机走完动作的时长), 故单独记录。
        last_settle_ms_ = now_ms + (uint32_t)time_ms + kServoBaselineSettleMs;
    }

    // 单轴堵转评估（bus_mtx_ 内，采样已读取）。返回 true 表示本次新判定堵转并收紧窗口
    bool EvalAxisLocked(AxisStall& ax, const Sample& s, uint32_t now_ms, const char* name) {
        if (!s.ok) {  // 无应答 = 未知：清零连续计数，不算堵转
            ax.last_pos_raw = -1;
            ax.confirm = 0;
            return false;
        }
        const int delta = ax.goal_raw - s.pos;
        if (delta <= kStallMinTargetDeltaRaw && delta >= -kStallMinTargetDeltaRaw) {
            ax.confirm = 0;
        } else if (ax.last_pos_raw < 0) {
            ax.confirm = 0;  // 首个有效样本建立基线
        } else {
            int dpos = s.pos - ax.last_pos_raw;
            bool still = (dpos >= -kStallMaxPosDeltaRaw && dpos <= kStallMaxPosDeltaRaw);
            bool rise = (s.cur - ax.last_cur >= kStallCurrentRise) ||
                        (s.load - ax.last_load >= kStallLoadRise) ||
                        s.cur >= kStallCurrentAbs || s.cur <= -kStallCurrentAbs ||
                        s.load >= kStallLoadAbs || s.load <= -kStallLoadAbs;
            if (still && rise) {
                if (ax.confirm < kStallConfirmSamples) ax.confirm++;
            } else {
                ax.confirm = 0;
            }
        }
        ax.last_pos_raw = s.pos;
        ax.last_cur = s.cur;
        ax.last_load = s.load;
        if (ax.confirm < kStallConfirmSamples) return false;
        const int dir = (delta > 0) ? 1 : -1;
        ax.stalled = true;
        ax.stall_dir = dir;
        ax.stall_pos_raw = s.pos;
        ax.stall_ms = now_ms;
        if (dir > 0) ax.raw_max = s.pos; else ax.raw_min = s.pos;
        ax.confirm = 0;
        ESP_LOGW("Servo", "[stall] axis=%s pos=%d goal=%d cur=%d load=%d limit=%d",
                 name, s.pos, ax.goal_raw, s.cur, s.load, dir > 0 ? ax.raw_max : ax.raw_min);
        return true;
    }

    void ReleaseStallTimeoutLocked(AxisStall& ax, const char* name, uint32_t now_ms) {
        if (ax.stalled && (uint32_t)(now_ms - ax.stall_ms) >= kStallTimeoutMs) {
            ax.stalled = false;
            ax.raw_min = ax.init_min;
            ax.raw_max = ax.init_max;
            ax.confirm = 0;
            ESP_LOGI("Servo", "[stall] release axis=%s reason=timeout", name);
        }
    }

    // bus_mtx_ 内：关两路扭矩并置标志；已释放则直接返回
    void ReleaseTorqueLocked(const char* reason) {
        if (torque_released_.load()) return;
        int r1 = bus_.EnableTorque(1, 0);
        int r2 = bus_.EnableTorque(2, 0);
        torque_released_ = true;
        if (r1 <= 0 || r2 <= 0) {
            static int64_t last_warn_us = 0;
            int64_t now_us = esp_timer_get_time();
            if (now_us - last_warn_us > 3000000LL) {
                last_warn_us = now_us;
                ESP_LOGW("Servo", "[servo] torque off (%s) 无应答 (r=%d,%d)", reason, r1, r2);
            }
        } else {
            ESP_LOGI("Servo", "[servo] torque off (%s)", reason);
        }
    }

    SCSCL bus_;
    esp_timer_handle_t idle_timer_ = nullptr;
    FaceTracker* tracker_ = nullptr;
    std::atomic<bool> scan_running_{false};
    std::atomic<bool> anim_running_{false};          // IsAnimating() 跨任务读
    HeadAction anim_action_ = HeadAction::kNone;     // anim_mtx_ 保护
    HeadAction pending_action_ = HeadAction::kNone;  // anim_mtx_ 保护
    const char* anim_src_ = "anim";                  // anim_mtx_ 保护：当前动作的仲裁来源
    const char* pending_src_ = "anim";               // anim_mtx_ 保护：排队动作的仲裁来源
    std::mutex anim_mtx_;  // 仅保护闩锁/排队字段, 绝不跨 MoveTo/vTaskDelay
    std::mutex bus_mtx_;   // 仅保护单次 SCS 事务
    int last_yaw_ = 0, last_pitch_ = 30;             // MoveTo 更新, 供动画取基准
    std::atomic<uint32_t> last_move_end_ms_{0};      // 动作预计结束时刻(ms)，SI12T 屏蔽用
    std::atomic<uint32_t> last_settle_ms_{0};        // 舵机停下后基线稳定时刻(ms)，SI12T 屏蔽用
    AxisStall yaw_ax_{316, 604};    // yaw ±45° 初始 raw 窗口
    AxisStall pitch_ax_{636, 812};  // pitch 5..60° 初始 raw 窗口
    std::atomic<bool> torque_released_{false};
    std::atomic<bool> low_batt_cut_{false};
    std::function<void()> on_anim_done_;
};

class FaceTracker {
    static constexpr int DS_W = 40;
    static constexpr int DS_H = 30;
public:
    void Start(EspVideo* camera, StackChanServo* servo) {
        camera_ = camera;
        servo_ = servo;
        if (!camera_ || !servo_) return;

        memset(prev_frame_, 0, sizeof(prev_frame_));
        paused_ = true;
        xTaskCreatePinnedToCore(TaskFunc, "face_track", 4096, this, 1, &task_, 1);
        ESP_LOGI("FaceTrack", "Started (paused until conversation)");
    }

    // 眼-颈协同（VOR）：把"头还要转多少"（归一化）回调给 avatar 的 SetLookLead。
    // 必须在 Start() 前注入（FaceTracker 任务运行期不再改）。
    void SetLookLeadCallback(std::function<void(float, float)> fn) { look_lead_cb_ = std::move(fn); }

    void Pause(bool resume_scan = true) {
        if (!paused_) {
            paused_ = true;
            tracking_ = false;
            fx::Arbiter::Get().Release("face_track", lv_tick_get());
            if (resume_scan && servo_) servo_->ResumeScan();
            ESP_LOGI("FaceTrack", "Paused (scan=%d)", resume_scan);
        }
    }

    void Resume() {
        if (paused_) {
            paused_ = false;
            has_prev_ = false;
            // 恢复瞬间舵机会开始微动，电容基线被拉偏 → SI12T 可能报假触摸。
            // 记录恢复时刻，供触摸判定侧屏蔽刚恢复的窗口。
            resume_ms_ = (uint32_t)(esp_timer_get_time() / 1000);
            if (servo_) servo_->PauseScan();  // 未 Start(servo_ 为空)时不能被解引用
            ESP_LOGI("FaceTrack", "Resumed");
        }
    }

    bool IsPaused() const { return paused_; }
    // 是否正在跟随移动（内部 tracking_ 标志，而不是"tracker 已恢复"）
    bool IsActivelyTracking() const { return tracking_.load(); }
    // 追踪器"已恢复"（未暂停）——用于判断是否处于追踪期。
    // 不能用 IsActivelyTracking()：它表示"人脸正在移动"，追踪刚恢复、
    // 人脸还没动时为 false，会让触摸判定误以为不在追踪期。
    bool IsResumed() const { return !paused_.load(); }
    // 距上次 Resume() 的毫秒数；从未恢复过返回很大值
    uint32_t MsSinceResume() const {
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (resume_ms_ == 0) return 0xFFFFFFFFu;
        return now_ms - resume_ms_;
    }
    float GetYaw() const { return yaw_; }
    float GetPitch() const { return pitch_; }

private:
    static void TaskFunc(void* arg) {
        auto* self = static_cast<FaceTracker*>(arg);
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(100));
            if (self->paused_ || !self->camera_->IsOk()) continue;
            self->Track();
        }
    }

    void Track() {
        uint8_t cur_frame[DS_W * DS_H];
        int sum_x = 0, sum_y = 0, count = 0;

        bool ok = camera_->PeekFrame([&](const uint8_t* data, size_t len, uint16_t w, uint16_t h) {
            if (w == 0 || h == 0) return;
            int sx = w / DS_W;
            int sy = h / DS_H;
            for (int dy = 0; dy < DS_H; dy++) {
                for (int dx = 0; dx < DS_W; dx++) {
                    int src_offset = (dy * sy * w + dx * sx) * 2;
                    if ((size_t)src_offset >= len) { cur_frame[dy * DS_W + dx] = 0; continue; }
                    cur_frame[dy * DS_W + dx] = data[src_offset];
                }
            }

            if (!has_prev_) return;

            for (int dy = 3; dy < DS_H - 1; dy++) {
                for (int dx = 1; dx < DS_W - 1; dx++) {
                    int idx = dy * DS_W + dx;
                    uint8_t brightness = cur_frame[idx];
                    if (brightness > 200) continue;
                    int diff = abs((int)cur_frame[idx] - (int)prev_frame_[idx]);
                    // 阈值 32：滤掉 GC0308 低光噪声（20 时噪声像素易误触发导致待机乱摇头）
                    if (diff > 32) {
                        sum_x += dx;
                        sum_y += dy;
                        count++;
                    }
                }
            }
        });

        memcpy(prev_frame_, cur_frame, sizeof(prev_frame_));
        if (!has_prev_) { has_prev_ = true; return; }
        if (!ok) return;

        int total_pixels = (DS_W - 2) * (DS_H - 4);
        // 最少 8 像素移动才视为有效运动（噪声是零星像素，人脸/手部是大面积）
        if (count < 8 || count > total_pixels / 3) {
            no_move_count_++;
            if (no_move_count_ > 6 && tracking_) {
                tracking_ = false;
            }
            return;
        }

        no_move_count_ = 0;
        // 姿态/视线仲裁：被更高优先级（摸头/动画）占据时本轮不动
        if (!fx::Arbiter::Get().Acquire(fx::ClaimOf("face_track"), lv_tick_get())) {
            no_move_count_++;
            return;
        }
        if (!tracking_) {
            servo_->PauseScan();
            tracking_ = true;
        }

        float cx = (float)sum_x / count;
        float cy = (float)sum_y / count;
        float target_x = (cx - DS_W / 2.0f) / (DS_W / 2.0f);
        float target_y = (cy - DS_H / 2.0f) / (DS_H / 2.0f);

        smooth_x_ = smooth_x_ * 0.3f + target_x * 0.7f;
        smooth_y_ = smooth_y_ * 0.3f + target_y * 0.7f;

        if (fabsf(smooth_x_) < 0.03f) smooth_x_ = 0;
        if (fabsf(smooth_y_) < 0.03f) smooth_y_ = 0;

        yaw_ -= smooth_x_ * 6.0f;
        pitch_ -= smooth_y_ * 4.0f;
        if (yaw_ < -45) yaw_ = -45;
        if (yaw_ > 45) yaw_ = 45;
        if (pitch_ < 5) pitch_ = 5;
        if (pitch_ > 60) pitch_ = 60;

        if (look_lead_cb_) {
            // 眼先头后：头还要走多少（yaw ±45、pitch 5..60 → ±1 归一化，符号按现有轴）
            const float dy = (yaw_ - (float)servo_->LastYawDeg()) / 45.0f;
            const float dp = (pitch_ - (float)servo_->LastPitchDeg()) / 55.0f;
            look_lead_cb_(-dy * 0.9f, -dp * 0.9f);
        }
        servo_->MoveTo((int)yaw_, (int)pitch_, 150);
    }

    EspVideo* camera_ = nullptr;
    StackChanServo* servo_ = nullptr;
    std::function<void(float, float)> look_lead_cb_;
    TaskHandle_t task_ = nullptr;
    // 默认 true: "未 Start == 已暂停"。默认 false 时 RestoreFaceTracker/SetStatus 的
    // Pause() 会走到 servo_->ResumeScan(), 摄像头不可用(未 Start, servo_ 为空)时直接空指针崩溃
    std::atomic<bool> paused_{true};
    std::atomic<bool> tracking_{false};
    std::atomic<uint32_t> resume_ms_{0};   // 上次 Resume() 时刻(ms)，供触摸判定屏蔽
    bool has_prev_ = false;
    int no_move_count_ = 0;
    float yaw_ = 0.0f;
    float pitch_ = 30.0f;
    float smooth_x_ = 0.0f;
    float smooth_y_ = 0.0f;
    uint8_t prev_frame_[DS_W * DS_H];
};

bool StackChanServo::IsTracking() const {
    // 仅"正在跟随移动"时返回 true。不能用 !IsPaused()：tracker 恢复但静止时
    // get 会用 400ms 短屏蔽窗，而 SI12T 基线尚未从上次移动恢复，导致误判摸头。
    return tracker_ && tracker_->IsActivelyTracking();
}

bool StackChanServo::IsTrackerResumed() const {
    // 追踪器"已恢复"（未暂停）。与 IsTracking() 语义不同：
    //   IsTracking()   = 人脸正在移动（舵机在动）
    //   IsTrackerResumed() = 追踪器处于跟随状态（可能随时动）
    // 触摸判定需要后者：追踪刚恢复、人脸还没动的窗口里，舵机一旦微动
    // 就会拉偏 SI12T 基线。
    return tracker_ && tracker_->IsResumed();
}

uint32_t StackChanServo::MsSinceTrackerResume() const {
    return tracker_ ? tracker_->MsSinceResume() : 0xFFFFFFFFu;
}

// Nod/Shake/Tilt 的实现已内联到 StackChanServo::RequestAction/RunAnimLoop:
// 排队补做 + 同动作去重 + 闩锁失败复位 + 按设备状态恢复跟随(经 SetAnimDoneHook)

void StackChanServo::RunAnimLoop() {
    HeadAction a = anim_action_;
    const char* src = anim_src_;
    if (tracker_) tracker_->Pause(false);  // 让位动画(不恢复扫视)
    PauseScan();                           // 动画期间停待机扫视, 防止 15s 扫视抢舵机
    for (;;) {
        int y = last_yaw_, p = last_pitch_;  // 基准在执行时取, 排队补做不会用过期基准
        if (a == HeadAction::kNod) {
            MoveTo(y, p - 10, 200); vTaskDelay(pdMS_TO_TICKS(250));
            MoveTo(y, p + 5, 200);  vTaskDelay(pdMS_TO_TICKS(250));
            MoveTo(y, p - 8, 200);  vTaskDelay(pdMS_TO_TICKS(250));
            MoveTo(y, p, 300);      vTaskDelay(pdMS_TO_TICKS(300));
        } else if (a == HeadAction::kShake) {
            MoveTo(y - 15, p, 200); vTaskDelay(pdMS_TO_TICKS(250));
            MoveTo(y + 15, p, 200); vTaskDelay(pdMS_TO_TICKS(250));
            MoveTo(y - 10, p, 200); vTaskDelay(pdMS_TO_TICKS(250));
            MoveTo(y, p, 300);      vTaskDelay(pdMS_TO_TICKS(300));
        } else if (a == HeadAction::kLookAround) {
            MoveTo(y - 20, p, 350); vTaskDelay(pdMS_TO_TICKS(450));
            MoveTo(y + 20, p, 350); vTaskDelay(pdMS_TO_TICKS(450));
            MoveTo(y, p, 300);      vTaskDelay(pdMS_TO_TICKS(350));
        } else {  // kTilt
            MoveTo(y + 10, p - 10, 400); vTaskDelay(pdMS_TO_TICKS(1500));
            MoveTo(y, p, 500);           vTaskDelay(pdMS_TO_TICKS(500));
        }

        HeadAction next;
        const char* next_src = src;
        {
            std::lock_guard<std::mutex> lk(anim_mtx_);
            if (pending_action_ != HeadAction::kNone) {
                next = pending_action_;
                pending_action_ = HeadAction::kNone;
                anim_action_ = next;    // 连锁动作: 闩锁保持 true
                anim_src_ = pending_src_;
                next_src = anim_src_;
            } else {
                anim_action_ = HeadAction::kNone;
                anim_running_ = false;  // 与"清 pending"同一临界区
                next = HeadAction::kNone;
            }
        }
        if (next == HeadAction::kNone) break;
        a = next;  // 连锁动作之间不恢复跟随/扫视(否则扫视被重启会抢舵机)
        src = next_src;
        ESP_LOGI("Servo", "[anim] 接续动作 %d", (int)a);
    }
    ESP_LOGI("Servo", "[anim] end");
    // 释放姿态字段（来源是 "pet" 时一并清掉 pet 名下可能尚存的字段；此时 1500 ms 租约通常已过）
    fx::Arbiter::Get().Release(src, lv_tick_get());
    OnAnimDone();  // 锁外调用
}

void StackChanServo::OnAnimDone() {
    if (on_anim_done_) { on_anim_done_(); return; }  // board 注入: 按设备状态恢复
    if (tracker_) { tracker_->Resume(); return; }    // 未注入 hook: 保持旧行为
    ResumeScan();
}


static bool EnableServoPowerViaPy32(i2c_master_bus_handle_t i2c_bus) {
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x6F,
        .scl_speed_hz = 100000,
        .scl_wait_us = 0,
        .flags = { .disable_ack_check = 0 },
    };
    i2c_master_dev_handle_t dev = nullptr;
    esp_err_t err = i2c_master_bus_add_device(i2c_bus, &dev_cfg, &dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PY32: failed to add device: %s", esp_err_to_name(err));
        return false;
    }

    // 写使能位并回读校验；旧实现忽略三次写返回值 → 可能 servo_ok_=true 但 VM_EN 没生效(假成功)
    auto set_bit0 = [&](uint8_t reg, const char* what) -> bool {
        uint8_t v = 0;
        if (i2c_master_transmit_receive(dev, &reg, 1, &v, 1, 200) != ESP_OK) {
            ESP_LOGW(TAG, "PY32 %s 读失败", what);
            return false;
        }
        if (v & 0x01) return true;  // 已使能
        uint8_t buf[2] = {reg, (uint8_t)(v | 0x01)};
        if (i2c_master_transmit(dev, buf, 2, 200) != ESP_OK) {
            ESP_LOGW(TAG, "PY32 %s 写失败", what);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
        v = 0;
        if (i2c_master_transmit_receive(dev, &reg, 1, &v, 1, 200) != ESP_OK || !(v & 0x01)) {
            ESP_LOGW(TAG, "PY32 %s 回读未生效", what);
            return false;
        }
        return true;
    };

    for (int i = 0; i < 10; i++) {
        vTaskDelay(pdMS_TO_TICKS(200));
        uint8_t reg = 0x02;
        uint8_t ver = 0;
        err = i2c_master_transmit_receive(dev, &reg, 1, &ver, 1, 200);
        if (err == ESP_OK && ver != 0 && ver != 0xFF) {
            ESP_LOGI(TAG, "PY32 found! version=%d, enabling VM_EN", ver);
            bool ok = set_bit0(0x03, "VM_EN") & set_bit0(0x09, "VM_EN2") & set_bit0(0x05, "VM_EN3");
            i2c_master_bus_rm_device(dev);
            if (ok) {
                ESP_LOGI(TAG, "Servo power enabled (VM_EN)");
                return true;
            }
            ESP_LOGW(TAG, "PY32 VM_EN 回读未生效, 视为未使能");
            return false;  // 写没生效就不能让 servo_ok_ 变 true
        }
        ESP_LOGD(TAG, "PY32 attempt %d: err=%s ver=0x%02X", i, esp_err_to_name(err), ver);
    }

    ESP_LOGW(TAG, "PY32 not found after 10 attempts");
    i2c_master_bus_rm_device(dev);
    return false;
}

#include "shizhou_avatar.h"


class M5StackAvatarDisplay : public SpiLcdDisplay {
public:
    M5StackAvatarDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                          int width, int height, int offset_x, int offset_y,
                          bool mirror_x, bool mirror_y, bool swap_xy)
        : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y, mirror_x, mirror_y, swap_xy),
          canvas_w_(width), canvas_h_(height) {
        esp_timer_create_args_t args = {};
        args.callback = &M5StackAvatarDisplay::InitTimerCallback;
        args.arg = this;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "avatar_init";
        args.skip_unhandled_events = true;
        esp_timer_create(&args, &avatar_init_timer_);
        esp_timer_start_periodic(avatar_init_timer_, 500000);

        esp_timer_create_args_t idle_args = {};
        idle_args.callback = &M5StackAvatarDisplay::IdleTimerCallback;
        idle_args.arg = this;
        idle_args.dispatch_method = ESP_TIMER_TASK;
        idle_args.name = "avatar_idle";
        idle_args.skip_unhandled_events = true;
        esp_timer_create(&idle_args, &idle_timer_);
    }

    void SetFaceTracker(FaceTracker* ft) { face_tracker_ = ft; }
    void SetServo(StackChanServo* s) { servo_ = s; }
    void SetLedUpdater(std::function<void(const char*)> fn) { led_updater_ = std::move(fn); }

    void OnPetted() {
        if (!avatar_.IsReady()) return;
        DisplayLockGuard lock(this);
        shizhou_avatar::Overlay o;
        o.heart_eyes = true;
        o.cheek_blush = true;
        // 仲裁：申请 pet 的 kFace|kOverlay|kLook|kPose（prio 70，租约 1500 ms）；
        // 失败（被更高优先级挡住）→ 不进摸头。成功时 LvglAvatar 记下进入前的表情/叠加。
        if (!avatar_.ApplyFace("pet", shizhou_avatar::Expression::Loving, o)) return;
        SetActiveLocked(true);
        BumpIdleTimerLocked();
        if (servo_) {
            // PollTouchpad/si12t 跑在非主线程: 舵机动作统一排到主线程, 与表情/IR 路径共用同一队列
            // 摸头的倾斜以 "pet" 身份申请 kPose（同源续租，不会被自己的 pet 占用挡住）
            Application::GetInstance().Schedule([this]() { if (servo_) servo_->Tilt("pet"); });
        }
    }

    // 眼-颈协同：FaceTracker（core1 任务）经此把 look lead 目标送进 avatar（只写原子，不碰画布）
    void SetLookLead(float h, float v) { avatar_.SetLookLead(h, v); }

    // 切换表情呈现方式：false=程序化表情脸，true=环形 HUD
    // 返回 false 表示 HUD 初始化失败（静态层分配不成功），此时保留表情脸
    bool SetHudMode(bool on) {
        DisplayLockGuard lock(this);
        if (!on) {
            avatar_.DisableHud();
            ApplyHudCleanMode();
            return true;
        }
        if (!avatar_.EnableHud()) {
            ESP_LOGE(TAG, "HUD init failed, keep face mode");
            return false;
        }
        ESP_LOGI(TAG, "HUD mode ON");
        ApplyHudCleanMode();
        return true;
    }

    bool HudMode() const { return hud_mode_requested_ || avatar_.HudMode(); }

    // 当前是否真的在渲染 HUD。触摸/摸头路径用这个而不是 hud_mode_requested_：
    // HUD 静态层分配失败退回表情脸时，摸头仍应正常说话。
    bool HudActive() const { return avatar_.HudMode(); }

    // 按实际渲染方式应用纯净模式与省电暂停。调用方必须已持有显示锁。
    void ApplyHudCleanMode() {
        const bool hud = avatar_.HudMode();
        SetHudCleanModeLocked(hud);
        avatar_.SetPaused(hud && power_save_);
    }

    // 省电状态变化：既有行为（清字幕 + sleepy/neutral 表情）照旧，
    // HUD 模式下额外冻结帧刷新，唤醒后恢复。
    void SetPowerSaveMode(bool on) override {
        LvglDisplay::SetPowerSaveMode(on);
        DisplayLockGuard lock(this);
        power_save_ = on;
        ApplyHudCleanMode();
    }


    // 请求的呈现方式（来自 NVS / MCP），画布就绪后生效
    bool hud_mode_requested_ = false;

    // 记录请求；真正的接管在画布就绪时（TryInitAvatar）完成
    void RequestHudMode(bool on) { hud_mode_requested_ = on; }

    void SetEmotion(const char* emotion) override {
        SetEmotionFrom("tts_emotion", emotion);
    }

    // src: 仲裁来源名——协议/系统路径为 "tts_emotion"(50)；MCP self.face.set_emotion
    // 为 "mcp_emotion"(60)（能压过 TTS），由板级工具显式指定。
    void SetEmotionFrom(const char* src, const char* emotion) {
        SpiLcdDisplay::SetEmotion(emotion);
        // 头部动作与情绪灯不再受 avatar 就绪状态影响: avatar 首帧需 153KB PSRAM,
        // 分配失败会每 500ms 重试且可能整轮开机不就绪, 原来会把表情驱动的点头/摇头整段丢弃。
        // 本函数可能来自 WS 协议任务/esp_timer 任务/主线程 → 舵机动作统一排到主线程串行化
        if (servo_ && emotion) {
            std::string e = emotion;  // 必须拷贝: emotion 常指向调用方的临时缓冲
            Application::GetInstance().Schedule([this, e]() {
                if (!servo_) return;
                if (e == "happy" || e == "loving" || e == "laughing" ||
                    e == "confident" || e == "winking" || e == "delicious") {
                    servo_->Nod();
                } else if (e == "sad" || e == "confused" ||
                           e == "angry" || e == "shocked") {
                    servo_->Shake();
                }
            });
        }
        // 情绪灯联动（与 SetStatus 对齐：不被 avatar 就绪状态挡住）
        if (led_updater_) led_updater_(emotion);
        DisplayLockGuard lock(this);
        HideEmojiBoxLocked();
        if (!avatar_.IsReady()) return;
        // 仲裁：HUD 激活时也照常 ApplyFace（状态照存，退出 HUD 时是最新表情）
        avatar_.ApplyFace(src, shizhou_avatar::MapEmotion(emotion),
                          shizhou_avatar::OverlayFor(emotion));
        if (emotion && strcmp(emotion, "sleepy") == 0) {
            // 只暂停扫视，不再隐藏顶栏/状态栏（官方行为：常显）
            if (face_tracker_) face_tracker_->Pause(false);
            if (servo_) servo_->PauseScan();
        }
    }

    void SetPreviewImage(std::unique_ptr<LvglImage> image) override {
        SpiLcdDisplay::SetPreviewImage(std::move(image));
        DisplayLockGuard lock(this);
        HideEmojiBoxLocked();
    }

    void SetChatMessage(const char* role, const char* content) override {
        SpiLcdDisplay::SetChatMessage(role, content);
        DisplayLockGuard lock(this);
        if (!avatar_.IsReady()) return;
        bool meaningful = role && content && content[0] != '\0'
            && (strcmp(role, "user") == 0 || strcmp(role, "assistant") == 0);
        if (meaningful) {
            SetActiveLocked(true);
            BumpIdleTimerLocked();
        }
        if (role && content && content[0] != '\0' && strcmp(role, "assistant") == 0) {
            size_t n = strlen(content);
            uint32_t ms = (uint32_t)(n * 120);
            if (ms < 800) ms = 800;
            if (ms > 15000) ms = 15000;
            avatar_.StartSpeaking(ms);
        } else if (role && (strcmp(role, "user") == 0 || strcmp(role, "system") == 0)) {
            avatar_.StopSpeaking();
        }
    }

    void SetStatus(const char* status) override {
        SpiLcdDisplay::SetStatus(status);
        // 灯光随状态变化——LED 独立于表情画布，avatar 未就绪也要亮
        if (led_updater_) led_updater_("");
        // 跟随/暂停跟设备状态走，与 avatar 就绪无关（否则 avatar 未就绪时聆听也不跟随）
        auto state = Application::GetInstance().GetDeviceState();
        if (state == kDeviceStateListening || state == kDeviceStateSpeaking) {
            if (face_tracker_) face_tracker_->Resume();
        } else if (state == kDeviceStateIdle) {
            if (face_tracker_) face_tracker_->Pause();
        }
        if (!status || !avatar_.IsReady()) return;
        DisplayLockGuard lock(this);
        bool is_active = (strstr(status, "聆听")
                       || strstr(status, "说话")
                       || strstr(status, "思考")
                       || strstr(status, "连接")
                       || strstr(status, "Listening")
                       || strstr(status, "Speaking")
                       || strstr(status, "Thinking")
                       || strstr(status, "Connecting"));
        if (is_active) {
            SetActiveLocked(true);
            BumpIdleTimerLocked();
        }
    }

private:
    shizhou_avatar::LvglAvatar avatar_;
    FaceTracker* face_tracker_ = nullptr;
    StackChanServo* servo_ = nullptr;
    std::function<void(const char*)> led_updater_;
    esp_timer_handle_t avatar_init_timer_ = nullptr;
    esp_timer_handle_t idle_timer_ = nullptr;
    bool active_mode_ = false;
    bool power_save_ = false;  // 省电状态（HUD 下据此冻结帧刷新）
    int canvas_w_ = 320;
    int canvas_h_ = 240;
    static constexpr uint64_t IDLE_TIMEOUT_US = 8 * 1000 * 1000;

    void HideEmojiBoxLocked() {
        if (avatar_.IsReady() && emoji_box_) {
            lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    void SetActiveLocked(bool active) {
        // 官方行为：顶栏(WiFi/电池)与状态文字常显，空闲不再隐藏；
        // inactive 分支仅保留状态位，face_tracker 由 SetStatus 按设备状态控制
        if (active == active_mode_) return;
        active_mode_ = active;
        if (active) {
            if (top_bar_)    lv_obj_remove_flag(top_bar_, LV_OBJ_FLAG_HIDDEN);
            // HUD 纯净模式下 status_bar_ 必须保持隐藏，否则状态一变就又把文字显出来
            if (status_bar_ && !hud_clean_mode_) {
                lv_obj_remove_flag(status_bar_, LV_OBJ_FLAG_HIDDEN);
            }
            if (face_tracker_) face_tracker_->Resume();
        }
    }

    void BumpIdleTimerLocked() {
        if (!idle_timer_) return;
        esp_timer_stop(idle_timer_);
        esp_timer_start_once(idle_timer_, IDLE_TIMEOUT_US);
    }

    static void IdleTimerCallback(void* arg) {
        auto self = static_cast<M5StackAvatarDisplay*>(arg);
        DisplayLockGuard lock(self);
        self->SetActiveLocked(false);
        // face_tracker 由 SetStatus 跟设备状态联动控制，这里只管 UI 顶栏隐藏
    }

    static void InitTimerCallback(void* arg) {
        auto self = static_cast<M5StackAvatarDisplay*>(arg);
        self->TryInitAvatar();
    }

    void TryInitAvatar() {
        DisplayLockGuard lock(this);
        if (avatar_.IsReady()) return;
        lv_obj_t* screen = lv_screen_active();
        if (screen == nullptr) return;
        if (container_ == nullptr) return;

        bool ok = avatar_.Init(screen, canvas_w_, canvas_h_);
        if (!ok) return;

        // 画布就绪后按持久化的呈现方式接管：hud 模式启用环形 HUD，face 模式保持表情脸
        if (hud_mode_requested_) {
            if (avatar_.EnableHud()) {
                ESP_LOGI(TAG, "HUD mode enabled from NVS");
            } else {
                ESP_LOGE(TAG, "HUD init failed, fallback to face mode");
            }
        }
        // 开机恢复路径绕过了 SetHudMode，纯净模式必须在这里补上
        ApplyHudCleanMode();

        lv_obj_set_style_bg_opa(container_, LV_OPA_TRANSP, 0);
        if (content_) lv_obj_set_style_bg_opa(content_, LV_OPA_TRANSP, 0);
        if (emoji_box_) {
            lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        }
        // 顶栏/状态栏保持可见（官方行为：常显）

        if (avatar_init_timer_) {
            esp_timer_stop(avatar_init_timer_);
            esp_timer_delete(avatar_init_timer_);
            avatar_init_timer_ = nullptr;
        }
    }
};

#include "board_drivers.h"


namespace {

// 交互灵敏度参数：默认值保持既有行为（touch_confirm_frames 除外，见方案）
constexpr int kBehTouchFramesDefault    = 2;
constexpr int kBehTouchFramesMin        = 1;
constexpr int kBehTouchFramesMax        = 5;
constexpr int kBehTouchCooldownDefault  = 5;
constexpr int kBehTouchCooldownMin      = 0;
constexpr int kBehTouchCooldownMax      = 60;
constexpr int kBehMotionThreshDefault   = 30;   // 单位 0.01g（30 = 0.30g）
constexpr int kBehMotionThreshMin       = 15;
constexpr int kBehMotionThreshMax       = 80;
constexpr int kBehShakePeaksDefault     = 2;
constexpr int kBehShakePeaksMin         = 3;   // 下限 3: 1 秒内 2 个峰值极易被舵机/桌面震动凑出来
constexpr int kBehShakePeaksMax         = 5;
constexpr int kBehMotionCooldownDefault = 120;
constexpr int kBehMotionCooldownMin     = 0;
constexpr int kBehMotionCooldownMax     = 600;
constexpr int kBehTouchGuardDefault     = 1500;  // 舵机动作后触摸屏蔽窗(ms)
constexpr int kBehTouchGuardMin         = 0;
constexpr int kBehTouchGuardMax         = 5000;
constexpr int kBehTouchGuardTrackingMs = 800;  // 人脸追踪期(舵机持续微动)触摸屏蔽窗(ms)
constexpr uint32_t kTrackerResumeGuardMs = 1000;  // 追踪器刚恢复后的触摸屏蔽窗(ms)
constexpr int kBehMotionGuardMs    = 500;  // 舵机活动期动作判定屏蔽窗(ms)

struct BehaviorCfg {
    int  touch_confirm_frames = kBehTouchFramesDefault;    // NVS: touch_frames
    int  touch_cooldown_s     = kBehTouchCooldownDefault;  // NVS: touch_cool_s
    int  touch_guard_ms       = kBehTouchGuardDefault;     // NVS: touch_guard_ms
    bool touch_guard_skip_tracking = false;                // NVS: guard_track
    bool pet_enabled          = true;                      // NVS: pet_en
    int  motion_thresh_cg     = kBehMotionThreshDefault;   // NVS: motion_cg
    int  shake_peaks          = kBehShakePeaksDefault;     // NVS: shake_peaks
    int  motion_cooldown_s    = kBehMotionCooldownDefault; // NVS: motion_cool_s
    bool shake_enabled        = true;                      // NVS: shake_en
    bool servo_idle_release   = true;                      // NVS: servo_idle_rel
};

inline int ClampInt(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

}  // namespace

class M5StackCoreS3Board : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Pmic* pmic_;
    Aw9523* aw9523_;
    Ft6336* ft6336_;
    LcdDisplay* display_;
    EspVideo* camera_;
    StackChanServo servo_;
    FaceTracker face_tracker_;
    esp_timer_handle_t touchpad_timer_;
    esp_timer_handle_t batt_timer_ = nullptr;
    PowerSaveTimer* power_save_timer_;
    bool py32_found_ = false;
    // ---- PY32 持久 I2C 设备句柄（控 LED + 其他扩展）----
    i2c_master_dev_handle_t py32_dev_ = nullptr;
    std::atomic<bool> led_manual_{false};
    // ---- §8 板级维护状态 ----
    std::atomic<bool> low_batt_cut_{false};      // 低电量保护：卸力 + 灭灯
    std::atomic<bool> body_look_active_{false};   // self.body.look 租约生效中（到期回中）
    std::atomic<bool> body_lights_active_{false}; // self.body.lights 租约生效中（到期恢复自动）
    std::atomic<bool> led_env_pending_{false};    // 已排队一帧 LED 包络刷新
    std::atomic<bool> stall_poll_pending_{false}; // 已排队一次堵转采样
    std::atomic<bool> torque_pending_{false};     // 已排队一次空闲卸力
    uint32_t maint_tick_ = 0;                     // 20ms 维护 tick 计数（esp_timer 任务）
    // ---- BMI270 (IMU) ----
    i2c_master_dev_handle_t bmi_i2c_dev_ = nullptr;
    struct bmi2_dev bmi_dev_storage_ = {};
    bmi270_handle_t bmi_handle_ = nullptr;
    TaskHandle_t motion_task_ = nullptr;
    int64_t last_motion_trigger_us_ = 0;
    // ---- 早安 cron ----
    TaskHandle_t morning_task_ = nullptr;
    int last_greeting_day_ = -1;  // 上次触发的日期（tm_yday），跨日 reset
    // ---- SI12T 3 区触摸 ----
    i2c_master_bus_handle_t si12t_bus_ = nullptr;
    i2c_master_dev_handle_t si12t_dev_ = nullptr;
    TaskHandle_t si12t_task_ = nullptr;
    uint8_t si12t_last_state_ = 0;
    // ---- 可持久化交互灵敏度配置（NVS namespace "behav"）----
    BehaviorCfg beh_;
    mutable std::mutex beh_mutex_;  // MCP 协议任务写，动作/触摸任务读

    BehaviorCfg SnapshotBehavior() const {
        std::lock_guard<std::mutex> lock(beh_mutex_);
        return beh_;
    }
    bool servo_ok_ = false;
    bool low_batt_warned_ = false;
    bool exit_sleep_pending_ = false;
    bool face_tracker_started_ = false;   // 人脸跟随是否已 Start(未 Start 时 RestoreFaceTracker 不能操作 tracker)
    std::atomic<bool> power_save_sleeping_{false};  // 省电休眠中: 动画收尾不恢复待机扫视(否则黑屏下乱动)
    int64_t wakeup_grace_until_ms_ = 0;  // 唤醒后触摸抑制期的截止时间戳（ms）
    // ---- 触摸状态机（成员变量，替代 PollTouchpad 内的 static 局部）----
    bool was_touched_ = false;
    int64_t touch_start_time_ = 0;
    int touch_start_x_ = 0, touch_start_y_ = 0;
    int touch_last_x_ = 0, touch_last_y_ = 0;
    int touch_total_move_ = 0;
    bool pet_triggered_ = false;
    bool pending_single_release_ = false;
    int64_t pending_single_release_time_ = 0;
    esp_timer_handle_t pan_restore_timer_ = nullptr;  // 云台转向后恢复人脸跟随
    // ---- SD 卡（TF，SPI 模式，与 LCD 共用 SPI3 总线）----
    stackchan_sd::SdCard sd_card_;

    // ---- 交互灵敏度配置：NVS 读写（Settings 局部作用域，析构时 commit）----
    void LoadBehaviorCfg() {
        std::lock_guard<std::mutex> lock(beh_mutex_);
        Settings s("behav");  // 只读；namespace 不存在时 handle=0，Get* 返回默认值
        beh_.touch_confirm_frames = ClampInt(
            s.GetInt("touch_frames", kBehTouchFramesDefault), kBehTouchFramesMin, kBehTouchFramesMax);
        beh_.touch_cooldown_s = ClampInt(
            s.GetInt("touch_cool_s", kBehTouchCooldownDefault), kBehTouchCooldownMin, kBehTouchCooldownMax);
        beh_.touch_guard_ms = ClampInt(
            s.GetInt("touch_guard_ms", kBehTouchGuardDefault), kBehTouchGuardMin, kBehTouchGuardMax);
        beh_.touch_guard_skip_tracking = s.GetBool("guard_track", false);
        beh_.pet_enabled = s.GetBool("pet_en", true);
        beh_.motion_thresh_cg = ClampInt(
            s.GetInt("motion_cg", kBehMotionThreshDefault), kBehMotionThreshMin, kBehMotionThreshMax);
        beh_.shake_peaks = ClampInt(
            s.GetInt("shake_peaks", kBehShakePeaksDefault), kBehShakePeaksMin, kBehShakePeaksMax);
        beh_.motion_cooldown_s = ClampInt(
            s.GetInt("motion_cool_s", kBehMotionCooldownDefault), kBehMotionCooldownMin, kBehMotionCooldownMax);
        beh_.shake_enabled = s.GetBool("shake_en", true);
        beh_.servo_idle_release = s.GetBool("servo_idle_rel", true);

        ESP_LOGI(TAG, "behavior cfg: touch_frames=%d touch_cool=%ds guard=%dms track_guard=%d pet=%d motion_cg=%d shake_peaks=%d motion_cool=%ds shake=%d idle_rel=%d",
                 beh_.touch_confirm_frames, beh_.touch_cooldown_s, beh_.touch_guard_ms,
                 (int)beh_.touch_guard_skip_tracking, (int)beh_.pet_enabled,
                 beh_.motion_thresh_cg, beh_.shake_peaks, beh_.motion_cooldown_s,
                 (int)beh_.shake_enabled, (int)beh_.servo_idle_release);
    }

    void SaveBehaviorCfg() {
        const BehaviorCfg cfg = SnapshotBehavior();
        Settings s("behav", true);
        s.SetInt("touch_frames", cfg.touch_confirm_frames);
        s.SetInt("touch_cool_s", cfg.touch_cooldown_s);
        s.SetInt("touch_guard_ms", cfg.touch_guard_ms);
        s.SetBool("guard_track", cfg.touch_guard_skip_tracking);
        s.SetBool("pet_en", cfg.pet_enabled);
        s.SetInt("motion_cg", cfg.motion_thresh_cg);
        s.SetInt("shake_peaks", cfg.shake_peaks);
        s.SetInt("motion_cool_s", cfg.motion_cooldown_s);
        s.SetBool("shake_en", cfg.shake_enabled);
        s.SetBool("servo_idle_rel", cfg.servo_idle_release);
        ESP_LOGI(TAG, "behavior cfg saved");
    }

    cJSON* BehaviorCfgToJson() const {
        const BehaviorCfg cfg = SnapshotBehavior();
        cJSON* j = cJSON_CreateObject();
        cJSON_AddNumberToObject(j, "touch_confirm_frames", cfg.touch_confirm_frames);
        cJSON_AddNumberToObject(j, "touch_cooldown_s", cfg.touch_cooldown_s);
        cJSON_AddNumberToObject(j, "touch_guard_ms", cfg.touch_guard_ms);
        cJSON_AddBoolToObject(j, "touch_guard_skip_tracking", cfg.touch_guard_skip_tracking);
        cJSON_AddBoolToObject(j, "pet_enabled", cfg.pet_enabled);
        cJSON_AddNumberToObject(j, "motion_thresh_cg", cfg.motion_thresh_cg);
        cJSON_AddNumberToObject(j, "shake_peaks", cfg.shake_peaks);
        cJSON_AddNumberToObject(j, "motion_cooldown_s", cfg.motion_cooldown_s);
        cJSON_AddBoolToObject(j, "shake_enabled", cfg.shake_enabled);
        cJSON_AddBoolToObject(j, "servo_idle_release", cfg.servo_idle_release);
        return j;  // 所有权交给 McpTool::Call（打印后释放）
    }

    void InitializeBmi270() {
        // BMI270 实际在 0x69（不是 SDK 默认的 0x68），自己用 IDF i2c API + 底层 bmi270_init 绕过硬编码
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = 0x69,
            .scl_speed_hz = 400000,
        };
        if (i2c_master_bus_add_device(i2c_bus_, &dev_cfg, &bmi_i2c_dev_) != ESP_OK) {
            ESP_LOGW(TAG, "BMI270: add i2c device failed");
            return;
        }

        // 自己构造 bmi2_dev：用我们的 i2c_master_dev_handle 作为 intf_ptr，read/write 走 0x69
        bmi_dev_storage_.intf = BMI2_I2C_INTF;
        bmi_dev_storage_.intf_ptr = bmi_i2c_dev_;
        bmi_dev_storage_.read = Bmi270I2cRead;
        bmi_dev_storage_.write = Bmi270I2cWrite;
        bmi_dev_storage_.delay_us = Bmi270DelayUs;
        bmi_dev_storage_.read_write_len = 256;
        bmi_dev_storage_.config_file_ptr = bmi270_config_file;
        bmi_dev_storage_.dummy_byte = 0;

        int8_t rslt = bmi270_init(&bmi_dev_storage_);
        if (rslt != BMI2_OK) {
            ESP_LOGW(TAG, "bmi270_init failed: %d", rslt);
            return;
        }
        ESP_LOGI(TAG, "BMI270 initialized (custom driver @ 0x69, chip_id=0x%02X)", bmi_dev_storage_.chip_id);

        bmi_handle_ = &bmi_dev_storage_;

        const uint8_t sens_list[] = {BMI2_ACCEL};
        rslt = bmi270_sensor_enable(sens_list, 1, bmi_handle_);
        if (rslt != BMI2_OK) {
            ESP_LOGW(TAG, "bmi270_sensor_enable failed: %d", rslt);
            bmi_handle_ = nullptr;
            return;
        }
        ESP_LOGI(TAG, "BMI270 accel enabled");

        xTaskCreatePinnedToCore(MotionTaskFunc, "motion", 4096, this, 1, &motion_task_, 1);
    }

    static void MotionTaskFunc(void* arg) {
        static_cast<M5StackCoreS3Board*>(arg)->MotionLoop();
        vTaskDelete(nullptr);
    }

    void MotionLoop() {
        // 算法：每 100ms 读一次 accel，magnitude 偏离 1g 算"动"
        //   - 1 秒内出现配置的尖峰数 → 摇晃
        //   - 连续 ≥5 个样本（500ms）持续偏离 → 抱起
        //   - 触发后 disarm，必须连续静止 2 秒（20 个样本）才 re-arm
        //   - 阈值 / 尖峰数 / 冷却均来自 beh_，运行时可通过 MCP 调整
        const int64_t SHAKE_WINDOW_US = 1000 * 1000;
        const int LIFT_SAMPLES_TO_TRIGGER = 5;
        const int STILL_SAMPLES_TO_REARM = 20;     // 2 秒静止即可重新武装

        int lift_count = 0;
        int still_count = 0;
        bool armed = true;
        int64_t shake_peak_times[8] = {0};
        int shake_idx = 0;
        int log_counter = 0;
        float last_ax = 0, last_ay = 0, last_az = 0;
        bool last_valid = false;

        while (true) {
            vTaskDelay(pdMS_TO_TICKS(100));
            if (!bmi_handle_) continue;

            // 运行时配置快照：100ms 周期，经互斥锁取得一致副本
            const BehaviorCfg beh = SnapshotBehavior();
            const float   motion_threshold       = beh.motion_thresh_cg / 100.0f;
            const int     shake_peaks_to_trigger = beh.shake_peaks;
            const int64_t global_cooldown_us     = (int64_t)beh.motion_cooldown_s * 1000000LL;
            const bool    shake_enabled          = beh.shake_enabled;

            struct bmi2_sens_data accel;
            int8_t rd = bmi2_get_sensor_data(&accel, bmi_handle_);
            if (rd != BMI2_OK) {
                if (++log_counter >= 10) {
                    log_counter = 0;
                    ESP_LOGW(TAG, "motion: bmi2_get_sensor_data err=%d", rd);
                }
                continue;
            }

            // BMI270 SDK 默认 ±8g 量程，int16 raw，1g ≈ 4096
            float ax = (float)accel.acc.x / 4096.0f;
            float ay = (float)accel.acc.y / 4096.0f;
            float az = (float)accel.acc.z / 4096.0f;
            float mag = sqrtf(ax * ax + ay * ay + az * az);

            // 用"轴变化率"检测动作（旋转/摇晃只改变各轴分量但不改变 mag）
            float delta = 0.0f;
            if (last_valid) {
                float dx = ax - last_ax;
                float dy = ay - last_ay;
                float dz = az - last_az;
                delta = sqrtf(dx * dx + dy * dy + dz * dz);
            }
            last_ax = ax; last_ay = ay; last_az = az; last_valid = true;

            // 舵机自身动作（人脸追踪/待机扫视/点头摇头）会带来加速度尖峰，
            // 不区分的话设备只是"转头"就会被判成"摇一摇"→ 自发给服务器发消息 →
            // 表现为"没喊唤醒词也自己回复"。舵机活动期把阈值放大到 3 倍，
            // 只把明显的大幅晃动当成摇一摇。
            int64_t now = esp_timer_get_time();
            const uint32_t now_ms = (uint32_t)(now / 1000);
            const uint32_t move_end_ms = servo_.LastMoveEndMs();
            const int since_move_end_ms = (int)(int32_t)(uint32_t)(now_ms - move_end_ms);  // 舵机仍在移动时为负
            const bool servo_busy = move_end_ms != 0 && since_move_end_ms < kBehMotionGuardMs;
            const float effective_threshold = servo_busy ? motion_threshold * 3.0f : motion_threshold;

            // 动 = 轴变化大 OR magnitude 偏离 1g 大
            bool moving = (delta > effective_threshold) || (fabsf(mag - 1.0f) > effective_threshold);
            (void)log_counter;  // 诊断 log 已禁用

            if (!moving) {
                still_count++;
                if (still_count >= STILL_SAMPLES_TO_REARM) armed = true;
                lift_count = 0;
                // 注：不再逐帧清空尖峰记录——短暂停顿会误杀正在累计的摇晃，
                // 过期尖峰由 1 秒时间窗自然过滤
                continue;
            }

            still_count = 0;
            if (!shake_enabled) {
                // 总开关关闭：保留静止 re-arm 维护，但清掉瞬态累计，
                // 避免重新开启时用关闭期间的旧尖峰/抬升计数立即触发
                lift_count = 0;
                for (int i = 0; i < 8; i++) shake_peak_times[i] = 0;
                continue;
            }
            if (!armed) continue;  // 已触发过，等静止 re-arm
            // 全局冷却：冷却期内任何情况都不再触发
            if (last_motion_trigger_us_ != 0 && (now - last_motion_trigger_us_) < global_cooldown_us) continue;

            // 摇晃检测：1 秒内累计达到配置的尖峰数
            shake_peak_times[shake_idx % 8] = now;
            shake_idx++;
            int peak_count = 0;
            for (int i = 0; i < 8; i++) {
                if (shake_peak_times[i] > 0 &&
                    (now - shake_peak_times[i]) < SHAKE_WINDOW_US) {
                    peak_count++;
                }
            }
            if (peak_count >= shake_peaks_to_trigger) {
                armed = false;
                lift_count = 0;
                last_motion_trigger_us_ = now;
                for (int i = 0; i < 8; i++) shake_peak_times[i] = 0;
                SendUserMessage(PickRandom(ShakePool()));
                continue;
            }

            // 抱起检测：连续 ≥5 个样本持续偏离
            lift_count++;
            if (lift_count >= LIFT_SAMPLES_TO_TRIGGER) {
                armed = false;
                lift_count = 0;
                last_motion_trigger_us_ = now;
                SendUserMessage(PickRandom(LiftPool()));
            }
        }
    }

    void InitializeMorningGreeting() {
        // 设置北京时间时区——SNTP 启动延后到 task 内（等 WiFi/lwip 起来）
        setenv("TZ", "CST-8", 1);
        tzset();
        xTaskCreatePinnedToCore(MorningTaskFunc, "morning", 3072, this, 1, &morning_task_, 1);
    }

    static void MorningTaskFunc(void* arg) {
        static_cast<M5StackCoreS3Board*>(arg)->MorningLoop();
        vTaskDelete(nullptr);
    }

    // HTTP 时间同步兜底：SNTP(UDP) 可能被网络限制，用自建服务器 http 的
    // Date 响应头同步系统时间。仅在系统时间无效（<2023）时执行。
    void SyncTimeViaHttp() {
        if (time(nullptr) >= 1700000000) return;  // 时间已有效则跳过
        auto network = GetNetwork();
        if (network == nullptr) return;
        auto http = network->CreateHttp(0);
        http->SetTimeout(5000);
        if (http->Open("GET", CONFIG_OTA_LAN_URL)) {
            std::string date = http->GetResponseHeader("Date");
            http->Close();
            if (!date.empty()) {
                struct tm tm = {};
                // 格式如: "Wed, 20 Aug 2026 09:30:00 GMT"
                if (strptime(date.c_str(), "%a, %d %b %Y %H:%M:%S GMT", &tm) != nullptr) {
                    // tm 是 GMT；mktime 按本地时区(CST-8)解释，减 8h 转回 UTC 时间戳
                    time_t t = mktime(&tm) - 8 * 3600;
                    if (t > 1700000000) {
                        struct timeval tv = {t, 0};
                        settimeofday(&tv, nullptr);
                        ESP_LOGI(TAG, "Time synced via HTTP Date header: %s", date.c_str());
                        return;
                    }
                }
            }
            ESP_LOGW(TAG, "HTTP time sync failed (no valid Date header)");
        } else {
            ESP_LOGW(TAG, "HTTP time sync failed (cannot reach %s)", CONFIG_OTA_LAN_URL);
        }
    }

    void MorningLoop() {
        // 工作日早 7:50（容差 7:50-7:55）触发一次"早安+天气"

        // 等 WiFi/lwip 起来再启动 SNTP（构造函数早期 init SNTP 会导致 tcpip mbox assert）
        vTaskDelay(pdMS_TO_TICKS(20000));
        if (!esp_sntp_enabled()) {
            esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
            esp_sntp_setservername(0, "ntp.aliyun.com");
            esp_sntp_setservername(1, "ntp.tencent.com");
            esp_sntp_setservername(2, "ntp.ntsc.ac.cn");   // 国家授时中心
            esp_sntp_setservername(3, "cn.pool.ntp.org");
            esp_sntp_init();
            ESP_LOGI(TAG, "SNTP started (delayed)");
        }
        // HTTP 时间兜底：SNTP(UDP 123)可能被网络限制，改用自建服务器
        // （http 可达）的 Date 响应头同步系统时间（https 证书校验需要正确时间）
        SyncTimeViaHttp();

        while (true) {
            vTaskDelay(pdMS_TO_TICKS(60000));  // 每分钟检查一次

            time_t now;
            struct tm tm_now;
            time(&now);
            localtime_r(&now, &tm_now);

            // NTP 还没同步成功（默认年是 1970）— 跳过
            if (tm_now.tm_year + 1900 < 2025) continue;

            int wday = tm_now.tm_wday;  // 0=周日, 1=周一, ..., 6=周六
            if (wday < 1 || wday > 5) continue;  // 只在工作日

            if (tm_now.tm_hour != 7) continue;
            if (tm_now.tm_min < 50 || tm_now.tm_min > 55) continue;

            if (last_greeting_day_ == tm_now.tm_yday) continue;  // 今天已触发过
            last_greeting_day_ = tm_now.tm_yday;

            ESP_LOGI(TAG, "Morning greeting trigger at %02d:%02d wday=%d",
                     tm_now.tm_hour, tm_now.tm_min, wday);
            SendUserMessage("早安时间");
        }
    }

    // ---- PY32 IO Expander 控 WS2812 RGB LED ×12 ----
    // 协议（来自 M5Stack/StackChan-BSP）:
    //   REG_LED_CFG  (0x24): 低6位=LED数量, bit6=1 触发刷新
    //   REG_LED_RAM  (0x30+): 颜色数据起点，每颗 LED 2 字节 RGB565 little-endian

    void InitializePy32LedDevice() {
        // 幂等：构造函数与 ServoRecoveryLoop 都可能调用，重复 add_device 会
        // 泄漏旧句柄并覆盖 py32_dev_
        if (py32_dev_ != nullptr) return;
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = 0x6F,
            .scl_speed_hz = 100000,
        };
        if (i2c_master_bus_add_device(i2c_bus_, &dev_cfg, &py32_dev_) != ESP_OK) {
            ESP_LOGW(TAG, "PY32 LED: add device failed");
            py32_dev_ = nullptr;
            return;
        }
        // 设 LED 数量 = 12
        uint8_t cmd[2] = {0x24, 12};
        i2c_master_transmit(py32_dev_, cmd, 2, 200);
        // 初始化时关灯，状态变化时才点亮
        uint16_t off[12] = {};
        Py32SetLedFrame(off, 12);
        ESP_LOGI(TAG, "PY32 LED ready (12 LEDs, off)");
    }

    bool Py32WriteRegBlock(uint8_t reg, const uint8_t* data, size_t len) {
        if (!py32_dev_) return false;
        static uint8_t buf[80];
        if (len + 1 > sizeof(buf)) return false;
        buf[0] = reg;
        memcpy(buf + 1, data, len);
        return i2c_master_transmit(py32_dev_, buf, len + 1, 200) == ESP_OK;
    }

    bool Py32SetLedFrame(const uint16_t* rgb565_colors, size_t count) {
        if (!py32_dev_) return false;
        if (count > 12) count = 12;
        uint8_t data[24];
        for (size_t i = 0; i < count; i++) {
            data[i * 2]     = rgb565_colors[i] & 0xFF;
            data[i * 2 + 1] = (rgb565_colors[i] >> 8) & 0xFF;
        }
        bool ok1 = Py32WriteRegBlock(0x30, data, count * 2);
        uint8_t refresh = (uint8_t)(count | 0x40);
        bool ok2 = Py32WriteRegBlock(0x24, &refresh, 1);
        return ok1 && ok2;
    }

    static uint16_t Rgb888To565(uint8_t r, uint8_t g, uint8_t b) {
        return ((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3);
    }

    bool IsLowBattCut() const { return low_batt_cut_.load(); }

    // 状态灯（Speaking 橙 / Listening 绿 / 其他灭）；手动灯与低电量灭灯优先。
    // 原构造函数内联 lambda 抽出为方法，供低电量解除与 body_lights 到期时主动刷新。
    void UpdateStatusLed(const char* emotion) {
        (void)emotion;  // 状态灯只看设备状态
        if (!py32_dev_ || led_manual_ || low_batt_cut_.load()) return;
        auto state = Application::GetInstance().GetDeviceState();
        uint16_t color = 0;
        if (state == kDeviceStateSpeaking) {
            color = Rgb888To565(255, 120, 0);   // 说话：橙色
        } else if (state == kDeviceStateListening) {
            color = Rgb888To565(0, 255, 0);      // 聆听：绿色
        }
        ESP_LOGI(TAG, "[led] state=%d manual=%d py32=%d color=0x%04x",
                 (int)state, (int)led_manual_, (int)(py32_dev_ != nullptr), color);
        bool ok = false;
        if (color != 0) {
            uint16_t colors[12];
            for (int i = 0; i < 12; i++) colors[i] = color;
            ok = Py32SetLedFrame(colors, 12);
        } else {
            uint16_t off[12] = {};
            ok = Py32SetLedFrame(off, 12);       // 待机：灭
        }
        if (!ok) {
            ESP_LOGE(TAG, "[led] Py32SetLedFrame FAILED (i2c write error)");
        }
    }

    // §8.3 说话灯语：80ms 一帧，亮度随共享语音包络单调变化；静音保持最低可见亮度
    void UpdateLedEnvelopeFrame() {
        if (!py32_dev_ || led_manual_ || low_batt_cut_.load()) return;
        if (Application::GetInstance().GetDeviceState() != kDeviceStateSpeaking) return;
        float env = stackchan::OutputEnvelope().load(std::memory_order_relaxed);
        if (env < 0.0f) env = 0.0f;
        if (env > 1.0f) env = 1.0f;
        const float scale = 0.25f + 0.75f * env;
        const uint16_t color = Rgb888To565((uint8_t)(255.0f * scale),
                                           (uint8_t)(120.0f * scale), 0);
        uint16_t colors[12];
        for (int i = 0; i < 12; i++) colors[i] = color;
        Py32SetLedFrame(colors, 12);
    }

    // ---- SI12T 3 区触摸（在主 I2C 总线 0x68 上）----
    void InitializeSi12T() {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = 0x68,
            .scl_speed_hz = 100000,
        };
        if (i2c_master_bus_add_device(i2c_bus_, &dev_cfg, &si12t_dev_) != ESP_OK) {
            ESP_LOGW(TAG, "SI12T: add device failed");
            si12t_dev_ = nullptr;
            return;
        }
        // 初始化序列（来自 M5Stack StackChan-BSP src/drivers/Si12T/Si12T.cpp begin()）
        Si12tWriteReg(0x0A, 0x00);  // REF_RST1
        Si12tWriteReg(0x0C, 0x00);  // CH_HOLD1
        Si12tWriteReg(0x0E, 0x00);  // CAL_HOLD1
        Si12tWriteReg(0x0B, 0x00);  // REF_RST2
        Si12tWriteReg(0x0D, 0x00);  // CH_HOLD2
        Si12tWriteReg(0x0F, 0x00);  // CAL_HOLD2
        Si12tWriteReg(0x09, 0x0F);  // CTRL2 reset
        vTaskDelay(pdMS_TO_TICKS(10));
        Si12tWriteReg(0x09, 0x07);  // CTRL2 normal
        Si12tWriteReg(0x08, 0x22);  // CTRL1
        for (uint8_t reg = 0x02; reg <= 0x07; reg++) {
            Si12tWriteReg(reg, 0xCC);  // M5Stack BSP recommended, better EMI resistance
        }
        ESP_LOGI(TAG, "SI12T 3-zone touch initialized");

        xTaskCreatePinnedToCore(Si12tTaskFunc, "si12t", 3072, this, 1, &si12t_task_, 1);
    }

    bool Si12tWriteReg(uint8_t reg, uint8_t val) {
        if (!si12t_dev_) return false;
        uint8_t buf[2] = {reg, val};
        return i2c_master_transmit(si12t_dev_, buf, 2, 200) == ESP_OK;
    }

    uint8_t Si12tReadReg(uint8_t reg) {
        if (!si12t_dev_) return 0;
        uint8_t val = 0;
        i2c_master_transmit_receive(si12t_dev_, &reg, 1, &val, 1, 200);
        return val;
    }

    static void Si12tTaskFunc(void* arg) {
        static_cast<M5StackCoreS3Board*>(arg)->Si12tLoop();
        vTaskDelete(nullptr);
    }

    void Si12tLoop() {
        vTaskDelay(pdMS_TO_TICKS(12000));  // wait for chip FTC (10s fast calibration)
        si12t_last_state_ = si12t_dev_ ? Si12tReadReg(0x10) : 0;

        int64_t last_touch_time = 0;
        uint8_t touch_streak[3] = {0};  // 每区连续有效帧计数（去抖）
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(100));
            if (!si12t_dev_) continue;
            uint8_t out = Si12tReadReg(0x10);
            int64_t now = esp_timer_get_time();
            const BehaviorCfg beh = SnapshotBehavior();

            // 诊断：原始寄存器一变就打一条（稳定时静默，复现时能看到读数怎么变的）。
            // 必须放在 guard 判断之前，否则被屏蔽期间的读数变化会漏掉。
            if (out != si12t_last_state_) {
                ESP_LOGI(TAG, "si12t reg 0x10: 0x%02x -> 0x%02x (z0=%d z1=%d z2=%d)",
                         si12t_last_state_, out, out & 0x03, (out >> 2) & 0x03,
                         (out >> 4) & 0x03);
            }

            if (!beh.pet_enabled) {
                // 总开关关闭：不识别触摸，但仍更新边沿状态，重新开启时不会误判
                touch_streak[0] = touch_streak[1] = touch_streak[2] = 0;
                si12t_last_state_ = out;
                continue;
            }

            // 舵机动作期间/刚结束时，马达启停与机构位移会把 SI12T 采样基线拉偏，
            // 这段窗口内不参与触摸判定。
            //
            // 用"基线稳定时刻"(LastSettleMs) 而非"动作结束时刻": 舵机停下后
            // 电容基线仍会继续漂移一段时间，只按动作结束判定会在基线未稳时误判摸头。
            //
            // 注意：人脸追踪期间舵机会持续微动(MoveTo 直写总线，不走动画循环)，
            // 基线被拉偏后"转头"会被判成"摸头"→ 自发给服务器发消息 → 设备自己回复。
            // 因此追踪期同样要屏蔽，只是窗口取短一些(等基线重新稳定即可)，
            // 以免把"真的摸头"也一起屏蔽掉。
            const uint32_t now_ms = (uint32_t)(now / 1000);
            const uint32_t settle_ms = servo_.LastSettleMs();
            const int since_settle_ms = (int)(int32_t)(uint32_t)(now_ms - settle_ms);
            // 追踪期判定用"追踪器已恢复"而非"人脸正在移动"(IsTracking):
            // 后者在"追踪刚恢复、人脸还没动"的窗口里为 false，会让这段最容易
            // 出假触摸的时段被当成"不在追踪期"而失去保护。
            const bool tracking = servo_.IsTrackerResumed();
            const int guard_ms = tracking
                ? (beh.touch_guard_skip_tracking ? beh.touch_guard_ms
                                                 : kBehTouchGuardTrackingMs)
                : beh.touch_guard_ms;
            const bool servo_recent = guard_ms > 0 && settle_ms != 0 &&
                                      since_settle_ms < guard_ms;
            // 追踪器刚恢复的窗口：Resume() 之后舵机会开始跟随微动，
            // SI12T 基线尚未重新稳定，此时的触摸一律不认。
            const uint32_t since_resume_ms = servo_.MsSinceTrackerResume();
            const bool tracker_just_resumed = since_resume_ms < kTrackerResumeGuardMs;
            // 设备自身发声时喇叭震动会扰动电容基线，播报期间不判定摸头
            const bool speaking = Application::GetInstance().GetDeviceState() ==
                                  kDeviceStateSpeaking;
            const bool guard_now = servo_.IsAnimating() || servo_recent || speaking ||
                                   tracker_just_resumed;
            if (guard_now) {
                // 必须同步边沿状态并清空去抖计数，避免屏蔽结束时补一个假上升沿
                touch_streak[0] = touch_streak[1] = touch_streak[2] = 0;
                si12t_last_state_ = out;
                continue;
            }

            const int confirm_frames = beh.touch_confirm_frames;
            const int64_t cooldown_us = (int64_t)beh.touch_cooldown_s * 1000000LL;
            for (int zone = 0; zone < 3; zone++) {
                uint8_t cur = (out >> (zone * 2)) & 0x03;
                uint8_t prev = (si12t_last_state_ >> (zone * 2)) & 0x03;
                if (cur == 0) {
                    touch_streak[zone] = 0;
                    continue;
                }
                if (prev == 0) {
                    touch_streak[zone] = 1;  // 上升沿才开始计数
                } else if (touch_streak[zone] > 0) {
                    touch_streak[zone]++;
                }
                if (touch_streak[zone] < confirm_frames) continue;

                // 去抖已满足：无论冷却是否允许都消费掉本次触摸，
                // 避免按住手指在冷却结束后补触发
                touch_streak[zone] = 0;
                if (now - last_touch_time <= cooldown_us) continue;

                // 本地反馈：爱心表情 + 舵机歪头（不等服务器）
                auto* avatar_disp = display_
                                        ? static_cast<M5StackAvatarDisplay*>(display_)
                                        : nullptr;
                if (avatar_disp) {
                    avatar_disp->OnPetted();
                }
                // HUD 模式下摸头只做本地反应，不发给服务器，避免触发 LLM 回复
                // 省电（待机）模式下同样只做本地反应：待机时背光 PWM 已降到 50%、
                // 灯环熄灭，SI12T 的电容基线会漂移，实测会出现数百毫秒的
                // 假"触摸"读数（无人碰头也会连续 5 帧非零）→ 若发给服务器
                // 就会自己开始一轮对话，正是"没人喊它却自己醒了"。
                if (avatar_disp && avatar_disp->HudActive()) {
                    ESP_LOGI(TAG, "SI12T touch -> HUD local only (frames=%d cooldown=%ds)",
                             confirm_frames, beh.touch_cooldown_s);
                } else if (power_save_sleeping_.load()) {
                    // 省电态：唤醒设备（本地反应已由 OnPetted 给出），但不发服务器。
                    // 触摸正是唤醒手势，这里必须唤醒；只是不发起对话。
                    ESP_LOGI(TAG, "SI12T touch -> power-save local only (frames=%d)",
                             confirm_frames);
                    if (power_save_timer_) power_save_timer_->WakeUp();
                } else {
                    static const char* msgs[] = {
                        "主人摸了摸土豆的头",
                        "主人揉了揉土豆的头顶",
                        "主人轻拍土豆的脑袋",
                        "主人蹭了蹭土豆的额头",
                        "主人戳了戳土豆的脑门",
                        "主人抚摸土豆的头发",
                        "主人理了理土豆的头发",
                    };
                    const char* msg = msgs[esp_random() % 7];
                    ESP_LOGI(TAG, "SI12T touch -> %s (frames=%d cooldown=%ds)",
                             msg, confirm_frames, beh.touch_cooldown_s);
                    SendUserMessage(msg);
                }
                last_touch_time = now;
                touch_streak[0] = touch_streak[1] = touch_streak[2] = 0;
                break;
            }
            si12t_last_state_ = out;
        }
    }

    void RegisterLedMcpTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.led.set_color",
            "Set the LED ring color. Use this when the user asks to change the light color. Args: r,g,b (0-255 each).",
            PropertyList({
                Property("r", kPropertyTypeInteger, 0, 255),
                Property("g", kPropertyTypeInteger, 0, 255),
                Property("b", kPropertyTypeInteger, 0, 255),
            }),
            [this](const PropertyList& props) -> ReturnValue {
                uint8_t r = props["r"].value<int>();
                uint8_t g = props["g"].value<int>();
                uint8_t b = props["b"].value<int>();
                // 旧工具接管：释放 body_lights 租约，避免到期逻辑覆盖
                fx::Arbiter::Get().Release("body_lights", lv_tick_get());
                body_lights_active_ = false;
                uint16_t color = Rgb888To565(r, g, b);
                uint16_t colors[12];
                for (int i = 0; i < 12; i++) colors[i] = color;
                Py32SetLedFrame(colors, 12);
                led_manual_ = true;
                ESP_LOGI(TAG, "MCP set LED color: r=%d g=%d b=%d", r, g, b);
                return true;
            });
        mcp.AddTool("self.led.turn_off",
            "Turn off the LED ring light.",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                fx::Arbiter::Get().Release("body_lights", lv_tick_get());
                body_lights_active_ = false;
                uint16_t off[12] = {};
                Py32SetLedFrame(off, 12);
                led_manual_ = true;
                ESP_LOGI(TAG, "MCP LED off");
                return true;
            });
        mcp.AddTool("self.led.auto",
            "Set LED back to automatic emotion-based color mode.",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                fx::Arbiter::Get().Release("body_lights", lv_tick_get());
                body_lights_active_ = false;
                led_manual_ = false;
                UpdateStatusLed("");
                ESP_LOGI(TAG, "MCP LED auto mode");
                return true;
            });
    }

    // 读取持久化的呈现方式。画布尚未就绪，这里只记录请求，
    // 实际接管在 TryInitAvatar() 里做。
    void LoadFaceMode() {
        Settings s("display", false);
        std::string mode = s.GetString("face_mode", "face");
        face_mode_hud_ = (mode == "hud");
        ESP_LOGI(TAG, "face mode: %s", face_mode_hud_ ? "hud" : "face");
    }

    // 板级持有的呈现方式（face / hud）
    bool face_mode_hud_ = false;

    // ---- 呈现方式（表情脸 / 环形 HUD）MCP 工具（LLM 可见，走普通 AddTool）----
    void RegisterFaceModeMcpTools() {
        auto& mcp = McpServer::GetInstance();

        mcp.AddTool("self.screen.set_face_mode",
            "Switch the avatar rendering between the classic facial expression "
            "renderer ('face') and the ring-shaped HUD renderer ('hud'). "
            "The HUD shows a static tick ring, a guide ring, 8 progress arc "
            "segments and a centre glow dot matrix that reacts to speech volume. "
            "Use 'face' for the default look; use 'hud' for a dashboard-style "
            "display while the device is talking.",
            PropertyList({Property("mode", kPropertyTypeString)}),
            [this](const PropertyList& props) -> ReturnValue {
                std::string mode = props["mode"].value<std::string>();
                if (mode != "face" && mode != "hud") {
                    return std::string("mode 必须是 face 或 hud");
                }
                bool want_hud = (mode == "hud");
                // 持久化，重启后保持
                {
                    Settings s("display", true);
                    s.SetString("face_mode", mode);
                }
                face_mode_hud_ = want_hud;
                auto* avatar_display = static_cast<M5StackAvatarDisplay*>(display_);
                avatar_display->RequestHudMode(want_hud);
                if (want_hud) {
                    if (!avatar_display->SetHudMode(true)) {
                        return std::string("HUD 初始化失败（内存不足），已保留表情脸");
                    }
                } else {
                    avatar_display->SetHudMode(false);
                    ESP_LOGI(TAG, "face mode");
                }
                return std::string("已切换到 ") + mode + " 模式";
            });

        mcp.AddTool("self.screen.get_face_mode",
            "Get the current avatar rendering mode ('face' or 'hud').",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                return std::string(face_mode_hud_ ? "hud" : "face");
            });
    }

    // ---- 设备自描述 MCP 工具（「附三」契约，字段名 / caps 名称不要改）----
    // 服务端会拿这个工具的返回覆盖 data/devices/<mac>.json（desc_source: manual → device）。
    void RegisterDeviceDescribeMcpTool() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.device.describe",
            "Device self-description (JSON).",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                // caps 只用契约约定的 9 个名称；servo/camera 按运行期可用性声明
                const char* servo_cap = servo_ok_ ? "\"servo.pan_tilt\"," : "";
                const char* cam_cap =
                    (camera_ && camera_->IsOk()) ? "\"camera.gc0308\"," : "";
                char caps[176];
                snprintf(caps, sizeof(caps),
                         "%s%s\"touch.head_si12t\",\"touch.screen_ft6336\","
                         "\"imu.bmi270\",\"audio.play\",\"audio.mic\","
                         "\"ui.panel\",\"ui.modes\"", servo_cap, cam_cap);
                char buf[768];
                snprintf(buf, sizeof(buf),
                    "{\"schema\":1,\"device_family\":\"neal-gadget\","
                    "\"model_id\":\"neal-stackchan-cores3\","
                    "\"model_name\":\"StackChan (CoreS3 + K151 servo)\","
                    "\"fw_version\":\"%s\","
                    "\"ui\":{\"panel\":\"ili9342\",\"width\":320,\"height\":240,"
                    "\"modes\":[\"face\",\"hud\"]},"
                    "\"caps\":[%s],"
                    "\"limits\":{\"yaw_deg\":[-45,45],\"pitch_deg\":[5,60]},"
                    "\"guide\":\"%s\",\"face_mode\":\"%s\"}",
                    esp_app_get_description()->version, caps, DeviceGuideText(),
                    face_mode_hud_ ? "hud" : "face");
                return std::string(buf);
            });
    }

    // ---- 动效仲裁诊断 MCP 工具（只读，不每帧打印日志）----
    void RegisterFxMcpTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.fx.get_claims",
            "Read-only fx claims: field -> owner, lease ms.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                static const struct { fx::Field field; const char* name; } kFields[] = {
                    {fx::kFace, "face"},     {fx::kOverlay, "overlay"},
                    {fx::kLook, "look"},     {fx::kMouth, "mouth"},
                    {fx::kPose, "pose"},     {fx::kLed, "led"},
                    {fx::kRender, "render"},
                };
                cJSON* json = cJSON_CreateObject();
                const uint32_t now = lv_tick_get();
                for (const auto& f : kFields) {
                    fx::FieldStatus st = fx::Arbiter::Get().Status(f.field, now);
                    cJSON* item = cJSON_CreateObject();
                    cJSON_AddStringToObject(item, "owner", st.owner);
                    cJSON_AddNumberToObject(item, "ttl_ms", st.ttl_left_ms);
                    cJSON_AddItemToObject(json, f.name, item);
                }
                return json;
            });
    }

    // ---- §8.4 语义化身体命令（旧 self.servo.* / self.led.* 保留）----
    // 所有新工具共用一个 std::function 工厂（只生成一个 lambda 类型：
    // 每个 lambda 类型都会带来 typeinfo + mangled name + manager + invoke 的 flash 开销）
    enum ToolId : int { kToolTelemetry = 0, kToolBodyLook, kToolBodyGesture, kToolBodyLights };

    std::function<ReturnValue(const PropertyList&)> ToolHandler(int id) {
        return [this, id](const PropertyList& props) -> ReturnValue {
            return ToolCall(id, props);
        };
    }

    ReturnValue ToolCall(int id, const PropertyList& props) {
        switch (id) {
            case kToolTelemetry: {
                if (!servo_ok_) return std::string("servo not available (UART init failed)");
                StackChanServo::Telemetry t = servo_.ReadTelemetry();
                char buf[192];
                snprintf(buf, sizeof(buf),
                         "{\"yaw\":{\"pos\":%d,\"load\":%d,\"current\":%d,\"temp\":%d},"
                         "\"pitch\":{\"pos\":%d,\"load\":%d,\"current\":%d,\"temp\":%d}}",
                         t.yaw.pos, t.yaw.load, t.yaw.current, t.yaw.temp,
                         t.pitch.pos, t.pitch.load, t.pitch.current, t.pitch.temp);
                ESP_LOGI(TAG, "[mcp] servo.telemetry -> %s", buf);
                return std::string(buf);
            }
            case kToolBodyLook: {
                if (!servo_ok_) return std::string("servo not available");
                int yaw = props["yaw"].value<int>();
                int pitch = props["pitch"].value<int>();
                int hold_s = props["hold_s"].value<int>();
                int move_ms = props["move_ms"].value<int>();
                int ey = ClampInt(ClampInt(yaw, -80, 80), -45, 45);
                int ep = ClampInt(ClampInt(pitch, -15, 55), 5, 60);
                bool clamped = (ey != yaw) || (ep != pitch);
                fx::Claim c = fx::ClaimOf("body_look");
                c.ttl_ms = (uint32_t)hold_s * 1000u;
                if (!fx::Arbiter::Get().Acquire(c, lv_tick_get())) {
                    char buf[96];
                    snprintf(buf, sizeof(buf),
                             "{\"ok\":false,\"error\":\"busy\",\"owner\":\"%s\"}",
                             fx::Arbiter::Get().Owner(fx::kPose));
                    return std::string(buf);
                }
                body_look_active_ = true;
                PostMain(kOpLookMove, ey, ep, move_ms);
                char buf[128];
                snprintf(buf, sizeof(buf),
                         "{\"ok\":true,\"yaw\":%d,\"pitch\":%d,\"clamped\":%s,"
                         "\"hold_s\":%d,\"move_ms\":%d}",
                         ey, ep, clamped ? "true" : "false", hold_s, move_ms);
                ESP_LOGI(TAG, "[mcp] body.look -> %s", buf);
                return std::string(buf);
            }
            case kToolBodyGesture: {
                if (!servo_ok_) return std::string("servo not available");
                std::string name = props["name"].value<std::string>();
                int act = -1;
                if (name == "nod") act = 0;
                else if (name == "shake") act = 1;
                else if (name == "look_around") act = 2;
                if (act < 0) {
                    return std::string("invalid gesture: ") + name +
                           " (valid: nod, shake, look_around)";
                }
                PostMain(kOpGesture, act);
                return true;
            }
            case kToolBodyLights: {
                if (!py32_dev_) return std::string("led not available");
                int r = props["r"].value<int>();
                int g = props["g"].value<int>();
                int b = props["b"].value<int>();
                int hold_s = props["hold_s"].value<int>();
                fx::Claim c = fx::ClaimOf("body_lights");
                c.ttl_ms = (uint32_t)hold_s * 1000u;
                if (!fx::Arbiter::Get().Acquire(c, lv_tick_get())) {
                    return std::string("led busy: ") + fx::Arbiter::Get().Owner(fx::kLed);
                }
                body_lights_active_ = true;
                PostMain(kOpLedColor, Rgb888To565((uint8_t)r, (uint8_t)g, (uint8_t)b));
                ESP_LOGI(TAG, "[mcp] body.lights r=%d g=%d b=%d hold_s=%d", r, g, b, hold_s);
                return true;
            }
            default:
                return std::string("unknown tool");
        }
    }

    void RegisterBodyMcpTools() {
        auto& mcp = McpServer::GetInstance();

        // self.body.look：角度先按 Muse 口径（-80..80 / -15..55）再夹回硬件窗口 ±45 / 5..60
        mcp.AddTool("self.body.look",
            "Turn the head. yaw -80..80, pitch -15..55 (clamped to hardware). "
            "hold_s: seconds before auto-center (default 2, 0 = stay). "
            "move_ms: move duration (default 400).",
            PropertyList({
                Property("yaw", kPropertyTypeInteger, -360, 360),
                Property("pitch", kPropertyTypeInteger, -180, 180),
                Property("hold_s", kPropertyTypeInteger, 2, 0, 300),
                Property("move_ms", kPropertyTypeInteger, 400, 50, 3000),
            }),
            ToolHandler(kToolBodyLook));

        // self.body.gesture：nod / shake / look_around（来源 body_gesture，kPose 50）
        mcp.AddTool("self.body.gesture",
            "Play a head gesture: nod, shake, or look_around.",
            PropertyList({Property("name", kPropertyTypeString)}),
            ToolHandler(kToolBodyGesture));

        // self.body.lights：kLed 租约，hold_s=0 常驻；到期恢复自动灯
        mcp.AddTool("self.body.lights",
            "Set the LED ring color (r,g,b 0-255). hold_s: seconds before auto LED "
            "(default 0 = stay).",
            PropertyList({
                Property("r", kPropertyTypeInteger, 0, 255),
                Property("g", kPropertyTypeInteger, 0, 255),
                Property("b", kPropertyTypeInteger, 0, 255),
                Property("hold_s", kPropertyTypeInteger, 0, 0, 3600),
            }),
            ToolHandler(kToolBodyLights));
    }

    // ---- 交互灵敏度配置 MCP 工具（LLM 可见，走普通 AddTool）----
    void RegisterBehaviorMcpTools() {
        auto& mcp = McpServer::GetInstance();

        mcp.AddTool("self.behavior.get_config",
            "Get the touch/pet and motion/shake behavior configuration. "
            "Returns: touch_confirm_frames, touch_cooldown_s, touch_guard_ms, "
            "touch_guard_skip_tracking, pet_enabled, motion_thresh_cg, shake_peaks, "
            "motion_cooldown_s, shake_enabled, servo_idle_release.",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                return BehaviorCfgToJson();
            });

        mcp.AddTool("self.behavior.set",
            "Update interaction sensitivity. Omit a field (or pass -1 for integers) to keep it unchanged. "
            "touch_confirm_frames: 1-5 consecutive 100ms polls; touch_cooldown_s: 0-60; "
            "touch_guard_ms: 0-5000 ms touch suppression after any servo movement; "
            "touch_guard_skip_tracking: bool, while face tracking is active use the full "
            "touch_guard_ms window instead of the short 400ms one (face tracking moves the "
            "head continuously and shifts the touch sensor baseline); "
            "pet_enabled: bool (head touch + screen long-press); motion_thresh_cg: 15-80 (0.15-0.80g); "
            "shake_peaks: 3-5 peaks within 1s; motion_cooldown_s: 0-600; shake_enabled: bool; "
            "servo_idle_release: bool (release servo torque when idle). "
            "Returns the full updated configuration.",
            PropertyList({
                Property("touch_confirm_frames", kPropertyTypeInteger, -1, -1, kBehTouchFramesMax),
                Property("touch_cooldown_s",     kPropertyTypeInteger, -1, -1, kBehTouchCooldownMax),
                Property("touch_guard_ms",       kPropertyTypeInteger, -1, -1, kBehTouchGuardMax),
                Property("touch_guard_skip_tracking", kPropertyTypeBoolean, false),
                Property("pet_enabled",          kPropertyTypeBoolean, false),
                Property("motion_thresh_cg",     kPropertyTypeInteger, -1, -1, kBehMotionThreshMax),
                Property("shake_peaks",          kPropertyTypeInteger, -1, -1, kBehShakePeaksMax),
                Property("motion_cooldown_s",    kPropertyTypeInteger, -1, -1, kBehMotionCooldownMax),
                Property("shake_enabled",        kPropertyTypeBoolean, false),
                Property("servo_idle_release",   kPropertyTypeBoolean, false),
            }),
            [this](const PropertyList& props) -> ReturnValue {
                {
                std::lock_guard<std::mutex> lock(beh_mutex_);
                auto apply_int = [&](const char* name, int lo, int hi, int& field) {
                    int v = props[name].value<int>();
                    if (v >= 0) field = ClampInt(v, lo, hi);
                };
                apply_int("touch_confirm_frames", kBehTouchFramesMin, kBehTouchFramesMax,
                          beh_.touch_confirm_frames);
                apply_int("touch_cooldown_s", kBehTouchCooldownMin, kBehTouchCooldownMax,
                          beh_.touch_cooldown_s);
                apply_int("touch_guard_ms", kBehTouchGuardMin, kBehTouchGuardMax,
                          beh_.touch_guard_ms);
                if (props["touch_guard_skip_tracking"].provided()) {
                    beh_.touch_guard_skip_tracking = props["touch_guard_skip_tracking"].value<bool>();
                }
                if (props["pet_enabled"].provided()) {
                    beh_.pet_enabled = props["pet_enabled"].value<bool>();
                }
                apply_int("motion_thresh_cg", kBehMotionThreshMin, kBehMotionThreshMax,
                          beh_.motion_thresh_cg);
                apply_int("shake_peaks", kBehShakePeaksMin, kBehShakePeaksMax,
                          beh_.shake_peaks);
                apply_int("motion_cooldown_s", kBehMotionCooldownMin, kBehMotionCooldownMax,
                          beh_.motion_cooldown_s);
                if (props["shake_enabled"].provided()) {
                    beh_.shake_enabled = props["shake_enabled"].value<bool>();
                }
                if (props["servo_idle_release"].provided()) {
                    beh_.servo_idle_release = props["servo_idle_release"].value<bool>();
                }
                }  // 释放 beh_mutex_

                SaveBehaviorCfg();
                const BehaviorCfg cfg = SnapshotBehavior();
                ESP_LOGI(TAG, "MCP behavior.set applied: touch_frames=%d touch_cool=%ds guard=%dms track_guard=%d pet=%d motion_cg=%d shake_peaks=%d motion_cool=%ds shake=%d idle_rel=%d",
                         cfg.touch_confirm_frames, cfg.touch_cooldown_s, cfg.touch_guard_ms,
                         (int)cfg.touch_guard_skip_tracking, (int)cfg.pet_enabled,
                         cfg.motion_thresh_cg, cfg.shake_peaks, cfg.motion_cooldown_s,
                         (int)cfg.shake_enabled, (int)cfg.servo_idle_release);
                return BehaviorCfgToJson();
            });
    }

    // 眼-颈协同：把 FaceTracker 的 look lead 回调接到显示层（必须在 Start() 前调用）
    void AttachLookLeadToDisplay(M5StackAvatarDisplay* avatar_display) {
        face_tracker_.SetLookLeadCallback([avatar_display](float h, float v) {
            if (avatar_display != nullptr) avatar_display->SetLookLead(h, v);
        });
    }

    // ---- 人脸跟随/待机扫视恢复 ----
    // 按设备状态恢复"跟随/待机扫视"。幂等：动画收尾 / RS-4 定时器可反复调用。
    // 只读状态机 + 操作 FaceTracker/esp_timer；禁止触碰 display/LVGL（动画任务不持显示锁）
    void RestoreFaceTracker() {
        auto state = Application::GetInstance().GetDeviceState();
        if (!face_tracker_started_) {
            // 无人脸跟随(摄像头不可用/舵机未就绪): 只按需恢复待机扫视
            if (servo_ok_ && !power_save_sleeping_) servo_.ResumeScan();
            return;
        }
        if (state == kDeviceStateListening || state == kDeviceStateSpeaking) {
            face_tracker_.Resume();          // 内部会 PauseScan()
        } else {
            face_tracker_.Pause(false);      // 已暂停时为 no-op, 故下面显式恢复扫视
            if (servo_ok_ && !power_save_sleeping_) servo_.ResumeScan();
        }
    }

    // ---- 动作/表情 MCP 工具（源自 stackchan-mcp 引入评估）----
    // 板级能力全部现成（Nod/Shake/Center/SetEmotion），仅需暴露给 LLM
    void RegisterActionMcpTools() {
        auto& mcp = McpServer::GetInstance();

        // self.servo.nod —— 点头
        mcp.AddTool("self.servo.nod",
                    "Nod the head once. Use for greetings, agreement, thanks, or positive "
                    "reactions.",
                    PropertyList(),
                    [this](const PropertyList&) -> ReturnValue {
                        if (!servo_ok_) return std::string("servo not available");
                        // 必须在主线程执行: MCP 回调跑在协议任务里, 直接写舵机总线不生效
                        // (与其他 MCP 舵机/表情工具的做法一致)。
                        // 不再做 IsAnimating 预检: 预检跑在 WS 任务、动作在主线程执行(TOCTOU),
                        // 命中时回 "busy" 等于把用户指令丢掉; 忙/排队由 servo_ 层统一处理
                        Application::GetInstance().Schedule([this]() { servo_.Nod(); });
                        return true;
                    });

        // self.servo.shake —— 摇头
        mcp.AddTool("self.servo.shake",
                    "Shake the head. Use for negation, refusal, disagreement, or when "
                    "something is unavailable.",
                    PropertyList(),
                    [this](const PropertyList&) -> ReturnValue {
                        if (!servo_ok_) return std::string("servo not available");
                        // 去掉 IsAnimating 预检(TOCTOU, 见 nod 工具注释); 动作由 servo_ 排队
                        Application::GetInstance().Schedule([this]() { servo_.Shake(); });
                        return true;
                    });

        // self.servo.home —— 云台归位（复用 RS-4 恢复逻辑）
        mcp.AddTool("self.servo.home",
                    "Return the pan-tilt head to the center position (yaw 0, pitch 30). "
                    "Face tracking resumes automatically after 2 seconds.",
                    PropertyList(),
                    [this](const PropertyList&) -> ReturnValue {
                        if (!servo_ok_) return std::string("servo not available");
                        Application::GetInstance().Schedule([this]() {
                            // 旧工具接管：释放 body_look 租约并清到期标志，避免到期回中覆盖
                            fx::Arbiter::Get().Release("body_look", lv_tick_get());
                            body_look_active_ = false;
                            face_tracker_.Pause(false);  // 暂停跟随，让位归位
                            servo_.Center();
                        });
                        SchedulePanRestore();
                        return true;
                    });

        // self.servo.pan —— 云台转向，2s 后自动恢复人脸跟随（RS-4）
        mcp.AddTool(
            "self.servo.pan",
            "Turn the robot's pan-tilt head to aim at a direction. yaw: -45 (left) .. "
            "45 (right) degrees; pitch: 5 (down) .. 60 (up) degrees. "
            "Face tracking resumes automatically after 2 seconds.",
            PropertyList({Property("yaw", kPropertyTypeInteger, 0, -45, 45),
                          Property("pitch", kPropertyTypeInteger, 30, 5, 60)}),
            [this](const PropertyList& props) -> ReturnValue {
                if (!servo_ok_) {
                    return std::string("servo not available");
                }
                int yaw = props["yaw"].value<int>();
                int pitch = props["pitch"].value<int>();
                Application::GetInstance().Schedule([this, yaw, pitch]() {
                    fx::Arbiter::Get().Release("body_look", lv_tick_get());
                    body_look_active_ = false;
                    face_tracker_.Pause(false);  // 暂停跟随，让位云台转向
                    servo_.MoveTo(yaw, pitch, 400);
                });
                SchedulePanRestore();
                return true;
            });

        // self.get_servo_state —— 舵机诊断(远程排查): 读两路舵机是否应答
        mcp.AddTool("self.get_servo_state",
                    "Read the pan/tilt servo state. Returns raw position values; -1 means that "
                    "servo did not answer (wiring or power problem). Use it to verify the servo "
                    "bus before/after sending head actions.",
                    PropertyList(),
                    [this](const PropertyList&) -> ReturnValue {
                        if (!servo_ok_) return std::string("servo not available (UART init failed)");
                        int yaw = servo_.ReadYawPos();
                        int pitch = servo_.ReadPitchPos();
                        std::string msg = "yaw_pos=" + std::to_string(yaw) +
                                          " pitch_pos=" + std::to_string(pitch);
                        if (yaw < 0 || pitch < 0) {
                            msg += " <- 无应答的那一路: 查舵机接线/供电(PY32 VM_EN)";
                        } else {
                            msg += " (anim=" + std::to_string(servo_.CurrentAction()) +
                                   " pending=" + std::to_string(servo_.PendingAction()) +
                                   "; 0=无 1=nod 2=shake 3=tilt 4=look_around)";
                        }
                        ESP_LOGI(TAG, "[mcp] get_servo_state -> %s", msg.c_str());
                        return msg;
                    });

        // self.servo.telemetry —— §8.1 只读遥测（堵转保护前置诊断）
        mcp.AddTool("self.servo.telemetry",
                    "Read-only servo telemetry: raw pos/load/current/temp for yaw (ID1) and "
                    "pitch (ID2); -1 means no answer.",
                    PropertyList(),
                    ToolHandler(kToolTelemetry));

        // self.servo_scan —— 扫描舵机总线: Ping 1~20 号, 报出哪些 ID 有响应
        // 用途: "动作无反应 + 读不回"时一次分辨: 信号线坏 / ID 不是 1,2 / 波特率不对
        mcp.AddTool("self.servo_scan",
                    "Scan the servo bus: ping IDs 1..20 and report which servos answer (with "
                    "their raw position). Use it when head actions do nothing. No ID answering "
                    "= signal/wiring or baud problem; unexpected IDs answering = the firmware "
                    "writes to the wrong servo IDs.",
                    PropertyList(),
                    [this](const PropertyList&) -> ReturnValue {
                        if (!servo_ok_) return std::string("servo not available (UART init failed)");
                        std::string msg;
                        int found = 0;
                        for (int id = 1; id <= 20; id++) {
                            if (servo_.PingServo(id) >= 0) {
                                found++;
                                msg += "id" + std::to_string(id) +
                                       "(pos=" + std::to_string(servo_.ReadPosOf(id)) + ") ";
                            }
                        }
                        if (found == 0) {
                            ESP_LOGW(TAG, "[mcp] servo_scan: 无任何舵机应答(id 1~20)");
                            return std::string("无任何舵机应答(id 1~20) | bus=UART1 tx=GPIO6 "
                                               "rx=GPIO7 @1Mbps: 查信号线/舵机供电, 或舵机波特率不同");
                        }
                        ESP_LOGI(TAG, "[mcp] servo_scan: 应答 %d 个: %s", found, msg.c_str());
                        return "应答 " + std::to_string(found) + " 个: " + msg +
                               "| 固件当前写的是 id1(yaw)/id2(pitch)";
                    });

        // self.face.set_emotion —— 指定表情（SetEmotion 内部联动舵机动画 + 情绪灯）
        mcp.AddTool(
            "self.face.set_emotion",
            "Set the avatar facial expression. Valid values: happy, sad, angry, loving, "
            "thinking, winking, cool, relaxed, sleepy, surprised, laughing, funny, confused, "
            "delicious, confident, embarrassed, silly, kissy, crying, shocked, neutral, "
            "glance (a knowing sideways look — use it to hint that something needs the "
            "user's attention). "
            "Also triggers a matching head animation and LED ring color.",
            PropertyList({Property("emotion", kPropertyTypeString)}),
            [this](const PropertyList& props) -> ReturnValue {
                std::string emotion = props["emotion"].value<std::string>();
                static const char* kValid[] = {
                    "happy", "sad", "angry", "loving", "thinking", "winking", "cool",
                    "relaxed", "sleepy", "surprised", "laughing", "funny", "confused",
                    "delicious", "confident", "embarrassed", "silly", "kissy", "crying",
                    "shocked", "neutral", "glance",
                };
                bool valid = false;
                for (const char* v : kValid) {
                    if (emotion == v) {
                        valid = true;
                        break;
                    }
                }
                if (!valid) {
                    return std::string("invalid emotion: ") + emotion +
                           " (valid: happy, sad, angry, loving, thinking, winking, cool, "
                           "relaxed, sleepy, surprised, laughing, funny, confused, delicious, "
                           "confident, embarrassed, silly, kissy, crying, shocked, neutral, "
                           "glance)";
                }
                if (display_ != nullptr) {
                    auto* avatar_display = static_cast<M5StackAvatarDisplay*>(display_);
                    avatar_display->SetEmotionFrom("mcp_emotion", emotion.c_str());
                }
                return true;
            });
    }

    // ---- SD 卡（TF）集成（本项目新增）----
    // GPIO35 为 LCD-DC/SD-MISO 复用：SD 操作期间由 SdGpioGuard 切输入 +
    // lvgl_port_stop 暂停 LCD 刷新，避免 DC 浮空窗口把面板刷花（BSP 已知限制）
    void InitializeSdCard() {
        sd_card_.SetLvglSuspendHook([](bool suspend) {
            if (suspend) {
                lvgl_port_stop();
            } else {
                lvgl_port_resume();
            }
        });
        RegisterSdMcpTools();  // 无条件注册：未挂载时工具返回明确错误
        esp_err_t err = sd_card_.Init();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "SD 卡不可用（拍照存卡功能关闭），可稍后重新插卡");
        }
    }

    // 拍照存卡工具：self.photo.save（SD 未挂载/拍照失败时返回明确错误）
    void RegisterSdMcpTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool(
            "self.photo.save",
            "Take a photo with the front camera and save it as a JPEG file on the microSD "
            "card (TF card), under /sdcard/photos/. Use when the user asks to take a photo "
            "and keep it, or take photos on demand. filename is optional; omit it to use an "
            "auto timestamp name. Returns the saved file path, or an error message if the "
            "SD card is not mounted or the photo failed.",
            PropertyList({Property("filename", kPropertyTypeString, std::string(""))}),
            [this](const PropertyList& props) -> ReturnValue {
                std::string err;
                std::string path = SavePhotoToSd(camera_, &sd_card_,
                                                 props["filename"].value<std::string>(), &err);
                if (path.empty()) {
                    return std::string("拍照存卡失败：") + err;
                }
                return std::string("照片已保存到 ") + path;
            });
    }

    // RS-4：联动转向 2s 后恢复人脸跟随（定时器可复用，重复调用先停旧）
    void SchedulePanRestore() {
        if (pan_restore_timer_ == nullptr) {
            esp_timer_create_args_t args = {};
            args.callback = [](void* arg) {
                static_cast<M5StackCoreS3Board*>(arg)->RestoreFaceTracker();
            };
            args.arg = this;
            args.dispatch_method = ESP_TIMER_TASK;
            args.name = "pan_restore";
            esp_timer_create(&args, &pan_restore_timer_);
        } else {
            esp_timer_stop(pan_restore_timer_);
        }
        esp_timer_start_once(pan_restore_timer_, 2 * 1000 * 1000);
    }

    void InitializePowerSaveTimer() {
        power_save_timer_ = new PowerSaveTimer(-1, 60, -1);
        // 注意：PowerSaveTimer 的 callback 不会立即执行，而是 sleep 超时才触发
        // 因此此时 servo_/pmic_/py32_dev_ 尚未初始化是安全的
        power_save_timer_->OnEnterSleepMode([this]() {
            if (!pmic_) return;  // 防止 pmic_ 未初始化
            power_save_sleeping_ = true;  // 动画收尾不恢复待机扫视
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(50);
            if (servo_ok_) {
                servo_.PauseScan();
                // esp_timer 任务不做 UART：卸力操作投递主线程
                Application::GetInstance().Schedule([this]() {
                    if (servo_ok_) servo_.ReleaseTorque("power_save");
                });
            }
            if (py32_dev_) {
                uint16_t off[12] = {};
                Py32SetLedFrame(off, 12);
            }
            // M5Stack Core S3 未进入 light sleep (cpu_max_freq = -1)，I2C 仍可用
            // 因此保留触摸轮询定时器，确保触摸可以唤醒设备
            // (如果停止定时器，PollTouchpad 不再运行 → WakeUp 永远无法被调用 → 死锁)
            // 注意：不暂停 motion_task_ / si12t_task_，因为 vTaskSuspend 可能在其持有
            // I2C 总线互斥锁时强制暂停，导致 I2C 死锁 → 触摸唤醒失效甚至系统 panic。
            // ESP-IDF v5 I2C 驱动自带总线锁，多任务并发访问是安全的。
        });
        power_save_timer_->OnExitSleepMode([this]() {
            if (!pmic_) return;  // 防止 pmic_ 未初始化
            // 只做轻量操作：标记退出休眠、恢复屏幕（不需要 I2C/UART）
            // 不恢复 motion_task_ / si12t_task_ — 它们从未被暂停，一直正常运行
            exit_sleep_pending_ = true;
            // 设置唤醒抑制期：从此刻起 2 秒内的触摸事件忽略，防止唤醒延续被识别为新点击
            wakeup_grace_until_ms_ = (esp_timer_get_time() / 1000) + 2000;
            // 阻塞 I2C/UART 操作（LED恢复、背光、舵机、显示）推迟到主循环处理
            Application::GetInstance().Schedule([this]() {
                power_save_sleeping_ = false;
                GetDisplay()->SetPowerSaveMode(false);
                GetBacklight()->RestoreBrightness();
                if (servo_ok_) {
                    servo_.ResumeScan();
                    // 卸力后唤醒：经 MoveTo 重新使能扭矩并回到最后目标位
                    if (servo_.IsTorqueReleased()) {
                        servo_.MoveTo(servo_.LastYawDeg(), servo_.LastPitchDeg(), 200);
                    }
                }
                if (py32_dev_ && !low_batt_cut_.load()) {
                    uint16_t neutral = Rgb888To565(60, 35, 10);
                    uint16_t colors[12];
                    for (int i = 0; i < 12; i++) colors[i] = neutral;
                    Py32SetLedFrame(colors, 12);
                }
                exit_sleep_pending_ = false;
            });
        });
        power_save_timer_->OnShutdownRequest([this]() {
        });
        power_save_timer_->SetEnabled(true);
    }

    static void ServoRecoveryTaskFunc(void* arg) {
        static_cast<M5StackCoreS3Board*>(arg)->ServoRecoveryLoop();
        vTaskDelete(nullptr);
    }

    // PY32 探测/使能失败的兜底恢复: 有界重试并补齐接线(避免"这次开机舵机全废")
    void ServoRecoveryLoop() {
        for (int attempt = 1; attempt <= 5 && !servo_ok_; attempt++) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            ESP_LOGW(TAG, "[boot] 舵机恢复重试 %d/5 ...", attempt);
            py32_found_ = EnableServoPowerViaPy32(i2c_bus_);
            if (!py32_found_) continue;
            vTaskDelay(pdMS_TO_TICKS(200));
            if (!servo_.Begin()) {
                ESP_LOGE(TAG, "[boot] 舵机恢复: SCS bus begin 失败");
                continue;
            }
            servo_ok_ = true;
            if (low_batt_cut_.load()) servo_.SetLowBattCut(true);
            auto* avatar_display = static_cast<M5StackAvatarDisplay*>(display_);
            if (avatar_display != nullptr) avatar_display->SetServo(&servo_);
            if (camera_ && camera_->IsOk()) {
                AttachLookLeadToDisplay(avatar_display);
                face_tracker_.Start(camera_, &servo_);
                face_tracker_started_ = true;
                servo_.SetFaceTracker(&face_tracker_);
                if (avatar_display != nullptr) avatar_display->SetFaceTracker(&face_tracker_);
            }
            servo_.SetAnimDoneHook([this]() { RestoreFaceTracker(); });
            InitializePy32LedDevice();
            RegisterLedMcpTools();  // 仅"开机即失败"的分支会走到, 不会重复注册
            ESP_LOGW(TAG, "[boot] 舵机恢复成功, 动作可用");
            servo_.Nod();           // 可见确认
            return;
        }
        ESP_LOGE(TAG, "[boot] 舵机恢复失败: 本次开机舵机不可用");
    }

    void InitializeI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = (i2c_port_t)1,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

#ifdef CONFIG_STACKCHAN_I2C_DETECT
    void I2cDetect() {
        uint8_t address;
        printf("     0  1  2  3  4  5  6  7  8  9  a  b  c  d  e  f\r\n");
        for (int i = 0; i < 128; i += 16) {
            printf("%02x: ", i);
            for (int j = 0; j < 16; j++) {
                fflush(stdout);
                address = i + j;
                esp_err_t ret = i2c_master_probe(i2c_bus_, address, pdMS_TO_TICKS(200));
                if (ret == ESP_OK) {
                    printf("%02x ", address);
                } else if (ret == ESP_ERR_TIMEOUT) {
                    printf("UU ");
                } else {
                    printf("-- ");
                }
            }
            printf("\r\n");
        }
    }
#endif  // CONFIG_STACKCHAN_I2C_DETECT

    void InitializeAxp2101() {
        ESP_LOGI(TAG, "Init AXP2101");
        pmic_ = new Pmic(i2c_bus_, 0x34);
    }

    void InitializeAw9523() {
        ESP_LOGI(TAG, "Init AW9523");
        aw9523_ = new Aw9523(i2c_bus_, 0x58);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    // ---- 触摸交互的提示词随机池 ----
    static const std::vector<const char*>& DoubleClickPool() {
        static const std::vector<const char*> pool = {
            "主人戳了戳土豆的脸",
        };
        return pool;
    }

    static const std::vector<const char*>& UpSwipePool() {
        static const std::vector<const char*> pool = {
            "主人弹了弹土豆的脑门",
            "主人拨了拨土豆的头发",
        };
        return pool;
    }

    static const std::vector<const char*>& DownSwipePool() {
        static const std::vector<const char*> pool = {
            "主人摸了摸土豆的腹肌",
            "主人按了按土豆的腰窝",
            "主人扯了扯土豆的衣角",
        };
        return pool;
    }

    static const std::vector<const char*>& LeftSwipePool() {
        static const std::vector<const char*> pool = {
            "主人捧着土豆的脸",
        };
        return pool;
    }

    static const std::vector<const char*>& RightSwipePool() {
        static const std::vector<const char*> pool = {
            "主人捏了捏土豆的后颈",
        };
        return pool;
    }

    // ---- IMU 触发的池子 ----
    static const std::vector<const char*>& LiftPool() {
        static const std::vector<const char*> pool = {
            "主人把土豆举起来",
        };
        return pool;
    }

    static const std::vector<const char*>& ShakePool() {
        static const std::vector<const char*> pool = {
            "主人摇了摇土豆",
        };
        return pool;
    }

    static const char* PickRandom(const std::vector<const char*>& pool) {
        if (pool.empty()) return nullptr;
        return pool[esp_random() % pool.size()];
    }

    static void SendUserMessage(const char* msg) {
        if (!msg) return;
        // SendUserText 内部处理状态分流：Idle 走 WakeWord 建 channel，对话中走 SendWakeWordDetected 不打断
        Application::GetInstance().SendUserText(msg);
    }

    void ResetTouchState() {
        was_touched_ = false;
        touch_start_time_ = 0;
        touch_start_x_ = 0; touch_start_y_ = 0;
        touch_last_x_ = 0; touch_last_y_ = 0;
        touch_total_move_ = 0;
        pet_triggered_ = false;
        pending_single_release_ = false;
        pending_single_release_time_ = 0;
    }

    // §8 主线程动作派发：所有新增的"投递主线程"动作共用这一个 lambda 类型
    // （每个 lambda 类型都会带来 typeinfo + mangled name + manager + invoke 的 flash 开销）
    enum MainOp : int {
        kOpLedEnvelope = 0,  // 说话灯语刷新一帧
        kOpLookMove,         // body.look 移动 (a=yaw, b=pitch, c=move_ms)
        kOpGesture,          // body.gesture (a=0 nod / 1 shake / 2 look_around)
        kOpLedColor,         // body.lights (a=rgb565)
        kOpLookCenter,       // body.look 租约到期回中
        kOpLedAuto,          // body_lights 租约到期恢复自动灯
        kOpStallPoll,        // 堵转采样
        kOpTorqueIdle,       // 空闲卸力
    };

    void PostMain(int op, int a = 0, int b = 0, int c = 0) {
        Application::GetInstance().Schedule([this, op, a, b, c]() {
            switch (op) {
                case kOpLedEnvelope:
                    led_env_pending_ = false;
                    UpdateLedEnvelopeFrame();
                    break;
                case kOpLookMove:
                    if (servo_ok_) servo_.MoveTo(a, b, c);
                    break;
                case kOpGesture:
                    if (!servo_ok_) break;
                    if (a == 0) servo_.Nod("body_gesture");
                    else if (a == 1) servo_.Shake("body_gesture");
                    else servo_.LookAround("body_gesture");
                    break;
                case kOpLedColor:
                    led_manual_ = true;
                    if (!py32_dev_) break;
                    {
                        uint16_t colors[12];
                        for (int i = 0; i < 12; i++) colors[i] = (uint16_t)a;
                        Py32SetLedFrame(colors, 12);
                    }
                    break;
                case kOpLookCenter:
                    if (servo_ok_) servo_.MoveTo(0, 30, 600);
                    break;
                case kOpLedAuto:
                    led_manual_ = false;
                    UpdateStatusLed("");
                    break;
                case kOpStallPoll:
                    stall_poll_pending_ = false;
                    if (servo_ok_) servo_.PollStall();
                    break;
                case kOpTorqueIdle:
                    torque_pending_ = false;
                    if (servo_ok_) servo_.ReleaseTorque("idle");
                    break;
                default:
                    break;
            }
        });
    }

    // §8 轻量维护 tick：由既有 20ms 触摸轮询定时器回调驱动（不新增任务）
    // 每 4 tick(80ms): Speaking LED 包络调度
    // 每 5 tick(100ms): 仲裁器回收、堵转超时/采样、body 租约到期、空闲卸力
    void BoardMaintenanceTick() {
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        maint_tick_++;
        if ((maint_tick_ & 3u) == 0) {
            if (Application::GetInstance().GetDeviceState() == kDeviceStateSpeaking &&
                !led_manual_ && !low_batt_cut_.load() && py32_dev_ &&
                !led_env_pending_.exchange(true)) {
                PostMain(kOpLedEnvelope);
            }
        }
        if ((maint_tick_ % 5u) != 0) return;
        fx::Arbiter::Get().Tick(lv_tick_get());
        servo_.CheckStallTimeout(now_ms);
        // body_look 租约到期：仅 kPose 空闲时自动回中（被抢占则不回中）
        if (body_look_active_ && !fx::Arbiter::Get().Holds(fx::kPose, "body_look")) {
            body_look_active_ = false;
            if (fx::Arbiter::Get().Owner(fx::kPose)[0] == '\0') {
                ESP_LOGI(TAG, "[body] look hold expired -> center");
                PostMain(kOpLookCenter);
            }
        }
        // body_lights 租约到期：仅 kLed 空闲时恢复自动灯
        if (body_lights_active_ && !fx::Arbiter::Get().Holds(fx::kLed, "body_lights")) {
            body_lights_active_ = false;
            if (fx::Arbiter::Get().Owner(fx::kLed)[0] == '\0') {
                PostMain(kOpLedAuto);
            }
        }
        if (!servo_ok_) return;
        const uint32_t move_end = servo_.LastMoveEndMs();
        const int32_t since_end = (int32_t)(now_ms - move_end);
        const bool moving = servo_.IsAnimating() || (move_end != 0 && since_end <= 150);
        if (moving && !servo_.IsLowBattCut() && !stall_poll_pending_.exchange(true)) {
            PostMain(kOpStallPoll);
        }
        if (!servo_.IsTorqueReleased() && !servo_.IsLowBattCut() && !servo_.IsAnimating() &&
            move_end != 0 && since_end >= 1400 && SnapshotBehavior().servo_idle_release &&
            !torque_pending_.exchange(true)) {
            PostMain(kOpTorqueIdle);
        }
    }

    void PollTouchpad() {
        const BehaviorCfg beh = SnapshotBehavior();
        // 唤醒后的抑制期内不处理任何触摸事件，避免唤醒延续被误识别为新点击
        int64_t now = esp_timer_get_time() / 1000;
        if (now < wakeup_grace_until_ms_) {
            // 抑制期结束后重置触摸状态，确保下一个触摸从干净状态开始
            if (wakeup_grace_until_ms_ - now <= 20) {
                ResetTouchState();
                wakeup_grace_until_ms_ = 0;
            }
            return;
        }

        const int64_t SHORT_TOUCH_MS = 500;
        const int64_t PET_TOUCH_MS = 1500;
        const int64_t DOUBLE_CLICK_MS = 500;       // 双击窗口放宽
        const int SWIPE_THRESHOLD_PX = 20;         // 滑动门槛降低
        const int PET_MOVE_THRESHOLD_PX = 8;       // 长按摸头的位移门槛(相对按下点净位移)
        const int CLICK_MAX_MOVE_PX = 5;           // 短按/双击允许的最大位移：超过就不算短按了

        // Update touch point；I2C 读失败时保留上一帧，不参与本次判定
        if (!ft6336_->UpdateTouchPoint()) {
            return;
        }
        auto& touch_point = ft6336_->GetTouchPoint();

        // 设备自身播报时喇叭震动会扰动电容触摸基线，可能产生假触摸；
        // 播报期间不判定长按摸头，避免"自己说话→自己被摸头→再说话"的循环。
        const bool speaking = Application::GetInstance().GetDeviceState() ==
                              kDeviceStateSpeaking;

        // 待定单击超过双击窗口 → 执行单击（ToggleChat）
        if (pending_single_release_ && (now - pending_single_release_time_) > DOUBLE_CLICK_MS) {
            pending_single_release_ = false;
            auto& app = Application::GetInstance();
            auto state = app.GetDeviceState();
            if (state == kDeviceStateStarting || state == kDeviceStateActivating) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        }

        // 检测到触摸时，先唤醒休眠模式（如果有），确保各外设恢复工作状态
        if (touch_point.num > 0 && power_save_timer_) {
            power_save_timer_->WakeUp();
            // 唤醒恢复尚未完成（I2C/UART 操作还在主循环排队），跳过这次触摸识别
            if (exit_sleep_pending_) {
                ResetTouchState();
                return;
            }
        }

        if (touch_point.num > 0 && !was_touched_) {
            // 按下
            was_touched_ = true;
            pet_triggered_ = false;
            touch_start_time_ = now;
            touch_start_x_ = touch_point.x;
            touch_start_y_ = touch_point.y;
            touch_last_x_ = touch_point.x;
            touch_last_y_ = touch_point.y;
            touch_total_move_ = 0;
        }
        else if (touch_point.num > 0 && was_touched_) {
            // 按住中 — 相对"按下点"的净位移。
            // 不用逐帧累加：20ms 轮询下 1px 抖动在 1.5s 内可累加到 75px，
            // 会让"手指没动但读数抖动"直接越过阈值（曾导致误摸头）。
            touch_total_move_ = abs(touch_point.x - touch_start_x_) +
                               abs(touch_point.y - touch_start_y_);
            touch_last_x_ = touch_point.x;
            touch_last_y_ = touch_point.y;

            // 长按摸头（要手指有移动，不算被物体压）；受 pet_enabled 总开关控制
            if (!pet_triggered_ && beh.pet_enabled && !speaking) {
                int64_t held = now - touch_start_time_;
                if (held >= PET_TOUCH_MS && touch_total_move_ >= PET_MOVE_THRESHOLD_PX) {
                    pet_triggered_ = true;
                    auto* avatar_disp = display_
                                            ? static_cast<M5StackAvatarDisplay*>(display_)
                                            : nullptr;
                    ESP_LOGI(TAG, "FT6336 pet: held=%lldms move=%d hud=%d",
                             (long long)held, touch_total_move_,
                             (avatar_disp && avatar_disp->HudActive()) ? 1 : 0);
                    if (avatar_disp) {
                        avatar_disp->OnPetted();
                    }
                    // HUD 模式下摸头只做本地反应；pet_triggered_ 照旧消费本次触摸，
                    // 手势状态机（滑动/单击/双击）不受影响
                    if (!(avatar_disp && avatar_disp->HudActive())) {
                        SendUserMessage("主人摸了摸土豆的头");
                    }
                }
            }
        }
        else if (touch_point.num == 0 && was_touched_) {
            // 抬起
            was_touched_ = false;
            int64_t touch_duration = now - touch_start_time_;
            int dx_total = touch_last_x_ - touch_start_x_;
            int dy_total = touch_last_y_ - touch_start_y_;
            int abs_dx = abs(dx_total);
            int abs_dy = abs(dy_total);

            if (pet_triggered_) return;  // 摸头已触发就不再判别

            // 滑动手势：短促 + 位移够大
            if (touch_duration < SHORT_TOUCH_MS && (abs_dx >= SWIPE_THRESHOLD_PX || abs_dy >= SWIPE_THRESHOLD_PX)) {
                const std::vector<const char*>* pool = nullptr;
                if (abs_dx > abs_dy) {
                    pool = (dx_total < 0) ? &LeftSwipePool() : &RightSwipePool();
                } else {
                    pool = (dy_total < 0) ? &UpSwipePool() : &DownSwipePool();
                }
                SendUserMessage(PickRandom(*pool));
                return;
            }

            // 短按（位移要几乎为零，否则视为"模糊手势"不触发任何切换）
            int total_move = abs_dx + abs_dy;
            if (touch_duration < SHORT_TOUCH_MS && total_move <= CLICK_MAX_MOVE_PX) {
                if (pending_single_release_ && (now - pending_single_release_time_) <= DOUBLE_CLICK_MS) {
                    // 第二次短按落在窗口内 → 双击
                    pending_single_release_ = false;
                    SendUserMessage(PickRandom(DoubleClickPool()));
                } else {
                    // 候选单击，等下一帧或下次按下判定
                    pending_single_release_ = true;
                    pending_single_release_time_ = now;
                }
            }
            // 中间地带（5px < 位移 < 20px，或时长过长）—— 什么都不做，避免误切对话
        }
    }

    void InitializeFt6336TouchPad() {
        ESP_LOGI(TAG, "Init FT6336");
        ft6336_ = new Ft6336(i2c_bus_, 0x38);
        
        // 创建定时器，20ms 间隔
        esp_timer_create_args_t timer_args = {
            .callback = [](void* arg) {
                M5StackCoreS3Board* board = (M5StackCoreS3Board*)arg;
                board->PollTouchpad();
                board->BoardMaintenanceTick();
            },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "touchpad_timer",
            .skip_unhandled_events = true,
        };
        
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &touchpad_timer_));
        ESP_ERROR_CHECK(esp_timer_start_periodic(touchpad_timer_, 20 * 1000));
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = GPIO_NUM_37;
        buscfg.miso_io_num = GPIO_NUM_35;  // SD-MISO（与 LCD-DC 复用，SD 操作时切输入）
        buscfg.sclk_io_num = GPIO_NUM_36;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeIli9342Display() {
        ESP_LOGI(TAG, "Init IlI9342");

        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = GPIO_NUM_3;
        io_config.dc_gpio_num = GPIO_NUM_35;
        io_config.spi_mode = 2;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(panel_io, &panel_config, &panel));
        
        esp_lcd_panel_reset(panel);
        aw9523_->ResetIli9342();

        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, true);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);

        display_ = new M5StackAvatarDisplay(panel_io, panel,
                                    DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

     void InitializeCamera() {
        static esp_cam_ctlr_dvp_pin_config_t dvp_pin_config = {
            .data_width = CAM_CTLR_DATA_WIDTH_8,
            .data_io = {
                [0] = CAMERA_PIN_D0,
                [1] = CAMERA_PIN_D1,
                [2] = CAMERA_PIN_D2,
                [3] = CAMERA_PIN_D3,
                [4] = CAMERA_PIN_D4,
                [5] = CAMERA_PIN_D5,
                [6] = CAMERA_PIN_D6,
                [7] = CAMERA_PIN_D7,
            },
            .vsync_io = CAMERA_PIN_VSYNC,
            .de_io = CAMERA_PIN_HREF,
            .pclk_io = CAMERA_PIN_PCLK,
            .xclk_io = CAMERA_PIN_XCLK,
        };

        esp_video_init_sccb_config_t sccb_config = {
            .init_sccb = false,
            .i2c_handle = i2c_bus_,
            .freq = 100000,
        };

        esp_video_init_dvp_config_t dvp_config = {
            .sccb_config = sccb_config,
            .reset_pin = CAMERA_PIN_RESET,
            .pwdn_pin = CAMERA_PIN_PWDN,
            .dvp_pin = dvp_pin_config,
            .xclk_freq = XCLK_FREQ_HZ,
        };

        esp_video_init_config_t video_config = {
            .dvp = &dvp_config,
        };

        camera_ = new EspVideo(video_config);
        camera_->SetHMirror(true);
    }

public:
    M5StackCoreS3Board() {
        LoadBehaviorCfg();           // 最早加载：NVS 已就绪，交互任务尚未创建
        InitializeI2c();
        RegisterBehaviorMcpTools();  // 无条件注册，独立于 py32_found_
        RegisterFaceModeMcpTools();  // 呈现方式切换工具
        RegisterDeviceDescribeMcpTool();  // 设备自描述（self.device.describe）
        RegisterFxMcpTools();        // 动效仲裁诊断（self.fx.get_claims）
        RegisterBodyMcpTools();      // 语义化身体命令（self.body.look/gesture/lights）
        LoadFaceMode();              // 读取持久化的呈现方式（face / hud）
        InitializeAxp2101();
        InitializeAw9523();
        InitializePowerSaveTimer();  // 移到 Axp2101 之后，确保 pmic_ 已就绪
#ifdef CONFIG_STACKCHAN_I2C_DETECT
        I2cDetect();  // 调试用：开机扫描全部 I²C 地址（默认关闭）
#endif

        py32_found_ = EnableServoPowerViaPy32(i2c_bus_);
        if (py32_found_) {
            vTaskDelay(pdMS_TO_TICKS(200));
            servo_ok_ = servo_.Begin();
            InitializePy32LedDevice();
            RegisterLedMcpTools();
        }

        InitializeSpi();
        InitializeIli9342Display();
        InitializeCamera();
        InitializeSdCard();
        auto* avatar_display = static_cast<M5StackAvatarDisplay*>(display_);
        // 把持久化的呈现方式交给显示类，画布就绪后由它接管
        avatar_display->RequestHudMode(face_mode_hud_);
        if (servo_ok_) {
            avatar_display->SetServo(&servo_);
        }
        if (camera_ && camera_->IsOk() && servo_ok_) {
            AttachLookLeadToDisplay(avatar_display);
            face_tracker_.Start(camera_, &servo_);
            face_tracker_started_ = true;
            servo_.SetFaceTracker(&face_tracker_);
            servo_.SetAnimDoneHook([this]() { RestoreFaceTracker(); });  // 动画收尾按状态恢复
            avatar_display->SetFaceTracker(&face_tracker_);
        } else if (servo_ok_) {
            // 无人脸跟随也要注入收尾钩子: 动画结束后恢复待机扫视
            servo_.SetAnimDoneHook([this]() { RestoreFaceTracker(); });
        }
        avatar_display->SetLedUpdater([this](const char* emotion) {
            UpdateStatusLed(emotion);
        });
        RegisterActionMcpTools();
        InitializeFt6336TouchPad();
        InitializeBmi270();
        InitializeSi12T();
        InitializeMorningGreeting();

        // PY32 上电晚/首次探测失败 → servo_ok_=false → 整轮开机舵机动作全失效。
        // 有界后台重试(2s 间隔 ×5), 成功后补齐舵机/跟随/显示的全部接线
        if (!servo_ok_) {
            xTaskCreatePinnedToCore(ServoRecoveryTaskFunc, "servo_recover", 3072, this, 2, nullptr, 1);
        }

        esp_timer_create_args_t status_args = {};
        status_args.callback = [](void* arg) {
            auto* self = static_cast<M5StackCoreS3Board*>(arg);
            ESP_LOGW(TAG, "=== INIT STATUS ===");
            ESP_LOGW(TAG, "PY32 (0x6F): %s | Servo bus: %s",
                     self->py32_found_ ? "OK" : "NOT FOUND",
                     self->servo_ok_ ? "OK" : "FAILED");
            ESP_LOGW(TAG, "Camera: %s",
                     self->camera_ && self->camera_->IsOk() ? "OK" : "FAILED");
            ESP_LOGW(TAG, "===================");
        };
        status_args.arg = this;
        status_args.name = "servo_status";
        esp_timer_handle_t status_timer;
        esp_timer_create(&status_args, &status_timer);
        esp_timer_start_once(status_timer, 5000000);

        // 内存基线采样（30s 周期）：HUD 渲染层引入前的 PSRAM/内部 RAM 曲线，
        // 用于事后判断新增渲染是否带来内存泄漏。
        esp_timer_create_args_t mem_args = {};
        mem_args.callback = [](void* arg) {
            (void)arg;
            ESP_LOGI(TAG, "heap int=%u psram=%u min=%u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                     (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
        };
        mem_args.dispatch_method = ESP_TIMER_TASK;
        mem_args.name = "mem_baseline";
        mem_args.skip_unhandled_events = true;
        esp_timer_handle_t mem_timer = nullptr;
        esp_timer_create(&mem_args, &mem_timer);
        if (mem_timer != nullptr) {
            esp_timer_start_periodic(mem_timer, 30 * 1000 * 1000);
        }

        // 调试：HUD 模式下周期转储画布为 ASCII（由 Kconfig 门控，默认关闭）

        esp_timer_create_args_t batt_args = {};
        batt_args.callback = [](void* arg) {
            auto* self = static_cast<M5StackCoreS3Board*>(arg);
            int level = 0; bool charging = false, discharging = false;
            self->GetBatteryLevel(level, charging, discharging);
            int volt_mv = self->pmic_ ? self->pmic_->GetBatteryVoltageMv() : -1;
            const bool low = !charging &&
                ((level > 0 && level <= 20) || (volt_mv > 0 && volt_mv <= 3500));
            if (low != self->low_batt_cut_.load()) {
                self->low_batt_cut_ = low;
                ESP_LOGW(TAG, "[batt] low_batt cut %s (level=%d volt=%dmV charging=%d)",
                         low ? "ON" : "OFF", level, volt_mv, (int)charging);
                Application::GetInstance().Schedule([self, low]() {
                    if (self->servo_ok_) self->servo_.SetLowBattCut(low);
                    if (low) {
                        if (self->py32_dev_) {
                            uint16_t off[12] = {};
                            self->Py32SetLedFrame(off, 12);
                        }
                    } else {
                        self->UpdateStatusLed("");
                    }
                });
            }
            ESP_LOGI(TAG, "[batt] level=%d%% charging=%d discharging=%d volt=%dmV low=%d",
                     level, (int)charging, (int)discharging, volt_mv, (int)low);
            if (level > 0 && level <= 15 && !charging && !self->low_batt_warned_) {
                self->low_batt_warned_ = true;
                auto* disp = static_cast<M5StackAvatarDisplay*>(self->display_);
                disp->SetEmotion("sad");
                auto& app = Application::GetInstance();
                app.Schedule([&app]() {
                    app.Alert("Warning", "我快没电了，快给我充电嘛……");
                });
                ESP_LOGW(TAG, "Low battery alert: %d%%", level);
            } else if (level > 20 || charging) {
                self->low_batt_warned_ = false;
            }
        };
        batt_args.arg = this;
        batt_args.name = "batt_check";
        batt_args.dispatch_method = ESP_TIMER_TASK;
        batt_args.skip_unhandled_events = true;
        esp_timer_create(&batt_args, &batt_timer_);
        esp_timer_start_periodic(batt_timer_, 60000000);

        GetBacklight()->RestoreBrightness();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static CoreS3AudioCodec audio_codec(i2c_bus_,
            AUDIO_INPUT_SAMPLE_RATE,
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK,
            AUDIO_I2S_GPIO_BCLK,
            AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_AW88298_ADDR,
            AUDIO_CODEC_ES7210_ADDR,
            AUDIO_INPUT_REFERENCE);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Camera* GetCamera() override {
        return camera_;
    }

    virtual bool GetBatteryLevel(int &level, bool& charging, bool& discharging) override {
        charging = pmic_->IsCharging();
        discharging = pmic_->IsDischarging();
        level = pmic_->GetBatteryLevel();
        return true;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
        }
        WifiBoard::SetPowerSaveLevel(level);
    }

    virtual Backlight *GetBacklight() override {
        static CustomBacklight backlight(pmic_);
        return &backlight;
    }
};

DECLARE_BOARD(M5StackCoreS3Board);
