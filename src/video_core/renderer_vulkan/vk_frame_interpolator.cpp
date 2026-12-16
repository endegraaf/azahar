// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>

#include <fmt/format.h>

#include "common/assert.h"
#include "common/logging/log.h"
#include "video_core/host_shaders/vulkan_frame_interp_comp.h"
#include "video_core/renderer_vulkan/vk_descriptor_update_queue.h"
#include "video_core/renderer_vulkan/vk_frame_interpolator.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_render_manager.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

#include <vk_mem_alloc.h>

namespace Vulkan {

namespace {

constexpr u32 BLOCK = 8;
constexpr u32 GROUP = 8;

constexpr std::array<vk::DescriptorSetLayoutBinding, 4> BINDINGS = {{
    {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
    {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
    {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
    {3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
}};

constexpr vk::Format COLOR_FORMAT = vk::Format::eR8G8B8A8Unorm;
constexpr vk::Format LUMA_FORMAT = vk::Format::eR32Sfloat;
constexpr vk::Format FIELD_FORMAT = vk::Format::eR16G16B16A16Sfloat;

// Tuning. Thresholds are in [0, 1] color units, costs are mean absolute luma differences.
constexpr f32 COARSE_RADIUS = 3.0f;   ///< Exhaustive search radius at the coarsest level
constexpr f32 REFINE_RADIUS = 1.0f;   ///< Local refinement radius at finer levels
constexpr f32 ZERO_BIAS = 0.92f;      ///< Multiplier on the zero vector's cost (keeps HUDs still)
constexpr f32 MAGNITUDE_PENALTY = 0.0004f;
constexpr f32 FALLBACK_LOW = 0.08f;   ///< Below this disagreement, blend both warped frames
constexpr f32 FALLBACK_HIGH = 0.25f;  ///< Above this, use the temporally nearest frame only

u32 DivCeil(u32 value, u32 divisor) {
    return (value + divisor - 1) / divisor;
}

u32 LevelSize(u32 size, u32 level) {
    return std::max(1u, size >> level);
}

} // Anonymous namespace

FrameInterpolator::FrameInterpolator(const Instance& instance_, Scheduler& scheduler_,
                                     RenderManager& renderpass_cache_,
                                     DescriptorUpdateQueue& update_queue_)
    : instance{instance_}, scheduler{scheduler_}, renderpass_cache{renderpass_cache_},
      update_queue{update_queue_},
      descriptor_heap{instance, scheduler.GetMasterSemaphore(), BINDINGS, 256} {
    const vk::Device device = instance.GetDevice();

    const vk::PushConstantRange push_range = {
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(PushData),
    };
    const auto set_layout = descriptor_heap.Layout();
    pipeline_layout = device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    });

    for (u32 pass = 0; pass < NumPasses; ++pass) {
        const std::string preamble = fmt::format("#define FI_PASS {}\n", pass);
        shaders[pass] = Compile(HostShaders::VULKAN_FRAME_INTERP_COMP,
                                vk::ShaderStageFlagBits::eCompute, device, preamble);
        const vk::ComputePipelineCreateInfo info = {
            .stage =
                {
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = shaders[pass],
                    .pName = "main",
                },
            .layout = *pipeline_layout,
        };
        const auto result = device.createComputePipeline({}, info);
        ASSERT_MSG(result.result == vk::Result::eSuccess,
                   "Failed to create frame interpolation pipeline {}", pass);
        pipelines[pass] = result.value;
    }

    const auto make_sampler = [&](vk::Filter filter) {
        return device.createSampler({
            .magFilter = filter,
            .minFilter = filter,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxLod = 0.0f,
        });
    };
    linear_sampler = make_sampler(vk::Filter::eLinear);
    nearest_sampler = make_sampler(vk::Filter::eNearest);

    LOG_INFO(Render_Vulkan, "Built-in frame interpolation initialized");
}

FrameInterpolator::~FrameInterpolator() {
    const vk::Device device = instance.GetDevice();
    for (auto& res : screens) {
        DestroyResources(res);
    }
    for (u32 pass = 0; pass < NumPasses; ++pass) {
        device.destroyPipeline(pipelines[pass]);
        device.destroyShaderModule(shaders[pass]);
    }
    device.destroySampler(linear_sampler);
    device.destroySampler(nearest_sampler);
}

FrameInterpolator::Image FrameInterpolator::CreateImage(u32 width, u32 height,
                                                         vk::Format format) {
    Image result{.width = width, .height = height};

    const VkImageCreateInfo image_info = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    const VmaAllocationCreateInfo alloc_info = {
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };

    VkImage image{};
    const VkResult vk_result = vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info,
                                              &image, &result.allocation, nullptr);
    ASSERT_MSG(vk_result == VK_SUCCESS, "Failed to allocate frame interpolation image: {}",
               static_cast<s32>(vk_result));
    result.image = vk::Image{image};

    result.view = instance.GetDevice().createImageView({
        .image = result.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange =
            {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    });

    scheduler.Record([image = result.image](vk::CommandBuffer cmdbuf) {
        const vk::ImageMemoryBarrier barrier = {
            .srcAccessMask = vk::AccessFlagBits::eNone,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange =
                {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                               vk::PipelineStageFlagBits::eComputeShader |
                                   vk::PipelineStageFlagBits::eFragmentShader,
                               {}, {}, {}, barrier);
    });

    return result;
}

void FrameInterpolator::DestroyImage(Image& image) {
    if (!image.image) {
        return;
    }
    instance.GetDevice().destroyImageView(image.view);
    vmaDestroyImage(instance.GetAllocator(), static_cast<VkImage>(image.image), image.allocation);
    image = {};
}

void FrameInterpolator::DestroyResources(ScreenResources& res) {
    for (auto& image : res.color) {
        DestroyImage(image);
    }
    for (auto& levels : res.luma) {
        for (auto& image : levels) {
            DestroyImage(image);
        }
    }
    for (auto& image : res.field) {
        DestroyImage(image);
    }
    DestroyImage(res.field_smooth);
    DestroyImage(res.output);
    res.width = res.height = res.native_width = res.native_height = 0;
}

void FrameInterpolator::EnsureResources(u32 screen, const ScreenInput& input) {
    ScreenResources& res = screens[screen];
    const u32 width = input.native_width * input.scale;
    const u32 height = input.native_height * input.scale;
    if (res.width == width && res.height == height && res.native_width == input.native_width &&
        res.native_height == input.native_height) {
        return;
    }

    if (res.width != 0) {
        // Images may still be referenced by in-flight work.
        scheduler.Finish();
        DestroyResources(res);
    }

    LOG_INFO(Render_Vulkan, "Frame interpolation: screen {} at {}x{} (native {}x{})", screen,
             width, height, input.native_width, input.native_height);

    res.width = width;
    res.height = height;
    res.native_width = input.native_width;
    res.native_height = input.native_height;
    for (u32 i = 0; i < 2; ++i) {
        res.color[i] = CreateImage(width, height, COLOR_FORMAT);
        for (u32 level = 0; level < NUM_LEVELS; ++level) {
            res.luma[i][level] =
                CreateImage(LevelSize(input.native_width, level),
                            LevelSize(input.native_height, level), LUMA_FORMAT);
        }
    }
    for (u32 level = 0; level < NUM_LEVELS; ++level) {
        res.field[level] =
            CreateImage(DivCeil(LevelSize(input.native_width, level), BLOCK),
                        DivCeil(LevelSize(input.native_height, level), BLOCK), FIELD_FORMAT);
    }
    res.field_smooth = CreateImage(res.field[0].width, res.field[0].height, FIELD_FORMAT);
    res.output = CreateImage(width, height, COLOR_FORMAT);

    // Any size change invalidates the history of all screens.
    frames_captured = 0;
}

void FrameInterpolator::ComputeBarrier() {
    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier barrier = {
            .srcAccessMask = vk::AccessFlagBits::eShaderWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
                               vk::PipelineStageFlagBits::eComputeShader, {}, barrier, {}, {});
    });
}

void FrameInterpolator::Dispatch(Pass pass, vk::ImageView a, vk::ImageView b, vk::ImageView c,
                                 vk::ImageView out, u32 width, u32 height, const PushData& push,
                                 bool linear) {
    const vk::Sampler sampler = linear ? linear_sampler : nearest_sampler;
    const vk::DescriptorSet set = descriptor_heap.Commit();
    update_queue.AddImageSampler(set, 0, 0, a, sampler);
    update_queue.AddImageSampler(set, 1, 0, b, sampler);
    update_queue.AddImageSampler(set, 2, 0, c, sampler);
    update_queue.AddStorageImage(set, 3, out);

    scheduler.Record([this, pass, set, push, groups_x = DivCeil(width, GROUP),
                      groups_y = DivCeil(height, GROUP)](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipelines[pass]);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
        cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push),
                             &push);
        cmdbuf.dispatch(groups_x, groups_y, 1);
    });
    ComputeBarrier();
}

