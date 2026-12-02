// (ours, 2026-11-30) REIGNITED: the visual passes of "Ratchet: Deadlocked Reignited" (reignited.hpp says where they run, REIGNITED.md
// "DREADZONE'S LOOK TARGET" what they are for and where each idea comes from). Every pass is a compute pass over plain buffers:
//   depth_main  the GS depth of the shown picture, one value per console pixel (read with the GS's own address tables)
//   ao_main     ambient occlusion from that depth;  ao_blur  a depth-aware blur of it
//   bright      the glow's source: light above a soft threshold, at half the console resolution
//   down / up   the glow's chain of smaller pictures (13-tap down, 3x3 tent up: Jimenez, SIGGRAPH 2014)
//   composite   every screen pixel: sharpening, scene light (inverse tone curve), AO, glow, tone curve, grade; the split compare.

struct P {
    w: u32, h: u32, nw: u32, nh: u32,
    scale: u32, field: u32, flags: u32, split: u32,
    zbp: u32, zpsm: u32, fbw: u32, dbx: u32,
    dby: u32, halved: u32, ao_samples: u32, frame: u32,
    bloom_strength: f32, bloom_threshold: f32, bloom_knee: f32, ao_strength: f32,
    ao_radius: f32, sharpen: f32, vibrance: f32, contrast: f32,
    cool: f32, lift: f32, tan_y: f32, aspect: f32,
    sw: u32, sh: u32, dw: u32, dh: u32,
    soff: u32, doff: u32, boff: u32, view: u32,
    sharp_step: u32, levels: u32, zlim_x: u32, zlim_y: u32,
    zscale_x: f32, zscale_y: f32, own_depth: u32, pad0: u32,
    key_strength: f32, spill_strength: f32, key_x: f32, key_y: f32,
}

@group(0) @binding(0) var<storage, read> vram: array<u32>;
@group(0) @binding(1) var<storage, read> tables: array<u32>;
@group(0) @binding(2) var<storage, read_write> scratch: array<u32>;
@group(0) @binding(3) var<storage, read_write> src: array<u32>;
@group(0) @binding(4) var<storage, read_write> depth: array<f32>;
@group(0) @binding(5) var<storage, read_write> ao: array<f32>;
@group(0) @binding(6) var<storage, read_write> bloom: array<vec4<f32>>;
@group(0) @binding(7) var<uniform> p: P;

const F_GRADE: u32 = 1u;
const F_BLOOM: u32 = 2u;
const F_AO: u32 = 4u;
const F_SHARPEN: u32 = 8u;
const F_LIGHT: u32 = 16u;   // the key light: an overhead floodlight on the surfaces' own normals (from the depth)
const F_SPILL: u32 = 32u;   // light from glowing things (neon, fire, lamps) falling on the surfaces around them

// ---- GS depth addresses (the same tables and page rules as gs.wgsl's locate(), depth formats only) ----
const T_OFFZ32: u32 = 2048u;
const T_OFFZ16: u32 = 12288u;
const T_OFFZ16S: u32 = 16384u;

fn page_addr(bp: u32, bw: u32, x: u32, y: u32, pw: u32, ph: u32) -> u32 {
    let per_row = max(1u, bw * 64u / pw);
    return bp * 256u + ((x / pw) + (y / ph) * per_row) * 8192u;
}

// The depth value at console pixel x, y and sample k, scaled to 0..1 (larger is nearer: the PS2 tests only GEQUAL/GREATER).
fn read_depth(x: u32, y: u32, k: u32) -> f32 {
    if (x > p.zlim_x || y > p.zlim_y) {
        return 0.0;  // outside every 3D shape's scissor: not the scene's depth
    }
    var a = 0u;
    var shift = 0u;
    var full = 4294967296.0;
    var mask = 0xFFFFFFFFu;
    switch p.zpsm {
        case 0x31u {
            a = page_addr(p.zbp, p.fbw, x, y, 64u, 32u) + tables[T_OFFZ32 + (y & 31u) * 64u + (x & 63u)];
            mask = 0xFFFFFFu;
            full = 16777216.0;
        }
        case 0x32u {
            a = page_addr(p.zbp, p.fbw, x, y, 64u, 64u) + tables[T_OFFZ16 + (y & 63u) * 64u + (x & 63u)];
            shift = (a & 2u) * 8u;
            mask = 0xFFFFu;
            full = 65536.0;
        }
        case 0x3Au {
            a = page_addr(p.zbp, p.fbw, x, y, 64u, 64u) + tables[T_OFFZ16S + (y & 63u) * 64u + (x & 63u)];
            shift = (a & 2u) * 8u;
            mask = 0xFFFFu;
            full = 65536.0;
        }
        default {
            a = page_addr(p.zbp, p.fbw, x, y, 64u, 32u) + tables[T_OFFZ32 + (y & 31u) * 64u + (x & 63u)];
        }
    }
    let word = (a & 0x3FFFFFu) >> 2u;
    let at = word * p.scale * p.scale + k;
    if (at >= arrayLength(&vram)) {
        return 0.0;
    }
    return f32((vram[at] >> shift) & mask) / full;
}

