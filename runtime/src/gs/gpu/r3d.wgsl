// (ours, 2026-11-30 night) REIGNITED 3D (r3d.hpp says what and why). Three steps a picture:
//   vs/fs       the game's own 3D triangles drawn again into a G-buffer: normal (view space) + view depth w, at the output resolution
//   glow_pick   one workgroup per screen tile: the tile's brightest glowing pixel (neon, fire, lamp) becomes a light at its real 3D
//               position (from the G-buffer), with its own colour
//   light       every pixel: the game's colour as the surface colour, lit by the key light (contact shadow marched through the G-buffer),
//               a sky/ground fill and the glow lights; a split compare keeps the original left of a line

struct U {
    w: u32, h: u32, nw: u32, nh: u32,
    scale: u32, field: u32, split: u32, flags: u32,
    focal: f32, far: f32, strength: f32, spill: f32,
    up: vec4<f32>,
    key: vec4<f32>,
    tiles_x: u32, tiles_y: u32, view: u32, fy: f32,  // focal: across (fx); fy: down (the game's own camera, r3d.cpp)
    area: vec4<f32>,  // draw-to-picture scale x, y; the draw's own centre x, y (r3d.cpp Rec)
    rw: u32, rh: u32, rt: u32, nodes: u32,  // ray tracing: its grid, on, BVH nodes (r3d.cpp Rec)
    v3: vec4<f32>,   // v3 look: exposure (r3d.cpp Rec)
    rtk: vec4<f32>,  // sun shadow strength, reflection strength, light-shadow rays, unused
}

@group(0) @binding(0) var<storage, read_write> scratch: array<u32>;
@group(0) @binding(1) var<storage, read_write> src: array<u32>;
@group(0) @binding(2) var gbuf: texture_2d<f32>;
@group(0) @binding(3) var<storage, read_write> lights: array<vec4<f32>>;  // 2 per light: position (w = strength), colour
@group(0) @binding(4) var<uniform> u: U;
@group(0) @binding(5) var<uniform> ug: U;  // the same record, for the G-buffer pipeline's own layout
// RAY TRACING (2026-12-01): the frame's triangles in view space (3 corners each) and their BVH (r3d.cpp bvh_build: 2 vec4 a node,
// min.xyz + first child / first triangle, max.xyz + 0x80000000|count for a leaf), and what the rays found, 3 vec4 per grid cell
@group(0) @binding(6) var<storage, read> tris: array<vec4<f32>>;
@group(0) @binding(7) var<storage, read> nodes: array<vec4<f32>>;
@group(0) @binding(8) var<storage, read_write> rtout: array<vec4<f32>>;
// the light the PS2 baked into the corners (vertex colour, 128 = 1x), drawn with the G-buffer: the texture colour = picture / this
@group(0) @binding(9) var bake: texture_2d<f32>;

// ---------------- G-buffer ----------------
struct VIn {
    @location(0) pos: vec4<f32>,   // console pixel x, y; view depth w; unused
    @location(1) nrm: vec4<f32>,   // the triangle's normal in view space
}
struct VOut {
    @builtin(position) clip: vec4<f32>,
    @location(0) nrm: vec3<f32>,
    @location(1) w: f32,
    @location(2) baked: vec3<f32>,  // the corner colour (0..1 of 255; 128 = the texture as is)
}
struct GOut {
    @location(0) g: vec4<f32>,
    @location(1) baked: vec4<f32>,
}

@vertex
fn vs(i: VIn) -> VOut {
    var o: VOut;
    if (i.pos.w > 0.5) {  // a flat 2D shape (HUD, text, boxes): marks its pixels w = -1 so the light leaves them as the game drew them
        o.clip = vec4<f32>(i.pos.x * ug.area.x / f32(ug.nw) * 2.0 - 1.0, 1.0 - i.pos.y * ug.area.y / f32(ug.nh) * 2.0, 0.0, 1.0);
        o.nrm = vec3<f32>(0.0);
        o.w = -1.0;
        o.baked = vec3<f32>(128.0 / 255.0);
        return o;
    }
    let w = max(i.pos.z, 0.001);
    let x = i.pos.x * ug.area.x / f32(ug.nw) * 2.0 - 1.0;
    let y = 1.0 - i.pos.y * ug.area.y / f32(ug.nh) * 2.0;
    // clip.xy/clip.w = the screen position the game drew; clip.w = w gives perspective-correct attributes; depth = w / far
    o.clip = vec4<f32>(x * w, y * w, clamp(w / ug.far, 0.0, 1.0) * w, w);
    o.nrm = i.nrm.xyz;
    o.w = w;
    o.baked = unpack4x8unorm(bitcast<u32>(i.nrm.w)).rgb;
    return o;
}

