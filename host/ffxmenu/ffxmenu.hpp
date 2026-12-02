#pragma once
// (ours, 2026-12-01, FFX session) HIS "MODS" ENTRY IN FFX'S MAIN MENU, above Sphere Grid, opening a page built by FFX's own Config page
// code (his: "put the option in the menu before the Sphere Grid, in the Config page"). Ring Gate build only. ffxmenu.cpp says how.
#include <string>

namespace ffxmenu {
void start(const std::string &game_dir);
// our own settings (the ones gore doesn't own): "cutscene_skip" -> 0/1 (-1 = unknown name)
int get(const char *name);
}
