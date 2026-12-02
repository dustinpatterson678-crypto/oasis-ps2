// (ours, 2026-11-30) REIGNITED visual passes: see reignited.hpp (where they run, the rule that OFF is the original) and
// reignited.wgsl (what each pass does). projects\ratchet\REIGNITED.md holds the look target and the sources.

#include "reignited.hpp"

#include "../gs.hpp"
#include "ps2/os.hpp"
#include "ps2/video.hpp"
#include "r3d.hpp"

#include <webgpu/webgpu.h>
#ifndef __EMSCRIPTEN__
#include <webgpu/wgpu.h>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <atomic>

extern const char kReignitedShader[];

namespace ps2::gs::gpu::reignited {

namespace {

enum Preset { kOff, kLow, kMedium, kHigh, kUltra };
const char *const kPresetNames[] = {"off", "low", "medium", "high", "ultra"};

// One setting set: the preset fills it, then each line of the settings file may change one value.
struct Settings {
    int preset = kOff;
    bool grade = false, bloom = false, ao = false, sharpen = false;
    bool light = false, spill = false;  // the lighting terms (2026-11-30 19:xx): key light from the normals, light spill from glow
    float key_strength = 0.35f, spill_strength = 0.8f, key_x = 0.25f, key_y = 1.0f;
    bool split = false;
    bool nis = false;  // UPSCALER row: NVIDIA Image Scaling in the present pass = video option bit 3 (the speed session's blit.wgsl nis_scene)
    int rt = 0;   // RAY TRACING row (2026-12-01): 0 off, 1 V2 (the look he approved), 2 V3 (texture-colour base); saved as "raytracing = off|v2|v3" ("on" = v2)
    bool reflex_given = false;  // the file has a "reflex =" line
    int reflex = 0;  // REFLEX row (2026-12-01, the speed session's NVIDIA Reflex, ps2/video.hpp): 0 off, 1 on, 2 on + boost; "reflex = off|on|boost"
    float split_at = 0.5f;  // of the picture's width
    float bloom_strength = 0.3f, bloom_threshold = 1.0f, bloom_knee = 0.5f;
    int bloom_levels = 5;
    float ao_strength = 0.8f, ao_radius = 12.0f;
    int ao_samples = 8;
    float sharpen_amount = 0.12f;
    float vibrance = 0.12f, contrast = 0.10f, cool = 0.5f, lift = 0.015f;
    float tan_y = 0.62f, aspect = 4.0f / 3.0f;
    int view = 0;  // debug: 1 depth, 2 AO, 3 glow only
};

void apply_preset(Settings &s, int preset) {
    s.preset = preset;
    s.grade = preset >= kLow;
    s.sharpen = preset >= kLow;
    s.bloom = preset >= kMedium;
    s.ao = preset >= kMedium;
    s.light = preset >= kMedium;
    s.spill = preset >= kMedium;
    s.key_strength = preset >= kUltra ? 0.45f : preset >= kHigh ? 0.35f : 0.25f;
    s.spill_strength = preset >= kUltra ? 1.0f : preset >= kHigh ? 0.8f : 0.6f;
    s.bloom_levels = preset >= kUltra ? 6 : preset >= kHigh ? 5 : 4;
    s.ao_samples = preset >= kUltra ? 16 : preset >= kHigh ? 10 : 6;
    s.ao_radius = preset >= kUltra ? 16.0f : preset >= kHigh ? 13.0f : 10.0f;
}

int preset_of(std::string v) {
    for (char &c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (int i = 0; i < 5; ++i)
        if (v == kPresetNames[i]) return i;
    return -1;
}

std::string trim(const std::string &s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

struct SettingsFile {
    std::string path;
    std::filesystem::file_time_type stamp{};
    bool had = false;
    unsigned countdown = 0;
    Settings now;
    bool shots = false;
    bool told = false;

    void init() {
        path = os::env("PS2_REIGNITED_FILE");
        if (path.empty()) path = "reignited.ini";
        shots = os::env("PS2_REIGNITED_SHOTS") == "1";
        load(true);
    }

    // read again when the file changed (looked at about twice a second, so the setting follows an edit while the game runs)
    void poll() {
        apply_menu();
        if (countdown--) return;
        countdown = 30;
        load(false);
    }

    // The game's own Game Settings rows (reignited_menu.cpp, emulation thread) hand their choice over here (drawing thread).
    // It is kept in the settings file when there is one (his folder's), so it survives a restart; without a file it lives in memory.
    std::atomic<int> menu_preset{-1}, menu_compare{-1}, menu_nis{-1}, menu_rt{-1}, menu_reflex{-1};

    // the upscaler lives in the video options (bit 3), not in our passes: set it from the settings
    static void apply_nis(bool on) { ps2::set_video_nis(on); }  // its own atomic since 2026-12-01 (the window's look keys cannot drop it)
    // the RAY TRACING row: r3d on with ray tracing (his verdict on raytracing-v2-labelled.png, 2026-12-01: "it actually looks decent ...
    // not so bad it drowns out the game's feel"), off = nothing of r3d runs (one flag test per shape)
    static void apply_rt(int mode) {
        static int last = -1;
        if (last == mode) return;
        last = mode;
        r3d::set_v3(mode == 2);
        r3d::set(mode > 0, 1.0f);
    }
    static const char *rt_word(int mode) { return mode == 2 ? "v3" : mode == 1 ? "v2" : "off"; }
    static void apply_reflex(int mode) { ps2::set_reflex(mode); }  // takes effect on the next frame; nothing runs while 0
    static const char *reflex_word(int mode) { return mode == 2 ? "boost" : mode == 1 ? "on" : "off"; }
    // The main session's real-3D light (r3d.hpp) follows the REIGNITED preset: OFF/LOW off, MEDIUM 0.6, HIGH/ULTRA 1.0. Held back
    // behind PS2_REIGNITED_R3D=1 until that session says its look is ready (its word, 2026-12-01 00:0x).
    static void drive_r3d(int preset) {
        static const bool allowed = os::env("PS2_REIGNITED_R3D") == "1";
        if (!allowed) return;
        static int last = -1;
        if (preset == last) return;
        last = preset;
        r3d::set(preset >= kMedium, preset >= kHigh ? 1.0f : 0.6f);
    }

    void apply_menu() {
        const int p = menu_preset.exchange(-1), cmp = menu_compare.exchange(-1), nis = menu_nis.exchange(-1), rt = menu_rt.exchange(-1), rx = menu_reflex.exchange(-1);
        if (p < 0 && cmp < 0 && nis < 0 && rt < 0 && rx < 0) return;
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) {
            Settings next = now;
            if (p >= 0) apply_preset(next, p);
            if (cmp >= 0) next.split = cmp != 0;
            if (nis >= 0) next.nis = nis != 0;
            if (rt >= 0) next.rt = rt;
            if (rx >= 0) next.reflex = rx;
            now = next;
            apply_nis(now.nis);
            apply_rt(now.rt);
            apply_reflex(now.reflex);
            drive_r3d(now.preset);
            report();
            return;
        }
        std::vector<std::string> lines;
        {
            std::ifstream f(path);
            for (std::string line; std::getline(f, line);) lines.push_back(line);
        }
        bool have_p = false, have_c = false, have_n = false, have_r = false, have_x = false;
        for (std::string &line : lines) {
            std::string key = trim(line.substr(0, line.find('=')));
            for (char &ch : key) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (line.find('=') == std::string::npos || (!key.empty() && key[0] == '#')) continue;
            if (key == "preset" && p >= 0) line = std::string("preset = ") + kPresetNames[p], have_p = true;
            if ((key == "compare" || key == "split") && cmp >= 0) line = std::string("compare = ") + (cmp ? "on" : "off"), have_c = true;
            if ((key == "upscaler" || key == "nis") && nis >= 0) line = std::string("upscaler = ") + (nis ? "nis" : "off"), have_n = true;
            if ((key == "raytracing" || key == "rt") && rt >= 0) line = std::string("raytracing = ") + rt_word(rt), have_r = true;
            if (key == "reflex" && rx >= 0) line = std::string("reflex = ") + reflex_word(rx), have_x = true;
        }
        if (p >= 0 && !have_p) lines.push_back(std::string("preset = ") + kPresetNames[p]);
        if (cmp >= 0 && !have_c) lines.push_back(std::string("compare = ") + (cmp ? "on" : "off"));
        if (nis >= 0 && !have_n) lines.push_back(std::string("upscaler = ") + (nis ? "nis" : "off"));
        if (rt >= 0 && !have_r) lines.push_back(std::string("raytracing = ") + rt_word(rt));
        if (rx >= 0 && !have_x) lines.push_back(std::string("reflex = ") + reflex_word(rx));
        {
            std::ofstream f(path, std::ios::trunc);
            for (const std::string &line : lines) f << line << '\n';
        }
        load(true);
    }

    void load(bool first) {
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        if (!exists) {
            if (first || had) {
                Settings s;
                const int p = preset_of(os::env("PS2_REIGNITED"));
                apply_preset(s, p < 0 ? kOff : p);
                env_overrides(s);
                now = s;
                had = false;
                report();
            }
            return;
        }
        const auto t = std::filesystem::last_write_time(path, ec);
        if (!first && had && t == stamp) return;
        stamp = t;
        had = true;
        std::ifstream f(path);
        std::vector<std::pair<std::string, std::string>> lines;
        int preset = kOff;
        for (std::string line; std::getline(f, line);) {
            const std::size_t hash = line.find_first_of("#;");
            if (hash != std::string::npos) line.resize(hash);
            const std::size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
            for (char &c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (key == "preset" || key == "reignited") {
                const int p = preset_of(value);
                if (p >= 0) preset = p;
            } else {
                lines.emplace_back(key, value);
            }
        }
        Settings s;
        apply_preset(s, preset);
        for (const auto &[key, value] : lines) set(s, key, value);
        env_overrides(s);
        now = s;
        apply_nis(now.nis);  // his folder's file carries the UPSCALER choice
        apply_rt(now.rt);
        if (now.reflex_given) apply_reflex(now.reflex);  // only when his file names it: PS2_REFLEX at start stays in force otherwise
        drive_r3d(now.preset);
        report();
    }

    static bool on_word(const std::string &v) { return v == "1" || v == "on" || v == "true" || v == "yes"; }

    static void set(Settings &s, const std::string &key, const std::string &value) {
        const float f = static_cast<float>(std::atof(value.c_str()));
        std::string v = value;
        for (char &c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (key == "grade" || key == "tonemap") s.grade = on_word(v);
        else if (key == "bloom" || key == "glow") s.bloom = on_word(v);
        else if (key == "ao" || key == "ssao") s.ao = on_word(v);
        else if (key == "sharpen") s.sharpen = on_word(v);
        else if (key == "light" || key == "keylight") s.light = on_word(v);
        else if (key == "spill") s.spill = on_word(v);
        else if (key == "light_strength") s.key_strength = std::clamp(f, 0.0f, 2.0f);
        else if (key == "spill_strength") s.spill_strength = std::clamp(f, 0.0f, 4.0f);
        else if (key == "split" || key == "compare") s.split = on_word(v);
        else if (key == "upscaler" || key == "nis") s.nis = v == "nis" || on_word(v);
        else if (key == "raytracing" || key == "rt") s.rt = v == "v3" ? 2 : (v == "v2" || on_word(v)) ? 1 : 0;
        else if (key == "reflex") s.reflex = v == "boost" ? 2 : on_word(v) ? 1 : 0, s.reflex_given = true;
        else if (key == "split_at") s.split_at = std::clamp(f, 0.0f, 1.0f);
        else if (key == "bloom_strength") s.bloom_strength = std::max(f, 0.0f);
        else if (key == "bloom_threshold") s.bloom_threshold = std::max(f, 0.0f);
        else if (key == "bloom_knee") s.bloom_knee = std::max(f, 0.0f);
        else if (key == "bloom_levels") s.bloom_levels = std::clamp(std::atoi(value.c_str()), 1, 8);
        else if (key == "ao_strength") s.ao_strength = std::max(f, 0.0f);
        else if (key == "ao_radius") s.ao_radius = std::clamp(f, 1.0f, 64.0f);
        else if (key == "ao_samples") s.ao_samples = std::clamp(std::atoi(value.c_str()), 1, 32);
        else if (key == "sharpen_amount") s.sharpen_amount = std::clamp(f, 0.0f, 0.25f);
        else if (key == "vibrance") s.vibrance = f;
        else if (key == "contrast") s.contrast = f;
        else if (key == "cool") s.cool = f;
        else if (key == "lift") s.lift = f;
        else if (key == "tan_y") s.tan_y = std::max(f, 0.05f);
        else if (key == "aspect") s.aspect = std::max(f, 0.1f);
        else if (key == "view") s.view = std::clamp(std::atoi(value.c_str()), 0, 4);
    }

    static void env_overrides(Settings &s) {
        if (const std::string v = os::env("PS2_REIGNITED_SPLIT"); !v.empty()) s.split = on_word(v);
        if (const std::string v = os::env("PS2_REIGNITED_VIEW"); !v.empty()) s.view = std::clamp(std::atoi(v.c_str()), 0, 4);
        // PS2_REIGNITED_ONLY=bloom: every other pass off (to time and look at one pass alone)
        if (const std::string v = os::env("PS2_REIGNITED_ONLY"); !v.empty()) {
            s.grade = v == "grade" || v == "tonemap";
            s.bloom = v == "bloom";
            s.ao = v == "ao";
            s.sharpen = v == "sharpen";
            s.light = v == "light";
            s.spill = v == "spill";
        }
    }

    void report() {
        const Settings &s = now;
        std::fprintf(stderr, "[reignited] %s (settings: %s%s): grade %s, glow %s (%d levels), AO %s (%d samples, %.0f px), sharpen %s, split %s%s\n",
                     kPresetNames[s.preset], had ? path.c_str() : "no file", had ? "" : ", PS2_REIGNITED", s.grade ? "on" : "off", s.bloom ? "on" : "off",
                     s.bloom_levels, s.ao ? "on" : "off", s.ao_samples, s.ao_radius, s.sharpen ? "on" : "off", s.split ? "on" : "off",
                     shots ? ", pictures too (PS2_REIGNITED_SHOTS)" : "");
    }
};

SettingsFile g_file;
bool g_inited = false;

bool any(const Settings &s) { return s.grade || s.bloom || s.ao || s.sharpen || s.light || s.spill || s.split || s.view != 0; }

// The uniform record of one pass (reignited.wgsl struct P), 256 bytes apart (the dynamic-offset alignment).
struct Record {
    std::uint32_t w, h, nw, nh;
    std::uint32_t scale, field, flags, split;
    std::uint32_t zbp, zpsm, fbw, dbx;
    std::uint32_t dby, halved, ao_samples, frame;
    float bloom_strength, bloom_threshold, bloom_knee, ao_strength;
    float ao_radius, sharpen, vibrance, contrast;
    float cool, lift, tan_y, aspect;
    std::uint32_t sw, sh, dw, dh;
    std::uint32_t soff, doff, boff, view;
    std::uint32_t sharp_step, levels, zlim_x, zlim_y;
    float zscale_x, zscale_y;
    std::uint32_t own_depth, pad0;
    float key_strength, spill_strength, key_x, key_y;
};
static_assert(sizeof(Record) == 192, "reignited.wgsl struct P");
constexpr std::uint32_t kStride = 256;
constexpr std::uint32_t kMaxRecords = 32;

struct Pending {
    bool on = false;
    DisplaySource src{};
    std::uint32_t scratch_at = 0, scale = 1;
    std::uint64_t zbuf = 0;
    std::uint32_t frame = 0;
    std::uint32_t zlim_x = 2047, zlim_y = 2047;
    bool own_depth = false;  // the 3D drew into another frame buffer than the shown one (copied onto it)
} g_pending;

enum Entry { kDepth, kAo, kAoBlur, kBright, kDown, kUp, kComposite, kEntries };
const char *const kEntryNames[kEntries] = {"depth_main", "ao_main", "ao_blur", "bright", "down", "up", "composite"};

struct Gpu {
    WGPUDevice device = nullptr;
    WGPUBindGroupLayout layout = nullptr;
    WGPUPipelineLayout pipeline_layout = nullptr;
    WGPUComputePipeline pipelines[kEntries] = {};
    bool failed = false;
    WGPUBuffer src = nullptr, depth = nullptr, ao = nullptr, bloom = nullptr, uniforms = nullptr;
    std::uint64_t src_bytes = 0, depth_bytes = 0, ao_bytes = 0, bloom_bytes = 0;
    WGPUBuffer bound_vram = nullptr, bound_tables = nullptr, bound_scratch = nullptr;
    WGPUBindGroup group = nullptr;
    // GPU time of the three groups (timestamps): depth + AO, glow, final
    WGPUQuerySet queries = nullptr;
    WGPUBuffer resolve = nullptr, read = nullptr;
    bool to_map = false, mapping = false, ready = false;
    double sum_ms[3] = {}, max_ms[3] = {};
    std::uint32_t timed = 0;
    std::uint32_t last_w = 0, last_h = 0, last_scale = 0;
} g;

WGPUStringView sv(const char *s) { return WGPUStringView{s, WGPU_STRLEN}; }

WGPUBuffer make(WGPUDevice device, std::uint64_t size, WGPUBufferUsage usage) {
    WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
    d.size = std::max<std::uint64_t>(size, 16);
    d.usage = usage;
    return wgpuDeviceCreateBuffer(device, &d);
}

bool build_pipelines(WGPUDevice device, bool timestamps) {
    std::string text;
    if (const std::string path = os::env("PS2_REIGNITED_SHADER"); !path.empty()) {  // for working on the shader without a rebuild
        std::ifstream f(path, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        std::fprintf(stderr, "[reignited] shader from %s (%zu bytes)\n", path.c_str(), text.size());
    }
    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = text.empty() ? sv(kReignitedShader) : WGPUStringView{text.data(), text.size()};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(device, &md);
    if (!module) return false;
    WGPUBindGroupLayoutEntry le[8];
    const WGPUBufferBindingType types[8] = {WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Storage,
                                            WGPUBufferBindingType_Storage, WGPUBufferBindingType_Storage, WGPUBufferBindingType_Storage,
                                            WGPUBufferBindingType_Storage, WGPUBufferBindingType_Uniform};
    for (int i = 0; i < 8; ++i) {
        le[i] = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        le[i].binding = static_cast<std::uint32_t>(i);
        le[i].visibility = WGPUShaderStage_Compute;
        le[i].buffer.type = types[i];
        le[i].buffer.hasDynamicOffset = i == 7;
        le[i].buffer.minBindingSize = i == 7 ? sizeof(Record) : 0;
    }
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 8;
    ld.entries = le;
    g.layout = wgpuDeviceCreateBindGroupLayout(device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &g.layout;
    g.pipeline_layout = wgpuDeviceCreatePipelineLayout(device, &pld);
    for (int e = 0; e < kEntries; ++e) {
        WGPUComputePipelineDescriptor cd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
        cd.layout = g.pipeline_layout;
        cd.compute.module = module;
        cd.compute.entryPoint = sv(kEntryNames[e]);
        g.pipelines[e] = wgpuDeviceCreateComputePipeline(device, &cd);
        if (!g.pipelines[e]) {
            std::fprintf(stderr, "[reignited] pipeline %s not made: passes off\n", kEntryNames[e]);
            wgpuShaderModuleRelease(module);
            return false;
        }
    }
    wgpuShaderModuleRelease(module);
    g.uniforms = make(device, static_cast<std::uint64_t>(kStride) * kMaxRecords, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    if (timestamps) {
        WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        qd.type = WGPUQueryType_Timestamp;
        qd.count = 6;
        g.queries = wgpuDeviceCreateQuerySet(device, &qd);
        g.resolve = make(device, 6 * 8, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
        g.read = make(device, 6 * 8, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    return true;
}

// Grows a work buffer when the picture needs more; true when it was made again (the bind group must follow).
bool ensure(WGPUBuffer &b, std::uint64_t &have, std::uint64_t need, WGPUBufferUsage usage) {
    if (b && have >= need) return false;
    if (b) wgpuBufferRelease(b);
    have = std::max<std::uint64_t>(need, have + have / 4);
    b = make(g.device, have, usage);
    return true;
}

struct Level {
    std::uint32_t w, h, b_off, u_off;
};

void collect_time() {
    if (!g.ready) return;
    const auto *t = static_cast<const std::uint64_t *>(wgpuBufferGetConstMappedRange(g.read, 0, 6 * 8));
    if (t) {
        for (int i = 0; i < 3; ++i) {
            const double ms = t[i * 2 + 1] > t[i * 2] ? static_cast<double>(t[i * 2 + 1] - t[i * 2]) / 1e6 : 0.0;
            g.sum_ms[i] += ms;
            g.max_ms[i] = std::max(g.max_ms[i], ms);
        }
        if (++g.timed >= 300) {
            std::fprintf(stderr, "[reignited] GPU per frame at %ux (%ux%u), avg / worst of %u: depth+AO %.3f / %.3f ms, glow %.3f / %.3f ms, final %.3f / %.3f ms, all %.3f ms\n",
                         g.last_scale, g.last_w, g.last_h, g.timed, g.sum_ms[0] / g.timed, g.max_ms[0], g.sum_ms[1] / g.timed, g.max_ms[1], g.sum_ms[2] / g.timed,
                         g.max_ms[2], (g.sum_ms[0] + g.sum_ms[1] + g.sum_ms[2]) / g.timed);
            g.timed = 0;
            for (int i = 0; i < 3; ++i) g.sum_ms[i] = g.max_ms[i] = 0.0;
        }
    }
    wgpuBufferUnmap(g.read);
    g.ready = g.mapping = false;
}

// The depth buffers the 3D was drawn with since the last picture: per frame buffer it drew into (two, for double buffering), the
// ZBUF of its last shape with depth test GEQUAL/GREATER and depth writes on.
struct DepthSeen {
    std::uint32_t fbp = ~0u;
    std::uint64_t zbuf = 0;
    std::uint32_t shapes = 0;
};
DepthSeen g_seen[2];
std::uint32_t g_seen_next = 0;
std::uint64_t g_seen_last = 0;
// the largest scissor corner of those shapes since the last picture: the depth buffer holds the scene only inside it (Dreadzone
// Station 2026-11-30: the picture is 448 rows, the rows below the 3D's scissor are other data, read as depth they put AO noise on the HUD)
std::uint32_t g_zlim_x = 0, g_zlim_y = 0;

}  // namespace

bool g_track = false;

void note_draw(const Context &c) {
    const std::uint64_t test = c.test;
    if (!((test >> 16) & 1u) || ((test >> 17) & 3u) < 2u || ((c.zbuf >> 32) & 1u)) return;  // ZTE, ZTST >= GEQUAL, ZMSK off
    const std::uint32_t fbp = static_cast<std::uint32_t>(c.frame & 0x1FFu) * 32u;
    DepthSeen *e = g_seen[0].fbp == fbp ? &g_seen[0] : g_seen[1].fbp == fbp ? &g_seen[1] : nullptr;
    if (!e) {
        e = &g_seen[g_seen_next];
        g_seen_next ^= 1u;
        *e = DepthSeen{fbp, 0, 0};
    }
    e->zbuf = c.zbuf;
    ++e->shapes;
    g_seen_last = c.zbuf;
    g_zlim_x = std::max(g_zlim_x, static_cast<std::uint32_t>(c.scissor >> 16) & 0x7FFu);
    g_zlim_y = std::max(g_zlim_y, static_cast<std::uint32_t>(c.scissor >> 48) & 0x7FFu);
}

void frame(const DisplaySource &src, std::uint32_t scratch_at, std::uint32_t scale, bool window) {
    if (!g_inited) {
        g_file.init();
        g_inited = true;
        menu_install();
    }
    menu_frame();
    g_file.poll();
    const Settings &s = g_file.now;
    g_track = any(s);
    if (!any(s) || (!window && !g_file.shots)) {
        g_pending.on = false;
        return;
    }
    // the depth buffer the shown picture was drawn with: the one the 3D used while drawing into this frame buffer (note_draw);
    // else the last one any 3D used; else the registers of now (context 1 first)
    const ps2::gs::Context &c0 = ps2::gs::g_state.ctx[0], &c1 = ps2::gs::g_state.ctx[1];
    std::uint64_t zbuf = (c0.zbuf & 0x1FFu) || !(c1.zbuf & 0x1FFu) ? c0.zbuf : c1.zbuf;
    const char *why = "registers";
    if (g_seen[0].fbp == src.fbp && g_seen[0].shapes) zbuf = g_seen[0].zbuf, why = "3D into this buffer";
    else if (g_seen[1].fbp == src.fbp && g_seen[1].shapes) zbuf = g_seen[1].zbuf, why = "3D into this buffer";
    else if (g_seen_last) zbuf = g_seen_last, why = "last 3D";
    const bool own = std::strcmp(why, "last 3D") == 0;  // the 3D's frame buffer is not the shown one
    g_pending = Pending{true, src, scratch_at, scale, zbuf, g_pending.frame + 1, g_zlim_x ? g_zlim_x : 2047u, g_zlim_y ? g_zlim_y : 2047u, own};
    g_zlim_x = g_zlim_y = 0;
    static const bool log = os::env("PS2_REIGNITED_LOG") == "1";
    if (log)
        std::fprintf(stderr, "[reignited-z] pic %u (%s: zbuf %llx, 3D scissor to %u,%u; seen fbp %u x%u / fbp %u x%u) shown fbp %u fbw %u psm %u at %u,%u %ux%u | ctx0 frame %llx zbuf %llx test %llx | ctx1 frame %llx zbuf %llx test %llx\n",
                     g_pending.frame, why, static_cast<unsigned long long>(zbuf), g_pending.zlim_x, g_pending.zlim_y, g_seen[0].fbp, g_seen[0].shapes, g_seen[1].fbp, g_seen[1].shapes, src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, static_cast<unsigned long long>(c0.frame),
                     static_cast<unsigned long long>(c0.zbuf), static_cast<unsigned long long>(c0.test), static_cast<unsigned long long>(c1.frame),
                     static_cast<unsigned long long>(c1.zbuf), static_cast<unsigned long long>(c1.test));
}

int menu_preset() { return g_file.now.preset; }
bool menu_nis() { return g_file.now.nis; }
void menu_set_nis(int on) { g_file.menu_nis.store(on ? 1 : 0); }
int menu_rt() { return g_file.now.rt; }
void menu_set_rt(int mode) { g_file.menu_rt.store(std::clamp(mode, 0, 2)); }
int menu_reflex() { return g_file.now.reflex; }
void menu_set_reflex(int mode) { g_file.menu_reflex.store(std::clamp(mode, 0, 2)); }
bool menu_compare() { return g_file.now.split; }
void menu_set(int preset, int compare) {
    if (preset >= 0) g_file.menu_preset.store(std::clamp(preset, 0, 4));
    if (compare >= 0) g_file.menu_compare.store(compare ? 1 : 0);
}

void encode(WGPUCommandEncoder enc, const Device &d) {
    if (!g_pending.on) return;
    g_pending.on = false;
    if (g.failed) return;
    if (!g.device) {
        g.device = d.device;
        if (!build_pipelines(d.device, d.timestamps)) {
            g.failed = true;
            std::fprintf(stderr, "[reignited] shader not made: the picture stays the original\n");
            return;
        }
    }
    // the last frame's timestamps: map them now (that frame has been submitted), read them when mapped
    if (g.to_map && !g.mapping) {
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *, void *) {
            if (status == WGPUMapAsyncStatus_Success) g.ready = true;
            else g.mapping = false;
        };
        wgpuBufferMapAsync(g.read, WGPUMapMode_Read, 0, 6 * 8, cb);
        g.mapping = true;
        g.to_map = false;
    }
    collect_time();

    const Settings &s = g_file.now;
    const DisplaySource &src = g_pending.src;
    const std::uint32_t S = std::max<std::uint32_t>(g_pending.scale, 1);
    const std::uint32_t w = src.width * S, h = src.height * S, nw = src.width, nh = src.height;
    if (!w || !h) return;
    g.last_w = w, g.last_h = h, g.last_scale = S;

    // glow levels: level 0 at half the console resolution, each next one half again, while at least 8 pixels each way
    std::vector<Level> levels;
    std::uint32_t at = 0;
    for (std::uint32_t lw = std::max(nw / 2, 1u), lh = std::max(nh / 2, 1u); levels.size() < static_cast<std::size_t>(s.bloom_levels) && lw >= 8 && lh >= 8; lw /= 2, lh /= 2) {
        levels.push_back({lw, lh, at, at + lw * lh});
        at += 2 * lw * lh;
    }
    const bool depth_ok = (g_pending.zbuf & 0x1FFu) != 0;
    const bool bloom = s.bloom && !levels.empty();
    const bool spill = s.spill && !levels.empty();
    const bool chain = bloom || spill;  // the glow chain: shown as glow, used as light by the spill, or both
    const bool ao = s.ao && depth_ok;
    const bool light = s.light && depth_ok;
    const bool normals = ao || light;  // ao_main/ao_blur also make the smoothed normals

    const WGPUBufferUsage storage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
    bool rebind = !g.group || g.bound_vram != d.vram || g.bound_tables != d.tables || g.bound_scratch != d.scratch;
    rebind |= ensure(g.src, g.src_bytes, static_cast<std::uint64_t>(w) * h * 4, storage);
    rebind |= ensure(g.depth, g.depth_bytes, static_cast<std::uint64_t>(nw) * nh * 4, storage);
    rebind |= ensure(g.ao, g.ao_bytes, static_cast<std::uint64_t>(nw) * nh * 24, storage);
    rebind |= ensure(g.bloom, g.bloom_bytes, std::max<std::uint64_t>(at, 1) * 16, storage);
    if (rebind) {
        if (g.group) wgpuBindGroupRelease(g.group);
        WGPUBindGroupEntry e[8];
        const WGPUBuffer buffers[8] = {d.vram, d.tables, d.scratch, g.src, g.depth, g.ao, g.bloom, g.uniforms};
        for (int i = 0; i < 8; ++i) {
            e[i] = WGPU_BIND_GROUP_ENTRY_INIT;
            e[i].binding = static_cast<std::uint32_t>(i);
            e[i].buffer = buffers[i];
            e[i].size = i == 7 ? sizeof(Record) : WGPU_WHOLE_SIZE;
        }
        WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bd.layout = g.layout;
        bd.entryCount = 8;
        bd.entries = e;
        g.group = wgpuDeviceCreateBindGroup(g.device, &bd);
        g.bound_vram = d.vram, g.bound_tables = d.tables, g.bound_scratch = d.scratch;
    }

    Record base{};
    base.w = w, base.h = h, base.nw = nw, base.nh = nh;
    base.scale = S, base.field = g_pending.scratch_at;
    base.flags = (s.grade ? 1u : 0u) | (bloom ? 2u : 0u) | (ao ? 4u : 0u) | (s.sharpen ? 8u : 0u) | (light ? 16u : 0u) | (spill ? 32u : 0u);
    base.key_strength = s.key_strength, base.spill_strength = s.spill_strength, base.key_x = s.key_x, base.key_y = s.key_y;
    base.split = s.split ? static_cast<std::uint32_t>(std::lround(s.split_at * static_cast<float>(w))) : 0u;
    base.zlim_x = g_pending.zlim_x, base.zlim_y = g_pending.zlim_y;
    base.own_depth = g_pending.own_depth && g_pending.zlim_x < 2047u ? 1u : 0u;
    base.zscale_x = static_cast<float>(std::min(g_pending.zlim_x + 1u, 2048u)) / static_cast<float>(nw);
    base.zscale_y = static_cast<float>(std::min(g_pending.zlim_y + 1u, 2048u)) / static_cast<float>(nh);
    base.zbp = static_cast<std::uint32_t>(g_pending.zbuf & 0x1FFu) * 32u;
    base.zpsm = 0x30u | static_cast<std::uint32_t>((g_pending.zbuf >> 24) & 0xFu);
    base.fbw = src.fbw, base.dbx = src.dbx, base.dby = src.dby, base.halved = src.halved ? 1u : 0u;
    base.ao_samples = static_cast<std::uint32_t>(s.ao_samples), base.frame = g_pending.frame;
    base.bloom_strength = s.bloom_strength, base.bloom_threshold = s.bloom_threshold, base.bloom_knee = s.bloom_knee;
    base.ao_strength = s.ao_strength, base.ao_radius = s.ao_radius;
    base.sharpen = s.sharpen_amount, base.vibrance = s.vibrance, base.contrast = s.contrast, base.cool = s.cool, base.lift = s.lift;
    base.tan_y = s.tan_y, base.aspect = s.aspect;
    base.view = static_cast<std::uint32_t>(s.view);
    base.sharp_step = std::max<std::uint32_t>(S / 2, 1);
    base.levels = static_cast<std::uint32_t>(levels.size());

    struct Dispatch {
        Entry entry;
        std::uint32_t record, x, y;
        int group;  // 0 depth+AO, 1 glow, 2 final
    };
    std::vector<Record> records;
    std::vector<Dispatch> work;
    const auto add = [&](Entry e, const Record &r, std::uint32_t x, std::uint32_t y, int group) {
        work.push_back({e, static_cast<std::uint32_t>(records.size()), (x + 7) / 8, (y + 7) / 8, group});
        records.push_back(r);
    };
    if (normals || s.view == 1) {
        add(kDepth, base, nw, nh, 0);
        if (normals) {
            add(kAo, base, nw, nh, 0);
            add(kAoBlur, base, nw, nh, 0);
        }
    }
    if (chain) {
        Record r = base;
        r.dw = levels[0].w, r.dh = levels[0].h, r.doff = levels[0].b_off;
        add(kBright, r, r.dw, r.dh, 1);
        for (std::size_t i = 1; i < levels.size(); ++i) {
            r = base;
            r.sw = levels[i - 1].w, r.sh = levels[i - 1].h, r.soff = levels[i - 1].b_off;
            r.dw = levels[i].w, r.dh = levels[i].h, r.doff = levels[i].b_off;
            add(kDown, r, r.dw, r.dh, 1);
        }
        // the smallest level's "up" is its own glow: the up chain starts at the level above it, reading the smallest's b
        for (std::size_t i = levels.size() - 1; i-- > 0;) {
            r = base;
            const bool smallest_below = i + 1 == levels.size() - 1;
            r.sw = levels[i + 1].w, r.sh = levels[i + 1].h, r.soff = smallest_below ? levels[i + 1].b_off : levels[i + 1].u_off;
            r.dw = levels[i].w, r.dh = levels[i].h, r.doff = levels[i].u_off, r.boff = levels[i].b_off;
            add(kUp, r, r.dw, r.dh, 1);
        }
    }
    {
        Record r = base;
        if (chain) {
            r.dw = levels[0].w, r.dh = levels[0].h;
            r.boff = levels.size() == 1 ? levels[0].b_off : levels[0].u_off;
        }
        add(kComposite, r, w, h, 2);
    }
    if (records.size() > kMaxRecords) return;
    std::vector<std::uint8_t> bytes(records.size() * kStride, 0);
    for (std::size_t i = 0; i < records.size(); ++i) std::memcpy(bytes.data() + i * kStride, &records[i], sizeof(Record));
    wgpuQueueWriteBuffer(d.queue, g.uniforms, 0, bytes.data(), bytes.size());

    // the picture as the display step left it: the passes read this copy and write the field in place
    wgpuCommandEncoderCopyBufferToBuffer(enc, d.scratch, static_cast<std::uint64_t>(g_pending.scratch_at) * 4, g.src, 0, static_cast<std::uint64_t>(w) * h * 4);
    const bool timing = g.queries && !g.mapping && !g.ready && !g.to_map;
    for (int group = 0; group < 3; ++group) {
        bool has = false;
        for (const Dispatch &x : work) has |= x.group == group;
        WGPUPassTimestampWrites tw = WGPU_PASS_TIMESTAMP_WRITES_INIT;
        tw.querySet = g.queries;
        tw.beginningOfPassWriteIndex = static_cast<std::uint32_t>(group * 2);
        tw.endOfPassWriteIndex = static_cast<std::uint32_t>(group * 2 + 1);
        WGPUComputePassDescriptor cd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
        if (timing) cd.timestampWrites = &tw;
        if (!has && !timing) continue;
        WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, &cd);
        for (const Dispatch &x : work) {
            if (x.group != group) continue;
            wgpuComputePassEncoderSetPipeline(pass, g.pipelines[x.entry]);
            const std::uint32_t offset = x.record * kStride;
            wgpuComputePassEncoderSetBindGroup(pass, 0, g.group, 1, &offset);
            wgpuComputePassEncoderDispatchWorkgroups(pass, x.x, x.y, 1);
        }
        wgpuComputePassEncoderEnd(pass);
        wgpuComputePassEncoderRelease(pass);
    }
    if (timing) {
        wgpuCommandEncoderResolveQuerySet(enc, g.queries, 0, 6, g.resolve, 0);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g.resolve, 0, g.read, 0, 6 * 8);
        g.to_map = true;
    }
}

}  // namespace ps2::gs::gpu::reignited
