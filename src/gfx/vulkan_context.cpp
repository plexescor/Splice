#include "gfx/vulkan_context.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <print>
#include <set>

#include <SDL3/SDL_vulkan.h>

namespace splice::gfx {

namespace {

std::string format_heap_flags(VkMemoryHeapFlags flags) {
    std::string out;
    auto add = [&](const char* name) {
        if (!out.empty()) out += " | ";
        out += name;
    };
    if (flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) add("DEVICE_LOCAL");
    if (flags & VK_MEMORY_HEAP_MULTI_INSTANCE_BIT) add("MULTI_INSTANCE");
    return out.empty() ? "NONE" : out;
}

std::string format_mem_type_flags(VkMemoryPropertyFlags flags) {
    std::string out;
    auto add = [&](const char* name) {
        if (!out.empty()) out += " | ";
        out += name;
    };
    if (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) add("DEVICE_LOCAL");
    if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) add("HOST_VISIBLE");
    if (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) add("HOST_COHERENT");
    if (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) add("HOST_CACHED");
    if (flags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) add("LAZILY_ALLOCATED");
    if (flags & VK_MEMORY_PROPERTY_PROTECTED_BIT) add("PROTECTED");
    if (flags & VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD) add("DEVICE_COHERENT_AMD");
    if (flags & VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD) add("DEVICE_UNCACHED_AMD");
    return out.empty() ? "NONE" : out;
}

const char* physical_device_type_name(VkPhysicalDeviceType type) noexcept {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        return "Integrated GPU";
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
        return "Discrete GPU";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
        return "Virtual GPU";
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
        return "CPU";
    default:
        return "Other";
    }
}

