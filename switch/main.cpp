// The Switch host: the applet's loop, the settings and folders under sdmc:/switch/fable, the screen size; the game is
// described by app::kGame (game/src/common/game_info.cpp). BLACK-NX-PORT's switch/main.cpp with MVP's settings
// (xbox_720p) and title mode check, adapted for Fable: The Lost Chapters (title 4D5300D1).
#include <switch.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <ctime>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>

#include <imgui.h>
#include <toml++/toml.hpp>

#include "app/app.h"
#include "build_info.h"
#include "build_stamp.h"
#include "core/input.h"
#include "core/log.h"
#include "game/menu_defs.h"
#include "gpu/backend.h"
#include "host.h"
#include "image_symbols.h"
#include "kernel/disc.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace {

// FABLE: a field of fixed size, so that a test copy of the NRO can be pointed at a folder of its own
// (tools/test_copy.py) and leaves the player's settings, saves and switches alone
extern const volatile char kDirField[64];
const volatile char kDirField[64] = "sdmc:/switch/fable";
std::string DirField() {
    std::string s;
    for (size_t i = 0; i < sizeof(kDirField) && kDirField[i]; i++) s += kDirField[i];
    return s;
}
const std::string g_dir = DirField();

std::atomic<uint32_t> g_surface_epoch{0};
AppletOperationMode g_op_mode = AppletOperationMode_Handheld;  // the console's real mode
std::atomic<bool> g_docked{false};  // the mode the output follows: the real one, or ReverseNX-RT's when picked
bool g_saltynx = true;              // the saltynx setting

app::Mode ScreenMode() {
    return g_docked ? app::Mode{1920, 1080} : app::Mode{1280, 720};
}

}  // namespace

namespace host {

void* Window() { return nwindowGetDefault(); }
bool Foreground() { return true; }
uint32_t SurfaceEpoch() { return g_surface_epoch; }

void WindowPixels(int& w, int& h) {
    app::Mode m = ScreenMode();
    w = int(m.width);
    h = int(m.height);
}

}  // namespace host

