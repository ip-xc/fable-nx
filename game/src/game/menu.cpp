// "Switch Settings" in Fable's own title and pause menus. The pages are entries added to the menu definitions while the game
// loads them (menu_defs.cpp); here their actions are taken before the game sees them, so that no value of ours reaches
// its options object (0x1F20A5) or Profile.bin. The values live in the settings file (switch/main.cpp).
#ifdef __SWITCH__
#include <atomic>
#include <map>
#include <string>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "game/menu_defs.h"
#include "host.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

X86_EXTERN_FUNC(__imp__sub_0024F72E);
X86_EXTERN_FUNC(__imp__sub_00313565);
X86_EXTERN_FUNC(__imp__sub_00315326);
X86_EXTERN_FUNC(__imp__sub_0031B2A8);
X86_EXTERN_FUNC(__imp__sub_0031BF51);
X86_EXTERN_FUNC(__imp__sub_0036E6B0);
X86_EXTERN_FUNC(__imp__sub_0036EAB0);

namespace {

using namespace fable_menu;
using kernel::R32;
using kernel::W32;

constexpr uint32_t kQuitGame = 0x55;      // the action of the pause menu's "Are you sure?" (UI_MENU_ENTRY_QUIT_CONFIRM)
constexpr uint32_t kFrontEnd = 0x98B234;  // the title menu's object, null in the game

std::atomic<bool> g_front{false}, g_pause{false};  // the title menu, the pause menu is there (host::MenuShown)
bool g_pages = false;  // the definitions hold our pages
// the choices made last, one per action, to show the values again after a reset; cleared with the title menu's pages
std::map<uint32_t, uint32_t> g_choices;

// the files the game opens (kernel/files.cpp)
bool Patch(const std::string& path, std::vector<uint8_t>& data, bool pause) {
    const char* error = "";
    size_t before = data.size();
    bool ok = AddPages(data, pause, error);
    if (!pause) g_pages = ok;
    if (ok) LOGR("menu: Switch Settings added to %s (%zu to %zu bytes)", path.c_str(), before, data.size());
    else LOGW("menu: %s: %s; the menu stays without Switch Settings", path.c_str(), error);
    return ok;
}
const bool g_registered = [] {
    kernel::PatchFile("\\DATA\\COMPILEDDEFS\\XFRONTEND.BIN",
                      [](const std::string& p, std::vector<uint8_t>& d) { return Patch(p, d, false); });
    kernel::PatchFile("\\DATA\\COMPILEDDEFS\\GAME.BIN",
                      [](const std::string& p, std::vector<uint8_t>& d) { return Patch(p, d, true); });
    return true;
}();

uint32_t This(X86Context& ctx, uint32_t self, uint32_t fn, std::initializer_list<uint32_t> args) {
    uint32_t ecx = ctx.ecx;
    ctx.ecx = self;
    uint32_t r = kernel::CallGuest(ctx, fn, args);
    ctx.ecx = ecx;
    return r;
}

uint32_t Scratch() {
    static const uint32_t at = mem::AllocSystem(256, 16);
    return at;
}

// the title menu's page table at +0x4C: page number to page, made on demand (0x24EA69)
uint32_t PageSlot(X86Context& ctx, uint32_t front, uint32_t page) {
    W32(Scratch(), page);
    return This(ctx, front + 0x4C, 0x24EA69, {Scratch()});
}

void MakePage(X86Context& ctx, uint32_t front, uint32_t page, const char* name) {
    uint32_t handle = Scratch() + 16, text = Scratch() + 32;
    std::memcpy(kernel::HostPtr(text), name, std::strlen(name) + 1);
    This(ctx, handle, 0x24380, {text, 0xFFFFFFFFu});  // the name
    uint32_t manager = kernel::CallGuest(ctx, 0x24F705, {});
    uint32_t made = This(ctx, manager, 0x24E152, {handle, 0});  // the page from its definition
    This(ctx, handle, 0x24370, {});
    W32(PageSlot(ctx, front, page), made);
    // the game does this for its own pages at the end of 0x31B2A8, before ours exist; without it a page draws nothing
    if (made) This(ctx, made, R32(R32(made) + 0xA0), {});
    LOGR("menu: page %s at %08X", name, made);
}

void ShowPage(X86Context& ctx, uint32_t page) {
    uint32_t front = R32(kFrontEnd);
    uint32_t made = front ? R32(PageSlot(ctx, front, page)) : 0;
    if (made) This(ctx, front, 0x318CAC, {made, 0});  // on top of the page shown; B goes back to it
}

void SetChoice(uint32_t widget, uint32_t value) {
    for (uint32_t at : {0x110u, 0x114u, 0x118u}) W32(widget + at, value);
}

// a choice already on screen: the old value's text goes to state 1 (hidden), the new one's to 3, as 0x36E840 does
void ShowChoice(X86Context& ctx, uint32_t widget, uint32_t value) {
    uint32_t first = R32(widget + 0xAC), count = (R32(widget + 0xB0) - first) / 8, old = R32(widget + 0x110);
    if (value == old || value >= count || old >= count) return;
    for (auto [i, state] : {std::pair{old, 1u}, std::pair{value, 3u}}) {
        uint32_t text = R32(first + i * 8);
        This(ctx, text, R32(R32(text) + 0xB4), {state});
    }
    SetChoice(widget, value);
}

void Act(X86Context& ctx, uint32_t action, uint32_t event) {
    switch (action) {
        case kOpenSettings:
        case kOpenPerformance:
        case kOpenDisplay:
        case kOpenControls:
            ShowPage(ctx, action);
            return;
        case kResetPerformance:
            for (uint32_t a = kRenderScale; a <= kGpuBoost; a++) host::MenuReset(a);
            // only the title menu resets with its choices on screen; in the game the ones noted may be gone already
            if (R32(kFrontEnd))
                for (auto& [a, widget] : g_choices) ShowChoice(ctx, widget, host::MenuGet(a));
            host::MenuSave();
            LOGR("menu: performance settings reset");
            return;
        default: break;
    }
    // the value as the game's own handlers read it (0x2501CF)
    uint32_t value = R32(R32(R32(R32(event + 4) + 4) + 8) + 8);
    if (host::MenuGet(action) == value) return;
    host::MenuSet(action, value);
    host::MenuSave();
    LOGR("menu: action %X = %u", action, value);
}

}  // namespace