bool has_extension(const std::vector<VkExtensionProperties>& available, const char* name) {
    for (const auto& ext : available) {
        if (std::strcmp(ext.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

UnifiedMemoryInfo query_device_queues_and_memory(VkPhysicalDevice gpu, VkSurfaceKHR surface) {
    UnifiedMemoryInfo info{};

    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qf_count, qfs.data());

    for (uint32_t i = 0; i < qf_count; ++i) {
        const bool supports_gfx_compute =
            (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 &&
            (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
        if (supports_gfx_compute && info.graphics_queue_family == UINT32_MAX) {
            info.graphics_queue_family = i;
        }

        VkBool32 present_support = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(gpu, i, surface, &present_support);
        if (present_support == VK_TRUE && info.present_queue_family == UINT32_MAX) {
            info.present_queue_family = i;
        }
    }

    VkPhysicalDeviceMemoryProperties mem_props{};
    vkGetPhysicalDeviceMemoryProperties(gpu, &mem_props);
    constexpr VkMemoryPropertyFlags kUnifiedFlags =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
        if ((mem_props.memoryTypes[i].propertyFlags & kUnifiedFlags) == kUnifiedFlags) {
            info.has_device_local_host_coherent = true;
            const uint32_t heap_idx = mem_props.memoryTypes[i].heapIndex;
            info.unified_heap_bytes =
                std::max(info.unified_heap_bytes, mem_props.memoryHeaps[heap_idx].size);
        }
    }

    return info;
}

} // namespace

VulkanContext::~VulkanContext() {
    shutdown();
}

void VulkanContext::wait_idle() const {
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
    }
}

void VulkanContext::dump_memory_and_interop_info() const {
    if (physical_device_ == VK_NULL_HANDLE) {
        std::println("[meminfo] No physical device selected");
        return;
    }

    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> exts(ext_count);
    vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &ext_count, exts.data());

    const bool has_budget = has_extension(exts, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    const bool has_ext_mem_fd = has_extension(exts, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    const bool has_dma_buf = has_extension(exts, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    const bool has_drm_mod = has_extension(exts, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);

    std::println("\n=== vkGetPhysicalDeviceMemoryProperties ===");
    std::println("Device: {}", device_name_);
    std::println("Extensions:");
    std::println("  VK_EXT_memory_budget:             {}", has_budget ? "AVAILABLE" : "NOT AVAILABLE");
    std::println("  VK_KHR_external_memory_fd:        {}", has_ext_mem_fd ? "AVAILABLE" : "NOT AVAILABLE");
    std::println("  VK_EXT_external_memory_dma_buf:   {}", has_dma_buf ? "AVAILABLE" : "NOT AVAILABLE");
    std::println("  VK_EXT_image_drm_format_modifier: {}", has_drm_mod ? "AVAILABLE" : "NOT AVAILABLE");

    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget_props{};
    budget_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;

    VkPhysicalDeviceMemoryProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    if (has_budget) {
        props2.pNext = &budget_props;
    }
    vkGetPhysicalDeviceMemoryProperties2(physical_device_, &props2);

    const auto& mp = props2.memoryProperties;
    std::println("\nMemory Heaps ({}):", mp.memoryHeapCount);
    for (uint32_t i = 0; i < mp.memoryHeapCount; ++i) {
        const auto& h = mp.memoryHeaps[i];
        const double gib = static_cast<double>(h.size) / (1024.0 * 1024.0 * 1024.0);
        std::println("  Heap [{}]: {:13d} bytes ({:6.2f} GiB)  flags=[{}]",
                     i, h.size, gib, format_heap_flags(h.flags));
        if (has_budget) {
            const double budget_gib = static_cast<double>(budget_props.heapBudget[i]) / (1024.0 * 1024.0 * 1024.0);
            const double usage_gib = static_cast<double>(budget_props.heapUsage[i]) / (1024.0 * 1024.0 * 1024.0);
            std::println("            budget={:13d} bytes ({:.2f} GiB)  usage={:13d} bytes ({:.2f} GiB)",
                         budget_props.heapBudget[i], budget_gib,
                         budget_props.heapUsage[i], usage_gib);
        }
    }

    std::println("\nMemory Types ({}):", mp.memoryTypeCount);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        const auto& t = mp.memoryTypes[i];
        std::println("  Type [{:2d}]: heap={}  flags=[{}]",
                     i, t.heapIndex, format_mem_type_flags(t.propertyFlags));
    }

    auto check_linear_format = [&](VkFormat fmt, const char* name) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(physical_device_, fmt, &fp);
        const bool sampled = (fp.linearTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
        const bool storage = (fp.linearTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
        const bool blit_src = (fp.linearTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0;
        const bool transfer_src = (fp.linearTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) != 0;
        std::println("  LINEAR {:30s}: sampled={} storage={} transfer_src={} blit_src={}",
                     name, sampled ? "Y" : "N", storage ? "Y" : "N",
                     transfer_src ? "Y" : "N", blit_src ? "Y" : "N");
    };

    std::println("\nVK_IMAGE_TILING_LINEAR Format Support:");
    check_linear_format(VK_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM");
    check_linear_format(VK_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM");
    check_linear_format(VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, "G8_B8R8_2PLANE_420_UNORM");
    check_linear_format(VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM, "G8_B8_R8_3PLANE_420_UNORM");
    std::println("============================================\n");
}

void VulkanContext::shutdown() {
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
    }

    for (VkSemaphore s : image_available_semaphores_) {
        if (s != VK_NULL_HANDLE) {
            vkDestroySemaphore(device_, s, nullptr);
        }
    }
    image_available_semaphores_.clear();

    for (VkSemaphore s : render_finished_semaphores_) {
        if (s != VK_NULL_HANDLE) {
            vkDestroySemaphore(device_, s, nullptr);
        }
    }
    render_finished_semaphores_.clear();

    for (VkFence f : in_flight_fences_) {
        if (f != VK_NULL_HANDLE) {
            vkDestroyFence(device_, f, nullptr);
        }
    }
    in_flight_fences_.clear();

    if (command_pool_ != VK_NULL_HANDLE) {
        vkDestroyCommandPool(device_, command_pool_, nullptr);
        command_pool_ = VK_NULL_HANDLE;
    }
    command_buffers_.clear();

    destroy_swapchain();

    if (render_pass_ != VK_NULL_HANDLE) {
        vkDestroyRenderPass(device_, render_pass_, nullptr);
        render_pass_ = VK_NULL_HANDLE;
    }

    if (allocator_ != VK_NULL_HANDLE) {
        vmaDestroyAllocator(allocator_);
        allocator_ = VK_NULL_HANDLE;
    }

    if (device_ != VK_NULL_HANDLE) {
        vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
    }

    if (surface_ != VK_NULL_HANDLE) {
        SDL_Vulkan_DestroySurface(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }

    if (instance_ != VK_NULL_HANDLE) {
        vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
    }

    if (window_ != nullptr) {
        SDL_DestroyWindow(window_);
        window_ = nullptr;
    }

    SDL_Quit();
}

bool VulkanContext::initialize(const std::string& title, int width, int height) {
    last_error_.clear();

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        last_error_ = std::string("SDL_Init(VIDEO) failed: ") + SDL_GetError();
        return false;
    }

    std::println("[vulkan] SDL video driver: {}", SDL_GetCurrentVideoDriver()
                                                      ? SDL_GetCurrentVideoDriver()
                                                      : "unknown");

    window_ = SDL_CreateWindow(title.c_str(), width, height,
                               SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
    if (!window_) {
        last_error_ = std::string("SDL_CreateWindow failed: ") + SDL_GetError();
        shutdown();
        return false;
    }

    if (!create_instance() ||
        !create_surface() ||
        !pick_physical_device() ||
        !create_logical_device() ||
        !create_allocator() ||
        !create_swapchain() ||
        !create_render_pass() ||
        !create_framebuffers() ||
        !create_command_objects() ||
        !create_sync_objects()) {
        shutdown();
        return false;
    }

    return true;
}

bool VulkanContext::create_instance() {
    uint32_t sdl_ext_count = 0;
    const char* const* sdl_exts = SDL_Vulkan_GetInstanceExtensions(&sdl_ext_count);
    if (!sdl_exts || sdl_ext_count == 0) {
        last_error_ = std::string("SDL_Vulkan_GetInstanceExtensions failed: ") + SDL_GetError();
        return false;
    }

    std::vector<const char*> extensions(sdl_exts, sdl_exts + sdl_ext_count);

    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "Splice";
    app_info.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
    app_info.pEngineName = "SpliceEngine";
    app_info.engineVersion = VK_MAKE_VERSION(0, 1, 0);
    app_info.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app_info;
    ci.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    ci.ppEnabledExtensionNames = extensions.data();

    const VkResult res = vkCreateInstance(&ci, nullptr, &instance_);
    if (res != VK_SUCCESS) {
        last_error_ = "vkCreateInstance failed (VkResult=" + std::to_string(res) + ")";
        return false;
    }
    return true;
}

bool VulkanContext::create_surface() {
    if (!SDL_Vulkan_CreateSurface(window_, instance_, nullptr, &surface_)) {
        last_error_ = std::string("SDL_Vulkan_CreateSurface failed: ") + SDL_GetError();
        return false;
    }
    return true;
}

bool VulkanContext::pick_physical_device() {
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance_, &count, nullptr);
    if (count == 0) {
        last_error_ = "No Vulkan physical devices found";
        return false;
    }

    std::vector<VkPhysicalDevice> gpus(count);
    vkEnumeratePhysicalDevices(instance_, &count, gpus.data());

    int best_score = -1;
    for (VkPhysicalDevice gpu : gpus) {
        uint32_t ext_count = 0;
        vkEnumerateDeviceExtensionProperties(gpu, nullptr, &ext_count, nullptr);
        std::vector<VkExtensionProperties> exts(ext_count);
        vkEnumerateDeviceExtensionProperties(gpu, nullptr, &ext_count, exts.data());
        if (!has_extension(exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
            continue;
        }

        const UnifiedMemoryInfo info = query_device_queues_and_memory(gpu, surface_);
        if (info.graphics_queue_family == UINT32_MAX || info.present_queue_family == UINT32_MAX) {
            continue;
        }

        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(gpu, &props);

        int score = 0;
        // Strongly prefer integrated GPU (target architecture for Splice).
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            score += 1000;
        } else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            score += 500;
        }
        if (info.has_device_local_host_coherent) {
            score += 250;
        }

        if (score > best_score) {
            best_score = score;
            physical_device_ = gpu;
            mem_info_ = info;
            device_name_ = props.deviceName;
        }
    }

    if (physical_device_ == VK_NULL_HANDLE) {
        last_error_ = "No suitable Vulkan GPU with graphics+compute+present+swapchain found";
        return false;
    }

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physical_device_, &props);
    std::println("[vulkan] Selected GPU: {} ({}, Vulkan {}.{}.{})",
                 props.deviceName,
                 physical_device_type_name(props.deviceType),
                 VK_API_VERSION_MAJOR(props.apiVersion),
                 VK_API_VERSION_MINOR(props.apiVersion),
                 VK_API_VERSION_PATCH(props.apiVersion));
    std::println("[vulkan] Unified memory (DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT): {} ({:.1f} GiB heap)",
                 mem_info_.has_device_local_host_coherent ? "YES" : "NO",
                 static_cast<double>(mem_info_.unified_heap_bytes) / (1024.0 * 1024.0 * 1024.0));
    return true;
}

std::string VulkanContext::format_memory_property_flags(VkMemoryPropertyFlags flags) {
    return format_mem_type_flags(flags);
}

VmaAllocationCreateInfo VulkanContext::unified_alloc_info(bool mapped) noexcept {
    VmaAllocationCreateInfo ci{};
    ci.usage = VMA_MEMORY_USAGE_UNKNOWN;
    ci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    ci.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    if (mapped) {
        ci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    }
    return ci;
}

uint32_t VulkanContext::find_memory_type(uint32_t type_bits,
                                         VkMemoryPropertyFlags required_flags,
                                         VkMemoryPropertyFlags preferred_flags) const noexcept {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(physical_device_, &mp);

    uint32_t fallback = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) == 0) {
            continue;
        }
        const VkMemoryPropertyFlags props = mp.memoryTypes[i].propertyFlags;
        if ((props & required_flags) != required_flags) {
            continue;
        }
        if ((props & preferred_flags) == preferred_flags) {
            return i;
        }
        if (fallback == UINT32_MAX) {
            fallback = i;
        }
    }
    return fallback;
}

uint32_t VulkanContext::memory_type_heap_index(uint32_t memory_type_index) const noexcept {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(physical_device_, &mp);
    if (memory_type_index >= mp.memoryTypeCount) {
        return UINT32_MAX;
    }
    return mp.memoryTypes[memory_type_index].heapIndex;
}

VkMemoryPropertyFlags VulkanContext::memory_type_flags(uint32_t memory_type_index) const noexcept {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(physical_device_, &mp);
    if (memory_type_index >= mp.memoryTypeCount) {
        return 0;
    }
    return mp.memoryTypes[memory_type_index].propertyFlags;
}

HeapBudgetSnapshot VulkanContext::query_memory_budget() const {
    HeapBudgetSnapshot snap{};
    if (physical_device_ == VK_NULL_HANDLE) {
        return snap;
    }

    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget_props{};
    budget_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;

    VkPhysicalDeviceMemoryProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    if (has_memory_budget_) {
        props2.pNext = &budget_props;
    }
    vkGetPhysicalDeviceMemoryProperties2(physical_device_, &props2);

    const auto& mp = props2.memoryProperties;
    snap.heap_count = mp.memoryHeapCount;
    snap.from_ext_memory_budget = has_memory_budget_;
    snap.heap_sizes.resize(mp.memoryHeapCount);
    snap.heap_budgets.resize(mp.memoryHeapCount);
    snap.heap_usages.resize(mp.memoryHeapCount);
    snap.heap_flags.resize(mp.memoryHeapCount);

    for (uint32_t i = 0; i < mp.memoryHeapCount; ++i) {
        snap.heap_sizes[i] = mp.memoryHeaps[i].size;
        snap.heap_flags[i] = mp.memoryHeaps[i].flags;
        snap.total_size_bytes += mp.memoryHeaps[i].size;
        if (has_memory_budget_) {
            snap.heap_budgets[i] = budget_props.heapBudget[i];
            snap.heap_usages[i] = budget_props.heapUsage[i];
            snap.total_budget_bytes += budget_props.heapBudget[i];
            snap.total_usage_bytes += budget_props.heapUsage[i];
        } else {
            snap.heap_budgets[i] = mp.memoryHeaps[i].size;
            snap.heap_usages[i] = 0;
            snap.total_budget_bytes += mp.memoryHeaps[i].size;
        }
    }
    return snap;
}

bool VulkanContext::execute_immediate(const std::function<void(VkCommandBuffer)>& record) const {
    if (device_ == VK_NULL_HANDLE || command_pool_ == VK_NULL_HANDLE || !record) {
        return false;
    }

    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = command_pool_;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(device_, &cbai, &cmd) != VK_SUCCESS) {
        return false;
    }

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    record(cmd);

    vkEndCommandBuffer(cmd);

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    if (vkCreateFence(device_, &fci, nullptr, &fence) != VK_SUCCESS) {
        vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);
        return false;
    }

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;

    const VkResult submit_res = vkQueueSubmit(graphics_queue_, 1, &si, fence);
    if (submit_res == VK_SUCCESS) {
        vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX);
    }

    vkDestroyFence(device_, fence, nullptr);
    vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);
    return submit_res == VK_SUCCESS;
}