// ---- tone curve: ACES filmic fit (Narkowicz 2016) and its exact inverse. The picture is display-ready, so inverse -> add light ->
// forward gives back the original when nothing is added. White (1.0) comes from scene light 7.24.
const TA: f32 = 2.51;
const TB: f32 = 0.03;
const TC: f32 = 2.43;
const TD: f32 = 0.59;
const TE: f32 = 0.14;

fn tone(x: vec3<f32>) -> vec3<f32> {
    let v = max(x, vec3<f32>(0.0));
    return clamp((v * (TA * v + TB)) / (v * (TC * v + TD) + TE), vec3<f32>(0.0), vec3<f32>(1.0));
}

fn untone(y: vec3<f32>) -> vec3<f32> {
    let v = clamp(y, vec3<f32>(0.0), vec3<f32>(1.0));
    // (v*TC - TA) x^2 + (v*TD - TB) x + v*TE = 0, the root >= 0 (qa < 0 for every v <= 1)
    let qa = v * TC - TA;
    let qb = v * TD - TB;
    let qc = v * TE;
    let disc = max(qb * qb - 4.0 * qa * qc, vec3<f32>(0.0));
    return max((-qb - sqrt(disc)) / (2.0 * qa), vec3<f32>(0.0));
}

fn to_lin(s: vec3<f32>) -> vec3<f32> { return pow(max(s, vec3<f32>(0.0)), vec3<f32>(2.2)); }
fn to_disp(l: vec3<f32>) -> vec3<f32> { return pow(max(l, vec3<f32>(0.0)), vec3<f32>(1.0 / 2.2)); }
fn luma(c: vec3<f32>) -> f32 { return dot(c, vec3<f32>(0.2126, 0.7152, 0.0722)); }

fn unpack_px(v: u32) -> vec3<f32> { return unpack4x8unorm(v).rgb; }
fn pack_px(c: vec3<f32>) -> u32 { return pack4x8unorm(vec4<f32>(clamp(c, vec3<f32>(0.0), vec3<f32>(1.0)), 1.0)); }

fn src_at(x: i32, y: i32) -> vec3<f32> {
    let cx = u32(clamp(x, 0, i32(p.w) - 1));
    let cy = u32(clamp(y, 0, i32(p.h) - 1));
    return unpack_px(src[cy * p.w + cx]);
}