void FrameInterpolator::PushFrame(const std::array<ScreenInput, NUM_SCREENS>& inputs) {
    renderpass_cache.EndRendering();
    for (u32 i = 0; i < NUM_SCREENS; ++i) {
        EnsureResources(i, inputs[i]);
    }

    // Make rasterizer output visible to compute, and make sure the previous present pass is done
    // reading the images we are about to overwrite.
    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier barrier = {
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite |
                             vk::AccessFlagBits::eTransferWrite |
                             vk::AccessFlagBits::eShaderWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput |
                                   vk::PipelineStageFlagBits::eTransfer |
                                   vk::PipelineStageFlagBits::eFragmentShader |
                                   vk::PipelineStageFlagBits::eComputeShader,
                               vk::PipelineStageFlagBits::eComputeShader, {}, barrier, {}, {});
    });

    const u32 prev = current;
    current ^= 1;
    frames_captured = std::min(frames_captured + 1, 2u);

    for (u32 i = 0; i < NUM_SCREENS; ++i) {
        const ScreenInput& in = inputs[i];
        ScreenResources& res = screens[i];

        // Capture. Renderer texcoords store the width (u) bounds in top/bottom and the height (v)
        // bounds in left/right, because 3DS framebuffers are stored rotated.
        PushData push{};
        push.p0 = {in.texcoords.top, in.texcoords.bottom, in.texcoords.left, in.texcoords.right};
        push.i0 = {static_cast<s32>(res.width), static_cast<s32>(res.height), 0, 0};
        Dispatch(Capture, in.view, in.view, in.view, res.color[current].view, res.width,
                 res.height, push);

        // Luma pyramid.
        auto& luma = res.luma[current];
        push = {};
        push.i0 = {static_cast<s32>(luma[0].width), static_cast<s32>(luma[0].height), 0, 0};
        Dispatch(Luma, res.color[current].view, res.color[current].view, res.color[current].view,
                 luma[0].view, luma[0].width, luma[0].height, push);
        for (u32 level = 1; level < NUM_LEVELS; ++level) {
            push.i0 = {static_cast<s32>(luma[level].width), static_cast<s32>(luma[level].height),
                       0, 0};
            Dispatch(Downsample, luma[level - 1].view, luma[level - 1].view, luma[level - 1].view,
                     luma[level].view, luma[level].width, luma[level].height, push);
        }

        if (frames_captured < 2) {
            continue;
        }

        // Coarse-to-fine motion search.
        const auto& prev_luma = res.luma[prev];
        for (s32 level = NUM_LEVELS - 1; level >= 0; --level) {
            const bool coarsest = level == static_cast<s32>(NUM_LEVELS) - 1;
            const Image& field = res.field[level];
            const Image& parent = coarsest ? field : res.field[level + 1];
            push = {};
            push.p0 = {coarsest ? COARSE_RADIUS : REFINE_RADIUS, ZERO_BIAS, MAGNITUDE_PENALTY,
                       level == 0 ? 1.0f : 0.0f};
            push.i0 = {static_cast<s32>(luma[level].width), static_cast<s32>(luma[level].height),
                       static_cast<s32>(field.width), static_cast<s32>(field.height)};
            push.i1 = {static_cast<s32>(parent.width), static_cast<s32>(parent.height), level,
                       coarsest ? 1 : 0};
            // The parent field is only read on finer levels; bind the luma as a stand-in otherwise
            // so we never sample the image we are writing.
            Dispatch(Search, prev_luma[level].view, luma[level].view,
                     coarsest ? luma[level].view : parent.view, field.view, field.width,
                     field.height, push);
        }

        push = {};
        push.i0 = {static_cast<s32>(res.field[0].width), static_cast<s32>(res.field[0].height), 0,
                   0};
        Dispatch(Smooth, res.field[0].view, res.field[0].view, res.field[0].view,
                 res.field_smooth.view, res.field[0].width, res.field[0].height, push, false);
    }

    // Make the captured frames visible to the present pass.
    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier barrier = {
            .srcAccessMask = vk::AccessFlagBits::eShaderWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
                               vk::PipelineStageFlagBits::eFragmentShader, {}, barrier, {}, {});
    });
}

