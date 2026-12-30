#include "ui/timeline_panel.hpp"
#include "ui/effects_panel.hpp"
#include "ui/precision_widgets.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <imgui.h>

namespace splice::ui {

namespace {

// Default marker color (Red) + 20 most common marker colors
ImU32 g_default_marker_color = IM_COL32(255, 59, 59, 255);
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

std::string format_timecode(double seconds) {
    if (seconds < 0.0) seconds = 0.0;
    const int total_ms = static_cast<int>(std::llround(seconds * 1000.0));
    const int mins = total_ms / 60000;
    const int secs = (total_ms / 1000) % 60;
    const int ms = total_ms % 1000;
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%02d:%02d.%03d", mins, secs, ms);
    return std::string(buf);
}

double pick_ruler_step(float pps) noexcept {
    constexpr double kSteps[] = {0.1, 0.25, 0.5, 1.0, 2.0, 5.0, 10.0, 15.0, 30.0, 60.0};
    for (double s : kSteps) {
        if (s * pps >= 72.0f) {
            return s;
        }
    }
    return 60.0;
}

void draw_audio_waveform(ImDrawList* dl,
                         const ImVec2& clip_min,
                         const ImVec2& clip_max,
                         const core::Clip& clip,
                         const core::MediaItem* media,
                         float track_volume,
                         ImU32 wave_col) {
    const float w = clip_max.x - clip_min.x;
    const float h = clip_max.y - clip_min.y;
    if (w < 6.0f || h < 12.0f) {
        return;
    }

    const float mid_y = (clip_min.y + clip_max.y) * 0.5f + 5.0f;
    const float max_amp = (h * 0.38f);
    const int num_cols = std::max(1, static_cast<int>(w));
    const double clip_dur = std::max(1e-4, clip.duration());

    const auto* peaks = (media && media->duration > 0.0)
                            ? media->peaks_for_stream(clip.audio_stream_index)
                            : nullptr;
    const size_t n_peaks = peaks ? peaks->size() : 0;

    dl->PushClipRect(clip_min, clip_max, true);
    // Faint zero-crossing center line
    const ImU32 center_col = (wave_col & 0x00FFFFFFu) | 0x55000000u;
    dl->AddLine(ImVec2(clip_min.x, mid_y), ImVec2(clip_max.x, mid_y), center_col, 1.0f);

    if (n_peaks > 0) {
        // Draw a continuous, filled min/max peak envelope (1px columns, zero gaps)
        // taking the TRUE max across every bin spanning each pixel column so sharp
        // transients never disappear when zoomed out!
        for (int i = 0; i < num_cols; ++i) {
            const double u0 = static_cast<double>(i) / static_cast<double>(num_cols);
            const double u1 = static_cast<double>(i + 1) / static_cast<double>(num_cols);
            const double st0 = clip.source_time_at(u0 * clip_dur);
            const double st1 = clip.source_time_at(u1 * clip_dur);
            const double t_lo = std::min(st0, st1);
            const double t_hi = std::max(st0, st1);

            const double norm0 = std::clamp(t_lo / media->duration, 0.0, 1.0);
            const double norm1 = std::clamp(t_hi / media->duration, 0.0, 1.0);
            size_t idx0 = std::min(n_peaks - 1, static_cast<size_t>(norm0 * static_cast<double>(n_peaks)));
            size_t idx1 = std::min(n_peaks - 1, static_cast<size_t>(norm1 * static_cast<double>(n_peaks)));
            if (idx1 < idx0) std::swap(idx0, idx1);

            float peak = 0.0f;
            for (size_t k = idx0; k <= idx1; ++k) {
                if ((*peaks)[k] > peak) peak = (*peaks)[k];
            }
            const float amp = std::clamp(peak * track_volume, 0.0f, 1.35f);
            const float half_h = std::min(h * 0.44f, amp * max_amp);
            if (half_h < 0.75f) continue;

            const float x = clip_min.x + static_cast<float>(i) + 0.5f;
            dl->AddLine(ImVec2(x, mid_y - half_h), ImVec2(x, mid_y + half_h), wave_col, 1.0f);
        }
    } else {
        // Fallback placeholder when no audio peaks were extracted
        for (int i = 0; i < num_cols; ++i) {
            const double u = (static_cast<double>(i) + 0.5) / static_cast<double>(num_cols);
            const double src_t = clip.source_time_at(u * clip_dur);
            const float amp = std::clamp(
                (0.15f + 0.35f * std::abs(std::sin(static_cast<float>(src_t) * 7.3f) *
                                          std::cos(static_cast<float>(src_t) * 2.1f))) * track_volume,
                0.02f, 1.0f);
            const float half_h = std::min(h * 0.44f, amp * max_amp);
            const float x = clip_min.x + static_cast<float>(i) + 0.5f;
            dl->AddLine(ImVec2(x, mid_y - half_h), ImVec2(x, mid_y + half_h), wave_col, 1.0f);
        }
    }
    dl->PopClipRect();
}

struct ClipAnimSnap {
    double timeline_start = 0.0;
    double in_point = 0.0;
};

std::unordered_map<core::ClipId, ClipAnimSnap> snapshot_clip_starts(const core::Project& project) {
    std::unordered_map<core::ClipId, ClipAnimSnap> map;
    for (const auto& t : project.tracks) {
        for (const auto& c : t.clips) {
            map.emplace(c.id, ClipAnimSnap{c.timeline_start, c.in_point});
        }
    }
    return map;
}

void record_clip_slide_animation(const core::Project& project,
                                 const std::unordered_map<core::ClipId, ClipAnimSnap>& before,
                                 TimelineViewState& state) {
    for (const auto& t : project.tracks) {
        for (const auto& c : t.clips) {
            if (auto it = before.find(c.id); it != before.end()) {
                double delta = it->second.timeline_start - c.timeline_start;
                if (std::abs(delta) <= 1e-4) {
                    // Left ripple trim (Q): timeline_start stays at the cut while
                    // in_point advances by the trimmed head duration. Slide the
                    // remaining clip left from the playhead into the cut point.
                    const double head_trimmed = c.in_point - it->second.in_point;
                    if (head_trimmed > 1e-4) {
                        delta = head_trimmed;
                    }
                }
                if (std::abs(delta) > 1e-4) {
                    ClipSlideAnim anim{};
                    anim.start_offset_sec = delta;
                    anim.start_time = -1.0; // stamped on first rendered frame (survives decode hitch)
                    anim.duration = 0.24;
                    state.clip_visual_offsets[c.id] = anim;
                }
            }
        }
    }
}

std::unordered_set<core::ClipId> collect_linked_group(const core::Project& project,
                                                      core::ClipId seed_id) {
    std::unordered_set<core::ClipId> group;
    std::vector<core::ClipId> frontier = {seed_id};
    group.insert(seed_id);
    while (!frontier.empty()) {
        const core::ClipId cur = frontier.back();
        frontier.pop_back();
        for (const auto& tr : project.tracks) {
            for (const auto& c : tr.clips) {
                if (c.id == cur && c.linked_clip.has_value() &&
                    group.insert(*c.linked_clip).second) {
                    frontier.push_back(*c.linked_clip);
                } else if (c.linked_clip.has_value() && *c.linked_clip == cur &&
                           group.insert(c.id).second) {
                    frontier.push_back(c.id);
                }
            }
        }
    }
    return group;
}

} // namespace

bool action_split(core::Project& project, core::CommandStack& commands, TimelineViewState& state) {
    if (state.selected_clip.has_value()) {
        auto group = collect_linked_group(project, *state.selected_clip);
        auto find_spanning_in_group = [&](const std::unordered_set<core::ClipId>& g) {
            std::vector<core::ClipId> out;
            for (const auto& tr : project.tracks) {
                if (tr.locked) continue;
                for (const auto& c : tr.clips) {
                    if (g.count(c.id) > 0 &&
                        state.playhead > c.timeline_start + 1e-4 &&
                        state.playhead < c.timeline_end() - 1e-4) {
                        out.push_back(c.id);
                    }
                }
            }
            return out;
        };

        std::vector<core::ClipId> to_split = find_spanning_in_group(group);
        if (to_split.empty()) {
            // Standard NLE behavior: if the selected clip doesn't span the playhead,
            // target the clip under the playhead on the selected clip's track (and its
            // own linked group), leaving unlinked tracks untouched.
            if (const auto sel_loc = project.find_clip(*state.selected_clip);
                sel_loc.track && !sel_loc.track->locked) {
                for (const auto& c : sel_loc.track->clips) {
                    if (state.playhead > c.timeline_start + 1e-4 &&
                        state.playhead < c.timeline_end() - 1e-4) {
                        group = collect_linked_group(project, c.id);
                        to_split = find_spanning_in_group(group);
                        break;
                    }
                }
            }
        }
        if (!to_split.empty()) {
            auto before = project.tracks;
            std::unordered_map<core::ClipId, core::ClipId> old_links;
            std::unordered_map<core::ClipId, core::ClipId> old_to_right;
            for (const auto cid : to_split) {
                if (const auto loc = project.find_clip(cid); loc.clip && loc.clip->linked_clip.has_value()) {
                    old_links.emplace(cid, *loc.clip->linked_clip);
                }
            }
            for (const auto cid : to_split) {
                auto loc = project.find_clip(cid);
                if (!loc.clip || loc.track->locked) continue;
                const double local_split = state.playhead - loc.clip->timeline_start;
                core::Clip right = *loc.clip;
                right.id = project.next_id();
                right.timeline_start = state.playhead;
                right.in_point = loc.clip->in_point + local_split;
                right.linked_clip.reset();
                loc.clip->out_point = right.in_point;
                old_to_right.emplace(loc.clip->id, right.id);
                loc.track->clips.push_back(std::move(right));
                loc.track->sort_clips();
            }
            // Preserve the exact link topology on the new right-hand halves
            // (works for V+A, V+A1+A2+A3, A+A, and multi-hop chains).
            for (const auto& [old_id, old_partner] : old_links) {
                const auto it_a = old_to_right.find(old_id);
                const auto it_b = old_to_right.find(old_partner);
                if (it_a != old_to_right.end() && it_b != old_to_right.end()) {
                    if (auto rl = project.find_clip(it_a->second); rl.clip) {
                        rl.clip->linked_clip = it_b->second;
                    }
                }
            }
            return commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Split Clip(s)", before, project.tracks),
                project);
        }
        return false;
    }
    return commands.execute(
        std::make_unique<core::SplitUnderPlayheadCommand>(state.playhead), project);
}

bool action_delete(core::Project& project, core::CommandStack& commands,
                   TimelineViewState& state, bool ripple) {
    const auto before_pos = ripple ? snapshot_clip_starts(project)
                                   : std::unordered_map<core::ClipId, ClipAnimSnap>{};
    if (state.selected_clips.size() > 1) {
        auto before = project.tracks;
        std::unordered_set<core::ClipId> to_delete;
        for (const core::ClipId sid : state.selected_clips) {
            const auto grp = collect_linked_group(project, sid);
            to_delete.insert(grp.begin(), grp.end());
        }
        bool removed_any = false;
        for (auto& tr : project.tracks) {
            if (tr.locked) continue;
            auto old_sz = tr.clips.size();
            std::erase_if(tr.clips, [&](const core::Clip& c) {
                return to_delete.count(c.id) > 0;
            });
            if (tr.clips.size() != old_sz) removed_any = true;
        }
        if (removed_any) {
            state.clear_selection();
            return commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Delete Selected Clips", before, project.tracks),
                project);
        }
        return false;
    }
    if (state.selected_clip.has_value() && project.find_clip(*state.selected_clip).clip != nullptr) {
        const auto id = *state.selected_clip;
        bool ok = false;
        if (ripple) {
            // Selected specific clip: ripple delete on that track + delete its linked clips.
            ok = commands.execute(
                std::make_unique<core::RippleDeleteCommand>(id, core::RippleScope::CurrentTrack, true), project);
        } else {
            ok = commands.execute(
                std::make_unique<core::DeleteClipCommand>(id, true), project);
        }
        if (ok) {
            if (ripple) record_clip_slide_animation(project, before_pos, state);
            state.clear_selection();
        }
        return ok;
    }
    const bool ok = commands.execute(
        std::make_unique<core::DeleteUnderPlayheadCommand>(state.playhead, ripple, state.ripple_scope),
        project);
    if (ok && ripple) {
        record_clip_slide_animation(project, before_pos, state);
    }
    return ok;
}

bool action_ripple_trim_left(core::Project& project, core::CommandStack& commands,
                             TimelineViewState& state) {
    // Remember the start of the trimmed clip so the playhead snaps to the cut point
    // (making Q visually distinct from E, which keeps the playhead at the trailing cut).
    double snap_to = state.playhead;
    if (state.selected_clip.has_value()) {
        if (const auto loc = project.find_clip(*state.selected_clip); loc.track) {
            if (loc.clip && loc.clip->contains_time(state.playhead)) {
                snap_to = loc.clip->timeline_start;
            } else {
                for (const auto& c : loc.track->clips) {
                    if (c.contains_time(state.playhead)) {
                        snap_to = std::min(snap_to, c.timeline_start);
                    }
                }
            }
        }
    } else {
        for (const auto& t : project.tracks) {
            if (t.locked) continue;
            for (const auto& c : t.clips) {
                if (c.contains_time(state.playhead)) {
                    snap_to = std::min(snap_to, c.timeline_start);
                }
            }
        }
    }

    core::RippleScope eff_scope = state.ripple_scope;
    if (state.selected_clip.has_value() && collect_linked_group(project, *state.selected_clip).size() <= 1) {
        // Selected clip is unlinked: trim ONLY its own track!
        eff_scope = core::RippleScope::CurrentTrack;
    }
    const auto before_pos = snapshot_clip_starts(project);
    const bool ok = commands.execute(
        std::make_unique<core::RippleTrimCommand>(
            state.playhead, core::RippleTrimCommand::Side::Left,
            eff_scope, state.selected_clip),
        project);
    if (ok) {
        record_clip_slide_animation(project, before_pos, state);
        state.playhead = std::max(0.0, snap_to);
        state.playhead_scrubbed = true;
    }
    return ok;
}

bool action_ripple_trim_right(core::Project& project, core::CommandStack& commands,
                              TimelineViewState& state) {
    core::RippleScope eff_scope = state.ripple_scope;
    if (state.selected_clip.has_value() && collect_linked_group(project, *state.selected_clip).size() <= 1) {
        eff_scope = core::RippleScope::CurrentTrack;
    }
    const auto before_pos = snapshot_clip_starts(project);
    const bool ok = commands.execute(
        std::make_unique<core::RippleTrimCommand>(
            state.playhead, core::RippleTrimCommand::Side::Right,
            eff_scope, state.selected_clip),
        project);
    if (ok) {
        record_clip_slide_animation(project, before_pos, state);
    }
    return ok;
}

bool action_toggle_link(core::Project& project, core::CommandStack& commands,
                        TimelineViewState& state) {
    if (state.selected_clips.size() >= 2 && state.selected_clip.has_value()) {
        // Link ALL Shift-selected clips to the primary clip atomically
        auto before = project.tracks;
        const core::ClipId primary = *state.selected_clip;
        std::optional<core::ClipId> first_other;
        for (const core::ClipId cid : state.selected_clips) {
            if (cid == primary) continue;
            if (!first_other.has_value()) first_other = cid;
            if (auto loc = project.find_clip(cid); loc.clip) {
                loc.clip->linked_clip = primary;
            }
        }
        if (first_other.has_value()) {
            if (auto ploc = project.find_clip(primary); ploc.clip) {
                ploc.clip->linked_clip = *first_other;
            }
        }
        return commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>("Link Selected Clips", before, project.tracks),
            project);
    }
    if (state.selected_clip.has_value() && state.second_selected_clip.has_value()) {
        return commands.execute(
            core::AttachDetachLinkCommand::attach(*state.selected_clip, *state.second_selected_clip),
            project);
    }
    if (state.selected_clip.has_value()) {
        // Detach the ENTIRE linked cluster (handles V1 + A1 + A2 + A3... atomically!)
        std::unordered_set<core::ClipId> group;
        std::vector<core::ClipId> frontier = {*state.selected_clip};
        group.insert(*state.selected_clip);
        while (!frontier.empty()) {
            const core::ClipId cur = frontier.back();
            frontier.pop_back();
            for (const auto& tr : project.tracks) {
                for (const auto& c : tr.clips) {
                    if (c.id == cur && c.linked_clip.has_value() &&
                        group.insert(*c.linked_clip).second) {
                        frontier.push_back(*c.linked_clip);
                    } else if (c.linked_clip.has_value() && *c.linked_clip == cur &&
                               group.insert(c.id).second) {
                        frontier.push_back(c.id);
                    }
                }
            }
        }
        if (group.size() <= 1) {
            return false;
        }
        auto before = project.tracks;
        for (auto& tr : project.tracks) {
            for (auto& c : tr.clips) {
                if (group.count(c.id) > 0) {
                    c.linked_clip.reset();
                }
            }
        }
        return commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>("Unlink Clips", before, project.tracks),
            project);
    }
    return false;
}

bool action_insert_from_media(core::Project& project, core::CommandStack& commands,
                              TimelineViewState& state, core::MediaId media_id) {
    const auto* media = project.find_media(media_id);
    if (!media) {
        return false;
    }
    for (const auto& track : project.tracks) {
        if (track.type == core::TrackType::Video && !track.locked) {
            core::Clip clip{};
            clip.id = project.next_id();
            clip.media_id = media->id;
            clip.track_id = track.id;
            clip.label = media->name;
            clip.timeline_start = state.playhead;
            clip.in_point = 0.0;
            clip.out_point = media->duration;
            state.selected_clip = clip.id;
            return commands.execute(
                std::make_unique<core::InsertClipCommand>(track.id, std::move(clip), state.insert_mode),
                project);
        }
    }
    return false;
}

namespace {

struct ClipboardClip {
    core::Clip clip;
    core::TrackId orig_track_id = 0;
    core::TrackType track_type = core::TrackType::Video;
    double rel_offset = 0.0;
};

std::vector<ClipboardClip> g_clip_clipboard;

std::unordered_set<core::ClipId> collect_selected_and_linked(const core::Project& project,
                                                             const TimelineViewState& state) {
    std::unordered_set<core::ClipId> out;
    auto add_group = [&](core::ClipId id) {
        const auto g = collect_linked_group(project, id);
        out.insert(g.begin(), g.end());
    };
    if (state.selected_clip.has_value()) {
        add_group(*state.selected_clip);
    }
    for (const core::ClipId sid : state.selected_clips) {
        add_group(sid);
    }
    return out;
}

} // namespace

bool action_toggle_disable(core::Project& project, core::CommandStack& commands,
                           TimelineViewState& state) {
    const auto targets = collect_selected_and_linked(project, state);
    if (targets.empty()) return false;

    bool target_enabled = false;
    if (state.selected_clip.has_value()) {
        if (const auto loc = project.find_clip(*state.selected_clip); loc.clip) {
            target_enabled = !loc.clip->enabled;
        }
    } else {
        for (const core::ClipId cid : targets) {
            if (const auto loc = project.find_clip(cid); loc.clip) {
                target_enabled = !loc.clip->enabled;
                break;
            }
        }
    }

    auto before = project.tracks;
    bool changed = false;
    for (auto& tr : project.tracks) {
        if (tr.locked) continue;
        for (auto& c : tr.clips) {
            if (targets.count(c.id) > 0 && c.enabled != target_enabled) {
                c.enabled = target_enabled;
                changed = true;
            }
        }
    }
    if (!changed) return false;
    return commands.execute(
        std::make_unique<core::ProjectSnapshotCommand>(
            target_enabled ? "Enable Clip(s)" : "Disable Clip(s)", before, project.tracks),
        project);
}

