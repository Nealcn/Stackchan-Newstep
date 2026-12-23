// tools/avatar-preview/preview.cpp
//
// host 端直接编译固件同一份渲染源码（shizhou_avatar.h / hud_renderer.cc /
// fx_arbiter.cc），输出 PNG + 320x240 RGB565 raw，供视觉改动的离线验收。
// 非权威：LVGL 用最小 shim 近似（4x4 超采样 AA），与真机逐像素对比看布局/分区。
//
// 用法见 README.md 或 --help。

#include <lvgl.h>
#include "shizhou_avatar.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

static const int kW = 320;
static const int kH = 240;

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------

struct Options {
    std::string expr = "neutral";
    std::string overlay;
    bool gaze_set = false;
    float gaze_h = 0.0f;
    float gaze_v = 0.0f;
    int speak_ms = -1;
    bool hud = false;
    int frames = 1;
    int tick_ms = 50;
    std::string out = "out";
    bool dump80 = false;
};

static void PrintUsage(const char* argv0) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  --expr <name>      expression (MapEmotion 名，默认 neutral)\n"
        "  --overlay a,b      叠加元素（tear,heart_eyes,kiss_heart,cheek_blush,\n"
        "                     cool_glasses,excl_mark,think_bubble,star_burst,\n"
        "                     wave_squiggle,drool,laugh_lines,question_mark,zzz）\n"
        "  --gaze h,v         基础视线（-1..1，固定、停止随机扫视）\n"
        "  --speak <ms>       说话嘴型持续时间（ms）\n"
        "  --hud              启用环形 HUD 渲染\n"
        "  --frames N         输出帧数（默认 1）\n"
        "  --tick-ms MS       每帧推进的虚拟时间（默认 50）\n"
        "  --out DIR          输出目录（默认 out）\n"
        "  --dump80           额外输出 80x60 降采样帧（与真机帧转储同格式）\n",
        argv0);
}

static bool ParseArgs(int argc, char** argv, Options* opt) {
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        auto need = [&](const char** val) -> bool {
            if (i + 1 >= argc) {
                fprintf(stderr, "missing value for %s\n", a);
                return false;
            }
            *val = argv[++i];
            return true;
        };
        const char* v = nullptr;
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            PrintUsage(argv[0]);
            return false;
        } else if (strcmp(a, "--expr") == 0) {
            if (!need(&v)) return false;
            opt->expr = v;
        } else if (strcmp(a, "--overlay") == 0) {
            if (!need(&v)) return false;
            opt->overlay = v;
        } else if (strcmp(a, "--gaze") == 0) {
            if (!need(&v)) return false;
            if (sscanf(v, "%f,%f", &opt->gaze_h, &opt->gaze_v) != 2) {
                fprintf(stderr, "--gaze 需要 h,v（例：--gaze 0.5,-0.3）\n");
                return false;
            }
            opt->gaze_set = true;
        } else if (strcmp(a, "--speak") == 0) {
            if (!need(&v)) return false;
            opt->speak_ms = atoi(v);
        } else if (strcmp(a, "--hud") == 0) {
            opt->hud = true;
        } else if (strcmp(a, "--frames") == 0) {
            if (!need(&v)) return false;
            opt->frames = atoi(v);
            if (opt->frames < 1) opt->frames = 1;
        } else if (strcmp(a, "--tick-ms") == 0) {
            if (!need(&v)) return false;
            opt->tick_ms = atoi(v);
            if (opt->tick_ms < 0) opt->tick_ms = 0;
        } else if (strcmp(a, "--out") == 0) {
            if (!need(&v)) return false;
            opt->out = v;
        } else if (strcmp(a, "--dump80") == 0) {
            opt->dump80 = true;
        } else {
            fprintf(stderr, "unknown option: %s\n", a);
            PrintUsage(argv[0]);
            return false;
        }
    }
    return true;
}

