// (ours, 2026-11-30) STORM ENGINE RAGDOLLS FOR FFX'S BATTLES, included by gore.cpp (same build, no new build file). His words: "gore and blood,
// ragdolls, even fall-to-death ragdoll deaths: everything gets the LIVE treatment, never fixed". VISUAL ONLY: the game's own KO/death state
// decides who is dead; this never writes HP, CTB, turns, statuses or the death step. Design and reasons: projects\ffx-ps2\PORT.md "RAGDOLLS".
//
// THE HOOK (no foreign memory, no game state): FFX's bone loop (0x108648) copies a bone's matrix from the pointer at bone+0xD0 instead of
// animating it, then clears that pointer. Every bone record's own +0x10 64-byte matrix is unused by the drawing (tested). So each frame, for a
// ragdolled fighter, we write each bone's simulated matrix into its own +0x10 and point +0xD0 at it. Stop writing = the game animates again.
//
// THE BODY (Ring Gate's Ragdolls.java, same principle: "A BODY IS POINTS AND STICKS, moved by gravity and what hit it"): one point per bone
// joint, in the fighter's MODEL space (the actor stays put after a KO; the floor is y = 0 there, y negative upward; 1000 model units = 1 world
// unit), each bone a stick to its parent at the length it had at the KO; heavier points for bigger branches (the torso carries the limbs, not
// the other way round); Verlet steps with damping; the floor pushes back and rubs. A bone's turn follows its stick: the turn that takes its
// stick at the KO to its stick now, applied to its axes at the KO. Lost limbs stay lost (their scale kept at 0.001).
// The push at the KO: away from the fiends' middle, sized by the last hit against max HP (the same numbers the gore uses).

constexpr float kRagGravity = 27.0f;  // model units per frame^2 (98 world units/s^2 = 9.8 m/s^2 at ~10 units a metre, 60 frames a second)
constexpr int kRagIterations = 6;
constexpr int kRagMaxBones = 256;

struct Ragdoll {
    bool on = false;
    int n = 0;
    std::vector<int> parent, child;            // child: the bone's first child with a real stick (-1: a tip, turns with its parent)
    std::vector<float> p, prev, rest, inv;     // points (x,y,z), previous points, stick length to parent, inverse weight
    std::vector<float> axes0, dir0;            // each bone's 3 axes at the KO (9 floats) and its stick direction at the KO (3)
    std::vector<float> scale;                  // 1, or 0.001 for a bone in a lost limb
    std::vector<float> gp_rest;                // distance to the grandparent at the KO (his 19:3x "his ragdoll broke": joints folded flat)
    std::vector<float> lift;                   // how far each joint rests ABOVE the floor (its body's thickness: 2026-12-01, his "dead ragdoll on the floor is broken": every joint lay AT the floor, so the body was paper-flat)
    // THE WEAPON (actor+8, its own actor and bones: his "sword sticking up": the game kept animating it upright while the body fell):
    // each weapon bone's transform RELATIVE to the fighter's nearest bone (the hand) at the KO, applied to that bone's ragdoll matrix.
    std::uint32_t weapon = 0, wbones = 0;
    int wn = 0, grip = -1;
    std::vector<float> wrel;                   // 16 floats per weapon bone: weaponBoneWorld x inverse(gripWorld), at the KO
};
Ragdoll g_rag[kParty];
bool g_ragdoll_on = false;

// the turn taking unit vector a to unit vector b (Rodrigues), applied to v
void turn(const float a[3], const float b[3], const float v[3], float out[3]) {
    const float cx = a[1] * b[2] - a[2] * b[1], cy = a[2] * b[0] - a[0] * b[2], cz = a[0] * b[1] - a[1] * b[0];
    const float c = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    if (c < -0.9999f) {  // opposite: half a turn about any axis square to a
        out[0] = -v[0], out[1] = -v[1], out[2] = -v[2];
        return;
    }
    const float k = 1.0f / (1.0f + c);
    // v' = v*c + (axis x v) + axis*(axis.v)*k, axis = a x b (not normalised)
    const float dot = cx * v[0] + cy * v[1] + cz * v[2];
    out[0] = v[0] * c + (cy * v[2] - cz * v[1]) + cx * dot * k;
    out[1] = v[1] * c + (cz * v[0] - cx * v[2]) + cy * dot * k;
    out[2] = v[2] * c + (cx * v[1] - cy * v[0]) + cz * dot * k;
}

