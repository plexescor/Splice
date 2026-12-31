#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <vulkan/vulkan.h>

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#include <vk_mem_alloc.h>

namespace splice::gfx {

struct UnifiedMemoryInfo {
    bool has_device_local_host_coherent = false;
    VkDeviceSize unified_heap_bytes = 0;
    uint32_t graphics_queue_family = UINT32_MAX;
    uint32_t present_queue_family = UINT32_MAX;
};

struct HeapBudgetSnapshot {
    uint32_t heap_count = 0;
    uint64_t total_size_bytes = 0;
    uint64_t total_budget_bytes = 0;
    uint64_t total_usage_bytes = 0;
    std::vector<uint64_t> heap_sizes;
    std::vector<uint64_t> heap_budgets;
    std::vector<uint64_t> heap_usages;
    std::vector<VkMemoryHeapFlags> heap_flags;
    bool from_ext_memory_budget = false;
};

class VulkanContext {
public:
    VulkanContext() = default;
    ~VulkanContext();

    VulkanContext(const VulkanContext&) = delete;
    VulkanContext& operator=(const VulkanContext&) = delete;

    // Initializes SDL3 (if window_out is requested), Vulkan instance, surface,
    // physical/logical device (preferring iGPU), VMA allocator, swapchain, and
    // per-frame sync objects.
    bool initialize(const std::string& title = "Splice", int width = 1280, int height = 720);
    void shutdown();

    // Renders a single clear-color frame to the swapchain.
    bool draw_clear_frame(float r, float g, float b, float a = 1.0f);

    // Renders a frame to the swapchain, optionally invoking `record_pre_pass`
    // directly into the same command buffer BEFORE the render pass (zero CPU fence stall!),
    // and `record_in_pass` inside the main VkRenderPass.
    bool render_frame(float r, float g, float b, float a,
                      const std::function<void(VkCommandBuffer)>& record_in_pass,
                      const std::function<void(VkCommandBuffer)>& record_pre_pass = {},
                      bool* out_pre_pass_ran = nullptr);

    [[nodiscard]] uint32_t current_frame_index() const noexcept { return current_frame_; }

    // Dumps vkGetPhysicalDeviceMemoryProperties (all heaps & types), memory budget
    // extension status, and relevant image/interop extension availability.
    void dump_memory_and_interop_info() const;

    // Live heap budget snapshot via VK_EXT_memory_budget (or raw heap sizes fallback).
    [[nodiscard]] HeapBudgetSnapshot query_memory_budget() const;

    // Standard VMA allocation flags for CPU-mappable unified memory allocations:
    // prefers Heap 1 (DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT) with fallback to Heap 0.
    [[nodiscard]] static VmaAllocationCreateInfo unified_alloc_info(bool mapped = true) noexcept;

    // Finds memory type index from type_bits preferring required/preferred flags.
    [[nodiscard]] uint32_t find_memory_type(uint32_t type_bits,
                                            VkMemoryPropertyFlags required_flags,
                                            VkMemoryPropertyFlags preferred_flags = 0) const noexcept;

    // Executes a one-shot command buffer synchronously on the graphics/compute queue.
    bool execute_immediate(const std::function<void(VkCommandBuffer)>& record) const;

    [[nodiscard]] bool has_memory_budget() const noexcept { return has_memory_budget_; }
    [[nodiscard]] bool has_dma_buf_interop() const noexcept { return has_dma_buf_interop_; }
    [[nodiscard]] PFN_vkGetMemoryFdPropertiesKHR get_memory_fd_properties_fn() const noexcept {
        return vkGetMemoryFdPropertiesKHR_;
    }
    [[nodiscard]] static std::string format_memory_property_flags(VkMemoryPropertyFlags flags);
    [[nodiscard]] uint32_t memory_type_heap_index(uint32_t memory_type_index) const noexcept;
    [[nodiscard]] VkMemoryPropertyFlags memory_type_flags(uint32_t memory_type_index) const noexcept;

    // Requests swapchain recreation (e.g. after SDL_EVENT_WINDOW_RESIZED).
    void request_resize() noexcept { framebuffer_resized_ = true; }
    bool recreate_swapchain();

    void wait_idle() const;

    [[nodiscard]] bool is_valid() const noexcept { return device_ != VK_NULL_HANDLE; }
    [[nodiscard]] SDL_Window* window() const noexcept { return window_; }
    [[nodiscard]] VkInstance instance() const noexcept { return instance_; }
    [[nodiscard]] VkPhysicalDevice physical_device() const noexcept { return physical_device_; }
    [[nodiscard]] VkDevice device() const noexcept { return device_; }
    [[nodiscard]] VmaAllocator allocator() const noexcept { return allocator_; }
    [[nodiscard]] VkQueue graphics_queue() const noexcept { return graphics_queue_; }
    [[nodiscard]] uint32_t graphics_queue_family() const noexcept { return mem_info_.graphics_queue_family; }
    [[nodiscard]] VkRenderPass render_pass() const noexcept { return render_pass_; }
    [[nodiscard]] VkFormat swapchain_format() const noexcept { return swapchain_format_; }
    [[nodiscard]] VkExtent2D swapchain_extent() const noexcept { return swapchain_extent_; }
    [[nodiscard]] uint32_t swapchain_image_count() const noexcept {
        return static_cast<uint32_t>(swapchain_images_.size());
    }
    [[nodiscard]] const UnifiedMemoryInfo& memory_info() const noexcept { return mem_info_; }
    [[nodiscard]] const std::string& device_name() const noexcept { return device_name_; }
    [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

    static constexpr uint32_t kMaxFramesInFlight = 2;

private:
    bool create_instance();
    bool create_surface();
    bool pick_physical_device();
    bool create_logical_device();
    bool create_allocator();
    bool create_swapchain();
    void destroy_swapchain();
    bool create_render_pass();
    bool create_framebuffers();
    bool create_command_objects();
    bool create_sync_objects();

    SDL_Window* window_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VmaAllocator allocator_ = VK_NULL_HANDLE;

    VkQueue graphics_queue_ = VK_NULL_HANDLE;
    VkQueue present_queue_ = VK_NULL_HANDLE;

    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat swapchain_format_ = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D swapchain_extent_{};
    std::vector<VkImage> swapchain_images_;
    std::vector<VkImageView> swapchain_image_views_;
    std::vector<VkFramebuffer> framebuffers_;

    VkRenderPass render_pass_ = VK_NULL_HANDLE;
    VkCommandPool command_pool_ = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> command_buffers_;

    std::vector<VkSemaphore> image_available_semaphores_;
    std::vector<VkSemaphore> render_finished_semaphores_;
    std::vector<VkFence> in_flight_fences_;
    uint32_t current_frame_ = 0;
    bool framebuffer_resized_ = false;

    UnifiedMemoryInfo mem_info_{};
    bool has_memory_budget_ = false;
    bool has_dma_buf_interop_ = false;
    PFN_vkGetMemoryFdPropertiesKHR vkGetMemoryFdPropertiesKHR_ = nullptr;
    std::string device_name_;
    std::string last_error_;
};

} // namespace splice::gfx
