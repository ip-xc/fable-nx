// Fable: The Lost Chapters hooks for default.xbe. A strong definition replaces the recompiled function at that address,
// for example:
//
// #include "xdk/hle.h"
//
// X86_EXTERN_FUNC(__imp__sub_00012345);
// X86_FUNC(sub_00012345) {
//     __imp__sub_00012345(ctx, base);  // the original
// }
//
// [[hook]] entries in config/game.toml call the functions below (void name(X86Context&, uint8_t*)).
#include <cstdint>

#include "core/log.h"
#include "cpu/x86_context.h"

// [[hook]] before 00013326: xboot.ini's UseDemandPaging (byte 0x998CEC, read at 0x13257) turns on Fable's own virtual
// memory, which writes x86 page directory and page table entries through 0xF0000000 | cr3 (0xE09B0..0xE0E32). The
// recompiled code runs in one flat guest space with no page tables, so the flag is cleared before the boot code tests
// it: the paging init (0x1ECEB0, 0xAB270) does not run and the game allocates as without demand paging.
void FableDisableDemandPaging(X86Context&, uint8_t* base) {
    if (base[0x998CEC]) LOGR("fable: xboot.ini UseDemandPaging ignored (flat guest memory)");
    base[0x998CEC] = 0;
}

// [[hook]] after 0085871C (or ecx, 0xF0000000) and 008587AC (or eax, 0xF0000000) in the D3D lock functions: the title
// asked for the write combined view of a surface (lock flag 0x40). On the Switch that view at 0xF0000000 is not mapped
// (Horizon maps physical memory once), so the pointer is folded onto the same memory at 0x80000000. LTCG hides
// Lock2DSurface; these are the only two such instructions in the XBE's D3D code (the three in .text belong to the
// demand paging above).
void FableFoldWriteCombinedEcx(X86Context& ctx, uint8_t*) {
#ifdef __SWITCH__
    if (ctx.ecx >= 0xF0000000u) ctx.ecx -= 0x70000000u;
#else
    (void)ctx;
#endif
}

void FableFoldWriteCombinedEax(X86Context& ctx, uint8_t*) {
#ifdef __SWITCH__
    if (ctx.eax >= 0xF0000000u) ctx.eax -= 0x70000000u;
#else
    (void)ctx;
#endif
}
