#pragma once

// (ours, 2026-11-30) REIGNITED: the visual passes of "Ratchet: Deadlocked Reignited" (projects\ratchet\REIGNITED.md, look target
// "DREADZONE'S LOOK TARGET"). They run on the finished picture the GS display step wrote into the scratch buffer, before the window's
// blit reads it, in place:
//   tone curve + colour grade, bloom/glow from bright and saturated light, ambient occlusion from the depth the GS wrote, sharpening,
//   and a split compare (left the original, right Reignited).
// The game is left alone: nothing here writes graphics memory or anything the game can read; save states and the game's own state
// never contain it. With the setting OFF (the default) nothing is recorded at all, so the picture is byte-identical to the original.
// Settings: a preset OFF/Low/Medium/High/Ultra and one toggle per pass. Until the game's own Options page carries them (his rule:
// all UI inside the game's menus), they are read from a settings file (STOPGAP): PS2_REIGNITED_FILE, else reignited.ini in the
// working folder, read again when it changes. PS2_REIGNITED=<preset> sets the preset when there is no file.

#include "gpu.hpp"

#include <webgpu/webgpu.h>

#include <cstdint>

namespace ps2::gs::gpu::reignited {

struct Device {
    WGPUDevice device;
    WGPUQueue queue;
    WGPUBuffer vram, tables, scratch;
    std::uint32_t scale;
    bool timestamps;
};

// True while any pass is on: gpu.cpp's draw() then reports each shape's drawing context (note_draw), so the depth buffer the 3D
// scene was drawn with is known (the registers at display time can point elsewhere: a HUD or copy pass set them last).
extern bool g_track;
void note_draw(const Context &c);

// Called where the GS display step is recorded (push_display): the picture `src` lands in scratch at word `scratch_at`.
// `window`: this picture goes to the window (present); otherwise it is a picture read back (frames-dir, F9), processed only with
// PS2_REIGNITED_SHOTS=1 so the checks of the original pictures stay as they are.
void frame(const DisplaySource &src, std::uint32_t scratch_at, std::uint32_t scale, bool window);
// Called in the submit that carries that display step, after its compute pass ended: records the passes (nothing when no frame()
// is waiting or everything is off).
void encode(WGPUCommandEncoder enc, const Device &d);

// Reignited's rows in the game's own Game Settings page (reignited_menu.cpp): registers its translator hooks once, only in a game
// folder whose hooks.txt lists them.
void menu_install();
void menu_frame();  // a diagnostic tick, once a picture
// The rows' values: the preset (0 off .. 4 ultra) and the split compare; menu_set hands a new choice to the drawing thread (-1 = keep).
int menu_preset();
bool menu_compare();
void menu_set(int preset, int compare);
bool menu_nis();             // the UPSCALER row (video option bit 3)
void menu_set_nis(int on);
int menu_rt();               // the RAY TRACING row: 0 off (default), 1 V2, 2 V3
void menu_set_rt(int on);
int menu_reflex();           // the REFLEX row: 0 off (default), 1 on, 2 on + boost
void menu_set_reflex(int mode);

}  // namespace ps2::gs::gpu::reignited