void unit(float v[3]) {
    const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-6f) v[0] /= l, v[1] /= l, v[2] /= l;
}

// 4x4 row-major matrices, row vectors (as FFX's: a point x M)
void mat_mul(const float a[16], const float b[16], float out[16]) {
    float r[16];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
    std::memcpy(out, r, sizeof r);
}
bool mat_inv(const float m[16], float out[16]) {
    double a[4][8];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 8; ++j) a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i ? 1.0 : 0.0);
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        if (std::fabs(a[p][c]) < 1e-12) return false;
        for (int j = 0; j < 8; ++j) std::swap(a[c][j], a[p][j]);
        const double d = a[c][c];
        for (int j = 0; j < 8; ++j) a[c][j] /= d;
        for (int r = 0; r < 4; ++r)
            if (r != c) {
                const double k = a[r][c];
                for (int j = 0; j < 8; ++j) a[r][j] -= k * a[c][j];
            }
    }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) out[i * 4 + j] = static_cast<float>(a[i][4 + j]);
    return true;
}
void ld_mat(std::uint32_t at, float m[16]) {
    for (int k = 0; k < 16; ++k) m[k] = ldf(at + k * 4);
}

void rag_weapon_start(Ragdoll &r, const Fighter &f) {
    r.weapon = 0, r.wn = 0, r.grip = -1, r.wrel.clear();
    const std::uint32_t wa = ld32(f.actor + 8) & 0x1FFFFFFu;
    if (!in_ram(wa, 0x840)) return;
    const std::uint32_t wmodel = ld32(wa + 0x1CC) & 0x1FFFFFFu, wbones = ld32(wa + 0x320) & 0x1FFFFFFu;
    const int wn = in_ram(wmodel, 0x20) ? ld16(wmodel + 0xA) : 0;
    if (wn <= 0 || wn > 64 || !in_ram(wbones, wn * kBone) || ld32(wbones + 4) != 0u) return;
    float A[16], Aw[16];
    ld_mat(f.actor + 0x1F0, A);
    ld_mat(wa + 0x1F0, Aw);
    // the weapon root's world point, and the fighter bone nearest to it at the KO: the grip
    float W0[16], M[16];
    ld_mat(wbones + 0x90, M);
    mat_mul(M, Aw, W0);
    float best = 1e30f;
    for (int i = 0; i < r.n; ++i) {
        float Mi[16], Wi[16];
        ld_mat(f.bones + i * kBone + 0x90, Mi);
        mat_mul(Mi, A, Wi);
        const float dx = Wi[12] - W0[12], dy = Wi[13] - W0[13], dz = Wi[14] - W0[14], d = dx * dx + dy * dy + dz * dz;
        if (d < best) best = d, r.grip = i;
    }
    if (r.grip < 0) return;
    float H0[16], H0i[16], Mg[16];
    ld_mat(f.bones + r.grip * kBone + 0x90, Mg);
    mat_mul(Mg, A, H0);
    if (!mat_inv(H0, H0i)) return;
    r.wrel.assign(static_cast<std::size_t>(wn) * 16, 0.0f);
    for (int j = 0; j < wn; ++j) {
        float Mj[16], Wj[16];
        ld_mat(wbones + j * kBone + 0x90, Mj);
        mat_mul(Mj, Aw, Wj);
        mat_mul(Wj, H0i, &r.wrel[static_cast<std::size_t>(j) * 16]);
    }
    r.weapon = wa, r.wbones = wbones, r.wn = wn;
}

// each frame: weapon bone j's world = wrel_j x grip's world now; its model matrix = that x inverse(the weapon actor's model-to-world)
void rag_weapon_write(const Ragdoll &r, const Fighter &f, const float grip_model[16]) {
    if (!r.weapon || r.wn <= 0 || !in_ram(r.weapon, 0x840) || (ld32(f.actor + 8) & 0x1FFFFFFu) != r.weapon) return;
    float A[16], Aw[16], Awi[16], H[16];
    ld_mat(f.actor + 0x1F0, A);
    ld_mat(r.weapon + 0x1F0, Aw);
    if (!mat_inv(Aw, Awi)) return;
    mat_mul(grip_model, A, H);
    for (int j = 0; j < r.wn; ++j) {
        const std::uint32_t b = r.wbones + j * kBone;
        if (!in_ram(b, kBone) || ld32(b + 4) != static_cast<std::uint32_t>(j)) return;
        float W[16], m[16];
        mat_mul(&r.wrel[static_cast<std::size_t>(j) * 16], H, W);
        mat_mul(W, Awi, m);
        std::memcpy(ps2::g_ram + ((b + 0x10) & 0x1FFFFFFu), m, 64);
        const std::uint32_t ptr = b + 0x10;
        std::memcpy(ps2::g_ram + ((b + 0xD0) & 0x1FFFFFFu), &ptr, 4);
    }
}

