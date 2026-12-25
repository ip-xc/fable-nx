// Frame generation (framegen.h). Adapted from NetherSX2_nx's source/deko3d/dk_lsfg.cpp, GPL-3.0-or-later.
#include "framegen.h"

#include <switch.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <lsfg/backend/binding.hpp>
#include <lsfg/backend/cache_load.hpp>
#include <lsfg/backend/schedule.hpp>
#include <lsfg/backend/waves.hpp>
#include <lsfg/common/dksh.hpp>
#include <lsfg/common/prepare.hpp>
#include <lsfg/common/sha256.hpp>
#include <lsfg/common/version.hpp>
#include <stdexcept>

#include "SwitchLSFGScheduler.h"
#include "core/log.h"
#include "host.h"

namespace backend = lsfg::backend;
namespace graph = lsfg::graph;

namespace {

// the library's compiler hook: set for the time a preparation runs (one at a time)
FrameGen::Compile* g_compile = nullptr;

// one picture between two at 60 Hz, the light shaders, motion searched at a quarter of the size
graph::Config MakeConfig() {
    graph::Config c;
    c.performance = true;
    c.generated_frames = 1;
    c.flow_numerator = 1;
    c.flow_denominator = 4;
    return c;
}

std::vector<uint8_t> ReadWhole(const std::string& path) {
    std::vector<uint8_t> out;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return out;
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (size > 0 && size <= 64l << 20) {
        out.resize(size_t(size));
        if (std::fread(out.data(), 1, out.size(), f) != out.size()) out.clear();
    }
    std::fclose(f);
    return out;
}

bool Failed(lsfg::ErrorCode e, const char* what) {
    if (lsfg::succeeded(e)) return false;
    const std::string_view name = lsfg::error_name(e);
    LOGE("frame generation: %s: %.*s", what, int(name.size()), name.data());
    return true;
}

}  // namespace

// in place of the library's own compile_uam.cpp, which wants a second uam
namespace lsfg::dksh {
bool compiler_available() noexcept { return g_compile != nullptr; }
ErrorCode compile(const std::string_view glsl, Blob& out) {
    out = Blob{};
    if (glsl.empty()) return ErrorCode::invalid_argument;
    if (!g_compile) return ErrorCode::unsupported;
    out.bytes = (*g_compile)(std::string(glsl));
    if (out.bytes.empty()) return ErrorCode::shader_compile_failed;
    return validate(out.bytes, out.program);
}
}  // namespace lsfg::dksh

// ---- the shaders, made or read from the cache on a thread of their own

struct FrameGen::Prepare {
    Thread thread{};
    std::string dll, root;
    Compile compile;
    std::atomic<bool> cancel{false}, done{false};
    bool ok = false;
    lsfg::cache::Loaded cache;

    static void Run(void* arg) {
        port_place_thread("shader_compiler");
        auto* self = static_cast<Prepare*>(arg);
        try {
            self->ok = self->Work();
        } catch (const std::exception& e) {
            LOGE("frame generation: %s", e.what());
        }
        g_compile = nullptr;
        self->done.store(true, std::memory_order_release);
    }

