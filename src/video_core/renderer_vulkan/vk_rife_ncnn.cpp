// Copyright 2026 Azahar Emulator Project
// RIFE ncnn Vulkan integration adapted from nihui/rife-ncnn-vulkan (MIT License)
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#ifdef ENABLE_NCNN_RIFE

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <ncnn/gpu.h>
#include <ncnn/layer.h>
#include <ncnn/net.h>
#include <ncnn/pipeline.h>

#include "common/file_util.h"
#include "common/logging/log.h"
#include "video_core/host_shaders/rife/rife_postproc_comp.h"
#include "video_core/host_shaders/rife/rife_preproc_comp.h"
#include "video_core/host_shaders/rife/rife_v4_timestep_comp.h"
#include "video_core/host_shaders/rife/warp_comp.h"
#include "video_core/host_shaders/rife/warp_pack4_comp.h"
#include "video_core/renderer_vulkan/vk_rife_ncnn.h"

namespace Vulkan {

namespace {

// Custom ncnn Vulkan/CPU layer implementing RIFE backward optical-flow warp ("rife.Warp").
class RifeWarpLayer : public ncnn::Layer {
public:
    RifeWarpLayer() {
        support_vulkan = true;
    }

    int create_pipeline(const ncnn::Option& opt) override {
        if (!vkdev) {
            return 0;
        }
        std::vector<ncnn::vk_specialization_type> specializations;

        // pack1
        {
            static std::vector<uint32_t> spirv;
            static std::mutex lock;
            {
                std::scoped_lock guard(lock);
                if (spirv.empty()) {
                    ncnn::compile_spirv_module(
                        HostShaders::WARP_COMP.data(),
                        static_cast<int>(HostShaders::WARP_COMP.size()), opt, spirv);
                }
            }
            pipeline_warp = new ncnn::Pipeline(vkdev);
            pipeline_warp->set_optimal_local_size_xyz();
            pipeline_warp->create(spirv.data(), spirv.size() * 4, specializations);
        }

        // pack4
        {
            static std::vector<uint32_t> spirv;
            static std::mutex lock;
            {
                std::scoped_lock guard(lock);
                if (spirv.empty()) {
                    ncnn::compile_spirv_module(
                        HostShaders::WARP_PACK4_COMP.data(),
                        static_cast<int>(HostShaders::WARP_PACK4_COMP.size()), opt, spirv);
                }
            }
            pipeline_warp_pack4 = new ncnn::Pipeline(vkdev);
            pipeline_warp_pack4->set_optimal_local_size_xyz();
            pipeline_warp_pack4->create(spirv.data(), spirv.size() * 4, specializations);
        }

        return 0;
    }

    int destroy_pipeline(const ncnn::Option& /*opt*/) override {
        delete pipeline_warp;
        pipeline_warp = nullptr;
        delete pipeline_warp_pack4;
        pipeline_warp_pack4 = nullptr;
        return 0;
    }

    int forward(const std::vector<ncnn::Mat>& bottom_blobs, std::vector<ncnn::Mat>& top_blobs,
                const ncnn::Option& opt) const override {
        const ncnn::Mat& image_blob = bottom_blobs[0];
        const ncnn::Mat& flow_blob = bottom_blobs[1];

        const int w = image_blob.w;
        const int h = image_blob.h;
        const int channels = image_blob.c;

        ncnn::Mat& top_blob = top_blobs[0];
        top_blob.create(w, h, channels);
        if (top_blob.empty()) {
            return -100;
        }

#pragma omp parallel for num_threads(opt.num_threads)
        for (int q = 0; q < channels; ++q) {
            float* outptr = top_blob.channel(q);
            const ncnn::Mat image = image_blob.channel(q);
            const float* fxptr = flow_blob.channel(0);
            const float* fyptr = flow_blob.channel(1);

            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const float sample_x = static_cast<float>(x) + *fxptr++;
                    const float sample_y = static_cast<float>(y) + *fyptr++;

                    int x0 = static_cast<int>(std::floor(sample_x));
                    int y0 = static_cast<int>(std::floor(sample_y));
                    int x1 = x0 + 1;
                    int y1 = y0 + 1;

                    x0 = std::clamp(x0, 0, w - 1);
                    y0 = std::clamp(y0, 0, h - 1);
                    x1 = std::clamp(x1, 0, w - 1);
                    y1 = std::clamp(y1, 0, h - 1);

                    const float alpha = sample_x - static_cast<float>(x0);
                    const float beta = sample_y - static_cast<float>(y0);

                    const float v0 = image.row(y0)[x0];
                    const float v1 = image.row(y0)[x1];
                    const float v2 = image.row(y1)[x0];
                    const float v3 = image.row(y1)[x1];

                    const float v4 = v0 * (1.0f - alpha) + v1 * alpha;
                    const float v5 = v2 * (1.0f - alpha) + v3 * alpha;

                    *outptr++ = v4 * (1.0f - beta) + v5 * beta;
                }
            }
        }
        return 0;
    }

