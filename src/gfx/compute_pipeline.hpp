#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#include "gfx/gpu_frame.hpp"
#include "gfx/vulkan_context.hpp"

namespace splice::gfx {

struct TransformColorParams {
    float pos_x = 0.0f;
    float pos_y = 0.0f;
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    float rotation_rad = 0.0f;
    float brightness = 0.0f;
    float contrast = 1.0f;
    float saturation = 1.0f;
    uint32_t is_nv12 = 1;
    float blur_strength = 0.0f;
    float vignette_strength = 0.0f;
    float vignette_radius = 0.68f;
    float crop_left = 0.0f;
    float crop_right = 0.0f;
    float crop_top = 0.0f;
    float crop_bottom = 0.0f;
    float crop_feather = 0.0f;
    float src_fit_x = 1.0f;
    float src_fit_y = 1.0f;
    uint32_t chroma_enabled = 0;
    float chroma_r = 0.0f;
    float chroma_g = 1.0f;
    float chroma_b = 0.0f;
    float chroma_similarity = 0.40f;
    float chroma_smoothness = 0.10f;
    float chroma_spill = 0.50f;
    float pad_c0 = 0.0f;
    float pad_c1 = 0.0f;
};
static_assert(sizeof(TransformColorParams) == 112);

enum class BlendMode : uint32_t {
    Normal = 0,
    Add = 1,
    Multiply = 2,
    Screen = 3,
};

struct CompositeParams {
    float opacity = 1.0f;
    uint32_t blend_mode = 0;
    uint32_t is_first_layer = 0;
    uint32_t pad1 = 0;
};
static_assert(sizeof(CompositeParams) == 16);

// Unified-memory intermediate RGBA8 storage image (VMA HOST_VISIBLE | HOST_COHERENT,
// preferring DEVICE_LOCAL Heap 1 with fallback to Heap 0).
class RenderTarget {
public:
    RenderTarget() = default;
    ~RenderTarget();

    RenderTarget(const RenderTarget&) = delete;
    RenderTarget& operator=(const RenderTarget&) = delete;
    RenderTarget(RenderTarget&& other) noexcept;
    RenderTarget& operator=(RenderTarget&& other) noexcept;

    bool create(VulkanContext& vk, uint32_t width, uint32_t height,
                std::string* out_error = nullptr,
                VkFormat format = VK_FORMAT_R8G8B8A8_UNORM);
    void destroy();

    // Direct CPU readback from mapped linear memory (zero staging buffer!).
    bool readback_rgba(std::vector<uint8_t>& out_rgba, std::string* out_error = nullptr) const;
    // Direct mapped pointer + row stride for zero-copy plane reads (e.g. NV12 Y/UV).
    bool mapped_plane(const uint8_t*& out_ptr, int& out_row_pitch) const;
    // Direct CPU clear of mapped linear memory (e.g. clearing composite base).
    void clear_cpu(uint8_t r, uint8_t g, uint8_t b, uint8_t a);

    [[nodiscard]] bool is_valid() const noexcept { return image_ != VK_NULL_HANDLE; }
    [[nodiscard]] VkImage image() const noexcept { return image_; }
    [[nodiscard]] VkImageView view() const noexcept { return view_; }
    [[nodiscard]] uint32_t width() const noexcept { return width_; }
    [[nodiscard]] uint32_t height() const noexcept { return height_; }
    [[nodiscard]] uint32_t memory_heap_index() const noexcept { return heap_index_; }
    [[nodiscard]] uint32_t memory_type_index() const noexcept { return mem_type_index_; }
    [[nodiscard]] uint64_t approx_bytes() const noexcept { return static_cast<uint64_t>(alloc_info_.size); }

private:
    VulkanContext* vk_ = nullptr;
    VkImage image_ = VK_NULL_HANDLE;
    VkImageView view_ = VK_NULL_HANDLE;
    VmaAllocation allocation_ = nullptr;
    VmaAllocationInfo alloc_info_{};
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t mem_type_index_ = UINT32_MAX;
    uint32_t heap_index_ = UINT32_MAX;
};

// Owns both compute pipelines:
//   1. transform_color.comp (fused per-clip transform + color)
//   2. composite.comp       (per-frame track compositor)
class ComputePipeline {
public:
    ComputePipeline() = default;
    ~ComputePipeline();

    ComputePipeline(const ComputePipeline&) = delete;
    ComputePipeline& operator=(const ComputePipeline&) = delete;

    bool initialize(VulkanContext& vk, const std::string& shader_dir, std::string* out_error = nullptr);
    void shutdown();

