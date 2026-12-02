// (ours, 2026-11-30 overnight) every MMI lane operation (mmi.hpp) against its per-lane reference (name##_ref), bit for bit: random
// registers mixed with edge lanes (0, 1, -1, the signed limits per lane width, 0x80/0x7F bytes), also with the destination the same
// register as an operand. Any difference is printed and fails.
// Build: clang++ -std=c++20 -O2 -mavx2 -static -I runtime/include tests/mmi_lanes_check.cpp -o mmi_lanes_check.exe
#include "ps2/mmi.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace ps2;

static std::uint64_t g_s = 0x123456789ABCDEFull;
static std::uint64_t rnd() {
    g_s ^= g_s << 13;
    g_s ^= g_s >> 7;
    g_s ^= g_s << 17;
    return g_s;
}
static const std::uint32_t kEdge[] = {0u, 1u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x80000000u, 0x7FFF7FFFu, 0x80008000u, 0xFFFF0000u,
                                      0x0000FFFFu, 0x7F7F7F7Fu, 0x80808080u, 0x01010101u, 0xFEFEFEFEu, 0x00FF00FFu, 0xFF00FF00u};
static Reg128 make() {
    Reg128 r;
    for (int i = 0; i < 4; ++i) {
        const std::uint64_t x = rnd();
        r.w[i] = (x & 3) == 0 ? kEdge[(x >> 8) % (sizeof kEdge / sizeof *kEdge)] : static_cast<std::uint32_t>(x >> 32);
    }
    if ((rnd() & 7) == 0) {  // small values: the saturation and compare edges between neighbours
        for (int i = 0; i < 16; ++i) r.b[i] = static_cast<std::uint8_t>(rnd() % 5u + 0x7Du);
    }
    return r;
}

static int g_bad = 0;
#define CHECK(name)                                                                                                         \
    for (int n = 0; n < 2000000; ++n) {                                                                                   \
        const Reg128 s = make(), t = make();                                                                              \
        Reg128 a, b;                                                                                                       \
        mmi::name(a, s, t);                                                                                               \
        mmi::name##_ref(b, s, t);                                                                                         \
        Reg128 as = s, bs = s;                                                                                             \
        mmi::name(as, as, t);                                                                                              \
        mmi::name##_ref(bs, bs, t);                                                                                        \
        if (std::memcmp(&a, &b, 16) || std::memcmp(&as, &bs, 16)) {                                                       \
            if (g_bad++ < 20)                                                                                              \
                std::printf("DIFF %s s=%016llX%016llX t=%016llX%016llX\n", #name, (unsigned long long)s.d[1], (unsigned long long)s.d[0], \
                            (unsigned long long)t.d[1], (unsigned long long)t.d[0]);                                       \
            break;                                                                                                         \
        }                                                                                                                  \
    }

int main() {
    CHECK(paddw) CHECK(psubw) CHECK(paddh) CHECK(psubh) CHECK(paddb) CHECK(psubb) CHECK(paddsw) CHECK(psubsw)
    CHECK(paddsh) CHECK(psubsh) CHECK(paddsb) CHECK(psubsb) CHECK(padduw) CHECK(psubuw) CHECK(padduh) CHECK(psubuh)
    CHECK(paddub) CHECK(psubub) CHECK(pcgtw) CHECK(pcgth) CHECK(pcgtb) CHECK(pceqw) CHECK(pceqh) CHECK(pceqb)
    CHECK(pmaxw) CHECK(pminw) CHECK(pmaxh) CHECK(pminh) CHECK(padsbh) CHECK(pand) CHECK(por) CHECK(pxor) CHECK(pnor)
    CHECK(pextlw) CHECK(pextuw) CHECK(pextlh) CHECK(pextuh) CHECK(pextlb) CHECK(pextub) CHECK(ppacw) CHECK(ppach)
    CHECK(ppacb) CHECK(pinth) CHECK(pinteh) CHECK(pcpyld) CHECK(pcpyud)
    std::printf("46 operations x 2,000,000 register pairs (and in place): %d differing operations\n", g_bad);
    return g_bad ? 1 : 0;
}
