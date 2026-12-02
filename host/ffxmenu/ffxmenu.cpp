// (ours, 2026-12-01, FFX session) HIS "MODS" ENTRY IN FFX'S MAIN MENU (his ~12:20: "look up how FFX's menu works, then put the option in
// the menu before the Sphere Grid, in the Config page"). Rules: menus inside the game in its own style, never an overlay or F1; mods never
// break saves (every value here lives in our own files in the game folder, never in the save); OFF = the plain game.
//
// HOW FFX'S MAIN MENU WORKS (ffx-ps2\LEARNED.md "THE MAIN MENU, FOUND", read from SLUS_203.12 with ffx-ps2\tools\Mips.java):
//   * the shown entries: 0x67F9C8, 8 bytes each {u32 entry number, u16 shown, u16 flag}; the count 0x67FAEC; the cursor (row) 0x67F9A8.
//   * the builder 0x248918 copies the shown candidates there, stores the count, then calls 0x240ED0(0) (return address 0x248BE4), reads
//     the cursor's entry, its help line, lays out the window and measures every row's label (0x246A20(entry)). The window's draw
//     (0x248638) gets each row's label the same way, every frame.
//   * labels: 0x246A20(n) = text n of block 9; help lines: 0x246C88(n) (same block).
//   * SELECT: 0x247268 checks the row is shown (0x248520) and its flag (0x248548), then 0x2471A0(row): entry < 0x15 -> the page from table
//     0x556F10 (Item 3, Ability 7, Equip 4, Status 6, Aeons 2, Customize 9, Config 10, Overdrive 21 ...) opened by 0x2414B8(page, 0) and
//     0x2413B0(1); the caller then waits for that page (state 25).
// HOW THE CONFIG PAGE WORKS (LEARNED.md "THE CONFIG PAGE, FOUND"): page 10; its BUILD 0x2331A8 reads the item COUNT 0x677C2C and LIST
// 0x677C30 (record pointers) and calls each record's READ (+0x10); Left/Right change the record's value (+8, wraps over +4 choices) and
// call its WRITE (+0x14) at once; the row name is text +0x18 and the choices texts +0x1C, +0x20 ... of block 7 (0x246B38(n)), the help
// line 0x246DA0(n).
//
// WHAT THIS ADDS (hooks on built-in code: games\ffx-builtin-hooks.txt):
//   1. 0x240ED0 "before", only when called by the main menu builder (ra 0x248BE4) for the FULL field menu (11+ entries, Sphere Grid
//      first): our entry goes first, the count + 1, the cursor + 1 (so it still rests where the game had it: Sphere Grid by default).
//   2. 0x246A20 / 0x246C88 "replace" for OUR entry number: our label "Mods" and help line (text in free low memory, see kText).
//   3. 0x2471A0 "replace" for our entry: the Config page (10) opened with OUR list (the game's count/list kept and put back before any
//      other entry opens). Every other entry: the game's own code.
//   4. Our rows are records like the game's, using the Sound row's READ/WRITE functions (0x2321F8 / 0x232238), hooked "replace" so that
//      for OUR records they read/write our settings (gore through ps2gore::get/set, the rest our own files) and for every other record the
//      game's own code runs. 0x246B38 / 0x246DA0 "replace" give our rows their words.
//   5. When the menu closes (its window pointer 0x67F9A0 goes 0), the list, count, cursor and our text are put back exactly as the game
//      had them, so if he never picks Mods the game's memory is as in the plain game.
// FREE MEMORY FOR OUR RECORDS AND TEXT: 0x8000-0x8FFF. The PS2 kernel area below the game (0x100000); our runtime's kernel uses only the
// syscall table 0x1800-0x1BFF and a stack whose top is 0x80000. Three save states (walk 55000, menu 4300, Macalania 4200) have every byte
// 0x2000-0x6FFFF zero. Written only while our entry/page is up, cleared after.
// PS2_FFX_MODS_MENU=0: none of it (the plain game's menu).
#include "ffxmenu.hpp"
#include "../gore/gore.hpp"
#include "ps2/hooks.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace ps2 {
extern std::function<void()> g_on_frame;  // (runtime/src/system.cpp, once a frame on the game's thread)
}

