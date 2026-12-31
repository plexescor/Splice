#pragma once

#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/keyframe.hpp"

namespace splice::core {

[[nodiscard]] inline bool is_still_image_path(std::string_view path) noexcept {
    const auto dot = path.rfind('.');
    if (dot == std::string_view::npos) return false;
    std::string ext;
    ext.reserve(path.size() - dot);
    for (char ch : path.substr(dot)) {
        ext.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" ||
           ext == ".webp" || ext == ".bmp" || ext == ".tif" || ext == ".tiff";
}

using MediaId = uint64_t;
using FolderId = uint64_t;
using TimelineId = uint64_t;
using TrackId = uint64_t;
using ClipId = uint64_t;

struct MediaFolder {
    FolderId id = 0;
    std::string name = "New Folder";
    FolderId parent_id = 0; // 0 = root of Media Bin
    uint32_t color_rgba = 0xFF8C6B42u; // ImU32 ABGR default warm slate/amber
};

enum class TrackType {
    Video,
    Audio,
};

enum class BlendMode {
    Normal = 0,
    Add = 1,
    Multiply = 2,
    Screen = 3,
};

enum class RippleScope {
    CurrentTrack,
    AllSyncedTracks,
};

enum class EditInsertMode {
    Insert,
    Overwrite,
};

struct MediaItem {
    MediaId id = 0;
    std::string name;
    std::string path;
    double duration = 0.0;
    int width = 0;
    int height = 0;
    double fps = 0.0;
    bool has_video = false;
    bool has_audio = false;
    std::vector<float> audio_peaks; // default/first audio stream waveform bins
    int audio_stream_count = 0;
    // Per-stream waveform bins: (FFmpeg stream_index, normalized peaks [0..1])
    std::vector<std::pair<int, std::vector<float>>> audio_stream_peaks;
    FolderId folder_id = 0; // 0 = root of Media Bin

    [[nodiscard]] const std::vector<float>* peaks_for_stream(int stream_index) const noexcept {
        if (stream_index >= 0) {
            for (const auto& [idx, p] : audio_stream_peaks) {
                if (idx == stream_index && !p.empty()) return &p;
            }
        }
        return audio_peaks.empty() ? nullptr : &audio_peaks;
    }
};

struct EvaluatedClipEffects {
    float pos_x = 0.0f;
    float pos_y = 0.0f;
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    float rotation_deg = 0.0f;
    float brightness = 0.0f;
    float contrast = 1.0f;
    float saturation = 1.0f;
    float opacity = 1.0f;
    float blur_strength = 0.0f;
    float vignette_strength = 0.0f;
    float vignette_radius = 0.68f;
    float crop_left = 0.0f;
    float crop_right = 0.0f;
    float crop_top = 0.0f;
    float crop_bottom = 0.0f;
    float crop_feather = 0.0f;
    float speed = 1.0f;
    float chroma_similarity = 0.40f;
    float chroma_smoothness = 0.10f;
    float chroma_spill = 0.50f;
};

struct ClipEffects {
    KeyframeTrack<float> pos_x{0.0f};
    KeyframeTrack<float> pos_y{0.0f};
    KeyframeTrack<float> scale_x{1.0f};
    KeyframeTrack<float> scale_y{1.0f};
    KeyframeTrack<float> rotation_deg{0.0f};
    KeyframeTrack<float> brightness{0.0f};
    KeyframeTrack<float> contrast{1.0f};
    KeyframeTrack<float> saturation{1.0f};
    KeyframeTrack<float> opacity{1.0f};
    KeyframeTrack<float> blur_strength{0.0f};
    KeyframeTrack<float> vignette_strength{0.0f};
    KeyframeTrack<float> vignette_radius{0.68f};
    KeyframeTrack<float> crop_left{0.0f};
    KeyframeTrack<float> crop_right{0.0f};
    KeyframeTrack<float> crop_top{0.0f};
    KeyframeTrack<float> crop_bottom{0.0f};
    KeyframeTrack<float> crop_feather{0.0f};
    KeyframeTrack<float> speed{1.0f};
    KeyframeTrack<float> chroma_similarity{0.40f};
    KeyframeTrack<float> chroma_smoothness{0.10f};
    KeyframeTrack<float> chroma_spill{0.50f};

    [[nodiscard]] EvaluatedClipEffects evaluate(double clip_local_time) const noexcept;
    void split_at(double clip_local_time, ClipEffects& out_right);
    [[nodiscard]] KeyframeTrack<float>* param_by_name(std::string_view name) noexcept;
    [[nodiscard]] const KeyframeTrack<float>* param_by_name(std::string_view name) const noexcept;
};

enum class ClipKind : uint8_t {
    Media = 0,
    Title = 1,
    LowerThird = 2,
    SolidColor = 3,
    AdjustmentLayer = 4,
    Compound = 5,
};

enum class TransitionKind : uint8_t {
    None = 0,
    CrossDissolve = 1,
    DipToBlack = 2,
    DipToWhite = 3,
};

struct TextClipProps {
    std::string text = "Title";
    std::string subtitle = "Subtitle";
    std::string font_name = "Noto Sans Bold (Bundled)";
    float font_size = 76.0f;
    float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float bg_color[4] = {0.06f, 0.08f, 0.12f, 0.80f};
    float accent_color[4] = {0.243f, 0.761f, 0.824f, 1.0f};
    bool bg_enabled = false;
};

struct Clip {
    ClipId id = 0;
    MediaId media_id = 0;
    TrackId track_id = 0;
    std::string label;

    // Non-destructive timeline placement & source trim
    double timeline_start = 0.0;
    double in_point = 0.0;
    double out_point = 0.0;

    // Optional link to paired audio/video clip for attach/detach
    std::optional<ClipId> linked_clip;

    ClipEffects effects;

    // For audio clips from multi-track containers (e.g. OBS recordings):
    // FFmpeg stream index inside the source media (-1 = default/best audio stream).
    int audio_stream_index = -1;

    // DaVinci-style clip fades (seconds from start / before end).
    double fade_in = 0.0;
    double fade_out = 0.0;

    // Clip kind (media vs generated title / lower third / solid color)
    ClipKind kind = ClipKind::Media;
    TextClipProps text_props;

    // Clip transitions (in / out) — default 1.5s per side (3.0s total across a cut)
    TransitionKind transition_in = TransitionKind::None;
    double transition_in_dur = 1.5;
    TransitionKind transition_out = TransitionKind::None;
    double transition_out_dur = 1.5;

    // Extra video effects applied per-clip
    float blur_strength = 0.0f;      // 0..1
    float vignette_strength = 0.0f;  // 0..1
    float vignette_radius = 0.68f;   // 0.2..1.0

    // Clip enable / retiming / crop
    bool enabled = true;             // D toggles; disabled clips are grayed out & skipped
    float speed = 1.0f;              // 0.0 = freeze frame, 0.1..8.0 = playback speed multiplier
    bool reversed = false;           // true = plays backward from out_point to in_point
    float crop_left = 0.0f;          // 0.0..0.49
    float crop_right = 0.0f;         // 0.0..0.49
    float crop_top = 0.0f;           // 0.0..0.49
    float crop_bottom = 0.0f;        // 0.0..0.49
    float crop_feather = 0.0f;       // 0.0..0.2

    // Chroma Key (green screen / custom color removal)
    bool chroma_enabled = false;
    float chroma_color[3] = {0.0f, 1.0f, 0.0f}; // default pure green
    float chroma_similarity = 0.40f; // 0.0..1.0
    float chroma_smoothness = 0.10f; // 0.0..0.5
    float chroma_spill = 0.50f;      // 0.0..1.0

    // Per-clip audio gain multiplier (0.0..2.0, multiplied with Track::volume)
    float volume = 1.0f;

    // Optional nested timeline reference for Compound clips (ClipKind::Compound)
    std::optional<TimelineId> compound_timeline_id;

    [[nodiscard]] bool is_compound() const noexcept {
        return kind == ClipKind::Compound && compound_timeline_id.has_value();
    }
    [[nodiscard]] bool is_generator() const noexcept {
        return kind != ClipKind::Media && kind != ClipKind::Compound;
    }
    [[nodiscard]] bool is_adjustment_layer() const noexcept { return kind == ClipKind::AdjustmentLayer; }

    [[nodiscard]] double duration() const noexcept { return out_point - in_point; }
    [[nodiscard]] double timeline_end() const noexcept { return timeline_start + duration(); }
    [[nodiscard]] bool contains_time(double t) const noexcept {
        return t >= timeline_start && t < timeline_end();
    }
    [[nodiscard]] double source_time_at(double local_t) const noexcept {
        const double dur = duration();
        if (dur <= 1e-6) return in_point;
        const double clamped = (local_t < 0.0) ? 0.0 : (local_t > dur ? dur : local_t);
        const double eff_speed = reversed ? -static_cast<double>(speed) : static_cast<double>(speed);
        if (eff_speed > -1e-4 && eff_speed < 1e-4) {
            return in_point; // freeze frame
        }
        if (eff_speed < 0.0) {
            return in_point + (dur - clamped) * (-eff_speed);
        }
        return in_point + clamped * eff_speed;
    }
    void set_speed_and_rescale(float new_speed) noexcept {
        const float old_abs = (speed < 0.0f) ? -speed : speed;
        const float new_abs = (new_speed < 0.0f) ? -new_speed : new_speed;
        const double old_dur = duration();
        if (old_abs > 1e-4f && new_abs > 1e-4f && old_dur > 1e-4) {
            const double new_dur = old_dur * (static_cast<double>(old_abs) / static_cast<double>(new_abs));
            out_point = in_point + (new_dur < 0.10 ? 0.10 : new_dur);
        }
        speed = new_speed;
    }
    [[nodiscard]] float fade_multiplier(double local_t) const noexcept {
        const double dur = duration();
        if (dur <= 1e-6) return 1.0f;
        float m = 1.0f;
        if (fade_in > 1e-6 && local_t < fade_in) {
            m = static_cast<float>(local_t / fade_in);
            if (m < 0.0f) m = 0.0f;
        }
        const double rem = dur - local_t;
        if (fade_out > 1e-6 && rem < fade_out) {
            float mo = static_cast<float>(rem / fade_out);
            if (mo < 0.0f) mo = 0.0f;
            if (mo < m) m = mo;
        }
        return m;
    }
};

struct Track {
    TrackId id = 0;
    std::string name;
    TrackType type = TrackType::Video;
    bool muted = false;
    bool locked = false;
    bool sync_locked = true;
    BlendMode blend_mode = BlendMode::Normal;
    float opacity = 1.0f;
    float volume = 1.0f; // audio track gain multiplier (0.0..2.0)
    bool solo = false;   // when any audio track is soloed, only soloed audio tracks play/export
    std::vector<Clip> clips;

    void sort_clips();
};

struct ClipLocation {
    Track* track = nullptr;
    Clip* clip = nullptr;
    size_t track_index = 0;
    size_t clip_index = 0;
};

struct TimelineMarker {
    uint64_t id = 0;
    double time = 0.0;
    std::string label;
    uint32_t color_rgba = 0xFF3B3BFF; // ImU32 ABGR (default red: R=255, G=59, B=59, A=255)
};

struct TimelineSequence {
    TimelineId id = 0;
    std::string name = "Timeline";
    FolderId folder_id = 0; // 0 = root of Media Bin
    std::vector<Track> tracks;
    std::vector<TimelineMarker> markers;

    // Per-sequence view state (saved when switching tabs)
    double saved_playhead = 0.0;
    float saved_zoom_pps = 60.0f;
    float saved_scroll_x = 0.0f;
    float saved_video_scroll_y = 0.0f;
    float saved_audio_scroll_y = 0.0f;
    float saved_video_pane_frac = 0.50f;

    [[nodiscard]] double duration() const noexcept {
        double max_end = 0.0;
        for (const auto& t : tracks) {
            for (const auto& c : t.clips) {
                if (c.timeline_end() > max_end) max_end = c.timeline_end();
            }
        }
        return max_end;
    }
};

struct Project {
    std::string name = "Untitled";
    double fps = 60.0;
    int width = 1920;
    int height = 1200;

    std::vector<MediaItem> media_bin;
    std::vector<MediaFolder> media_folders;
    std::vector<Track> tracks;
    std::vector<TimelineMarker> markers;

    // All timelines (main timeline + compound clip timelines).
    // `tracks` and `markers` always hold the currently active timeline (`active_timeline_id`).
    std::vector<TimelineSequence> sequences;
    TimelineId main_timeline_id = 0;
    TimelineId active_timeline_id = 0;

    // Saved per-project timeline view state
    double saved_playhead = 0.0;
    float saved_zoom_pps = 60.0f;
    float saved_scroll_x = 0.0f;
    float saved_video_scroll_y = 0.0f;
    float saved_audio_scroll_y = 0.0f;
    float saved_video_pane_frac = 0.50f;

    uint64_t next_id_counter = 1;
    uint64_t next_id() noexcept { return next_id_counter++; }

    MediaId add_media(MediaItem item);
    FolderId add_folder(std::string name, FolderId parent_id = 0, uint32_t color_rgba = 0xFF8C6B42u);
    [[nodiscard]] MediaFolder* find_folder(FolderId id) noexcept;
    [[nodiscard]] const MediaFolder* find_folder(FolderId id) const noexcept;
    void ensure_main_timeline();
    void sync_active_to_sequence();
    bool switch_active_timeline(TimelineId id);
    TimelineId add_sequence(std::string name, FolderId folder_id = 0);
    [[nodiscard]] TimelineSequence* find_sequence(TimelineId id) noexcept;
    [[nodiscard]] const TimelineSequence* find_sequence(TimelineId id) const noexcept;
    [[nodiscard]] double sequence_duration(TimelineId id) const noexcept;
    [[nodiscard]] bool sequence_references(TimelineId root_id, TimelineId target_id) const noexcept;
    TrackId add_track(std::string name, TrackType type);
    void renumber_default_tracks();

    [[nodiscard]] const MediaItem* find_media(MediaId id) const noexcept;
    [[nodiscard]] Track* find_track(TrackId id) noexcept;
    [[nodiscard]] const Track* find_track(TrackId id) const noexcept;
    [[nodiscard]] ClipLocation find_clip(ClipId id) noexcept;
    [[nodiscard]] double duration() const noexcept;
};

} // namespace splice::core
