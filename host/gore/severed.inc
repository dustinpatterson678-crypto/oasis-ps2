// (ours, 2026-11-30 night) SEVERED AND DANGLING LIMBS, included by gore.cpp after ragdoll.inc. His rules (relayed 22:15-22:25): "1:1 gore":
// a limb that comes off FALLS TO THE FLOOR AND STAYS (its own physics piece, for the rest of the fight); a PARTIAL cut leaves the limb hanging
// from a loose joint that DANGLES; a later hit on that limb severs it. Study first (LEARNED.md "HALF SWORD"): there a cut makes a new body from
// the part beyond the cut plane, which keeps its velocity and falls under gravity as its own ragdoll; a joint that is only damaged goes limp
// (its motor strength to zero) while it stays attached. Same idea here on FFX's own skinned model, no new geometry:
//  - THE PIECE is the limb's bones below the cut (the limb root's branch), simulated as a small ragdoll of its own (points and sticks, the same
//    Verlet as ragdoll.inc) and written through the same one-shot bone override (bone+0xD0 -> its own +0x10) the KO ragdoll uses.
//  - SEVERED: simulated in the fighter's model space AT THE CUT (its matrix A0 kept), so the piece stays where it fell in the WORLD while the
//    fighter moves on (each frame: bone = sim x A0 x inverse(actor's model-to-world now)). Floor: y = -40 in that space (the feet at the cut).
//    It gets the limb's speed at the cut plus a fling away from the body.
//  - DANGLING: the limp joint is the limb root's first real child (the elbow / the knee): the root keeps the game's animation, the bones below
//    hang from it, simulated in model space NOW (they follow the body) with the root's point pinned to where the game draws it.
//  - A heal (or KO revive, the win) ends every piece: the limb is back (the same moment the lost limbs come back today).
// VISUAL ONLY, like the rest: no HP, turn or status is written here.

struct Piece {
    bool on = false, dangle = false;
    int root = -1;                         // the skeleton bone the piece starts at (severed: the limb root; dangling: its limp child)
    std::vector<int> bone;                 // skeleton bone of each piece point (bone[0] = root)
    std::vector<int> par, child;           // piece-local parent (-1 for the root) and first child with a real stick
    std::vector<float> p, prev, rest, inv, axes0, dir0;
    float A0[16] = {};                     // severed: the actor's model-to-world at the cut
    std::vector<std::pair<std::uint32_t, std::uint16_t>> weights;  // severed: skin weights we changed (address, the game's own value)
    std::uint32_t model = 0, groups_at = 0;                    // severed: whose skin blocks those are (checked before writing back)
    std::vector<char> fold;                    // severed: per piece bone, 1 = folds at the stump, 2 = folds on the piece (split_weights)
};
constexpr int kMaxPieces = 4;
struct Pieces { Piece piece[kMaxPieces]; };
Pieces g_pieces[kParty];

int skel_parent(const Fighter &f, int i) {
    const std::uint32_t pp = ld32(f.bones + i * kBone) & 0x1FFFFFFu;
    if (pp < f.bones || (pp - f.bones) % kBone) return -1;
    const int a = static_cast<int>((pp - f.bones) / kBone);
    return a < i ? a : -1;
}
int skel_count(const Fighter &f) {
    const std::uint32_t model = ld32(f.actor + 0x1CC) & 0x1FFFFFFu;
    return in_ram(model, 0x20) ? ld16(model + 0xA) : 0;
}
// a bone in the branch of root (root itself too)?
bool in_branch(const Fighter &f, int i, int root) {
    for (int a = i, guard = 0; a >= 0 && guard < 256; a = skel_parent(f, a), ++guard)
        if (a == root) return true;
    return false;
}
// the bone a dangling limb hangs from: the limb root's child that carries most of the branch (the elbow / the knee)
int limp_joint(const Fighter &f, int root) {
    const int n = skel_count(f);
    int best = -1, best_size = 0;
    for (int c = root + 1; c < n; ++c) {
        if (skel_parent(f, c) != root) continue;
        int size = 0;
        for (int i = c; i < n; ++i) size += in_branch(f, i, c) ? 1 : 0;
        if (size > best_size) best_size = size, best = c;
    }
    return best_size >= 2 ? best : -1;
}
Piece *piece_of(int who, int root) {
    for (Piece &pc : g_pieces[who].piece)
        if (pc.on && pc.root == root) return &pc;
    return nullptr;
}
// bone i is written by a piece (the KO ragdoll leaves it alone)
bool piece_owns(int who, int i) {
    for (const Piece &pc : g_pieces[who].piece)
        if (pc.on && std::find(pc.bone.begin(), pc.bone.end(), i) != pc.bone.end()) return true;
    return false;
}