bool VulkanContext::create_logical_device() {
    std::set<uint32_t> unique_families = {
        mem_info_.graphics_queue_family,
        mem_info_.present_queue_family,
    };

    const float priority = 1.0f;
    std::vector<VkDeviceQueueCreateInfo> queue_infos;
    for (uint32_t family : unique_families) {
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;
        queue_infos.push_back(qci);
    }

    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> available(ext_count);
    vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &ext_count, available.data());

    std::vector<const char*> device_exts = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};

    has_memory_budget_ = has_extension(available, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    if (has_memory_budget_) {
        device_exts.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    }

    const bool has_ext_mem_fd = has_extension(available, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    const bool has_dma_buf = has_extension(available, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    const bool has_drm_mod = has_extension(available, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    has_dma_buf_interop_ = has_ext_mem_fd && has_dma_buf && has_drm_mod;

    if (has_dma_buf_interop_) {
        device_exts.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        device_exts.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        device_exts.push_back(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    }

    VkDeviceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    ci.queueCreateInfoCount = static_cast<uint32_t>(queue_infos.size());
    ci.pQueueCreateInfos = queue_infos.data();
    ci.enabledExtensionCount = static_cast<uint32_t>(device_exts.size());
    ci.ppEnabledExtensionNames = device_exts.data();

    const VkResult res = vkCreateDevice(physical_device_, &ci, nullptr, &device_);
    if (res != VK_SUCCESS) {
        last_error_ = "vkCreateDevice failed (VkResult=" + std::to_string(res) + ")";
        return false;
    }

    vkGetDeviceQueue(device_, mem_info_.graphics_queue_family, 0, &graphics_queue_);
    vkGetDeviceQueue(device_, mem_info_.present_queue_family, 0, &present_queue_);

    if (has_dma_buf_interop_) {
        vkGetMemoryFdPropertiesKHR_ = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
            vkGetDeviceProcAddr(device_, "vkGetMemoryFdPropertiesKHR"));
        if (!vkGetMemoryFdPropertiesKHR_) {
            std::println("[vulkan] WARNING: vkGetMemoryFdPropertiesKHR not resolved; DMA-BUF interop disabled");
            has_dma_buf_interop_ = false;
        }
    }

    std::println("[vulkan] Extensions enabled: memory_budget={} dma_buf_interop={}",
                 has_memory_budget_ ? "YES" : "NO",
                 has_dma_buf_interop_ ? "YES" : "NO");
    return true;
}

bool VulkanContext::create_allocator() {
    VmaVulkanFunctions vma_funcs{};
    vma_funcs.vkGetInstanceProcAddr = &vkGetInstanceProcAddr;
    vma_funcs.vkGetDeviceProcAddr = &vkGetDeviceProcAddr;

    VmaAllocatorCreateInfo aci{};
    aci.vulkanApiVersion = VK_API_VERSION_1_3;
    aci.physicalDevice = physical_device_;
    aci.device = device_;
    aci.instance = instance_;
    aci.pVulkanFunctions = &vma_funcs;
    if (has_memory_budget_) {
        aci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
    }

    const VkResult res = vmaCreateAllocator(&aci, &allocator_);
    if (res != VK_SUCCESS) {
        last_error_ = "vmaCreateAllocator failed (VkResult=" + std::to_string(res) + ")";
        return false;
    }
    return true;
}

bool VulkanContext::create_swapchain() {
    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device_, surface_, &caps);

    uint32_t fmt_count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_, &fmt_count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fmt_count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_, &fmt_count, formats.data());

    VkSurfaceFormatKHR chosen = formats[0];
    for (const auto& f : formats) {
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = f;
            break;
        }
    }

    int w = 0;
    int h = 0;
    SDL_GetWindowSizeInPixels(window_, &w, &h);
    VkExtent2D extent{};
    if (caps.currentExtent.width != UINT32_MAX) {
        extent = caps.currentExtent;
    } else {
        extent.width = std::clamp(static_cast<uint32_t>(w), caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(static_cast<uint32_t>(h), caps.minImageExtent.height, caps.maxImageExtent.height);
    }

    if (extent.width == 0 || extent.height == 0) {
        return false;
    }

    uint32_t image_count = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) {
        image_count = caps.maxImageCount;
    }

    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = surface_;
    sci.minImageCount = image_count;
    sci.imageFormat = chosen.format;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = extent;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

    const uint32_t queue_family_indices[] = {
        mem_info_.graphics_queue_family,
        mem_info_.present_queue_family,
    };
    if (mem_info_.graphics_queue_family != mem_info_.present_queue_family) {
        sci.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        sci.queueFamilyIndexCount = 2;
        sci.pQueueFamilyIndices = queue_family_indices;
    } else {
        sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }

    // Strict Wayland V-sync (FIFO) locks presentation 1:1 to the monitor refresh
    // rate — eliminating software-timer/MAILBOX phase beat (matches mpv's pacing).
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sci.clipped = VK_TRUE;

    std::println("[vulkan] Present mode: FIFO (Wayland V-sync)");

    const VkResult res = vkCreateSwapchainKHR(device_, &sci, nullptr, &swapchain_);
    if (res != VK_SUCCESS) {
        last_error_ = "vkCreateSwapchainKHR failed (VkResult=" + std::to_string(res) + ")";
        return false;
    }

    swapchain_format_ = chosen.format;
    swapchain_extent_ = extent;

    uint32_t sc_img_count = 0;
    vkGetSwapchainImagesKHR(device_, swapchain_, &sc_img_count, nullptr);
    swapchain_images_.resize(sc_img_count);
    vkGetSwapchainImagesKHR(device_, swapchain_, &sc_img_count, swapchain_images_.data());

    swapchain_image_views_.resize(sc_img_count);
    for (uint32_t i = 0; i < sc_img_count; ++i) {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = swapchain_images_[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = swapchain_format_;
        ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ivci.subresourceRange.baseMipLevel = 0;
        ivci.subresourceRange.levelCount = 1;
        ivci.subresourceRange.baseArrayLayer = 0;
        ivci.subresourceRange.layerCount = 1;
        if (vkCreateImageView(device_, &ivci, nullptr, &swapchain_image_views_[i]) != VK_SUCCESS) {
            last_error_ = "vkCreateImageView failed for swapchain image";
            return false;
        }
    }

    return true;
}

void VulkanContext::destroy_swapchain() {
    for (VkFramebuffer fb : framebuffers_) {
        if (fb != VK_NULL_HANDLE) {
            vkDestroyFramebuffer(device_, fb, nullptr);
        }
    }
    framebuffers_.clear();

    for (VkImageView view : swapchain_image_views_) {
        if (view != VK_NULL_HANDLE) {
            vkDestroyImageView(device_, view, nullptr);
        }
    }
    swapchain_image_views_.clear();
    swapchain_images_.clear();

    if (swapchain_ != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        swapchain_ = VK_NULL_HANDLE;
    }
}

bool VulkanContext::create_render_pass() {
    VkAttachmentDescription color{};
    color.format = swapchain_format_;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference color_ref{};
    color_ref.attachment = 0;
    color_ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_ref;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rpci{};
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = 1;
    rpci.pAttachments = &color;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &subpass;
    rpci.dependencyCount = 1;
    rpci.pDependencies = &dep;

    const VkResult res = vkCreateRenderPass(device_, &rpci, nullptr, &render_pass_);
    if (res != VK_SUCCESS) {
        last_error_ = "vkCreateRenderPass failed (VkResult=" + std::to_string(res) + ")";
        return false;
    }
    return true;
}

bool VulkanContext::create_framebuffers() {
    framebuffers_.resize(swapchain_image_views_.size());
    for (size_t i = 0; i < swapchain_image_views_.size(); ++i) {
        VkImageView attachments[] = {swapchain_image_views_[i]};
        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = render_pass_;
        fci.attachmentCount = 1;
        fci.pAttachments = attachments;
        fci.width = swapchain_extent_.width;
        fci.height = swapchain_extent_.height;
        fci.layers = 1;
        if (vkCreateFramebuffer(device_, &fci, nullptr, &framebuffers_[i]) != VK_SUCCESS) {
            last_error_ = "vkCreateFramebuffer failed";
            return false;
        }
    }
    return true;
}

bool VulkanContext::create_command_objects() {
    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = mem_info_.graphics_queue_family;
    if (vkCreateCommandPool(device_, &cpci, nullptr, &command_pool_) != VK_SUCCESS) {
        last_error_ = "vkCreateCommandPool failed";
        return false;
    }

    command_buffers_.resize(kMaxFramesInFlight);
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = command_pool_;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = kMaxFramesInFlight;
    if (vkAllocateCommandBuffers(device_, &cbai, command_buffers_.data()) != VK_SUCCESS) {
        last_error_ = "vkAllocateCommandBuffers failed";
        return false;
    }
    return true;
}

bool VulkanContext::create_sync_objects() {
    image_available_semaphores_.resize(kMaxFramesInFlight);
    render_finished_semaphores_.resize(kMaxFramesInFlight);
    in_flight_fences_.resize(kMaxFramesInFlight);

    VkSemaphoreCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;

    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        if (vkCreateSemaphore(device_, &sci, nullptr, &image_available_semaphores_[i]) != VK_SUCCESS ||
            vkCreateSemaphore(device_, &sci, nullptr, &render_finished_semaphores_[i]) != VK_SUCCESS ||
            vkCreateFence(device_, &fci, nullptr, &in_flight_fences_[i]) != VK_SUCCESS) {
            last_error_ = "Failed to create sync objects";
            return false;
        }
    }
    return true;
}

