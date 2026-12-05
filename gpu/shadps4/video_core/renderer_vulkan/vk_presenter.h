// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>

#include <condition_variable>

#include "core/libraries/videoout/buffer.h"
#include "video_core/renderer_vulkan/host_passes/fsr_pass.h"
#include "video_core/renderer_vulkan/host_passes/pp_pass.h"
#include "video_core/renderer_vulkan/vk_frame_generation.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_sr_output.h"
#include "video_core/renderer_vulkan/vk_stereo.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Frontend {
class WindowSDL;
}

namespace AmdGpu {
struct Liverpool;
}

namespace Vulkan {

struct Frame {
    u32 width;
    u32 height;
    VmaAllocation allocation;
    vk::Image image;
    vk::ImageView image_view;
    vk::Fence present_done;
    vk::Semaphore ready_semaphore;
    u64 ready_tick;
    bool is_hdr{false};
    u8 id{};

    /// bbport: frame generation: frames between the previous game frame and this one,
    /// presented before it (FrameGenerator), the first `generated_count` of them.
    struct Generated {
        VmaAllocation allocation{};
        vk::Image image{};
        vk::ImageView view{};
    };
    std::array<Generated, FrameGenerator::MaxGenerated> generated{};
    u32 generated_count{};
};

enum SchedulerType {
    Draw,
    Present,
    CpuFlip,
};

class Rasterizer;

class Presenter {
public:
    Presenter(Frontend::WindowSDL& window, AmdGpu::Liverpool* liverpool);
    ~Presenter();

    HostPasses::PostProcessingPass::Settings& GetPPSettingsRef() {
        return pp_settings;
    }

    HostPasses::FsrPass::Settings& GetFsrSettingsRef() {
        return fsr_settings;
    }

    Frontend::WindowSDL& GetWindow() const {
        return window;
    }

    Rasterizer& GetRasterizer() const {
        return *rasterizer.get();
    }

    bool IsHDRSupported() const {
        return swapchain.HasHDR();
    }

    void SetHDR(bool enable) {
        if (!IsHDRSupported()) {
            return;
        }
        swapchain.SetHDR(enable);
        pp_settings.hdr = enable ? 1 : 0;
    }

    VideoCore::Image& RegisterVideoOutSurface(
        const Libraries::VideoOut::BufferAttributeGroup& attribute, VAddr cpu_address) {
        vo_buffers_addr.emplace_back(cpu_address);
        auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
        const auto image_id = texture_cache.FindImage(desc);
        auto& image = texture_cache.GetImage(image_id);
        image.usage.vo_surface = 1u;
        return image;
    }

    bool IsVideoOutSurface(const AmdGpu::ColorBuffer& color_buffer) const;

    Frame* PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                        VAddr cpu_address);

    Frame* PrepareBlankFrame(bool present_thread);

    void Present(Frame* frame, bool is_reusing_frame = false, bool is_game_frame = true);
    Frame* PrepareLastFrame();

private:
    Frame* GetRenderFrame();

    void RecreateFrame(Frame* frame, u32 width, u32 height);
    /// bbport: the images frame generation writes for `frame` (its size, made once).
    void EnsureGenerated(Frame* frame);
    void DestroyGenerated(Frame* frame);
    /// bbport: blits `image` (General layout) into a swapchain image with the overlay and
    /// presents it. `last`: the game frame itself, which also signals the frame's fence.
    /// False when the swapchain could not give an image.
    bool PresentImage(Frame* frame, vk::Image image, bool last, u64 latency_id = 0);

    void SetExpectedGameSize(s32 width, s32 height);

private:
    float expected_ratio{1920.0 / 1080.0f};
    u32 expected_frame_width{1920};
    u32 expected_frame_height{1080};

    Frontend::WindowSDL& window;
    Instance instance;
    HostPasses::FsrPass fsr_pass;
    HostPasses::FsrPass::Settings fsr_settings{};
    HostPasses::PostProcessingPass::Settings pp_settings{};
    HostPasses::PostProcessingPass pp_pass;
    AmdGpu::Liverpool* liverpool;
    Scheduler draw_scheduler;
    std::deque<u64> recent_frame_ticks; ///< bbport: BB_FRAMES_AHEAD bound (PrepareFrame)
    Scheduler present_scheduler;
    Scheduler flip_scheduler;
    Swapchain swapchain;
    Runtime runtime;
    std::unique_ptr<Rasterizer> rasterizer;
    VideoCore::TextureCache& texture_cache;
    vk::UniqueCommandPool command_pool;
    std::vector<Frame> present_frames;
    std::queue<Frame*> free_queue;
    Frame* last_submit_frame;
    std::mutex free_mutex;
    std::condition_variable free_cv;
    std::condition_variable_any frame_cv;
    std::vector<VAddr> vo_buffers_addr;
    /// bbport: frame generation, and the interval of the game's frames its frames are paced
    /// in (present thread).
    std::unique_ptr<FrameGenerator> frame_generator;
    /// The game's picture before its UI, through the same passes as the frame.
    Frame hudless_frame{};
    /// bbport: stereo 3D in one pass: the right eye (the display buffer's second layer) through
    /// the same passes as the frame, packed beside it (Stereo::ComposePair).
    Frame stereo_right_frame{};
    /// bbport: stereo 3D, the two eyes side by side in the frame (instead of frame generation).
    std::unique_ptr<Stereo> stereo;
    /// bbport: the side-by-side picture woven for an SR panel at the present (present thread).
    std::unique_ptr<SrOutput> sr_output;
    std::chrono::steady_clock::time_point last_game_present{};
    std::atomic<double> game_frame_ms{16.7}; ///< written by the present thread

    /// bbport diagnosis: BB_FRAME_LUMA_LOG=1: the mean brightness of every presented game frame
    /// (its left and right halves: the two eyes of a side-by-side picture) in the log, read back
    /// a few frames later without waiting, for finding brief dark frames without a screen
    /// recording (it works with the window covered). Present thread.
    struct LumaProbe {
        struct Slot {
            VkBuffer buffer{};
            VmaAllocation allocation{};
            void* mapped = nullptr;
            u64 tick = 0;
            u32 frame = 0;
            double time = 0.0;
            bool pending = false;
        };
        const char* name = "Frame luma"; ///< the log line's label
        const char* file_tag = "luma";   ///< the dump files' name
        vk::Image image{};
        VmaAllocation allocation{};
        std::array<Slot, 4> slots{};
        u32 next = 0;
        u32 frames = 0;
        bool failed = false;
        /// The last measured pictures (the small ones), so a sudden dark frame and the frame
        /// before it can be written out (BB_DUMP_DIR/<file_tag>_dip<n>_f<frame>_{prev,cur}.ppm).
        std::array<std::vector<u8>, 8> history{};
        std::array<u32, 8> history_frames{};
        std::array<double, 8> history_luma{};
        u32 history_count = 0;
        u32 dumps = 0;
    };
    LumaProbe luma_probe{};                                             ///< the frame as composed
    LumaProbe shown_probe{.name = "Frame shown", .file_tag = "shown"}; ///< the swapchain image as presented
    void RecordLumaProbe(LumaProbe& probe, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                         vk::Image source, u32 width, u32 height);
    void ConsumeLumaProbes(LumaProbe& probe, Scheduler& scheduler);
    void DestroyLumaProbe(LumaProbe& probe);
};

} // namespace Vulkan
