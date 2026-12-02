// (ours, 2026-11-30) The lag debugger (include/ps2/lag.hpp says what it is for and how to read its file).
#include "ps2/lag.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <x86intrin.h>

namespace ps2::lag {

namespace {

using Clock = std::chrono::steady_clock;
// (ours, 2026-11-30) the time stamp counter, not steady_clock: ~35,000 scopes a gameplay frame read the clock, and steady_clock::now plus
// the charge cost 15-17 % of the frame in the host profile (prof12.txt), so the debugger measured itself. Ticks are turned into
// milliseconds once a frame, against steady_clock over the whole run (an invariant counter on every x86-64 CPU since ~2008).
inline std::uint64_t ticks() { return __rdtsc(); }

const char *const kNames[kParts] = {"ee", "vu0", "vu1", "gs-draw", "gpu-wait", "live-translate", "iop", "disc", "wait-draw"};
const char *const kCounts[4] = {"batches", "vu0-slices", "vu0-starts", "draws"};

// Only the emulation thread's frames are summed (the thread that calls frame_end); the other threads' scopes land in their own copy.
// (ours, 2026-11-30 overnight) CONSTANT-INITIALIZED: with "since = ticks()" the thread_local needed a dynamic initializer, so every
// access went through the compiler's TLS wrapper (an init-guard call): charge+enter+leave were still 17 % of a gameplay frame in
// prof13.txt after the rdtsc change. since = 0 is set at the thread's first hook (only the emulation thread's frames are summed,
// and its first frame_end clears the parts anyway).
struct Thread {
    int stack[16] = {};
    int depth = 0;
    std::uint64_t since = 0;
    double part[kParts] = {};
    std::uint64_t counts[4] = {};
};
constinit thread_local Thread t;

struct Totals {
    double part[kParts] = {};
    std::uint64_t counts[4] = {};
    double worst = 0;
    std::uint64_t worst_frame = 0, frames = 0, spikes = 0;
};
Totals g_window, g_run;
std::FILE *g_file = nullptr;
std::mutex g_lock;
Clock::time_point g_frame_start = Clock::now();
bool g_started = false;

std::FILE *file() {
    if (!g_file) {
        g_file = std::fopen(std::getenv("PS2_LAG"), "w");
        if (g_file) std::fprintf(g_file, "# lag debugger: ms per frame by part (exclusive), counts per frame; spikes over 25 ms in full\n");
        std::atexit([] {
            if (!g_file || !g_run.frames) return;
            std::fprintf(g_file, "SUMMARY %llu frames, %llu spikes, worst %.2f ms (frame %llu), average:", static_cast<unsigned long long>(g_run.frames),
                         static_cast<unsigned long long>(g_run.spikes), g_run.worst, static_cast<unsigned long long>(g_run.worst_frame));
            double total = 0;
            for (double v : g_run.part) total += v;
            std::fprintf(g_file, " total %.2f", total / g_run.frames);
            for (int i = 0; i < kParts; ++i) std::fprintf(g_file, " %s %.2f", kNames[i], g_run.part[i] / g_run.frames);
            for (int i = 0; i < 4; ++i) std::fprintf(g_file, " %s %.0f", kCounts[i], static_cast<double>(g_run.counts[i]) / g_run.frames);
            std::fprintf(g_file, "\n");
            std::fclose(g_file);
        });
    }
    return g_file;
}

void charge(std::uint64_t now) {
    if (!t.since) [[unlikely]] t.since = now;
    const int cur = t.depth ? t.stack[t.depth - 1] : kEe;
    t.part[cur] += static_cast<double>(now - t.since);   // ticks (frame_end turns them into ms)
    t.since = now;
}

}  // namespace

void enter(Part p) {
    const auto now = ticks();
    charge(now);
    if (t.depth < 16) t.stack[t.depth] = p;
    ++t.depth;
}

void leave() {
    const auto now = ticks();
    charge(now);
    if (t.depth) --t.depth;
}

void count(int k, std::uint64_t n) {
    if (on() && k >= 0 && k < 4) t.counts[k] += n;
}

// (ours, 2026-11-30 overnight) the drawing thread's pictures: its parts summed per 60 pictures, one "draw thread" line each
std::atomic<double> g_ms_per_tick{1.0 / 3.0e6};   // set by the emulation thread's frame_end (the counter's measured rate)
void side_frame_end(std::uint64_t frame) {
    if (!on()) return;
    charge(ticks());
    static double sum[kParts] = {}, worst = 0;
    static std::uint64_t n = 0, worst_frame = 0;
    double total = 0;
    for (int i = 0; i < kParts; ++i) {
        t.part[i] *= g_ms_per_tick.load(std::memory_order_relaxed);
        total += t.part[i];
        sum[i] += t.part[i];
        t.part[i] = 0;
    }
    if (total > worst) worst = total, worst_frame = frame;
    if (++n < 60) return;
    std::lock_guard<std::mutex> hold(g_lock);
    if (std::FILE *f = file()) {
        double all = 0;
        for (double v : sum) all += v;
        std::fprintf(f, "draw thread, 60 pictures to %llu: worst %.2f ms (picture %llu), average: total %.2f", static_cast<unsigned long long>(frame), worst,
                     static_cast<unsigned long long>(worst_frame), all / 60.0);
        for (int i = 0; i < kParts; ++i) std::fprintf(f, " %s %.2f", i == kEe ? "other" : kNames[i], sum[i] / 60.0);
        std::fprintf(f, "\n");
    }
    for (double &v : sum) v = 0;
    worst = 0;
    n = 0;
    for (auto &c : t.counts) c = 0;
}

void frame_end(std::uint64_t frame) {
    if (!on()) return;
    const auto now = ticks();
    charge(now);
    std::lock_guard<std::mutex> hold(g_lock);
    std::FILE *f = file();
    static std::uint64_t tsc0 = 0;
    static Clock::time_point wall0;
    if (!g_started) {  // the first call only starts the clock: the time before it is the boot, not a frame
        g_started = true;
        tsc0 = now;
        wall0 = Clock::now();
        for (double &v : t.part) v = 0;
        for (auto &c : t.counts) c = 0;
        return;
    }
    // ticks -> ms, by the counter's rate over the run so far (the first frame: an estimate of 3 GHz until there is time to measure)
    const double wall_ms = std::chrono::duration<double, std::milli>(Clock::now() - wall0).count();
    const double ms_per_tick = now > tsc0 && wall_ms > 1.0 ? wall_ms / static_cast<double>(now - tsc0) : 1.0 / 3.0e6;
    g_ms_per_tick.store(ms_per_tick, std::memory_order_relaxed);
    for (double &v : t.part) v *= ms_per_tick;
    double total = 0;
    for (double v : t.part) total += v;
    for (int i = 0; i < kParts; ++i) {
        g_window.part[i] += t.part[i];
        g_run.part[i] += t.part[i];
    }
    for (int i = 0; i < 4; ++i) {
        g_window.counts[i] += t.counts[i];
        g_run.counts[i] += t.counts[i];
    }
    ++g_window.frames;
    ++g_run.frames;
    for (Totals *s : {&g_window, &g_run})
        if (total > s->worst) {
            s->worst = total;
            s->worst_frame = frame;
        }
    // (ours, 2026-12-01) PS2_LAG_SPIKE_MS=<ms>: the line per slow frame from this length on (default 25). His rule: 60 fps with no frame
    // over 16.7 ms, on his PC and on the minimum spec, so the checks list every frame over 16.7.
    static const double spike_ms = [] {
        const char *v = std::getenv("PS2_LAG_SPIKE_MS");
        return v ? std::atof(v) : 25.0;
    }();
    if (total > spike_ms && f) {
        ++g_run.spikes;
        std::fprintf(f, "SPIKE frame %llu %.2f ms:", static_cast<unsigned long long>(frame), total);
        for (int i = 0; i < kParts; ++i)
            if (t.part[i] >= 0.05) std::fprintf(f, " %s %.2f", kNames[i], t.part[i]);
        for (int i = 0; i < 4; ++i) std::fprintf(f, " %s %llu", kCounts[i], static_cast<unsigned long long>(t.counts[i]));
        std::fprintf(f, "\n");
    }
    if (g_window.frames == 60 && f) {
        std::fprintf(f, "frames %llu-%llu worst %.2f ms (frame %llu), average:", static_cast<unsigned long long>(frame - 59), static_cast<unsigned long long>(frame),
                     g_window.worst, static_cast<unsigned long long>(g_window.worst_frame));
        double sum = 0;
        for (double v : g_window.part) sum += v;
        std::fprintf(f, " total %.2f", sum / 60.0);
        for (int i = 0; i < kParts; ++i) std::fprintf(f, " %s %.2f", kNames[i], g_window.part[i] / 60.0);
        for (int i = 0; i < 4; ++i) std::fprintf(f, " %s %.0f", kCounts[i], static_cast<double>(g_window.counts[i]) / 60.0);
        std::fprintf(f, " | %.1f fps\n", sum > 0 ? 60000.0 / sum : 0.0);
        std::fflush(f);
        g_window = Totals{};
    }
    for (double &v : t.part) v = 0;
    for (auto &c : t.counts) c = 0;
}

}  // namespace ps2::lag
