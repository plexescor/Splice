#pragma once

#include <cstdint>
#include <string>

#include "media/hwaccel.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/rational.h>
}

namespace splice::media {

enum class DecodePath {
    None,
    Vaapi,
    Software,
};

struct DecodedFrameInfo {
    int64_t pts = AV_NOPTS_VALUE;
    double pts_seconds = 0.0;
    int width = 0;
    int height = 0;
    int sample_rate = 0;
    int nb_samples = 0;
    AVPixelFormat pix_fmt = AV_PIX_FMT_NONE;
    bool is_hw_frame = false;
    bool is_keyframe = false;
    DecodePath path = DecodePath::None;
};

class MediaDecoder {
public:
    MediaDecoder() = default;
    ~MediaDecoder();

    MediaDecoder(const MediaDecoder&) = delete;
    MediaDecoder& operator=(const MediaDecoder&) = delete;

    // Opens a media file, selects best video/audio streams, and initializes
    // decoders. Uses VAAPI hardware decode by default when available.
    bool open(const std::string& path, bool prefer_vaapi = true);
    void close();

    // Decodes the next video frame. If transfer_to_cpu is true and the decoded
    // frame is in VAAPI hardware memory, transfers it to out_cpu_frame.
    // Returns true on frame decoded, false on EOF or error (check eof()).
    bool decode_next_video_frame(AVFrame* out_frame,
                                 DecodedFrameInfo* out_info = nullptr,
                                 bool transfer_to_cpu = false);

    // Seeks to target_sec using AVSEEK_FLAG_BACKWARD, flushes decoders, and
    // optionally decodes forward to the first frame with pts >= target_sec.
    bool seek_seconds(double target_sec, bool exact = true, DecodedFrameInfo* landed_info = nullptr);

    [[nodiscard]] bool is_open() const noexcept { return fmt_ctx_ != nullptr; }
    [[nodiscard]] bool has_video() const noexcept { return video_stream_idx_ >= 0; }
    [[nodiscard]] bool has_audio() const noexcept { return audio_stream_idx_ >= 0; }
    [[nodiscard]] bool eof() const noexcept { return eof_; }

    [[nodiscard]] double duration_seconds() const noexcept;
    [[nodiscard]] AVRational video_time_base() const noexcept;
    [[nodiscard]] AVRational audio_time_base() const noexcept;
    [[nodiscard]] int video_width() const noexcept;
    [[nodiscard]] int video_height() const noexcept;
    [[nodiscard]] std::string video_codec_name() const;
    [[nodiscard]] std::string audio_codec_name() const;
    [[nodiscard]] DecodePath video_decode_path() const noexcept { return video_decode_path_; }
    [[nodiscard]] DecodePath audio_decode_path() const noexcept { return audio_decode_path_; }
    [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }
    [[nodiscard]] const VaapiDevice& vaapi_device() const noexcept { return vaapi_; }

private:
    bool init_video_decoder(bool prefer_vaapi);
    bool open_video_codec_context(const AVCodec* codec, bool use_vaapi);
    bool init_audio_decoder();
    bool fallback_to_software_video(const char* reason);
    static enum AVPixelFormat get_vaapi_format(AVCodecContext* ctx, const enum AVPixelFormat* pix_fmts);

    VaapiDevice vaapi_;
    AVFormatContext* fmt_ctx_ = nullptr;
    AVCodecContext* video_ctx_ = nullptr;
    AVCodecContext* audio_ctx_ = nullptr;
    const AVCodec* video_codec_ = nullptr;
    AVPacket* packet_ = nullptr;
    AVFrame* scratch_hw_frame_ = nullptr;
    AVFrame* prefetched_frame_ = nullptr;
    DecodedFrameInfo prefetched_info_{};
    bool has_prefetched_frame_ = false;

    int video_stream_idx_ = -1;
    int audio_stream_idx_ = -1;

    AVPixelFormat expected_hw_pix_fmt_ = AV_PIX_FMT_NONE;
    DecodePath video_decode_path_ = DecodePath::None;
    DecodePath audio_decode_path_ = DecodePath::None;
    bool vaapi_format_negotiated_ = false;
    bool eof_ = false;
    bool video_drain_started_ = false;
    std::string last_error_;
};

const char* decode_path_name(DecodePath path) noexcept;

} // namespace splice::media
