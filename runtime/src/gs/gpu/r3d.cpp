// (ours, 2026-11-30 night) REIGNITED 3D: see r3d.hpp. The numbers below and where they come from:
//   focal: THE GAME'S OWN since 2026-12-01 (Reignited visuals session). Deadlocked keeps its camera's world->screen matrix at EE
//     0x223530 (found by its shape in two Dreadzone RAM dumps, D:\ratchet-port\find-projection2.cs: a w row along the camera's forward
//     axis, x and y rows = focal * right/up + 2048 * forward). read_camera() takes it apart every frame: fx 412.9, fy 432.9 (the
//     pixels are NOT square, which the single 440 px guess before could never fit: floors shaded in triangle patches), centre
//     (2048, 2048) in GS coordinates = (256, 224) of the 512 x 416 draw area, not the scissor's (256, 208). Until a frame gives a
//     matrix of that shape (another game, a level that keeps it elsewhere): 440 px and the scissor centre. PS2_R3D_FOCAL forces one value.
//   far 131072: above the largest w seen in Dreadzone Station (86,816 at frame 10300), so no 3D shape is cut.
//   up: measured from the frame's own triangles (the area-weighted normal of the surfaces facing most upward), smoothed over frames.
#include "r3d.hpp"

#include "ps2/memory.hpp"
#include "ps2/pace.hpp"
#include "ps2/system.hpp"
#include "ps2/os.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern const char kR3dShader[];

