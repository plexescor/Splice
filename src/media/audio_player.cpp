#include "media/audio_player.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <print>
#include <unordered_map>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}

namespace splice::media {

namespace {

struct MixerSlot {
    uint64_t track_id = 0;
    uint64_t clip_id = 0;
    std::string path;
    int stream_index = -1;
    float gain = 1.0f;
    float speed = 1.0f;
    double src_pos_frac = 0.0;

    AVFormatContext* fmt = nullptr;
    AVCodecContext* ctx = nullptr;
    SwrContext* swr = nullptr;
    int audio_idx = -1;
    AVPacket* pkt = nullptr;
    AVFrame* frm = nullptr;
    std::vector<float> pcm; // interleaved stereo float32 leftover buffer
    size_t pcm_read_pos = 0;
    bool eof = false;

    ~MixerSlot() { close(); }

    void close() {
        if (frm) av_frame_free(&frm);
        if (pkt) av_packet_free(&pkt);
        if (swr) swr_free(&swr);
        if (ctx) avcodec_free_context(&ctx);
        if (fmt) avformat_close_input(&fmt);
        audio_idx = -1;
        pcm.clear();
        pcm_read_pos = 0;
        src_pos_frac = 0.0;
        eof = false;
    }

    bool open(const std::string& file_path, int req_stream_idx, double start_sec,
              int out_sr, int out_ch) {
        close();
        if (file_path.empty()) return false;
        if (avformat_open_input(&fmt, file_path.c_str(), nullptr, nullptr) < 0) return false;
        if (avformat_find_stream_info(fmt, nullptr) < 0) {
            close();
            return false;
        }
        if (req_stream_idx >= 0 &&
            static_cast<unsigned>(req_stream_idx) < fmt->nb_streams &&
            fmt->streams[req_stream_idx]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            audio_idx = req_stream_idx;
        } else {
            audio_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        }
        if (audio_idx < 0) {
            close();
            return false;
        }

        const AVStream* st = fmt->streams[audio_idx];
        const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
        if (!dec) {
            close();
            return false;
        }
        ctx = avcodec_alloc_context3(dec);
        if (!ctx || avcodec_parameters_to_context(ctx, st->codecpar) < 0 ||
            avcodec_open2(ctx, dec, nullptr) < 0) {
            close();
            return false;
        }

        AVChannelLayout out_layout{};
        av_channel_layout_default(&out_layout, out_ch);
        if (swr_alloc_set_opts2(&swr,
                                &out_layout, AV_SAMPLE_FMT_FLT, out_sr,
                                &ctx->ch_layout, ctx->sample_fmt, ctx->sample_rate,
                                0, nullptr) < 0 ||
            swr_init(swr) < 0) {
            close();
            return false;
        }

        pkt = av_packet_alloc();
        frm = av_frame_alloc();
        path = file_path;
        stream_index = req_stream_idx;
        seek(start_sec);
        return true;
    }