    bool Work() {
        const uint64_t t0 = dk::NowNs();
        const std::vector<uint8_t> bytes = ReadWhole(dll);
        if (bytes.empty()) {
            LOGE("frame generation: %s cannot be read", dll.c_str());
            return false;
        }
        lsfg::prepare::Options options;
        options.precision = lsfg::shaders::Precision::high;  // uam has no 16 bit floats
        options.graph = MakeConfig();
        const auto key = lsfg::cache::cache_key({bytes, lsfg::cache::extractor_version, lsfg::version::spirv_cross_revision,
                                                 lsfg::version::uam_revision, options.translation.glsl_version,
                                                 lsfg::cache::pack_options(lsfg::cache::Precision::high, options.graph),
                                                 lsfg::cache::backend_abi_version});
        const std::string dir = lsfg::cache::directory_for(root, key);
        if (lsfg::succeeded(lsfg::cache::read(dir, cache))) {
            LOGR("frame generation: %zu shaders from the cache in %.2f s", cache.passes.size(), (dk::NowNs() - t0) / 1e9);
            return true;
        }
        LOGR("frame generation: making the shaders from %s (%zu bytes)", dll.c_str(), bytes.size());
        g_compile = &compile;
        lsfg::prepare::Result made;
        uint32_t n = 0;
        const auto status = lsfg::prepare::run(bytes, options, made, [&](const lsfg::prepare::ModuleReport& r) {
            if (cancel.load(std::memory_order_acquire)) throw std::runtime_error("stopped");
            n++;
            LOGI("frame generation: shader %u (resource %u): %zu bytes, %u registers, %u bytes scratch", n, r.resource_id,
                 r.dksh_bytes, r.registers, r.scratch_bytes);
        });
        if (Failed(status, "making the shaders")) {
            LOGE("frame generation: stopped after %u shaders", n);
            return false;
        }
        if (Failed(lsfg::cache::write(dir, made.contents), "writing the shader cache")) return false;
        if (Failed(lsfg::cache::read(dir, cache), "reading the shader cache back")) return false;
        if (!lsfg::cache::same_modules(cache, made.contents)) {
            LOGE("frame generation: the shader cache reads back differently");
            return false;
        }
        LOGR("frame generation: %u shaders made in %.2f s", n, (dk::NowNs() - t0) / 1e9);
        return true;
    }
};

// ---- the GPU side: shaders, images, descriptors, and the work of a frame

struct FrameGen::Session {
    static constexpr uint32_t kBudget = 128u << 20;

    dk::Device& device;
    lsfg::cache::Loaded cache;
    const graph::Config config = MakeConfig();
    backend::Schedule schedule;
    backend::Plan plan;
    backend::DescriptorLayout descriptors;
    DkMemBlock code = nullptr, image_memory = nullptr, tables = nullptr, uniforms = nullptr;
    std::vector<DkShader> shaders;
    std::vector<DkImage> images;
    std::vector<std::vector<backend::waves::Step>> waves;  // by phase
    SwitchLSFGScheduler pace;
    uint32_t generated = 0, width = 0, height = 0;
    uint32_t phase = 0, warmup = 0, count = 0;
    bool fresh = true;  // new code and descriptors the GPU has not seen

    explicit Session(dk::Device& d) : device(d) {
        SwitchLSFGSchedulerConfig c;
        c.mode = SwitchLSFGMode::Fixed;
        c.multiplier = 2;
        pace.Configure(c);
    }
    ~Session() {
        FreeImages();
        device.DestroyBlock(code);
    }
    void FreeImages() {
        if (code || image_memory) device.WaitIdle();
        for (DkMemBlock* b : {&image_memory, &tables, &uniforms}) {
            device.DestroyBlock(*b);
            *b = nullptr;
        }
        images.clear();
        width = height = 0;
    }

    bool LoadShaders() {
        if (Failed(backend::schedule(cache.graph, schedule), "planning")) return false;
        backend::Arena arena;
        std::vector<uint32_t> at;
        auto header = [](const lsfg::cache::LoadedPass& p) {
            lsfg::dksh::FileHeader h;
            std::memcpy(&h, p.dksh.data(), sizeof(h));
            return h;
        };
        for (const auto& p : cache.passes)
            at.push_back(arena.place(header(p).code_size + DK_SHADER_CODE_UNUSABLE_SIZE, DK_SHADER_CODE_ALIGNMENT));
        if (arena.overflowed()) return false;
        code = device.CreateBlock(arena.block_size(),
                                  DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code,
                                  "frame generation shaders");
        if (!code) return false;
        shaders.resize(cache.passes.size());
        for (size_t i = 0; i < shaders.size(); i++) {
            const auto& dksh = cache.passes[i].dksh;
            const auto h = header(cache.passes[i]);
            std::memcpy(static_cast<uint8_t*>(dkMemBlockGetCpuAddr(code)) + at[i], dksh.data() + h.control_size, h.code_size);
            DkShaderMaker m;
            dkShaderMakerDefaults(&m, code, at[i]);
            m.control = dksh.data();
            dkShaderInitialize(&shaders[i], &m);
            if (!dkShaderIsValid(&shaders[i])) {
                LOGE("frame generation: deko3d does not accept shader %zu", i);
                return false;
            }
        }
        // the dispatches in groups that need no barrier between them
        waves.resize(schedule.cycle);
        for (uint32_t p = 0; p < schedule.cycle; p++)
            if (!backend::waves::build(cache.graph, p, waves[p]) || !backend::waves::same_result(cache.graph, p, waves[p])) {
                LOGE("frame generation: the shaders' order could not be planned");
                return false;
            }
        return true;
    }

