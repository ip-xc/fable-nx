#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>

#include "kernel/kernel.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace kernel {

namespace {

thread_local ThreadRef t_current;
std::mutex g_threads_lock;
std::vector<ThreadRef> g_threads;
std::atomic<uint32_t> g_next_id{0x10};

// guest structures per thread
constexpr uint32_t kKpcrSize = 0x400;
constexpr uint32_t kEthreadSize = 0x200;

void SetupGuestBlocks(Thread& t, uint32_t stack_size, uint32_t tls_size) {
    stack_size = std::max<uint32_t>(stack_size, 0x10000);
    tls_size = (tls_size + 3) & ~3u;
    t.stack_top = mem::AllocStack(stack_size + tls_size + 0x1000);
    t.stack_size = stack_size;
    t.kpcr = mem::AllocSystem(kKpcrSize, 64);
    t.ethread = mem::AllocSystem(kEthreadSize, 64);
    // TLS sits at the top of the stack: StackBase + tls_index * 4 must equal TlsData
    t.tls = t.stack_top - tls_size;
    uint32_t k = t.kpcr;
    W32(k + 0x00, 0xFFFFFFFF);                  // NtTib.ExceptionList
    W32(k + 0x04, t.stack_top);                 // NtTib.StackBase
    W32(k + 0x08, t.stack_top - stack_size);    // NtTib.StackLimit
    W32(k + 0x18, k);                           // NtTib.Self
    W32(k + 0x1C, k);                           // SelfPcr
    W32(k + 0x20, k + 0x28);                    // Prcb
    G<uint8_t>(k + 0x24) = 0;                   // Irql
    W32(k + 0x28, t.ethread);                   // PrcbData.CurrentThread
    uint32_t e = t.ethread;
    G<uint8_t>(e + 0) = 6;                      // dispatcher type ThreadObject
    G<uint8_t>(e + 2) = uint8_t(kEthreadSize / 4);  // Header.Size in dwords
    W32(e + 0x1C, t.stack_top);                 // KTHREAD.StackBase
    W32(e + 0x20, t.stack_top - stack_size);    // KTHREAD.StackLimit
    W32(e + 0x28, t.tls);                       // KTHREAD.TlsData
    W32(e + 0x12C, t.id);                       // ETHREAD.UniqueThread
}

void InitContext(Thread& t, X86Context& ctx) {
    std::memset(&ctx, 0, sizeof(ctx));
    ctx.esp = (t.tls & ~15u) - 16;
    ctx.fs_base = t.kpcr;
    ctx.fcw = 0x27F;  // x87 53 bit precision, exceptions masked
    ctx.mxcsr = 0x1F80;  // SSE exceptions masked, round to nearest
    ctx.thread_handle = 0;
    t.ctx = &ctx;
}

void Register(const ThreadRef& t) {
    std::lock_guard<std::mutex> lock(g_threads_lock);
    g_threads.push_back(t);
}

void Unregister(Thread* t) {
    std::lock_guard<std::mutex> lock(g_threads_lock);
    g_threads.erase(std::remove_if(g_threads.begin(), g_threads.end(), [t](const ThreadRef& r) { return r.get() == t; }),
                    g_threads.end());
}

void MarkExited(Thread& t, uint32_t code) {
    t.exit_code = code;
    std::lock_guard<std::mutex> lock(DispatchLock());
    SetSignal(t, 1);
    SignalChanged();
}

#ifdef __SWITCH__
extern "C" void mvp_profile_thread(const char* name) __attribute__((weak));
#endif

void NameHostThread(const char* name) {
#ifdef _WIN32
    wchar_t w[64];
    size_t i = 0;
    for (; name[i] && i < 63; i++) w[i] = wchar_t(name[i]);
    w[i] = 0;
    using Fn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static Fn set = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription")));
    if (set) set(GetCurrentThread(), w);
#elif defined(__SWITCH__)
    // newlib has no pthread_setname_np; the Switch layer's profiler keeps the name and handle (switch/profiler.cpp)
    if (mvp_profile_thread) mvp_profile_thread(name);
#else
    pthread_setname_np(pthread_self(), name);
#endif
}

// recompiled code nests host frames as deep as the guest's calls, give it room
void Spawn(std::function<void()> fn, size_t stack = size_t(64u) << 20) {
    auto* f = new std::function<void()>(std::move(fn));
#ifdef _WIN32
    auto entry = [](void* p) -> DWORD {
        std::unique_ptr<std::function<void()>> g(static_cast<std::function<void()>*>(p));
        (*g)();
        return 0;
    };
    HANDLE h = ::CreateThread(nullptr, stack, entry, f, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (h) ::CloseHandle(h);
#else
    // libnx has no detach: the memory and the thread slot of a finished thread stay taken until it is joined, so the
    // finished ones are joined here
    struct Started {
        pthread_t th;
        std::shared_ptr<std::atomic<bool>> over;
    };
    static std::mutex lock;
    static std::vector<Started> started;
    std::lock_guard<std::mutex> hold(lock);
    for (size_t i = 0; i < started.size();) {
        if (started[i].over->load()) {
            pthread_join(started[i].th, nullptr);
            started[i] = started.back();
            started.pop_back();
        } else {
            i++;
        }
    }
    auto over = std::make_shared<std::atomic<bool>>(false);
    auto* body = new std::function<void()>([f, over] {
        std::unique_ptr<std::function<void()>> g(f);
        (*g)();
        over->store(true);
    });
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack);
    pthread_t th;
    int error = pthread_create(&th, &attr, [](void* p) -> void* {
        std::unique_ptr<std::function<void()>> g(static_cast<std::function<void()>*>(p));
        (*g)();
        return nullptr;
    }, body);
    pthread_attr_destroy(&attr);
    if (error) {
        LOGE("threads: a host thread with a stack of %zu KB could not be started (error %d, %zu running)", stack >> 10,
             error, started.size());
        std::abort();
    }
    started.push_back({th, over});
#endif
}

}  // namespace