    int forward(const std::vector<ncnn::VkMat>& bottom_blobs, std::vector<ncnn::VkMat>& top_blobs,
                ncnn::VkCompute& cmd, const ncnn::Option& opt) const override {
        const ncnn::VkMat& image_blob = bottom_blobs[0];
        const ncnn::VkMat& flow_blob = bottom_blobs[1];

        ncnn::VkMat& top_blob = top_blobs[0];
        top_blob.create(image_blob.w, image_blob.h, image_blob.c, image_blob.elemsize,
                        image_blob.elempack, opt.blob_vkallocator);
        if (top_blob.empty()) {
            return -100;
        }

        std::vector<ncnn::VkMat> bindings(3);
        bindings[0] = image_blob;
        bindings[1] = flow_blob;
        bindings[2] = top_blob;

        std::vector<ncnn::vk_constant_type> constants(4);
        constants[0].i = top_blob.w;
        constants[1].i = top_blob.h;
        constants[2].i = top_blob.c;
        constants[3].i = static_cast<int>(top_blob.cstep);

        if (image_blob.elempack == 4 && pipeline_warp_pack4) {
            cmd.record_pipeline(pipeline_warp_pack4, bindings, constants, top_blob);
        } else {
            cmd.record_pipeline(pipeline_warp, bindings, constants, top_blob);
        }

        return 0;
    }

private:
    ncnn::Pipeline* pipeline_warp = nullptr;
    ncnn::Pipeline* pipeline_warp_pack4 = nullptr;
};

ncnn::Layer* RifeWarpLayerCreator(void* /*userdata*/) {
    return new RifeWarpLayer();
}

std::mutex g_gpu_instance_mutex;
int g_gpu_instance_refs = 0;

void AcquireNcnnGpuInstance() {
    std::scoped_lock lock(g_gpu_instance_mutex);
    if (g_gpu_instance_refs == 0) {
        ncnn::create_gpu_instance();
    }
    ++g_gpu_instance_refs;
}

void ReleaseNcnnGpuInstance() {
    std::scoped_lock lock(g_gpu_instance_mutex);
    if (g_gpu_instance_refs > 0) {
        --g_gpu_instance_refs;
        if (g_gpu_instance_refs == 0) {
            ncnn::destroy_gpu_instance();
        }
    }
}

std::filesystem::path GetExecutableDir() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::filesystem::path(buf).parent_path();
    }
#elif defined(__linux__)
    std::error_code ec;
    const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        return exe.parent_path();
    }
#endif
    return {};
}

bool HasModelFiles(const std::filesystem::path& dir) {
    std::error_code ec;
    return std::filesystem::exists(dir / "flownet.param", ec) &&
           std::filesystem::exists(dir / "flownet.bin", ec);
}

} // namespace

struct RifeNcnn::Impl {
    int requested_gpu = 0;
    ncnn::VulkanDevice* vkdev = nullptr;
    ncnn::Net flownet;
    ncnn::Pipeline* preproc_pipeline = nullptr;
    ncnn::Pipeline* postproc_pipeline = nullptr;
    ncnn::Pipeline* timestep_pipeline = nullptr;
    bool ready = false;
    bool gpu_instance_acquired = false;