@fragment
fn fs(i: VOut) -> GOut {
    var o: GOut;
    o.baked = vec4<f32>(i.baked, 1.0);
    if (i.w < 0.0) { o.g = vec4<f32>(0.0, 0.0, 0.0, -1.0); return o; }
    o.g = vec4<f32>(normalize(i.nrm), i.w);
    return o;
}

// ---------------- helpers ----------------
fn unpack_px(v: u32) -> vec3<f32> { return unpack4x8unorm(v).rgb; }
fn pack_px(c: vec3<f32>) -> u32 { return pack4x8unorm(vec4<f32>(clamp(c, vec3<f32>(0.0), vec3<f32>(1.0)), 1.0)); }
fn to_lin(s: vec3<f32>) -> vec3<f32> { return pow(max(s, vec3<f32>(0.0)), vec3<f32>(2.2)); }
fn to_disp(l: vec3<f32>) -> vec3<f32> { return pow(max(l, vec3<f32>(0.0)), vec3<f32>(1.0 / 2.2)); }
fn luma(c: vec3<f32>) -> f32 { return dot(c, vec3<f32>(0.2126, 0.7152, 0.0722)); }

fn src_at(x: i32, y: i32) -> vec3<f32> {
    let cx = u32(clamp(x, 0, i32(u.w) - 1));
    let cy = u32(clamp(y, 0, i32(u.h) - 1));
    return unpack_px(src[cy * u.w + cx]);
}
fn g_at(x: i32, y: i32) -> vec4<f32> {
    let cx = clamp(x, 0, i32(u.w) - 1);
    let cy = clamp(y, 0, i32(u.h) - 1);
    return textureLoad(gbuf, vec2<i32>(cx, cy), 0);
}
// view-space position of output pixel x, y at depth w (the same projection the G-buffer was drawn with)
fn view_pos(px: f32, py: f32, w: f32) -> vec3<f32> {
    let cx = px / f32(u.scale) / u.area.x - u.area.z;
    let cy = py / f32(u.scale) / u.area.y - u.area.w;
    return vec3<f32>(cx * w / u.focal, cy * w / u.fy, w);
}
// back to the output pixel of a view-space point
fn to_px(p: vec3<f32>) -> vec2<f32> {
    let w = max(p.z, 0.001);
    return vec2<f32>((p.x * u.focal / w + u.area.z) * u.area.x * f32(u.scale), (p.y * u.fy / w + u.area.w) * u.area.y * f32(u.scale));
}

// ---------------- glow lights ----------------
var<workgroup> best_score: array<f32, 256>;
var<workgroup> best_at: array<u32, 256>;

@compute @workgroup_size(256)
fn glow_pick(@builtin(workgroup_id) wid: vec3<u32>, @builtin(local_invocation_index) li: u32) {
    let tw = (u.w + u.tiles_x - 1u) / u.tiles_x;
    let th = (u.h + u.tiles_y - 1u) / u.tiles_y;
    let x0 = wid.x * tw;
    let y0 = wid.y * th;
    var score = 0.0;
    var at = 0xFFFFFFFFu;
    // every 2nd pixel each way at the output resolution (a light is never one pixel wide)
    let step = max(u.scale, 1u) * 2u;
    let cols = (tw + step - 1u) / step;
    let rows = (th + step - 1u) / step;
    for (var k = li; k < cols * rows; k += 256u) {
        let x = x0 + (k % cols) * step;
        let y = y0 + (k / cols) * step;
        if (x >= u.w || y >= u.h) { continue; }
        let g = textureLoad(gbuf, vec2<i32>(i32(x), i32(y)), 0);
        if (g.w <= 0.0) { continue; }  // no 3D surface there (sky, HUD)
        let c = unpack_px(src[y * u.w + x]);
        let mx = max(c.r, max(c.g, c.b));
        let mn = min(c.r, min(c.g, c.b));
        let sat = (mx - mn) / max(mx, 0.001);
        // glowing: bright, and either coloured (neon) or near white (lamps); dull bright floors score low
        let s = smoothstep(0.62, 0.95, mx) * (0.35 + 0.65 * sat);
        if (s > score) { score = s; at = y * u.w + x; }
    }
    best_score[li] = score;
    best_at[li] = at;
    workgroupBarrier();
    for (var n = 128u; n > 0u; n = n >> 1u) {
        if (li < n && best_score[li + n] > best_score[li]) {
            best_score[li] = best_score[li + n];
            best_at[li] = best_at[li + n];
        }
        workgroupBarrier();
    }
    if (li == 0u) {
        let slot = (wid.y * u.tiles_x + wid.x) * 2u;
        let a = best_at[0];
        if (best_score[0] < 0.25 || a == 0xFFFFFFFFu) {
            lights[slot] = vec4<f32>(0.0);
            lights[slot + 1u] = vec4<f32>(0.0);
            return;
        }
        let x = a % u.w;
        let y = a / u.w;
        let g = textureLoad(gbuf, vec2<i32>(i32(x), i32(y)), 0);
        // the light sits just off its surface, toward the camera side of its normal, so it lights its neighbours, not itself
        let p = view_pos(f32(x) + 0.5, f32(y) + 0.5, g.w) + g.xyz * (g.w * 0.02);
        let c = to_lin(unpack_px(src[a]));
        lights[slot] = vec4<f32>(p, best_score[0]);
        lights[slot + 1u] = vec4<f32>(c / max(max(c.r, max(c.g, c.b)), 0.001), g.w);
    }
}

