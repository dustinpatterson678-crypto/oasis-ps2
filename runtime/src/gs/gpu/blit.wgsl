const SHARPNESS: f32 = 0.14;
// Smooth edges: how slanted an edge must be (smaller direction part / larger one) and how far along it the blend may reach.
const EDGE_SLANT: f32 = 0.04;
const EDGE_REACH: f32 = 6.0;

struct Blit {
    width: u32,
    height: u32,
    current: u32,
    previous: u32,
    blend: u32,
    out_width: u32,
    out_height: u32,
    options: u32,
}

@group(0) @binding(0) var<storage, read> pixels: array<u32>;
@group(0) @binding(1) var<uniform> blit: Blit;

struct VertexOut {
    @builtin(position) position: vec4<f32>,
    @location(0) uv: vec2<f32>,
}

@vertex
fn vs(@builtin(vertex_index) i: u32) -> VertexOut {
    let p = vec2<f32>(f32((i << 1u) & 2u), f32(i & 2u));
    var o: VertexOut;
    o.position = vec4<f32>(p * 2.0 - 1.0, 0.0, 1.0);
    o.uv = vec2<f32>(p.x, 1.0 - p.y);
    return o;
}

fn texel(base: u32, x: i32, y: i32) -> vec4<f32> {
    let cx = u32(clamp(x, 0, i32(blit.width) - 1));
    let cy = u32(clamp(y, 0, i32(blit.height) - 1));
    return unpack4x8unorm(pixels[base + cy * blit.width + cx]);
}

// Three ways to enlarge the picture to the window (bit 2 below). Sharp (the default of bit 1 = 0): every PS2 pixel stays a hard square and only
// its border blends, the way an emulator shows it. Soft (bit 1): a plain smooth blend between neighbouring pixels everywhere,
// which is closest to what a TV did to the picture. Sharp (bit 2): see sharp_scene.
fn sample(base: u32, uv: vec2<f32>) -> vec4<f32> {
    let size = vec2<f32>(f32(blit.width), f32(blit.height));
    let t = uv * size;
    var p: vec2<f32>;
    if ((blit.options & 6u) != 0u) {
        p = t - 0.5;
    } else {
        let scale = max(floor(vec2<f32>(f32(blit.out_width), f32(blit.out_height)) / size), vec2<f32>(1.0));
        let d = fract(t) - 0.5;
        let region = 0.5 - 0.5 / scale;
        p = floor(t) + (d - clamp(d, -region, region)) * scale;
    }
    let origin = floor(p);
    let f = p - origin;
    let x = i32(origin.x);
    let y = i32(origin.y);
    let top = mix(texel(base, x, y), texel(base, x + 1, y), f.x);
    let bottom = mix(texel(base, x, y + 1), texel(base, x + 1, y + 1), f.x);
    return mix(top, bottom, f.y);
}

fn scene(uv: vec2<f32>) -> vec3<f32> {
    var c = sample(blit.current, uv).rgb;
    if (blit.blend != 0u) { c = (c + sample(blit.previous, uv).rgb) * 0.5; }
    return c;
}

// Catmull-Rom weights (the cubic that passes through every source pixel and has a little overshoot at edges) for the four source
// pixels at offsets -1, 0, 1, 2 around a position with fraction f. Published in 1974; this is the textbook polynomial.
fn catmull_rom(f: f32) -> vec4<f32> {
    let f2 = f * f;
    let f3 = f2 * f;
    return vec4<f32>(-0.5 * f3 + f2 - 0.5 * f, 1.5 * f3 - 2.5 * f2 + 1.0, -1.5 * f3 + 2.0 * f2 + 0.5 * f, 0.5 * f3 - 0.5 * f2);
}

// Bilinear weights over the four source columns (or rows) -1, 0, 1, 2 around the pixel at floor(p), for a position u (in pixels
// from floor(p), between -1 and 2).
fn linear_weights(u: f32) -> vec4<f32> {
    let b = floor(u);
    let t = u - b;
    if (b < 0.0) { return vec4<f32>(1.0 - t, t, 0.0, 0.0); }
    if (b < 1.0) { return vec4<f32>(0.0, 1.0 - t, t, 0.0); }
    return vec4<f32>(0.0, 0.0, 1.0 - t, t);
}

fn row4(a: vec3<f32>, b: vec3<f32>, c: vec3<f32>, d: vec3<f32>, w: vec4<f32>) -> vec3<f32> {
    return a * w.x + b * w.y + c * w.z + d * w.w;
}