// ---- depth and AO (console resolution) ----
@compute @workgroup_size(8, 8)
fn depth_main(@builtin(global_invocation_id) gid: vec3<u32>) {
    if (gid.x >= p.nw || gid.y >= p.nh) {
        return;
    }
    if (p.own_depth != 0u) {
        // the 3D was drawn into a buffer of its own and copied (stretched) onto the shown one: the depth pixel under this one is at
        // the same place of the 3D's own area (Dreadzone Station: 512 x 416 drawn, 512 x 448 shown)
        // Blended between the two nearest depth rows/columns when they lie on one surface: the PS2's Z is linear across a flat
        // surface, so the blend stays on it; taking the nearest one repeated every ~14th row (416 -> 448) and the AO drew stripes.
        let k = (p.scale / 2u) * p.scale + p.scale / 2u;
        let fx = max((f32(gid.x) + 0.5) * p.zscale_x - 0.5, 0.0);
        let fy = max((f32(gid.y) + 0.5) * p.zscale_y - 0.5, 0.0);
        let x0 = min(u32(fx), p.zlim_x);
        let y0 = min(u32(fy), p.zlim_y);
        let x1 = min(x0 + 1u, p.zlim_x);
        let y1 = min(y0 + 1u, p.zlim_y);
        let tx = fx - floor(fx);
        let ty = fy - floor(fy);
        let a = read_depth(x0, y0, k);
        let b = read_depth(x1, y0, k);
        let c = read_depth(x0, y1, k);
        let d = read_depth(x1, y1, k);
        let lo = min(min(a, b), min(c, d));
        let hi = max(max(a, b), max(c, d));
        var z = select(select(a, b, tx >= 0.5), select(c, d, tx >= 0.5), ty >= 0.5);  // across an edge: the nearest one
        if (lo > 0.0 && (hi - lo) <= 0.03 * hi) {
            z = mix(mix(a, b, tx), mix(c, d, tx), ty);
        }
        depth[gid.y * p.nw + gid.x] = z;
        return;
    }
    // the sample the display step shows at the middle of this console pixel (as gs.wgsl display())
    let gx = gid.x * p.scale + p.scale / 2u;
    let gy = gid.y * p.scale + p.scale / 2u;
    var sy = gy;
    if (p.halved != 0u) {
        sy = gy / 2u;
    }
    let k = (sy % p.scale) * p.scale + gx % p.scale;
    depth[gid.y * p.nw + gid.x] = read_depth(p.dbx + gx / p.scale, p.dby + sy / p.scale, k);
}

// View-space position from the PS2 depth. The PS2's Z comes from 1/w, so on any flat surface it is linear across the screen and
// 1/Z gives positions in which flat surfaces stay flat (whatever the game's depth constants): walls never shadow themselves.
// The overall scale is unknown, so every distance below is relative to the pixel's own depth.
fn view_pos(x: i32, y: i32) -> vec4<f32> {
    let cx = clamp(x, 0, i32(p.nw) - 1);
    let cy = clamp(y, 0, i32(p.nh) - 1);
    let z = depth[u32(cy) * p.nw + u32(cx)];
    if (z <= 0.0) {
        return vec4<f32>(0.0, 0.0, 0.0, 0.0);  // nothing drawn with depth here (sky, clear)
    }
    let w = 1.0 / z;
    let ndc = vec2<f32>((f32(cx) + 0.5) / f32(p.nw) * 2.0 - 1.0, 1.0 - (f32(cy) + 0.5) / f32(p.nh) * 2.0);
    return vec4<f32>(ndc.x * p.aspect * p.tan_y * w, ndc.y * p.tan_y * w, w, 1.0);
}

fn closer(c: vec3<f32>, a: vec4<f32>, b: vec4<f32>) -> vec3<f32> {
    // the neighbour on the same surface (the smaller step), so normals stay right at silhouettes
    let da = select(1e30, abs(a.z - c.z), a.w > 0.0);
    let db = select(1e30, abs(b.z - c.z), b.w > 0.0);
    if (da <= db) {
        return a.xyz - c;
    }
    return c - b.xyz;
}