namespace {
// buttons_by_name in the settings file: false (default) maps the face buttons by position, true by their letter
std::atomic<bool> g_buttons_by_name{false};
// renderer in the settings file: "deko3d" (the console's own API, the default) or "vulkan" (NVK)
std::string g_renderer = "deko3d";
// deko3d_cached_upload: the upload ring CPU cached and cleaned before each submit, instead of uncached
bool g_dk_cached_upload = false;  // off until verified for Fable
// texture_check_frames: a texture nobody locked is hashed whole once in this many frames, sampled in the others
uint32_t g_texture_check_frames = 1;  // FABLE: every frame
// geometry_cache: vertex and index data that did not change drawn from a GPU copy (GRAPHICSMODS.md)
bool g_geometry_cache = true;
bool g_hw_compression = true;  // hw_compression: render targets in the GPU's compressed layout
bool g_zcull = true;           // zcull: the GPU drops hidden blocks of pixels before it rasterizes them
// frame_generation: off by default, needs the player's Lossless.dll (framegen.h)
std::atomic<bool> g_frame_generation{false}, g_frame_generation_runs{false};
// profile: the sampling profiler (profiler.cpp) writes logs/prof.bin
bool g_profile = false;
// fps_counter: the FPS and frame time counter at the top is on at start
bool g_fps_counter = false;
// render_scale: the internal resolution, docked or not, in the menu's order: 1 = 480p (the Xbox's 640x480), 1.5 = 720p
// (1280x720, one to one on the handheld's screen; 960x720 in 4:3) and 2 = 960p (1280x960)
constexpr double kScales[] = {1, 1.5, 2};
constexpr uint32_t k480p = 0, k720p = 1, k960p = 2;
std::atomic<uint32_t> g_resolution{k960p};

uint32_t ResolutionOf(double scale) { return scale < 1.25 ? k480p : scale < 1.75 ? k720p : k960p; }
// aspect_ratio: "stretched" (default) = the game's 4:3 picture over the whole screen, "4:3" = as on the Xbox, with bars
std::atomic<bool> g_original_aspect{false};
// language in the settings file: "auto" (default) = the console's, or a name of kLanguages. The number is the Xbox's
// (XC_LANGUAGE)
struct Language {
    const char* key;
    uint32_t code;
};
constexpr Language kLanguages[] = {{"english", 1}, {"japanese", 2}, {"german", 3}, {"french", 4}, {"spanish", 5},
                                   {"italian", 6}, {"korean", 7}, {"chinese", 8}, {"portuguese", 9}};
std::string g_language = "auto";

uint32_t ConsoleLanguage();

// FABLE: the game takes the console's language if Data\\lang has its folder, else English. A disc without English needs
// one it has: the wanted one, then English, then the first there is.
void SetLanguageFor(const app::GameFiles& game) {
    static constexpr const char* kFolders[] = {"English", "Japanese", "German", "French", "Spanish", "Italian", "Korean",
                                               "Chinese"};
    auto has = [&](uint32_t code) {
        if (code < 1 || code > std::size(kFolders)) return false;
        const char* folder = kFolders[code - 1];
        if (const kernel::Disc* disc = kernel::MountedDisc()) {
            const kernel::Disc::Entry* e = disc->Find(std::string("Data\\lang\\") + folder);
            return e && e->dir;
        }
        struct stat st;
        return !::stat((game.dir / "Data" / "lang" / folder).c_str(), &st) && S_ISDIR(st.st_mode);
    };
    uint32_t wanted = 0;
    for (const Language& l : kLanguages)
        if (g_language == l.key) wanted = l.code;
    if (!wanted) wanted = ConsoleLanguage();
    uint32_t code = wanted;
    if (!has(code)) code = 1;
    for (uint32_t c = 1; !has(code) && c <= std::size(kFolders); c++)
        if (has(c)) code = c;
    kernel::g_language = code;
    std::string there;
    for (uint32_t c = 1; c <= std::size(kFolders); c++)
        if (has(c)) there += std::string(" ") + kFolders[c - 1];
    LOGR("Language: %s (setting \"%s\", wanted %u), on the disc:%s", kFolders[code - 1], g_language.c_str(), wanted,
         there.empty() ? " none" : there.c_str());
}

uint32_t ConsoleLanguage() {
    u64 code = 0;
    SetLanguage language = SetLanguage_ENUS;
    if (R_FAILED(setInitialize())) return 1;
    const bool ok = R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &language));
    setExit();
    if (!ok) return 1;
    switch (language) {
        case SetLanguage_JA: return 2;
        case SetLanguage_DE: return 3;
        case SetLanguage_FR:
        case SetLanguage_FRCA: return 4;
        case SetLanguage_ES:
        case SetLanguage_ES419: return 5;
        case SetLanguage_IT: return 6;
        case SetLanguage_KO: return 7;
        case SetLanguage_ZHCN:
        case SetLanguage_ZHTW:
        case SetLanguage_ZHHANS:
        case SetLanguage_ZHHANT: return 8;
        case SetLanguage_PT:
        case SetLanguage_PTBR: return 9;
        default: return 1;
    }
}
// what the settings file says of the options that only a restart changes; the running values are set in Load()
bool g_file_geometry_cache = true, g_file_track_state = true, g_file_vsc_push = true;
}  // namespace

