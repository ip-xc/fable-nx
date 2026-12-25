#pragma once
// "Switch Settings" in Fable's own title and pause menus: the entries added to xfrontend.bin and game.bin as the game
// loads them (menu_defs.cpp).
// The player's file stays as it is; only the copy in memory grows. No game data is kept here, only the names of the
// entries that are cloned.
#include <cstdint>
#include <vector>

namespace fable_menu {

// action numbers of our entries. The game's own end below 0x1000.
enum Action : uint32_t {
    kFirst = 0x5300,
    kOpenSettings = 0x5300,
    kOpenPerformance,
    kOpenControls,
    kResetPerformance,
    kOpenDisplay,
    kRenderScale = 0x5310,
    kDrawCopy,
    kReuseConstants,
    kGeometryCache,
    kStateTracking,
    kConstantPush,
    kFramerate,
    kGpuBoost,
    kButtonLayout = 0x5320,
    kAspectRatio = 0x5330,
    kFrameGeneration,
    kLast = 0x53FF,
};

// the pages made besides the game's (menu.cpp)
constexpr const char* kSettingsPage = "UI_SWITCH_SETTINGS_MENU";
constexpr const char* kDisplayPage = "UI_SWITCH_DISPLAY_MENU";
constexpr const char* kPerformancePage = "UI_SWITCH_PERFORMANCE_MENU";
constexpr const char* kControlsPage = "UI_SWITCH_CONTROLS_MENU";

// adds our pages to the bytes of xfrontend.bin or, with pause, of game.bin; false (and the bytes unchanged) when the file is not laid out as expected, the
// game then has its menu without ours
bool AddPages(std::vector<uint8_t>& file, bool pause, const char*& error);

}  // namespace fable_menu
