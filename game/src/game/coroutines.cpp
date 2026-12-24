// Fable's script coroutines on host threads.
//
// The title runs its scripts (quests, the loading screen's sequence) as stack copying coroutines:
//   0x4B530  makes one: an object of 0x14 bytes (vtable 0x903E14, +4 finished flag, +8/+0xC a vector of saved stack)
//            whose vector starts as a frame of 8 dwords: SEH head, edi, esi, ebp, ebx, entry, 0x4B470, argument
//   0x4B490  resumes the one in ebx: copies the saved stack below [0x9A0FAC], switches to it (0x4B440), and when it
//            switches back saves what it left of that stack into the vector; returns al = !finished
//   0x4B440  the switch itself: pushes the registers and the SEH head, swaps esp with [0x990A8C], pops the other side's
//   0x4B470  where the entry returns to: calls vtable[0] (finished) and switches back for good
// A recompiled function returns through the host stack, so swapping the guest esp cannot move the host's: 0x4B440
// returned straight to 0x4B490 on the wrong guest stack, the size it saved came out near 3 GB and the vector fill at
// 0x1FAA0 hung the loading screen. Here each coroutine runs on a host thread of its own with a guest stack of its own;
// resume and switch hand the turn over between it and the guest thread resuming it, which waits meanwhile. The
// coroutine acts for that guest thread (kernel current thread, fs, SEH head swapped in and out as 0x4B440 does).
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <chrono>
#include <thread>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

namespace {

constexpr uint32_t kCurrent = 0x990A88;    // the coroutine running, read by 0x4B400 and 0x4B470
constexpr uint32_t kFinishCall = 0x4B470;  // the return address in a fresh frame
constexpr uint32_t kGuestStack = 0x40000;  // the title saves at most 64 KB of a coroutine's stack
constexpr size_t kHostStack = size_t(8) << 20;

struct Kill {};  // unwinds a coroutine's host thread when its object goes away

struct Co {
    uint32_t obj = 0, entry = 0, arg = 0, seh = 0, stack_top = 0;
    std::mutex m;
    std::condition_variable cv;
    bool running = false;  // the coroutine has the turn
    bool done = false, kill = false, exited = false;
    kernel::ThreadRef owner;  // the guest thread resuming it
    X86Context ctx;
};

thread_local Co* t_co = nullptr;
std::mutex g_lock;
std::unordered_map<uint32_t, std::shared_ptr<Co>> g_cos;
std::atomic<int> g_live{0};
std::atomic<uint32_t> g_made{0};

void Finish(Co& co) {
    std::lock_guard<std::mutex> lock(co.m);
    co.done = co.exited = true;
    co.running = false;
    co.cv.notify_all();
}

void Body(std::shared_ptr<Co> co) {
    {
        std::unique_lock<std::mutex> lock(co->m);
        co->cv.wait(lock, [&] { return co->running || co->kill; });
        if (co->kill) {
            lock.unlock();
            mem::FreeStack(co->stack_top);
            g_live--;
            Finish(*co);
            return;
        }
    }
    t_co = co.get();
    kernel::SetCurrent(co->owner);
    X86Context& ctx = co->ctx;
    try {
        // the fresh frame's return: entry(argument) returns to 0x4B470
        ctx.esp -= 4;
        kernel::W32(ctx.esp, co->arg);
        kernel::CallGuest(ctx, co->entry, nullptr, 0);
        // 0x4B470: vtable[0] of the coroutine (thiscall), then it is finished
        ctx.ecx = co->obj;
        kernel::CallGuest(ctx, kernel::R32(kernel::R32(co->obj)), nullptr, 0);
    } catch (const Kill&) {
    } catch (const X86Resume& r) {
        LOGW("coroutines: %08X left by an unwind to esp %08X", co->obj, r.esp);
    }
    kernel::SetCurrent(nullptr);
    t_co = nullptr;
    mem::FreeStack(co->stack_top);
    g_live--;
    Finish(*co);
}

// hands the turn to the coroutine and waits for it to hand it back
void Run(X86Context& ctx, Co& co) {
    kernel::W32(kCurrent, co.obj);
    kernel::Thread* self = kernel::Current();
    co.owner = kernel::CurrentRef();
    co.ctx.fs_base = ctx.fs_base;
    uint32_t seh = kernel::R32(ctx.fs_base);
    kernel::W32(ctx.fs_base, co.seh);
    X86Context* was = self ? self->ctx : nullptr;
    if (self) self->ctx = &co.ctx;  // the watchdog shows the coroutine
    {
        std::unique_lock<std::mutex> lock(co.m);
        co.running = true;
        co.cv.notify_all();
        co.cv.wait(lock, [&] { return !co.running; });
    }
    if (self) self->ctx = was;
    co.seh = kernel::R32(ctx.fs_base);
    kernel::W32(ctx.fs_base, seh);
}

void KillCo(const std::shared_ptr<Co>& co) {
    if (t_co == co.get()) {  // it ends itself: unwinds at its next switch
        co->kill = true;
        return;
    }
    std::unique_lock<std::mutex> lock(co->m);
    if (co->exited) return;
    co->kill = true;
    co->cv.notify_all();
    co->cv.wait(lock, [&] { return co->exited; });
}

std::shared_ptr<Co> Make(X86Context& ctx, uint32_t obj, uint32_t first) {
    auto co = std::make_shared<Co>();
    co->obj = obj;
    co->seh = kernel::R32(first);
    co->entry = kernel::R32(first + 0x14);
    co->arg = kernel::R32(first + 0x1C);
    co->stack_top = mem::AllocStack(kGuestStack);
    std::memset(&co->ctx, 0, sizeof(co->ctx));
    co->ctx.esp = co->stack_top - 16;
    co->ctx.fcw = ctx.fcw;
    co->ctx.mxcsr = ctx.mxcsr;
    co->ctx.fs_base = ctx.fs_base;
    kernel::W32(first + 0x18, 0);  // started: the vector no longer holds a fresh frame
    uint32_t n = ++g_made;
    int live = ++g_live;
    if (n <= 16 || !(n % 100))
        LOGR("coroutines: %08X made (#%u, %d live), entry %08X (%08X)", obj, n, live, co->entry, co->arg);
    kernel::SpawnHostThread("coroutine", kHostStack, [co] { Body(co); });
    return co;
}

}  // namespace

