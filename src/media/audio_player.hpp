#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>

namespace splice::media {

struct AudioStreamInfo {
    int stream_index = -1;
    std::string title;
    int sample_rate = 0;
    int channels = 0;
};

struct ActiveAudioFeed {
    uint64_t track_id = 0;
    uint64_t clip_id = 0;
    std::string path;
    int stream_index = -1;
    double source_time = 0.0;
    float gain = 1.0f;
    float speed = 1.0f;
};

// Multi-track real-time audio mixer decoding ALL active unmuted timeline audio
// tracks simultaneously and playing the combined 48 kHz stereo float32 mix via
// SDL3 Audio (PipeWire / PulseAudio / ALSA).
class AudioPlayer {
public:
    AudioPlayer() = default;
    ~AudioPlayer();

    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    bool init_device(std::string* out_error = nullptr);
    void shutdown();

    // Replaces the active list of unmuted audio feeds for the current playhead time.
    // Set force_seek = true when the user scrubbed/jumped or started playback.
    void update_feeds(const std::vector<ActiveAudioFeed>& feeds, bool force_seek);
    void clear_feeds();

    void play();
    void pause();
    void set_volume(float vol) noexcept;

    [[nodiscard]] bool is_playing() const noexcept { return playing_.load(); }
    [[nodiscard]] float volume() const noexcept { return volume_.load(); }

    // Probes ALL audio streams inside a media container (e.g. multi-track OBS recordings).
    static std::vector<AudioStreamInfo> probe_audio_streams(const std::string& path);

    // Extracts normalized [0..1] peak waveform bins from a specific audio stream.
    static std::vector<float> extract_waveform_peaks(const std::string& path,
                                                     size_t num_bins = 256,
                                                     int stream_index = -1);

    // Deletes all persistent on-disk waveform cache files (.wfk) for `media_path`.
    static void remove_cached_waveforms_for_media(const std::string& media_path);

private:
    void mix_loop();

    SDL_AudioStream* stream_ = nullptr;
    std::mutex mutex_;
    std::vector<ActiveAudioFeed> desired_feeds_;
    bool pending_seek_ = false;
    bool feeds_dirty_ = false;
    std::thread worker_;

    std::atomic<bool> stop_worker_{false};
    std::atomic<bool> playing_{false};
    std::atomic<float> volume_{1.0f};

    static constexpr int kOutSampleRate = 48000;
    static constexpr int kOutChannels = 2;
    static constexpr int kChunkFrames = 1024;
};

} // namespace splice::media
