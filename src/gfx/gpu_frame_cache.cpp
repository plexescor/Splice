#include "gfx/gpu_frame_cache.hpp"

#include <limits>
#include <print>

namespace splice::gfx {

GpuFrameCache::GpuFrameCache(VulkanContext& vk, double budget_fraction,
                             uint64_t manual_ceiling_bytes)
    : vk_(vk),
      budget_fraction_(budget_fraction),
      manual_ceiling_bytes_(manual_ceiling_bytes) {}

bool GpuFrameCache::is_over_budget(uint64_t pending_bytes) const {
    if (manual_ceiling_bytes_ > 0 && tracked_bytes_ + pending_bytes > manual_ceiling_bytes_) {
        return true;
    }

    const HeapBudgetSnapshot snap = vk_.query_memory_budget();
    if (snap.total_budget_bytes == 0) {
        return false;
    }

    const uint64_t threshold =
        static_cast<uint64_t>(static_cast<double>(snap.total_budget_bytes) * budget_fraction_);
    if (snap.from_ext_memory_budget) {
        return (snap.total_usage_bytes + pending_bytes) > threshold;
    }
    return (tracked_bytes_ + pending_bytes) > threshold;
}

bool GpuFrameCache::evict_lru_one() {
    if (entries_.empty()) {
        return false;
    }

    auto oldest_it = entries_.begin();
    uint64_t oldest_tick = std::numeric_limits<uint64_t>::max();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->second.last_used_tick() < oldest_tick) {
            oldest_tick = it->second.last_used_tick();
            oldest_it = it;
        }
    }

    const uint64_t key = oldest_it->first;
    const uint64_t freed = oldest_it->second.approx_bytes();
    tracked_bytes_ = (tracked_bytes_ >= freed) ? (tracked_bytes_ - freed) : 0;
    entries_.erase(oldest_it);
    ++total_evictions_;

    std::println("[cache] LRU evicted frame key={} (freed {:.2f} MiB, remaining={} frames, {:.2f} MiB tracked)",
                 key,
                 static_cast<double>(freed) / (1024.0 * 1024.0),
                 entries_.size(),
                 static_cast<double>(tracked_bytes_) / (1024.0 * 1024.0));
    return true;
}

size_t GpuFrameCache::evict_until_under_budget(uint64_t pending_bytes) {
    size_t evicted = 0;
    while (!entries_.empty() && is_over_budget(pending_bytes)) {
        if (!evict_lru_one()) {
            break;
        }
        ++evicted;
    }
    return evicted;
}

void GpuFrameCache::put(uint64_t key, GpuFrame&& frame) {
    const uint64_t incoming = frame.approx_bytes();

    if (auto existing = entries_.find(key); existing != entries_.end()) {
        const uint64_t old_bytes = existing->second.approx_bytes();
        tracked_bytes_ = (tracked_bytes_ >= old_bytes) ? (tracked_bytes_ - old_bytes) : 0;
        entries_.erase(existing);
    }

    const size_t evicted = evict_until_under_budget(incoming);
    if (evicted > 0) {
        std::println("[cache] Memory pressure relief: evicted {} LRU frame(s) before inserting key={}",
                     evicted, key);
    }

    frame.set_last_used_tick(++tick_);
    tracked_bytes_ += incoming;
    entries_.emplace(key, std::move(frame));
}

GpuFrame* GpuFrameCache::get(uint64_t key) {
    auto it = entries_.find(key);
    if (it == entries_.end()) {
        return nullptr;
    }
    it->second.set_last_used_tick(++tick_);
    return &it->second;
}

void GpuFrameCache::clear() {
    entries_.clear();
    tracked_bytes_ = 0;
}

} // namespace splice::gfx