// Sharp look: a Catmull-Rom cubic enlargement (text and the health bar keep their edges, unlike a plain blend), then a light
// contrast-adaptive sharpening: the pixel is pushed away from the average of its four neighbours on the screen, less where the
// neighbourhood is already near black or white (so that edges do not get halos). Written from the public description of the idea
// (the amount follows how much room there is to the nearest of 0 and 1), not from any source code.
// The 4x4 source pixels around the position are read once (16 reads; the soft look reads 4) into named variables (an array that is
// indexed while running was slower on the Intel chip), and the cubic and the four neighbour blends are all taken from them.
// With `edges` the edge smoothing follows (edge_aa), and the five source pixels its test reads, which always lie in this 4x4 block,
// are taken from these reads: the same values, without reading them again.
fn sharp_scene(uv: vec2<f32>, edges: bool) -> vec3<f32> {
    let size = vec2<f32>(f32(blit.width), f32(blit.height));
    let p = uv * size - 0.5;
    let origin = floor(p);
    let f = p - origin;
    let x = i32(origin.x);
    let y = i32(origin.y);
    let t00 = scene_texel(x + -1, y + -1);
    let t01 = scene_texel(x + 0, y + -1);
    let t02 = scene_texel(x + 1, y + -1);
    let t03 = scene_texel(x + 2, y + -1);
    let t10 = scene_texel(x + -1, y + 0);
    let t11 = scene_texel(x + 0, y + 0);
    let t12 = scene_texel(x + 1, y + 0);
    let t13 = scene_texel(x + 2, y + 0);
    let t20 = scene_texel(x + -1, y + 1);
    let t21 = scene_texel(x + 0, y + 1);
    let t22 = scene_texel(x + 1, y + 1);
    let t23 = scene_texel(x + 2, y + 1);
    let t30 = scene_texel(x + -1, y + 2);
    let t31 = scene_texel(x + 0, y + 2);
    let t32 = scene_texel(x + 1, y + 2);
    let t33 = scene_texel(x + 2, y + 2);
    // one screen pixel in source pixels (at most one source pixel, so the neighbours stay inside the 4x4 block)
    let d = clamp(size / vec2<f32>(f32(blit.out_width), f32(blit.out_height)), vec2<f32>(0.0), vec2<f32>(0.99));
    let cx = catmull_rom(f.x);
    let cy = catmull_rom(f.y);
    let lx = linear_weights(f.x);
    let ly = linear_weights(f.y);
    let wxm = linear_weights(f.x - d.x);
    let wxp = linear_weights(f.x + d.x);
    let wyn = linear_weights(f.y - d.y);
    let wys = linear_weights(f.y + d.y);
    let c = row4(t00, t01, t02, t03, cx) * cy.x + row4(t10, t11, t12, t13, cx) * cy.y + row4(t20, t21, t22, t23, cx) * cy.z + row4(t30, t31, t32, t33, cx) * cy.w;
    let n = row4(t00, t01, t02, t03, lx) * wyn.x + row4(t10, t11, t12, t13, lx) * wyn.y + row4(t20, t21, t22, t23, lx) * wyn.z + row4(t30, t31, t32, t33, lx) * wyn.w;
    let s = row4(t00, t01, t02, t03, lx) * wys.x + row4(t10, t11, t12, t13, lx) * wys.y + row4(t20, t21, t22, t23, lx) * wys.z + row4(t30, t31, t32, t33, lx) * wys.w;
    let w = row4(t00, t01, t02, t03, wxm) * ly.x + row4(t10, t11, t12, t13, wxm) * ly.y + row4(t20, t21, t22, t23, wxm) * ly.z + row4(t30, t31, t32, t33, wxm) * ly.w;
    let e = row4(t00, t01, t02, t03, wxp) * ly.x + row4(t10, t11, t12, t13, wxp) * ly.y + row4(t20, t21, t22, t23, wxp) * ly.z + row4(t30, t31, t32, t33, wxp) * ly.w;
    let mn = min(min(min(n, s), min(w, e)), c);
    let mx = max(max(max(n, s), max(w, e)), c);
    let amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3<f32>(0.0001)), vec3<f32>(0.0), vec3<f32>(1.0)));
    let k = -amp * SHARPNESS;
    let sharp = (c + (n + s + w + e) * k) / (1.0 + 4.0 * k);
    if (!edges) { return sharp; }
    // edge_aa's source pixel (the one uv falls in) is the block's (1, 1) or (2, 2) or a mix of the two per axis
    let at = vec2<i32>(floor(uv * size));
    let dx = at.x - x;
    let dy = at.y - y;
    if (dx < 0 || dx > 1 || dy < 0 || dy > 1) { return edge_aa(uv, sharp); }
    let xl = dx == 1;
    let yl = dy == 1;
    // the corners of the 3x3 around it and its middle: block columns dx, dx + 1, dx + 2 and rows dy, dy + 1, dy + 2
    let nw = luma(select(select(t00, t01, xl), select(t10, t11, xl), yl));
    let ne = luma(select(select(t02, t03, xl), select(t12, t13, xl), yl));
    let sw = luma(select(select(t20, t21, xl), select(t30, t31, xl), yl));
    let se = luma(select(select(t22, t23, xl), select(t32, t33, xl), yl));
    let m = luma(select(select(t11, t12, xl), select(t21, t22, xl), yl));
    // (edge_tail reads the plain blend scene(uv) again: the same blend from the block's middle four gave a few window pixels one step
    // apart, PS2_BLIT_CHECK, since the compiler rounds the position's arithmetic differently there)
    return edge_tail(uv, sharp, nw, ne, sw, se, m);
}

fn luma(c: vec3<f32>) -> f32 { return dot(c, vec3<f32>(0.299, 0.587, 0.114)); }

// The colour of one source pixel (no blending between pixels): the cheap read the edge test uses.
fn scene_texel(x: i32, y: i32) -> vec3<f32> {
    var c = texel(blit.current, x, y).rgb;
    if (blit.blend != 0u) { c = (c + texel(blit.previous, x, y).rgb) * 0.5; }
    return c;
}

fn edge_aa(uv: vec2<f32>, center: vec3<f32>) -> vec3<f32> {
    // Fast approximate edge AA, evaluated in image space. Flat regions return
    // unchanged, while edge direction controls subpixel reconstruction.
    // The edge test reads the five source pixels around this one (one read each, instead of a smooth
    // blend per neighbour): most of the picture is flat and stops here, so this is what the picture costs.
    let c = vec2<i32>(floor(uv * vec2<f32>(f32(blit.width), f32(blit.height))));
    let nw = luma(scene_texel(c.x - 1, c.y - 1));
    let ne = luma(scene_texel(c.x + 1, c.y - 1));
    let sw = luma(scene_texel(c.x - 1, c.y + 1));
    let se = luma(scene_texel(c.x + 1, c.y + 1));
    let m = luma(scene_texel(c.x, c.y));
    return edge_tail(uv, center, nw, ne, sw, se, m);
}