// 0x4B490: resume the coroutine in ebx; al = not finished. Keeps ebx, esi, edi, ecx as the original.
X86_FUNC(sub_0004B490) {
    (void)base;
    uint32_t obj = ctx.ebx;
    uint32_t first = kernel::R32(obj + 8), last = kernel::R32(obj + 0xC);
    bool fresh = last - first == 0x20 && kernel::R32(first + 0x18) == kFinishCall;
    std::shared_ptr<Co> co, stale;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = g_cos.find(obj);
        if (it != g_cos.end()) co = it->second;
        if (fresh) {
            stale = co;
            co = nullptr;
        }
    }
    if (stale) KillCo(stale);  // an object at the address of one gone without its destructor
    if (fresh) {
        co = Make(ctx, obj, first);
        std::lock_guard<std::mutex> lock(g_lock);
        g_cos[obj] = co;
    }
    if (co && !co->done) Run(ctx, *co);
    else if (!co) {
        static int warned = 0;
        if (warned++ < 8) LOGW("coroutines: resume of unknown %08X (vector %08X..%08X)", obj, first, last);
    }
    ctx.edx = 0;
    ctx.eax = kernel::G<uint8_t>(obj + 4) ? 0 : 1;
    ctx.esp += 4;
}

// 0x4B440: a coroutine hands the turn back to the thread that resumed it
X86_FUNC(sub_0004B440) {
    (void)base;
    Co* co = t_co;
    if (!co) {
        static int warned = 0;
        if (warned++ < 8) LOGW("coroutines: switch outside a coroutine (esp %08X)", ctx.esp);
        ctx.esp += 4;
        return;
    }
    {
        std::unique_lock<std::mutex> lock(co->m);
        co->running = false;
        co->cv.notify_all();
        co->cv.wait(lock, [&] { return co->running || co->kill; });
        if (co->kill) throw Kill{};
    }
    kernel::SetCurrent(co->owner);
    ctx.esp += 4;
}

// 0x4B5E0: the coroutine's destructor (thiscall, flags); a suspended coroutine's thread ends first
X86_EXTERN_FUNC(__imp__sub_0004B5E0);
X86_FUNC(sub_0004B5E0) {
    std::shared_ptr<Co> co;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = g_cos.find(ctx.ecx);
        if (it != g_cos.end()) {
            co = it->second;
            g_cos.erase(it);
        }
    }
    if (co) KillCo(co);
    __imp__sub_0004B5E0(ctx, base);
}

// 0x8502C0 (eax slot, edx vertex shader handle) copies the program from the retail object (+0x114) into the push
// buffer as a slot upload. The HLE vertex shader objects hold no program there: the renderer is told which program
// sits at the slot, SelectVertexShader(declaration handle, slot) binds it from there.
X86_FUNC(sub_008502C0) {
    (void)base;
    d3d::NoteProgramLoad(ctx.eax, ctx.edx);
    ctx.esp += 4;
}

// 0x12F7F0 (ebx test index) is the XDK's GetVisibilityTestResult inlined: it waits until the NV2A has written the
// 16-byte report at [[g_pDevice]+0x7D4+(index>>8)*4]+(index&0xFF)*16 (time, -, pixel count, status != -1). The HLE
// renderer runs no occlusion queries, so a pending report is completed here as fully visible.
X86_EXTERN_FUNC(__imp__sub_0012F7F0);
X86_FUNC(sub_0012F7F0) {
    uint32_t dev = kernel::R32(0x862288);
    uint32_t table = dev ? kernel::R32(dev + 0x7D4 + (ctx.ebx >> 8) * 4) : 0;
    if (table) {
        uint32_t r = table + (ctx.ebx & 0xFF) * 16;
        if (kernel::R32(r + 0xC) == 0xFFFFFFFFu) {
            kernel::W32(r + 8, 640 * 480);  // pixels drawn
            kernel::W32(r + 0xC, 0);
            static int logged = 0;
            if (logged++ < 4) LOGR("fable: visibility test %X answered as visible (report %08X)", ctx.ebx, r);
        }
    }
    __imp__sub_0012F7F0(ctx, base);
}
