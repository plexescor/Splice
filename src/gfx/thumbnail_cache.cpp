#include "gfx/thumbnail_cache.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

namespace splice::gfx {

ThumbnailCache::~ThumbnailCache() {
    shutdown();
}

void ThumbnailCache::initialize(VulkanContext& vk, ui::ImGuiLayer& imgui, double interval_sec) {
    shutdown();
    vk_ = &vk;
    imgui_ = &imgui;
    interval_sec_ = std::max(1.0, interval_sec);
}

void ThumbnailCache::shutdown() {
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

bool ThumbnailCache::extract_thumbnail(const std::string& path, double target_sec, ThumbEntry& out) {
    if (!vk_ || !imgui_) return false;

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

    // Fast keyframe seek (no exact GOP decode) so thumbnails load in milliseconds
    const int64_t ts = av_rescale_q(
        static_cast<int64_t>(std::llround(std::max(0.0, target_sec) * AV_TIME_BASE)),
        AV_TIME_BASE_Q, st->time_base);
    av_seek_frame(fmt, vidx, ts, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(ctx);

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frm = av_frame_alloc();
    bool got_frame = false;

    while (!got_frame && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == vidx && avcodec_send_packet(ctx, pkt) >= 0) {
            if (avcodec_receive_frame(ctx, frm) == 0) {
                got_frame = true;
            }
        }
        av_packet_unref(pkt);
    }

    bool ok = false;
    if (got_frame) {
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
        if (vmaCreateImage(vk_->allocator(), &ici, &aci, &out.image, &out.alloc, &info) == VK_SUCCESS) {
            VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
            VkSubresourceLayout layout{};
            vkGetImageSubresourceLayout(vk_->device(), out.image, &sub, &layout);

            SwsContext* sws = sws_getContext(
                frm->width, frm->height, static_cast<AVPixelFormat>(frm->format),
                static_cast<int>(kThumbW), static_cast<int>(kThumbH), AV_PIX_FMT_RGBA,
                SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
            if (sws) {
                uint8_t* dst = static_cast<uint8_t*>(info.pMappedData) + layout.offset;
                uint8_t* dst_planes[4] = {dst, nullptr, nullptr, nullptr};
                int dst_lines[4] = {static_cast<int>(layout.rowPitch), 0, 0, 0};
                sws_scale(sws, frm->data, frm->linesize, 0, frm->height, dst_planes, dst_lines);
                sws_freeContext(sws);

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
                    ok = true;
                }
            }
            if (!ok) {
                if (out.view != VK_NULL_HANDLE) {
                    vkDestroyImageView(vk_->device(), out.view, nullptr);
                    out.view = VK_NULL_HANDLE;
                }
                vmaDestroyImage(vk_->allocator(), out.image, out.alloc);
                out.image = VK_NULL_HANDLE;
                out.alloc = nullptr;
            }
        }
    }

    av_frame_free(&frm);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return ok;
}

ImTextureID ThumbnailCache::get_or_request(const std::string& media_path, double source_time_sec) {
    if (!vk_ || media_path.empty()) return ImTextureID_Invalid;
    const int64_t bucket = static_cast<int64_t>(std::floor(std::max(0.0, source_time_sec) / interval_sec_));
    const std::string key = media_path + "#" + std::to_string(bucket);

    if (auto it = cache_.find(key); it != cache_.end()) {
        return it->second.failed ? ImTextureID_Invalid : it->second.tex_id;
    }
    if (decodes_this_frame_ >= kMaxDecodesPerFrame) {
        return ImTextureID_Invalid;
    }

    ++decodes_this_frame_;
    ThumbEntry entry{};
    if (!extract_thumbnail(media_path, static_cast<double>(bucket) * interval_sec_, entry)) {
        entry.failed = true;
    }
    const ImTextureID res = entry.failed ? ImTextureID_Invalid : entry.tex_id;
    cache_[key] = entry;
    return res;
}

} // namespace splice::gfx