    void seek(double sec) {
        if (!fmt || audio_idx < 0 || !ctx) return;
        const AVRational tb = fmt->streams[audio_idx]->time_base;
        const int64_t ts = av_rescale_q(
            static_cast<int64_t>(std::llround(std::max(0.0, sec) * AV_TIME_BASE)),
            AV_TIME_BASE_Q, tb);
        av_seek_frame(fmt, audio_idx, ts, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(ctx);
        pcm.clear();
        pcm_read_pos = 0;
        src_pos_frac = 0.0;
        eof = false;
    }

    // Ensures at least `needed_floats` interleaved stereo samples are buffered (or EOF).
    void ensure_samples(size_t needed_floats, int out_sr, int out_ch) {
        if (!fmt || !ctx || !swr || eof) return;
        while ((pcm.size() - pcm_read_pos) < needed_floats) {
            if (pcm_read_pos > 0) {
                pcm.erase(pcm.begin(), pcm.begin() + static_cast<ptrdiff_t>(pcm_read_pos));
                pcm_read_pos = 0;
            }
            const int rerr = av_read_frame(fmt, pkt);
            if (rerr < 0) {
                eof = true;
                break;
            }
            if (pkt->stream_index != audio_idx) {
                av_packet_unref(pkt);
                continue;
            }
            if (avcodec_send_packet(ctx, pkt) >= 0) {
                while (avcodec_receive_frame(ctx, frm) == 0) {
                    const int out_n = av_rescale_rnd(
                        swr_get_delay(swr, ctx->sample_rate) + frm->nb_samples,
                        out_sr, ctx->sample_rate, AV_ROUND_UP);
                    if (out_n > 0) {
                        const size_t old_sz = pcm.size();
                        const size_t add = static_cast<size_t>(out_n) * out_ch;
                        pcm.resize(old_sz + add);
                        uint8_t* dst[1] = {reinterpret_cast<uint8_t*>(pcm.data() + old_sz)};
                        const int conv = swr_convert(
                            swr, dst, out_n,
                            const_cast<const uint8_t**>(frm->data), frm->nb_samples);
                        pcm.resize(old_sz + static_cast<size_t>(std::max(0, conv)) * out_ch);
                    }
                    av_frame_unref(frm);
                }
            }
            av_packet_unref(pkt);
        }
    }
};

} // namespace

AudioPlayer::~AudioPlayer() {
    shutdown();
}

bool AudioPlayer::init_device(std::string* out_error) {
    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            if (out_error) {
                *out_error = std::string("SDL_InitSubSystem(AUDIO) failed: ") + SDL_GetError();
            }
            return false;
        }
    }

    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_F32;
    spec.channels = kOutChannels;
    spec.freq = kOutSampleRate;

    stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    if (!stream_) {
        if (out_error) {
            *out_error = std::string("SDL_OpenAudioDeviceStream failed: ") + SDL_GetError();
        }
        return false;
    }

    std::println("[audio] SDL3 multi-track mixer initialized: {} (48 kHz stereo float32)",
                 SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "unknown");

    stop_worker_.store(false);
    worker_ = std::thread(&AudioPlayer::mix_loop, this);
    return true;
}

void AudioPlayer::shutdown() {
    stop_worker_.store(true);
    playing_.store(false);
    if (worker_.joinable()) {
        worker_.join();
    }
    if (stream_) {
        SDL_DestroyAudioStream(stream_);
        stream_ = nullptr;
    }
}

void AudioPlayer::update_feeds(const std::vector<ActiveAudioFeed>& feeds, bool force_seek) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        desired_feeds_ = feeds;
        feeds_dirty_ = true;
        if (force_seek) {
            pending_seek_ = true;
        }
    }
    if (force_seek && stream_) {
        SDL_ClearAudioStream(stream_);
    }
}

void AudioPlayer::clear_feeds() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        desired_feeds_.clear();
        feeds_dirty_ = true;
    }
    if (stream_) {
        SDL_ClearAudioStream(stream_);
    }
}

void AudioPlayer::play() {
    playing_.store(true);
    if (stream_) {
        SDL_ResumeAudioStreamDevice(stream_);
    }
}

void AudioPlayer::pause() {
    playing_.store(false);
    if (stream_) {
        SDL_PauseAudioStreamDevice(stream_);
    }
}

void AudioPlayer::set_volume(float vol) noexcept {
    volume_.store(std::clamp(vol, 0.0f, 2.0f));
}

