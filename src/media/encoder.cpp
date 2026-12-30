#include "media/encoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <print>

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace splice::media {

const char* encode_path_name(EncodePath path) noexcept {
    switch (path) {
    case EncodePath::Vaapi:
        return "VAAPI (hardware)";
    case EncodePath::Software:
        return "Software (CPU)";
    case EncodePath::None:
    default:
        return "None";
    }
}

MediaEncoder::~MediaEncoder() {
    close();
}

void MediaEncoder::close() {
    if (sws_ctx_) {
        sws_freeContext(sws_ctx_);
        sws_ctx_ = nullptr;
    }
    if (packet_) {
        av_packet_free(&packet_);
    }
    if (hw_frame_) {
        av_frame_free(&hw_frame_);
    }
    if (sw_frame_) {
        av_frame_free(&sw_frame_);
    }
    if (hw_frames_ctx_) {
        av_buffer_unref(&hw_frames_ctx_);
    }
    if (video_ctx_) {
        avcodec_free_context(&video_ctx_);
    }
    if (audio_ctx_) {
        avcodec_free_context(&audio_ctx_);
    }
    if (fmt_ctx_) {
        if (!(fmt_ctx_->oformat->flags & AVFMT_NOFILE) && fmt_ctx_->pb) {
            avio_closep(&fmt_ctx_->pb);
        }
        avformat_free_context(fmt_ctx_);
        fmt_ctx_ = nullptr;
    }
    video_stream_ = nullptr;
    audio_stream_ = nullptr;
    video_path_ = EncodePath::None;
    audio_pts_ = 0;
}

std::string MediaEncoder::video_encoder_name() const {
    return (video_ctx_ && video_ctx_->codec) ? video_ctx_->codec->name : "none";
}

bool MediaEncoder::init_video_stream(const ExportConfig& cfg) {
    const char* vaapi_name = (cfg.codec == ExportVideoCodec::HEVC) ? "hevc_vaapi" : "h264_vaapi";
    const char* sw_name = (cfg.codec == ExportVideoCodec::HEVC) ? "libx265" : "libx264";

    const AVCodec* codec = nullptr;
    bool using_vaapi = false;

    if (cfg.prefer_vaapi) {
        if (vaapi_.initialize()) {
            codec = avcodec_find_encoder_by_name(vaapi_name);
            if (codec) {
                using_vaapi = true;
            } else {
                std::println("[encoder] {} not found; falling back to software {}", vaapi_name, sw_name);
            }
        } else {
            std::println("[encoder] VAAPI device unavailable ({}); falling back to software {}",
                         vaapi_.last_error(), sw_name);
        }
    }

    if (!codec) {
        codec = avcodec_find_encoder_by_name(sw_name);
        if (!codec) {
            codec = avcodec_find_encoder(cfg.codec == ExportVideoCodec::HEVC
                                             ? AV_CODEC_ID_HEVC
                                             : AV_CODEC_ID_H264);
        }
    }

    if (!codec) {
        last_error_ = std::string("No video encoder found for ") +
                      (cfg.codec == ExportVideoCodec::HEVC ? "HEVC" : "H.264");
        return false;
    }

    video_ctx_ = avcodec_alloc_context3(codec);
    if (!video_ctx_) {
        last_error_ = "avcodec_alloc_context3(video enc) failed";
        return false;
    }

    video_ctx_->width = cfg.width;
    video_ctx_->height = cfg.height;
    video_ctx_->time_base = AVRational{1, cfg.fps};
    video_ctx_->framerate = AVRational{cfg.fps, 1};
    video_ctx_->gop_size = std::max(1, cfg.fps * std::max(1, cfg.keyframe_interval_sec));
    video_ctx_->max_b_frames = 0;
    video_ctx_->color_range = AVCOL_RANGE_MPEG;
    video_ctx_->colorspace = AVCOL_SPC_BT709;
    video_ctx_->color_primaries = AVCOL_PRI_BT709;
    video_ctx_->color_trc = AVCOL_TRC_BT709;

    // Apply rate control (CBR / VBR / CQP)
    if (cfg.rate_control == ExportRateControl::CQP) {
        video_ctx_->bit_rate = 0;
        video_ctx_->global_quality = std::clamp(cfg.cqp_level, 1, 51);
        if (using_vaapi) {
            av_opt_set(video_ctx_->priv_data, "rc_mode", "CQP", 0);
            av_opt_set_int(video_ctx_->priv_data, "qp", std::clamp(cfg.cqp_level, 1, 51), 0);
        } else if (codec->name && std::strcmp(codec->name, "libx264") == 0) {
            av_opt_set_int(video_ctx_->priv_data, "crf", std::clamp(cfg.cqp_level, 1, 51), 0);
        } else if (codec->name && std::strcmp(codec->name, "libx265") == 0) {
            av_opt_set_int(video_ctx_->priv_data, "crf", std::clamp(cfg.cqp_level, 1, 51), 0);
        }
    } else if (cfg.rate_control == ExportRateControl::CBR) {
        video_ctx_->bit_rate = cfg.video_bitrate;
        video_ctx_->rc_min_rate = cfg.video_bitrate;
        video_ctx_->rc_max_rate = cfg.video_bitrate;
        video_ctx_->rc_buffer_size = static_cast<int>(cfg.video_bitrate);
        if (using_vaapi) {
            av_opt_set(video_ctx_->priv_data, "rc_mode", "CBR", 0);
        }
    } else {
        // VBR with target + sustained/max bitrate
        video_ctx_->bit_rate = cfg.video_bitrate;
        video_ctx_->rc_max_rate = std::max(cfg.video_bitrate, cfg.max_video_bitrate);
        video_ctx_->rc_buffer_size = static_cast<int>(video_ctx_->rc_max_rate * 2);
        if (using_vaapi) {
            av_opt_set(video_ctx_->priv_data, "rc_mode", "VBR", 0);
        }
    }

    if (fmt_ctx_->oformat->flags & AVFMT_GLOBALHEADER) {
        video_ctx_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }

    if (using_vaapi) {
        video_ctx_->pix_fmt = AV_PIX_FMT_VAAPI;
        hw_frames_ctx_ = av_hwframe_ctx_alloc(vaapi_.ref());
        if (!hw_frames_ctx_) {
            last_error_ = "av_hwframe_ctx_alloc failed";
            return false;
        }
        auto* frames = reinterpret_cast<AVHWFramesContext*>(hw_frames_ctx_->data);
        frames->format = AV_PIX_FMT_VAAPI;
        frames->sw_format = AV_PIX_FMT_NV12;
        frames->width = cfg.width;
        frames->height = cfg.height;
        frames->initial_pool_size = 8;

        int err = av_hwframe_ctx_init(hw_frames_ctx_);
        if (err < 0) {
            std::println("[encoder] av_hwframe_ctx_init failed ({}); falling back to software {}",
                         av_error_string(err), sw_name);
            av_buffer_unref(&hw_frames_ctx_);
            avcodec_free_context(&video_ctx_);
            ExportConfig sw_cfg = cfg;
            sw_cfg.prefer_vaapi = false;
            return init_video_stream(sw_cfg);
        }

        video_ctx_->hw_frames_ctx = av_buffer_ref(hw_frames_ctx_);
        if (avcodec_open2(video_ctx_, codec, nullptr) < 0) {
            std::println("[encoder] avcodec_open2({}) failed; falling back to software {}",
                         vaapi_name, sw_name);
            av_buffer_unref(&hw_frames_ctx_);
            avcodec_free_context(&video_ctx_);
            ExportConfig sw_cfg = cfg;
            sw_cfg.prefer_vaapi = false;
            return init_video_stream(sw_cfg);
        }
        video_path_ = EncodePath::Vaapi;
    } else {
        video_ctx_->pix_fmt = AV_PIX_FMT_YUV420P;
        if (codec->name && (std::strcmp(codec->name, "libx264") == 0 ||
                            std::strcmp(codec->name, "libx265") == 0)) {
            av_opt_set(video_ctx_->priv_data, "preset", "fast", 0);
        }
        const int err = avcodec_open2(video_ctx_, codec, nullptr);
        if (err < 0) {
            last_error_ = "avcodec_open2(sw video) failed: " + av_error_string(err);
            return false;
        }
        video_path_ = EncodePath::Software;
    }

    video_stream_ = avformat_new_stream(fmt_ctx_, nullptr);
    if (!video_stream_) {
        last_error_ = "avformat_new_stream(video) failed";
        return false;
    }
    video_stream_->time_base = video_ctx_->time_base;
    avcodec_parameters_from_context(video_stream_->codecpar, video_ctx_);

    const AVPixelFormat sw_fmt = using_vaapi ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
    sw_frame_ = av_frame_alloc();
    sw_frame_->format = sw_fmt;
    sw_frame_->width = cfg.width;
    sw_frame_->height = cfg.height;
    av_frame_get_buffer(sw_frame_, 32);

    if (using_vaapi) {
        hw_frame_ = av_frame_alloc();
        av_hwframe_get_buffer(hw_frames_ctx_, hw_frame_, 0);
    }

    sws_ctx_ = sws_getContext(
        cfg.width, cfg.height, AV_PIX_FMT_RGBA,
        cfg.width, cfg.height, sw_fmt,
        SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws_ctx_) {
        last_error_ = "sws_getContext(RGBA -> encode fmt) failed";
        return false;
    }

    std::println("[encoder] Video stream: {} ({}x{} @ {} fps) path={}",
                 codec->name, cfg.width, cfg.height, cfg.fps,
                 encode_path_name(video_path_));
    return true;
}

bool MediaEncoder::init_audio_stream(const ExportConfig& cfg) {
    const AVCodec* aac = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!aac) {
        std::println("[encoder] AAC encoder unavailable; exporting video-only");
        return true;
    }

    audio_ctx_ = avcodec_alloc_context3(aac);
    if (!audio_ctx_) {
        return true;
    }
    audio_ctx_->sample_rate = cfg.audio_sample_rate;
    av_channel_layout_default(&audio_ctx_->ch_layout, cfg.audio_channels);
    audio_ctx_->sample_fmt = AV_SAMPLE_FMT_FLTP;
    audio_ctx_->bit_rate = cfg.audio_bitrate;
    audio_ctx_->time_base = AVRational{1, cfg.audio_sample_rate};
    if (fmt_ctx_->oformat->flags & AVFMT_GLOBALHEADER) {
        audio_ctx_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }

    if (avcodec_open2(audio_ctx_, aac, nullptr) < 0) {
        avcodec_free_context(&audio_ctx_);
        std::println("[encoder] Failed to open AAC encoder; exporting video-only");
        return true;
    }

    audio_stream_ = avformat_new_stream(fmt_ctx_, nullptr);
    audio_stream_->time_base = audio_ctx_->time_base;
    avcodec_parameters_from_context(audio_stream_->codecpar, audio_ctx_);
    std::println("[encoder] Audio stream: aac ({} Hz, {} ch, {} kbps)",
                 cfg.audio_sample_rate, cfg.audio_channels, cfg.audio_bitrate / 1000);
    return true;
}