// ---------------- ray tracing ----------------
// One ray through the BVH: the nearest hit within tmax (any = true: the first hit, for shadows). Moller-Trumbore per triangle, a
// stack of 32 (the tree's depth is ~30 Morton levels + a few median splits).
struct Hit { t: f32, tri: u32, }
fn ray_box(o: vec3<f32>, inv: vec3<f32>, mn: vec3<f32>, mx: vec3<f32>, tmax: f32) -> f32 {
    let a = (mn - o) * inv;
    let b = (mx - o) * inv;
    let lo = min(a, b);
    let hi = max(a, b);
    let t0 = max(max(lo.x, lo.y), max(lo.z, 0.0));
    let t1 = min(min(hi.x, hi.y), min(hi.z, tmax));
    return select(-1.0, t0, t0 <= t1);
}
fn trace(o: vec3<f32>, d: vec3<f32>, tmax_in: f32, any: bool) -> Hit {
    var h: Hit;
    h.t = tmax_in;
    h.tri = 0xFFFFFFFFu;
    if (u.nodes == 0u) { return h; }
    let inv = vec3<f32>(1.0) / select(d, vec3<f32>(1e-20), abs(d) < vec3<f32>(1e-20));
    var stack: array<u32, 32>;
    var sp = 1u;
    stack[0] = 0u;
    var steps = 0u;
    loop {
        if (sp == 0u || steps > 4096u) { break; }
        steps++;
        sp--;
        let ni = stack[sp];
        let a = nodes[ni * 2u];
        let b = nodes[ni * 2u + 1u];
        if (ray_box(o, inv, a.xyz, b.xyz, h.t) < 0.0) { continue; }
        let first = bitcast<u32>(a.w);
        let info = bitcast<u32>(b.w);
        if ((info & 0x80000000u) != 0u) {
            let count = info & 0xFFu;
            for (var k = 0u; k < count; k++) {
                let ti = first + k;
                let p0 = tris[ti * 3u].xyz;
                let e1 = tris[ti * 3u + 1u].xyz - p0;
                let e2 = tris[ti * 3u + 2u].xyz - p0;
                let pv = cross(d, e2);
                let det = dot(e1, pv);
                if (abs(det) < 1e-12) { continue; }
                let id = 1.0 / det;
                let tv = o - p0;
                let bu = dot(tv, pv) * id;
                if (bu < 0.0 || bu > 1.0) { continue; }
                let qv = cross(tv, e1);
                let bv = dot(d, qv) * id;
                if (bv < 0.0 || bu + bv > 1.0) { continue; }
                let t = dot(e2, qv) * id;
                if (t > 0.0 && t < h.t) {
                    h.t = t;
                    h.tri = ti;
                    if (any) { return h; }
                }
            }
        } else if (sp + 2u <= 32u) {
            stack[sp] = first;
            stack[sp + 1u] = first + 1u;
            sp += 2u;
        }
    }
    return h;
}
fn tri_normal(ti: u32) -> vec3<f32> {
    let p0 = tris[ti * 3u].xyz;
    return normalize(cross(tris[ti * 3u + 1u].xyz - p0, tris[ti * 3u + 2u].xyz - p0));
}
fn hash2(p: vec2<u32>) -> f32 {
    var h = p.x * 1664525u + p.y * 1013904223u;
    h = (h ^ (h >> 16u)) * 0x45d9f3bu;
    h = h ^ (h >> 16u);
    return f32(h & 0xFFFFu) / 65535.0;
}

