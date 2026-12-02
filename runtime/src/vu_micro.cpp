#include "ps2/lag.hpp"  // (ours) the lag debugger
#include "vu_micro.hpp"

#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "vif.hpp"
#include "vu_jit_web.hpp"
#include "hw.hpp"
#include "ps2/fpu.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/vu.hpp"
#include "ps2/vu_live.hpp"
#include "ps2/vu_ops.hpp"

#include "ps2/state.hpp"

#include <bit>
#include <algorithm>
#include <bitset>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace ps2::vu {

std::uint32_t g_trace_vu1_pc = 0;  // entry of the vector program run last (shown by the GS draw trace)

// The vector program that runs now: its entry, its key and whether it is a compiled one. For the report of a packet that does not end;
// defined below, where the table of entries is.
static void current_program(std::uint32_t &entry, std::uint64_t &key, bool &compiled);

namespace {

struct Unit {
    Vu0Regs *regs;
    std::uint8_t *code;
    std::uint8_t *data;
    std::uint32_t code_mask;
    std::uint32_t data_qwords;
    std::uint32_t tpc;
    vuops::FlagPipe *pipe = nullptr;
    // What a branch reads of the integer registers: the values from before the
    // previous instruction when that one wrote them (see BranchView).
    const std::uint16_t *branch_vi = nullptr;
    // FSSET waits for the upper instruction of its pair: the sticky flags it
    // sets replace those of the status that instruction writes (Metal Gear
    // Solid 3 clears them next to an OPMSUB before testing its collision
    // triangles). Follows upstream b7371e8.
    std::int32_t fsset = -1;
    // where this run of the interpreter started: a read of Q is decided from the pairs it can reach (q_read_kind)
    std::uint32_t start = 0;
};

Vu0Regs g_vu1;
std::uint32_t g_generation[2] = {1, 1};
std::uint32_t g_top = 0, g_itop = 0;
std::uint32_t g_vu1_entry = 0;  // where the VU1 program that runs was started (entry())

struct QDelay {
    std::uint32_t generation = 0, start = 0, value = 0;
};

QDelay g_q_kind[2][2048];

// The pairs reachable from where the interpreter started, kept for the last start of each unit (the code memory as it is now).
struct QReach {
    std::uint32_t generation = 0, start = ~0u;
    std::vector<std::uint32_t> pcs;
};
QReach g_q_reach[2];

void read_q(const Unit &u, vuops::FlagPipe &pipe, Vu0Regs &r, std::uint32_t pc, std::uint32_t hi) {
    if (!pipe.q_pending || !reads_q(hi)) return;
    const int n = u.code == g_vu1_code ? 1 : 0;
    QDelay &d = g_q_kind[n][(pc & u.code_mask) >> 3];
    if (d.generation != g_generation[n] || d.start != u.start) {
        QReach &reach = g_q_reach[n];
        if (reach.generation != g_generation[n] || reach.start != u.start) {
            reach.generation = g_generation[n];
            reach.start = u.start;
            reach.pcs = reachable(u.code, u.code_mask, u.start);
        }
        d.generation = g_generation[n];
        d.start = u.start;
        // a pair the start cannot reach (after a jump through a register) is left to the cycle counter
        d.value = q_read_kind(u.code, u.code_mask, reach.pcs, u.start, pc);
    }
    if (d.value == kQNew) pipe.flush_q(r);
    else if (d.value == kQDynamic) pipe.sync_q(r);
}

std::uint64_t g_reported = 0;
bool g_reference_dry = false;

Unit unit_of(int n) {
    if (n == 0) return Unit{&g_cpu.vu0, g_vu0_code, g_vu0_mem, 4095u, 256u, g_cpu.vu0.tpc};
    return Unit{&g_vu1, g_vu1_code, g_vu1_mem, 16383u, 1024u, g_vu1.tpc};
}

struct UpperOut {
    int target = -1;
    Reg128 value{};
    unsigned dest = 0;
    bool flags = false;
    bool has_clip = false;
    std::uint32_t clip = 0;
};

constexpr int kAcc = 32;

std::uint32_t mac_flags(const Reg128 &v, unsigned dest) {
    std::uint32_t mac = 0;
    for (int i = 0; i < 4; ++i) {
        if (!(dest & (8u >> i))) continue;
        const std::uint32_t bit = 3u - static_cast<std::uint32_t>(i);
        const std::uint32_t x = v.w[i];
        if (!(x & 0x7F800000u)) mac |= 1u << bit;
        if (x & 0x80000000u) mac |= 1u << (bit + 4);
        if ((x & 0x7FFFFFFFu) == 0x7FFFFFFFu) mac |= 1u << (bit + 12);
    }
    return mac;
}

void set_flags(Vu0Regs &r, const Reg128 &v, unsigned dest) {
    const std::uint32_t mac = mac_flags(v, dest);
    r.mac = mac;
    std::uint32_t status = r.status & 0xFF0u;
    if (mac & 0x000Fu) status |= 0x1u;
    if (mac & 0x00F0u) status |= 0x2u;
    if (mac & 0x0F00u) status |= 0x4u;
    if (mac & 0xF000u) status |= 0x8u;
    status |= (status & 0xFu) << 6;
    r.status = (status & ~0x30u) | (r.status & 0x30u);
}

template <typename F>
UpperOut lanes(int target, unsigned dest, bool flags, F f) {
    UpperOut o;
    o.target = target;
    o.dest = dest;
    o.flags = flags;
    for (int i = 0; i < 4; ++i)
        if (dest & (8u >> i)) o.value.w[i] = f(i);
    return o;
}

UpperOut upper(Vu0Regs &r, std::uint32_t w) {
    const unsigned dest = (w >> 21) & 15u, ft = (w >> 16) & 31u, fs = (w >> 11) & 31u, fd = (w >> 6) & 31u, bc = w & 3u;
    const Reg128 s = r.vf[fs], t = r.vf[ft], acc = r.acc;
    const std::uint32_t b = t.w[bc];
    const unsigned funct = w & 63u;
    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], b); });
        case 0x04: case 0x05: case 0x06: case 0x07: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], b); });
        case 0x08: case 0x09: case 0x0A: case 0x0B: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], b)); });
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], b)); });
        case 0x10: case 0x11: case 0x12: case 0x13: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], b); });
        case 0x14: case 0x15: case 0x16: case 0x17: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], b); });
        case 0x18: case 0x19: case 0x1A: case 0x1B: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], b); });
        case 0x1C: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], r.q); });
        case 0x1D: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], r.i); });
        case 0x1E: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], r.i); });
        case 0x1F: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], r.i); });
        case 0x20: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], r.q); });
        case 0x21: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.q)); });
        case 0x22: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], r.i); });
        case 0x23: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.i)); });
        case 0x24: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], r.q); });
        case 0x25: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.q)); });
        case 0x26: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], r.i); });
        case 0x27: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.i)); });
        case 0x28: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], t.w[i]); });
        case 0x29: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], t.w[i])); });
        case 0x2A: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], t.w[i]); });
        case 0x2B: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], t.w[i]); });
        case 0x2C: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], t.w[i]); });
        case 0x2D: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], t.w[i])); });
        case 0x2E: {
            UpperOut o;
            o.target = static_cast<int>(fd);
            o.dest = 0xEu;
            o.flags = true;
            o.value.w[0] = fp::sub(acc.w[0], fp::mul(s.w[1], t.w[2]));
            o.value.w[1] = fp::sub(acc.w[1], fp::mul(s.w[2], t.w[0]));
            o.value.w[2] = fp::sub(acc.w[2], fp::mul(s.w[0], t.w[1]));
            return o;
        }
        case 0x2F: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], t.w[i]); });
        default: return UpperOut{};
        }
    }
    const unsigned index = ((w >> 6) & 31u) * 4u + (funct & 3u);
    switch (index) {
    case 0x00: case 0x01: case 0x02: case 0x03: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], b); });
    case 0x04: case 0x05: case 0x06: case 0x07: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], b); });
    case 0x08: case 0x09: case 0x0A: case 0x0B: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], b)); });
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], b)); });
    case 0x10: case 0x11: case 0x12: case 0x13: {
        static const int kFrac[4] = {0, 4, 12, 15};
        return lanes(ft, dest, false, [&](int i) { return fp::from_fixed(s.sw[i], kFrac[index & 3u]); });
    }
    case 0x14: case 0x15: case 0x16: case 0x17: {
        static const int kFrac[4] = {0, 4, 12, 15};
        return lanes(ft, dest, false, [&](int i) { return fp::to_fixed(s.w[i], kFrac[index & 3u]); });
    }
    case 0x18: case 0x19: case 0x1A: case 0x1B: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], b); });
    case 0x1C: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], r.q); });
    case 0x1D: return lanes(ft, dest, false, [&](int i) { return s.w[i] & fp::kAbs; });
    case 0x1E: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], r.i); });
    case 0x1F: {
        UpperOut o;
        o.has_clip = true;
        o.clip = vuops::clip_value(r, s, t.w[3]);
        return o;
    }
    case 0x20: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], r.q); });
    case 0x21: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.q)); });
    case 0x22: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], r.i); });
    case 0x23: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.i)); });
    case 0x24: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], r.q); });
    case 0x25: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.q)); });
    case 0x26: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], r.i); });
    case 0x27: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.i)); });
    case 0x28: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], t.w[i]); });
    case 0x29: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], t.w[i])); });
    case 0x2A: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], t.w[i]); });
    case 0x2C: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], t.w[i]); });
    case 0x2D: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], t.w[i])); });
    case 0x2E: {
        UpperOut o;
        o.target = kAcc;
        o.dest = 0xEu;
        o.flags = true;
        o.value.w[0] = fp::mul(s.w[1], t.w[2]);
        o.value.w[1] = fp::mul(s.w[2], t.w[0]);
        o.value.w[2] = fp::mul(s.w[0], t.w[1]);
        return o;
    }
    default: return UpperOut{};
    }
}

enum UpperKind : std::uint8_t { kNop, kAdd, kSub, kMadd, kMsub, kMax, kMin, kMul, kAbs, kFtoi, kItof, kClip, kOpmula, kOpmsub };
enum UpperSource : std::uint8_t { kVec, kBc, kQ, kI };

struct Decoded {
    std::uint32_t lo = 0, hi = 0;
    bool valid = false;
    UpperKind kind = kNop;
    UpperSource source = kVec;
    std::uint8_t target = 0, dest = 0, fs = 0, ft = 0, bc = 0, frac = 0;
    bool flags = false;
    VfUse use;
};

Decoded g_decoded[2][2048];
bool g_flags_used[2] = {true, true};
// Whether anything in the unit's code memory reads a flag, the clip flags or Q: only then do the cycles of the pipeline matter.
bool g_clock_used[2] = {true, true};
bool g_scan[2] = {true, true};

Decoded decode_upper(std::uint32_t lo, std::uint32_t hi) {
    Decoded d;
    d.lo = lo;
    d.hi = hi;
    d.valid = true;
    d.use = vf_use(lo, hi);
    d.dest = static_cast<std::uint8_t>((hi >> 21) & 15u);
    d.ft = static_cast<std::uint8_t>((hi >> 16) & 31u);
    d.fs = static_cast<std::uint8_t>((hi >> 11) & 31u);
    d.bc = static_cast<std::uint8_t>(hi & 3u);
    const std::uint8_t fd = static_cast<std::uint8_t>((hi >> 6) & 31u);
    const unsigned funct = hi & 63u;
    const auto set = [&](UpperKind k, UpperSource src, int target, bool flags) {
        d.kind = k;
        d.source = src;
        d.target = static_cast<std::uint8_t>(target);
        d.flags = flags;
    };
    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: set(kAdd, kBc, fd, true); break;
        case 0x04: case 0x05: case 0x06: case 0x07: set(kSub, kBc, fd, true); break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: set(kMadd, kBc, fd, true); break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(kMsub, kBc, fd, true); break;
        case 0x10: case 0x11: case 0x12: case 0x13: set(kMax, kBc, fd, false); break;
        case 0x14: case 0x15: case 0x16: case 0x17: set(kMin, kBc, fd, false); break;
        case 0x18: case 0x19: case 0x1A: case 0x1B: set(kMul, kBc, fd, true); break;
        case 0x1C: set(kMul, kQ, fd, true); break;
        case 0x1D: set(kMax, kI, fd, false); break;
        case 0x1E: set(kMul, kI, fd, true); break;
        case 0x1F: set(kMin, kI, fd, false); break;
        case 0x20: set(kAdd, kQ, fd, true); break;
        case 0x21: set(kMadd, kQ, fd, true); break;
        case 0x22: set(kAdd, kI, fd, true); break;
        case 0x23: set(kMadd, kI, fd, true); break;
        case 0x24: set(kSub, kQ, fd, true); break;
        case 0x25: set(kMsub, kQ, fd, true); break;
        case 0x26: set(kSub, kI, fd, true); break;
        case 0x27: set(kMsub, kI, fd, true); break;
        case 0x28: set(kAdd, kVec, fd, true); break;
        case 0x29: set(kMadd, kVec, fd, true); break;
        case 0x2A: set(kMul, kVec, fd, true); break;
        case 0x2B: set(kMax, kVec, fd, false); break;
        case 0x2C: set(kSub, kVec, fd, true); break;
        case 0x2D: set(kMsub, kVec, fd, true); break;
        case 0x2E: set(kOpmsub, kVec, fd, true); d.dest = 0xE; break;
        case 0x2F: set(kMin, kVec, fd, false); break;
        default: break;
        }
        return d;
    }
    static const std::uint8_t kFrac[4] = {0, 4, 12, 15};
    const unsigned index = ((hi >> 6) & 31u) * 4u + (funct & 3u);
    switch (index) {
    case 0x00: case 0x01: case 0x02: case 0x03: set(kAdd, kBc, kAcc, true); break;
    case 0x04: case 0x05: case 0x06: case 0x07: set(kSub, kBc, kAcc, true); break;
    case 0x08: case 0x09: case 0x0A: case 0x0B: set(kMadd, kBc, kAcc, true); break;
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(kMsub, kBc, kAcc, true); break;
    case 0x10: case 0x11: case 0x12: case 0x13: set(kItof, kVec, d.ft, false); d.frac = kFrac[index & 3u]; break;
    case 0x14: case 0x15: case 0x16: case 0x17: set(kFtoi, kVec, d.ft, false); d.frac = kFrac[index & 3u]; break;
    case 0x18: case 0x19: case 0x1A: case 0x1B: set(kMul, kBc, kAcc, true); break;
    case 0x1C: set(kMul, kQ, kAcc, true); break;
    case 0x1D: set(kAbs, kVec, d.ft, false); break;
    case 0x1E: set(kMul, kI, kAcc, true); break;
    case 0x1F: set(kClip, kVec, 0, false); break;
    case 0x20: set(kAdd, kQ, kAcc, true); break;
    case 0x21: set(kMadd, kQ, kAcc, true); break;
    case 0x22: set(kAdd, kI, kAcc, true); break;
    case 0x23: set(kMadd, kI, kAcc, true); break;
    case 0x24: set(kSub, kQ, kAcc, true); break;
    case 0x25: set(kMsub, kQ, kAcc, true); break;
    case 0x26: set(kSub, kI, kAcc, true); break;
    case 0x27: set(kMsub, kI, kAcc, true); break;
    case 0x28: set(kAdd, kVec, kAcc, true); break;
    case 0x29: set(kMadd, kVec, kAcc, true); break;
    case 0x2A: set(kMul, kVec, kAcc, true); break;
    case 0x2C: set(kSub, kVec, kAcc, true); break;
    case 0x2D: set(kMsub, kVec, kAcc, true); break;
    case 0x2E: set(kOpmula, kVec, kAcc, true); d.dest = 0xE; break;
    default: break;
    }
    return d;
}