void AudioPlayer::mix_loop() {
    std::unordered_map<uint64_t, std::unique_ptr<MixerSlot>> slots;
    std::vector<float> mix_buf(static_cast<size_t>(kChunkFrames) * kOutChannels, 0.0f);

    while (!stop_worker_.load()) {
        bool do_seek = false;
        std::vector<ActiveAudioFeed> feeds;
        bool dirty = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (feeds_dirty_ || pending_seek_) {
                feeds = desired_feeds_;
                do_seek = pending_seek_;
                pending_seek_ = false;
                feeds_dirty_ = false;
                dirty = true;
            }
        }

        if (dirty) {
            // Remove slots for tracks no longer active (muted / deleted / outside clip)
            std::unordered_map<uint64_t, bool> keep;
            for (const auto& f : feeds) keep[f.track_id] = true;
            for (auto it = slots.begin(); it != slots.end();) {
                if (!keep.contains(it->first)) {
                    it = slots.erase(it);
                } else {
                    ++it;
                }
            }

            // Open, update gain, or seek active slots.
            // Only flush the shared SDL output stream on an actual playhead seek (`do_seek`)
            // — never when one track crosses a cut or re-opens after a gap/[OFF] clip,
            // otherwise it wipes buffered audio and desyncs unrelated tracks!
            const bool needs_flush = do_seek;
            for (const auto& f : feeds) {
                auto it = slots.find(f.track_id);
                if (it == slots.end() ||
                    it->second->path != f.path ||
                    it->second->stream_index != f.stream_index) {
                    auto slot = std::make_unique<MixerSlot>();
                    slot->track_id = f.track_id;
                    slot->clip_id = f.clip_id;
                    slot->gain = f.gain;
                    slot->speed = std::max(0.05f, f.speed);
                    if (slot->open(f.path, f.stream_index, f.source_time, kOutSampleRate, kOutChannels)) {
                        slots[f.track_id] = std::move(slot);
                    }
                } else {
                    it->second->gain = f.gain;
                    it->second->speed = std::max(0.05f, f.speed);
                    const bool clip_changed = (it->second->clip_id != f.clip_id);
                    if (do_seek || clip_changed) {
                        it->second->clip_id = f.clip_id;
                        it->second->seek(f.source_time);
                    }
                }
            }
            if (needs_flush && stream_) {
                SDL_ClearAudioStream(stream_);
            }
        }

        if (!playing_.load() || !stream_ || slots.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(6));
            continue;
        }

        // Keep ~150 ms buffered ahead
        const int queued = SDL_GetAudioStreamQueued(stream_);
        constexpr int kTargetQueuedBytes = kOutSampleRate * kOutChannels * sizeof(float) / 6;
        if (queued > kTargetQueuedBytes) {
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            continue;
        }

        std::fill(mix_buf.begin(), mix_buf.end(), 0.0f);
        const size_t chunk_floats = mix_buf.size();
        const float master = volume_.load();

        for (auto& [id, slot] : slots) {
            const float g = slot->gain * master;
            const double sp = std::max(0.05, static_cast<double>(slot->speed));
            if (std::abs(sp - 1.0) <= 1e-3) {
                slot->ensure_samples(chunk_floats, kOutSampleRate, kOutChannels);
                const size_t avail = slot->pcm.size() - slot->pcm_read_pos;
                const size_t n = std::min(chunk_floats, avail);
                for (size_t i = 0; i < n; ++i) {
                    mix_buf[i] += slot->pcm[slot->pcm_read_pos + i] * g;
                }
                slot->pcm_read_pos += n;
                slot->src_pos_frac = 0.0;
            } else {
                const size_t out_frames = chunk_floats / static_cast<size_t>(kOutChannels);
                const size_t needed_in_frames = static_cast<size_t>(std::ceil(static_cast<double>(out_frames) * sp)) + 4;
                slot->ensure_samples(needed_in_frames * static_cast<size_t>(kOutChannels), kOutSampleRate, kOutChannels);
                const size_t avail_frames = (slot->pcm.size() - slot->pcm_read_pos) / static_cast<size_t>(kOutChannels);
                if (avail_frames < 2) continue;

                double fpos = slot->src_pos_frac;
                for (size_t fi = 0; fi < out_frames; ++fi) {
                    const size_t i0 = static_cast<size_t>(fpos);
                    if (i0 + 1 >= avail_frames) {
                        fpos = static_cast<double>(avail_frames > 0 ? avail_frames - 1 : 0);
                        break;
                    }
                    const float frac = static_cast<float>(fpos - static_cast<double>(i0));
                    const size_t b0 = slot->pcm_read_pos + i0 * static_cast<size_t>(kOutChannels);
                    const size_t b1 = b0 + static_cast<size_t>(kOutChannels);
                    const size_t out_b = fi * static_cast<size_t>(kOutChannels);
                    for (int ch = 0; ch < kOutChannels; ++ch) {
                        const float s0 = slot->pcm[b0 + static_cast<size_t>(ch)];
                        const float s1 = slot->pcm[b1 + static_cast<size_t>(ch)];
                        mix_buf[out_b + static_cast<size_t>(ch)] += (s0 + (s1 - s0) * frac) * g;
                    }
                    fpos += sp;
                }
                const size_t consumed_frames = std::min(avail_frames, static_cast<size_t>(fpos));
                slot->pcm_read_pos += consumed_frames * static_cast<size_t>(kOutChannels);
                slot->src_pos_frac = fpos - static_cast<double>(consumed_frames);
            }
        }

        for (float& s : mix_buf) {
            s = std::clamp(s, -1.0f, 1.0f);
        }

        SDL_PutAudioStreamData(stream_, mix_buf.data(), static_cast<int>(chunk_floats * sizeof(float)));
    }

    slots.clear();
}

