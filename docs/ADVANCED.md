# Advanced guide: how THE OASiS ports work, and how to build your own

This guide is for programmers and modders who want to study the method and do it themselves, no AI needed. It explains the
pipeline from your own disc to a native PC program, how we change a game from inside its own code, and where Minecraft fits.
**You always bring your own legally owned disc. Nothing from any game is in this repository, and nothing you make from it should be shared.**

## 1. From disc to native program (the recompiler)
- `scripts/port.sh <name> <your-disc.iso>` reads SYSTEM.CNF, finds the boot program (the PS2's main-CPU executable), and
  **statically recompiles** its MIPS (Emotion Engine) machine code into C++ (`recomp/`, `recomp/codegen.cpp`).
- Static translation misses code that's only reached at run time (function pointers, modules loaded later). So port.sh **runs
  the game headless** for a few exploring rounds (`--frames`, `--press`), records every new entry point, and translates again.
- Code still met for the first time while you play is translated **live** (`runtime/src/ee_live.cpp`) and cached for the next start.
  Games that load code modules from the disc can have those built ahead ("prepare"), so no compile ever happens mid-game.
- The **vector units** (VU0/VU1, the PS2's geometry processors) run as compiled microprograms (`recomp/vurecomp_gen.cpp`,
  `runtime/src/vu_micro.cpp`), checked against an exact interpreter path.
- The rest of the console is **emulated in the runtime** (`runtime/src`): the DMA controller, the VIF (VU interface), the GIF and
  the **GS** (Graphics Synthesizer, the PS2's rasterizer, drawn on the GPU through wgpu/DX12: `runtime/src/gs/gpu`), the IOP
  (I/O processor) and SPU2 (sound), the IPU (video decoder), memory cards and pads.
- The result is `build/native-<name>/ps2run.exe`, run with `--disc <your iso> --game-dir games/<name>`.

## 2. Changing a game from inside (hooks)
- List game function addresses in `games/<name>/hooks.txt`. The translator then puts a check at the start of each listed function.
- In host code, `ps2::hooks::on(address, Mode::before | after | replace, callback)` runs your C++ at that function
  (`runtime/include/ps2/hooks.hpp` explains the register rules). `ps2::hooks::call_guest(cpu, address, {a0..a3})` calls a game function.
- This is how we add rows to a game's own menus (e.g. `runtime/src/gs/gpu/reignited_menu.cpp`), skip cutscenes, open developer
  menus and fix soft-locks: by asking the game's own code, in its own style. No overlays.
- **Finding addresses:** read the recompiled C++ for the function you want, trace with the runtime's switches (below), and confirm
  by hooking with a log line before changing behaviour.

## 3. Replacing files without touching your disc (mods folder)
Put a file at `games/<name>/mods/<its path on the disc>` and the game reads yours instead. Your disc image never changes.

## 4. Graphics on top (Reignited)
- `runtime/src/gs/gpu/reignited.*`: picture passes driven by settings rows in the game's menus (off = the original picture, bit for bit).
- `runtime/src/gs/gpu/r3d.*`: real 3D lighting. The GS's Q (= 1/w) lifts each triangle back into view space; a G-buffer is built
  from the game's own 3D draws (the HUD is masked out); then lighting, contact shadows and ray-traced shadows and reflections
  (DX12 ray queries) run on that.
- `runtime/src/gs/gpu/reflex.cpp`: NVIDIA Reflex latency reduction on supported cards.

## 5. Measuring, not guessing
Useful runtime switches (environment variables):
- `PS2_LAG=<file>` writes every frame's timing (spikes over `PS2_LAG_SPIKE_MS`).
- `PS2_PROFILE` shows where the time goes.
- `PS2_GS_COMPARE` cross-checks the GPU renderer against the software one.
- `PS2_SCALE` sets the render scale.
- `PS2_DEV_MENU=1` brings the debug menu back.
- Many more `PS2_*` switches live in the source (`grep getenv`).
Before calling a change done, we compare pictures with it on and off (identical when off), replay a recorded session, and check the
frame times on an 8-core PC (our floor: 60 fps, no frame over 18.5 ms).

## 6. Into Minecraft: Project Source and Direct Scene (in progress)
Our Minecraft mod can load a port **as a native module inside Minecraft's own process**: no exe and no game window. The game's normal
picture goes to an in-world screen, and the game's world becomes real 3D in Minecraft at true scale. The method, **Direct Scene**:
1. When the game loads a zone, read the zone's whole geometry from the game's own loaded data, in world space, all of it (not only
   what the camera sees), and place it once at fixed Minecraft coordinates (fixed blocks per game unit, each zone at a fixed spot).
2. Every frame, read the game's actor list (model, position, rotation, pose) and draw each actor once, live.
3. Where data structures are hard to read, take each draw where the game hands it to VU1 (model matrix + vertices), before the camera.
4. Use the game's own collision mesh for the Minecraft player, its zone changes as events, and its sky, fog and light for Minecraft's sky and shaders.
5. Each port fills one interface (zone geometry, actors, collision, environment, events), so Minecraft draws every game the same way.
This part is still being built. Its code will be published separately once it works.

## Rules we hold to (please do the same)
- Your own disc only. Never upload or share game files, disc images, BIOS, saves or recompiled game code.
- No keys, decryption, or anything that gets around a game's protection.
- Fan work, not affiliated with any game's owners.
