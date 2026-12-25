// The file thread must not wait for room in the model cache for good.
//
// Fable's file thread (0x19B00) serves one queue: before it reads a model it asks the model's object for memory (0x49240),
// and while the model cache is full it asks again every millisecond, with everything of lower priority waiting behind.
// The cache only gets room when frames are drawn. A new game draws none until the music of Oakvale is copied to Z:, and
// that copy waits in the same queue: on a first start the loading picture stayed for good.
// The title has a way out of its own, used where it cannot wait (0x491C3): the model goes to the heap instead. An object
// without a cache (+0x1C) takes it, so one refused for too long is asked once as if it had none. The next ones do not
// wait again while the cache stays full: a queue of a hundred models would take half a minute.
#include <chrono>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

using kernel::R32;
using kernel::W32;

X86_EXTERN_FUNC(__imp__sub_00049240);

X86_FUNC(sub_00049240) {
    using Clock = std::chrono::steady_clock;
    constexpr auto kPatience = std::chrono::milliseconds(250);
    constexpr auto kStillFull = std::chrono::milliseconds(500);
    // only the file thread comes here
    static uint32_t refused = 0;
    static Clock::time_point since, last_to_heap;

    const uint32_t object = ctx.ecx;
    const X86Context before = ctx;
    __imp__sub_00049240(ctx, base);
    if (ctx.eax & 0xFF) {
        refused = 0;
        return;
    }
    const auto now = Clock::now();
    if (refused != object) {
        refused = object;
        since = now;
    }
    const uint32_t cache = R32(object + 0x1C);
    if (!cache || (now - since < kPatience && now - last_to_heap > kStillFull)) return;
    ctx = before;
    W32(object + 0x1C, 0);
    __imp__sub_00049240(ctx, base);
    W32(object + 0x1C, cache);
    if (ctx.eax & 0xFF) {
        refused = 0;
        last_to_heap = now;
        static int count = 0;
        if (++count <= 20 || count % 100 == 0) LOGR("fable: model cache full, model %u loaded to the heap", count);
    }
}
