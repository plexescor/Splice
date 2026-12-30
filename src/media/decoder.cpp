#include "media/decoder.hpp"

#include <cmath>
#include <print>

extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/pixdesc.h>
}

namespace splice::media {

const char* decode_path_name(DecodePath path) noexcept {
    switch (path) {
    case DecodePath::Vaapi:
        return "VAAPI (hardware)";
    case DecodePath::Software:
        return "Software (CPU)";
    case DecodePath::None:
    default:
        return "None";
    }
}

MediaDecoder::~MediaDecoder() {
    close();
}

void MediaDecoder::close() {
    if (prefetched_frame_) {
        av_frame_free(&prefetched_frame_);
    }
    has_prefetched_frame_ = false;
    prefetched_info_ = {};
    if (scratch_hw_frame_) {
        av_frame_free(&scratch_hw_frame_);
    }
    if (packet_) {
        av_packet_free(&packet_);
    }
    if (video_ctx_) {
        avcodec_free_context(&video_ctx_);
    }
    if (audio_ctx_) {
        avcodec_free_context(&audio_ctx_);
    }
    if (fmt_ctx_) {
        avformat_close_input(&fmt_ctx_);
    }
    video_codec_ = nullptr;
    video_stream_idx_ = -1;
    audio_stream_idx_ = -1;
    expected_hw_pix_fmt_ = AV_PIX_FMT_NONE;
    video_decode_path_ = DecodePath::None;
    audio_decode_path_ = DecodePath::None;
    vaapi_format_negotiated_ = false;
    eof_ = false;
    video_drain_started_ = false;
}

enum AVPixelFormat MediaDecoder::get_vaapi_format(AVCodecContext* ctx,
                                                  const enum AVPixelFormat* pix_fmts) {
    auto* self = static_cast<MediaDecoder*>(ctx->opaque);
    for (const enum AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (self && *p == self->expected_hw_pix_fmt_) {
            self->vaapi_format_negotiated_ = true;
            return *p;
        }
    }
    if (self) {
        std::println("[decoder] VAAPI pixel format not offered for {}; falling back to software format",
                     self->video_codec_ ? self->video_codec_->name : "unknown");
        self->video_decode_path_ = DecodePath::Software;
    }
    return pix_fmts[0];
}

bool MediaDecoder::open_video_codec_context(const AVCodec* codec, bool use_vaapi) {
    if (video_ctx_) {
        avcodec_free_context(&video_ctx_);
    }

    video_ctx_ = avcodec_alloc_context3(codec);
    if (!video_ctx_) {
        last_error_ = "avcodec_alloc_context3 failed for video";
        return false;
    }

    const AVStream* stream = fmt_ctx_->streams[video_stream_idx_];
    int err = avcodec_parameters_to_context(video_ctx_, stream->codecpar);
    if (err < 0) {
        last_error_ = "avcodec_parameters_to_context(video) failed: " + av_error_string(err);
        avcodec_free_context(&video_ctx_);
        return false;
    }

    video_ctx_->opaque = this;
    vaapi_format_negotiated_ = false;

    if (use_vaapi && vaapi_.is_valid() && expected_hw_pix_fmt_ != AV_PIX_FMT_NONE) {
        video_ctx_->hw_device_ctx = av_buffer_ref(vaapi_.ref());
        video_ctx_->get_format = &MediaDecoder::get_vaapi_format;
        video_decode_path_ = DecodePath::Vaapi;
    } else {
        video_decode_path_ = DecodePath::Software;
    }

    err = avcodec_open2(video_ctx_, codec, nullptr);
    if (err < 0) {
        last_error_ = "avcodec_open2(video) failed: " + av_error_string(err);
        avcodec_free_context(&video_ctx_);
        return false;
    }

    return true;
}

bool MediaDecoder::fallback_to_software_video(const char* reason) {
    std::println("[decoder] Falling back to software video decode for {}: {}",
                 video_codec_ ? video_codec_->name : "unknown", reason);
    expected_hw_pix_fmt_ = AV_PIX_FMT_NONE;
    if (!open_video_codec_context(video_codec_, false)) {
        return false;
    }
    video_decode_path_ = DecodePath::Software;
    return true;
}

bool MediaDecoder::init_video_decoder(bool prefer_vaapi) {
    const AVStream* stream = fmt_ctx_->streams[video_stream_idx_];
    video_codec_ = VaapiDevice::find_preferred_decoder(stream->codecpar->codec_id, prefer_vaapi);
    if (!video_codec_) {
        last_error_ = std::string("No video decoder found for codec ") +
                      avcodec_get_name(stream->codecpar->codec_id);
        return false;
    }

    bool try_vaapi = false;
    if (prefer_vaapi) {
        if (!vaapi_.is_valid()) {
            vaapi_.initialize();
        }
        if (vaapi_.is_valid()) {
            expected_hw_pix_fmt_ = VaapiDevice::query_vaapi_pix_fmt(video_codec_);
            if (expected_hw_pix_fmt_ != AV_PIX_FMT_NONE) {
                try_vaapi = true;
            } else {
                std::println("[decoder] Codec {} has no VAAPI hw_config; using software decode",
                             video_codec_->name);
            }
        } else {
            std::println("[decoder] VAAPI device unavailable ({}); using software decode",
                         vaapi_.last_error());
        }
    }

    if (!open_video_codec_context(video_codec_, try_vaapi)) {
        if (try_vaapi) {
            return fallback_to_software_video(last_error_.c_str());
        }
        return false;
    }

    std::println("[decoder] Video stream #{}: codec={} {}x{} path={}",
                 video_stream_idx_,
                 video_codec_->name,
                 video_ctx_->width,
                 video_ctx_->height,
                 decode_path_name(video_decode_path_));
    return true;
}

bool MediaDecoder::init_audio_decoder() {
    const AVStream* stream = fmt_ctx_->streams[audio_stream_idx_];
    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) {
        std::println("[decoder] No audio decoder found for codec {}",
                     avcodec_get_name(stream->codecpar->codec_id));
        audio_stream_idx_ = -1;
        return false;
    }