// The rest of edge_aa from the brightness of the five source pixels.
fn edge_tail(uv: vec2<f32>, center: vec3<f32>, nw: f32, ne: f32, sw: f32, se: f32, m: f32) -> vec3<f32> {
    let texel_step = 1.0 / vec2<f32>(f32(blit.width), f32(blit.height));
    let low = min(m, min(min(nw, ne), min(sw, se)));
    let high = max(m, max(max(nw, ne), max(sw, se)));
    if (high - low < max(0.0312, high * 0.125)) { return center; }
    var direction = vec2<f32>(-((nw + ne) - (sw + se)), (nw + sw) - (ne + se));
    let reduce = max((nw + ne + sw + se) * 0.03125, 0.0078125);
    // The dotted noise the first version left along hard edges (health bar ends, text) came from here: an edge that is nearly
    // straight up/down or left/right got a direction of up to 8 source pixels, so the blend reached far along the edge and pulled in
    // unrelated dark and bright pixels as dots and ticks. A straight edge has no stairs to smooth, so it is left alone, and the
    // reach along a slanted one is at most EDGE_REACH source pixels.
    let ax = abs(direction.x);
    let ay = abs(direction.y);
    if (min(ax, ay) < max(max(ax, ay) * EDGE_SLANT, reduce)) { return center; }
    direction = clamp(direction / (min(ax, ay) + reduce), vec2<f32>(-EDGE_REACH), vec2<f32>(EDGE_REACH)) * texel_step;
    // The blends along the edge are taken from the plain smooth blend (4 reads each; the cubic would cost 16 each), and what they change
    // against the plain blend at this pixel is added to `center`. For the soft and crisp looks `center` is that blend itself, so the
    // result is the blend along the edge; for Sharp the cubic and the sharpening stay (text stays crisp) and the stairs are smoothed on top.
    let plain = scene(uv);
    let a = 0.5 * (scene(uv - direction / 6.0) + scene(uv + direction / 6.0));
    let b = a * 0.5 + 0.25 * (scene(uv - direction * 0.5) + scene(uv + direction * 0.5));
    let lb = luma(b);
    return center + (select(b, a, lb < low || lb > high) - plain);
}

// A plain smooth blend of the four source pixels around p (in source pixels, from the corner of the first).
fn smooth_at(p: vec2<f32>) -> vec3<f32> {
    let origin = floor(p);
    let f = p - origin;
    let x = i32(origin.x);
    let y = i32(origin.y);
    let top = mix(scene_texel(x, y), scene_texel(x + 1, y), f.x);
    let bottom = mix(scene_texel(x, y + 1), scene_texel(x + 1, y + 1), f.x);
    return mix(top, bottom, f.y);
}

// A picture bigger than the window (an upscaled one in a smaller window): the looks above enlarge, and reading a few source pixels
// per screen pixel skips the rest, which put jagged steps along thin edges such as text. Here every screen pixel is the average of
// the source area it covers (2 to 6 smooth reads each way), the clean reduction that upscaling is for; it needs no edge smoothing.
fn reduced_scene(uv: vec2<f32>) -> vec3<f32> {
    let size = vec2<f32>(f32(blit.width), f32(blit.height));
    let footprint = size / vec2<f32>(f32(blit.out_width), f32(blit.out_height));
    let n = vec2<i32>(clamp(ceil(footprint) + 1.0, vec2<f32>(2.0), vec2<f32>(6.0)));
    let centre = uv * size - 0.5;
    var sum = vec3<f32>(0.0);
    for (var j = 0; j < n.y; j = j + 1) {
        for (var i = 0; i < n.x; i = i + 1) {
            let offset = ((vec2<f32>(f32(i), f32(j)) + 0.5) / vec2<f32>(n) - 0.5) * footprint;
            sum = sum + smooth_at(centre + offset);
        }
    }
    return sum / f32(n.x * n.y);
}

@fragment
fn fs(in: VertexOut) -> @location(0) vec4<f32> {
    var c: vec3<f32>;
    if (blit.width > blit.out_width + blit.out_width / 16u || blit.height > blit.out_height + blit.out_height / 16u) {
        return vec4<f32>(clamp(reduced_scene(in.uv), vec3<f32>(0.0), vec3<f32>(1.0)), 1.0);
    }
    // (ours) bit 3, NVIDIA Image Scaling, is the compute pass "nis" below: when it runs, this pass is given its result at 1:1 (soft look)
    if ((blit.options & 4u) != 0u) {
        c = sharp_scene(in.uv, (blit.options & 1u) != 0u);
    } else {
        c = scene(in.uv);
        if ((blit.options & 1u) != 0u) { c = edge_aa(in.uv, c); }
    }
    return vec4<f32>(clamp(c, vec3<f32>(0.0), vec3<f32>(1.0)), 1.0);
}

