// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>

#include "common/common_types.h"
#include "common/math_util.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"

VK_DEFINE_HANDLE(VmaAllocation)

namespace Vulkan {

class Instance;
class Scheduler;
class RenderManager;
class DescriptorUpdateQueue;

/**
 * Built-in, open-source frame interpolation for the presenter.
 *
 * Each game frame is copied out of the rasterizer cache into a small history. Motion between the
 * last two game frames is estimated per screen with hierarchical symmetric block matching on
 * native-resolution luma, then in-between frames are synthesized by warping both frames along
 * that field. Everything runs in compute shaders on the presentation command buffer.
 */
class FrameInterpolator {
public:
    static constexpr u32 NUM_SCREENS = 3;
    static constexpr u32 NUM_LEVELS = 4;

    struct ScreenInput {
        vk::ImageView view;              ///< Rasterizer surface currently displayed
        Common::Rectangle<f32> texcoords; ///< Sub-rect of the surface (renderer conventions)
        u32 native_width;                ///< Framebuffer size in 3DS pixels
        u32 native_height;
        u32 scale;                       ///< Resolution scale factor
    };

    explicit FrameInterpolator(const Instance& instance, Scheduler& scheduler,
                               RenderManager& renderpass_cache, DescriptorUpdateQueue& update_queue);
    ~FrameInterpolator();

    FrameInterpolator(const FrameInterpolator&) = delete;
    FrameInterpolator& operator=(const FrameInterpolator&) = delete;

    /// Captures a new game frame for every screen and estimates motion from the previous one.
    void PushFrame(const std::array<ScreenInput, NUM_SCREENS>& inputs);

    /// Synthesizes the in-between image at time t (0 = previous frame, 1 = current frame).
    void Synthesize(float t);

    /// True once at least one frame has been captured.
    [[nodiscard]] bool HasFrame() const {
        return frames_captured >= 1;
    }

    /// True once two frames of compatible size have been captured.
    [[nodiscard]] bool CanInterpolate() const {
        return frames_captured >= 2;
    }

    /// Drops the history (e.g. after a resolution change or when the feature is toggled).
    void Reset() {
        frames_captured = 0;
    }

    [[nodiscard]] vk::ImageView CurrentView(u32 screen) const;
    [[nodiscard]] vk::ImageView OutputView(u32 screen) const;

private:
    struct Image {
        vk::Image image{};
        vk::ImageView view{};
        VmaAllocation allocation{};
        u32 width = 0;
        u32 height = 0;
    };

    struct ScreenResources {
        u32 width = 0; ///< Full-resolution size
        u32 height = 0;
        u32 native_width = 0; ///< Analysis level 0 size
        u32 native_height = 0;
        std::array<Image, 2> color;
        std::array<std::array<Image, NUM_LEVELS>, 2> luma;
        std::array<Image, NUM_LEVELS> field;
        Image field_smooth;
        Image output;
    };

    struct PushData {
        std::array<f32, 4> p0;
        std::array<f32, 4> p1;
        std::array<s32, 4> i0;
        std::array<s32, 4> i1;
    };

    enum Pass : u32 { Capture, Luma, Downsample, Search, Smooth, Synth, NumPasses };

    void EnsureResources(u32 screen, const ScreenInput& input);
    void DestroyResources(ScreenResources& res);
    Image CreateImage(u32 width, u32 height, vk::Format format);
    void DestroyImage(Image& image);

    void Dispatch(Pass pass, vk::ImageView a, vk::ImageView b, vk::ImageView c, vk::ImageView out,
                  u32 width, u32 height, const PushData& push, bool linear = true);
    void ComputeBarrier();

private:
    const Instance& instance;
    Scheduler& scheduler;
    RenderManager& renderpass_cache;
    DescriptorUpdateQueue& update_queue;

    DescriptorHeap descriptor_heap;
    vk::UniquePipelineLayout pipeline_layout;
    std::array<vk::ShaderModule, NumPasses> shaders{};
    std::array<vk::Pipeline, NumPasses> pipelines{};
    vk::Sampler linear_sampler{};
    vk::Sampler nearest_sampler{};

    std::array<ScreenResources, NUM_SCREENS> screens{};
    u32 current = 0;
    u32 frames_captured = 0;
};

} // namespace Vulkan
