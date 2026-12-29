// Where the title cannot go on without a file, it waited in a loop that kept the file from being read.
//
// 0x19880 waits for one entry of the file thread's queue: it wakes that thread, sleeps for 0 ms and looks again. On the
// console the higher priority of the file thread settles that at once. Here the threads take turns through a lock
// (kernel::gil), and tens of thousands of turns a second stood in the way of the thread the title waits for. A short
// real sleep each time leaves the lock to it. Measured on the console, entering a region: 97 files, 2795 -> 211 ms.
#include <chrono>
#include <thread>

#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

namespace {
thread_local bool t_waiting = false;
}

X86_EXTERN_FUNC(__imp__sub_00019880);
X86_FUNC(sub_00019880) {
    t_waiting = true;
    __imp__sub_00019880(ctx, base);
    t_waiting = false;
}

// SleepEx
X86_EXTERN_FUNC(__imp__sub_001EB674);
X86_FUNC(sub_001EB674) {
    if (t_waiting) {
        kernel::GilRelease others;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    __imp__sub_001EB674(ctx, base);
}