// ---- NVIDIA Image Scaling (NIS) 1.0.3, the scaler (NVScaler in NIS_Scaler.h), ported from HLSL to this pass (ours, 2026-11-30, his bar:
// 4K output on an RTX 3060 without lag): draw at 2x and enlarge to the window with NIS instead of drawing at 4x. Video option bit 3.
// Source: https://github.com/NVIDIAGameWorks/NVIDIAImageScaling (commit 35e13ba, D:\ratchet-sources\upscalers\nis-official\src).
// The MIT License (MIT) Copyright (c) 2022 NVIDIA CORPORATION & AFFILIATES. All rights reserved. Permission is hereby granted, free of
// charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal in the Software
// without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions: The
// above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software. THE
// SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR
// ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH
// THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
// Differences from the original: one output pixel per fragment (the original shares a 6x6 luma tile and the edge map between a 32x24
// block in group memory); the same taps, filters and constants. Constants: NVScalerUpdateConfig with sharpness 0.5, SDR.
const NIS_DETECT_RATIO: f32 = 2.2011719;   // 2 * 1127 / 1024
const NIS_DETECT_THRES: f32 = 0.0625;      // 64 / 1024
const NIS_MIN_CONTRAST: f32 = 2.0;
const NIS_RATIO_NORM: f32 = 0.125;         // 1 / (10 - 2)
const NIS_CONTRAST_BOOST: f32 = 1.0;
const NIS_EPS: f32 = 0.003921569;          // 1 / 255
const NIS_SHARP_START_Y: f32 = 0.45;
const NIS_SHARP_SCALE_Y: f32 = 2.2222222;  // 1 / (0.9 - 0.45)
const NIS_STRENGTH_MIN: f32 = 0.4;
const NIS_STRENGTH_SCALE: f32 = 1.2;       // 1.6 - 0.4
const NIS_LIMIT_MIN: f32 = 0.14;
const NIS_LIMIT_SCALE: f32 = 0.36;         // 0.5 - 0.14

