// (ours, 2026-11-30) STORM ENGINE GORE FOR FFX'S BATTLES (projects\storm-engine; his idea "imagine Tidus losing an arm and then a potion
// fixes it"), HIS RING GATE BUILD ONLY (CMake PS2_RINGGATE=ON). Study and proofs: projects\ffx-ps2\LEARNED.md "BATTLE DAMAGE, MODELS AND BONES",
// projects\ffx-ps2\PORT.md "GORE".
//
// HIS RULES, kept here exactly:
//  - driven only from the game's own damage results: a party member's HP (+0x27C) dropping in one hit while the game says he is alive (dead
//    bit +0x2B2 bit 0 clear); each hit rolls a chance from its size against max HP (+0x240) (chance() below; his "not too often").
//    This file NEVER writes HP, CTB, the turn list or any death state, and never uses FFX's own RNG.
//  - the only thing written: the scale (+0x110) of a limb's first bone in the fighter's own bone array (actor+0x320, 320-byte records).
//    FFX's bone loop (0x108648) multiplies it into that bone's matrix every frame and every child bone inherits it, so 0.001 folds the whole
//    arm (hand, fingers, the sword hanging off the hand) into the shoulder. 0.001 and not 0: the skinning inverts reference bones (0x2D9FF0).
//    The game puts that scale back to 1.0 when a new motion starts (0x1131D8), so a lost limb is written again every frame while it is lost.
//  - healing restores everything: HP rising while alive (Potion, Cure, Regen), coming back from KO (Life, Auto-Life), the fight won (no fiend
//    left standing), the fighter leaving the battle or the battle ending.
//  - a hit the game makes lethal does nothing here yet ("nothing left" comes later, through the game's own death step, stat 242 / 0x1C5D08).
//  - OFF by default (PS2_GORE unset and no gore.txt = the plain game, nothing written). Levels 1 Light (arms, half the chance),
//    2 Full (arms then legs). TEMPORARY until the setting is in FFX's own Config menu (his rule: never F1, never an overlay).
//  - PS2_GORE_CHANCE=<0..1> a fixed chance per hit for TESTS (1 = every hit). PS2_GORE_TRACE=<file>: one line per frame in battle with
//    a hash of every fighter's HP, CTB, turn-list and death bytes (read only, works with gore OFF too), for the "turn order byte-identical"
//    check, plus every gore event.
#include "gore.hpp"

#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/hooks.hpp"  // (the Config-menu entries: ps2::hooks on built-in functions, games/ffx-builtin-hooks.txt)
#include "../../runtime/src/gs/gs.hpp"  // (DrawTap, g_state, write: the blood is drawn on the GS side; as feed.cpp)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ps2 {
extern std::function<void()> g_on_frame;  // (runtime/src/system.cpp, called once a frame after the frame's patches)
}