bool MediaEncoder::open(const ExportConfig& cfg) {
    close();
    cfg_ = cfg;
    last_error_.clear();

    const char* fmt_name = cfg.container_format.empty() ? nullptr : cfg.container_format.c_str();
    int err = avformat_alloc_output_context2(&fmt_ctx_, nullptr, fmt_name, cfg.output_path.c_str());
    if (err < 0 || !fmt_ctx_) {
        last_error_ = "avformat_alloc_output_context2 failed";
        return false;
    }

    packet_ = av_packet_alloc();
    if (!init_video_stream(cfg) || !init_audio_stream(cfg)) {
        close();
        return false;
    }

    if (!(fmt_ctx_->oformat->flags & AVFMT_NOFILE)) {
        err = avio_open(&fmt_ctx_->pb, cfg.output_path.c_str(), AVIO_FLAG_WRITE);
        if (err < 0) {
            last_error_ = "avio_open failed: " + av_error_string(err);
            close();
            return false;
        }
    }

    err = avformat_write_header(fmt_ctx_, nullptr);
    if (err < 0) {
        last_error_ = "avformat_write_header failed: " + av_error_string(err);
        close();
        return false;
    }

    return true;
}

bool MediaEncoder::write_packets(AVCodecContext* ctx, AVStream* stream) {
    while (true) {
        const int err = avcodec_receive_packet(ctx, packet_);
        if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) {
            return true;
        }
        if (err < 0) {
            last_error_ = "avcodec_receive_packet failed: " + av_error_string(err);
            return false;
        }
        av_packet_rescale_ts(packet_, ctx->time_base, stream->time_base);
        packet_->stream_index = stream->index;
        const int werr = av_interleaved_write_frame(fmt_ctx_, packet_);
        av_packet_unref(packet_);
        if (werr < 0) {
            last_error_ = "av_interleaved_write_frame failed: " + av_error_string(werr);
            return false;
        }
    }
}