Thread* Current() { return t_current.get(); }
ThreadRef CurrentRef() { return t_current; }
X86Context& CurrentContext() { return *t_current->ctx; }

std::vector<ThreadRef> Threads() {
    std::lock_guard<std::mutex> lock(g_threads_lock);
    return g_threads;
}

struct StartInfo {
    uint32_t system_routine, start_routine, start_context;
};
static std::unordered_map<Thread*, StartInfo> g_start;
static std::mutex g_start_lock;

ThreadRef CreateThread(uint32_t stack_size, uint32_t tls_size, uint32_t system_routine, uint32_t start_routine,
                       uint32_t start_context, bool suspended) {
    auto t = std::make_shared<Thread>();
    t->id = g_next_id.fetch_add(4);
    SetupGuestBlocks(*t, stack_size, tls_size);
    Bind(t, t->ethread);
    if (suspended) t->suspend = 1;
    std::lock_guard<std::mutex> lock(g_start_lock);
    g_start[t.get()] = {system_routine, start_routine, start_context};
    // FABLE: which guest code each thread runs, to read the watchdog's dumps
    LOGR("threads: guest %X created, routine %08X start %08X context %08X%s", t->id, system_routine, start_routine,
         start_context, suspended ? " (suspended)" : "");
    return t;
}

void StartThread(ThreadRef t) {
    Register(t);
    Spawn([t] {
        t_current = t;
        char name[32];
        std::snprintf(name, sizeof(name), "guest %X", t->id);
        NameHostThread(name);
        X86Context ctx;
        InitContext(*t, ctx);
        {
            std::unique_lock<std::mutex> lock(t->apc_lock);
            t->resume_cv.wait(lock, [&] { return t->suspend.load() <= 0; });
        }
        StartInfo si;
        {
            std::lock_guard<std::mutex> lock(g_start_lock);
            si = g_start[t.get()];
            g_start.erase(t.get());
        }
        LOGI("thread %X starts at %08X (%08X, %08X)", t->id, si.system_routine ? si.system_routine : si.start_routine,
             si.start_routine, si.start_context);
        gil::Enter();
        uint32_t code;
        if (si.system_routine)
            code = CallGuest(ctx, si.system_routine, {si.start_routine, si.start_context});
        else
            code = CallGuest(ctx, si.start_routine, {si.start_context});
        LOGI("thread %X returned %08X", t->id, code);
        gil::ReleaseAll();
        MarkExited(*t, code);
        Unregister(t.get());
        t_current.reset();
    });
}

