// (ours, 2026-11-30) REIGNITED's rows in Deadlocked's own Options > Game Settings page, through the translator hook (ps2/hooks.hpp).
// Plan and the game's structures: projects\ratchet\REIGNITED-MENU.md and LEARNED.md ("THE GAME SETTINGS PAGE", "GAME SETTINGS INPUT
// PATH"). Registered only when the game folder's hooks.txt lists the page builder 0x5FC2B8 (Deadlocked's folders), so other games
// built from this runtime never see it.
//
// STEP 1 (this file now): a diagnostic. After the page builder ran, log every row's label/value widget (id, address, class,
// x/y/w/h, colour, text), so the row -> widget mapping is read from the running game instead of guessed (PS2_REIGNITED_MENU_LOG=1).
// The game is not changed by it.

#include "reignited.hpp"

#include "ps2/cpu.hpp"
#include "ps2/hooks.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include <cstdio>
#include <cstring>
#include <string>

namespace ps2::gs::gpu::reignited {

namespace {

constexpr std::uint32_t kBuilder = 0x5FC2B8;      // GAME SETTINGS page builder
constexpr std::uint32_t kPage = 0x223120;         // its page object: word 0 = the id base of its widgets while it is built
constexpr std::uint32_t kDescriptors = 0x3B8BD8;  // 8 rows x 20 bytes {1, index, label offset, value offset, handler}
constexpr std::uint32_t kRamMask = 0x01FFFFFF;    // 32 MB EE RAM

std::uint32_t rd(std::uint32_t a) {
    std::uint32_t v;
    std::memcpy(&v, g_ram + (a & kRamMask & ~3u), 4);
    return v;
}

float rdf(std::uint32_t a) {
    float f;
    const std::uint32_t v = rd(a);
    std::memcpy(&f, &v, 4);
    return f;
}

std::string text_at(std::uint32_t a) {
    std::string s;
    if (!a || (a & kRamMask) != a) return s;
    for (std::uint32_t i = 0; i < 48; ++i) {
        const char ch = static_cast<char>(g_ram[(a + i) & kRamMask]);
        if (!ch) break;
        s += (ch >= 32 && ch < 127) ? ch : '?';
    }
    return s;
}

// The game's widget lookup (0x655740), done on the host from RAM: a 1024-slot table {id, widget*} at layout_base + 460 + 8, probe
// step 0x13D573, empty = 0, deleted = 0x223DEC. The current screen (0x2239F8 + 4) has five layouts (its words 0..4); the page's
// widgets may sit in any of them, so all five are searched. `layout_out` says which.
std::uint32_t find_in(std::uint32_t base, std::uint32_t id) {
    const std::uint32_t table = base + 460;
    std::uint32_t slot = id & 1023u;
    for (int n = 0; n < 1024; ++n) {
        const std::uint32_t key = rd(table + 8 + (slot & 1023u) * 8), widget = rd(table + 12 + (slot & 1023u) * 8);
        if (!widget) return 0;
        if (key == id && widget != 0x223DEC) return widget;
        slot += 0x13D573u;
    }
    return 0;
}

std::uint32_t find_widget(std::uint32_t id, int *layout_out = nullptr) {
    const std::uint32_t screen = rd(0x2239F8 + 4);
    if (!screen) return 0;
    for (int l = 0; l < 5; ++l) {
        const std::uint32_t lay = rd(screen + static_cast<std::uint32_t>(l) * 4u);
        const std::uint32_t base = lay ? rd(lay) : 0;
        if (!base || (base & kRamMask) != base) continue;
        if (const std::uint32_t w = find_in(base, id)) {
            if (layout_out) *layout_out = l;
            return w;
        }
    }
    return 0;
}

// Every widget whose id has this page's base: id, layout, class, position, text (labels hold a text pointer at +0x4C).
void list_page_widgets(std::uint32_t page_base) {
    const std::uint32_t screen = rd(0x2239F8 + 4);
    for (int l = 0; l < 5 && screen; ++l) {
        const std::uint32_t lay = rd(screen + static_cast<std::uint32_t>(l) * 4u);
        const std::uint32_t base = lay ? rd(lay) : 0;
        if (!base || (base & kRamMask) != base) continue;
        const std::uint32_t table = base + 460;
        for (std::uint32_t i = 0; i < 1024; ++i) {
            const std::uint32_t key = rd(table + 8 + i * 8), w = rd(table + 12 + i * 8);
            if (!w || w == 0x223DEC || (key & 0xFFFFFF00u) != (page_base & 0xFFFFFF00u)) continue;
            std::fprintf(stderr, "[reignited-menu] widget id %08X layout %d at %08X class %08X flags %08X xywh %.3f %.3f %.3f %.3f colour %08X text \"%s\"\n",
                         key, l, w, rd(w + 8), rd(w + 12), rdf(w + 0x14), rdf(w + 0x18), rdf(w + 0x1C), rdf(w + 0x20), rd(w + 0x30), text_at(rd(w + 0x4C)).c_str());
        }
    }
}

void log_widget(const char *what, int row, std::uint32_t id) {
    int layout = -1;
    const std::uint32_t w = find_widget(id, &layout);
    if (!w) {
        std::fprintf(stderr, "[reignited-menu] row %d %s id %08X: no widget\n", row, what, id);
        return;
    }
    std::fprintf(stderr, "[reignited-menu] row %d %s id %08X layout %d widget %08X class %08X flags %08X xywh %.3f %.3f %.3f %.3f colour %08X text %08X \"%s\"\n",
                 row, what, id, layout, w, rd(w + 8), rd(w + 12), rdf(w + 0x14), rdf(w + 0x18), rdf(w + 0x1C), rdf(w + 0x20), rd(w + 0x30), rd(w + 0x4C),
                 text_at(rd(w + 0x4C)).c_str());
}

std::uint32_t g_last_base = 0;  // the page's id base at its last build (for the delayed scans)
int g_scan_frames = -1;          // frames until the next delayed scan; -1 = none waiting
int g_scans_done = 0;

void after_builder(Cpu &, hooks::Original &) {
    static int shown = 0;
    g_last_base = rd(kPage);
    g_scan_frames = 60;
    g_scans_done = 0;
    if (shown >= 3) return;
    ++shown;
    const std::uint32_t base = rd(kPage);
    std::fprintf(stderr, "[reignited-menu] GAME SETTINGS built (call %d): page id base %08X\n", shown, base);
    for (int row = 0; row < 8; ++row) {
        const std::uint32_t d = kDescriptors + static_cast<std::uint32_t>(row) * 20u;
        std::fprintf(stderr, "[reignited-menu] row %d descriptor {%u, %u, %u, %u, handler %08X}\n", row, rd(d), rd(d + 4), rd(d + 8), rd(d + 12), rd(d + 16));
        log_widget("label", row, base + rd(d + 8));
        log_widget("value", row, base + rd(d + 12));
    }
    list_page_widgets(base);
    // every text widget (class 0x3AFF80) in every layout, text read as bytes and as 2-byte characters (the values showed only "O")
    const std::uint32_t screen = rd(0x2239F8 + 4);
    for (int l = 0; l < 5 && screen; ++l) {
        const std::uint32_t lay = rd(screen + static_cast<std::uint32_t>(l) * 4u);
        const std::uint32_t lb = lay ? rd(lay) : 0;
        if (!lb || (lb & kRamMask) != lb) continue;
        for (std::uint32_t i = 0; i < 1024; ++i) {
            const std::uint32_t key = rd(lb + 460 + 8 + i * 8), w = rd(lb + 460 + 12 + i * 8);
            if (!w || w == 0x223DEC || rd(w + 8) != 0x3AFF80) continue;
            const std::uint32_t t = rd(w + 0x4C);
            std::string wide;
            for (std::uint32_t k = 0; t && (t & kRamMask) == t && k < 40; k += 2) {
                const char ch = static_cast<char>(g_ram[(t + k) & kRamMask]);
                if (!ch) break;
                wide += (ch >= 32 && ch < 127) ? ch : '?';
            }
            std::fprintf(stderr, "[reignited-menu] text widget id %08X layout %d at %08X y %.3f x %.3f text@%08X bytes \"%s\" wide \"%s\" words %08X %08X %08X\n", key, l, w,
                         rdf(w + 0x18), rdf(w + 0x14), t, text_at(t).c_str(), wide.c_str(), rd(w + 0x40), rd(w + 0x44), rd(w + 0x48));
        }
    }
}

// ---- STEP A: the two rows drawn in the page (2026-11-30 23:xx) ----
// The live tree (menu-gs2-ram.bin, REIGNITED-MENU.md "WIDGET TREE"): page group 0xF0000400 keeps its children in an array of 106
// slots at +0x40, count at +0x1E8. Per row: a box (class 0x3AFF28, ids 0x40A..0x411), a label (0x3AFF80, x 0.070, text pointer
// at +0x4C) and a value (0x3AFF80, x 0.924). The labels exist only some frames after the builder returned, so the rows are added
// from the page's per-frame input routine 0x5FC1E8 (BEFORE), once, when HELP TEXT's label (base + 0x23) exists.
constexpr std::uint32_t kInput = 0x5FC1E8;
constexpr std::uint32_t kOurBlock = 0xF0000;   // guest RAM no game state ever used (zero in every saved state: 0x80000-0x100000)
constexpr std::uint32_t kWidgetSize = 0x70;
constexpr std::uint32_t kGroupCount = 0x1E8, kGroupList = 0x40, kGroupCap = 106;
constexpr std::uint32_t kFirstId = 0x38;  // our widgets' ids above the page base: 3 per row (box, label, value) from 0x38: REIGNITED, COMPARE, UPSCALER
// the game's own routines the rows use (LEARNED.md, REIGNITED-MENU.md)
constexpr std::uint32_t kCurrentPage = 0x65A778;   // () -> cur, the selection slot of the open page
constexpr std::uint32_t kSelection = 0x3324D0;     // + cur*20 + 4 = the selected row
constexpr std::uint32_t kMoveSelection = 0x5D7F70; // (&row, rows, dir, off-callback; t0 on-callback, t1 enabled-callback)
constexpr std::uint32_t kHighlightOn = 0x5FC038, kHighlightOff = 0x5FBF80, kRowEnabled = 0x5FBF60;
constexpr std::uint32_t kCursorTo = 0x5DCA70;      // (cur, 0, box id, 0): the cursor bar onto a row box
constexpr std::uint32_t kSetColour = 0x659F80;     // (widget id, colour)
constexpr std::uint32_t kSound = 0x5D8268;         // (16): the select sound HELP TEXT plays

// OUR ROWS: every port option in the game's own menu (his rule, 2026-11-30: "no txt documents, never the F1 menu").
// The picture/resolution/fullscreen/text-filter setters are the speed session's (ps2/video.hpp, safe from any thread; window.cpp
// adopts and saves them in keys.ini beside the card); the first three are Reignited's (reignited.cpp, saved in reignited.ini).
struct RowDef {
    const char *label;
    std::vector<const char *> names;
    int (*get)();
    void (*set)(int);
    int cycle = 0;  // how many values X steps through (0 = all names); REFLEX: 3, its 4th name only says NOT AVAILABLE
};
const RowDef kRowDefs[] = {
    {"REIGNITED:", {"OFF", "LOW", "MEDIUM", "HIGH", "ULTRA"}, [] { return menu_preset(); }, [](int v) { menu_set(v, -1); }},
    {"COMPARE:", {"OFF", "ON"}, [] { return menu_compare() ? 1 : 0; }, [](int v) { menu_set(-1, v); }},
    {"UPSCALER:", {"OFF", "NIS"}, [] { return menu_nis() ? 1 : 0; }, [](int v) { menu_set_nis(v); }},
    // REFLEX (the speed session's NVIDIA Reflex, his Video order "Reflex first"): NOT AVAILABLE unless Direct3D 12 on an NVIDIA card
    {"REFLEX:", {"OFF", "ON", "ON + BOOST", "NOT AVAILABLE"}, [] { return ps2::reflex_available() ? std::clamp(menu_reflex(), 0, 2) : 3; },
     [](int v) { if (ps2::reflex_available()) menu_set_reflex(v % 3); }, 3},
    {"RAY TRACING:", {"OFF", "V2", "V3"}, [] { return menu_rt(); }, [](int v) { menu_set_rt(v); }},  // (2026-12-01) traced shadows + reflections
    {"PICTURE:", {"CRISP", "CRISP+EDGES", "SOFT", "SOFT+EDGES", "SHARP", "SHARP+EDGES"}, [] { return static_cast<int>(ps2::video_options() & 7u); },
     [](int v) { ps2::set_video_options((ps2::video_options() & ~7u) | static_cast<std::uint32_t>(v)); }},
    {"RESOLUTION:", {"1X", "2X", "3X", "4X"}, [] { return std::clamp(static_cast<int>(ps2::video_scale()) - 1, 0, 3); },
     [](int v) { ps2::set_video_scale(static_cast<std::uint32_t>(v + 1)); }},
    {"FULLSCREEN:", {"OFF", "ON"}, [] { return ps2::is_fullscreen() ? 1 : 0; }, [](int v) { ps2::request_fullscreen(v); }},
    {"TEXT FILTER:", {"SOFT", "SHARP", "SHARPEST"}, [] { return std::clamp(ps2::sharp_2d_next(), 0, 2); }, [](int v) { ps2::request_sharp_2d(v); }},
    // (2026-12-01, his "every F1 item in the game's menus") the last two are F1's Change keys and Quit; activate() handles them itself
    {"CHANGE KEYS:", {"OPEN"}, [] { return 0; }, [](int) {}},
    {"QUIT TO DESKTOP:", {"PRESS X", "PRESS X AGAIN"}, [] { return 0; }, [](int) {}},
};
constexpr int kOurRows = static_cast<int>(sizeof kRowDefs / sizeof kRowDefs[0]);
constexpr int kKeysRow = kOurRows - 2, kQuitRow = kOurRows - 1;
// CHANGE KEYS: our rows become the keys page (the game's 8 rows stay above it): row 0 BACK (and what the last change did), rows 1..7 a
// window onto the controller's buttons that scrolls at its ends, row 8 DEFAULT KEYS. The window's loop does the work (host/window.cpp
// game_menu_requests, ps2/video.hpp): it waits for the next key or mouse button and saves keys.ini as F1's keys page does.
bool g_keys_mode = false;
int g_key_top = 0;             // the first button shown on rows 1..7
bool g_quit_armed = false;     // QUIT TO DESKTOP chosen once: the next X ends the game, a move takes it back
int g_capture_for = -1;        // the button the last X asked a key for
constexpr int kKeyLines = kOurRows - 2;
constexpr std::uint32_t kKeyText = 0xF0000 + 0x1000;  // the keys page's changing texts: per row a label (32 bytes) and a value (64)
int g_shown[kOurRows];                     // what our value texts show (a choice is applied by its owner a moment later)
std::uint32_t g_value_ptr[kOurRows] = {};  // our value widgets (their text pointer is at +0x4C)
std::uint32_t g_label_str[kOurRows] = {};  // guest addresses of our strings
std::uint32_t g_name_str[kOurRows][8] = {};

void show_values();

void wr(std::uint32_t a, std::uint32_t v) { std::memcpy(g_ram + (a & kRamMask & ~3u), &v, 4); }
void wrf(std::uint32_t a, float f) {
    std::uint32_t v;
    std::memcpy(&v, &f, 4);
    wr(a, v);
}

// Our strings, ASCII as the game's own, are written at the start of our block (put_string).

std::uint32_t put_string(std::uint32_t &at, const char *s) {
    const std::uint32_t start = at;
    const std::size_t n = std::strlen(s) + 1;
    std::memcpy(g_ram + at, s, n);
    at += static_cast<std::uint32_t>((n + 3) & ~std::size_t{3});
    return start;
}

std::uint32_t g_rows_for = 0;  // the page id base our rows were added to (0 = none yet)
std::uint32_t g_ours[3 * kOurRows] = {};  // box, label, value for each of our rows

std::uint32_t clone(std::uint32_t from, std::uint32_t to) {
    std::memcpy(g_ram + to, g_ram + from, kWidgetSize);
    return to;
}

void add_child(std::uint32_t group, std::uint32_t child) {
    const std::uint32_t n = rd(group + kGroupCount);
    if (n >= kGroupCap) return;
    wr(group + kGroupList + n * 4, child);
    wr(group + kGroupCount, n + 1);
}

// Text widgets keep their size as two scale factors at +0x1C/+0x20 (1.11 on this page). 15 rows at the squeezed step (0.029 of the
// screen) made the letters touch (picture cmp\menu-rows15, 2026-12-01): 0.9 of it leaves a gap. Only the page's row texts.
constexpr float kTextScale = 0.72f;  // 19 rows since REFLEX (0.76 for 18, 0.8 for 17, 0.9 for 15)
void shrink_text(std::uint32_t w) {
    wrf(w + 0x1C, rdf(w + 0x1C) * kTextScale);
    wrf(w + 0x20, rdf(w + 0x20) * kTextScale);
}

void before_input(Cpu &c, hooks::Original &) {
    const std::uint32_t base = rd(kPage);
    if ((base & 0xFFFFF000u) != 0xF0000000u) return;
    if (g_rows_for == base) {
        if (g_keys_mode && g_ours[0]) show_values();  // the keys page follows the window's answers (a key taken, a refusal)
        return;
    }
    const std::uint32_t group = find_widget(base), help_box = find_widget(base + 0x0A), help_label = find_widget(base + 0x23),
                        help_value = find_widget(base + 0x15);
    if (!group || !help_box || !help_label || !help_value) return;  // the page's widgets are not all made yet
    // our block must still be unused (a game state we never saw might use it): refuse rather than overwrite
    // (0xF00.. is QUICK SAVE/LOAD's strings, written when OPTIONS is built, which comes first; 0x1000.. the keys page's texts)
    if (!g_label_str[0]) {
        for (std::uint32_t a = kOurBlock; a < kOurBlock + 0x1400; a += 4) {
            if (a == kOurBlock + 0xF00) {
                a = kOurBlock + 0xF40 - 4;
                continue;
            }
            if (rd(a) != 0) {
                std::fprintf(stderr, "[reignited-menu] guest RAM at %06X is in use: rows not added\n", a);
                g_rows_for = base;
                return;
            }
        }
    }
    std::uint32_t at = kOurBlock;
    for (int r = 0; r < kOurRows; ++r) {
        g_label_str[r] = put_string(at, kRowDefs[r].label);
        for (std::size_t k = 0; k < kRowDefs[r].names.size() && k < 8; ++k) g_name_str[r][k] = put_string(at, kRowDefs[r].names[k]);
    }
    // squeeze the 8 rows so 10 fit where 8 were: every page widget between the first row and the last moves toward the first
    const float top = rdf(find_widget(base + 0x11) + 0x18), old_step = rdf(help_box + 0x18) - rdf(find_widget(base + 0x0B) + 0x18);
    const float new_step = old_step * 7.0f / static_cast<float>(7 + kOurRows);
    const float bottom = rdf(help_label + 0x18);  // read before anything moves
    const std::uint32_t n = rd(group + kGroupCount);
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::uint32_t w = rd(group + kGroupList + i * 4);
        const float y = rdf(w + 0x18);
        const std::uint32_t cls = rd(w + 8);
        if (cls == 0x3AFEA0 || (cls != 0x3AFF80 && rdf(w + 0x20) > 0.07f)) continue;  // groups and big panels stay
        if (y < top - 0.02f || y > bottom + 0.02f) continue;
        wrf(w + 0x18, top + (y - top) * (new_step / old_step));
        if (rd(w + 8) == 0x3AFF28 && rdf(w + 0x20) < 0.07f) wrf(w + 0x20, rdf(w + 0x20) * (new_step / old_step));  // row boxes
        if (cls == 0x3AFF80) shrink_text(w);  // the row texts a little smaller, so 15 lines do not touch
    }
    // the two Subtitles/Sound labels sit in a sub-group: move its children too
    if (const std::uint32_t sub = find_widget(base + 0x29))
        for (std::uint32_t i = 0; i < rd(sub + kGroupCount) && i < kGroupCap; ++i) {
            const std::uint32_t w = rd(sub + kGroupList + i * 4);
            wrf(w + 0x18, top + (rdf(w + 0x18) - top) * (new_step / old_step));
            shrink_text(w);
        }
    at = (at + 15u) & ~15u;
    for (int row = 0; row < kOurRows; ++row) {
        const float dy = new_step * static_cast<float>(row + 1);
        const std::uint32_t box = clone(help_box, at), label = clone(help_label, at + kWidgetSize), value = clone(help_value, at + 2 * kWidgetSize);
        at += 3 * kWidgetSize;
        wrf(box + 0x18, rdf(help_box + 0x18) + dy);
        wrf(label + 0x18, rdf(help_label + 0x18) + dy);
        wrf(value + 0x18, rdf(help_value + 0x18) + dy);
        wr(label + 0x4C, g_label_str[row]);
        wr(value + 0x4C, g_name_str[row][0]);
        add_child(group, box);
        add_child(group, label);
        add_child(group, value);
        g_ours[row * 3] = box, g_ours[row * 3 + 1] = label, g_ours[row * 3 + 2] = value;
    }
    // ids in the page's widget table (layout 0, the game's own insert 0x6557B0(table, id, widget)), so the game's cursor routine
    // 0x5DCA70 can find our boxes by id: page base + 0x38 .. 0x3D (the page uses 0x00..0x37 and 0xFF)
    const std::uint32_t table = rd(rd(rd(0x2239F8 + 4))) + 460;
    for (int i = 0; i < 3 * kOurRows; ++i) hooks::call_guest(c, 0x6557B0, {table, base + kFirstId + static_cast<std::uint32_t>(i), g_ours[i]});
    g_rows_for = base;
    std::fprintf(stderr, "[reignited-menu] rows added to GAME SETTINGS (page %08X): group %08X now %u children, step %.4f -> %.4f\n", base, group,
                 rd(group + kGroupCount), old_step, new_step);
    for (int i = 0; i < kOurRows; ++i) g_value_ptr[i] = g_ours[i * 3 + 2];
    for (int r = 0; r < kOurRows; ++r) g_shown[r] = kRowDefs[r].get();
    show_values();
    // the game placed its cursor bar before the squeeze: put it on the selected row again (its own highlight routine)
    hooks::call_guest(c, kHighlightOn);
}

// a text of the keys page, upper case as the game's menus, cut to fit its slot
std::uint32_t put_key_text(int row, bool value, const std::string &s) {
    const std::uint32_t at = kKeyText + static_cast<std::uint32_t>(row) * 96u + (value ? 32u : 0u);
    const std::size_t room = value ? 63 : 31;
    std::size_t n = 0;
    for (; n < s.size() && n < room; ++n) {
        const char ch = s[n];
        g_ram[at + n] = static_cast<std::uint8_t>(ch >= 'a' && ch <= 'z' ? ch - 32 : (ch >= 32 && ch < 127 ? ch : '?'));
    }
    g_ram[at + n] = 0;
    return at;
}

void show_values() {
    if (g_keys_mode) {
        const std::vector<ps2::KeyRowText> keys = ps2::key_rows();
        const bool waiting = ps2::key_capturing();
        const std::string note = ps2::key_note();
        const int count = static_cast<int>(keys.size());
        g_key_top = std::clamp(g_key_top, 0, std::max(0, count - kKeyLines));
        for (int r = 0; r < kOurRows; ++r) {
            if (!g_value_ptr[r]) continue;
            std::string label, value;
            if (r == 0) label = "BACK", value = note.empty() ? std::string("CHANGE KEYS") : note;
            else if (r == kOurRows - 1) label = "DEFAULT KEYS:", value = "PRESS X";
            else if (const int a = g_key_top + r - 1; a < count) {
                label = keys[static_cast<std::size_t>(a)].label + ":";
                value = (waiting && a == g_capture_for) ? std::string("PRESS A KEY (ESC: CANCEL)") : keys[static_cast<std::size_t>(a)].keys;
            }
            wr(g_ours[r * 3 + 1] + 0x4C, put_key_text(r, false, label));
            wr(g_value_ptr[r] + 0x4C, put_key_text(r, true, value));
        }
        return;
    }
    for (int r = 0; r < kOurRows; ++r) {
        const int n = static_cast<int>(kRowDefs[r].names.size());
        if (g_ours[r * 3 + 1]) wr(g_ours[r * 3 + 1] + 0x4C, g_label_str[r]);
        if (r == kQuitRow) g_shown[r] = g_quit_armed ? 1 : 0;
        if (g_value_ptr[r] && g_shown[r] >= 0) wr(g_value_ptr[r] + 0x4C, g_name_str[r][g_shown[r] % n]);
    }
}

// ---- STEP B: the rows work (moving, highlight, X) ----
// LEARNED.md "GAME SETTINGS INPUT PATH": the selection lives at 0x3324D0 + cur*20 + 4 (cur = 0x65A778()); 0x5FC100 moves it with
// 0x5D7F70(&row, 8 rows, dir, ...) whose callbacks read the 8-row descriptor table, so every one of them is replaced for rows 8
// and 9 (ours) and runs the game's own code for rows 0-7.
bool ours_live() { return g_rows_for != 0 && g_rows_for == rd(kPage) && g_ours[0] != 0; }

std::uint32_t selected_row(Cpu &c) {
    const std::uint32_t cur = hooks::call_guest(c, kCurrentPage);
    return rd(kSelection + cur * 20u + 4u);
}

void move_rows(Cpu &c, hooks::Original &original) {  // REPLACE 0x5FC100(dir): the same call with 10 rows instead of 8
    if (!ours_live()) {
        original();
        return;
    }
    const std::uint32_t dir = c.r[4].w[0];
    const std::uint32_t cur = hooks::call_guest(c, kCurrentPage);
    const std::uint32_t sel = kSelection + cur * 20u + 4u, before = rd(sel);
    if (g_quit_armed) {
        g_quit_armed = false;  // a move takes QUIT TO DESKTOP's question back
        show_values();
    }
    c.r[8].d[0] = kHighlightOn;  // t0 and t1: the 5th and 6th arguments, as the original passes them
    c.r[9].d[0] = kRowEnabled;
    const std::uint32_t moved = hooks::call_guest(c, kMoveSelection, {sel, 8u + kOurRows, dir, kHighlightOff});
    // the keys page scrolls: moving on from its last button row (or back from its first) shows the next (previous) button instead
    if (moved && g_keys_mode) {
        const std::uint32_t after = rd(sel), first = 9u, last = 8u + static_cast<std::uint32_t>(kKeyLines);
        const int count = static_cast<int>(ps2::key_rows().size());
        int scroll = 0;
        if (before == last && after == last + 1 && g_key_top + kKeyLines < count) scroll = 1;
        if (before == first && after == first - 1 && g_key_top > 0) scroll = -1;
        if (scroll) {
            hooks::call_guest(c, kHighlightOff);  // the row the move went to
            wr(sel, before);
            g_key_top += scroll;
            show_values();
            hooks::call_guest(c, kHighlightOn);
        }
    }
    if (moved) {
        hooks::call_guest(c, 0x626F98, {0, 0, 0});
        hooks::call_guest(c, 0x624C88);
    }
}

void row_enabled(Cpu &c, hooks::Original &original) {  // REPLACE 0x5FBF60(row): our rows are always enabled
    if (!ours_live() || c.r[4].w[0] < 8) {
        original();
        return;
    }
    c.r[2].d[0] = 1;
}

void colour_ours(Cpu &c, std::uint32_t row, std::uint32_t colour) {
    hooks::call_guest(c, kSetColour, {g_rows_for + kFirstId + row * 3u + 1u, colour});
    hooks::call_guest(c, kSetColour, {g_rows_for + kFirstId + row * 3u + 2u, colour});
}

void highlight_on(Cpu &c, hooks::Original &original) {  // REPLACE 0x5FC038: cursor bar to the row's box, its texts bright
    const std::uint32_t row = ours_live() ? selected_row(c) : 0;
    if (row < 8) {
        original();
        return;
    }
    const std::uint32_t cur = hooks::call_guest(c, kCurrentPage);
    hooks::call_guest(c, kCursorTo, {cur, 0, g_rows_for + kFirstId + (row - 8u) * 3u, 0});
    colour_ours(c, row - 8u, 0x80D0D0D0u);
}

void highlight_off(Cpu &c, hooks::Original &original) {  // REPLACE 0x5FBF80: the row's texts back to normal
    const std::uint32_t row = ours_live() ? selected_row(c) : 0;
    if (row < 8) {
        original();
        return;
    }
    colour_ours(c, row - 8u, 0x80808080u);
}

void activate(Cpu &c, hooks::Original &original) {  // REPLACE 0x5FC180: X on a row
    const std::uint32_t row = ours_live() ? selected_row(c) : 0;
    if (row < 8) {
        original();
        return;
    }
    const int r = static_cast<int>(row) - 8;
    if (r >= kOurRows) return;
    if (g_keys_mode) {
        hooks::call_guest(c, kSound, {16});
        if (r == 0) {
            if (ps2::key_capturing()) ps2::request_key_capture(-1);
            g_keys_mode = false;
            std::fprintf(stderr, "[reignited-menu] keys page closed\n");
        } else if (r == kOurRows - 1) {
            ps2::request_key_defaults();
            std::fprintf(stderr, "[reignited-menu] keys page: DEFAULT KEYS\n");
        } else {
            g_capture_for = g_key_top + r - 1;
            ps2::request_key_capture(g_capture_for);
            std::fprintf(stderr, "[reignited-menu] keys page: waiting for a key for button %d\n", g_capture_for);
        }
        show_values();
        return;
    }
    if (r == kKeysRow) {
        hooks::call_guest(c, kSound, {16});
        g_keys_mode = true;
        g_key_top = 0;
        show_values();
        std::fprintf(stderr, "[reignited-menu] keys page opened (%zu buttons)\n", ps2::key_rows().size());
        return;
    }
    if (r == kQuitRow) {
        hooks::call_guest(c, kSound, {16});
        if (g_quit_armed) {
            std::fprintf(stderr, "[reignited-menu] QUIT TO DESKTOP\n");
            ps2::request_quit();
        }
        g_quit_armed = !g_quit_armed;
        show_values();
        return;
    }
    {
        const int n = kRowDefs[r].cycle ? kRowDefs[r].cycle : static_cast<int>(kRowDefs[r].names.size());
        if (g_shown[r] >= n) return;  // a value outside the cycle (REFLEX: NOT AVAILABLE): X does nothing
        g_shown[r] = (g_shown[r] + 1) % n;  // X steps through the values and wraps
    }
    kRowDefs[r].set(g_shown[r]);
    hooks::call_guest(c, kSound, {16});  // the game's own select sound (HELP TEXT's)
    show_values();
    std::fprintf(stderr, "[reignited-menu] X on row %u (%s): %s\n", row, kRowDefs[r].label, kRowDefs[r].names[static_cast<std::size_t>(g_shown[r])]);
}

// ---- QUICK SAVE / QUICK LOAD on the OPTIONS page (2026-12-01; LEARNED.md "THE GAME'S LISTS") ----
// The pause menu and the OPTIONS page are the game's simple lists: list n at 0x331930 + n*504, items of 12 bytes from +404 {enabled
// byte, text pointer +408, handler +412}, count at +500, room for 8. The pause menu is full (8); OPTIONS (list 0) has 6: CONTROL
// OPTIONS, GAME SETTINGS, SAVE, LOAD, QUIT, BACK. Ours go in before BACK while the game builds it (BEFORE its add-item 0x5F7778, when
// the next item would follow QUIT). Their handler is QUIT's (0x5F8B30), replaced: the selected item (list 0's selection at 0x32F2C0)
// says whose it is; QUIT itself runs the game's own code. Quick saves are the runtime's own save states (F5/F8), never the memory card.
constexpr std::uint32_t kListAdd = 0x5F7778, kQuitHandler = 0x5F8B30;
constexpr std::uint32_t kLists = 0x331930, kListStride = 504, kListCount = 500, kListItems = 404, kItemSize = 12;
constexpr std::uint32_t kOptionsSelection = 0x32F2C0;
constexpr std::uint32_t kQuickStrings = kOurBlock + 0xF00;  // after the Game Settings rows' strings and widgets (they end near +0xAA0)
std::uint32_t g_quick_save_str = 0, g_quick_load_str = 0;

void before_list_add(Cpu &c, hooks::Original &) {
    const std::uint32_t list = c.r[4].w[0];
    if (list != 0) return;  // OPTIONS is list 0
    const std::uint32_t L = kLists + list * kListStride, n = rd(L + kListCount);
    if (n != 5 || rd(L + kListItems + 4 * kItemSize + 8) != kQuitHandler) return;  // not "after QUIT"
    if (!g_quick_save_str) {
        for (std::uint32_t a = kQuickStrings; a < kQuickStrings + 0x40; a += 4)
            if (rd(a) != 0) return;  // in use by something we never saw: leave the list as the game makes it
        std::uint32_t at = kQuickStrings;
        g_quick_save_str = put_string(at, "QUICK SAVE");
        g_quick_load_str = put_string(at, "QUICK LOAD");
    }
    for (std::uint32_t k = 0; k < 2; ++k) {
        const std::uint32_t item = L + kListItems + (n + k) * kItemSize;
        g_ram[item & kRamMask] = 1;  // enabled
        wr(item + 4, k == 0 ? g_quick_save_str : g_quick_load_str);
        wr(item + 8, kQuitHandler);
    }
    wr(L + kListCount, n + 2);  // the game's own add then puts BACK after ours
}

void quit_or_quick(Cpu &c, hooks::Original &original) {  // REPLACE 0x5F8B30 (QUIT's handler)
    const std::uint32_t L = kLists, sel = rd(kOptionsSelection);
    const bool ours = g_quick_save_str && (sel == 5 || sel == 6) && rd(L + kListItems + sel * kItemSize + 4) == (sel == 5 ? g_quick_save_str : g_quick_load_str);
    if (!ours) {
        original();
        return;
    }
    hooks::call_guest(c, kSound, {16});
    ps2::quick_request(sel == 5 ? ps2::QuickKey::save : ps2::QuickKey::load);
    std::fprintf(stderr, "[reignited-menu] OPTIONS: %s\n", sel == 5 ? "QUICK SAVE" : "QUICK LOAD");
}

}  // namespace

