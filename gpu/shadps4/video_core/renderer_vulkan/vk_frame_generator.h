// SPDX-License-Identifier: GPL-2.0-or-later
// ps4rt: Native Vulkan AMD FSR 3.1 Frame Generation (Optical Flow + Frame Interpolation)
// via FireBurn/FSR-Vulkan portable C API.

#pragma once

#include <chrono>
#include <cstdint>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_temporal_upscaler.h"
#include "video_core/texture_cache/image.h"

struct FfxVkPortableFrameGenerationContext;

namespace Vulkan {

class Instance;
class Scheduler;

class FrameGenerator {
public:
    struct RecordResult {
        bool dispatched = false;
        bool reset = false;
    };

    FrameGenerator(const Instance& instance, Scheduler& scheduler);
    ~FrameGenerator();

    [[nodiscard]] bool IsSupported() const noexcept {
        return supported;
    }

    /// Selects a valid STORAGE + SAMPLED + TRANSFER_SRC format for the interpolated output image.
    [[nodiscard]] vk::Format OutputFormat(bool is_hdr) const noexcept;

    /// Records Optical Flow + Frame Interpolation Prepare + Dispatch into `cmdbuf`.
    /// `current_image` must be in eGeneral layout and have SAMPLED | TRANSFER_SRC usage.
    /// `output_image` must have SAMPLED | STORAGE | TRANSFER_SRC usage and format OutputFormat(is_hdr).
    RecordResult Record(vk::CommandBuffer cmdbuf, const TemporalUpscaler::FrameGenInputs& inputs,
                        vk::Image current_image, vk::Format current_format, u32 display_width,
                        u32 display_height, bool is_hdr, vk::Image output_image,
                        vk::Format output_format);

    /// Called when a frame has no 3D scene (menu, loading, FMV) so history resets on resume.
    void OnSkippedFrame();

    /// Releases FidelityFX context and staging resources when Frame Generation is disabled.
    void Shutdown();

private:
    bool EnsureContext(u32 render_w, u32 render_h, u32 display_w, u32 display_h,
                       vk::Format src_format, vk::Format out_format, bool depth_inverted);
    bool EnsureHudlessStaging(u32 display_w, u32 display_h, vk::Format src_format);
    bool EnsureOpticalFlowDummyInputs(vk::CommandBuffer cmdbuf, u32 render_w, u32 render_h);

    const Instance& instance;
    Scheduler& scheduler;
    FfxVkPortableFrameGenerationContext* context = nullptr;

    bool supported = false;
    bool failed = false;
    bool needs_reset = true;
    bool announced = false;
    bool last_of_only = false;

    u32 ctx_render_w = 0;
    u32 ctx_render_h = 0;
    u32 ctx_display_w = 0;
    u32 ctx_display_h = 0;
    vk::Format ctx_src_format = vk::Format::eUndefined;
    vk::Format ctx_out_format = vk::Format::eUndefined;
    bool ctx_depth_inverted = false;

    VideoCore::UniqueImage hudless_staging;
    u32 hudless_staging_w = 0;
    u32 hudless_staging_h = 0;
    vk::Format hudless_staging_format = vk::Format::eUndefined;

    VideoCore::UniqueImage dummy_depth;
    VideoCore::UniqueImage dummy_motion;
    u32 dummy_w = 0;
    u32 dummy_h = 0;
    bool dummy_initialized = false;

    u64 frame_id = 0;
    std::chrono::steady_clock::time_point last_frame{};
};

} // namespace Vulkan