void FrameInterpolator::Synthesize(float t) {
    if (!CanInterpolate()) {
        return;
    }
    renderpass_cache.EndRendering();

    // The previous present pass may still be sampling the output images.
    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier barrier = {
            .srcAccessMask = vk::AccessFlagBits::eShaderWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eFragmentShader |
                                   vk::PipelineStageFlagBits::eComputeShader,
                               vk::PipelineStageFlagBits::eComputeShader, {}, barrier, {}, {});
    });

    const u32 prev = current ^ 1;
    for (u32 i = 0; i < NUM_SCREENS; ++i) {
        ScreenResources& res = screens[i];
        PushData push{};
        push.p0 = {t, FALLBACK_LOW, FALLBACK_HIGH, 0.0f};
        push.i0 = {static_cast<s32>(res.width), static_cast<s32>(res.height), 0, 0};
        push.i1 = {static_cast<s32>(res.native_width), static_cast<s32>(res.native_height),
                   static_cast<s32>(res.field_smooth.width),
                   static_cast<s32>(res.field_smooth.height)};
        Dispatch(Synth, res.color[prev].view, res.color[current].view, res.field_smooth.view,
                 res.output.view, res.width, res.height, push);
    }

    scheduler.Record([](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier barrier = {
            .srcAccessMask = vk::AccessFlagBits::eShaderWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
                               vk::PipelineStageFlagBits::eFragmentShader, {}, barrier, {}, {});
    });
}

vk::ImageView FrameInterpolator::CurrentView(u32 screen) const {
    return screens[screen].color[current].view;
}

vk::ImageView FrameInterpolator::OutputView(u32 screen) const {
    return screens[screen].output.view;
}

} // namespace Vulkan