namespace ps2::gs::gpu::r3d {

bool g_on = false;

namespace {

struct Vtx {
    float x, y, w, pad;
    float nx, ny, nz, pad2;
};
static_assert(sizeof(Vtx) == 32);

struct Rec {
    std::uint32_t w, h, nw, nh;
    std::uint32_t scale, field, split, flags;
    float focal, far_, strength, spill;
    float up[4];
    float key[4];
    std::uint32_t tiles_x, tiles_y, view;
    float fy;  // the focal length down (the game's pixels are not square: fx 412.9, fy 432.9 in Dreadzone; `focal` above is fx)
    float area[4];  // draw-to-picture scale x, y and the draw's own centre x, y (the 3D's own buffer and scissor)
    std::uint32_t rw, rh, rt, nodes;  // RAY TRACING (2026-12-01): its own grid (the game's resolution), on/off, BVH node count
    float v3[4];   // v3 look: exposure (linear gain so the picture keeps the original's overall brightness), unused x3
    float rtk[4];  // sun shadow strength, reflection strength, light-shadow rays per pixel, unused
};
static_assert(sizeof(Rec) == 160);

constexpr std::uint32_t kTilesX = 8, kTilesY = 6;

bool g_inited = false, g_shots = false, g_failed = false;
float g_focal = 440.0f, g_strength = 1.0f, g_spill = 2.2f, g_split = 0.0f;  // spill 2.2: the v2 look he approved
bool g_focal_forced = false;
// ray tracing (2026-12-01): on with r3d unless PS2_R3D_RT=0; its grid is the game's own resolution times PS2_R3D_RT_SCALE (1)
bool g_rt = true;
bool g_v3 = false;  // the v3 look (texture-colour base): the RAY TRACING row's V3, or PS2_R3D_V3=1
float g_gi = 0.0f;  // light bounce (GI) strength: 0 = off (the approved v2 stays as it was); PS2_R3D_GI=<strength> for tests until it has a row
float g_v3_exposure = 2.1f;  // v3's gain: the whole picture at the original's brightness (luma 71.4 vs 71.8; at 1.0 it was 51.5, at 1.6 63.4; cmp/v3exp). PS2_R3D_V3_EXPOSURE
float g_rt_sun = 1.0f, g_rt_refl = 2.5f;  // reflections x2.5: the v2 look he approved
float g_rt_reach = 5000.0f;  // how far a sun shadow ray looks (view units; Dreadzone's floor near Ratchet is at w ~400-2000). PS2_R3D_RT_REACH
std::uint32_t g_rt_scale = 1;
// the game's camera (read_camera): focal across and down, and its screen centre in GS coordinates (-1 = not read yet)
float g_fx = 440.0f, g_fy = 440.0f, g_pcx = -1.0f, g_pcy = -1.0f;
// the camera's rotation (world -> view rows: right, down, forward), so the sun can stand still in the world while the camera turns
float g_rot[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
bool g_rot_ok = false;
// the sun in the WORLD (Ratchet games: z is up): from above, leaning so shadows run across the floor where the camera sees them.
// PS2_R3D_SUN=x,y,z overrides (the direction the light travels)
float g_sun_world[3] = {1.5f, 0.9f, -1.0f};  // (2026-12-01: the v2 look he approved, raytracing-v2-labelled.png)

// WHERE EACH GAME KEEPS ITS CAMERA (2026-12-01: one renderer for every port, his "put Deadlocked ray tracing into FFX as well and
// other games"). Found by SHAPE in RAM dumps (D:\ratchet-port\find-projection2.cs), checked in 2+ states each. Either one combined
// world->screen matrix, or a projection (view->screen) and a world->view matrix kept apart (then world->screen = P * V). All are 4
// float columns of (x, y, z, w). up_known: the world's up axis is z (Ratchet games), so the sun can be fixed in the world; else the
// sun follows the measured up (the floors' normals) in view space.
struct CameraSource {
    const char *serial;
    std::uint32_t combined, proj, view;
    int up;  // the world's up axis: 3 = +z (Ratchet games), -2 = -y (FFX), 0 = not known (the sun then follows the measured up)
};
constexpr CameraSource kCameras[] = {
    {"SCUS-97465", 0x223530, 0, 0, 3},           // Ratchet: Deadlocked (USA): fx 412.89, fy 432.86, centre 2048 (Reignited visuals session)
    {"SLUS-20312", 0, 0x3112A0, 0x3112E0, -2},  // Final Fantasy X (USA), up -y (V maps world Y to view (0, +0.7..1, ..) in 3 scenes, screen y down): P at 0x3112A0, V at 0x3112E0 (FFX session, ffx-ps2\LEARNED.md
                                                  // "FFX'S CAMERA, FOUND": 3 states, fy/fx = 7/6 always, focal per scene)
};
const CameraSource *g_cam_src = nullptr;
// depth from the GS Z (2026-12-01, FFX): games that draw 3D with pixel texture coordinates (FST: FFX's whole field and its characters, the
// FFX session's first r3d run) give no Q = 1/w, but their projection says how Z was made: Z = zA + zB / w (FFX: -254.89 + 16770254 / w,
// P's z row), so w = zB / (Z - zA). Known only for cameras kept as a separate projection.
float g_zA = 0.0f, g_zB = 0.0f;
bool g_zmap = false;
bool g_cam_looked = false;

void read_camera() {
    if (!g_cam_looked) {
        g_cam_looked = true;
        const std::string serial = ps2::pace::serial_of(ps2::g_options.program_path);
        for (const CameraSource &s : kCameras)
            if (serial == s.serial) g_cam_src = &s;
        std::fprintf(stderr, "[r3d] game %s: %s\n", serial.empty() ? "(no serial)" : serial.c_str(),
                     g_cam_src ? "its camera is read from RAM" : "no camera known: the light uses a 440 px stand-in focal");
    }
    if (!g_cam_src) return;
    float m[16];
    if (g_cam_src->combined) {
        std::memcpy(m, ps2::g_ram + g_cam_src->combined, sizeof m);
    } else {
        float P[16], V[16];
        std::memcpy(P, ps2::g_ram + g_cam_src->proj, sizeof P);
        std::memcpy(V, ps2::g_ram + g_cam_src->view, sizeof V);
        // P's z row: column 2 (view z) and column 3 (1); usable when P's w = view z (column 2 w = 1, column 3 w = 0)
        if (std::fabs(P[2 * 4 + 3] - 1.0f) < 1e-4f && std::fabs(P[3 * 4 + 3]) < 1e-4f && P[3 * 4 + 2] != 0.0f)
            g_zA = P[2 * 4 + 2], g_zB = P[3 * 4 + 2], g_zmap = true;
        for (int col = 0; col < 4; ++col)  // column col of P * V = P * (column col of V); columns are 4 floats in a row
            for (int r = 0; r < 4; ++r) {
                double s = 0.0;
                for (int k = 0; k < 4; ++k) s += double(P[k * 4 + r]) * V[col * 4 + k];
                m[col * 4 + r] = static_cast<float>(s);
            }
    }
    // rows: x = (m0, m4, m8), y = (m1, m5, m9), w = (m3, m7, m11)
    const float rx[3] = {m[0], m[4], m[8]}, ry[3] = {m[1], m[5], m[9]}, rw[3] = {m[3], m[7], m[11]};
    const double ww = double(rw[0]) * rw[0] + double(rw[1]) * rw[1] + double(rw[2]) * rw[2];
    if (!(ww > 1e-12) || !(ww < 1e12)) return;
    const double dx = (double(rx[0]) * rw[0] + double(rx[1]) * rw[1] + double(rx[2]) * rw[2]) / ww;
    const double dy = (double(ry[0]) * rw[0] + double(ry[1]) * rw[1] + double(ry[2]) * rw[2]) / ww;
    double ux[3], uy[3];
    for (int k = 0; k < 3; ++k) ux[k] = rx[k] - dx * rw[k], uy[k] = ry[k] - dy * rw[k];
    const double lx = std::sqrt(ux[0] * ux[0] + ux[1] * ux[1] + ux[2] * ux[2]), ly = std::sqrt(uy[0] * uy[0] + uy[1] * uy[1] + uy[2] * uy[2]);
    const double fx = lx / std::sqrt(ww), fy = ly / std::sqrt(ww);
    const double cosxy = (ux[0] * uy[0] + ux[1] * uy[1] + ux[2] * uy[2]) / std::max(lx * ly, 1e-30);
    // the shape of a camera: right angles, a believable lens, the centre near the GS's 2048 (anything else: keep the last good one)
    if (!(fx > 50 && fx < 5000 && fy > 50 && fy < 5000) || std::fabs(cosxy) > 0.01 || std::fabs(dx - 2048) > 600 || std::fabs(dy - 2048) > 600) return;
    static bool told = false;
    if (!told || std::fabs(fx - g_fx) > 0.01 * g_fx) {
        told = true;
        std::fprintf(stderr, "[r3d] the game's camera: fx %.2f, fy %.2f, centre %.1f, %.1f (GS)\n", fx, fy, dx, dy);
    }
    g_fx = static_cast<float>(fx), g_fy = static_cast<float>(fy), g_pcx = static_cast<float>(dx), g_pcy = static_cast<float>(dy);
    const double wl = std::sqrt(ww);
    for (int k = 0; k < 3; ++k)
        g_rot[0][k] = static_cast<float>(ux[k] / lx), g_rot[1][k] = static_cast<float>(uy[k] / ly), g_rot[2][k] = static_cast<float>(rw[k] / wl);
    g_rot_ok = g_cam_src->up != 0;  // the world-fixed sun needs the world's up axis
}
std::uint32_t g_view = 0;

// this frame's triangles, by the frame buffer they were drawn into
struct Bucket {
    std::uint32_t fbp = 0xFFFFFFFFu;
    std::uint64_t gen = 0;  // the frame (vblank count) its shapes belong to
    // the 3D's own drawing area from its scissor: Dreadzone draws its 3D at 512 x 416 in a buffer of its own and stretches it to the shown
    // 512 x 448 (reignited.wgsl depth_main notes the same); the first build mapped 1:1 around (320, 224) and its light sat ~8% off the
    // picture (the fringe around Ratchet, cmp/crop17-19, 23:20-23:48), its normals bent by the wrong centre
    float cx = 320.0f, cy = 224.0f, dw = 640.0f, dh = 448.0f;
    std::vector<Vtx> v, f;  // f: flat 2D shapes (the mask)
    double up[3] = {0, 0, 0};
};
Bucket g_b[2];
int g_b_next = 0;
// vblanks seen (gs.hpp DrawTap frame): headless picture runs display only every Nth frame, and the buckets then piled up 20 frames of a
// turning camera into one picture (22:24: 1,143,327 triangles in one picture); each frame now starts its buckets empty
std::uint64_t g_gen = 0;
const ps2::gs::DrawTap *g_prev_tap = nullptr;
void tap_draw(const ps2::gs::State &s, const ps2::gs::Vertex *v, int n) { if (g_prev_tap && g_prev_tap->draw) g_prev_tap->draw(s, v, n); }
void tap_frame(std::uint64_t f) {
    ++g_gen;
    if (g_on && !g_focal_forced) read_camera();
    if (g_prev_tap && g_prev_tap->frame) g_prev_tap->frame(f);
}
const ps2::gs::DrawTap g_tap{tap_draw, tap_frame};

struct Pending {
    bool on = false;
    std::uint32_t scratch_at = 0, scale = 1, nw = 0, nh = 0;
    std::vector<Vtx> v, f;
    float cx = 320.0f, cy = 224.0f, dw = 640.0f, dh = 448.0f;
} g_p;
float g_up[3] = {0.0f, -1.0f, 0.0f};

struct Gpu {
    WGPUDevice device = nullptr;
    WGPURenderPipeline gpipe = nullptr, fpipe = nullptr;  // fpipe: the flat 2D mask, drawn last over everything
    WGPUComputePipeline pick = nullptr, lightp = nullptr;
    WGPUBindGroupLayout clayout = nullptr, glayout = nullptr;
    WGPUBuffer uniforms = nullptr, verts = nullptr, src = nullptr, lights = nullptr;
    std::uint64_t verts_bytes = 0, src_bytes = 0;
    WGPUTexture gbuf = nullptr, depth = nullptr, bake = nullptr;  // bake: the light the PS2 baked into the corners (vertex colour / 128)
    WGPUTextureView gbuf_view = nullptr, depth_view = nullptr, bake_view = nullptr;
    std::uint32_t tw = 0, th = 0;
    // ray tracing (2026-12-01): the frame's triangles in view space and their BVH (bvh_build), the traced results on the game's grid
    WGPUComputePipeline rtp = nullptr;
    WGPUBuffer tris = nullptr, nodes = nullptr, rt = nullptr;
    std::uint64_t tris_bytes = 0, nodes_bytes = 0, rt_bytes = 0;
} g;

// ---- RAY TRACING: a BVH over the frame's real 3D triangles (his ask 2026-12-01: "ray tracing very noticeable ... a true Reignited") ----
// The engine's hardware ray queries are not reachable from the wgpu-native C library in our tree (it names the feature, but has no
// call to build an acceleration structure), so the rays are traced by our own compute shader through a BVH built here each frame:
// a linear BVH (Karras 2012 idea: triangles sorted by the Morton code of their centre, the tree split where the codes' top bit changes),
// leaves of up to 4 triangles, ~58,000 triangles in a Dreadzone picture. Positions are view space, from the game's own camera.
struct Node {
    float mn[3];
    std::uint32_t a;  // inner: first child (the second is a + 1); leaf: first triangle
    float mx[3];
    std::uint32_t b;  // 0x80000000 | count for a leaf, 0 for an inner node
};
static_assert(sizeof(Node) == 32);
struct Tri {
    float p[3][4];  // three corners, view space (w unused)
};
static_assert(sizeof(Tri) == 48);

std::uint32_t expand_bits(std::uint32_t v) {
    v = (v * 0x00010001u) & 0xFF0000FFu;
    v = (v * 0x00000101u) & 0x0F00F00Fu;
    v = (v * 0x00000011u) & 0xC30C30C3u;
    v = (v * 0x00000005u) & 0x49249249u;
    return v;
}

struct Bvh {
    std::vector<Tri> tris;
    std::vector<Node> nodes;
    std::vector<std::uint64_t> keys;  // Morton code << 32 | triangle
    std::vector<Tri> in;
};
Bvh g_bvh;

void bounds(const Tri *t, std::size_t n, float *mn, float *mx) {
    for (int k = 0; k < 3; ++k) mn[k] = 1e30f, mx[k] = -1e30f;
    for (std::size_t i = 0; i < n; ++i)
        for (int c = 0; c < 3; ++c)
            for (int k = 0; k < 3; ++k) mn[k] = std::min(mn[k], t[i].p[c][k]), mx[k] = std::max(mx[k], t[i].p[c][k]);
}

// builds node `at` over sorted triangles [lo, hi)
void bvh_node(std::uint32_t at, std::uint32_t lo, std::uint32_t hi) {
    Node &nd = g_bvh.nodes[at];
    bounds(g_bvh.tris.data() + lo, hi - lo, nd.mn, nd.mx);
    if (hi - lo <= 4) {
        nd.a = lo, nd.b = 0x80000000u | (hi - lo);
        return;
    }
    // split where the highest differing Morton bit changes (equal codes: the middle)
    const std::uint32_t ka = static_cast<std::uint32_t>(g_bvh.keys[lo] >> 32), kb = static_cast<std::uint32_t>(g_bvh.keys[hi - 1] >> 32);
    std::uint32_t mid = lo + (hi - lo) / 2;
    if (ka != kb) {
        const int bit = 31 - __builtin_clz(ka ^ kb);
        std::uint32_t l = lo, r = hi - 1;  // the first index whose code has `bit` set
        while (l < r) {
            const std::uint32_t m = (l + r) / 2;
            if ((static_cast<std::uint32_t>(g_bvh.keys[m] >> 32) >> bit) & 1u) r = m;
            else l = m + 1;
        }
        if (l > lo && l < hi) mid = l;
    }
    const std::uint32_t first = static_cast<std::uint32_t>(g_bvh.nodes.size());
    g_bvh.nodes.resize(first + 2);
    g_bvh.nodes[at].a = first, g_bvh.nodes[at].b = 0;  // (re-indexed: the resize may have moved nd)
    bvh_node(first, lo, mid);
    bvh_node(first + 1, mid, hi);
}

// view-space triangles from the frame's G-buffer triangles (the same lift as note()), then the tree
void bvh_build(const std::vector<Vtx> &v, float cx, float cy) {
    const std::size_t n = v.size() / 3;
    g_bvh.in.resize(n);
    for (std::size_t i = 0; i < n; ++i)
        for (int c = 0; c < 3; ++c) {
            const Vtx &s = v[i * 3 + c];
            g_bvh.in[i].p[c][0] = (s.x - cx) * s.w / g_fx, g_bvh.in[i].p[c][1] = (s.y - cy) * s.w / g_fy, g_bvh.in[i].p[c][2] = s.w,
            g_bvh.in[i].p[c][3] = 0.0f;
        }
    // Morton codes of the centres in the scene's bounds; depth on a log scale (Dreadzone's w runs 41 .. 86,816: a linear grid put
    // every near triangle into one cell)
    float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
    std::vector<float> ctr(n * 3);
    for (std::size_t i = 0; i < n; ++i) {
        const Tri &t = g_bvh.in[i];
        const float c[3] = {(t.p[0][0] + t.p[1][0] + t.p[2][0]) / 3.0f, (t.p[0][1] + t.p[1][1] + t.p[2][1]) / 3.0f,
                            std::log(std::max((t.p[0][2] + t.p[1][2] + t.p[2][2]) / 3.0f, 1.0f))};
        for (int k = 0; k < 3; ++k) ctr[i * 3 + k] = c[k], mn[k] = std::min(mn[k], c[k]), mx[k] = std::max(mx[k], c[k]);
    }
    g_bvh.keys.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        std::uint32_t q[3];
        for (int k = 0; k < 3; ++k) {
            const float span = mx[k] - mn[k];
            const float u = span > 0.0f ? (ctr[i * 3 + k] - mn[k]) / span : 0.5f;
            q[k] = static_cast<std::uint32_t>(std::clamp(u * 1023.0f, 0.0f, 1023.0f));
        }
        const std::uint32_t code = (expand_bits(q[0]) << 2) | (expand_bits(q[1]) << 1) | expand_bits(q[2]);
        g_bvh.keys[i] = (static_cast<std::uint64_t>(code) << 32) | i;
    }
    std::sort(g_bvh.keys.begin(), g_bvh.keys.end());
    g_bvh.tris.resize(n);
    for (std::size_t i = 0; i < n; ++i) g_bvh.tris[i] = g_bvh.in[static_cast<std::uint32_t>(g_bvh.keys[i])];
    g_bvh.nodes.clear();
    g_bvh.nodes.reserve(n);
    g_bvh.nodes.resize(1);
    if (n) bvh_node(0, 0, static_cast<std::uint32_t>(n));
}

WGPUStringView sv(const char *s) { return WGPUStringView{s, WGPU_STRLEN}; }

WGPUBuffer make(std::uint64_t size, WGPUBufferUsage usage) {
    WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
    d.size = std::max<std::uint64_t>((size + 15) & ~15ull, 16);
    d.usage = usage;
    return wgpuDeviceCreateBuffer(g.device, &d);
}

void init_settings() {
    g_inited = true;
    const std::string on = os::env("PS2_R3D");
    g_on = !on.empty() && on != "0";
    g_shots = os::env("PS2_R3D_SHOTS") == "1";
    if (const std::string f = os::env("PS2_R3D_FOCAL"); !f.empty()) {
        g_focal = g_fx = g_fy = std::strtof(f.c_str(), nullptr);
        g_focal_forced = true;
    }
    if (const std::string f = os::env("PS2_R3D_STRENGTH"); !f.empty()) g_strength = std::strtof(f.c_str(), nullptr);
    if (const std::string f = os::env("PS2_R3D_SPILL"); !f.empty()) g_spill = std::strtof(f.c_str(), nullptr);
    if (const std::string f = os::env("PS2_R3D_SPLIT"); !f.empty()) g_split = std::strtof(f.c_str(), nullptr);
    if (const std::string f = os::env("PS2_R3D_VIEW"); !f.empty()) g_view = static_cast<std::uint32_t>(std::atoi(f.c_str()));
    if (os::env("PS2_R3D_RT") == "0") g_rt = false;
    if (os::env("PS2_R3D_V3") == "1") g_v3 = true;
    if (const std::string f = os::env("PS2_R3D_V3_EXPOSURE"); !f.empty()) g_v3_exposure = std::strtof(f.c_str(), nullptr);
    if (const std::string f = os::env("PS2_R3D_GI"); !f.empty()) g_gi = std::strtof(f.c_str(), nullptr);
    if (const std::string f = os::env("PS2_R3D_SUN"); !f.empty()) std::sscanf(f.c_str(), "%f,%f,%f", &g_sun_world[0], &g_sun_world[1], &g_sun_world[2]);
    if (const std::string f = os::env("PS2_R3D_RT_REACH"); !f.empty()) g_rt_reach = std::strtof(f.c_str(), nullptr);
    if (const std::string f = os::env("PS2_R3D_RT_SUN"); !f.empty()) g_rt_sun = std::strtof(f.c_str(), nullptr);
    if (const std::string f = os::env("PS2_R3D_RT_REFL"); !f.empty()) g_rt_refl = std::strtof(f.c_str(), nullptr);
    if (const std::string f = os::env("PS2_R3D_RT_SCALE"); !f.empty()) g_rt_scale = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::atoi(f.c_str())), 1u, 4u);
    if (g_on)
        std::fprintf(stderr, "[r3d] on: focal %.0f px, strength %.2f, spill %.2f, split %.2f, view %u%s\n", g_focal, g_strength, g_spill, g_split, g_view,
                     g_shots ? ", also on pictures read back" : "");
}