    ~Impl() {
        delete preproc_pipeline;
        delete postproc_pipeline;
        delete timestep_pipeline;
        flownet.clear();
        if (gpu_instance_acquired) {
            ReleaseNcnnGpuInstance();
        }
    }
};

RifeNcnn::RifeNcnn(int gpu_index) : impl{std::make_unique<Impl>()} {
    impl->requested_gpu = gpu_index;
}

RifeNcnn::~RifeNcnn() = default;

std::string RifeNcnn::FindModelDir() {
    std::vector<std::filesystem::path> candidates;

    const auto exe_dir = GetExecutableDir();
    if (!exe_dir.empty()) {
        candidates.push_back(exe_dir / "models" / "rife-v4.6");
        candidates.push_back(exe_dir.parent_path() / "share" / "azahar" / "models" / "rife-v4.6");
    }

#if defined(__linux__)
    if (const char* appdir = std::getenv("APPDIR"); appdir && appdir[0] != '\0') {
        candidates.push_back(std::filesystem::path(appdir) / "usr" / "share" / "azahar" / "models" /
                             "rife-v4.6");
    }
#endif

    const std::string user_dir = FileUtil::GetUserPath(FileUtil::UserPath::UserDir);
    if (!user_dir.empty()) {
        candidates.push_back(std::filesystem::path(user_dir) / "models" / "rife-v4.6");
    }

#ifdef _WIN32
    candidates.push_back(std::filesystem::path("C:/msys64/clang64/share/azahar/models/rife-v4.6"));
#endif

    for (const auto& dir : candidates) {
        if (HasModelFiles(dir)) {
            return dir.string();
        }
    }
    return {};
}