// THE CLOTHES IN THE CUT (his idea 2026-12-01 ~02:00: "we might need to add their actual clothes to the gore; I think that's the stretching").
// Proven: FFX skins with WEIGHTS (LEARNED.md "THE SKIN BLOCKS", tools\gore\SkinWeights.java): a vertex can take parts from several bones
// (weights summing to 10000). Tidus's sleeve and shoulder vertices take parts from the chest AND the arm: 164 of them cross a cut at his
// shoulder (bone 8). Bone placement alone could only stretch them (c25-c33: sheets, then a strip; a draw filter dropped the HUD with it).
// So when a limb is cut off, every vertex that takes parts from both sides goes WHOLLY to the side that holds more of it: its weights on
// the other side become 0 and its own side's are scaled back up to 10000. The limb then falls with its own sleeve, and the stump keeps the
// shoulder's cloth; no triangle joins the two. The game's own values are kept and written back the moment the limb comes back (heal,
// revive, the win, the battle's end). These blocks are the model's data in memory (loaded from the disc each battle), never a save.
// NOTE for fiends: one model block may serve several fiends of the same kind; their gore must patch per kind, not per fighter.
void split_weights(const Fighter &f, Piece &pc) {
    const std::uint32_t model = ld32(f.actor + 0x1CC) & 0x1FFFFFFu;
    if (!in_ram(model, 0x20)) return;
    const int groups = ld16(model + 8);
    const std::uint32_t gp = ld32(model + 0x14) & 0x1FFFFFFu;
    if (groups <= 0 || groups > 512 || !in_ram(gp, groups * 12)) return;
    pc.model = model, pc.groups_at = gp;
    struct Part { std::uint32_t at; int w; int bone; bool limb; };
    std::unordered_map<std::uint32_t, std::vector<Part>> parts;  // (slot << 16 | vertex) -> its weighted parts
    const int nb = skel_count(f);
    for (int g = 0; g < groups; ++g) {
        const std::uint32_t o = gp + g * 12, blk = ld32(o + 8) & 0x1FFFFFFu;
        const int bone = ld16(o), slot = ld16(o + 2);
        if (!in_ram(blk, 8)) continue;
        const bool limb = bone < nb && in_branch(f, bone, pc.root);
        std::uint32_t p = blk;
        p += 4 + 8u * ld16(p);  // whole-weight vertices: one bone, nothing to split
        for (int list = 0; list < 2; ++list) {  // the stored list, then the added list: 10 bytes each (x, y, z, vertex, weight)
            const int n = ld16(p);
            p += 2;
            if (n > 4096 || !in_ram(p, n * 10)) break;
            for (int k = 0; k < n; ++k, p += 10)
                parts[(static_cast<std::uint32_t>(slot) << 16) | ld16(p + 6)].push_back({p + 8, static_cast<int>(ld16(p + 8)), bone, limb});
        }
    }
    // c34: splitting each vertex to one SIDE was not enough: the mesh is one surface, so the ring of triangles between the body's last
    // vertices and the limb's first still stretched as a tube from shoulder to hand. So:
    //  1) every vertex that takes any part from the limb becomes WHOLLY its heaviest bone's (no vertex lies between two bones any more);
    //  2) the limb bones that share vertices with the body (the STUMP BAND, with every bone from the cut root down to them) fold to a point at
    //     the stump; the limb bones that share vertices with the stump band (the PIECE BAND) fold to a point on the piece.
    // A triangle across the cut then has its corners only at the stump point and the piece point (or one of them and its own side): it has
    // no area and draws nothing; the body ends at the shoulder, the piece shows from below its first joint. All from the game's own weights.
    std::vector<char> stump(nb, 0), band(nb, 0);
    for (const auto &[key, list] : parts) {
        bool body = false;
        for (const Part &x : list) body = body || (!x.limb && x.w > 0);
        if (body)
            for (const Part &x : list)
                if (x.limb && x.w > 0 && x.bone < nb) stump[x.bone] = 1;
    }
    for (const auto &[key, list] : parts) {
        bool st = false;
        for (const Part &x : list) st = st || (x.limb && x.w > 0 && x.bone < nb && stump[x.bone]);
        if (st)
            for (const Part &x : list)
                if (x.limb && x.w > 0 && x.bone < nb && !stump[x.bone]) band[x.bone] = 1;
    }
    for (int b = 0; b < nb; ++b)  // the bones between the cut root and a stump bone fold with it
        if (stump[b])
            for (int a = skel_parent(f, b), guard = 0; a >= 0 && guard < 64 && a != pc.root; a = skel_parent(f, a), ++guard) stump[a] = 1;
    if (pc.root < nb) stump[pc.root] = 1;
    // c35: one thin red line (his wristband) still ran from the stump to the piece: forearm vertices sit next to stump-band vertices
    // without sharing weights with them. So the stump band's direct children fold on the piece too.
    for (int b = 0; b < nb; ++b)
        if (!stump[b] && in_branch(f, b, pc.root))
            if (const int a = skel_parent(f, b); a >= 0 && stump[a]) band[b] = 1;
    // c36: still the red line: a triangle with one corner at the stump, one on a piece-band bone and one on the bone below it is a long thin
    // triangle. So the piece band is two deep and ALL its bones fold to ONE point (piece_write): a triangle touching the stump then has its
    // other corners on that one point (no area).
    for (int b = 0; b < nb; ++b)
        if (!stump[b] && !band[b] && in_branch(f, b, pc.root))
            if (const int a = skel_parent(f, b); a >= 0 && band[a] == 1) band[b] = 2;
    pc.fold.assign(pc.bone.size(), 0);
    int n_st = 0, n_band = 0;
    for (std::size_t k = 0; k < pc.bone.size(); ++k) {
        const int b = pc.bone[k];
        if (b < nb && stump[b]) pc.fold[k] = 1, ++n_st;
        else if (b < nb && band[b]) pc.fold[k] = 2, ++n_band;
    }
    int rigid = 0;
    for (auto &[key, list] : parts) {
        bool limb = false;
        int heavy = -1, n = 0;
        for (std::size_t i = 0; i < list.size(); ++i) {
            limb = limb || (list[i].limb && list[i].w > 0);
            n += list[i].w > 0 ? 1 : 0;
            if (heavy < 0 || list[i].w > list[heavy].w) heavy = static_cast<int>(i);
        }
        if (!limb || n < 2) continue;
        for (std::size_t i = 0; i < list.size(); ++i) {
            pc.weights.push_back({list[i].at, static_cast<std::uint16_t>(list[i].w)});
            const std::uint16_t v = static_cast<int>(i) == heavy ? 10000 : 0;
            std::memcpy(ps2::g_ram + (list[i].at & 0x1FFFFFFu), &v, 2);
        }
        ++rigid;
    }
    char text[160];
    std::snprintf(text, sizeof text, "cut at bone %d: %d blended vertices made whole; stump band %d bones, piece band %d bones", pc.root, rigid, n_st, n_band);
    say(text);
}
void restore_weights(Piece &pc) {
    // only into the same model as it still is (after a battle that memory may hold something else: then nothing is written)
    if (!in_ram(pc.model, 0x20) || (ld32(pc.model + 0x14) & 0x1FFFFFFu) != pc.groups_at) { pc.weights.clear(); return; }
    for (auto it = pc.weights.rbegin(); it != pc.weights.rend(); ++it) std::memcpy(ps2::g_ram + (it->first & 0x1FFFFFFu), &it->second, 2);
    pc.weights.clear();
}