bool VulkanContext::recreate_swapchain() {
    int w = 0;
    int h = 0;
    SDL_GetWindowSizeInPixels(window_, &w, &h);
    if (w == 0 || h == 0) {
        return false;
    }

    vkDeviceWaitIdle(device_);
    destroy_swapchain();
    if (!create_swapchain() || !create_framebuffers()) {
        return false;
    }
    framebuffer_resized_ = false;
    return true;
}

bool VulkanContext::draw_clear_frame(float r, float g, float b, float a) {
    return render_frame(r, g, b, a, nullptr);
}

bool VulkanContext::render_frame(float r, float g, float b, float a,
                                 const std::function<void(VkCommandBuffer)>& record_in_pass,
                                 const std::function<void(VkCommandBuffer)>& record_pre_pass,
                                 bool* out_pre_pass_ran) {
    if (out_pre_pass_ran) *out_pre_pass_ran = false;
    if (framebuffer_resized_) {
        if (!recreate_swapchain()) {
            return true;
        }
    }

    vkWaitForFences(device_, 1, &in_flight_fences_[current_frame_], VK_TRUE, UINT64_MAX);

    uint32_t image_index = 0;
    VkResult res = vkAcquireNextImageKHR(
        device_, swapchain_, UINT64_MAX,
        image_available_semaphores_[current_frame_], VK_NULL_HANDLE, &image_index);

    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain();
        return true;
    }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
        last_error_ = "vkAcquireNextImageKHR failed (VkResult=" + std::to_string(res) + ")";
        return false;
    }

    vkResetFences(device_, 1, &in_flight_fences_[current_frame_]);

    VkCommandBuffer cmd = command_buffers_[current_frame_];
    vkResetCommandBuffer(cmd, 0);

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vkBeginCommandBuffer(cmd, &bi);

    VkClearValue clear_value{};
    clear_value.color = {{r, g, b, a}};

    VkRenderPassBeginInfo rpbi{};
    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = render_pass_;
    rpbi.framebuffer = framebuffers_[image_index];
    rpbi.renderArea.offset = {0, 0};
    rpbi.renderArea.extent = swapchain_extent_;
    rpbi.clearValueCount = 1;
    rpbi.pClearValues = &clear_value;

    if (record_pre_pass) {
        record_pre_pass(cmd);
        if (out_pre_pass_ran) *out_pre_pass_ran = true;
    }

    vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    if (record_in_pass) {
        record_in_pass(cmd);
    }
    vkCmdEndRenderPass(cmd);
    vkEndCommandBuffer(cmd);

    VkSemaphore wait_sems[] = {image_available_semaphores_[current_frame_]};
    VkPipelineStageFlags wait_stages[] = {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT};
    VkSemaphore signal_sems[] = {render_finished_semaphores_[current_frame_]};

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = wait_sems;
    si.pWaitDstStageMask = wait_stages;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = signal_sems;

    res = vkQueueSubmit(graphics_queue_, 1, &si, in_flight_fences_[current_frame_]);
    if (res != VK_SUCCESS) {
        last_error_ = "vkQueueSubmit failed (VkResult=" + std::to_string(res) + ")";
        return false;
    }

    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = signal_sems;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &image_index;

    res = vkQueuePresentKHR(present_queue_, &pi);
    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR || framebuffer_resized_) {
        recreate_swapchain();
    } else if (res != VK_SUCCESS) {
        last_error_ = "vkQueuePresentKHR failed (VkResult=" + std::to_string(res) + ")";
        return false;
    }

    current_frame_ = (current_frame_ + 1) % kMaxFramesInFlight;
    return true;
}

} // namespace splice::gfx
