#pragma once
// (ours, 2026-11-30) STORM ENGINE GORE FOR FFX'S BATTLES, his Ring Gate build only (gore.cpp says what it does and the rules it keeps).
#include <string>

namespace ps2gore {
// Reads the level (PS2_GORE=0/1/2, else <game dir>/gore.txt; default 0 = OFF, the plain game) and hooks the runtime's once-a-frame call.
void start(const std::string &game_dir);
// (2026-12-01, agreed with the FFX session) THE SETTINGS FOR ANY MENU (the title-screen Options page, the in-battle Config row): read and
// change one setting by name; set() applies at once and saves its own file in the game folder (first line; notes below it kept).
//   "gore"    0 = OFF, 1 = Light, 2 = Full   (gore.txt)
//   "ragdoll" 0 = OFF, 1 = ON                (ragdoll.txt)
//   "wounds"  0 = OFF, 1 = ON                (wounds.txt; "Wounds affect battle": stored, not built yet)
// Live while the game runs when the menu hooks are in (the default; PS2_GORE_MENU=0 hooks nothing while everything starts OFF, so a change
// then takes effect at the next start). get() of an unknown name is -1; set() of one does nothing.
int get(const char *name);
void set(const char *name, int value);
}
