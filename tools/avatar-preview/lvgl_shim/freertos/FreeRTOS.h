#ifndef FREERTOS_STUB_H
#define FREERTOS_STUB_H

// host 预览桩：单线程执行，临界区退化为空操作
// （fx_arbiter 只用 portMUX 保护表项读写）。

typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(mux) ((void)(mux))
#define portEXIT_CRITICAL(mux) ((void)(mux))

#endif  // FREERTOS_STUB_H