// coef_scale and coef_usm of NIS_Config.h: 64 phases x 6 taps
const nis_cs = array<f32, 384>(
    0.0, 0.0, 1.0000, 0.0, 0.0, 0.0,
    0.0029, -0.0127, 1.0000, 0.0132, -0.0034, 0.0,
    0.0063, -0.0249, 0.9985, 0.0269, -0.0068, 0.0,
    0.0088, -0.0361, 0.9956, 0.0415, -0.0103, 0.0005,
    0.0117, -0.0474, 0.9932, 0.0562, -0.0142, 0.0005,
    0.0142, -0.0576, 0.9897, 0.0713, -0.0181, 0.0005,
    0.0166, -0.0674, 0.9844, 0.0874, -0.0220, 0.0010,
    0.0186, -0.0762, 0.9785, 0.1040, -0.0264, 0.0015,
    0.0205, -0.0850, 0.9727, 0.1206, -0.0308, 0.0020,
    0.0225, -0.0928, 0.9648, 0.1382, -0.0352, 0.0024,
    0.0239, -0.1006, 0.9575, 0.1558, -0.0396, 0.0029,
    0.0254, -0.1074, 0.9487, 0.1738, -0.0439, 0.0034,
    0.0264, -0.1138, 0.9390, 0.1929, -0.0488, 0.0044,
    0.0278, -0.1191, 0.9282, 0.2119, -0.0537, 0.0049,
    0.0288, -0.1245, 0.9170, 0.2310, -0.0581, 0.0059,
    0.0293, -0.1294, 0.9058, 0.2510, -0.0630, 0.0063,
    0.0303, -0.1333, 0.8926, 0.2710, -0.0679, 0.0073,
    0.0308, -0.1367, 0.8789, 0.2915, -0.0728, 0.0083,
    0.0308, -0.1401, 0.8657, 0.3120, -0.0776, 0.0093,
    0.0313, -0.1426, 0.8506, 0.3330, -0.0825, 0.0103,
    0.0313, -0.1445, 0.8354, 0.3540, -0.0874, 0.0112,
    0.0313, -0.1460, 0.8193, 0.3755, -0.0923, 0.0122,
    0.0313, -0.1470, 0.8022, 0.3965, -0.0967, 0.0137,
    0.0308, -0.1479, 0.7856, 0.4185, -0.1016, 0.0146,
    0.0303, -0.1479, 0.7681, 0.4399, -0.1060, 0.0156,
    0.0298, -0.1479, 0.7505, 0.4614, -0.1104, 0.0166,
    0.0293, -0.1470, 0.7314, 0.4829, -0.1147, 0.0181,
    0.0288, -0.1460, 0.7119, 0.5049, -0.1187, 0.0190,
    0.0278, -0.1445, 0.6929, 0.5264, -0.1226, 0.0200,
    0.0273, -0.1431, 0.6724, 0.5479, -0.1260, 0.0215,
    0.0264, -0.1411, 0.6528, 0.5693, -0.1299, 0.0225,
    0.0254, -0.1387, 0.6323, 0.5903, -0.1328, 0.0234,
    0.0244, -0.1357, 0.6113, 0.6113, -0.1357, 0.0244,
    0.0234, -0.1328, 0.5903, 0.6323, -0.1387, 0.0254,
    0.0225, -0.1299, 0.5693, 0.6528, -0.1411, 0.0264,
    0.0215, -0.1260, 0.5479, 0.6724, -0.1431, 0.0273,
    0.0200, -0.1226, 0.5264, 0.6929, -0.1445, 0.0278,
    0.0190, -0.1187, 0.5049, 0.7119, -0.1460, 0.0288,
    0.0181, -0.1147, 0.4829, 0.7314, -0.1470, 0.0293,
    0.0166, -0.1104, 0.4614, 0.7505, -0.1479, 0.0298,
    0.0156, -0.1060, 0.4399, 0.7681, -0.1479, 0.0303,
    0.0146, -0.1016, 0.4185, 0.7856, -0.1479, 0.0308,
    0.0137, -0.0967, 0.3965, 0.8022, -0.1470, 0.0313,
    0.0122, -0.0923, 0.3755, 0.8193, -0.1460, 0.0313,
    0.0112, -0.0874, 0.3540, 0.8354, -0.1445, 0.0313,
    0.0103, -0.0825, 0.3330, 0.8506, -0.1426, 0.0313,
    0.0093, -0.0776, 0.3120, 0.8657, -0.1401, 0.0308,
    0.0083, -0.0728, 0.2915, 0.8789, -0.1367, 0.0308,
    0.0073, -0.0679, 0.2710, 0.8926, -0.1333, 0.0303,
    0.0063, -0.0630, 0.2510, 0.9058, -0.1294, 0.0293,
    0.0059, -0.0581, 0.2310, 0.9170, -0.1245, 0.0288,
    0.0049, -0.0537, 0.2119, 0.9282, -0.1191, 0.0278,
    0.0044, -0.0488, 0.1929, 0.9390, -0.1138, 0.0264,
    0.0034, -0.0439, 0.1738, 0.9487, -0.1074, 0.0254,
    0.0029, -0.0396, 0.1558, 0.9575, -0.1006, 0.0239,
    0.0024, -0.0352, 0.1382, 0.9648, -0.0928, 0.0225,
    0.0020, -0.0308, 0.1206, 0.9727, -0.0850, 0.0205,
    0.0015, -0.0264, 0.1040, 0.9785, -0.0762, 0.0186,
    0.0010, -0.0220, 0.0874, 0.9844, -0.0674, 0.0166,
    0.0005, -0.0181, 0.0713, 0.9897, -0.0576, 0.0142,
    0.0005, -0.0142, 0.0562, 0.9932, -0.0474, 0.0117,
    0.0005, -0.0103, 0.0415, 0.9956, -0.0361, 0.0088,
    0.0, -0.0068, 0.0269, 0.9985, -0.0249, 0.0063,
    0.0, -0.0034, 0.0132, 1.0000, -0.0127, 0.0029
);
const nis_cu = array<f32, 384>(
    0.0, -0.6001, 1.2002, -0.6001, 0.0, 0.0,
    0.0029, -0.6084, 1.1987, -0.5903, -0.0029, 0.0,
    0.0049, -0.6147, 1.1958, -0.5791, -0.0068, 0.0005,
    0.0073, -0.6196, 1.1890, -0.5659, -0.0103, 0.0,
    0.0093, -0.6235, 1.1802, -0.5513, -0.0151, 0.0,
    0.0112, -0.6265, 1.1699, -0.5352, -0.0195, 0.0005,
    0.0122, -0.6270, 1.1582, -0.5181, -0.0259, 0.0005,
    0.0142, -0.6284, 1.1455, -0.5005, -0.0317, 0.0005,
    0.0156, -0.6265, 1.1274, -0.4790, -0.0386, 0.0005,
    0.0166, -0.6235, 1.1089, -0.4570, -0.0454, 0.0010,
    0.0176, -0.6187, 1.0879, -0.4346, -0.0532, 0.0010,
    0.0181, -0.6138, 1.0659, -0.4102, -0.0615, 0.0015,
    0.0190, -0.6069, 1.0405, -0.3843, -0.0698, 0.0015,
    0.0195, -0.6006, 1.0161, -0.3574, -0.0796, 0.0020,
    0.0200, -0.5928, 0.9893, -0.3286, -0.0898, 0.0024,
    0.0200, -0.5820, 0.9580, -0.2988, -0.1001, 0.0029,
    0.0200, -0.5728, 0.9292, -0.2690, -0.1104, 0.0034,
    0.0200, -0.5620, 0.8975, -0.2368, -0.1226, 0.0039,
    0.0205, -0.5498, 0.8643, -0.2046, -0.1343, 0.0044,
    0.0200, -0.5371, 0.8301, -0.1709, -0.1465, 0.0049,
    0.0195, -0.5239, 0.7944, -0.1367, -0.1587, 0.0054,
    0.0195, -0.5107, 0.7598, -0.1021, -0.1724, 0.0059,
    0.0190, -0.4966, 0.7231, -0.0649, -0.1865, 0.0063,
    0.0186, -0.4819, 0.6846, -0.0288, -0.1997, 0.0068,
    0.0186, -0.4668, 0.6460, 0.0093, -0.2144, 0.0073,
    0.0176, -0.4507, 0.6055, 0.0479, -0.2290, 0.0083,
    0.0171, -0.4370, 0.5693, 0.0859, -0.2446, 0.0088,
    0.0161, -0.4199, 0.5283, 0.1255, -0.2598, 0.0098,
    0.0161, -0.4048, 0.4883, 0.1655, -0.2754, 0.0103,
    0.0151, -0.3887, 0.4497, 0.2041, -0.2910, 0.0107,
    0.0142, -0.3711, 0.4072, 0.2446, -0.3066, 0.0117,
    0.0137, -0.3555, 0.3672, 0.2852, -0.3228, 0.0122,
    0.0132, -0.3394, 0.3262, 0.3262, -0.3394, 0.0132,
    0.0122, -0.3228, 0.2852, 0.3672, -0.3555, 0.0137,
    0.0117, -0.3066, 0.2446, 0.4072, -0.3711, 0.0142,
    0.0107, -0.2910, 0.2041, 0.4497, -0.3887, 0.0151,
    0.0103, -0.2754, 0.1655, 0.4883, -0.4048, 0.0161,
    0.0098, -0.2598, 0.1255, 0.5283, -0.4199, 0.0161,
    0.0088, -0.2446, 0.0859, 0.5693, -0.4370, 0.0171,
    0.0083, -0.2290, 0.0479, 0.6055, -0.4507, 0.0176,
    0.0073, -0.2144, 0.0093, 0.6460, -0.4668, 0.0186,
    0.0068, -0.1997, -0.0288, 0.6846, -0.4819, 0.0186,
    0.0063, -0.1865, -0.0649, 0.7231, -0.4966, 0.0190,
    0.0059, -0.1724, -0.1021, 0.7598, -0.5107, 0.0195,
    0.0054, -0.1587, -0.1367, 0.7944, -0.5239, 0.0195,
    0.0049, -0.1465, -0.1709, 0.8301, -0.5371, 0.0200,
    0.0044, -0.1343, -0.2046, 0.8643, -0.5498, 0.0205,
    0.0039, -0.1226, -0.2368, 0.8975, -0.5620, 0.0200,
    0.0034, -0.1104, -0.2690, 0.9292, -0.5728, 0.0200,
    0.0029, -0.1001, -0.2988, 0.9580, -0.5820, 0.0200,
    0.0024, -0.0898, -0.3286, 0.9893, -0.5928, 0.0200,
    0.0020, -0.0796, -0.3574, 1.0161, -0.6006, 0.0195,
    0.0015, -0.0698, -0.3843, 1.0405, -0.6069, 0.0190,
    0.0015, -0.0615, -0.4102, 1.0659, -0.6138, 0.0181,
    0.0010, -0.0532, -0.4346, 1.0879, -0.6187, 0.0176,
    0.0010, -0.0454, -0.4570, 1.1089, -0.6235, 0.0166,
    0.0005, -0.0386, -0.4790, 1.1274, -0.6265, 0.0156,
    0.0005, -0.0317, -0.5005, 1.1455, -0.6284, 0.0142,
    0.0005, -0.0259, -0.5181, 1.1582, -0.6270, 0.0122,
    0.0005, -0.0195, -0.5352, 1.1699, -0.6265, 0.0112,
    0.0, -0.0151, -0.5513, 1.1802, -0.6235, 0.0093,
    0.0, -0.0103, -0.5659, 1.1890, -0.6196, 0.0073,
    0.0005, -0.0068, -0.5791, 1.1958, -0.6147, 0.0049,
    0.0, -0.0029, -0.5903, 1.1987, -0.6084, 0.0029
);

