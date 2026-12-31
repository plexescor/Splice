#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <imgui.h>
#include <vulkan/vulkan.h>

#include "gfx/vulkan_context.hpp"
#include "ui/imgui_layer.hpp"

namespace splice::gfx {

// Lazily extracts and caches small video thumbnails (every `interval_sec` seconds,
// default 10s) on a background worker thread, then uploads finished 128x72 RGBA buffers
// into VMA-allocated HOST_VISIBLE | HOST_COHERENT VkImages on the main thread so the
// UI never stalls when opening projects or scrolling the timeline.
class ThumbnailCache {
public:
    ThumbnailCache() = default;
    ~ThumbnailCache();

    ThumbnailCache(const ThumbnailCache&) = delete;
    ThumbnailCache& operator=(const ThumbnailCache&) = delete;

    void initialize(VulkanContext& vk, ui::ImGuiLayer& imgui, double interval_sec = 10.0);
    void shutdown();

    // Uploads up to `kMaxUploadsPerFrame` finished thumbnails from the worker thread.
    // Call once per UI frame on the main thread.
    void begin_frame();

    // Non-blocking: returns ImTextureID for the thumbnail bucket covering `source_time_sec`,
    // or ImTextureID_Invalid if not yet decoded (queues background decode immediately).
    [[nodiscard]] ImTextureID get_or_request(const std::string& media_path, double source_time_sec);

    [[nodiscard]] double interval_seconds() const noexcept { return interval_sec_; }

    // Deletes all persistent on-disk thumbnail cache files (.thk) for `media_path`.
    static void remove_cached_for_media(const std::string& media_path);

private:
    struct ThumbEntry {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VmaAllocation alloc = nullptr;
        ImTextureID tex_id = ImTextureID_Invalid;
        bool failed = false;
    };

    struct DecodeRequest {
        std::string key;
        std::string path;
        int64_t bucket = 0;
        double target_sec = 0.0;
    };

    struct DecodeResult {
        std::string key;
        bool ok = false;
        std::vector<uint8_t> rgba; // kThumbW * kThumbH * 4
    };

    void worker_loop();
    static bool decode_thumbnail_rgba(const std::string& path, double target_sec,
                                      std::vector<uint8_t>& out_rgba);
    bool upload_rgba_texture(const std::vector<uint8_t>& rgba, ThumbEntry& out);

    VulkanContext* vk_ = nullptr;
    ui::ImGuiLayer* imgui_ = nullptr;
    double interval_sec_ = 10.0;
    std::unordered_map<std::string, ThumbEntry> cache_;

    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<DecodeRequest> pending_q_;
    std::deque<DecodeResult> ready_q_;
    std::unordered_set<std::string> in_flight_;
    bool stop_worker_ = false;
    std::thread worker_;

    static constexpr uint32_t kThumbW = 128;
    static constexpr uint32_t kThumbH = 72;
    static constexpr int kMaxUploadsPerFrame = 4;
};

} // namespace splice::gfx
