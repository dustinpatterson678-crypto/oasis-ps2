// (ours, 2026-12-01, KH session) KINGDOM HEARTS SCENE SWITCH, the test half of his scene selector (projects\kh-port\PORT.md).
//
// PS2_KH_SCENE=<world>:<room>[:<entrance>] (decimal): the game's NEXT map jump goes there instead of where the game was going. After a
// New Game's opening movie the event script jumps to the Dive (world 0, room 0); with this set, that jump lands in the chosen world/room,
// loaded by the game's own code, as if a door had led there. Only once per run, then the game goes on as usual.
//
// Measured in our port (16:5x, write watches + disassembly): the world number lives at 0x002B6568, the room at 0x002B6570, the entrance
// at 0x002B6574 (room 0 = file "<code>01"). The game's own map jump is 0x00112790(world, room, entrance, a3) and its twin 0x00112758
// (one more call first); the event script's map-jump commands call them (0x001CBF38, 0x001CBFD0, 0x001CC068, 0x001CC158). World codes,
// the game's table at 0x002B7068: 0 dh Dive, 1 di Destiny Islands, 2 dc Disney Castle, 3 tw Traverse Town, 4 aw Wonderland, 5 tz Deep
// Jungle, 6 po 100 Acre Wood, 8 al Agrabah, 9 lm Atlantica, 10 nm Halloween Town, 11 he Olympus, 12 pi Monstro, 13 pp Neverland,
// 15 pc Hollow Bastion, 16 ew End of the World.
// Why a hook on the jump and not a write into memory: a save state with the numbers edited before the first room load still ended in the
// Dive (the jump after the movie sets world 0 again, 17:1x). The hooks need both addresses in the game folder's aot-hooks.txt (built-in
// code, scripts/port.sh) and hooks.txt; with no PS2_KH_SCENE nothing is registered and the game runs as before.
#include "ps2/hooks.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace ps2 {

namespace {
// (18:2x) The NEW GAME start never calls the map jump: the Dive is world 0 room 0, the numbers as they are from power-on (a write watch
// from frame 4000 to the Dive saw no write to them). So the switch also hooks the room loader 0x00111F30, which builds the room's file
// names from 0x002B6568/0x002B6570 each time a room loads (called from the room change at 0x001121F0 and 0x0011260C): on its first call
// the chosen numbers are written, then the game's own loader runs with them.
constexpr std::uint32_t kRoomLoad = 0x00111F30, kWorld = 0x002B6568, kRoom = 0x002B6570, kEntrance = 0x002B6574;
constexpr std::uint32_t kJump = 0x00112790, kJumpTwin = 0x00112758;
constexpr std::uint32_t kWorldCount = 17;
int g_world = -1, g_room = 0, g_entrance = 0;
bool g_done = false;

void redirect(Cpu &c, hooks::Original &original, std::uint32_t at) {
    if (!g_done) {
        g_done = true;
        std::fprintf(stderr, "[kh-scene] map jump 0x%08X asked for world %u room %u entrance %u; going to world %d room %d entrance %d instead\n", at,
                     c.r[4].w[0], c.r[5].w[0], c.r[6].w[0], g_world, g_room, g_entrance);
        c.r[4].sd[0] = g_world;
        c.r[5].sd[0] = g_room;
        c.r[6].sd[0] = g_entrance;
    }
    original();
}
}  // namespace

void kh_scene_install() {
    const std::string spec = os::env("PS2_KH_SCENE");
    if (spec.empty()) return;
    if (std::sscanf(spec.c_str(), "%d:%d:%d", &g_world, &g_room, &g_entrance) < 2 || g_world < 0 || g_world >= static_cast<int>(kWorldCount) || g_room < 0) {
        std::fprintf(stderr, "[kh-scene] PS2_KH_SCENE=%s not understood (world:room[:entrance], world 0-16): ignored\n", spec.c_str());
        g_world = -1;
        return;
    }
    hooks::on(kRoomLoad, hooks::Mode::before, [](Cpu &, hooks::Original &) {
        if (g_done) return;
        g_done = true;
        std::fprintf(stderr, "[kh-scene] room load: world %u room %u -> world %d room %d entrance %d\n", ld32(kWorld), ld32(kRoom), g_world, g_room, g_entrance);
        st32(kWorld, static_cast<std::uint32_t>(g_world));
        st32(kRoom, static_cast<std::uint32_t>(g_room));
        st32(kEntrance, static_cast<std::uint32_t>(g_entrance));
    });
    hooks::on(kJump, hooks::Mode::replace, [](Cpu &c, hooks::Original &o) { redirect(c, o, kJump); });
    hooks::on(kJumpTwin, hooks::Mode::replace, [](Cpu &c, hooks::Original &o) { redirect(c, o, kJumpTwin); });
    std::fprintf(stderr, "[kh-scene] the next map jump goes to world %d room %d entrance %d\n", g_world, g_room, g_entrance);
}

}  // namespace ps2