bool g_tapped = false;
void tap_in() {  // the vblank count, through the draw observer chain (gore and Ring Gate chain the same way); once, never removed
    if (g_tapped) return;
    g_tapped = true;
    g_prev_tap = ps2::gs::g_draw_tap;
    ps2::gs::g_draw_tap = &g_tap;
}

struct Static {
    Static() {
        init_settings();
        if (g_on) tap_in();
    }
} g_static;

bool build() {
    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    std::string text;
    if (const std::string path = os::env("PS2_R3D_SHADER"); !path.empty()) {
        if (std::FILE *f = os::open(path.c_str(), "rb")) {
            char buf[65536];
            for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
            std::fclose(f);
        }
    }
    source.code = text.empty() ? sv(kR3dShader) : WGPUStringView{text.data(), text.size()};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g.device, &md);
    if (!module) return false;

    // compute layout: scratch, src, gbuf, lights, uniform; ray tracing: triangles, BVH nodes (read only), the traced results
    WGPUBindGroupLayoutEntry ce[9];
    for (int i = 0; i < 9; ++i) {
        ce[i] = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        ce[i].binding = static_cast<std::uint32_t>(i);
        ce[i].visibility = WGPUShaderStage_Compute;
    }
    ce[0].buffer.type = WGPUBufferBindingType_Storage;
    ce[1].buffer.type = WGPUBufferBindingType_Storage;
    ce[2].texture.sampleType = WGPUTextureSampleType_UnfilterableFloat;
    ce[2].texture.viewDimension = WGPUTextureViewDimension_2D;
    ce[3].buffer.type = WGPUBufferBindingType_Storage;
    ce[4].buffer.type = WGPUBufferBindingType_Uniform;
    ce[5].binding = 6, ce[5].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    ce[6].binding = 7, ce[6].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    ce[7].binding = 8, ce[7].buffer.type = WGPUBufferBindingType_Storage;
    ce[8].binding = 9, ce[8].texture.sampleType = WGPUTextureSampleType_Float, ce[8].texture.viewDimension = WGPUTextureViewDimension_2D;
    WGPUBindGroupLayoutDescriptor cld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    cld.entryCount = 9;
    cld.entries = ce;
    g.clayout = wgpuDeviceCreateBindGroupLayout(g.device, &cld);
    WGPUPipelineLayoutDescriptor cpl = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    cpl.bindGroupLayoutCount = 1;
    cpl.bindGroupLayouts = &g.clayout;
    WGPUPipelineLayout clay = wgpuDeviceCreatePipelineLayout(g.device, &cpl);
    WGPUComputePipelineDescriptor cd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
    cd.layout = clay;
    cd.compute.module = module;
    cd.compute.entryPoint = sv("glow_pick");
    g.pick = wgpuDeviceCreateComputePipeline(g.device, &cd);
    cd.compute.entryPoint = sv("light");
    g.lightp = wgpuDeviceCreateComputePipeline(g.device, &cd);
    cd.compute.entryPoint = sv("rt_trace");
    g.rtp = wgpuDeviceCreateComputePipeline(g.device, &cd);

    // G-buffer layout: the uniform at binding 5
    WGPUBindGroupLayoutEntry ge = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    ge.binding = 5;
    ge.visibility = WGPUShaderStage_Vertex;
    ge.buffer.type = WGPUBufferBindingType_Uniform;
    WGPUBindGroupLayoutDescriptor gld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    gld.entryCount = 1;
    gld.entries = &ge;
    g.glayout = wgpuDeviceCreateBindGroupLayout(g.device, &gld);
    WGPUPipelineLayoutDescriptor gpl = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    gpl.bindGroupLayoutCount = 1;
    gpl.bindGroupLayouts = &g.glayout;
    WGPUPipelineLayout glay = wgpuDeviceCreatePipelineLayout(g.device, &gpl);

    WGPUVertexAttribute at[2] = {WGPU_VERTEX_ATTRIBUTE_INIT, WGPU_VERTEX_ATTRIBUTE_INIT};
    at[0].format = WGPUVertexFormat_Float32x4;
    at[0].offset = 0;
    at[0].shaderLocation = 0;
    at[1].format = WGPUVertexFormat_Float32x4;
    at[1].offset = 16;
    at[1].shaderLocation = 1;
    WGPUVertexBufferLayout vb = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
    vb.stepMode = WGPUVertexStepMode_Vertex;
    vb.arrayStride = sizeof(Vtx);
    vb.attributeCount = 2;
    vb.attributes = at;
    WGPUColorTargetState color = WGPU_COLOR_TARGET_STATE_INIT;
    color.format = WGPUTextureFormat_RGBA16Float;
    WGPUColorTargetState colors[2] = {color, color};
    colors[1].format = WGPUTextureFormat_RGBA8Unorm;  // the baked light
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = module;
    fragment.entryPoint = sv("fs");
    fragment.targetCount = 2;
    fragment.targets = colors;
    WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
    ds.format = WGPUTextureFormat_Depth32Float;
    ds.depthWriteEnabled = WGPUOptionalBool_True;
    ds.depthCompare = WGPUCompareFunction_Less;
    WGPURenderPipelineDescriptor rd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    rd.layout = glay;
    rd.vertex.module = module;
    rd.vertex.entryPoint = sv("vs");
    rd.vertex.bufferCount = 1;
    rd.vertex.buffers = &vb;
    rd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    rd.primitive.cullMode = WGPUCullMode_None;
    rd.depthStencil = &ds;
    rd.fragment = &fragment;
    g.gpipe = wgpuDeviceCreateRenderPipeline(g.device, &rd);
    // the flat 2D mask: same shader (the vertex's pad = 1 marks it), no depth test or write, drawn after the 3D
    ds.depthWriteEnabled = WGPUOptionalBool_False;
    ds.depthCompare = WGPUCompareFunction_Always;
    g.fpipe = wgpuDeviceCreateRenderPipeline(g.device, &rd);
    wgpuShaderModuleRelease(module);
    wgpuPipelineLayoutRelease(clay);
    wgpuPipelineLayoutRelease(glay);
    if (!g.pick || !g.lightp || !g.rtp || !g.gpipe || !g.fpipe) return false;
    g.uniforms = make(256, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    g.lights = make(kTilesX * kTilesY * 2 * 16, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    return true;
}

void textures(std::uint32_t w, std::uint32_t h) {
    if (g.gbuf && g.tw == w && g.th == h) return;
    if (g.gbuf_view) wgpuTextureViewRelease(g.gbuf_view);
    if (g.bake_view) wgpuTextureViewRelease(g.bake_view);
    if (g.bake) wgpuTextureRelease(g.bake);
    if (g.depth_view) wgpuTextureViewRelease(g.depth_view);
    if (g.gbuf) wgpuTextureRelease(g.gbuf);
    if (g.depth) wgpuTextureRelease(g.depth);
    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.size = WGPUExtent3D{w, h, 1};
    td.format = WGPUTextureFormat_RGBA16Float;
    td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding;
    g.gbuf = wgpuDeviceCreateTexture(g.device, &td);
    td.format = WGPUTextureFormat_RGBA8Unorm;
    g.bake = wgpuDeviceCreateTexture(g.device, &td);
    g.bake_view = wgpuTextureCreateView(g.bake, nullptr);
    td.format = WGPUTextureFormat_Depth32Float;
    td.usage = WGPUTextureUsage_RenderAttachment;
    g.depth = wgpuDeviceCreateTexture(g.device, &td);
    g.gbuf_view = wgpuTextureCreateView(g.gbuf, nullptr);
    g.depth_view = wgpuTextureCreateView(g.depth, nullptr);
    g.tw = w, g.th = h;
}

}  // namespace

