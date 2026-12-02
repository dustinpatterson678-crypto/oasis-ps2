#pragma once
// (ours, 2026-11-30) HOST HOOKS AT GAME FUNCTION ENTRIES, and calling game functions from the host.
//
// Why here and not in the dispatcher: translated code calls known functions directly (recomp/codegen.cpp call_to), so only code the
// translator itself emits sees every call. The translator emits "if (hook_entry(c, pc, depth)) return;" at the start of each function
// listed in <game dir>\hooks.txt (one hex address per line, "#" comments). That list is part of the live code cache's stamp
// (runtime/src/ee_live.cpp): changing it makes the prepared code be built again once. An address in the list with no callback
// registered costs one lookup per call of that function and changes nothing.
//
// Use (host code, e.g. a Reignited menu add-on):
//   #include "ps2/hooks.hpp"
//   ps2::hooks::on(0x5FC2B8, ps2::hooks::Mode::after,   [](ps2::Cpu &c, ps2::hooks::Original &original) { ...append rows... });
//   ps2::hooks::on(0x5FC180, ps2::hooks::Mode::replace, [](ps2::Cpu &c, ps2::hooks::Original &original) {
//       if (row(c) < 8) original();            // the game's own handler, once
//       else { ...ours...; c.r[2].sd[0] = 0; } // v0
//   });
//   std::uint32_t v0 = ps2::hooks::call_guest(c, 0x5D7F70, {a0, a1, a2, a3});
//
// Modes:
//   before  - the callback runs, then the game's function runs as usual (the callback must leave a0-a3, sp, ra as it found them;
//             call_guest() restores every register except v0/v1 for you).
//   after   - the game's function runs first, then the callback (registers as the function left them: v0/v1 are its result).
//   replace - only the callback runs; it may run the game's function itself with original() (at most once). The return to the caller
//             is done for you (pc = ra).
// Callbacks run on the emulation thread, inside the game's frame: keep them short, never block.

#include "cpu.hpp"

#include <cstdint>
#include <functional>
#include <initializer_list>

namespace ps2::hooks {

enum class Mode { before, after, replace };

// Runs the hooked game function from inside a callback (after / replace modes run it for you or on request). Calling it twice does nothing.
class Original {
public:
    void operator()();
    bool ran() const { return ran_; }

private:
    friend bool run_hook(Cpu &, std::uint32_t, std::uint32_t);
    Original(Cpu &c, std::uint32_t pc, std::uint32_t depth) : c_(c), pc_(pc), depth_(depth) {}
    Cpu &c_;
    std::uint32_t pc_, depth_;
    bool ran_ = false;
};

using Callback = std::function<void(Cpu &c, Original &original)>;

// Registers (or replaces) the callback for a function entry. The address must also be listed in <game dir>\hooks.txt, or the translated
// code has no hook there and the callback never runs (warned once at the first registration that finds no such list entry).
void on(std::uint32_t entry, Mode mode, Callback callback);
// Removes it.
void off(std::uint32_t entry);
// True when entry is listed in hooks.txt (so a callback there will run).
bool listed(std::uint32_t entry);

// Calls a game function from host code with up to four arguments (a0-a3) and returns its v0. Every other register (sp, ra, s0-s7,
// t-registers, the rest) is as it was before the call. Must be called from the emulation thread (inside a callback).
std::uint32_t call_guest(Cpu &c, std::uint32_t function, std::initializer_list<std::uint32_t> args = {});

}  // namespace ps2::hooks