namespace ps2gore {
namespace {

constexpr std::uint32_t kFighters = 0x646360;  // *(this) = fighter record 0 (0x1B3778)
constexpr std::uint32_t kRecord = 0xC40;
constexpr int kCount = 31, kParty = 18, kFiendFirst = 20;
constexpr std::uint32_t kBone = 0x140;
constexpr float kGone = 0.001f;

int g_level = 0;
int g_wounds_setting = 0;  // "Wounds affect battle" (wounds.txt; stored now, the feature itself is not built: PORT.md design)
float g_peak = 0;        // chance at a hit of the whole max HP (Light 0.30, Full 0.60)
float g_force = -1;      // PS2_GORE_CHANCE: a fixed chance for TESTS (1 = every hit)
std::uint64_t g_rng = 0x9E3779B97F4A7C15ull;

// OUR OWN random numbers (xorshift64*; seeded per session in play, fixed in tests: start()), NEVER FFX's RNG: the game's RNG drives crits, drops
// and encounters, and drawing from it would change the game (his rule: "the game left alone").
float next_random() {
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    return static_cast<float>((g_rng * 0x2545F4914F6CDD1Dull) >> 40) / 16777216.0f;
}

// HIS RULE (2026-11-30): "realistic; I don't want it to happen too often ... RNG-based, based on damage". The chance of a limb for one hit,
// from its size against max HP (r): nothing under 15% (ordinary hits: FFX's normal blows on the party are about 3-15% of max HP), then rising
// as ((r - 0.15) / 0.85)^2 to the peak at the whole max HP. Full at r = 0.30: 1.9%, 0.50: 10%, 0.80: 35% (Overdrives, Jecht-sized smashes).
// Light is half of that. Rates over replayed battles go into PORT.md "GORE" once measured.
float chance(float r) {
    if (g_force >= 0) return g_force;
    if (r < 0.15f) return 0;
    const float t = std::min(1.0f, (r - 0.15f) / 0.85f);
    return g_peak * t * t;
}
std::FILE *g_trace = nullptr;

std::uint32_t ld32(std::uint32_t a) {
    a &= 0x1FFFFFFu;
    if (a + 4 > ps2::kRamSize) return 0;
    std::uint32_t v;
    std::memcpy(&v, ps2::g_ram + a, 4);
    return v;
}
std::uint16_t ld16(std::uint32_t a) {
    a &= 0x1FFFFFFu;
    if (a + 2 > ps2::kRamSize) return 0;
    std::uint16_t v;
    std::memcpy(&v, ps2::g_ram + a, 2);
    return v;
}
std::uint8_t ld8(std::uint32_t a) { return (a & 0x1FFFFFFu) < ps2::kRamSize ? ps2::g_ram[a & 0x1FFFFFFu] : 0; }
float ldf(std::uint32_t a) {
    const std::uint32_t v = ld32(a);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
bool in_ram(std::uint32_t a, std::uint32_t n) { return a >= 0x100000u && a + n <= ps2::kRamSize; }

struct Fighter {
    std::uint32_t actor = 0;  // whose bones these are (a new actor = a new battle or member: start over, write nothing old)
    std::uint32_t bones = 0;
    std::int32_t hp = 0;
    bool dead = false;
    std::vector<std::pair<int, int>> limbs;  // mirror pairs of limb root bones, arms first
    std::vector<int> lost;                   // root bones cut off now (a falling piece of their own: severed.inc; else folded away)
    std::vector<int> hanging;                // limb roots cut partway: the limb dangles from its loose joint (a later hit severs it)
    int pool_age = 0;                        // frames since a limb was lost (the pool spreads, then stays)
    float last_share = 0;                    // the last hit against max HP (the ragdoll's push at a KO)
    std::uint8_t ctb = 0;                    // his CTB counter last frame (+0x308): a rise = his own turn just ended
    std::int32_t bled_to = -1;               // the HP our bleed asked the game for: that drop is not a new hit
    bool destroyed = false;                  // "nothing left": the whole body folded away (his ONE lethal gore, on the game's own KO)
    int burst = 0;                           // frames of the blood burst left
    // A POINT ON THE SKIN (2026-12-01, visible wounds): a real skinned vertex (its vertex buffer slot, index and reference bone) and the bone
    // it hangs on; its place each frame = the skinning's output (reference-bone space) x the reference bone (tools\gore\SkinPoint.java).
    struct Skin { int slot = -1, vertex = -1, ref = -1, bone = -1; };
    struct Wound { int bone; int frames; float rate; int spray; Skin at; };  // spray: drops flung out at the moment of the hit (19:4x: 10 pixels was too faint)
    std::vector<Wound> wounds;               // open wounds from ordinary hits (blood only, no HP: his "no real gore show up", 19:3x)
    // THE MARK each wound leaves ON THE BODY (his "it said there was blood but you never see it"; LEARNED.md "VISIBLE WOUNDS ... STUDY"):
    // a soaked patch on the skin/cloth that grows for ~15 s (blood spreading through the fabric), then dries darker; stays until the fight
    // ends (a heal stops the bleeding, not the stain: his cloth rule). size = world units at full spread, from the hit.
    struct Mark { Skin at; int age; float size; std::uint32_t seed; };
    std::vector<Mark> marks;
};
Fighter g_f[kCount];

void say(const char *text) {
    std::fprintf(stderr, "[gore] frame %llu: %s\n", static_cast<unsigned long long>(ps2::frame_count()), text);
    if (g_trace) std::fprintf(g_trace, "frame %llu EVENT %s\n", static_cast<unsigned long long>(ps2::frame_count()), text);
}

// The limbs of a skeleton, from its shape alone (no table per model, so fiends and the rest of the party work the same way): two bones with
// the same parent, the same translation but one axis negated (Tidus: 8 at -340,-430,-300 and 34 at -340,-430,+300), and branches of 3+ bones
// with neither more than twice the other (Auron's arms are 25 and 39 bones: the right one carries more; "within 2 bones" lost them and
// took his legs first, run c1 2026-11-30). Single-bone cloth pieces (his coat's 116/117) never pass. Pairs hanging from a deeper bone come
// first (arms from the chest before legs from the hips).
std::vector<std::pair<int, int>> find_limbs(std::uint32_t bones, int n) {
    std::vector<int> parent(n, -1), size(n, 1), depth(n, 0);
    for (int i = 0; i < n; ++i) {
        const std::uint32_t p = ld32(bones + i * kBone) & 0x1FFFFFFu;
        if (p >= bones && p < bones + n * kBone && (p - bones) % kBone == 0) parent[i] = static_cast<int>((p - bones) / kBone);
        if (parent[i] >= i) parent[i] = -1;  // (parents come first in FFX's arrays; anything else is not trusted)
        depth[i] = parent[i] < 0 ? 0 : depth[parent[i]] + 1;
    }
    for (int i = n - 1; i > 0; --i)
        if (parent[i] >= 0) size[parent[i]] += size[i];
    std::vector<std::pair<int, int>> out;
    for (int a = 0; a < n; ++a)
        for (int b = a + 1; b < n; ++b) {
            if (parent[a] < 0 || parent[a] != parent[b] || std::min(size[a], size[b]) < 3 || std::max(size[a], size[b]) > 2 * std::min(size[a], size[b])) continue;
            int same = 0, mirrored = 0;
            for (int k = 0; k < 3; ++k) {
                const float x = ldf(bones + a * kBone + 0x100 + k * 4), y = ldf(bones + b * kBone + 0x100 + k * 4);
                if (std::abs(x - y) < 1.0f) ++same;
                else if (std::abs(x + y) < 1.0f && std::abs(x) > 10.0f) ++mirrored;
            }
            if (same == 2 && mirrored == 1) out.emplace_back(a, b);
        }
    std::stable_sort(out.begin(), out.end(), [&](auto &x, auto &y) { return depth[x.first] > depth[y.first]; });
    return out;
}

// A bone record is still this fighter's when its own index and its parent link say so (after a battle the memory may hold something else).
bool bone_ok(const Fighter &f, int i) {
    const std::uint32_t b = f.bones + i * kBone;
    return in_ram(b, kBone) && ld32(b + 4) == static_cast<std::uint32_t>(i);
}
void set_scale(const Fighter &f, int i, float s) {
    if (!bone_ok(f, i)) return;
    for (int k = 0; k < 3; ++k) std::memcpy(ps2::g_ram + ((f.bones + i * kBone + 0x110 + k * 4) & 0x1FFFFFFu), &s, 4);
}

void pieces_end(int who);                                // (severed.inc)
int bleed_bone(const Fighter &f, int who, int root);    // (severed.inc)
std::size_t cut_count(const Fighter &f) { return f.lost.size() + f.hanging.size(); }

void restore(Fighter &f, int who, const char *why) {
    if (f.lost.empty() && f.hanging.empty()) return;
    for (int b : f.lost) set_scale(f, b, 1.0f);
    pieces_end(who);  // the fallen and dangling pieces end: the limb is back on the body
    char text[160];
    std::snprintf(text, sizeof text, "fighter %d: %zu limb(s) back (%s)", who, cut_count(f), why);
    say(text);
    f.lost.clear();
    f.hanging.clear();
}

// ---- BLOOD, LIVE (his design 2026-11-30: "LIVE pooling and bleeding out like real life, not a pre-made puddle") ----
// Drawn IN the game's own frame (his rule: no overlays). The EE side (tick -> sim_blood) runs a small simulation in FFX's battle world:
//  - DROPS leave the wound itself each frame: the lost limb's root bone, its position this frame (bone +0x90 row 3, model space) through the
//    actor's model-to-world matrix (actor+0x1F0), so the source follows the fighter as he moves; they fall under gravity (world y is
//    negative upward) to the floor at his feet, with a little sideways scatter. Rate: high at the wound, easing as it clots, stopped by a heal.
//  - THE FLOOR is a height field of 0.6-unit cells (sparse, capped): a landing drop adds its volume; every 2nd frame a cell holding more than
//    a thin film passes part of the excess to its 4 neighbours, so a pool spreads at a rate set by how fast it is fed and stops when the
//    bleeding stops; pools of two fighters meet and merge in the same cells; old blood darkens and slowly dries.
//  - LIMITS so 60 fps holds: 160 drops, 1,600 cells; the whole sim reads ~a dozen floats from the game and writes NOTHING to it.
//  - NOT YET: the battle floor's real shape (slopes, edges): the first version is a flat floor at the fighter's feet. Next: the battle map's
//    walk floor (the field/battle collision mesh, to find) so blood runs downhill and stops at edges.
// The GS side (blood_frame, at vblank on the drawing thread, the only place gs::write is legal, the FFX session's answer 2026-11-30) draws the
// result into the frame and depth buffers the 3D fighters used, depth-tested (GEQUAL) without writing depth, alpha-blended, then puts back every
// register it touched. Ring Gate's picture feed (if on) sees these triangles too, so the blood reaches Minecraft as well: wanted.
// Positions go through FFX's battle camera, the world-to-GS-screen matrix at 0x562810 (LEARNED.md "THE BATTLE CAMERA").
struct BloodVert {
    std::uint32_t x, y, z;  // GS: 12.4 fixed x, y; 24-bit z
    std::uint8_t r, g, b, a;
};
std::mutex g_blood_lock;
std::vector<BloodVert> g_blood;  // triangles, 3 vertices each; replaced every EE frame

constexpr float kCell = 0.6f;          // floor cell, world units (Tidus is about 17 tall: ~6 cm)
constexpr float kFilm = 0.35f;         // volume a cell keeps before it passes blood on (a thin film)
constexpr float kGravity = 0.045f;     // world units per frame^2, downward (+y)
constexpr int kMaxDrops = 160, kMaxCells = 1600;

struct Drop {
    float x, y, z, vx, vy, vz, floor, vol;
};
struct Cell {
    float vol = 0, y = 0;  // y: the floor height where it landed
    int age = 0;           // frames since it was last fed
};
std::vector<Drop> g_drops;
std::unordered_map<std::uint64_t, Cell> g_cells;
std::uint64_t g_blood_rng = 0xB100D5EEDull;  // its own random numbers: blood never changes the limb rolls (g_rng) or the game
int g_sim_frame = 0;

float blood_random() {
    g_blood_rng ^= g_blood_rng >> 12;
    g_blood_rng ^= g_blood_rng << 25;
    g_blood_rng ^= g_blood_rng >> 27;
    return static_cast<float>((g_blood_rng * 0x2545F4914F6CDD1Dull) >> 40) / 16777216.0f;
}
std::uint64_t cell_key(int ix, int iz) { return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(ix)) << 32) | static_cast<std::uint32_t>(iz); }

bool project(const float vp[16], float x, float y, float z, BloodVert &out) {
    const float cx = x * vp[0] + y * vp[4] + z * vp[8] + vp[12], cy = x * vp[1] + y * vp[5] + z * vp[9] + vp[13];
    const float cz = x * vp[2] + y * vp[6] + z * vp[10] + vp[14], cw = x * vp[3] + y * vp[7] + z * vp[11] + vp[15];
    if (!(cw > 0.01f)) return false;
    const float gx = cx / cw, gy = cy / cw, gz = cz / cw;
    if (gx < 0 || gx > 4095 || gy < 0 || gy > 4095 || gz < 0 || gz > 16777215.0f) return false;
    out.x = static_cast<std::uint32_t>(gx * 16.0f);
    out.y = static_cast<std::uint32_t>(gy * 16.0f);
    out.z = static_cast<std::uint32_t>(gz);
    return true;
}

// a point in a fighter's model space (bones' +0x90 row 3) to the world: x A (actor+0x1F0, row vectors)
void model_to_world(std::uint32_t actor, float mx, float my, float mz, float &wx, float &wy, float &wz) {
    float a[16];
    for (int k = 0; k < 16; ++k) a[k] = ldf(actor + 0x1F0 + k * 4);
    wx = mx * a[0] + my * a[4] + mz * a[8] + a[12];
    wy = mx * a[1] + my * a[5] + mz * a[9] + a[13];
    wz = mx * a[2] + my * a[6] + mz * a[10] + a[14];
}

// A WOUND from an ordinary hit (his 19:3x: at Full "no real gore show up": every limb roll on prologue-sized hits is 0 by design, so he saw
// nothing). Full: every damaging hit opens one; Light: hits of 5% of max HP and more. It bleeds blood only (no HP: the HP bleed stays the
// lost limbs'), from a random bone of the body (not a lost one), for 3 s plus 15 s per whole max HP of the hit, harder for bigger hits; a
// heal or the win closes it. Up to 6 open at once per fighter.
// A RANDOM POINT ON THE SKIN: a random skin group of the model (LEARNED.md "THE SKIN BLOCKS": model+0x14, 12 bytes: bone, slot, reference,
// kind, block), one of its vertices (whole list, else the stored weighted list). Our own random numbers (blood_random), never the game's.
Fighter::Skin pick_skin(const Fighter &f) {
    Fighter::Skin s;
    const std::uint32_t model = ld32(f.actor + 0x1CC) & 0x1FFFFFFu;
    if (!in_ram(model, 0x20)) return s;
    const int groups = ld16(model + 8), nb = ld16(model + 0xA);
    const std::uint32_t gp = ld32(model + 0x14) & 0x1FFFFFFu;
    if (groups <= 0 || groups > 512 || !in_ram(gp, groups * 12)) return s;
    for (int tries = 0; tries < 16; ++tries) {
        const std::uint32_t o = gp + static_cast<std::uint32_t>(blood_random() * static_cast<float>(groups)) % groups * 12;
        const int bone = ld16(o), slot = ld16(o + 2), ref = ld16(o + 4);
        const std::uint32_t blk = ld32(o + 8) & 0x1FFFFFFu;
        if (bone >= nb || ref >= nb || !in_ram(blk, 8)) continue;
        bool lost = false;  // (not on a lost or hanging limb: the body's own skin)
        for (int up = bone, guard = 0; up >= 0 && guard < 64 && !lost; ++guard) {
            lost = std::find(f.lost.begin(), f.lost.end(), up) != f.lost.end() || std::find(f.hanging.begin(), f.hanging.end(), up) != f.hanging.end();
            const std::uint32_t p = ld32(f.bones + up * kBone) & 0x1FFFFFFu;
            if (p < f.bones || (p - f.bones) % kBone) break;
            up = static_cast<int>((p - f.bones) / kBone);
        }
        if (lost) continue;
        const int whole = ld16(blk);
        std::uint32_t list = blk + 4, step = 8;
        int count = whole;
        if (count == 0) list = blk + 4 + 2, step = 10, count = ld16(blk + 4);
        if (count <= 0 || count > 4096 || !in_ram(list, count * step)) continue;
        const int k = static_cast<int>(blood_random() * static_cast<float>(count)) % count;
        s.slot = slot, s.vertex = ld16(list + k * step + 6), s.ref = ref, s.bone = bone;
        return s;
    }
    return s;
}
// where that skin point is NOW, in the world (false if the memory no longer holds this model's skin)
bool skin_world(const Fighter &f, const Fighter::Skin &s, float &wx, float &wy, float &wz) {
    if (s.vertex < 0 || !in_ram(f.actor, 0x840)) return false;
    const std::uint32_t buffers = ld32(f.actor + 456) & 0x1FFFFFFu;
    if (!in_ram(buffers + s.slot * 48, 16)) return false;
    const std::uint32_t out = (ld32(buffers + s.slot * 48 + 8) & 0x1FFFFFFu) + static_cast<std::uint32_t>(s.vertex) * 16;
    const std::uint32_t r = f.bones + s.ref * kBone + 0x90;
    if (!in_ram(out, 16) || !in_ram(r, 64)) return false;
    const float x = ldf(out), y = ldf(out + 4), z = ldf(out + 8);
    float R[16];
    for (int k = 0; k < 16; ++k) R[k] = ldf(r + k * 4);
    model_to_world(f.actor, x * R[0] + y * R[4] + z * R[8] + R[12], x * R[1] + y * R[5] + z * R[9] + R[13], x * R[2] + y * R[6] + z * R[10] + R[14], wx, wy, wz);
    return true;
}

void open_wound(Fighter &f, float share) {
    if (g_level <= 0 || (g_level == 1 && share < 0.05f) || !f.bones) return;
    const Fighter::Skin at = pick_skin(f);
    if (at.vertex < 0) return;
    if (f.wounds.size() >= 6) f.wounds.erase(f.wounds.begin());
    f.wounds.push_back({at.bone, 300 + static_cast<int>(900.0f * std::min(1.0f, share)), 0.6f + 3.0f * std::min(1.0f, share),
                        6 + static_cast<int>(54.0f * std::min(1.0f, share * 3.0f)), at});
    // the mark on the body: 1 world unit across for a scratch (~10 cm at ~10 units a metre: a soaked patch, not the cut) up to 3 (~30 cm,
    // blood soaked through a shirt) for a hit of a quarter of max HP and more. (gore43: 0.35-1.4 were 2-3 pixels at the battle camera.)
    if (f.marks.size() >= 24) f.marks.erase(f.marks.begin());
    f.marks.push_back({at, 0, 1.0f + 8.0f * std::min(0.25f, share), static_cast<std::uint32_t>(blood_random() * 16777216.0f)});
    // TEST ONLY (PS2_GORE_TEST_MARKS=<n>; never set in play): n more marks per hit on random skin points, so a test picture surely shows some
    // facing the camera (one mark may sit on the far side of the body, correctly hidden)
    static const int extra = std::atoi(ps2::os::env("PS2_GORE_TEST_MARKS").c_str());
    for (int k = 0; k < extra && k < 20; ++k)
        if (const Fighter::Skin s = pick_skin(f); s.vertex >= 0) {
            if (f.marks.size() >= 24) f.marks.erase(f.marks.begin());
            f.marks.push_back({s, 0, 1.0f + 8.0f * std::min(0.25f, share), static_cast<std::uint32_t>(blood_random() * 16777216.0f)});
        }
    char text[120];
    std::snprintf(text, sizeof text, "wound at bone %d, skin vertex %d/%d (hit %.0f%% of max HP)", at.bone, at.slot, at.vertex, share * 100.0f);
    say(text);
}

void clear_blood() {
    g_drops.clear();
    g_cells.clear();
    std::lock_guard lock(g_blood_lock);
    g_blood.clear();
}

void sim_blood(bool battle) {
    if (!battle) {  // the battle ended (or none): the cleanup clears it
        if (!g_cells.empty() || !g_drops.empty()) clear_blood();
        return;
    }
    ++g_sim_frame;
    // 0. "nothing left": a burst from the middle of the body for its first frames, thrown wide
    for (int i = 0; i < kParty; ++i) {
        Fighter &f = g_f[i];
        if (f.burst <= 0 || !in_ram(f.actor, 0x840) || !bone_ok(f, 1)) continue;
        --f.burst;
        const std::uint32_t m = f.bones + 1 * kBone + 0x90;
        float wx, wy, wz;
        model_to_world(f.actor, ldf(m + 0x30), ldf(m + 0x34), ldf(m + 0x38), wx, wy, wz);
        const float feet = ldf(f.actor + 0x224);
        for (int k = 0; k < 8 && static_cast<int>(g_drops.size()) < kMaxDrops; ++k)
            g_drops.push_back({wx, wy, wz, (blood_random() - 0.5f) * 0.9f, -0.35f * blood_random(), (blood_random() - 0.5f) * 0.9f, feet,
                               0.3f + 0.3f * blood_random()});
    }
    // 0b. WOUNDS from ordinary hits (blood only): each bleeds from its bone, following the fighter, easing as it clots
    for (int i = 0; i < kParty; ++i) {
        Fighter &f = g_f[i];
        if (f.wounds.empty() || !in_ram(f.actor, 0x840)) continue;
        const float feet = ldf(f.actor + 0x224);
        for (auto it = f.wounds.begin(); it != f.wounds.end();) {
            if (--it->frames <= 0 || !bone_ok(f, it->bone)) { it = f.wounds.erase(it); continue; }
            float wx, wy, wz;
            if (!skin_world(f, it->at, wx, wy, wz)) {  // (the bone's origin if the skin point can't be read)
                const std::uint32_t m = f.bones + it->bone * kBone + 0x90;
                model_to_world(f.actor, ldf(m + 0x30), ldf(m + 0x34), ldf(m + 0x38), wx, wy, wz);
            }
            const float rate = it->rate * std::min(1.0f, static_cast<float>(it->frames) / 240.0f);  // the last 4 s slow to a stop
            for (; it->spray > 0 && static_cast<int>(g_drops.size()) < kMaxDrops; --it->spray)  // the spray of the hit: flung out, a little up
                g_drops.push_back({wx, wy, wz, (blood_random() - 0.5f) * 0.6f, -0.25f * blood_random(), (blood_random() - 0.5f) * 0.6f, feet,
                                   0.2f + 0.2f * blood_random()});
            if (blood_random() < rate && static_cast<int>(g_drops.size()) < kMaxDrops)
                g_drops.push_back({wx, wy, wz, (blood_random() - 0.5f) * 0.12f, 0.01f * blood_random(), (blood_random() - 0.5f) * 0.12f, feet,
                                   0.18f + 0.14f * blood_random()});
            ++it;
        }
    }
    // 0c. the marks on the bodies age (spread, then dry)
    for (int i = 0; i < kParty; ++i)
        for (Fighter::Mark &mk : g_f[i].marks) ++mk.age;
    // 1. drops from every open wound
    for (int i = 0; i < kParty; ++i) {
        Fighter &f = g_f[i];
        if (cut_count(f) == 0 || !in_ram(f.actor, 0x840)) continue;
        const float feet = ldf(f.actor + 0x224);
        // rate: a fresh wound gushes, then eases as it clots (to a third after ~10 s); several wounds add up
        const float rate = (0.35f + 0.65f * std::exp(-static_cast<float>(f.pool_age) / 600.0f));
        std::vector<int> from;  // severed: the stump; dangling: the loose joint
        for (int r : f.lost) from.push_back(bleed_bone(f, i, r));
        for (int r : f.hanging) from.push_back(bleed_bone(f, i, r));
        for (int b : from) {
            if (b < 0 || !bone_ok(f, b)) continue;
            const std::uint32_t m = f.bones + b * kBone + 0x90;
            float wx, wy, wz;
            model_to_world(f.actor, ldf(m + 0x30), ldf(m + 0x34), ldf(m + 0x38), wx, wy, wz);
            for (float n = rate; n > 0 && static_cast<int>(g_drops.size()) < kMaxDrops; n -= 1.0f) {
                if (n < 1.0f && blood_random() > n) break;
                g_drops.push_back({wx, wy, wz, (blood_random() - 0.5f) * 0.18f, 0.02f * blood_random(), (blood_random() - 0.5f) * 0.18f, feet,
                                   0.25f + 0.2f * blood_random()});
            }
        }
    }
    // 2. drops fall; a landing one feeds its floor cell
    for (std::size_t k = 0; k < g_drops.size();) {
        Drop &d = g_drops[k];
        d.vy += kGravity;
        d.x += d.vx, d.y += d.vy, d.z += d.vz;
        if (d.y >= d.floor) {
            const int ix = static_cast<int>(std::floor(d.x / kCell)), iz = static_cast<int>(std::floor(d.z / kCell));
            auto it = g_cells.find(cell_key(ix, iz));
            if (it != g_cells.end() || static_cast<int>(g_cells.size()) < kMaxCells) {
                Cell &c = g_cells[cell_key(ix, iz)];
                c.vol += d.vol, c.y = d.floor, c.age = 0;
            }
            d = g_drops.back();
            g_drops.pop_back();
        } else ++k;
    }
    // 3. the floor: spread the excess over a thin film to the 4 neighbours (every 2nd frame), age, dry
    if (g_sim_frame % 2 == 0) {
        std::vector<std::pair<std::uint64_t, float>> give;
        for (auto &[key, c] : g_cells)
            if (c.vol > kFilm) {
                const float share = (c.vol - kFilm) * 0.12f;  // a quarter of this to each side
                c.vol -= share;
                const int ix = static_cast<int>(key >> 32), iz = static_cast<int>(key & 0xFFFFFFFFu);
                const int nx[4] = {1, -1, 0, 0}, nz[4] = {0, 0, 1, -1};
                for (int s = 0; s < 4; ++s) give.emplace_back(cell_key(ix + nx[s], iz + nz[s]), share * 0.25f);
            }
        for (const auto &[key, v] : give) {
            auto it = g_cells.find(key);
            if (it == g_cells.end()) {
                if (static_cast<int>(g_cells.size()) >= kMaxCells) continue;
                const int ix = static_cast<int>(key >> 32), iz = static_cast<int>(key & 0xFFFFFFFFu);
                // a new cell takes its floor height from the neighbour that fed it (flat floor for now)
                float y = 0;
                for (const std::uint64_t n : {cell_key(ix + 1, iz), cell_key(ix - 1, iz), cell_key(ix, iz + 1), cell_key(ix, iz - 1)})
                    if (auto f = g_cells.find(n); f != g_cells.end()) y = f->second.y;
                it = g_cells.emplace(key, Cell{0, y, 0}).first;
            }
            it->second.vol += v;
        }
    }
    for (auto it = g_cells.begin(); it != g_cells.end();) {
        Cell &c = it->second;
        ++c.age;
        if (c.age > 900) c.vol -= 0.0004f;  // drying after ~15 s without fresh blood
        if (c.vol <= 0.02f) it = g_cells.erase(it);
        else ++it;
    }
}

// THE LOOK OF THE BLOOD (2026-11-30 night: "flat red diamonds of one size and colour read as a placeholder, not realistic"). All of it is
// geometry with sub-pixel positions (12.4 GS fixed point), so the port's renderer draws it at his output resolution, not console pixels:
//  - FLOOR: each wet cell is an irregular blob (a 10-sided fan, every edge point pushed in or out by a fixed hash of the cell), sized by how
//    much blood it holds, overlapping its neighbours, so pools grow as uneven splats and merge; the middle is deeper and redder, the rim
//    thinner and darker (Gouraud colour and alpha); fresh blood bright, old blood dark brown-red.
//  - DROPS: round (an 8-sided fan) with their own size (from the drop's volume) and shade (arterial bright to venous dark), a wet highlight
//    in the middle and a darker rim, and a tapered STREAK behind them along their movement while they fall.
float hash01(std::uint64_t v) {
    v ^= v >> 33;
    v *= 0xff51afd7ed558ccdull;
    v ^= v >> 33;
    v *= 0xc4ceb9fe1a85ec53ull;
    v ^= v >> 33;
    return static_cast<float>(v >> 40) / 16777216.0f;
}

BloodVert shade(BloodVert v, int r, int g, int b, int a) {
    v.r = static_cast<std::uint8_t>(std::clamp(r, 0, 255)), v.g = static_cast<std::uint8_t>(std::clamp(g, 0, 255));
    v.b = static_cast<std::uint8_t>(std::clamp(b, 0, 255)), v.a = static_cast<std::uint8_t>(std::clamp(a, 0, 0x80));
    return v;
}

void make_blood() {
    std::vector<BloodVert> tris;
    float vp[16];
    for (int k = 0; k < 16; ++k) vp[k] = ldf(0x562810 + k * 4);
    constexpr int kSplat = 10, kDrop = 8;
    for (const auto &[key, c] : g_cells) {
        const int ix = static_cast<int>(key >> 32), iz = static_cast<int>(key & 0xFFFFFFFFu);
        const float cx = (ix + 0.5f) * kCell, cz = (iz + 0.5f) * kCell, y = c.y - 0.04f;
        const float radius = kCell * (0.6f + 0.8f * std::sqrt(std::min(c.vol, 3.0f)));
        BloodVert mid, rim[kSplat + 1];
        if (!project(vp, cx, y, cz, mid)) continue;
        bool ok = true;
        for (int s = 0; s <= kSplat && ok; ++s) {
            const float ang = 6.2831853f * static_cast<float>(s % kSplat) / kSplat + 0.6f * hash01(key * 7 + 1);
            const float j = 0.65f + 0.7f * hash01(key * 131 + static_cast<std::uint64_t>(s % kSplat));
            ok = project(vp, cx + radius * j * std::cos(ang), y, cz + radius * j * std::sin(ang), rim[s]);
        }
        if (!ok) continue;
        const float dark = std::min(1.0f, static_cast<float>(c.age) / 1200.0f);  // fresh to dried over ~20 s without new blood
        const int a = std::min(0x78, static_cast<int>(0x30 + c.vol * 0x40));
        mid = shade(mid, static_cast<int>(0x78 - 0x40 * dark), static_cast<int>(0x07 - 0x05 * dark), 0x04, a);
        for (int s = 0; s <= kSplat; ++s) rim[s] = shade(rim[s], static_cast<int>(0x48 - 0x22 * dark), 0x03, 0x02, a / 3);
        for (int s = 0; s < kSplat; ++s) tris.insert(tris.end(), {mid, rim[s], rim[s + 1]});
    }
    // THE MARKS ON THE BODIES (LEARNED.md "VISIBLE WOUNDS ... STUDY"; Tom Looman's growing sphere mask, here a soft irregular patch on the
    // screen at a real skin point): it spreads from a third of its size to full over ~15 s (blood soaking through cloth), the middle wet
    // red, the edge darker and thinner, then dries to a dark brown-red over the next ~40 s. DEPTH: drawn at a point a little OUT from the
    // skin (away from its bone): on the side facing the camera that point is nearer than the skin and passes the depth test; on the far side
    // it is behind the body and stays hidden, as a real stain would.
    for (int i = 0; i < kParty; ++i) {
        const Fighter &f = g_f[i];
        if (f.marks.empty() || !in_ram(f.actor, 0x840)) continue;
        for (const Fighter::Mark &mk : f.marks) {
            float wx, wy, wz;
            if (!skin_world(f, mk.at, wx, wy, wz) || !bone_ok(f, mk.at.bone)) continue;
            const std::uint32_t bm = f.bones + mk.at.bone * kBone + 0x90;
            float bx, by, bz;
            model_to_world(f.actor, ldf(bm + 0x30), ldf(bm + 0x34), ldf(bm + 0x38), bx, by, bz);
            float ox = wx - bx, oy = wy - by, oz = wz - bz;
            const float ol = std::sqrt(ox * ox + oy * oy + oz * oz);
            if (ol > 1e-4f) ox /= ol, oy /= ol, oz /= ol;
            const float grow = std::min(1.0f, static_cast<float>(mk.age) / 900.0f), dry = std::clamp((static_cast<float>(mk.age) - 900.0f) / 2400.0f, 0.0f, 1.0f);
            const float radius = mk.size * (0.33f + 0.67f * std::sqrt(grow));
            BloodVert mid, at;
            if (!project(vp, wx + ox * 0.12f, wy + oy * 0.12f, wz + oz * 0.12f, mid) || !project(vp, wx, wy, wz, at)) continue;
            // the patch's size on screen: the LONGEST of a world-radius step along x, y and z (gore42: a step along x alone was ~1 pixel
            // because the battle camera looked almost straight down x)
            float rs = 0;
            for (int axis = 0; axis < 3; ++axis) {
                BloodVert e;
                if (project(vp, wx + (axis == 0 ? radius : 0.0f), wy + (axis == 1 ? radius : 0.0f), wz + (axis == 2 ? radius : 0.0f), e))
                    rs = std::max(rs, std::hypot(static_cast<float>(e.x) - static_cast<float>(at.x), static_cast<float>(e.y) - static_cast<float>(at.y)));
            }
            if (g_trace && &mk == &f.marks.front() && mk.age % 60 == 1)
                std::fprintf(g_trace, "frame %llu MARK fighter %d vertex %d/%d world %.2f %.2f %.2f out-of-skin %.2f screen %u,%u z %u radius %.1f px\n",
                             static_cast<unsigned long long>(ps2::frame_count()), i, mk.at.slot, mk.at.vertex, wx, wy, wz, ol, mid.x / 16, mid.y / 16,
                             mid.z, rs / 16);
            if (rs < 8.0f) continue;  // under half a pixel: nothing to see
            constexpr int kPatch = 12;
            BloodVert rim[kPatch + 1];
            for (int s = 0; s <= kPatch; ++s) {
                const float ang = 6.2831853f * static_cast<float>(s % kPatch) / kPatch + 0.5f * hash01(mk.seed);
                const float j = 0.6f + 0.6f * hash01(static_cast<std::uint64_t>(mk.seed) * 131 + static_cast<std::uint64_t>(s % kPatch));
                rim[s] = mid;
                rim[s].x = static_cast<std::uint32_t>(static_cast<float>(mid.x) + rs * j * std::cos(ang));
                rim[s].y = static_cast<std::uint32_t>(static_cast<float>(mid.y) + rs * j * 0.9f * std::sin(ang));
                rim[s] = shade(rim[s], static_cast<int>(0x50 - 0x18 * dry), static_cast<int>(0x05 + 0x04 * dry), 0x03, 0x30);
            }
            const BloodVert c = shade(mid, static_cast<int>(0x88 - 0x40 * dry), static_cast<int>(0x08 + 0x06 * dry), static_cast<int>(0x05 + 0x02 * dry), 0x70);
            for (int s = 0; s < kPatch; ++s) tris.insert(tris.end(), {c, rim[s], rim[s + 1]});
        }
    }
    for (const Drop &d : g_drops) {
        BloodVert c, edge, tail;
        if (!project(vp, d.x, d.y, d.z, c)) continue;
        const float rw = 0.05f + 0.10f * d.vol;  // world units (a drop of ~5-10 mm at ~10 units a metre)
        if (!project(vp, d.x + rw, d.y, d.z, edge)) continue;
        const float rs = std::max(10.0f, std::hypot(static_cast<float>(edge.x) - c.x, static_cast<float>(edge.y) - c.y));  // radius, 1/16 GS px
        const float tone = hash01(static_cast<std::uint64_t>(d.vol * 1e6f));  // each drop its own shade, the same every frame
        const int r = static_cast<int>(0xA8 - 0x50 * tone), hi = r + 0x30;
        // the streak: from where the drop was a few frames ago, tapering to its two sides
        if (project(vp, d.x - d.vx * 1.5f, d.y - d.vy * 1.5f, d.z - d.vz * 1.5f, tail)) {
            const float dx = static_cast<float>(c.x) - tail.x, dy = static_cast<float>(c.y) - tail.y, dl = std::hypot(dx, dy);
            if (dl > rs) {
                BloodVert s1 = c, s2 = c;
                const float px = -dy / dl * rs * 1.0f, py = dx / dl * rs * 1.0f;
                s1.x = static_cast<std::uint32_t>(c.x + px), s1.y = static_cast<std::uint32_t>(c.y + py);
                s2.x = static_cast<std::uint32_t>(c.x - px), s2.y = static_cast<std::uint32_t>(c.y - py);
                tris.insert(tris.end(), {shade(tail, r - 0x20, 0x04, 0x03, 0x08), shade(s1, r, 0x06, 0x04, 0x50), shade(s2, r, 0x06, 0x04, 0x50)});
            }
        }
        BloodVert mid = shade(c, hi, 0x18, 0x12, 0x78), ring[kDrop + 1];
        for (int s = 0; s <= kDrop; ++s) {
            const float ang = 6.2831853f * static_cast<float>(s % kDrop) / kDrop;
            ring[s] = shade(c, r - 0x30, 0x03, 0x02, 0x70);
            ring[s].x = static_cast<std::uint32_t>(c.x + rs * std::cos(ang)), ring[s].y = static_cast<std::uint32_t>(c.y + rs * std::sin(ang));
        }
        for (int s = 0; s < kDrop; ++s) tris.insert(tris.end(), {mid, ring[s], ring[s + 1]});
    }
    std::lock_guard lock(g_blood_lock);
    g_blood.swap(tris);
}

// GS side: the last 3D (depth-tested) draw's buffers, from the chained draw callback
const ps2::gs::DrawTap *g_prev_tap = nullptr;
std::uint64_t g_scene_frame = 0, g_scene_zbuf = 0, g_scene_offset = 0, g_scene_scissor = 0;
bool g_scene_seen = false, g_injecting = false;

void blood_draw(const ps2::gs::State &s, const ps2::gs::Vertex *v, int count) {
    if (!g_injecting) {
        const std::uint64_t attr = (s.prmodecont & 1u) ? s.prim : ((s.prim & 7u) | (s.prmode & ~7ull));
        const ps2::gs::Context &c = s.ctx[(attr >> 9) & 1u];
        if (((c.test >> 16) & 1u) && !((c.zbuf >> 32) & 1u)) {  // depth test on, depth written: the 3D scene
            g_scene_frame = c.frame, g_scene_zbuf = c.zbuf, g_scene_offset = c.xyoffset, g_scene_scissor = c.scissor;
            g_scene_seen = true;
        }
    }
    if (g_prev_tap && g_prev_tap->draw) g_prev_tap->draw(s, v, count);  // (Ring Gate's feed sees our blood too)
}

void blood_frame(std::uint64_t frame) {
    std::vector<BloodVert> tris;
    {
        std::lock_guard lock(g_blood_lock);
        tris = g_blood;
    }
    if (!tris.empty() && g_scene_seen) {
        namespace gs = ps2::gs;
        gs::State &s = gs::g_state;
        const gs::Context saved = s.ctx[0];
        const std::uint64_t prim = s.prim, prmodecont = s.prmodecont, rgbaq = s.rgbaq, dthe = s.dthe, pabe = s.pabe, colclamp = s.colclamp;
        g_injecting = true;
        gs::write(0x1A, 1);                                   // PRMODECONT: attributes from PRIM
        gs::write(0x4C, g_scene_frame);                       // FRAME_1 = the 3D scene's
        gs::write(0x4E, g_scene_zbuf | (1ull << 32));         // ZBUF_1, depth not written (ZMSK)
        gs::write(0x18, g_scene_offset);                      // XYOFFSET_1
        gs::write(0x40, g_scene_scissor);                     // SCISSOR_1
        gs::write(0x47, (1ull << 16) | (2ull << 17));         // TEST_1: no alpha test, depth test GEQUAL
        gs::write(0x42, 0x44);                                // ALPHA_1: (Cs - Cd) * As + Cd
        gs::write(0x45, 0);                                   // DTHE off
        gs::write(0x49, 0);                                   // PABE off
        gs::write(0x46, 1);                                   // COLCLAMP on
        gs::write(0x00, 3u | (1u << 3) | (1u << 6));          // PRIM: triangles, Gouraud, blended, context 1, untextured
        for (const BloodVert &bv : tris) {
            const std::uint64_t q = 0x3F800000ull << 32;      // Q = 1.0
            gs::write(0x01, q | (static_cast<std::uint64_t>(bv.a) << 24) | (static_cast<std::uint64_t>(bv.b) << 16) | (static_cast<std::uint64_t>(bv.g) << 8) | bv.r);  // its colour (fresh red .. dried dark)
            gs::write(0x05, (static_cast<std::uint64_t>(bv.z) << 32) | ((bv.y & 0xFFFFu) << 16) | (bv.x & 0xFFFFu));     // XYZ2
        }
        // every register touched goes back to what the game had
        gs::write(0x4C, saved.frame);
        gs::write(0x4E, saved.zbuf);
        gs::write(0x18, saved.xyoffset);
        gs::write(0x40, saved.scissor);
        gs::write(0x47, saved.test);
        gs::write(0x42, saved.alpha);
        gs::write(0x45, dthe);
        gs::write(0x49, pabe);
        gs::write(0x46, colclamp);
        gs::write(0x1A, prmodecont);
        gs::write(0x00, prim);
        gs::write(0x01, rgbaq);
        g_injecting = false;
    }
    g_scene_seen = false;
    if (g_prev_tap && g_prev_tap->frame) g_prev_tap->frame(frame);
}

const ps2::gs::DrawTap g_blood_tap{blood_draw, blood_frame};

#include "ragdoll.inc"  // (ours, 2026-11-30) live ragdolls on the game's own KO (that file says how)
#include "severed.inc"  // (ours, 2026-11-30 night) severed limbs that fall and stay, partial cuts that dangle (that file says how)

// "NOTHING LEFT" (his rule 2026-11-30: full-body destruction is the ONE gore that goes with a death, "only on a hit the game's own damage
// already makes lethal, dying through the game's own death step"). So it never kills anyone: it only follows the game's own KO (dead bit set by
// the game, its death step already run, so Auto-Life, KO and Raise work as ever), at Full only, when the killing blow alone was at least the
// whole max HP (the overkill of Overdrives and boss smashes), with the usual chance for that size. The body's root bone (0) is folded away,
// which takes every bone with it, and a burst of blood is thrown from the middle of the body. The game's revive brings the body back.
void full_body(int who, Fighter &f, bool dead) {
    if (f.destroyed && !dead) {
        set_scale(f, 0, 1.0f);
        f.destroyed = false;
        char text[80];
        std::snprintf(text, sizeof text, "fighter %d: body back (revived)", who);
        say(text);
        return;
    }
    if (g_level >= 2 && dead && !f.dead && !f.destroyed && f.bones && f.last_share >= 1.0f) {
        const float p = chance(f.last_share), roll = next_random();
        if (g_trace) std::fprintf(g_trace, "frame %llu KO fighter %d killing blow %.3f of max HP, nothing-left chance %.4f roll %.4f\n",
                                  static_cast<unsigned long long>(ps2::frame_count()), who, f.last_share, p, roll);
        if (roll < p) {
            f.destroyed = true;
            f.burst = 40;
            char text[120];
            std::snprintf(text, sizeof text, "fighter %d: nothing left (killing blow %.0f%% of max HP)", who, f.last_share * 100.0f);
            say(text);
        }
    }
    if (f.destroyed) set_scale(f, 0, kGone);  // held every frame, as the limbs
}

// BLEED (his rule: "bleed ticks on the character's own turn and NEVER kills: HP floor 1"). His own turn: everyone's CTB counter (+0x308)
// counts down, and when a fighter acts the game sets his back up to base x the action's rank (LEARNED.md CTB), so a RISE of his counter is the
// end of his own turn, the moment FFX's own Poison ticks too. Then, while a limb is lost: 3% of max HP per open wound (at least 1), never below
// 1 HP, written through the game's OWN stat path (SET 0x1D59E8, stat 0 = HP, target = his index, value = the new HP), queued for the game's
// thread (request_guest_call), as the FFX session's Steve-kill fix does: no raw HP writes. Our tick's HP drop is not taken for a new hit (bled_to).
// A heal (HP up) restores the limb and so stops the bleed; KO'd fighters don't bleed.
void bleed(int who, Fighter &f, std::int32_t hp, std::int32_t max, bool dead, std::uint8_t ctb) {
    const bool turn_ended = ctb > f.ctb;
    f.ctb = ctb;
    if (g_level <= 0 || dead || cut_count(f) == 0 || !turn_ended || hp <= 1 || f.bled_to >= 0) return;
    // a severed limb 3% of max HP, a dangling one 2% (a partial cut bleeds less)
    const float share = 0.03f * static_cast<float>(f.lost.size()) + 0.02f * static_cast<float>(f.hanging.size());
    const std::int32_t loss = std::max<std::int32_t>(1, static_cast<std::int32_t>(share * static_cast<float>(max)));
    const std::int32_t to = std::max<std::int32_t>(1, hp - loss);  // never kills
    f.bled_to = to;
    ps2::request_guest_call(0x1D59E8u, static_cast<std::uint32_t>(who), 0u, static_cast<std::uint32_t>(who), static_cast<std::uint32_t>(to), nullptr, nullptr);
    char text[120];
    std::snprintf(text, sizeof text, "fighter %d: bleeds %d -> %d HP (his turn ended, %zu wound(s))", who, hp, to, cut_count(f));
    say(text);
}

void trace_frame(std::uint32_t base) {
    std::uint64_t h = 1469598103934665603ull;
    const auto mix = [&h](std::uint32_t v) {
        for (int k = 0; k < 4; ++k) h = (h ^ ((v >> (k * 8)) & 0xFF)) * 1099511628211ull;
    };
    for (int i = 0; i < kCount; ++i) {
        const std::uint32_t c = base + i * kRecord;
        mix(ld32(c + 0x27C));
        mix(ld8(c + 0x308));
        mix(ld8(c + 0xA8F));
        mix(ld16(c + 0x2B2));
        mix(ld8(c + 0xA80));
        mix(ld8(c + 0xA84));
    }
    std::fprintf(g_trace, "frame %llu %016llX\n", static_cast<unsigned long long>(ps2::frame_count()), static_cast<unsigned long long>(h));
}

// A LIMB CUT (a gore roll passed, or the test switch): see the "1:1 gore" rule inside. Visual + the bleed list only; no game state.
void cut_limb(int i, Fighter &f, std::int32_t hit, std::int32_t max) {
    // next limb: arms first, the side picked from the hit's size (deterministic, so a replay loses the same arm)
    const std::size_t pairs = std::min<std::size_t>(f.limbs.size(), g_level >= 2 ? 2 : 1);
    // "1:1 gore" (his rule): a limb first hangs from a loose joint (partial cut); a later cut on a hanging limb severs it and it
    // falls to the floor as its own piece (severed.inc). Hanging limbs are severed before a new limb is cut.
    auto has = [](const std::vector<int> &v, int x) { return std::find(v.begin(), v.end(), x) != v.end(); };
    int sever = -1, hang = -1;
    for (std::size_t p = 0; p < pairs && sever < 0; ++p)
        for (const int x : {f.limbs[p].first, f.limbs[p].second})
            if (has(f.hanging, x)) { sever = x; break; }
    for (std::size_t p = 0; p < pairs && sever < 0 && hang < 0; ++p) {
        const auto [a, b] = f.limbs[p];
        const bool cut_a = has(f.lost, a) || has(f.hanging, a), cut_b = has(f.lost, b) || has(f.hanging, b);
        if (cut_a && cut_b) continue;
        hang = cut_a ? b : cut_b ? a : ((hit & 1) ? a : b);
    }
    char text[160];
    if (sever >= 0) {
        f.hanging.erase(std::find(f.hanging.begin(), f.hanging.end(), sever));
        for (Piece &pc : g_pieces[i].piece)  // the dangling chain ends; the whole limb falls
            if (pc.on && pc.dangle && in_branch(f, pc.root, sever)) pc.on = false;
        f.lost.push_back(sever);
        piece_start(i, f, sever, false);  // (no free piece slot: the scale fold below hides it instead)
        std::snprintf(text, sizeof text, "fighter %d: hit for %d of %d max HP: hanging limb at bone %d severed", i, hit, max, sever);
        say(text);
    } else if (hang >= 0) {
        const int joint = limp_joint(f, hang);
        if (joint >= 0 && piece_start(i, f, joint, true)) {
            f.hanging.push_back(hang);
            std::snprintf(text, sizeof text, "fighter %d: hit for %d of %d max HP: limb at bone %d cut partway", i, hit, max, hang);
        } else {  // no loose joint to hang from: cut off at once
            f.lost.push_back(hang);
            piece_start(i, f, hang, false);  // (no free piece slot: the scale fold below hides it instead)
            std::snprintf(text, sizeof text, "fighter %d: hit for %d of %d max HP: limb at bone %d lost", i, hit, max, hang);
        }
        say(text);
    }
}

void tick() {
    const std::uint32_t base = ld32(kFighters) & 0x1FFFFFFu;
    if (!in_ram(base, kCount * kRecord)) {
        if (g_level > 0) sim_blood(false);
        for (Fighter &f : g_f) f = Fighter{};  // no battle: forget (the bones are no longer theirs; nothing written)
        for (int w = 0; w < kParty; ++w) pieces_end(w);
        return;
    }
    if (g_trace) trace_frame(base);
    // TEST ONLY (PS2_GORE_TEST_KO=<frame>:<fighter>; never set in play): at that frame the fighter is KO'd through the game's OWN path, its stat
    // SET function 0x1D59E8 (HP to 0, then stat 242 DEATH = the death step 0x1C5D08), as the FFX session's Steve-kill fix does, so a test fight
    // reaches a KO without waiting for a fiend strong enough. This is the one place this file changes game state, and only in a test.
    static const std::string test_ko = ps2::os::env("PS2_GORE_TEST_KO");
    if (!test_ko.empty()) {
        static const unsigned long long ko_frame = std::strtoull(test_ko.c_str(), nullptr, 10);
        static const std::uint32_t ko_who = test_ko.find(':') != std::string::npos ? std::atoi(test_ko.c_str() + test_ko.find(':') + 1) : 0;
        if (ps2::frame_count() == ko_frame) {
            ps2::request_guest_call(0x1D59E8u, ko_who, 0u, ko_who, 0u, nullptr, nullptr);
            ps2::request_guest_call(0x1D59E8u, ko_who, 242u, ko_who, 1u, nullptr, nullptr);
            say("TEST: a KO through the game's own death step was asked for");
        }
    }
    // TEST ONLY (PS2_GORE_TEST_REVIVE=<frame>:<fighter>): a revive through the game's own stat path (HP set above 0 clears the dead bit, as its
    // own Life does: LEARNED.md), so a test can see a destroyed body or a ragdoll come back.
    static const std::string test_rv = ps2::os::env("PS2_GORE_TEST_REVIVE");
    if (!test_rv.empty()) {
        static const unsigned long long rv_frame = std::strtoull(test_rv.c_str(), nullptr, 10);
        static const std::uint32_t rv_who = test_rv.find(':') != std::string::npos ? std::atoi(test_rv.c_str() + test_rv.find(':') + 1) : 0;
        if (ps2::frame_count() == rv_frame) {
            ps2::request_guest_call(0x1D59E8u, rv_who, 0u, rv_who, 300u, nullptr, nullptr);
            say("TEST: a revive (HP 300) through the game's own stat path was asked for");
        }
    }
    if (g_level <= 0 && !g_ragdoll_on) return;  // (ragdolls have their own toggle: they run with gore off too)

    bool fiends = false, fiend_up = false;
    for (int i = kFiendFirst; i < kCount; ++i) {
        const std::uint32_t c = base + i * kRecord;
        if (ld8(c + 0xA80) && static_cast<std::int32_t>(ld32(c + 0x240)) > 0) {
            fiends = true;
            if (!(ld16(c + 0x2B2) & 1)) fiend_up = true;
        }
    }

    for (int i = 0; i < kParty; ++i) {
        Fighter &f = g_f[i];
        const std::uint32_t c = base + i * kRecord;
        const std::uint32_t actor = ld32(c) & 0x1FFFFFFu;
        const bool fighting = ld8(c + 0xA80) != 0;
        const std::int32_t hp = static_cast<std::int32_t>(ld32(c + 0x27C)), max = static_cast<std::int32_t>(ld32(c + 0x240));
        const bool dead = (ld16(c + 0x2B2) & 1) != 0;
        if (!fighting || !in_ram(actor, 0x840) || max <= 0) {
            restore(f, i, "left the battle");
            pieces_end(i);
            g_rag[i].on = false;
            f = Fighter{};
            continue;
        }
        if (actor != f.actor) {  // a new battle or a member swapped in: learn his skeleton, start from his HP now
            restore(f, i, "a new actor");
            pieces_end(i);
            g_rag[i].on = false;
            f = Fighter{};
            f.actor = actor;
            const std::uint32_t model = ld32(actor + 0x1CC) & 0x1FFFFFFu, bones = ld32(actor + 0x320) & 0x1FFFFFFu;
            const int n = in_ram(model, 0x20) ? ld16(model + 0xA) : 0;
            if (n > 0 && n <= 256 && in_ram(bones, n * kBone)) {
                f.bones = bones;
                f.limbs = find_limbs(bones, n);
            }
            f.hp = hp;
            f.dead = dead;
            char text[160];
            int at = std::snprintf(text, sizeof text, "fighter %d: actor %08X, %d bones, limb pairs:", i, actor, n);
            for (const auto &[a, b] : f.limbs)
                if (at > 0 && at < static_cast<int>(sizeof text) - 16) at += std::snprintf(text + at, sizeof text - at, " %d/%d", a, b);
            say(text);
            continue;
        }
        if (cut_count(f) > 0) {
            if (f.dead && !dead) restore(f, i, "back from KO");
            else if (!dead && hp > f.hp) restore(f, i, "healed");
            else if (fiends && !fiend_up) restore(f, i, "the fight is won");
        }
        if ((!dead && hp > f.hp) || (fiends && !fiend_up)) f.wounds.clear();  // a heal or the win closes the wounds (pools stay till the battle ends)
        const bool bled = f.bled_to >= 0 && hp == f.bled_to;  // our own bleed tick landing (the game set the HP we asked for)
        if (bled || hp > f.hp) f.bled_to = -1;
        if (hp < f.hp && !bled) f.last_share = static_cast<float>(f.hp - hp) / static_cast<float>(max);  // (a lethal hit too: the ragdoll's push)
        if (g_level > 0 && !bled && !dead && !f.dead && hp < f.hp && f.bones) {
            const std::int32_t hit = f.hp - hp;
            const float share = static_cast<float>(hit) / static_cast<float>(max), p = chance(share), roll = next_random();
            open_wound(f, share);
            if (g_trace) std::fprintf(g_trace, "frame %llu HIT fighter %d %.3f of max HP, chance %.4f roll %.4f\n",
                                      static_cast<unsigned long long>(ps2::frame_count()), i, share, p, roll);
            if (roll < p) cut_limb(i, f, hit, max);
        }
        // TEST ONLY (PS2_GORE_TEST_CUT=<frame>:<fighter>[,<frame>:<fighter>...]; never set in play): a limb cut at that frame as if a roll
        // passed, so a test sees a limb hang and then fall off without waiting for two big hits. Gore's own state only (no game state).
        static const std::string test_cut = ps2::os::env("PS2_GORE_TEST_CUT");
        if (!test_cut.empty() && g_level > 0 && !dead && f.bones)
            for (std::size_t at = 0; at < test_cut.size();) {
                const unsigned long long fr = std::strtoull(test_cut.c_str() + at, nullptr, 10);
                const std::size_t colon = test_cut.find(':', at), comma = test_cut.find(',', at);
                if (colon != std::string::npos && fr == ps2::frame_count() && std::atoi(test_cut.c_str() + colon + 1) == i) {
                    say("TEST: a limb cut was asked for");
                    cut_limb(i, f, 1, max);
                }
                if (comma == std::string::npos) break;
                at = comma + 1;
            }
        for (int b : f.lost)  // held every frame (the game resets scale when a new motion starts); a limb with its own piece is drawn by it
            if (!piece_of(i, b)) set_scale(f, b, kGone);
        f.pool_age = cut_count(f) == 0 ? 0 : f.pool_age + 1;
        bleed(i, f, hp, max, dead, ld8(c + 0x308));
        full_body(i, f, dead);
        if (!f.destroyed) rag_tick(i, f, dead, f.dead, f.last_share);
        pieces_tick(i, f);  // after the ragdoll: the pieces own their bones
        f.hp = hp;
        f.dead = dead;
    }
    if (g_level > 0) sim_blood(std::any_of(std::begin(g_f), std::begin(g_f) + kParty, [](const Fighter &f) { return f.actor != 0; }));  // (no one fighting = the battle is over: cleared)
    if (g_level > 0) make_blood();
    if (g_trace) std::fflush(g_trace);
}

// ---- THE SETTINGS IN FFX'S OWN CONFIG MENU (his rule: menus inside the game, never F1 or an overlay) ----
// LEARNED.md "THE CONFIG PAGE, FOUND": the page setup 0x233108 stores the item COUNT at 0x677C2C and the item LIST (record pointers) at
// 0x677C30. The game's tables hold three item records the US page never lists (0x322BA0, 0x322CF0, 0x322D50: other versions / pads).
// "Gore" = record 0x322BA0, "Ragdolls" = record 0x322CF0: after the setup we point the page at a list of its own items plus these two, and
// their READ / WRITE functions (2322B0 / 2322F8 and 2326F0 / 232738, only ever reached through these records) are REPLACED so they read and
// write our own files (gore.txt, ragdoll.txt: first line only, the notes below it kept), NEVER the save's config word (mods never break
// saves). Hooks on built-in code: games\ffx-builtin-hooks.txt (eerecomp --hooks, the FFX session's generator). A record's value (+8) is the
// chosen column: 0 = the first (ON), 1 = the second (OFF), as the game's own ON/OFF items; +12 is set to 1 by the game's own reads, so here too.
// PS2_GORE_MENU=0 leaves the page as the game has it.
constexpr std::uint32_t kCfgCount = 0x677C2C, kCfgList = 0x677C30, kGoreRec = 0x322BA0, kRagRec = 0x322CF0;
constexpr std::uint32_t kListArea = 0x322D80;  // the page lists' own area (only 0x233108 reads it, and only to pick one): our list goes here
// our two records live at the end of that same area (0x98 bytes: the list needs at most 10 + 2 + 1 words = 0x34, the records 2 x 0x30)
constexpr std::uint32_t kGoreCopy = 0x322DB8, kRagCopy = 0x322DE8;
std::vector<std::uint32_t> g_rec_pristine;  // the two spare records as the game has them (copied once)
bool g_area_dirty = false;  // our list / copies are in the page-list area (put back before the next init)
constexpr std::uint32_t kText = 0xB01624;  // Config strings 14-19: six "None" (texts 7-9), 7 bytes apart (4 letters, 0x00, 0x47, 0x00: seen in RAM)
std::vector<std::uint8_t> g_text_pristine;  // those 42 bytes as the game had them
// THE 9TH ROW: the US page shows 8 rows and never scrolls (moving its layout origins moved the labels but not the choices: gore20/21).
// So the LIST scrolls instead: the page always gets 8 items, a window of the 9 (the game's 8 + Gore), and the window moves when the
// cursor (0x677C28) wraps past the bottom or the top. Safe because FFX applies each setting the moment it changes (write watch, frame
// 4511), not when the page closes, so an item outside the window loses nothing.
constexpr std::uint32_t kCursor = 0x677C28;
std::vector<std::uint32_t> g_items;  // the page's 9 items in order (set at the page build)
int g_window = 0, g_last_cursor = 0;
void config_window(int start);
std::string g_game_dir;
std::vector<std::uint32_t> g_lists_pristine;  // the four lists as the game had them (copied at the first setup, before anything is written)

void st32(std::uint32_t a, std::uint32_t v) { std::memcpy(ps2::g_ram + (a & 0x1FFFFFFu), &v, 4); }

// first line of <game dir>/<name> = value, the rest of the file (the notes for him) kept
void write_setting(const char *name, int value) {
    if (g_game_dir.empty()) return;
    const std::string path = g_game_dir + "/" + name;
    std::string rest;
    if (std::FILE *f = std::fopen(path.c_str(), "rb")) {
        char buf[4096];
        std::size_t n = std::fread(buf, 1, sizeof buf, f);
        std::fclose(f);
        std::string all(buf, n);
        const std::size_t nl = all.find('\n');
        rest = nl == std::string::npos ? std::string() : all.substr(nl + 1);
    }
    if (std::FILE *f = std::fopen(path.c_str(), "wb")) {
        std::fprintf(f, "%d\r\n%s", value, rest.c_str());
        std::fclose(f);
    }
}

void set_level(int level) {
    g_level = std::clamp(level, 0, 2);
    g_peak = g_level >= 2 ? 0.60f : 0.30f;
}

void config_hooks() {
    namespace hk = ps2::hooks;
    // WHEN (the FFX session's replay, 21:3x, and the setup's own log): 0x233108 (the page's INIT: picks the list, then applies the settings
    // through every item, j 0x232090) runs whenever the main menu opens AND at a new game; 0x2331A8 (the page's BUILD: reads the count
    // and list to make its rows) runs only when he actually enters the Config page (page table 0x322E18: 232A50, 2330C0, 233108,
    // 2331A8, 233268, 233290). So: BEFORE every init, the page-list area is put back exactly as the game had it (the game's own lists, the
    // defaults pass and the RAM all as in the plain game); BEFORE the build, our list and our record copies go in.
    hk::on(0x233108u, hk::Mode::before, [](ps2::Cpu &, hk::Original &) {
        if (g_lists_pristine.empty()) {  // (the very first init: the area is still the game's own)
            for (std::uint32_t a = kListArea; a < kListArea + 0x98; a += 4) g_lists_pristine.push_back(ld32(a));
            for (std::uint32_t a = 0; a < 0x30; a += 4) g_rec_pristine.push_back(ld32(kGoreRec + a));
            for (std::uint32_t a = 0; a < 0x30; a += 4) g_rec_pristine.push_back(ld32(kRagRec + a));
        } else if (g_area_dirty) {
            for (std::size_t i = 0; i < g_lists_pristine.size(); ++i) st32(kListArea + static_cast<std::uint32_t>(i) * 4, g_lists_pristine[i]);
            if (!g_text_pristine.empty()) std::memcpy(ps2::g_ram + kText, g_text_pristine.data(), g_text_pristine.size());
        }
        g_area_dirty = false;
    });
    hk::on(0x2331A8u, hk::Mode::before, [](ps2::Cpu &c, hk::Original &) {
        if (g_lists_pristine.empty() || g_rec_pristine.size() != 24) return;  // (no init seen yet: leave the page as it is)
        const std::uint32_t list = ld32(kCfgList) & 0x1FFFFFFu, count = ld32(kCfgCount);
        if (list < kListArea || list >= kListArea + 0x98 || count == 0 || count > 10) return;  // not one of the four known lists: leave it
        g_area_dirty = true;
        std::vector<std::uint32_t> items;
        for (std::uint32_t i = 0; i < count; ++i) items.push_back(g_lists_pristine[(list - kListArea) / 4 + i]);
        // OUR OWN COPY of the spare record 0x322BA0 (the FFX session's replay, 21:3x: hooking the game's records themselves changed the game:
        // a new game writes its default settings through those records' WRITE functions too). The copy carries the record's text numbers
        // (7, 8, 9) and functions (2322B0 / 2322F8); the hooks act only when called with the copy's address. ONE entry, "Gore" ON/OFF
        // (gore at Full + ragdolls / neither): the other spare record (0x322CF0) has no texts in the US text block (its numbers 0x23-0x25
        // run past its end into other data), so "Ragdolls" and the Light level stay in ragdoll.txt / gore.txt for now (22:4x).
        for (std::uint32_t k = 0; k < 12; ++k) st32(kGoreCopy + k * 4, g_rec_pristine[k]);
        items.push_back(kGoreCopy);
        st32(kGoreCopy + 12, 1), st32(kGoreCopy + 8, g_level > 0 ? 0u : 1u);  // (its shown choice: the build only reads the window's items)
        if (items.size() == 9) {  // the US page: 8 rows on screen, so a window of 8 that scrolls (config_scroll)
            g_items = items;
            config_window(0);
            g_last_cursor = static_cast<std::int8_t>(ld8(kCursor));
        } else {  // (other pads' longer lists: the whole list, as before)
            g_items.clear();
            for (std::size_t i = 0; i < items.size(); ++i) st32(kListArea + static_cast<std::uint32_t>(i) * 4, items[i]);
            st32(kListArea + static_cast<std::uint32_t>(items.size()) * 4, 0);
            st32(kCfgList, kListArea);
            st32(kCfgCount, static_cast<std::uint32_t>(items.size()));
        }
        // THE TEXT: texts 7, 8, 9 are the Config strings 14-19 (text t = strings 2t, 2t+1: label, help), six "None" of 4 letters each, each
        // ending in 0x47 (FFX's US text: letter = ASCII + 15, 0x3A space). Written only if they are still those six "None", 4 letters each
        // (no string grows: the game walks the strings), restored before the next init like the list.
        static const char *kOurs[6] = {"Gore", "Gore", "ON  ", "On  ", "OFF ", "Off "};  // (label, help) x 3; 4 letters each
        if (g_text_pristine.empty()) {
            bool nones = true;
            for (int s = 0; s < 6 && nones; ++s) {
                const std::uint32_t at = kText + s * 7;
                nones = ld8(at) == 'N' + 15 && ld8(at + 1) == 'o' + 15 && ld8(at + 2) == 'n' + 15 && ld8(at + 3) == 'e' + 15 && ld8(at + 4) == 0x00 && ld8(at + 5) == 0x47;
            }
            if (nones) g_text_pristine.assign(ps2::g_ram + kText, ps2::g_ram + kText + 6 * 7);
        }
        if (!g_text_pristine.empty())
            for (int s = 0; s < 6; ++s)
                for (int k = 0; k < 4; ++k) {
                    const char ch = kOurs[s][k];
                    ps2::g_ram[kText + s * 7 + k] = static_cast<std::uint8_t>(ch == ' ' ? 0x3A : ch + 15);
                }
        std::fprintf(stderr, "[gore] Config page: %u items + Gore%s (frame %llu)\n", count, g_text_pristine.empty() ? " (text not found: shows None)" : "",
                     static_cast<unsigned long long>(ps2::frame_count()));
        (void)c;
    });
    hk::on(0x2322B0u, hk::Mode::replace, [](ps2::Cpu &c, hk::Original &original) {  // READ: the shown choice from our settings
        const std::uint32_t rec = c.r[4].w[0] & 0x1FFFFFFu;
        if (rec != kGoreCopy) { original(); return; }  // the game's own record (a new game's defaults too): the game's own code
        st32(rec + 12, 1);
        st32(rec + 8, g_level > 0 ? 0u : 1u);
        c.r[2].sd[0] = 0;
    });
    hk::on(0x2322F8u, hk::Mode::replace, [](ps2::Cpu &c, hk::Original &original) {  // WRITE: our files, never the save's config word
        const std::uint32_t rec = c.r[4].w[0] & 0x1FFFFFFu;
        if (rec != kGoreCopy) { original(); return; }
        const bool on = ld32(rec + 8) == 0;
        set_level(on ? (g_level > 0 ? g_level : 2) : 0);  // ON keeps Light if gore.txt says Light, else Full
        g_ragdoll_on = on;
        write_setting("gore.txt", g_level);
        write_setting("ragdoll.txt", on ? 1 : 0);
        std::fprintf(stderr, "[gore] Config: Gore %s\n", on ? "ON" : "OFF");
        c.r[2].sd[0] = 0;
    });
}

// the page's 8-row window of our 9 items, starting at item `start`
void config_window(int start) {
    for (int i = 0; i < 8; ++i) st32(kListArea + static_cast<std::uint32_t>(i) * 4, g_items[static_cast<std::size_t>(start + i)]);
    st32(kListArea + 8 * 4, 0);
    st32(kCfgList, kListArea);
    st32(kCfgCount, 8);
    g_window = start;
}

// once a frame: while our list is on the Config page, move the 8-row window when the cursor wraps past an end
void config_scroll() {
    if (!g_area_dirty || g_items.size() != 9 || (ld32(kCfgList) & 0x1FFFFFFu) != kListArea) return;
    const int cursor = static_cast<std::int8_t>(ld8(kCursor));
    if (cursor == g_last_cursor) return;
    int to = cursor;
    if (g_last_cursor == 7 && cursor == 0) {  // Down past the bottom row
        if (g_window == 0) config_window(1), to = 7;  // -> the 9th item (Gore) at the bottom
        else config_window(0), to = 0;                // from Gore -> wraps to the top (Sound)
    } else if (g_last_cursor == 0 && cursor == 7) {  // Up past the top row
        if (g_window == 1) config_window(0), to = 0;  // -> the first item (Sound)
        else config_window(1), to = 7;                // from Sound -> wraps to the last (Gore)
    }
    if (to != cursor) ps2::g_ram[kCursor] = static_cast<std::uint8_t>(to);
    g_last_cursor = to;
}

}  // namespace

