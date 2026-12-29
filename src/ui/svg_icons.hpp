#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <imgui.h>
#include <vulkan/vulkan.h>

#include "gfx/vulkan_context.hpp"
#include "ui/imgui_layer.hpp"

namespace splice::ui {

// Loads real .svg icon files from disk, rasterizes them with anti-aliased SDF
// coverage directly into VMA-allocated HOST_VISIBLE | HOST_COHERENT VkImages
// (no staging buffers), and exposes them as ImTextureIDs for ImGui.
class SvgIconSet {
public:
    SvgIconSet() = default;
    ~SvgIconSet();

    SvgIconSet(const SvgIconSet&) = delete;
    SvgIconSet& operator=(const SvgIconSet&) = delete;

    // Loads all embedded SVG icons (compiled directly into the binary) and the
    // full-color app logo. Falls back to `icon_dir` only for extra custom icons.
    bool load_directory(gfx::VulkanContext& vk, ImGuiLayer& imgui,
                        const std::string& icon_dir, uint32_t pixel_size = 32);
    void shutdown();

    // Rasterizes an embedded color SVG (such as "splice_logo") into RGBA8 bytes
    // (used for SDL3 window icon).
    static bool rasterize_embedded_color_rgba(const std::string& name, uint32_t pixel_size,
                                              std::vector<uint8_t>& out_rgba);

    // Returns ImTextureID for icon stem name (e.g. "minimize", "keyframe_on", "splice_logo").
    [[nodiscard]] ImTextureID get(const std::string& name) const noexcept;

    // Renders a clean square SVG icon button with hover background & tinting.
    static bool icon_button(const char* id, ImTextureID tex, ImVec2 size,
                            ImVec4 tint = ImVec4(0.90f, 0.93f, 0.96f, 1.0f),
                            ImVec4 hover_bg = ImVec4(0.20f, 0.25f, 0.32f, 0.70f),
                            const char* tooltip = nullptr);

private:
    struct IconEntry {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VmaAllocation alloc = nullptr;
        ImTextureID tex_id = ImTextureID_Invalid;
    };

    bool upload_rgba(const std::string& name, const std::vector<uint8_t>& rgba, uint32_t pixel_size);
    bool load_one_xml(const std::string& name, const std::string& svg, uint32_t pixel_size, bool color);
    bool load_one(const std::string& name, const std::string& path, uint32_t pixel_size);

    gfx::VulkanContext* vk_ = nullptr;
    ImGuiLayer* imgui_ = nullptr;
    std::unordered_map<std::string, IconEntry> icons_;
};

} // namespace splice::ui