// The rays, one grid cell each (the game's own resolution): the sun's shadow, the glow lights' light with their shadows, and the
// floors' and metal's reflection. Out: (glow light rgb, sun visibility), (reflection rgb, reflection weight), (depth w, 0, 0, 0).
@compute @workgroup_size(8, 8)
fn rt_trace(@builtin(global_invocation_id) gid: vec3<u32>) {
    if (gid.x >= u.rw || gid.y >= u.rh) { return; }
    let cell = gid.y * u.rw + gid.x;
    let px = (f32(gid.x) + 0.5) * f32(u.w) / f32(u.rw);
    let py = (f32(gid.y) + 0.5) * f32(u.h) / f32(u.rh);
    let g = g_at(i32(px), i32(py));
    if (g.w <= 0.0) {
        rtout[cell * 4u] = vec4<f32>(0.0, 0.0, 0.0, 1.0);
        rtout[cell * 4u + 1u] = vec4<f32>(0.0);
        rtout[cell * 4u + 2u] = vec4<f32>(-1.0, 0.0, 0.0, 0.0);
        rtout[cell * 4u + 3u] = vec4<f32>(0.0);
        return;
    }
    let n = normalize(g.xyz);
    let p = view_pos(px, py, g.w);
    // start just off the surface (its own triangle must not shadow it): a step that grows with depth, as the triangles do
    let o = p + n * (g.w * 0.003);
    let L = normalize(u.key.xyz);
    var sun = 1.0;
    if (dot(n, -L) > 0.0) {
        // only as far as rtk.w: Dreadzone is indoors, and a ray to the open sky hit the roof everywhere (the whole floor in shadow,
        // cmp/rt-on-10300.png); within this reach Ratchet, the robots, pipes and pillars cast their shadows on what is around them
        let sh = trace(o, -L, u.rtk.w, true);
        if (sh.tri != 0xFFFFFFFFu) { sun = 0.0; }
    } else {
        sun = 0.0;
    }
    // the glow lights (glow_pick's, at their 3D places), each with a shadow ray: neon lights the floor, not through a wall
    var spill = vec3<f32>(0.0);
    let nl = u.tiles_x * u.tiles_y;
    var shadow_rays = 0u;
    for (var k = 0u; k < nl; k++) {
        let lp = lights[k * 2u];
        if (lp.w <= 0.0) { continue; }
        let lc = lights[k * 2u + 1u];
        let d = lp.xyz - p;
        let r = lc.w * 0.25;
        let dist2 = dot(d, d);
        if (dist2 > r * r * 4.0) { continue; }
        let att = 1.0 / (1.0 + dist2 / (r * r * 0.15));
        let ndl = max(dot(n, normalize(d)), 0.0);
        var c = lc.rgb * lp.w * att * ndl;
        if (ndl > 0.0 && luma(c) > 0.02 && shadow_rays < u32(u.rtk.z)) {
            shadow_rays++;
            let dist = sqrt(dist2);
            let sh = trace(o, d / dist, dist * 0.97, true);
            if (sh.tri != 0xFFFFFFFFu) { c = c * 0.08; }
        }
        spill += c;
    }
    // reflection: floors facing up and surfaces seen at a grazing angle (metal, armour), traced for real; what is seen is the game's own
    // colour where the hit is on screen and visible there, else a dim fill (nothing invented)
    let v = normalize(-p);
    let fres = 0.04 + 0.96 * pow(1.0 - max(dot(n, v), 0.0), 5.0);
    let floorness = smoothstep(0.80, 0.95, dot(n, normalize(u.up.xyz)));
    var refl = vec3<f32>(0.0);
    var rk = 0.0;
    let want = max(floorness * 0.85, fres * 0.6);
    if (want > 0.04) {
        let rd = normalize(reflect(-v, n));  // (a jittered rough ray left coloured speckles, cmp/rt-on-10300.png: the blur in rt_at is the roughness)
        let h = trace(o, rd, 1e7, false);
        if (h.tri != 0xFFFFFFFFu) {
            let q = o + rd * h.t;
            let s = to_px(q);
            let on = s.x >= 0.0 && s.y >= 0.0 && s.x < f32(u.w) && s.y < f32(u.h);
            var col = vec3<f32>(0.0);
            var seen = false;
            if (on && g_at(i32(s.x), i32(s.y)).w >= 0.0) {  // not under the HUD (w = -1: the HUD's icons were mirrored in the deck, rt5-full)
                // on screen: the game's colour there (hidden behind something or not: a dark fill for hidden hits flickered between
                // neighbours, the speckle in cmp/rt-on-10300.png)
                col = to_lin(src_at(i32(s.x), i32(s.y)));
                seen = true;
            }
            if (!seen) {
                let hn = tri_normal(h.tri);
                col = vec3<f32>(0.10, 0.10, 0.12) * (0.6 + 0.4 * abs(dot(hn, normalize(u.up.xyz))));
            }
            refl = col;
            rk = want;
        } else {
            refl = to_lin(src_at(i32(u.w / 2u), 2)) * 0.8;  // out of the scene: the sky the game drew at the top
            rk = want * 0.7;
        }
    }
    // LIGHT BOUNCE (GI, one bounce; 2026-12-01, his order "RT reflections, RT GI"): 4 rays into the hemisphere over the surface, cosine-
    // weighted; what each hits brings back the colour the game lit it with (on screen and not under the HUD), a dim sky where the ray
    // leaves the scene. Neon walls tint the floor beside them, a red pillar warms what faces it. Noisy at 4 rays: rt_at's 4x4 tent
    // smooths it (a temporal pass comes next, with the camera known for reprojection).
    var bounce = vec3<f32>(0.0);
    if (u.v3.y > 0.0) {
        let axis = select(vec3<f32>(1.0, 0.0, 0.0), vec3<f32>(0.0, 1.0, 0.0), abs(n.x) > 0.9);
        let tx = normalize(cross(axis, n));
        let ty = cross(n, tx);
        for (var k = 0u; k < 4u; k++) {
            let u1 = hash2(gid.xy + vec2<u32>(k * 17u, k * 31u + 5u));
            let u2 = hash2(gid.yx * 7u + vec2<u32>(k * 13u + 3u, k));
            let rr = sqrt(u1);
            let ph = 6.2831853 * u2;
            let dir = normalize(tx * (rr * cos(ph)) + ty * (rr * sin(ph)) + n * sqrt(max(1.0 - u1, 0.0)));
            let h = trace(o, dir, 1e7, false);
            var col = to_lin(src_at(i32(u.w / 2u), 2)) * 0.5;  // out of the scene: the sky the game drew at the top
            if (h.tri != 0xFFFFFFFFu) {
                let s = to_px(o + dir * h.t);
                col = vec3<f32>(0.06);  // hidden from the camera: a dim fill
                if (s.x >= 0.0 && s.y >= 0.0 && s.x < f32(u.w) && s.y < f32(u.h) && g_at(i32(s.x), i32(s.y)).w >= 0.0) {
                    col = to_lin(src_at(i32(s.x), i32(s.y)));
                }
            }
            bounce += col;
        }
        bounce = bounce * 0.25;
    }
    rtout[cell * 4u] = vec4<f32>(spill, sun);
    rtout[cell * 4u + 1u] = vec4<f32>(refl, rk);
    rtout[cell * 4u + 2u] = vec4<f32>(g.w, 0.0, 0.0, 0.0);
    rtout[cell * 4u + 3u] = vec4<f32>(bounce, 0.0);
}
// the traced results at a picture pixel: of the 4 nearest cells, those on the same surface (depth within 3%), weighted bilinearly
struct RtSample { a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, ok: bool, }
fn rt_at(px: f32, py: f32, w: f32) -> RtSample {
    var s: RtSample;
    s.a = vec4<f32>(0.0);
    s.b = vec4<f32>(0.0);
    s.c = vec4<f32>(0.0);
    let fx = px * f32(u.rw) / f32(u.w) - 0.5;
    let fy = py * f32(u.rh) / f32(u.h) - 0.5;
    let x0 = i32(floor(fx));
    let y0 = i32(floor(fy));
    var wsum = 0.0;
    // 4 x 4 cells with a tent 2 cells wide: the denoise (one ray a cell; a 2 x 2 bilinear left the speckle)
    for (var dy = -1; dy <= 2; dy++) {
        for (var dx = -1; dx <= 2; dx++) {
            let cx = clamp(x0 + dx, 0, i32(u.rw) - 1);
            let cy = clamp(y0 + dy, 0, i32(u.rh) - 1);
            let c = u32(cy) * u.rw + u32(cx);
            let cw = rtout[c * 4u + 2u].x;
            if (cw <= 0.0 || abs(cw - w) > w * 0.03) { continue; }
            let k = max(1.0 - abs(fx - f32(x0 + dx)) * 0.5, 0.0) * max(1.0 - abs(fy - f32(y0 + dy)) * 0.5, 0.0) + 1e-4;
            s.a += rtout[c * 4u] * k;
            s.b += rtout[c * 4u + 1u] * k;
            s.c += rtout[c * 4u + 3u] * k;
            wsum += k;
        }
    }
    s.ok = wsum > 0.0;
    if (s.ok) {
        s.a /= wsum;
        s.b /= wsum;
        s.c /= wsum;
    }
    return s;
}

