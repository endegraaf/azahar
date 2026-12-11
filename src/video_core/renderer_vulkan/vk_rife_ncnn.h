// Copyright 2026 Azahar Emulator Project
// RIFE ncnn Vulkan integration adapted from nihui/rife-ncnn-vulkan (MIT License)
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#ifdef ENABLE_NCNN_RIFE

#include <memory>
#include <string>
#include "common/common_types.h"

namespace Vulkan {

/// Lightweight ncnn Vulkan wrapper for RIFE v4.6 neural frame interpolation.
class RifeNcnn {
public:
    explicit RifeNcnn(int gpu_index = 0);
    ~RifeNcnn();

    RifeNcnn(const RifeNcnn&) = delete;
    RifeNcnn& operator=(const RifeNcnn&) = delete;

    /// Locates models/rife-v4.6 (flownet.param + flownet.bin) and loads it onto the Vulkan GPU.
    bool Initialize();

    [[nodiscard]] bool IsReady() const noexcept;

    /// Runs RIFE v4.6 neural interpolation on packed 3-channel RGB8 images (width * height * 3).
    /// Writes interpolated packed RGB8 pixels into `out_rgb`.
    bool Process(const u8* prev_rgb, const u8* curr_rgb, u32 width, u32 height, f32 timestep,
                 u8* out_rgb) const;

    /// Searches standard locations for the rife-v4.6 model directory.
    static std::string FindModelDir();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan

#endif // ENABLE_NCNN_RIFE
