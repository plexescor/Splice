#include "gfx/thumbnail_cache.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

namespace splice::gfx {

namespace {

struct ThumbCacheHeader {
    uint32_t magic = 0x54484B31u; // "THK1"
    uint32_t width = 0;
    uint32_t height = 0;
    int64_t bucket = 0;
    uint64_t file_size = 0;
    int64_t mtime_ns = 0;
};

std::filesystem::path thumbnail_cache_dir() {
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
        return std::filesystem::path(xdg) / "splice" / "thumbnails";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".cache" / "splice" / "thumbnails";
    }
    return std::filesystem::path("/tmp/splice_cache/thumbnails");
}

std::string media_path_hash_hex(const std::string& path) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : path) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[24]{};
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return std::string(buf);
}

bool stat_media_file(const std::string& path, uint64_t& out_size, int64_t& out_mtime_ns) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return false;
    out_size = std::filesystem::file_size(path, ec);
    if (ec) return false;
    const auto mt = std::filesystem::last_write_time(path, ec);
    if (ec) return false;
    out_mtime_ns = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(mt.time_since_epoch()).count());
    return true;
}

} // namespace

void ThumbnailCache::remove_cached_for_media(const std::string& media_path) {
    if (media_path.empty()) return;
    std::error_code ec;
    const std::filesystem::path dir = thumbnail_cache_dir();
    if (!std::filesystem::exists(dir, ec)) return;
    const std::string prefix = media_path_hash_hex(media_path) + "_";
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) == 0 && entry.path().extension() == ".thk") {
            std::filesystem::remove(entry.path(), ec);
        }
    }
}

ThumbnailCache::~ThumbnailCache() {
    shutdown();
}

void ThumbnailCache::initialize(VulkanContext& vk, ui::ImGuiLayer& imgui, double interval_sec) {
    shutdown();
    vk_ = &vk;
    imgui_ = &imgui;
    interval_sec_ = std::max(1.0, interval_sec);
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_worker_ = false;
    }
    worker_ = std::thread(&ThumbnailCache::worker_loop, this);
}

void ThumbnailCache::shutdown() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_worker_ = true;
        pending_q_.clear();
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        std::lock_guard<std::mutex> lk(mtx_);
        ready_q_.clear();
        in_flight_.clear();
    }

    if (!vk_ || !vk_->device()) {
        cache_.clear();
        return;
    }
    for (auto& [k, e] : cache_) {
        if (imgui_ && e.tex_id != ImTextureID_Invalid) {
            imgui_->unregister_texture(e.tex_id);
        }
        if (e.view != VK_NULL_HANDLE) {
            vkDestroyImageView(vk_->device(), e.view, nullptr);
        }
        if (e.image != VK_NULL_HANDLE && e.alloc != nullptr) {
            vmaDestroyImage(vk_->allocator(), e.image, e.alloc);
        }
    }
    cache_.clear();
    vk_ = nullptr;
    imgui_ = nullptr;
}

void ThumbnailCache::worker_loop() {
    for (;;) {
        DecodeRequest req;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            cv_.wait(lk, [&]() { return stop_worker_ || !pending_q_.empty(); });
            if (stop_worker_) return;
            req = std::move(pending_q_.front());
            pending_q_.pop_front();
        }

        DecodeResult res{};
        res.key = std::move(req.key);

        // Check persistent on-disk .thk cache first (validating source size & mtime)
        uint64_t src_size = 0;
        int64_t src_mtime_ns = 0;
        const bool have_stat = stat_media_file(req.path, src_size, src_mtime_ns);
        std::filesystem::path cache_file;
        const size_t expected_bytes = static_cast<size_t>(kThumbW) * kThumbH * 4u;

        if (have_stat) {
            std::error_code ec;
            const std::filesystem::path dir = thumbnail_cache_dir();
            std::filesystem::create_directories(dir, ec);
            cache_file = dir / (media_path_hash_hex(req.path) + "_" + std::to_string(req.bucket) + ".thk");

            std::ifstream in(cache_file, std::ios::binary);
            if (in.is_open()) {
                ThumbCacheHeader hdr{};
                if (in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr)) &&
                    hdr.magic == 0x54484B31u &&
                    hdr.width == kThumbW &&
                    hdr.height == kThumbH &&
                    hdr.bucket == req.bucket &&
                    hdr.file_size == src_size &&
                    hdr.mtime_ns == src_mtime_ns) {
                    res.rgba.resize(expected_bytes);
                    if (in.read(reinterpret_cast<char*>(res.rgba.data()),
                                static_cast<std::streamsize>(expected_bytes))) {
                        res.ok = true;
                    } else {
                        res.rgba.clear();
                    }
                }
            }
        }

        if (!res.ok) {
            res.ok = decode_thumbnail_rgba(req.path, req.target_sec, res.rgba);
            if (res.ok && !cache_file.empty() && res.rgba.size() == expected_bytes) {
                std::error_code ec;
                std::filesystem::path tmp_file = cache_file;
                tmp_file += ".tmp";
                std::ofstream out(tmp_file, std::ios::binary | std::ios::trunc);
                if (out.is_open()) {
                    ThumbCacheHeader hdr{};
                    hdr.magic = 0x54484B31u;
                    hdr.width = kThumbW;
                    hdr.height = kThumbH;
                    hdr.bucket = req.bucket;
                    hdr.file_size = src_size;
                    hdr.mtime_ns = src_mtime_ns;
                    out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
                    out.write(reinterpret_cast<const char*>(res.rgba.data()),
                              static_cast<std::streamsize>(expected_bytes));
                    out.close();
                    if (out.good()) {
                        std::filesystem::rename(tmp_file, cache_file, ec);
                    } else {
                        std::filesystem::remove(tmp_file, ec);
                    }
                }
            }
        }

        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stop_worker_) return;
            ready_q_.push_back(std::move(res));
        }
    }
}