    bool MakeImages(uint32_t w, uint32_t h) {
        FreeImages();
        const backend::Request request{.config = config, .precision = lsfg::cache::Precision::high, .output = {w, h},
                                       .memory_budget_bytes = kBudget};
        backend::Rejection why;
        if (!backend::accept(cache, request, plan, why)) {
            LOGE("frame generation: not at %ux%u: %.*s (%llu of %llu)", w, h, int(why.reason.size()), why.reason.data(),
                 (unsigned long long)why.observed, (unsigned long long)why.allowed);
            return false;
        }
        if (plan.max_scratch_bytes_per_warp > kScratchPerWarp) {
            LOGE("frame generation: the shaders want %u bytes of scratch", plan.max_scratch_bytes_per_warp);
            return false;
        }
        if (Failed(backend::describe(cache.graph, descriptors), "descriptors")) return false;

        backend::Arena arena;
        std::vector<DkImageLayout> layouts(plan.images.size());
        std::vector<uint32_t> at;
        generated = UINT32_MAX;
        for (size_t i = 0; i < layouts.size(); i++) {
            const auto& im = plan.images[i];
            DkImageLayoutMaker m;
            dkImageLayoutMakerDefaults(&m, device.device());
            m.format = im.format == graph::Format::rgba8 ? DkImageFormat_RGBA8_Unorm
                       : im.format == graph::Format::r8  ? DkImageFormat_R8_Unorm
                                                         : DkImageFormat_RGBA16_Float;
            m.flags = DkImageFlags_UsageLoadStore;
            // the game's picture is drawn straight into these
            if (im.role == graph::ImageRole::history) m.flags |= DkImageFlags_UsageRender;
            m.dimensions[0] = im.extent.width;
            m.dimensions[1] = im.extent.height;
            dk::FixTileSize(m, im.extent.height);
            dkImageLayoutInitialize(&layouts[i], &m);
            at.push_back(arena.place(dkImageLayoutGetSize(&layouts[i]), dkImageLayoutGetAlignment(&layouts[i])));
            if (im.role == graph::ImageRole::generated) generated = uint32_t(i);
        }
        if (arena.overflowed() || arena.block_size() > kBudget || generated == UINT32_MAX || layouts.size() < 3 ||
            plan.images[0].role != graph::ImageRole::history || plan.images[1].role != graph::ImageRole::history) {
            LOGE("frame generation: unexpected images");
            return false;
        }
        image_memory = device.CreateBlock(
            arena.block_size(), DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | DkMemBlockFlags_ZeroFillInit,
            "frame generation images");
        constexpr uint32_t kTable = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        const uint32_t table_bytes = (descriptors.image_descriptors + backend::sampler_descriptor_count) * 32;
        tables = device.CreateBlock(table_bytes, kTable, "frame generation descriptors");
        if (plan.uniform_buffers)
            uniforms = device.CreateBlock(plan.uniform_buffers * backend::uniform_buffer_stride, kTable,
                                          "frame generation constants");
        if (!image_memory || !tables || (plan.uniform_buffers && !uniforms)) return false;

        images.resize(layouts.size());
        auto* table = static_cast<DkImageDescriptor*>(dkMemBlockGetCpuAddr(tables));
        std::memset(static_cast<void*>(table), 0, table_bytes);
        for (size_t i = 0; i < images.size(); i++) {
            dkImageInitialize(&images[i], &layouts[i], image_memory, at[i]);
            DkImageView v;
            dkImageViewDefaults(&v, &images[i]);
            const auto& d = descriptors.images[i];
            if (d.sampled != backend::no_descriptor) dkImageDescriptorInitialize(&table[d.sampled], &v, false, false);
            if (d.storage != backend::no_descriptor) dkImageDescriptorInitialize(&table[d.storage], &v, true, false);
        }
        auto* samplers = reinterpret_cast<DkSamplerDescriptor*>(table + descriptors.image_descriptors);
        for (uint32_t i = 0; i < backend::sampler_descriptor_count; i++) {
            DkSampler s;
            dkSamplerDefaults(&s);
            s.minFilter = s.magFilter = DkFilter_Linear;
            s.mipFilter = DkMipFilter_Linear;
            const bool edge = i == uint32_t(graph::Sampler::edge) || i == backend::introduced_sampler;
            for (auto& wrap : s.wrapMode) wrap = edge ? DkWrapMode_ClampToEdge : DkWrapMode_ClampToBorder;
            if (i == uint32_t(graph::Sampler::border_white))
                for (auto& c : s.borderColor) c.value_f = 1.0f;
            dkSamplerDescriptorInitialize(&samplers[i], &s);
        }
        for (uint32_t i = 0; i < plan.uniform_buffers; i++) {
            const auto c = graph::constant_buffer(i, config);
            std::memcpy(static_cast<uint8_t*>(dkMemBlockGetCpuAddr(uniforms)) + i * backend::uniform_buffer_stride, &c, sizeof(c));
        }
        width = w;
        height = h;
        phase = warmup = 0;
        fresh = true;
        LOGR("frame generation: ready at %ux%u: %zu images in %u KB, %u bytes scratch a warp", w, h, images.size(),
             arena.block_size() >> 10, plan.max_scratch_bytes_per_warp);
        return true;
    }