float fin(std::uint32_t x) {
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) x &= 0x80000000u;
    else if (e == 0x7F800000u) x = (x & 0x80000000u) | 0x7F7FFFFFu;
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}

std::uint32_t fout(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) return x & 0x80000000u;
    if (e == 0x7F800000u) return (x & 0x80000000u) | 0x7F7FFFFFu;
    return x;
}

float norm(float f) { return fin(fout(f)); }

void fast_upper(Vu0Regs &r, const Decoded &d, UpperOut &o) {
    o.target = -1;
    o.has_clip = false;
    if (d.kind == kNop) return;
    const Reg128 &s = r.vf[d.fs], &t = r.vf[d.ft];
    if (d.kind == kClip) {
        o.has_clip = true;
        o.clip = vuops::clip_value(r, s, t.w[3]);
        return;
    }
    o.target = d.target;
    o.dest = d.dest;
    o.flags = d.flags;
    switch (d.kind) {
    case kAbs:
        for (int i = 0; i < 4; ++i) o.value.w[i] = s.w[i] & fp::kAbs;
        return;
    case kFtoi:
        for (int i = 0; i < 4; ++i) if (d.dest & (8u >> i)) o.value.w[i] = fp::to_fixed(s.w[i], d.frac);
        return;
    case kItof:
        for (int i = 0; i < 4; ++i) if (d.dest & (8u >> i)) o.value.w[i] = fp::from_fixed(s.sw[i], d.frac);
        return;
    case kOpmula:
        o.value.w[0] = fout(norm(fin(s.w[1]) * fin(t.w[2])));
        o.value.w[1] = fout(norm(fin(s.w[2]) * fin(t.w[0])));
        o.value.w[2] = fout(norm(fin(s.w[0]) * fin(t.w[1])));
        return;
    case kOpmsub:
        o.value.w[0] = fout(fin(r.acc.w[0]) - norm(fin(s.w[1]) * fin(t.w[2])));
        o.value.w[1] = fout(fin(r.acc.w[1]) - norm(fin(s.w[2]) * fin(t.w[0])));
        o.value.w[2] = fout(fin(r.acc.w[2]) - norm(fin(s.w[0]) * fin(t.w[1])));
        return;
    default: break;
    }
    std::uint32_t b[4];
    switch (d.source) {
    case kVec: for (int i = 0; i < 4; ++i) b[i] = t.w[i]; break;
    case kBc: for (int i = 0; i < 4; ++i) b[i] = t.w[d.bc]; break;
    case kQ: for (int i = 0; i < 4; ++i) b[i] = r.q; break;
    case kI: for (int i = 0; i < 4; ++i) b[i] = r.i; break;
    }
    switch (d.kind) {
    case kAdd: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(s.w[i]) + fin(b[i])); break;
    case kSub: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(s.w[i]) - fin(b[i])); break;
    case kMul: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(s.w[i]) * fin(b[i])); break;
    case kMadd: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(r.acc.w[i]) + norm(fin(s.w[i]) * fin(b[i]))); break;
    case kMsub: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(fin(r.acc.w[i]) - norm(fin(s.w[i]) * fin(b[i]))); break;
    case kMax: for (int i = 0; i < 4; ++i) o.value.w[i] = fp::max(s.w[i], b[i]); break;
    case kMin: for (int i = 0; i < 4; ++i) o.value.w[i] = fp::min(s.w[i], b[i]); break;
    default: break;
    }
}

void scan_flags(int unit, const std::uint8_t *code, std::uint32_t size) {
    bool used = false, clock = false;
    for (std::uint32_t pc = 0; pc < size && !(used && clock); pc += 8) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        if (reads_q(hi)) clock = true;
        if (hi & 0x80000000u) continue;
        switch (lo >> 25) {
        case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: used = clock = true; break;
        case 0x10: case 0x11: case 0x12: case 0x13: case 0x1C: clock = true; break;
        case 0x40: clock = clock || waits_q(lo, hi) || q_unit_latency(lo, hi) || waits_p(lo, hi) || p_unit_latency(lo, hi); break;
        default: break;
        }
    }
    g_flags_used[unit] = used;
    g_clock_used[unit] = clock;
    g_scan[unit] = false;
}

void commit(Vu0Regs &r, const UpperOut &o) {
    if (o.target < 0) return;
    if (o.target > 0) {
        Reg128 &dst = o.target == kAcc ? r.acc : r.vf[o.target];
        for (int i = 0; i < 4; ++i)
            if (o.dest & (8u >> i)) dst.w[i] = o.value.w[i];
    }
    if (o.flags) set_flags(r, o.value, o.dest);
}

std::uint8_t *qword(Unit &u, std::uint32_t index) {
    return u.data + (index & (u.data_qwords - 1)) * 16;
}

// (ours, 2026-11-30) A store by a microprogram: tells the VU0 wait-loop check (run_reference) that the program wrote its data memory,
// without comparing all 4 KiB every 64 steps (that memcmp was 10 % of Deadlocked's level frames).
bool g_vu_stored = false;
std::uint8_t *qword_w(Unit &u, std::uint32_t index) {
    g_vu_stored = true;
    return u.data + (index & (u.data_qwords - 1)) * 16;
}

void store_vi(Vu0Regs &r, unsigned index, std::uint32_t value) {
    if (index) r.vi[index] = static_cast<std::uint16_t>(value);
}

// The last kicks, oldest overwritten first, for the report of the first packet that does not end.
struct KickNote {
    std::uint32_t address = 0, qwords = 0, entry = 0;
    bool cut = false;
};
KickNote g_kicks[8];
std::uint32_t g_kick_count = 0;

// The distinct (program, kick address) pairs of packets that did not end, and how often each came: the end-of-run summary says whether
// it is one program or all of them (public issue #69, Nickelodeon Barnyard).
struct RunawayRow {
    std::uint64_t key = 0, count = 0;
    std::uint32_t entry = 0, address = 0;
    bool compiled = false;
};
constexpr std::uint32_t kRunawayRows = 24;
RunawayRow g_runaway_rows[kRunawayRows];
std::uint32_t g_runaway_used = 0;
std::uint64_t g_runaway_total = 0, g_runaway_other = 0;

// The first packet that does not end prints what a log needs to find out why: the program that kicked it, the tags the GIF walks
// through, the kicks before it and VIF1's state; the next three print one line, then only the counts of the end-of-run summary.
void note_runaway(std::uint32_t first) {
    std::uint32_t entry = 0;
    std::uint64_t key = 0;
    bool compiled = false;
    current_program(entry, key, compiled);
    const std::uint64_t n = ++g_runaway_total;
    RunawayRow *row = nullptr;
    for (std::uint32_t i = 0; i < g_runaway_used; ++i)
        if (g_runaway_rows[i].key == key && g_runaway_rows[i].entry == entry && g_runaway_rows[i].address == first) row = &g_runaway_rows[i];
    if (!row && g_runaway_used < kRunawayRows) {
        row = &g_runaway_rows[g_runaway_used++];
        *row = RunawayRow{key, 0, entry, first, compiled};
    }
    if (row) ++row->count;
    else ++g_runaway_other;
    if (n > 4) return;
    std::fprintf(stderr, "[vu1] XGKICK packet without an end, number %llu: kicked at 0x%03X by the program at entry 0x%04X (key %016llX, %s), TOP %u ITOP %u\n",
                 static_cast<unsigned long long>(n), first, entry, static_cast<unsigned long long>(key), compiled ? "compiled" : "interpreted", g_top, g_itop);
    if (n > 1) return;
    std::fprintf(stderr, "[vu1] the GIF reads from there, tag by tag (it would stop at a tag with EOP 1):\n%s", describe_packet(first).c_str());
    const std::uint32_t shown = std::min<std::uint32_t>(g_kick_count, 8u);
    std::fprintf(stderr, "[vu1] the kicks before it, oldest first (address, qwords, program entry):");
    for (std::uint32_t i = shown; i >= 1; --i) {
        const KickNote &k = g_kicks[(g_kick_count - i) & 7u];
        std::fprintf(stderr, " 0x%03X/%u/0x%04X%s", k.address, k.qwords, k.entry, k.cut ? "(cut)" : "");
    }
    std::fprintf(stderr, "\n");
    vif::describe_vu1();
}

// A packet that runs past the end of the data memory goes on at its start; the queue wants it in one piece.
__attribute__((noinline)) void xgkick_wrapped(Unit &u, std::uint32_t first, std::uint32_t count) {
    std::uint8_t buffer[16 * 1024 + 16];
    const std::uint32_t head = u.data_qwords - first;
    std::memcpy(buffer, u.data + first * 16, head * 16);
    std::memcpy(buffer + head * 16, u.data, (count - head) * 16);
    gif::transfer(1, buffer, count);
}

// The packet is only measured here (one 8-byte read per GIF tag); the bytes are handed over where they lie in the data memory,
// which gif::transfer copies before it returns, so nothing is copied twice and no 16 KiB buffer is set up for each kick.
// (ours, 2026-12-01) PS2_XGKICK_LATE=1 (a test of a cause): the console's GIF reads an XGKICK packet after the instruction, at its own
// pace, while the program runs on, so a program may write the packet's end (the tag with EOP) after its XGKICK. Read at once, such a
// packet has no end (a "runaway", cut: its shapes are lost). Deadlocked: 270,759 runaway kicks in his 22:50 session, and floors near
// the camera missing (holes into space) in software GS and GPU alike, so the shapes never reached the GS. With the switch a kick
// without an end is held and read again when the program ends (or at the next kick); g_late_* count what that found.
struct PendingKick {
    bool on = false;
    Unit u;
    std::uint32_t address = 0;
    std::uint32_t whole = 0;   // PS2_XGKICK_LOG: qwords that were whole tags at the kick
    std::uint32_t entry = 0;   // the program that kicked
} g_pending_kick;
std::uint64_t g_late_ended = 0, g_late_still = 0;
bool xgkick_late() {
    static const bool on = std::getenv("PS2_XGKICK_LATE") && *std::getenv("PS2_XGKICK_LATE") == '1';
    return on;
}
// (ours, 2026-12-01, HP3's flicker) PS2_XGKICK_LOG=<first frame>,<last frame>: one line per kick without an end in those frames: the
// program, the address, how many qwords were whole tags at the kick, and at the late read how long the packet is and what triggered the
// read (the next kick or the program's end).
bool xgkick_log_now() {
    static const std::pair<std::uint64_t, std::uint64_t> range = [] {
        unsigned long long a = 1, b = 0;
        if (const char *v = std::getenv("PS2_XGKICK_LOG")) std::sscanf(v, "%llu,%llu", &a, &b);
        return std::pair<std::uint64_t, std::uint64_t>{a, b};
    }();
    const std::uint64_t f = frame_count();
    return f >= range.first && f <= range.second;
}
const char *g_flush_why = "";
void xgkick_now(Unit &u, std::uint32_t address, bool late);
void flush_pending_kick() {
    if (!g_pending_kick.on) return;
    g_pending_kick.on = false;
    xgkick_now(g_pending_kick.u, g_pending_kick.address, true);
}

// (ours, 2026-12-01) PS2_VU_CHECK: what each XGKICK sends, as a hash of the packet's bytes at that moment, for the compiled run and the
// interpreter's dry run of the same call; a call whose end state is the same can still send different packets (the floor holes).
std::vector<std::uint64_t> *g_kick_hashes = nullptr;
std::uint64_t g_vu1_entry_runs[16384] = {};  // PS2_VU_LIST: runs per VU1 entry address
// the hand-over places (run_continuation): checked matches, or found different
struct ContSite {
    std::uint32_t good = 0;
    std::uint32_t runs = 0;  // trusted runs, for the re-check of every 256th
    bool bad = false;
};
std::unordered_map<std::uint64_t, ContSite> g_cont_sites;
constexpr std::uint32_t kContTrust = 32;
std::uint64_t g_cont_compiled = 0, g_cont_checked = 0, g_cont_interpreted = 0;
void hash_kick(Unit &u, std::uint32_t address) {
    const std::uint32_t qwords = u.data_qwords, first = address & (qwords - 1);
    std::uint32_t q = first, count = 0;
    bool done = false;
    while (!done && count < qwords) {
        std::uint64_t tag;
        std::memcpy(&tag, qword(u, q), 8);
        ++q, ++count;
        const std::uint32_t nloop = static_cast<std::uint32_t>(tag) & 0x7FFFu, flg = static_cast<std::uint32_t>(tag >> 58) & 3u;
        std::uint32_t nreg = static_cast<std::uint32_t>(tag >> 60) & 0xFu;
        if (!nreg) nreg = 16;
        const std::uint32_t body = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        if (body > qwords - count) { --count; break; }
        q += body, count += body;
        done = (tag >> 15) & 1u;
    }
    std::uint64_t h = 0xCBF29CE484222325ull ^ (static_cast<std::uint64_t>(first) << 32) ^ count;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t *p = qword(u, first + i);
        for (int b = 0; b < 16; ++b) h = (h ^ p[b]) * 0x100000001B3ull;
    }
    g_kick_hashes->push_back(h);
}

void xgkick(Unit &u, std::uint32_t address) {
    if (g_kick_hashes) hash_kick(u, address);
    if (g_reference_dry) return;
    g_flush_why = "next kick";
    flush_pending_kick();  // the packet before this one goes first, as the GIF reads them in order
    xgkick_now(u, address, false);
}