namespace {
Bucket *bucket_of(const Context &c, bool make = true) {
    const std::uint32_t fbp = static_cast<std::uint32_t>(c.frame & 0x1FFu) * 32u;
    Bucket *b = g_b[0].fbp == fbp ? &g_b[0] : g_b[1].fbp == fbp ? &g_b[1] : nullptr;
    if (b && b->gen != g_gen) {  // left from an older frame
        b->v.clear(), b->f.clear(), b->up[0] = b->up[1] = b->up[2] = 0.0, b->gen = g_gen;
    }
    if (!b) {
        // only 3D opens a bucket: flat shapes go into many other buffers (minimap, effect targets) and pushed the scene's own bucket
        // out (cmp/r3d6-sheet-10300, 22:09: every view the plain picture). A new one replaces the one with less 3D in it.
        if (!make) return nullptr;
        b = g_b[0].v.size() <= g_b[1].v.size() ? &g_b[0] : &g_b[1];
        b->fbp = fbp;
        b->v.clear();
        b->f.clear();
        b->up[0] = b->up[1] = b->up[2] = 0.0;
        b->gen = g_gen;
    }
    return b;
}
// a flat 2D shape (HUD, text, boxes, screen effects): kept as a mask so the light leaves those pixels exactly as the game drew them.
// Found in the first in-game test (cmp/r3d2-sheet-10300, 21:22): the light pass and the floor reflections lit and mirrored the
// "Memory Card ... removed" box and the "Use Right to look" hint drawn over the 3D.
void note_flat(const Context &c, const Vertex *v, int n) {
    Bucket *b = bucket_of(c, false);
    if (!b) return;  // no 3D in that buffer this frame: nothing there to protect
    const float ox = static_cast<float>(c.xyoffset & 0xFFFFu) / 16.0f, oy = static_cast<float>((c.xyoffset >> 32) & 0xFFFFu) / 16.0f;
    const auto at = [&](int i) {
        return Vtx{static_cast<float>(v[i].x & 0xFFFFu) / 16.0f - ox, static_cast<float>(v[i].y & 0xFFFFu) / 16.0f - oy, 1.0f, 1.0f, 0, 0, 0, 0};  // pad 1 = flat
    };
    {
        // a flat shape over more than a quarter of the screen is a screen pass (Deadlocked's frame copies, fades and blurs are full-screen
        // sprites), not HUD: masking it hid the whole scene (cmp/r3d9-sheet-10300, 22:24: the normals view all magenta)
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (int i = 0; i < n; ++i) {
            const Vtx q = at(i);
            x0 = std::min(x0, q.x), y0 = std::min(y0, q.y), x1 = std::max(x1, q.x), y1 = std::max(y1, q.y);
        }
        if ((x1 - x0) * (y1 - y0) > 0.25f * 640.0f * 448.0f) return;
        static const bool dbg = os::env("PS2_R3D_DEBUG") == "1";
        static std::uint32_t shown = 0;
        if (dbg && (x1 - x0) * (y1 - y0) > 1500.0f && shown < 400) {
            ++shown;
            std::fprintf(stderr, "[r3d-flat] gen %llu box %.0f,%.0f-%.0f,%.0f n%d frame %llx tex0 %llx alpha %llx test %llx\n",
                         static_cast<unsigned long long>(g_gen), x0, y0, x1, y1, n, static_cast<unsigned long long>(c.frame),
                         static_cast<unsigned long long>(c.tex0), static_cast<unsigned long long>(c.alpha), static_cast<unsigned long long>(c.test));
        }
    }
    if (n == 2) {  // a sprite: two corners -> two triangles
        const Vtx a = at(0), d = at(1);
        const Vtx bb{d.x, a.y, 1, 1, 0, 0, 0, 0}, cc{a.x, d.y, 1, 1, 0, 0, 0, 0};
        b->f.insert(b->f.end(), {a, bb, d, a, d, cc});
    } else {
        b->f.insert(b->f.end(), {at(0), at(1), at(2)});
    }
}
}  // namespace