bool MediaEncoder::encode_rgba_frame(const uint8_t* rgba_data, int rgba_stride, int64_t frame_index) {
    if (!video_ctx_ || !sws_ctx_ || !sw_frame_) {
        return false;
    }

    av_frame_make_writable(sw_frame_);
    const uint8_t* src_planes[4] = {rgba_data, nullptr, nullptr, nullptr};
    int src_linesizes[4] = {rgba_stride, 0, 0, 0};
    sws_scale(sws_ctx_, src_planes, src_linesizes, 0, cfg_.height,
              sw_frame_->data, sw_frame_->linesize);

    AVFrame* to_send = sw_frame_;
    if (video_path_ == EncodePath::Vaapi && hw_frame_) {
        av_frame_unref(hw_frame_);
        if (av_hwframe_get_buffer(hw_frames_ctx_, hw_frame_, 0) < 0) {
            last_error_ = "av_hwframe_get_buffer failed";
            return false;
        }
        const int tx = av_hwframe_transfer_data(hw_frame_, sw_frame_, 0);
        if (tx < 0) {
            last_error_ = "av_hwframe_transfer_data(enc) failed: " + av_error_string(tx);
            return false;
        }
        to_send = hw_frame_;
    }

    to_send->pts = frame_index;
    const int err = avcodec_send_frame(video_ctx_, to_send);
    if (err < 0) {
        last_error_ = "avcodec_send_frame(video) failed: " + av_error_string(err);
        return false;
    }
    return write_packets(video_ctx_, video_stream_);
}