bool host::MenuShown() { return g_pause || (g_front && R32(kFrontEnd)); }

// 0x315326 (thiscall): the pause menu opens
X86_FUNC(sub_00315326) {
    __imp__sub_00315326(ctx, base);
    g_pause = true;
}

// 0x313565 (thiscall): it closes
X86_FUNC(sub_00313565) {
    g_pause = false;
    __imp__sub_00313565(ctx, base);
}

// 0x24F72E (thiscall, one argument): the menus' actions
X86_FUNC(sub_0024F72E) {
    uint32_t event = R32(R32(ctx.esp + 4));
    uint32_t action = event ? R32(event) : 0;
    if (action == kQuitGame) g_pause = false;  // the loading picture comes before the menu closes
    if (action < kFirst || action > kLast) {
        __imp__sub_0024F72E(ctx, base);
        return;
    }
    Act(ctx, action, event);
    ctx.esp += 8;
}

// 0x31BF51 (thiscall, one argument): the title menu's own actions
X86_FUNC(sub_0031BF51) {
    uint32_t event = R32(R32(ctx.esp + 4));
    uint32_t action = event ? R32(event) : 0;
    if (action < kFirst || action > kLast) {
        __imp__sub_0031BF51(ctx, base);
        return;
    }
    Act(ctx, action, event);
    ctx.esp += 8;
}

// 0x31B2A8 (thiscall): the title menu makes its pages
X86_FUNC(sub_0031B2A8) {
    uint32_t front = ctx.ecx;
    g_choices.clear();
    __imp__sub_0031B2A8(ctx, base);
    g_front = true;
    g_pause = false;
    if (!g_pages) return;
    MakePage(ctx, front, kOpenSettings, kSettingsPage);
    MakePage(ctx, front, kOpenDisplay, kDisplayPage);
    MakePage(ctx, front, kOpenPerformance, kPerformancePage);
    MakePage(ctx, front, kOpenControls, kControlsPage);
}

// 0x36E6B0 (thiscall): a choice takes its value from the option its action (+0x13C) stands for
X86_FUNC(sub_0036E6B0) {
    uint32_t action = R32(ctx.ecx + 0x13C);
    if (action < kFirst || action > kLast) {
        __imp__sub_0036E6B0(ctx, base);
        return;
    }
    g_choices[action] = ctx.ecx;
    SetChoice(ctx.ecx, host::MenuGet(action));
    ctx.esp += 4;
}

// 0x36EAB0 (thiscall on +4, one argument): a choice's keys: 4 accept, 5 back, 14 left, 15 right. In the pause menu's
// lists right and left also mean accept and back, and two lists deep, where only our pages have choices, they reach
// the choice only as 4 and 5: there they are its right and left again.
X86_FUNC(sub_0036EAB0) {
    uint32_t action = R32(ctx.ecx + 0x138), key = R32(ctx.esp + 4);
    if (action >= kFirst && action <= kLast && (key == 4 || key == 5)) {
        int side = input::HeldSideways();
        if (side == (key == 4 ? 1 : -1)) W32(ctx.esp + 4, side > 0 ? 0x15 : 0x14);
    }
    __imp__sub_0036EAB0(ctx, base);
}
#endif