void xgkick_now(Unit &u, std::uint32_t address, bool late) {
    const std::uint32_t qwords = u.data_qwords, first = address & (qwords - 1);
    std::uint32_t q = first, count = 0;
    bool done = false, cut = false;
    while (!done && count < qwords) {
        std::uint64_t tag;
        std::memcpy(&tag, qword(u, q), 8);
        ++q;
        ++count;
        const std::uint32_t nloop = static_cast<std::uint32_t>(tag) & 0x7FFFu;
        const bool eop = (tag >> 15) & 1u;
        const std::uint32_t flg = static_cast<std::uint32_t>(tag >> 58) & 3u;
        std::uint32_t nreg = static_cast<std::uint32_t>(tag >> 60) & 0xFu;
        if (!nreg) nreg = 16;
        const std::uint32_t body = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        if (body > qwords - count) {
            // The data of this tag is more than the whole memory holds, so it is no tag but vertex data or other noise: the tag and what
            // follows it are not sent (they only spray random GS registers); what came before it is a whole number of tags.
            --count;
            cut = true;
            break;
        }
        q += body;
        count += body;
        done = eop;
    }
    if (!late && (cut || !done) && xgkick_late()) {  // no end yet: read it again when the program ends (flush_pending_kick)
        g_pending_kick.on = true;
        g_pending_kick.u = u;
        g_pending_kick.address = address;
        g_pending_kick.whole = count;
        g_pending_kick.entry = g_trace_vu1_pc & 16383u;
        return;
    }
    if (late) ++((cut || !done) ? g_late_still : g_late_ended);
    if (late && xgkick_log_now()) [[unlikely]]
        std::fprintf(stderr, "[xgkick] frame %llu prog %04X kick %03X: whole at kick %u qw, late read (%s) %u qw %s\n",
                     static_cast<unsigned long long>(frame_count()), g_pending_kick.entry, first, g_pending_kick.whole, g_flush_why, count,
                     (cut || !done) ? "STILL NO END" : "ended");
    g_kicks[g_kick_count++ & 7u] = KickNote{first, count, g_trace_vu1_pc & 16383u, cut || !done};
    if (count) {
        if (first + count <= qwords) gif::transfer(1, u.data + first * 16, count);
        else xgkick_wrapped(u, first, count);
    }
    // More than the whole memory is never a real packet: the GIF met a "tag" that is not one. The packet ends with this kick, as the
    // console's next XGKICK starts a packet of its own (gif::end_runaway_kick).
    if (cut || !done) [[unlikely]] {
        note_runaway(first);
        gif::end_runaway_kick(first);
    }
}

// A VU branch that reads an integer register the instruction right before it
// wrote sees the value from before that write: the integer pipeline commits
// after the branch unit reads, and compiled game code counts on it (a loop
// that decrements its counter just before testing it runs one pass more). A
// flag reading instruction (FMAND, FCAND...) writing the register does not
// delay it. PCSX2 calls this the branch VI delay.
struct BranchView {
    struct Step {
        std::uint16_t before[16] = {};
        std::uint8_t def = 0;
    };
    // A ring of four: at(0) is the instruction before the one about to run, at(3) the oldest. A new step takes the
    // place of the oldest, so nothing is shifted per instruction.
    Step ring[4] = {};
    unsigned head = 0;
    std::uint16_t view[16] = {};
    const Step &at(unsigned age) const { return ring[(head + age) & 3u]; }

    // Before an instruction runs: what its branch, if it is one, reads.
    void arm(Unit &u, const Vu0Regs &r) {
        const unsigned reg = at(0).def;
        if (reg == 0 || (reg & 0x80u)) {
            u.branch_vi = nullptr;
            return;
        }
        unsigned j = 0;
        for (unsigned i = 0; i < 4; ++i) {
            if (at(i).def == reg) j = i;
            else break;
        }
        std::memcpy(view, r.vi, sizeof view);
        view[reg] = at(j).before[reg];
        u.branch_vi = view;
    }
    // Keep the registers as they are before this instruction for the next one.
    void snapshot(const Vu0Regs &r, std::uint16_t (&now)[16]) const { std::memcpy(now, r.vi, sizeof now); }
    void commit(const std::uint16_t (&was)[16], std::uint32_t lo, std::uint32_t hi) {
        head = (head - 1u) & 3u;
        Step &s = ring[head];
        std::memcpy(s.before, was, sizeof s.before);
        const unsigned reg = vi_written_reg(lo, hi);
        s.def = static_cast<std::uint8_t>(reg == 0 ? 0 : branch_delay_exempt(lo) ? (0x80u | reg) : reg);
    }
};

void lower(Unit &u, std::uint32_t w, std::uint32_t pc, std::uint32_t &npc, bool &branch) {
    Vu0Regs &r = *u.regs;
    const unsigned dest = (w >> 21) & 15u, it = (w >> 16) & 15u, is = (w >> 11) & 15u, id = (w >> 6) & 15u;
    const std::uint32_t ft = (w >> 16) & 31u, fs = (w >> 11) & 31u;
    const std::int32_t imm11 = static_cast<std::int32_t>(w << 21) >> 21;
    const auto clip_flags = [&]() { return u.pipe ? u.pipe->clip() : r.clip; };
    const auto status_flags = [&]() { return u.pipe ? u.pipe->status() : r.status; };
    const auto mac_flags_now = [&]() { return u.pipe ? u.pipe->mac() : r.mac; };
    const auto branch_to = [&](std::uint32_t target) {
        npc = target & u.code_mask;
        branch = true;
    };
    const auto bvi = [&](unsigned k) -> std::uint16_t { return u.branch_vi ? u.branch_vi[k] : r.vi[k]; };
    if ((w >> 25) == 0x40u) {
        const unsigned funct = w & 63u;
        if (funct < 0x3C) {
            switch (funct) {
            case 0x30: store_vi(r, id, r.vi[is] + r.vi[it]); break;
            case 0x31: store_vi(r, id, r.vi[is] - r.vi[it]); break;
            case 0x32: store_vi(r, it, r.vi[is] + static_cast<std::uint32_t>(static_cast<std::int32_t>(((w >> 6) & 31u) << 27) >> 27)); break;
            case 0x34: store_vi(r, id, r.vi[is] & r.vi[it]); break;
            case 0x35: store_vi(r, id, r.vi[is] | r.vi[it]); break;
            default:
                if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower op 0x%08X at 0x%04X\n", w, pc);
                break;
            }
            return;
        }
        const unsigned index = ((w >> 6) & 31u) * 4u + (funct & 3u);
        const unsigned fsf = (w >> 21) & 3u, ftf = (w >> 23) & 3u;
        switch (index) {
        case 0x30: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.vf[fs].w[i]; break;
        case 0x31: if (ft) { const Reg128 s = r.vf[fs]; for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = s.w[(i + 1) & 3]; } break;
        case 0x34: {
            const std::uint8_t *q = qword(u, r.vi[is]);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
            store_vi(r, is, r.vi[is] + 1u);
            break;
        }
        case 0x35: {
            std::uint8_t *q = qword_w(u, r.vi[it]);
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &r.vf[fs].w[i], 4);
            store_vi(r, it, r.vi[it] + 1u);
            break;
        }
        case 0x36: {
            store_vi(r, is, r.vi[is] - 1u);
            const std::uint8_t *q = qword(u, r.vi[is]);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
            break;
        }
        case 0x37: {
            store_vi(r, it, r.vi[it] - 1u);
            std::uint8_t *q = qword_w(u, r.vi[it]);
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &r.vf[fs].w[i], 4);
            break;
        }
        case 0x38: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::div(r, r.vf[fs].w[fsf], r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, 7);
            break;
        }
        case 0x39: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::sqrt(r, r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, 7);
            break;
        }
        case 0x3A: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::rsqrt(r, r.vf[fs].w[fsf], r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, 13);
            break;
        }
        case 0x3B: if (u.pipe) u.pipe->flush_q(r); break;
        case 0x3C: store_vi(r, it, r.vf[fs].w[fsf]); break;
        case 0x3D: if (ft) { const std::uint32_t v = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(r.vi[is]))); for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = v; } break;
        case 0x3E: {
            const std::uint8_t *q = qword(u, r.vi[is]);
            for (int i = 0; i < 4; ++i)
                if (dest & (8u >> i)) {
                    std::uint16_t v;
                    std::memcpy(&v, q + i * 4, 2);
                    store_vi(r, it, v);
                    break;
                }
            break;
        }
        case 0x3F: {
            std::uint8_t *q = qword_w(u, r.vi[is]);
            const std::uint32_t v = r.vi[it];
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &v, 4);
            break;
        }
        case 0x40:
            r.r = vu::rand_next(r.r);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.r | fp::kOne;
            break;
        case 0x41: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = (r.r & 0x7FFFFFu) | fp::kOne; break;
        case 0x42: r.r = r.vf[fs].w[fsf] & 0x7FFFFFu; break;
        case 0x43: r.r = (r.r ^ r.vf[fs].w[fsf]) & 0x7FFFFFu; break;
        case 0x64: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.p; break;
        // g_top and g_itop are VU1's, set by the VIF1 on the thread that runs VU1; VU0 (run from the EE thread) has no TOP and its own
        // ITOP in the VIF0. Sharing them lost VU1 its TOP whenever the VIF0 started a program, and gave VU0 whatever VU1 had latched.
        case 0x68: store_vi(r, it, u.code == g_vu1_code ? g_top : 0u); break;
        case 0x69: store_vi(r, it, u.code == g_vu1_code ? g_itop : vif::itop(0)); break;
        case 0x6C: xgkick(u, r.vi[is]); break;
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x78: case 0x79: case 0x7A: case 0x7C: case 0x7D: case 0x7E:
            vuops::efu(r, index, fs, fsf);
            break;
        case 0x7B: break;
        default:
            if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower special 0x%X (0x%08X) at 0x%04X\n", index, w, pc);
            break;
        }
        return;
    }
    const std::uint32_t target = pc + 8u + static_cast<std::uint32_t>(imm11) * 8u;
    switch (w >> 25) {
    case 0x00: {
        const std::uint8_t *q = qword(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
        break;
    }
    case 0x01: {
        std::uint8_t *q = qword_w(u, r.vi[it] + static_cast<std::uint32_t>(imm11));
        for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &r.vf[fs].w[i], 4);
        break;
    }
    case 0x04: {
        const std::uint8_t *q = qword(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        for (int i = 0; i < 4; ++i)
            if (dest & (8u >> i)) {
                std::uint16_t v;
                std::memcpy(&v, q + i * 4, 2);
                store_vi(r, it, v);
                break;
            }
        break;
    }
    case 0x05: {
        std::uint8_t *q = qword_w(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        const std::uint32_t v = r.vi[it];
        for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &v, 4);
        break;
    }
    case 0x08: store_vi(r, it, r.vi[is] + (((w >> 10) & 0x7800u) | (w & 0x7FFu))); break;
    case 0x09: store_vi(r, it, r.vi[is] - (((w >> 10) & 0x7800u) | (w & 0x7FFu))); break;
    case 0x10: store_vi(r, 1, (clip_flags() & 0xFFFFFFu) == (w & 0xFFFFFFu) ? 1u : 0u); break;
    case 0x11:
        r.clip = w & 0xFFFFFFu;
        if (u.pipe) u.pipe->set_clip(r.clip, u.pipe->t - 4u);
        break;
    case 0x12: store_vi(r, 1, (clip_flags() & w & 0xFFFFFFu) ? 1u : 0u); break;
    case 0x13: store_vi(r, 1, ((clip_flags() | w) & 0xFFFFFFu) == 0xFFFFFFu ? 1u : 0u); break;
    case 0x14: store_vi(r, it, (status_flags() & 0xFFFu) == ((((w >> 10) & 0x800u) | (w & 0x7FFu))) ? 1u : 0u); break;
    case 0x15:
        if (u.pipe) {
            u.fsset = static_cast<std::int32_t>((((w >> 10) & 0x800u) | (w & 0x7FFu)) & 0xFC0u);
            break;
        }
        r.status = (status_flags() & 0x3Fu) | ((((w >> 10) & 0x800u) | (w & 0x7FFu)) & 0xFC0u);
        break;
    case 0x16: store_vi(r, it, status_flags() & (((w >> 10) & 0x800u) | (w & 0x7FFu))); break;
    case 0x17: store_vi(r, it, (status_flags() & 0xFFFu) | (((w >> 10) & 0x800u) | (w & 0x7FFu))); break;
    case 0x18: store_vi(r, it, (mac_flags_now() & 0xFFFFu) == r.vi[is] ? 1u : 0u); break;
    case 0x1A: store_vi(r, it, mac_flags_now() & r.vi[is]); break;
    case 0x1B: store_vi(r, it, (mac_flags_now() & 0xFFFFu) | r.vi[is]); break;
    case 0x1C: store_vi(r, it, clip_flags() & 0xFFFu); break;
    case 0x20: branch_to(target); break;
    case 0x21: store_vi(r, it, (pc + 16u) / 8u); branch_to(target); break;
    case 0x24: branch_to(static_cast<std::uint32_t>(r.vi[is]) * 8u); break;
    case 0x25: { const std::uint32_t t = static_cast<std::uint32_t>(r.vi[is]) * 8u; store_vi(r, it, (pc + 16u) / 8u); branch_to(t); break; }
    case 0x28: if (bvi(is) == bvi(it)) branch_to(target); break;
    case 0x29: if (bvi(is) != bvi(it)) branch_to(target); break;
    case 0x2C: if (static_cast<std::int16_t>(bvi(is)) < 0) branch_to(target); break;
    case 0x2D: if (static_cast<std::int16_t>(bvi(is)) > 0) branch_to(target); break;
    case 0x2E: if (static_cast<std::int16_t>(bvi(is)) <= 0) branch_to(target); break;
    case 0x2F: if (static_cast<std::int16_t>(bvi(is)) >= 0) branch_to(target); break;
    default:
        if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower 0x%08X at 0x%04X\n", w, pc);
        break;
    }
}

}

void reset() {
    if (gs::queue::vu_active() && gs::queue::role() != gs::queue::Role::Vu) {
        gs::queue::vu().post(gs::queue::kVuReset, 0, 0, nullptr, 0);
        return;
    }
    std::memset(&g_vu1, 0, sizeof g_vu1);
    g_vu1.vf[0].w[3] = fp::kOne;
    g_top = g_itop = 0;
}

Vu0Regs &regs(int unit) { return unit ? g_vu1 : g_cpu.vu0; }

std::uint32_t tpc(int unit) { return regs(unit).tpc; }

void set_tops(std::uint32_t top, std::uint32_t itop) {
    g_top = top;
    g_itop = itop;
}

void run_fast(int n, std::uint32_t address);