static bool ApplyOverlayNames(shizhou_avatar::Overlay& o, const std::string& list, std::string* bad) {
    size_t start = 0;
    while (start <= list.size()) {
        const size_t comma = list.find(',', start);
        const std::string name = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (!name.empty()) {
            if (name == "tear") o.tear = true;
            else if (name == "heart_eyes") o.heart_eyes = true;
            else if (name == "kiss_heart") o.kiss_heart = true;
            else if (name == "cheek_blush") o.cheek_blush = true;
            else if (name == "cool_glasses") o.cool_glasses = true;
            else if (name == "excl_mark") o.excl_mark = true;
            else if (name == "think_bubble") o.think_bubble = true;
            else if (name == "star_burst") o.star_burst = true;
            else if (name == "wave_squiggle") o.wave_squiggle = true;
            else if (name == "drool") o.drool = true;
            else if (name == "laugh_lines") o.laugh_lines = true;
            else if (name == "question_mark") o.question_mark = true;
            else if (name == "zzz") o.zzz = true;
            else {
                if (bad) *bad = name;
                return false;
            }
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return true;
}

static void MakeDirs(const std::string& dir) {
    if (dir.empty()) return;
    std::string cur;
    for (size_t i = 0; i < dir.size(); i++) {
        const char c = dir[i];
        cur.push_back(c);
        if (c == '/' || c == '\\') {
            if (cur.size() > 1) MKDIR(cur.c_str());
        }
    }
    MKDIR(cur.c_str());
}

// ---------------------------------------------------------------------------
// PNG（stored deflate，无 zlib 依赖）
// ---------------------------------------------------------------------------

static uint32_t Crc32Update(uint32_t crc, const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0u);
        }
    }
    return crc;
}

static uint32_t Adler32(const uint8_t* data, size_t len) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; i++) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

static void PutBe32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24));
    v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8));
    v.push_back((uint8_t)x);
}

static void WritePngChunk(FILE* f, const char type[4], const uint8_t* data, size_t len) {
    const uint8_t hdr[4] = {(uint8_t)(len >> 24), (uint8_t)(len >> 16),
                            (uint8_t)(len >> 8), (uint8_t)len};
    fwrite(hdr, 1, 4, f);
    fwrite(type, 1, 4, f);
    if (len > 0) fwrite(data, 1, len, f);
    uint32_t crc = Crc32Update(0xFFFFFFFFu, (const uint8_t*)type, 4);
    if (len > 0) crc = Crc32Update(crc, data, len);
    crc ^= 0xFFFFFFFFu;
    const uint8_t cb[4] = {(uint8_t)(crc >> 24), (uint8_t)(crc >> 16),
                           (uint8_t)(crc >> 8), (uint8_t)crc};
    fwrite(cb, 1, 4, f);
}

static bool WritePng(const std::string& path, const uint8_t* rgb565, int w, int h) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t)h * (1 + (size_t)w * 3));
    const uint16_t* src = (const uint16_t*)rgb565;
    for (int y = 0; y < h; y++) {
        raw.push_back(0);  // filter type: None
        for (int x = 0; x < w; x++) {
            const uint16_t p = src[(size_t)y * w + x];
            uint8_t r = (uint8_t)((p >> 11) & 0x1F);
            uint8_t g = (uint8_t)((p >> 5) & 0x3F);
            uint8_t b = (uint8_t)(p & 0x1F);
            r = (uint8_t)((r << 3) | (r >> 2));
            g = (uint8_t)((g << 2) | (g >> 4));
            b = (uint8_t)((b << 3) | (b >> 2));
            raw.push_back(r);
            raw.push_back(g);
            raw.push_back(b);
        }
    }

    // zlib 流：2 字节头 + stored deflate 块 + adler32
    std::vector<uint8_t> z;
    z.reserve(raw.size() + (raw.size() / 65535 + 1) * 5 + 16);
    z.push_back(0x78);
    z.push_back(0x01);
    size_t off = 0;
    while (off < raw.size()) {
        size_t n = raw.size() - off;
        if (n > 65535) n = 65535;
        const bool final_block = (off + n == raw.size());
        z.push_back(final_block ? 0x01 : 0x00);
        z.push_back((uint8_t)(n & 0xFF));
        z.push_back((uint8_t)((n >> 8) & 0xFF));
        const uint16_t nlen = (uint16_t)(~n);
        z.push_back((uint8_t)(nlen & 0xFF));
        z.push_back((uint8_t)((nlen >> 8) & 0xFF));
        z.insert(z.end(), raw.begin() + (long)off, raw.begin() + (long)(off + n));
        off += n;
    }
    PutBe32(z, Adler32(raw.data(), raw.size()));

    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    fwrite(sig, 1, 8, f);
    std::vector<uint8_t> ihdr;
    PutBe32(ihdr, (uint32_t)w);
    PutBe32(ihdr, (uint32_t)h);
    ihdr.push_back(8);  // bit depth
    ihdr.push_back(2);  // color type: RGB
    ihdr.push_back(0);  // compression
    ihdr.push_back(0);  // filter
    ihdr.push_back(0);  // interlace
    WritePngChunk(f, "IHDR", ihdr.data(), ihdr.size());
    WritePngChunk(f, "IDAT", z.data(), z.size());
    WritePngChunk(f, "IEND", nullptr, 0);
    fclose(f);
    return true;
}

