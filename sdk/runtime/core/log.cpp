#include "core/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace fs = std::filesystem;

namespace logx {

static std::mutex g_mutex;
static FILE* g_file = nullptr;
static std::string g_path;
static auto g_start = std::chrono::steady_clock::now();

constexpr int kKeep = 30;

// A line costs 10 to 20 ms on the console's SD card. Written by the thread that logs, the statistics of every ten
// seconds stopped the game and its sound for 200 ms, so a thread of its own writes them. Errors are written at once,
// after the lines before them: the last ones of a crash are in the file.
static std::mutex g_queue_mutex;
static std::condition_variable g_queue_cv;
static std::string g_queue;
static std::atomic<bool> g_writer{false};

// writes what is queued; g_mutex keeps the order between the writer and an error
static void Drain() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::string text;
    {
        std::lock_guard<std::mutex> queue(g_queue_mutex);
        text.swap(g_queue);
    }
    if (text.empty()) return;
    if (g_file) {
        std::fwrite(text.data(), 1, text.size(), g_file);
        std::fflush(g_file);
    }
#ifndef __SWITCH__  // there stderr is a file on the same card, for what the driver prints
    std::fwrite(text.data(), 1, text.size(), stderr);
#endif
}

static void StartWriter() {
    if (g_writer.exchange(true)) return;
    std::atexit(Drain);
    std::thread([] {
#ifdef __SWITCH__
        svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3A);  // below the game's threads
#endif
        for (;;) {
            {
                std::unique_lock<std::mutex> queue(g_queue_mutex);
                g_queue_cv.wait(queue, [] { return !g_queue.empty(); });
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));  // several lines at once
            Drain();
        }
    }).detach();
}

// the run number of prefix_NNN.log, 0 for another name
static int RunNumber(const fs::path& file, const std::string& prefix) {
    std::string name = file.filename().string();
    if (file.extension() != ".log" || name.size() <= prefix.size() + 1 || name.compare(0, prefix.size() + 1, prefix + "_"))
        return 0;
    return std::atoi(name.c_str() + prefix.size() + 1);
}

void Init(const std::string& dir, const std::string& prefix, bool append) {
    StartWriter();
    std::lock_guard<std::mutex> lock(g_mutex);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (!kVerbose) {
        g_path = (fs::path(dir) / (prefix + ".log")).string();
        g_file = std::fopen(g_path.c_str(), append ? "a" : "w");
        return;
    }
    std::vector<std::pair<int, fs::path>> runs;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (int n = RunNumber(e.path(), prefix)) runs.emplace_back(n, e.path());
    std::sort(runs.begin(), runs.end());
    for (size_t i = 0; i + kKeep <= runs.size(); i++) fs::remove(runs[i].second, ec);
    char name[256];
    std::snprintf(name, sizeof(name), "%s_%03d.log", prefix.c_str(), runs.empty() ? 1 : runs.back().first + 1);
    g_path = (fs::path(dir) / name).string();
    g_file = std::fopen(g_path.c_str(), "w");
}

const std::string& Path() { return g_path; }

void Write(Level lv, const char* fmt, ...) {
    if (!kVerbose && lv < Level::Error) return;
    char msg[4096];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    static const char* names[] = {"debug", "info", "warn", "error", "info"};
    auto tid = std::hash<std::thread::id>()(std::this_thread::get_id()) & 0xFFFF;
    char line[4300];
    int n = kVerbose ? std::snprintf(line, sizeof(line), "[%9.3f] [%s] [t%04zx] %s\n", t, names[int(lv)], size_t(tid), msg)
                     : std::snprintf(line, sizeof(line), "[%9.3f] %s%s\n", t, lv == Level::Error ? "error: " : "", msg);
    n = std::min(n, int(sizeof(line)) - 1);
    {
        std::lock_guard<std::mutex> queue(g_queue_mutex);
        g_queue.append(line, size_t(n));
    }
    if (lv == Level::Error || !g_writer) Drain();
    else g_queue_cv.notify_one();
}

void Flush() { Drain(); }

void Close() {
    Drain();
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) std::fclose(g_file);
    g_file = nullptr;
}

}  // namespace logx