bool action_copy_clips(const core::Project& project, const TimelineViewState& state) {
    const auto targets = collect_selected_and_linked(project, state);
    if (targets.empty()) return false;

    double min_start = 1e30;
    for (const auto& tr : project.tracks) {
        for (const auto& c : tr.clips) {
            if (targets.count(c.id) > 0) {
                min_start = std::min(min_start, c.timeline_start);
            }
        }
    }
    if (min_start > 1e29) return false;

    g_clip_clipboard.clear();
    for (const auto& tr : project.tracks) {
        for (const auto& c : tr.clips) {
            if (targets.count(c.id) > 0) {
                g_clip_clipboard.push_back({c, tr.id, tr.type, c.timeline_start - min_start});
            }
        }
    }
    return !g_clip_clipboard.empty();
}

bool action_cut_clips(core::Project& project, core::CommandStack& commands,
                      TimelineViewState& state) {
    if (!action_copy_clips(project, state)) return false;
    const auto targets = collect_selected_and_linked(project, state);
    auto before = project.tracks;
    bool removed = false;
    for (auto& tr : project.tracks) {
        if (tr.locked) continue;
        const size_t old_sz = tr.clips.size();
        std::erase_if(tr.clips, [&](const core::Clip& c) { return targets.count(c.id) > 0; });
        if (tr.clips.size() != old_sz) removed = true;
    }
    if (!removed) return false;
    state.clear_selection();
    return commands.execute(
        std::make_unique<core::ProjectSnapshotCommand>("Cut Clip(s)", before, project.tracks),
        project);
}

bool action_paste_clips(core::Project& project, core::CommandStack& commands,
                        TimelineViewState& state) {
    if (g_clip_clipboard.empty()) return false;
    auto before = project.tracks;
    std::unordered_map<core::ClipId, core::ClipId> old_to_new;
    std::vector<core::ClipId> new_ids;

    for (const auto& entry : g_clip_clipboard) {
        core::Track* dst = project.find_track(entry.orig_track_id);
        if (!dst || dst->locked || dst->type != entry.track_type) {
            dst = nullptr;
            for (auto& tr : project.tracks) {
                if (!tr.locked && tr.type == entry.track_type) {
                    dst = &tr;
                    break;
                }
            }
        }
        if (!dst) {
            int count = 1;
            for (const auto& tr : project.tracks) if (tr.type == entry.track_type) ++count;
            const std::string tname = (entry.track_type == core::TrackType::Video)
                                          ? ("V" + std::to_string(count) + "  Video")
                                          : ("A" + std::to_string(count) + "  Audio");
            dst = project.find_track(project.add_track(tname, entry.track_type));
        }
        if (!dst) continue;

        core::Clip nc = entry.clip;
        const core::ClipId old_id = nc.id;
        nc.id = project.next_id();
        nc.track_id = dst->id;
        nc.timeline_start = std::max(0.0, state.playhead + entry.rel_offset);
        old_to_new.emplace(old_id, nc.id);
        new_ids.push_back(nc.id);
        dst->clips.push_back(std::move(nc));
        dst->sort_clips();
    }

    // Re-link pasted clips internally
    for (const core::ClipId nid : new_ids) {
        if (auto loc = project.find_clip(nid); loc.clip && loc.clip->linked_clip.has_value()) {
            if (auto it = old_to_new.find(*loc.clip->linked_clip); it != old_to_new.end()) {
                loc.clip->linked_clip = it->second;
            } else {
                loc.clip->linked_clip.reset();
            }
        }
    }

    if (new_ids.empty()) return false;
    state.clear_selection();
    for (const auto nid : new_ids) state.selected_clips.insert(nid);
    state.selected_clip = new_ids.front();
    return commands.execute(
        std::make_unique<core::ProjectSnapshotCommand>("Paste Clip(s)", before, project.tracks),
        project);
}

bool action_paste_attributes(core::Project& project, core::CommandStack& commands,
                             TimelineViewState& state) {
    if (g_clip_clipboard.empty()) return false;
    const auto targets = collect_selected_and_linked(project, state);
    if (targets.empty()) return false;

    const auto& src = g_clip_clipboard.front().clip;
    auto before = project.tracks;
    bool changed = false;
    for (auto& tr : project.tracks) {
        if (tr.locked) continue;
        for (auto& c : tr.clips) {
            if (targets.count(c.id) > 0) {
                c.effects = src.effects;
                c.fade_in = src.fade_in;
                c.fade_out = src.fade_out;
                c.blur_strength = src.blur_strength;
                c.vignette_strength = src.vignette_strength;
                c.vignette_radius = src.vignette_radius;
                c.crop_left = src.crop_left;
                c.crop_right = src.crop_right;
                c.crop_top = src.crop_top;
                c.crop_bottom = src.crop_bottom;
                c.crop_feather = src.crop_feather;
                c.speed = src.speed;
                c.reversed = src.reversed;
                changed = true;
            }
        }
    }
    if (!changed) return false;
    return commands.execute(
        std::make_unique<core::ProjectSnapshotCommand>("Paste Attributes", before, project.tracks),
        project);
}

bool action_duplicate_clips(core::Project& project, core::CommandStack& commands,
                            TimelineViewState& state) {
    const auto targets = collect_selected_and_linked(project, state);
    if (targets.empty()) return false;

    double max_end = 0.0;
    double min_start = 1e30;
    for (const auto& tr : project.tracks) {
        for (const auto& c : tr.clips) {
            if (targets.count(c.id) > 0) {
                min_start = std::min(min_start, c.timeline_start);
                max_end = std::max(max_end, c.timeline_end());
            }
        }
    }
    const double saved_ph = state.playhead;
    if (!action_copy_clips(project, state)) return false;
    state.playhead = max_end;
    const bool ok = action_paste_clips(project, commands, state);
    state.playhead = saved_ph;
    return ok;
}

bool action_select_all(const core::Project& project, TimelineViewState& state) {
    state.clear_selection();
    for (const auto& tr : project.tracks) {
        if (tr.locked) continue;
        for (const auto& c : tr.clips) {
            state.selected_clips.insert(c.id);
            if (!state.selected_clip.has_value()) {
                state.selected_clip = c.id;
            }
        }
    }
    return !state.selected_clips.empty();
}

void handle_timeline_shortcuts(core::Project& project,
                               core::CommandStack& commands,
                               TimelineViewState& state,
                               const KeybindingManager& keybinds) {
    const ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput) {
        return;
    }

    const bool shift = io.KeyShift;
    const double frame_step = 1.0 / std::max(1.0, project.fps);

    if (keybinds.is_action_pressed("playback.toggle")) {
        state.playing = !state.playing;
    } else if (keybinds.is_action_pressed("edit.undo")) {
        const auto before_pos = snapshot_clip_starts(project);
        if (commands.undo(project)) record_clip_slide_animation(project, before_pos, state);
    } else if (keybinds.is_action_pressed("edit.redo") || keybinds.is_action_pressed("edit.redo_alt")) {
        const auto before_pos = snapshot_clip_starts(project);
        if (commands.redo(project)) record_clip_slide_animation(project, before_pos, state);
    } else if (keybinds.is_action_pressed("edit.split")) {
        action_split(project, commands, state);
    } else if (keybinds.is_action_pressed("edit.ripple_trim_left")) {
        action_ripple_trim_left(project, commands, state);
    } else if (keybinds.is_action_pressed("edit.ripple_trim_right")) {
        action_ripple_trim_right(project, commands, state);
    } else if (keybinds.is_action_pressed("edit.delete")) {
        action_delete(project, commands, state, false);
    } else if (keybinds.is_action_pressed("edit.ripple_delete")) {
        action_delete(project, commands, state, true);
    } else if (keybinds.is_action_pressed("edit.toggle_insert_mode")) {
        state.insert_mode = (state.insert_mode == core::EditInsertMode::Insert)
                                ? core::EditInsertMode::Overwrite
                                : core::EditInsertMode::Insert;
    } else if (keybinds.is_action_pressed("edit.toggle_ripple_scope")) {
        state.ripple_scope = (state.ripple_scope == core::RippleScope::AllSyncedTracks)
                                 ? core::RippleScope::CurrentTrack
                                 : core::RippleScope::AllSyncedTracks;
    } else if (keybinds.is_action_pressed("edit.toggle_link")) {
        action_toggle_link(project, commands, state);
    } else if (keybinds.is_action_pressed("edit.toggle_disable")) {
        action_toggle_disable(project, commands, state);
    } else if (keybinds.is_action_pressed("edit.copy")) {
        action_copy_clips(project, state);
    } else if (keybinds.is_action_pressed("edit.cut")) {
        action_cut_clips(project, commands, state);
    } else if (keybinds.is_action_pressed("edit.paste_attributes")) {
        action_paste_attributes(project, commands, state);
    } else if (keybinds.is_action_pressed("edit.paste")) {
        action_paste_clips(project, commands, state);
    } else if (keybinds.is_action_pressed("edit.duplicate")) {
        action_duplicate_clips(project, commands, state);
    } else if (keybinds.is_action_pressed("select.all")) {
        action_select_all(project, state);
    } else if (keybinds.is_action_pressed("edit.toggle_snap")) {
        state.snap_enabled = !state.snap_enabled;
    } else if (keybinds.is_action_pressed("edit.toggle_audio_skim")) {
        state.audio_skim_enabled = !state.audio_skim_enabled;
    } else if (keybinds.is_action_pressed("timeline.add_marker")) {
        auto before = project.markers;
        core::TimelineMarker mk{};
        mk.id = project.next_id();
        mk.time = std::max(0.0, state.playhead);
        mk.color_rgba = g_default_marker_color;
        project.markers.push_back(std::move(mk));
        commands.execute(
            std::make_unique<core::MarkersSnapshotCommand>("Add Marker", before, project.markers),
            project);
    } else if (keybinds.is_action_pressed("nav.step_back", true)) {
        state.playhead = std::max(0.0, state.playhead - frame_step * (shift ? 10.0 : 1.0));
        state.playhead_scrubbed = true;
    } else if (keybinds.is_action_pressed("nav.step_fwd", true)) {
        state.playhead = std::max(0.0, state.playhead + frame_step * (shift ? 10.0 : 1.0));
        state.playhead_scrubbed = true;
    } else if (keybinds.is_action_pressed("nav.home")) {
        state.playhead = 0.0;
        state.playhead_scrubbed = true;
    } else if (keybinds.is_action_pressed("nav.end")) {
        state.playhead = project.duration();
        state.playhead_scrubbed = true;
    } else if (keybinds.is_action_pressed("view.zoom_in")) {
        state.pixels_per_second = std::min(240.0f, state.pixels_per_second * 1.2f);
    } else if (keybinds.is_action_pressed("view.zoom_out")) {
        state.pixels_per_second = std::max(12.0f, state.pixels_per_second * 0.83f);
    } else if (keybinds.is_action_pressed("select.clear")) {
        state.clear_selection();
    }
}

