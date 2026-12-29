#pragma once

#include <string>

#include <SDL3/SDL.h>
#include <imgui.h>
#include <vulkan/vulkan.h>

#include "gfx/vulkan_context.hpp"

namespace splice::ui {

class ImGuiLayer {
public:
    ImGuiLayer() = default;
    ~ImGuiLayer();

    ImGuiLayer(const ImGuiLayer&) = delete;
    ImGuiLayer& operator=(const ImGuiLayer&) = delete;

    bool initialize(gfx::VulkanContext& vk, std::string* out_error = nullptr);
    void shutdown();

    void process_event(const SDL_Event& event) const;
    void begin_frame() const;
    void end_frame_and_render(VkCommandBuffer cmd) const;

    // Registers a VkImageView for display with ImGui::Image().
    [[nodiscard]] ImTextureID register_texture(VkImageView image_view,
                                               VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) const;
    void unregister_texture(ImTextureID tex_id) const;

    [[nodiscard]] bool is_valid() const noexcept { return initialized_; }

private:
    gfx::VulkanContext* vk_ = nullptr;
    bool initialized_ = false;
};

} // namespace splice::ui
