#include "gfx/gpu_frame.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <print>
#include <utility>

#include <drm/drm_fourcc.h>
#include <unistd.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include "media/hwaccel.hpp"

namespace splice::gfx {

namespace {

VkFormat drm_fourcc_to_vk_format(uint32_t fourcc) noexcept {
    switch (fourcc) {
    case DRM_FORMAT_NV12:
        return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    case DRM_FORMAT_P010:
        return VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XRGB8888:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_XBGR8888:
        return VK_FORMAT_R8G8B8A8_UNORM;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

VkFormat drm_desc_to_vk_format(const AVDRMFrameDescriptor* desc, uint32_t& out_fourcc) noexcept {
    out_fourcc = desc->layers[0].format;
    if (desc->nb_layers == 1) {
        return drm_fourcc_to_vk_format(desc->layers[0].format);
    }
    // FFmpeg's VAAPI -> DRM_PRIME export on AMD commonly uses separate layers:
    //   layer 0 = DRM_FORMAT_R8 (Y), layer 1 = DRM_FORMAT_GR88 (UV)  => NV12
    if (desc->nb_layers == 2 &&
        desc->layers[0].format == DRM_FORMAT_R8 &&
        desc->layers[1].format == DRM_FORMAT_GR88) {
        out_fourcc = DRM_FORMAT_NV12;
        return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    }
    if (desc->nb_layers == 2 &&
        desc->layers[0].format == DRM_FORMAT_R16 &&
        desc->layers[1].format == DRM_FORMAT_GR1616) {
        out_fourcc = DRM_FORMAT_P010;
        return VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    }
    return VK_FORMAT_UNDEFINED;
}

const char* vk_tiling_name(VkImageTiling t) noexcept {
    switch (t) {
    case VK_IMAGE_TILING_OPTIMAL:
        return "VK_IMAGE_TILING_OPTIMAL";
    case VK_IMAGE_TILING_LINEAR:
        return "VK_IMAGE_TILING_LINEAR";
    case VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT:
        return "VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT";
    default:
        return "UNKNOWN";
    }
}

uint8_t clamp_u8(float v) noexcept {
    return static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f));
}

void nv12_to_rgba(const uint8_t* y_plane, uint32_t y_stride,
                  const uint8_t* uv_plane, uint32_t uv_stride,
                  uint32_t width, uint32_t height,
                  uint8_t* out_rgba) {
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* y_row = y_plane + static_cast<size_t>(y) * y_stride;
        const uint8_t* uv_row = uv_plane + static_cast<size_t>(y / 2) * uv_stride;
        uint8_t* dst = out_rgba + static_cast<size_t>(y) * width * 4;
        for (uint32_t x = 0; x < width; ++x) {
            const float Y = static_cast<float>(y_row[x]);
            const float U = static_cast<float>(uv_row[(x / 2) * 2 + 0]) - 128.0f;
            const float V = static_cast<float>(uv_row[(x / 2) * 2 + 1]) - 128.0f;
            // BT.709 video-range approximation
            const float y_c = 1.164383f * (Y - 16.0f);
            const float R = y_c + 1.792741f * V;
            const float G = y_c - 0.213249f * U - 0.532909f * V;
            const float B = y_c + 2.112402f * U;
            dst[x * 4 + 0] = clamp_u8(R);
            dst[x * 4 + 1] = clamp_u8(G);
            dst[x * 4 + 2] = clamp_u8(B);
            dst[x * 4 + 3] = 255;
        }
    }
}

bool query_drm_modifier_plane_count(VkPhysicalDevice gpu, VkFormat format,
                                    uint64_t modifier, uint32_t& out_plane_count,
                                    VkFormatFeatureFlags& out_features) {
    VkDrmFormatModifierPropertiesListEXT mod_list{};
    mod_list.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;

    VkFormatProperties2 fp2{};
    fp2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    fp2.pNext = &mod_list;
    vkGetPhysicalDeviceFormatProperties2(gpu, format, &fp2);

    if (mod_list.drmFormatModifierCount == 0) {
        return false;
    }

    std::vector<VkDrmFormatModifierPropertiesEXT> props(mod_list.drmFormatModifierCount);
    mod_list.pDrmFormatModifierProperties = props.data();
    vkGetPhysicalDeviceFormatProperties2(gpu, format, &fp2);

    for (const auto& p : props) {
        if (p.drmFormatModifier == modifier) {
            out_plane_count = p.drmFormatModifierPlaneCount;
            out_features = p.drmFormatModifierTilingFeatures;
            return true;
        }
    }
    return false;
}

} // namespace