std::unordered_map<std::uint64_t, ProgramFn> g_programs;
std::unordered_map<std::uint64_t, ProgramFn> g_vu0_programs;
void run_reference(int n, std::uint32_t address, std::uint32_t budget = 1'000'000u, bool resume = false);
// (ours, 2026-11-30) A VU0 program that did not end: where it stands, to run on from there (vu0_slice). On a PS2, VU0 runs alongside the
// EE; a program may wait in a loop for the EE (Deadlocked's at 0x0000: "ibeq vi1, vi0" until the EE writes vi1 with ctc2, while the EE
// polls vf9/vf11 with qmfc2 for its results). Before, it was dropped after its budget and the EE polled forever (a black screen after
// the opening scene). `idle`: the last slice changed nothing and nothing has changed since, so the next slice would only spin again.
struct Vu0Park {
    bool on = false, ending = false, idle = false;
    bool proven = false;        // (ours) the wait loop was read from the code (wait_cycle: nops and vi branches only), not just seen unchanged
    std::uint32_t entry = 0;    // (ours) the entry of the program that parked (run_compiled resume, vu0_slice)
    bool at_wait = false;       // (ours) parked at the start of a wait loop known from its code (wait_cycle): a resume may park again at once
    std::uint16_t wait_vi = 0;  // the vi registers its wait loop's branches read (bit per register); 0: unknown, all count
    std::uint32_t pc = 0, npc = 0;
    Vu0Regs seen{};
    std::uint8_t mem[4096]{};
} g_vu0_park;
Vu0Regs g_vu0_spin{};               // VU0's registers and data memory 256 steps ago (run_reference: a wait loop changes neither)
std::uint8_t g_vu0_spin_mem[4096]{};
std::uint64_t g_vu0_parks = 0;
// VU0 programs (by their key) the interpreter has seen end, and those it parked. A compiled program runs only once the interpreter has seen
// it end in this run: compiled code cannot be parked (it spins its million steps and returns), so a program that waits for the EE must
// meet the interpreter first, also after a state is loaded (Deadlocked's 0x0000 then spun and the EE polled forever).
std::unordered_set<std::uint64_t> g_vu0_ends, g_vu0_waits;
std::uint64_t g_vu0_running_key = 0;
std::uint32_t g_vu0_running_entry = 0;   // (ours) the entry run() started last (Vu0Park::entry)
bool g_vu0_spun = false;
std::uint16_t g_vu0_window_vi = 0;  // the last run of VU0 ended in a wait loop (run_reference)
std::uint64_t g_vu0_stat_starts = 0, g_vu0_stat_start_steps = 0, g_vu0_stat_resumes = 0, g_vu0_stat_resume_steps = 0;  // PS2_VU0_STATS (ours)  // the key of the program run() started last
// A program seen at an entry before: the instruction pairs it can reach (as runs of addresses) and their code. When the code is
// uploaded again and those pairs hold the same code, reachable() would find the same pairs and program_key() the same key.
struct Candidate {
    std::vector<std::uint32_t> runs;
    std::vector<std::uint8_t> code;
    std::uint64_t key = 0;
    ProgramFn function = nullptr;
    ProgramFn jit = nullptr;
};

bool candidate_matches(const Candidate &c, const std::uint8_t *unit_code) {
    const std::uint8_t *code = c.code.data();
    for (std::size_t i = 0; i < c.runs.size(); i += 2) {
        if (std::memcmp(unit_code + c.runs[i], code, c.runs[i + 1]) != 0) return false;
        code += c.runs[i + 1];
    }
    return true;
}

Candidate make_candidate(std::vector<std::uint32_t> pcs, const std::uint8_t *unit_code) {
    std::sort(pcs.begin(), pcs.end());
    Candidate c;
    for (std::uint32_t pc : pcs) {
        if (!c.runs.empty() && c.runs[c.runs.size() - 2] + c.runs.back() == pc) c.runs.back() += 8;
        else {
            c.runs.push_back(pc);
            c.runs.push_back(8);
        }
        c.code.insert(c.code.end(), unit_code + pc, unit_code + pc + 8);
    }
    return c;
}

struct Vu0Entry {
    std::uint32_t generation = 0;
    std::uint64_t key = 0;
    ProgramFn function = nullptr;
    std::vector<Candidate> candidates;  // the programs seen at this entry (only their keys are used: the function is looked up again)
    std::uint32_t next = 0;
};
Vu0Entry g_vu0_entries[512];
std::unordered_set<std::uint64_t> g_vu0_rejected;
std::uint64_t g_vu0_compiled = 0, g_vu0_interpreted = 0, g_vu0_checked = 0, g_vu0_mismatches = 0;

ProgramFn lookup_vu0(std::uint32_t address) {
    address &= 4095u;
    Vu0Entry &e = g_vu0_entries[address >> 3];
    if (e.generation == g_generation[0]) return e.function;
    e.generation = g_generation[0];
    // A game that uploads its VU0 code again and again (Silent Hill 2, several times a frame) finds the key of a program it ran before
    // by comparing the code of that program's pairs instead of walking the code and hashing it again (with two allocations).
    const Candidate *known = nullptr;
    for (const Candidate &c : e.candidates)
        if (candidate_matches(c, g_vu0_code)) {
            known = &c;
            break;
        }
    if (known) {
        e.key = known->key;
    } else {
        std::vector<std::uint32_t> pcs = reachable(g_vu0_code, 4095u, address);
        e.key = program_key(g_vu0_code, pcs, address);
        Candidate c = make_candidate(std::move(pcs), g_vu0_code);
        c.key = e.key;
        if (e.candidates.size() < 4) e.candidates.push_back(std::move(c));
        else e.candidates[e.next++ % 4] = std::move(c);
    }
    const auto it = g_vu0_programs.find(e.key);
    e.function = it == g_vu0_programs.end() || g_vu0_rejected.count(e.key) ? nullptr : it->second;
    static const std::string record = ps2::os::env("PS2_VU0_RECORD");
    // Each program is looked for on disk once per run: a window run records by default, and a game that uploads its VU0 code often
    // (Silent Hill 2) asked the file system on every upload, about 14 % of the emulation thread on Windows. A known
    // program (same key, same entry) was handled when it was first seen.
    static std::unordered_set<std::string> recorded;
    if (!known && !e.function && !record.empty()) {
        char name[64];
        std::snprintf(name, sizeof name, "%016llX_%04X.bin", static_cast<unsigned long long>(e.key), address);
        if (recorded.insert(name).second) {
            const auto path = ps2::os::path(record) / name;
            if (!std::filesystem::exists(path)) {
                std::filesystem::create_directories(ps2::os::path(record));
                std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(g_vu0_code), 4096);
            }
        }
    }
    return e.function;
}

std::uint64_t vu0_key(std::uint32_t entry) {
    lookup_vu0(entry);
    return g_vu0_entries[(entry & 4095u) >> 3].key;
}

// (ours, 2026-11-30) the resume handshake of compiled VU0 programs with wait heads (vu_ops.hpp, vurecomp_gen.cpp wait_back)
std::uint32_t g_vu0_resume = 0xFFFFFFFFu;
bool g_vu0_resume_was_refused = false;
std::uint32_t vu0_take_resume() {
    const std::uint32_t rp = g_vu0_resume;
    g_vu0_resume = 0xFFFFFFFFu;
    return rp;
}
void vu0_resume_refused() { g_vu0_resume_was_refused = true; }

std::uint64_t g_vu0_restarts = 0;

void vu0_restart(std::uint32_t entry) {
    if (++g_vu0_restarts == 1 || g_vu0_restarts % 100000 == 0)
        std::fprintf(stderr, "[vu0] a compiled program at %04X called code it does not know; ran it in the interpreter (%llu times)\n", entry & 4095u,
                     static_cast<unsigned long long>(g_vu0_restarts));
    run_reference(0, entry);
}

// The interpreter's VU0 calls (JALR): where they go is recorded as a program of its own (PS2_VU0_RECORD), so the next build compiles the
// subroutine into the program that calls it (vurecomp_gen.cpp, vu0_calls).
void note_vu0_call(std::uint32_t target) {
    static const bool recording = !ps2::os::env("PS2_VU0_RECORD").empty();
    if (recording) lookup_vu0(target);
}

bool same_vu0_regs(const Vu0Regs &a, const Vu0Regs &b) {
    // Compare architectural state, excluding compiler/ABI-dependent padding.
    return std::memcmp(a.vf, b.vf, sizeof a.vf) == 0 && std::memcmp(&a.acc, &b.acc, sizeof a.acc) == 0 &&
           std::memcmp(a.vi, b.vi, sizeof a.vi) == 0 && a.q == b.q && a.p == b.p && a.i == b.i && a.r == b.r &&
           a.mac == b.mac && a.status == b.status && a.clip == b.clip && a.cmsar0 == b.cmsar0 && a.tpc == b.tpc;
}

bool stopped() { return ps2::halted(); }

bool run_compiled_vu0(std::uint32_t address) {
    const ProgramFn fn = lookup_vu0(address);
    static const bool interpret_only = std::getenv("PS2_VU0_INTERPRET") != nullptr;
    if (!fn || interpret_only) return false;
    static const bool verify = std::getenv("PS2_VU0_VERIFY") != nullptr;
    if (!verify) { fn(g_cpu.vu0, g_vu0_mem); return true; }
    // Both executions start from identical state. Retain the exact result on a
    // mismatch and blacklist the program, so verification never installs bad state.
    const Vu0Regs before = g_cpu.vu0;
    std::uint8_t memory[4096], after_memory[4096];
    std::memcpy(memory, g_vu0_mem, sizeof memory);
    fn(g_cpu.vu0, g_vu0_mem);
    const Vu0Regs after = g_cpu.vu0;
    std::memcpy(after_memory, g_vu0_mem, sizeof after_memory);
    g_cpu.vu0 = before;
    std::memcpy(g_vu0_mem, memory, sizeof memory);
    run_reference(0, address);
    auto &checked = g_vu0_checked;
    auto &mismatches = g_vu0_mismatches;
    ++checked;
    const bool registers_match = same_vu0_regs(after, g_cpu.vu0);
    if (!registers_match || std::memcmp(after_memory, g_vu0_mem, sizeof after_memory)) {
        ++mismatches;
        Vu0Entry &e = g_vu0_entries[(address & 4095u) >> 3];
        std::fprintf(stderr, "[vu0-check] key %016llX entry %04X mismatch: regs %d mem %d; using reference\n",
                     static_cast<unsigned long long>(e.key), address,
                     !registers_match,
                     std::memcmp(after_memory, g_vu0_mem, sizeof after_memory) != 0);
        g_vu0_rejected.insert(e.key);
        for (Vu0Entry &entry : g_vu0_entries) entry.generation = 0;
    }
    if (checked == 1 || checked % 10000 == 0)
        std::fprintf(stderr, "[vu0-check-summary] %llu calls, %llu mismatches\n", static_cast<unsigned long long>(checked), static_cast<unsigned long long>(mismatches));
    return true;
}


struct EntryCache {
    std::uint32_t generation = 0;
    std::uint64_t key = 0;
    ProgramFn function = nullptr;
    ProgramFn jit = nullptr;
    std::vector<Candidate> candidates;
    std::uint32_t next = 0;
};

std::unordered_map<std::uint64_t, ProgramFn> g_jit_programs;  // by key and address: the code the web JIT writes is made for the address it was started at
std::vector<std::uint32_t> *g_kick_log = nullptr;
std::int64_t *g_capture = nullptr;

ProgramFn jit_program(std::uint64_t key, std::uint32_t address) {
    const std::uint64_t slot = key ^ (0x9E3779B97F4A7C15ull * ((address & 16383u) + 1u));
    const auto it = g_jit_programs.find(slot);
    if (it != g_jit_programs.end()) return it->second;
    const ProgramFn fn = jit::compile(g_vu1_code, address & 16383u);
    g_jit_programs[slot] = fn;
    return fn;
}
EntryCache g_entries[2048];

void code_changed(int unit) {
    g_scan[unit & 1] = true;
    ++g_generation[unit & 1];
}

void register_programs(const Program *programs, std::uint32_t count) {
    for (std::uint32_t i = 0; i < count; ++i)
        if (programs[i].function) (programs[i].unit == 0 ? g_vu0_programs : g_programs)[programs[i].key] = programs[i].function;
    for (Vu0Entry &entry : g_vu0_entries) entry.generation = 0;
    // The log head says how many programs of each vector unit the build holds (the old line "[vu1] Statically registered N compiled
    // vector programs" counted both: N is the sum of the two numbers). Printed for 0 and 0 too (a build without any: register_generated_vu below).
    std::uint32_t in_vu0 = 0;
    for (std::uint32_t i = 0; i < count; ++i) in_vu0 += programs[i].unit == 0;
    std::fprintf(stderr, "[vu] compiled in: %u VU1 programs, %u VU0 programs\n", count - in_vu0, in_vu0);
    // The two switches that make a unit run every program in the interpreter, so the compiled-in ones above are not used. A log that
    // does not say so cannot be told from a run that was slow for another reason. The tests below (run_entry, run_compiled_vu0) read them too.
    const bool interpret_vu1 = std::getenv("PS2_VU_INTERPRET") != nullptr, interpret_vu0 = std::getenv("PS2_VU0_INTERPRET") != nullptr;
    if (interpret_vu1 || interpret_vu0)
        std::fprintf(stderr, "[vu] %s%s%s\n", interpret_vu1 ? "PS2_VU_INTERPRET is set: VU1 programs run in the interpreter" : "", interpret_vu1 && interpret_vu0 ? "; " : "",
                     interpret_vu0 ? "PS2_VU0_INTERPRET is set: VU0 programs run in the interpreter" : "");
}

// Programs the background thread compiled and loaded (vu_live.cpp) join the table of built-in ones. A program the build knew keeps
// its built-in code. What lookup() remembered is thrown away so that programs that were unknown are looked at again.
void install_live() {
    for (const Program &p : live::take()) g_programs.emplace(p.key, p.function);
    for (EntryCache &e : g_entries) {
        e.generation = 0;
        e.candidates.clear();
        e.next = 0;
    }
}

void kick(int unit, std::uint32_t address) {
    if (g_kick_log && unit == 1) g_kick_log->push_back(address);
    Unit u = unit_of(unit);
    xgkick(u, address);
}

static void current_program(std::uint32_t &entry, std::uint64_t &key, bool &compiled) {
    entry = g_trace_vu1_pc & 16383u;
    const EntryCache &e = g_entries[entry >> 3];
    key = e.key;
    compiled = e.function != nullptr;
}

// The GIF tags a kick at `address` walks through, as the console's GIF reads them (the same walk as xgkick's), up to ten, one line each.
std::string describe_packet(std::uint32_t address) {
    constexpr std::uint32_t qwords = 1024;
    std::string out;
    std::uint32_t q = address & (qwords - 1), count = 0;
    for (int i = 0; i < 10 && count < qwords; ++i) {
        std::uint64_t lo, hi;
        std::memcpy(&lo, g_vu1_mem + q * 16, 8);
        std::memcpy(&hi, g_vu1_mem + q * 16 + 8, 8);
        const std::uint32_t nloop = static_cast<std::uint32_t>(lo) & 0x7FFFu, flg = static_cast<std::uint32_t>(lo >> 58) & 3u;
        const bool eop = (lo >> 15) & 1u;
        std::uint32_t nreg = static_cast<std::uint32_t>(lo >> 60) & 0xFu;
        if (!nreg) nreg = 16;
        const std::uint32_t body = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        const std::uint32_t at = q;
        ++count;
        const std::uint32_t take = std::min(body, qwords - count);
        count += take;
        q = (q + 1 + take) & (qwords - 1);
        char line[220];
        std::snprintf(line, sizeof line, "[vu1]   tag at 0x%03X: %016llX %016llX  NLOOP %u EOP %u FLG %u NREG %u, %u data qwords, next tag at 0x%03X%s\n", at,
                      static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo), nloop, eop ? 1u : 0u, flg, nreg, body, q, take < body ? " (past the end of the memory)" : "");
        out += line;
        if (eop) return out;
    }
    out += "[vu1]   (no tag with EOP 1 in the first ten)\n";
    return out;
}