bool MediaEncoder::encode_nv12_frame(const uint8_t* y_data, int y_stride,
                                     const uint8_t* uv_data, int uv_stride,
                                     int64_t frame_index) {
    if (!video_ctx_ || !sw_frame_ || !y_data || !uv_data) {
        return false;
    }
    // Software encode expects YUV420P; fallback cleanly via RGBA isn't available here.
    if (video_path_ != EncodePath::Vaapi || !hw_frame_ || !hw_frames_ctx_) {
        return false;
    }

    av_frame_make_writable(sw_frame_);
    const int h = cfg_.height;
    const int w = cfg_.width;
    const int uv_h = h / 2;

    // Copy GPU-computed NV12 planes directly into the VAAPI transfer frame (zero sws_scale!).
    for (int y = 0; y < h; ++y) {
        std::memcpy(sw_frame_->data[0] + y * sw_frame_->linesize[0],
                    y_data + y * y_stride, static_cast<size_t>(w));
    }
    for (int y = 0; y < uv_h; ++y) {
        std::memcpy(sw_frame_->data[1] + y * sw_frame_->linesize[1],
                    uv_data + y * uv_stride, static_cast<size_t>(w));
    }

    av_frame_unref(hw_frame_);
    if (av_hwframe_get_buffer(hw_frames_ctx_, hw_frame_, 0) < 0) {
        last_error_ = "av_hwframe_get_buffer failed";
        return false;
    }
    // Try direct VAAPI surface write-transfer from the GPU-written NV12 planes.
    const int tx = av_hwframe_transfer_data(hw_frame_, sw_frame_, 0);
    if (tx < 0) {
        last_error_ = "av_hwframe_transfer_data(nv12) failed: " + av_error_string(tx);
        return false;
    }
    hw_frame_->pts = frame_index;
    const int err = avcodec_send_frame(video_ctx_, hw_frame_);
    if (err < 0) {
        last_error_ = "avcodec_send_frame(vaapi nv12) failed: " + av_error_string(err);
        return false;
    }
    return write_packets(video_ctx_, video_stream_);
}