void rag_start(int who, const Fighter &f, float push_share) {
    Ragdoll &r = g_rag[who];
    const std::uint32_t model = ld32(f.actor + 0x1CC) & 0x1FFFFFFu;
    const int n = in_ram(model, 0x20) ? ld16(model + 0xA) : 0;
    if (!f.bones || n <= 1 || n > kRagMaxBones) return;
    r = Ragdoll{};
    r.n = n;
    r.parent.assign(n, -1), r.child.assign(n, -1), r.p.assign(n * 3, 0), r.rest.assign(n, 0), r.inv.assign(n, 1), r.axes0.assign(n * 9, 0),
        r.dir0.assign(n * 3, 0), r.scale.assign(n, 1.0f);
    std::vector<int> size(n, 1);
    for (int i = 0; i < n; ++i) {
        const std::uint32_t b = f.bones + i * kBone;
        const std::uint32_t pp = ld32(b) & 0x1FFFFFFu;
        if (pp >= f.bones && pp < f.bones + n * kBone && (pp - f.bones) % kBone == 0 && static_cast<int>((pp - f.bones) / kBone) < i)
            r.parent[i] = static_cast<int>((pp - f.bones) / kBone);
        for (int k = 0; k < 3; ++k) r.p[i * 3 + k] = ldf(b + 0xC0 + k * 4);
        for (int k = 0; k < 9; ++k) r.axes0[i * 9 + k] = ldf(b + 0x90 + (k / 3) * 16 + (k % 3) * 4);
    }
    for (int i = n - 1; i > 0; --i)
        if (r.parent[i] >= 0) size[r.parent[i]] += size[i];
    for (int b : f.lost) {  // a lost limb stays lost: its whole branch keeps the tiny scale
        for (int i = b; i < n; ++i) {
            bool in = i == b;
            for (int a = r.parent[i]; a >= 0 && !in; a = r.parent[a]) in = a == b;
            if (in) r.scale[i] = kGone;
        }
    }
    for (int i = 0; i < n; ++i) {
        r.inv[i] = 1.0f / (1.0f + 0.25f * static_cast<float>(size[i]));
        // (lift below, once the height is known)
        if (const int a = r.parent[i]; a >= 0) {
            const float dx = r.p[i * 3] - r.p[a * 3], dy = r.p[i * 3 + 1] - r.p[a * 3 + 1], dz = r.p[i * 3 + 2] - r.p[a * 3 + 2];
            r.rest[i] = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (r.rest[i] > 30.0f && r.child[a] < 0) r.child[a] = i;
        }
    }
    for (int i = 0; i < n; ++i)
        if (const int c = r.child[i]; c >= 0) {
            for (int k = 0; k < 3; ++k) r.dir0[i * 3 + k] = r.p[c * 3 + k] - r.p[i * 3 + k];
            unit(&r.dir0[i * 3]);
        }
    // nothing folds flat: each bone keeps at least 3/4 of its distance to its grandparent (Ring Gate's Ragdolls.java "nothing folds flat")
    r.gp_rest.assign(n, 0);
    for (int i = 0; i < n; ++i)
        if (const int a = r.parent[i]; a >= 0)
            if (const int g = r.parent[a]; g >= 0) {
                const float dx = r.p[i * 3] - r.p[g * 3], dy = r.p[i * 3 + 1] - r.p[g * 3 + 1], dz = r.p[i * 3 + 2] - r.p[g * 3 + 2];
                r.gp_rest[i] = std::sqrt(dx * dx + dy * dy + dz * dz);
            }
    // THE BODY'S THICKNESS ON THE FLOOR: the torso's joints rest half a chest above it (6% of standing height: Tidus ~17,000 units tall ->
    // ~1,000 = ~10 cm, half a ~20 cm chest), the limbs' half an arm (2.5%: ~4 cm). Torso = a joint carrying a quarter of the skeleton or more.
    float height = 0;
    for (int i = 0; i < n; ++i) height = std::max(height, -r.p[i * 3 + 1]);
    r.lift.assign(n, 0);
    for (int i = 0; i < n; ++i) r.lift[i] = height * (size[i] * 4 >= n ? 0.06f : 0.025f);
    // the weapon: its bones relative to the fighter's nearest bone (the grip), so it stays in the hand as the body falls
    rag_weapon_start(r, f);
    // the push: away from the fiends' middle (in model space), sized by the hit; a little upward
    float fx = 0, fz = 0;
    int fiends = 0;
    const std::uint32_t base = ld32(kFighters) & 0x1FFFFFFu;
    float a[16];
    for (int k = 0; k < 16; ++k) a[k] = ldf(f.actor + 0x1F0 + k * 4);
    for (int i = kFiendFirst; i < kCount && in_ram(base, kCount * kRecord); ++i) {
        const std::uint32_t c = base + i * kRecord, act = ld32(c) & 0x1FFFFFFu;
        if (!ld8(c + 0xA80) || !in_ram(act, 0x840)) continue;
        // world offset from our actor -> model space: the actor's 3x3 is a turn times 0.001, so model = world_offset x A3^T / 0.001^2
        const float wx = ldf(act + 0x220) - a[12], wz = ldf(act + 0x228) - a[14];
        const float s2 = a[0] * a[0] + a[1] * a[1] + a[2] * a[2];
        if (s2 <= 0) continue;
        fx += (wx * a[0] + wz * a[2]) / s2, fz += (wx * a[8] + wz * a[10]) / s2;
        ++fiends;
    }
    float dx = fiends ? -fx : 0, dz = fiends ? -fz : 1;
    const float dl = std::sqrt(dx * dx + dz * dz);
    if (dl > 1e-3f) dx /= dl, dz /= dl;
    const float speed = 60.0f + 240.0f * std::min(1.0f, push_share);  // model units per frame at the chest
    r.prev = r.p;
    for (int i = 0; i < n; ++i) {
        const float k = 0.4f + 0.6f * std::min(1.0f, -r.p[i * 3 + 1] / 9000.0f);  // the upper body is pushed hardest
        r.prev[i * 3] -= dx * speed * k, r.prev[i * 3 + 2] -= dz * speed * k, r.prev[i * 3 + 1] += 20.0f * k;
    }
    r.on = true;
    char text[120];
    std::snprintf(text, sizeof text, "fighter %d: ragdoll (%d bones, push %.0f)", who, n, speed);
    say(text);
}

