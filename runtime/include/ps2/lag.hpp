#pragma once

// (ours, 2026-11-30) THE LAG DEBUGGER: where each frame's time goes on the emulation thread. PS2_LAG=<file> turns it on (off: one
// well-predicted branch per hook, nothing else). Each hook is a Scope naming a part; time is EXCLUSIVE (a part inside another is taken
// out of the outer one), so the parts of a frame add up to its wall time, and "ee" is whatever was not inside any hook: the
// recompiled game code and the runtime around it. The file gets, every 60 frames, one line of averages and the worst frame; at once,
// one line for every SPIKE (a frame over 1.5 x 16.67 ms) with its whole breakdown; at the end a summary of the run.
// It never changes timing or behaviour (it only reads the clock). Lessons from each fix become parts here (see LEARNED.md).
#include <chrono>
#include <cstdint>
#include <cstdlib>

namespace ps2::lag {

// kWaitDraw (ours, 2026-11-30 overnight): the emulation thread waiting for the drawing or vector-unit thread (a window run lets it run only
// two pictures ahead); before, that wait was counted as "ee".
enum Part : int { kEe = 0, kVu0, kVu1, kGsDraw, kGpuWait, kLive, kIop, kDisc, kWaitDraw, kParts };

inline bool on() {
    static const bool value = [] {
        const char *f = std::getenv("PS2_LAG");
        return f && *f;
    }();
    return value;
}

void enter(Part p);
void leave();
void frame_end(std::uint64_t frame);
// (ours, 2026-11-30 overnight) the drawing thread's own frames (called when it hands a picture to the screen): its parts, every 60
// pictures, as "draw thread" lines ("ee" there = everything outside a hook: waiting for work, presenting, the rest of its loop)
void side_frame_end(std::uint64_t frame);
// counts shown with the times (batches, VU0 slices, ...): add n to counter k (0..3)
void count(int k, std::uint64_t n = 1);

struct Scope {
    bool active;
    explicit Scope(Part p) : active(on()) {
        if (active) enter(p);
    }
    ~Scope() {
        if (active) leave();
    }
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;
};

}  // namespace ps2::lag
