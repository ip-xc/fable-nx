// A title that restarts itself. On the Xbox, Fable loads a save from inside a game by launching its own image again: it
// leaves what to load in the launch data page (kernel/boot.cpp keeps it in launch.bin) and reboots into default.xbe. A
// homebrew program cannot start a process, but the loader that started it (hbmenu, sphaira) runs another NRO in the
// same process when it is asked to. That only works when nothing of this run is left behind: a thread still running
// would jump into code that is gone, and the heap, which the next run gets as it is, must be plain memory again.
//
// The threads are the hard part, there is no call that ends another thread. They all end up waiting in one of three
// system calls sooner or later, so those are wrapped (--wrap, CMakeLists.txt) and a thread that comes out of one ends
// there once a restart is wanted. A wait without a time limit or with a long one is cut into pieces for that.
#include <switch.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "core/log.h"
#include "gpu/backend.h"
#include "host.h"
#include "kernel/memory.h"

extern "C" char _start;  // the NRO's first byte

namespace audio {
void StopOutput();
void CloseOutput();  // audio.cpp
}
namespace gpu {
void CloseRendering();  // deko.cpp
}

namespace {

constexpr u64 kPiece = 500'000'000;  // ns
constexpr Result kTimedOut = 0xEA01;
constexpr int kMaxThreads = 256;

Mutex g_lock;
Thread* g_threads[kMaxThreads];
int g_count = 0;
bool g_missed = false;  // more threads than the list holds: no restart then

volatile bool g_wanted = false, g_quit = false;
void* g_main = nullptr;  // the main thread's thread local region: that thread stays
std::string g_self;

void EndIfQuitting() {
    if (g_quit && armGetTls() != g_main) svcExitThread();
}

}  // namespace

extern "C" {

Result __real_threadCreate(Thread* t, ThreadFunc entry, void* arg, void* stack_mem, size_t stack_sz, int prio, int cpuid);
Result __wrap_threadCreate(Thread* t, ThreadFunc entry, void* arg, void* stack_mem, size_t stack_sz, int prio, int cpuid) {
    Result rc = __real_threadCreate(t, entry, arg, stack_mem, stack_sz, prio, cpuid);
    if (R_FAILED(rc)) return rc;
    mutexLock(&g_lock);
    if (g_count < kMaxThreads) g_threads[g_count++] = t;
    else g_missed = true;
    mutexUnlock(&g_lock);
    return rc;
}

Result __real_threadClose(Thread* t);
Result __wrap_threadClose(Thread* t) {
    mutexLock(&g_lock);
    for (int i = 0; i < g_count; i++)
        if (g_threads[i] == t) {
            g_threads[i] = g_threads[--g_count];
            break;
        }
    mutexUnlock(&g_lock);
    return __real_threadClose(t);
}

void __real_svcSleepThread(s64 ns);
void __wrap_svcSleepThread(s64 ns) {
    __real_svcSleepThread(ns);  // 0 and below: yields
    EndIfQuitting();
}

// libnx's condition variables: key is the Mutex, which the kernel hands back unless the time ran out
Result __real_svcWaitProcessWideKeyAtomic(u32* key, u32* tag, u32 self, u64 timeout);
Result __wrap_svcWaitProcessWideKeyAtomic(u32* key, u32* tag, u32 self, u64 timeout) {
    const bool cut = timeout > 2 * kPiece && armGetTls() != g_main;  // endless ones too
    Result rc = __real_svcWaitProcessWideKeyAtomic(key, tag, self, cut ? kPiece : timeout);
    if (g_quit && armGetTls() != g_main) {
        if (rc != kTimedOut) mutexUnlock(reinterpret_cast<Mutex*>(key));
        svcExitThread();
    }
    if (cut && rc == kTimedOut) {  // a wake-up without a reason, which every waiter must expect
        mutexLock(reinterpret_cast<Mutex*>(key));
        rc = 0;
    }
    return rc;
}

Result __real_svcWaitSynchronization(s32* index, const Handle* handles, s32 count, u64 timeout);
Result __wrap_svcWaitSynchronization(s32* index, const Handle* handles, s32 count, u64 timeout) {
    if (armGetTls() == g_main) return __real_svcWaitSynchronization(index, handles, count, timeout);
    Result rc;
    do {
        rc = __real_svcWaitSynchronization(index, handles, count, timeout == UINT64_MAX ? kPiece : timeout);
        EndIfQuitting();
    } while (timeout == UINT64_MAX && rc == kTimedOut);
    return rc;
}

// kernel::Relaunch, on the guest thread that asked: the main loop does the rest and this thread ends in its sleep
bool port_can_relaunch() { return !g_self.empty() && envHasNextLoad() && !g_missed; }
void port_relaunch() {
    g_wanted = true;
    for (;;) svcSleepThread(10'000'000);
}

}  // extern "C"