const char* import_path_name(FrameImportPath path) noexcept {
    switch (path) {
    case FrameImportPath::DmaBufZeroCopy:
        return "VAAPI DRM-PRIME -> Vulkan DMA-BUF (zero-copy)";
    case FrameImportPath::LinearMappedFallback:
        return "Software CPU -> VMA-mapped VK_IMAGE_TILING_LINEAR (fallback)";
    case FrameImportPath::None:
    default:
        return "None";
    }
}

GpuFrame::~GpuFrame() {
    destroy();
}

GpuFrame::GpuFrame(GpuFrame&& other) noexcept
    : vk_(std::exchange(other.vk_, nullptr)),
      image_(std::exchange(other.image_, VK_NULL_HANDLE)),
      view_(std::exchange(other.view_, VK_NULL_HANDLE)),
      imported_memory_(std::exchange(other.imported_memory_, VK_NULL_HANDLE)),
      allocation_(std::exchange(other.allocation_, nullptr)),
      alloc_info_(other.alloc_info_),
      uv_image_(std::exchange(other.uv_image_, VK_NULL_HANDLE)),
      uv_allocation_(std::exchange(other.uv_allocation_, nullptr)),
      uv_alloc_info_(other.uv_alloc_info_),
      format_(other.format_),
      tiling_(other.tiling_),
      width_(other.width_),
      height_(other.height_),
      pts_seconds_(other.pts_seconds_),
      import_path_(other.import_path_),
      source_pix_fmt_(other.source_pix_fmt_),
      drm_modifier_(other.drm_modifier_),
      drm_fourcc_(other.drm_fourcc_),
      plane_count_(other.plane_count_),
      memory_type_index_(other.memory_type_index_),
      memory_heap_index_(other.memory_heap_index_),
      memory_property_flags_(other.memory_property_flags_),
      approx_bytes_(other.approx_bytes_),
      last_used_tick_(other.last_used_tick_) {
    other.alloc_info_ = {};
    other.uv_alloc_info_ = {};
}

GpuFrame& GpuFrame::operator=(GpuFrame&& other) noexcept {
    if (this != &other) {
        destroy();
        vk_ = std::exchange(other.vk_, nullptr);
        image_ = std::exchange(other.image_, VK_NULL_HANDLE);
        view_ = std::exchange(other.view_, VK_NULL_HANDLE);
        imported_memory_ = std::exchange(other.imported_memory_, VK_NULL_HANDLE);
        allocation_ = std::exchange(other.allocation_, nullptr);
        alloc_info_ = other.alloc_info_;
        other.alloc_info_ = {};
        uv_image_ = std::exchange(other.uv_image_, VK_NULL_HANDLE);
        uv_allocation_ = std::exchange(other.uv_allocation_, nullptr);
        uv_alloc_info_ = other.uv_alloc_info_;
        other.uv_alloc_info_ = {};
        format_ = other.format_;
        tiling_ = other.tiling_;
        width_ = other.width_;
        height_ = other.height_;
        pts_seconds_ = other.pts_seconds_;
        import_path_ = other.import_path_;
        source_pix_fmt_ = other.source_pix_fmt_;
        drm_modifier_ = other.drm_modifier_;
        drm_fourcc_ = other.drm_fourcc_;
        plane_count_ = other.plane_count_;
        memory_type_index_ = other.memory_type_index_;
        memory_heap_index_ = other.memory_heap_index_;
        memory_property_flags_ = other.memory_property_flags_;
        approx_bytes_ = other.approx_bytes_;
        last_used_tick_ = other.last_used_tick_;
    }
    return *this;
}