static bool WriteRaw565(const std::string& path, const uint8_t* rgb565, int w, int h) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const size_t n = (size_t)w * (size_t)h * 2;
    const bool ok = fwrite(rgb565, 1, n, f) == n;
    fclose(f);
    return ok;
}

// 与真机 HudRenderer::DumpFrame 的 payload 同格式：8 字节头（u16 画布宽高 +
// u16 降采样宽高，小端）+ dw*dh 个 RGB565 小端像素（4x4 平均）。
static bool WriteDump80(const std::string& path, const uint8_t* rgb565, int w, int h) {
    const int kDown = 4;
    const int dw = w / kDown, dh = h / kDown;
    std::vector<uint8_t> out;
    out.reserve(8 + (size_t)dw * dh * 2);
    auto put16 = [&](uint16_t v) {
        out.push_back((uint8_t)(v & 0xFF));
        out.push_back((uint8_t)(v >> 8));
    };
    put16((uint16_t)w);
    put16((uint16_t)h);
    put16((uint16_t)dw);
    put16((uint16_t)dh);
    const uint16_t* src = (const uint16_t*)rgb565;
    for (int y = 0; y < dh; y++) {
        for (int x = 0; x < dw; x++) {
            int r = 0, g = 0, b = 0;
            for (int dy = 0; dy < kDown; dy++) {
                for (int dx = 0; dx < kDown; dx++) {
                    const uint16_t p = src[(size_t)(y * kDown + dy) * w + (x * kDown + dx)];
                    r += (p >> 11) & 0x1F;
                    g += (p >> 5) & 0x3F;
                    b += p & 0x1F;
                }
            }
            const int n = kDown * kDown;
            put16((uint16_t)(((r / n) << 11) | ((g / n) << 5) | (b / n)));
        }
    }
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    Options opt;
    if (!ParseArgs(argc, argv, &opt)) return 2;
    MakeDirs(opt.out);

    srand(1);  // 固定随机种子：口型/眨眼/扫视的序列输出可复现
    lv_shim_set_time_ms(0);

    shizhou_avatar::LvglAvatar avatar;
    if (!avatar.Init(nullptr, kW, kH)) {
        fprintf(stderr, "avatar Init failed\n");
        return 1;
    }

    if (opt.speak_ms >= 0) avatar.StartSpeaking((uint32_t)opt.speak_ms);
    avatar.SetExpression(shizhou_avatar::MapEmotion(opt.expr.c_str()));
    if (!opt.overlay.empty()) {
        shizhou_avatar::Overlay o;
        std::string bad;
        if (!ApplyOverlayNames(o, opt.overlay, &bad)) {
            fprintf(stderr, "unknown overlay: %s\n", bad.c_str());
            return 2;
        }
        avatar.SetOverlay(o);
    }
    if (opt.gaze_set) avatar.SetGaze(opt.gaze_h, opt.gaze_v);
    if (opt.hud && !avatar.EnableHud()) {
        fprintf(stderr, "HUD init failed\n");
        return 1;
    }

    for (int i = 0; i < opt.frames; i++) {
        lv_shim_set_time_ms((uint32_t)(i * opt.tick_ms));
        lv_shim_run_timers();  // 触发 avatar 的 50 ms lv_timer → OnTick → Draw

        const uint8_t* buf = avatar.CanvasBuf();
        if (!buf) {
            fprintf(stderr, "canvas buffer missing\n");
            return 1;
        }
        char path[1024];
        snprintf(path, sizeof(path), "%s/frame_%03d.rgb", opt.out.c_str(), i);
        if (!WriteRaw565(path, buf, kW, kH)) {
            fprintf(stderr, "failed to write %s\n", path);
            return 1;
        }
        snprintf(path, sizeof(path), "%s/frame_%03d.png", opt.out.c_str(), i);
        if (!WritePng(path, buf, kW, kH)) {
            fprintf(stderr, "failed to write %s\n", path);
            return 1;
        }
        if (opt.dump80) {
            snprintf(path, sizeof(path), "%s/frame_%03d_80x60.bin", opt.out.c_str(), i);
            if (!WriteDump80(path, buf, kW, kH)) {
                fprintf(stderr, "failed to write %s\n", path);
                return 1;
            }
        }
    }
    printf("%d frame(s) -> %s\n", opt.frames, opt.out.c_str());
    return 0;
}
