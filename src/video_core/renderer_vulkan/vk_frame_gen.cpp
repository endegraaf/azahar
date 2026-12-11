// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <array>

#include "common/logging/log.h"
#include "common/settings.h"
#include "video_core/host_shaders/full_screen_triangle_vert.h"
#include "video_core/host_shaders/vulkan_fg_flow_comp.h"
#include "video_core/host_shaders/vulkan_fg_luma_comp.h"
#include "video_core/host_shaders/vulkan_fg_present_frag.h"
#include "video_core/renderer_vulkan/vk_frame_gen.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_present_window.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

#include <vk_mem_alloc.h>

namespace Vulkan {

namespace {

struct LumaPushConstants {
    s32 dst_w;
    s32 dst_h;
    s32 is_rgb;
};

struct FlowPushConstants {
    s32 dst_w;
    s32 dst_h;
    s32 has_coarse;
    s32 search_radius;
};

struct PresentPushConstants {
    std::array<f32, 2> tex_scale;
    std::array<f32, 2> tex_offset;
    f32 alpha;
    s32 mode;
    std::array<f32, 2> inv_flow_size;
};

constexpr vk::ImageSubresourceRange COLOR_RANGE{
    .aspectMask = vk::ImageAspectFlagBits::eColor,
    .baseMipLevel = 0,
    .levelCount = 1,
    .baseArrayLayer = 0,
    .layerCount = 1,
};

void TransitionImage(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageLayout& current_layout,
                     vk::ImageLayout new_layout, vk::PipelineStageFlags src_stage,
                     vk::AccessFlags src_access, vk::PipelineStageFlags dst_stage,
                     vk::AccessFlags dst_access) {
    const vk::ImageMemoryBarrier barrier{
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
        .oldLayout = current_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = COLOR_RANGE,
    };
    cmdbuf.pipelineBarrier(src_stage, dst_stage, vk::DependencyFlagBits::eByRegion, {}, {},
                           barrier);
    current_layout = new_layout;
}

} // namespace

FrameGenVulkan::FrameGenVulkan(const Instance& instance_, Scheduler& scheduler_,
                               vk::RenderPass present_renderpass)
    : instance{instance_}, scheduler{scheduler_} {
    const vk::Device device = instance.GetDevice();

    const vk::SamplerCreateInfo sampler_info{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .anisotropyEnable = VK_FALSE,
        .compareEnable = VK_FALSE,
        .minLod = 0.0f,
        .maxLod = 0.0f,
        .borderColor = vk::BorderColor::eIntOpaqueBlack,
        .unnormalizedCoordinates = VK_FALSE,
    };
    linear_sampler = device.createSampler(sampler_info);

    CompileShaders();
    CreateLayoutsAndPipelines(present_renderpass);
}

FrameGenVulkan::~FrameGenVulkan() {
    scheduler.Finish();
#ifdef ENABLE_NCNN_RIFE
    DestroyRifeResources();
    rife.reset();
#endif
    DestroyResources();

    const vk::Device device = instance.GetDevice();
    if (descriptor_pool) {
        device.destroyDescriptorPool(descriptor_pool);
    }
    if (luma_pipeline) {
        device.destroyPipeline(luma_pipeline);
    }
    if (flow_pipeline) {
        device.destroyPipeline(flow_pipeline);
    }
    if (present_pipeline) {
        device.destroyPipeline(present_pipeline);
    }
    if (luma_pipeline_layout) {
        device.destroyPipelineLayout(luma_pipeline_layout);
    }
    if (flow_pipeline_layout) {
        device.destroyPipelineLayout(flow_pipeline_layout);
    }
    if (present_pipeline_layout) {
        device.destroyPipelineLayout(present_pipeline_layout);
    }
    if (luma_set_layout) {
        device.destroyDescriptorSetLayout(luma_set_layout);
    }
    if (flow_set_layout) {
        device.destroyDescriptorSetLayout(flow_set_layout);
    }
    if (present_set_layout) {
        device.destroyDescriptorSetLayout(present_set_layout);
    }
    if (luma_shader) {
        device.destroyShaderModule(luma_shader);
    }
    if (flow_shader) {
        device.destroyShaderModule(flow_shader);
    }
    if (present_vert_shader) {
        device.destroyShaderModule(present_vert_shader);
    }
    if (present_frag_shader) {
        device.destroyShaderModule(present_frag_shader);
    }
    if (linear_sampler) {
        device.destroySampler(linear_sampler);
    }
}

void FrameGenVulkan::CompileShaders() {
    const vk::Device device = instance.GetDevice();
    luma_shader =
        Compile(HostShaders::VULKAN_FG_LUMA_COMP, vk::ShaderStageFlagBits::eCompute, device);
    flow_shader =
        Compile(HostShaders::VULKAN_FG_FLOW_COMP, vk::ShaderStageFlagBits::eCompute, device);
    present_vert_shader =
        Compile(HostShaders::FULL_SCREEN_TRIANGLE_VERT, vk::ShaderStageFlagBits::eVertex, device);
    present_frag_shader =
        Compile(HostShaders::VULKAN_FG_PRESENT_FRAG, vk::ShaderStageFlagBits::eFragment, device);
}

void FrameGenVulkan::CreateLayoutsAndPipelines(vk::RenderPass present_renderpass) {
    const vk::Device device = instance.GetDevice();

    // Luma downsample layout
    const std::array<vk::DescriptorSetLayoutBinding, 2> luma_bindings{{
        {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
        {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
    }};
    luma_set_layout = device.createDescriptorSetLayout({
        .bindingCount = static_cast<u32>(luma_bindings.size()),
        .pBindings = luma_bindings.data(),
    });
    const vk::PushConstantRange luma_pc{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(LumaPushConstants),
    };
    luma_pipeline_layout = device.createPipelineLayout({
        .setLayoutCount = 1,
        .pSetLayouts = &luma_set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &luma_pc,
    });

    // Optical flow layout
    const std::array<vk::DescriptorSetLayoutBinding, 4> flow_bindings{{
        {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
        {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
        {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
        {3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
    }};
    flow_set_layout = device.createDescriptorSetLayout({
        .bindingCount = static_cast<u32>(flow_bindings.size()),
        .pBindings = flow_bindings.data(),
    });
    const vk::PushConstantRange flow_pc{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(FlowPushConstants),
    };
    flow_pipeline_layout = device.createPipelineLayout({
        .setLayoutCount = 1,
        .pSetLayouts = &flow_set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &flow_pc,
    });

    // Present synthesis layout
    const std::array<vk::DescriptorSetLayoutBinding, 3> present_bindings{{
        {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
        {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
        {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
    }};
    present_set_layout = device.createDescriptorSetLayout({
        .bindingCount = static_cast<u32>(present_bindings.size()),
        .pBindings = present_bindings.data(),
    });
    const vk::PushConstantRange present_pc{
        .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
        .offset = 0,
        .size = sizeof(PresentPushConstants),
    };
    present_pipeline_layout = device.createPipelineLayout({
        .setLayoutCount = 1,
        .pSetLayouts = &present_set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &present_pc,
    });

    // Compute pipelines
    luma_pipeline = device
                        .createComputePipeline(
                            {},
                            vk::ComputePipelineCreateInfo{
                                .stage =
                                    {
                                        .stage = vk::ShaderStageFlagBits::eCompute,
                                        .module = luma_shader,
                                        .pName = "main",
                                    },
                                .layout = luma_pipeline_layout,
                            })
                        .value;

    flow_pipeline = device
                        .createComputePipeline(
                            {},
                            vk::ComputePipelineCreateInfo{
                                .stage =
                                    {
                                        .stage = vk::ShaderStageFlagBits::eCompute,
                                        .module = flow_shader,
                                        .pName = "main",
                                    },
                                .layout = flow_pipeline_layout,
                            })
                        .value;

    // Graphics synthesis pipeline targeting present_renderpass
    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = present_vert_shader,
            .pName = "main",
        },
        {
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = present_frag_shader,
            .pName = "main",
        },
    }};
    const vk::PipelineVertexInputStateCreateInfo vertex_input{};
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
        .topology = vk::PrimitiveTopology::eTriangleList,
        .primitiveRestartEnable = VK_FALSE,
    };
    const vk::PipelineViewportStateCreateInfo viewport_state{
        .viewportCount = 1,
        .scissorCount = 1,
    };
    const vk::PipelineRasterizationStateCreateInfo rasterizer_state{
        .depthClampEnable = VK_FALSE,
        .rasterizerDiscardEnable = VK_FALSE,
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eClockwise,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo multisample_state{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineColorBlendAttachmentState blend_attachment{
        .blendEnable = VK_FALSE,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const vk::PipelineColorBlendStateCreateInfo color_blend{
        .attachmentCount = 1,
        .pAttachments = &blend_attachment,
    };
    const std::array<vk::DynamicState, 2> dynamic_states{{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
    }};
    const vk::PipelineDynamicStateCreateInfo dynamic_state{
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };

    present_pipeline = device
                           .createGraphicsPipeline(
                               {},
                               vk::GraphicsPipelineCreateInfo{
                                   .stageCount = static_cast<u32>(stages.size()),
                                   .pStages = stages.data(),
                                   .pVertexInputState = &vertex_input,
                                   .pInputAssemblyState = &input_assembly,
                                   .pViewportState = &viewport_state,
                                   .pRasterizationState = &rasterizer_state,
                                   .pMultisampleState = &multisample_state,
                                   .pColorBlendState = &color_blend,
                                   .pDynamicState = &dynamic_state,
                                   .layout = present_pipeline_layout,
                                   .renderPass = present_renderpass,
                                   .subpass = 0,
                               })
                           .value;

    // Pre-allocate all descriptor sets once (16 base + 2 RIFE present sets).
    const std::array<vk::DescriptorPoolSize, 2> pool_sizes{{
        {vk::DescriptorType::eCombinedImageSampler, 6 * 1 + 6 * 3 + 6 * 3},
        {vk::DescriptorType::eStorageImage, 6 * 1 + 6 * 1},
    }};
    descriptor_pool = device.createDescriptorPool({
        .maxSets = 18,
        .poolSizeCount = static_cast<u32>(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    });

    std::array<vk::DescriptorSetLayout, 6> luma_layouts;
    luma_layouts.fill(luma_set_layout);
    const auto alloc_luma = device.allocateDescriptorSets({
        .descriptorPool = descriptor_pool,
        .descriptorSetCount = static_cast<u32>(luma_layouts.size()),
        .pSetLayouts = luma_layouts.data(),
    });
    for (u32 slot = 0; slot < 2; ++slot) {
        for (u32 lvl = 0; lvl < PYRAMID_LEVELS; ++lvl) {
            luma_sets[slot][lvl] = alloc_luma[slot * PYRAMID_LEVELS + lvl];
        }
    }

    std::array<vk::DescriptorSetLayout, 6> flow_layouts;
    flow_layouts.fill(flow_set_layout);
    const auto alloc_flow = device.allocateDescriptorSets({
        .descriptorPool = descriptor_pool,
        .descriptorSetCount = static_cast<u32>(flow_layouts.size()),
        .pSetLayouts = flow_layouts.data(),
    });
    for (u32 slot = 0; slot < 2; ++slot) {
        for (u32 lvl = 0; lvl < PYRAMID_LEVELS; ++lvl) {
            flow_sets[slot][lvl] = alloc_flow[slot * PYRAMID_LEVELS + lvl];
        }
    }

    std::array<vk::DescriptorSetLayout, 4> present_layouts;
    present_layouts.fill(present_set_layout);
    const auto alloc_present = device.allocateDescriptorSets({
        .descriptorPool = descriptor_pool,
        .descriptorSetCount = static_cast<u32>(present_layouts.size()),
        .pSetLayouts = present_layouts.data(),
    });
    for (u32 slot = 0; slot < 2; ++slot) {
        for (u32 lvl = 0; lvl < 2; ++lvl) {
            present_sets[slot][lvl] = alloc_present[slot * 2 + lvl];
        }
    }
#ifdef ENABLE_NCNN_RIFE
    std::array<vk::DescriptorSetLayout, 2> rife_present_layouts{present_set_layout,
                                                                present_set_layout};
    const auto alloc_rife = device.allocateDescriptorSets({
        .descriptorPool = descriptor_pool,
        .descriptorSetCount = static_cast<u32>(rife_present_layouts.size()),
        .pSetLayouts = rife_present_layouts.data(),
    });
    rife_present_sets[0] = alloc_rife[0];
    rife_present_sets[1] = alloc_rife[1];
#endif
}

FrameGenVulkan::ImageResource FrameGenVulkan::CreateImage(u32 width, u32 height, vk::Format format,
                                                          vk::ImageUsageFlags usage) {
    ImageResource res{};
    res.width = width;
    res.height = height;
    res.layout = vk::ImageLayout::eUndefined;

    const vk::ImageCreateInfo image_info{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = usage,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    const VmaAllocationCreateInfo alloc_info{
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };

    VkImage raw_image{};
    const VkImageCreateInfo raw_info = static_cast<VkImageCreateInfo>(image_info);
    const VkResult result = vmaCreateImage(instance.GetAllocator(), &raw_info, &alloc_info,
                                           &raw_image, &res.allocation, nullptr);
    if (result != VK_SUCCESS) {
        LOG_CRITICAL(Render_Vulkan, "FrameGenVulkan failed to allocate {}x{} image: {}", width,
                     height, result);
        return {};
    }
    res.image = vk::Image{raw_image};

    res.view = instance.GetDevice().createImageView({
        .image = res.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = COLOR_RANGE,
    });
    return res;
}

void FrameGenVulkan::DestroyImage(ImageResource& res) {
    if (res.view) {
        instance.GetDevice().destroyImageView(res.view);
        res.view = vk::ImageView{};
    }
    if (res.image) {
        vmaDestroyImage(instance.GetAllocator(), res.image, res.allocation);
        res.image = vk::Image{};
        res.allocation = nullptr;
    }
    res.layout = vk::ImageLayout::eUndefined;
    res.width = 0;
    res.height = 0;
}

void FrameGenVulkan::DestroyResources() {
    for (auto& img : history) {
        DestroyImage(img);
    }
    for (auto& slot_luma : luma) {
        for (auto& img : slot_luma) {
            DestroyImage(img);
        }
    }
    for (auto& img : flow) {
        DestroyImage(img);
    }
    res_width = 0;
    res_height = 0;
    res_format = vk::Format::eUndefined;
    InvalidateHistory();
}

void FrameGenVulkan::EnsureResources(u32 width, u32 height, vk::Format format) {
    if (width == res_width && height == res_height && format == res_format) {
        return;
    }

    scheduler.Finish();
    DestroyResources();

    for (u32 slot = 0; slot < 2; ++slot) {
        history[slot] =
            CreateImage(width, height, format,
                        vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled);
    }

    constexpr vk::ImageUsageFlags compute_usage =
        vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
    for (u32 lvl = 0; lvl < PYRAMID_LEVELS; ++lvl) {
        const u32 lw = std::max<u32>(1, width >> (lvl + 1));
        const u32 lh = std::max<u32>(1, height >> (lvl + 1));
        for (u32 slot = 0; slot < 2; ++slot) {
            luma[slot][lvl] =
                CreateImage(lw, lh, vk::Format::eR16G16B16A16Sfloat, compute_usage);
        }
        flow[lvl] = CreateImage(lw, lh, vk::Format::eR16G16B16A16Sfloat, compute_usage);
    }

    res_width = width;
    res_height = height;
    res_format = format;
    UpdateDescriptorSets();
#ifdef ENABLE_NCNN_RIFE
    if (rife_out_img.view) {
        UpdateRifeDescriptorSets();
    }
#endif
    LOG_INFO(Render_Vulkan, "FrameGenVulkan initialized at {}x{} (pyramid {}x{} -> {}x{} -> {}x{})",
             width, height, flow[0].width, flow[0].height, flow[1].width, flow[1].height,
             flow[2].width, flow[2].height);
}

void FrameGenVulkan::UpdateDescriptorSets() {
    const vk::Device device = instance.GetDevice();

    for (u32 slot = 0; slot < 2; ++slot) {
        // Luma pyramid descriptor sets
        for (u32 lvl = 0; lvl < PYRAMID_LEVELS; ++lvl) {
            const vk::DescriptorImageInfo src_info{
                .sampler = linear_sampler,
                .imageView = (lvl == 0) ? history[slot].view : luma[slot][lvl - 1].view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo dst_info{
                .imageView = luma[slot][lvl].view,
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            const std::array<vk::WriteDescriptorSet, 2> writes{{
                {
                    .dstSet = luma_sets[slot][lvl],
                    .dstBinding = 0,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                    .pImageInfo = &src_info,
                },
                {
                    .dstSet = luma_sets[slot][lvl],
                    .dstBinding = 1,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eStorageImage,
                    .pImageInfo = &dst_info,
                },
            }};
            device.updateDescriptorSets(writes, {});
        }

        // Optical flow descriptor sets (slot = curr, 1 - slot = prev)
        const u32 prev_slot = 1 - slot;
        for (u32 lvl = 0; lvl < PYRAMID_LEVELS; ++lvl) {
            const vk::DescriptorImageInfo prev_info{
                .sampler = linear_sampler,
                .imageView = luma[prev_slot][lvl].view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo curr_info{
                .sampler = linear_sampler,
                .imageView = luma[slot][lvl].view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            // For coarsest level (lvl == 2), bind luma[slot][2] as a safe dummy sampler (unused when has_coarse == 0).
            const vk::DescriptorImageInfo coarse_info{
                .sampler = linear_sampler,
                .imageView = (lvl + 1 < PYRAMID_LEVELS) ? flow[lvl + 1].view : luma[slot][lvl].view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo dst_flow_info{
                .imageView = flow[lvl].view,
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            const std::array<vk::WriteDescriptorSet, 4> writes{{
                {
                    .dstSet = flow_sets[slot][lvl],
                    .dstBinding = 0,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                    .pImageInfo = &prev_info,
                },
                {
                    .dstSet = flow_sets[slot][lvl],
                    .dstBinding = 1,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                    .pImageInfo = &curr_info,
                },
                {
                    .dstSet = flow_sets[slot][lvl],
                    .dstBinding = 2,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                    .pImageInfo = &coarse_info,
                },
                {
                    .dstSet = flow_sets[slot][lvl],
                    .dstBinding = 3,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eStorageImage,
                    .pImageInfo = &dst_flow_info,
                },
            }};
            device.updateDescriptorSets(writes, {});
        }

        // Present synthesis descriptor sets (flow_lvl = 0 for Quality, 1 for Fast)
        for (u32 flow_lvl = 0; flow_lvl < 2; ++flow_lvl) {
            const vk::DescriptorImageInfo prev_frame_info{
                .sampler = linear_sampler,
                .imageView = history[prev_slot].view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo curr_frame_info{
                .sampler = linear_sampler,
                .imageView = history[slot].view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo flow_tex_info{
                .sampler = linear_sampler,
                .imageView = flow[flow_lvl].view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const std::array<vk::WriteDescriptorSet, 3> writes{{
                {
                    .dstSet = present_sets[slot][flow_lvl],
                    .dstBinding = 0,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                    .pImageInfo = &prev_frame_info,
                },
                {
                    .dstSet = present_sets[slot][flow_lvl],
                    .dstBinding = 1,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                    .pImageInfo = &curr_frame_info,
                },
                {
                    .dstSet = present_sets[slot][flow_lvl],
                    .dstBinding = 2,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                    .pImageInfo = &flow_tex_info,
                },
            }};
            device.updateDescriptorSets(writes, {});
        }
    }
}

void FrameGenVulkan::InvalidateHistory() noexcept {
    has_valid_curr = false;
    has_valid_prev = false;
    has_valid_luma[0] = false;
    has_valid_luma[1] = false;
#ifdef ENABLE_NCNN_RIFE
    has_valid_rife[0] = false;
    has_valid_rife[1] = false;
#endif
}

#ifdef ENABLE_NCNN_RIFE
FrameGenVulkan::BufferResource FrameGenVulkan::CreateStagingBuffer(std::size_t size,
                                                                   vk::BufferUsageFlags usage,
                                                                   bool for_readback) {
    BufferResource res{};
    res.size = size;

    const vk::BufferCreateInfo buf_info{
        .size = size,
        .usage = usage,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    const VmaAllocationCreateInfo alloc_info{
        .flags = static_cast<VmaAllocationCreateFlags>(
            VMA_ALLOCATION_CREATE_MAPPED_BIT |
            (for_readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                          : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT)),
        .usage = VMA_MEMORY_USAGE_AUTO,
    };

    VkBuffer raw_buf{};
    VmaAllocationInfo vma_info{};
    const VkBufferCreateInfo raw_info = static_cast<VkBufferCreateInfo>(buf_info);
    const VkResult result = vmaCreateBuffer(instance.GetAllocator(), &raw_info, &alloc_info,
                                            &raw_buf, &res.allocation, &vma_info);
    if (result != VK_SUCCESS) {
        LOG_CRITICAL(Render_Vulkan, "FrameGenVulkan failed to allocate {} byte staging buffer: {}",
                     size, result);
        return {};
    }
    res.buffer = vk::Buffer{raw_buf};
    res.mapped = static_cast<u8*>(vma_info.pMappedData);
    return res;
}

void FrameGenVulkan::DestroyBuffer(BufferResource& res) {
    if (res.buffer) {
        vmaDestroyBuffer(instance.GetAllocator(), res.buffer, res.allocation);
        res.buffer = vk::Buffer{};
        res.allocation = nullptr;
        res.mapped = nullptr;
        res.size = 0;
    }
}

void FrameGenVulkan::DestroyRifeResources() {
    DestroyImage(rife_down_img);
    DestroyImage(rife_out_img);
    DestroyBuffer(rife_readback_buf);
    DestroyBuffer(rife_upload_buf);
    rife_rgb_slots[0].clear();
    rife_rgb_slots[1].clear();
    rife_rgb_out.clear();
    rife_width = 0;
    rife_height = 0;
    has_valid_rife[0] = false;
    has_valid_rife[1] = false;
}

void FrameGenVulkan::UpdateRifeDescriptorSets() {
    if (!history[0].view || !history[1].view || !rife_out_img.view) {
        return;
    }
    const vk::Device device = instance.GetDevice();
    for (u32 slot = 0; slot < 2; ++slot) {
        const u32 prev_slot = 1 - slot;
        const vk::DescriptorImageInfo prev_frame_info{
            .sampler = linear_sampler,
            .imageView = history[prev_slot].view,
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        const vk::DescriptorImageInfo curr_frame_info{
            .sampler = linear_sampler,
            .imageView = history[slot].view,
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        const vk::DescriptorImageInfo rife_tex_info{
            .sampler = linear_sampler,
            .imageView = rife_out_img.view,
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        const std::array<vk::WriteDescriptorSet, 3> writes{{
            {
                .dstSet = rife_present_sets[slot],
                .dstBinding = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .pImageInfo = &prev_frame_info,
            },
            {
                .dstSet = rife_present_sets[slot],
                .dstBinding = 1,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .pImageInfo = &curr_frame_info,
            },
            {
                .dstSet = rife_present_sets[slot],
                .dstBinding = 2,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .pImageInfo = &rife_tex_info,
            },
        }};
        device.updateDescriptorSets(writes, {});
    }
}

bool FrameGenVulkan::EnsureRifeReady(u32 frame_width, u32 frame_height, u32 mode) {
    if (!rife_init_attempted) {
        rife_init_attempted = true;
        rife = std::make_unique<RifeNcnn>(
            static_cast<int>(Settings::values.physical_device.GetValue()));
        rife_ready = rife->Initialize();
    }
    if (!rife_ready) {
        return false;
    }

    // Cap RIFE inference resolution to keep medium-spec GPUs well within the 16.6 ms 60 Hz budget,
    // while preserving full-resolution static 3DS HUD/UI via the composite shader.
    const u32 max_w = (mode == 4) ? 640u : 960u;
    const u32 max_h = (mode == 4) ? 360u : 540u;
    u32 rw = frame_width;
    u32 rh = frame_height;
    if (rw > max_w || rh > max_h) {
        const f32 scale = std::min(static_cast<f32>(max_w) / static_cast<f32>(rw),
                                   static_cast<f32>(max_h) / static_cast<f32>(rh));
        rw = std::max<u32>(32u, static_cast<u32>(static_cast<f32>(rw) * scale) & ~1u);
        rh = std::max<u32>(32u, static_cast<u32>(static_cast<f32>(rh) * scale) & ~1u);
    }

    if (rw == rife_width && rh == rife_height && rife_down_img.image && rife_out_img.image) {
        return true;
    }

    scheduler.Finish();
    DestroyRifeResources();

    rife_down_img = CreateImage(
        rw, rh, vk::Format::eR8G8B8A8Unorm,
        vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc);
    rife_out_img =
        CreateImage(rw, rh, vk::Format::eR8G8B8A8Unorm,
                    vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled);

    const std::size_t rgba_bytes = static_cast<std::size_t>(rw) * rh * 4u;
    const std::size_t rgb_bytes = static_cast<std::size_t>(rw) * rh * 3u;
    rife_readback_buf =
        CreateStagingBuffer(rgba_bytes, vk::BufferUsageFlagBits::eTransferDst, true);
    rife_upload_buf =
        CreateStagingBuffer(rgba_bytes, vk::BufferUsageFlagBits::eTransferSrc, false);
    rife_rgb_slots[0].resize(rgb_bytes);
    rife_rgb_slots[1].resize(rgb_bytes);
    rife_rgb_out.resize(rgb_bytes);

    rife_width = rw;
    rife_height = rh;
    UpdateRifeDescriptorSets();
    LOG_INFO(Render_Vulkan, "RIFE ncnn working resolution: {}x{} (window {}x{}, mode={})", rw, rh,
             frame_width, frame_height, mode);
    return rife_down_img.image && rife_out_img.image && rife_readback_buf.mapped &&
           rife_upload_buf.mapped;
}

bool FrameGenVulkan::RunRifeFrame(Frame* frame, vk::RenderPass renderpass, u32 next_slot,
                                  u32 prev_slot, bool had_curr) {
    const u32 rw = rife_width;
    const u32 rh = rife_height;

    // 1. Copy full-res real frame into history[next_slot] AND GPU-blit down to RGBA8 rife_down_img.
    scheduler.Record([this, frame, next_slot, rw, rh](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier pre_copy_barrier{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferRead,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                               vk::PipelineStageFlagBits::eTransfer, {}, pre_copy_barrier, {}, {});

        TransitionImage(cmdbuf, history[next_slot].image, history[next_slot].layout,
                        vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits::eFragmentShader |
                            vk::PipelineStageFlagBits::eComputeShader,
                        vk::AccessFlagBits::eShaderRead, vk::PipelineStageFlagBits::eTransfer,
                        vk::AccessFlagBits::eTransferWrite);

        const vk::ImageCopy copy_region{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffset = {0, 0, 0},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffset = {0, 0, 0},
            .extent = {frame->width, frame->height, 1},
        };
        cmdbuf.copyImage(frame->image, vk::ImageLayout::eTransferSrcOptimal,
                         history[next_slot].image, vk::ImageLayout::eTransferDstOptimal,
                         copy_region);

        TransitionImage(cmdbuf, history[next_slot].image, history[next_slot].layout,
                        vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                        vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eShaderRead);

        TransitionImage(cmdbuf, rife_down_img.image, rife_down_img.layout,
                        vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite);

        const vk::ImageBlit blit_region{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffsets = std::array<vk::Offset3D, 2>{
                vk::Offset3D{0, 0, 0},
                vk::Offset3D{static_cast<s32>(frame->width), static_cast<s32>(frame->height), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffsets = std::array<vk::Offset3D, 2>{
                vk::Offset3D{0, 0, 0},
                vk::Offset3D{static_cast<s32>(rw), static_cast<s32>(rh), 1}},
        };
        cmdbuf.blitImage(frame->image, vk::ImageLayout::eTransferSrcOptimal, rife_down_img.image,
                         vk::ImageLayout::eTransferDstOptimal, blit_region, vk::Filter::eLinear);

        TransitionImage(cmdbuf, rife_down_img.image, rife_down_img.layout,
                        vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead);

        const vk::BufferImageCopy readback_region{
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {rw, rh, 1},
        };
        cmdbuf.copyImageToBuffer(rife_down_img.image, vk::ImageLayout::eTransferSrcOptimal,
                                 rife_readback_buf.buffer, readback_region);
    });

    // Wait for the lightweight downscale + readback copy to finish.
    scheduler.Finish();
    vmaInvalidateAllocation(instance.GetAllocator(), rife_readback_buf.allocation, 0,
                            rife_readback_buf.size);

    // Pack RGBA8 -> RGB8 for ncnn RIFE.
    const std::size_t pixel_count = static_cast<std::size_t>(rw) * rh;
    const u8* src_rgba = rife_readback_buf.mapped;
    u8* dst_rgb = rife_rgb_slots[next_slot].data();
    for (std::size_t i = 0; i < pixel_count; ++i) {
        dst_rgb[i * 3 + 0] = src_rgba[i * 4 + 0];
        dst_rgb[i * 3 + 1] = src_rgba[i * 4 + 1];
        dst_rgb[i * 3 + 2] = src_rgba[i * 4 + 2];
    }

    const bool can_run = had_curr && has_valid_rife[prev_slot];
    has_valid_rife[next_slot] = true;
    if (!can_run) {
        return false;
    }

    // 2. Run RIFE v4.6 neural interpolation on the Vulkan GPU via ncnn.
    if (!rife->Process(rife_rgb_slots[prev_slot].data(), rife_rgb_slots[next_slot].data(), rw, rh,
                       0.5f, rife_rgb_out.data())) {
        return false;
    }

    // Unpack RGB8 -> RGBA8 into mapped upload staging buffer.
    const u8* out_rgb = rife_rgb_out.data();
    u8* dst_rgba = rife_upload_buf.mapped;
    for (std::size_t i = 0; i < pixel_count; ++i) {
        dst_rgba[i * 4 + 0] = out_rgb[i * 3 + 0];
        dst_rgba[i * 4 + 1] = out_rgb[i * 3 + 1];
        dst_rgba[i * 4 + 2] = out_rgb[i * 3 + 2];
        dst_rgba[i * 4 + 3] = 255;
    }
    vmaFlushAllocation(instance.GetAllocator(), rife_upload_buf.allocation, 0, rife_upload_buf.size);

    // 3. Upload interpolated frame and composite with full-res static HUD preservation.
    scheduler.Record([this, frame, renderpass, next_slot, rw, rh](vk::CommandBuffer cmdbuf) {
        TransitionImage(cmdbuf, rife_out_img.image, rife_out_img.layout,
                        vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eShaderRead, vk::PipelineStageFlagBits::eTransfer,
                        vk::AccessFlagBits::eTransferWrite);

        const vk::BufferImageCopy upload_region{
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {rw, rh, 1},
        };
        cmdbuf.copyBufferToImage(rife_upload_buf.buffer, rife_out_img.image,
                                 vk::ImageLayout::eTransferDstOptimal, upload_region);

        TransitionImage(cmdbuf, rife_out_img.image, rife_out_img.layout,
                        vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                        vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eShaderRead);

        const vk::ClearValue clear_val{};
        const vk::RenderPassBeginInfo rp_begin{
            .renderPass = renderpass,
            .framebuffer = frame->framebuffer,
            .renderArea = {.offset = {0, 0}, .extent = {frame->width, frame->height}},
            .clearValueCount = 1,
            .pClearValues = &clear_val,
        };
        cmdbuf.beginRenderPass(rp_begin, vk::SubpassContents::eInline);
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, present_pipeline);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, present_pipeline_layout, 0,
                                  rife_present_sets[next_slot], {});

        const vk::Viewport viewport{
            .x = 0.0f,
            .y = 0.0f,
            .width = static_cast<f32>(frame->width),
            .height = static_cast<f32>(frame->height),
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        const vk::Rect2D scissor{
            .offset = {0, 0},
            .extent = {frame->width, frame->height},
        };
        cmdbuf.setViewport(0, viewport);
        cmdbuf.setScissor(0, scissor);

        const PresentPushConstants pc{
            .tex_scale = {1.0f, 1.0f},
            .tex_offset = {0.0f, 0.0f},
            .alpha = 0.5f,
            .mode = 3, // RIFE composite with full-res static HUD preservation
            .inv_flow_size = {1.0f / static_cast<f32>(rw), 1.0f / static_cast<f32>(rh)},
        };
        cmdbuf.pushConstants(present_pipeline_layout,
                             vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                             0, sizeof(pc), &pc);
        cmdbuf.draw(3, 1, 0, 0);
        cmdbuf.endRenderPass();
    });

    return true;
}
#endif // ENABLE_NCNN_RIFE

bool FrameGenVulkan::OnNewRealFrame(Frame* frame, vk::RenderPass renderpass, vk::Format format,
                                    u32 mode) {
    if (!frame || frame->width == 0 || frame->height == 0 || mode == 0) {
        return false;
    }

    EnsureResources(frame->width, frame->height, format);

    const bool had_curr = has_valid_curr;
    const u32 prev_slot = curr_slot;
    const u32 next_slot = had_curr ? (1 - curr_slot) : 0;

#ifdef ENABLE_NCNN_RIFE
    if (mode == 4 || mode == 5) {
        if (EnsureRifeReady(frame->width, frame->height, mode)) {
            curr_slot = next_slot;
            has_valid_curr = true;
            has_valid_prev = had_curr;
            has_valid_luma[next_slot] = false;
            return RunRifeFrame(frame, renderpass, next_slot, prev_slot, had_curr);
        }
        // Fallback gracefully to built-in Optical Flow (Quality) if RIFE model/GPU unavailable.
        mode = 1;
    }
#else
    if (mode == 4 || mode == 5) {
        mode = 1;
    }
#endif

    const bool use_optical_flow = (mode == 1 || mode == 2);
    const u32 target_flow_lvl = (mode == 1) ? 0 : 1; // 0 = 1/2 res (Quality), 1 = 1/4 res (Fast)
    const bool need_prev_luma_backfill = use_optical_flow && had_curr && !has_valid_luma[prev_slot];
    const bool can_synthesize = had_curr;

    curr_slot = next_slot;
    has_valid_curr = true;
    has_valid_prev = had_curr;
    if (use_optical_flow) {
        has_valid_luma[next_slot] = true;
        if (need_prev_luma_backfill) {
            has_valid_luma[prev_slot] = true;
        }
    } else {
        has_valid_luma[next_slot] = false;
    }

    scheduler.Record([this, frame, renderpass, next_slot, prev_slot, mode, use_optical_flow,
                      target_flow_lvl, need_prev_luma_backfill,
                      can_synthesize](vk::CommandBuffer cmdbuf) {
        // Ensure DrawScreens renderpass writes to frame->image are visible to Transfer copy.
        const vk::MemoryBarrier pre_copy_barrier{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferRead,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                               vk::PipelineStageFlagBits::eTransfer, {}, pre_copy_barrier, {}, {});

        // 1. Copy newly rendered real frame (currently in eTransferSrcOptimal) into history[next_slot].
        TransitionImage(cmdbuf, history[next_slot].image, history[next_slot].layout,
                        vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits::eFragmentShader |
                            vk::PipelineStageFlagBits::eComputeShader,
                        vk::AccessFlagBits::eShaderRead, vk::PipelineStageFlagBits::eTransfer,
                        vk::AccessFlagBits::eTransferWrite);

        const vk::ImageCopy copy_region{
            .srcSubresource =
                {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .mipLevel = 0,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
            .srcOffset = {0, 0, 0},
            .dstSubresource =
                {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .mipLevel = 0,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
            .dstOffset = {0, 0, 0},
            .extent = {frame->width, frame->height, 1},
        };
        cmdbuf.copyImage(frame->image, vk::ImageLayout::eTransferSrcOptimal,
                         history[next_slot].image, vk::ImageLayout::eTransferDstOptimal,
                         copy_region);

        TransitionImage(cmdbuf, history[next_slot].image, history[next_slot].layout,
                        vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                        vk::PipelineStageFlagBits::eComputeShader |
                            vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eShaderRead);

        auto build_luma_pyramid = [&](u32 slot) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, luma_pipeline);
            for (u32 lvl = 0; lvl < PYRAMID_LEVELS; ++lvl) {
                auto& dst = luma[slot][lvl];
                TransitionImage(cmdbuf, dst.image, dst.layout, vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits::eComputeShader,
                                vk::AccessFlagBits::eShaderRead,
                                vk::PipelineStageFlagBits::eComputeShader,
                                vk::AccessFlagBits::eShaderWrite);

                const LumaPushConstants pc{
                    .dst_w = static_cast<s32>(dst.width),
                    .dst_h = static_cast<s32>(dst.height),
                    .is_rgb = (lvl == 0) ? 1 : 0,
                };
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, luma_pipeline_layout, 0,
                                          luma_sets[slot][lvl], {});
                cmdbuf.pushConstants(luma_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                     sizeof(pc), &pc);
                cmdbuf.dispatch((dst.width + 15) / 16, (dst.height + 15) / 16, 1);

                TransitionImage(cmdbuf, dst.image, dst.layout,
                                vk::ImageLayout::eShaderReadOnlyOptimal,
                                vk::PipelineStageFlagBits::eComputeShader,
                                vk::AccessFlagBits::eShaderWrite,
                                vk::PipelineStageFlagBits::eComputeShader,
                                vk::AccessFlagBits::eShaderRead);
            }
        };

        // 2. Build luma pyramid(s) when using optical flow.
        if (use_optical_flow) {
            if (need_prev_luma_backfill) {
                build_luma_pyramid(prev_slot);
            }
            build_luma_pyramid(next_slot);
        }

        if (!can_synthesize) {
            return;
        }

        // 3. Hierarchical coarse-to-fine optical flow (level 2 -> level 1 [-> level 0]).
        if (use_optical_flow) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, flow_pipeline);
            for (s32 lvl = static_cast<s32>(PYRAMID_LEVELS) - 1;
                 lvl >= static_cast<s32>(target_flow_lvl); --lvl) {
                auto& dst = flow[static_cast<u32>(lvl)];
                TransitionImage(cmdbuf, dst.image, dst.layout, vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits::eComputeShader |
                                    vk::PipelineStageFlagBits::eFragmentShader,
                                vk::AccessFlagBits::eShaderRead,
                                vk::PipelineStageFlagBits::eComputeShader,
                                vk::AccessFlagBits::eShaderWrite);

                const FlowPushConstants pc{
                    .dst_w = static_cast<s32>(dst.width),
                    .dst_h = static_cast<s32>(dst.height),
                    .has_coarse = (lvl < static_cast<s32>(PYRAMID_LEVELS) - 1) ? 1 : 0,
                    .search_radius = (lvl == static_cast<s32>(PYRAMID_LEVELS) - 1) ? 4 : 2,
                };
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, flow_pipeline_layout, 0,
                                          flow_sets[next_slot][static_cast<u32>(lvl)], {});
                cmdbuf.pushConstants(flow_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                     sizeof(pc), &pc);
                cmdbuf.dispatch((dst.width + 15) / 16, (dst.height + 15) / 16, 1);

                TransitionImage(cmdbuf, dst.image, dst.layout,
                                vk::ImageLayout::eShaderReadOnlyOptimal,
                                vk::PipelineStageFlagBits::eComputeShader,
                                vk::AccessFlagBits::eShaderWrite,
                                vk::PipelineStageFlagBits::eComputeShader |
                                    vk::PipelineStageFlagBits::eFragmentShader,
                                vk::AccessFlagBits::eShaderRead);
            }
        } else if (flow[target_flow_lvl].layout == vk::ImageLayout::eUndefined) {
            // Keep bound descriptor image in a valid read-only layout in Motion Blend mode.
            TransitionImage(cmdbuf, flow[target_flow_lvl].image, flow[target_flow_lvl].layout,
                            vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::PipelineStageFlagBits::eTopOfPipe, {},
                            vk::PipelineStageFlagBits::eFragmentShader,
                            vk::AccessFlagBits::eShaderRead);
        }

        // Ensure Transfer read of frame->image finished before overwriting via renderpass.
        const vk::MemoryBarrier post_copy_barrier{
            .srcAccessMask = vk::AccessFlagBits::eTransferRead,
            .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eColorAttachmentOutput, {},
                               post_copy_barrier, {}, {});

        // 4. Render synthesized midpoint frame (t = 0.5) directly into frame->framebuffer.
        const vk::ClearValue clear_val{};
        const vk::RenderPassBeginInfo rp_begin{
            .renderPass = renderpass,
            .framebuffer = frame->framebuffer,
            .renderArea = {.offset = {0, 0}, .extent = {frame->width, frame->height}},
            .clearValueCount = 1,
            .pClearValues = &clear_val,
        };
        cmdbuf.beginRenderPass(rp_begin, vk::SubpassContents::eInline);
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, present_pipeline);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, present_pipeline_layout, 0,
                                  present_sets[next_slot][target_flow_lvl], {});

        const vk::Viewport viewport{
            .x = 0.0f,
            .y = 0.0f,
            .width = static_cast<f32>(frame->width),
            .height = static_cast<f32>(frame->height),
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        const vk::Rect2D scissor{
            .offset = {0, 0},
            .extent = {frame->width, frame->height},
        };
        cmdbuf.setViewport(0, viewport);
        cmdbuf.setScissor(0, scissor);

        const auto& active_flow = flow[target_flow_lvl];
        const PresentPushConstants pc{
            .tex_scale = {1.0f, 1.0f},
            .tex_offset = {0.0f, 0.0f},
            .alpha = 0.5f,
            .mode = (mode == 3) ? 2 : 1,
            .inv_flow_size = {1.0f / static_cast<f32>(active_flow.width),
                              1.0f / static_cast<f32>(active_flow.height)},
        };
        cmdbuf.pushConstants(present_pipeline_layout,
                             vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                             0, sizeof(pc), &pc);
        cmdbuf.draw(3, 1, 0, 0);
        cmdbuf.endRenderPass();
    });

    return can_synthesize;
}

bool FrameGenVulkan::PresentRealFrame(Frame* frame, vk::RenderPass renderpass) {
    if (!frame || !has_valid_curr || frame->width != res_width || frame->height != res_height) {
        return false;
    }

    const u32 slot = curr_slot;
    scheduler.Record([this, frame, renderpass, slot](vk::CommandBuffer cmdbuf) {
        const vk::ClearValue clear_val{};
        const vk::RenderPassBeginInfo rp_begin{
            .renderPass = renderpass,
            .framebuffer = frame->framebuffer,
            .renderArea = {.offset = {0, 0}, .extent = {frame->width, frame->height}},
            .clearValueCount = 1,
            .pClearValues = &clear_val,
        };
        cmdbuf.beginRenderPass(rp_begin, vk::SubpassContents::eInline);
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, present_pipeline);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, present_pipeline_layout, 0,
                                  present_sets[slot][0], {});

        const vk::Viewport viewport{
            .x = 0.0f,
            .y = 0.0f,
            .width = static_cast<f32>(frame->width),
            .height = static_cast<f32>(frame->height),
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        const vk::Rect2D scissor{
            .offset = {0, 0},
            .extent = {frame->width, frame->height},
        };
        cmdbuf.setViewport(0, viewport);
        cmdbuf.setScissor(0, scissor);

        const PresentPushConstants pc{
            .tex_scale = {1.0f, 1.0f},
            .tex_offset = {0.0f, 0.0f},
            .alpha = 1.0f,
            .mode = 0, // passthrough stored real frame
            .inv_flow_size = {0.0f, 0.0f},
        };
        cmdbuf.pushConstants(present_pipeline_layout,
                             vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                             0, sizeof(pc), &pc);
        cmdbuf.draw(3, 1, 0, 0);
        cmdbuf.endRenderPass();
    });

    return true;
}

} // namespace Vulkan