void draw_timeline_panel(core::Project& project,
                         core::CommandStack& commands,
                         TimelineViewState& state,
                         const KeybindingManager* keybinds,
                         gfx::ThumbnailCache* thumbs) {
    state.playhead_scrubbed = false;

    if (!ImGui::Begin("Timeline")) {
        ImGui::End();
        return;
    }

    auto btn_label = [&](const char* base, const char* action_id) -> std::string {
        if (!keybinds) return base;
        const std::string sc = keybinds->format_action_shortcut(action_id);
        return sc.empty() ? std::string(base) : (std::string(base) + " (" + sc + ")");
    };

    // Top editing toolbar (every button routes through CommandStack and shows live shortcut)
    const char* play_lbl = state.playing ? "Pause" : "Play";
    if (ImGui::SmallButton(btn_label(play_lbl, "playback.toggle").c_str())) {
        state.playing = !state.playing;
    }
    hover_tooltip("Play or pause timeline playback (Space)");
    ImGui::SameLine(0.0f, 8.0f);
    ImGui::Text("%s", format_timecode(state.playhead).c_str());
    hover_tooltip("Current playhead timecode (MM:SS.mmm)");
    ImGui::SameLine(0.0f, 10.0f);
    if (ImGui::SmallButton(btn_label("Split", "edit.split").c_str())) action_split(project, commands, state);
    hover_tooltip("Split selected clip (or clip under playhead) at the playhead (S)");
    ImGui::SameLine();
    if (ImGui::SmallButton(btn_label("Trim L", "edit.ripple_trim_left").c_str())) action_ripple_trim_left(project, commands, state);
    hover_tooltip("Ripple trim left from previous cut to playhead (Q)");
    ImGui::SameLine();
    if (ImGui::SmallButton(btn_label("Trim R", "edit.ripple_trim_right").c_str())) action_ripple_trim_right(project, commands, state);
    hover_tooltip("Ripple trim right from playhead to next cut (E)");
    ImGui::SameLine();
    if (ImGui::SmallButton(btn_label("Del", "edit.delete").c_str())) action_delete(project, commands, state, false);
    hover_tooltip("Delete selected clip(s) leaving a gap (Backspace)");
    ImGui::SameLine();
    if (ImGui::SmallButton(btn_label("Ripple Del", "edit.ripple_delete").c_str())) action_delete(project, commands, state, true);
    hover_tooltip("Ripple delete selected clip(s) and close the gap (Delete)");
    ImGui::SameLine();
    if (ImGui::SmallButton(btn_label("Link", "edit.toggle_link").c_str())) action_toggle_link(project, commands, state);
    hover_tooltip("Link multiple selected clips or unlink a linked group (L)");
    ImGui::SameLine(0.0f, 12.0f);
    const char* ins_lbl = (state.insert_mode == core::EditInsertMode::Insert) ? "Mode: INSERT" : "Mode: OVERWRITE";
    if (ImGui::SmallButton(ins_lbl)) {
        state.insert_mode = (state.insert_mode == core::EditInsertMode::Insert)
                                ? core::EditInsertMode::Overwrite
                                : core::EditInsertMode::Insert;
    }
    hover_tooltip("Toggle INSERT (push clips right) vs OVERWRITE edit mode (I)");
    ImGui::SameLine();
    const char* scope_lbl = (state.ripple_scope == core::RippleScope::AllSyncedTracks) ? "Ripple: ALL" : "Ripple: TRACK";
    if (ImGui::SmallButton(scope_lbl)) {
        state.ripple_scope = (state.ripple_scope == core::RippleScope::AllSyncedTracks)
                                 ? core::RippleScope::CurrentTrack
                                 : core::RippleScope::AllSyncedTracks;
    }
    hover_tooltip("Toggle ripple edits across ALL sync-locked tracks vs current TRACK only (R)");
    ImGui::SameLine();
    if (ImGui::SmallButton(state.snap_enabled ? "Snap (N): ON" : "Snap (N): OFF")) {
        state.snap_enabled = !state.snap_enabled;
    }
    hover_tooltip("Toggle playhead & clip snapping to cuts and keyframes (N)");
    ImGui::SameLine();
    if (ImGui::SmallButton(state.audio_skim_enabled ? "Skim (A): ON" : "Skim (A): OFF")) {
        state.audio_skim_enabled = !state.audio_skim_enabled;
    }
    hover_tooltip("Toggle audio skimming (short audio preview) while scrubbing (A)");
    ImGui::SameLine();
    if (ImGui::SmallButton("Marker (M)")) {
        auto before = project.markers;
        core::TimelineMarker mk{};
        mk.id = project.next_id();
        mk.time = std::max(0.0, state.playhead);
        mk.color_rgba = g_default_marker_color;
        project.markers.push_back(std::move(mk));
        commands.execute(
            std::make_unique<core::MarkersSnapshotCommand>("Add Marker", before, project.markers),
            project);
    }
    hover_tooltip("Drop a colored timeline marker at the playhead (M) — right-click marker pin to pick from 20 colors or label it");
    ImGui::SameLine(0.0f, 10.0f);
    if (ImGui::SmallButton("+V")) {
        auto before = project.tracks;
        int count = 1;
        for (const auto& t : project.tracks) if (t.type == core::TrackType::Video) ++count;
        project.add_track("V" + std::to_string(count) + "  Video", core::TrackType::Video);
        commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>("Add Video Track", before, project.tracks),
            project);
    }
    hover_tooltip("Add a new Video track on top");
    ImGui::SameLine(0.0f, 2.0f);
    if (ImGui::SmallButton("+A")) {
        auto before = project.tracks;
        int count = 1;
        for (const auto& t : project.tracks) if (t.type == core::TrackType::Audio) ++count;
        project.add_track("A" + std::to_string(count) + "  Audio", core::TrackType::Audio);
        commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>("Add Audio Track", before, project.tracks),
            project);
    }
    hover_tooltip("Add a new Audio track at the bottom");
    ImGui::SameLine(0.0f, 10.0f);
    if (ImGui::SmallButton("Undo")) commands.undo(project);
    hover_tooltip("Undo last action (Ctrl+Z)");
    ImGui::SameLine();
    if (ImGui::SmallButton("Redo")) commands.redo(project);
    hover_tooltip("Redo last undone action (Ctrl+Shift+Z / Ctrl+Y)");
    ImGui::SameLine(0.0f, 10.0f);
    ImGui::SetNextItemWidth(110.0f);
    ImGui::SliderFloat("##zoom", &state.pixels_per_second, 12.0f, 240.0f, "%.1f px/s");
    hover_tooltip("Timeline horizontal zoom (Hold Alt/Ctrl + Scroll wheel for uncapped zoom at playhead)");
    if (std::abs(state.pixels_per_second - 60.0f) > 0.5f) {
        ImGui::SameLine(0.0f, 4.0f);
        if (ImGui::SmallButton("Reset Zoom")) {
            state.pixels_per_second = 60.0f;
            state.scroll_x = std::max(0.0f, static_cast<float>(state.playhead * state.pixels_per_second) - 180.0f);
        }
        hover_tooltip("Reset timeline zoom to default 60 px/s");
    }

    ImGui::Separator();

    const ImVec2 area_min = ImGui::GetCursorScreenPos();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    if (avail.x < 100.0f || avail.y < 60.0f) {
        ImGui::End();
        return;
    }

    const float timeline_x0 = area_min.x + kHeaderWidth;
    const float timeline_w = std::max(10.0f, avail.x - kHeaderWidth);
    const float body_y0 = area_min.y + kRulerHeight;
    const float body_h = std::max(40.0f, avail.y - kRulerHeight);
    constexpr float kDividerH = 6.0f;

    // Split track indices into Video (top pane, grows upward) and Audio (bottom pane, grows downward)
    std::vector<size_t> video_indices;
    std::vector<size_t> audio_indices;
    for (size_t ti = 0; ti < project.tracks.size(); ++ti) {
        if (project.tracks[ti].type == core::TrackType::Video) video_indices.push_back(ti);
        else audio_indices.push_back(ti);
    }

    // Clamp & compute resizable divider between Video and Audio panes
    const float min_pane_h = 44.0f;
    const float max_video_h = std::max(min_pane_h, body_h - kDividerH - min_pane_h);
    const float video_h = std::clamp(body_h * state.video_pane_frac, min_pane_h, max_video_h);
    const float div_y0 = body_y0 + video_h;
    const float div_y1 = div_y0 + kDividerH;
    const float audio_y0 = div_y1;
    const float audio_y1 = body_y0 + body_h;
    const float audio_h = std::max(20.0f, audio_y1 - audio_y0);

    const float video_content_h =
        static_cast<float>(video_indices.size()) * (kTrackHeight + kTrackGap);
    const float audio_content_h =
        static_cast<float>(audio_indices.size()) * (kTrackHeight + kTrackGap);
    const float max_video_scroll = std::max(0.0f, video_content_h - video_h + 6.0f);
    const float max_audio_scroll = std::max(0.0f, audio_content_h - audio_h + 6.0f);
    state.video_scroll_y = std::clamp(state.video_scroll_y, 0.0f, max_video_scroll);
    state.audio_scroll_y = std::clamp(state.audio_scroll_y, 0.0f, max_audio_scroll);

    ImGui::InvisibleButton("##timeline_canvas", ImVec2(avail.x, avail.y));
    const bool canvas_hovered = ImGui::IsItemHovered();
    const ImVec2 mouse = ImGui::GetIO().MousePos;

    // Resizable divider drag between first video (V1) and first audio (A1) track panes
    static bool dragging_divider = false;
    const bool over_divider = canvas_hovered && mouse.y >= div_y0 - 2.0f && mouse.y <= div_y1 + 2.0f;
    if (over_divider && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        dragging_divider = true;
    }
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        dragging_divider = false;
    }
    if (over_divider || dragging_divider) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
    }
    if (dragging_divider) {
        const float new_vh = std::clamp(mouse.y - body_y0 - kDividerH * 0.5f, min_pane_h, max_video_h);
        state.video_pane_frac = std::clamp(new_vh / std::max(1.0f, body_h), 0.1f, 0.9f);
    }

    const bool in_video_pane = (mouse.y >= body_y0 && mouse.y < div_y0);
    const bool in_audio_pane = (mouse.y >= audio_y0 && mouse.y <= audio_y1);

    // Middle-mouse drag panning (horizontal + independent vertical) + wheel scroll & Ctrl+wheel zoom
    if (canvas_hovered && !dragging_divider) {
        if (ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 0.0f)) {
            const ImVec2 md = ImGui::GetIO().MouseDelta;
            state.scroll_x = std::max(0.0f, state.scroll_x - md.x);
            if (in_video_pane) {
                state.video_scroll_y = std::clamp(state.video_scroll_y + md.y, 0.0f, max_video_scroll);
            } else if (in_audio_pane) {
                state.audio_scroll_y = std::clamp(state.audio_scroll_y - md.y, 0.0f, max_audio_scroll);
            }
        }
        const float wheel = ImGui::GetIO().MouseWheel;
        if (std::abs(wheel) > 1e-4f) {
            if (ImGui::GetIO().KeyAlt || ImGui::GetIO().KeyCtrl) {
                const float ph_screen_x =
                    static_cast<float>(state.playhead * state.pixels_per_second) - state.scroll_x;
                state.pixels_per_second =
                    std::max(0.05f, state.pixels_per_second * (wheel > 0.0f ? 1.15f : 0.87f));
                state.scroll_x = std::max(
                    0.0f, static_cast<float>(state.playhead * state.pixels_per_second) - ph_screen_x);
            } else if (ImGui::GetIO().KeyShift || (!in_video_pane && !in_audio_pane)) {
                state.scroll_x = std::max(0.0f, state.scroll_x - wheel * 48.0f);
            } else if (in_video_pane) {
                state.video_scroll_y = std::clamp(state.video_scroll_y + wheel * 36.0f, 0.0f, max_video_scroll);
            } else if (in_audio_pane) {
                state.audio_scroll_y = std::clamp(state.audio_scroll_y - wheel * 36.0f, 0.0f, max_audio_scroll);
            }
        }
    }

    // Page-flip auto-scroll during playback: when playhead leaves the visible view,
    // jump scroll_x so the playhead sits at the start of the timeline view again.
    if (state.playing) {
        const float ph_px = static_cast<float>(state.playhead * state.pixels_per_second);
        const float ph_local_x = ph_px - state.scroll_x;
        if (ph_local_x > timeline_w || ph_local_x < 0.0f) {
            state.scroll_x = std::max(0.0f, ph_px);
        }
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();

    // Colors matching Splice's dark obsidian/cyan/amber theme
    const ImU32 col_bg = IM_COL32(14, 17, 22, 255);
    const ImU32 col_ruler_bg = IM_COL32(20, 25, 33, 255);
    const ImU32 col_header_bg = IM_COL32(22, 27, 35, 255);
    const ImU32 col_lane_a = IM_COL32(17, 21, 28, 255);
    const ImU32 col_lane_b = IM_COL32(20, 25, 33, 255);
    const ImU32 col_grid = IM_COL32(42, 51, 65, 160);
    const ImU32 col_text = IM_COL32(220, 228, 238, 255);
    const ImU32 col_text_dim = IM_COL32(132, 148, 168, 255);
    const ImU32 col_vid_fill = IM_COL32(34, 92, 110, 255);
    const ImU32 col_vid_border = IM_COL32(62, 184, 204, 255);
    const ImU32 col_aud_fill = IM_COL32(96, 68, 30, 255);
    const ImU32 col_aud_border = IM_COL32(226, 154, 58, 255);
    const ImU32 col_aud_wave = IM_COL32(240, 186, 98, 210);
    const ImU32 col_selected = IM_COL32(255, 255, 255, 255);
    const ImU32 col_playhead = IM_COL32(236, 96, 78, 255);

    const ImVec2 canvas_max(area_min.x + avail.x, body_y0 + body_h);
    dl->AddRectFilled(area_min, canvas_max, col_bg);

    // Ruler background & header corner
    dl->AddRectFilled(ImVec2(area_min.x, area_min.y),
                      ImVec2(timeline_x0, area_min.y + kRulerHeight), col_header_bg);
    dl->AddText(ImVec2(area_min.x + 10.0f, area_min.y + 6.0f), col_text_dim, "TRACKS");
    dl->AddRectFilled(ImVec2(timeline_x0, area_min.y),
                      ImVec2(timeline_x0 + timeline_w, area_min.y + kRulerHeight), col_ruler_bg);

    // Time ruler ticks
    const double step_sec = pick_ruler_step(state.pixels_per_second);
    const double t_start = state.scroll_x / state.pixels_per_second;
    const double t_end = (state.scroll_x + timeline_w) / state.pixels_per_second;
    const double first_tick = std::floor(t_start / step_sec) * step_sec;

    dl->PushClipRect(ImVec2(timeline_x0, area_min.y),
                     ImVec2(timeline_x0 + timeline_w, canvas_max.y), true);
    for (double t = first_tick; t <= t_end + step_sec; t += step_sec) {
        if (t < 0.0) continue;
        const float x = timeline_x0 + static_cast<float>(t * state.pixels_per_second) - state.scroll_x;
        dl->AddLine(ImVec2(x, area_min.y + kRulerHeight - 10.0f),
                    ImVec2(x, area_min.y + kRulerHeight), col_text_dim, 1.0f);
        dl->AddLine(ImVec2(x, area_min.y + kRulerHeight),
                    ImVec2(x, canvas_max.y), col_grid, 1.0f);
        char lbl[16]{};
        if (step_sec < 1.0) {
            std::snprintf(lbl, sizeof(lbl), "%.2fs", t);
        } else {
            std::snprintf(lbl, sizeof(lbl), "%02d:%02d",
                          static_cast<int>(t) / 60, static_cast<int>(t) % 60);
        }
        dl->AddText(ImVec2(x + 4.0f, area_min.y + 4.0f), col_text_dim, lbl);
    }
    dl->PopClipRect();

    dl->AddLine(ImVec2(area_min.x, area_min.y + kRulerHeight),
                ImVec2(canvas_max.x, area_min.y + kRulerHeight), col_grid, 1.0f);

    // Helper: snap candidate time to nearest clip edge / playhead within 10 px
    std::optional<double> active_snap_line;
    auto snap_time = [&](double t, core::ClipId ignore_clip, bool include_playhead) -> double {
        if (!state.snap_enabled) return t;
        const double threshold_sec = 10.0 / std::max(1.0f, state.pixels_per_second);
        double best_t = t;
        double best_dist = threshold_sec;

        auto try_target = [&](double target) {
            const double d = std::abs(t - target);
            if (d < best_dist) {
                best_dist = d;
                best_t = target;
                active_snap_line = target;
            }
        };

        auto is_buried_edge = [&](const core::Track& tr, core::ClipId self_id, double edge_t) -> bool {
            for (const auto& other : tr.clips) {
                if (other.id == self_id || other.id == ignore_clip) continue;
                if (edge_t > other.timeline_start + 1e-4 && edge_t < other.timeline_end() - 1e-4) {
                    return true;
                }
            }
            return false;
        };

        try_target(0.0);
        if (include_playhead) try_target(state.playhead);
        for (const auto& mk : project.markers) {
            try_target(mk.time);
        }
        for (const auto& tr : project.tracks) {
            for (const auto& c : tr.clips) {
                if (c.id == ignore_clip) continue;
                if (!is_buried_edge(tr, c.id, c.timeline_start)) try_target(c.timeline_start);
                if (!is_buried_edge(tr, c.id, c.timeline_end())) try_target(c.timeline_end());

                // Snap playhead / clip edges to keyframes on video clips
                auto snap_kfs = [&](const core::KeyframeTrack<float>& kt) {
                    for (const auto& kf : kt.keyframes()) {
                        try_target(c.timeline_start + kf.time);
                    }
                };
                snap_kfs(c.effects.pos_x);
                snap_kfs(c.effects.pos_y);
                snap_kfs(c.effects.scale_x);
                snap_kfs(c.effects.scale_y);
                snap_kfs(c.effects.rotation_deg);
                snap_kfs(c.effects.brightness);
                snap_kfs(c.effects.contrast);
                snap_kfs(c.effects.saturation);
                snap_kfs(c.effects.opacity);
            }
        }
        return best_t;
    };

    // Handle ruler scrubbing (with playhead snapping + auto-pause while holding, auto-resume on drop!)
    const bool in_ruler = (mouse.x >= timeline_x0 && mouse.x <= timeline_x0 + timeline_w &&
                           mouse.y >= area_min.y && mouse.y <= area_min.y + kRulerHeight);
    static bool scrubbing = false;
    static bool resume_after_scrub = false;
    if (in_ruler && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        scrubbing = true;
        resume_after_scrub = state.playing;
        state.playing = false;
    }
    if (scrubbing && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        scrubbing = false;
        if (resume_after_scrub) {
            state.playing = true;
            resume_after_scrub = false;
        }
    }
    if (scrubbing) {
        double new_t = std::max(
            0.0, static_cast<double>((mouse.x - timeline_x0 + state.scroll_x) / state.pixels_per_second));
        new_t = snap_time(new_t, 0, false);
        state.playhead = new_t;
        state.playhead_scrubbed = true;
    }

    // Drag-to-move state (commits MoveClipCommand on mouse release; Alt+Drag duplicates!)
    static bool dragging_clip = false;
    static bool drag_copy_mode = false;
    static core::ClipId drag_clip_id = 0;
    static double drag_start_orig = 0.0;
    static double drag_clip_dur = 0.0;
    static float drag_mouse_x0 = 0.0f;
    static double drag_preview_start = 0.0;

    // Marquee / box selection state (drag empty lane space)
    static bool marquee_active = false;
    static ImVec2 marquee_p0{};
    static ImVec2 marquee_p1{};

    // Right-click clip context menu state
    static core::ClipId ctx_clip_id = 0;

    // DaVinci-style direct waveform volume line drag state (with undo snapshot)
    static bool dragging_volume = false;
    static core::TrackId drag_vol_track_id = 0;
    static float drag_vol_y_top = 0.0f;
    static float drag_vol_y_bot = 0.0f;
    static std::vector<core::Track> drag_vol_before;

    // DaVinci-style corner fade handle drag state (for BOTH video & audio clips)
    static bool dragging_fade = false;
    static bool dragging_fade_is_out = false;
    static core::ClipId drag_fade_clip_id = 0;
    static float drag_fade_clip_x0 = 0.0f;
    static float drag_fade_clip_x1 = 0.0f;
    static std::vector<core::Track> drag_fade_before;

    // Left / Right edge trim & extend drag state (supports video, audio, image, text, FX)
    struct EdgeOrig {
        core::ClipId id = 0;
        double start = 0.0;
        double in_pt = 0.0;
        double out_pt = 0.0;
    };
    static bool dragging_edge = false;
    static bool dragging_edge_is_right = false;
    static core::ClipId drag_edge_clip_id = 0;
    static double drag_edge_orig_start = 0.0;
    static double drag_edge_orig_end = 0.0;
    static float drag_edge_last_mx = 0.0f;
    static double drag_edge_accum_delta = 0.0;
    static std::vector<core::Track> drag_edge_before;
    static std::vector<EdgeOrig> drag_edge_group;

    // Green transition bar resize drag state (Shift = symmetric extend both sides of a cut)
    static bool dragging_trans = false;
    static bool dragging_trans_is_in = false;
    static core::ClipId drag_trans_clip_id = 0;
    static core::ClipId drag_trans_partner_id = 0;
    static double drag_trans_orig_dur = 1.5;
    static double drag_trans_partner_orig_dur = 1.5;
    static float drag_trans_mouse_x0 = 0.0f;
    static std::vector<core::Track> drag_trans_before;

    // Track management state (deferred apply so we never invalidate loop iterators)
    static bool rename_modal_open = false;
    static core::TrackId rename_track_id = 0;
    static char rename_buf[128]{};
    std::optional<size_t> move_up_idx;
    std::optional<size_t> move_down_idx;
    std::optional<size_t> delete_track_idx;

    // Advance cubic ease-out visual slide animations from ripple delete / Q / E / undo / redo
    const double anim_now = ImGui::GetTime();
    if (!state.clip_visual_offsets.empty()) {
        for (auto it = state.clip_visual_offsets.begin(); it != state.clip_visual_offsets.end();) {
            if (it->second.start_time < 0.0) {
                it->second.start_time = anim_now;
            }
            const double p = (anim_now - it->second.start_time) / std::max(0.01, it->second.duration);
            if (p >= 1.0) {
                it = state.clip_visual_offsets.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Build full transitive set of all selected clips + their linked siblings.
    std::unordered_set<core::ClipId> linked_selected;
    std::vector<core::ClipId> frontier;
    if (state.selected_clip.has_value()) {
        if (linked_selected.insert(*state.selected_clip).second) {
            frontier.push_back(*state.selected_clip);
        }
    }
    for (const core::ClipId sid : state.selected_clips) {
        if (linked_selected.insert(sid).second) {
            frontier.push_back(sid);
        }
    }
    while (!frontier.empty()) {
        const core::ClipId cur = frontier.back();
        frontier.pop_back();
        for (const auto& tr : project.tracks) {
            for (const auto& c : tr.clips) {
                if (c.id == cur && c.linked_clip.has_value() &&
                    linked_selected.insert(*c.linked_clip).second) {
                    frontier.push_back(*c.linked_clip);
                } else if (c.linked_clip.has_value() && *c.linked_clip == cur &&
                           linked_selected.insert(c.id).second) {
                    frontier.push_back(c.id);
                }
            }
        }
    }

    // Precompute overlapping intervals on each track (all clip types) AND propagate
    // those overlap ranges to linked sibling clips so the whole linked group lights up red.
    struct ClipOverlapSpan {
        double start = 0.0;
        double end = 0.0;
        bool is_linked_propagation = false;
        std::string track_name;
        std::string clip_a;
        std::string clip_b;
    };
    std::unordered_map<core::ClipId, std::vector<ClipOverlapSpan>> clip_overlaps;
    if (state.show_overlap_indicator) {
        auto compute_draw_start = [&](const core::Clip& c) -> double {
            double anim_offset = 0.0;
            if (auto oit = state.clip_visual_offsets.find(c.id);
                oit != state.clip_visual_offsets.end()) {
                const double p = std::clamp(
                    (anim_now - oit->second.start_time) / std::max(0.01, oit->second.duration),
                    0.0, 1.0);
                const double inv = 1.0 - p;
                anim_offset = oit->second.start_offset_sec * (inv * inv * inv);
            }
            const double drag_dx_sec = drag_preview_start - drag_start_orig;
            double ds = c.timeline_start + anim_offset;
            if (dragging_clip && !drag_copy_mode &&
                (drag_clip_id == c.id || linked_selected.count(c.id) > 0)) {
                ds = std::max(0.0, c.timeline_start + drag_dx_sec);
            }
            return ds;
        };

        // Fast lookup of ClipId -> (clip draw span) for linked propagation
        struct DrawClipInfo {
            double start = 0.0;
            double end = 0.0;
            core::ClipId id = 0;
        };
        std::unordered_map<core::ClipId, DrawClipInfo> draw_info;
        for (const auto& tr : project.tracks) {
            for (const auto& c : tr.clips) {
                const double s = compute_draw_start(c);
                draw_info[c.id] = {s, s + c.duration(), c.id};
            }
        }

        for (const auto& tr : project.tracks) {
            const size_t n = tr.clips.size();
            for (size_t i = 0; i < n; ++i) {
                const auto& ca = tr.clips[i];
                const double a0 = draw_info[ca.id].start;
                const double a1 = draw_info[ca.id].end;
                for (size_t j = i + 1; j < n; ++j) {
                    const auto& cb = tr.clips[j];
                    const double b0 = draw_info[cb.id].start;
                    const double b1 = draw_info[cb.id].end;
                    const double ov0 = std::max(a0, b0);
                    const double ov1 = std::min(a1, b1);
                    if (ov1 - ov0 > 1e-4) {
                        const std::string la = ca.label.empty() ? "Clip" : ca.label;
                        const std::string lb = cb.label.empty() ? "Clip" : cb.label;
                        clip_overlaps[ca.id].push_back({ov0, ov1, false, tr.name, la, lb});
                        clip_overlaps[cb.id].push_back({ov0, ov1, false, tr.name, la, lb});

                        // Also highlight the overlapping region on any linked sibling clips
                        auto propagate = [&](core::ClipId src_id) {
                            const auto grp = collect_linked_group(project, src_id);
                            for (const core::ClipId gid : grp) {
                                if (gid == ca.id || gid == cb.id) continue;
                                auto dit = draw_info.find(gid);
                                if (dit == draw_info.end()) continue;
                                const double lov0 = std::max(ov0, dit->second.start);
                                const double lov1 = std::min(ov1, dit->second.end);
                                if (lov1 - lov0 > 1e-4) {
                                    clip_overlaps[gid].push_back({lov0, lov1, true, tr.name, la, lb});
                                }
                            }
                        };
                        propagate(ca.id);
                        propagate(cb.id);
                    }
                }
            }
        }
    }

    // Tracks and custom-drawn clips: Video pane (top, bottom-aligned) & Audio pane (bottom, top-aligned)
    bool any_clip_clicked = false;
    auto draw_track_row = [&](size_t ti, float y, float pane_y0, float pane_y1) {
        auto& track = project.tracks[ti];
        const float y_max = y + kTrackHeight;
        if (y_max < pane_y0 || y > pane_y1) {
            return;
        }
        const bool mouse_in_pane = (mouse.y >= pane_y0 && mouse.y <= pane_y1);

        // Track header
        const ImVec2 hdr_min(area_min.x, y);
        const ImVec2 hdr_max(timeline_x0 - 1.0f, y_max);
        dl->PushClipRect(ImVec2(area_min.x, pane_y0), ImVec2(timeline_x0, pane_y1), true);
        dl->AddRectFilled(hdr_min, hdr_max, col_header_bg);
        const ImU32 badge_col = (track.type == core::TrackType::Video) ? col_vid_border : col_aud_border;
        dl->AddRectFilled(hdr_min, ImVec2(area_min.x + 5.0f, y_max), badge_col);
        dl->PushClipRect(hdr_min, ImVec2(hdr_max.x - 4.0f, y + 28.0f), true);
        dl->AddText(ImVec2(area_min.x + 12.0f, y + 8.0f), col_text, track.name.c_str());
        dl->PopClipRect();

        // Double-click or right-click track name to rename
        const bool hdr_name_hov = mouse_in_pane &&
                                  (mouse.x >= hdr_min.x && mouse.x <= hdr_max.x &&
                                   mouse.y >= hdr_min.y && mouse.y <= y + 28.0f);
        if (hdr_name_hov && (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) ||
                             ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
            rename_track_id = track.id;
            std::snprintf(rename_buf, sizeof(rename_buf), "%s", track.name.c_str());
            rename_modal_open = true;
        }

        // Interactive M / L / S and ^ / v / x header chips
        auto draw_chip = [&](float cx, float cy, const char* txt, bool active, ImU32 act_col, const char* tip) {
            const ImVec2 bmin(cx, cy);
            const ImVec2 bmax(cx + 21.0f, cy + 18.0f);
            dl->AddRectFilled(bmin, bmax, active ? act_col : IM_COL32(34, 41, 52, 255), 3.0f);
            dl->AddText(ImVec2(cx + 6.0f, cy + 1.0f), active ? IM_COL32(10, 12, 16, 255) : col_text_dim, txt);
            const bool hov = mouse_in_pane && (mouse.x >= bmin.x && mouse.x <= bmax.x &&
                                               mouse.y >= bmin.y && mouse.y <= bmax.y);
            if (hov && tip) {
                ImGui::SetTooltip("%s", tip);
            }
            return hov && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
        };
        if (draw_chip(area_min.x + 12.0f, y + 32.0f, "M", track.muted, IM_COL32(226, 102, 82, 255), "Mute")) {
            auto before = project.tracks;
            track.muted = !track.muted;
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Toggle Mute", before, project.tracks),
                project);
        }
        if (draw_chip(area_min.x + 36.0f, y + 32.0f, "L", track.locked, IM_COL32(226, 154, 58, 255), "Lock")) {
            auto before = project.tracks;
            track.locked = !track.locked;
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Toggle Lock", before, project.tracks),
                project);
        }
        if (draw_chip(area_min.x + 60.0f, y + 32.0f, "S", track.sync_locked, col_vid_border, "Sync-Lock")) {
            auto before = project.tracks;
            track.sync_locked = !track.sync_locked;
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Toggle Sync-Lock", before, project.tracks),
                project);
        }
        if (draw_chip(area_min.x + 92.0f, y + 32.0f, "^", false, col_vid_border, "Move Track Up")) {
            move_up_idx = ti;
        }
        if (draw_chip(area_min.x + 116.0f, y + 32.0f, "v", false, col_vid_border, "Move Track Down")) {
            move_down_idx = ti;
        }
        if (draw_chip(area_min.x + 140.0f, y + 32.0f, "x", false, IM_COL32(226, 82, 72, 255), "Delete Track")) {
            delete_track_idx = ti;
        }
        dl->PopClipRect();

        // Lane background clipped to pane
        dl->PushClipRect(ImVec2(timeline_x0, pane_y0), ImVec2(timeline_x0 + timeline_w, pane_y1), true);
        dl->AddRectFilled(ImVec2(timeline_x0, y), ImVec2(timeline_x0 + timeline_w, y_max),
                          (ti % 2 == 0) ? col_lane_a : col_lane_b);

        // Clip rectangles clipped to lane area (and pane)
        const float clip_top = std::max(y, pane_y0);
        const float clip_bot = std::min(y_max, pane_y1);
        dl->PushClipRect(ImVec2(timeline_x0, clip_top), ImVec2(timeline_x0 + timeline_w, clip_bot), true);
        for (const auto& clip : track.clips) {
            double anim_offset = 0.0;
            if (auto oit = state.clip_visual_offsets.find(clip.id);
                oit != state.clip_visual_offsets.end()) {
                const double p = std::clamp(
                    (anim_now - oit->second.start_time) / std::max(0.01, oit->second.duration),
                    0.0, 1.0);
                const double inv = 1.0 - p;
                anim_offset = oit->second.start_offset_sec * (inv * inv * inv); // smooth ease-out cubic
            }
            const double drag_dx_sec = drag_preview_start - drag_start_orig;
            double draw_start = clip.timeline_start + anim_offset;
            if (dragging_clip && !drag_copy_mode &&
                (drag_clip_id == clip.id || linked_selected.count(clip.id) > 0)) {
                draw_start = std::max(0.0, clip.timeline_start + drag_dx_sec);
            }
            const float x0 = timeline_x0 + static_cast<float>(draw_start * state.pixels_per_second) - state.scroll_x;
            const float x1 = timeline_x0 + static_cast<float>((draw_start + clip.duration()) * state.pixels_per_second) - state.scroll_x;
            if (x1 < timeline_x0 || x0 > timeline_x0 + timeline_w) {
                continue;
            }

            const ImVec2 cmin(x0 + 1.0f, y + 4.0f);
            const ImVec2 cmax(std::max(x0 + 5.0f, x1 - 1.0f), y_max - 4.0f);
            const bool is_sel = (state.selected_clip == clip.id ||
                                 state.second_selected_clip == clip.id ||
                                 linked_selected.count(clip.id) > 0);

            const bool is_gen = (clip.kind != core::ClipKind::Media);
            const bool is_fx = (clip.kind == core::ClipKind::AdjustmentLayer);
            const bool is_disabled = !clip.enabled;
            const bool has_clip_fx = is_fx || clip.blur_strength > 0.001f || clip.vignette_strength > 0.001f;
            const ImU32 fill = is_disabled
                                   ? IM_COL32(48, 52, 58, 210)
                                   : (is_fx
                                          ? IM_COL32(118, 46, 128, 255)
                                          : (is_gen
                                                 ? (clip.kind == core::ClipKind::SolidColor ? IM_COL32(62, 68, 82, 255)
                                                                                            : IM_COL32(78, 52, 122, 255))
                                                 : ((track.type == core::TrackType::Video) ? col_vid_fill : col_aud_fill)));
            const ImU32 border = is_sel ? col_selected
                                        : (is_disabled
                                               ? IM_COL32(96, 102, 112, 200)
                                               : (is_fx ? IM_COL32(236, 124, 245, 255)
                                                        : (is_gen ? IM_COL32(168, 124, 240, 255)
                                                                  : ((track.type == core::TrackType::Video) ? col_vid_border : col_aud_border))));

            dl->AddRectFilled(cmin, cmax, fill, 5.0f);
            if (is_fx) {
                // Distinct top FX band so adjustment layers stand out immediately
                dl->AddRectFilled(cmin, ImVec2(cmax.x, cmin.y + 4.0f),
                                  IM_COL32(236, 124, 245, 220), 4.0f, ImDrawFlags_RoundCornersTop);
            }

            if (track.type == core::TrackType::Video) {
                // Draw 10-second preview thumbnails tiled along the video clip
                if (thumbs) {
                    if (const auto* media = project.find_media(clip.media_id)) {
                        const float thumb_w = std::max(44.0f, (cmax.y - cmin.y) * (16.0f / 9.0f));
                        dl->PushClipRect(cmin, cmax, true);
                        for (float tx = cmin.x; tx < cmax.x; tx += thumb_w) {
                            const float u = std::clamp((tx - cmin.x) / std::max(1.0f, cmax.x - cmin.x), 0.0f, 1.0f);
                            const double src_t = core::is_still_image_path(media->path)
                                                     ? 0.0
                                                     : (clip.in_point + u * clip.duration());
                            const ImTextureID ttex = thumbs->get_or_request(media->path, src_t);
                            if (ttex != ImTextureID_Invalid) {
                                dl->AddImage(ttex, ImVec2(tx, cmin.y),
                                             ImVec2(std::min(cmax.x, tx + thumb_w), cmax.y),
                                             ImVec2(0, 0), ImVec2(1, 1),
                                             is_disabled ? IM_COL32(110, 114, 120, 95)
                                                         : IM_COL32(255, 255, 255, 190));
                            }
                        }
                        // Dark top bar for readable clip label
                        dl->AddRectFilled(cmin, ImVec2(cmax.x, cmin.y + 19.0f),
                                          IM_COL32(10, 14, 20, 185), 4.0f, ImDrawFlags_RoundCornersTop);
                        dl->PopClipRect();
                    }
                }

                // Draw amber diamond keyframe markers along the bottom edge of the video clip
                auto draw_clip_kf_markers = [&](const core::KeyframeTrack<float>& kt) {
                    for (const auto& kf : kt.keyframes()) {
                        const double tl_t = draw_start + kf.time;
                        const float kx = timeline_x0 + static_cast<float>(tl_t * state.pixels_per_second) - state.scroll_x;
                        const float ky = cmax.y - 7.0f;
                        if (kx < cmin.x || kx > cmax.x) continue;
                        const float r = 4.2f;
                        ImVec2 pts[4] = {{kx, ky - r}, {kx + r, ky}, {kx, ky + r}, {kx - r, ky}};
                        dl->AddConvexPolyFilled(pts, 4, IM_COL32(242, 166, 62, 240));
                        dl->AddPolyline(pts, 4, IM_COL32(255, 255, 255, 220), ImDrawFlags_Closed, 1.0f);
                        // Click a diamond marker to jump playhead to that keyframe
                        if (canvas_hovered && mouse_in_pane && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                            std::abs(mouse.x - kx) <= 6.0f && std::abs(mouse.y - ky) <= 6.0f) {
                            state.playhead = tl_t;
                            state.playhead_scrubbed = true;
                        }
                    }
                };
                draw_clip_kf_markers(clip.effects.pos_x);
                draw_clip_kf_markers(clip.effects.pos_y);
                draw_clip_kf_markers(clip.effects.scale_x);
                draw_clip_kf_markers(clip.effects.scale_y);
                draw_clip_kf_markers(clip.effects.rotation_deg);
                draw_clip_kf_markers(clip.effects.brightness);
                draw_clip_kf_markers(clip.effects.contrast);
                draw_clip_kf_markers(clip.effects.saturation);
                draw_clip_kf_markers(clip.effects.opacity);
            } else if (track.type == core::TrackType::Audio) {
                draw_audio_waveform(dl, cmin, cmax, clip, project.find_media(clip.media_id),
                                    track.volume, col_aud_wave);

                // DaVinci-style horizontal gain line directly across the waveform (0.0..2.0)
                const float gain_top = cmin.y + 16.0f;
                const float gain_bot = cmax.y - 4.0f;
                const float gain_norm = std::clamp(track.volume / 2.0f, 0.0f, 1.0f);
                const float gain_y = gain_bot - gain_norm * (gain_bot - gain_top);
                const bool over_gain = canvas_hovered && mouse_in_pane && !scrubbing && !dragging_clip &&
                                       !dragging_divider && mouse.x >= cmin.x && mouse.x <= cmax.x &&
                                       std::abs(mouse.y - gain_y) <= 5.5f;
                const ImU32 gain_col = (over_gain || (dragging_volume && drag_vol_track_id == track.id))
                                           ? IM_COL32(255, 255, 255, 255)
                                           : IM_COL32(255, 224, 150, 210);
                dl->AddLine(ImVec2(cmin.x + 2.0f, gain_y), ImVec2(cmax.x - 2.0f, gain_y),
                            gain_col, over_gain ? 2.5f : 1.5f);

                if (over_gain && !dragging_volume) {
                    const float db = (track.volume > 1e-4f) ? 20.0f * std::log10(track.volume) : -96.0f;
                    ImGui::SetTooltip("Track Volume: %.2fx (%.1f dB) — drag vertically",
                                      track.volume, db);
                    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                        dragging_volume = true;
                        drag_vol_track_id = track.id;
                        drag_vol_y_top = gain_top;
                        drag_vol_y_bot = gain_bot;
                        drag_vol_before = project.tracks;
                    }
                }
            }

            dl->AddRect(cmin, cmax, border, 5.0f, 0, is_sel ? 2.2f : 1.2f);

            // DaVinci-style Fade In / Fade Out corner shades + draggable handle dots
            {
                const float fi_px = std::clamp(static_cast<float>(clip.fade_in * state.pixels_per_second),
                                               0.0f, cmax.x - cmin.x);
                const float fo_px = std::clamp(static_cast<float>(clip.fade_out * state.pixels_per_second),
                                               0.0f, cmax.x - cmin.x);
                if (fi_px > 1.0f) {
                    dl->AddTriangleFilled(cmin, ImVec2(cmin.x + fi_px, cmin.y),
                                          ImVec2(cmin.x, cmax.y), IM_COL32(0, 0, 0, 120));
                    dl->AddLine(ImVec2(cmin.x, cmax.y), ImVec2(cmin.x + fi_px, cmin.y),
                                IM_COL32(255, 255, 255, 220), 1.5f);
                }
                if (fo_px > 1.0f) {
                    dl->AddTriangleFilled(ImVec2(cmax.x - fo_px, cmin.y), ImVec2(cmax.x, cmin.y),
                                          cmax, IM_COL32(0, 0, 0, 120));
                    dl->AddLine(ImVec2(cmax.x - fo_px, cmin.y), cmax,
                                IM_COL32(255, 255, 255, 220), 1.5f);
                }

                const ImVec2 h_in(cmin.x + fi_px + 5.0f, cmin.y + 6.0f);
                const ImVec2 h_out(cmax.x - fo_px - 5.0f, cmin.y + 6.0f);
                const bool over_in = canvas_hovered && mouse_in_pane && !scrubbing && !dragging_clip &&
                                     !dragging_volume && !dragging_divider &&
                                     std::abs(mouse.x - h_in.x) <= 7.0f &&
                                     std::abs(mouse.y - h_in.y) <= 7.0f;
                const bool over_out = canvas_hovered && mouse_in_pane && !scrubbing && !dragging_clip &&
                                      !dragging_volume && !dragging_divider && !over_in &&
                                      std::abs(mouse.x - h_out.x) <= 7.0f &&
                                      std::abs(mouse.y - h_out.y) <= 7.0f;
                const bool clip_hov = canvas_hovered && mouse_in_pane &&
                                      mouse.x >= cmin.x && mouse.x <= cmax.x &&
                                      mouse.y >= cmin.y && mouse.y <= cmax.y;
                if (clip_hov || clip.fade_in > 0.0 || over_in ||
                    (dragging_fade && !dragging_fade_is_out && drag_fade_clip_id == clip.id)) {
                    dl->AddCircleFilled(h_in, over_in ? 5.0f : 3.5f,
                                        over_in ? IM_COL32(62, 224, 240, 255)
                                                : IM_COL32(255, 255, 255, 210));
                }
                if (clip_hov || clip.fade_out > 0.0 || over_out ||
                    (dragging_fade && dragging_fade_is_out && drag_fade_clip_id == clip.id)) {
                    dl->AddCircleFilled(h_out, over_out ? 5.0f : 3.5f,
                                        over_out ? IM_COL32(62, 224, 240, 255)
                                                 : IM_COL32(255, 255, 255, 210));
                }
                if (over_in && !dragging_fade) {
                    ImGui::SetTooltip("Fade In: %.2fs — drag horizontally", clip.fade_in);
                    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                        dragging_fade = true;
                        dragging_fade_is_out = false;
                        drag_fade_clip_id = clip.id;
                        drag_fade_clip_x0 = cmin.x;
                        drag_fade_clip_x1 = cmax.x;
                        drag_fade_before = project.tracks;
                    }
                } else if (over_out && !dragging_fade) {
                    ImGui::SetTooltip("Fade Out: %.2fs — drag horizontally", clip.fade_out);
                    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                        dragging_fade = true;
                        dragging_fade_is_out = true;
                        drag_fade_clip_id = clip.id;
                        drag_fade_clip_x0 = cmin.x;
                        drag_fade_clip_x1 = cmax.x;
                        drag_fade_before = project.tracks;
                    }
                }
            }

            // Clip label & optional link badge
            if (cmax.x - cmin.x > 28.0f) {
                dl->PushClipRect(cmin, cmax, true);
                float label_x = cmin.x + 6.0f;
                if (has_clip_fx && cmax.x - cmin.x > 46.0f) {
                    const ImVec2 bmin(label_x, cmin.y + 3.0f);
                    const ImVec2 bmax(label_x + 22.0f, cmin.y + 17.0f);
                    dl->AddRectFilled(bmin, bmax, IM_COL32(216, 86, 232, 235), 3.0f);
                    dl->AddText(ImVec2(bmin.x + 4.0f, bmin.y - 0.5f),
                                IM_COL32(255, 250, 255, 255), "FX");
                    label_x += 27.0f;
                }
                std::string title =
                    clip.linked_clip.has_value() ? ("[L] " + clip.label) : clip.label;
                if (is_disabled) {
                    title = "[OFF] " + title;
                } else if (clip.speed <= 1e-4f) {
                    title += " [FREEZE]";
                } else if (std::abs(clip.speed - 1.0f) > 0.01f || clip.reversed) {
                    char sp_b[24]{};
                    std::snprintf(sp_b, sizeof(sp_b), " [%s%.2gx]", clip.reversed ? "-" : "", clip.speed);
                    title += sp_b;
                }
                dl->AddText(ImVec2(label_x, cmin.y + 3.0f),
                            is_disabled ? IM_COL32(150, 156, 166, 200) : col_text,
                            title.c_str());
                dl->PopClipRect();
            }

            if (state.show_overlap_indicator) {
                if (auto ovit = clip_overlaps.find(clip.id); ovit != clip_overlaps.end()) {
                    for (const auto& ov : ovit->second) {
                        const float ox0 = std::max(cmin.x, timeline_x0 + static_cast<float>(ov.start * state.pixels_per_second) - state.scroll_x);
                        const float ox1 = std::min(cmax.x, timeline_x0 + static_cast<float>(ov.end * state.pixels_per_second) - state.scroll_x);
                        if (ox1 - ox0 < 1.0f) continue;

                        const ImVec2 omin(ox0, cmin.y);
                        const ImVec2 omax(ox1, cmax.y);
                        // Bright translucent red fill + diagonal hazard stripes + crisp red outline
                        dl->AddRectFilled(omin, omax, IM_COL32(224, 38, 38, 170), 3.0f);
                        dl->PushClipRect(omin, omax, true);
                        const float h = omax.y - omin.y;
                        for (float sx = omin.x - h; sx < omax.x + h; sx += 10.0f) {
                            dl->AddLine(ImVec2(sx, omax.y), ImVec2(sx + h, omin.y),
                                        IM_COL32(255, 110, 110, 95), 1.5f);
                        }
                        dl->PopClipRect();
                        dl->AddRect(omin, omax, IM_COL32(255, 78, 78, 255), 3.0f, 0, 1.5f);

                        if (canvas_hovered && mouse_in_pane && tooltips_enabled() &&
                            mouse.x >= omin.x && mouse.x <= omax.x &&
                            mouse.y >= omin.y && mouse.y <= omax.y) {
                            const double ov_dur = ov.end - ov.start;
                            if (ov.is_linked_propagation) {
                                ImGui::SetTooltip(
                                    "Linked Clip Overlap\n"
                                    "A linked clip on %s is overlapping:\n"
                                    "  '%s'  &  '%s'\n"
                                    "Range: %.2f s - %.2f s (%.2f s)",
                                    ov.track_name.c_str(), ov.clip_a.c_str(), ov.clip_b.c_str(),
                                    ov.start, ov.end, ov_dur);
                            } else {
                                ImGui::SetTooltip(
                                    "Clip Overlap on %s\n"
                                    "  '%s'  &  '%s'\n"
                                    "Range: %.2f s - %.2f s (%.2f s)",
                                    ov.track_name.c_str(), ov.clip_a.c_str(), ov.clip_b.c_str(),
                                    ov.start, ov.end, ov_dur);
                            }
                        }
                    }
                }
            }

            // Green transition bars (In / Out) with draggable resize handles.
            // Holding Shift while dragging extends/shrinks BOTH sides of the cut symmetrically.
            bool over_trans_hit = false;
            if (track.type == core::TrackType::Video) {
                auto trans_short_name = [](core::TransitionKind tk) -> const char* {
                    switch (tk) {
                    case core::TransitionKind::CrossDissolve: return "Cross";
                    case core::TransitionKind::DipToBlack: return "Black";
                    case core::TransitionKind::DipToWhite: return "White";
                    default: return "";
                    }
                };
                auto draw_trans_bar = [&](bool is_in, core::TransitionKind tk, double dur_sec) {
                    if (tk == core::TransitionKind::None || dur_sec <= 0.01) return;
                    const float tpx = std::clamp(static_cast<float>(dur_sec * state.pixels_per_second),
                                                 4.0f, std::max(4.0f, cmax.x - cmin.x));
                    const ImVec2 tmin = is_in ? ImVec2(cmin.x, cmin.y) : ImVec2(cmax.x - tpx, cmin.y);
                    const ImVec2 tmax = is_in ? ImVec2(cmin.x + tpx, cmax.y) : ImVec2(cmax.x, cmax.y);

                    // Translucent green fill + diagonal fade ramp + crisp green border
                    dl->AddRectFilled(tmin, tmax, IM_COL32(46, 204, 113, 125), 3.0f);
                    if (is_in) {
                        dl->AddLine(ImVec2(tmin.x, tmax.y - 2.0f), ImVec2(tmax.x, tmin.y + 2.0f),
                                    IM_COL32(150, 255, 190, 220), 1.8f);
                    } else {
                        dl->AddLine(ImVec2(tmin.x, tmin.y + 2.0f), ImVec2(tmax.x, tmax.y - 2.0f),
                                    IM_COL32(150, 255, 190, 220), 1.8f);
                    }
                    dl->AddRect(tmin, tmax, IM_COL32(82, 238, 146, 255), 3.0f, 0, 1.5f);
                    if (tpx >= 40.0f) {
                        char tbuf[48]{};
                        std::snprintf(tbuf, sizeof(tbuf), "%s %.1fs", trans_short_name(tk), dur_sec);
                        dl->PushClipRect(tmin, tmax, true);
                        dl->AddText(ImVec2(tmin.x + 5.0f, (tmin.y + tmax.y) * 0.5f - 7.0f),
                                    IM_COL32(235, 255, 240, 255), tbuf);
                        dl->PopClipRect();
                    }

                    // Draggable inner edge handle to extend / shrink transition
                    const float hx = is_in ? tmax.x : tmin.x;
                    const bool over_h = canvas_hovered && mouse_in_pane && !track.locked && !scrubbing &&
                                        !dragging_volume && !dragging_divider && !dragging_fade &&
                                        !dragging_clip && !dragging_edge && !dragging_trans &&
                                        std::abs(mouse.x - hx) <= 6.5f &&
                                        mouse.y >= tmin.y && mouse.y <= tmax.y;
                    if (over_h) {
                        over_trans_hit = true;
                        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                        dl->AddRectFilled(ImVec2(hx - 2.5f, tmin.y + 2.0f),
                                          ImVec2(hx + 2.5f, tmax.y - 2.0f),
                                          IM_COL32(190, 255, 210, 255), 1.5f);
                        if (tooltips_enabled()) {
                            ImGui::SetTooltip("%s Transition (%.2fs)\nDrag to resize  •  Hold Shift to resize both sides of the cut",
                                              trans_short_name(tk), dur_sec);
                        }
                        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                            any_clip_clicked = true;
                            dragging_trans = true;
                            dragging_trans_is_in = is_in;
                            drag_trans_clip_id = clip.id;
                            drag_trans_orig_dur = dur_sec;
                            drag_trans_mouse_x0 = mouse.x;
                            drag_trans_before = project.tracks;
                            drag_trans_partner_id = 0;
                            drag_trans_partner_orig_dur = 0.0;
                            // Find paired clip across the cut (if any) for Shift symmetric resize
                            for (const auto& pc : track.clips) {
                                if (pc.id == clip.id) continue;
                                if (is_in && std::abs(pc.timeline_end() - clip.timeline_start) <= 0.15 &&
                                    pc.transition_out != core::TransitionKind::None) {
                                    drag_trans_partner_id = pc.id;
                                    drag_trans_partner_orig_dur = pc.transition_out_dur;
                                    break;
                                } else if (!is_in && std::abs(pc.timeline_start - clip.timeline_end()) <= 0.15 &&
                                           pc.transition_in != core::TransitionKind::None) {
                                    drag_trans_partner_id = pc.id;
                                    drag_trans_partner_orig_dur = pc.transition_in_dur;
                                    break;
                                }
                            }
                            state.selected_clip = clip.id;
                        }
                    }
                };
                draw_trans_bar(true, clip.transition_in, clip.transition_in_dur);
                draw_trans_bar(false, clip.transition_out, clip.transition_out_dur);
            }

            // Left / Right edge trim & extend handles (all clip types: video, audio, image, text, FX)
            constexpr float kEdgeHit = 7.0f;
            bool over_edge_hit = false;
            if (!over_trans_hit && canvas_hovered && mouse_in_pane && !track.locked && !scrubbing &&
                !dragging_volume && !dragging_divider && !dragging_fade && !dragging_clip &&
                !dragging_edge && !dragging_trans && (cmax.x - cmin.x) >= 18.0f &&
                mouse.y >= cmin.y && mouse.y <= cmax.y) {
                const bool on_left = (mouse.x >= cmin.x && mouse.x <= cmin.x + kEdgeHit);
                const bool on_right = (mouse.x >= cmax.x - kEdgeHit && mouse.x <= cmax.x);
                if (on_left || on_right) {
                    over_edge_hit = true;
                    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                    const float ex = on_left ? cmin.x : (cmax.x - 3.0f);
                    dl->AddRectFilled(ImVec2(ex, cmin.y + 2.0f), ImVec2(ex + 3.0f, cmax.y - 2.0f),
                                      IM_COL32(240, 248, 255, 220), 1.5f);
                    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                        any_clip_clicked = true;
                        dragging_edge = true;
                        dragging_edge_is_right = on_right;
                        drag_edge_clip_id = clip.id;
                        drag_edge_orig_start = clip.timeline_start;
                        drag_edge_orig_end = clip.timeline_end();
                        drag_edge_last_mx = mouse.x;
                        drag_edge_accum_delta = 0.0;
                        drag_edge_before = project.tracks;
                        drag_edge_group.clear();
                        const auto lg = collect_linked_group(project, clip.id);
                        for (const auto& tr : project.tracks) {
                            if (tr.locked) continue;
                            for (const auto& gc : tr.clips) {
                                if (lg.count(gc.id) > 0) {
                                    drag_edge_group.push_back({gc.id, gc.timeline_start, gc.in_point, gc.out_point});
                                }
                            }
                        }
                        state.selected_clips.clear();
                        state.selected_clips.insert(clip.id);
                        state.selected_clip = clip.id;
                        state.second_selected_clip.reset();
                    }
                }
            }

            // Click to select & begin drag-to-move (Shift+click toggles unlimited multi-selection)
            if (!over_trans_hit && !over_edge_hit && !dragging_edge && !dragging_trans &&
                canvas_hovered && mouse_in_pane && !scrubbing && !dragging_volume &&
                !dragging_divider && !dragging_fade && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                mouse.x >= cmin.x && mouse.x <= cmax.x &&
                mouse.y >= cmin.y && mouse.y <= cmax.y) {
                any_clip_clicked = true;
                if (ImGui::GetIO().KeyShift) {
                    if (state.selected_clip.has_value()) {
                        state.selected_clips.insert(*state.selected_clip);
                    }
                    if (state.selected_clips.count(clip.id) > 0) {
                        state.selected_clips.erase(clip.id);
                        if (state.selected_clip == clip.id) {
                            state.selected_clip = state.selected_clips.empty()
                                                      ? std::nullopt
                                                      : std::optional<core::ClipId>(*state.selected_clips.begin());
                        }
                    } else {
                        state.selected_clips.insert(clip.id);
                        state.selected_clip = clip.id;
                    }
                    state.second_selected_clip.reset();
                    for (const core::ClipId sid : state.selected_clips) {
                        if (state.selected_clip.has_value() && sid != *state.selected_clip) {
                            state.second_selected_clip = sid;
                            break;
                        }
                    }
                } else {
                    const bool keep_multi = (state.selected_clips.size() > 1 &&
                                             state.selected_clips.count(clip.id) > 0);
                    if (!keep_multi) {
                        state.selected_clips.clear();
                        state.selected_clips.insert(clip.id);
                        state.second_selected_clip.reset();
                    }
                    state.selected_clip = clip.id;
                    if (!track.locked) {
                        dragging_clip = true;
                        drag_copy_mode = ImGui::GetIO().KeyAlt;
                        drag_clip_id = clip.id;
                        drag_start_orig = clip.timeline_start;
                        drag_clip_dur = clip.duration();
                        drag_preview_start = clip.timeline_start;
                        drag_mouse_x0 = mouse.x;
                    }
                }
            }
            // Right-click on clip opens context menu
            if (canvas_hovered && mouse_in_pane && ImGui::IsMouseClicked(ImGuiMouseButton_Right) &&
                mouse.x >= cmin.x && mouse.x <= cmax.x &&
                mouse.y >= cmin.y && mouse.y <= cmax.y) {
                ctx_clip_id = clip.id;
                if (state.selected_clips.count(clip.id) == 0 && state.selected_clip != clip.id) {
                    state.clear_selection();
                    state.selected_clips.insert(clip.id);
                    state.selected_clip = clip.id;
                }
                ImGui::OpenPopup("##clip_ctx_menu");
            }
        }
        dl->PopClipRect();
        dl->PopClipRect();
    };

    // Draw Video tracks (bottom-aligned above divider so V1 is right above divider)
    float vy = div_y0 - 2.0f - video_content_h + state.video_scroll_y;
    for (size_t ti : video_indices) {
        draw_track_row(ti, vy, body_y0, div_y0);
        vy += kTrackHeight + kTrackGap;
    }

    // Draw Audio tracks (top-aligned below divider so A1 is right below divider)
    float ay = audio_y0 + 2.0f - state.audio_scroll_y;
    for (size_t ti : audio_indices) {
        draw_track_row(ti, ay, audio_y0, audio_y1);
        ay += kTrackHeight + kTrackGap;
    }

    // Clicking / dragging empty space in the timeline lane area deselects or starts marquee box selection.
    const bool mouse_in_lanes =
        mouse.x >= timeline_x0 && mouse.x <= timeline_x0 + timeline_w &&
        mouse.y >= body_y0 && mouse.y <= audio_y1;
    if (canvas_hovered && mouse_in_lanes && !any_clip_clicked && !over_divider &&
        !scrubbing && !dragging_clip && !dragging_volume && !dragging_divider &&
        !dragging_fade && !dragging_edge && !dragging_trans && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        if (!ImGui::GetIO().KeyShift) {
            state.clear_selection();
        }
        marquee_active = true;
        marquee_p0 = mouse;
        marquee_p1 = mouse;
    }
    if (marquee_active) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            marquee_p1 = mouse;
            const ImVec2 rmin(std::min(marquee_p0.x, marquee_p1.x), std::min(marquee_p0.y, marquee_p1.y));
            const ImVec2 rmax(std::max(marquee_p0.x, marquee_p1.x), std::max(marquee_p0.y, marquee_p1.y));
            if (rmax.x - rmin.x > 4.0f || rmax.y - rmin.y > 4.0f) {
                dl->AddRectFilled(rmin, rmax, IM_COL32(62, 184, 204, 42), 2.0f);
                dl->AddRect(rmin, rmax, IM_COL32(62, 184, 204, 210), 2.0f, 0, 1.2f);
            }
        } else {
            const ImVec2 rmin(std::min(marquee_p0.x, marquee_p1.x), std::min(marquee_p0.y, marquee_p1.y));
            const ImVec2 rmax(std::max(marquee_p0.x, marquee_p1.x), std::max(marquee_p0.y, marquee_p1.y));
            if (rmax.x - rmin.x > 6.0f || rmax.y - rmin.y > 6.0f) {
                auto check_pane = [&](const std::vector<size_t>& indices, float start_y) {
                    float ry = start_y;
                    for (size_t ti : indices) {
                        const auto& tr = project.tracks[ti];
                        const float ry1 = ry + kTrackHeight;
                        if (ry1 >= rmin.y && ry <= rmax.y) {
                            for (const auto& c : tr.clips) {
                                const float cx0 = timeline_x0 + static_cast<float>(c.timeline_start * state.pixels_per_second) - state.scroll_x;
                                const float cx1 = timeline_x0 + static_cast<float>(c.timeline_end() * state.pixels_per_second) - state.scroll_x;
                                if (cx1 >= rmin.x && cx0 <= rmax.x) {
                                    state.selected_clips.insert(c.id);
                                    if (!state.selected_clip.has_value()) {
                                        state.selected_clip = c.id;
                                    }
                                }
                            }
                        }
                        ry += kTrackHeight + kTrackGap;
                    }
                };
                check_pane(video_indices, div_y0 - 2.0f - video_content_h + state.video_scroll_y);
                check_pane(audio_indices, audio_y0 + 2.0f - state.audio_scroll_y);
            }
            marquee_active = false;
        }
    }

    // Right-click clip context menu popup
    if (ImGui::BeginPopup("##clip_ctx_menu")) {
        auto ctx_loc = project.find_clip(ctx_clip_id);
        const bool is_on = ctx_loc.clip ? ctx_loc.clip->enabled : true;
        if (ImGui::MenuItem("Split at Playhead", "S")) action_split(project, commands, state);
        if (ImGui::MenuItem(is_on ? "Disable Clip(s)" : "Enable Clip(s)", "D")) {
            action_toggle_disable(project, commands, state);
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Copy", "Ctrl+C")) action_copy_clips(project, state);
        if (ImGui::MenuItem("Cut", "Ctrl+X")) action_cut_clips(project, commands, state);
        if (ImGui::MenuItem("Paste at Playhead", "Ctrl+V", false, !g_clip_clipboard.empty())) {
            action_paste_clips(project, commands, state);
        }
        if (ImGui::MenuItem("Paste Attributes", "Ctrl+Shift+V", false, !g_clip_clipboard.empty())) {
            action_paste_attributes(project, commands, state);
        }
        if (ImGui::MenuItem("Duplicate", "Ctrl+D")) action_duplicate_clips(project, commands, state);
        ImGui::Separator();
        if (ImGui::MenuItem("Link / Unlink", "L")) action_toggle_link(project, commands, state);
        if (ImGui::BeginMenu("Speed")) {
            auto set_sp = [&](float sp, bool rev) {
                auto before = project.tracks;
                const auto targets = collect_selected_and_linked(project, state);
                for (auto& tr : project.tracks) {
                    if (tr.locked) continue;
                    for (auto& c : tr.clips) {
                        if (targets.count(c.id) > 0) {
                            c.set_speed_and_rescale(sp);
                            if (rev) c.reversed = !c.reversed;
                        }
                    }
                }
                commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Change Speed", before, project.tracks), project);
            };
            if (ImGui::MenuItem("0.25x")) set_sp(0.25f, false);
            if (ImGui::MenuItem("0.5x")) set_sp(0.5f, false);
            if (ImGui::MenuItem("1.0x (Normal)")) set_sp(1.0f, false);
            if (ImGui::MenuItem("2.0x")) set_sp(2.0f, false);
            if (ImGui::MenuItem("4.0x")) set_sp(4.0f, false);
            if (ImGui::MenuItem("Freeze Frame")) set_sp(0.0f, false);
            ImGui::Separator();
            if (ImGui::MenuItem("Toggle Reverse")) {
                auto before = project.tracks;
                const auto targets = collect_selected_and_linked(project, state);
                for (auto& tr : project.tracks) {
                    if (tr.locked) continue;
                    for (auto& c : tr.clips) {
                        if (targets.count(c.id) > 0) c.reversed = !c.reversed;
                    }
                }
                commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Toggle Reverse", before, project.tracks), project);
            }
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Reset Transform")) {
            auto before = project.tracks;
            for (const auto cid : collect_selected_and_linked(project, state)) {
                if (auto l = project.find_clip(cid); l.clip) {
                    l.clip->effects.pos_x.set_default(0.0f);
                    l.clip->effects.pos_y.set_default(0.0f);
                    l.clip->effects.scale_x.set_default(1.0f);
                    l.clip->effects.scale_y.set_default(1.0f);
                    l.clip->effects.rotation_deg.set_default(0.0f);
                }
            }
            commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Reset Transform", before, project.tracks), project);
        }
        if (ImGui::MenuItem("Reset Crop")) {
            auto before = project.tracks;
            for (const auto cid : collect_selected_and_linked(project, state)) {
                if (auto l = project.find_clip(cid); l.clip) {
                    l.clip->crop_left = l.clip->crop_right = l.clip->crop_top = l.clip->crop_bottom = l.clip->crop_feather = 0.0f;
                }
            }
            commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Reset Crop", before, project.tracks), project);
        }
        if (ImGui::MenuItem("Remove FX")) {
            auto before = project.tracks;
            for (const auto cid : collect_selected_and_linked(project, state)) {
                if (auto l = project.find_clip(cid); l.clip) {
                    l.clip->blur_strength = 0.0f;
                    l.clip->vignette_strength = 0.0f;
                }
            }
            commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Remove FX", before, project.tracks), project);
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Delete", "Backspace")) action_delete(project, commands, state, false);
        if (ImGui::MenuItem("Ripple Delete", "Delete")) action_delete(project, commands, state, true);
        ImGui::EndPopup();
    }

    // Draw resizable Video / Audio divider bar
    const ImU32 div_col = (over_divider || dragging_divider)
                              ? IM_COL32(62, 184, 204, 255)
                              : IM_COL32(52, 63, 80, 255);
    dl->AddRectFilled(ImVec2(area_min.x, div_y0), ImVec2(canvas_max.x, div_y1), div_col);
    const float grip_cx = timeline_x0 + timeline_w * 0.5f;
    dl->AddLine(ImVec2(grip_cx - 24.0f, div_y0 + kDividerH * 0.5f),
                ImVec2(grip_cx + 24.0f, div_y0 + kDividerH * 0.5f),
                IM_COL32(220, 232, 244, 180), 1.0f);

    if (dragging_edge) {
        constexpr double kMinDur = 0.10;
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            const bool precise = ImGui::GetIO().KeyShift;
            const double dx_sec = static_cast<double>(mouse.x - drag_edge_last_mx) /
                                  std::max(0.05, static_cast<double>(state.pixels_per_second));
            drag_edge_last_mx = mouse.x;
            drag_edge_accum_delta += dx_sec * (precise ? 0.1 : 1.0);

            const double base_edge = dragging_edge_is_right ? drag_edge_orig_end : drag_edge_orig_start;
            const double raw_t = std::max(0.0, base_edge + drag_edge_accum_delta);
            // Bypass snapping when Shift is held for exact 0.1x fine adjustment
            const double target_t = precise ? raw_t : snap_time(raw_t, drag_edge_clip_id, true);
            const double req_delta = target_t - base_edge;

            // Clamp delta consistently across all clips in the linked group
            double eff_delta = req_delta;
            for (const auto& eo : drag_edge_group) {
                const auto loc = project.find_clip(eo.id);
                if (!loc.clip) continue;
                const auto* media = project.find_media(loc.clip->media_id);
                const bool is_free_extend =
                    loc.clip->is_generator() || !media || core::is_still_image_path(media->path);
                const double orig_dur = eo.out_pt - eo.in_pt;

                if (!dragging_edge_is_right) {
                    // Left edge: don't go below timeline 0 or shrink below kMinDur
                    eff_delta = std::max(eff_delta, -eo.start);
                    eff_delta = std::min(eff_delta, orig_dur - kMinDur);
                    if (!is_free_extend) {
                        // Video/audio: can only extend left down to source in_point == 0.0
                        eff_delta = std::max(eff_delta, -eo.in_pt);
                    }
                } else {
                    // Right edge: don't shrink below kMinDur
                    eff_delta = std::max(eff_delta, kMinDur - orig_dur);
                    if (!is_free_extend && media->duration > 0.0) {
                        // Video/audio: can only extend right up to media->duration
                        eff_delta = std::min(eff_delta, media->duration - eo.out_pt);
                    }
                }
            }

            double disp_dur = 0.0;
            for (const auto& eo : drag_edge_group) {
                auto loc = project.find_clip(eo.id);
                if (!loc.clip) continue;
                const auto* media = project.find_media(loc.clip->media_id);
                const bool is_free_extend =
                    loc.clip->is_generator() || !media || core::is_still_image_path(media->path);
                if (!dragging_edge_is_right) {
                    loc.clip->timeline_start = std::max(0.0, eo.start + eff_delta);
                    if (is_free_extend) {
                        loc.clip->out_point = std::max(loc.clip->in_point + kMinDur, eo.out_pt - eff_delta);
                    } else {
                        loc.clip->in_point = std::max(0.0, eo.in_pt + eff_delta);
                    }
                } else {
                    loc.clip->out_point = std::max(loc.clip->in_point + kMinDur, eo.out_pt + eff_delta);
                }
                if (eo.id == drag_edge_clip_id) {
                    disp_dur = loc.clip->duration();
                }
            }
            ImGui::SetTooltip("%s: %+.3fs  (Dur %.3fs)%s",
                              dragging_edge_is_right ? "Trim Out" : "Trim In",
                              eff_delta, disp_dur,
                              precise ? "  [0.1x Shift]" : "");
        } else {
            // Finalize & commit undoable snapshot
            for (auto& tr : project.tracks) {
                tr.sort_clips();
            }
            bool changed = false;
            if (drag_edge_before.size() == project.tracks.size()) {
                for (size_t ti = 0; ti < project.tracks.size() && !changed; ++ti) {
                    const auto& bt = drag_edge_before[ti].clips;
                    const auto& at = project.tracks[ti].clips;
                    if (bt.size() != at.size()) { changed = true; break; }
                    for (size_t ci = 0; ci < bt.size(); ++ci) {
                        if (std::abs(bt[ci].timeline_start - at[ci].timeline_start) > 1e-4 ||
                            std::abs(bt[ci].in_point - at[ci].in_point) > 1e-4 ||
                            std::abs(bt[ci].out_point - at[ci].out_point) > 1e-4) {
                            changed = true;
                            break;
                        }
                    }
                }
            } else {
                changed = true;
            }
            if (changed) {
                commands.execute(
                    std::make_unique<core::ProjectSnapshotCommand>(
                        dragging_edge_is_right ? "Trim Clip Right Edge" : "Trim Clip Left Edge",
                        drag_edge_before, project.tracks),
                    project);
            }
            dragging_edge = false;
            drag_edge_before.clear();
            drag_edge_group.clear();
        }
    }

    if (dragging_fade) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (auto loc = project.find_clip(drag_fade_clip_id); loc.clip) {
                const double dur = loc.clip->duration();
                if (!dragging_fade_is_out) {
                    const double sec = std::clamp(
                        static_cast<double>(mouse.x - drag_fade_clip_x0) / state.pixels_per_second,
                        0.0, dur);
                    loc.clip->fade_in = sec;
                    ImGui::SetTooltip("Fade In: %.2fs", sec);
                } else {
                    const double sec = std::clamp(
                        static_cast<double>(drag_fade_clip_x1 - mouse.x) / state.pixels_per_second,
                        0.0, dur);
                    loc.clip->fade_out = sec;
                    ImGui::SetTooltip("Fade Out: %.2fs", sec);
                }
            }
        } else {
            if (!drag_fade_before.empty()) {
                commands.execute(
                    std::make_unique<core::ProjectSnapshotCommand>(
                        dragging_fade_is_out ? "Edit Fade Out" : "Edit Fade In",
                        drag_fade_before, project.tracks),
                    project);
                drag_fade_before.clear();
            }
            dragging_fade = false;
        }
    }

    if (dragging_volume) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (auto* t = project.find_track(drag_vol_track_id)) {
                const float norm = std::clamp(
                    (drag_vol_y_bot - mouse.y) / std::max(1.0f, drag_vol_y_bot - drag_vol_y_top),
                    0.0f, 1.0f);
                t->volume = norm * 2.0f;
                const float db = (t->volume > 1e-4f) ? 20.0f * std::log10(t->volume) : -96.0f;
                ImGui::SetTooltip("Volume: %.2fx (%.1f dB)", t->volume, db);
            }
        } else {
            if (!drag_vol_before.empty()) {
                commands.execute(
                    std::make_unique<core::ProjectSnapshotCommand>(
                        "Track Volume", drag_vol_before, project.tracks),
                    project);
                drag_vol_before.clear();
            }
            dragging_volume = false;
        }
    }

    if (dragging_trans) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            const double dx_sec = static_cast<double>(mouse.x - drag_trans_mouse_x0) / std::max(1.0f, state.pixels_per_second);
            const double delta = dragging_trans_is_in ? dx_sec : -dx_sec;
            const bool sym = ImGui::GetIO().KeyShift;
            auto loc = project.find_clip(drag_trans_clip_id);
            if (loc.clip) {
                const double new_dur = std::clamp(drag_trans_orig_dur + delta, 0.05, std::max(0.05, loc.clip->duration()));
                if (dragging_trans_is_in) {
                    loc.clip->transition_in_dur = new_dur;
                } else {
                    loc.clip->transition_out_dur = new_dur;
                }
            }
            if (sym && drag_trans_partner_id != 0) {
                auto ploc = project.find_clip(drag_trans_partner_id);
                if (ploc.clip) {
                    const double p_new = std::clamp(drag_trans_partner_orig_dur + delta, 0.05, std::max(0.05, ploc.clip->duration()));
                    if (dragging_trans_is_in) {
                        ploc.clip->transition_out_dur = p_new;
                    } else {
                        ploc.clip->transition_in_dur = p_new;
                    }
                }
            }
            if (tooltips_enabled()) {
                ImGui::SetTooltip(sym ? "Symmetric resize (Shift): extending both sides of cut"
                                      : "Resize transition (hold Shift for both sides)");
            }
        } else {
            dragging_trans = false;
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>(
                    "Resize Transition", drag_trans_before, project.tracks),
                project);
            drag_trans_before.clear();
            drag_trans_partner_id = 0;
        }
    }

    if (dragging_clip) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            const double dx_sec = static_cast<double>(mouse.x - drag_mouse_x0) / state.pixels_per_second;
            double raw_start = std::max(0.0, drag_start_orig + dx_sec);
            // Snap either start edge or end edge to nearby clip edges / playhead
            const double snapped_start = snap_time(raw_start, drag_clip_id, true);
            if (active_snap_line.has_value()) {
                raw_start = snapped_start;
            } else {
                const double snapped_end = snap_time(raw_start + drag_clip_dur, drag_clip_id, true);
                if (active_snap_line.has_value()) {
                    raw_start = std::max(0.0, snapped_end - drag_clip_dur);
                }
            }
            drag_preview_start = raw_start;
            if (ImGui::GetIO().KeyAlt) {
                drag_copy_mode = true;
            }
            if (drag_copy_mode) {
                const float gx0 = timeline_x0 + static_cast<float>(drag_preview_start * state.pixels_per_second) - state.scroll_x;
                const float gx1 = gx0 + static_cast<float>(drag_clip_dur * state.pixels_per_second);
                dl->AddLine(ImVec2(gx0, body_y0), ImVec2(gx0, audio_y1), IM_COL32(92, 224, 148, 220), 2.0f);
                dl->AddRectFilled(ImVec2(std::max(timeline_x0, gx0), body_y0 + 4.0f),
                                  ImVec2(std::max(timeline_x0 + 58.0f, std::min(timeline_x0 + timeline_w, gx1)), body_y0 + 24.0f),
                                  IM_COL32(42, 162, 98, 195), 4.0f);
                dl->AddText(ImVec2(std::max(timeline_x0, gx0) + 6.0f, body_y0 + 6.0f),
                            IM_COL32(240, 255, 245, 255), "+ Copy");
            }

            // Vertical drag target: move clip to another same-type track OR auto-create a new track
            const auto dloc = project.find_clip(drag_clip_id);
            if (dloc.clip && dloc.track) {
                const bool is_vid = (dloc.track->type == core::TrackType::Video);
                const float v_top_y = div_y0 - 2.0f - video_content_h + state.video_scroll_y;
                const float a_bot_y = audio_y0 + 2.0f - state.audio_scroll_y + audio_content_h;
                if (is_vid && mouse.y >= body_y0 && mouse.y < std::min(div_y0, v_top_y)) {
                    dl->AddRectFilled(ImVec2(timeline_x0, body_y0),
                                      ImVec2(timeline_x0 + timeline_w, std::min(div_y0, body_y0 + kTrackHeight)),
                                      IM_COL32(62, 184, 204, 55), 4.0f);
                    dl->AddRect(ImVec2(timeline_x0, body_y0),
                                ImVec2(timeline_x0 + timeline_w, std::min(div_y0, body_y0 + kTrackHeight)),
                                IM_COL32(62, 184, 204, 220), 4.0f, 0, 1.5f);
                    dl->AddText(ImVec2(timeline_x0 + 12.0f, body_y0 + 8.0f),
                                IM_COL32(220, 245, 250, 245), "+ Drop to create New Video Track");
                } else if (!is_vid && mouse.y > a_bot_y && mouse.y <= audio_y1) {
                    const float ny0 = std::max(audio_y0, a_bot_y);
                    const float ny1 = std::min(audio_y1, ny0 + kTrackHeight);
                    dl->AddRectFilled(ImVec2(timeline_x0, ny0),
                                      ImVec2(timeline_x0 + timeline_w, ny1),
                                      IM_COL32(226, 154, 58, 55), 4.0f);
                    dl->AddRect(ImVec2(timeline_x0, ny0),
                                ImVec2(timeline_x0 + timeline_w, ny1),
                                IM_COL32(226, 154, 58, 220), 4.0f, 0, 1.5f);
                    dl->AddText(ImVec2(timeline_x0 + 12.0f, ny0 + 8.0f),
                                IM_COL32(252, 236, 206, 245), "+ Drop to create New Audio Track");
                } else if (is_vid && mouse.y >= body_y0 && mouse.y < div_y0) {
                    float ty = v_top_y;
                    for (size_t idx = 0; idx < video_indices.size(); ++idx) {
                        const size_t ti = video_indices[idx];
                        const float y_hi = (idx + 1 == video_indices.size())
                                               ? div_y0
                                               : (ty + kTrackHeight + kTrackGap);
                        if (mouse.y >= ty && mouse.y < y_hi &&
                            !project.tracks[ti].locked &&
                            project.tracks[ti].id != dloc.track->id) {
                            const float ry0 = std::max(body_y0, ty + 2.0f);
                            const float ry1 = std::min(div_y0, ty + kTrackHeight - 2.0f);
                            dl->AddRectFilled(ImVec2(timeline_x0, ry0),
                                              ImVec2(timeline_x0 + timeline_w, ry1),
                                              IM_COL32(62, 184, 204, 38), 4.0f);
                            dl->AddRect(ImVec2(timeline_x0, ry0),
                                        ImVec2(timeline_x0 + timeline_w, ry1),
                                        IM_COL32(62, 184, 204, 200), 4.0f, 0, 1.5f);
                            const float gx0 = std::max(timeline_x0,
                                timeline_x0 + static_cast<float>(drag_preview_start * state.pixels_per_second) - state.scroll_x);
                            const float gx1 = std::min(timeline_x0 + timeline_w,
                                timeline_x0 + static_cast<float>((drag_preview_start + drag_clip_dur) * state.pixels_per_second) - state.scroll_x);
                            if (gx1 > gx0 + 2.0f) {
                                dl->AddRectFilled(ImVec2(gx0, ry0 + 2.0f), ImVec2(gx1, ry1 - 2.0f),
                                                  IM_COL32(62, 184, 204, 90), 4.0f);
                            }
                            break;
                        }
                        ty += kTrackHeight + kTrackGap;
                    }
                } else if (!is_vid && mouse.y >= audio_y0 && mouse.y <= audio_y1) {
                    float ty = audio_y0 + 2.0f - state.audio_scroll_y;
                    for (size_t idx = 0; idx < audio_indices.size(); ++idx) {
                        const size_t ti = audio_indices[idx];
                        const float y_lo = (idx == 0) ? audio_y0 : ty;
                        const float y_hi = ty + kTrackHeight + kTrackGap;
                        if (mouse.y >= y_lo && mouse.y < y_hi &&
                            !project.tracks[ti].locked &&
                            project.tracks[ti].id != dloc.track->id) {
                            const float ry0 = std::max(audio_y0, ty + 2.0f);
                            const float ry1 = std::min(audio_y1, ty + kTrackHeight - 2.0f);
                            dl->AddRectFilled(ImVec2(timeline_x0, ry0),
                                              ImVec2(timeline_x0 + timeline_w, ry1),
                                              IM_COL32(226, 154, 58, 38), 4.0f);
                            dl->AddRect(ImVec2(timeline_x0, ry0),
                                        ImVec2(timeline_x0 + timeline_w, ry1),
                                        IM_COL32(226, 154, 58, 200), 4.0f, 0, 1.5f);
                            const float gx0 = std::max(timeline_x0,
                                timeline_x0 + static_cast<float>(drag_preview_start * state.pixels_per_second) - state.scroll_x);
                            const float gx1 = std::min(timeline_x0 + timeline_w,
                                timeline_x0 + static_cast<float>((drag_preview_start + drag_clip_dur) * state.pixels_per_second) - state.scroll_x);
                            if (gx1 > gx0 + 2.0f) {
                                dl->AddRectFilled(ImVec2(gx0, ry0 + 2.0f), ImVec2(gx1, ry1 - 2.0f),
                                                  IM_COL32(226, 154, 58, 90), 4.0f);
                            }
                            break;
                        }
                        ty += kTrackHeight + kTrackGap;
                    }
                }
            }
        } else {
            // Determine target track on release (horizontal move + optional vertical track move / new track)
            const auto dloc = project.find_clip(drag_clip_id);
            bool moved_vertical = false;
            std::optional<core::TrackId> copy_target_tid;
            bool copy_want_new_track = false;
            core::TrackType copy_track_type = core::TrackType::Video;
            if (dloc.clip && dloc.track) {
                const bool is_vid = (dloc.track->type == core::TrackType::Video);
                copy_track_type = dloc.track->type;
                const float v_top_y = div_y0 - 2.0f - video_content_h + state.video_scroll_y;
                const float a_bot_y = audio_y0 + 2.0f - state.audio_scroll_y + audio_content_h;

                std::optional<core::TrackId> target_tid;
                bool want_new_track = false;
                if (is_vid && mouse.y >= body_y0 && mouse.y < std::min(div_y0, v_top_y)) {
                    want_new_track = true;
                } else if (!is_vid && mouse.y > a_bot_y && mouse.y <= audio_y1) {
                    want_new_track = true;
                } else if (is_vid && mouse.y >= body_y0 && mouse.y < div_y0) {
                    float ty = v_top_y;
                    for (size_t idx = 0; idx < video_indices.size(); ++idx) {
                        const size_t ti = video_indices[idx];
                        const float y_hi = (idx + 1 == video_indices.size())
                                               ? div_y0
                                               : (ty + kTrackHeight + kTrackGap);
                        if (mouse.y >= ty && mouse.y < y_hi &&
                            !project.tracks[ti].locked) {
                            target_tid = project.tracks[ti].id;
                            break;
                        }
                        ty += kTrackHeight + kTrackGap;
                    }
                } else if (!is_vid && mouse.y >= audio_y0 && mouse.y <= audio_y1) {
                    float ty = audio_y0 + 2.0f - state.audio_scroll_y;
                    for (size_t idx = 0; idx < audio_indices.size(); ++idx) {
                        const size_t ti = audio_indices[idx];
                        const float y_lo = (idx == 0) ? audio_y0 : ty;
                        const float y_hi = ty + kTrackHeight + kTrackGap;
                        if (mouse.y >= y_lo && mouse.y < y_hi &&
                            !project.tracks[ti].locked) {
                            target_tid = project.tracks[ti].id;
                            break;
                        }
                        ty += kTrackHeight + kTrackGap;
                    }
                }
                copy_target_tid = target_tid;
                copy_want_new_track = want_new_track;

                if (!drag_copy_mode && (want_new_track || (target_tid.has_value() && *target_tid != dloc.track->id))) {
                    auto before = project.tracks;
                    const auto group = collect_linked_group(project, drag_clip_id);
                    const double dx_sec = drag_preview_start - drag_start_orig;
                    core::Clip moved = *dloc.clip;
                    moved.timeline_start = drag_preview_start;
                    dloc.track->clips.erase(
                        dloc.track->clips.begin() + static_cast<ptrdiff_t>(dloc.clip_index));

                    // Keep linked siblings horizontally aligned when moving vertically
                    if (group.size() > 1 && std::abs(dx_sec) > 1e-3) {
                        for (auto& tr : project.tracks) {
                            if (tr.locked) continue;
                            for (auto& c : tr.clips) {
                                if (group.count(c.id) > 0 && c.id != moved.id) {
                                    c.timeline_start = std::max(0.0, c.timeline_start + dx_sec);
                                }
                            }
                            tr.sort_clips();
                        }
                    }

                    core::TrackId dst_id = 0;
                    if (want_new_track) {
                        int count = 1;
                        const auto tt = is_vid ? core::TrackType::Video : core::TrackType::Audio;
                        for (const auto& t : project.tracks) {
                            if (t.type == tt) ++count;
                        }
                        const std::string tname = is_vid
                                                      ? ("V" + std::to_string(count) + "  Video")
                                                      : ("A" + std::to_string(count) + "  Audio");
                        dst_id = project.add_track(tname, tt);
                    } else {
                        dst_id = *target_tid;
                    }
                    if (auto* dst = project.find_track(dst_id)) {
                        moved.track_id = dst_id;
                        dst->clips.push_back(std::move(moved));
                        dst->sort_clips();
                    }
                    commands.execute(
                        std::make_unique<core::ProjectSnapshotCommand>(
                            want_new_track ? "Move Clip to New Track" : "Move Clip to Track",
                            before, project.tracks),
                        project);
                    moved_vertical = true;
                }
            }
            if (drag_copy_mode) {
                // Alt+Drag: duplicate the dragged clip (and its linked group) into the
                // target track (same track, different track, or +New Track) at drag_preview_start!
                const double dx_sec = drag_preview_start - drag_start_orig;
                auto copy_group = collect_linked_group(project, drag_clip_id);
                for (const core::ClipId sid : state.selected_clips) {
                    const auto sg = collect_linked_group(project, sid);
                    copy_group.insert(sg.begin(), sg.end());
                }
                if (!copy_group.empty()) {
                    auto before = project.tracks;
                    // 1. Snapshot all clips in the copy group first so add_track() can safely reallocate
                    struct SrcCopy {
                        core::TrackId orig_track_id = 0;
                        core::TrackType track_type = core::TrackType::Video;
                        core::Clip clip;
                    };
                    std::vector<SrcCopy> sources;
                    for (const auto& tr : project.tracks) {
                        if (tr.locked) continue;
                        for (const auto& c : tr.clips) {
                            if (copy_group.count(c.id) > 0) {
                                sources.push_back({tr.id, tr.type, c});
                            }
                        }
                    }

                    auto make_new_track = [&](core::TrackType tt) -> core::TrackId {
                        int count = 1;
                        for (const auto& t : project.tracks) {
                            if (t.type == tt) ++count;
                        }
                        const std::string tname = (tt == core::TrackType::Video)
                                                      ? ("V" + std::to_string(count) + "  Video")
                                                      : ("A" + std::to_string(count) + "  Audio");
                        return project.add_track(tname, tt);
                    };

                    // Track if we're moving the copy to a brand-new track (or a different existing track)
                    const bool moved_to_diff_track =
                        copy_want_new_track ||
                        (copy_target_tid.has_value() && dloc.track && *copy_target_tid != dloc.track->id);

                    std::optional<core::TrackId> override_dst = copy_target_tid;
                    if (copy_want_new_track) {
                        override_dst = make_new_track(copy_track_type);
                    }

                    // Keep track of original -> destination track mapping so multi-track linked
                    // siblings each get their OWN distinct track (never colliding with each other
                    // or overlapping existing clips on their original track).
                    std::unordered_map<core::TrackId, core::TrackId> track_remap;
                    std::unordered_set<core::TrackId> reserved_dst_tracks;
                    if (dloc.track && override_dst.has_value()) {
                        track_remap[dloc.track->id] = *override_dst;
                        reserved_dst_tracks.insert(*override_dst);
                    }

                    auto find_free_track_for = [&](core::TrackType tt, core::TrackId orig_tid,
                                                   double start_t, double end_t) -> core::TrackId {
                        if (auto it = track_remap.find(orig_tid); it != track_remap.end()) {
                            return it->second;
                        }
                        // If dragging to a new track, always give every linked track its own new track
                        // (reusing an existing non-overlapping unlocked track if one isn't reserved yet).
                        if (moved_to_diff_track) {
                            if (!copy_want_new_track) {
                                // Check if the original track itself is free at [start_t, end_t)
                                if (const auto* orig_tr = project.find_track(orig_tid);
                                    orig_tr && !orig_tr->locked && reserved_dst_tracks.count(orig_tid) == 0) {
                                    bool ov = false;
                                    for (const auto& ec : orig_tr->clips) {
                                        if (ec.timeline_start < end_t && ec.timeline_end() > start_t) {
                                            ov = true;
                                            break;
                                        }
                                    }
                                    if (!ov) {
                                        track_remap[orig_tid] = orig_tid;
                                        reserved_dst_tracks.insert(orig_tid);
                                        return orig_tid;
                                    }
                                }
                            }
                            for (const auto& t : project.tracks) {
                                if (t.type != tt || t.locked || reserved_dst_tracks.count(t.id) > 0) {
                                    continue;
                                }
                                bool ov = false;
                                for (const auto& ec : t.clips) {
                                    if (ec.timeline_start < end_t && ec.timeline_end() > start_t) {
                                        ov = true;
                                        break;
                                    }
                                }
                                if (!ov) {
                                    track_remap[orig_tid] = t.id;
                                    reserved_dst_tracks.insert(t.id);
                                    return t.id;
                                }
                            }
                            const core::TrackId new_tid = make_new_track(tt);
                            track_remap[orig_tid] = new_tid;
                            reserved_dst_tracks.insert(new_tid);
                            return new_tid;
                        }
                        track_remap[orig_tid] = orig_tid;
                        reserved_dst_tracks.insert(orig_tid);
                        return orig_tid;
                    };

                    std::unordered_map<core::ClipId, core::ClipId> old_to_new;
                    std::vector<std::pair<core::TrackId, core::Clip>> pending_copies;
                    std::vector<core::ClipId> new_ids;
                    for (const auto& sc : sources) {
                        core::Clip nc = sc.clip;
                        const core::ClipId old_id = nc.id;
                        nc.id = project.next_id();
                        nc.timeline_start = std::max(0.0, sc.clip.timeline_start + dx_sec);
                        const double nc_end = nc.timeline_start + nc.duration();
                        core::TrackId dst_tid = sc.orig_track_id;
                        if (sc.clip.id == drag_clip_id && override_dst.has_value()) {
                            dst_tid = *override_dst;
                        } else if (moved_to_diff_track) {
                            dst_tid = find_free_track_for(sc.track_type, sc.orig_track_id,
                                                          nc.timeline_start, nc_end);
                        }
                        nc.track_id = dst_tid;
                        old_to_new.emplace(old_id, nc.id);
                        new_ids.push_back(nc.id);
                        pending_copies.emplace_back(dst_tid, std::move(nc));
                    }
                    for (auto& [dst_tid, nc] : pending_copies) {
                        if (auto* dst = project.find_track(dst_tid)) {
                            dst->clips.push_back(std::move(nc));
                            dst->sort_clips();
                        }
                    }
                    for (const auto nid : new_ids) {
                        if (auto l = project.find_clip(nid); l.clip && l.clip->linked_clip.has_value()) {
                            if (auto it = old_to_new.find(*l.clip->linked_clip); it != old_to_new.end()) {
                                l.clip->linked_clip = it->second;
                            } else {
                                l.clip->linked_clip.reset();
                            }
                        }
                    }
                    if (!new_ids.empty()) {
                        state.clear_selection();
                        for (const auto nid : new_ids) state.selected_clips.insert(nid);
                        state.selected_clip = new_ids.front();
                        commands.execute(
                            std::make_unique<core::ProjectSnapshotCommand>("Alt+Drag Copy Clip(s)", before, project.tracks),
                            project);
                    }
                }
                drag_copy_mode = false;
                dragging_clip = false;
            } else if (!moved_vertical && std::abs(drag_preview_start - drag_start_orig) > 1e-3) {
                auto move_group = collect_linked_group(project, drag_clip_id);
                for (const core::ClipId sid : state.selected_clips) {
                    const auto sg = collect_linked_group(project, sid);
                    move_group.insert(sg.begin(), sg.end());
                }
                const double dx_sec = drag_preview_start - drag_start_orig;
                if (move_group.size() > 1) {
                    auto before = project.tracks;
                    for (auto& tr : project.tracks) {
                        if (tr.locked) continue;
                        for (auto& c : tr.clips) {
                            if (move_group.count(c.id) > 0) {
                                c.timeline_start = std::max(0.0, c.timeline_start + dx_sec);
                            }
                        }
                        tr.sort_clips();
                    }
                    commands.execute(
                        std::make_unique<core::ProjectSnapshotCommand>(
                            "Move Clips", before, project.tracks),
                        project);
                } else {
                    commands.execute(
                        std::make_unique<core::MoveClipCommand>(drag_clip_id, drag_preview_start),
                        project);
                }
            }
            drag_copy_mode = false;
            dragging_clip = false;
        }
    }

    // Drop target for Media Bin square cards ("SPLICE_MEDIA_ID")
    if (ImGui::BeginDragDropTarget()) {
        const ImGuiPayload* peek = ImGui::AcceptDragDropPayload(
            "SPLICE_MEDIA_ID", ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect);
        if (peek && peek->DataSize == sizeof(core::MediaId)) {
            const core::MediaId mid = *static_cast<const core::MediaId*>(peek->Data);
            const auto* media = project.find_media(mid);
            const double raw_drop_t = std::max(
                0.0, static_cast<double>((mouse.x - timeline_x0 + state.scroll_x) / state.pixels_per_second));
            const double drop_t = snap_time(raw_drop_t, 0, true);
            const float drop_x =
                timeline_x0 + static_cast<float>(drop_t * state.pixels_per_second) - state.scroll_x;

            const float v_top_y = div_y0 - 2.0f - video_content_h + state.video_scroll_y;
            const float a_bot_y = audio_y0 + 2.0f - state.audio_scroll_y + audio_content_h;
            const bool drop_new_video = media && media->has_video &&
                                        (mouse.y >= body_y0 && mouse.y < std::min(div_y0, v_top_y));
            const bool drop_new_audio = media && !media->has_video && media->has_audio &&
                                        (mouse.y > a_bot_y && mouse.y <= audio_y1);

            // Preview guide while hovering
            dl->AddLine(ImVec2(drop_x, body_y0), ImVec2(drop_x, canvas_max.y),
                        IM_COL32(62, 224, 240, 220), 2.0f);
            if (drop_new_video) {
                dl->AddRectFilled(ImVec2(timeline_x0, body_y0),
                                  ImVec2(timeline_x0 + timeline_w, std::min(div_y0, body_y0 + kTrackHeight)),
                                  IM_COL32(62, 184, 204, 60), 4.0f);
                dl->AddText(ImVec2(timeline_x0 + 12.0f, body_y0 + 8.0f),
                            IM_COL32(220, 245, 250, 245), "+ New Video Track (+ Audio Track if needed)");
            } else if (drop_new_audio) {
                const float ny0 = std::max(audio_y0, a_bot_y);
                const float ny1 = std::min(audio_y1, ny0 + kTrackHeight);
                dl->AddRectFilled(ImVec2(timeline_x0, ny0),
                                  ImVec2(timeline_x0 + timeline_w, ny1),
                                  IM_COL32(226, 154, 58, 60), 4.0f);
                dl->AddText(ImVec2(timeline_x0 + 12.0f, ny0 + 8.0f),
                            IM_COL32(252, 236, 206, 245), "+ New Audio Track");
            }

            if (peek->IsDelivery() && media) {
                auto before = project.tracks;
                const double dur = std::max(0.05, media->duration);
                const double drop_end = drop_t + dur;

                auto find_or_create_audio_track = [&]() -> core::TrackId {
                    for (const auto& t : project.tracks) {
                        if (t.type != core::TrackType::Audio || t.locked) continue;
                        bool overlap = false;
                        for (const auto& c : t.clips) {
                            if (c.timeline_start < drop_end && c.timeline_end() > drop_t) {
                                overlap = true;
                                break;
                            }
                        }
                        if (!overlap) return t.id;
                    }
                    int acount = 1;
                    for (const auto& t : project.tracks) {
                        if (t.type == core::TrackType::Audio) ++acount;
                    }
                    return project.add_track("A" + std::to_string(acount) + "  Audio",
                                             core::TrackType::Audio);
                };

                auto find_or_create_video_track = [&]() -> core::TrackId {
                    if (!drop_new_video && in_video_pane) {
                        float ty = v_top_y;
                        for (size_t ti : video_indices) {
                            if (mouse.y >= ty && mouse.y < ty + kTrackHeight + kTrackGap &&
                                !project.tracks[ti].locked) {
                                return project.tracks[ti].id;
                            }
                            ty += kTrackHeight + kTrackGap;
                        }
                    }
                    if (!drop_new_video) {
                        for (auto it = project.tracks.rbegin(); it != project.tracks.rend(); ++it) {
                            if (it->type != core::TrackType::Video || it->locked) continue;
                            bool overlap = false;
                            for (const auto& c : it->clips) {
                                if (c.timeline_start < drop_end && c.timeline_end() > drop_t) {
                                    overlap = true;
                                    break;
                                }
                            }
                            if (!overlap) return it->id;
                        }
                    }
                    int vcount = 1;
                    for (const auto& t : project.tracks) {
                        if (t.type == core::TrackType::Video) ++vcount;
                    }
                    return project.add_track("V" + std::to_string(vcount) + "  Video",
                                             core::TrackType::Video);
                };

                if (media->has_video) {
                    const core::TrackId vt_id = find_or_create_video_track();
                    core::Clip vc{};
                    vc.id = project.next_id();
                    vc.media_id = media->id;
                    vc.track_id = vt_id;
                    vc.label = media->name;
                    vc.timeline_start = drop_t;
                    vc.in_point = 0.0;
                    vc.out_point = dur;

                    std::optional<core::ClipId> first_ac_id;
                    if (media->has_audio) {
                        const size_t n_streams = std::max<size_t>(1, media->audio_stream_peaks.size());
                        for (size_t si = 0; si < n_streams; ++si) {
                            const core::TrackId at_id = find_or_create_audio_track();
                            core::Clip ac{};
                            ac.id = project.next_id();
                            ac.media_id = media->id;
                            ac.track_id = at_id;
                            ac.label = (n_streams > 1)
                                           ? (media->name + " [Track " + std::to_string(si + 1) + "]")
                                           : (media->name + " (Audio)");
                            ac.timeline_start = drop_t;
                            ac.in_point = 0.0;
                            ac.out_point = dur;
                            ac.audio_stream_index =
                                media->audio_stream_peaks.empty() ? -1 : media->audio_stream_peaks[si].first;
                            if (si == 0) {
                                ac.linked_clip = vc.id;
                                first_ac_id = ac.id;
                            } else {
                                // Link additional audio streams (A2, A3...) to the video clip too
                                // so selecting any clip in the group highlights all of them.
                                ac.linked_clip = vc.id;
                            }
                            if (auto* at = project.find_track(at_id)) {
                                at->clips.push_back(std::move(ac));
                                at->sort_clips();
                            }
                        }
                    }
                    if (first_ac_id.has_value()) vc.linked_clip = *first_ac_id;
                    state.selected_clip = vc.id;
                    state.second_selected_clip.reset();
                    if (auto* vt = project.find_track(vt_id)) {
                        vt->clips.push_back(std::move(vc));
                        vt->sort_clips();
                    }
                } else if (media->has_audio) {
                    const size_t n_streams = std::max<size_t>(1, media->audio_stream_peaks.size());
                    for (size_t si = 0; si < n_streams; ++si) {
                        const core::TrackId at_id = [&]() -> core::TrackId {
                            if (si == 0 && !drop_new_audio && in_audio_pane) {
                                float ty = audio_y0 + 2.0f - state.audio_scroll_y;
                                for (size_t ti : audio_indices) {
                                    if (mouse.y >= ty && mouse.y < ty + kTrackHeight + kTrackGap &&
                                        !project.tracks[ti].locked) {
                                        return project.tracks[ti].id;
                                    }
                                    ty += kTrackHeight + kTrackGap;
                                }
                            }
                            return find_or_create_audio_track();
                        }();
                        core::Clip ac{};
                        ac.id = project.next_id();
                        ac.media_id = media->id;
                        ac.track_id = at_id;
                        ac.label = (n_streams > 1)
                                       ? (media->name + " [Track " + std::to_string(si + 1) + "]")
                                       : media->name;
                        ac.timeline_start = drop_t;
                        ac.in_point = 0.0;
                        ac.out_point = dur;
                        ac.audio_stream_index =
                            media->audio_stream_peaks.empty() ? -1 : media->audio_stream_peaks[si].first;
                        if (si == 0) {
                            state.selected_clip = ac.id;
                            state.second_selected_clip.reset();
                        }
                        if (auto* at = project.find_track(at_id)) {
                            at->clips.push_back(std::move(ac));
                            at->sort_clips();
                        }
                    }
                }

                commands.execute(
                    std::make_unique<core::ProjectSnapshotCommand>(
                        "Drop Media to Timeline", before, project.tracks),
                    project);
            }
        }

        // Drop target for Effects panel items (Titles / Lower Third / Solid Color / Transitions / Video FX)
        const ImGuiPayload* fx_peek = ImGui::AcceptDragDropPayload(
            "SPLICE_EFFECT_ITEM",
            ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect);
        if (fx_peek && fx_peek->DataSize == sizeof(EffectDragPayload)) {
            const auto& pl = *static_cast<const EffectDragPayload*>(fx_peek->Data);
            const double raw_drop_t = std::max(
                0.0, static_cast<double>((mouse.x - timeline_x0 + state.scroll_x) / state.pixels_per_second));
            const double drop_t = snap_time(raw_drop_t, 0, true);
            const float drop_x =
                timeline_x0 + static_cast<float>(drop_t * state.pixels_per_second) - state.scroll_x;
            const float v_top_y = div_y0 - 2.0f - video_content_h + state.video_scroll_y;

            if (pl.type == EffectDragType::Generator || pl.type == EffectDragType::VideoFx) {
                const bool is_fx_drop = (pl.type == EffectDragType::VideoFx);
                const ImU32 guide_col = is_fx_drop ? IM_COL32(236, 124, 245, 230)
                                                   : IM_COL32(168, 124, 240, 230);
                const ImU32 zone_col = is_fx_drop ? IM_COL32(216, 86, 232, 60)
                                                  : IM_COL32(168, 124, 240, 60);
                const bool drop_new_video = (mouse.y >= body_y0 && mouse.y < std::min(div_y0, v_top_y));
                dl->AddLine(ImVec2(drop_x, body_y0), ImVec2(drop_x, div_y0), guide_col, 2.0f);
                if (drop_new_video) {
                    dl->AddRectFilled(ImVec2(timeline_x0, body_y0),
                                      ImVec2(timeline_x0 + timeline_w, std::min(div_y0, body_y0 + kTrackHeight)),
                                      zone_col, 4.0f);
                    dl->AddText(ImVec2(timeline_x0 + 12.0f, body_y0 + 8.0f),
                                IM_COL32(246, 224, 255, 245),
                                is_fx_drop ? "+ New Video Track (FX Layer)" : "+ New Video Track");
                }
                if (fx_peek->IsDelivery()) {
                    auto before = project.tracks;
                    const double dur = 4.0;
                    const double drop_end = drop_t + dur;
                    core::TrackId vt_id = 0;
                    if (!drop_new_video && in_video_pane) {
                        float ty = v_top_y;
                        for (size_t ti : video_indices) {
                            if (mouse.y >= ty && mouse.y < ty + kTrackHeight + kTrackGap &&
                                !project.tracks[ti].locked) {
                                vt_id = project.tracks[ti].id;
                                break;
                            }
                            ty += kTrackHeight + kTrackGap;
                        }
                    }
                    if (vt_id == 0 && !drop_new_video) {
                        for (auto it = project.tracks.rbegin(); it != project.tracks.rend(); ++it) {
                            if (it->type != core::TrackType::Video || it->locked) continue;
                            bool ov = false;
                            for (const auto& c : it->clips) {
                                if (c.timeline_start < drop_end && c.timeline_end() > drop_t) {
                                    ov = true;
                                    break;
                                }
                            }
                            if (!ov) { vt_id = it->id; break; }
                        }
                    }
                    if (vt_id == 0) {
                        int vcount = 1;
                        for (const auto& t : project.tracks) {
                            if (t.type == core::TrackType::Video) ++vcount;
                        }
                        vt_id = project.add_track("V" + std::to_string(vcount) + "  Video",
                                                  core::TrackType::Video);
                    }
                    core::Clip c{};
                    c.id = project.next_id();
                    c.track_id = vt_id;
                    c.label = pl.label;
                    c.timeline_start = drop_t;
                    c.in_point = 0.0;
                    c.out_point = dur;
                    if (is_fx_drop) {
                        c.kind = core::ClipKind::AdjustmentLayer;
                        if (pl.sub_id == 0) {
                            c.blur_strength = 0.55f;
                        } else if (pl.sub_id == 1) {
                            c.vignette_strength = 0.65f;
                            c.vignette_radius = 0.62f;
                        } else if (pl.sub_id == 2) {
                            c.effects.saturation.set_default(0.0f);
                            c.effects.contrast.set_default(1.12f);
                        } else if (pl.sub_id == 3) {
                            c.effects.saturation.set_default(1.40f);
                            c.effects.contrast.set_default(1.10f);
                        }
                    } else {
                        c.kind = static_cast<core::ClipKind>(pl.sub_id);
                        if (c.kind == core::ClipKind::Title) {
                            c.text_props.text = "Your Title";
                            c.text_props.font_size = 84.0f;
                            c.text_props.bg_enabled = false;
                        } else if (c.kind == core::ClipKind::LowerThird) {
                            c.text_props.text = "Name Here";
                            c.text_props.subtitle = "Subtitle or Role";
                            c.text_props.font_size = 54.0f;
                            c.text_props.bg_enabled = true;
                        } else if (c.kind == core::ClipKind::SolidColor) {
                            c.text_props.bg_enabled = true;
                            c.text_props.bg_color[0] = 0.0f;
                            c.text_props.bg_color[1] = 0.0f;
                            c.text_props.bg_color[2] = 0.0f;
                            c.text_props.bg_color[3] = 1.0f;
                        }
                    }
                    state.selected_clip = c.id;
                    state.second_selected_clip.reset();
                    if (auto* vt = project.find_track(vt_id)) {
                        vt->clips.push_back(std::move(c));
                        vt->sort_clips();
                    }
                    commands.execute(
                        std::make_unique<core::ProjectSnapshotCommand>(
                            std::string("Drop ") + pl.label, before, project.tracks),
                        project);
                }
            } else {
                // Transition or Video FX: find hovered video/generator clip under mouse
                core::Clip* hit_clip = nullptr;
                float hit_y0 = 0.0f, hit_x0 = 0.0f, hit_x1 = 0.0f;
                if (in_video_pane) {
                    float ty = v_top_y;
                    for (size_t ti : video_indices) {
                        auto& tr = project.tracks[ti];
                        if (!tr.locked && mouse.y >= ty && mouse.y < ty + kTrackHeight) {
                            for (auto& c : tr.clips) {
                                const float cx0 = timeline_x0 + static_cast<float>(c.timeline_start * state.pixels_per_second) - state.scroll_x;
                                const float cx1 = timeline_x0 + static_cast<float>(c.timeline_end() * state.pixels_per_second) - state.scroll_x;
                                if (mouse.x >= cx0 && mouse.x <= cx1) {
                                    hit_clip = &c;
                                    hit_y0 = ty;
                                    hit_x0 = cx0;
                                    hit_x1 = cx1;
                                    break;
                                }
                            }
                            break;
                        }
                        ty += kTrackHeight + kTrackGap;
                    }
                }
                if (hit_clip) {
                    if (pl.type == EffectDragType::Transition) {
                        // Detect if hovering near a cut between two adjacent clips (apply 1.5s each side = 3.0s total)
                        core::Clip* cut_prev = nullptr;
                        core::Clip* cut_next = nullptr;
                        float cut_x = 0.0f;
                        const float kCutSnapPx = 26.0f;
                        for (auto& tr : project.tracks) {
                            if (tr.type != core::TrackType::Video || tr.locked) continue;
                            for (size_t ci = 0; ci + 1 < tr.clips.size(); ++ci) {
                                auto& a = tr.clips[ci];
                                auto& b = tr.clips[ci + 1];
                                if (std::abs(a.timeline_end() - b.timeline_start) <= 0.15) {
                                    const float bx = timeline_x0 + static_cast<float>(b.timeline_start * state.pixels_per_second) - state.scroll_x;
                                    if (std::abs(mouse.x - bx) <= kCutSnapPx &&
                                        mouse.y >= hit_y0 && mouse.y < hit_y0 + kTrackHeight) {
                                        cut_prev = &a;
                                        cut_next = &b;
                                        cut_x = bx;
                                        break;
                                    }
                                }
                            }
                            if (cut_prev) break;
                        }
                        if (cut_prev && cut_next) {
                            const float half_w = 1.5f * state.pixels_per_second;
                            const float px0 = std::max(timeline_x0 + static_cast<float>(cut_prev->timeline_start * state.pixels_per_second) - state.scroll_x, cut_x - half_w);
                            const float px1 = std::min(timeline_x0 + static_cast<float>(cut_next->timeline_end() * state.pixels_per_second) - state.scroll_x, cut_x + half_w);
                            dl->AddRectFilled(ImVec2(px0, hit_y0 + 3.0f), ImVec2(px1, hit_y0 + kTrackHeight - 3.0f),
                                              IM_COL32(46, 204, 113, 120), 4.0f);
                            dl->AddRect(ImVec2(px0, hit_y0 + 3.0f), ImVec2(px1, hit_y0 + kTrackHeight - 3.0f),
                                        IM_COL32(82, 238, 146, 255), 4.0f, 0, 1.5f);
                            dl->AddText(ImVec2(px0 + 6.0f, hit_y0 + kTrackHeight * 0.5f - 7.0f),
                                        IM_COL32(235, 255, 240, 255), "CUT 3.0s");
                            if (fx_peek->IsDelivery()) {
                                auto before = project.tracks;
                                const auto tk = static_cast<core::TransitionKind>(pl.sub_id);
                                cut_prev->transition_out = tk;
                                cut_prev->transition_out_dur = std::min(1.5, std::max(0.1, cut_prev->duration()));
                                cut_next->transition_in = tk;
                                cut_next->transition_in_dur = std::min(1.5, std::max(0.1, cut_next->duration()));
                                state.selected_clip = cut_next->id;
                                commands.execute(
                                    std::make_unique<core::ProjectSnapshotCommand>(
                                        std::string("Drop Cut Transition ") + pl.label, before, project.tracks),
                                    project);
                            }
                        } else {
                            const bool is_in = (mouse.x < (hit_x0 + hit_x1) * 0.5f);
                            const float t_w = std::min(1.5f * state.pixels_per_second, (hit_x1 - hit_x0));
                            const float hx0 = is_in ? hit_x0 : (hit_x1 - t_w);
                            const float hx1 = is_in ? (hit_x0 + t_w) : hit_x1;
                            dl->AddRectFilled(ImVec2(hx0, hit_y0 + 3.0f), ImVec2(hx1, hit_y0 + kTrackHeight - 3.0f),
                                              IM_COL32(46, 204, 113, 120), 4.0f);
                            dl->AddRect(ImVec2(hx0, hit_y0 + 3.0f), ImVec2(hx1, hit_y0 + kTrackHeight - 3.0f),
                                        IM_COL32(82, 238, 146, 255), 4.0f, 0, 1.5f);
                            dl->AddText(ImVec2(hx0 + 6.0f, hit_y0 + kTrackHeight * 0.5f - 7.0f),
                                        IM_COL32(235, 255, 240, 255), is_in ? "IN 1.5s" : "OUT 1.5s");
                            if (fx_peek->IsDelivery()) {
                                auto before = project.tracks;
                                const auto tk = static_cast<core::TransitionKind>(pl.sub_id);
                                if (is_in) {
                                    hit_clip->transition_in = tk;
                                    hit_clip->transition_in_dur = std::min(1.5, std::max(0.1, hit_clip->duration()));
                                } else {
                                    hit_clip->transition_out = tk;
                                    hit_clip->transition_out_dur = std::min(1.5, std::max(0.1, hit_clip->duration()));
                                }
                                state.selected_clip = hit_clip->id;
                                commands.execute(
                                    std::make_unique<core::ProjectSnapshotCommand>(
                                        std::string("Drop Transition ") + pl.label, before, project.tracks),
                                    project);
                            }
                        }
                    } else {
                        dl->AddRectFilled(ImVec2(hit_x0, hit_y0 + 3.0f), ImVec2(hit_x1, hit_y0 + kTrackHeight - 3.0f),
                                          IM_COL32(242, 166, 62, 65), 4.0f);
                        if (fx_peek->IsDelivery()) {
                            auto before = project.tracks;
                            switch (pl.sub_id) {
                            case 0: hit_clip->blur_strength = 0.45f; break;
                            case 1: hit_clip->vignette_strength = 0.55f; hit_clip->vignette_radius = 0.65f; break;
                            case 2:
                                hit_clip->effects.saturation.set_default(0.0f);
                                hit_clip->effects.contrast.set_default(1.12f);
                                break;
                            case 3:
                                hit_clip->effects.saturation.set_default(1.35f);
                                hit_clip->effects.contrast.set_default(1.08f);
                                break;
                            default: break;
                            }
                            state.selected_clip = hit_clip->id;
                            commands.execute(
                                std::make_unique<core::ProjectSnapshotCommand>(
                                    std::string("Drop FX ") + pl.label, before, project.tracks),
                                project);
                        }
                    }
                }
            }
        }
        ImGui::EndDragDropTarget();
    }

    // Crisp cyan snap guide line when playhead or clip snaps
    if (active_snap_line.has_value()) {
        const float sx =
            timeline_x0 + static_cast<float>(*active_snap_line * state.pixels_per_second) - state.scroll_x;
        if (sx >= timeline_x0 && sx <= timeline_x0 + timeline_w) {
            dl->AddLine(ImVec2(sx, area_min.y + kRulerHeight),
                        ImVec2(sx, canvas_max.y), IM_COL32(62, 224, 240, 220), 1.5f);
        }
    }

    // Deferred track reorder / delete (all undoable via ProjectSnapshotCommand!)
    if (move_up_idx.has_value() && *move_up_idx > 0) {
        auto before = project.tracks;
        std::swap(project.tracks[*move_up_idx], project.tracks[*move_up_idx - 1]);
        commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>("Move Track Up", before, project.tracks),
            project);
    } else if (move_down_idx.has_value() && *move_down_idx + 1 < project.tracks.size()) {
        auto before = project.tracks;
        std::swap(project.tracks[*move_down_idx], project.tracks[*move_down_idx + 1]);
        commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>("Move Track Down", before, project.tracks),
            project);
    } else if (delete_track_idx.has_value() && project.tracks.size() > 1) {
        auto before = project.tracks;
        const auto& removed_clips = project.tracks[*delete_track_idx].clips;
        for (const auto& rc : removed_clips) {
            if (rc.linked_clip.has_value()) {
                if (auto ploc = project.find_clip(*rc.linked_clip); ploc.clip) {
                    ploc.clip->linked_clip.reset();
                }
            }
            if (state.selected_clip == rc.id) state.selected_clip.reset();
            if (state.second_selected_clip == rc.id) state.second_selected_clip.reset();
        }
        project.tracks.erase(project.tracks.begin() + static_cast<ptrdiff_t>(*delete_track_idx));
        commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>("Delete Track", before, project.tracks),
            project);
    }

    // Rename Track modal (opened via double-click or right-click on track header)
    if (rename_modal_open) {
        ImGui::OpenPopup("Rename Track");
        rename_modal_open = false;
    }
    if (ImGui::BeginPopupModal("Rename Track", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::InputText("Track Name", rename_buf, sizeof(rename_buf));
        if (ImGui::Button("OK", ImVec2(90.0f, 0.0f))) {
            if (auto* t = project.find_track(rename_track_id); t && rename_buf[0] != '\0') {
                auto before = project.tracks;
                t->name = rename_buf;
                commands.execute(
                    std::make_unique<core::ProjectSnapshotCommand>("Rename Track", before, project.tracks),
                    project);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(90.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // Draw timeline markers (flag pin on ruler + faint vertical guide line)
    static uint64_t edit_marker_id = 0;
    static std::vector<core::TimelineMarker> marker_label_before;
    dl->PushClipRect(ImVec2(timeline_x0, area_min.y), ImVec2(canvas_max.x, canvas_max.y), true);
    for (const auto& mk : project.markers) {
        const float mx = timeline_x0 + static_cast<float>(mk.time * state.pixels_per_second) - state.scroll_x;
        if (mx < timeline_x0 - 10.0f || mx > canvas_max.x + 10.0f) continue;
        const ImU32 mc = static_cast<ImU32>(mk.color_rgba);
        const ImU32 mc_guide = (mc & 0x00FFFFFFu) | 0x44000000u;
        dl->AddLine(ImVec2(mx, area_min.y + kRulerHeight), ImVec2(mx, canvas_max.y), mc_guide, 1.0f);
        // Flag pin on ruler top
        dl->AddTriangleFilled(
            ImVec2(mx - 6.0f, area_min.y + 1.0f),
            ImVec2(mx + 6.0f, area_min.y + 1.0f),
            ImVec2(mx, area_min.y + 13.0f),
            mc);
        if (!mk.label.empty()) {
            dl->AddText(ImVec2(mx + 7.0f, area_min.y + 1.0f), mc, mk.label.c_str());
        }
        // Click pin to jump playhead; right-click pin to edit label / 20-color palette / delete
        const bool over_pin = (mouse.x >= mx - 7.0f && mouse.x <= mx + 7.0f &&
                               mouse.y >= area_min.y && mouse.y <= area_min.y + 16.0f);
        if (over_pin && canvas_hovered) {
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                state.playhead = mk.time;
                state.playhead_scrubbed = true;
            } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                edit_marker_id = mk.id;
                marker_label_before.clear();
                ImGui::OpenPopup("##marker_edit_popup");
            }
            hover_tooltip(mk.label.empty()
                              ? "Marker (click to jump • right-click for color/label/delete)"
                              : mk.label.c_str());
        }
    }
    dl->PopClipRect();

    if (ImGui::BeginPopup("##marker_edit_popup")) {
        auto it = std::find_if(project.markers.begin(), project.markers.end(),
                               [&](const core::TimelineMarker& m) { return m.id == edit_marker_id; });
        if (it == project.markers.end()) {
            ImGui::CloseCurrentPopup();
        } else {
            char mbuf[128]{};
            std::snprintf(mbuf, sizeof(mbuf), "%s", it->label.c_str());
            if (ImGui::InputText("Label", mbuf, sizeof(mbuf))) {
                if (marker_label_before.empty()) {
                    marker_label_before = project.markers;
                }
                it->label = mbuf;
            }
            if (ImGui::IsItemDeactivatedAfterEdit() && !marker_label_before.empty()) {
                commands.execute(
                    std::make_unique<core::MarkersSnapshotCommand>(
                        "Rename Marker", marker_label_before, project.markers),
                    project);
                marker_label_before.clear();
            }
            ImGui::SeparatorText("Color (20 presets)");
            for (int ci = 0; ci < 20; ++ci) {
                if (ci % 5 != 0) ImGui::SameLine(0.0f, 4.0f);
                ImGui::PushID(ci);
                const ImVec4 c4 = ImGui::ColorConvertU32ToFloat4(kMarkerPalette[ci]);
                const bool is_cur = (it->color_rgba == static_cast<uint32_t>(kMarkerPalette[ci]));
                if (is_cur) ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.0f);
                if (ImGui::ColorButton("##mc", c4, ImGuiColorEditFlags_NoTooltip, ImVec2(22.0f, 22.0f))) {
                    auto before = project.markers;
                    it->color_rgba = static_cast<uint32_t>(kMarkerPalette[ci]);
                    g_default_marker_color = kMarkerPalette[ci];
                    commands.execute(
                        std::make_unique<core::MarkersSnapshotCommand>(
                            "Recolor Marker", before, project.markers),
                        project);
                }
                if (is_cur) ImGui::PopStyleVar();
                ImGui::PopID();
            }
            ImGui::Separator();
            if (ImGui::Button("Delete Marker", ImVec2(-1.0f, 0.0f))) {
                auto before = project.markers;
                project.markers.erase(it);
                commands.execute(
                    std::make_unique<core::MarkersSnapshotCommand>(
                        "Delete Marker", before, project.markers),
                    project);
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }

    // Playhead line & handle triangle
    const float ph_x =
        timeline_x0 + static_cast<float>(state.playhead * state.pixels_per_second) - state.scroll_x;
    if (ph_x >= timeline_x0 && ph_x <= timeline_x0 + timeline_w) {
        dl->AddLine(ImVec2(ph_x, area_min.y + kRulerHeight - 2.0f),
                    ImVec2(ph_x, canvas_max.y), col_playhead, 2.0f);
        dl->AddTriangleFilled(ImVec2(ph_x - 6.0f, area_min.y + 4.0f),
                              ImVec2(ph_x + 6.0f, area_min.y + 4.0f),
                              ImVec2(ph_x, area_min.y + kRulerHeight - 4.0f),
                              col_playhead);
    }

    ImGui::End();
}

} // namespace splice::ui