var<private> nis_base: u32;   // where the 6x6 support (or a 3x3) starts in the tile nis_sy, row stride NIS_PITCH

fn nis_y(c: vec3<f32>) -> f32 { return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b; }

fn nis_at(i: u32, j: u32) -> f32 { return nis_sy[nis_base + i * NIS_PITCH + j]; }

// GetEdgeMap on the 3x3 at rows i..i+2, columns j..j+2 of the support
fn nis_edge(i: u32, j: u32) -> vec4<f32> {
    let g_0 = abs(nis_at(i, j) + nis_at(i, j + 1u) + nis_at(i, j + 2u) - nis_at(i + 2u, j) - nis_at(i + 2u, j + 1u) - nis_at(i + 2u, j + 2u));
    let g_45 = abs(nis_at(i + 1u, j) + nis_at(i, j) + nis_at(i, j + 1u) - nis_at(i + 2u, j + 1u) - nis_at(i + 2u, j + 2u) - nis_at(i + 1u, j + 2u));
    let g_90 = abs(nis_at(i, j) + nis_at(i + 1u, j) + nis_at(i + 2u, j) - nis_at(i, j + 2u) - nis_at(i + 1u, j + 2u) - nis_at(i + 2u, j + 2u));
    let g_135 = abs(nis_at(i + 1u, j) + nis_at(i + 2u, j) + nis_at(i + 2u, j + 1u) - nis_at(i, j + 1u) - nis_at(i, j + 2u) - nis_at(i + 1u, j + 2u));
    let g_0_90_max = max(g_0, g_90);
    let g_0_90_min = min(g_0, g_90);
    let g_45_135_max = max(g_45, g_135);
    let g_45_135_min = min(g_45, g_135);
    if (g_0_90_max + g_45_135_max == 0.0) {
        return vec4<f32>(0.0);
    }
    let e_0_90 = min(g_0_90_max / (g_0_90_max + g_45_135_max), 1.0);
    let e_45_135 = 1.0 - e_0_90;
    let c_0_90 = (g_0_90_max > g_0_90_min * NIS_DETECT_RATIO) && (g_0_90_max > NIS_DETECT_THRES) && (g_0_90_max > g_45_135_min);
    let c_45_135 = (g_45_135_max > g_45_135_min * NIS_DETECT_RATIO) && (g_45_135_max > NIS_DETECT_THRES) && (g_45_135_max > g_0_90_min);
    let c_g_0_90 = g_0_90_max == g_0;
    let c_g_45_135 = g_45_135_max == g_45;
    let f_e_0_90 = select(1.0, e_0_90, c_0_90 && c_45_135);
    let f_e_45_135 = select(1.0, e_45_135, c_0_90 && c_45_135);
    return vec4<f32>(select(0.0, f_e_0_90, c_0_90 && c_g_0_90), select(0.0, f_e_0_90, c_0_90 && !c_g_0_90),
                     select(0.0, f_e_45_135, c_45_135 && c_g_45_135), select(0.0, f_e_45_135, c_45_135 && !c_g_45_135));
}

