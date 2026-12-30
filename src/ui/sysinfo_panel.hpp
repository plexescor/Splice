#pragma once

#include <cstddef>
#include <string>

#include "core/timeline.hpp"
#include "gfx/vulkan_context.hpp"

namespace splice::ui {

// Draws the optional real-time Sysinfo panel: readable CPU/GPU/RAM/VRAM/Disk
// summary bars at the top (including Splice-specific RSS & Vulkan memory usage)
// with collapsible deep-dive specs below.
void draw_sysinfo_panel(const gfx::VulkanContext& vk,
                        const core::Project& project,
                        const std::string& export_dir,
                        bool* p_open,
                        size_t cache_used_bytes = 0,
                        size_t cache_budget_bytes = 0,
                        size_t cache_frame_count = 0);

} // namespace splice::ui