std::uint64_t runaway_kicks() { return g_runaway_total; }

void runaway_summary() {
    if (g_cont_compiled + g_cont_checked + g_cont_interpreted) {
        std::size_t bad = 0;
        for (const auto &[k, s] : g_cont_sites) bad += s.bad;
        std::fprintf(stderr, "[vu1] hand-overs: %llu run compiled (trusted), %llu checked, %llu interpreted; %zu places, %zu of them differ\n",
                     static_cast<unsigned long long>(g_cont_compiled), static_cast<unsigned long long>(g_cont_checked),
                     static_cast<unsigned long long>(g_cont_interpreted), g_cont_sites.size(), bad);
    }
    if (std::getenv("PS2_VU_LIST")) {  // (ours, 2026-12-01) PS2_VU_LIST=1: every VU1 entry that ran (run_entry) and how often
        std::fprintf(stderr, "[vu-list] VU1 entries run:");
        for (std::uint32_t a = 0; a < 16384; a += 8)
            if (g_vu1_entry_runs[a]) std::fprintf(stderr, " %04X:%llu", a, static_cast<unsigned long long>(g_vu1_entry_runs[a]));
        std::fprintf(stderr, "\n");
    }
    if (xgkick_late())
        std::fprintf(stderr, "[vu1] PS2_XGKICK_LATE: %llu kicks without an end at the XGKICK had one when read again at the program's end, %llu still had none\n",
                     static_cast<unsigned long long>(g_late_ended), static_cast<unsigned long long>(g_late_still));
    if (!g_runaway_total) return;
    RunawayRow sorted[kRunawayRows];
    std::copy(g_runaway_rows, g_runaway_rows + g_runaway_used, sorted);
    std::sort(sorted, sorted + g_runaway_used, [](const RunawayRow &a, const RunawayRow &b) { return a.count > b.count; });
    std::fprintf(stderr, "[vu1] %llu XGKICK packets without an end, from %u different (program, address) pairs%s; the most frequent:\n", static_cast<unsigned long long>(g_runaway_total),
                 g_runaway_used, g_runaway_other ? " and more" : "");
    for (std::uint32_t i = 0; i < g_runaway_used && i < 6; ++i)
        std::fprintf(stderr, "[vu1]   %llu times: program at entry 0x%04X (key %016llX, %s) kicked at 0x%03X\n", static_cast<unsigned long long>(sorted[i].count), sorted[i].entry,
                     static_cast<unsigned long long>(sorted[i].key), sorted[i].compiled ? "compiled" : "interpreted", sorted[i].address);
}

std::uint32_t top() { return g_top; }
std::uint32_t itop() { return g_itop; }
std::uint32_t itop(int unit) { return unit == 0 ? vif::itop(0) : g_itop; }
std::uint32_t entry() { return g_vu1_entry; }

ProgramFn lookup(std::uint32_t address);

std::atomic<std::uint64_t> g_interpreted_calls{0};

std::uint64_t interpreted_calls() { return g_interpreted_calls.load(std::memory_order_relaxed); }

void check_jit(ProgramFn compiled, ProgramFn jit) {
    static std::uint64_t calls = 0, escapes = 0, mismatches = 0;
    static std::uint8_t before_mem[16384], jit_mem[16384];
    const Vu0Regs before = g_vu1;
    std::memcpy(before_mem, g_vu1_mem, sizeof before_mem);
    std::vector<std::uint32_t> jit_kicks, kicks;
    jit::g_dry = true;
    jit::g_escape = -1;
    jit::g_kicks = &jit_kicks;
    jit(g_vu1, g_vu1_mem);
    jit::g_dry = false;
    const std::int64_t jit_escape = jit::g_escape;
    const Vu0Regs after = g_vu1;
    std::memcpy(jit_mem, g_vu1_mem, sizeof jit_mem);
    g_vu1 = before;
    std::memcpy(g_vu1_mem, before_mem, sizeof before_mem);
    std::int64_t escape = -1;
    g_kick_log = &kicks;
    g_capture = &escape;
    compiled(g_vu1, g_vu1_mem);
    g_capture = nullptr;
    g_kick_log = nullptr;
    ++calls;
    if (escape >= 0) ++escapes;
    if (escape != jit_escape || std::memcmp(&after, &g_vu1, sizeof after) != 0 || std::memcmp(jit_mem, g_vu1_mem, sizeof jit_mem) != 0 || kicks != jit_kicks) {
        if (++mismatches <= 10) {
            int vf = -1;
            for (int i = 0; i < 32 && vf < 0; ++i)
                if (std::memcmp(&after.vf[i], &g_vu1.vf[i], 16) != 0) vf = i;
            std::fprintf(stderr, "[jit] mismatch at tpc 0x%X escape %lld/%lld: vf%d acc %d vi %d q/p/i/r %d flags %d mem %d kicks %zu/%zu\n", before.tpc, static_cast<long long>(jit_escape), static_cast<long long>(escape), vf,
                         std::memcmp(&after.acc, &g_vu1.acc, 16) != 0, std::memcmp(after.vi, g_vu1.vi, sizeof after.vi) != 0,
                         after.q != g_vu1.q || after.p != g_vu1.p || after.i != g_vu1.i || after.r != g_vu1.r,
                         after.mac != g_vu1.mac || after.status != g_vu1.status || after.clip != g_vu1.clip,
                         std::memcmp(jit_mem, g_vu1_mem, sizeof jit_mem) != 0, jit_kicks.size(), kicks.size());
        }
    }
    if (calls % 2000 == 0)
        std::fprintf(stderr, "[jit] checked %llu calls, %llu mismatches, %llu through the interpreter\n", static_cast<unsigned long long>(calls),
                     static_cast<unsigned long long>(mismatches), static_cast<unsigned long long>(escapes));
    if (escape >= 0) interpret(1, static_cast<std::uint32_t>(escape));
}

void run_entry(int unit, std::uint32_t pc);

bool g_chaining = false;
std::int64_t g_chained = -1;
std::uint64_t g_last_key = 0;
// (ours, 2026-12-01) The rest of a VU1 program after compiled code handed over part way (see the chain loop in interpret()). Chained compiled
// stretches each restart fresh at their hand-over, while the interpreter, once started, runs on to the end carrying everything under way:
// Deadlocked's floor holes came from such a chain (0x0010 -> 0x05B8 -> ...); every stretch alone, followed by the interpreter, was right
// (a check of that kind found nothing while trusting at once brought the holes back, test58). So a place is CHECKED its first kContTrust
// times as it really runs: the WHOLE compiled chain from it to the program's end, dry, against the interpreter from the same state (end
// state and every packet sent compared); the real run meanwhile is the interpreter's. A place that matched every time then runs its whole
// chain compiled, exactly as checked (g_chain_compiled); a place that ever differed runs in the interpreter to the end for good.
// Without this, every hand-over in the interpreter made FFX's battles' VU1 6x slower (2.2 -> 13.4 ms a frame).
bool g_chain_compiled = false;  // a trusted place started a compiled chain: this program's next hand-overs run compiled too (reset by interpret())

// the compiled chain from pc: compiled stretch after compiled stretch; where no compiled program exists, the interpreter to the end
void compiled_chain(std::uint32_t pc) {
    std::int64_t at = pc;
    for (int hops = 0; at >= 0 && hops < 100000; ++hops) {
        const ProgramFn f = lookup(static_cast<std::uint32_t>(at));
        if (!f) {
            run_fast(1, static_cast<std::uint32_t>(at));
            return;
        }
        std::int64_t escape = -1;
        g_capture = &escape;
        g_trace_vu1_pc = static_cast<std::uint32_t>(at);
        g_vu1_entry = static_cast<std::uint32_t>(at) & 16383u;
        f(g_vu1, g_vu1_mem);
        g_capture = nullptr;
        at = escape;
    }
}

void run_continuation(std::uint32_t pc) {
    const ProgramFn fn = lookup(pc);
    if (g_chain_compiled || !fn) {  // inside a checked compiled chain (as it was checked), or nothing compiled here
        if (fn) {
            ++g_cont_compiled;
            g_trace_vu1_pc = pc;
            g_vu1_entry = pc & 16383u;
            fn(g_vu1, g_vu1_mem);
        } else {
            ++g_cont_interpreted;
            run_fast(1, pc);
        }
        return;
    }
    const std::uint64_t site = g_entries[(pc & 16383u) >> 3].key ^ (static_cast<std::uint64_t>(pc & 16383u) << 50);
    ContSite &s = g_cont_sites[site];
    if (s.bad) {
        ++g_cont_interpreted;
        run_fast(1, pc);
        return;
    }
    // PS2_VU_CONT_TRUST=<n>: checks before a place is trusted (default kContTrust; 0 = trusted at once, for tests)
    static const std::uint32_t trust = [] {
        const char *v = std::getenv("PS2_VU_CONT_TRUST");
        return v ? static_cast<std::uint32_t>(std::atoi(v)) : kContTrust;
    }();
    // a trusted place is checked again every 256th run (a run checked is the interpreter's), so one that differs only with other data
    // is still found and drops back to the interpreter
    if (s.good >= trust && (trust == 0 || (++s.runs & 255u) != 0)) {
        ++g_cont_compiled;
        g_chain_compiled = true;
        g_trace_vu1_pc = pc;
        g_vu1_entry = pc & 16383u;
        fn(g_vu1, g_vu1_mem);
        return;
    }
    ++g_cont_checked;
    static std::uint8_t mem0[16384], memc[16384];
    static std::vector<std::uint64_t> kicks_c, kicks_i;
    kicks_c.clear();
    kicks_i.clear();
    const Vu0Regs r0 = g_vu1;
    std::memcpy(mem0, g_vu1_mem, sizeof mem0);
    g_reference_dry = true;
    g_kick_hashes = &kicks_c;
    compiled_chain(pc);
    const Vu0Regs rc = g_vu1;
    std::memcpy(memc, g_vu1_mem, sizeof memc);
    g_vu1 = r0;
    std::memcpy(g_vu1_mem, mem0, sizeof mem0);
    g_kick_hashes = &kicks_i;
    run_fast(1, pc);
    g_kick_hashes = nullptr;
    g_reference_dry = false;
    const bool same = kicks_c == kicks_i && std::memcmp(&rc, &g_vu1, sizeof rc) == 0 && std::memcmp(memc, g_vu1_mem, sizeof memc) == 0;
    if (same) {
        ++s.good;
    } else {
        s.bad = true;
        static int told = 0;
        if (++told <= 20)
            std::fprintf(stderr, "[vu1] hand-over at 0x%04X (program key %016llX): its compiled chain differs from the interpreter; it runs in the interpreter from now on\n",
                         pc & 16383u, static_cast<unsigned long long>(g_entries[(pc & 16383u) >> 3].key));
    }
    g_vu1 = r0;
    std::memcpy(g_vu1_mem, mem0, sizeof mem0);
    run_fast(1, pc);  // the real run: the interpreter's
}

void interpret(int unit, std::uint32_t pc) {
    if (unit == 1 && g_capture) {
        *g_capture = pc;
        return;
    }
    if (unit == 0 && (pc & 0x1000u)) {
        // (ours, 2026-11-30) a compiled VU0 program came round its wait loop unchanged (vurecomp_gen.cpp wait_back): park it at the
        // loop's head exactly as run_reference parks a proven wait loop, without running a step
        Vu0Regs &r = g_cpu.vu0;
        g_vu0_park.on = true;
        g_vu0_park.pc = pc & 4095u;
        g_vu0_park.npc = (pc + 8u) & 4095u;
        g_vu0_park.ending = false;
        g_vu0_park.idle = false;
        g_vu0_park.at_wait = true;
        g_vu0_park.proven = true;
        g_vu0_park.wait_vi = static_cast<std::uint16_t>(pc >> 16);
        g_vu0_park.entry = g_vu0_running_entry;
        r.tpc = pc & 4095u;
        g_vu0_spun = true;
        // (ours, 2026-11-30 overnight) the set only needs each key once: a hash insert at every one of ~37,000 parks a frame showed in prof26.txt
        static std::uint64_t last_waiting_key = 0;
        if (g_vu0_running_key != last_waiting_key || g_vu0_waits.empty()) {
            g_vu0_waits.insert(g_vu0_running_key);
            last_waiting_key = g_vu0_running_key;
        }
        ++g_vu0_parks;
        return;
    }
    if (unit != 1) {
        run_reference(unit, pc);
        return;
    }
    if (g_chaining) {
        g_chained = pc;
        return;
    }
    g_chaining = true;
    // The plain case (no checking, timing, counting or tracing switch, no JIT) goes straight to the program the entry cache already knows:
    // what run_entry and lookup would do for it, without their set-up. Anything else (a new program, a changed code memory, a program
    // that is not compiled) takes the long way.
    static const bool plain = std::getenv("PS2_VU_INTERPRET") == nullptr && std::getenv("PS2_VU_COUNT") == nullptr && std::getenv("PS2_VU_CHECK") == nullptr &&
                              std::getenv("PS2_VU_INTERPRET_RANGE") == nullptr && std::getenv("PS2_VU_LIST") == nullptr &&
                              std::getenv("PS2_VU_TIME") == nullptr && std::getenv("PS2_TRACE_VU1RUN") == nullptr && jit::mode() == 0;
    // (ours, 2026-12-01) Where compiled code handed over part way (g_chained: a jump through a register, an instruction it does not compile,
    // a way out of its region), the rest runs in the INTERPRETER, not in a compiled program that starts at that address: such a program was
    // compiled as a fresh start (a program the EE starts) and does not carry what is still under way at the hand-over. Deadlocked's floor
    // holes ("I can see into space", his 22:50 session): VU1 0x0010 jumps to 0x05B8 through a register; the compiled 0x05B8 sent other
    // packets than the interpreter (PS2_VU_CHECK=all with hand-overs compared) and the floor near the camera was lost; continued in the
    // interpreter the picture is byte-identical to a fully interpreted run. PS2_VU_CHAIN_COMPILED=1: as before (measuring only).
    static const bool chain_interp = !(std::getenv("PS2_VU_CHAIN_COMPILED") && *std::getenv("PS2_VU_CHAIN_COMPILED") == '1');
    bool continuing = false;
    for (;;) {
        if (continuing && chain_interp) {
            run_continuation(pc);
        } else if (plain && !live::ready()) {
            const EntryCache &e = g_entries[(pc & 16383u) >> 3];
            if (e.generation == g_generation[1] && e.function) {
                g_trace_vu1_pc = pc;
                g_vu1_entry = pc & 16383u;
                e.function(g_vu1, g_vu1_mem);
            } else {
                run_entry(1, pc);
            }
        } else {
            run_entry(1, pc);
        }
        if (g_chained < 0) break;
        pc = static_cast<std::uint32_t>(g_chained);
        g_chained = -1;
        continuing = true;
    }
    g_chaining = false;
    g_chain_compiled = false;  // the program has ended: its next start decides afresh (run_continuation)
}