fn nis_lti(p0: f32, p1: f32, p2: f32, p3: f32, p4: f32, p5: f32, phase: u32) -> f32 {
    let selector = phase <= 32u;
    var sel = select(p3, p0, selector);
    let a_min = min(min(p1, p2), sel);
    let a_max = max(max(p1, p2), sel);
    sel = select(p5, p2, selector);
    let b_min = min(min(p3, p4), sel);
    let b_max = max(max(p3, p4), sel);
    let a_cont = a_max - a_min;
    let b_cont = b_max - b_min;
    let cont_ratio = max(a_cont, b_cont) / (min(a_cont, b_cont) + NIS_EPS);
    return (1.0 - saturate((cont_ratio - NIS_MIN_CONTRAST) * NIS_RATIO_NORM)) * NIS_CONTRAST_BOOST;
}

fn nis_poly6(x: array<f32, 6>, phase_in: u32) -> f32 {
    let phase = min(phase_in, 63u);
    var y = 0.0;
    var y_usm = 0.0;
    for (var i = 0u; i < 6u; i++) {
        y += nis_cs[phase * 6u + i] * x[i];
        y_usm += nis_cu[phase * 6u + i] * x[i];
    }
    let y_scale = 1.0 - saturate((y - NIS_SHARP_START_Y) * NIS_SHARP_SCALE_Y);
    y_usm *= y_scale * NIS_STRENGTH_SCALE + NIS_STRENGTH_MIN;
    let limit = (y_scale * NIS_LIMIT_SCALE + NIS_LIMIT_MIN) * y;
    y_usm = min(limit, max(-limit, y_usm));
    y_usm *= nis_lti(x[0], x[1], x[2], x[3], x[4], x[5], phase);
    return y + y_usm;
}

fn nis_normal(px: u32, py: u32) -> f32 {
    var h = 0.0;
    for (var j = 0u; j < 6u; j++) {
        var v = 0.0;
        for (var i = 0u; i < 6u; i++) { v += nis_at(i, j) * nis_cs[py * 6u + i]; }
        h += v * nis_cs[px * 6u + j];
    }
    return h;
}

fn nis_dir(fx: f32, fy: f32, w: vec4<f32>) -> f32 {
    var f = 0.0;
    if (w.x > 0.0) {  // 0 degrees
        var a: array<f32, 6>;
        for (var i = 0u; i < 6u; i++) { a[i] = mix(nis_at(i, 2u), nis_at(i, 3u), fx); }
        f += nis_poly6(a, u32(fy * 64.0)) * w.x;
    }
    if (w.y > 0.0) {  // 90 degrees
        var a: array<f32, 6>;
        for (var i = 0u; i < 6u; i++) { a[i] = mix(nis_at(2u, i), nis_at(3u, i), fy); }
        f += nis_poly6(a, u32(fx * 64.0)) * w.y;
    }
    if (w.z > 0.0) {  // 45 degrees
        var b = 0.5 + 0.5 * (fx - fy);
        var t: array<f32, 7>;
        t[1] = mix(nis_at(2u, 1u), nis_at(1u, 2u), b);
        t[3] = mix(nis_at(3u, 2u), nis_at(2u, 3u), b);
        t[5] = mix(nis_at(4u, 3u), nis_at(3u, 4u), b);
        b = b - 0.5;
        let up = b >= 0.0;
        t[0] = mix(nis_at(1u, 1u), select(nis_at(2u, 0u), nis_at(0u, 2u), up), abs(b));
        t[2] = mix(nis_at(2u, 2u), select(nis_at(3u, 1u), nis_at(1u, 3u), up), abs(b));
        t[4] = mix(nis_at(3u, 3u), select(nis_at(4u, 2u), nis_at(2u, 4u), up), abs(b));
        t[6] = mix(nis_at(4u, 4u), select(nis_at(5u, 3u), nis_at(3u, 5u), up), abs(b));
        var a: array<f32, 6>;
        var p = fx + fy;
        let shift = select(0u, 1u, p >= 1.0);
        if (p >= 1.0) { p = p - 1.0; }
        for (var i = 0u; i < 6u; i++) { a[i] = t[i + shift]; }
        f += nis_poly6(a, u32(p * 64.0)) * w.z;
    }
    if (w.w > 0.0) {  // 135 degrees
        var b = 0.5 * (fx + fy);
        var t: array<f32, 7>;
        t[1] = mix(nis_at(3u, 1u), nis_at(4u, 2u), b);
        t[3] = mix(nis_at(2u, 2u), nis_at(3u, 3u), b);
        t[5] = mix(nis_at(1u, 3u), nis_at(2u, 4u), b);
        b = b - 0.5;
        let up = b >= 0.0;
        t[0] = mix(nis_at(4u, 1u), select(nis_at(3u, 0u), nis_at(5u, 2u), up), abs(b));
        t[2] = mix(nis_at(3u, 2u), select(nis_at(2u, 1u), nis_at(4u, 3u), up), abs(b));
        t[4] = mix(nis_at(2u, 3u), select(nis_at(1u, 2u), nis_at(3u, 4u), up), abs(b));
        t[6] = mix(nis_at(1u, 4u), select(nis_at(0u, 3u), nis_at(2u, 5u), up), abs(b));
        var a: array<f32, 6>;
        var p = 1.0 + (fx - fy);
        let shift = select(0u, 1u, p >= 1.0);
        if (p >= 1.0) { p = p - 1.0; }
        for (var i = 0u; i < 6u; i++) { a[i] = t[i + shift]; }
        f += nis_poly6(a, u32(p * 64.0)) * w.w;
    }
    return f;
}