// Drawing thread, every shape while on: keep perspective-textured, opaque triangles with their real 3D normal, and flat 2D shapes as a mask.
void note(const State &s, const Vertex *v, int count) {
    std::uint64_t attr = s.prim;
    if (!(s.prmodecont & 1u)) attr = (s.prim & 7u) | (s.prmode & ~7ull);
    const std::uint32_t type = static_cast<std::uint32_t>(s.prim) & 7u;
    bool fst3d = false;  // a 3D triangle drawn with pixel texture coordinates (no Q): its depth comes from Z (g_zmap)
    {
        const Context &c = s.ctx[(attr >> 9) & 1u];
        // every buffer drawn into this frame: a flat shape READING one of them is a screen pass (copy, blur), never HUD. The debug run
        // (cmp/r3d-dbg.log, 22:42) found Deadlocked's full-height 32-px strips into frame 0xF4 reading TBP 0x3780, another buffer it draws
        static std::uint64_t seen_gen = ~0ull;
        static std::uint32_t targets[16];
        static int ntargets = 0;
        if (seen_gen != g_gen) seen_gen = g_gen, ntargets = 0;
        {
            const std::uint32_t fb = static_cast<std::uint32_t>(c.frame & 0x1FFu) * 32u;
            bool known = false;
            for (int i = 0; i < ntargets; ++i) known |= targets[i] == fb;
            if (!known && ntargets < 16) targets[ntargets++] = fb;
        }
        const bool tri = type >= 3 && type <= 5 && count >= 3;
        // HUD is drawn in screen space: sprites, or triangles with pixel UVs (FST). Equal-Q triangles without FST are cards placed in the
        // 3D scene (glows, holograms: the debug run's large translucent tex0 ..b384 cards, ALPHA 0x44), not HUD: left to the scene
        // FST triangles that write depth at different depths are 3D when the camera says how Z was made (FFX); HUD writes no depth or one depth
        fst3d = tri && (attr & 0x100u) && (attr & 0x10u) && g_zmap && !((c.zbuf >> 32) & 1u) && !(v[0].z == v[1].z && v[1].z == v[2].z);
        const bool flat = (type == 6 && count >= 2) || (tri && (attr & 0x100u) && !fst3d);
        if (flat) {
            const std::uint32_t tb = static_cast<std::uint32_t>(c.tex0 & 0x3FFFu);
            for (int i = 0; i < ntargets; ++i)
                if (tb >= targets[i] && tb < targets[i] + 0x1200u) return;  // reads inside a buffer drawn this frame (640x448x32 = 0x1180 blocks)
            // HUD pieces wear textures from texture memory. Screen passes do not: fades are untextured colour, and copies/blurs read a
            // frame buffer back. Deadlocked draws those passes as narrow full-height strips (each one small), so a size test alone still
            // masked the whole screen (cmp/r3d10-sheet-10300, 22:27). What a shape reads tells them apart.
            if (!(attr & 0x10u)) return;
            const std::uint32_t tbp = static_cast<std::uint32_t>(c.tex0 & 0x3FFFu);  // in 64-word blocks
            const std::uint32_t own = static_cast<std::uint32_t>(c.frame & 0x1FFu) * 32u, z = static_cast<std::uint32_t>(c.zbuf & 0x1FFu) * 32u;
            if (tbp == own || tbp == z || tbp == g_b[0].fbp || tbp == g_b[1].fbp) return;
            note_flat(c, v, type == 6 ? 2 : 3);
            return;
        }
    }
    if (count < 3) return;
    if (type < 3 || type > 5) return;
    if (!(attr & 0x10u) || ((attr & 0x100u) && !fst3d)) return;  // TME on, FST off: perspective-textured (Q carries 1/w); or FST with depth from Z
    // see-through layers (glass, glow, smoke) are not surfaces to light. NOT the ABE bit: Deadlocked blends every 3D shape (all 67,020 of
    // frame 10300 had ABE on, cmp/r3d), so a solid surface is told by its depth write instead (ZBUF ZMSK off), as the game itself does
    if ((s.ctx[(attr >> 9) & 1u].zbuf >> 32) & 1u) return;
    // cut-out textures (grates, the ring's outline, decals): the game's alpha test punches holes the G-buffer cannot see, so whole solid
    // triangles stood where the picture shows holes, drawing dark lines and shards in the light and reflections (cmp/crop18, 23:20).
    // Left out until the G-buffer reads the texture's alpha. TEST: ATE bit 0, ATST bits 1-3 (1 = always passes)
    // (TRIED 23:48 and reverted: leaving alpha-tested shapes out kept only 8,232 of 58,132 triangles; Deadlocked alpha-tests most of its
    // scene. The fix is to check each G-buffer pixel against the game's own depth buffer, which only holds what passed the test.)
    if (!fst3d && !(v[0].q > 0.0f && v[1].q > 0.0f && v[2].q > 0.0f)) return;
    if (!fst3d && v[0].q == v[1].q && v[1].q == v[2].q) return;  // a flat card at one depth: a sprite in 3D clothing, not a surface
    // really see-through although it writes depth: Dreadzone's pink holo pillar (frame 10300 of level10200.state, his "the pink band is part
    // of the game") wrote depth and hid the room behind it in the G-buffer. The game's own blend says so: with ALPHA's C = As the vertex alpha
    // is the coverage (0x80 = solid), and B = 0 with D = Cd is additive light, never a surface.
    {
        const std::uint64_t al = s.ctx[(attr >> 9) & 1u].alpha;
        const std::uint32_t A = al & 3u, B = (al >> 2) & 3u, C = (al >> 4) & 3u, D = (al >> 6) & 3u;
        if (C == 0u && A != B && std::min({v[0].a, v[1].a, v[2].a}) < 0x70u) return;
        if (A == 0u && B == 2u && D == 1u) return;
    }
    const Context &c = s.ctx[(attr >> 9) & 1u];
    Bucket *b = bucket_of(c);
    {
        const std::uint64_t sc = c.scissor;
        const float x0 = static_cast<float>(sc & 0x7FFu), x1 = static_cast<float>((sc >> 16) & 0x7FFu);
        const float y0 = static_cast<float>((sc >> 32) & 0x7FFu), y1 = static_cast<float>((sc >> 48) & 0x7FFu);
        b->cx = (x0 + x1 + 1.0f) * 0.5f, b->cy = (y0 + y1 + 1.0f) * 0.5f, b->dw = x1 + 1.0f, b->dh = y1 + 1.0f;
    }
    const float ox = static_cast<float>(c.xyoffset & 0xFFFFu) / 16.0f, oy = static_cast<float>((c.xyoffset >> 32) & 0xFFFFu) / 16.0f;
    // the camera's own centre (read_camera) in this draw's pixels: Dreadzone's (256, 224), 16 px below the scissor's middle
    if (g_pcx >= 0.0f && !g_focal_forced) b->cx = g_pcx - ox, b->cy = g_pcy - oy;
    Vtx t[3];
    float P[3][3];
    for (int i = 0; i < 3; ++i) {
        const float x = static_cast<float>(v[i].x & 0xFFFFu) / 16.0f - ox, y = static_cast<float>(v[i].y & 0xFFFFu) / 16.0f - oy;
        const float w = fst3d ? g_zB / std::max(static_cast<float>(v[i].z) - g_zA, 1.0f) : 1.0f / v[i].q;
        t[i].x = x, t[i].y = y, t[i].w = w, t[i].pad = 0;
        P[i][0] = (x - b->cx) * w / g_fx, P[i][1] = (y - b->cy) * w / g_fy, P[i][2] = w;
    }
    const float ax = P[1][0] - P[0][0], ay = P[1][1] - P[0][1], az = P[1][2] - P[0][2];
    const float bx = P[2][0] - P[0][0], by = P[2][1] - P[0][1], bz = P[2][2] - P[0][2];
    float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
    const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (!(len > 0.0f)) return;
    nx /= len, ny /= len, nz /= len;
    // every surface faces the camera: the game's strips alternate their corner order, so half the triangles came out facing away (the
    // floor shaded in a checkerboard of up and down, cmp/cam-n-10300.png, 2026-12-01: not the focal length, as was thought before)
    if (nx * P[0][0] + ny * P[0][1] + nz * P[0][2] > 0.0f) nx = -nx, ny = -ny, nz = -nz;
    // the light the PS2 baked into each corner: with TFX = MODULATE (tex0 bits 35-36 = 0) the GS draws texture * vertex colour / 128,
    // so the G-buffer keeps that colour and the light pass divides it out to get the texture's own colour (the "texture colour base":
    // our light replaces the baked one instead of being laid on top of it, REIGNITED.md "SPYRO REIGNITED AS THE GUIDE" step 1).
    // Other TFX modes (decal, highlight) take the texture as is: neutral 128.
    const bool modulate = ((c.tex0 >> 35) & 3u) == 0u;
    for (int i = 0; i < 3; ++i) {
        Vtx &x = t[i];
        x.nx = nx, x.ny = ny, x.nz = nz;
        const std::uint32_t col = modulate ? (static_cast<std::uint32_t>(v[i].r) | static_cast<std::uint32_t>(v[i].g) << 8 | static_cast<std::uint32_t>(v[i].b) << 16)
                                           : 0x808080u;
        std::memcpy(&x.pad2, &col, 4);
    }
    b->v.insert(b->v.end(), t, t + 3);
    // up: the upward-facing surfaces' normals, weighted by their size (floors are the big ones)
    if (ny < -0.6f) {
        const double area = 0.5 * len;
        b->up[0] += nx * area, b->up[1] += ny * area, b->up[2] += nz * area;
    }
}