namespace host {
bool OriginalAspect() { return g_original_aspect; }
Scale RenderScale() {
    switch (g_resolution) {
        case k480p: return {1.0f, 1.0f};
        case k720p: return {g_original_aspect ? 1.5f : 2.0f, 1.5f};
        default: return {2.0f, 2.0f};
    }
}
bool ButtonsByName() { return g_buttons_by_name; }
bool UseDeko3d() { return g_renderer == "deko3d"; }
bool DekoCachedUpload() { return g_dk_cached_upload; }
uint32_t TextureCheckFrames() { return g_texture_check_frames; }
bool GeometryCache() { return g_geometry_cache; }
bool FpsCounter() { return g_fps_counter; }
bool FrameGeneration() { return g_frame_generation; }
void SetFrameGenerationRunning(bool on) { g_frame_generation_runs = on; }
bool HwCompression() { return g_hw_compression; }
bool Zcull() { return g_zcull; }

uint32_t MenuGet(uint32_t action) {
    switch (action) {
        case fable_menu::kRenderScale: return g_resolution;
        case fable_menu::kDrawCopy: return gpu::g_draw_copy;
        case fable_menu::kReuseConstants: return gpu::g_reuse_constants;
        case fable_menu::kGeometryCache: return g_file_geometry_cache;
        case fable_menu::kStateTracking: return g_file_track_state;
        case fable_menu::kConstantPush: return g_file_vsc_push;
        case fable_menu::kFramerate: return app::Get().fps_cap != 30;
        case fable_menu::kGpuBoost: return host::GpuBoost();
        case fable_menu::kButtonLayout: return g_buttons_by_name;
        case fable_menu::kAspectRatio: return g_original_aspect;
        case fable_menu::kFrameGeneration: return g_frame_generation;
    }
    return 0;
}

void MenuSet(uint32_t action, uint32_t value) {
    switch (action) {
        case fable_menu::kRenderScale: g_resolution = std::min(value, k960p); break;
        case fable_menu::kDrawCopy: gpu::g_draw_copy = value != 0; break;
        case fable_menu::kReuseConstants: gpu::g_reuse_constants = value != 0; break;
        case fable_menu::kGeometryCache: g_file_geometry_cache = value != 0; break;
        case fable_menu::kStateTracking: g_file_track_state = value != 0; break;
        case fable_menu::kConstantPush: g_file_vsc_push = value != 0; break;
        case fable_menu::kFramerate: app::Get().fps_cap = value ? 60 : 30; break;
        case fable_menu::kGpuBoost: host::SetGpuBoost(value != 0); break;
        case fable_menu::kButtonLayout: g_buttons_by_name = value != 0; break;
        case fable_menu::kAspectRatio: g_original_aspect = value != 0; break;
        case fable_menu::kFrameGeneration: g_frame_generation = value != 0; break;
    }
}

// the defaults of app::DefaultSettings: 2x, 30 fps, all others on
void MenuReset(uint32_t action) {
    MenuSet(action, action == fable_menu::kRenderScale ? k960p : action != fable_menu::kFramerate);
}

void MenuSave() { app::Save(); }
}  // namespace host

