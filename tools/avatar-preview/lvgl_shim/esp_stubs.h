#ifndef ESP_STUBS_H
#define ESP_STUBS_H

// ESP-IDF 运行环境的最小 host 桩：
//   heap_caps_malloc/free  -> stdlib
//   esp_timer_get_time     -> lvgl_shim 的虚拟时钟（微秒）
//   ESP_LOG*               -> 默认静默（-DLV_SHIM_VERBOSE 时输出到 stderr）

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MALLOC_CAP_SPIRAM   0
#define MALLOC_CAP_INTERNAL 0
#define MALLOC_CAP_8BIT     0

static inline void* heap_caps_malloc(size_t size, uint32_t caps) {
    (void)caps;
    return malloc(size);
}
static inline void heap_caps_free(void* p) { free(p); }

int64_t esp_timer_get_time(void);

#ifdef __cplusplus
}
#endif

#ifdef LV_SHIM_VERBOSE
#define ESP_LOGE(tag, fmt, ...) fprintf(stderr, "E %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) fprintf(stderr, "W %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) fprintf(stderr, "I %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) fprintf(stderr, "D %s: " fmt "\n", tag, ##__VA_ARGS__)
#else
// 默认静默；用 if (0) 包住 fprintf 而不是空操作，避免 "-Wunused-variable"
// 对日志参数里的计时变量报警
#define ESP_LOGE(tag, fmt, ...) do { if (0) fprintf(stderr, "E %s: " fmt "\n", tag, ##__VA_ARGS__); } while (0)
#define ESP_LOGW(tag, fmt, ...) do { if (0) fprintf(stderr, "W %s: " fmt "\n", tag, ##__VA_ARGS__); } while (0)
#define ESP_LOGI(tag, fmt, ...) do { if (0) fprintf(stderr, "I %s: " fmt "\n", tag, ##__VA_ARGS__); } while (0)
#define ESP_LOGD(tag, fmt, ...) do { if (0) fprintf(stderr, "D %s: " fmt "\n", tag, ##__VA_ARGS__); } while (0)
#endif

#define ESP_LOG_NONE  0
#define ESP_LOG_ERROR 1
#define ESP_LOG_WARN  2
#define ESP_LOG_INFO  3
#define ESP_LOG_DEBUG 4

static inline void esp_log_level_set(const char* tag, int level) {
    (void)tag;
    (void)level;
}

#endif  // ESP_STUBS_H
