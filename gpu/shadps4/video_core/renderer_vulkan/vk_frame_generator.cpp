// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_frame_generator.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

#include "ffx_vk_portable.h"
#include "ps4rt_settings.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

namespace {

FfxVkPortableImage DescribeImage(vk::Image image, vk::Format format, u32 width, u32 height,
                                 vk::ImageUsageFlags usage, vk::ImageAspectFlags aspect,
                                 FfxVkPortableResourceState state) {
    FfxVkPortableImage out{};
    out.structSize = sizeof(out);
    out.image = static_cast<VkImage>(image);
    out.format = static_cast<VkFormat>(format);
    out.extent = {width, height};
    out.mipCount = 1;
    out.arrayLayers = 1;
    out.usage = static_cast<VkImageUsageFlags>(usage);
    out.aspect = static_cast<VkImageAspectFlags>(aspect);
    out.state = state;
    return out;
}

void PrintValidationIssues(const char* stage, u64 issues) {
    std::printf("FrameGen: %s validation issues:", stage);
    for (unsigned bit = 0; bit < 64; ++bit) {
        if (issues & (1ull << bit)) {
            std::printf(" %s", ffxVkPortableValidationIssueName(1ull << bit));
        }
    }
    std::printf("\n");
}

} // namespace

FrameGenerator::FrameGenerator(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {
    FfxVkPortableDeviceCapabilities caps{};
    caps.structSize = sizeof(caps);
    const FfxVkPortableResult res =
        ffxVkPortableQueryDeviceCapabilities(instance.GetPhysicalDevice(), &caps);
    supported = (res == FFX_VK_PORTABLE_OK && caps.fsr3ComputePrerequisites != VK_FALSE);
    auto& settings = Ps4RtSettings::Get();
    settings.frame_gen_supported = supported;
    if (!supported) {
        settings.frame_gen_problem = "FSR 3.1 Frame Generation requires unsupported Vulkan compute features.";
        std::printf("FrameGen: FSR 3.1 unavailable on this GPU\n");
    } else {
        settings.frame_gen_problem = nullptr;
        std::printf("FrameGen: FSR 3.1 available\n");
    }
}

FrameGenerator::~FrameGenerator() {
    Shutdown();
}

vk::Format FrameGenerator::OutputFormat(bool is_hdr) const noexcept {
    if (is_hdr) {
        const auto props =
            instance.GetPhysicalDevice().getFormatProperties(vk::Format::eA2B10G10R10UnormPack32);
        if ((props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eStorageImage) &&
            (props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eBlitSrc)) {
            return vk::Format::eA2B10G10R10UnormPack32;
        }
    }
    return vk::Format::eR8G8B8A8Unorm;
}

void FrameGenerator::Shutdown() {
    if (!context && !hudless_staging && !dummy_depth && !dummy_motion) {
        return;
    }
    scheduler.Finish();
    if (context) {
        ffxVkPortableFrameGenerationContextDestroy(context);
        context = nullptr;
    }
    hudless_staging.Destroy();
    hudless_staging_w = 0;
    hudless_staging_h = 0;
    hudless_staging_format = vk::Format::eUndefined;
    dummy_depth.Destroy();
    dummy_motion.Destroy();
    dummy_w = dummy_h = 0;
    dummy_initialized = false;
    ctx_render_w = ctx_render_h = 0;
    ctx_display_w = ctx_display_h = 0;
    ctx_src_format = vk::Format::eUndefined;
    ctx_out_format = vk::Format::eUndefined;
    needs_reset = true;
    failed = false;
    announced = false;
    Ps4RtSettings::Get().frame_gen_active = false;
}

void FrameGenerator::OnSkippedFrame() {
    needs_reset = true;
    Ps4RtSettings::Get().frame_gen_active = false;
}

bool FrameGenerator::EnsureHudlessStaging(u32 display_w, u32 display_h, vk::Format src_format) {
    if (hudless_staging && hudless_staging_w == display_w && hudless_staging_h == display_h &&
        hudless_staging_format == src_format) {
        return true;
    }
    scheduler.Finish();
    hudless_staging.Destroy();
    hudless_staging = VideoCore::UniqueImage(instance.GetDevice(), instance.GetAllocator());
    hudless_staging.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = src_format,
        .extent = {display_w, display_h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc |
                 vk::ImageUsageFlagBits::eTransferDst,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    hudless_staging_w = display_w;
    hudless_staging_h = display_h;
    hudless_staging_format = src_format;
    return true;
}

bool FrameGenerator::EnsureOpticalFlowDummyInputs(vk::CommandBuffer cmdbuf, u32 render_w,
                                                  u32 render_h) {
    if (dummy_depth && dummy_motion && dummy_w == render_w && dummy_h == render_h &&
        dummy_initialized) {
        return true;
    }
    if (!dummy_depth || !dummy_motion || dummy_w != render_w || dummy_h != render_h) {
        scheduler.Finish();
        dummy_depth.Destroy();
        dummy_motion.Destroy();
        dummy_depth = VideoCore::UniqueImage(instance.GetDevice(), instance.GetAllocator());
        dummy_depth.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR32Sfloat,
            .extent = {render_w, render_h, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        dummy_motion = VideoCore::UniqueImage(instance.GetDevice(), instance.GetAllocator());
        dummy_motion.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR16G16Sfloat,
            .extent = {render_w, render_h, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        dummy_w = render_w;
        dummy_h = render_h;
        dummy_initialized = false;
    }
    const vk::ImageSubresourceRange color_range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    const std::array<vk::ImageMemoryBarrier2, 2> to_clear{{
        {.srcStageMask = vk::PipelineStageFlagBits2::eNone,
         .srcAccessMask = vk::AccessFlagBits2::eNone,
         .dstStageMask = vk::PipelineStageFlagBits2::eClear,
         .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
         .oldLayout = vk::ImageLayout::eUndefined,
         .newLayout = vk::ImageLayout::eGeneral,
         .image = vk::Image(dummy_depth),
         .subresourceRange = color_range},
        {.srcStageMask = vk::PipelineStageFlagBits2::eNone,
         .srcAccessMask = vk::AccessFlagBits2::eNone,
         .dstStageMask = vk::PipelineStageFlagBits2::eClear,
         .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
         .oldLayout = vk::ImageLayout::eUndefined,
         .newLayout = vk::ImageLayout::eGeneral,
         .image = vk::Image(dummy_motion),
         .subresourceRange = color_range},
    }};
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(to_clear.size()),
                             .pImageMemoryBarriers = to_clear.data()});
    cmdbuf.clearColorImage(vk::Image(dummy_depth), vk::ImageLayout::eGeneral,
                           vk::ClearColorValue{std::array<float, 4>{1.0f, 0.0f, 0.0f, 0.0f}},
                           color_range);
    cmdbuf.clearColorImage(vk::Image(dummy_motion), vk::ImageLayout::eGeneral,
                           vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}},
                           color_range);
    const std::array<vk::ImageMemoryBarrier2, 2> to_read{{
        {.srcStageMask = vk::PipelineStageFlagBits2::eClear,
         .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
         .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
         .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
         .oldLayout = vk::ImageLayout::eGeneral,
         .newLayout = vk::ImageLayout::eGeneral,
         .image = vk::Image(dummy_depth),
         .subresourceRange = color_range},
        {.srcStageMask = vk::PipelineStageFlagBits2::eClear,
         .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
         .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
         .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
         .oldLayout = vk::ImageLayout::eGeneral,
         .newLayout = vk::ImageLayout::eGeneral,
         .image = vk::Image(dummy_motion),
         .subresourceRange = color_range},
    }};
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(to_read.size()),
                             .pImageMemoryBarriers = to_read.data()});
    dummy_initialized = true;
    return true;
}

