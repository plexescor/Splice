#pragma once

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <imgui.h>

#include "ui/timeline_panel.hpp"

namespace splice::ui::detail {

// Shared marker color state & palette (default Red + 20 common colors)
extern ImU32 g_default_marker_color;
constexpr ImU32 kMarkerPalette[20] = {
    IM_COL32(255,  59,  59, 255), // Red (default)
    IM_COL32(255, 107,  74, 255), // Coral
    IM_COL32(255, 149,   0, 255), // Orange
    IM_COL32(255, 196,   0, 255), // Amber
    IM_COL32(255, 235,  59, 255), // Yellow
    IM_COL32(162, 224,  48, 255), // Lime
    IM_COL32( 52, 199,  89, 255), // Green
    IM_COL32( 16, 185, 129, 255), // Emerald
    IM_COL32( 20, 184, 166, 255), // Teal
    IM_COL32( 56, 189, 248, 255), // Cyan
    IM_COL32( 96, 165, 250, 255), // Sky
    IM_COL32( 59, 130, 246, 255), // Blue
    IM_COL32( 99, 102, 241, 255), // Indigo
    IM_COL32(139,  92, 246, 255), // Violet
    IM_COL32(168,  85, 247, 255), // Purple
    IM_COL32(217,  70, 239, 255), // Magenta
    IM_COL32(236,  72, 153, 255), // Pink
    IM_COL32(244,  63,  94, 255), // Rose
    IM_COL32(245, 247, 250, 255), // White
    IM_COL32(148, 163, 184, 255), // Gray
};

constexpr float kHeaderWidth = 172.0f;
constexpr float kRulerHeight = 28.0f;
constexpr float kTrackHeight = 58.0f;
constexpr float kTrackGap = 4.0f;

std::string format_timecode(double seconds);
double pick_ruler_step(float pps) noexcept;

void draw_audio_waveform(ImDrawList* dl,
                         const ImVec2& clip_min,
                         const ImVec2& clip_max,
                         const core::Clip& clip,
                         const core::MediaItem* media,
                         float track_volume,
                         ImU32 wave_col);

struct ClipAnimSnap {
    double timeline_start = 0.0;
    double in_point = 0.0;
};

std::unordered_map<core::ClipId, ClipAnimSnap> snapshot_clip_starts(const core::Project& project);
void record_clip_slide_animation(const core::Project& project,
                                 const std::unordered_map<core::ClipId, ClipAnimSnap>& before,
                                 TimelineViewState& state);

std::unordered_set<core::ClipId> collect_linked_group(const core::Project& project,
                                                      core::ClipId seed);

struct ClipboardClip {
    core::Clip clip;
    core::TrackId orig_track_id = 0;
    core::TrackType track_type = core::TrackType::Video;
    double rel_offset = 0.0;
};

extern std::vector<ClipboardClip> g_clip_clipboard;

std::unordered_set<core::ClipId> collect_selected_and_linked(const core::Project& project,
                                                             const TimelineViewState& state);

} // namespace splice::ui::detail