bool piece_start(int who, const Fighter &f, int root, bool dangle) {
    const int n = skel_count(f);
    if (!f.bones || root <= 0 || root >= n || !bone_ok(f, root)) return false;
    Piece *slot = nullptr;
    for (Piece &pc : g_pieces[who].piece)
        if (!pc.on) { slot = &pc; break; }
    if (!slot) return false;
    Piece &pc = *slot;
    pc = Piece{};
    pc.dangle = dangle, pc.root = root;
    for (int i = root; i < n; ++i)
        if (bone_ok(f, i) && in_branch(f, i, root)) pc.bone.push_back(i);
    const int m = static_cast<int>(pc.bone.size());
    if (m < 2) return false;
    pc.par.assign(m, -1), pc.child.assign(m, -1), pc.p.assign(m * 3, 0), pc.rest.assign(m, 0), pc.inv.assign(m, 1), pc.axes0.assign(m * 9, 0),
        pc.dir0.assign(m * 3, 0);
    std::vector<int> size(m, 1);
    for (int k = 0; k < m; ++k) {
        const std::uint32_t b = f.bones + pc.bone[k] * kBone;
        const int sp = skel_parent(f, pc.bone[k]);
        for (int j = 0; j < k; ++j)
            if (pc.bone[j] == sp) pc.par[k] = j;
        for (int c = 0; c < 3; ++c) pc.p[k * 3 + c] = ldf(b + 0xC0 + c * 4);
        for (int c = 0; c < 9; ++c) pc.axes0[k * 9 + c] = ldf(b + 0x90 + (c / 3) * 16 + (c % 3) * 4);
    }
    for (int k = m - 1; k > 0; --k)
        if (pc.par[k] >= 0) size[pc.par[k]] += size[k];
    for (int k = 0; k < m; ++k) {
        pc.inv[k] = 1.0f / (1.0f + 0.25f * static_cast<float>(size[k]));
        if (const int a = pc.par[k]; a >= 0) {
            const float dx = pc.p[k * 3] - pc.p[a * 3], dy = pc.p[k * 3 + 1] - pc.p[a * 3 + 1], dz = pc.p[k * 3 + 2] - pc.p[a * 3 + 2];
            pc.rest[k] = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (pc.rest[k] > 30.0f && pc.child[a] < 0) pc.child[a] = k;
        }
    }
    for (int k = 0; k < m; ++k)
        if (const int c = pc.child[k]; c >= 0) {
            for (int j = 0; j < 3; ++j) pc.dir0[k * 3 + j] = pc.p[c * 3 + j] - pc.p[k * 3 + j];
            unit(&pc.dir0[k * 3]);
        }
    ld_mat(f.actor + 0x1F0, pc.A0);
    pc.prev = pc.p;
    if (!dangle) {  // the fling: away from the body's middle (bone 1), a little up, with a slow tumble from the tip moving faster
        float bx = 0, bz = 0;
        if (bone_ok(f, 1)) bx = ldf(f.bones + kBone + 0xC0), bz = ldf(f.bones + kBone + 0xC8);
        float dx = pc.p[0] - bx, dz = pc.p[2] - bz;
        const float dl = std::sqrt(dx * dx + dz * dz);
        if (dl > 1e-3f) dx /= dl, dz /= dl;
        for (int k = 0; k < m; ++k) {
            const float tip = 1.0f + 0.5f * static_cast<float>(k) / static_cast<float>(m);
            pc.prev[k * 3] -= dx * 70.0f * tip, pc.prev[k * 3 + 2] -= dz * 70.0f * tip, pc.prev[k * 3 + 1] += 90.0f;
        }
    }
    if (!dangle) split_weights(f, pc);  // the clothes go with the side they belong to (above)
    pc.on = true;
    char text[120];
    std::snprintf(text, sizeof text, "fighter %d: limb at bone %d %s (%d bones)", who, root, dangle ? "hangs from a loose joint" : "falls off", m);
    say(text);
    return true;
}

