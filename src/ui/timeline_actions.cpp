#include "ui/timeline_internal.hpp"
#include "ui/effects_panel.hpp"
#include "ui/precision_widgets.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <imgui.h>

namespace splice::ui {

namespace detail {

ImU32 g_default_marker_color = IM_COL32(255, 59, 59, 255);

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


} // namespace detail

using detail::ClipAnimSnap;
using detail::collect_linked_group;
using detail::g_default_marker_color;
using detail::record_clip_slide_animation;
using detail::snapshot_clip_starts;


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
                loc.clip->effects.split_at(local_split, right.effects);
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
            const bool ok = commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Split Clip(s)", before, project.tracks),
                project);
            if (ok) state.last_edit_time = state.playhead;
            return ok;
        }
        return false;
    }
    const bool ok = commands.execute(
        std::make_unique<core::SplitUnderPlayheadCommand>(state.playhead), project);
    if (ok) state.last_edit_time = state.playhead;
    return ok;
}

bool action_delete(core::Project& project, core::CommandStack& commands,
                   TimelineViewState& state, bool ripple) {
    if (!state.selected_transitions.empty()) {
        auto before = project.tracks;
        bool changed = false;
        for (const auto& st : state.selected_transitions) {
            auto loc = project.find_clip(st.clip_id);
            if (!loc.clip || !loc.track || loc.track->locked) continue;
            if (st.is_in && loc.clip->transition_in != core::TransitionKind::None) {
                loc.clip->transition_in = core::TransitionKind::None;
                changed = true;
            } else if (!st.is_in && loc.clip->transition_out != core::TransitionKind::None) {
                loc.clip->transition_out = core::TransitionKind::None;
                changed = true;
            }
        }
        state.selected_transitions.clear();
        if (changed) {
            return commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>(
                    "Delete Transition(s)", before, project.tracks),
                project);
        }
        return false;
    }

    const auto before_pos = ripple ? snapshot_clip_starts(project)
                                   : std::unordered_map<core::ClipId, ClipAnimSnap>{};
    if (state.selected_clips.size() > 1) {
        auto before = project.tracks;
        std::unordered_set<core::ClipId> to_delete;
        for (const core::ClipId sid : state.selected_clips) {
            const auto grp = collect_linked_group(project, sid);
            to_delete.insert(grp.begin(), grp.end());
        }
        double earliest_del = -1.0;
        bool removed_any = false;
        for (auto& tr : project.tracks) {
            if (tr.locked) continue;
            auto old_sz = tr.clips.size();
            for (const auto& c : tr.clips) {
                if (to_delete.count(c.id) > 0) {
                    if (earliest_del < 0.0 || c.timeline_start < earliest_del) {
                        earliest_del = c.timeline_start;
                    }
                }
            }
            std::erase_if(tr.clips, [&](const core::Clip& c) {
                return to_delete.count(c.id) > 0;
            });
            if (tr.clips.size() != old_sz) removed_any = true;
        }
        if (removed_any) {
            state.clear_selection();
            const bool ok = commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Delete Selected Clips", before, project.tracks),
                project);
            if (ok) state.last_edit_time = (earliest_del >= 0.0) ? earliest_del : state.playhead;
            return ok;
        }
        return false;
    }
    if (state.selected_clip.has_value() && project.find_clip(*state.selected_clip).clip != nullptr) {
        const auto id = *state.selected_clip;
        double del_t = state.playhead;
        if (const auto loc = project.find_clip(id); loc.clip) {
            del_t = loc.clip->timeline_start;
        }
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
            state.last_edit_time = del_t;
            state.clear_selection();
        }
        return ok;
    }
    const bool ok = commands.execute(
        std::make_unique<core::DeleteUnderPlayheadCommand>(state.playhead, ripple, state.ripple_scope),
        project);
    if (ok) {
        state.last_edit_time = state.playhead;
        if (ripple) {
            record_clip_slide_animation(project, before_pos, state);
        }
    }
    return ok;
}

