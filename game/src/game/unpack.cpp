// The game unpacks its data (zlib's inflate, 0x5971D0) on a thread of its own, also while a movie plays. Threads switch
// at calls through pointers (kernel::gil::Preempt) and inflate makes none: the title and the sound's mixer waited for up
// to 87 ms. Its inner loop, inflate_fast, is called over and over for a few hundred bytes: a good place to let them in.
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

X86_EXTERN_FUNC(__imp__sub_0059A4F0);

X86_FUNC(sub_0059A4F0) {
    kernel::gil::Preempt();
    __imp__sub_0059A4F0(ctx, base);
}
