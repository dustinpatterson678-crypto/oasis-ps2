#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>
#include <string>

namespace ps2::state {
class Stream;
}

namespace ps2::vu {

void state(ps2::state::Stream &s);

void reset();
void run(int unit, std::uint32_t address);
// (ours, 2026-11-30) A VU0 microprogram that did not end within its budget waits for the EE (Ratchet: Deadlocked's VU0 program at 0x0000
// loops until the EE writes vi1, then works, while the EE polls vf registers). It is parked, not dropped, and runs on in slices at each
// EE<->VU0 move; vu0_slice does that (nothing when none is parked, or when it is spinning and the EE changed nothing since).
bool vu0_parked();
void vu0_slice();
std::uint32_t tpc(int unit);
void set_tops(std::uint32_t top, std::uint32_t itop);
void code_changed(int unit);
Vu0Regs &regs(int unit);
std::uint64_t interpreted_calls();
// XGKICK packets that did not end within VU1's data memory (see gif::end_runaway_kick), and the end-of-run line of which program sent them.
std::uint64_t runaway_kicks();
void runaway_summary();
// The GIF tags a kick at `address` walks through, one line each (what the report of the first such packet shows).
std::string describe_packet(std::uint32_t address);

}