bool action_close_all_gaps(core::Project& project, core::CommandStack& commands,
                           TimelineViewState& state) {
    // Collect all occupied [start, end] intervals across unlocked tracks and merge them
    // so closing gaps keeps A/V sync and stacked overlay/FX clips perfectly aligned.
    std::vector<std::pair<double, double>> spans;
    for (const auto& tr : project.tracks) {
        if (tr.locked) continue;
        for (const auto& c : tr.clips) {
            const double s = c.timeline_start;
            const double e = c.timeline_end();
            if (e - s > 1e-6) {
                spans.emplace_back(s, e);
            }
        }
    }
    if (spans.empty()) return false;

    std::sort(spans.begin(), spans.end());
    std::vector<std::pair<double, double>> merged;
    merged.push_back(spans.front());
    for (size_t i = 1; i < spans.size(); ++i) {
        if (spans[i].first <= merged.back().second + 1e-5) {
            merged.back().second = std::max(merged.back().second, spans[i].second);
        } else {
            merged.push_back(spans[i]);
        }
    }

    // Build cumulative left-shift table for each gap (including leading gap before t = 0).
    struct ShiftPoint {
        double orig_start = 0.0;
        double shift = 0.0;
    };
    std::vector<ShiftPoint> shifts;
    double cum_gap = 0.0;
    double cursor = 0.0;
    for (const auto& [s, e] : merged) {
        if (s > cursor + 1e-5) {
            cum_gap += (s - cursor);
            shifts.push_back({s, cum_gap});
        }
        cursor = e;
    }
    if (shifts.empty()) return false;

    auto before = project.tracks;
    const auto before_pos = snapshot_clip_starts(project);
    bool changed = false;

    for (auto& tr : project.tracks) {
        if (tr.locked) continue;
        for (auto& c : tr.clips) {
            double shift_amt = 0.0;
            for (const auto& sp : shifts) {
                if (c.timeline_start >= sp.orig_start - 1e-5) {
                    shift_amt = sp.shift;
                } else {
                    break;
                }
            }
            if (shift_amt > 1e-5) {
                c.timeline_start = std::max(0.0, c.timeline_start - shift_amt);
                changed = true;
            }
        }
        tr.sort_clips();
    }

    if (!changed) return false;
    const bool ok = commands.execute(
        std::make_unique<core::ProjectSnapshotCommand>("Close All Gaps", before, project.tracks),
        project);
    if (ok) {
        record_clip_slide_animation(project, before_pos, state);
    }
    return ok;
}