void GpuFrame::destroy() {
    if (!vk_ || !vk_->device()) {
        return;
    }
    if (view_ != VK_NULL_HANDLE) {
        vkDestroyImageView(vk_->device(), view_, nullptr);
        view_ = VK_NULL_HANDLE;
    }
    if (import_path_ == FrameImportPath::DmaBufZeroCopy) {
        if (image_ != VK_NULL_HANDLE) {
            vkDestroyImage(vk_->device(), image_, nullptr);
            image_ = VK_NULL_HANDLE;
        }
        if (imported_memory_ != VK_NULL_HANDLE) {
            vkFreeMemory(vk_->device(), imported_memory_, nullptr);
            imported_memory_ = VK_NULL_HANDLE;
        }
    } else if (import_path_ == FrameImportPath::LinearMappedFallback) {
        if (uv_image_ != VK_NULL_HANDLE && uv_allocation_ != nullptr) {
            vmaDestroyImage(vk_->allocator(), uv_image_, uv_allocation_);
        }
        uv_image_ = VK_NULL_HANDLE;
        uv_allocation_ = nullptr;
        uv_alloc_info_ = {};
        if (image_ != VK_NULL_HANDLE && allocation_ != nullptr) {
            vmaDestroyImage(vk_->allocator(), image_, allocation_);
        }
        image_ = VK_NULL_HANDLE;
        allocation_ = nullptr;
        alloc_info_ = {};
    }
    import_path_ = FrameImportPath::None;
    vk_ = nullptr;
}

