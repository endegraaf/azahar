// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include "common/common_types.h"
#include "video_core/renderer_vulkan/vk_common.h"

VK_DEFINE_HANDLE(VmaAllocation)

namespace Vulkan {

class Instance;
class Scheduler;
struct Frame;

/// Open-source built-in Vulkan frame generator (hierarchical optical flow & motion blend).
/// Operates on post-DrawScreens frames to synthesize midpoint frames between 30 FPS 3DS updates.
class FrameGenVulkan {
public:
    static constexpr u32 PYRAMID_LEVELS = 3; // 1/2, 1/4, 1/8 resolution

    explicit FrameGenVulkan(const Instance& instance, Scheduler& scheduler,
                            vk::RenderPass present_renderpass);
    ~FrameGenVulkan();

    FrameGenVulkan(const FrameGenVulkan&) = delete;
    FrameGenVulkan& operator=(const FrameGenVulkan&) = delete;

    /// Records GPU copy + optical-flow/synthesis into `frame` for a newly rendered real game frame.
    /// `mode`: 1 = Optical Flow (Quality), 2 = Optical Flow (Fast), 3 = Motion Blend.
    /// Returns true if an interpolated midpoint frame was written to `frame` (so the caller should
    /// present the stored real frame on the next duplicate 60 Hz tick).
    bool OnNewRealFrame(Frame* frame, vk::RenderPass renderpass, vk::Format format, u32 mode);

    /// Draws the most recently stored real game frame into `frame` (passthrough).
    /// Returns false if stored history doesn't match `frame`'s dimensions.
    bool PresentRealFrame(Frame* frame, vk::RenderPass renderpass);

    /// Invalidates frame history (e.g. when switching modes off or entering native 60 FPS passthrough).
    void InvalidateHistory() noexcept;

private:
    struct ImageResource {
        vk::Image image{};
        vk::ImageView view{};
        VmaAllocation allocation{};
        vk::ImageLayout layout = vk::ImageLayout::eUndefined;
        u32 width = 0;
        u32 height = 0;
    };

    void CompileShaders();
    void CreateLayoutsAndPipelines(vk::RenderPass present_renderpass);
    void EnsureResources(u32 width, u32 height, vk::Format format);
    void DestroyResources();
    void UpdateDescriptorSets();

    ImageResource CreateImage(u32 width, u32 height, vk::Format format, vk::ImageUsageFlags usage);
    void DestroyImage(ImageResource& res);

private:
    const Instance& instance;
    Scheduler& scheduler;

    vk::Sampler linear_sampler{};
    vk::ShaderModule luma_shader{};
    vk::ShaderModule flow_shader{};
    vk::ShaderModule present_vert_shader{};
    vk::ShaderModule present_frag_shader{};

    vk::DescriptorSetLayout luma_set_layout{};
    vk::DescriptorSetLayout flow_set_layout{};
    vk::DescriptorSetLayout present_set_layout{};
    vk::PipelineLayout luma_pipeline_layout{};
    vk::PipelineLayout flow_pipeline_layout{};
    vk::PipelineLayout present_pipeline_layout{};
    vk::Pipeline luma_pipeline{};
    vk::Pipeline flow_pipeline{};
    vk::Pipeline present_pipeline{};

    vk::DescriptorPool descriptor_pool{};
    std::array<std::array<vk::DescriptorSet, PYRAMID_LEVELS>, 2> luma_sets{};
    std::array<std::array<vk::DescriptorSet, PYRAMID_LEVELS>, 2> flow_sets{};
    // [curr_idx][flow_lvl_idx: 0 = level 0 (Quality), 1 = level 1 (Fast)]
    std::array<std::array<vk::DescriptorSet, 2>, 2> present_sets{};

    std::array<ImageResource, 2> history{};
    std::array<std::array<ImageResource, PYRAMID_LEVELS>, 2> luma{};
    std::array<ImageResource, PYRAMID_LEVELS> flow{};

    u32 res_width = 0;
    u32 res_height = 0;
    vk::Format res_format = vk::Format::eUndefined;

    u32 curr_slot = 0;
    bool has_valid_curr = false;
    bool has_valid_prev = false;
    bool has_valid_luma[2]{false, false};
};

} // namespace Vulkan