void rag_step(Ragdoll &r) {
    const int n = r.n;
    for (int i = 0; i < n; ++i) {
        float *p = &r.p[i * 3], *q = &r.prev[i * 3];
        for (int k = 0; k < 3; ++k) {
            const float v = (p[k] - q[k]) * 0.985f + (k == 1 ? kRagGravity : 0.0f);
            q[k] = p[k];
            p[k] += v;
        }
    }
    for (int it = 0; it < kRagIterations; ++it) {
        for (int i = 1; i < n; ++i) {
            const int a = r.parent[i];
            if (a < 0) continue;
            float *p = &r.p[i * 3], *q = &r.p[a * 3];
            const float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2];
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            const float w = r.inv[i] + r.inv[a];
            if (w <= 0) continue;
            const float diff = d > 1e-4f ? (d - r.rest[i]) / d : 0.0f;
            const float mi = diff * r.inv[i] / w, ma = diff * r.inv[a] / w;
            p[0] -= dx * mi, p[1] -= dy * mi, p[2] -= dz * mi;
            q[0] += dx * ma, q[1] += dy * ma, q[2] += dz * ma;
        }
        for (int i = 0; i < n; ++i) {  // nothing folds flat: at least 3/4 of the distance to the grandparent
            const int a = r.parent[i], g = a >= 0 ? r.parent[a] : -1;
            if (g < 0 || r.gp_rest[i] < 300.0f) continue;
            float *p = &r.p[i * 3], *q = &r.p[g * 3];
            const float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2];
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz), least = 0.75f * r.gp_rest[i];
            const float w = r.inv[i] + r.inv[g];
            if (d >= least || d < 1e-4f || w <= 0) continue;
            const float diff = (d - least) / d, mi = diff * r.inv[i] / w, mg = diff * r.inv[g] / w;
            p[0] -= dx * mi, p[1] -= dy * mi, p[2] -= dz * mi;
            q[0] += dx * mg, q[1] += dy * mg, q[2] += dz * mg;
        }
        for (int i = 0; i < n; ++i) {  // the floor (y = 0 at the feet): push out and rub
            float *p = &r.p[i * 3], *q = &r.prev[i * 3];
            if (p[1] > -40.0f - r.lift[i]) {
                p[1] = -40.0f - r.lift[i];
                p[0] = q[0] + (p[0] - q[0]) * 0.6f, p[2] = q[2] + (p[2] - q[2]) * 0.6f;
            }
        }
    }
}