    bool Dispatch(DkCmdBuf cb, uint32_t dispatch) {
        backend::DispatchBinding b;
        if (Failed(backend::bind(cache, plan, descriptors, dispatch, phase, b), "a dispatch")) return false;
        std::array<DkResHandle, backend::max_texture_slots> textures{};
        std::array<DkResHandle, backend::max_storage_slots> storages{};
        uint32_t nt = 0, ns = 0;
        for (uint32_t i = 0; i < b.texture_count; i++) {
            const auto& t = b.textures[i];
            textures[t.slot] = dkMakeTextureHandle(t.descriptor, t.sampler);
            nt = std::max(nt, t.slot + 1);
        }
        for (uint32_t i = 0; i < b.storage_count; i++) {
            storages[b.storages[i].slot] = dkMakeImageHandle(b.storages[i].descriptor);
            ns = std::max(ns, b.storages[i].slot + 1);
        }
        const DkShader* shader = &shaders[b.pass];
        dkCmdBufBindShaders(cb, DkStageFlag_Compute, &shader, 1);
        if (nt) dkCmdBufBindTextures(cb, DkStage_Compute, 0, textures.data(), nt);
        if (ns) dkCmdBufBindImages(cb, DkStage_Compute, 0, storages.data(), ns);
        if (b.uniform_slot != backend::no_slot)
            dkCmdBufBindUniformBuffer(cb, DkStage_Compute, b.uniform_slot,
                                      dkMemBlockGetGpuAddr(uniforms) + b.uniform_buffer * backend::uniform_buffer_stride,
                                      backend::uniform_buffer_stride);
        dkCmdBufDispatchCompute(cb, b.groups_x, b.groups_y, 1);
        return true;
    }

