// Entering a region, the picture stood for up to 1.3 s, and the loading picture 2.5 s longer than needed.
//
// Before the title shows a new view it puts the view together over and over in one frame (0x1272D0) until every texture
// has the detail it wants (0x140CA0 returns 0) or a time limit has passed. When there is no room for a texture, 0x824A0
// loads a coarser one instead, and no room is made while no frame is drawn. The title then waits for something that
// nobody is loading: it accepts one level less after a quarter of the limit and two after half of it.
// Once nothing is on its way any more and nothing has changed for a moment, the view is taken as it is: the wait would
// have ended with the same textures. Measured on the console: 2502 -> 732 ms, 1252 -> 730 ms, 626 -> 274 ms.
#include <chrono>
#include <map>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

using kernel::R32;

namespace {
using Clock = std::chrono::steady_clock;
constexpr auto kSettled = std::chrono::milliseconds(100);

struct View {
    uint64_t state = 0;
    Clock::time_point since;
};
// the title thread's own: others may use the same functions meanwhile
thread_local bool t_waiting = false;
thread_local bool t_loading = false;  // in this pass: something is still on its way
thread_local unsigned t_coarse = 0;   // in this pass: textures coarser than wanted
thread_local uint64_t t_state = 0;
thread_local unsigned t_asked = 0, t_settled = 0;
}  // namespace

// the level of detail that is good enough for a texture (edx: its entry, ecx: the level wanted)
X86_EXTERN_FUNC(__imp__sub_001CDC30);
X86_FUNC(sub_001CDC30) {
    const uint32_t entry = ctx.edx;
    __imp__sub_001CDC30(ctx, base);
    if (!t_waiting) return;
    const uint32_t texture = R32(entry + 8);
    if (!texture || !R32(texture + 0x1C)) {  // nothing to draw with yet
        t_loading = true;
        return;
    }
    const uint32_t level = uint32_t(int32_t(int8_t(R32(texture + 0x38) & 0xFF)));
    if (level <= ctx.eax) return;
    if (R32(texture + 0x30)) t_loading = true;  // a finer one is being read
    t_coarse++;
    t_state = (t_state ^ texture ^ (uint64_t(level) << 32)) * 0x100000001B3ull;
}

// a model that is not there yet
X86_EXTERN_FUNC(__imp__sub_00088330);
X86_FUNC(sub_00088330) {
    __imp__sub_00088330(ctx, base);
    if (t_waiting && !(ctx.eax & 0xFF)) t_loading = true;
}

namespace {
thread_local std::map<uint32_t, View> t_views;
}

X86_EXTERN_FUNC(__imp__sub_00140CA0);
X86_FUNC(sub_00140CA0) {
    if (!t_waiting) return __imp__sub_00140CA0(ctx, base);
    const uint32_t object = ctx.ecx;
    t_loading = false;
    t_coarse = 0;
    t_state = 0;
    __imp__sub_00140CA0(ctx, base);
    t_asked++;
    if (!(ctx.eax & 0xFF)) return;
    const auto now = Clock::now();
    View& view = t_views[object];
    if (t_loading || !t_coarse || view.state != t_state || view.since == Clock::time_point()) {
        view.state = t_state;
        view.since = now;
        return;
    }
    if (now - view.since < kSettled) return;
    ctx.eax &= ~0xFFu;
    t_settled = t_coarse;
}

X86_EXTERN_FUNC(__imp__sub_001272D0);
X86_FUNC(sub_001272D0) {
    const auto start = Clock::now();
    t_views.clear();
    t_asked = t_settled = 0;
    t_waiting = true;
    __imp__sub_001272D0(ctx, base);
    t_waiting = false;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    if (ms >= 100) LOGR("fable: waited %d ms for a new view (asked %u times, %u textures without room for their detail)", int(ms), t_asked, t_settled);
}
