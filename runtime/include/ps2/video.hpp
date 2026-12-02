#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ps2 {
// Display-only options, independent of emulated GS state and save states.
// bit 0: edge antialiasing.
// bit 2: sharp enlargement (cubic plus light contrast-adaptive sharpening), the other two bits are not used with it.
// bit 1: soft enlargement (a smooth blend everywhere) instead of the sharp one (hard pixels, only their borders blend).
void set_video_options(std::uint32_t options);
std::uint32_t video_options();
void set_video_scale(std::uint32_t scale);
std::uint32_t video_scale();
// (ours, 2026-12-01) NVIDIA Image Scaling for the window picture (blit.wgsl nis_scene): video_options() carries it as bit 3 (value 8),
// kept apart from the look (F2 cycles the look's values 0..5 and would drop it). Any thread (an atomic). PS2_NIS=1 turns it on at start.
// It acts only when the window is larger than the drawn picture (2x drawing into a 4K window).
void set_video_nis(bool on);
bool video_nis();
// (ours, 2026-12-01) requests from the game's own Options menu (any thread), carried out by the window's loop (host/window.cpp show_speed):
// fullscreen on (1), off (0) or toggled (-1); the 2D art filter (0 soft, 1 sharp, 2 sharpest) saved in keys.ini for the next start. The look
// (set_video_options, values 0..5) and the scale (set_video_scale) need no request: the window adopts and saves them when they change.
void request_fullscreen(int on);
int take_fullscreen_request();    // the window: -2 when nothing was asked
bool is_fullscreen();
void note_fullscreen(bool on);    // the window: what the screen shows now
void request_sharp_2d(int sharp);
int take_sharp_2d_request();      // the window: -1 when nothing was asked
int sharp_2d_next();              // what keys.ini holds for the next start (the window keeps it current)
void note_sharp_2d_next(int sharp);
// (ours, 2026-12-01) the game's own menu has the settings rows (Deadlocked: reignited_menu.cpp when its Game Settings rows are hooked).
// The F1 quick menu then leaves its settings entries out (his rule: settings in the game's menus); without them it keeps them.
void set_game_menu_settings(bool on);
bool game_menu_settings();
// (ours, 2026-12-01, Reignited menu session) QUIT and CHANGE KEYS from the game's own menu (his rule: every F1 item lives in the game's
// menus). Requests on any thread; the window's loop carries them out (host/window.cpp game_menu_requests, called from show_speed) the way
// the F1 quick menu's Quit and keys page do, and publishes the key rows for the game's page to show.
void request_quit();
bool take_quit_request();                 // the window
struct KeyRowText {
    std::string label, keys;              // "Square", "Left Mouse, Space"
};
std::vector<KeyRowText> key_rows();       // one per changeable button, in keys.ini's order (empty until the window has published them)
std::string key_note();                   // what the last change did ("Square: Q", "That key is reserved ...")
void note_key_rows(std::vector<KeyRowText> rows, std::string note);  // the window
void request_key_capture(int action);     // the next key or mouse button the window sees becomes this button's key; -1 cancels
int take_key_capture_request();           // the window: -2 when nothing was asked
bool key_capturing();                     // a button waits for its key
void note_key_capturing(bool on);         // the window
void request_key_defaults();              // put back the default keys
// (ours, 2026-12-01) NVIDIA Reflex (his Video Settings page; gs/gpu/reflex.cpp): 0 off (the default), 1 on, 2 on + boost. PS2_REFLEX=1/2 at start.
// reflex_available(): Direct3D 12 on an NVIDIA card, known once the graphics device is made. reflex_frame_start: the window, each frame.
void set_reflex(int mode);
int reflex_mode();
bool reflex_available();
void reflex_frame_start(std::uint64_t frame);
void reflex_frame_handed(std::uint64_t frame);
bool take_key_defaults_request();         // the window
}
