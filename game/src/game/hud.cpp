// The picture over the whole screen that a quest can show (HUD +0x228, drawn at 0x31EE43) starts with a random number.
//
// The object is 0x2C bytes, but its constructor (0x32D3C1, called at 0x2116E4) leaves the last field, the number of the
// texture at +0x28, as the heap had it; only a quest sets it (0x2ABA44). Zero means no picture. With anything else the
// first frame of the HUD, right after the opening of a new game or a loaded save, draws a texture that does not exist:
// a null texture goes through 0x82130 and the texture cache reads a wild address (0x4A3A5).
// The other object made by this constructor (0x2115E0) is smaller and has no such field, so the caller is checked.
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

using kernel::R32;
using kernel::W32;

X86_EXTERN_FUNC(__imp__sub_0032D3C1);

X86_FUNC(sub_0032D3C1) {
    const uint32_t object = ctx.ecx;
    const bool screen_picture = R32(ctx.esp) == 0x002116E9;
    __imp__sub_0032D3C1(ctx, base);
    if (!screen_picture) return;
    if (const uint32_t left_over = R32(object + 0x28)) LOGR("fable: HUD picture number %08X left over in the heap, cleared", left_over);
    W32(object + 0x28, 0);
}