void rag_write(const Ragdoll &r, const Fighter &f) {
    for (int i = 0; i < r.n; ++i) {
        if (!bone_ok(f, i)) return;
        // the turn of this bone: its stick (or its parent's, for a tip) from the KO to now
        int s = i;
        while (s >= 0 && r.child[s] < 0) s = r.parent[s];
        float m[16] = {};
        for (int row = 0; row < 3; ++row) {
            const float *v0 = &r.axes0[i * 9 + row * 3];
            float out[3] = {v0[0], v0[1], v0[2]};
            if (s >= 0) {
                float now[3];
                for (int k = 0; k < 3; ++k) now[k] = r.p[r.child[s] * 3 + k] - r.p[s * 3 + k];
                unit(now);
                turn(&r.dir0[s * 3], now, v0, out);
            }
            const float sc = r.scale[i] < 1.0f ? r.scale[i] / std::max(1e-6f, std::sqrt(v0[0] * v0[0] + v0[1] * v0[1] + v0[2] * v0[2])) : 1.0f;
            m[row * 4] = out[0] * sc, m[row * 4 + 1] = out[1] * sc, m[row * 4 + 2] = out[2] * sc;
        }
        m[12] = r.p[i * 3], m[13] = r.p[i * 3 + 1], m[14] = r.p[i * 3 + 2], m[15] = 1.0f;
        if (i == r.grip) rag_weapon_write(r, f, m);
        const std::uint32_t b = f.bones + i * kBone;
        std::memcpy(ps2::g_ram + ((b + 0x10) & 0x1FFFFFFu), m, 64);
        const std::uint32_t ptr = b + 0x10;
        std::memcpy(ps2::g_ram + ((b + 0xD0) & 0x1FFFFFFu), &ptr, 4);  // one-shot: the bone loop copies it and clears this
    }
}

// called from tick for every party member, after the gore: start on the game's own KO, run while it lasts, stop when the game revives him
void rag_tick(int who, Fighter &f, bool dead_now, bool was_dead, float last_share) {
    Ragdoll &r = g_rag[who];
    if (!g_ragdoll_on) return;
    if (dead_now && !was_dead && !r.on) rag_start(who, f, last_share);
    if (!dead_now && r.on) {  // Life, Auto-Life: the game's own animation takes over again
        r.on = false;
        char text[80];
        std::snprintf(text, sizeof text, "fighter %d: ragdoll ends (revived)", who);
        say(text);
        return;
    }
    if (r.on) {
        if (g_trace) {  // BLINK PROBE: did the bone loop run without our pose since the last tick? (+0xD0 left = not run; +0x90 != ours = ran bare)
            int left = 0, bare = 0;
            for (int i = 0; i < r.n && bone_ok(f, i); ++i) {
                const std::uint32_t b = f.bones + i * kBone;
                if (ld32(b + 0xD0)) ++left;
                if (std::memcmp(ps2::g_ram + ((b + 0x90) & 0x1FFFFFFu), ps2::g_ram + ((b + 0x10) & 0x1FFFFFFu), 64) != 0) ++bare;
            }
            std::fprintf(g_trace, "frame %llu RAG fighter %d unconsumed %d bare %d of %d\n", static_cast<unsigned long long>(ps2::frame_count()),
                         who, left, bare, r.n);
        }
        rag_step(r);
        rag_write(r, f);
    }
}