@compute @workgroup_size(8, 8)
fn ao_main(@builtin(global_invocation_id) gid: vec3<u32>) {
    if (gid.x >= p.nw || gid.y >= p.nh) {
        return;
    }
    let x = i32(gid.x);
    let y = i32(gid.y);
    let c4 = view_pos(x, y);
    var result = 1.0;
    let N = p.nw * p.nh;
    let i_px = gid.y * p.nw + gid.x;
    ao[2u * N + 2u * i_px] = 9.0;  // no surface here (sky): no normal
    ao[2u * N + 2u * i_px + 1u] = 0.0;
    if (c4.w > 0.0) {
        let c = c4.xyz;
        let dx = closer(c, view_pos(x + 1, y), view_pos(x - 1, y));
        let dy = closer(c, view_pos(x, y + 1), view_pos(x, y - 1));
        var n = normalize(cross(dx, dy));
        if (dot(n, c) > 0.0) {
            n = -n;  // toward the eye
        }
        ao[2u * N + 2u * i_px] = n.x;
        ao[2u * N + 2u * i_px + 1u] = n.y;
        // one console pixel at this depth, in view units; the AO reach is ao_radius pixels on screen at every depth
        let px = 2.0 * p.tan_y * c.z / f32(p.nh);
        let reach = p.ao_radius * px;
        // interleaved gradient noise (Jimenez 2014) turns the sample spiral per pixel; the blur evens it out
        let noise = fract(52.9829189 * fract(0.06711056 * f32(x) + 0.00583715 * f32(y)));
        let count = max(p.ao_samples, 1u);
        var occ = 0.0;
        for (var i = 0u; i < count; i = i + 1u) {
            let t = (f32(i) + 0.5) / f32(count);
            let angle = (f32(i) * 2.39996323 + noise * 6.2831853);
            let r = p.ao_radius * sqrt(t);
            let o = vec2<f32>(cos(angle), sin(angle)) * r;
            let s4 = view_pos(x + i32(round(o.x)), y + i32(round(o.y)));
            if (s4.w <= 0.0) {
                continue;
            }
            let v = s4.xyz - c;
            let d = length(v);
            if (d < 1e-6) {
                continue;
            }
            let along = dot(n, v) / d;
            let fall = clamp(1.0 - (d * d) / (4.0 * reach * reach), 0.0, 1.0);
            occ = occ + max(along - 0.1, 0.0) * fall;
        }
        result = clamp(1.0 - p.ao_strength * occ / f32(count) * 2.0, 0.0, 1.0);
    }
    ao[gid.y * p.nw + gid.x] = result;
}

@compute @workgroup_size(8, 8)
fn ao_blur(@builtin(global_invocation_id) gid: vec3<u32>) {
    if (gid.x >= p.nw || gid.y >= p.nh) {
        return;
    }
    let x = i32(gid.x);
    let y = i32(gid.y);
    let z0 = depth[gid.y * p.nw + gid.x];
    var sum = 0.0;
    var wsum = 0.0;
    var nsum = vec2<f32>(0.0);  // the surface normals, smoothed on the same surface: the game's flat triangles would show as facets
    for (var j = -2; j <= 2; j = j + 1) {
        for (var i = -2; i <= 2; i = i + 1) {
            let sx = u32(clamp(x + i, 0, i32(p.nw) - 1));
            let sy = u32(clamp(y + j, 0, i32(p.nh) - 1));
            let z = depth[sy * p.nw + sx];
            // same surface: depth within ~3 % (relative, since the scale is unknown)
            let rel = abs(z - z0) / max(z0, 1e-7);
            let wt = select(0.0, 1.0, rel < 0.03 || (z0 <= 0.0 && z <= 0.0));
            sum = sum + ao[sy * p.nw + sx] * wt;
            let N2 = p.nw * p.nh;
            let nx = ao[2u * N2 + 2u * (sy * p.nw + sx)];
            if (nx < 2.0) {
                nsum = nsum + vec2<f32>(nx, ao[2u * N2 + 2u * (sy * p.nw + sx) + 1u]) * wt;
            }
            wsum = wsum + wt;
        }
    }
    ao[p.nw * p.nh + gid.y * p.nw + gid.x] = select(1.0, sum / wsum, wsum > 0.0);
    let N3 = p.nw * p.nh;
    let own = ao[2u * N3 + 2u * (gid.y * p.nw + gid.x)];
    var nb = vec2<f32>(9.0, 0.0);
    if (own < 2.0 && wsum > 0.0) {
        nb = nsum / wsum;
    }
    ao[4u * N3 + 2u * (gid.y * p.nw + gid.x)] = nb.x;
    ao[4u * N3 + 2u * (gid.y * p.nw + gid.x) + 1u] = nb.y;
}

// The smoothed surface normal at console position fx, fy (view space, toward the eye); w = 0 where there is no surface.
fn normal_at(fx: f32, fy: f32) -> vec4<f32> {
    let x = u32(clamp(fx, 0.0, f32(p.nw - 1u)));
    let y = u32(clamp(fy, 0.0, f32(p.nh - 1u)));
    let at = 4u * p.nw * p.nh + 2u * (y * p.nw + x);
    let nx = ao[at];
    if (nx > 2.0) {
        return vec4<f32>(0.0);
    }
    let ny = ao[at + 1u];
    let nz = -sqrt(max(1.0 - nx * nx - ny * ny, 0.0));
    return vec4<f32>(normalize(vec3<f32>(nx, ny, nz)), 1.0);
}

