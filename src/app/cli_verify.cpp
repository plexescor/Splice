#include "app/cli_verify.hpp"

#include <cmath>
#include <filesystem>
#include <print>
#include <string>
#include <vector>

#include "gfx/compute_pipeline.hpp"
#include "gfx/gpu_frame.hpp"
#include "gfx/vulkan_context.hpp"
#include "media/decoder.hpp"

namespace splice::app {

namespace {

double compute_psnr_rgba(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return 0.0;
    double mse = 0.0;
    size_t count = 0;
    for (size_t i = 0; i < a.size(); i += 4) {
        for (int c = 0; c < 3; ++c) {
            const double d = static_cast<double>(a[i + c]) - static_cast<double>(b[i + c]);
            mse += d * d;
            ++count;
        }
    }
    mse /= static_cast<double>(count);
    if (mse < 1e-9) return 99.0;
    return 10.0 * std::log10((255.0 * 255.0) / mse);
}

} // namespace


int run_stage12_verify(const std::string& input_path,
                       const std::string& hw_out,
                       const std::string& sw_out,
                       int num_frames,
                       splice::media::ExportVideoCodec codec) {
    std::println("\n=== Stage 12 Verification: VAAPI Hardware Encode vs Software Reference ===");

    splice::gfx::VulkanContext vk;
    if (!vk.initialize("Splice — Stage 12 Export Verify", 640, 360)) {
        std::println(stderr, "Vulkan init failed: {}", vk.last_error());
        return 1;
    }

    std::string err;
    splice::gfx::ComputePipeline compute;
    if (!compute.initialize(vk, SPLICE_SHADER_DIR, &err)) {
        std::println(stderr, "ComputePipeline init failed: {}", err);
        return 1;
    }

    splice::media::MediaDecoder decoder;
    if (!decoder.open(input_path, true)) {
        std::println(stderr, "Decoder open failed: {}", decoder.last_error());
        return 1;
    }

    const int w = decoder.video_width();
    const int h = decoder.video_height();
    const int fps = 60;

    splice::media::ExportConfig hw_cfg{};
    hw_cfg.output_path = hw_out;
    hw_cfg.width = w;
    hw_cfg.height = h;
    hw_cfg.fps = fps;
    hw_cfg.codec = codec;
    hw_cfg.prefer_vaapi = true;

    splice::media::ExportConfig sw_cfg = hw_cfg;
    sw_cfg.output_path = sw_out;
    sw_cfg.prefer_vaapi = false;

    splice::media::MediaEncoder hw_enc;
    splice::media::MediaEncoder sw_enc;
    if (!hw_enc.open(hw_cfg)) {
        std::println(stderr, "HW encoder open failed: {}", hw_enc.last_error());
        return 1;
    }
    if (!sw_enc.open(sw_cfg)) {
        std::println(stderr, "SW encoder open failed: {}", sw_enc.last_error());
        return 1;
    }

    splice::gfx::RenderTarget transformed, base, composited;
    transformed.create(vk, static_cast<uint32_t>(w), static_cast<uint32_t>(h), &err);
    base.create(vk, static_cast<uint32_t>(w), static_cast<uint32_t>(h), &err);
    composited.create(vk, static_cast<uint32_t>(w), static_cast<uint32_t>(h), &err);
    base.clear_cpu(0, 0, 0, 255);

    decoder.seek_seconds(5.0, true, nullptr);
    AVFrame* raw = av_frame_alloc();
    std::vector<uint8_t> rgba;
    int encoded = 0;

    for (int i = 0; i < num_frames; ++i) {
        splice::media::DecodedFrameInfo info{};
        if (!decoder.decode_next_video_frame(raw, &info, false)) {
            break;
        }
        splice::gfx::GpuFrame src;
        bool ok = false;
        if (raw->format == AV_PIX_FMT_VAAPI) {
            ok = src.import_vaapi_frame_dmabuf(vk, raw, info.pts_seconds, &err);
        } else {
            VkResult vr = VK_SUCCESS;
            ok = src.upload_cpu_frame_linear_mapped(vk, raw, info.pts_seconds, &vr, &err);
        }
        av_frame_unref(raw);
        if (!ok) {
            std::println(stderr, "Frame import failed at {}: {}", i, err);
            break;
        }

        splice::gfx::TransformColorParams tc{};
        splice::gfx::CompositeParams cp{};
        compute.run_transform_color(src, transformed, tc, &err);
        compute.run_composite(base, transformed, composited, cp, &err);

        if (!composited.readback_rgba(rgba, &err)) {
            std::println(stderr, "Readback failed: {}", err);
            break;
        }
        hw_enc.encode_rgba_frame(rgba.data(), w * 4, i);
        sw_enc.encode_rgba_frame(rgba.data(), w * 4, i);
        ++encoded;
    }
    av_frame_free(&raw);

    const double dur = static_cast<double>(encoded) / fps;
    hw_enc.write_silent_audio_up_to(dur);
    sw_enc.write_silent_audio_up_to(dur);

    const std::string hw_name = hw_enc.video_encoder_name();
    const std::string sw_name = sw_enc.video_encoder_name();
    const auto hw_path = hw_enc.video_encode_path();
    hw_enc.finalize();
    sw_enc.finalize();

    const auto hw_size = std::filesystem::file_size(hw_out);
    const auto sw_size = std::filesystem::file_size(sw_out);
    std::println("[stage12] Encoded {} frame(s) ({:.2f}s):", encoded, dur);
    std::println("  HW: {} ({}) -> {} ({} bytes)",
                 hw_name, splice::media::encode_path_name(hw_path), hw_out, hw_size);
    std::println("  SW: {} (Software reference) -> {} ({} bytes)",
                 sw_name, sw_out, sw_size);

    // Compare first decoded frame of HW output vs SW output for PSNR
    splice::media::MediaDecoder d_hw, d_sw;
    if (d_hw.open(hw_out, false) && d_sw.open(sw_out, false)) {
        AVFrame* f_hw = av_frame_alloc();
        AVFrame* f_sw = av_frame_alloc();
        if (d_hw.decode_next_video_frame(f_hw, nullptr, false) &&
            d_sw.decode_next_video_frame(f_sw, nullptr, false)) {
            splice::gfx::GpuFrame g_hw, g_sw;
            VkResult vr = VK_SUCCESS;
            g_hw.upload_cpu_frame_linear_mapped(vk, f_hw, 0.0, &vr, &err);
            g_sw.upload_cpu_frame_linear_mapped(vk, f_sw, 0.0, &vr, &err);
            std::vector<uint8_t> r_hw, r_sw;
            g_hw.readback_to_rgba(vk, r_hw, &err);
            g_sw.readback_to_rgba(vk, r_sw, &err);
            const double psnr = compute_psnr_rgba(r_hw, r_sw);
            std::println("[stage12] HW vs SW frame 0 PSNR: {:.2f} dB", psnr);
        }
        av_frame_free(&f_hw);
        av_frame_free(&f_sw);
    }

    return 0;
}


} // namespace splice::app
