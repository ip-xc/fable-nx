// The game's clock at any frame rate.
//
// Fable works out when the frame it is about to make will be seen (0x1F36C0): the time the GPU finished a frame, plus the
// frames handed over since then, each lasting the presentation interval (1/30 s). It takes the later of that and now.
// The finished frames are counted by a callback (0x5F4F0) it puts into the push buffer after every swap (0x5F3B0,
// D3DDevice_InsertCallback). Without the call the count stays 0 and the result is "all frames so far, 1/30 s each":
// behind the clock, and so without effect, up to 30 fps, but ahead of it above, where the game then ran too fast.
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

using kernel::R32;
using kernel::W32;

// D3DDevice_InsertCallback (stdcall: type, callback, context). Swap has just waited for the frame before the last one
// (WaitFrame in xdk/d3d8.cpp): that one's callback is due now, the new one's at the next swap.
X86_FUNC(sub_00855700) {
    static uint32_t callback = 0, context = 0;
    const uint32_t esp = ctx.esp, next = R32(esp + 8), next_context = R32(esp + 12);
    if (callback) {
        W32(esp - 4, context);
        W32(esp - 8, R32(esp));  // a return address, for the look of the stack
        ctx.esp = esp - 8;
        x86_icall(ctx, base, callback);  // cdecl
    }
    callback = next;
    context = next_context;
    ctx.esp = esp + 16;
}
