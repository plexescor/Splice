#include "media/hwaccel.hpp"

#include <array>
#include <print>
#include <utility>

extern "C" {
#include <libavutil/error.h>
#include <libavutil/pixdesc.h>
}

namespace splice::media {

std::string av_error_string(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

VaapiDevice::~VaapiDevice() {
    if (device_ctx_) {
        av_buffer_unref(&device_ctx_);
    }
}

VaapiDevice::VaapiDevice(VaapiDevice&& other) noexcept
    : device_ctx_(std::exchange(other.device_ctx_, nullptr)),
      device_path_(std::move(other.device_path_)),
      last_error_(std::move(other.last_error_)) {}

VaapiDevice& VaapiDevice::operator=(VaapiDevice&& other) noexcept {
    if (this != &other) {
        if (device_ctx_) {
            av_buffer_unref(&device_ctx_);
        }
        device_ctx_ = std::exchange(other.device_ctx_, nullptr);
        device_path_ = std::move(other.device_path_);
        last_error_ = std::move(other.last_error_);
    }
    return *this;
}

bool VaapiDevice::initialize(std::string_view device_path) {
    if (device_ctx_) {
        av_buffer_unref(&device_ctx_);
    }
    last_error_.clear();
    device_path_.clear();

    const std::array<std::string, 2> candidates = {
        device_path.empty() ? std::string("/dev/dri/renderD128") : std::string(device_path),
        std::string{},
    };

    const size_t count = device_path.empty() ? candidates.size() : 1;
    for (size_t i = 0; i < count; ++i) {
        const char* dev = candidates[i].empty() ? nullptr : candidates[i].c_str();
        AVBufferRef* ref = nullptr;
        const int err = av_hwdevice_ctx_create(&ref, AV_HWDEVICE_TYPE_VAAPI, dev, nullptr, 0);
        if (err >= 0 && ref != nullptr) {
            device_ctx_ = ref;
            device_path_ = dev ? dev : "<auto>";
            return true;
        }
        last_error_ = av_error_string(err);
    }

    return false;
}

AVPixelFormat VaapiDevice::query_vaapi_pix_fmt(const AVCodec* codec) noexcept {
    if (!codec) {
        return AV_PIX_FMT_NONE;
    }

    for (int i = 0;; ++i) {
        const AVCodecHWConfig* config = avcodec_get_hw_config(codec, i);
        if (!config) {
            break;
        }
        const bool supports_hw_device_ctx =
            (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0;
        if (supports_hw_device_ctx && config->device_type == AV_HWDEVICE_TYPE_VAAPI) {
            return config->pix_fmt;
        }
    }

    return AV_PIX_FMT_NONE;
}

const AVCodec* VaapiDevice::find_preferred_decoder(AVCodecID codec_id, bool prefer_vaapi) noexcept {
    if (prefer_vaapi) {
        void* iter = nullptr;
        while (const AVCodec* codec = av_codec_iterate(&iter)) {
            if (!av_codec_is_decoder(codec) || codec->id != codec_id) {
                continue;
            }
            if (query_vaapi_pix_fmt(codec) != AV_PIX_FMT_NONE) {
                return codec;
            }
        }
    }
    return avcodec_find_decoder(codec_id);
}

CodecHwProbeResult VaapiDevice::probe_codec(AVCodecID codec_id, bool vaapi_available) {
    CodecHwProbeResult res{};
    res.codec_id = codec_id;
    res.codec_name = avcodec_get_name(codec_id);

    const AVCodec* decoder = find_preferred_decoder(codec_id, vaapi_available);
    if (!decoder) {
        res.note = "no FFmpeg decoder found";
        return res;
    }

    res.decoder_found = true;
    res.codec_name = decoder->name;

    if (decoder->type == AVMEDIA_TYPE_AUDIO) {
        res.vaapi_config_supported = false;
        res.note = "audio codec (software decode)";
        return res;
    }

    res.hw_pix_fmt = query_vaapi_pix_fmt(decoder);
    res.vaapi_config_supported = (res.hw_pix_fmt != AV_PIX_FMT_NONE);

    if (!vaapi_available) {
        res.note = "VAAPI device unavailable -> software fallback";
    } else if (res.vaapi_config_supported) {
        res.note = "VAAPI hwaccel config present (runtime profile verified on open)";
    } else {
        res.note = "no VAAPI hwaccel config -> software fallback";
    }

    return res;
}

void VaapiDevice::print_probe_report(const VaapiDevice& vaapi) {
    std::println("VAAPI runtime probe:");
    if (vaapi.is_valid()) {
        std::println("  device: {} (OK)", vaapi.device_path());
    } else {
        std::println("  device: UNAVAILABLE ({})", vaapi.last_error());
    }

    constexpr std::array<AVCodecID, 4> kTargetCodecs = {
        AV_CODEC_ID_H264,
        AV_CODEC_ID_HEVC,
        AV_CODEC_ID_AV1,
        AV_CODEC_ID_AAC,
    };

    for (const AVCodecID id : kTargetCodecs) {
        const CodecHwProbeResult r = probe_codec(id, vaapi.is_valid());
        const char* pix_name = (r.hw_pix_fmt != AV_PIX_FMT_NONE)
                                   ? av_get_pix_fmt_name(r.hw_pix_fmt)
                                   : "none";
        std::println("  {:8s} decoder={} vaapi_hwconfig={} hw_pix_fmt={} | {}",
                     r.codec_name,
                     r.decoder_found ? "yes" : "no",
                     r.vaapi_config_supported ? "yes" : "no",
                     pix_name ? pix_name : "unknown",
                     r.note);
    }
}

} // namespace splice::media
