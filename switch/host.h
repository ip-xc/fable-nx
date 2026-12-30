#pragma once
// What the Switch host's parts share: the screen, the applet's focus and player 1's controller for ImGui. Adapted
// from BLACK-NX-PORT's switch/host.h, without Black-Android's touch, gyro and options menu.
#include <cstdint>

// perf: places the calling thread on its CPU core by role (profiler.cpp, GRAPHICSMODS.md)
extern "C" void port_place_thread(const char* name);

namespace host {

// the default NWindow of the applet (vulkan.cpp makes its surface on it)
void* Window();
// the applet has the focus; the renderer waits while it does not
bool Foreground();
// bumped when the screen changes size (docked or handheld): the renderer makes its swapchain again
uint32_t SurfaceEpoch();
// the screen's size in pixels: 1280x720 handheld, 1920x1080 docked
void WindowPixels(int& w, int& h);
// the face buttons by letter (A is the Xbox A) instead of by position (the bottom button is the Xbox A)
bool ButtonsByName();
// aspect_ratio: the picture in 4:3 with bars instead of over the whole screen
bool OriginalAspect();
// the internal resolution: host pixels per console pixel (640x480), apart across and down
struct Scale {
    float x, y;
};
Scale RenderScale();
// the renderer setting: deko3d (dk_*.cpp, deko.cpp) instead of Vulkan on NVK (vulkan.cpp)
bool UseDeko3d();
// deko3d: vertices and constants written to CPU cached memory, cleaned before each submit
bool DekoCachedUpload();
// deko3d: frames between whole checks of an unlocked texture for CPU writes (1 = every frame)
uint32_t TextureCheckFrames();
// geometry_cache in the settings (deko3d): unchanged vertex and index data drawn from a GPU copy (GRAPHICSMODS.md)
bool GeometryCache();
// frame_generation in the settings (deko3d): a picture made between every two of the game's (framegen.h)
bool FrameGeneration();
// the renderer: frame generation works; the game then runs at 30 fps whatever fps_cap says
void SetFrameGenerationRunning(bool on);
// fps_counter in the settings: the FPS counter is on at start (+ and - held for 3 s switch it, deko.cpp)
bool FpsCounter();
// the game's own "Switch Settings" pages (game/src/game/menu.cpp): a setting by its action number, on/off as 0 and 1.
// Get and Set work on what the settings file has; those that need a restart keep running with the old value until then
uint32_t MenuGet(uint32_t action);
void MenuSet(uint32_t action, uint32_t value);
void MenuReset(uint32_t action);
void MenuSave();
// the game's title or pause menu is on the screen (menu.cpp)
bool MenuShown();
// visibility tests (visibility.cpp): whether the count for the report at this physical address is wanted, and the
// newest count in the console's pixels
bool VisibilityWanted(uint32_t report);
void VisibilityCounted(uint32_t pixels);
// cpu_mhz, gpu_mhz, mem_mhz from the settings (clocks.cpp): name is "cpu", "gpu" or "mem", 0 the system's clock
void SetGpuBoost(bool on);  // takes effect with the next WatchClocks
bool GpuBoost();
uint32_t ClockNow(const char* name);  // MHz, 0 unknown
void SetClockWanted(const char* name, uint32_t mhz);
bool HwCompression();
bool Zcull();
uint32_t ClockWanted(const char* name);
void ApplyClocks();    // at start and after each docked/handheld change
void RestoreClocks();  // the system's clocks back
void WatchClocks();    // from the main loop: the asked clocks set again if something changed them
// profile = true in the settings: samples the busy threads into logs/prof.bin (profiler.cpp)
void StartProfiler();
// the console's overlays through SaltyNX (overlays.cpp): FPS and resolution for Status Monitor / Horizon OC Monitor,
// and the handheld/docked mode picked in ReverseNX-RT. All do nothing without SaltyNX
void OverlaysEnable(bool on);                              // the saltynx setting
void OverlaysInit();                                       // main thread, before the game starts
void OverlaysFrame(uint32_t width, uint32_t height);       // each present
void OverlaysSecond(double fps, double fps_avg);           // once a second
bool OverlaysDocked(bool real);                            // the mode to obey
void OverlaysExit();                                       // before a restart, when no other thread runs
// a restart in the same process, which the title asks for to load a save (relaunch.cpp)
void SetSelf(const char* path);  // main thread, first of all: the NRO's own path as the loader gave it
bool RelaunchWanted();
[[noreturn]] void RelaunchNow();  // main thread

}  // namespace host

// controllers through libnx's HID (input.cpp)
namespace input {
// the first controller's buttons as libnx reports them (HidNpadButton_*), for ImGui's navigation (ui.cpp)
uint64_t NavButtons();
void NavStick(float& x, float& y);
// what the game's last poll of any controller holds: -1 left, 1 right (D-pad or left stick), 0 neither or with A or B
int HeldSideways();
}  // namespace input

// ImGui's frame on the Switch (ui.cpp): render thread, before ImGui::NewFrame
namespace ui {
void NewFrame(float width, float height);
}  // namespace ui
