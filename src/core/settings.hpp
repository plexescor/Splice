#pragma once

#include <string>

namespace splice::core {

enum class RateControlMode {
    CBR = 0,
    VBR = 1,
    CQP = 2,
};

struct AppSettings {
    bool mix_all_audio_tracks = true;
    int export_codec_idx = 0;          // 0 = H.264, 1 = H.265 / HEVC
    bool export_prefer_vaapi = true;
    bool decode_on_main_thread = false; // default: false (dedicated background decode thread)
    RateControlMode export_rc_mode = RateControlMode::VBR;
    int export_target_bitrate_kbps = 8000;
    int export_max_bitrate_kbps = 12000;
    int export_cqp_level = 22;         // 1..51 (lower = higher quality)
    int export_audio_bitrate_kbps = 192;
    int export_keyframe_interval_sec = 2; // default 2s GOP
    int export_container_idx = 0;         // 0 = MP4, 1 = MKV, 2 = MOV (QuickTime)
    float master_volume = 1.0f;
    float ui_scale = 1.0f; // Global editor UI scale (0.75..2.0, default 1.0)
    bool show_tooltips = true; // Global hover tooltip toggle
    bool show_overlap_indicator = true; // Highlight overlapping clips & linked overlaps in red
    float timeline_scroll_speed = 48.0f; // Horizontal mouse-wheel scroll speed (px per notch)
    float touchpad_scroll_speed = 48.0f; // Touchpad scroll speed (px per unit)
    // Lazy LRU NV12 frame cache & export queue budget
    int cache_limit_mode = 0;        // 0 = Auto (% of system VRAM budget), 1 = Manual (GiB)
    float cache_vram_percent = 50.0f; // 10..100% (default 50%)
    float cache_manual_gib = 2.5f;   // 0.25 .. total detected VRAM GiB
    int export_queue_frames = 32;    // 4..256 queued NV12 frames for background export worker
    int win_x = -1;
    int win_y = -1;
    int win_w = 1440;
    int win_h = 860;
    bool win_maximized = false;
    bool win_fullscreen = false;
    // Persisted visibility of optional / dockable panels
    bool show_media_bin = false;
    bool show_effects = false;
    bool show_audio_panel = false;
    bool show_properties = true;
    bool show_graph_editor = false;
    bool show_shortcuts = false;
    bool show_settings = false;
    bool show_sysinfo = false;
    std::string export_dir;
    std::string project_dir;
};

bool load_settings(AppSettings& out, const std::string& path = "splice_settings.cfg");
bool save_settings(const AppSettings& settings, const std::string& path = "splice_settings.cfg");

} // namespace splice::core