namespace app {

namespace {

std::filesystem::path File() { return ExeDir() / kGame.settings; }

toml::table Table() {
    const Settings& s = Get();
    // display_mode, width and height mean nothing on the Switch: the screen's size is the output
    toml::table t{{"render_scale", kScales[g_resolution]},
                  {"aspect_ratio", g_original_aspect ? "4:3" : "stretched"},
                  {"language", g_language},
                  {"fps_cap", int64_t(s.fps_cap)},
                  {"vsync", s.vsync},
                  {"xbox_720p", s.xbox_720p},
                  {"anisotropic_filtering", int64_t(s.aniso)},
                  {"buttons_by_name", g_buttons_by_name.load()},
                  {"renderer", g_renderer},
                  {"deko3d_cached_upload", g_dk_cached_upload},
                  {"texture_check_frames", int64_t(g_texture_check_frames)},
                  {"geometry_cache", g_file_geometry_cache},
                  {"state_tracking", g_file_track_state},
                  {"render_spin_us", int64_t(gpu::g_render_spin_us.load())},
                  {"draw_copy", gpu::g_draw_copy.load()},
                  {"static_vertices", gpu::g_static_vertices.load()},
                  {"saltynx", g_saltynx},
                  {"profile", g_profile},
                  {"fps_counter", g_fps_counter},
                  {"frame_generation", g_frame_generation.load()},
                  {"reuse_constants", gpu::g_reuse_constants.load()},
                  {"vertex_constant_push", g_file_vsc_push},
                  {"gpu_boost", host::GpuBoost()},
                  {"hw_compression", g_hw_compression},
                  {"zcull", g_zcull},
                  {"cpu_mhz", int64_t(host::ClockWanted("cpu"))},
                  {"gpu_mhz", int64_t(host::ClockWanted("gpu"))},
                  {"mem_mhz", int64_t(host::ClockWanted("mem"))}};
    for (const Option& o : kGame.options) {
        if (o.flag) t.insert(o.key, *o.flag);
        else t.insert(o.key, int64_t(*o.value));
    }
    if (kGame.save) kGame.save(&t);
    return t;
}

}  // namespace

// the Switch starts at the console's own pace: 30 frames a second, vsync on
Settings DefaultSettings() {
    Settings s;
    s.fps_cap = 30;  // FABLE: the Xbox original runs at 30 fps at most (assumption)
    s.vsync = true;
    s.xbox_720p = true;  // the game believes the TV is a 720p HDTV
    // the optimizations (GRAPHICSMODS.md), checked on 24.12.2026: 6 to 30 fps in Oakvale
    gpu::g_draw_copy = true;  // on: the vertices copied as each draw is made, no per-draw wait
    gpu::g_static_vertices = true;  // on: vertices that do not change are copied once, not for every draw
    gpu::g_track_state = true;  // on: the render thread compares only the render states and constants written
    gpu::g_reuse_constants = true;  // on: a draw with the previous draw's constants reuses their upload
    gpu::g_vsc_push = true;  // on: only the changed vertex constants pushed (GRAPHICSMODS.md 3)
    // GRAPHICSMODS.md: the CPU at its official boost clock while the game runs (handheld too); cpu_mhz = 0 in the
    // settings keeps the system's (for sys-clk or Horizon OC users). Eden ignores it.
    host::SetClockWanted("cpu", 1785);
    return s;
}

Settings& Get() {
    static Settings s = DefaultSettings();
    return s;
}

void Load() {
    Settings& s = Get();
    toml::table t;
    try {
        t = toml::parse_file(File().string());
    } catch (...) {
        return;
    }
    g_resolution = ResolutionOf(t["render_scale"].value_or(kScales[k960p]));
    g_language = t["language"].value_or(g_language);
    s.fps_cap = t["fps_cap"].value_or(s.fps_cap);
    s.vsync = t["vsync"].value_or(s.vsync);
    s.xbox_720p = t["xbox_720p"].value_or(s.xbox_720p);
    s.aniso = t["anisotropic_filtering"].value_or(s.aniso);
    g_buttons_by_name = t["buttons_by_name"].value_or(false);
    g_original_aspect = t["aspect_ratio"].value_or(std::string("stretched")) == "4:3";
    g_renderer = t["renderer"].value_or(g_renderer);
    if (g_renderer != "vulkan") g_renderer = "deko3d";
    g_dk_cached_upload = t["deko3d_cached_upload"].value_or(g_dk_cached_upload);
    gpu::g_track_state = t["state_tracking"].value_or(gpu::g_track_state);
    g_texture_check_frames = std::clamp<uint32_t>(t["texture_check_frames"].value_or(g_texture_check_frames), 1, 60);
    g_geometry_cache = t["geometry_cache"].value_or(g_geometry_cache);
    gpu::g_render_spin_us = std::min<uint32_t>(t["render_spin_us"].value_or(gpu::g_render_spin_us.load()), 2000);
    gpu::g_draw_copy = t["draw_copy"].value_or(gpu::g_draw_copy.load());
    gpu::g_static_vertices = t["static_vertices"].value_or(gpu::g_static_vertices.load());
    g_saltynx = t["saltynx"].value_or(g_saltynx);
    g_profile = t["profile"].value_or(g_profile);
    g_fps_counter = t["fps_counter"].value_or(g_fps_counter);
    g_frame_generation = t["frame_generation"].value_or(false);
    host::SetGpuBoost(t["gpu_boost"].value_or(true));
    g_hw_compression = t["hw_compression"].value_or(g_hw_compression);
    g_zcull = t["zcull"].value_or(g_zcull);
    gpu::g_reuse_constants = t["reuse_constants"].value_or(gpu::g_reuse_constants.load());
    gpu::g_vsc_push = t["vertex_constant_push"].value_or(gpu::g_vsc_push);
    g_file_geometry_cache = g_geometry_cache;
    g_file_track_state = gpu::g_track_state;
    g_file_vsc_push = gpu::g_vsc_push;
    for (const char* c : {"cpu", "gpu", "mem"})
        host::SetClockWanted(c, t[std::string(c) + "_mhz"].value_or(host::ClockWanted(c)));
    for (const Option& o : kGame.options) {
        if (o.flag) *o.flag = t[o.key].value_or(*o.flag);
        else *o.value = t[o.key].value_or(*o.value);
    }
    if (kGame.load) kGame.load(&t);
}

void Save() {
    std::ofstream f(File());
    f << Table() << "\n";
}

void LogSettings() {
    std::ostringstream text;
    text << Table();
    std::istringstream lines(text.str());
    LOGR("Settings:");
    for (std::string line; std::getline(lines, line);)
        if (!line.empty()) LOGR("  %s", line.c_str());
}

void LogSystem() {
    std::time_t now = std::time(nullptr);
    char date[32] = {};
    std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    LOGR("%ls (%s), %s, build %s (%s), Switch", kGame.title, IMAGE_XBE, date, PORT_NX_BUILD, PORT_NX_STAMP);
    LOGR("fable-nx, author: @ip-xc (https://github.com/ip-xc/fable-nx)");
    LOGR("Path: %s", ExeDir().c_str());
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    LOGR("Applet: %s, memory %llu MB (%llu MB used)",
         appletGetAppletType() == AppletType_Application ? "application (full memory)" : "applet",
         (unsigned long long)(total >> 20), (unsigned long long)(used >> 20));
    Mode desk = Desktop();
    LOGR("Display: %ux%u (%s)", desk.width, desk.height, g_docked ? "docked" : "handheld");
    LogSettings();
}

void ApplyDisplay() {}

Mode Desktop() { return ScreenMode(); }

Mode Output() { return Desktop(); }

bool Widescreen() {
    Mode m = Output();
    return m.width * 2 >= m.height * 3;  // 3:2 or wider
}

float RenderScale(uint32_t) { return host::RenderScale().y; }

std::filesystem::path ExeDir() { return std::filesystem::path(g_dir); }

int Instance() { return 0; }

void* Window() { return nwindowGetDefault(); }

// no splash and no relaunch into another executable on the Switch
bool OpenSplash() { return false; }
void SplashFirstFrame() {}
void CloseSplash() {}
void OpenGameWindow(bool) {}
bool StartHandover() { return false; }
bool HandingOver() { return false; }
void FinishHandover() {}

std::recursive_mutex& UiLock() {
    static std::recursive_mutex m;
    return m;
}

// frames presented (D3DDevice_Swap calls Pace once a frame), for the hang watchdog in main()
std::atomic<uint64_t> g_frames{0};

void Pace() {
    g_frames++;
    using clock = std::chrono::steady_clock;
    static clock::time_point next = clock::now();
    uint32_t cap = g_frame_generation_runs ? 30 : Get().fps_cap;
    auto now = clock::now();
    if (!cap) {
        next = now;
        return;
    }
    auto period = std::chrono::nanoseconds(1000000000ull / cap);
    next += period;
    if (next < now - period) next = now;
    while (clock::now() + std::chrono::milliseconds(2) < next) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    while (clock::now() < next) std::this_thread::yield();
    gpu::g_perf_idle_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - now).count());
}

}  // namespace app

