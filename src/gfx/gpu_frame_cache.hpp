#pragma once

#include <cstdint>
#include <unordered_map>

#include "gfx/gpu_frame.hpp"
#include "gfx/vulkan_context.hpp"

namespace splice::gfx {

// Bounded LRU cache for decoded GPU frames with live VK_EXT_memory_budget
// monitoring and graceful eviction before hitting the iGPU heap ceiling.
class GpuFrameCache {
public:
    explicit GpuFrameCache(VulkanContext& vk, double budget_fraction = 0.85,
                           uint64_t manual_ceiling_bytes = 0);

    // Inserts or replaces a frame for `key`. Evicts LRU entries if combined heap
    // usage exceeds the budget threshold (or if manual_ceiling_bytes is exceeded).
    void put(uint64_t key, GpuFrame&& frame);

    // Returns pointer to cached frame (touching LRU timestamp) or nullptr.
    GpuFrame* get(uint64_t key);

    // Evicts least-recently-used entries until usage is below target or cache is empty.
    // Returns number of frames evicted.
    size_t evict_until_under_budget(uint64_t pending_bytes = 0);

    // Forces eviction of the single least-recently-used frame. Returns true if evicted.
    bool evict_lru_one();

    void clear();

    [[nodiscard]] size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] uint64_t tracked_bytes() const noexcept { return tracked_bytes_; }
    [[nodiscard]] uint64_t total_evictions() const noexcept { return total_evictions_; }

private:
    bool is_over_budget(uint64_t pending_bytes) const;

    VulkanContext& vk_;
    double budget_fraction_ = 0.85;
    uint64_t manual_ceiling_bytes_ = 0;
    uint64_t tick_ = 0;
    uint64_t tracked_bytes_ = 0;
    uint64_t total_evictions_ = 0;
    std::unordered_map<uint64_t, GpuFrame> entries_;
};

} // namespace splice::gfx
