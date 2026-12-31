#include "gfx/compute_pipeline.hpp"

#include <array>
#include <cstring>
#include <fstream>
#include <print>
#include <utility>

namespace splice::gfx {

namespace {

void transition_image(VkCommandBuffer cmd, VkImage image,
                      VkImageLayout old_layout, VkImageLayout new_layout,
                      VkAccessFlags src_access, VkAccessFlags dst_access,
                      VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = old_layout;
    b.newLayout = new_layout;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.baseMipLevel = 0;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.baseArrayLayer = 0;
    b.subresourceRange.layerCount = 1;

    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

std::vector<char> read_binary_file(const std::string& path) {
    std::ifstream file(path, std::ios::ate | std::ios::binary);
    if (!file.is_open()) {
        return {};
    }
    const auto size = file.tellg();
    std::vector<char> buf(static_cast<size_t>(size));
    file.seekg(0);
    file.read(buf.data(), size);
    return buf;
}

} // namespace

// ---------------------------------------------------------------------------
// RenderTarget
// ---------------------------------------------------------------------------

RenderTarget::~RenderTarget() {
    destroy();
}

RenderTarget::RenderTarget(RenderTarget&& other) noexcept
    : vk_(std::exchange(other.vk_, nullptr)),
      image_(std::exchange(other.image_, VK_NULL_HANDLE)),
      view_(std::exchange(other.view_, VK_NULL_HANDLE)),
      allocation_(std::exchange(other.allocation_, nullptr)),
      alloc_info_(other.alloc_info_),
      width_(other.width_),
      height_(other.height_),
      mem_type_index_(other.mem_type_index_),
      heap_index_(other.heap_index_) {
    other.alloc_info_ = {};
}

RenderTarget& RenderTarget::operator=(RenderTarget&& other) noexcept {
    if (this != &other) {
        destroy();
        vk_ = std::exchange(other.vk_, nullptr);
        image_ = std::exchange(other.image_, VK_NULL_HANDLE);
        view_ = std::exchange(other.view_, VK_NULL_HANDLE);
        allocation_ = std::exchange(other.allocation_, nullptr);
        alloc_info_ = other.alloc_info_;
        other.alloc_info_ = {};
        width_ = other.width_;
        height_ = other.height_;
        mem_type_index_ = other.mem_type_index_;
        heap_index_ = other.heap_index_;
    }
    return *this;
}

void RenderTarget::destroy() {
    if (!vk_ || !vk_->device()) {
        return;
    }
    if (view_ != VK_NULL_HANDLE) {
        vkDestroyImageView(vk_->device(), view_, nullptr);
        view_ = VK_NULL_HANDLE;
    }
    if (image_ != VK_NULL_HANDLE && allocation_ != nullptr) {
        vmaDestroyImage(vk_->allocator(), image_, allocation_);
    }
    image_ = VK_NULL_HANDLE;
    allocation_ = nullptr;
    alloc_info_ = {};
    vk_ = nullptr;
}

bool RenderTarget::create(VulkanContext& vk, uint32_t width, uint32_t height,
                          std::string* out_error, VkFormat format) {
    destroy();

    auto set_err = [&](std::string msg) {
        if (out_error) *out_error = std::move(msg);
        return false;
    };

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {width, height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_LINEAR;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;

    VmaAllocationCreateInfo aci = VulkanContext::unified_alloc_info(true);

    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    VmaAllocationInfo info{};
    const VkResult res = vmaCreateImage(vk.allocator(), &ici, &aci, &image, &alloc, &info);
    if (res != VK_SUCCESS) {
        return set_err("RenderTarget vmaCreateImage failed: VkResult=" + std::to_string(res));
    }

    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = format;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.baseMipLevel = 0;
    ivci.subresourceRange.levelCount = 1;
    ivci.subresourceRange.baseArrayLayer = 0;
    ivci.subresourceRange.layerCount = 1;

    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(vk.device(), &ivci, nullptr, &view) != VK_SUCCESS) {
        vmaDestroyImage(vk.allocator(), image, alloc);
        return set_err("RenderTarget vkCreateImageView failed");
    }

    vk_ = &vk;
    image_ = image;
    view_ = view;
    allocation_ = alloc;
    alloc_info_ = info;
    width_ = width;
    height_ = height;
    mem_type_index_ = info.memoryType;
    heap_index_ = vk.memory_type_heap_index(info.memoryType);
    return true;
}

void RenderTarget::clear_cpu(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (!is_valid() || !alloc_info_.pMappedData) {
        return;
    }
    VkImageSubresource sub{};
    sub.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(vk_->device(), image_, &sub, &layout);

    uint8_t* base = static_cast<uint8_t*>(alloc_info_.pMappedData) + layout.offset;
    for (uint32_t y = 0; y < height_; ++y) {
        uint8_t* row = base + static_cast<size_t>(y) * layout.rowPitch;
        for (uint32_t x = 0; x < width_; ++x) {
            row[x * 4 + 0] = r;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = b;
            row[x * 4 + 3] = a;
        }
    }
}

bool RenderTarget::mapped_plane(const uint8_t*& out_ptr, int& out_row_pitch) const {
    if (!vk_ || !is_valid() || !alloc_info_.pMappedData) {
        return false;
    }
    VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(vk_->device(), image_, &sub, &layout);
    out_ptr = static_cast<const uint8_t*>(alloc_info_.pMappedData) + layout.offset;
    out_row_pitch = static_cast<int>(layout.rowPitch);
    return true;
}

bool RenderTarget::readback_rgba(std::vector<uint8_t>& out_rgba, std::string* out_error) const {
    if (!is_valid() || !alloc_info_.pMappedData) {
        if (out_error) *out_error = "RenderTarget is not mapped";
        return false;
    }
    VkImageSubresource sub{};
    sub.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(vk_->device(), image_, &sub, &layout);

    out_rgba.resize(static_cast<size_t>(width_) * height_ * 4);
    const uint8_t* src = static_cast<const uint8_t*>(alloc_info_.pMappedData) + layout.offset;
    for (uint32_t y = 0; y < height_; ++y) {
        std::memcpy(out_rgba.data() + static_cast<size_t>(y) * width_ * 4,
                    src + static_cast<size_t>(y) * layout.rowPitch,
                    static_cast<size_t>(width_) * 4);
    }
    return true;
}

// ---------------------------------------------------------------------------
// ComputePipeline
// ---------------------------------------------------------------------------

ComputePipeline::~ComputePipeline() {
    shutdown();
}

void ComputePipeline::shutdown() {
    if (!vk_ || !vk_->device()) {
        return;
    }
    VkDevice dev = vk_->device();
    if (tc_pipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(dev, tc_pipeline_, nullptr);
    if (tc_pipeline_layout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, tc_pipeline_layout_, nullptr);
    if (tc_set_layout_ != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, tc_set_layout_, nullptr);
    if (comp_pipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(dev, comp_pipeline_, nullptr);
    if (comp_pipeline_layout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, comp_pipeline_layout_, nullptr);
    if (comp_set_layout_ != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, comp_set_layout_, nullptr);
    if (nv12_pipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(dev, nv12_pipeline_, nullptr);
    if (nv12_pipeline_layout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, nv12_pipeline_layout_, nullptr);
    if (nv12_set_layout_ != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, nv12_set_layout_, nullptr);
    for (int slot = 0; slot < 2; ++slot) {
        for (VkImageView v : retired_views_[slot]) {
            if (v != VK_NULL_HANDLE) vkDestroyImageView(dev, v, nullptr);
        }
        retired_views_[slot].clear();
        preview_sets_[slot][0] = VK_NULL_HANDLE;
        preview_sets_[slot][1] = VK_NULL_HANDLE;
    }
    if (desc_pool_ != VK_NULL_HANDLE) vkDestroyDescriptorPool(dev, desc_pool_, nullptr);
    if (linear_sampler_ != VK_NULL_HANDLE) vkDestroySampler(dev, linear_sampler_, nullptr);

    tc_pipeline_ = VK_NULL_HANDLE;
    tc_pipeline_layout_ = VK_NULL_HANDLE;
    tc_set_layout_ = VK_NULL_HANDLE;
    comp_pipeline_ = VK_NULL_HANDLE;
    comp_pipeline_layout_ = VK_NULL_HANDLE;
    comp_set_layout_ = VK_NULL_HANDLE;
    nv12_pipeline_ = VK_NULL_HANDLE;
    nv12_pipeline_layout_ = VK_NULL_HANDLE;
    nv12_set_layout_ = VK_NULL_HANDLE;
    desc_pool_ = VK_NULL_HANDLE;
    linear_sampler_ = VK_NULL_HANDLE;
    vk_ = nullptr;
}

bool ComputePipeline::create_shader_module(const std::string& path,
                                           VkShaderModule& out_module,
                                           std::string* out_error) const {
    const std::vector<char> code = read_binary_file(path);
    if (code.empty()) {
        if (out_error) *out_error = "Failed to load SPIR-V shader: " + path;
        return false;
    }

    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = code.size();
    smci.pCode = reinterpret_cast<const uint32_t*>(code.data());

    const VkResult res = vkCreateShaderModule(vk_->device(), &smci, nullptr, &out_module);
    if (res != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreateShaderModule failed for " + path;
        return false;
    }
    return true;
}

bool ComputePipeline::initialize(VulkanContext& vk, const std::string& shader_dir,
                                 std::string* out_error) {
    shutdown();
    vk_ = &vk;

    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(vk_->device(), &sci, nullptr, &linear_sampler_) != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreateSampler failed";
        shutdown();
        return false;
    }

    std::array<VkDescriptorPoolSize, 2> pool_sizes = {{
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 128},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 192},
    }};
    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpci.maxSets = 64;
    dpci.poolSizeCount = static_cast<uint32_t>(pool_sizes.size());
    dpci.pPoolSizes = pool_sizes.data();
    if (vkCreateDescriptorPool(vk_->device(), &dpci, nullptr, &desc_pool_) != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreateDescriptorPool failed";
        shutdown();
        return false;
    }

    if (!create_transform_color_pipeline(shader_dir + "/transform_color.comp.spv", out_error) ||
        !create_composite_pipeline(shader_dir + "/composite.comp.spv", out_error)) {
        shutdown();
        return false;
    }
    // Optional GPU RGBA->NV12 shader for direct VAAPI encode (non-fatal if absent)
    create_nv12_pipeline(shader_dir + "/rgba_to_nv12.comp.spv", nullptr);

    return true;
}

bool ComputePipeline::create_transform_color_pipeline(const std::string& spv_path,
                                                      std::string* out_error) {
    std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo dslci{};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = static_cast<uint32_t>(bindings.size());
    dslci.pBindings = bindings.data();
    if (vkCreateDescriptorSetLayout(vk_->device(), &dslci, nullptr, &tc_set_layout_) != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreateDescriptorSetLayout(transform_color) failed";
        return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(TransformColorParams);

    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &tc_set_layout_;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(vk_->device(), &plci, nullptr, &tc_pipeline_layout_) != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreatePipelineLayout(transform_color) failed";
        return false;
    }

    VkShaderModule mod = VK_NULL_HANDLE;
    if (!create_shader_module(spv_path, mod, out_error)) {
        return false;
    }

    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.layout = tc_pipeline_layout_;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";

    const VkResult res = vkCreateComputePipelines(vk_->device(), VK_NULL_HANDLE, 1, &cpci, nullptr, &tc_pipeline_);
    vkDestroyShaderModule(vk_->device(), mod, nullptr);
    if (res != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreateComputePipelines(transform_color) failed";
        return false;
    }
    return true;
}

bool ComputePipeline::create_composite_pipeline(const std::string& spv_path,
                                                std::string* out_error) {
    std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo dslci{};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = static_cast<uint32_t>(bindings.size());
    dslci.pBindings = bindings.data();
    if (vkCreateDescriptorSetLayout(vk_->device(), &dslci, nullptr, &comp_set_layout_) != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreateDescriptorSetLayout(composite) failed";
        return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(CompositeParams);

    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &comp_set_layout_;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(vk_->device(), &plci, nullptr, &comp_pipeline_layout_) != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreatePipelineLayout(composite) failed";
        return false;
    }

    VkShaderModule mod = VK_NULL_HANDLE;
    if (!create_shader_module(spv_path, mod, out_error)) {
        return false;
    }

    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.layout = comp_pipeline_layout_;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";

    const VkResult res = vkCreateComputePipelines(vk_->device(), VK_NULL_HANDLE, 1, &cpci, nullptr, &comp_pipeline_);
    vkDestroyShaderModule(vk_->device(), mod, nullptr);
    if (res != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreateComputePipelines(composite) failed";
        return false;
    }
    return true;
}

bool ComputePipeline::run_transform_color(const GpuFrame& src, const RenderTarget& dst,
                                          const TransformColorParams& params,
                                          std::string* out_error) {
    if (!is_valid() || !src.is_valid() || !dst.is_valid()) {
        if (out_error) *out_error = "Invalid pipeline/src/dst";
        return false;
    }

    VkDevice dev = vk_->device();
    const bool is_split_nv12 = src.is_split_nv12();
    const bool is_mp_nv12 = (src.format() == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM);
    const bool is_nv12 = is_split_nv12 || is_mp_nv12;

    auto make_view = [&](VkImage img, VkFormat fmt, VkImageAspectFlags aspect) -> VkImageView {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = fmt;
        ivci.subresourceRange = {aspect, 0, 1, 0, 1};
        VkImageView v = VK_NULL_HANDLE;
        vkCreateImageView(dev, &ivci, nullptr, &v);
        return v;
    };

    VkImageView view0 = is_split_nv12
                            ? make_view(src.image(), VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT)
                            : (is_mp_nv12
                                   ? make_view(src.image(), VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_PLANE_0_BIT)
                                   : make_view(src.image(), src.format(), VK_IMAGE_ASPECT_COLOR_BIT));
    VkImageView view1 = is_split_nv12
                            ? make_view(src.uv_image(), VK_FORMAT_R8G8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT)
                            : (is_mp_nv12
                                   ? make_view(src.image(), VK_FORMAT_R8G8_UNORM, VK_IMAGE_ASPECT_PLANE_1_BIT)
                                   : view0);

    if (view0 == VK_NULL_HANDLE || view1 == VK_NULL_HANDLE) {
        if (view0 != VK_NULL_HANDLE) vkDestroyImageView(dev, view0, nullptr);
        if (is_nv12 && view1 != VK_NULL_HANDLE) vkDestroyImageView(dev, view1, nullptr);
        if (out_error) *out_error = "Failed to create source image view(s) for transform_color";
        return false;
    }

    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = desc_pool_;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &tc_set_layout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    vkAllocateDescriptorSets(dev, &dsai, &set);

    VkDescriptorImageInfo di0{linear_sampler_, view0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo di1{linear_sampler_, view1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo di2{VK_NULL_HANDLE, dst.view(), VK_IMAGE_LAYOUT_GENERAL};

    std::array<VkWriteDescriptorSet, 3> writes{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di0, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di1, nullptr, nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di2, nullptr, nullptr};
    vkUpdateDescriptorSets(dev, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

    TransformColorParams pc = params;
    pc.is_nv12 = is_nv12 ? 1u : 0u;

    const uint32_t gx = (dst.width() + 15) / 16;
    const uint32_t gy = (dst.height() + 15) / 16;

    const bool ok = vk_->execute_immediate([&](VkCommandBuffer cmd) {
        transition_image(cmd, src.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         0, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        if (is_split_nv12) {
            transition_image(cmd, src.uv_image(),
                             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             0, VK_ACCESS_SHADER_READ_BIT,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        }
        transition_image(cmd, dst.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_layout_,
                                0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, tc_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, gx, gy, 1);

        transition_image(cmd, dst.image(),
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    });

    vkFreeDescriptorSets(dev, desc_pool_, 1, &set);
    vkDestroyImageView(dev, view0, nullptr);
    if (is_nv12) {
        vkDestroyImageView(dev, view1, nullptr);
    }

    if (!ok && out_error) {
        *out_error = "transform_color compute dispatch failed";
    }
    return ok;
}

bool ComputePipeline::run_adjust_layer(const RenderTarget& src, const RenderTarget& dst,
                                       const TransformColorParams& params,
                                       std::string* out_error) {
    if (!is_valid() || !src.is_valid() || !dst.is_valid()) {
        if (out_error) *out_error = "Invalid pipeline/src/dst for adjust layer";
        return false;
    }

    VkDevice dev = vk_->device();
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = desc_pool_;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &tc_set_layout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    vkAllocateDescriptorSets(dev, &dsai, &set);

    VkDescriptorImageInfo di0{linear_sampler_, src.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo di1{linear_sampler_, src.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo di2{VK_NULL_HANDLE, dst.view(), VK_IMAGE_LAYOUT_GENERAL};

    std::array<VkWriteDescriptorSet, 3> writes{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di0, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di1, nullptr, nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di2, nullptr, nullptr};
    vkUpdateDescriptorSets(dev, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

    TransformColorParams pc = params;
    pc.is_nv12 = 0u;
    pc.pos_x = 0.0f;
    pc.pos_y = 0.0f;
    pc.scale_x = 1.0f;
    pc.scale_y = 1.0f;
    pc.rotation_rad = 0.0f;

    const uint32_t gx = (dst.width() + 15) / 16;
    const uint32_t gy = (dst.height() + 15) / 16;

    const bool ok = vk_->execute_immediate([&](VkCommandBuffer cmd) {
        transition_image(cmd, src.image(),
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        transition_image(cmd, dst.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_layout_,
                                0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, tc_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, gx, gy, 1);

        transition_image(cmd, src.image(),
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        transition_image(cmd, dst.image(),
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    });

    vkFreeDescriptorSets(dev, desc_pool_, 1, &set);
    if (!ok && out_error) {
        *out_error = "adjust_layer compute dispatch failed";
    }
    return ok;
}

bool ComputePipeline::run_layer_stack(const std::vector<LayerPass>& layers,
                                      const RenderTarget& transformed,
                                      const RenderTarget& base,
                                      const RenderTarget& ping,
                                      const RenderTarget& composited,
                                      bool finish_for_sample,
                                      std::string* out_error) {
    if (!is_valid() || layers.empty() || !transformed.is_valid() ||
        !base.is_valid() || !ping.is_valid() || !composited.is_valid()) {
        if (out_error) *out_error = "Invalid pipeline/targets for run_layer_stack";
        return false;
    }

    VkDevice dev = vk_->device();
    const uint32_t gx = (composited.width() + 15) / 16;
    const uint32_t gy = (composited.height() + 15) / 16;

    auto make_view = [&](VkImage img, VkFormat fmt, VkImageAspectFlags aspect) -> VkImageView {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = fmt;
        ivci.subresourceRange = {aspect, 0, 1, 0, 1};
        VkImageView v = VK_NULL_HANDLE;
        vkCreateImageView(dev, &ivci, nullptr, &v);
        return v;
    };

    std::vector<VkImageView> temp_views;
    std::vector<VkDescriptorSet> temp_sets;
    temp_views.reserve(layers.size() * 2);
    temp_sets.reserve(layers.size() * 2);

    auto alloc_set = [&](VkDescriptorSetLayout layout) -> VkDescriptorSet {
        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = desc_pool_;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(dev, &dsai, &set) == VK_SUCCESS) {
            temp_sets.push_back(set);
        }
        return set;
    };

    struct PreparedPass {
        bool is_adjust = false;
        bool adjust_direct = false;
        const GpuFrame* src = nullptr;
        const RenderTarget* cur_base = nullptr;
        const RenderTarget* cur_dst = nullptr;
        VkImageView src_v0 = VK_NULL_HANDLE;
        VkImageView src_v1 = VK_NULL_HANDLE;
        bool is_nv12 = false;
        VkDescriptorSet tc_set = VK_NULL_HANDLE;
        VkDescriptorSet comp_set = VK_NULL_HANDLE;
        TransformColorParams tc{};
        CompositeParams cp{};
    };

    std::vector<PreparedPass> passes;
    passes.reserve(layers.size());
    for (const auto& l : layers) {
        if (!l.src) {
            if (passes.empty()) continue;
            PreparedPass pp{};
            pp.is_adjust = true;
            pp.adjust_direct = (l.cp.blend_mode == 0u && l.cp.opacity >= 0.999f);
            pp.tc = l.tc;
            pp.tc.is_nv12 = 0u;
            pp.tc.pos_x = 0.0f;
            pp.tc.pos_y = 0.0f;
            pp.tc.scale_x = 1.0f;
            pp.tc.scale_y = 1.0f;
            pp.tc.rotation_rad = 0.0f;
            pp.cp = l.cp;
            pp.cp.is_first_layer = 0u;
            passes.push_back(pp);
        } else {
            if (!l.src->is_valid()) continue;
            const bool is_split_nv12 = l.src->is_split_nv12();
            const bool is_mp_nv12 = (l.src->format() == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM);
            const bool is_nv12 = is_split_nv12 || is_mp_nv12;
            VkImageView v0 = is_split_nv12
                                 ? make_view(l.src->image(), VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT)
                                 : (is_mp_nv12
                                        ? make_view(l.src->image(), VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_PLANE_0_BIT)
                                        : make_view(l.src->image(), l.src->format(), VK_IMAGE_ASPECT_COLOR_BIT));
            VkImageView v1 = is_split_nv12
                                 ? make_view(l.src->uv_image(), VK_FORMAT_R8G8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT)
                                 : (is_mp_nv12
                                        ? make_view(l.src->image(), VK_FORMAT_R8G8_UNORM, VK_IMAGE_ASPECT_PLANE_1_BIT)
                                        : v0);
            if (v0 == VK_NULL_HANDLE || v1 == VK_NULL_HANDLE) {
                if (v0 != VK_NULL_HANDLE) vkDestroyImageView(dev, v0, nullptr);
                if (is_nv12 && v1 != VK_NULL_HANDLE) vkDestroyImageView(dev, v1, nullptr);
                continue;
            }
            temp_views.push_back(v0);
            if (is_nv12) temp_views.push_back(v1);

            PreparedPass pp{};
            pp.is_adjust = false;
            pp.src = l.src;
            pp.src_v0 = v0;
            pp.src_v1 = v1;
            pp.is_nv12 = is_nv12;
            pp.tc = l.tc;
            pp.tc.is_nv12 = is_nv12 ? 1u : 0u;
            pp.cp = l.cp;
            passes.push_back(pp);
        }
    }

    if (passes.empty()) {
        for (VkDescriptorSet s : temp_sets) vkFreeDescriptorSets(dev, desc_pool_, 1, &s);
        for (VkImageView v : temp_views) vkDestroyImageView(dev, v, nullptr);
        return false;
    }

    // Assign ping-pong targets based on the ACTUAL executed pass indices so skipped
    // layers can NEVER leave `composited` containing stale garbage from an earlier frame.
    const size_t pcount = passes.size();
    const RenderTarget* prev_dst = &base;
    for (size_t pi = 0; pi < pcount; ++pi) {
        auto& pp = passes[pi];
        const RenderTarget& cur_base = *prev_dst;
        const RenderTarget& cur_dst =
            (pi == pcount - 1)
                ? composited
                : ((&cur_base == &ping) ? composited : ping);
        pp.cur_base = &cur_base;
        pp.cur_dst = &cur_dst;
        pp.cp.is_first_layer = (pi == 0 && !pp.is_adjust) ? 1u : 0u;

        if (pp.is_adjust) {
            pp.tc_set = alloc_set(tc_set_layout_);
            if (pp.tc_set == VK_NULL_HANDLE) break;
            VkDescriptorImageInfo di0{linear_sampler_, cur_base.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo di1{linear_sampler_, cur_base.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo di2{VK_NULL_HANDLE, pp.adjust_direct ? cur_dst.view() : transformed.view(), VK_IMAGE_LAYOUT_GENERAL};
            std::array<VkWriteDescriptorSet, 3> w{};
            w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.tc_set, 0, 0, 1,
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di0, nullptr, nullptr};
            w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.tc_set, 1, 0, 1,
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di1, nullptr, nullptr};
            w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.tc_set, 2, 0, 1,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di2, nullptr, nullptr};
            vkUpdateDescriptorSets(dev, static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);

            if (!pp.adjust_direct) {
                pp.comp_set = alloc_set(comp_set_layout_);
                if (pp.comp_set == VK_NULL_HANDLE) break;
                VkDescriptorImageInfo cb{VK_NULL_HANDLE, cur_base.view(), VK_IMAGE_LAYOUT_GENERAL};
                VkDescriptorImageInfo cl{VK_NULL_HANDLE, transformed.view(), VK_IMAGE_LAYOUT_GENERAL};
                VkDescriptorImageInfo cd{VK_NULL_HANDLE, cur_dst.view(), VK_IMAGE_LAYOUT_GENERAL};
                std::array<VkWriteDescriptorSet, 3> cw{};
                cw[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.comp_set, 0, 0, 1,
                         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cb, nullptr, nullptr};
                cw[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.comp_set, 1, 0, 1,
                         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cl, nullptr, nullptr};
                cw[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.comp_set, 2, 0, 1,
                         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cd, nullptr, nullptr};
                vkUpdateDescriptorSets(dev, static_cast<uint32_t>(cw.size()), cw.data(), 0, nullptr);
            }
        } else {
            pp.tc_set = alloc_set(tc_set_layout_);
            pp.comp_set = alloc_set(comp_set_layout_);
            if (pp.tc_set == VK_NULL_HANDLE || pp.comp_set == VK_NULL_HANDLE) break;

            VkDescriptorImageInfo di0{linear_sampler_, pp.src_v0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo di1{linear_sampler_, pp.src_v1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo di2{VK_NULL_HANDLE, transformed.view(), VK_IMAGE_LAYOUT_GENERAL};
            std::array<VkWriteDescriptorSet, 3> w{};
            w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.tc_set, 0, 0, 1,
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di0, nullptr, nullptr};
            w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.tc_set, 1, 0, 1,
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di1, nullptr, nullptr};
            w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.tc_set, 2, 0, 1,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di2, nullptr, nullptr};
            vkUpdateDescriptorSets(dev, static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);

            VkDescriptorImageInfo cb{VK_NULL_HANDLE, cur_base.view(), VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo cl{VK_NULL_HANDLE, transformed.view(), VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo cd{VK_NULL_HANDLE, cur_dst.view(), VK_IMAGE_LAYOUT_GENERAL};
            std::array<VkWriteDescriptorSet, 3> cw{};
            cw[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.comp_set, 0, 0, 1,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cb, nullptr, nullptr};
            cw[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.comp_set, 1, 0, 1,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cl, nullptr, nullptr};
            cw[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, pp.comp_set, 2, 0, 1,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cd, nullptr, nullptr};
            vkUpdateDescriptorSets(dev, static_cast<uint32_t>(cw.size()), cw.data(), 0, nullptr);
        }
        prev_dst = &cur_dst;
    }

    // Record ALL layers into ONE single command buffer & ONE fence wait!
    const bool ok = vk_->execute_immediate([&](VkCommandBuffer cmd) {
        transition_image(cmd, base.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        transition_image(cmd, ping.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        transition_image(cmd, composited.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        for (const auto& pp : passes) {
            if (pp.is_adjust) {
                transition_image(cmd, pp.cur_base->image(),
                                 VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                if (!pp.adjust_direct) {
                    transition_image(cmd, transformed.image(),
                                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                     0, VK_ACCESS_SHADER_WRITE_BIT,
                                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                }
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_layout_,
                                        0, 1, &pp.tc_set, 0, nullptr);
                vkCmdPushConstants(cmd, tc_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                   0, sizeof(pp.tc), &pp.tc);
                vkCmdDispatch(cmd, gx, gy, 1);

                transition_image(cmd, pp.cur_base->image(),
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                 VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

                if (!pp.adjust_direct) {
                    transition_image(cmd, transformed.image(),
                                     VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipeline_);
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipeline_layout_,
                                            0, 1, &pp.comp_set, 0, nullptr);
                    vkCmdPushConstants(cmd, comp_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                       0, sizeof(pp.cp), &pp.cp);
                    vkCmdDispatch(cmd, gx, gy, 1);
                }
                transition_image(cmd, pp.cur_dst->image(),
                                 VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            } else {
                transition_image(cmd, pp.src->image(),
                                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 0, VK_ACCESS_SHADER_READ_BIT,
                                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                if (pp.src->is_split_nv12()) {
                    transition_image(cmd, pp.src->uv_image(),
                                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     0, VK_ACCESS_SHADER_READ_BIT,
                                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                }
                transition_image(cmd, transformed.image(),
                                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                 0, VK_ACCESS_SHADER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_layout_,
                                        0, 1, &pp.tc_set, 0, nullptr);
                vkCmdPushConstants(cmd, tc_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                   0, sizeof(pp.tc), &pp.tc);
                vkCmdDispatch(cmd, gx, gy, 1);

                transition_image(cmd, transformed.image(),
                                 VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipeline_);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipeline_layout_,
                                        0, 1, &pp.comp_set, 0, nullptr);
                vkCmdPushConstants(cmd, comp_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                   0, sizeof(pp.cp), &pp.cp);
                vkCmdDispatch(cmd, gx, gy, 1);

                transition_image(cmd, pp.cur_dst->image(),
                                 VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            }
        }

        if (finish_for_sample) {
            transition_image(cmd, composited.image(),
                             VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        } else {
            transition_image(cmd, composited.image(),
                             VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                             VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        }
    });

    for (VkDescriptorSet s : temp_sets) vkFreeDescriptorSets(dev, desc_pool_, 1, &s);
    for (VkImageView v : temp_views) vkDestroyImageView(dev, v, nullptr);

    if (!ok && out_error) {
        *out_error = "run_layer_stack compute dispatch failed";
    }
    return ok;
}

bool ComputePipeline::run_composite(const RenderTarget& base, const RenderTarget& layer,
                                    const RenderTarget& dst, const CompositeParams& params,
                                    std::string* out_error) {
    if (!is_valid() || !base.is_valid() || !layer.is_valid() || !dst.is_valid()) {
        if (out_error) *out_error = "Invalid pipeline/base/layer/dst";
        return false;
    }

    VkDevice dev = vk_->device();
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = desc_pool_;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &comp_set_layout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    vkAllocateDescriptorSets(dev, &dsai, &set);

    VkDescriptorImageInfo di0{VK_NULL_HANDLE, base.view(), VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo di1{VK_NULL_HANDLE, layer.view(), VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo di2{VK_NULL_HANDLE, dst.view(), VK_IMAGE_LAYOUT_GENERAL};

    std::array<VkWriteDescriptorSet, 3> writes{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di0, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di1, nullptr, nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di2, nullptr, nullptr};
    vkUpdateDescriptorSets(dev, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

    const uint32_t gx = (dst.width() + 15) / 16;
    const uint32_t gy = (dst.height() + 15) / 16;

    const bool ok = vk_->execute_immediate([&](VkCommandBuffer cmd) {
        transition_image(cmd, base.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        transition_image(cmd, layer.image(),
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        transition_image(cmd, dst.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipeline_layout_,
                                0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, comp_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, sizeof(params), &params);
        vkCmdDispatch(cmd, gx, gy, 1);

        transition_image(cmd, dst.image(),
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    });

    vkFreeDescriptorSets(dev, desc_pool_, 1, &set);
    if (!ok && out_error) {
        *out_error = "composite compute dispatch failed";
    }
    return ok;
}

bool ComputePipeline::create_nv12_pipeline(const std::string& spv_path,
                                           std::string* out_error) {
    std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo dslci{};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = static_cast<uint32_t>(bindings.size());
    dslci.pBindings = bindings.data();
    if (vkCreateDescriptorSetLayout(vk_->device(), &dslci, nullptr, &nv12_set_layout_) != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreateDescriptorSetLayout(rgba_to_nv12) failed";
        return false;
    }

    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &nv12_set_layout_;
    if (vkCreatePipelineLayout(vk_->device(), &plci, nullptr, &nv12_pipeline_layout_) != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreatePipelineLayout(rgba_to_nv12) failed";
        return false;
    }

    VkShaderModule mod = VK_NULL_HANDLE;
    if (!create_shader_module(spv_path, mod, out_error)) {
        return false;
    }

    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.layout = nv12_pipeline_layout_;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";

    const VkResult res = vkCreateComputePipelines(vk_->device(), VK_NULL_HANDLE, 1, &cpci, nullptr, &nv12_pipeline_);
    vkDestroyShaderModule(vk_->device(), mod, nullptr);
    if (res != VK_SUCCESS) {
        if (out_error) *out_error = "vkCreateComputePipelines(rgba_to_nv12) failed";
        return false;
    }
    return true;
}

bool ComputePipeline::run_rgba_to_nv12(const RenderTarget& src_rgba,
                                       const RenderTarget& dst_y,
                                       const RenderTarget& dst_uv,
                                       std::string* out_error) {
    if (!has_nv12_pipeline() || !src_rgba.is_valid() || !dst_y.is_valid() || !dst_uv.is_valid()) {
        if (out_error) *out_error = "Invalid nv12 pipeline/src/dst";
        return false;
    }

    VkDevice dev = vk_->device();
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = desc_pool_;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &nv12_set_layout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    vkAllocateDescriptorSets(dev, &dsai, &set);

    VkDescriptorImageInfo di0{VK_NULL_HANDLE, src_rgba.view(), VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo di1{VK_NULL_HANDLE, dst_y.view(), VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo di2{VK_NULL_HANDLE, dst_uv.view(), VK_IMAGE_LAYOUT_GENERAL};

    std::array<VkWriteDescriptorSet, 3> writes{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di0, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di1, nullptr, nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di2, nullptr, nullptr};
    vkUpdateDescriptorSets(dev, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

    const uint32_t gx = (dst_uv.width() + 15) / 16;
    const uint32_t gy = (dst_uv.height() + 15) / 16;

    const bool ok = vk_->execute_immediate([&](VkCommandBuffer cmd) {
        transition_image(cmd, src_rgba.image(),
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        transition_image(cmd, dst_y.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        transition_image(cmd, dst_uv.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, nv12_pipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, nv12_pipeline_layout_,
                                0, 1, &set, 0, nullptr);
        vkCmdDispatch(cmd, gx, gy, 1);

        transition_image(cmd, dst_y.image(),
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT);
        transition_image(cmd, dst_uv.image(),
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT);
    });

    vkFreeDescriptorSets(dev, desc_pool_, 1, &set);
    if (!ok && out_error) {
        *out_error = "rgba_to_nv12 compute dispatch failed";
    }
    return ok;
}

bool ComputePipeline::transition_for_sample(const RenderTarget& target) const {
    if (!vk_ || !target.is_valid()) {
        return false;
    }
    return vk_->execute_immediate([&](VkCommandBuffer cmd) {
        transition_image(cmd, target.image(),
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    });
}

bool ComputePipeline::run_preview_pass(const GpuFrame& src, const RenderTarget& transformed,
                                       const RenderTarget& base, const RenderTarget& composited,
                                       const TransformColorParams& tc_in, const CompositeParams& cp,
                                       std::string* out_error) {
    if (!is_valid() || !src.is_valid() || !transformed.is_valid() ||
        !base.is_valid() || !composited.is_valid()) {
        if (out_error) *out_error = "Invalid preview pass arguments";
        return false;
    }

    VkDevice dev = vk_->device();
    const bool is_split_nv12 = src.is_split_nv12();
    const bool is_mp_nv12 = (src.format() == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM);
    const bool is_nv12 = is_split_nv12 || is_mp_nv12;

    auto make_view = [&](VkImage img, VkFormat fmt, VkImageAspectFlags aspect) -> VkImageView {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = fmt;
        ivci.subresourceRange = {aspect, 0, 1, 0, 1};
        VkImageView v = VK_NULL_HANDLE;
        vkCreateImageView(dev, &ivci, nullptr, &v);
        return v;
    };

    VkImageView view0 = is_split_nv12
                            ? make_view(src.image(), VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT)
                            : (is_mp_nv12
                                   ? make_view(src.image(), VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_PLANE_0_BIT)
                                   : make_view(src.image(), src.format(), VK_IMAGE_ASPECT_COLOR_BIT));
    VkImageView view1 = is_split_nv12
                            ? make_view(src.uv_image(), VK_FORMAT_R8G8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT)
                            : (is_mp_nv12
                                   ? make_view(src.image(), VK_FORMAT_R8G8_UNORM, VK_IMAGE_ASPECT_PLANE_1_BIT)
                                   : view0);
    if (view0 == VK_NULL_HANDLE || view1 == VK_NULL_HANDLE) {
        if (view0 != VK_NULL_HANDLE) vkDestroyImageView(dev, view0, nullptr);
        if (is_nv12 && view1 != VK_NULL_HANDLE) vkDestroyImageView(dev, view1, nullptr);
        if (out_error) *out_error = "Failed to create source views for preview pass";
        return false;
    }

    std::array<VkDescriptorSetLayout, 2> layouts = {tc_set_layout_, comp_set_layout_};
    std::array<VkDescriptorSet, 2> sets = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = desc_pool_;
    dsai.descriptorSetCount = 2;
    dsai.pSetLayouts = layouts.data();
    vkAllocateDescriptorSets(dev, &dsai, sets.data());

    VkDescriptorImageInfo tc0{linear_sampler_, view0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo tc1{linear_sampler_, view1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo tc2{VK_NULL_HANDLE, transformed.view(), VK_IMAGE_LAYOUT_GENERAL};

    VkDescriptorImageInfo c0{VK_NULL_HANDLE, base.view(), VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo c1{VK_NULL_HANDLE, transformed.view(), VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo c2{VK_NULL_HANDLE, composited.view(), VK_IMAGE_LAYOUT_GENERAL};

    std::array<VkWriteDescriptorSet, 6> writes{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &tc0, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &tc1, nullptr, nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &tc2, nullptr, nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[1], 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &c0, nullptr, nullptr};
    writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[1], 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &c1, nullptr, nullptr};
    writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[1], 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &c2, nullptr, nullptr};
    vkUpdateDescriptorSets(dev, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

    TransformColorParams tc = tc_in;
    tc.is_nv12 = is_nv12 ? 1u : 0u;
    const uint32_t gx = (composited.width() + 15) / 16;
    const uint32_t gy = (composited.height() + 15) / 16;

    const bool ok = vk_->execute_immediate([&](VkCommandBuffer cmd) {
        // 1. transform_color
        transition_image(cmd, src.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         0, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        if (is_split_nv12) {
            transition_image(cmd, src.uv_image(),
                             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             0, VK_ACCESS_SHADER_READ_BIT,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        }
        transition_image(cmd, transformed.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_layout_,
                                0, 1, &sets[0], 0, nullptr);
        vkCmdPushConstants(cmd, tc_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, sizeof(tc), &tc);
        vkCmdDispatch(cmd, gx, gy, 1);

        // 2. composite
        transition_image(cmd, base.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        transition_image(cmd, transformed.image(),
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        transition_image(cmd, composited.image(),
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipeline_layout_,
                                0, 1, &sets[1], 0, nullptr);
        CompositeParams cp_first = cp;
        cp_first.is_first_layer = 1u;
        vkCmdPushConstants(cmd, comp_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, sizeof(cp_first), &cp_first);
        vkCmdDispatch(cmd, gx, gy, 1);

        // 3. transition for ImGui::Image()
        transition_image(cmd, composited.image(),
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    });

    vkFreeDescriptorSets(dev, desc_pool_, 2, sets.data());
    vkDestroyImageView(dev, view0, nullptr);
    if (is_nv12) vkDestroyImageView(dev, view1, nullptr);
    if (!ok && out_error) *out_error = "preview pass failed";
    return ok;
}

bool ComputePipeline::record_preview_pass(VkCommandBuffer cmd, uint32_t frame_slot,
                                          const GpuFrame& src, const RenderTarget& transformed,
                                          const RenderTarget& base, const RenderTarget& composited,
                                          const TransformColorParams& tc_in, const CompositeParams& cp) {
    if (!is_valid() || cmd == VK_NULL_HANDLE || !src.is_valid() || !transformed.is_valid() ||
        !base.is_valid() || !composited.is_valid()) {
        return false;
    }

    VkDevice dev = vk_->device();
    const uint32_t slot = frame_slot & 1u;

    // Destroy views retired the previous time this frame slot was submitted
    // (guaranteed GPU-complete because render_frame waited on in_flight_fences_[slot]).
    for (VkImageView v : retired_views_[slot]) {
        if (v != VK_NULL_HANDLE) vkDestroyImageView(dev, v, nullptr);
    }
    retired_views_[slot].clear();

    // Lazily allocate persistent descriptor sets once per frame slot.
    if (preview_sets_[slot][0] == VK_NULL_HANDLE) {
        std::array<VkDescriptorSetLayout, 2> layouts = {tc_set_layout_, comp_set_layout_};
        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = desc_pool_;
        dsai.descriptorSetCount = 2;
        dsai.pSetLayouts = layouts.data();
        if (vkAllocateDescriptorSets(dev, &dsai, preview_sets_[slot]) != VK_SUCCESS) {
            return false;
        }
    }

    const bool is_split_nv12 = src.is_split_nv12();
    const bool is_mp_nv12 = (src.format() == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM);
    const bool is_nv12 = is_split_nv12 || is_mp_nv12;
    auto make_view = [&](VkImage img, VkFormat fmt, VkImageAspectFlags aspect) -> VkImageView {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = fmt;
        ivci.subresourceRange = {aspect, 0, 1, 0, 1};
        VkImageView v = VK_NULL_HANDLE;
        vkCreateImageView(dev, &ivci, nullptr, &v);
        return v;
    };

    VkImageView view0 = is_split_nv12
                            ? make_view(src.image(), VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT)
                            : (is_mp_nv12
                                   ? make_view(src.image(), VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_PLANE_0_BIT)
                                   : make_view(src.image(), src.format(), VK_IMAGE_ASPECT_COLOR_BIT));
    VkImageView view1 = is_split_nv12
                            ? make_view(src.uv_image(), VK_FORMAT_R8G8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT)
                            : (is_mp_nv12
                                   ? make_view(src.image(), VK_FORMAT_R8G8_UNORM, VK_IMAGE_ASPECT_PLANE_1_BIT)
                                   : view0);
    if (view0 == VK_NULL_HANDLE || view1 == VK_NULL_HANDLE) {
        if (view0 != VK_NULL_HANDLE) vkDestroyImageView(dev, view0, nullptr);
        if (is_nv12 && view1 != VK_NULL_HANDLE) vkDestroyImageView(dev, view1, nullptr);
        return false;
    }
    retired_views_[slot].push_back(view0);
    if (is_nv12) retired_views_[slot].push_back(view1);

    VkDescriptorImageInfo tc0{linear_sampler_, view0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo tc1{linear_sampler_, view1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo tc2{VK_NULL_HANDLE, transformed.view(), VK_IMAGE_LAYOUT_GENERAL};

    VkDescriptorImageInfo c0{VK_NULL_HANDLE, base.view(), VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo c1{VK_NULL_HANDLE, transformed.view(), VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo c2{VK_NULL_HANDLE, composited.view(), VK_IMAGE_LAYOUT_GENERAL};

    std::array<VkWriteDescriptorSet, 6> writes{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, preview_sets_[slot][0], 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &tc0, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, preview_sets_[slot][0], 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &tc1, nullptr, nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, preview_sets_[slot][0], 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &tc2, nullptr, nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, preview_sets_[slot][1], 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &c0, nullptr, nullptr};
    writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, preview_sets_[slot][1], 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &c1, nullptr, nullptr};
    writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, preview_sets_[slot][1], 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &c2, nullptr, nullptr};
    vkUpdateDescriptorSets(dev, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

    TransformColorParams tc = tc_in;
    tc.is_nv12 = is_nv12 ? 1u : 0u;
    const uint32_t gx = (composited.width() + 15) / 16;
    const uint32_t gy = (composited.height() + 15) / 16;

    // 1. transform_color (ensure CPU host writes to linear-mapped NV12 images are visible)
    transition_image(cmd, src.image(),
                     VK_IMAGE_LAYOUT_PREINITIALIZED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                     VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    if (is_split_nv12) {
        transition_image(cmd, src.uv_image(),
                         VK_IMAGE_LAYOUT_PREINITIALIZED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }
    transition_image(cmd, transformed.image(),
                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                     0, VK_ACCESS_SHADER_WRITE_BIT,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tc_pipeline_layout_,
                            0, 1, &preview_sets_[slot][0], 0, nullptr);
    vkCmdPushConstants(cmd, tc_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                       0, sizeof(tc), &tc);
    vkCmdDispatch(cmd, gx, gy, 1);

    // 2. composite
    transition_image(cmd, base.image(),
                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                     VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    transition_image(cmd, transformed.image(),
                     VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    transition_image(cmd, composited.image(),
                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                     0, VK_ACCESS_SHADER_WRITE_BIT,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipeline_layout_,
                            0, 1, &preview_sets_[slot][1], 0, nullptr);
    CompositeParams cp_first = cp;
    cp_first.is_first_layer = 1u;
    vkCmdPushConstants(cmd, comp_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                       0, sizeof(cp_first), &cp_first);
    vkCmdDispatch(cmd, gx, gy, 1);

    // 3. transition directly for ImGui::Image() in the upcoming render pass!
    transition_image(cmd, composited.image(),
                     VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    return true;
}

} // namespace splice::gfx