bool action_create_compound_clip(core::Project& project, core::CommandStack& commands,
                                 TimelineViewState& state, core::FolderId folder_id) {
    const auto targets = detail::collect_selected_and_linked(project, state);
    if (targets.empty()) return false;

    project.ensure_main_timeline();
    project.sync_active_to_sequence();

    double min_start = 1e30;
    double max_end = -1e30;
    core::TrackId primary_video_tid = 0;
    core::TrackId primary_audio_tid = 0;
    for (const auto& tr : project.tracks) {
        if (tr.locked) continue;
        for (const auto& c : tr.clips) {
            if (targets.count(c.id) == 0) continue;
            min_start = std::min(min_start, c.timeline_start);
            max_end = std::max(max_end, c.timeline_end());
            if (tr.type == core::TrackType::Video && primary_video_tid == 0) primary_video_tid = tr.id;
            if (tr.type == core::TrackType::Audio && primary_audio_tid == 0) primary_audio_tid = tr.id;
        }
    }
    const core::TrackId dst_tid = (primary_video_tid != 0) ? primary_video_tid : primary_audio_tid;
    if (dst_tid == 0 || max_end <= min_start + 1e-4) return false;

    const auto before_tracks = project.tracks;
    const auto before_markers = project.markers;
    const auto before_sequences = project.sequences;

    int cc_num = 1;
    for (const auto& seq : project.sequences) {
        if (seq.id != project.main_timeline_id) ++cc_num;
    }
    const std::string cc_name = "Compound Clip " + std::to_string(cc_num);
    const core::TimelineId new_seq_id = project.add_sequence(cc_name, folder_id);
    auto* new_seq = project.find_sequence(new_seq_id);
    if (!new_seq) return false;

    // Clone all tracks containing target clips into the new nested timeline, shifted to t = 0.0.
    // Keep original ClipIds/links intact inside the new sequence so linked A/V stays linked!
    for (const auto& tr : project.tracks) {
        if (tr.locked) continue;
        core::Track copy_tr = tr;
        copy_tr.clips.clear();
        for (const auto& c : tr.clips) {
            if (targets.count(c.id) > 0) {
                core::Clip cc = c;
                cc.timeline_start = std::max(0.0, c.timeline_start - min_start);
                copy_tr.clips.push_back(std::move(cc));
            }
        }
        if (!copy_tr.clips.empty()) {
            copy_tr.sort_clips();
            new_seq->tracks.push_back(std::move(copy_tr));
        }
    }

    // Remove the original clips (and their linked siblings) from the active timeline
    for (auto& tr : project.tracks) {
        if (tr.locked) continue;
        std::erase_if(tr.clips, [&](const core::Clip& c) {
            return targets.count(c.id) > 0;
        });
    }

    // Insert ONE compound clip replacing the entire selected+linked group
    core::Clip comp{};
    comp.id = project.next_id();
    comp.media_id = 0;
    comp.track_id = dst_tid;
    comp.label = cc_name;
    comp.timeline_start = min_start;
    comp.in_point = 0.0;
    comp.out_point = max_end - min_start;
    comp.kind = core::ClipKind::Compound;
    comp.compound_timeline_id = new_seq_id;

    if (auto* dst_tr = project.find_track(dst_tid)) {
        dst_tr->clips.push_back(comp);
        dst_tr->sort_clips();
    }
    project.sync_active_to_sequence();

    state.clear_selection();
    state.selected_clip = comp.id;
    state.selected_clips.insert(comp.id);

    return commands.execute(
        std::make_unique<core::CompoundSnapshotCommand>(
            "Create Compound Clip",
            before_tracks, before_markers, before_sequences,
            project.tracks, project.markers, project.sequences),
        project);
}