    audio_ctx_ = avcodec_alloc_context3(codec);
    if (!audio_ctx_) {
        last_error_ = "avcodec_alloc_context3 failed for audio";
        return false;
    }

    int err = avcodec_parameters_to_context(audio_ctx_, stream->codecpar);
    if (err < 0) {
        last_error_ = "avcodec_parameters_to_context(audio) failed: " + av_error_string(err);
        avcodec_free_context(&audio_ctx_);
        return false;
    }

    err = avcodec_open2(audio_ctx_, codec, nullptr);
    if (err < 0) {
        last_error_ = "avcodec_open2(audio) failed: " + av_error_string(err);
        avcodec_free_context(&audio_ctx_);
        return false;
    }

    audio_decode_path_ = DecodePath::Software;
    std::println("[decoder] Audio stream #{}: codec={} {} Hz path={}",
                 audio_stream_idx_,
                 codec->name,
                 audio_ctx_->sample_rate,
                 decode_path_name(audio_decode_path_));
    return true;
}

bool MediaDecoder::open(const std::string& path, bool prefer_vaapi) {
    close();
    last_error_.clear();

    int err = avformat_open_input(&fmt_ctx_, path.c_str(), nullptr, nullptr);
    if (err < 0) {
        last_error_ = "avformat_open_input failed: " + av_error_string(err);
        return false;
    }

    err = avformat_find_stream_info(fmt_ctx_, nullptr);
    if (err < 0) {
        last_error_ = "avformat_find_stream_info failed: " + av_error_string(err);
        close();
        return false;
    }

    video_stream_idx_ = av_find_best_stream(fmt_ctx_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    audio_stream_idx_ = av_find_best_stream(fmt_ctx_, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);

    if (video_stream_idx_ < 0 && audio_stream_idx_ < 0) {
        last_error_ = "No video or audio streams found in file";
        close();
        return false;
    }

    if (video_stream_idx_ >= 0) {
        if (!init_video_decoder(prefer_vaapi)) {
            close();
            return false;
        }
    }

    if (audio_stream_idx_ >= 0) {
        init_audio_decoder();
    }

    packet_ = av_packet_alloc();
    scratch_hw_frame_ = av_frame_alloc();
    if (!packet_ || !scratch_hw_frame_) {
        last_error_ = "Failed to allocate AVPacket/AVFrame";
        close();
        return false;
    }

    eof_ = false;
    video_drain_started_ = false;
    return true;
}

bool MediaDecoder::decode_next_video_frame(AVFrame* out_frame,
                                           DecodedFrameInfo* out_info,
                                           bool transfer_to_cpu) {
    if (!video_ctx_ || !out_frame) {
        return false;
    }

    if (has_prefetched_frame_ && prefetched_frame_) {
        av_frame_unref(out_frame);
        const bool is_hw = (prefetched_frame_->format == AV_PIX_FMT_VAAPI);
        if (transfer_to_cpu && is_hw) {
            const int tx = av_hwframe_transfer_data(out_frame, prefetched_frame_, 0);
            if (tx < 0) {
                last_error_ = "av_hwframe_transfer_data failed: " + av_error_string(tx);
                av_frame_unref(prefetched_frame_);
                has_prefetched_frame_ = false;
                return false;
            }
            av_frame_copy_props(out_frame, prefetched_frame_);
            av_frame_unref(prefetched_frame_);
            if (out_info) {
                *out_info = prefetched_info_;
                out_info->pix_fmt = static_cast<AVPixelFormat>(out_frame->format);
            }
        } else {
            av_frame_move_ref(out_frame, prefetched_frame_);
            if (out_info) *out_info = prefetched_info_;
        }
        has_prefetched_frame_ = false;
        return true;
    }

    const AVRational tb = video_time_base();

    while (true) {
        AVFrame* target = transfer_to_cpu ? scratch_hw_frame_ : out_frame;
        int err = avcodec_receive_frame(video_ctx_, target);
        if (err == 0) {
            const bool is_hw = (target->format == AV_PIX_FMT_VAAPI);
            if (transfer_to_cpu) {
                av_frame_unref(out_frame);
                if (is_hw) {
                    const int tx = av_hwframe_transfer_data(out_frame, target, 0);
                    if (tx < 0) {
                        last_error_ = "av_hwframe_transfer_data failed: " + av_error_string(tx);
                        av_frame_unref(target);
                        return false;
                    }
                    av_frame_copy_props(out_frame, target);
                } else {
                    av_frame_move_ref(out_frame, target);
                }
                av_frame_unref(target);
            }

            if (out_info) {
                const int64_t pts = (out_frame->best_effort_timestamp != AV_NOPTS_VALUE)
                                        ? out_frame->best_effort_timestamp
                                        : out_frame->pts;
                out_info->pts = pts;
                out_info->pts_seconds =
                    (pts != AV_NOPTS_VALUE) ? pts * av_q2d(tb) : 0.0;
                out_info->width = out_frame->width;
                out_info->height = out_frame->height;
                out_info->pix_fmt = static_cast<AVPixelFormat>(out_frame->format);
                out_info->is_hw_frame = is_hw;
                out_info->is_keyframe = (out_frame->flags & AV_FRAME_FLAG_KEY) != 0;
                out_info->path = is_hw ? DecodePath::Vaapi : video_decode_path_;
            }
            return true;
        }

        if (err == AVERROR_EOF) {
            eof_ = true;
            return false;
        }

        if (err != AVERROR(EAGAIN)) {
            if (video_decode_path_ == DecodePath::Vaapi && !vaapi_format_negotiated_) {
                if (fallback_to_software_video(av_error_string(err).c_str())) {
                    continue;
                }
            }
            last_error_ = "avcodec_receive_frame(video) failed: " + av_error_string(err);
            return false;
        }

        if (video_drain_started_) {
            eof_ = true;
            return false;
        }

        // Read packets until we send a video packet or reach EOF.
        bool sent = false;
        while (!sent) {
            err = av_read_frame(fmt_ctx_, packet_);
            if (err == AVERROR_EOF) {
                avcodec_send_packet(video_ctx_, nullptr);
                video_drain_started_ = true;
                sent = true;
                break;
            }
            if (err < 0) {
                last_error_ = "av_read_frame failed: " + av_error_string(err);
                return false;
            }

            if (packet_->stream_index == video_stream_idx_) {
                const int send_err = avcodec_send_packet(video_ctx_, packet_);
                av_packet_unref(packet_);
                if (send_err < 0 && send_err != AVERROR(EAGAIN)) {
                    if (video_decode_path_ == DecodePath::Vaapi) {
                        if (fallback_to_software_video(av_error_string(send_err).c_str())) {
                            // Seek back to start so we retry cleanly from keyframe
                            av_seek_frame(fmt_ctx_, video_stream_idx_, 0, AVSEEK_FLAG_BACKWARD);
                            avcodec_flush_buffers(video_ctx_);
                            sent = true;
                            break;
                        }
                    }
                    last_error_ = "avcodec_send_packet(video) failed: " + av_error_string(send_err);
                    return false;
                }
                sent = true;
            } else {
                av_packet_unref(packet_);
            }
        }
    }
}

bool MediaDecoder::seek_seconds(double target_sec, bool exact, DecodedFrameInfo* landed_info) {
    if (!fmt_ctx_ || video_stream_idx_ < 0) {
        return false;
    }

    if (target_sec < 0.0) {
        target_sec = 0.0;
    }

    const AVRational tb = video_time_base();
    const int64_t target_ts = av_rescale_q(
        static_cast<int64_t>(std::llround(target_sec * AV_TIME_BASE)),
        AV_TIME_BASE_Q,
        tb);

    const int err = av_seek_frame(fmt_ctx_, video_stream_idx_, target_ts, AVSEEK_FLAG_BACKWARD);
    if (err < 0) {
        last_error_ = "av_seek_frame failed: " + av_error_string(err);
        return false;
    }

    avcodec_flush_buffers(video_ctx_);
    if (audio_ctx_) {
        avcodec_flush_buffers(audio_ctx_);
    }
    if (prefetched_frame_) {
        av_frame_unref(prefetched_frame_);
    }
    has_prefetched_frame_ = false;
    eof_ = false;
    video_drain_started_ = false;

    if (!exact && !landed_info) {
        return true;
    }

    if (!prefetched_frame_) {
        prefetched_frame_ = av_frame_alloc();
    }
    if (!prefetched_frame_) {
        return false;
    }

    DecodedFrameInfo info{};
    bool found = false;
    while (decode_next_video_frame(prefetched_frame_, &info, false)) {
        found = true;
        if (!exact || info.pts_seconds + 1e-4 >= target_sec) {
            break;
        }
        av_frame_unref(prefetched_frame_);
    }

    if (found) {
        // Stash the landed frame so the very next decode_next_video_frame() returns it
        // instead of discarding it (critical for exact seeks and 1-frame still images!).
        prefetched_info_ = info;
        has_prefetched_frame_ = true;
        if (landed_info) *landed_info = info;
    } else {
        av_frame_unref(prefetched_frame_);
    }
    return found;
}

double MediaDecoder::duration_seconds() const noexcept {
    if (!fmt_ctx_ || fmt_ctx_->duration == AV_NOPTS_VALUE) {
        return 0.0;
    }
    return static_cast<double>(fmt_ctx_->duration) / static_cast<double>(AV_TIME_BASE);
}

AVRational MediaDecoder::video_time_base() const noexcept {
    if (!fmt_ctx_ || video_stream_idx_ < 0) {
        return AVRational{1, 1000};
    }
    return fmt_ctx_->streams[video_stream_idx_]->time_base;
}

AVRational MediaDecoder::audio_time_base() const noexcept {
    if (!fmt_ctx_ || audio_stream_idx_ < 0) {
        return AVRational{1, 1000};
    }
    return fmt_ctx_->streams[audio_stream_idx_]->time_base;
}

int MediaDecoder::video_width() const noexcept {
    return video_ctx_ ? video_ctx_->width : 0;
}

int MediaDecoder::video_height() const noexcept {
    return video_ctx_ ? video_ctx_->height : 0;
}

std::string MediaDecoder::video_codec_name() const {
    return video_codec_ ? video_codec_->name : "none";
}

std::string MediaDecoder::audio_codec_name() const {
    return (audio_ctx_ && audio_ctx_->codec) ? audio_ctx_->codec->name : "none";
}

} // namespace splice::media