// Called once a picture (reignited::frame): 1, 2 and 3 s after the page was built, list its widgets again (labels made later).
void menu_frame() {
    if (g_scan_frames < 0 || g_scans_done >= 3) return;
    if (--g_scan_frames > 0) return;
    ++g_scans_done;
    g_scan_frames = g_scans_done < 3 ? 60 : -1;
    std::fprintf(stderr, "[reignited-menu] delayed scan %d (page base %08X)\n", g_scans_done, g_last_base);
    list_page_widgets(g_last_base);
}

void menu_install() {
    static bool done = false;
    if (done) return;
    done = true;
    if (!hooks::listed(kBuilder)) return;  // not Deadlocked's folder (or no hook list): nothing registered
    if (os::env("PS2_REIGNITED_MENU_LOG") == "1") {
        hooks::on(kBuilder, hooks::Mode::after, after_builder);
        std::fprintf(stderr, "[reignited-menu] diagnostic on the GAME SETTINGS builder (0x%06X) registered\n", kBuilder);
    }
    if (hooks::listed(kInput)) {
        hooks::on(kInput, hooks::Mode::before, before_input);
        std::fprintf(stderr, "[reignited-menu] rows: GAME SETTINGS input (0x%06X) hooked\n", kInput);
        ps2::set_game_menu_settings(true);  // (Deadlocked Reignited 3, 2026-12-01) the F1 menu then leaves its settings entries out
        // step B: each only where hooks.txt lists it (else the game keeps its 8 rows' behaviour for that part)
        if (hooks::listed(0x5FC100)) hooks::on(0x5FC100, hooks::Mode::replace, move_rows);
        if (hooks::listed(kRowEnabled)) hooks::on(kRowEnabled, hooks::Mode::replace, row_enabled);
        if (hooks::listed(kHighlightOn)) hooks::on(kHighlightOn, hooks::Mode::replace, highlight_on);
        if (hooks::listed(kHighlightOff)) hooks::on(kHighlightOff, hooks::Mode::replace, highlight_off);
        if (hooks::listed(0x5FC180)) hooks::on(0x5FC180, hooks::Mode::replace, activate);
    }
    if (hooks::listed(kListAdd) && hooks::listed(kQuitHandler)) {
        hooks::on(kListAdd, hooks::Mode::before, before_list_add);
        hooks::on(kQuitHandler, hooks::Mode::replace, quit_or_quick);
        std::fprintf(stderr, "[reignited-menu] OPTIONS: QUICK SAVE / QUICK LOAD hooked\n");
    }
}

}  // namespace ps2::gs::gpu::reignited