bool FrameGenerator::EnsureContext(u32 render_w, u32 render_h, u32 display_w, u32 display_h,
                                   vk::Format src_format, vk::Format out_format,
                                   bool depth_inverted) {
    if (context && ctx_render_w == render_w && ctx_render_h == render_h &&
        ctx_display_w == display_w && ctx_display_h == display_h && ctx_src_format == src_format &&
        ctx_out_format == out_format && ctx_depth_inverted == depth_inverted) {
        return true;
    }

    scheduler.Finish();
    if (context) {
        ffxVkPortableFrameGenerationContextDestroy(context);
        context = nullptr;
    }

    FfxVkPortableDeviceInfo device_info{};
    device_info.structSize = sizeof(device_info);
    device_info.instance = instance.GetInstance();
    device_info.physicalDevice = instance.GetPhysicalDevice();
    device_info.device = instance.GetDevice();
    device_info.getDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    device_info.queue = instance.GetGraphicsQueue();
    device_info.queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex();
    device_info.shaderFloat16Enabled = instance.IsShaderFloat16Enabled();
    device_info.subgroupSizeControlEnabled = instance.IsSubgroupSizeControlEnabled();
    device_info.synchronization2Enabled = VK_TRUE;
    device_info.shaderStorageImageWriteWithoutFormatEnabled = VK_TRUE;

    FfxVkPortableFrameGenerationCreateInfo create_info{};
    create_info.structSize = sizeof(create_info);
    create_info.flags = depth_inverted ? FFX_VK_PORTABLE_CONTEXT_DEPTH_INVERTED : 0u;
    create_info.maxRenderSize = {render_w, render_h};
    create_info.displaySize = {display_w, display_h};
    create_info.interpolationSourceFormat = static_cast<VkFormat>(src_format);
    create_info.outputFormat = static_cast<VkFormat>(out_format);

    if (const u64 issues = ffxVkPortableValidateFrameGenerationCreateInfo(&create_info)) {
        PrintValidationIssues("create info", issues);
        Ps4RtSettings::Get().frame_gen_problem = "FSR 3.1 Frame Generation create info invalid.";
        failed = true;
        return false;
    }

    const FfxVkPortableResult result =
        ffxVkPortableFrameGenerationContextCreate(&device_info, &create_info, &context);
    if (result != FFX_VK_PORTABLE_OK) {
        std::printf("FrameGen: FSR 3.1 context creation failed (%d)\n", int(result));
        Ps4RtSettings::Get().frame_gen_problem = "FSR 3.1 Frame Generation context creation failed.";
        context = nullptr;
        failed = true;
        return false;
    }

    ctx_render_w = render_w;
    ctx_render_h = render_h;
    ctx_display_w = display_w;
    ctx_display_h = display_h;
    ctx_src_format = src_format;
    ctx_out_format = out_format;
    ctx_depth_inverted = depth_inverted;
    needs_reset = true;
    failed = false;
    announced = false;
    Ps4RtSettings::Get().frame_gen_problem = nullptr;
    return true;
}

