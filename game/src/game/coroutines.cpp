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
// 0x1FAA0 hung the loading screen. Here each coroutine has a host stack and a guest stack of its own; resume and switch
// hand the turn over between it and the guest thread resuming it. The coroutine acts for that guest thread (kernel
// current thread, fs, SEH head swapped in and out as 0x4B440 does).
// On the Switch the resuming thread itself moves to the coroutine's host stack (SwapStacks). A host thread for each did
// not last: libnx never frees a detached thread, so every finished script kept 8 MB and one of the process's few thread
// slots, until one could not be started and the title waited for it for good, minutes into Oakvale. Elsewhere each
// coroutine still is a host thread.
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <chrono>
#include <thread>
#include <vector>

#ifdef __SWITCH__
#include <cxxabi.h>
#include <malloc.h>
#endif

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

namespace {

constexpr uint32_t kCurrent = 0x990A88;    // the coroutine running, read by 0x4B400 and 0x4B470
constexpr uint32_t kFinishCall = 0x4B470;  // the return address in a fresh frame
constexpr uint32_t kGuestStack = 0x40000;  // the title saves at most 64 KB of a coroutine's stack
#ifdef __SWITCH__
constexpr size_t kHostStack = size_t(2) << 20;
constexpr uint64_t kCanary = 0x4661626C65436F21ull;  // at the end of the host stack, checked at every switch
#else
constexpr size_t kHostStack = size_t(8) << 20;
#endif

struct Kill {};  // unwinds a coroutine's host thread when its object goes away

struct Co {
    uint32_t obj = 0, entry = 0, arg = 0, seh = 0, stack_top = 0;
    std::mutex m;
    std::condition_variable cv;
    bool running = false;  // the coroutine has the turn
    bool done = false, kill = false, exited = false;
    kernel::ThreadRef owner;  // the guest thread resuming it
#ifdef __SWITCH__
    uint8_t* stack = nullptr;          // host stack
    void *sp = nullptr, *back = nullptr;  // where the coroutine and the one resuming it stopped
    Co* outer = nullptr;               // the coroutine that resumed this one
    uint64_t eh[2] = {};               // its C++ exception state (__cxa_eh_globals), else shared with the thread
#endif
    X86Context ctx;
};

thread_local Co* t_co = nullptr;
std::mutex g_lock;
std::unordered_map<uint32_t, std::shared_ptr<Co>> g_cos;
std::atomic<int> g_live{0};
std::atomic<uint32_t> g_made{0};

// the coroutine's guest code, from its first resume to its end
void Guest(Co& co) {
    X86Context& ctx = co.ctx;
    try {
        // the fresh frame's return: entry(argument) returns to 0x4B470
        ctx.esp -= 4;
        kernel::W32(ctx.esp, co.arg);
        kernel::CallGuest(ctx, co.entry, nullptr, 0);
        // 0x4B470: vtable[0] of the coroutine (thiscall), then it is finished
        ctx.ecx = co.obj;
        kernel::CallGuest(ctx, kernel::R32(kernel::R32(co.obj)), nullptr, 0);
    } catch (const Kill&) {
    } catch (const X86Resume& r) {
        LOGW("coroutines: %08X left by an unwind to esp %08X", co.obj, r.esp);
    }
}

#ifdef __SWITCH__
// saves the registers a call keeps on this stack, notes where, and goes on from another stack saved the same way
extern "C" void FableSwapStacks(void** from, void* to);
__asm__(R"(
    .section .text.FableSwapStacks, "ax", %progbits
    .global FableSwapStacks
    .type FableSwapStacks, %function
    .align 4
FableSwapStacks:
    sub sp, sp, #160
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mov x9, sp
    str x9, [x0]
    mov sp, x1
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    add sp, sp, #160
    ret
    .size FableSwapStacks, .-FableSwapStacks
    .section .text.FableCoStart, "ax", %progbits
    .global FableCoStart
    .type FableCoStart, %function
    .align 4
FableCoStart:
    mov x0, x19
    mov x29, xzr
    bl FableCoMain
    brk #0
    .size FableCoStart, .-FableCoStart
    .text
)");
extern "C" void FableCoStart();

std::mutex g_stacks_lock;
std::vector<uint8_t*> g_stacks;  // free host stacks

uint8_t* TakeStack() {
    {
        std::lock_guard<std::mutex> lock(g_stacks_lock);
        if (!g_stacks.empty()) {
            uint8_t* s = g_stacks.back();
            g_stacks.pop_back();
            return s;
        }
    }
    static std::atomic<int> count{0};
    auto* s = static_cast<uint8_t*>(memalign(0x1000, kHostStack));
    int n = ++count;
    if (!s) LOGE("coroutines: no memory for host stack %d", n);
    else if (n % 16 == 0) LOGR("coroutines: %d host stacks (%d live)", n, g_live.load());
    if (!s) std::abort();
    *reinterpret_cast<uint64_t*>(s) = kCanary;
    return s;
}

// back to where the coroutine was resumed
void Leave(Co& co) { FableSwapStacks(&co.sp, co.back); }

extern "C" __attribute__((used, noreturn)) void FableCoMain(Co* co) {
    if (!co->kill) Guest(*co);
    co->done = co->exited = true;
    Leave(*co);
    __builtin_trap();
}

// the calling thread goes on as the coroutine until that hands the turn back
void Turn(Co& co) {
    auto* eh = reinterpret_cast<uint64_t*>(abi::__cxa_get_globals());
    uint64_t mine[2] = {eh[0], eh[1]};
    eh[0] = co.eh[0];
    eh[1] = co.eh[1];
    co.outer = t_co;
    t_co = &co;
    co.running = true;
    FableSwapStacks(&co.back, co.sp);
    co.running = false;
    t_co = co.outer;
    co.eh[0] = eh[0];
    co.eh[1] = eh[1];
    eh[0] = mine[0];
    eh[1] = mine[1];
    if (*reinterpret_cast<uint64_t*>(co.stack) != kCanary) {
        LOGE("coroutines: %08X ran out of its host stack", co.obj);
        std::abort();
    }
    if (co.exited) {
        mem::FreeStack(co.stack_top);
        g_live--;
        std::lock_guard<std::mutex> lock(g_stacks_lock);
        g_stacks.push_back(co.stack);
        co.stack = nullptr;
    }
}

void KillCo(const std::shared_ptr<Co>& co) {
    if (co->exited) return;
    co->kill = true;
    if (!co->running) Turn(*co);  // it unwinds; one that is running does so at its next switch
}

void Start(const std::shared_ptr<Co>& co) {
    co->stack = TakeStack();
    auto* frame = reinterpret_cast<uint64_t*>(co->stack + kHostStack - 160);
    std::memset(frame, 0, 160);
    frame[0] = reinterpret_cast<uint64_t>(co.get());         // x19
    frame[11] = reinterpret_cast<uint64_t>(&FableCoStart);   // x30
    co->sp = frame;
}

// the coroutine hands the turn back; returns when it is resumed
void HandBack(Co& co) {
    if (co.kill) throw Kill{};
    Leave(co);
    if (co.kill) throw Kill{};
}
#else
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
    Guest(*co);
    kernel::SetCurrent(nullptr);
    t_co = nullptr;
    mem::FreeStack(co->stack_top);
    g_live--;
    Finish(*co);
}

void Turn(Co& co) {
    std::unique_lock<std::mutex> lock(co.m);
    co.running = true;
    co.cv.notify_all();
    co.cv.wait(lock, [&] { return !co.running; });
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

void Start(const std::shared_ptr<Co>& co) {
    kernel::SpawnHostThread("coroutine", kHostStack, [co] { Body(co); });
}

void HandBack(Co& co) {
    std::unique_lock<std::mutex> lock(co.m);
    co.running = false;
    co.cv.notify_all();
    co.cv.wait(lock, [&] { return co.running || co.kill; });
    if (co.kill) throw Kill{};
}
#endif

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
    Turn(co);
    if (self) self->ctx = was;
    co.seh = kernel::R32(ctx.fs_base);
    kernel::W32(ctx.fs_base, seh);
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
    Start(co);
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
    HandBack(*co);
#ifndef __SWITCH__
    kernel::SetCurrent(co->owner);
#endif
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