    bool Record(DkCmdBuf cb) {
        const uint32_t stages = warmup + 1 > schedule.warmup_frames ? count : 0;
        const DkGpuAddr table = dkMemBlockGetGpuAddr(tables);
        dkCmdBufBindImageDescriptorSet(cb, table, descriptors.image_descriptors);
        dkCmdBufBindSamplerDescriptorSet(cb, table + descriptors.image_descriptors * sizeof(DkImageDescriptor),
                                         backend::sampler_descriptor_count);
        dkCmdBufBarrier(cb, DkBarrier_Full,
                        DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | (fresh ? DkInvalidateFlags_Shader : 0));
        fresh = false;
        bool wait = false, invalidate = false;
        for (const auto& step : waves[phase]) {
            wait |= step.wait;
            invalidate |= step.wait && step.invalidate;
            // the first stage always runs: it keeps the motion's history. The others make the picture
            if (cache.graph.dispatches[step.dispatch].stage > stages) continue;
            if (wait) dkCmdBufBarrier(cb, DkBarrier_Primitives, invalidate ? DkInvalidateFlags_Image : 0);
            wait = invalidate = false;
            if (!Dispatch(cb, step.dispatch)) return false;
        }
        dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
        phase = (phase + 1) % schedule.cycle;
        warmup++;
        return stages > 0;
    }
};

// ----

FrameGen::FrameGen() = default;
FrameGen::~FrameGen() { StopPrepare(); }

bool FrameGen::Find(const std::string& folder) {
    cache_ = folder + "/deko3d";
    for (const std::string& path : {folder + "/Lossless.dll", std::string("sdmc:/config/lsfg/Lossless.dll")}) {
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) continue;
        std::fclose(f);
        dll_ = path;
        LOGR("frame generation: %s found", path.c_str());
        return true;
    }
    LOGR("frame generation: no Lossless.dll in %s, not available", folder.c_str());
    return false;
}

void FrameGen::Init(dk::Device& device, Compile compile) {
    device_ = &device;
    compile_ = std::move(compile);
}

void FrameGen::StartPrepare() {
    prepare_ = std::make_unique<Prepare>();
    prepare_->dll = dll_;
    prepare_->root = cache_;
    prepare_->compile = compile_;
    if (R_SUCCEEDED(threadCreate(&prepare_->thread, Prepare::Run, prepare_.get(), nullptr, 4u << 20, 0x3B, -2))) {
        if (R_SUCCEEDED(threadStart(&prepare_->thread))) return;
        threadClose(&prepare_->thread);
    }
    LOGE("frame generation: its thread could not start");
    prepare_.reset();
    failed_ = true;
}

void FrameGen::StopPrepare() {
    if (!prepare_) return;
    prepare_->cancel.store(true, std::memory_order_release);
    threadWaitForExit(&prepare_->thread);
    threadClose(&prepare_->thread);
    prepare_.reset();
}

// the preparation's end: the shaders go to the GPU
void FrameGen::Poll() {
    if (!prepare_->done.load(std::memory_order_acquire)) return;
    const bool ok = prepare_->ok;
    auto session = std::make_unique<Session>(*device_);
    session->cache = std::move(prepare_->cache);
    StopPrepare();
    if (ok && session->LoadShaders()) session_ = std::move(session);
    else failed_ = true;
}

const DkImage* FrameGen::Begin(bool on, uint32_t w, uint32_t h) {
    if (!found() || !device_) return nullptr;
    if (on != on_) {
        on_ = on;
        failed_ = false;  // switched on again: another try
        LOGR("frame generation %s", on ? "on" : "off");
        if (session_) session_->pace.Reset(), session_->warmup = 0;
    }
    running_ = false;
    if (prepare_) Poll();
    if (!on || failed_ || prepare_) return nullptr;
    if (!session_) {
        StartPrepare();
        return nullptr;
    }
    if (session_->width != w || session_->height != h) {
        if (!session_->MakeImages(w, h)) {
            failed_ = true;
            return nullptr;
        }
        serial_++;
    }
    running_ = true;
    const SwitchLSFGFramePlan plan = session_->pace.Evaluate(double(dk::NowNs()) * 1e-9, true, true, 0, false);
    if (plan.resetHistory || !plan.updateHistory) session_->warmup = 0;
    if (!plan.updateHistory) return nullptr;
    session_->count = std::min(plan.count, 1u);
    return &session_->images[current()];
}

bool FrameGen::Record(DkCmdBuf cb) { return session_->Record(cb); }
uint32_t FrameGen::current() const { return session_->phase % graph::history_image_count; }
const DkImage& FrameGen::Shown(uint32_t i) const { return session_->images[i < 2 ? i : session_->generated]; }