// PS2_VU_TIME=1: the time stamp counter ticks spent in each compiled vector program, printed when the runner ends (a headless
// run of N frames from a state: the same work every time, so two builds can be compared program by program).
std::uint64_t time_stamp() {
#if defined(__x86_64__) || defined(__i386__)
    return __builtin_ia32_rdtsc();
#else
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

struct TimeRow {
    std::uint64_t calls = 0, ticks = 0;
};

std::unordered_map<std::uint64_t, TimeRow> &time_rows() {
    static std::unordered_map<std::uint64_t, TimeRow> rows;
    return rows;
}

std::chrono::steady_clock::time_point &time_start() {
    static std::chrono::steady_clock::time_point start;
    return start;
}
std::uint64_t &time_first_stamp() {
    static std::uint64_t v = 0;
    return v;
}
std::uint64_t &time_last_stamp() {
    static std::uint64_t v = 0;
    return v;
}

void time_report() {
    time_last_stamp() = time_stamp();
    std::uint64_t calls = 0, ticks = 0;
    std::vector<std::pair<std::uint64_t, TimeRow>> sorted(time_rows().begin(), time_rows().end());
    for (const auto &[k, row] : sorted) {
        calls += row.calls;
        ticks += row.ticks;
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second.ticks > b.second.ticks; });
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - time_start()).count();
    std::fprintf(stderr, "[vu-time] %zu programs, %llu calls, %llu ticks in compiled programs (%.3f ticks per nanosecond of run time)\n", sorted.size(), static_cast<unsigned long long>(calls),
                 static_cast<unsigned long long>(ticks), static_cast<double>(time_first_stamp()) > 0 ? static_cast<double>(time_last_stamp() - time_first_stamp()) / (seconds * 1e9) : 0.0);
    static const std::size_t rows = std::max<long>(12, std::atol(std::getenv("PS2_VU_TIME")));  // PS2_VU_TIME=1 lists 12 programs, PS2_VU_TIME=9999 all of them
    for (std::size_t i = 0; i < sorted.size() && i < rows; ++i)
        std::fprintf(stderr, "[vu-time] %016llX calls %llu ticks %llu (%llu per call)\n", static_cast<unsigned long long>(sorted[i].first),
                     static_cast<unsigned long long>(sorted[i].second.calls), static_cast<unsigned long long>(sorted[i].second.ticks),
                     static_cast<unsigned long long>(sorted[i].second.ticks / std::max<std::uint64_t>(1, sorted[i].second.calls)));
}

void time_note(std::uint64_t key, std::uint64_t ticks) {
    static const bool registered = (std::atexit(time_report), time_start() = std::chrono::steady_clock::now(), time_first_stamp() = time_stamp(), true);
    (void)registered;
    TimeRow &row = time_rows()[key];
    ++row.calls;
    row.ticks += ticks;
}

void run_entry(int unit, std::uint32_t pc) {
    if (unit == 1) g_trace_vu1_pc = pc;
    if (unit == 1) { static const bool log_runs = std::getenv("PS2_TRACE_VU1RUN") != nullptr; if (log_runs) std::fprintf(stderr, "[vu1-run] pc %X\n", pc); }
    // Compiled programs are the default; retain an interpreter override for
    // differential checks and diagnosing newly recorded programs.
    static const bool interpret_only = std::getenv("PS2_VU_INTERPRET") != nullptr;
    static const bool count = std::getenv("PS2_VU_COUNT") != nullptr;
    // (ours, 2026-12-01) bisecting (Deadlocked's floor holes: gone with every VU1 program interpreted, while each compared call matches):
    // PS2_VU_INTERPRET_RANGE=lo-hi (hex entry addresses) interprets only the programs entered there; PS2_VU_LIST=1 prints at the end
    // every entry that ran and how often.
    static const std::pair<std::uint32_t, std::uint32_t> range = [] {
        unsigned lo = 1, hi = 0;
        if (const char *r = std::getenv("PS2_VU_INTERPRET_RANGE")) std::sscanf(r, "%x-%x", &lo, &hi);
        return std::pair<std::uint32_t, std::uint32_t>{lo, hi};
    }();
    static const bool list = std::getenv("PS2_VU_LIST") != nullptr;
    if (unit == 1 && list) ++g_vu1_entry_runs[pc & 16383u];
    const bool in_range = unit == 1 && (pc & 16383u) >= range.first && (pc & 16383u) <= range.second;
    if (in_range) {
        run_fast(unit, pc);
        return;
    }
    static std::uint64_t compiled = 0, interpreted = 0;
    static std::unordered_map<std::uint32_t, std::uint64_t> misses;
    if (unit == 1 && !interpret_only) {
        if (live::ready()) install_live();
        const ProgramFn fn = lookup(pc);
        if (fn) {
            g_vu1_entry = pc & 16383u;
            ++compiled;
            const ProgramFn jit = g_entries[(pc & 16383u) >> 3].jit;
            static std::uint64_t sampled = 0;
            static const bool check_vs_interpreter = std::getenv("PS2_VU_CHECK") != nullptr;
            static bool checking = false;
            // (ours, 2026-12-01) PS2_VU_CHECK=all: every call (Deadlocked's floor holes come from a few calls a frame, which one in 64 misses)
            static const bool check_all = std::getenv("PS2_VU_CHECK") && std::string(std::getenv("PS2_VU_CHECK")) == "all";
            if (check_vs_interpreter && !checking && (check_all || ++sampled % 64 == 0)) {
                // The interpreter is the reference: run the compiled function
                // and, from the same state, the interpreter, and report the
                // first registers or memory they disagree on.
                static std::uint64_t checked = 0, mismatches = 0;
                static std::uint8_t before_mem[16384], run_mem[16384];
                const Vu0Regs before = g_vu1;
                std::memcpy(before_mem, g_vu1_mem, sizeof before_mem);
                std::int64_t escape = -1;
                const std::uint64_t key = program_key_moved(g_vu1_code, reachable(g_vu1_code, 16383u, pc & 16383u), pc & 16383u, 16383u);
                static std::vector<std::uint64_t> kicks_compiled, kicks_interp;
                static std::uint64_t kick_mismatches = 0;
                kicks_compiled.clear();
                kicks_interp.clear();
                g_kick_hashes = &kicks_compiled;
                g_capture = &escape;
                fn(g_vu1, g_vu1_mem);
                g_capture = nullptr;
                // (ours, 2026-12-01) a call whose compiled code hands over to the interpreter part way (escape): the state at the hand-over is
                // kept for the real run below, and the rest is run here dry (its packets hashed) so the WHOLE call is compared too. Before,
                // such calls were not compared at all (Deadlocked's floor holes: VU1 entry 0x0010, 0 mismatches among the compared calls).
                const Vu0Regs at_escape = g_vu1;
                static std::uint8_t escape_mem[16384];
                if (escape >= 0) {
                    std::memcpy(escape_mem, g_vu1_mem, sizeof escape_mem);
                    // the way the real run goes on: the chain runs the entry at the hand-over (run_entry: a compiled program that starts there,
                    // else the interpreter), and whatever that hands over in turn
                    checking = true;
                    g_reference_dry = true;
                    const std::int64_t outer_chained = g_chained;
                    g_chained = -1;
                    for (std::int64_t next = escape; next >= 0;) {
                        run_entry(1, static_cast<std::uint32_t>(next));
                        next = g_chained;
                        g_chained = -1;
                    }
                    g_chained = outer_chained;
                    g_reference_dry = false;
                    checking = false;
                }
                g_kick_hashes = nullptr;
                const Vu0Regs after = g_vu1;
                std::memcpy(run_mem, g_vu1_mem, sizeof run_mem);
                g_vu1 = before;
                std::memcpy(g_vu1_mem, before_mem, sizeof g_vu1_mem);
                // The reference is the interpreter loop itself: interpret()
                // would only queue the entry while a chain is running.
                checking = true;
                g_reference_dry = true;
                g_kick_hashes = &kicks_interp;
                run_fast(1, pc);
                g_kick_hashes = nullptr;
                g_reference_dry = false;
                checking = false;
                if (kicks_compiled != kicks_interp && ++kick_mismatches <= 30) {
                    std::size_t k = 0;
                    while (k < kicks_compiled.size() && k < kicks_interp.size() && kicks_compiled[k] == kicks_interp[k]) ++k;
                    std::fprintf(stderr, "[vu-check] key %016llX entry %04X call %llu%s: the packets differ (compiled %zu kicks, interpreter %zu; the first different is kick %zu)\n",
                                 static_cast<unsigned long long>(key), pc & 16383u, static_cast<unsigned long long>(checked),
                                 escape >= 0 ? (" (handed to the interpreter at " + std::to_string(escape) + ")").c_str() : "",
                                 kicks_compiled.size(), kicks_interp.size(), k);
                }
                if (std::memcmp(&after, &g_vu1, sizeof after) != 0 || std::memcmp(run_mem, g_vu1_mem, sizeof run_mem) != 0) {
                    if (++mismatches <= 20) {
                        int vf = -1;
                        for (int i = 0; i < 32 && vf < 0; ++i)
                            if (std::memcmp(&after.vf[i], &g_vu1.vf[i], 16) != 0) vf = i;
                        int vi = -1;
                        for (int i = 0; i < 16 && vi < 0; ++i)
                            if (after.vi[i] != g_vu1.vi[i]) vi = i;
                        std::uint32_t word = ~0u;
                        for (int i = 0; i < 16384 && word == ~0u; ++i) word = run_mem[i] ^ g_vu1_mem[i] ? i : ~0u;
                        std::fprintf(stderr, "[vu-check] key %016llX entry %04X call %llu escape %lld: vf%d vi%d q/p/i/r %d flags %d mem %d\n", static_cast<unsigned long long>(key),
                                     pc & 16383u, static_cast<unsigned long long>(checked), static_cast<long long>(escape), vf, vi,
                                     after.q != g_vu1.q || after.p != g_vu1.p || after.i != g_vu1.i || after.r != g_vu1.r,
                                     after.mac != g_vu1.mac || after.status != g_vu1.status || after.clip != g_vu1.clip, word == ~0u ? -1 : static_cast<int>(word));
                    }
                }
                ++checked;
                if (checked == 1 || checked % 100 == 0)
                    std::fprintf(stderr, "[vu-check-summary] sampled %llu calls, %llu mismatches\n", static_cast<unsigned long long>(checked), static_cast<unsigned long long>(mismatches));
                if (escape >= 0) {  // the real run goes on from the hand-over, as without the check
                    g_vu1 = at_escape;
                    std::memcpy(g_vu1_mem, escape_mem, sizeof g_vu1_mem);
                    interpret(1, static_cast<std::uint32_t>(escape));
                } else {
                    g_vu1 = after;
                    std::memcpy(g_vu1_mem, run_mem, sizeof g_vu1_mem);
                }
                return;
            }
            static const bool timed = std::getenv("PS2_VU_TIME") != nullptr;
            if (timed) {
                const std::uint64_t t0 = time_stamp();
                fn(g_vu1, g_vu1_mem);
                time_note(g_entries[(pc & 16383u) >> 3].key, time_stamp() - t0);
                return;
            }
            if (jit && jit != fn && ++sampled % 32 == 0) check_jit(fn, jit);
            else fn(g_vu1, g_vu1_mem);
            return;
        }
    }
    if (unit == 1) g_interpreted_calls.fetch_add(1, std::memory_order_relaxed);
    if (unit == 1 && !interpret_only && live::active()) live::note_call(g_entries[(pc & 16383u) >> 3].key);
    if (count && unit == 1) {
        ++misses[pc];
        if (++interpreted % 5000 == 0) {
            std::fprintf(stderr, "[vu1] compiled %llu interpreted %llu:", static_cast<unsigned long long>(compiled), static_cast<unsigned long long>(interpreted));
            for (const auto &[a, n] : misses) std::fprintf(stderr, " %04X:%llu", a, static_cast<unsigned long long>(n));
            std::fprintf(stderr, "\n");
        }
    }
    run_fast(unit, pc);
}

ProgramFn lookup(std::uint32_t address) {
    EntryCache &e = g_entries[(address & 16383u) >> 3];
    g_last_key = 0;
    if (e.generation == g_generation[1]) return e.function;
    e.generation = g_generation[1];
    for (const Candidate &c : e.candidates)
        if (candidate_matches(c, g_vu1_code)) {
            e.function = c.function;
            e.jit = c.jit;
            e.key = c.key;
            return e.function;
        }
    const std::vector<std::uint32_t> pcs = reachable(g_vu1_code, 16383u, address);
    const std::uint64_t key = program_key_moved(g_vu1_code, pcs, address & 16383u, 16383u);
    g_last_key = key;
    e.key = key;
    const auto it = g_programs.find(key);
    e.function = it == g_programs.end() ? nullptr : it->second;
    e.jit = nullptr;
    const int jit_mode = jit::mode();
    if (jit_mode == 2 || (jit_mode >= 1 && !e.function)) e.function = jit_program(key, address);
    else if (jit_mode == 3) e.jit = jit_program(key, address);
    Candidate c = make_candidate(pcs, g_vu1_code);
    c.key = key;
    c.function = e.function;
    c.jit = e.jit;
    if (e.candidates.size() < 8) e.candidates.push_back(std::move(c));
    else e.candidates[e.next++ % 8] = std::move(c);
    if (!e.function) live::unknown(key, address & 16383u, g_vu1_code);
    static const std::string record = ps2::os::env("PS2_VU_RECORD");
    if (!e.function && (!record.empty() || g_options.on_vu_program)) {
        char name[64];
        std::snprintf(name, sizeof name, "%016llX_%04X.bin", static_cast<unsigned long long>(key), address & 16383u);
        // Once per key, at whatever address the program was met first: the key does not depend on the address (program_key_moved), so a
        // file for every address would be the same code again and again (Killzone: hundreds of files for one piece of code).
        if (g_options.on_vu_program) {
            static std::unordered_set<std::uint64_t> reported;
            if (reported.insert(key).second) g_options.on_vu_program(name, g_vu1_code, 16384);
            return e.function;
        }
        static std::unordered_set<std::uint64_t> recorded;  // the keys of the files the folder holds and of those this run wrote
        static bool listed = false;
        const std::filesystem::path dir = ps2::os::path(record);
        if (!listed) {
            // read once: the keys of earlier runs (a file name starts with its 16 hex digits and an underscore; a file of the old kind,
            // whose key counted the address, is listed too and only costs a second file of the same code under a key of the new kind)
            listed = true;
            std::error_code error;
            for (std::filesystem::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
                const std::string file = ps2::os::utf8(it->path().filename());
                if (file.size() > 17 && file[16] == '_') recorded.insert(std::strtoull(file.substr(0, 16).c_str(), nullptr, 16));
            }
        }
        if (recorded.insert(key).second) {
            std::filesystem::create_directories(dir);
            std::ofstream(dir / name, std::ios::binary).write(reinterpret_cast<const char *>(g_vu1_code), 16384);
        }
    }
    return e.function;
}