bool RifeNcnn::Initialize() {
    if (impl->ready) {
        return true;
    }

    const std::string model_dir = FindModelDir();
    if (model_dir.empty()) {
        LOG_WARNING(Render_Vulkan,
                    "RIFE ncnn model not found (expected models/rife-v4.6/flownet.param & .bin)");
        return false;
    }

    if (!impl->gpu_instance_acquired) {
        AcquireNcnnGpuInstance();
        impl->gpu_instance_acquired = true;
    }

    const int gpu_count = ncnn::get_gpu_count();
    if (gpu_count <= 0) {
        LOG_WARNING(Render_Vulkan, "ncnn found no Vulkan GPUs; disabling RIFE neural mode");
        return false;
    }

    const int gpu_idx = (impl->requested_gpu >= 0 && impl->requested_gpu < gpu_count)
                            ? impl->requested_gpu
                            : ncnn::get_default_gpu_index();
    impl->vkdev = ncnn::get_gpu_device(gpu_idx);
    if (!impl->vkdev) {
        LOG_WARNING(Render_Vulkan, "ncnn failed to acquire Vulkan device {}", gpu_idx);
        return false;
    }

    ncnn::Option opt;
    opt.num_threads = 2;
    opt.use_vulkan_compute = true;
    opt.use_fp16_packed = impl->vkdev->info.support_fp16_packed();
    opt.use_fp16_storage = impl->vkdev->info.support_fp16_storage();
    opt.use_fp16_arithmetic = impl->vkdev->info.support_fp16_arithmetic();
    opt.use_int8_storage = impl->vkdev->info.support_int8_storage();

    impl->flownet.opt = opt;
    impl->flownet.set_vulkan_device(impl->vkdev);
    impl->flownet.register_custom_layer("rife.Warp", RifeWarpLayerCreator);

    const std::filesystem::path param_path = std::filesystem::path(model_dir) / "flownet.param";
    const std::filesystem::path bin_path = std::filesystem::path(model_dir) / "flownet.bin";

    if (impl->flownet.load_param(param_path.string().c_str()) != 0 ||
        impl->flownet.load_model(bin_path.string().c_str()) != 0) {
        LOG_ERROR(Render_Vulkan, "Failed to load RIFE v4.6 model from {}", model_dir);
        return false;
    }

    // Input/output pixels are always packed RGB8 (bgr = 0).
    std::vector<ncnn::vk_specialization_type> rgb_spec(1);
    rgb_spec[0].i = 0;

    // Preproc pipeline
    {
        static std::vector<uint32_t> spirv;
        static std::mutex lock;
        {
            std::scoped_lock guard(lock);
            if (spirv.empty()) {
                ncnn::compile_spirv_module(
                    HostShaders::RIFE_PREPROC_COMP.data(),
                    static_cast<int>(HostShaders::RIFE_PREPROC_COMP.size()), opt, spirv);
            }
        }
        impl->preproc_pipeline = new ncnn::Pipeline(impl->vkdev);
        impl->preproc_pipeline->set_optimal_local_size_xyz(8, 8, 3);
        impl->preproc_pipeline->create(spirv.data(), spirv.size() * 4, rgb_spec);
    }

    // Postproc pipeline
    {
        static std::vector<uint32_t> spirv;
        static std::mutex lock;
        {
            std::scoped_lock guard(lock);
            if (spirv.empty()) {
                ncnn::compile_spirv_module(
                    HostShaders::RIFE_POSTPROC_COMP.data(),
                    static_cast<int>(HostShaders::RIFE_POSTPROC_COMP.size()), opt, spirv);
            }
        }
        impl->postproc_pipeline = new ncnn::Pipeline(impl->vkdev);
        impl->postproc_pipeline->set_optimal_local_size_xyz(8, 8, 3);
        impl->postproc_pipeline->create(spirv.data(), spirv.size() * 4, rgb_spec);
    }

    // Timestep pipeline
    {
        static std::vector<uint32_t> spirv;
        static std::mutex lock;
        {
            std::scoped_lock guard(lock);
            if (spirv.empty()) {
                ncnn::compile_spirv_module(
                    HostShaders::RIFE_V4_TIMESTEP_COMP.data(),
                    static_cast<int>(HostShaders::RIFE_V4_TIMESTEP_COMP.size()), opt, spirv);
            }
        }
        std::vector<ncnn::vk_specialization_type> empty_spec;
        impl->timestep_pipeline = new ncnn::Pipeline(impl->vkdev);
        impl->timestep_pipeline->set_optimal_local_size_xyz(8, 8, 1);
        impl->timestep_pipeline->create(spirv.data(), spirv.size() * 4, empty_spec);
    }

    impl->ready = true;
    LOG_INFO(Render_Vulkan, "RIFE v4.6 ncnn Vulkan initialized on GPU {} ({}) from {}", gpu_idx,
             impl->vkdev->info.device_name(), model_dir);
    return true;
}

bool RifeNcnn::IsReady() const noexcept {
    return impl && impl->ready;
}