void frame(const DisplaySource &src, std::uint32_t scratch_at, std::uint32_t scale, bool window) {
    if (!g_on) return;
    // WHICH triangles belong to the picture shown now (2026-12-01, FFX's field: the FFX session's display trace, ffx-disp-trace.txt):
    // a double-buffered game draws each picture into the buffer NOT shown and flips to it later (FFX at 30 pictures a second: drawn at
    // vblank 4890 into fbp D00, shown from 4892). Before, every display emptied every bucket, so the picture waiting for its flip was
    // thrown away (the field's scenery black in view 1). Now: the bucket of the shown buffer itself; else (Deadlocked draws its 3D into
    // a buffer of its own, 0xF4, never shown, and copies it to the shown one) the fullest bucket of a buffer never shown; else the same
    // picture is shown again (a 30 fps game's second refresh): light it with the last triangles. Only the bucket used is emptied.
    // "shown" = shown within the last 8 displays (a buffer shown once long ago, in a menu, must not lock its bucket out for good)
    static std::uint32_t shown[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    static std::uint64_t when[4] = {0, 0, 0, 0}, displays = 0;
    ++displays;
    {
        int slot = -1;
        for (int k = 0; k < 4; ++k)
            if (shown[k] == src.fbp) slot = k;
        if (slot < 0)
            for (int k = 0; k < 4; ++k)
                if (slot < 0 || when[k] < when[slot]) slot = k;
        shown[slot] = src.fbp, when[slot] = displays;
    }
    const auto was_shown = [](std::uint32_t f) {
        for (int k = 0; k < 4; ++k)
            if (shown[k] == f && displays - when[k] < 8) return true;
        return false;
    };
    Bucket *b = nullptr;
    for (Bucket &x : g_b)
        if (x.fbp == src.fbp && !x.v.empty()) b = &x;
    if (!b)
        for (Bucket &x : g_b)
            if (!x.v.empty() && !was_shown(x.fbp) && (!b || x.v.size() > b->v.size())) b = &x;
    static Pending last;  // the triangles of the picture lit last (for a repeated picture)
    if (!window && !g_shots) {
        g_p.on = false;
        if (b) b->v.clear(), b->f.clear(), b->fbp = 0xFFFFFFFFu, b->up[0] = b->up[1] = b->up[2] = 0.0;
        return;
    }
    g_p.on = true;
    g_p.scratch_at = scratch_at, g_p.scale = std::max<std::uint32_t>(scale, 1), g_p.nw = src.width, g_p.nh = src.height;
    if (!b) {
        g_p.v = last.v, g_p.f = last.f;
        g_p.cx = last.cx, g_p.cy = last.cy, g_p.dw = last.dw, g_p.dh = last.dh;
        return;
    }
    {
        g_p.v.swap(b->v);
        g_p.f.swap(b->f);
        g_p.cx = b->cx, g_p.cy = b->cy, g_p.dw = b->dw, g_p.dh = b->dh;
        last.v = g_p.v, last.f = g_p.f, last.cx = b->cx, last.cy = b->cy, last.dw = b->dw, last.dh = b->dh;
        static std::uint32_t n = 0;
        if (n++ % 60 == 0)  // once a second: what this picture caught (fbp shown vs the buckets), so a picture left unlit says why
            std::fprintf(stderr, "[r3d] picture fbp %u: %zu 3D triangles, %zu flat (buckets fbp %u / %u)\n", src.fbp, g_p.v.size() / 3, g_p.f.size() / 3,
                         g_b[0].fbp, g_b[1].fbp);
        const double l = std::sqrt(b->up[0] * b->up[0] + b->up[1] * b->up[1] + b->up[2] * b->up[2]);
        if (l > 0.0) {
            for (int i = 0; i < 3; ++i) g_up[i] = 0.85f * g_up[i] + 0.15f * static_cast<float>(b->up[i] / l);
            const float m = std::sqrt(g_up[0] * g_up[0] + g_up[1] * g_up[1] + g_up[2] * g_up[2]);
            for (float &x : g_up) x /= m;
        }
    }
    b->v.clear(), b->f.clear(), b->fbp = 0xFFFFFFFFu, b->up[0] = b->up[1] = b->up[2] = 0.0;
}

// The game's own menu switches it (reignited_menu.cpp): on the drawing thread's next frame the buckets start filling, the picture after
// that is lit; off stops at once (note() and frame() return on the flag). The draw observer, once chained, stays (one call per shape).
void set_v3(bool on) {
    if (on != g_v3) std::fprintf(stderr, "[r3d] look %s from the game's menu\n", on ? "V3" : "V2");
    g_v3 = on;
}

void set(bool on, float strength) {
    if (on) tap_in();
    g_strength = strength;
    if (on != g_on) std::fprintf(stderr, "[r3d] switched %s from the game's menu (strength %.2f)\n", on ? "on" : "off", strength);
    g_on = on;
}

void encode(WGPUCommandEncoder enc, WGPUDevice device, WGPUQueue queue, WGPUBuffer scratch) {
    if (!g_p.on) return;
    g_p.on = false;
    if (g_failed) return;
    if (!g.device) {
        g.device = device;
        if (!build()) {
            g_failed = true;
            std::fprintf(stderr, "[r3d] shader not made: the picture stays the original\n");
            return;
        }
        std::fprintf(stderr, "[r3d] pipelines ready\n");
    }
    const std::uint32_t S = g_p.scale, w = g_p.nw * S, h = g_p.nh * S;
    if (!w || !h || g_p.v.empty()) return;  // no 3D this picture (menus): nothing to light
    textures(w, h);
    const std::uint64_t vbytes = g_p.v.size() * sizeof(Vtx), fbytes = g_p.f.size() * sizeof(Vtx);
    if (vbytes + fbytes > g.verts_bytes) {
        if (g.verts) wgpuBufferRelease(g.verts);
        g.verts_bytes = std::max<std::uint64_t>(vbytes + fbytes, g.verts_bytes * 2);
        g.verts = make(g.verts_bytes, WGPUBufferUsage_Vertex | WGPUBufferUsage_CopyDst);
    }
    wgpuQueueWriteBuffer(queue, g.verts, 0, g_p.v.data(), vbytes);
    if (fbytes) wgpuQueueWriteBuffer(queue, g.verts, vbytes, g_p.f.data(), fbytes);
    const std::uint64_t sbytes = static_cast<std::uint64_t>(w) * h * 4;
    if (sbytes > g.src_bytes) {
        if (g.src) wgpuBufferRelease(g.src);
        g.src_bytes = sbytes;
        g.src = make(sbytes, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    }
    Rec r{};
    r.w = w, r.h = h, r.nw = g_p.nw, r.nh = g_p.nh, r.scale = S, r.field = g_p.scratch_at;
    r.split = g_split > 0.0f ? static_cast<std::uint32_t>(std::lround(g_split * static_cast<float>(w))) : 0u;
    r.focal = g_fx, r.fy = g_fy, r.far_ = 131072.0f, r.strength = g_strength, r.spill = g_spill;
    r.up[0] = g_up[0], r.up[1] = g_up[1], r.up[2] = g_up[2];
    // the key light: straight down along the measured up, leaned a little to the side and away from the camera, so shapes get
    // a lit top and a shaded side (a light straight down the up vector would leave every wall unlit)
    float k[3];  // the direction the light travels: down (-up), leaned to the right and away from the camera
    k[0] = g_up[0] * -1.0f + 0.35f, k[1] = g_up[1] * -1.0f, k[2] = g_up[2] * -1.0f + 0.30f;
    if (g_rot_ok) {  // (2026-12-01) the sun fixed in the world, turned into this frame's view: shadows fall where the world says, not behind
        // every object away from the camera (cmp/rt3-sun-10300.png: Ratchet's shadow hidden behind him)
        // g_sun_world is written for a z-up world (lean x, lean y, vertical); a game whose up is -y gets (x, -vertical, y)
        float s[3] = {g_sun_world[0], g_sun_world[1], g_sun_world[2]};
        if (g_cam_src && g_cam_src->up == -2) s[0] = g_sun_world[0], s[1] = -g_sun_world[2], s[2] = g_sun_world[1];
        for (int i = 0; i < 3; ++i) k[i] = g_rot[i][0] * s[0] + g_rot[i][1] * s[1] + g_rot[i][2] * s[2];
        static int told = 0;
        if (told++ % 600 == 0) {
            const float wu[3] = {g_rot[0][2], g_rot[1][2], g_rot[2][2]};  // the world's up (z) in view space, beside the measured up
            std::fprintf(stderr, "[r3d] sun in view %.2f %.2f %.2f; world up in view %.2f %.2f %.2f, measured up %.2f %.2f %.2f\n", k[0], k[1], k[2], wu[0], wu[1], wu[2],
                         g_up[0], g_up[1], g_up[2]);
        }
    }
    const float kl = std::sqrt(k[0] * k[0] + k[1] * k[1] + k[2] * k[2]);
    r.key[0] = k[0] / kl, r.key[1] = k[1] / kl, r.key[2] = k[2] / kl;
    r.tiles_x = kTilesX, r.tiles_y = kTilesY, r.view = g_view;
    // the 3D's own area onto the shown picture: its buffer is stretched to the picture when it is drawn apart (own size), 1:1 otherwise
    r.area[0] = g_p.dw > 0.0f ? static_cast<float>(g_p.nw) / g_p.dw : 1.0f;
    r.area[1] = g_p.dh > 0.0f ? static_cast<float>(g_p.nh) / g_p.dh : 1.0f;
    r.area[2] = g_p.cx, r.area[3] = g_p.cy;
    // ray tracing: the tree over this frame's triangles, uploaded with them; the traced grid at the game's own resolution
    const auto grow = [](WGPUBuffer &b, std::uint64_t &have, std::uint64_t need, WGPUBufferUsage use) {
        need = std::max<std::uint64_t>(need, 64);
        if (b && have >= need) return;
        if (b) wgpuBufferRelease(b);
        have = std::max(need, have * 3 / 2);
        b = make(have, use);
    };
    r.rw = g_p.nw * g_rt_scale, r.rh = g_p.nh * g_rt_scale, r.rt = 0, r.nodes = 0;
    r.flags = g_v3 ? 1u : 0u;
    r.v3[0] = g_v3_exposure, r.v3[1] = g_gi, r.v3[2] = r.v3[3] = 0.0f;  // v3[1]: the bounce light's strength (0 = no GI rays)
    r.rtk[0] = g_rt_sun, r.rtk[1] = g_rt_refl, r.rtk[2] = 4.0f, r.rtk[3] = g_rt_reach;
    if (g_rt) {
        static double ms_sum = 0.0;
        static std::uint32_t frames = 0;
        const auto t0 = std::chrono::steady_clock::now();
        bvh_build(g_p.v, g_p.cx, g_p.cy);
        ms_sum += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (++frames % 120 == 0) {
            std::fprintf(stderr, "[r3d] ray tracing: %zu triangles, %zu BVH nodes, tree built in %.2f ms a frame (average)\n", g_bvh.tris.size(),
                         g_bvh.nodes.size(), ms_sum / 120.0);
            ms_sum = 0.0;
        }
        grow(g.tris, g.tris_bytes, g_bvh.tris.size() * sizeof(Tri), WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        grow(g.nodes, g.nodes_bytes, g_bvh.nodes.size() * sizeof(Node), WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        if (!g_bvh.tris.empty()) {
            wgpuQueueWriteBuffer(queue, g.tris, 0, g_bvh.tris.data(), g_bvh.tris.size() * sizeof(Tri));
            wgpuQueueWriteBuffer(queue, g.nodes, 0, g_bvh.nodes.data(), g_bvh.nodes.size() * sizeof(Node));
            r.rt = 1, r.nodes = static_cast<std::uint32_t>(g_bvh.nodes.size());
        }
    } else {
        grow(g.tris, g.tris_bytes, 64, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        grow(g.nodes, g.nodes_bytes, 64, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    }
    grow(g.rt, g.rt_bytes, static_cast<std::uint64_t>(r.rw) * r.rh * 64, WGPUBufferUsage_Storage);  // 4 vec4 a cell (the 4th: bounce light)
    wgpuQueueWriteBuffer(queue, g.uniforms, 0, &r, sizeof r);

    // 1. the G-buffer from the game's own triangles
    WGPUBindGroupEntry ge = WGPU_BIND_GROUP_ENTRY_INIT;
    ge.binding = 5;
    ge.buffer = g.uniforms;
    ge.size = sizeof(Rec);
    WGPUBindGroupDescriptor gbd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    gbd.layout = g.glayout;
    gbd.entryCount = 1;
    gbd.entries = &ge;
    WGPUBindGroup ggroup = wgpuDeviceCreateBindGroup(g.device, &gbd);
    WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    ca.view = g.gbuf_view;
    ca.loadOp = WGPULoadOp_Clear;
    ca.storeOp = WGPUStoreOp_Store;
    ca.clearValue = WGPUColor{0.0, 0.0, 0.0, 0.0};
    WGPURenderPassDepthStencilAttachment da = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    da.view = g.depth_view;
    da.depthLoadOp = WGPULoadOp_Clear;
    da.depthStoreOp = WGPUStoreOp_Discard;
    da.depthClearValue = 1.0f;
    WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    WGPURenderPassColorAttachment cas[2] = {ca, ca};
    cas[1].view = g.bake_view;
    cas[1].clearValue = WGPUColor{0.5, 0.5, 0.5, 1.0};  // (neutral: 128 / 255)
    rpd.colorAttachmentCount = 2;
    rpd.colorAttachments = cas;
    rpd.depthStencilAttachment = &da;
    WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rpd);
    wgpuRenderPassEncoderSetPipeline(rp, g.gpipe);
    wgpuRenderPassEncoderSetBindGroup(rp, 0, ggroup, 0, nullptr);
    wgpuRenderPassEncoderSetVertexBuffer(rp, 0, g.verts, 0, vbytes);
    wgpuRenderPassEncoderDraw(rp, static_cast<std::uint32_t>(g_p.v.size()), 1, 0, 0);
    if (fbytes) {
        wgpuRenderPassEncoderSetPipeline(rp, g.fpipe);
        wgpuRenderPassEncoderSetVertexBuffer(rp, 0, g.verts, vbytes, fbytes);
        wgpuRenderPassEncoderDraw(rp, static_cast<std::uint32_t>(g_p.f.size()), 1, 0, 0);
    }
    wgpuRenderPassEncoderEnd(rp);
    wgpuRenderPassEncoderRelease(rp);
    wgpuBindGroupRelease(ggroup);

    // 2. the picture as the display step left it, then glow lights and the light pass
    wgpuCommandEncoderCopyBufferToBuffer(enc, scratch, static_cast<std::uint64_t>(g_p.scratch_at) * 4, g.src, 0, sbytes);
    WGPUBindGroupEntry e[9];
    for (int i = 0; i < 9; ++i) {
        e[i] = WGPU_BIND_GROUP_ENTRY_INIT;
        e[i].binding = static_cast<std::uint32_t>(i);
    }
    e[0].buffer = scratch, e[0].size = WGPU_WHOLE_SIZE;
    e[1].buffer = g.src, e[1].size = WGPU_WHOLE_SIZE;
    e[2].textureView = g.gbuf_view;
    e[3].buffer = g.lights, e[3].size = WGPU_WHOLE_SIZE;
    e[4].buffer = g.uniforms, e[4].size = sizeof(Rec);
    e[5].binding = 6, e[5].buffer = g.tris, e[5].size = WGPU_WHOLE_SIZE;
    e[6].binding = 7, e[6].buffer = g.nodes, e[6].size = WGPU_WHOLE_SIZE;
    e[7].binding = 8, e[7].buffer = g.rt, e[7].size = WGPU_WHOLE_SIZE;
    e[8].binding = 9, e[8].textureView = g.bake_view;
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = g.clayout;
    bd.entryCount = 9;
    bd.entries = e;
    WGPUBindGroup group = wgpuDeviceCreateBindGroup(g.device, &bd);
    WGPUComputePassDescriptor cpd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
    WGPUComputePassEncoder cp = wgpuCommandEncoderBeginComputePass(enc, &cpd);
    wgpuComputePassEncoderSetBindGroup(cp, 0, group, 0, nullptr);
    wgpuComputePassEncoderSetPipeline(cp, g.pick);
    wgpuComputePassEncoderDispatchWorkgroups(cp, kTilesX, kTilesY, 1);
    if (r.rt) {  // the rays, on the game's own grid, before the light pass reads them
        wgpuComputePassEncoderSetPipeline(cp, g.rtp);
        wgpuComputePassEncoderDispatchWorkgroups(cp, (r.rw + 7) / 8, (r.rh + 7) / 8, 1);
    }
    wgpuComputePassEncoderSetPipeline(cp, g.lightp);
    wgpuComputePassEncoderDispatchWorkgroups(cp, (w + 7) / 8, (h + 7) / 8, 1);
    wgpuComputePassEncoderEnd(cp);
    wgpuComputePassEncoderRelease(cp);
    wgpuBindGroupRelease(group);
    g_p.v.clear();
    g_p.f.clear();
}

}  // namespace ps2::gs::gpu::r3d