bool action_unpack_compound_clips(core::Project& project, core::CommandStack& commands,
                                  TimelineViewState& state) {
    std::unordered_set<core::ClipId> selected = state.selected_clips;
    if (state.selected_clip.has_value()) selected.insert(*state.selected_clip);
    if (selected.empty()) return false;

    struct CompoundRef {
        core::ClipId clip_id = 0;
        core::TrackId track_id = 0;
        core::TimelineId seq_id = 0;
        double timeline_start = 0.0;
        double in_point = 0.0;
        double out_point = 0.0;
    };
    std::vector<CompoundRef> to_unpack;
    for (const auto& tr : project.tracks) {
        if (tr.locked) continue;
        for (const auto& c : tr.clips) {
            if (selected.count(c.id) > 0 && c.is_compound()) {
                to_unpack.push_back({c.id, tr.id, *c.compound_timeline_id,
                                     c.timeline_start, c.in_point, c.out_point});
            }
        }
    }
    if (to_unpack.empty()) return false;

    project.ensure_main_timeline();
    project.sync_active_to_sequence();
    const auto before_tracks = project.tracks;
    const auto before_markers = project.markers;
    const auto before_sequences = project.sequences;

    std::unordered_set<core::ClipId> new_selected;
    bool changed = false;

    for (const auto& ref : to_unpack) {
        // Guard against unpacking a sequence into itself
        if (ref.seq_id == project.active_timeline_id) continue;
        // Snapshot the inner sequence tracks before modifying project.tracks
        std::vector<core::Track> inner_tracks;
        if (const auto* seq = project.find_sequence(ref.seq_id)) {
            inner_tracks = seq->tracks;
        } else {
            continue;
        }

        // Remove the compound clip itself from the active timeline
        if (auto* parent_tr = project.find_track(ref.track_id)) {
            std::erase_if(parent_tr->clips, [&](const core::Clip& c) {
                return c.id == ref.clip_id;
            });
        }

        // Map old inner clip IDs -> new IDs so A/V links inside stay intact after unpacking
        std::unordered_map<core::ClipId, core::ClipId> old_to_new;
        std::vector<core::ClipId> placed_ids;

        for (const auto& itr : inner_tracks) {
            if (itr.clips.empty()) continue;

            // Find matching unlocked track on the active timeline (prefer original track ID if compatible)
            core::TrackId dst_tid = 0;
            if (auto* orig = project.find_track(itr.id);
                orig && !orig->locked && orig->type == itr.type) {
                dst_tid = orig->id;
            } else {
                for (const auto& tr : project.tracks) {
                    if (!tr.locked && tr.type == itr.type) {
                        dst_tid = tr.id;
                        break;
                    }
                }
            }
            if (dst_tid == 0) {
                const std::string tname = (itr.type == core::TrackType::Video) ? "V  Video" : "A  Audio";
                dst_tid = project.add_track(tname, itr.type);
            }

            auto* dst_tr = project.find_track(dst_tid);
            if (!dst_tr) continue;

            for (const auto& ic : itr.clips) {
                // Only unpack ONE layer: nested compound clips remain compound clips.
                core::Clip nc = ic;
                const core::ClipId old_id = ic.id;
                nc.id = project.next_id();
                nc.track_id = dst_tid;
                nc.timeline_start = std::max(0.0, ref.timeline_start + (ic.timeline_start - ref.in_point));
                old_to_new[old_id] = nc.id;
                placed_ids.push_back(nc.id);
                new_selected.insert(nc.id);
                dst_tr->clips.push_back(std::move(nc));
                changed = true;
            }
            dst_tr->sort_clips();
        }

        // Remap internal links among the unpacked clips
        for (const auto nid : placed_ids) {
            if (auto loc = project.find_clip(nid); loc.clip && loc.clip->linked_clip.has_value()) {
                if (auto it = old_to_new.find(*loc.clip->linked_clip); it != old_to_new.end()) {
                    loc.clip->linked_clip = it->second;
                } else {
                    loc.clip->linked_clip.reset();
                }
            }
        }
    }

    if (!changed) {
        project.tracks = before_tracks;
        project.markers = before_markers;
        project.sequences = before_sequences;
        return false;
    }

    project.renumber_default_tracks();
    project.sync_active_to_sequence();

    // Remove unpacked compound timeline(s) from the Media Bin if no remaining clip references them
    // (undoing with Ctrl+Z restores both the timeline clip and the Media Bin sequence entry).
    auto is_seq_still_referenced = [&](core::TimelineId sid) -> bool {
        for (const auto& sq : project.sequences) {
            const auto& trs = (sq.id == project.active_timeline_id) ? project.tracks : sq.tracks;
            for (const auto& tr : trs) {
                for (const auto& c : tr.clips) {
                    if (c.is_compound() && *c.compound_timeline_id == sid) {
                        return true;
                    }
                }
            }
        }
        return false;
    };
    for (const auto& ref : to_unpack) {
        if (ref.seq_id != project.main_timeline_id && !is_seq_still_referenced(ref.seq_id)) {
            std::erase_if(project.sequences, [&](const core::TimelineSequence& sq) {
                return sq.id == ref.seq_id;
            });
        }
    }

    state.clear_selection();
    state.selected_clips = new_selected;
    if (!new_selected.empty()) {
        state.selected_clip = *new_selected.begin();
    }

    return commands.execute(
        std::make_unique<core::CompoundSnapshotCommand>(
            to_unpack.size() > 1 ? "Unpack Compound Clips" : "Unpack Compound Clip",
            before_tracks, before_markers, before_sequences,
            project.tracks, project.markers, project.sequences),
        project);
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
        state.last_edit_time = state.playhead;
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
        state.last_edit_time = state.playhead;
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

namespace detail {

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

} // namespace detail

using detail::collect_selected_and_linked;
using detail::g_clip_clipboard;

bool action_toggle_disable(core::Project& project, core::CommandStack& commands,
                           TimelineViewState& state) {
    const auto targets = detail::collect_selected_and_linked(project, state);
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
    const auto targets = detail::collect_selected_and_linked(project, state);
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
    const auto targets = detail::collect_selected_and_linked(project, state);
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
    const auto targets = detail::collect_selected_and_linked(project, state);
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
    const auto targets = detail::collect_selected_and_linked(project, state);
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

    constexpr float kShuttleSpeeds[] = {0.1f, 0.25f, 0.5f, 0.75f, 1.0f, 2.0f, 4.0f, 8.0f, 16.0f};
    constexpr int kNumShuttleSpeeds = 9;
    auto nearest_shuttle_idx = [&](float s) -> int {
        int best = 4; // 1.0x
        float best_d = 1e9f;
        for (int i = 0; i < kNumShuttleSpeeds; ++i) {
            const float d = std::abs(kShuttleSpeeds[i] - s);
            if (d < best_d) { best_d = d; best = i; }
        }
        return best;
    };

    if (keybinds.is_action_pressed("playback.toggle")) {
        state.playing = !state.playing;
        if (!state.playing) state.playback_speed = 1.0f;
    } else if (keybinds.is_action_pressed("playback.shuttle_faster")) {
        if (!state.playing) {
            state.playing = true;
            state.playback_speed = 1.0f;
        } else {
            const int idx = std::min(kNumShuttleSpeeds - 1, nearest_shuttle_idx(state.playback_speed) + 1);
            state.playback_speed = kShuttleSpeeds[idx];
        }
    } else if (keybinds.is_action_pressed("playback.shuttle_pause")) {
        state.playing = false;
        state.playback_speed = 1.0f;
    } else if (keybinds.is_action_pressed("playback.shuttle_slower")) {
        if (!state.playing) {
            state.playing = true;
            state.playback_speed = 0.75f;
        } else {
            const int idx = std::max(0, nearest_shuttle_idx(state.playback_speed) - 1);
            state.playback_speed = kShuttleSpeeds[idx];
        }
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
    } else if (keybinds.is_action_pressed("edit.close_all_gaps")) {
        action_close_all_gaps(project, commands, state);
    } else if (keybinds.is_action_pressed("edit.create_compound_clip")) {
        action_create_compound_clip(project, commands, state);
    } else if (keybinds.is_action_pressed("edit.unpack_compound_clip")) {
        action_unpack_compound_clips(project, commands, state);
    } else if (keybinds.is_action_pressed("timeline.open_compound")) {
        if (state.selected_clip.has_value()) {
            if (const auto loc = project.find_clip(*state.selected_clip);
                loc.clip && loc.clip->is_compound()) {
                state.request_open_timeline_id = *loc.clip->compound_timeline_id;
            }
        }
    } else if (keybinds.is_action_pressed("timeline.close_tab")) {
        state.request_close_active_tab = true;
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
    } else if (keybinds.is_action_pressed("nav.jump_last_edit")) {
        if (state.last_edit_time.has_value()) {
            state.playhead = std::max(0.0, *state.last_edit_time);
            state.playhead_scrubbed = true;
            state.scroll_to_playhead = true;
        }
    } else if (keybinds.is_action_pressed("view.zoom_in")) {
        state.pixels_per_second = std::min(240.0f, state.pixels_per_second * 1.2f);
    } else if (keybinds.is_action_pressed("view.zoom_out")) {
        state.pixels_per_second = std::max(12.0f, state.pixels_per_second * 0.83f);
    } else if (keybinds.is_action_pressed("select.clear")) {
        state.clear_selection();
    }
}


} // namespace splice::ui
