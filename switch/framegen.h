// Frame generation for the deko3d renderer: one picture made between every two of the game's (30 to 60 fps), with the
// shaders of Lossless Scaling's Lossless.dll. The DLL is the player's own copy on the SD card, read as a file (nothing
// in it runs) and never part of this repository or a release; the shaders made from it stay in a cache beside it.
// The library in third_party/lsfg-deko3d finds, translates and plans; this is the GPU side, after NetherSX2_nx's
// source/deko3d/dk_lsfg.cpp (GPL-3.0-or-later).
#pragma once

#include <deko3d.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "dk_core.h"

class FrameGen {
public:
    // scratch memory the queue needs for these shaders (Device::Create)
    static constexpr uint32_t kScratchPerWarp = 0x4000;
    // GLSL of a compute shader to DKSH, empty on failure; called from the preparation thread
    using Compile = std::function<std::vector<uint8_t>(std::string glsl)>;

    FrameGen();
    ~FrameGen();
    // looks for the DLL in folder (then in sdmc:/config/lsfg); false: none, frame generation stays off
    bool Find(const std::string& folder);
    bool found() const { return !dll_.empty(); }
    void Init(dk::Device& device, Compile compile);

    // once a present. on: the setting. The image the game's picture is to be drawn into (RGBA8, w x h), or nullptr:
    // off, the shaders not ready yet, or the picture is to be shown as it is
    const DkImage* Begin(bool on, uint32_t w, uint32_t h);
    // after that picture is drawn: records the work; true: Shown(2) is to be shown before it. The image and sampler
    // descriptor sets of cb are ours afterwards
    bool Record(DkCmdBuf cb);
    // on and working: the game is to run at 30 fps and the screen to wait for vsync
    bool running() const { return running_; }
    // the images: 0 and 1 the game's last pictures, 2 the generated one. serial changes when they are made again
    uint32_t serial() const { return serial_; }
    const DkImage& Shown(uint32_t i) const;
    uint32_t current() const;  // 0 or 1, of the picture Begin gave

private:
    struct Session;
    struct Prepare;
    void Poll();
    void StartPrepare();
    void StopPrepare();

    dk::Device* device_ = nullptr;
    Compile compile_;
    std::string dll_, cache_;
    std::unique_ptr<Prepare> prepare_;
    std::unique_ptr<Session> session_;
    bool on_ = false, running_ = false, failed_ = false;
    uint32_t serial_ = 0;
};