bool GpuFrame::import_vaapi_frame_dmabuf(VulkanContext& vk, const AVFrame* vaapi_frame,
                                         double pts_seconds, std::string* out_error) {
    destroy();

    auto set_err = [&](std::string msg) {
        if (out_error) *out_error = std::move(msg);
        return false;
    };

    if (!vaapi_frame || vaapi_frame->format != AV_PIX_FMT_VAAPI) {
        return set_err("Frame is not AV_PIX_FMT_VAAPI");
    }
    if (!vk.has_dma_buf_interop()) {
        return set_err("Vulkan DMA-BUF interop extensions not enabled on device");
    }

    AVFrame* drm_frame = av_frame_alloc();
    if (!drm_frame) {
        return set_err("av_frame_alloc failed for DRM_PRIME export");
    }
    drm_frame->format = AV_PIX_FMT_DRM_PRIME;

    const int map_err = av_hwframe_map(drm_frame, vaapi_frame, AV_HWFRAME_MAP_READ);
    if (map_err < 0) {
        av_frame_free(&drm_frame);
        return set_err("av_hwframe_map(VAAPI -> DRM_PRIME) failed: " +
                       media::av_error_string(map_err));
    }

    const auto* desc = reinterpret_cast<const AVDRMFrameDescriptor*>(drm_frame->data[0]);
    if (!desc || desc->nb_objects < 1 || desc->nb_layers < 1) {
        av_frame_free(&drm_frame);
        return set_err("Invalid AVDRMFrameDescriptor returned by av_hwframe_map");
    }

    if (desc->nb_objects != 1) {
        av_frame_free(&drm_frame);
        return set_err("Multi-object DRM-PRIME descriptors (" +
                       std::to_string(desc->nb_objects) +
                       " objects) not yet supported in this importer");
    }

    uint32_t fourcc = 0;
    const uint64_t modifier = desc->objects[0].format_modifier;
    const VkFormat vk_fmt = drm_desc_to_vk_format(desc, fourcc);
    if (vk_fmt == VK_FORMAT_UNDEFINED) {
        av_frame_free(&drm_frame);
        return set_err(std::format("Unsupported DRM-PRIME layout (nb_layers={}, layer0=0x{:08x})",
                                   desc->nb_layers, desc->layers[0].format));
    }

    uint32_t mod_plane_count = 0;
    VkFormatFeatureFlags mod_features = 0;
    if (!query_drm_modifier_plane_count(vk.physical_device(), vk_fmt, modifier,
                                        mod_plane_count, mod_features)) {
        av_frame_free(&drm_frame);
        return set_err("Vulkan driver does not support exported DRM modifier");
    }

    // Collect plane layouts from AVDRMFrameDescriptor (handles both 1-layer multi-plane
    // and multi-layer single-plane exports).
    std::vector<VkSubresourceLayout> plane_layouts;
    for (int l = 0; l < desc->nb_layers; ++l) {
        for (int p = 0; p < desc->layers[l].nb_planes; ++p) {
            const auto& plane = desc->layers[l].planes[p];
            VkSubresourceLayout sl{};
            sl.offset = static_cast<VkDeviceSize>(plane.offset);
            sl.rowPitch = static_cast<VkDeviceSize>(plane.pitch);
            plane_layouts.push_back(sl);
        }
    }

    if (plane_layouts.size() != mod_plane_count) {
        av_frame_free(&drm_frame);
        return set_err("Exported plane count (" + std::to_string(plane_layouts.size()) +
                       ") does not match Vulkan DRM modifier plane count (" +
                       std::to_string(mod_plane_count) + ")");
    }

    VkExternalMemoryImageCreateInfo ext_img_ci{};
    ext_img_ci.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    ext_img_ci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkImageDrmFormatModifierExplicitCreateInfoEXT mod_ci{};
    mod_ci.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
    mod_ci.pNext = &ext_img_ci;
    mod_ci.drmFormatModifier = modifier;
    mod_ci.drmFormatModifierPlaneCount = static_cast<uint32_t>(plane_layouts.size());
    mod_ci.pPlaneLayouts = plane_layouts.data();

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.pNext = &mod_ci;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = vk_fmt;
    ici.extent = {static_cast<uint32_t>(vaapi_frame->width),
                  static_cast<uint32_t>(vaapi_frame->height), 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage image = VK_NULL_HANDLE;
    VkResult res = vkCreateImage(vk.device(), &ici, nullptr, &image);
    if (res != VK_SUCCESS) {
        av_frame_free(&drm_frame);
        return set_err("vkCreateImage(DRM_FORMAT_MODIFIER_EXT) failed: VkResult=" +
                       std::to_string(res));
    }

    VkMemoryRequirements mem_req{};
    vkGetImageMemoryRequirements(vk.device(), image, &mem_req);

    VkMemoryFdPropertiesKHR fd_props{};
    fd_props.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
    res = vk.get_memory_fd_properties_fn()(
        vk.device(), VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        desc->objects[0].fd, &fd_props);
    if (res != VK_SUCCESS) {
        vkDestroyImage(vk.device(), image, nullptr);
        av_frame_free(&drm_frame);
        return set_err("vkGetMemoryFdPropertiesKHR failed: VkResult=" + std::to_string(res));
    }

    const uint32_t candidate_bits = mem_req.memoryTypeBits & fd_props.memoryTypeBits;
    uint32_t mem_type_idx = vk.find_memory_type(candidate_bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (mem_type_idx == UINT32_MAX) {
        mem_type_idx = vk.find_memory_type(candidate_bits, 0, 0);
    }
    if (mem_type_idx == UINT32_MAX) {
        vkDestroyImage(vk.device(), image, nullptr);
        av_frame_free(&drm_frame);
        return set_err("No compatible memory type for DMA-BUF import");
    }

    // Duplicate fd because vkAllocateMemory takes ownership of the imported fd on success,
    // while FFmpeg's AVDRMFrameDescriptor still owns the original fd.
    const int dup_fd = ::dup(desc->objects[0].fd);
    if (dup_fd < 0) {
        vkDestroyImage(vk.device(), image, nullptr);
        av_frame_free(&drm_frame);
        return set_err("dup() failed on DMA-BUF fd");
    }

    VkImportMemoryFdInfoKHR import_info{};
    import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    import_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    import_info.fd = dup_fd;

    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.pNext = &import_info;
    dedicated.image = image;

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.pNext = &dedicated;
    mai.allocationSize = std::max(mem_req.size, static_cast<VkDeviceSize>(desc->objects[0].size));
    mai.memoryTypeIndex = mem_type_idx;

    VkDeviceMemory mem = VK_NULL_HANDLE;
    res = vkAllocateMemory(vk.device(), &mai, nullptr, &mem);
    if (res != VK_SUCCESS) {
        ::close(dup_fd);
        vkDestroyImage(vk.device(), image, nullptr);
        av_frame_free(&drm_frame);
        return set_err("vkAllocateMemory(DMA-BUF import) failed: VkResult=" + std::to_string(res));
    }

    res = vkBindImageMemory(vk.device(), image, mem, 0);
    if (res != VK_SUCCESS) {
        vkFreeMemory(vk.device(), mem, nullptr);
        vkDestroyImage(vk.device(), image, nullptr);
        av_frame_free(&drm_frame);
        return set_err("vkBindImageMemory(DMA-BUF) failed: VkResult=" + std::to_string(res));
    }

    const uint64_t approx = static_cast<uint64_t>(mai.allocationSize);
    av_frame_free(&drm_frame);

    vk_ = &vk;
    image_ = image;
    imported_memory_ = mem;
    format_ = vk_fmt;
    tiling_ = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    width_ = static_cast<uint32_t>(vaapi_frame->width);
    height_ = static_cast<uint32_t>(vaapi_frame->height);
    pts_seconds_ = pts_seconds;
    import_path_ = FrameImportPath::DmaBufZeroCopy;
    source_pix_fmt_ = static_cast<AVPixelFormat>(vaapi_frame->format);
    drm_modifier_ = modifier;
    drm_fourcc_ = fourcc;
    plane_count_ = static_cast<uint32_t>(plane_layouts.size());
    memory_type_index_ = mem_type_idx;
    memory_heap_index_ = vk.memory_type_heap_index(mem_type_idx);
    memory_property_flags_ = vk.memory_type_flags(mem_type_idx);
    approx_bytes_ = approx;
    return true;
}

bool GpuFrame::upload_cpu_frame_linear_mapped(VulkanContext& vk, const AVFrame* cpu_frame,
                                              double pts_seconds, VkResult* out_result,
                                              std::string* out_error) {
    auto set_err = [&](std::string msg, VkResult res = VK_ERROR_UNKNOWN) {
        if (out_result) *out_result = res;
        if (out_error) *out_error = std::move(msg);
        return false;
    };

    if (!cpu_frame || cpu_frame->format == AV_PIX_FMT_VAAPI) {
        return set_err("upload_cpu_frame_linear_mapped requires a CPU pixel format");
    }

    const uint32_t w = static_cast<uint32_t>(cpu_frame->width);
    const uint32_t h = static_cast<uint32_t>(cpu_frame->height);

    // Direct GPU NV12 fast path: upload raw Y (R8) + UV (RG8) planes via row memcpy
    // with ZERO CPU sws_scale (~2.7x less bandwidth). transform_color.comp converts
    // NV12 -> RGBA8 directly on the GPU!
    const bool is_nv12 = (cpu_frame->format == AV_PIX_FMT_NV12 &&
                          w >= 2 && h >= 2 &&
                          cpu_frame->data[0] != nullptr && cpu_frame->data[1] != nullptr);
    if (is_nv12) {
        const uint32_t uv_w = w / 2;
        const uint32_t uv_h = h / 2;
        const bool can_reuse = (vk_ == &vk &&
                                import_path_ == FrameImportPath::LinearMappedFallback &&
                                image_ != VK_NULL_HANDLE && uv_image_ != VK_NULL_HANDLE &&
                                format_ == VK_FORMAT_R8_UNORM &&
                                width_ == w && height_ == h &&
                                alloc_info_.pMappedData != nullptr &&
                                uv_alloc_info_.pMappedData != nullptr);
        if (!can_reuse) {
            destroy();
            VmaAllocationCreateInfo aci = VulkanContext::unified_alloc_info(true);

            VkImageCreateInfo yci{};
            yci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            yci.imageType = VK_IMAGE_TYPE_2D;
            yci.format = VK_FORMAT_R8_UNORM;
            yci.extent = {w, h, 1};
            yci.mipLevels = 1;
            yci.arrayLayers = 1;
            yci.samples = VK_SAMPLE_COUNT_1_BIT;
            yci.tiling = VK_IMAGE_TILING_LINEAR;
            yci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            yci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            yci.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;

            VkImage y_img = VK_NULL_HANDLE;
            VmaAllocation y_alloc = nullptr;
            VmaAllocationInfo y_info{};
            VkResult res = vmaCreateImage(vk.allocator(), &yci, &aci, &y_img, &y_alloc, &y_info);
            if (res != VK_SUCCESS) {
                return set_err("vmaCreateImage(NV12 Y) failed: VkResult=" + std::to_string(res), res);
            }

            VkImageCreateInfo uvci = yci;
            uvci.format = VK_FORMAT_R8G8_UNORM;
            uvci.extent = {uv_w, uv_h, 1};

            VkImage uv_img = VK_NULL_HANDLE;
            VmaAllocation uv_alloc = nullptr;
            VmaAllocationInfo uv_info{};
            res = vmaCreateImage(vk.allocator(), &uvci, &aci, &uv_img, &uv_alloc, &uv_info);
            if (res != VK_SUCCESS) {
                vmaDestroyImage(vk.allocator(), y_img, y_alloc);
                return set_err("vmaCreateImage(NV12 UV) failed: VkResult=" + std::to_string(res), res);
            }

            vk_ = &vk;
            image_ = y_img;
            allocation_ = y_alloc;
            alloc_info_ = y_info;
            uv_image_ = uv_img;
            uv_allocation_ = uv_alloc;
            uv_alloc_info_ = uv_info;
            format_ = VK_FORMAT_R8_UNORM;
            tiling_ = VK_IMAGE_TILING_LINEAR;
            width_ = w;
            height_ = h;
            import_path_ = FrameImportPath::LinearMappedFallback;
            drm_modifier_ = 0;
            drm_fourcc_ = 0;
            plane_count_ = 2;
            memory_type_index_ = y_info.memoryType;
            memory_heap_index_ = vk.memory_type_heap_index(y_info.memoryType);
            memory_property_flags_ = vk.memory_type_flags(y_info.memoryType);
            approx_bytes_ = static_cast<uint64_t>(y_info.size + uv_info.size);
        }

        VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        VkSubresourceLayout y_layout{}, uv_layout{};
        vkGetImageSubresourceLayout(vk.device(), image_, &sub, &y_layout);
        vkGetImageSubresourceLayout(vk.device(), uv_image_, &sub, &uv_layout);

        uint8_t* dst_y = static_cast<uint8_t*>(alloc_info_.pMappedData) + y_layout.offset;
        const uint8_t* src_y = cpu_frame->data[0];
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(dst_y + static_cast<size_t>(y) * y_layout.rowPitch,
                        src_y + static_cast<size_t>(y) * cpu_frame->linesize[0],
                        w);
        }
        uint8_t* dst_uv = static_cast<uint8_t*>(uv_alloc_info_.pMappedData) + uv_layout.offset;
        const uint8_t* src_uv = cpu_frame->data[1];
        const size_t uv_row_bytes = static_cast<size_t>(uv_w) * 2;
        for (uint32_t y = 0; y < uv_h; ++y) {
            std::memcpy(dst_uv + static_cast<size_t>(y) * uv_layout.rowPitch,
                        src_uv + static_cast<size_t>(y) * cpu_frame->linesize[1],
                        uv_row_bytes);
        }

        pts_seconds_ = pts_seconds;
        source_pix_fmt_ = static_cast<AVPixelFormat>(cpu_frame->format);
        if (out_result) *out_result = VK_SUCCESS;
        return true;
    }

    // RGBA8 fallback path (still images, PNG/JPG, non-NV12 formats) — reuses allocation
    // when dimensions and format match to avoid per-frame vmaCreateImage churn.
    const bool can_reuse_rgba = (vk_ == &vk &&
                                 import_path_ == FrameImportPath::LinearMappedFallback &&
                                 image_ != VK_NULL_HANDLE && uv_image_ == VK_NULL_HANDLE &&
                                 format_ == VK_FORMAT_R8G8B8A8_UNORM &&
                                 width_ == w && height_ == h &&
                                 alloc_info_.pMappedData != nullptr);
    if (!can_reuse_rgba) {
        destroy();
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = {w, h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_LINEAR;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;

        VmaAllocationCreateInfo aci = VulkanContext::unified_alloc_info(true);
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation alloc = nullptr;
        VmaAllocationInfo info{};
        const VkResult res = vmaCreateImage(vk.allocator(), &ici, &aci, &image, &alloc, &info);
        if (res != VK_SUCCESS) {
            return set_err("vmaCreateImage(LINEAR) failed: VkResult=" + std::to_string(res), res);
        }

        vk_ = &vk;
        image_ = image;
        allocation_ = alloc;
        alloc_info_ = info;
        format_ = VK_FORMAT_R8G8B8A8_UNORM;
        tiling_ = VK_IMAGE_TILING_LINEAR;
        width_ = w;
        height_ = h;
        import_path_ = FrameImportPath::LinearMappedFallback;
        drm_modifier_ = 0;
        drm_fourcc_ = 0;
        plane_count_ = 1;
        memory_type_index_ = info.memoryType;
        memory_heap_index_ = vk.memory_type_heap_index(info.memoryType);
        memory_property_flags_ = vk.memory_type_flags(info.memoryType);
        approx_bytes_ = static_cast<uint64_t>(info.size);
    }

    VkImageSubresource sub{};
    sub.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(vk.device(), image_, &sub, &layout);

    SwsContext* sws = sws_getContext(
        cpu_frame->width, cpu_frame->height, static_cast<AVPixelFormat>(cpu_frame->format),
        cpu_frame->width, cpu_frame->height, AV_PIX_FMT_RGBA,
        SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) {
        return set_err("sws_getContext failed");
    }

    uint8_t* dst_base = static_cast<uint8_t*>(alloc_info_.pMappedData) + layout.offset;
    uint8_t* dst_planes[4] = {dst_base, nullptr, nullptr, nullptr};
    int dst_linesizes[4] = {static_cast<int>(layout.rowPitch), 0, 0, 0};

    sws_scale(sws, cpu_frame->data, cpu_frame->linesize, 0, cpu_frame->height,
              dst_planes, dst_linesizes);
    sws_freeContext(sws);

    pts_seconds_ = pts_seconds;
    source_pix_fmt_ = static_cast<AVPixelFormat>(cpu_frame->format);
    if (out_result) *out_result = VK_SUCCESS;
    return true;
}

bool GpuFrame::readback_to_rgba(VulkanContext& vk, std::vector<uint8_t>& out_rgba,
                                std::string* out_error) const {
    auto set_err = [&](std::string msg) {
        if (out_error) *out_error = std::move(msg);
        return false;
    };

    if (!is_valid()) {
        return set_err("GpuFrame is invalid");
    }

    out_rgba.resize(static_cast<size_t>(width_) * height_ * 4);

    if (format_ == VK_FORMAT_R8G8B8A8_UNORM && tiling_ == VK_IMAGE_TILING_LINEAR &&
        alloc_info_.pMappedData != nullptr) {
        VkImageSubresource sub{};
        sub.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        VkSubresourceLayout layout{};
        vkGetImageSubresourceLayout(vk.device(), image_, &sub, &layout);
        const uint8_t* src = static_cast<const uint8_t*>(alloc_info_.pMappedData) + layout.offset;
        for (uint32_t y = 0; y < height_; ++y) {
            std::memcpy(out_rgba.data() + static_cast<size_t>(y) * width_ * 4,
                        src + static_cast<size_t>(y) * layout.rowPitch,
                        static_cast<size_t>(width_) * 4);
        }
        return true;
    }

    if (format_ != VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) {
        return set_err("readback_to_rgba currently supports NV12 DMA-BUF and linear RGBA8");
    }

    const VkDeviceSize y_size = static_cast<VkDeviceSize>(width_) * height_;
    const VkDeviceSize uv_size = static_cast<VkDeviceSize>(width_ / 2) * (height_ / 2) * 2;
    const VkDeviceSize total_size = y_size + uv_size;

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = total_size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    VmaAllocationCreateInfo aci = VulkanContext::unified_alloc_info(true);
    VkBuffer readback_buf = VK_NULL_HANDLE;
    VmaAllocation readback_alloc = nullptr;
    VmaAllocationInfo rb_info{};
    if (vmaCreateBuffer(vk.allocator(), &bci, &aci, &readback_buf, &readback_alloc, &rb_info) != VK_SUCCESS) {
        return set_err("vmaCreateBuffer failed for readback");
    }

    const bool ok = vk.execute_immediate([&](VkCommandBuffer cmd) {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image_;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;

        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);

        std::array<VkBufferImageCopy, 2> copies{};
        // Plane 0: Y
        copies[0].bufferOffset = 0;
        copies[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
        copies[0].imageSubresource.mipLevel = 0;
        copies[0].imageSubresource.baseArrayLayer = 0;
        copies[0].imageSubresource.layerCount = 1;
        copies[0].imageExtent = {width_, height_, 1};

        // Plane 1: UV (half resolution, 2 bytes per texel)
        copies[1].bufferOffset = y_size;
        copies[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
        copies[1].imageSubresource.mipLevel = 0;
        copies[1].imageSubresource.baseArrayLayer = 0;
        copies[1].imageSubresource.layerCount = 1;
        copies[1].imageExtent = {width_ / 2, height_ / 2, 1};

        vkCmdCopyImageToBuffer(cmd, image_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback_buf, static_cast<uint32_t>(copies.size()), copies.data());
    });

    if (!ok) {
        vmaDestroyBuffer(vk.allocator(), readback_buf, readback_alloc);
        return set_err("GPU readback command submission failed");
    }

    const uint8_t* mapped = static_cast<const uint8_t*>(rb_info.pMappedData);
    nv12_to_rgba(mapped, width_, mapped + y_size, width_, width_, height_, out_rgba.data());

    vmaDestroyBuffer(vk.allocator(), readback_buf, readback_alloc);
    return true;
}

bool GpuFrame::write_png(const std::string& path, uint32_t width, uint32_t height,
                         const uint8_t* rgba_data, std::string* out_error) {
    auto set_err = [&](std::string msg) {
        if (out_error) *out_error = std::move(msg);
        return false;
    };

    const AVCodec* png_codec = avcodec_find_encoder(AV_CODEC_ID_PNG);
    if (!png_codec) {
        return set_err("FFmpeg PNG encoder not found");
    }

    AVCodecContext* ctx = avcodec_alloc_context3(png_codec);
    if (!ctx) {
        return set_err("avcodec_alloc_context3(png) failed");
    }
    ctx->width = static_cast<int>(width);
    ctx->height = static_cast<int>(height);
    ctx->pix_fmt = AV_PIX_FMT_RGBA;
    ctx->time_base = {1, 1};

    if (avcodec_open2(ctx, png_codec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        return set_err("avcodec_open2(png) failed");
    }

    AVFrame* frame = av_frame_alloc();
    frame->format = ctx->pix_fmt;
    frame->width = ctx->width;
    frame->height = ctx->height;
    av_frame_get_buffer(frame, 32);

    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(frame->data[0] + static_cast<size_t>(y) * frame->linesize[0],
                    rgba_data + static_cast<size_t>(y) * width * 4,
                    static_cast<size_t>(width) * 4);
    }

    AVPacket* pkt = av_packet_alloc();
    bool ok = false;
    if (avcodec_send_frame(ctx, frame) >= 0 && avcodec_receive_packet(ctx, pkt) >= 0) {
        FILE* fp = std::fopen(path.c_str(), "wb");
        if (fp) {
            std::fwrite(pkt->data, 1, pkt->size, fp);
            std::fclose(fp);
            ok = true;
        } else {
            set_err("Failed to open output PNG file: " + path);
        }
    } else {
        set_err("FFmpeg PNG encode failed");
    }

    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
    return ok;
}

void GpuFrame::print_provenance(const VulkanContext& vk) const {
    const char* src_fmt = av_get_pix_fmt_name(source_pix_fmt_);
    std::println("  import_path:    {}", import_path_name(import_path_));
    std::println("  source_pix_fmt: {}", src_fmt ? src_fmt : "unknown");
    std::println("  dimensions:     {}x{}  pts={:.3f}s", width_, height_, pts_seconds_);
    std::println("  vk_tiling:      {}", vk_tiling_name(tiling_));
    if (import_path_ == FrameImportPath::DmaBufZeroCopy) {
        std::println("  drm_fourcc:     0x{:08x}  drm_modifier: 0x{:016x}  planes: {}",
                     drm_fourcc_, drm_modifier_, plane_count_);
    }
    std::println("  memory_type:    [{}]  heap: [{}]  flags: [{}]",
                 memory_type_index_,
                 memory_heap_index_,
                 VulkanContext::format_memory_property_flags(memory_property_flags_));
    std::println("  approx_bytes:   {} bytes ({:.2f} MiB)",
                 approx_bytes_, static_cast<double>(approx_bytes_) / (1024.0 * 1024.0));
    const bool is_device_local = (memory_property_flags_ & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
    std::println("  DEVICE_LOCAL:   {}", is_device_local ? "YES" : "NO");
    (void)vk;
}

} // namespace splice::gfx