FrameGenerator::RecordResult FrameGenerator::Record(
    vk::CommandBuffer cmdbuf, const TemporalUpscaler::FrameGenInputs& inputs,
    vk::Image current_image, vk::Format current_format, u32 display_width, u32 display_height,
    bool is_hdr, vk::Image output_image, vk::Format output_format) {
    RecordResult out{};
    if (!supported || failed || !inputs.valid || !inputs.depth_image || !inputs.motion_image ||
        !current_image || !output_image || display_width == 0 || display_height == 0) {
        OnSkippedFrame();
        return out;
    }

    if (inputs.render_width > display_width || inputs.render_height > display_height) {
        Ps4RtSettings::Get().frame_gen_problem =
            "Frame generation requires display size >= render size.";
        OnSkippedFrame();
        return out;
    }

    const bool of_only = Ps4RtSettings::Get().frame_gen_optical_flow_only.load();
    if (of_only != last_of_only) {
        last_of_only = of_only;
        needs_reset = true;
        announced = false;
    }

    const bool use_depth_inverted = of_only ? false : inputs.depth_inverted;
    if (!EnsureContext(inputs.render_width, inputs.render_height, display_width, display_height,
                       current_format, output_format, use_depth_inverted)) {
        OnSkippedFrame();
        return out;
    }

    if (of_only) {
        EnsureOpticalFlowDummyInputs(cmdbuf, inputs.render_width, inputs.render_height);
    }

    const auto now = std::chrono::steady_clock::now();
    float frame_ms = 33.333f;
    if (last_frame.time_since_epoch().count() != 0) {
        frame_ms =
            std::chrono::duration<float, std::milli>(now - last_frame).count();
        frame_ms = std::clamp(frame_ms, 1.0f, 100.0f);
    }
    last_frame = now;

    // Optional HUDless path: match format & display extent so Optical Flow and FI share the
    // exact same HUDless source image without distorting UI/subtitles.
    vk::Image hudless_src{};
    if (inputs.hudless_image && inputs.hudless_width > 0 && inputs.hudless_height > 0) {
        if (inputs.hudless_format == current_format && inputs.hudless_width == display_width &&
            inputs.hudless_height == display_height) {
            hudless_src = inputs.hudless_image;
        } else if (EnsureHudlessStaging(display_width, display_height, current_format)) {
            const vk::ImageMemoryBarrier2 to_dst{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eBlit,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = vk::Image(hudless_staging),
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_dst});
            const vk::ImageBlit blit_region{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                                         vk::Offset3D{s32(inputs.hudless_width),
                                                      s32(inputs.hudless_height), 1}},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .dstOffsets = std::array{vk::Offset3D{0, 0, 0},
                                         vk::Offset3D{s32(display_width), s32(display_height), 1}},
            };
            cmdbuf.blitImage(inputs.hudless_image, vk::ImageLayout::eGeneral,
                             vk::Image(hudless_staging), vk::ImageLayout::eGeneral, blit_region,
                             vk::Filter::eLinear);
            const vk::ImageMemoryBarrier2 to_read{
                .srcStageMask = vk::PipelineStageFlagBits2::eBlit,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = vk::Image(hudless_staging),
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
            hudless_src = vk::Image(hudless_staging);
        }
    }

    // Prepare barriers for currentColor and output_image.
    const std::array<vk::ImageMemoryBarrier2, 2> pre_barriers{{
        {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
         .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead,
         .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                         vk::PipelineStageFlagBits2::eTransfer,
         .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead,
         .oldLayout = vk::ImageLayout::eGeneral,
         .newLayout = vk::ImageLayout::eGeneral,
         .image = current_image,
         .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
        {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
         .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
         .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
         .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite |
                          vk::AccessFlagBits2::eShaderStorageRead,
         .oldLayout = vk::ImageLayout::eUndefined,
         .newLayout = vk::ImageLayout::eGeneral,
         .image = output_image,
         .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
    }};
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(pre_barriers.size()),
                             .pImageMemoryBarriers = pre_barriers.data()});

    const float cam_near = of_only ? 0.1f
                                   : (std::isfinite(inputs.near_plane) && inputs.near_plane > 0.0001f
                                          ? inputs.near_plane
                                          : 0.1f);
    const float cam_far = of_only ? 1000.0f
                                  : (std::isfinite(inputs.far_plane) && inputs.far_plane > cam_near + 0.01f
                                         ? inputs.far_plane
                                         : std::max(cam_near + 100.0f, 3000.0f));
    const float cam_fov = of_only ? 1.0f
                                  : (std::isfinite(inputs.vertical_fov) && inputs.vertical_fov > 0.05f &&
                                             inputs.vertical_fov < 3.0f
                                         ? inputs.vertical_fov
                                         : 1.0f);
    const FfxVkPortableTransferFunction transfer =
        is_hdr ? FFX_VK_PORTABLE_TRANSFER_FUNCTION_PQ : FFX_VK_PORTABLE_TRANSFER_FUNCTION_SRGB;
    const float min_lum = 0.0f;
    const float max_lum = is_hdr ? 1000.0f : 1.0f;
    const bool do_reset = needs_reset || inputs.reset;
    const u64 this_frame_id = ++frame_id;

    const auto src_usage = vk::ImageUsageFlagBits::eSampled |
                           vk::ImageUsageFlagBits::eTransferSrc |
                           vk::ImageUsageFlagBits::eTransferDst;
    const FfxVkPortableImage current_desc =
        DescribeImage(current_image, current_format, display_width, display_height, src_usage,
                      vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    FfxVkPortableImage hudless_desc{};
    hudless_desc.structSize = sizeof(hudless_desc);
    if (hudless_src) {
        hudless_desc = DescribeImage(hudless_src, current_format, display_width, display_height,
                                     src_usage, vk::ImageAspectFlagBits::eColor,
                                     FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    }
    const FfxVkPortableImage* interp_source = hudless_src ? &hudless_desc : &current_desc;

    FfxVkPortableFrameGenerationPrepareInfo prepare_info{};
    prepare_info.structSize = sizeof(prepare_info);
    prepare_info.commandBuffer = cmdbuf;
    if (of_only) {
        prepare_info.depth = DescribeImage(
            vk::Image(dummy_depth), vk::Format::eR32Sfloat, inputs.render_width, inputs.render_height,
            vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        prepare_info.motionVectors = DescribeImage(
            vk::Image(dummy_motion), vk::Format::eR16G16Sfloat, inputs.render_width,
            inputs.render_height,
            vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        prepare_info.jitterOffset = {0.0f, 0.0f};
        prepare_info.cameraPosition = {0.0f, 0.0f, 0.0f};
        prepare_info.cameraUp = {0.0f, 1.0f, 0.0f};
        prepare_info.cameraRight = {1.0f, 0.0f, 0.0f};
        prepare_info.cameraForward = {0.0f, 0.0f, 1.0f};
    } else {
        prepare_info.depth = DescribeImage(inputs.depth_image, inputs.depth_format, inputs.depth_width,
                                           inputs.depth_height, inputs.depth_usage,
                                           vk::ImageAspectFlagBits::eDepth,
                                           FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        prepare_info.motionVectors = DescribeImage(
            inputs.motion_image, vk::Format::eR16G16Sfloat, inputs.render_width, inputs.render_height,
            vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
            vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        prepare_info.jitterOffset = {inputs.jitter[0], inputs.jitter[1]};
        prepare_info.cameraPosition = {inputs.camera_basis.position[0],
                                       inputs.camera_basis.position[1],
                                       inputs.camera_basis.position[2]};
        prepare_info.cameraUp = {inputs.camera_basis.up[0], inputs.camera_basis.up[1],
                                 inputs.camera_basis.up[2]};
        prepare_info.cameraRight = {inputs.camera_basis.right[0], inputs.camera_basis.right[1],
                                    inputs.camera_basis.right[2]};
        prepare_info.cameraForward = {inputs.camera_basis.forward[0], inputs.camera_basis.forward[1],
                                      inputs.camera_basis.forward[2]};
    }
    prepare_info.renderSize = {inputs.render_width, inputs.render_height};
    prepare_info.motionVectorScale = {1.0f, 1.0f};
    prepare_info.frameTimeMilliseconds = frame_ms;
    prepare_info.cameraNear = cam_near;
    prepare_info.cameraFar = cam_far;
    prepare_info.cameraVerticalFovRadians = cam_fov;
    prepare_info.viewSpaceToMeters = 1.0f;
    prepare_info.minLuminance = min_lum;
    prepare_info.maxLuminance = max_lum;
    prepare_info.transferFunction = transfer;
    prepare_info.reset = do_reset ? VK_TRUE : VK_FALSE;
    prepare_info.frameId = this_frame_id;

    FfxVkPortableFrameGenerationCreateInfo create_info{};
    create_info.structSize = sizeof(create_info);
    create_info.flags = ctx_depth_inverted ? FFX_VK_PORTABLE_CONTEXT_DEPTH_INVERTED : 0u;
    create_info.maxRenderSize = {ctx_render_w, ctx_render_h};
    create_info.displaySize = {ctx_display_w, ctx_display_h};
    create_info.interpolationSourceFormat = static_cast<VkFormat>(ctx_src_format);
    create_info.outputFormat = static_cast<VkFormat>(ctx_out_format);

    if (const u64 issues =
            ffxVkPortableValidateFrameGenerationPrepareInfo(&create_info, &prepare_info)) {
        PrintValidationIssues("prepare", issues);
        OnSkippedFrame();
        return out;
    }

    FfxVkPortableResult res =
        ffxVkPortableFrameGenerationContextPrepare(context, &prepare_info, interp_source);
    if (res != FFX_VK_PORTABLE_OK) {
        std::printf("FrameGen: FSR 3.1 prepare failed (%d)\n", int(res));
        failed = true;
        Ps4RtSettings::Get().frame_gen_problem = "FSR 3.1 Frame Generation prepare failed.";
        OnSkippedFrame();
        return out;
    }

    FfxVkPortableFrameGenerationDispatchInfo dispatch_info{};
    dispatch_info.structSize = sizeof(dispatch_info);
    dispatch_info.commandBuffer = cmdbuf;
    dispatch_info.currentColor = current_desc;
    dispatch_info.hudlessColor = hudless_desc;
    dispatch_info.distortionField.structSize = sizeof(dispatch_info.distortionField);
    dispatch_info.output = DescribeImage(
        output_image, output_format, display_width, display_height,
        vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
            vk::ImageUsageFlagBits::eTransferSrc,
        vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatch_info.displaySize = {display_width, display_height};
    dispatch_info.interpolationRect = {0, 0, display_width, display_height};
    dispatch_info.frameTimeMilliseconds = frame_ms;
    dispatch_info.cameraNear = cam_near;
    dispatch_info.cameraFar = cam_far;
    dispatch_info.cameraVerticalFovRadians = cam_fov;
    dispatch_info.viewSpaceToMeters = 1.0f;
    dispatch_info.minLuminance = min_lum;
    dispatch_info.maxLuminance = max_lum;
    dispatch_info.transferFunction = transfer;
    dispatch_info.reset = do_reset ? VK_TRUE : VK_FALSE;
    dispatch_info.frameId = this_frame_id;

    if (const u64 issues =
            ffxVkPortableValidateFrameGenerationDispatchInfo(&create_info, &dispatch_info)) {
        PrintValidationIssues("dispatch", issues);
        OnSkippedFrame();
        return out;
    }

    res = ffxVkPortableFrameGenerationContextRecordDispatch(context, &dispatch_info);
    if (res != FFX_VK_PORTABLE_OK) {
        std::printf("FrameGen: FSR 3.1 dispatch failed (%d)\n", int(res));
        failed = true;
        Ps4RtSettings::Get().frame_gen_problem = "FSR 3.1 Frame Generation dispatch failed.";
        OnSkippedFrame();
        return out;
    }

    // Ensure both current_image and output_image are readable by the present thread's blit pass.
    const std::array<vk::ImageMemoryBarrier2, 2> post_barriers{{
        {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
         .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead,
         .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
         .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
         .oldLayout = vk::ImageLayout::eGeneral,
         .newLayout = vk::ImageLayout::eGeneral,
         .image = current_image,
         .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
        {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
         .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
         .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
         .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
         .oldLayout = vk::ImageLayout::eGeneral,
         .newLayout = vk::ImageLayout::eGeneral,
         .image = output_image,
         .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
    }};
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(post_barriers.size()),
                             .pImageMemoryBarriers = post_barriers.data()});

    if (!announced && !do_reset) {
        announced = true;
        std::printf("FrameGen: FSR 3.1 interpolating (%ux%u -> %ux%u, hudless=%s, mode=%s)\n",
                    inputs.render_width, inputs.render_height, display_width, display_height,
                    hudless_src ? "yes" : "no", of_only ? "optical-flow" : "camera-mv");
    }

    needs_reset = false;
    out.dispatched = true;
    out.reset = do_reset;
    Ps4RtSettings::Get().frame_gen_active = !do_reset;
    return out;
}

} // namespace Vulkan
