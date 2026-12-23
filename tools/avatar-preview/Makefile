# tools/avatar-preview/Makefile
#
# host 端直接编译固件同一份渲染源码（不复制、不改写）：
#   ../../main/boards/m5stack-core-s3/shizhou_avatar.h
#   ../../main/boards/m5stack-core-s3/hud_renderer.cc
#   ../../main/boards/m5stack-core-s3/fx_arbiter.cc
# 依赖的 LVGL / ESP-IDF 符号由 lvgl_shim/ 提供最小 host 实现。

CXX      ?= g++
# -DM_PI: hud_renderer.cc 用了 M_PI（真机 newlib math.h 提供；host libc 不保证）
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -Wno-unused-parameter -DM_PI=3.14159265358979323846

FW_DIR    := ../../main/boards/m5stack-core-s3
AUDIO_DIR := ../../main/audio

SRCS := preview.cpp \
        lvgl_shim/lvgl_shim.cpp \
        $(FW_DIR)/hud_renderer.cc \
        $(FW_DIR)/fx_arbiter.cc

HDRS := lvgl_shim/lvgl.h \
        lvgl_shim/esp_stubs.h \
        $(FW_DIR)/shizhou_avatar.h \
        $(FW_DIR)/hud_renderer.h \
        $(FW_DIR)/fx_arbiter.h

OUT := preview
ifeq ($(OS),Windows_NT)
OUT := preview.exe
endif

all: $(OUT)

$(OUT): $(SRCS) $(HDRS)
	$(CXX) $(CXXFLAGS) -I lvgl_shim -I $(FW_DIR) -I $(AUDIO_DIR) $(SRCS) -o $(OUT)

clean:
	rm -f $(OUT)

.PHONY: all clean