void piece_step(Piece &pc, const Fighter &f) {
    const int m = static_cast<int>(pc.bone.size());
    for (int k = 0; k < m; ++k) {
        float *p = &pc.p[k * 3], *q = &pc.prev[k * 3];
        for (int c = 0; c < 3; ++c) {
            const float v = (p[c] - q[c]) * 0.985f + (c == 1 ? kRagGravity : 0.0f);
            q[c] = p[c];
            p[c] += v;
        }
    }
    float pin[3] = {};
    const int hang = pc.dangle ? skel_parent(f, pc.root) : -1;  // dangling: the limp joint stays exactly where the game's arm puts it
    if (hang >= 0) {
        float M[16];  // the parent as the game animates it (last bone loop) x the joint's own translation
        ld_mat(f.bones + hang * kBone + 0x90, M);
        const std::uint32_t rb = f.bones + pc.root * kBone;
        const float t[3] = {ldf(rb + 0x100), ldf(rb + 0x104), ldf(rb + 0x108)};
        for (int c = 0; c < 3; ++c) pin[c] = t[0] * M[c] + t[1] * M[4 + c] + t[2] * M[8 + c] + M[12 + c];
    }
    for (int it = 0; it < kRagIterations; ++it) {
        if (hang >= 0)  // the joint itself is held; what hangs below it swings
            for (int c = 0; c < 3; ++c) pc.p[c] = pin[c], pc.prev[c] = pin[c];
        for (int k = 1; k < m; ++k) {
            const int a = pc.par[k];
            if (a < 0) continue;
            float *p = &pc.p[k * 3], *q = &pc.p[a * 3];
            const float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2];
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            const float wi = pc.inv[k], wa = (hang >= 0 && a == 0) ? 0.0f : pc.inv[a], w = wi + wa;
            if (w <= 0) continue;
            const float diff = d > 1e-4f ? (d - pc.rest[k]) / d : 0.0f, mi = diff * wi / w, ma = diff * wa / w;
            p[0] -= dx * mi, p[1] -= dy * mi, p[2] -= dz * mi;
            q[0] += dx * ma, q[1] += dy * ma, q[2] += dz * ma;
        }
        for (int k = 0; k < m; ++k) {  // the floor (severed: the feet at the cut; dangling: the feet now): push out and rub
            float *p = &pc.p[k * 3], *q = &pc.prev[k * 3];
            if (p[1] > -40.0f) {
                p[1] = -40.0f;
                p[0] = q[0] + (p[0] - q[0]) * 0.5f, p[2] = q[2] + (p[2] - q[2]) * 0.5f;
            }
        }
    }
}

