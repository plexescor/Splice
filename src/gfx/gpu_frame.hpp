#pragma once

#include <cstdint>
#include <string>

#include <vulkan/vulkan.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include "gfx/vulkan_context.hpp"

namespace splice::gfx {

enum class FrameImportPath {
    None,
    DmaBufZeroCopy,       // AV_PIX_FMT_VAAPI -> AV_PIX_FMT_DRM_PRIME -> Vulkan DMA-BUF import
    LinearMappedFallback, // CPU frame -> sws_scale directly into VMA-mapped VK_IMAGE_TILING_LINEAR VkImage
};

class GpuFrame {
public:
    GpuFrame() = default;
    ~GpuFrame();

    GpuFrame(const GpuFrame&) = delete;
    GpuFrame& operator=(const GpuFrame&) = delete;
    GpuFrame(GpuFrame&& other) noexcept;
    GpuFrame& operator=(GpuFrame&& other) noexcept;

    void destroy();

    // Primary zero-copy path: exports an AV_PIX_FMT_VAAPI frame via av_hwframe_map()
    // to AV_PIX_FMT_DRM_PRIME and imports its DMA-BUF fd into a VkImage using
    // VK_EXT_external_memory_dma_buf + VK_KHR_external_memory_fd +
    // VK_EXT_image_drm_format_modifier (querying the actual DRM modifier).
    bool import_vaapi_frame_dmabuf(VulkanContext& vk, const AVFrame* vaapi_frame,
                                   double pts_seconds, std::string* out_error = nullptr);

    // Explicit software-decode fallback ONLY: converts a CPU AVFrame directly into a
    // VMA-mapped VK_IMAGE_TILING_LINEAR R8G8B8A8_UNORM VkImage (no staging buffer).
    // Returns VK_ERROR_OUT_OF_DEVICE_MEMORY / VK_ERROR_OUT_OF_HOST_MEMORY via out_result
    // so the caller (GpuFrameCache) can evict LRU entries and retry.
    bool upload_cpu_frame_linear_mapped(VulkanContext& vk, const AVFrame* cpu_frame,
                                        double pts_seconds, VkResult* out_result = nullptr,
                                        std::string* out_error = nullptr);

    // Reads back pixels directly from this VkImage on the GPU into RGBA8 bytes
    // (used for Stage 4 verification PNG dump).
    bool readback_to_rgba(VulkanContext& vk, std::vector<uint8_t>& out_rgba,
                          std::string* out_error = nullptr) const;

    // Writes an RGBA8 buffer to a PNG file using FFmpeg's built-in png encoder.
    static bool write_png(const std::string& path, uint32_t width, uint32_t height,
                          const uint8_t* rgba_data, std::string* out_error = nullptr);

    [[nodiscard]] bool is_valid() const noexcept { return image_ != VK_NULL_HANDLE; }
    [[nodiscard]] VkImage image() const noexcept { return image_; }
    [[nodiscard]] VkImage uv_image() const noexcept { return uv_image_; }
    [[nodiscard]] bool is_split_nv12() const noexcept { return uv_image_ != VK_NULL_HANDLE; }
    [[nodiscard]] VkImageView view() const noexcept { return view_; }
    [[nodiscard]] VkFormat format() const noexcept { return format_; }
    [[nodiscard]] VkImageTiling tiling() const noexcept { return tiling_; }
    [[nodiscard]] uint32_t width() const noexcept { return width_; }
    [[nodiscard]] uint32_t height() const noexcept { return height_; }
    [[nodiscard]] double pts_seconds() const noexcept { return pts_seconds_; }
    [[nodiscard]] FrameImportPath import_path() const noexcept { return import_path_; }
    [[nodiscard]] AVPixelFormat source_pix_fmt() const noexcept { return source_pix_fmt_; }
    [[nodiscard]] uint64_t drm_modifier() const noexcept { return drm_modifier_; }
    [[nodiscard]] uint32_t drm_fourcc() const noexcept { return drm_fourcc_; }
    [[nodiscard]] uint32_t plane_count() const noexcept { return plane_count_; }
    [[nodiscard]] uint32_t memory_type_index() const noexcept { return memory_type_index_; }
    [[nodiscard]] uint32_t memory_heap_index() const noexcept { return memory_heap_index_; }
    [[nodiscard]] VkMemoryPropertyFlags memory_property_flags() const noexcept {
        return memory_property_flags_;
    }
    [[nodiscard]] uint64_t approx_bytes() const noexcept { return approx_bytes_; }
    [[nodiscard]] uint64_t last_used_tick() const noexcept { return last_used_tick_; }
    void set_last_used_tick(uint64_t tick) noexcept { last_used_tick_ = tick; }

    void print_provenance(const VulkanContext& vk) const;

private:
    VulkanContext* vk_ = nullptr;
    VkImage image_ = VK_NULL_HANDLE;
    VkImageView view_ = VK_NULL_HANDLE;

    // Populated for DmaBufZeroCopy
    VkDeviceMemory imported_memory_ = VK_NULL_HANDLE;

    // Populated for LinearMappedFallback
    VmaAllocation allocation_ = nullptr;
    VmaAllocationInfo alloc_info_{};
    // Optional UV plane (R8G8_UNORM, w/2 x h/2) for direct GPU NV12 -> RGBA8 conversion
    VkImage uv_image_ = VK_NULL_HANDLE;
    VmaAllocation uv_allocation_ = nullptr;
    VmaAllocationInfo uv_alloc_info_{};

    VkFormat format_ = VK_FORMAT_UNDEFINED;
    VkImageTiling tiling_ = VK_IMAGE_TILING_OPTIMAL;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    double pts_seconds_ = 0.0;

    FrameImportPath import_path_ = FrameImportPath::None;
    AVPixelFormat source_pix_fmt_ = AV_PIX_FMT_NONE;
    uint64_t drm_modifier_ = 0;
    uint32_t drm_fourcc_ = 0;
    uint32_t plane_count_ = 0;
    uint32_t memory_type_index_ = UINT32_MAX;
    uint32_t memory_heap_index_ = UINT32_MAX;
    VkMemoryPropertyFlags memory_property_flags_ = 0;
    uint64_t approx_bytes_ = 0;
    uint64_t last_used_tick_ = 0;
};

const char* import_path_name(FrameImportPath path) noexcept;

} // namespace splice::gfx