void run_fast(int n, std::uint32_t address) {
    Unit u = unit_of(n);
    Vu0Regs &r = *u.regs;
    if (g_scan[n]) scan_flags(n, u.code, u.code_mask + 1);
    const bool flags = g_flags_used[n], clock = g_clock_used[n];
    Decoded *cache = g_decoded[n];
    vuops::FlagPipe pipe;
    pipe.start(r);
    u.pipe = &pipe;
    u.start = address & u.code_mask;
    std::uint32_t vf_ready[32][4] = {}, vi_ready[16] = {};
    std::uint32_t pc = address & u.code_mask, npc = (pc + 8u) & u.code_mask;
    bool ending = false;
    UpperOut out;
    static std::uint64_t total = 0, calls = 0;
    static const bool count = std::getenv("PS2_VU_COUNT") != nullptr;
    static const bool record_jumps = !ps2::os::env("PS2_VU_RECORD").empty() || static_cast<bool>(g_options.on_vu_program);
    if (count && ++calls % 20000 == 0) std::fprintf(stderr, "[vu1] %llu calls, %llu instructions\n", (unsigned long long)calls, (unsigned long long)total);
    BranchView view;
    for (std::uint32_t steps = 0; steps < 1'000'000; ++steps, ++total) {
        if (!(steps & 0xFFu) && halted()) return;  // the window was closed: a program that does not end must not hold the close up for seconds
        std::uint32_t lo, hi;
        std::memcpy(&lo, u.code + pc, 4);
        std::memcpy(&hi, u.code + pc + 4, 4);
        Decoded &d = cache[pc >> 3];
        if (!d.valid || d.lo != lo || d.hi != hi) {
            d = decode_upper(lo, hi);
            if (g_scan[n]) scan_flags(n, u.code, u.code_mask + 1);
        }
        const std::uint32_t current = pc;
        pc = npc;
        npc = (npc + 8u) & u.code_mask;
        if (clock) {
            pipe.t = issue_cycle(d.use, pipe.t + 1u, vf_ready, vi_ready, pipe.q_ready, pipe.p_ready);
            if (d.use.p_set) pipe.p_ready = pipe.t + d.use.p_set;
            retire(d.use, pipe.t, vf_ready, vi_ready);
        } else {
            ++pipe.t;
        }
        read_q(u, pipe, r, current, hi);
        fast_upper(r, d, out);
        std::uint16_t was[16];
        view.snapshot(r, was);
        view.arm(u, r);
        if (hi & 0x80000000u) {
            r.i = lo;
        } else {
            bool branch = false;
            std::uint32_t target = npc;
            lower(u, lo, current, target, branch);
            if (branch) npc = target;
            if (branch && record_jumps && n == 1 && ((lo >> 25) == 0x24u || (lo >> 25) == 0x25u)) lookup(target);
        }
        u.branch_vi = nullptr;
        view.commit(was, lo, hi);
        if (out.target > 0) {
            Reg128 &dst = out.target == kAcc ? r.acc : r.vf[out.target];
            for (int i = 0; i < 4; ++i)
                if (out.dest & (8u >> i)) dst.w[i] = out.value.w[i];
        }
        if (out.target >= 0 && out.flags && flags) {
            set_flags(r, out.value, out.dest);
            pipe.set_mac(r.mac, r.status);
        }
        if (u.fsset >= 0) {
            r.status = (r.status & 0x3Fu) | static_cast<std::uint32_t>(u.fsset);
            pipe.force_mac(r.mac, r.status);
            u.fsset = -1;
        }
        if (out.has_clip) {
            r.clip = out.clip;
            pipe.set_clip(out.clip, pipe.t);
        }
        r.vf[0].d[0] = 0;
        r.vf[0].w[2] = 0;
        r.vf[0].w[3] = fp::kOne;
        r.vi[0] = 0;
        if (ending) {
            pipe.flush_q(r);
            r.tpc = pc;
            return;
        }
        if (hi & 0x40000000u) ending = true;
    }
    std::fprintf(stderr, "[vu%d] program at 0x%04X did not end\n", n, address);
    if (std::getenv("PS2_VU_TRACE_STUCK")) {  // where a program that never ends is stuck
        std::fprintf(stderr, "[vu%d] stuck at pc 0x%04X, vi:", n, pc);
        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %04X", r.vi[i]);
        std::fprintf(stderr, "\n[vu%d] code around pc:", n);
        for (std::uint32_t k = 0; k < 8; ++k) {
            const std::uint32_t a = (pc + k * 8u - 24u) & u.code_mask;
            std::uint32_t lo, hi;
            std::memcpy(&lo, u.code + a, 4);
            std::memcpy(&hi, u.code + a + 4, 4);
            std::fprintf(stderr, " [%04X] %08X %08X", a, hi, lo);
        }
        std::fprintf(stderr, "\n");
    }
}

void run(int n, std::uint32_t address) {
    lag::Scope lag_scope(n == 0 ? lag::kVu0 : lag::kVu1);
    if (n == 0) lag::count(2);
    if (n == 0) {
        static const bool report = [] {
            if (std::getenv("PS2_VU0_STATS") || std::getenv("PS2_VU0_VERIFY")) std::atexit([] {
                std::fprintf(stderr, "[vu0] interpreter: %llu starts (%llu steps), %llu slices of a parked program (%llu steps)\n",
                             static_cast<unsigned long long>(g_vu0_stat_starts), static_cast<unsigned long long>(g_vu0_stat_start_steps),
                             static_cast<unsigned long long>(g_vu0_stat_resumes), static_cast<unsigned long long>(g_vu0_stat_resume_steps));
                std::fprintf(stderr, "[vu0] compiled %llu interpreted %llu checked %llu mismatches %llu\n",
                    static_cast<unsigned long long>(g_vu0_compiled), static_cast<unsigned long long>(g_vu0_interpreted),
                    static_cast<unsigned long long>(g_vu0_checked), static_cast<unsigned long long>(g_vu0_mismatches));
            });
            return true;
        }();
        (void)report;
        // (ours) an entry whose program waits for the EE runs in the interpreter, which can park it; compiled code would spin its budget
        const std::uint64_t key = vu0_key(address);
        g_vu0_running_key = key;
        g_vu0_running_entry = address;
        // (ours, 2026-11-30) PS2_VU0_PARK_COMPILED=1: compiled programs with wait heads park themselves (they hand the wait loop to the
        // interpreter), so a program that waits may run compiled from its first start; off: only programs seen to end, as before
        static const bool park_compiled = std::getenv("PS2_VU0_PARK_COMPILED") != nullptr;
        const bool compiled = (park_compiled || (g_vu0_ends.count(key) && !g_vu0_waits.count(key))) && run_compiled_vu0(address);
        if (compiled) ++g_vu0_compiled; else ++g_vu0_interpreted;
        static const bool stats = std::getenv("PS2_VU0_STATS") != nullptr;
        if (stats && (g_vu0_compiled + g_vu0_interpreted) % 1000000 == 0)
            std::fprintf(stderr, "[vu0] compiled %llu interpreted %llu\n", static_cast<unsigned long long>(g_vu0_compiled), static_cast<unsigned long long>(g_vu0_interpreted));
        if (compiled) return;
    }
    static const bool exact = std::getenv("PS2_VU_EXACT") != nullptr;
    if (n == 1 && !exact) {
        interpret(n, address);
        g_flush_why = "program end";
        flush_pending_kick();  // (PS2_XGKICK_LATE) a packet that had no end at its XGKICK, read again now that the program has ended
        return;
    }
    run_reference(n, address);
    if (n == 1) g_flush_why = "program end", flush_pending_kick();
}

// (ours, 2026-11-30) A wait loop known from its code: starting at `start` (pc = start, npc = start + 8), the pairs that follow are only
// NOPs and branches on vi registers (no BAL/JR/JALR, no I bit, no E bit, nothing in an upper slot), and with the vi registers as they
// are now the way through them comes back to `start`. Such a loop can change nothing but the time, so it is parked at once instead of
// spinning until the 16-step window sees nothing change. Deadlocked's VU0 program 0x0000 has six of them ("ibeq vi1, vi0, out; nop;
// b back; nop"); in Dreadzone Station ~17,000 wake-ups a frame spent 16-32 of their ~45 interpreted steps spinning there.
// `reads`: the vi registers its branches read (what the EE must change to wake it, vu0_slice).
bool wait_cycle(const std::uint8_t *code, std::uint32_t mask, std::uint32_t start, const std::uint16_t *vi, std::uint16_t &reads) {
    std::uint32_t pc = start, npc = (start + 8u) & mask;
    bool in_slot = false;
    reads = 0;
    for (int step = 0; step < 16; ++step) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        if (hi != 0x000002FFu) return false;  // an upper NOP with no flag bits
        const std::uint32_t current = pc;
        pc = npc;
        npc = (npc + 8u) & mask;
        const bool slot = in_slot;
        in_slot = false;
        if (lo != 0x8000033Cu) {  // not a lower NOP: only a branch that reads vi
            const std::uint32_t op = lo >> 25;
            const unsigned is = (lo >> 11) & 15u, it = (lo >> 16) & 15u;
            const std::int32_t imm11 = static_cast<std::int32_t>(lo << 21) >> 21;
            const std::uint32_t target = (current + 8u + static_cast<std::uint32_t>(imm11) * 8u) & mask;
            bool taken;
            switch (op) {
            case 0x20: taken = true; break;
            case 0x28: taken = vi[is] == vi[it]; reads |= static_cast<std::uint16_t>(1u << is | 1u << it); break;
            case 0x29: taken = vi[is] != vi[it]; reads |= static_cast<std::uint16_t>(1u << is | 1u << it); break;
            case 0x2C: taken = static_cast<std::int16_t>(vi[is]) < 0; reads |= static_cast<std::uint16_t>(1u << is); break;
            case 0x2D: taken = static_cast<std::int16_t>(vi[is]) > 0; reads |= static_cast<std::uint16_t>(1u << is); break;
            case 0x2E: taken = static_cast<std::int16_t>(vi[is]) <= 0; reads |= static_cast<std::uint16_t>(1u << is); break;
            case 0x2F: taken = static_cast<std::int16_t>(vi[is]) >= 0; reads |= static_cast<std::uint16_t>(1u << is); break;
            default: return false;
            }
            if (slot) return false;  // a branch in a branch's delay slot: not the simple kind
            if (taken) npc = target;
            in_slot = true;
        }
        if (pc == start && npc == ((start + 8u) & mask) && !in_slot) return true;
    }
    return false;
}

