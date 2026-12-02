#pragma once
// (ours, 2026-12-01) NVIDIA Reflex low-latency mode (reflex.cpp says how and why). The setting itself is ps2::set_reflex / reflex_mode
// (include/ps2/video.hpp).
#include <cstdint>

namespace ps2::reflex {
// marker types (NV_LATENCY_MARKER_TYPE in NVIDIA's nvapi.h)
constexpr int kSimulationStart = 0, kSimulationEnd = 1, kRenderSubmitStart = 2, kRenderSubmitEnd = 3, kPresentStart = 4, kPresentEnd = 5, kInputSample = 6;
void catch_device_creation();          // before the graphics instance is made (gpu.cpp open_backend)
void device_ready();                   // after the device is made: loads NVAPI when the device is Direct3D 12 on an NVIDIA card
void frame_start(std::uint64_t frame); // emulation thread, after the frame wait and before the pads are read
void marker(int type, std::uint64_t frame);
std::uint64_t handed_frame();          // the frame being drawn (for the window thread's markers)
}