void StartHostThread(const char* name, std::function<void(X86Context&)> fn) {
    auto t = std::make_shared<Thread>();
    t->id = g_next_id.fetch_add(4);
    SetupGuestBlocks(*t, 0x20000, 0x100);
    Bind(t, t->ethread);
    t->priority = 100;  // FABLE: DPCs and the vertical blank interrupt come before every guest thread
    std::string n = name;
    Spawn([t, fn, n] {
        t_current = t;
        NameHostThread(n.c_str());
        X86Context ctx;
        InitContext(*t, ctx);
        fn(ctx);
        t_current.reset();
    });
}

void ExitThread(uint32_t code) {
    Thread* t = Current();
    if (t) {
        gil::ReleaseAll();
        LOGI("thread %X exits with %08X", t->id, code);
        MarkExited(*t, code);
        Unregister(t);
    }
    t_current.reset();
#ifdef _WIN32
    ::ExitThread(code);
#else
    pthread_exit(nullptr);
#endif
}

void Resume(Thread& t) {
    std::lock_guard<std::mutex> lock(t.apc_lock);
    if (t.suspend > 0) t.suspend--;
    t.resume_cv.notify_all();
}

uint32_t Suspend(Thread& t) {
    uint32_t prev = uint32_t(t.suspend++);
    if (&t == Current()) SuspendPoint();
    return prev;
}

void SuspendPoint() {
    Thread* t = Current();
    if (!t || t->suspend.load() <= 0) return;
    GilRelease rel;
    std::unique_lock<std::mutex> lock(t->apc_lock);
    t->resume_cv.wait(lock, [&] { return t->suspend.load() <= 0; });
}

void QueueApc(Thread& t, uint32_t routine, uint32_t a1, uint32_t a2, uint32_t a3) {
    std::lock_guard<std::mutex> lock(t.apc_lock);
    t.apcs.push_back({routine, a1, a2, a3});
    SignalChanged();
}

bool RunApcs(Thread& t) {
    bool ran = false;
    for (;;) {
        std::array<uint32_t, 4> a;
        {
            std::lock_guard<std::mutex> lock(t.apc_lock);
            if (t.apcs.empty()) break;
            a = t.apcs.front();
            t.apcs.pop_front();
        }
        {
            GilHold hold;  // FABLE: from a wait that let go of it
            CallGuest(*t.ctx, a[0], {a[1], a[2], a[3]});
        }
        ran = true;
    }
    return ran;
}

}  // namespace kernel

namespace kernel {
// FABLE: the script coroutines (game/src/game/coroutines.cpp) run on host threads of their own that act for the
// guest thread resuming them
void SpawnHostThread(const char* name, size_t stack, std::function<void()> fn) {
    std::string n = name;
    Spawn([n, fn] {
        NameHostThread(n.c_str());
        fn();
    }, stack);
}
void SetCurrent(ThreadRef t) { t_current = std::move(t); }
}  // namespace kernel

