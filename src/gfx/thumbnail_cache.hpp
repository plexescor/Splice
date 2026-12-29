#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

#include <imgui.h>
#include <vulkan/vulkan.h>

#include "gfx/vulkan_context.hpp"
#include "ui/imgui_layer.hpp"

namespace splice::gfx {

// Lazily extracts and caches small video thumbnails (every `interval_sec` seconds,
// default 10s) into VMA-allocated HOST_VISIBLE | HOST_COHERENT VkImages (no staging
// buffer). Extracts at most 1 thumbnail per UI tick so timeline rendering stays smooth.
class ThumbnailCache {
public:
    ThumbnailCache() = default;
    ~ThumbnailCache();

    ThumbnailCache(const ThumbnailCache&) = delete;
    ThumbnailCache& operator=(const ThumbnailCache&) = delete;

    void initialize(VulkanContext& vk, ui::ImGuiLayer& imgui, double interval_sec = 10.0);
    void shutdown();

    // Resets the per-frame decode budget (call once per UI frame).
    void begin_frame() noexcept { decodes_this_frame_ = 0; }

    // Returns ImTextureID for the thumbnail bucket covering `source_time_sec`,
    // or ImTextureID_Invalid if not yet decoded (will queue/decode on next budget tick).
    [[nodiscard]] ImTextureID get_or_request(const std::string& media_path, double source_time_sec);

    [[nodiscard]] double interval_seconds() const noexcept { return interval_sec_; }

private:
    struct ThumbEntry {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VmaAllocation alloc = nullptr;
        ImTextureID tex_id = ImTextureID_Invalid;
        bool failed = false;
    };

    bool extract_thumbnail(const std::string& path, double target_sec, ThumbEntry& out);

    VulkanContext* vk_ = nullptr;
    ui::ImGuiLayer* imgui_ = nullptr;
    double interval_sec_ = 10.0;
    int decodes_this_frame_ = 0;
    std::unordered_map<std::string, ThumbEntry> cache_;

    static constexpr uint32_t kThumbW = 128;
    static constexpr uint32_t kThumbH = 72;
    static constexpr int kMaxDecodesPerFrame = 1;
};

} // namespace splice::gfx