fn ao_at(fx: f32, fy: f32) -> f32 {
    // bilinear from the blurred AO, positions in console pixels
    let px = fx - 0.5;
    let py = fy - 0.5;
    let x0 = i32(floor(px));
    let y0 = i32(floor(py));
    let f = vec2<f32>(px - floor(px), py - floor(py));
    let base = p.nw * p.nh;
    let xa = u32(clamp(x0, 0, i32(p.nw) - 1));
    let xb = u32(clamp(x0 + 1, 0, i32(p.nw) - 1));
    let ya = u32(clamp(y0, 0, i32(p.nh) - 1));
    let yb = u32(clamp(y0 + 1, 0, i32(p.nh) - 1));
    let top = mix(ao[base + ya * p.nw + xa], ao[base + ya * p.nw + xb], f.x);
    let bottom = mix(ao[base + yb * p.nw + xa], ao[base + yb * p.nw + xb], f.x);
    return mix(top, bottom, f.y);
}

// ---- glow ----
fn bloom_at(off: u32, w: u32, h: u32, pos: vec2<f32>) -> vec3<f32> {
    // bilinear, pos in pixels of that level (pixel i covers i..i+1)
    let q = pos - 0.5;
    let x0 = i32(floor(q.x));
    let y0 = i32(floor(q.y));
    let f = q - floor(q);
    let xa = u32(clamp(x0, 0, i32(w) - 1));
    let xb = u32(clamp(x0 + 1, 0, i32(w) - 1));
    let ya = u32(clamp(y0, 0, i32(h) - 1));
    let yb = u32(clamp(y0 + 1, 0, i32(h) - 1));
    let top = mix(bloom[off + ya * w + xa].rgb, bloom[off + ya * w + xb].rgb, f.x);
    let bottom = mix(bloom[off + yb * w + xa].rgb, bloom[off + yb * w + xb].rgb, f.x);
    return mix(top, bottom, f.y);
}

@compute @workgroup_size(8, 8)
fn bright(@builtin(global_invocation_id) gid: vec3<u32>) {
    if (gid.x >= p.dw || gid.y >= p.dh) {
        return;
    }
    // this level-0 pixel covers a block of the picture; up to 4 x 4 reads spread over it
    let block = vec2<f32>(f32(p.w) / f32(p.dw), f32(p.h) / f32(p.dh));
    let n = u32(clamp(ceil(min(block.x, block.y)), 1.0, 4.0));
    var sum = vec3<f32>(0.0);
    var wsum = 0.0;
    for (var j = 0u; j < n; j = j + 1u) {
        for (var i = 0u; i < n; i = i + 1u) {
            let at = (vec2<f32>(f32(gid.x), f32(gid.y)) + (vec2<f32>(f32(i), f32(j)) + 0.5) / f32(n)) * block;
            let s = untone(to_lin(src_at(i32(at.x), i32(at.y))));
            let br = max(s.r, max(s.g, s.b));
            // soft knee threshold (the curve Unity's and Unreal's bloom use)
            let knee = max(p.bloom_knee, 1e-4);
            var soft = clamp(br - p.bloom_threshold + knee, 0.0, 2.0 * knee);
            soft = soft * soft / (4.0 * knee);
            let part = max(soft, br - p.bloom_threshold) / max(br, 1e-4);
            let lit = min(s * part, vec3<f32>(4.0));
            // Karis average: one very bright sample does not flicker the whole glow
            let wt = 1.0 / (1.0 + luma(lit));
            sum = sum + lit * wt;
            wsum = wsum + wt;
        }
    }
    bloom[p.doff + gid.y * p.dw + gid.x] = vec4<f32>(sum / max(wsum, 1e-6), 1.0);
}