std::vector<AudioStreamInfo> AudioPlayer::probe_audio_streams(const std::string& path) {
    std::vector<AudioStreamInfo> result;
    if (path.empty()) {
        return result;
    }

    AVFormatContext* fmt_ctx = nullptr;
    if (avformat_open_input(&fmt_ctx, path.c_str(), nullptr, nullptr) < 0) {
        return result;
    }
    if (avformat_find_stream_info(fmt_ctx, nullptr) < 0) {
        avformat_close_input(&fmt_ctx);
        return result;
    }

    int track_num = 1;
    for (unsigned i = 0; i < fmt_ctx->nb_streams; ++i) {
        const AVStream* st = fmt_ctx->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
            continue;
        }
        AudioStreamInfo info{};
        info.stream_index = static_cast<int>(i);
        info.sample_rate = st->codecpar->sample_rate;
        info.channels = st->codecpar->ch_layout.nb_channels;
        if (const AVDictionaryEntry* tag = av_dict_get(st->metadata, "title", nullptr, 0)) {
            info.title = tag->value;
        } else {
            info.title = "Track " + std::to_string(track_num);
        }
        result.push_back(std::move(info));
        ++track_num;
    }

    avformat_close_input(&fmt_ctx);
    return result;
}

std::vector<float> AudioPlayer::extract_waveform_peaks(const std::string& path,
                                                       size_t num_bins,
                                                       int stream_index) {
    std::vector<float> peaks;
    if (num_bins == 0 || path.empty()) {
        return peaks;
    }

    // Persistent disk cache keyed by {path, file_size, mtime_ns, stream_index, num_bins}
    // so hours of footage never re-decode waveforms on re-open or re-import.
    std::filesystem::path cache_file;
    uint64_t src_size = 0;
    int64_t src_mtime_ns = 0;
    struct WaveformCacheHeader {
        uint32_t magic = 0x57464B31u; // "WFK1"
        uint32_t num_bins = 0;
        int32_t stream_index = -1;
        int32_t pad = 0;
        uint64_t file_size = 0;
        int64_t mtime_ns = 0;
    };
    {
        std::error_code ec;
        if (std::filesystem::exists(path, ec)) {
            src_size = std::filesystem::file_size(path, ec);
            const auto mt = std::filesystem::last_write_time(path, ec);
            src_mtime_ns = static_cast<int64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(mt.time_since_epoch()).count());

            std::filesystem::path cache_dir;
            if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
                cache_dir = std::filesystem::path(xdg) / "splice" / "waveforms";
            } else if (const char* home = std::getenv("HOME"); home && *home) {
                cache_dir = std::filesystem::path(home) / ".cache" / "splice" / "waveforms";
            } else {
                cache_dir = std::filesystem::path("/tmp/splice_cache/waveforms");
            }
            std::filesystem::create_directories(cache_dir, ec);

            uint64_t h = 1469598103934665603ULL;
            for (unsigned char c : path) {
                h ^= c;
                h *= 1099511628211ULL;
            }
            char fname[80]{};
            std::snprintf(fname, sizeof(fname), "%016llx_%d_%zu.wfk",
                          static_cast<unsigned long long>(h), stream_index, num_bins);
            cache_file = cache_dir / fname;

            std::ifstream in(cache_file, std::ios::binary);
            if (in.is_open()) {
                WaveformCacheHeader hdr{};
                if (in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr)) &&
                    hdr.magic == 0x57464B32u &&
                    hdr.num_bins == static_cast<uint32_t>(num_bins) &&
                    hdr.stream_index == stream_index &&
                    hdr.file_size == src_size &&
                    hdr.mtime_ns == src_mtime_ns) {
                    peaks.resize(num_bins);
                    if (in.read(reinterpret_cast<char*>(peaks.data()),
                                static_cast<std::streamsize>(num_bins * sizeof(float)))) {
                        return peaks;
                    }
                    peaks.clear();
                }
            }
        }
    }

    AVFormatContext* fmt_ctx = nullptr;
    if (avformat_open_input(&fmt_ctx, path.c_str(), nullptr, nullptr) < 0) {
        return peaks;
    }
    if (avformat_find_stream_info(fmt_ctx, nullptr) < 0) {
        avformat_close_input(&fmt_ctx);
        return peaks;
    }

    int audio_idx = -1;
    if (stream_index >= 0 &&
        static_cast<unsigned>(stream_index) < fmt_ctx->nb_streams &&
        fmt_ctx->streams[stream_index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
        audio_idx = stream_index;
    } else {
        audio_idx = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    }
    if (audio_idx < 0) {
        avformat_close_input(&fmt_ctx);
        return peaks;
    }

    const AVStream* st = fmt_ctx->streams[audio_idx];
    const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) {
        avformat_close_input(&fmt_ctx);
        return peaks;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(dec);
    if (!ctx || avcodec_parameters_to_context(ctx, st->codecpar) < 0 ||
        avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt_ctx);
        return peaks;
    }

    AVChannelLayout mono_layout{};
    av_channel_layout_default(&mono_layout, 1);
    SwrContext* swr = nullptr;
    if (swr_alloc_set_opts2(&swr,
                            &mono_layout, AV_SAMPLE_FMT_FLT, 8000,
                            &ctx->ch_layout, ctx->sample_fmt, ctx->sample_rate,
                            0, nullptr) < 0 ||
        swr_init(swr) < 0) {
        swr_free(&swr);
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt_ctx);
        return peaks;
    }

    const double dur = (fmt_ctx->duration != AV_NOPTS_VALUE && fmt_ctx->duration > 0)
                           ? static_cast<double>(fmt_ctx->duration) / AV_TIME_BASE
                           : 1.0;
    const double tb = av_q2d(st->time_base);
    const double inv_dur_bins = static_cast<double>(num_bins) / dur;
    constexpr double kScanRate = 8000.0;

    peaks.assign(num_bins, 0.0f);
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    std::vector<float> mono_buf;
    double fallback_pts_sec = 0.0;
    float global_max = 1e-4f;

    auto accumulate_samples = [&](const float* samples, int count, double start_sec) {
        for (int i = 0; i < count; ++i) {
            const double t_sec = start_sec + static_cast<double>(i) / kScanRate;
            if (t_sec < 0.0) continue;
            const double bin_f = t_sec * inv_dur_bins;
            if (bin_f >= static_cast<double>(num_bins)) continue;
            const size_t bin = static_cast<size_t>(bin_f);
            const float a = std::abs(samples[i]);
            if (a > peaks[bin]) peaks[bin] = a;
            if (a > global_max) global_max = a;
        }
        fallback_pts_sec = start_sec + static_cast<double>(count) / kScanRate;
    };

    auto drain_decoded_frames = [&]() {
        while (avcodec_receive_frame(ctx, frame) == 0) {
            const int64_t delay_samples = swr_get_delay(swr, static_cast<int64_t>(kScanRate));
            const int out_n = av_rescale_rnd(
                swr_get_delay(swr, ctx->sample_rate) + frame->nb_samples,
                static_cast<int64_t>(kScanRate), ctx->sample_rate, AV_ROUND_UP);
            if (out_n > 0) {
                mono_buf.resize(static_cast<size_t>(out_n));
                uint8_t* dst[1] = {reinterpret_cast<uint8_t*>(mono_buf.data())};
                const int conv = swr_convert(
                    swr, dst, out_n,
                    const_cast<const uint8_t**>(frame->data), frame->nb_samples);
                if (conv > 0) {
                    const double start_sec =
                        (frame->best_effort_timestamp != AV_NOPTS_VALUE)
                            ? (static_cast<double>(frame->best_effort_timestamp) * tb -
                               static_cast<double>(delay_samples) / kScanRate)
                            : fallback_pts_sec;
                    accumulate_samples(mono_buf.data(), conv, start_sec);
                }
            }
            av_frame_unref(frame);
        }
    };

    while (av_read_frame(fmt_ctx, pkt) >= 0) {
        if (pkt->stream_index == audio_idx && avcodec_send_packet(ctx, pkt) >= 0) {
            drain_decoded_frames();
        }
        av_packet_unref(pkt);
    }

    // Flush decoder and resampler so tail samples are included
    if (avcodec_send_packet(ctx, nullptr) >= 0) {
        drain_decoded_frames();
    }
    for (;;) {
        const int out_n = static_cast<int>(swr_get_delay(swr, static_cast<int64_t>(kScanRate))) + 256;
        mono_buf.resize(static_cast<size_t>(out_n));
        uint8_t* dst[1] = {reinterpret_cast<uint8_t*>(mono_buf.data())};
        const int conv = swr_convert(swr, dst, out_n, nullptr, 0);
        if (conv <= 0) break;
        accumulate_samples(mono_buf.data(), conv, fallback_pts_sec);
    }

    for (float& p : peaks) {
        p = std::clamp(p / global_max, 0.02f, 1.0f);
    }

    if (!cache_file.empty() && peaks.size() == num_bins) {
        std::error_code ec;
        std::filesystem::path tmp_file = cache_file;
        tmp_file += ".tmp";
        std::ofstream out(tmp_file, std::ios::binary | std::ios::trunc);
        if (out.is_open()) {
            WaveformCacheHeader hdr{};
            hdr.magic = 0x57464B32u;
            hdr.num_bins = static_cast<uint32_t>(num_bins);
            hdr.stream_index = stream_index;
            hdr.file_size = src_size;
            hdr.mtime_ns = src_mtime_ns;
            out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
            out.write(reinterpret_cast<const char*>(peaks.data()),
                      static_cast<std::streamsize>(num_bins * sizeof(float)));
            out.close();
            if (out.good()) {
                std::filesystem::rename(tmp_file, cache_file, ec);
            } else {
                std::filesystem::remove(tmp_file, ec);
            }
        }
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    swr_free(&swr);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt_ctx);
    return peaks;
}

void AudioPlayer::remove_cached_waveforms_for_media(const std::string& media_path) {
    if (media_path.empty()) return;
    std::error_code ec;
    std::filesystem::path cache_dir;
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
        cache_dir = std::filesystem::path(xdg) / "splice" / "waveforms";
    } else if (const char* home = std::getenv("HOME"); home && *home) {
        cache_dir = std::filesystem::path(home) / ".cache" / "splice" / "waveforms";
    } else {
        cache_dir = std::filesystem::path("/tmp/splice_cache/waveforms");
    }
    if (!std::filesystem::exists(cache_dir, ec)) return;

    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : media_path) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char prefix[24]{};
    std::snprintf(prefix, sizeof(prefix), "%016llx_", static_cast<unsigned long long>(h));
    for (const auto& entry : std::filesystem::directory_iterator(cache_dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) == 0 && entry.path().extension() == ".wfk") {
            std::filesystem::remove(entry.path(), ec);
        }
    }
}

} // namespace splice::media