// ---------------- light ----------------
@compute @workgroup_size(8, 8)
fn light(@builtin(global_invocation_id) gid: vec3<u32>) {
    if (gid.x >= u.w || gid.y >= u.h) { return; }
    let at = u.field + gid.y * u.w + gid.x;
    if (at >= arrayLength(&scratch)) { return; }
    if (gid.x < u.split) {
        if (gid.x + max(2u, u.scale) >= u.split) { scratch[at] = pack_px(vec3<f32>(0.85)); }
        return;
    }
    let x = i32(gid.x);
    let y = i32(gid.y);
    let g = g_at(x, y);
    let c = src_at(x, y);
    if (g.w <= 0.0) {
        if (u.view != 0u) { scratch[at] = pack_px(select(vec3<f32>(0.0), vec3<f32>(1.0, 0.0, 1.0), g.w < 0.0)); }
        return;  // not a 3D surface (sky) or a flat 2D shape over it (HUD, text, boxes): exactly the game's
    }
    let ng = normalize(g.xyz);
    let p = view_pos(f32(gid.x) + 0.5, f32(gid.y) + 0.5, g.w);
    // per-pixel surface detail from the texture itself (panels, rivets, grates): the brightness slope of the game's own picture across
    // this surface bends the normal, as a remaster's normal map would; only between pixels of the same surface (similar depth)
    let st = i32(max(u.scale, 1u));
    let gl = g_at(x - st, y);
    let gr = g_at(x + st, y);
    let gu = g_at(x, y - st);
    let gd = g_at(x, y + st);
    let same = abs(gl.w - g.w) < g.w * 0.02 && abs(gr.w - g.w) < g.w * 0.02 && abs(gu.w - g.w) < g.w * 0.02 && abs(gd.w - g.w) < g.w * 0.02;
    var n = ng;
    if (same) {
        let dx = luma(src_at(x + st, y)) - luma(src_at(x - st, y));
        let dy = luma(src_at(x, y + st)) - luma(src_at(x, y - st));
        let t = normalize(vec3<f32>(1.0, 0.0, 0.0) - ng * ng.x);
        let b = normalize(vec3<f32>(0.0, 1.0, 0.0) - ng * ng.y);
        n = normalize(ng - (t * dx + b * dy) * 1.6);
    }
    if (u.view == 1u) { scratch[at] = pack_px(n * vec3<f32>(0.5, -0.5, -0.5) + 0.5); return; }

    // key light from above (u.key, view space), with a contact shadow: march toward the light through the 3D scene
    let L = normalize(u.key.xyz);
    let ndl = max(dot(n, -L), 0.0);
    var shadow = 1.0;
    if (ndl > 0.0 && u.rt == 0u) {  // (the march only without ray tracing)
        let reach = g.w * 0.12;
        for (var i = 1; i <= 12; i++) {
            let q = p - L * (reach * f32(i) / 12.0);
            let s = to_px(q);
            if (s.x < 0.0 || s.y < 0.0 || s.x >= f32(u.w) || s.y >= f32(u.h)) { break; }
            let gw = g_at(i32(s.x), i32(s.y)).w;
            // something in front of the marched point, but not far in front (a thin object, not the far wall behind a gap)
            if (gw > 0.0 && gw < q.z - g.w * 0.004 && gw > q.z - reach * 0.6) { shadow = 0.25; break; }
        }
    }
    // sky / ground fill on the real normal
    let up = normalize(u.up.xyz);
    let hemi = mix(0.55, 1.0, dot(n, -up) * 0.5 + 0.5);
    // light from the glowing things, at their 3D positions
    var spill = vec3<f32>(0.0);
    let nl = u.tiles_x * u.tiles_y;
    for (var k = 0u; k < nl; k++) {
        let lp = lights[k * 2u];
        if (lp.w <= 0.0) { continue; }
        let lc = lights[k * 2u + 1u];
        let d = lp.xyz - p;
        let r = lc.w * 0.25;  // its reach grows with its distance from the camera (a lamp far away lights a bigger room in pixels)
        let dist2 = dot(d, d);
        if (dist2 > r * r * 4.0) { continue; }
        let att = 1.0 / (1.0 + dist2 / (r * r * 0.15));
        spill += lc.rgb * lp.w * att * max(dot(n, normalize(d)), 0.0);
    }
    // RAY TRACED (u.rt): the sun's shadow and the glow lights' light come from real rays through the 3D scene (rt_trace), not from the
    // marches above; deeper shadows than the march's 0.25 floor so it shows (his "very noticeable")
    let rs = rt_at(f32(gid.x) + 0.5, f32(gid.y) + 0.5, g.w);
    let use_rt = u.rt != 0u && rs.ok;
    if (use_rt) {
        shadow = mix(1.0, 0.12, (1.0 - rs.a.w) * u.rtk.x);
        spill = rs.a.rgb;
    }
    // gloss: metal floors and armour catch the key light (Schlick Fresnel, Blinn-Phong lobe on the detail normal)
    let v = normalize(-p);
    let hv = normalize(-L + v);
    let fres = 0.04 + 0.96 * pow(1.0 - max(dot(n, v), 0.0), 5.0);
    let spec = pow(max(dot(n, hv), 0.0), 64.0) * (0.35 + fres) * 0.45 * shadow;

    // TEXTURE COLOUR BASE (2026-12-01, Spyro Reignited guide step 1): the GS drew texture * corner colour / 128, so with ray tracing the
    // texture's own colour is the picture divided by the baked corner light, and OUR light replaces the PS2's (before, our light was
    // multiplied onto the already-lit picture: a shadow could only darken what the PS2 baked). Kept within reason: corners darker than
    // 1/4 are not divided further (a black corner says nothing about its texture).
    let bk = textureLoad(bake, vec2<i32>(x, y), 0).rgb * (255.0 / 128.0);
    var albedo = to_lin(c);
    // only the baked BRIGHTNESS is divided out, its colour stays: Deadlocked tints whole models through their corners (the green robots,
    // cmp/alb-bake-10300.png), and that colour is the game's look, not light
    // and only HALF of it (the square root): the PS2 lit Dreadzone's deck at 2x on purpose (its bright arena floor is the game's feel);
    // dividing all of it out left the deck at 45% of its brightness (luma 58-72 vs 126-172, cmp/alb2-full-10300.png)
    // v3 is a CHOICE for him (flags bit 0, PS2_R3D_V3=1), not the approved v2 the RAY TRACING row ships with
    if (use_rt && (u.flags & 1u) != 0u) { albedo = to_lin(clamp(c / sqrt(max(luma(bk), 0.25)), vec3<f32>(0.0), vec3<f32>(1.0))); }
    if (u.view == 7u) { scratch[at] = pack_px(bk * 0.5); return; }  // the baked corner light (0.5 = 128)
    // the light is balanced around 1 so it shapes the scene instead of darkening it: lit tops and fronts above 1, turned-away sides below
    // contrast raised after the light-only view (cmp/crop16, 23:15) came out almost one flat grey: lit faces and shaded faces now differ
    // about 2:1, still centred near 1 so the scene keeps its brightness
    // with ray tracing the sun and its shadow carry the picture (his "very noticeable", 2026-12-01): lit faces ~1.45, faces in shadow ~0.45
    // (about 3:1; the version before, ~2:1, read as "not a dramatic remaster"); highlights roll off softly at the end (soft_knee)
    var lit = 0.70 + 1.05 * (ndl * shadow - 0.30) + 0.40 * (hemi - 0.78);
    if (use_rt) { lit = 0.30 + 1.30 * ndl * shadow + 0.45 * (hemi - 0.78); }
    var out = albedo * mix(1.0, lit, u.strength) + albedo * spill * u.spill + vec3<f32>(spec * u.strength);

    // reflections on the floors (Dreadzone's polished metal decks): march the mirrored view ray through the real 3D scene (G-buffer) and
    // take the colour the game drew where it lands, fading at the screen edges and with roughness from the detail normal's bumpiness
    let floorness = smoothstep(0.80, 0.95, dot(ng, normalize(u.up.xyz)));  // facing up like the floors
    if (use_rt) {
        // traced reflections: what the mirrored ray really hit (rt_trace), on floors and grazing metal alike
        // part mirror, part added sheen: replacing up to 85% of the white deck with what it mirrors made it grey and dark
        // (cmp/rt2-r1500-10300.png); a polished deck keeps its own brightness and gains the reflection on top
        let rk = clamp(rs.b.w * u.rtk.y * u.strength, 0.0, 1.0);
        out = mix(out, rs.b.rgb, rk * (0.30 + 0.40 * fres));  // a mirror only (the added sheen greyed the deck's own markings over)
    } else if (floorness > 0.0) {
        let r = reflect(-v, normalize(mix(ng, n, 0.35)));
        let reach = g.w * 0.8;
        var hit = vec3<f32>(0.0);
        var found = 0.0;
        for (var i = 1; i <= 24; i++) {
            let q = p + r * (reach * f32(i * i) / 576.0);
            let s = to_px(q);
            if (s.x < 0.0 || s.y < 0.0 || s.x >= f32(u.w) || s.y >= f32(u.h) || q.z <= 1.0) { break; }
            let gw = g_at(i32(s.x), i32(s.y)).w;
            if (g_at(i32(s.x), i32(s.y)).w < 0.0) { break; }  // under the HUD: what the game drew there is not the scene
            // a hit right beside the start is the surface itself or the shape standing on it (Ratchet's own outline smeared around his
            // head in cmp/crop12, 23:05): only hits a real distance away count
            let travelled = reach * f32(i * i) / 576.0;
            if (gw > 0.0 && gw < q.z && gw > q.z - reach * 0.08 && travelled > g.w * 0.06) {
                let edge = min(min(s.x, f32(u.w) - s.x), min(s.y, f32(u.h) - s.y)) / (0.12 * f32(u.w));
                // brushed metal blurs what it mirrors, more the farther the hit: a box of samples around the hit, wider with distance
                // (single-pixel hits drew hard shard-like streaks off the floor debris, cmp/crop17, 23:18)
                let br = i32(clamp(travelled / g.w * 40.0, 1.0, 10.0) * f32(max(u.scale, 1u)));
                var acc = vec3<f32>(0.0);
                for (var by = -1; by <= 1; by++) {
                    for (var bx = -1; bx <= 1; bx++) {
                        acc += to_lin(src_at(i32(s.x) + bx * br, i32(s.y) + by * br));
                    }
                }
                hit = acc / 9.0;
                found = clamp(edge, 0.0, 1.0);
                break;
            }
        }
        let k = floorness * found * (0.18 + 0.55 * fres) * u.strength;
        out = mix(out, hit, k);
    }
    if (u.view == 2u) { out = vec3<f32>(lit * 0.5) + spill * 0.5; }
    if (u.view == 5u) { out = vec3<f32>(select(1.0, rs.a.w, use_rt)); }  // the sun's traced visibility
    if (u.view == 6u) { out = select(vec3<f32>(0.0), rs.b.rgb * rs.b.w, use_rt); }  // the traced reflection
    if (use_rt && u.v3.y > 0.0) { out += albedo * rs.c.rgb * u.v3.y; }  // the bounced light (GI) falls on the surface's own colour
    if (u.view == 8u) { out = select(vec3<f32>(0.0), rs.c.rgb, use_rt); }  // the bounce light alone
    if (use_rt && (u.flags & 1u) != 0u) { out = out * u.v3.x; }  // v3: back to the original's overall brightness (the knee keeps whites)
    // highlights roll off above 0.8 instead of clipping to white (the 3:1 light pushes white decks past 1)
    let knee = vec3<f32>(0.8) + vec3<f32>(0.2) * (vec3<f32>(1.0) - exp(-(max(out, vec3<f32>(0.8)) - vec3<f32>(0.8)) / 0.2));
    out = select(out, knee, out > vec3<f32>(0.8));
    scratch[at] = pack_px(to_disp(out));
}
