// (ours, 2026-11-30) REIGNITED 3D, STEP 1: capture the 3D scene the game draws, for real lighting (ratchet\REIGNITED.md "REAL 3D
// LIGHTING: THE PLAN"). Dustin's verdict on the screen-space v1/v2 ("it just screams small visual texture upscale, not remaster") is
// why: light must be computed on 3D surfaces, not on the finished 2D picture.
//
// What this file does today: with PS2_R3D_DUMP=<frame>[,<count>] set, it records every primitive the GS draws in that frame (and the
// <count>-1 frames after it) with its vertices as the GS got them (screen x/y in 12.4 fixed point with the context's XYOFFSET still on,
// z, colour, and for perspective-textured shapes Q = 1/w, S = u/w, T = v/w) plus the registers that say how it is drawn, into
// PS2_R3D_DIR (default "r3d") as r3d-<frame>.bin. An offline tool (ratchet\tools\R3dScene.java) lifts the triangles back to view space
// (w = 1/Q) and draws depth and normals, the proof that the GS stream holds the real 3D scene.
// Without PS2_R3D_DUMP nothing is hooked: the observer pointer stays as it was, the game draws exactly as before.
#include <cstring>
#include "../../runtime/src/gs/gs.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

struct Rec {  // one primitive: header then `count` vertices, written as is (little endian, packed by hand below)
    std::uint32_t prim;       // PRIM (or PRMODE when PRMODECONT says so): type, IIP, TME, FGE, ABE, AA1, FST, CTXT, FIX
    std::uint32_t count;
    std::uint64_t tex0, frame, zbuf, test, alpha, xyoffset, clamp, tex1;
};

std::vector<unsigned char> g_buf;
std::uint64_t g_first = 0, g_last = 0, g_cur = 0;
bool g_on = false, g_open = false;
std::string g_dir = "r3d";
std::uint64_t g_prims = 0;
const ps2::gs::DrawTap *g_prev = nullptr;

template <class T> void put(const T &v) {
    const auto *p = reinterpret_cast<const unsigned char *>(&v);
    g_buf.insert(g_buf.end(), p, p + sizeof(T));
}

void on_draw(const ps2::gs::State &s, const ps2::gs::Vertex *v, int count) {
    if (g_prev && g_prev->draw) g_prev->draw(s, v, count);
    if (!g_open) return;
    const std::uint32_t prim = static_cast<std::uint32_t>((s.prmodecont & 1) ? s.prim : ((s.prim & 7) | (s.prmode & ~7ull)));
    const int ctx = (prim >> 9) & 1;
    const ps2::gs::Context &c = s.ctx[ctx];
    put(static_cast<std::uint32_t>(0x50524D31u));  // "1MRP": a record starts (lets the reader check its step)
    put(prim);
    put(static_cast<std::uint32_t>(count));
    put(c.tex0); put(c.frame); put(c.zbuf); put(c.test); put(c.alpha); put(c.xyoffset); put(c.clamp); put(c.tex1);
    for (int i = 0; i < count; ++i) {
        const ps2::gs::Vertex &x = v[i];
        put(x.x); put(x.y); put(x.z);
        put(x.r); put(x.g); put(x.b); put(x.a);
        put(x.q); put(x.s); put(x.t);
        put(x.u); put(x.v);
    }
    ++g_prims;
}

void close_frame() {
    if (!g_open) return;
    const std::string path = g_dir + "/r3d-" + std::to_string(g_cur) + ".bin";
    if (FILE *f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(g_buf.data(), 1, g_buf.size(), f);
        std::fclose(f);
        std::fprintf(stderr, "[r3d] frame %llu: %llu primitives, %zu bytes -> %s\n", static_cast<unsigned long long>(g_cur),
                     static_cast<unsigned long long>(g_prims), g_buf.size(), path.c_str());
    } else {
        std::fprintf(stderr, "[r3d] cannot write %s\n", path.c_str());
    }
    g_buf.clear();
    g_prims = 0;
    g_open = false;
}

void on_frame(std::uint64_t frame) {
    if (g_prev && g_prev->frame) g_prev->frame(frame);
    close_frame();
    if (frame >= g_first && frame < g_last) {
        g_cur = frame;
        g_open = true;
        g_buf.reserve(8u << 20);
    }
    if (frame >= g_last && g_on) {
        g_on = false;
        std::fprintf(stderr, "[r3d] capture finished\n");
    }
}

const ps2::gs::DrawTap g_tap{on_draw, on_frame};

struct Start {
    Start() {
        const char *e = std::getenv("PS2_R3D_DUMP");
        if (!e || !*e) return;
        g_first = std::strtoull(e, nullptr, 10);
        std::uint64_t n = 1;
        if (const char *comma = std::strchr(e, ',')) n = std::strtoull(comma + 1, nullptr, 10);
        g_last = g_first + (n ? n : 1);
        if (const char *d = std::getenv("PS2_R3D_DIR"); d && *d) g_dir = d;
        g_on = true;
        g_prev = ps2::gs::g_draw_tap;
        ps2::gs::g_draw_tap = &g_tap;
        std::fprintf(stderr, "[r3d] capturing frames %llu to %llu into %s\n", static_cast<unsigned long long>(g_first),
                     static_cast<unsigned long long>(g_last - 1), g_dir.c_str());
    }
} g_start;

}  // namespace
