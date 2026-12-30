// Visibility tests: how many pixels of something pass the depth test.
//
// 0x12F7F0 (ebx test index) is the XDK's GetVisibilityTestResult inlined: it waits until the NV2A has written the
// 16-byte report at [[g_pDevice]+0x7D4+(index>>8)*4]+(index&0xFF)*16 (time, -, pixel count, status != -1).
// The title culls scenery with them and dims the sun's glow: 0x12F600 divides the pixels of a disc at the sun's place
// (0x12ED00 draws it) by those it would have in the open, 0x16C1B0 draws the glow over everything with that strength.
// With every test answered as fully visible the sun shone through the ground and walls.
// The sun's test is counted by the GPU (deko.cpp) and answered with the newest count that has arrived, a frame or two
// old, so that nobody waits for the GPU. The others stay fully visible, as does the sun with a renderer that does not
// count.
#include <array>
#include <atomic>
#include <chrono>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

#ifdef __SWITCH__
#include "host.h"
#endif

using kernel::R32;
using kernel::W32;

X86_EXTERN_FUNC(__imp__sub_0012ED00);
X86_EXTERN_FUNC(__imp__sub_0012F720);
X86_EXTERN_FUNC(__imp__sub_0012F7F0);

namespace {
using Clock = std::chrono::steady_clock;
constexpr uint32_t kDevice = 0x862288;
constexpr uint32_t kTests = 2048;
constexpr uint32_t kAll = 640 * 480;
constexpr uint32_t kUnknown = ~0u;
constexpr auto kStale = std::chrono::milliseconds(250);

thread_local bool t_sun = false;        // in 0x12ED00
std::array<bool, kTests> g_is_sun{};    // the title thread's: by test index
std::array<std::atomic<uint32_t>, 16> g_reports{};  // physical addresses of the sun's last reports
uint32_t g_next = 0;
std::atomic<uint32_t> g_pixels{kUnknown};  // the newest count
Clock::time_point g_last;

uint32_t Report(uint32_t index) {
    uint32_t dev = R32(kDevice);
    uint32_t table = dev && index < kTests ? R32(dev + 0x7D4 + (index >> 8) * 4) : 0;
    return table ? table + (index & 0xFF) * 16 : 0;
}
}  // namespace

#ifdef __SWITCH__
bool host::VisibilityWanted(uint32_t report) {
    for (const auto& r : g_reports)
        if (r.load(std::memory_order_relaxed) == (report & 0xFFFFFF)) return true;
    return false;
}

void host::VisibilityCounted(uint32_t pixels) { g_pixels.store(pixels, std::memory_order_relaxed); }
#endif

// 0x12ED00 (thiscall): draws the discs whose visible part is asked for by 0x12F600
X86_FUNC(sub_0012ED00) {
    t_sun = true;
    __imp__sub_0012ED00(ctx, base);
    t_sun = false;
}

// 0x12F720 (esi the tests, +0x400C the next index): ends a test
X86_FUNC(sub_0012F720) {
    const uint32_t index = R32(ctx.esi + 0x400C);
    const bool sun = t_sun;
    if (sun) {
        // out of view for a while: the old count says nothing about now
        const auto now = Clock::now();
        if (now - g_last > kStale && g_pixels.load(std::memory_order_relaxed) != kUnknown) g_pixels = 0;
        g_last = now;
        // the page of reports is made by the first test in it, that one is not counted
        if (uint32_t r = Report(index)) g_reports[g_next++ % g_reports.size()] = r & 0xFFFFFF;
    }
    __imp__sub_0012F720(ctx, base);
    if (index < kTests) g_is_sun[index] = sun;
}

X86_FUNC(sub_0012F7F0) {
    const uint32_t index = ctx.ebx;
    if (uint32_t r = Report(index); r && R32(r + 0xC) == 0xFFFFFFFFu) {
        uint32_t pixels = g_is_sun[index] ? g_pixels.load(std::memory_order_relaxed) : kAll;
        W32(r + 8, pixels == kUnknown ? kAll : pixels);
        W32(r + 0xC, 0);
    }
    __imp__sub_0012F7F0(ctx, base);
}