namespace ffxmenu {
namespace {

constexpr std::uint32_t kList = 0x67F9C8, kCount = 0x67FAEC, kCursor = 0x67F9A8, kWindow = 0x67F9A0, kSelectedOut = 0x67F9AC;
constexpr std::uint32_t kCfgCount = 0x677C2C, kCfgList = 0x677C30;
constexpr std::uint32_t kBuilderRa = 0x248BE4;
constexpr std::uint32_t kSphereGrid = 3;
constexpr std::uint32_t kOurEntry = 0x7F;      // our entry number (the game's run 0-0x14; nothing indexes a table with ours: we answer every lookup)
constexpr std::uint32_t kOurText = 0x7F00;     // our Config texts: kOurText + k (the game's block 7 has a few hundred)
constexpr std::uint32_t kArea = 0x8000, kAreaSize = 0x1000;
constexpr std::uint32_t kOurList = 0x8000;     // our page's record list (null-terminated)
constexpr std::uint32_t kRecs = 0x8040;        // our records, 0x30 bytes each
constexpr std::uint32_t kText = 0x8400;        // our strings
constexpr std::uint32_t kSoundRec = 0x322B70;  // the game's Sound record: our records copy it (read 0x2321F8, write 0x232238)
constexpr std::uint32_t kRead = 0x2321F8, kWrite = 0x232238;

std::string g_dir;
bool g_inserted = false, g_cursor_on_ours = false, g_page = false, g_area_written = false;
std::uint8_t g_spare_slot[8];                  // the list slot our insertion pushed into (put back at close)
std::uint32_t g_game_cfg_count = 0, g_game_cfg_list = 0;
int g_cutscene_skip = 0;

std::uint32_t ld32(std::uint32_t a) {
    std::uint32_t v;
    std::memcpy(&v, ps2::g_ram + (a & 0x1FFFFFFu), 4);
    return v;
}
void st32(std::uint32_t a, std::uint32_t v) { std::memcpy(ps2::g_ram + (a & 0x1FFFFFFu), &v, 4); }
void st16(std::uint32_t a, std::uint16_t v) { std::memcpy(ps2::g_ram + (a & 0x1FFFFFFu), &v, 2); }

// ---- our rows ----
struct Row {
    const char *name, *help;
    std::vector<const char *> choices;
    std::function<int()> get;
    std::function<void(int)> set;
    std::vector<std::string> choice_help;  // (optional) each choice's own help line: the page shows the CHOSEN choice's help (scene names)
};
std::vector<Row> g_rows;

int read_file(const char *name, int otherwise) {
    if (g_dir.empty()) return otherwise;
    int v = otherwise;
    if (std::FILE *f = std::fopen((g_dir + "/" + name).c_str(), "r")) {
        char line[16] = {};
        if (std::fgets(line, sizeof line, f)) v = std::atoi(line);
        std::fclose(f);
    }
    return v;
}
void write_file(const char *name, int value) {  // first line = the value, notes below it kept (as gore's files)
    if (g_dir.empty()) return;
    const std::string path = g_dir + "/" + name;
    std::string rest;
    if (std::FILE *f = std::fopen(path.c_str(), "rb")) {
        char buf[4096];
        const std::size_t n = std::fread(buf, 1, sizeof buf, f);
        std::fclose(f);
        const std::string all(buf, n);
        const std::size_t nl = all.find('\n');
        rest = nl == std::string::npos ? std::string() : all.substr(nl + 1);
    }
    if (std::FILE *f = std::fopen(path.c_str(), "wb")) {
        std::fprintf(f, "%d\r\n%s", value, rest.c_str());
        std::fclose(f);
    }
}

// ---- HIS SCENE SELECTOR, a CHEAT (his asks ~15:05 and ~15:15: "like a movie's chapter menu", "a Cheats section") ----
// A scene = a save state of the game at that point of the story (the game's own data, all of it: story progress 0x316ECC, room, party,
// items), in <game dir>/scenes/NN-name.state, made from our replays of his play and from downloaded saves on TEST cards. "Go" loads it
// through the runtime's quick load (ps2::quick_load_file: the same safe point as F8). A state never carries the memory card: loading one
// leaves his card file as it is (runtime/src/quick_keys.inc). PS2_FFX_SCENE=<NN> loads that scene at the first frame (tests: --scene).
struct Scene {
    std::string file, name;
};
std::vector<Scene> g_scenes;
int g_scene_pick = 0;

void find_scenes() {
    g_scenes.clear();
    if (g_dir.empty()) return;
    std::error_code ec;
    std::vector<std::string> files;
    for (const auto &e : std::filesystem::directory_iterator(ps2::os::path(g_dir + "/scenes"), ec))
        if (e.path().extension() == ".state") files.push_back(ps2::os::utf8(e.path().filename()));
    std::sort(files.begin(), files.end());
    for (const std::string &f : files) {
        if (g_scenes.size() >= 5) break;  // (a Config record holds 5 choices)
        std::string name = f.substr(0, f.size() - 6);
        if (name.size() > 3 && name[2] == '-') name = name.substr(3);  // "01-zanarkand" -> "zanarkand"
        for (char &ch : name) ch = ch == '-' ? ' ' : ch;
        std::string clean;  // (letters and spaces only: FFX's US text here is letter = ASCII + 15)
        for (char ch : name) if (std::isalpha(static_cast<unsigned char>(ch)) || ch == ' ') clean += ch;
        if (!clean.empty()) clean[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(clean[0])));
        g_scenes.push_back({g_dir + "/scenes/" + f, clean.substr(0, 12)});
    }
}

void make_rows() {
    g_rows = {
        {"Gore", "Storm Engine wounds and blood in battle", {"Off", "Light", "Full"}, [] { return ps2gore::get("gore"); },
         [](int v) { ps2gore::set("gore", v); }},
        {"Ragdolls", "Fallen fighters fall as real bodies", {"Off", "On"}, [] { return ps2gore::get("ragdoll"); },
         [](int v) { ps2gore::set("ragdoll", v); }},
        {"Wounds", "Wounds weaken fighters in battle", {"Off", "On"}, [] { return ps2gore::get("wounds"); },
         [](int v) { ps2gore::set("wounds", v); }},
        {"Cutscene skip", "Start then X skips a scene", {"Off", "On"}, [] { return g_cutscene_skip; },
         [](int v) {
             g_cutscene_skip = v ? 1 : 0;
             write_file("cutscene-skip.txt", g_cutscene_skip);
         }},
    };
    if (!g_scenes.empty()) {
        // (four names on one row overlapped, menu6 17:2x: the choices are I II III IV V, and each choice's help line names its scene)
        static const char *kNumerals[5] = {"I", "II", "III", "IV", "V"};
        Row pick{"Cheat Scene", "", {}, [] { return g_scene_pick; }, [](int v) { g_scene_pick = v; }};
        for (std::size_t i = 0; i < g_scenes.size(); ++i) {
            pick.choices.push_back(kNumerals[i]);
            pick.choice_help.push_back(std::string("Scene ") + kNumerals[i] + "  " + g_scenes[i].name + "  then Go below");
        }
        g_rows.push_back(pick);
        g_rows.push_back({"Go to scene", "Loads the scene picked above  card untouched", {"Stay", "Go"}, [] { return 0; },
                          [](int v) {
                              if (v != 1 || g_scene_pick < 0 || g_scene_pick >= static_cast<int>(g_scenes.size())) return;
                              std::fprintf(stderr, "[ffxmenu] frame %llu: scene select: %s (%s)\n", static_cast<unsigned long long>(ps2::frame_count()),
                                           g_scenes[g_scene_pick].name.c_str(), g_scenes[g_scene_pick].file.c_str());
                              ps2::quick_load_file(g_scenes[g_scene_pick].file);
                          }});
    }
}

// ---- our words, in FFX's US text (letter = ASCII + 15, space 0x3A, 0x00 ends) ----
std::vector<std::uint32_t> g_strings;  // guest address of our string k (k = kOurText + k for Config texts)
std::uint32_t g_label = 0, g_help = 0;

std::uint32_t put_string(std::uint32_t &at, const char *s) {
    const std::uint32_t start = at;
    for (; *s && at < kArea + kAreaSize - 1; ++s) {
        const char ch = *s;
        ps2::g_ram[at++] = static_cast<std::uint8_t>(ch == ' ' ? 0x3A : ch + 15);
    }
    ps2::g_ram[at++] = 0;
    return start;
}

// writes our list, records and strings into the free area (while our entry or page is up)
void write_area() {
    std::memset(ps2::g_ram + kArea, 0, kAreaSize);
    std::uint32_t at = kText;
    g_label = put_string(at, "Mods");
    g_help = put_string(at, "Settings for this PC port");
    g_strings.clear();
    for (std::size_t r = 0; r < g_rows.size(); ++r) {
        const std::uint32_t rec = kRecs + static_cast<std::uint32_t>(r) * 0x30;
        std::memcpy(ps2::g_ram + rec, ps2::g_ram + kSoundRec, 0x30);
        st32(rec + 0x04, static_cast<std::uint32_t>(g_rows[r].choices.size()));
        st32(rec + 0x08, 0);
        st32(rec + 0x0C, 1);
        st32(rec + 0x10, kRead);
        st32(rec + 0x14, kWrite);
        // texts: name (its help line is the same number through 0x246DA0), then each choice
        const std::uint32_t name = kOurText + static_cast<std::uint32_t>(g_strings.size());
        g_strings.push_back(put_string(at, g_rows[r].name));
        const std::uint32_t help = put_string(at, g_rows[r].help);
        g_strings.push_back(help);  // (odd slots: help lines)
        st16(rec + 0x18, static_cast<std::uint16_t>(name));
        for (std::size_t k = 0; k < g_rows[r].choices.size() && k < 5; ++k) {
            const std::uint32_t t = kOurText + static_cast<std::uint32_t>(g_strings.size());
            g_strings.push_back(put_string(at, g_rows[r].choices[k]));
            g_strings.push_back(k < g_rows[r].choice_help.size() ? put_string(at, g_rows[r].choice_help[k].c_str()) : help);  // (the page asks the help line by the CHOSEN choice's number, 0x233000: menu2 showed "Light" there; the row's help instead)
            st32(rec + 0x1C + static_cast<std::uint32_t>(k) * 4, t);
        }
        st32(kOurList + static_cast<std::uint32_t>(r) * 4, rec);
    }
    st32(kOurList + static_cast<std::uint32_t>(g_rows.size()) * 4, 0);
    g_area_written = true;
}
void clear_area() {
    if (!g_area_written) return;
    std::memset(ps2::g_ram + kArea, 0, kAreaSize);
    g_area_written = false;
}
// our text number -> its string (label slot), or 0
std::uint32_t our_string(std::uint32_t n, bool help) {
    if (n < kOurText) return 0;
    const std::uint32_t k = (n - kOurText) + (help ? 1u : 0u);
    return k < g_strings.size() ? g_strings[k] : 0;
}
int row_of(std::uint32_t rec) {
    rec &= 0x1FFFFFFu;
    if (!g_area_written || rec < kRecs || rec >= kRecs + g_rows.size() * 0x30 || (rec - kRecs) % 0x30) return -1;
    return static_cast<int>((rec - kRecs) / 0x30);
}

// ---- the main menu ----
void insert_entry() {
    const std::uint32_t count = ld32(kCount);
    if (count < 10 || count >= 31 || ld32(kList) != kSphereGrid) return;  // not the full field menu (shops etc. build one entry)
    std::memcpy(g_spare_slot, ps2::g_ram + kList + count * 8, 8);
    std::memmove(ps2::g_ram + kList + 8, ps2::g_ram + kList, count * 8);
    st32(kList, kOurEntry);
    st16(kList + 4, 1);  // shown
    st16(kList + 6, 0);  // flag: none (the plain select path)
    st32(kCount, count + 1);
    const std::uint32_t cursor = ld32(kCursor);
    st32(kCursor, g_cursor_on_ours ? 0 : cursor + 1);
    if (!g_area_written) write_area();
    g_inserted = true;
    std::fprintf(stderr, "[ffxmenu] frame %llu: Mods entry in the main menu (%u entries, cursor %u)\n",
                 static_cast<unsigned long long>(ps2::frame_count()), count + 1, ld32(kCursor));
}
void remove_entry() {
    const std::uint32_t count = ld32(kCount);
    if (count >= 1 && count <= 32 && ld32(kList) == kOurEntry) {
        std::memmove(ps2::g_ram + kList, ps2::g_ram + kList + 8, (count - 1) * 8);
        std::memcpy(ps2::g_ram + kList + (count - 1) * 8, g_spare_slot, 8);
        st32(kCount, count - 1);
        const std::uint32_t cursor = ld32(kCursor);
        g_cursor_on_ours = cursor == 0;
        st32(kCursor, cursor == 0 ? 0 : cursor - 1);
    }
    g_inserted = false;
    std::fprintf(stderr, "[ffxmenu] frame %llu: menu closed, the game's list put back\n", static_cast<unsigned long long>(ps2::frame_count()));
}
void restore_config_list() {
    if (!g_page) return;
    if ((ld32(kCfgList) & 0x1FFFFFFu) == kOurList) {
        st32(kCfgCount, g_game_cfg_count);
        st32(kCfgList, g_game_cfg_list);
    }
    g_page = false;
}

void hooks() {
    namespace hk = ps2::hooks;
    hk::on(0x240ED0u, hk::Mode::before, [](ps2::Cpu &c, hk::Original &) {
        if (c.r[31].w[0] == kBuilderRa && !g_inserted) insert_entry();
    });
    hk::on(0x246A20u, hk::Mode::replace, [](ps2::Cpu &c, hk::Original &original) {  // a main-menu label
        if (c.r[4].w[0] == kOurEntry && g_area_written) c.r[2].sd[0] = g_label;
        else original();
    });
    hk::on(0x246C88u, hk::Mode::replace, [](ps2::Cpu &c, hk::Original &original) {  // a main-menu help line
        if (c.r[4].w[0] == kOurEntry && g_area_written) c.r[2].sd[0] = g_help;
        else original();
    });
    hk::on(0x246B38u, hk::Mode::replace, [](ps2::Cpu &c, hk::Original &original) {  // a Config row name / choice
        if (const std::uint32_t s = g_area_written ? our_string(c.r[4].w[0], false) : 0) c.r[2].sd[0] = s;
        else original();
    });
    hk::on(0x246DA0u, hk::Mode::replace, [](ps2::Cpu &c, hk::Original &original) {  // a Config help line
        if (const std::uint32_t s = g_area_written ? our_string(c.r[4].w[0], true) : 0) c.r[2].sd[0] = s;
        else original();
    });
    hk::on(0x2471A0u, hk::Mode::replace, [](ps2::Cpu &c, hk::Original &original) {  // SELECT (a0 = row)
        const std::uint32_t row = c.r[4].w[0];
        if (!g_inserted || row >= ld32(kCount) || ld32(kList + row * 8) != kOurEntry) {
            restore_config_list();  // (another entry: the Config page gets the game's own list back first)
            original();
            return;
        }
        st32(kSelectedOut, 0xFFFFFFFFu);  // (as the game's select does first)
        if (!g_area_written) write_area();
        if (!g_page) g_game_cfg_count = ld32(kCfgCount), g_game_cfg_list = ld32(kCfgList);
        st32(kCfgCount, static_cast<std::uint32_t>(g_rows.size()));
        st32(kCfgList, kOurList);
        g_page = true;
        hk::call_guest(c, 0x2414B8u, {10u, 0u});
        hk::call_guest(c, 0x2413B0u, {1u});
        std::fprintf(stderr, "[ffxmenu] frame %llu: Mods page opened (%zu rows)\n", static_cast<unsigned long long>(ps2::frame_count()), g_rows.size());
        c.r[2].sd[0] = kOurEntry;
    });
    hk::on(kRead, hk::Mode::replace, [](ps2::Cpu &c, hk::Original &original) {  // a row's READ: the shown choice
        const int r = row_of(c.r[4].w[0]);
        if (r < 0) { original(); return; }
        const int n = static_cast<int>(g_rows[r].choices.size());
        int v = g_rows[r].get();
        if (v < 0 || v >= n) v = 0;
        st32(c.r[4].w[0] + 0x0C, 1);
        st32(c.r[4].w[0] + 0x08, static_cast<std::uint32_t>(v));
        c.r[2].sd[0] = 0;
    });
    hk::on(kWrite, hk::Mode::replace, [](ps2::Cpu &c, hk::Original &original) {  // a row's WRITE: our files, never the save
        const int r = row_of(c.r[4].w[0]);
        if (r < 0) { original(); return; }
        const int v = static_cast<int>(ld32(c.r[4].w[0] + 0x08));
        g_rows[r].set(v);
        std::fprintf(stderr, "[ffxmenu] frame %llu: %s = %s\n", static_cast<unsigned long long>(ps2::frame_count()), g_rows[r].name,
                     v >= 0 && v < static_cast<int>(g_rows[r].choices.size()) ? g_rows[r].choices[v] : "?");
        c.r[2].sd[0] = 0;
    });
}

// ---- HIS CUTSCENE SKIP (asked 2026-11-30 19:1x; row "Cutscene skip" above, OFF by default) ----
// Start, then Cross within 1.5 s, while a scene plays: the scene FAST-FORWARDS (ps2::set_fast_forward: no clock wait, one picture in 30,
// its sound dropped). Not a jump: the game's own scene script runs every frame as always, so every story flag, item and save comes out
// as if watched (PORT.md "HIS CUTSCENE SKIP"). It stops when he has control again, when a battle starts, or when he presses Start again.
// A SCENE: 0x311320 = 0 (FFX's own player camera is off: cutscenes, movies, fights; LEARNED.md) and 0x311400 = -1 (no battle: 1 in all
// four battle states, -1 in the five field / cutscene / movie / menu states, found by diffing them, 2026-12-01 16:2x) and no main menu.
constexpr std::uint32_t kPlayerControl = 0x311320, kBattle = 0x311400;
constexpr std::uint16_t kStart = 1u << 3, kCross = 1u << 14;
std::uint16_t g_held_before = 0;
std::uint64_t g_armed_at = 0, g_skip_from = 0;
bool g_skipping = false;

// (not the menu window 0x67F9A0: it keeps 0x67E708 outside the menu in the walk and highway states, so menu4 never armed; the main menu
// open = our entry inserted)
bool in_scene() { return ld32(kPlayerControl) == 0 && ld32(kBattle) == 0xFFFFFFFFu && !g_inserted; }

void stop_skip(const char *why) {
    g_skipping = false;
    ps2::set_fast_forward(false);
    std::fprintf(stderr, "[ffxmenu] frame %llu: cutscene skip ends (%s) after %llu frames\n", static_cast<unsigned long long>(ps2::frame_count()), why,
                 static_cast<unsigned long long>(ps2::frame_count() - g_skip_from));
}

void skip_tick() {
    const std::uint16_t held = ps2::pad_buttons_held(0);
    const std::uint16_t pressed = held & static_cast<std::uint16_t>(~g_held_before);
    g_held_before = held;
    const std::uint64_t now = ps2::frame_count();
    if (g_skipping) {
        if (ld32(kPlayerControl) != 0) stop_skip("he has control");
        else if (ld32(kBattle) != 0xFFFFFFFFu) stop_skip("a battle starts");
        else if (pressed & kStart) stop_skip("Start pressed");
        else if (now - g_skip_from > 60ull * 60 * 15) stop_skip("15 minutes of game time: safety stop");
        return;
    }
    if (!g_cutscene_skip || !in_scene()) {
        g_armed_at = 0;
        return;
    }
    if (pressed & kStart) {
        g_armed_at = now;
        std::fprintf(stderr, "[ffxmenu] frame %llu: Start in a scene: Cross within 1.5 s skips it\n", static_cast<unsigned long long>(now));
        return;
    }
    if (g_armed_at && (pressed & kCross) && now - g_armed_at <= 90) {
        g_armed_at = 0;
        g_skipping = true;
        g_skip_from = now;
        ps2::set_fast_forward(true);
        std::fprintf(stderr, "[ffxmenu] frame %llu: cutscene skip starts (fast-forward)\n", static_cast<unsigned long long>(now));
    } else if (g_armed_at && now - g_armed_at > 90) {
        g_armed_at = 0;
    }
}

}  // namespace