namespace {

// waits for the threads to end; those that did not are stopped where they are and stay until the process ends
int EndThreads() {
    g_quit = true;
    const u64 until = armGetSystemTick() + armNsToTicks(4'000'000'000ull);
    int left = 0;
    for (int i = 0; i < g_count; i++) {
        const u64 now = armGetSystemTick();
        s32 index;
        const Handle h = g_threads[i]->handle;
        if (R_FAILED(__real_svcWaitSynchronization(&index, &h, 1, now < until ? armTicksToNs(until - now) : 0))) {
            left++;
            const Result rc = svcSetThreadActivity(h, ThreadActivity_Paused);
            LOGR("restart: thread %d of %d did not end, stopped (0x%X)", i, g_count, rc);
            // where it is, as offsets into the NRO: the call and its callers
            ThreadContext c;
            if (R_FAILED(svcGetThreadContext3(&c, h))) continue;
            const u64 base = u64(&_start), low = u64(g_threads[i]->stack_mirror), high = low + g_threads[i]->stack_sz;
            std::string at = "restart: it is at";
            char hex[24];
            auto add = [&](u64 a) { std::snprintf(hex, sizeof(hex), " %llX", (unsigned long long)(a - base)); at += hex; };
            add(c.pc.x);
            add(c.lr);
            for (u64 fp = c.fp, k = 0; k < 14 && fp >= low && fp + 16 <= high && !(fp & 7); k++) {
                add(reinterpret_cast<const u64*>(fp)[1]);
                fp = reinterpret_cast<const u64*>(fp)[0];
            }
            LOGR("%s", at.c_str());
        }
    }
    return left;
}

// the pages lent to the stacks' second views
void FreeStacks() {
    for (int i = 0; i < g_count; i++) {
        Thread* t = g_threads[i];
        if (t->stack_mirror && t->stack_mem) {
            // what libnx mapped is stack_sz with the thread's own data on top, in whole pages: as the kernel has it
            MemoryInfo info;
            u32 page;
            const u64 at = u64(t->stack_mirror);
            Result rc = svcQueryMemory(&info, &page, at);
            if (R_SUCCEEDED(rc)) rc = svcUnmapMemory(t->stack_mirror, t->stack_mem, info.addr + info.size - at);
            if (R_FAILED(rc)) LOGR("restart: stack %d stays mapped (0x%X)", i, rc);
        }
        svcCloseHandle(t->handle);
    }
}

// Every page of the heap back to plain cached memory. What is still lent to something is only counted: the next run
// could not use it
void CleanHeap() {
    u64 lent = 0, uncached = 0;
    const u64 start = u64(envGetHeapOverrideAddr()), end = start + envGetHeapOverrideSize();
    for (u64 at = start; envHasHeapOverride() && at < end;) {
        MemoryInfo info;
        u32 page;
        if (R_FAILED(svcQueryMemory(&info, &page, at)) || !info.size) break;
        const u64 stop = info.addr + info.size < end ? info.addr + info.size : end;
        if (info.attr & MemAttr_IsUncached && R_SUCCEEDED(svcSetMemoryAttribute(reinterpret_cast<void*>(at), stop - at, 8, 0)))
            uncached += stop - at;
        if (info.attr & (MemAttr_IsBorrowed | MemAttr_IsIpcMapped | MemAttr_IsDeviceMapped) || info.perm != Perm_Rw) {
            lent += stop - at;
            LOGR("restart: heap %llX+%llX has attributes %X, permissions %X", (unsigned long long)(at - start),
                 (unsigned long long)(stop - at), info.attr, info.perm);
        }
        at = stop;
    }
    LOGR("restart: heap: %llu KB cached again, %llu KB still lent", (unsigned long long)(uncached >> 10),
         (unsigned long long)(lent >> 10));
}

}  // namespace

namespace host {

void SetSelf(const char* path) {
    g_main = armGetTls();
    if (path) g_self = path;
}

bool RelaunchWanted() { return g_wanted; }

void RelaunchNow() {
    LOGR("restart: %s again, for the save the title wants to load", g_self.c_str());
    audio::StopOutput();
    gpu::StopRendering();
    __real_svcSleepThread(100'000'000);  // a picture on its way finishes
    const int left = EndThreads();
    LOGR("restart: %d threads ended, %d stopped", g_count - left, left);
    gpu::CloseRendering();
    audio::CloseOutput();
    OverlaysExit();
    FreeStacks();
    mem::Unback();
    CleanHeap();
    const Result rc = envSetNextLoad(g_self.c_str(), ("\"" + g_self + "\"").c_str());
    if (R_FAILED(rc)) LOGR("restart: the loader does not take the next program (0x%X)", rc);
    logx::Close();
    std::fclose(stderr);
    appletUnlockExit();
    std::_Exit(0);  // libnx closes the services and goes back to the loader
}

}  // namespace host