bool MediaEncoder::encode_timeline_audio(const std::vector<ExportAudioSegment>& segments,
                                         double total_duration_sec,
                                         bool mix_all) {
    if (!audio_ctx_ || !audio_stream_) {
        return true;
    }
    if (segments.empty()) {
        return write_silent_audio_up_to(total_duration_sec);
    }

    const int sr = audio_ctx_->sample_rate;
    const size_t total_samples = static_cast<size_t>(std::max(1.0, total_duration_sec * sr));

    // Mix buffer (planar L/R float32 for AAC FLTP)
    std::vector<float> mix_l(total_samples, 0.0f);
    std::vector<float> mix_r(total_samples, 0.0f);

    const size_t seg_count = mix_all ? segments.size() : 1;
    size_t mixed_count = 0;

    for (size_t si = 0; si < seg_count; ++si) {
        const auto& seg = segments[si];
        const double seg_dur = seg.out_point - seg.in_point;
        if (seg.path.empty() || seg_dur <= 0.0) continue;

        AVFormatContext* fmt = nullptr;
        if (avformat_open_input(&fmt, seg.path.c_str(), nullptr, nullptr) < 0) continue;
        if (avformat_find_stream_info(fmt, nullptr) < 0) {
            avformat_close_input(&fmt);
            continue;
        }

        int aidx = -1;
        if (seg.stream_index >= 0 &&
            static_cast<unsigned>(seg.stream_index) < fmt->nb_streams &&
            fmt->streams[seg.stream_index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            aidx = seg.stream_index;
        } else {
            aidx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        }
        if (aidx < 0) {
            avformat_close_input(&fmt);
            continue;
        }

        const AVStream* st = fmt->streams[aidx];
        const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
        if (!dec) {
            avformat_close_input(&fmt);
            continue;
        }
        AVCodecContext* ctx = avcodec_alloc_context3(dec);
        if (!ctx || avcodec_parameters_to_context(ctx, st->codecpar) < 0 ||
            avcodec_open2(ctx, dec, nullptr) < 0) {
            avcodec_free_context(&ctx);
            avformat_close_input(&fmt);
            continue;
        }

        AVChannelLayout out_layout{};
        av_channel_layout_default(&out_layout, 2);
        SwrContext* swr = nullptr;
        if (swr_alloc_set_opts2(&swr,
                                &out_layout, AV_SAMPLE_FMT_FLTP, sr,
                                &ctx->ch_layout, ctx->sample_fmt, ctx->sample_rate,
                                0, nullptr) < 0 ||
            swr_init(swr) < 0) {
            swr_free(&swr);
            avcodec_free_context(&ctx);
            avformat_close_input(&fmt);
            continue;
        }

        const int64_t seek_ts = av_rescale_q(
            static_cast<int64_t>(std::llround(seg.in_point * AV_TIME_BASE)),
            AV_TIME_BASE_Q, st->time_base);
        av_seek_frame(fmt, aidx, seek_ts, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(ctx);

        AVPacket* pkt = av_packet_alloc();
        AVFrame* frm = av_frame_alloc();
        std::vector<float> tmp_l, tmp_r;

        const size_t dst_start = static_cast<size_t>(std::max(0.0, seg.timeline_start) * sr);
        const size_t max_copy = static_cast<size_t>(seg_dur * sr);
        const double eff_speed = seg.reversed ? -static_cast<double>(seg.speed)
                                              : static_cast<double>(seg.speed);
        const double abs_speed = std::abs(eff_speed);
        const bool is_freeze = (abs_speed <= 1e-4);
        const bool is_reverse = (eff_speed < 0.0);
        const bool is_normal_1x = (!is_reverse && std::abs(abs_speed - 1.0) <= 1e-3);

        if (is_freeze || max_copy == 0) {
            av_frame_free(&frm);
            av_packet_free(&pkt);
            swr_free(&swr);
            avcodec_free_context(&ctx);
            avformat_close_input(&fmt);
            continue;
        }

        if (is_normal_1x) {
            size_t written = 0;
            while (written < max_copy && av_read_frame(fmt, pkt) >= 0) {
                if (pkt->stream_index == aidx && avcodec_send_packet(ctx, pkt) >= 0) {
                    while (written < max_copy && avcodec_receive_frame(ctx, frm) == 0) {
                        const int out_n = av_rescale_rnd(
                            swr_get_delay(swr, ctx->sample_rate) + frm->nb_samples,
                            sr, ctx->sample_rate, AV_ROUND_UP);
                        if (out_n > 0) {
                            tmp_l.resize(static_cast<size_t>(out_n));
                            tmp_r.resize(static_cast<size_t>(out_n));
                            uint8_t* dst[2] = {
                                reinterpret_cast<uint8_t*>(tmp_l.data()),
                                reinterpret_cast<uint8_t*>(tmp_r.data()),
                            };
                            const int conv = swr_convert(
                                swr, dst, out_n,
                                const_cast<const uint8_t**>(frm->data), frm->nb_samples);
                            for (int i = 0; i < conv && written < max_copy; ++i) {
                                const size_t di = dst_start + written;
                                if (di < total_samples) {
                                    const double lt = static_cast<double>(written) / static_cast<double>(sr);
                                    float fm = 1.0f;
                                    if (seg.fade_in > 1e-6 && lt < seg.fade_in) {
                                        fm = std::max(0.0f, static_cast<float>(lt / seg.fade_in));
                                    }
                                    const double rem = seg_dur - lt;
                                    if (seg.fade_out > 1e-6 && rem < seg.fade_out) {
                                        fm = std::min(fm, std::max(0.0f, static_cast<float>(rem / seg.fade_out)));
                                    }
                                    const float g = seg.gain * fm;
                                    mix_l[di] += tmp_l[static_cast<size_t>(i)] * g;
                                    mix_r[di] += tmp_r[static_cast<size_t>(i)] * g;
                                }
                                ++written;
                            }
                        }
                        av_frame_unref(frm);
                    }
                }
                av_packet_unref(pkt);
            }
        } else {
            // Retimed / reversed export audio: decode full source span, optionally reverse,
            // and linearly resample to exact timeline output length.
            const size_t src_needed = static_cast<size_t>(std::ceil(static_cast<double>(max_copy) * abs_speed)) + 4;
            std::vector<float> src_l, src_r;
            src_l.reserve(std::min<size_t>(src_needed, static_cast<size_t>(sr) * 600));
            src_r.reserve(std::min<size_t>(src_needed, static_cast<size_t>(sr) * 600));

            while (src_l.size() < src_needed && av_read_frame(fmt, pkt) >= 0) {
                if (pkt->stream_index == aidx && avcodec_send_packet(ctx, pkt) >= 0) {
                    while (src_l.size() < src_needed && avcodec_receive_frame(ctx, frm) == 0) {
                        const int out_n = av_rescale_rnd(
                            swr_get_delay(swr, ctx->sample_rate) + frm->nb_samples,
                            sr, ctx->sample_rate, AV_ROUND_UP);
                        if (out_n > 0) {
                            tmp_l.resize(static_cast<size_t>(out_n));
                            tmp_r.resize(static_cast<size_t>(out_n));
                            uint8_t* dst[2] = {
                                reinterpret_cast<uint8_t*>(tmp_l.data()),
                                reinterpret_cast<uint8_t*>(tmp_r.data()),
                            };
                            const int conv = swr_convert(
                                swr, dst, out_n,
                                const_cast<const uint8_t**>(frm->data), frm->nb_samples);
                            for (int i = 0; i < conv && src_l.size() < src_needed; ++i) {
                                src_l.push_back(tmp_l[static_cast<size_t>(i)]);
                                src_r.push_back(tmp_r[static_cast<size_t>(i)]);
                            }
                        }
                        av_frame_unref(frm);
                    }
                }
                av_packet_unref(pkt);
            }

            if (is_reverse) {
                std::reverse(src_l.begin(), src_l.end());
                std::reverse(src_r.begin(), src_r.end());
            }

            if (src_l.size() >= 2) {
                for (size_t written = 0; written < max_copy; ++written) {
                    const double fpos = static_cast<double>(written) * abs_speed;
                    const size_t i0 = static_cast<size_t>(fpos);
                    if (i0 + 1 >= src_l.size()) break;
                    const float frac = static_cast<float>(fpos - static_cast<double>(i0));
                    const float sl = src_l[i0] + (src_l[i0 + 1] - src_l[i0]) * frac;
                    const float srr = src_r[i0] + (src_r[i0 + 1] - src_r[i0]) * frac;

                    const size_t di = dst_start + written;
                    if (di < total_samples) {
                        const double lt = static_cast<double>(written) / static_cast<double>(sr);
                        float fm = 1.0f;
                        if (seg.fade_in > 1e-6 && lt < seg.fade_in) {
                            fm = std::max(0.0f, static_cast<float>(lt / seg.fade_in));
                        }
                        const double rem = seg_dur - lt;
                        if (seg.fade_out > 1e-6 && rem < seg.fade_out) {
                            fm = std::min(fm, std::max(0.0f, static_cast<float>(rem / seg.fade_out)));
                        }
                        const float g = seg.gain * fm;
                        mix_l[di] += sl * g;
                        mix_r[di] += srr * g;
                    }
                }
            }
        }

        ++mixed_count;
        av_frame_free(&frm);
        av_packet_free(&pkt);
        swr_free(&swr);
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
    }

    std::println("[encoder] Mixed {} audio segment(s) into stereo AAC track", mixed_count);

    // Encode mixed planar buffer to AAC
    const int frame_size = audio_ctx_->frame_size > 0 ? audio_ctx_->frame_size : 1024;
    AVFrame* aframe = av_frame_alloc();
    aframe->format = audio_ctx_->sample_fmt;
    aframe->sample_rate = sr;
    aframe->nb_samples = frame_size;
    av_channel_layout_copy(&aframe->ch_layout, &audio_ctx_->ch_layout);
    av_frame_get_buffer(aframe, 0);

    size_t pos = 0;
    while (pos < total_samples) {
        av_frame_make_writable(aframe);
        const size_t n = std::min(static_cast<size_t>(frame_size), total_samples - pos);
        auto* dst_l = reinterpret_cast<float*>(aframe->data[0]);
        auto* dst_r = reinterpret_cast<float*>(aframe->data[1]);
        for (size_t i = 0; i < n; ++i) {
            dst_l[i] = std::clamp(mix_l[pos + i], -1.0f, 1.0f);
            dst_r[i] = std::clamp(mix_r[pos + i], -1.0f, 1.0f);
        }
        for (size_t i = n; i < static_cast<size_t>(frame_size); ++i) {
            dst_l[i] = 0.0f;
            dst_r[i] = 0.0f;
        }
        aframe->pts = audio_pts_;
        if (avcodec_send_frame(audio_ctx_, aframe) >= 0) {
            write_packets(audio_ctx_, audio_stream_);
        }
        audio_pts_ += frame_size;
        pos += n;
    }

    av_frame_free(&aframe);
    return true;
}

bool MediaEncoder::write_silent_audio_up_to(double duration_sec) {
    if (!audio_ctx_ || !audio_stream_) {
        return true;
    }
    const int64_t target_samples =
        static_cast<int64_t>(duration_sec * audio_ctx_->sample_rate);
    const int frame_size = audio_ctx_->frame_size > 0 ? audio_ctx_->frame_size : 1024;

    AVFrame* aframe = av_frame_alloc();
    aframe->format = audio_ctx_->sample_fmt;
    aframe->sample_rate = audio_ctx_->sample_rate;
    aframe->nb_samples = frame_size;
    av_channel_layout_copy(&aframe->ch_layout, &audio_ctx_->ch_layout);
    av_frame_get_buffer(aframe, 0);

    for (int ch = 0; ch < audio_ctx_->ch_layout.nb_channels; ++ch) {
        std::memset(aframe->data[ch], 0, static_cast<size_t>(frame_size) * sizeof(float));
    }

    while (audio_pts_ < target_samples) {
        aframe->pts = audio_pts_;
        if (avcodec_send_frame(audio_ctx_, aframe) < 0) {
            break;
        }
        write_packets(audio_ctx_, audio_stream_);
        audio_pts_ += frame_size;
    }

    av_frame_free(&aframe);
    return true;
}

bool MediaEncoder::flush_encoder(AVCodecContext* ctx, AVStream* stream) {
    if (!ctx || !stream) return true;
    avcodec_send_frame(ctx, nullptr);
    return write_packets(ctx, stream);
}

bool MediaEncoder::finalize() {
    if (!fmt_ctx_) {
        return false;
    }
    flush_encoder(video_ctx_, video_stream_);
    flush_encoder(audio_ctx_, audio_stream_);
    av_write_trailer(fmt_ctx_);
    close();
    return true;
}

} // namespace splice::media