void run_reference(int n, std::uint32_t address, std::uint32_t budget, bool resume) {
    if (n == 0 && !resume) g_vu0_park.on = false;  // a new program replaces a parked one
    Unit u = unit_of(n);
    Vu0Regs &r = *u.regs;
    if (g_scan[n]) scan_flags(n, u.code, u.code_mask + 1);
    static const bool log_calls = std::getenv("PS2_VU0_LOG") != nullptr;
    auto log_state = [&](const char *tag) {  // PS2_VU0_LOG=1: what each VU0 call sees and leaves (hashes of the code, the data and the registers), to compare two runs
        auto fnv = [](const void *p, std::size_t len) { std::uint32_t h = 2166136261u; for (std::size_t i = 0; i < len; ++i) h = (h ^ static_cast<const std::uint8_t *>(p)[i]) * 16777619u; return h; };
        std::fprintf(stderr, "[%s] frame %llu addr %04X code %08X data %08X vf %08X vi", tag, static_cast<unsigned long long>(frame_count()), address, fnv(u.code, 4096), fnv(g_vu0_mem, 4096), fnv(u.regs->vf, 32 * 16));
        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %04X", u.regs->vi[i]);
        std::fprintf(stderr, " q %08X i %08X r %08X mac %04X st %03X clip %06X acc %08X\n", u.regs->q, u.regs->i, u.regs->r, u.regs->mac, u.regs->status, u.regs->clip, fnv(&u.regs->acc, 16));
    };
    if (log_calls && n == 0) log_state("vu0call");
    const bool clock = g_clock_used[n];
    vuops::FlagPipe pipe;
    pipe.start(r);
    u.pipe = &pipe;
    u.start = address & u.code_mask;
    std::uint32_t vf_ready[32][4] = {}, vi_ready[16] = {};
    Decoded *cache = g_decoded[n];
    std::uint32_t pc = address & u.code_mask, npc = (pc + 8u) & u.code_mask;
    bool ending = false;
    if (n == 0 && resume) {
        pc = g_vu0_park.pc;
        npc = g_vu0_park.npc;
        ending = g_vu0_park.ending;
    }
    BranchView view;
    if (n == 0) ++(resume ? g_vu0_stat_resumes : g_vu0_stat_starts);
    // (ours) the pair run last was a NOP pair: the branch about to run reads the vi registers as they are (no BranchView delay), so
    // wait_cycle can tell a wait loop from the code. A resume at a wait loop's start counts as one (nothing has run since the park).
    bool prev_nop = n == 0 && resume && g_vu0_park.at_wait;
    bool at_wait = false;
    for (std::uint32_t steps = 0; steps < budget; ++steps) {
        if (n == 0) ++(resume ? g_vu0_stat_resume_steps : g_vu0_stat_start_steps);
        if (!(steps & 0xFFu) && halted()) return;  // the window was closed: a program that does not end must not hold the close up for seconds
        if (prev_nop && !ending && npc == ((pc + 8u) & u.code_mask)) {
            std::uint16_t reads = 0;
            if (wait_cycle(u.code, u.code_mask, pc, r.vi, reads)) {
                g_vu0_spun = true;
                g_vu0_park.wait_vi = reads;
                at_wait = true;
                break;
            }
        }
        // (ours, 2026-11-30) VU0 waiting for the EE: 256 steps that changed no register and no data memory are a wait loop; park it at once
        // instead of spinning the whole budget (Deadlocked starts its waiting program at 0x0000 hundreds of times a second: a million
        // steps each made it run at one frame a second).
        // 64 steps (was 256): the profile of Deadlocked's first level had 70 % of the time in the VU0 interpreter, much of it spinning
        // before the park; a wait loop is a few instructions, real work changes a register within a few dozen.
        // (ours) PS2_VU0_EXACT=1: the 256-step window the park started with (2026-11-30 regression hunt: every speedup switchable)
        static const std::uint32_t spin_mask = std::getenv("PS2_VU0_EXACT") ? 0xFFu : 0x0Fu;
        if (n == 0 && !(steps & spin_mask)) {  // 16 steps (ours; 32 gave 34.7 fps, 64 23.4): half of the parked program's slices was this check's window
            if (steps) {
                Vu0Regs now = r;
                now.tpc = g_vu0_spin.tpc;
                if (!g_vu_stored && same_vu0_regs(now, g_vu0_spin)) {
                    g_vu0_spun = true;  // parked because it waits, not because the slice ran out
                    g_vu0_park.wait_vi = g_vu0_window_vi;
                    break;
                }
            }
            g_vu0_spin = r;
            g_vu_stored = false;
            g_vu0_window_vi = 0;
        }
        std::uint32_t lo, hi;
        std::memcpy(&lo, u.code + pc, 4);
        std::memcpy(&hi, u.code + pc + 4, 4);
        // (ours) the integer registers the program's branches read in this 64-step window: what a wait loop waits on (vu0_slice)
        if (n == 0 && !(hi & 0x80000000u) && ((lo >> 25) & 0x78u) == 0x28u) g_vu0_window_vi |= static_cast<std::uint16_t>((1u << ((lo >> 16) & 15u)) | (1u << ((lo >> 11) & 15u)));
        const std::uint32_t current = pc;
        pc = npc;
        npc = (npc + 8u) & u.code_mask;
        if (clock) {
            Decoded &d = cache[current >> 3];
            if (!d.valid || d.lo != lo || d.hi != hi) d = decode_upper(lo, hi);
            pipe.t = issue_cycle(d.use, pipe.t + 1u, vf_ready, vi_ready, pipe.q_ready, pipe.p_ready);
            if (d.use.p_set) pipe.p_ready = pipe.t + d.use.p_set;
            retire(d.use, pipe.t, vf_ready, vi_ready);
        } else {
            ++pipe.t;
        }
        read_q(u, pipe, r, current, hi);
        UpperOut out = upper(r, hi);
        bool branch = false;
        std::uint16_t was[16];
        view.snapshot(r, was);
        view.arm(u, r);
        if (hi & 0x80000000u) {
            r.i = lo;
        } else {
            std::uint32_t target = npc;
            lower(u, lo, current, target, branch);
            if (branch) npc = target;
            if (branch && n == 0 && (lo >> 25) == 0x25u) note_vu0_call(target);
        }
        u.branch_vi = nullptr;
        view.commit(was, lo, hi);
        commit(r, out);
        if (out.target >= 0 && out.flags) pipe.set_mac(r.mac, r.status);
        if (u.fsset >= 0) {
            r.status = (r.status & 0x3Fu) | static_cast<std::uint32_t>(u.fsset);
            pipe.force_mac(r.mac, r.status);
            u.fsset = -1;
        }
        if (out.has_clip) {
            r.clip = out.clip;
            pipe.set_clip(out.clip, pipe.t);
        }
        r.vf[0].d[0] = 0;
        r.vf[0].w[2] = 0;
        r.vf[0].w[3] = fp::kOne;
        r.vi[0] = 0;
        if (ending) {
            if (log_calls && n == 0) log_state("vu0ret");
            pipe.flush_q(r);
            r.tpc = pc;
            if (n == 0) {
                g_vu0_park.on = false;
                if (!resume) g_vu0_ends.insert(g_vu0_running_key);
            }
            return;
        }
        if (hi & 0x40000000u) ending = true;
        prev_nop = n == 0 && hi == 0x000002FFu && lo == 0x8000033Cu;
    }
    if (n == 0) {  // (ours) parked: it runs on in slices at the EE's next moves to and from VU0 (vu0_slice)
        g_vu0_park.on = true;
        g_vu0_park.pc = pc;
        g_vu0_park.npc = npc;
        g_vu0_park.ending = ending;
        g_vu0_park.idle = false;
        g_vu0_park.at_wait = at_wait;
        g_vu0_park.proven = at_wait;
        if (!resume) g_vu0_park.entry = g_vu0_running_entry;   // (ours) the program that parked: its compiled function resumes it
        pipe.flush_q(r);
        r.tpc = pc;
        if (resume) return;
        g_vu0_waits.insert(g_vu0_running_key);
        if (++g_vu0_parks == 1 || g_vu0_parks % 100000 == 0)
            std::fprintf(stderr, "[vu0] program at 0x%04X waits for the EE: parked, it runs on alongside the EE (%llu times)\n", address,
                         static_cast<unsigned long long>(g_vu0_parks));
    } else
    std::fprintf(stderr, "[vu%d] program at 0x%04X did not end\n", n, address);
    if (std::getenv("PS2_VU_TRACE_STUCK")) {  // where a program that never ends is stuck
        std::fprintf(stderr, "[vu%d] stuck at pc 0x%04X, vi:", n, pc);
        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %04X", r.vi[i]);
        std::fprintf(stderr, "\n[vu%d] code around pc:", n);
        for (std::uint32_t k = 0; k < 8; ++k) {
            const std::uint32_t a = (pc + k * 8u - 24u) & u.code_mask;
            std::uint32_t lo, hi;
            std::memcpy(&lo, u.code + a, 4);
            std::memcpy(&hi, u.code + a + 4, 4);
            std::fprintf(stderr, " [%04X] %08X %08X", a, hi, lo);
        }
        std::fprintf(stderr, "\n");
    }
}

}

namespace ps2::vu {

// (ours, 2026-11-30) see Vu0Park. The slice is long enough for a program to do one piece of work between two EE moves and short enough
// that an EE polling loop stays quick; a program that only spins (nothing changed in the slice, nothing changed by the EE since) is not
// run again until something changes, so a parked program costs the many other COP2 moves of a frame a comparison each.
bool vu0_parked() { return g_vu0_park.on; }

void vu0_slice() {
    if (!g_vu0_park.on) return;
    Vu0Regs &r = g_cpu.vu0;
    // Idle and the EE changed none of VU0's registers since: skip, but look again every 64th move in case the EE woke it through VU0's data
    // memory only (comparing the 4 KiB at every move cost 10 % of a level frame). (ours, 2026-11-30)
    // Only the integer registers count: a wait loop branches on vi (Deadlocked's "ibeq vi1, vi0"), while the EE changes vf all the time
    // with macro instructions between its handshakes; comparing all registers woke the spinning program at nearly every move: 52 million
    // slices (4.3 billion steps) in 1,400 frames of Dreadzone Station, 80 % of the frame. (ours, 2026-11-30)
    // (ours, 2026-11-30, his "I can see through walls" in Dreadzone Station: the regression hunt) EXACT: a skip is allowed only when
    // nothing the program can read has changed. Before, only vi was compared, and memory never: a program parked by the unchanged-window
    // test (not a wait loop proven from its code) that waits on its data memory or on vf (fmand from a vf the EE wrote) slept on for up to
    // 4,096 moves while the EE went on with stale results. Now: any VU0 memory handed out since (g_vu0_mem_touched) wakes it; a proven wait
    // loop compares the vi its branches read; any other park compares every register. PS2_VU0_EXACT=1: never skip (the reference).
    static std::uint32_t skipped = 0;
    static const bool exact = std::getenv("PS2_VU0_EXACT") != nullptr;
    bool same_vi = !g_vu0_mem_touched;
    if (same_vi && g_vu0_park.proven) {
        // (ours, 2026-11-30 overnight) only the watched registers' bits are visited: a 15-step loop at every EE<->VU0 move was most of
        // vu0_slice in prof24.txt. No mask: all fifteen, as before.
        const std::uint32_t mask = (g_vu0_park.wait_vi & 0xFFFEu) ? (g_vu0_park.wait_vi & 0xFFFEu) : 0xFFFEu;  // vi0 is always 0
        for (std::uint32_t m = mask; m && same_vi; m &= m - 1) {
            const int i = std::countr_zero(m);
            same_vi = r.vi[i] == g_vu0_park.seen.vi[i];
        }
    } else if (same_vi) {
        Vu0Regs now = r;
        now.tpc = g_vu0_park.seen.tpc;
        same_vi = same_vu0_regs(now, g_vu0_park.seen);
    }
    if (!exact && g_vu0_park.idle && same_vi && (++skipped & 4095u)) return;  // every 4096th move looks anyway (was 64th: 12,000 needless slices a frame)
    // (ours, 2026-11-30 overnight) the lag scope only from here: the skip test above runs at every EE<->VU0 move and is EE-side work
    // (two clock reads per skipped move were a good part of lag::enter/leave's 9 % in prof23/24.txt)
    lag::Scope lag_scope(lag::kVu0);
    g_vu0_mem_touched = false;
    Vu0Regs before = r;
    g_vu_stored = false;
    g_vu0_spun = false;
    lag::count(1);
    // (ours, 2026-11-30) parked at a wait head of a compiled program (PS2_VU0_PARK_COMPILED=1): it resumes COMPILED there and runs
    // until it ends or comes round its wait loop again (then the interpreter parks it at the head). The ~950,000 interpreted steps a
    // frame of Deadlocked's main VU0 program after each wake-up were 30 ms of a gameplay frame. Not a wait head of that function
    // (vu0_resume_refused) or no compiled function: the interpreter's slice, as before.
    static const bool park_compiled = std::getenv("PS2_VU0_PARK_COMPILED") != nullptr;
    bool done = false;
    // PS2_VU0_STATS: wake-ups by park pc: [0] not proven (parked by the unchanged-window test), [1] compiled, [2] interpreter
    static std::uint64_t wake_stats[512][3];
    static const bool wake_report = [] {
        if (std::getenv("PS2_VU0_STATS")) std::atexit([] {
            for (int i = 0; i < 512; ++i)
                if (wake_stats[i][0] + wake_stats[i][1] + wake_stats[i][2])
                    std::fprintf(stderr, "[vu0] wake-ups at pc %04X: %llu not proven, %llu compiled, %llu interpreted\n", i * 8,
                                 static_cast<unsigned long long>(wake_stats[i][0]), static_cast<unsigned long long>(wake_stats[i][1]),
                                 static_cast<unsigned long long>(wake_stats[i][2]));
        });
        return true;
    }();
    (void)wake_report;
    const std::uint32_t wake_pc = (g_vu0_park.pc & 4095u) >> 3;
    if (!g_vu0_park.proven) ++wake_stats[wake_pc][0];
    if (park_compiled && g_vu0_park.proven) {
        // Which compiled function has this wait head: the parked program's own, else any compiled program whose code reaches it (the same
        // VU0 code memory, so the same instructions; lookup_vu0 checks each against memory). Deadlocked parks in program 0x0C88, which
        // is not compiled: it returns ("jr vi15") into the main program 0x0000's wait loop. The answer is kept per head (0xFFFF: none).
        static std::uint16_t head_entry[512];
        static bool head_init = false;
        if (!head_init) { std::fill(std::begin(head_entry), std::end(head_entry), static_cast<std::uint16_t>(0xFFFEu)); head_init = true; }
        const std::uint32_t head = g_vu0_park.pc & 4095u;
        const auto try_entry = [&](std::uint32_t entry) {
            const ProgramFn fn = lookup_vu0(entry);
            if (!fn) return false;
            g_vu0_resume = head;
            g_vu0_resume_was_refused = false;
            g_vu0_park.on = false;   // a refused resume changes nothing else (the function returns at once)
            const std::uint32_t parked_entry = g_vu0_park.entry;
            g_vu0_running_entry = parked_entry;
            g_vu0_running_key = g_vu0_entries[(parked_entry & 4095u) >> 3].key;
            fn(r, g_vu0_mem);
            g_vu0_resume = 0xFFFFFFFFu;
            if (!g_vu0_resume_was_refused) return true;
            g_vu0_park.on = true;
            return false;
        };
        std::uint16_t &known = head_entry[head >> 3];
        if (known != 0xFFFFu && known != 0xFFFEu) done = try_entry(known);
        if (!done && known != 0xFFFFu) {
            if (try_entry(g_vu0_park.entry)) { done = true; known = static_cast<std::uint16_t>(g_vu0_park.entry & 4095u); }
            for (std::uint32_t e = 0; !done && e < 4096u; e += 8)
                if (e != (g_vu0_park.entry & 4095u) && g_vu0_entries[e >> 3].function && try_entry(e)) { done = true; known = static_cast<std::uint16_t>(e); }
            if (!done) known = 0xFFFFu;
        }
    }
    if (g_vu0_park.proven || done) ++wake_stats[wake_pc][done ? 1 : 2];
    if (!done) run_reference(0, g_vu0_park.pc, 4096u, true);
    if (!g_vu0_park.on) return;
    before.tpc = r.tpc;  // where in its loop the slice stopped is not a change
    // Idle when the slice ended in the wait loop (64 steps that changed nothing), whatever work came before it in the slice. (ours)
    g_vu0_park.idle = g_vu0_spun;
    g_vu0_park.seen = r;
}

}

namespace ps2 {

void vcallms(Cpu &, std::uint32_t address) { vu::run(0, address); }

}

// A build with no compiled vector programs (the table is only made when there are some) still says so in the log head.
__attribute__((weak)) void register_generated_vu() { ps2::vu::register_programs(nullptr, 0); }

namespace ps2::vu {

// PS2_DUMP_VU1AT (see the GS draw trace): the vector registers and the 16 KiB of data memory of unit 1, as text, at one primitive.
void trace_dump(const char *path) {
    std::FILE *f = std::fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < 32; ++i) {
        float v[4];
        std::memcpy(v, &g_vu1.vf[i], 16);
        std::fprintf(f, "vf%02d %g %g %g %g\n", i, v[0], v[1], v[2], v[3]);
    }
    for (int qw = 0; qw < 1024; ++qw) {
        float v[4];
        std::uint32_t w[4];
        std::memcpy(v, g_vu1_mem + qw * 16, 16);
        std::memcpy(w, g_vu1_mem + qw * 16, 16);
        std::fprintf(f, "m%03X %08X %08X %08X %08X | %g %g %g %g\n", qw, w[0], w[1], w[2], w[3], v[0], v[1], v[2], v[3]);
    }
    std::fclose(f);
}

void state(ps2::state::Stream &s) {
    s.tag("vu");
    s.pod(g_vu1);
    s.pod(g_top);
    s.pod(g_itop);
    s.bytes(g_vu0_code, sizeof g_vu0_code);
    s.bytes(g_vu0_mem, sizeof g_vu0_mem);
    s.bytes(g_vu1_code, sizeof g_vu1_code);
    s.bytes(g_vu1_mem, sizeof g_vu1_mem);
    // (ours, 2026-11-30) a parked VU0 program (see Vu0Park) is part of the machine: without it a loaded state's EE polls forever
    s.tag("vu0park");
    s.pod(g_vu0_park.on);
    s.pod(g_vu0_park.ending);
    s.pod(g_vu0_park.pc);
    s.pod(g_vu0_park.npc);
    if (s.loading()) g_vu0_park.idle = false;
    if (s.loading()) {
        code_changed(0);
        code_changed(1);
    }
}

}
