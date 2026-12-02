// (ours, 2026-11-30 overnight) vx_add / vx_sub / vx_mul / vx_madd / vx_msub (vu_ops.hpp) against the scalar fp:: functions they stand in
// for, bit for bit: every exponent pair with chosen mantissas and signs, then random pairs (uniform bits, and exponents close together,
// where the guard bit and cancellation matter), on all threads. Any difference is printed and fails the check.
// Build: clang++ -std=c++20 -O2 -mavx2 -ffp-contract=off -I runtime/include tests/vu_exact_check.cpp -o vu_exact_check.exe
#include "ps2/vu_ops.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

using namespace ps2;
using namespace ps2::vuops;

static std::atomic<unsigned long long> g_bad{0}, g_done{0};
static std::atomic<int> g_printed{0};

static void report(const char *op, std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t want, std::uint32_t got) {
    ++g_bad;
    if (g_printed++ < 20) std::printf("DIFF %s a=%08X b=%08X c=%08X want %08X got %08X\n", op, a, b, c, want, got);
}

static void check4(const v4u &a, const v4u &b, const v4u &c) {
    v4u m, s, d, ma, ms;
    {
        exact::RzScope rz;  // as every compiled VU0 function does (the fp:: reference is integer-only, so it doesn't care)
        m = vx_mul(a, b), s = vx_add(a, b), d = vx_sub(a, b), ma = vx_madd(c, a, b), ms = vx_msub(c, a, b);
    }
    for (int i = 0; i < 4; ++i) {
        const std::uint32_t x = a[i], y = b[i], z = c[i];
        std::uint32_t w;
        if ((w = fp::mul(x, y)) != m[i]) report("mul", x, y, 0, w, m[i]);
        if ((w = fp::add(x, y)) != s[i]) report("add", x, y, 0, w, s[i]);
        if ((w = fp::sub(x, y)) != d[i]) report("sub", x, y, 0, w, d[i]);
        if ((w = fp::add(z, fp::mul(x, y))) != ma[i]) report("madd", x, y, z, w, ma[i]);
        if ((w = fp::sub(z, fp::mul(x, y))) != ms[i]) report("msub", x, y, z, w, ms[i]);
    }
    g_done += 4;
}

struct Rng {
    std::uint64_t s;
    std::uint32_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<std::uint32_t>(s >> 11);
    }
};

int main(int argc, char **argv) {
    const unsigned long long per_thread = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 50000000ull;
    // 1. every exponent pair, chosen mantissas and signs
    const std::uint32_t mants[] = {0u, 1u, 0x7FFFFFu, 0x400000u, 0x3FFFFFu, 0x000001u, 0x555555u, 0x2AAAAAu, 0x7FFFFEu, 0x123456u};
    for (std::uint32_t ea = 0; ea < 256; ++ea)
        for (std::uint32_t eb = 0; eb < 256; ++eb)
            for (std::uint32_t ma : mants)
                for (std::uint32_t mb : mants) {
                    v4u a, b, c;
                    for (int s = 0; s < 4; ++s) {
                        a[s] = (s & 1 ? 0x80000000u : 0u) | ea << 23 | ma;
                        b[s] = (s & 2 ? 0x80000000u : 0u) | eb << 23 | mb;
                        c[s] = (s & 1 ? 0u : 0x80000000u) | ((ea + eb) / 2) << 23 | (ma ^ mb);
                    }
                    check4(a, b, c);
                }
    std::printf("exponent pairs: %llu lanes, %llu differences\n", static_cast<unsigned long long>(g_done), static_cast<unsigned long long>(g_bad));
    // 2. random pairs on every thread
    const unsigned n = std::max(1u, std::thread::hardware_concurrency() - 2);
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < n; ++t)
        pool.emplace_back([t, per_thread] {
            Rng r{0x9E3779B97F4A7C15ull * (t + 1)};
            for (unsigned long long k = 0; k < per_thread; k += 4) {
                v4u a, b, c;
                for (int i = 0; i < 4; ++i) {
                    a[i] = r.next();
                    const unsigned mode = r.next() & 3u;
                    if (mode == 0) {
                        b[i] = r.next();
                        c[i] = r.next();
                    } else {
                        // exponents close together (and products near acc): guard bit, cancellation, carries
                        const int ea = static_cast<int>((a[i] >> 23) & 0xFFu);
                        const int eb = std::clamp(ea + static_cast<int>(r.next() % 61u) - 30, 0, 255);
                        b[i] = (r.next() & 0x80000000u) | static_cast<std::uint32_t>(eb) << 23 | (r.next() & 0x7FFFFFu);
                        const int ep = std::clamp(ea + eb - 127 + static_cast<int>(r.next() % 7u) - 3, 0, 255);
                        c[i] = (r.next() & 0x80000000u) | static_cast<std::uint32_t>(ep) << 23 | (r.next() & 0x7FFFFFu);
                        if (mode == 3) b[i] = (a[i] ^ 0x80000000u) ^ (r.next() & 0xFFu);  // near-total cancellation
                    }
                }
                check4(a, b, c);
            }
        });
    for (auto &th : pool) th.join();
    std::printf("total: %llu lanes checked (5 operations each), %llu differences\n", static_cast<unsigned long long>(g_done),
                static_cast<unsigned long long>(g_bad));
    return g_bad ? 1 : 0;
}
