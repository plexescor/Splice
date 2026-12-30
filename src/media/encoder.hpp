#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "media/hwaccel.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libswscale/swscale.h>
}

namespace splice::media {

enum class ExportVideoCodec {
    H264,
    HEVC,
};

enum class ExportRateControl {
    CBR = 0,
    VBR = 1,
    CQP = 2,
};

enum class EncodePath {
    None,
    Vaapi,
    Software,
};

struct ExportAudioSegment {
    std::string path;
    int stream_index = -1;
    double timeline_start = 0.0;
    double in_point = 0.0;
    double out_point = 0.0;
    float gain = 1.0f;
    double fade_in = 0.0;
    double fade_out = 0.0;
    float speed = 1.0f;
    bool reversed = false;
};

struct ExportConfig {
    std::string output_path;
    std::string container_format; // e.g. "mp4", "matroska", "mov" (empty = auto from extension)
    int width = 1920;
    int height = 1200;
    int fps = 60;
    int keyframe_interval_sec = 2;
    ExportRateControl rate_control = ExportRateControl::VBR;
    int64_t video_bitrate = 8'000'000;
    int64_t max_video_bitrate = 12'000'000;
    int cqp_level = 22; // 1..51
    int audio_sample_rate = 48000;
    int audio_channels = 2;
    int64_t audio_bitrate = 192'000;
    ExportVideoCodec codec = ExportVideoCodec::H264;
    bool prefer_vaapi = true; // default: hardware encode; software is explicit fallback only
};

class MediaEncoder {
public:
    MediaEncoder() = default;
    ~MediaEncoder();

    MediaEncoder(const MediaEncoder&) = delete;
    MediaEncoder& operator=(const MediaEncoder&) = delete;

    bool open(const ExportConfig& cfg);
    bool encode_rgba_frame(const uint8_t* rgba_data, int rgba_stride, int64_t frame_index);
    // Direct GPU NV12 -> VAAPI encode path (zero CPU RGBA readback, zero sws_scale).
    bool encode_nv12_frame(const uint8_t* y_data, int y_stride,
                           const uint8_t* uv_data, int uv_stride,
                           int64_t frame_index);
    bool write_silent_audio_up_to(double duration_sec);
    // Decodes, mixes (when mix_all == true), and encodes real timeline audio clips into AAC.
    bool encode_timeline_audio(const std::vector<ExportAudioSegment>& segments,
                               double total_duration_sec,
                               bool mix_all = true);
    bool finalize();
    void close();

    [[nodiscard]] bool is_open() const noexcept { return fmt_ctx_ != nullptr; }
    [[nodiscard]] EncodePath video_encode_path() const noexcept { return video_path_; }
    [[nodiscard]] std::string video_encoder_name() const;
    [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

private:
    bool init_video_stream(const ExportConfig& cfg);
    bool init_audio_stream(const ExportConfig& cfg);
    bool flush_encoder(AVCodecContext* ctx, AVStream* stream);
    bool write_packets(AVCodecContext* ctx, AVStream* stream);

    VaapiDevice vaapi_;
    AVFormatContext* fmt_ctx_ = nullptr;
    AVStream* video_stream_ = nullptr;
    AVStream* audio_stream_ = nullptr;
    AVCodecContext* video_ctx_ = nullptr;
    AVCodecContext* audio_ctx_ = nullptr;
    AVBufferRef* hw_frames_ctx_ = nullptr;
    SwsContext* sws_ctx_ = nullptr;
    AVFrame* sw_frame_ = nullptr;
    AVFrame* hw_frame_ = nullptr;
    AVPacket* packet_ = nullptr;

    ExportConfig cfg_{};
    EncodePath video_path_ = EncodePath::None;
    int64_t audio_pts_ = 0;
    std::string last_error_;
};

const char* encode_path_name(EncodePath path) noexcept;

} // namespace splice::media