// FABLE: one guest thread runs at a time, as on the console's one CPU. Fable's threads share structures without locks
// (the sound thread's emitter map, its vtables) and relied on that: running them on several cores at once corrupted
// them. A thread holds the lock while it runs guest code and lets go only where it blocks (kernel waits, delays, yields,
// suspension, vertical blank and fence waits); host threads that call guest code (DPCs, the vertical blank callback,
// DirectSound callbacks) take it around those calls. It belongs to the guest thread (a coroutine acting for one shares it).
namespace kernel::gil {
bool g_report = false;
namespace {
std::mutex g_m;
std::condition_variable g_cv;
Thread* g_owner = nullptr;
int g_depth = 0;
uint64_t g_gen = 0;                // counts acquisitions: a yielding thread waits until another one took the lock
struct Waiter {
    int priority;
    uint64_t number;  // in the order they came
    int64_t since;    // ns
    bool operator<(const Waiter& o) const { return priority != o.priority ? priority > o.priority : number < o.number; }
};
std::set<Waiter> g_waiting;        // the threads waiting for it: the highest priority first, then who came first
uint64_t g_number = 0;
}  // namespace
std::atomic<int> g_nwait{0};
namespace {
std::atomic<int> g_top{0};         // the highest waiting priority, read without the lock
std::atomic<int64_t> g_top_since{0};  // since when the first of those waits, ns
std::atomic<int64_t> g_since{0};   // when the owner took it, ns
thread_local int t_no_preempt = 0;
// diagnostic switch: sdmc:/switch/fable/nogil turns the lock off (guest threads run in parallel as before)
bool Off() {
    static const bool off = [] {
#ifdef __SWITCH__
        if (FILE* f = std::fopen("sdmc:/switch/fable/nogil", "rb")) {
            std::fclose(f);
            LOGR("gil: off (nogil file)");
            return true;
        }
#endif
        return false;
    }();
    return off;
}

int64_t NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
constexpr int64_t kStarveNs = 200000000;  // see Preempt
constexpr int64_t kQuantumNs = 20000000;  // the console's round robin among threads of one priority
void Top() {
    g_nwait.store(int(g_waiting.size()), std::memory_order_relaxed);
    if (g_waiting.empty()) return;
    g_top_since.store(g_waiting.begin()->since, std::memory_order_relaxed);
    g_top.store(g_waiting.begin()->priority, std::memory_order_relaxed);
}
void Waiting(std::set<Waiter>::iterator& it, int p) {
    it = g_waiting.insert({p, g_number++, NowNs()}).first;
    Top();
}
void Done(std::set<Waiter>::iterator it) {
    g_waiting.erase(it);
    Top();
}
// the first in line may always take the lock. Another of its priority may too, as long as the first has not waited for
// a quantum: the title thread lets go and takes it again thousands of times a second, and always came before a thread
// that had to be woken up first. The one that loads music and speech waited for seconds, heard as gaps.
bool MayTake(std::set<Waiter>::iterator it) {
    if (g_owner) return false;
    auto first = g_waiting.begin();
    return it == first || (it->priority == first->priority && NowNs() - first->since < kQuantumNs);
}
// FABLE diagnostic: how long each guest thread waited for the lock, see Report
struct Waits { int priority = 0; uint32_t count = 0, over10 = 0; int64_t longest = 0; uint32_t blocker = 0; };
std::map<uint32_t, Waits> g_waits;
void Waited(Thread* me, int64_t ns, uint32_t blocker) {
    if (!g_report) return;
    Waits& w = g_waits[me->id];
    w.priority = me->priority;
    w.count++;
    if (ns > 10000000) w.over10++;
    if (ns > w.longest) w.longest = ns, w.blocker = blocker;
}
// FABLE diagnostic: who kept the lock for long, and the last function called through a pointer meanwhile
struct Holds { uint32_t over10 = 0; int64_t longest = 0; uint32_t icall = 0; };
std::map<uint32_t, Holds> g_holds;
void Held(Thread* me) {
    if (!g_report) return;
    const int64_t ns = NowNs() - g_since.load(std::memory_order_relaxed);
    if (ns < 10000000) return;
    Holds& h = g_holds[me->id];
    h.over10++;
    if (ns > h.longest) h.longest = ns, h.icall = me->ctx ? me->ctx->last_icall : 0;
}
void Take(Thread* me, int depth) {
    g_owner = me;
    g_depth = depth;
    g_gen++;
    g_since.store(NowNs(), std::memory_order_relaxed);
}
// waits for the lock: the highest priority waiter gets it first
void Acquire(std::unique_lock<std::mutex>& lock, Thread* me, int depth) {
    int p = me->priority;
    std::set<Waiter>::iterator it;
    Waiting(it, p);
    const int64_t from = NowNs();
    const uint32_t blocker = g_owner ? g_owner->id : 0;
    g_cv.wait(lock, [&] { return MayTake(it); });
    Done(it);
    Waited(me, NowNs() - from, blocker);
    Take(me, depth);
}
}  // namespace

void Enter() {
    Thread* me = Current();
    if (!me || Off()) return;
    std::unique_lock<std::mutex> lock(g_m);
    if (g_owner == me) {
        g_depth++;
        return;
    }
    Acquire(lock, me, 1);
}

void Leave() {
    Thread* me = Current();
    if (!me) return;
    std::lock_guard<std::mutex> lock(g_m);
    if (g_owner != me) return;
    if (--g_depth <= 0) {
        Held(me);
        g_owner = nullptr;
        g_depth = 0;
        g_cv.notify_all();
    }
}

int ReleaseAll() {
    Thread* me = Current();
    if (!me) return 0;
    std::lock_guard<std::mutex> lock(g_m);
    if (g_owner != me) return 0;
    int d = g_depth;
    Held(me);
    g_owner = nullptr;
    g_depth = 0;
    g_cv.notify_all();
    return d;
}

void Reacquire(int depth) {
    if (depth <= 0 || Off()) return;
    Thread* me = Current();
    if (!me) return;
    std::unique_lock<std::mutex> lock(g_m);
    Acquire(lock, me, depth);
}

// at an indirect call: a waiting thread of higher priority runs now, one of the same priority after a quantum, as the
// console's scheduler would have switched to it
void Preempt() {
    if (!g_nwait.load(std::memory_order_relaxed) || t_no_preempt || Off()) return;
    Thread* me = Current();
    if (!me) return;
    int top = g_top.load(std::memory_order_relaxed), p = me->priority;
    if (top < p && NowNs() - g_since.load(std::memory_order_relaxed) > kStarveNs) {
        // FABLE: a thread that polls without a pause for what a lower one must do (0x643F70, a movie closed while its
        // file is still being read) would keep it out for good: after 200 ms without a break the other has a turn
        std::unique_lock<std::mutex> lock(g_m);
        if (g_owner != me || g_waiting.empty()) return;
        int depth = g_depth;
        uint64_t gen = g_gen;
        Held(me);
        g_owner = nullptr;
        g_depth = 0;
        g_cv.notify_all();
        g_cv.wait_for(lock, std::chrono::milliseconds(20), [&] { return g_gen != gen; });
        static int told = 0;
        if (told < 8) told++, LOGR("gil: thread %X ran 200 ms without a break (icall %08X), a lower one %s", me->id, me->ctx ? me->ctx->last_icall : 0, g_gen != gen ? "had a turn" : "did not come");
        Acquire(lock, me, depth);
        return;
    }
    if (top < p || (top == p && NowNs() - g_top_since.load(std::memory_order_relaxed) < kQuantumNs)) return;
    std::unique_lock<std::mutex> lock(g_m);
    if (g_owner != me || g_waiting.empty() || g_waiting.begin()->priority < p) return;
    int depth = g_depth;
    uint64_t gen = g_gen;
    Held(me);
    g_owner = nullptr;
    g_depth = 0;
    g_cv.notify_all();
    std::set<Waiter>::iterator it;
    Waiting(it, p);
    g_cv.wait(lock, [&] { return (g_gen != gen || g_waiting.size() == 1) && MayTake(it); });
    Done(it);
    Take(me, depth);
}

NoPreempt::NoPreempt() { t_no_preempt++; }
NoPreempt::~NoPreempt() { t_no_preempt--; }
}  // namespace kernel::gil
namespace kernel::gil {
uint32_t OwnerId() {
    std::lock_guard<std::mutex> lock(g_m);
    return g_owner ? g_owner->id : 0;
}
int Waiting() { return g_nwait.load(); }
void Report() {
    std::map<uint32_t, Waits> w;
    std::map<uint32_t, Holds> held;
    {
        std::lock_guard<std::mutex> lock(g_m);
        w.swap(g_waits);
        held.swap(g_holds);
    }
    for (auto& [id, h] : held)
        LOGR("gil: thread %X kept it %u times over 10 ms, longest %.1f ms (icall %08X)", id, h.over10, h.longest / 1e6, h.icall);
    for (auto& [id, t] : w)
        if (t.over10) LOGR("gil: thread %X (priority %d) waited %u times, %u over 10 ms, longest %.1f ms for thread %X", id, t.priority,
                           t.count, t.over10, t.longest / 1e6, t.blocker);
}
}  // namespace kernel::gil
