#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <list>
#include <string>
#include <unordered_map>

extern "C" {
#include <libavutil/frame.h>
}

#include "gfx/gpu_frame.hpp"
#include "gfx/vulkan_context.hpp"

namespace splice::gfx {

struct CachedNv12Frame {
    std::string key;
    double pts_sec = 0.0;
    size_t alloc_bytes = 0;
    GpuFrame gpu;
};

// Lazy LRU VRAM-backed NV12 Frame Cache (stored directly as VMA GpuFrame objects
// on the Vulkan GPU heap so usage shows under GPU Memory/VRAM, NOT CPU heap RAM!).
struct Nv12LruCache {
    std::list<CachedNv12Frame> lru;
    std::unordered_map<std::string, std::list<CachedNv12Frame>::iterator> map;
    size_t used_bytes = 0;

    static std::string make_key(const std::string& path, double pts_sec, double fps) {
        const int64_t fidx = static_cast<int64_t>(std::llround(std::max(0.0, pts_sec) * std::max(1.0, fps)));
        return path + "#" + std::to_string(fidx);
    }

    const CachedNv12Frame* get(const std::string& key) {
        auto it = map.find(key);
        if (it == map.end()) return nullptr;
        lru.splice(lru.begin(), lru, it->second);
        return &(*it->second);
    }

    void put_from_sw_frame(VulkanContext& vctx,
                           const std::string& key,
                           const AVFrame* sw,
                           double pts_sec,
                           size_t max_bytes) {
        if (!sw || max_bytes == 0 || sw->format != AV_PIX_FMT_NV12 || sw->width <= 0 || sw->height <= 0) {
            return;
        }
        const size_t approx_total = static_cast<size_t>(sw->width) * static_cast<size_t>(sw->height) * 3 / 2;
        if (approx_total == 0 || approx_total > max_bytes) return;

        if (auto it = map.find(key); it != map.end()) {
            used_bytes -= it->second->alloc_bytes;
            lru.erase(it->second);
            map.erase(it);
        }
        while (!lru.empty() && used_bytes + approx_total > max_bytes) {
            used_bytes -= lru.back().alloc_bytes;
            map.erase(lru.back().key);
            lru.pop_back();
        }
        CachedNv12Frame entry{};
        entry.key = key;
        entry.pts_sec = pts_sec;
        VkResult vr = VK_SUCCESS;
        std::string uerr;
        if (!entry.gpu.upload_cpu_frame_linear_mapped(vctx, sw, pts_sec, &vr, &uerr)) {
            return;
        }
        entry.alloc_bytes = std::max(approx_total, static_cast<size_t>(entry.gpu.approx_bytes()));
        used_bytes += entry.alloc_bytes;
        lru.push_front(std::move(entry));
        map[key] = lru.begin();
    }

    void clear() {
        lru.clear();
        map.clear();
        used_bytes = 0;
    }
};

} // namespace splice::gfx