namespace {

void InitUi() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.BackendPlatformName = "switch_libnx";
}

}  // namespace

// libnx calls this for any CPU exception: the report goes to the log, then the process ends, so the log's last lines
// say where. pc - main + main's ELF address (aarch64-none-elf-nm fable.elf) is the ELF address.
int main(int, char**);

extern "C" {
alignas(16) u8 __nx_exception_stack[0x4000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

void __libnx_exception_handler(ThreadExceptionDump* ctx) {
    uintptr_t base = reinterpret_cast<uintptr_t>(kernel::g_base);
    uint64_t far = ctx->far.x;
    LOGE("crash: exception %u at pc %016llX lr %016llX sp %016llX, address %016llX", ctx->error_desc,
         (unsigned long long)ctx->pc.x, (unsigned long long)ctx->lr.x, (unsigned long long)ctx->sp.x,
         (unsigned long long)far);
    LOGE("crash: main at %p; guest base %p%s", reinterpret_cast<void*>(&main), kernel::g_base,
         base && far >= base && far < base + (1ull << 32) ? "" : " (address outside guest memory)");
    if (base && far >= base && far < base + (1ull << 32)) LOGE("crash: guest address %08X", uint32_t(far - base));
    for (int i = 0; i + 3 < 29; i += 4)  // cpu_gprs holds x0..x28
        LOGE("crash: x%-2d %016llX %016llX %016llX %016llX", i, (unsigned long long)ctx->cpu_gprs[i].x,
             (unsigned long long)ctx->cpu_gprs[i + 1].x, (unsigned long long)ctx->cpu_gprs[i + 2].x,
             (unsigned long long)ctx->cpu_gprs[i + 3].x);
    LOGE("crash: x28 %016llX", (unsigned long long)ctx->cpu_gprs[28].x);
    // on a guest thread: its registers and the return addresses on its stack place the guest code
    if (kernel::Thread* t = kernel::Current(); t && t->ctx) {
        LOGE("crash: on guest thread %X, last icall %08X", t->id, t->ctx->last_icall);
        kernel::LogGuestStack(*t->ctx, 256);
    }
    logx::Flush();
    svcExitProcess();
}
}

// the driver (Mesa) ends the process with abort() or a failed assert, not a CPU exception: say where first
extern "C" [[noreturn]] void abort() {
    LOGE("crash: abort() called from %p (main at %p)", __builtin_return_address(0), reinterpret_cast<void*>(&main));
    logx::Flush();
    std::fflush(stderr);
    svcExitProcess();
    __builtin_unreachable();
}

extern "C" [[noreturn]] void __assert_func(const char* file, int line, const char* func, const char* expr) {
    LOGE("crash: assert %s failed in %s, %s:%d", expr, func ? func : "?", file, line);
    abort();
}

namespace {

// opened from the album (applet mode) the title gets a fraction of the memory: hbmenu must run over a game
bool TitleMode() {
    AppletType t = appletGetAppletType();
    return t == AppletType_Application || t == AppletType_SystemApplication;
}

// a message to the player before the game runs: the console's error applet, then the title ends
void Fatal(const char* text) {
    LOGE("%s", text);
    logx::Flush();
    ErrorApplicationConfig c;
    errorApplicationCreate(&c, text, nullptr);
    errorApplicationShow(&c);
}

}  // namespace

int main(int argc, char** argv) {
    host::SetSelf(argc > 0 ? argv[0] : nullptr);
    // an uncaught C++ exception or std::abort ends the process without a CPU exception: say so in the log first
    std::set_terminate([] {
        try {
            if (auto e = std::current_exception()) std::rethrow_exception(e);
            LOGE("crash: std::terminate (abort, no exception)");
        } catch (const std::system_error& e) {
            LOGE("crash: uncaught std::system_error %d: %s", e.code().value(), e.what());
        } catch (const std::exception& e) {
            LOGE("crash: uncaught exception: %s", e.what());
        } catch (...) {
            LOGE("crash: uncaught exception of an unknown type");
        }
        logx::Flush();
        svcExitProcess();
    });
    appletLockExit();
    g_op_mode = appletGetOperationMode();
    g_docked = g_op_mode == AppletOperationMode_Console;
    std::filesystem::create_directories(app::ExeDir() / "logs");
    // what the driver prints goes to stderr: a file beside the logs, written as it comes
    std::freopen((g_dir + "/logs/stderr.log").c_str(), "w", stderr);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    // the title restarted itself (relaunch.cpp): the log goes on
    struct stat launch;
    const bool again = !::stat((g_dir + "/hdd/launch.bin").c_str(), &launch);
    logx::Init((app::ExeDir() / "logs").string(), app::kGame.log, again);
    app::Load();
    if (app::kGame.init) app::kGame.init();
    host::OverlaysEnable(g_saltynx);
    host::OverlaysInit();  // before the game: its sm session can be lent for a moment if the process has no other
    g_docked = host::OverlaysDocked(g_op_mode == AppletOperationMode_Console);
    app::LogSystem();
    host::ApplyClocks();
    kernel::gil::g_report = g_profile;
    if (g_profile) host::StartProfiler();

    if (!TitleMode()) {
        Fatal("Fable needs title mode: hold R while starting any installed game to open hbmenu, then pick Fable "
              "(not from the album).");
        appletUnlockExit();
        return 1;
    }

    app::GameFiles game;
    if (!app::FindGame(game)) {
        if (app::OtherBuildFound())
            Fatal("Fable: this default.xbe is another build of the game than the one this program was made from, so it "
                  "cannot run it. Needed: Fable - The Lost Chapters (Europe) (En,Fr). Details are in the log.");
        else
        Fatal("Fable: game files not found (title ID 4D5300D1). Copy default.xbe with its folders, or the .iso, "
              "to sdmc:/switch/fable/game.");
        appletUnlockExit();
        return 1;
    }

    SetLanguageFor(game);
    LOGI("app: ImGui");
    InitUi();
    LOGI("app: controllers");
    input::Init();
    LOGI("app: game window hook");
    if (app::kGame.window) app::kGame.window(nwindowGetDefault());
    LOGI("app: booting the image");
    if (!kernel::Boot(std::move(game.xbe), IMAGE_XBE, game.dir.string(), (app::ExeDir() / "hdd").string())) {
        Fatal("Fable could not boot. See the log in sdmc:/switch/fable/logs.");
        appletUnlockExit();
        return 1;
    }

    // the applet's messages (HOME, docking, exit) on this thread; the game runs on its own
    auto alive = std::chrono::steady_clock::now();
    while (appletMainLoop()) {
        if (host::RelaunchWanted()) host::RelaunchNow();
        // a line every 5 seconds: a log that stops with these still coming is a hang, not an exit
        if (std::chrono::steady_clock::now() - alive > std::chrono::seconds(5)) {
            alive = std::chrono::steady_clock::now();
            LOGI("app: alive");
        }
        AppletOperationMode m = appletGetOperationMode();
        if (m != g_op_mode) {
            g_op_mode = m;
            LOGR("app: console %s", m == AppletOperationMode_Console ? "docked" : "handheld");
            host::ApplyClocks();  // the system set its own for the new mode
        }
        host::WatchClocks();
        // watchdog: no frame for 8 s (and again at 20 s) after the game has drawn, log every guest thread's
        // registers and the code addresses on its stack, to place a hang without a debugger
        {
            static uint64_t last_frames = 0;
            static auto last_change = std::chrono::steady_clock::now();
            static int dumps = 0;
            uint64_t f = app::g_frames.load();
            auto now = std::chrono::steady_clock::now();
            if (f != last_frames) {
                last_frames = f;
                last_change = now;
                dumps = 0;
            } else if (f && dumps < 2 && now - last_change > std::chrono::seconds(dumps ? 20 : 8)) {
                dumps++;
                LOGR("watchdog: no frame for %d s (frame %llu), guest threads:", dumps == 1 ? 8 : 20,
                     (unsigned long long)f);
                for (auto& t : kernel::Threads()) {
                    if (!t || !t->ctx) continue;
                    LOGR("watchdog: thread %X (suspend %d) last icall %08X, guest lock held by %X (%d waiting)", t->id, t->suspend.load(), t->ctx->last_icall, kernel::gil::OwnerId(), kernel::gil::Waiting());
                    kernel::LogGuestStack(*t->ctx, 160);
                }
                logx::Flush();
            }
        }
        // the output follows ReverseNX-RT's pick when there is one (no event for it: asked every 100 ms)
        bool docked = host::OverlaysDocked(m == AppletOperationMode_Console);
        if (docked != g_docked) {
            g_docked = docked;
            g_surface_epoch++;
            LOGR("app: output %s%s", docked ? "docked" : "handheld",
                 docked != (m == AppletOperationMode_Console) ? " (ReverseNX-RT)" : "");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    host::RestoreClocks();
    logx::Flush();
    kernel::Shutdown(0);
    appletUnlockExit();
    return 0;
}