    // Runs fused transform + color on src GpuFrame -> dst RenderTarget synchronously.
    bool run_transform_color(const GpuFrame& src, const RenderTarget& dst,
                             const TransformColorParams& params,
                             std::string* out_error = nullptr);

    // Applies blur / vignette / color FX from an existing RGBA8 RenderTarget -> dst RenderTarget
    // (used for Adjustment Layer video FX clips stacked above video tracks).
    bool run_adjust_layer(const RenderTarget& src, const RenderTarget& dst,
                          const TransformColorParams& params,
                          std::string* out_error = nullptr);

    // Blends layer onto base -> dst RenderTarget synchronously.
    bool run_composite(const RenderTarget& base, const RenderTarget& layer,
                       const RenderTarget& dst, const CompositeParams& params,
                       std::string* out_error = nullptr);

    // GPU-side RGBA8 -> NV12 (BT.709 limited-range) conversion directly into
    // unified-memory Y (R8) and UV (RG8) RenderTargets.
    bool run_rgba_to_nv12(const RenderTarget& src_rgba,
                          const RenderTarget& dst_y,
                          const RenderTarget& dst_uv,
                          std::string* out_error = nullptr);

    // Transitions a RenderTarget from GENERAL to SHADER_READ_ONLY_OPTIMAL for ImGui::Image().
    bool transition_for_sample(const RenderTarget& target) const;

    // Fused single-submit preview pass: transform_color -> composite -> transition_for_sample
    // in ONE command buffer & ONE fence wait (3x less CPU<->GPU stall overhead at 60 fps).
    bool run_preview_pass(const GpuFrame& src, const RenderTarget& transformed,
                          const RenderTarget& base, const RenderTarget& composited,
                          const TransformColorParams& tc, const CompositeParams& cp,
                          std::string* out_error = nullptr);

    // Zero-stall pipelined preview pass: records transform_color -> composite ->
    // transition_for_sample directly into the swapchain frame's command buffer.
    // `frame_slot` (0 or 1) retires temporary source views until that slot's fence completes.
    bool record_preview_pass(VkCommandBuffer cmd, uint32_t frame_slot,
                             const GpuFrame& src, const RenderTarget& transformed,
                             const RenderTarget& base, const RenderTarget& composited,
                             const TransformColorParams& tc, const CompositeParams& cp);

    // Batched multi-layer GPU pass: executes ALL active video/title/FX layers in ONE
    // command buffer submission & ONE fence wait (optionally finishing in SHADER_READ_ONLY_OPTIMAL
    // for direct ImGui preview sampling with zero extra barrier stall).
    struct LayerPass {
        const GpuFrame* src = nullptr; // nullptr => AdjustmentLayer applied to current composited base
        TransformColorParams tc{};
        CompositeParams cp{};
    };
    bool run_layer_stack(const std::vector<LayerPass>& layers,
                         const RenderTarget& transformed,
                         const RenderTarget& base,
                         const RenderTarget& ping,
                         const RenderTarget& composited,
                         bool finish_for_sample,
                         std::string* out_error = nullptr);

    [[nodiscard]] bool is_valid() const noexcept { return tc_pipeline_ != VK_NULL_HANDLE; }
    [[nodiscard]] bool has_nv12_pipeline() const noexcept { return nv12_pipeline_ != VK_NULL_HANDLE; }

private:
    bool create_shader_module(const std::string& path, VkShaderModule& out_module,
                              std::string* out_error) const;
    bool create_transform_color_pipeline(const std::string& spv_path, std::string* out_error);
    bool create_composite_pipeline(const std::string& spv_path, std::string* out_error);
    bool create_nv12_pipeline(const std::string& spv_path, std::string* out_error);

    VulkanContext* vk_ = nullptr;
    VkSampler linear_sampler_ = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool_ = VK_NULL_HANDLE;

    VkDescriptorSetLayout tc_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout tc_pipeline_layout_ = VK_NULL_HANDLE;
    VkPipeline tc_pipeline_ = VK_NULL_HANDLE;

    VkDescriptorSetLayout comp_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout comp_pipeline_layout_ = VK_NULL_HANDLE;
    VkPipeline comp_pipeline_ = VK_NULL_HANDLE;

    VkDescriptorSetLayout nv12_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout nv12_pipeline_layout_ = VK_NULL_HANDLE;
    VkPipeline nv12_pipeline_ = VK_NULL_HANDLE;

    // Persistent per-frame-in-flight resources for zero-stall record_preview_pass()
    VkDescriptorSet preview_sets_[2][2] = {{VK_NULL_HANDLE, VK_NULL_HANDLE},
                                           {VK_NULL_HANDLE, VK_NULL_HANDLE}};
    std::vector<VkImageView> retired_views_[2];
};

} // namespace splice::gfx