void piece_write(const Piece &pc, const Fighter &f) {
    const int m = static_cast<int>(pc.bone.size());
    float A[16], Ai[16], C[16];  // severed: model space at the cut -> model space now (C = A0 x inverse(A now))
    ld_mat(f.actor + 0x1F0, A);
    if (!pc.dangle) {
        if (!mat_inv(A, Ai)) return;
        mat_mul(pc.A0, Ai, C);
    }
    float q[3] = {};  // the ONE point the piece band folds to: its first bone's point on the piece, model space now
    bool has_q = false;
    for (int k = 0; k < m && !pc.dangle && !has_q; ++k)
        if (static_cast<std::size_t>(k) < pc.fold.size() && pc.fold[k] == 2) {
            const float *p = &pc.p[k * 3];
            for (int c = 0; c < 3; ++c) q[c] = p[0] * C[c] + p[1] * C[4 + c] + p[2] * C[8 + c] + C[12 + c];
            has_q = true;
        }
    for (int k = 0; k < m; ++k) {
        if (!bone_ok(f, pc.bone[k])) return;
        int s = k;
        while (s >= 0 && pc.child[s] < 0) s = pc.par[s];
        float mm[16] = {};
        for (int row = 0; row < 3; ++row) {
            const float *v0 = &pc.axes0[k * 9 + row * 3];
            float out[3] = {v0[0], v0[1], v0[2]};
            if (s >= 0) {
                float now[3];
                for (int c = 0; c < 3; ++c) now[c] = pc.p[pc.child[s] * 3 + c] - pc.p[s * 3 + c];
                unit(now);
                turn(&pc.dir0[s * 3], now, v0, out);
            }
            mm[row * 4] = out[0], mm[row * 4 + 1] = out[1], mm[row * 4 + 2] = out[2];
        }
        mm[12] = pc.p[k * 3], mm[13] = pc.p[k * 3 + 1], mm[14] = pc.p[k * 3 + 2], mm[15] = 1.0f;
        float out[16];
        if (pc.dangle) std::memcpy(out, mm, sizeof out);
        else mat_mul(mm, C, out);
        if (!pc.dangle && static_cast<std::size_t>(k) < pc.fold.size() && pc.fold[k]) {  // the cut's two bands (split_weights)
            for (int c = 0; c < 12; ++c)
                if (c % 4 != 3) out[c] *= kGone;
            if (pc.fold[k] == 1) {  // at the stump: where the game draws the cut joint on the body now (parent x the root's translation)
                if (const int sp = skel_parent(f, pc.root); sp >= 0) {
                    float M[16];
                    ld_mat(f.bones + sp * kBone + 0x90, M);
                    const std::uint32_t rb = f.bones + pc.root * kBone;
                    const float t[3] = {ldf(rb + 0x100), ldf(rb + 0x104), ldf(rb + 0x108)};
                    for (int c = 0; c < 3; ++c) out[12 + c] = t[0] * M[c] + t[1] * M[4 + c] + t[2] * M[8 + c] + M[12 + c];
                }
            } else if (has_q) {
                for (int c = 0; c < 3; ++c) out[12 + c] = q[c];
            }
        }
        const std::uint32_t b = f.bones + pc.bone[k] * kBone;
        std::memcpy(ps2::g_ram + ((b + 0x10) & 0x1FFFFFFu), out, 64);
        const std::uint32_t ptr = b + 0x10;
        std::memcpy(ps2::g_ram + ((b + 0xD0) & 0x1FFFFFFu), &ptr, 4);
    }
}

void pieces_tick(int who, const Fighter &f) {
    for (Piece &pc : g_pieces[who].piece)
        if (pc.on) {
            piece_step(pc, f);
            piece_write(pc, f);
        }
}
void pieces_end(int who) {
    for (Piece &pc : g_pieces[who].piece) {
        restore_weights(pc);
        pc.on = false;
    }
}
// the point a limb bleeds from: a severed one from the stump (the root's parent), a dangling one from its limp joint (the root itself)
int bleed_bone(const Fighter &f, int who, int root) {
    if (const Piece *pc = piece_of(who, root); pc && !pc->dangle) return skel_parent(f, root);
    if (std::find(f.hanging.begin(), f.hanging.end(), root) != f.hanging.end())
        if (const int j = limp_joint(f, root); j >= 0) return j;
    return root;
}