@compute @workgroup_size(8, 8)
fn down(@builtin(global_invocation_id) gid: vec3<u32>) {
    if (gid.x >= p.dw || gid.y >= p.dh) {
        return;
    }
    let c = vec2<f32>(f32(gid.x) + 0.5, f32(gid.y) + 0.5) * vec2<f32>(f32(p.sw) / f32(p.dw), f32(p.sh) / f32(p.dh));
    let a = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(-2.0, -2.0));
    let b = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(0.0, -2.0));
    let cc = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(2.0, -2.0));
    let d = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(-1.0, -1.0));
    let e = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(1.0, -1.0));
    let f = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(-2.0, 0.0));
    let g = bloom_at(p.soff, p.sw, p.sh, c);
    let h = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(2.0, 0.0));
    let i = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(-1.0, 1.0));
    let j = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(1.0, 1.0));
    let k = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(-2.0, 2.0));
    let l = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(0.0, 2.0));
    let m = bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(2.0, 2.0));
    let r = (d + e + i + j) * 0.125 + (a + b + g + f) * 0.03125 + (b + cc + h + g) * 0.03125 + (f + g + l + k) * 0.03125 + (g + h + m + l) * 0.03125;
    bloom[p.doff + gid.y * p.dw + gid.x] = vec4<f32>(r, 1.0);
}

@compute @workgroup_size(8, 8)
fn up(@builtin(global_invocation_id) gid: vec3<u32>) {
    if (gid.x >= p.dw || gid.y >= p.dh) {
        return;
    }
    // this level's own glow + the smaller level's, enlarged with a 3x3 tent
    let c = vec2<f32>(f32(gid.x) + 0.5, f32(gid.y) + 0.5) * vec2<f32>(f32(p.sw) / f32(p.dw), f32(p.sh) / f32(p.dh));
    var t = bloom_at(p.soff, p.sw, p.sh, c) * 4.0;
    t = t + (bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(-1.0, 0.0)) + bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(1.0, 0.0))
           + bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(0.0, -1.0)) + bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(0.0, 1.0))) * 2.0;
    t = t + bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(-1.0, -1.0)) + bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(1.0, -1.0))
          + bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(-1.0, 1.0)) + bloom_at(p.soff, p.sw, p.sh, c + vec2<f32>(1.0, 1.0));
    let own = bloom[p.boff + gid.y * p.dw + gid.x].rgb;
    bloom[p.doff + gid.y * p.dw + gid.x] = vec4<f32>(own + t / 16.0, 1.0);
}

// ---- the colour grade (display values): DreadZone default. Never darker overall: mid-tones pinned, a toe lift, contrast only as
// a gentle S around the middle, saturation added only to colours that are already saturated and bright (neon), a touch of cool in
// the brightest light (floodlights). Dirty low-saturation colours are left as they are.
fn grade(s_in: vec3<f32>) -> vec3<f32> {
    var s = clamp(s_in, vec3<f32>(0.0), vec3<f32>(1.0));
    // S around 0.5: unchanged at 0, 0.5 and 1
    s = s + p.contrast * (s - 0.5) * s * (1.0 - s) * 2.0;
    // toe lift: up to `lift` in the deepest shadows, nothing at white
    let inv = 1.0 - s;
    s = s + p.lift * inv * inv * inv;
    let mx = max(s.r, max(s.g, s.b));
    let mn = min(s.r, min(s.g, s.b));
    let sat = (mx - mn) / max(mx, 1e-4);
    let y = luma(s);
    let boost = p.vibrance * smoothstep(0.25, 0.7, sat) * smoothstep(0.2, 0.8, mx);
    s = mix(vec3<f32>(y), s, 1.0 + boost);
    let hi = smoothstep(0.6, 1.0, y) * p.cool;
    s = s * mix(vec3<f32>(1.0), vec3<f32>(0.975, 1.0, 1.03), hi);
    return clamp(s, vec3<f32>(0.0), vec3<f32>(1.0));
}

