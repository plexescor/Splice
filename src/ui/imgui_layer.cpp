#include "ui/imgui_layer.hpp"

#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

#include "ui/theme.hpp"

namespace splice::ui {

ImGuiLayer::~ImGuiLayer() {
    shutdown();
}

bool ImGuiLayer::initialize(gfx::VulkanContext& vk, std::string* out_error) {
    if (initialized_) {
        return true;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.IniFilename = "splice_layout.ini";

    apply_splice_theme();

    if (!ImGui_ImplSDL3_InitForVulkan(vk.window())) {
        if (out_error) *out_error = "ImGui_ImplSDL3_InitForVulkan failed";
        ImGui::DestroyContext();
        return false;
    }

    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = VK_API_VERSION_1_3;
    info.Instance = vk.instance();
    info.PhysicalDevice = vk.physical_device();
    info.Device = vk.device();
    info.QueueFamily = vk.graphics_queue_family();
    info.Queue = vk.graphics_queue();
    info.DescriptorPoolSize = 32;
    info.MinImageCount = 2;
    info.ImageCount = vk.swapchain_image_count();
    info.PipelineInfoMain.RenderPass = vk.render_pass();
    info.PipelineInfoMain.Subpass = 0;
    info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;

    if (!ImGui_ImplVulkan_Init(&info)) {
        if (out_error) *out_error = "ImGui_ImplVulkan_Init failed";
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        return false;
    }

    vk_ = &vk;
    initialized_ = true;
    return true;
}

void ImGuiLayer::shutdown() {
    if (!initialized_) {
        return;
    }
    if (vk_) {
        vk_->wait_idle();
    }
    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    vk_ = nullptr;
    initialized_ = false;
}

void ImGuiLayer::process_event(const SDL_Event& event) const {
    if (initialized_) {
        ImGui_ImplSDL3_ProcessEvent(&event);
    }
}

void ImGuiLayer::begin_frame() const {
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
}

void ImGuiLayer::end_frame_and_render(VkCommandBuffer cmd) const {
    ImGui::Render();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);
}

ImTextureID ImGuiLayer::register_texture(VkImageView image_view, VkImageLayout layout) const {
    return static_cast<ImTextureID>(
        reinterpret_cast<uintptr_t>(ImGui_ImplVulkan_AddTexture(image_view, layout)));
}

void ImGuiLayer::unregister_texture(ImTextureID tex_id) const {
    if (tex_id != ImTextureID_Invalid) {
        ImGui_ImplVulkan_RemoveTexture(reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(tex_id)));
    }
}

} // namespace splice::ui