// NVScaler as a compute pass (entry point "nis"), the original's design: each group of 256 threads makes a block of 32 x 24 window pixels
// and first puts the source pixels the block needs (its 6x6 supports) into group memory, as luma and as colour, then the edge map of
// those pixels; each thread then makes 3 pixels from group memory. The result goes to nis_out (the window's picture area,
// blit.out_width x blit.out_height, one packed colour per pixel), which the present pass then copies 1:1. A fragment version that read
// its 36 source pixels per window pixel cost 11.6 ms at 3840x2160 (5.7 ms over the plain present), measured 2026-12-01 (k4.sh).
@group(0) @binding(2) var<storage, read_write> nis_out: array<u32>;

const NIS_BW: u32 = 32u;
const NIS_BH: u32 = 24u;
const NIS_PITCH: u32 = 38u;     // NIS_BW + 6: the widest tile (a block at 1:1)
const NIS_EPITCH: u32 = 34u;    // NIS_BW + 2
var<workgroup> nis_sy: array<f32, 1140>;          // 38 x 30
var<workgroup> nis_sc: array<u32, 1140>;
var<workgroup> nis_se: array<vec4<f32>, 884>;     // 34 x 26

fn nis_src(x: i32, y: i32) -> u32 {
    let cx = u32(clamp(x, 0, i32(blit.width) - 1));
    let cy = u32(clamp(y, 0, i32(blit.height) - 1));
    let a = pixels[blit.current + cy * blit.width + cx];
    if (blit.blend == 0u) { return a; }
    let b = pixels[blit.previous + cy * blit.width + cx];
    return pack4x8unorm((unpack4x8unorm(a) + unpack4x8unorm(b)) * 0.5);
}

@compute @workgroup_size(256)
fn nis(@builtin(workgroup_id) wg: vec3<u32>, @builtin(local_invocation_index) tid: u32) {
    let out_w = blit.out_width;
    let out_h = blit.out_height;
    let kx = f32(blit.width) / f32(out_w);
    let ky = f32(blit.height) / f32(out_h);
    let dbx = i32(NIS_BW * wg.x);
    let dby = i32(NIS_BH * wg.y);
    let sbx = i32(floor((f32(dbx) + 0.5) * kx - 0.5));
    let sby = i32(floor((f32(dby) + 0.5) * ky - 0.5));
    let sex = i32(ceil((f32(dbx + i32(NIS_BW)) + 0.5) * kx - 0.5));
    let sey = i32(ceil((f32(dby + i32(NIS_BH)) + 0.5) * ky - 0.5));
    var ntx = sex - sbx + 5;
    var nty = sey - sby + 5;
    ntx += ntx & 1;
    nty += nty & 1;
    ntx = min(ntx, i32(NIS_PITCH));
    nty = min(nty, 30);
    let ntp = u32(ntx * nty);
    // the tile: source pixel (sbx - 2 + px, sby - 2 + py) at nis_s*[py * NIS_PITCH + px]
    for (var i = tid; i < ntp; i += 256u) {
        let py = i / u32(ntx);
        let px = i % u32(ntx);
        let c = nis_src(sbx - 2 + i32(px), sby - 2 + i32(py));
        nis_sc[py * NIS_PITCH + px] = c;
        nis_sy[py * NIS_PITCH + px] = nis_y(unpack4x8unorm(c).rgb);
    }
    workgroupBarrier();
    // the edge map: entry (ey, ex) is the 3x3 of the tile at rows ey + 1.., columns ex + 1.. (the source pixel at tile (ey + 2, ex + 2))
    let nex = u32(ntx - 4);
    let ney = u32(nty - 4);
    for (var i = tid; i < nex * ney; i += 256u) {
        let ey = i / nex;
        let ex = i % nex;
        nis_base = (ey + 1u) * NIS_PITCH + ex + 1u;
        nis_se[ey * NIS_EPITCH + ex] = nis_edge(0u, 0u);
    }
    workgroupBarrier();
    let dx = dbx + i32(tid % NIS_BW);
    let src_x = (0.5 + f32(dx)) * kx - 0.5;
    let px = u32(i32(floor(src_x)) - sbx);
    let fx = src_x - floor(src_x);
    let fx_int = min(u32(fx * 64.0), 63u);
    for (var k = 0u; k < 3u; k++) {
        let dy = dby + i32(tid / NIS_BW + k * 8u);
        if (u32(dx) >= out_w || u32(dy) >= out_h) { continue; }
        let src_y = (0.5 + f32(dy)) * ky - 0.5;
        let py = u32(i32(floor(src_y)) - sby);
        let fy = src_y - floor(src_y);
        let fy_int = min(u32(fy * 64.0), 63u);
        let e = py * NIS_EPITCH + px;
        let w = mix(mix(nis_se[e], nis_se[e + 1u], fx), mix(nis_se[e + NIS_EPITCH], nis_se[e + NIS_EPITCH + 1u], fx), fy);
        nis_base = py * NIS_PITCH + px;
        let op_y = nis_normal(fx_int, fy_int) * (1.0 - w.x - w.y - w.z - w.w) + nis_dir(fx, fy, w);
        let t = (py + 2u) * NIS_PITCH + px + 2u;
        let c00 = unpack4x8unorm(nis_sc[t]).rgb;
        let c01 = unpack4x8unorm(nis_sc[t + 1u]).rgb;
        let c10 = unpack4x8unorm(nis_sc[t + NIS_PITCH]).rgb;
        let c11 = unpack4x8unorm(nis_sc[t + NIS_PITCH + 1u]).rgb;
        let op = mix(mix(c00, c01, fx), mix(c10, c11, fx), fy);
        nis_out[u32(dy) * out_w + u32(dx)] = pack4x8unorm(vec4<f32>(clamp(op + vec3<f32>(op_y - nis_y(op)), vec3<f32>(0.0), vec3<f32>(1.0)), 1.0));
    }
}
