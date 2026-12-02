#pragma once

// (ours, 2026-11-30 night) REIGNITED 3D: light computed on the game's REAL 3D surfaces, not on the 2D picture (projects\ratchet\REIGNITED.md
// "REAL 3D LIGHTING: THE PLAN"; Dustin's verdict on the screen-space v1/v2: "it just screams small visual texture upscale, not remaster").
//
// How: every perspective-textured triangle the GS draws carries Q = 1/w, w being its view-space depth. note() keeps this frame's
// triangles (screen position + w, a normal from their real 3D shape); frame() takes them when the picture is displayed; encode() draws
// them again with our own render pipeline into a G-buffer (normal + view depth at the output resolution), then lights the game's own
// picture from real 3D lights: an overhead key light with contact shadows marched through that 3D scene, a sky/ground fill, and light
// from the glowing things in the picture (neon, fire, lamps) placed at their real 3D positions, falling on the surfaces around them.
//
// The game is left alone: nothing here writes graphics memory or anything the game reads. OFF (the default) records nothing and keeps
// no triangles: one flag test per shape. Switch: PS2_R3D=1 (a STOPGAP until the game's own Game Settings rows carry it, his rule).

#include "gpu.hpp"

#include <webgpu/webgpu.h>

#include <cstdint>

namespace ps2::gs::gpu::r3d {

extern bool g_on;
// For the game's own menu (Reignited's Game Settings rows): switch the real-3D light on or off while the game runs, with its strength.
void set(bool on, float strength = 1.0f);
// The RAY TRACING row's V3: the texture-colour base look (off = the approved v2).
void set_v3(bool on);
void note(const State &s, const Vertex *v, int count);
void frame(const DisplaySource &src, std::uint32_t scratch_at, std::uint32_t scale, bool window);
void encode(WGPUCommandEncoder enc, WGPUDevice device, WGPUQueue queue, WGPUBuffer scratch);

}  // namespace ps2::gs::gpu::r3d