bool RifeNcnn::Process(const u8* prev_rgb, const u8* curr_rgb, u32 width, u32 height, f32 timestep,
                       u8* out_rgb) const {
    if (!IsReady() || !prev_rgb || !curr_rgb || !out_rgb || width == 0 || height == 0) {
        return false;
    }

    const int w = static_cast<int>(width);
    const int h = static_cast<int>(height);
    constexpr int channels = 3;

    ncnn::VkAllocator* blob_vkallocator = impl->vkdev->acquire_blob_allocator();
    ncnn::VkAllocator* staging_vkallocator = impl->vkdev->acquire_staging_allocator();

    ncnn::Option opt = impl->flownet.opt;
    opt.blob_vkallocator = blob_vkallocator;
    opt.workspace_vkallocator = blob_vkallocator;
    opt.staging_vkallocator = staging_vkallocator;

    const int w_padded = (w + 31) / 32 * 32;
    const int h_padded = (h + 31) / 32 * 32;
    const size_t tile_elemsize = opt.use_fp16_storage ? 2u : 4u;

    ncnn::Mat in0;
    ncnn::Mat in1;
    if (opt.use_int8_storage) {
        in0 = ncnn::Mat(w, h, const_cast<u8*>(prev_rgb), static_cast<size_t>(channels), 1);
        in1 = ncnn::Mat(w, h, const_cast<u8*>(curr_rgb), static_cast<size_t>(channels), 1);
    } else {
        in0 = ncnn::Mat::from_pixels(prev_rgb, ncnn::Mat::PIXEL_RGB, w, h);
        in1 = ncnn::Mat::from_pixels(curr_rgb, ncnn::Mat::PIXEL_RGB, w, h);
    }

    ncnn::VkCompute cmd(impl->vkdev);

    ncnn::VkMat in0_gpu;
    ncnn::VkMat in1_gpu;
    cmd.record_clone(in0, in0_gpu, opt);
    cmd.record_clone(in1, in1_gpu, opt);

    ncnn::VkMat in0_padded;
    ncnn::VkMat in1_padded;
    ncnn::VkMat timestep_padded;
    in0_padded.create(w_padded, h_padded, 3, tile_elemsize, 1, blob_vkallocator);
    in1_padded.create(w_padded, h_padded, 3, tile_elemsize, 1, blob_vkallocator);
    timestep_padded.create(w_padded, h_padded, 1, tile_elemsize, 1, blob_vkallocator);

    auto record_preproc = [&](const ncnn::VkMat& src, ncnn::VkMat& dst) {
        std::vector<ncnn::VkMat> bindings{src, dst};
        std::vector<ncnn::vk_constant_type> constants(6);
        constants[0].i = src.w;
        constants[1].i = src.h;
        constants[2].i = static_cast<int>(src.cstep);
        constants[3].i = dst.w;
        constants[4].i = dst.h;
        constants[5].i = static_cast<int>(dst.cstep);
        cmd.record_pipeline(impl->preproc_pipeline, bindings, constants, dst);
    };

    record_preproc(in0_gpu, in0_padded);
    record_preproc(in1_gpu, in1_padded);

    {
        std::vector<ncnn::VkMat> bindings{timestep_padded};
        std::vector<ncnn::vk_constant_type> constants(4);
        constants[0].i = timestep_padded.w;
        constants[1].i = timestep_padded.h;
        constants[2].i = static_cast<int>(timestep_padded.cstep);
        constants[3].f = timestep;
        cmd.record_pipeline(impl->timestep_pipeline, bindings, constants, timestep_padded);
    }

    ncnn::VkMat out_padded;
    {
        ncnn::Extractor ex = impl->flownet.create_extractor();
        ex.set_blob_vkallocator(blob_vkallocator);
        ex.set_workspace_vkallocator(blob_vkallocator);
        ex.set_staging_vkallocator(staging_vkallocator);

        ex.input("in0", in0_padded);
        ex.input("in1", in1_padded);
        ex.input("in2", timestep_padded);
        ex.extract("out0", out_padded, cmd);
    }

    ncnn::VkMat out_gpu;
    if (opt.use_int8_storage) {
        out_gpu.create(w, h, static_cast<size_t>(channels), 1, blob_vkallocator);
    } else {
        out_gpu.create(w, h, channels, static_cast<size_t>(4u), 1, blob_vkallocator);
    }

    {
        std::vector<ncnn::VkMat> bindings{out_padded, out_gpu};
        std::vector<ncnn::vk_constant_type> constants(6);
        constants[0].i = out_padded.w;
        constants[1].i = out_padded.h;
        constants[2].i = static_cast<int>(out_padded.cstep);
        constants[3].i = out_gpu.w;
        constants[4].i = out_gpu.h;
        constants[5].i = static_cast<int>(out_gpu.cstep);
        cmd.record_pipeline(impl->postproc_pipeline, bindings, constants, out_gpu);
    }

    ncnn::Mat out;
    if (opt.use_int8_storage) {
        out = ncnn::Mat(out_gpu.w, out_gpu.h, out_rgb, static_cast<size_t>(channels), 1);
    }
    cmd.record_clone(out_gpu, out, opt);
    const int ret = cmd.submit_and_wait();

    if (ret == 0 && !opt.use_int8_storage) {
        out.to_pixels(out_rgb, ncnn::Mat::PIXEL_RGB);
    }

    impl->vkdev->reclaim_blob_allocator(blob_vkallocator);
    impl->vkdev->reclaim_staging_allocator(staging_vkallocator);
    return ret == 0;
}

} // namespace Vulkan

#endif // ENABLE_NCNN_RIFE
