#pragma once

#include <string>
#include <string_view>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}

namespace splice::media {

struct CodecHwProbeResult {
    AVCodecID codec_id = AV_CODEC_ID_NONE;
    std::string codec_name;
    bool decoder_found = false;
    bool vaapi_config_supported = false;
    AVPixelFormat hw_pix_fmt = AV_PIX_FMT_NONE;
    std::string note;
};

class VaapiDevice {
public:
    VaapiDevice() = default;
    ~VaapiDevice();

    VaapiDevice(const VaapiDevice&) = delete;
    VaapiDevice& operator=(const VaapiDevice&) = delete;
    VaapiDevice(VaapiDevice&& other) noexcept;
    VaapiDevice& operator=(VaapiDevice&& other) noexcept;

    // Initializes AV_HWDEVICE_TYPE_VAAPI. If device_path is empty, tries default
    // ("/dev/dri/renderD128", then nullptr letting FFmpeg auto-select).
    bool initialize(std::string_view device_path = {});

    [[nodiscard]] bool is_valid() const noexcept { return device_ctx_ != nullptr; }
    [[nodiscard]] AVBufferRef* ref() const noexcept { return device_ctx_; }
    [[nodiscard]] const std::string& device_path() const noexcept { return device_path_; }
    [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

    // Queries libavcodec's hw_config table for VAAPI decode support on a codec.
    [[nodiscard]] static AVPixelFormat query_vaapi_pix_fmt(const AVCodec* codec) noexcept;

    // Finds a decoder for codec_id, preferring one with VAAPI hw_config (e.g.
    // native "av1" over "libdav1d" when prefer_vaapi is true).
    [[nodiscard]] static const AVCodec* find_preferred_decoder(AVCodecID codec_id,
                                                               bool prefer_vaapi) noexcept;

    // Probes H.264, H.265/HEVC, AV1, and AAC runtime decode capability.
    [[nodiscard]] static CodecHwProbeResult probe_codec(AVCodecID codec_id, bool vaapi_available);

    static void print_probe_report(const VaapiDevice& vaapi);

private:
    AVBufferRef* device_ctx_ = nullptr;
    std::string device_path_;
    std::string last_error_;
};

std::string av_error_string(int errnum);

} // namespace splice::media