void start(const std::string &game_dir) {
    g_dir = game_dir;
    if (ps2::os::env("PS2_FFX_MODS_MENU") == "0") return;
    // (no hooks::listed() test: it reads only the game folder's hooks.txt, not games\ffx-builtin-hooks.txt compiled into this exe, so it
    // said "not listed" in FFX itself, menu1 15:52. Only FFX's build has these hooks compiled in; elsewhere the callbacks never run and the
    // frame tick below does nothing until our entry was put in.)
    g_cutscene_skip = read_file("cutscene-skip.txt", 0) ? 1 : 0;
    find_scenes();
    make_rows();
    if (const std::string id = ps2::os::env("PS2_FFX_SCENE"); !id.empty())  // (a test's --scene: the scene whose file starts with these digits)
        for (const Scene &s : g_scenes)
            if (s.file.find("/scenes/" + id) != std::string::npos) {
                std::fprintf(stderr, "[ffxmenu] PS2_FFX_SCENE=%s: loading %s\n", id.c_str(), s.file.c_str());
                ps2::quick_load_file(s.file);
                break;
            }
    hooks();
    auto previous = ps2::g_on_frame;
    ps2::g_on_frame = [previous]() {
        // the menu closed (its window gone): the game's list back, and our words gone unless our page still holds the Config list
        if (g_inserted && ld32(kWindow) == 0) remove_entry();
        if (!g_inserted && g_page && (ld32(kCfgList) & 0x1FFFFFFu) != kOurList) g_page = false;  // (the game picked its own list again)
        if (!g_inserted && !g_page) clear_area();
        skip_tick();
        if (previous) previous();
    };
    std::fprintf(stderr, "[ffxmenu] Mods entry ready (above Sphere Grid; PS2_FFX_MODS_MENU=0 leaves the menu as the game has it)\n");
}

int get(const char *name) {
    const std::string n = name ? name : "";
    if (n == "cutscene_skip") return g_cutscene_skip;
    return -1;
}

}  // namespace ffxmenu