void start(const std::string &game_dir) {
    g_game_dir = game_dir;
    std::string level = ps2::os::env("PS2_GORE");
    if (level.empty() && !game_dir.empty())
        if (std::FILE *f = std::fopen((game_dir + "/gore.txt").c_str(), "r")) {
            char line[16] = {};
            if (std::fgets(line, sizeof line, f)) level = line;
            std::fclose(f);
        }
    set_level(std::atoi(level.c_str()));
    if (const std::string force = ps2::os::env("PS2_GORE_CHANCE"); !force.empty()) g_force = static_cast<float>(std::atof(force.c_str()));
    if (const std::string trace = ps2::os::env("PS2_GORE_TRACE"); !trace.empty()) g_trace = std::fopen(trace.c_str(), "w");
    // RAGDOLLS: their own toggle (his: "a toggle in the Config menu, like the gore"); PS2_RAGDOLL=1, else <game dir>/ragdoll.txt says 1. OFF by default.
    std::string rag = ps2::os::env("PS2_RAGDOLL");
    if (rag.empty() && !game_dir.empty())
        if (std::FILE *f = std::fopen((game_dir + "/ragdoll.txt").c_str(), "r")) {
            char line[16] = {};
            if (std::fgets(line, sizeof line, f)) rag = line;
            std::fclose(f);
        }
    g_ragdoll_on = std::atoi(rag.c_str()) > 0;
    if (!game_dir.empty())  // "Wounds affect battle" (gore.hpp set/get): stored only, OFF by default
        if (std::FILE *f = std::fopen((game_dir + "/wounds.txt").c_str(), "r")) {
            char line[16] = {};
            if (std::fgets(line, sizeof line, f)) g_wounds_setting = std::atoi(line) > 0 ? 1 : 0;
            std::fclose(f);
        }
    // The Config entries can switch gore on while the game runs, so with the menu in, everything below is hooked even when both start OFF:
    // with gore and ragdolls off the frame tick only reads (it returns before any write) and the blood observer draws nothing.
    const bool menu = ps2::os::env("PS2_GORE_MENU") != "0";
    if (menu) config_hooks();
    if (!menu && g_level <= 0 && !g_ragdoll_on && !g_trace) return;  // OFF and no menu: not even hooked (the plain game, byte-identical)
    // THE SEED: in his play a new one every session (the time at start), so no two playthroughs bleed the same; a test fixes it
    // (PS2_GORE_SEED=<number>, or any traced run keeps the built-in seed) so a replayed fight rolls the same.
    if (const std::string seed = ps2::os::env("PS2_GORE_SEED"); !seed.empty()) g_rng = std::strtoull(seed.c_str(), nullptr, 0) | 1u;
    else if (!g_trace) g_rng ^= static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) | 1u;
    std::fprintf(stderr, "[gore] level %d (%s), chance at a whole-max-HP hit %.0f%%%s%s\n", g_level, g_level == 0 ? "off" : g_level == 1 ? "light" : "full",
                 g_peak * 100.0f, g_force >= 0 ? " (TEST: fixed chance)" : "", g_trace ? ", tracing" : "");
    if (g_ragdoll_on) std::fprintf(stderr, "[gore] ragdolls on (the game's own KO starts them)\n");
    if ((g_level > 0 || menu) && ps2::os::env("PS2_GORE_BLOOD") != "0") {  // blood: chain whatever draw observer is there (feed's, or none)
        g_prev_tap = ps2::gs::g_draw_tap;
        ps2::gs::g_draw_tap = &g_blood_tap;
    }
    auto previous = ps2::g_on_frame;
    ps2::g_on_frame = [previous]() {
        // GORE'S OWN TIME, every frame (his "it must never lag", 2026-12-01; his rules: a per-frame budget, and a log that NAMES the add-on
        // that ran long): gore's whole EE-side work (hits, limbs, ragdolls, pieces, blood sim, the blood's triangles) timed here; a frame over
        // the 1 ms budget is logged as gore's (at most once a second), and every 10 s the average and worst go to the log.
        const auto t0 = std::chrono::steady_clock::now();
        tick();
        config_scroll();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        static double sum = 0, worst = 0;
        static int frames = 0, over = 0;
        static std::uint64_t last_over_log = 0;
        sum += ms, worst = std::max(worst, ms), ++frames;
        if (ms > 1.0) {
            ++over;
            if (ps2::frame_count() >= last_over_log + 60) {
                last_over_log = ps2::frame_count();
                std::fprintf(stderr, "[gore] frame %llu: gore took %.2f ms (over its 1 ms budget): %zu drops, %zu blood cells\n",
                             static_cast<unsigned long long>(ps2::frame_count()), ms, g_drops.size(), g_cells.size());
            }
        }
        if (frames >= 600) {
            if (worst > 0.05 || g_trace)
                std::fprintf(stderr, "[gore] time over the last %d frames: average %.3f ms, worst %.2f ms, %d over 1 ms\n", frames, sum / frames, worst, over);
            sum = 0, worst = 0, frames = 0, over = 0;
        }
        if (previous) previous();
    };
}


// THE SETTINGS FOR ANY MENU (gore.hpp; agreed with the FFX session 2026-12-01): the title-screen Options page and the in-battle Config row
// both read through get(), so they always show the same value.
int get(const char *name) {
    const std::string n = name ? name : "";
    if (n == "gore") return g_level;
    if (n == "ragdoll") return g_ragdoll_on ? 1 : 0;
    if (n == "wounds") return g_wounds_setting;
    return -1;
}
void set(const char *name, int value) {
    const std::string n = name ? name : "";
    if (n == "gore") {
        set_level(value);
        write_setting("gore.txt", g_level);
    } else if (n == "ragdoll") {
        g_ragdoll_on = value > 0;
        write_setting("ragdoll.txt", g_ragdoll_on ? 1 : 0);
    } else if (n == "wounds") {
        g_wounds_setting = value > 0 ? 1 : 0;
        write_setting("wounds.txt", g_wounds_setting);
    } else return;
    std::fprintf(stderr, "[gore] setting %s = %d\n", n.c_str(), get(name));
}
}  // namespace ps2gore