@compute @workgroup_size(8, 8)
fn composite(@builtin(global_invocation_id) gid: vec3<u32>) {
    if (gid.x >= p.w || gid.y >= p.h) {
        return;
    }
    let x = i32(gid.x);
    let y = i32(gid.y);
    let at = p.field + gid.y * p.w + gid.x;
    if (at >= arrayLength(&scratch)) {
        return;
    }
    // split compare: the original stays left of the line (not written at all), a thin light line marks it
    if (gid.x < p.split) {
        let line = max(2u, p.scale);
        if (gid.x + line >= p.split) {
            scratch[at] = pack_px(vec3<f32>(0.85, 0.85, 0.85));
        }
        return;
    }
    var c = src_at(x, y);
    if ((p.flags & F_SHARPEN) != 0u) {
        // contrast-adaptive sharpening (the idea of AMD's CAS, from its public description), neighbours `sharp_step` pixels away
        let st = i32(max(p.sharp_step, 1u));
        let n = src_at(x, y - st);
        let s = src_at(x, y + st);
        let w = src_at(x - st, y);
        let e = src_at(x + st, y);
        let mn = min(min(min(n, s), min(w, e)), c);
        let mx = max(max(max(n, s), max(w, e)), c);
        let amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3<f32>(0.0001)), vec3<f32>(0.0), vec3<f32>(1.0)));
        let k = -amp * p.sharpen;
        c = clamp((c + (n + s + w + e) * k) / (1.0 + 4.0 * k), vec3<f32>(0.0), vec3<f32>(1.0));
    }
    let light = (p.flags & (F_BLOOM | F_AO | F_LIGHT | F_SPILL)) != 0u;
    if (light || p.view != 0u) {
        let albedo = to_lin(c);  // the picture's own colour stands in for the surface colour the new light falls on
        var scene = untone(albedo);
        let fx = (f32(gid.x) + 0.5) / f32(p.scale);
        let fy = (f32(gid.y) + 0.5) / f32(p.scale);
        var occ = 1.0;
        if ((p.flags & F_AO) != 0u) {
            occ = ao_at(fx, fy);
            scene = scene * occ;
        }
        // KEY LIGHT (add only: never darker than the original): the arena's floodlights from above and a little behind the camera,
        // on the surface's own normal; surfaces turned toward it brighten, the ones turned away keep the original light.
        var keyed = vec3<f32>(0.0);
        if ((p.flags & F_LIGHT) != 0u) {
            let n4 = normal_at(fx, fy);
            if (n4.w > 0.0) {
                let l = normalize(vec3<f32>(p.key_x, p.key_y, -0.6));
                keyed = albedo * (p.key_strength * max(dot(n4.xyz, l), 0.0)) * occ;
                scene = scene + keyed;
            }
        }
        // LIGHT SPILL: the wide glow of neon, fire and lamps used as light on the surfaces around them (their colour times the light)
        if ((p.flags & F_SPILL) != 0u && p.levels > 0u) {
            let pos2 = vec2<f32>(f32(gid.x) + 0.5, f32(gid.y) + 0.5) * vec2<f32>(f32(p.dw) / f32(p.w), f32(p.dh) / f32(p.h));
            let wide = bloom_at(p.boff, p.dw, p.dh, pos2) / f32(p.levels);
            scene = scene + albedo * wide * p.spill_strength * occ;
        }
        var glow = vec3<f32>(0.0);
        if ((p.flags & F_BLOOM) != 0u) {
            let pos = vec2<f32>(f32(gid.x) + 0.5, f32(gid.y) + 0.5) * vec2<f32>(f32(p.dw) / f32(p.w), f32(p.dh) / f32(p.h));
            glow = bloom_at(p.boff, p.dw, p.dh, pos) * (p.bloom_strength / f32(max(p.levels, 1u)));
            scene = scene + glow;
        }
        c = to_disp(tone(scene));
        // debug views (PS2_REIGNITED_VIEW / view=): 1 depth, 2 AO, 3 glow only
        if (p.view == 1u) {
            let z = depth[u32(clamp(fy, 0.0, f32(p.nh - 1u))) * p.nw + u32(clamp(fx, 0.0, f32(p.nw - 1u)))];
            c = vec3<f32>(select(0.0, sqrt(clamp(z * 8.0, 0.0, 1.0)), z > 0.0), select(0.0, fract(z * 256.0), z > 0.0), select(0.3, 0.0, z > 0.0));
        } else if (p.view == 2u) {
            c = vec3<f32>(occ);
        } else if (p.view == 3u) {
            c = to_disp(tone(glow));
        } else if (p.view == 4u) {
            c = to_disp(tone(keyed * 4.0));  // the key light alone (x4 to see it)
        }
    }
    if ((p.flags & F_GRADE) != 0u && p.view == 0u) {
        c = grade(c);
    }
    scratch[at] = pack_px(c);
}