bool ThumbnailCache::decode_thumbnail_rgba(const std::string& path, double target_sec,
                                           std::vector<uint8_t>& out_rgba) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return false;
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return false;
    }

    const int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vidx < 0) {
        avformat_close_input(&fmt);
        return false;
    }

    const AVStream* st = fmt->streams[vidx];
    const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) {
        avformat_close_input(&fmt);
        return false;
    }

    AVCodecContext* ctx = avcodec_alloc_context3(dec);
    if (!ctx || avcodec_parameters_to_context(ctx, st->codecpar) < 0 ||
        avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return false;
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frm = av_frame_alloc();

    // Fast keyframe seek (no exact GOP decode) so thumbnails load in milliseconds;
    // drain decoder & fall back to frame 0 if a seek lands past EOF (short clips / images).
    auto try_decode_at = [&](double sec) -> bool {
        const int64_t ts = av_rescale_q(
            static_cast<int64_t>(std::llround(std::max(0.0, sec) * AV_TIME_BASE)),
            AV_TIME_BASE_Q, st->time_base);
        av_seek_frame(fmt, vidx, ts, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(ctx);
        bool got = false;
        while (!got && av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == vidx && avcodec_send_packet(ctx, pkt) >= 0) {
                if (avcodec_receive_frame(ctx, frm) == 0) {
                    got = true;
                }
            }
            av_packet_unref(pkt);
        }
        if (!got) {
            avcodec_send_packet(ctx, nullptr);
            if (avcodec_receive_frame(ctx, frm) == 0) {
                got = true;
            }
        }
        return got;
    };

    bool got_frame = try_decode_at(target_sec);
    if (!got_frame && target_sec > 0.01) {
        got_frame = try_decode_at(0.0);
    }

    bool ok = false;
    if (got_frame) {
        SwsContext* sws = sws_getContext(
            frm->width, frm->height, static_cast<AVPixelFormat>(frm->format),
            static_cast<int>(kThumbW), static_cast<int>(kThumbH), AV_PIX_FMT_RGBA,
            SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        if (sws) {
            const size_t stride = static_cast<size_t>(kThumbW) * 4u;
            out_rgba.resize(stride * kThumbH);
            uint8_t* dst_planes[4] = {out_rgba.data(), nullptr, nullptr, nullptr};
            int dst_lines[4] = {static_cast<int>(stride), 0, 0, 0};
            sws_scale(sws, frm->data, frm->linesize, 0, frm->height, dst_planes, dst_lines);
            sws_freeContext(sws);
            ok = true;
        }
    }

    av_frame_free(&frm);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return ok;
}

bool ThumbnailCache::upload_rgba_texture(const std::vector<uint8_t>& rgba, ThumbEntry& out) {
    if (!vk_ || !imgui_) return false;
    const size_t stride = static_cast<size_t>(kThumbW) * 4u;
    if (rgba.size() < stride * kThumbH) return false;

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {kThumbW, kThumbH, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_LINEAR;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;

    VmaAllocationCreateInfo aci = VulkanContext::unified_alloc_info(true);
    VmaAllocationInfo info{};
    if (vmaCreateImage(vk_->allocator(), &ici, &aci, &out.image, &out.alloc, &info) != VK_SUCCESS) {
        return false;
    }

    VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(vk_->device(), out.image, &sub, &layout);

    uint8_t* dst = static_cast<uint8_t*>(info.pMappedData) + layout.offset;
    for (uint32_t y = 0; y < kThumbH; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * layout.rowPitch,
                    rgba.data() + static_cast<size_t>(y) * stride,
                    stride);
    }

    vk_->execute_immediate([&](VkCommandBuffer cmd) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = out.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
    });

    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = out.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(vk_->device(), &ivci, nullptr, &out.view) == VK_SUCCESS) {
        out.tex_id = imgui_->register_texture(
            out.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return true;
    }

    vmaDestroyImage(vk_->allocator(), out.image, out.alloc);
    out.image = VK_NULL_HANDLE;
    out.alloc = nullptr;
    return false;
}

void ThumbnailCache::begin_frame() {
    if (!vk_ || !imgui_) return;
    for (int i = 0; i < kMaxUploadsPerFrame; ++i) {
        DecodeResult res;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (ready_q_.empty()) break;
            res = std::move(ready_q_.front());
            ready_q_.pop_front();
            in_flight_.erase(res.key);
        }

        ThumbEntry entry{};
        if (!res.ok || !upload_rgba_texture(res.rgba, entry)) {
            entry.failed = true;
        }
        cache_[std::move(res.key)] = entry;
    }
}

ImTextureID ThumbnailCache::get_or_request(const std::string& media_path, double source_time_sec) {
    if (!vk_ || media_path.empty()) return ImTextureID_Invalid;
    const int64_t bucket = static_cast<int64_t>(std::floor(std::max(0.0, source_time_sec) / interval_sec_));
    const std::string key = media_path + "#" + std::to_string(bucket);

    if (auto it = cache_.find(key); it != cache_.end()) {
        return it->second.failed ? ImTextureID_Invalid : it->second.tex_id;
    }

    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (in_flight_.insert(key).second) {
            pending_q_.push_back(DecodeRequest{
                key,
                media_path,
                bucket,
                static_cast<double>(bucket) * interval_sec_,
            });
            cv_.notify_one();
        }
    }
    return ImTextureID_Invalid;
}

} // namespace splice::gfx
