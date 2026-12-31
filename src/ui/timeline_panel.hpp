#pragma once

#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "core/commands.hpp"
#include "core/timeline.hpp"
#include "gfx/thumbnail_cache.hpp"
#include "ui/keybindings.hpp"

namespace splice::ui {

struct ClipSlideAnim {
    double start_offset_sec = 0.0; // initial (old_start - new_start) in seconds
    double start_time = -1.0;      // lazily stamped on first rendered frame (< 0 = pending)
    double duration = 0.24;        // seconds
};

struct TimelineViewState {
    double playhead = 0.0;
    float pixels_per_second = 60.0f;
    float scroll_x = 0.0f;
    float video_scroll_y = 0.0f;   // 0 = V1 sits right above divider; >0 scrolls up to V2/V3...
    float audio_scroll_y = 0.0f;   // 0 = A1 sits right below divider; >0 scrolls down to A2/A3...
    float video_pane_frac = 0.50f; // resizable divider ratio between Video (top) and Audio (bottom)
    std::optional<core::ClipId> selected_clip;
    std::optional<core::ClipId> second_selected_clip;
    std::unordered_set<core::ClipId> selected_clips;

    struct SelectedTransition {
        core::ClipId clip_id = 0;
        bool is_in = false;
        bool operator==(const SelectedTransition& o) const noexcept {
            return clip_id == o.clip_id && is_in == o.is_in;
        }
    };
    std::vector<SelectedTransition> selected_transitions;

    [[nodiscard]] bool is_transition_selected(core::ClipId cid, bool is_in) const noexcept {
        for (const auto& t : selected_transitions) {
            if (t.clip_id == cid && t.is_in == is_in) return true;
        }
        return false;
    }
    void toggle_transition_selected(core::ClipId cid, bool is_in) {
        for (auto it = selected_transitions.begin(); it != selected_transitions.end(); ++it) {
            if (it->clip_id == cid && it->is_in == is_in) {
                selected_transitions.erase(it);
                return;
            }
        }
        selected_transitions.push_back({cid, is_in});
    }

    void clear_selection() noexcept {
        selected_clip.reset();
        second_selected_clip.reset();
        selected_clips.clear();
        selected_transitions.clear();
    }
    core::RippleScope ripple_scope = core::RippleScope::AllSyncedTracks;
    core::EditInsertMode insert_mode = core::EditInsertMode::Overwrite;
    bool playing = false;
    float playback_speed = 1.0f; // J/K/L shuttle speed (0.1x..16x)
    bool playhead_scrubbed = false;
    std::optional<double> last_edit_time; // last split / delete / Q / E timestamp for ` jump shortcut
    bool scroll_to_playhead = false;      // one-shot horizontal scroll centering on playhead
    std::optional<core::TimelineId> request_open_timeline_id; // set by Enter on a compound clip
    bool request_close_active_tab = false;                    // set by Ctrl+W
    std::vector<core::TimelineId> open_tab_ids;               // open timeline tabs (named from Project::sequences)
    core::TimelineId active_tab_id = 0;                       // currently active tab ID
    std::optional<core::TimelineId> request_switch_tab_id;    // set when user clicks a tab
    std::optional<core::TimelineId> request_close_tab_id;     // set when user clicks a tab's 'x'
    std::optional<core::TimelineId> focus_tab_id;             // one-shot ImGui::SetNextWindowFocus() target
    bool snap_enabled = true;
    bool audio_skim_enabled = false;
    bool show_overlap_indicator = true; // Highlight overlapping clips & linked overlaps in red
    float scroll_speed = 48.0f;          // Horizontal wheel scroll speed (px per notch)
    float touchpad_scroll_speed = 48.0f; // Touchpad scroll speed (px per unit)
    bool wheel_is_touchpad = false;      // Current scroll gesture originated from a touchpad
    // Pure visual horizontal offset animation for ripple delete / Q / E / undo / redo.
    std::unordered_map<core::ClipId, ClipSlideAnim> clip_visual_offsets;
};

// Draws the Timeline panel using ImDrawList for ruler, tracks, clips,
// audio waveform overlays, link indicators, drag-to-move, editing toolbar,
// and draggable playhead. All mutations route exclusively through CommandStack.
void draw_timeline_panel(core::Project& project,
                         core::CommandStack& commands,
                         TimelineViewState& state,
                         const KeybindingManager* keybinds = nullptr,
                         gfx::ThumbnailCache* thumbs = nullptr);

// Editing action helpers (called by toolbar buttons AND keyboard shortcuts).
bool action_split(core::Project& project, core::CommandStack& commands, TimelineViewState& state);
bool action_delete(core::Project& project, core::CommandStack& commands, TimelineViewState& state, bool ripple);
bool action_close_all_gaps(core::Project& project, core::CommandStack& commands, TimelineViewState& state);
bool action_create_compound_clip(core::Project& project, core::CommandStack& commands, TimelineViewState& state, core::FolderId folder_id = 0);
bool action_unpack_compound_clips(core::Project& project, core::CommandStack& commands, TimelineViewState& state);
bool action_ripple_trim_left(core::Project& project, core::CommandStack& commands, TimelineViewState& state);
bool action_ripple_trim_right(core::Project& project, core::CommandStack& commands, TimelineViewState& state);
bool action_toggle_link(core::Project& project, core::CommandStack& commands, TimelineViewState& state);
bool action_toggle_disable(core::Project& project, core::CommandStack& commands, TimelineViewState& state);
bool action_copy_clips(const core::Project& project, const TimelineViewState& state);
bool action_cut_clips(core::Project& project, core::CommandStack& commands, TimelineViewState& state);
bool action_paste_clips(core::Project& project, core::CommandStack& commands, TimelineViewState& state);
bool action_paste_attributes(core::Project& project, core::CommandStack& commands, TimelineViewState& state);
bool action_duplicate_clips(core::Project& project, core::CommandStack& commands, TimelineViewState& state);
bool action_select_all(const core::Project& project, TimelineViewState& state);
bool action_insert_from_media(core::Project& project, core::CommandStack& commands,
                              TimelineViewState& state, core::MediaId media_id);

// Dispatches timeline editing/navigation shortcuts through KeybindingManager.
void handle_timeline_shortcuts(core::Project& project,
                               core::CommandStack& commands,
                               TimelineViewState& state,
                               const KeybindingManager& keybinds);

} // namespace splice::ui
