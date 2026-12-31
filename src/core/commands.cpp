#include "core/commands.hpp"

#include <algorithm>
#include <unordered_set>
#include <vector>

namespace splice::core {

// ---------------------------------------------------------------------------
// CommandStack
// ---------------------------------------------------------------------------

bool CommandStack::execute(std::unique_ptr<Command> cmd, Project& project) {
    if (!cmd) {
        return false;
    }
    if (!cmd->execute(project)) {
        return false;
    }
    undo_stack_.push_back(std::move(cmd));
    redo_stack_.clear();
    return true;
}

bool CommandStack::undo(Project& project) {
    if (undo_stack_.empty()) {
        return false;
    }
    auto cmd = std::move(undo_stack_.back());
    undo_stack_.pop_back();
    cmd->undo(project);
    redo_stack_.push_back(std::move(cmd));
    return true;
}

bool CommandStack::redo(Project& project) {
    if (redo_stack_.empty()) {
        return false;
    }
    auto cmd = std::move(redo_stack_.back());
    redo_stack_.pop_back();
    cmd->execute(project);
    undo_stack_.push_back(std::move(cmd));
    return true;
}

void CommandStack::clear() {
    undo_stack_.clear();
    redo_stack_.clear();
}

std::string CommandStack::undo_name() const {
    return undo_stack_.empty() ? "" : undo_stack_.back()->name();
}

std::string CommandStack::redo_name() const {
    return redo_stack_.empty() ? "" : redo_stack_.back()->name();
}

// ---------------------------------------------------------------------------
// Helper
// ---------------------------------------------------------------------------

namespace {

bool split_single_clip_at(Project& project, ClipId id, double t,
                          ClipId& out_right_id) {
    const auto loc = project.find_clip(id);
    if (!loc.track || !loc.clip) {
        return false;
    }
    constexpr double kMinLen = 1e-4;
    if (t <= loc.clip->timeline_start + kMinLen || t >= loc.clip->timeline_end() - kMinLen) {
        return false;
    }

    const double offset = t - loc.clip->timeline_start;
    Clip right = *loc.clip;
    right.id = project.next_id();
    right.timeline_start = t;
    right.in_point = loc.clip->in_point + offset;
    right.linked_clip.reset();
    loc.clip->effects.split_at(offset, right.effects);

    loc.clip->out_point = right.in_point;
    out_right_id = right.id;

    loc.track->clips.push_back(std::move(right));
    loc.track->sort_clips();
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// SplitClipCommand
// ---------------------------------------------------------------------------

SplitClipCommand::SplitClipCommand(ClipId clip_id, double split_time, bool include_linked)
    : clip_id_(clip_id), split_time_(split_time), include_linked_(include_linked) {}

bool SplitClipCommand::execute(Project& project) {
    const auto loc = project.find_clip(clip_id_);
    if (!loc.clip || loc.track->locked) {
        return false;
    }

    const std::optional<ClipId> partner_id =
        include_linked_ ? loc.clip->linked_clip : std::nullopt;

    snapshot_tracks_ = project.tracks;
    ClipId right_a = 0;
    if (!split_single_clip_at(project, clip_id_, split_time_, right_a)) {
        return false;
    }

    if (partner_id.has_value()) {
        ClipId right_b = 0;
        if (split_single_clip_at(project, *partner_id, split_time_, right_b)) {
            auto ra = project.find_clip(right_a);
            auto rb = project.find_clip(right_b);
            if (ra.clip && rb.clip) {
                ra.clip->linked_clip = right_b;
                rb.clip->linked_clip = right_a;
            }
        }
    }

    has_snapshot_ = true;
    return true;
}

void SplitClipCommand::undo(Project& project) {
    if (has_snapshot_) {
        project.tracks = snapshot_tracks_;
    }
}

// ---------------------------------------------------------------------------
// DeleteClipCommand
// ---------------------------------------------------------------------------

DeleteClipCommand::DeleteClipCommand(ClipId clip_id, bool include_linked)
    : clip_id_(clip_id), include_linked_(include_linked) {}

bool DeleteClipCommand::execute(Project& project) {
    const auto loc = project.find_clip(clip_id_);
    if (!loc.clip || loc.track->locked) {
        return false;
    }

    snapshot_tracks_ = project.tracks;

    std::unordered_set<ClipId> linked_group;
    linked_group.insert(clip_id_);
    std::vector<ClipId> frontier = {clip_id_};
    while (!frontier.empty()) {
        const ClipId cur = frontier.back();
        frontier.pop_back();
        for (const auto& tr : project.tracks) {
            for (const auto& c : tr.clips) {
                if (c.id == cur && c.linked_clip.has_value() &&
                    linked_group.insert(*c.linked_clip).second) {
                    frontier.push_back(*c.linked_clip);
                } else if (c.linked_clip.has_value() && *c.linked_clip == cur &&
                           linked_group.insert(c.id).second) {
                    frontier.push_back(c.id);
                }
            }
        }
    }

    if (include_linked_) {
        for (auto& tr : project.tracks) {
            if (tr.locked) continue;
            std::erase_if(tr.clips, [&](const Clip& c) {
                return linked_group.count(c.id) > 0;
            });
        }
    } else {
        loc.track->clips.erase(loc.track->clips.begin() + static_cast<ptrdiff_t>(loc.clip_index));
        for (auto& tr : project.tracks) {
            for (auto& c : tr.clips) {
                if (c.linked_clip == clip_id_) {
                    c.linked_clip.reset();
                }
            }
        }
    }

    has_snapshot_ = true;
    return true;
}

void DeleteClipCommand::undo(Project& project) {
    if (has_snapshot_) {
        project.tracks = snapshot_tracks_;
    }
}

// ---------------------------------------------------------------------------
// RippleDeleteCommand
// ---------------------------------------------------------------------------

RippleDeleteCommand::RippleDeleteCommand(ClipId clip_id, RippleScope scope, bool include_linked)
    : clip_id_(clip_id), scope_(scope), include_linked_(include_linked) {}

bool RippleDeleteCommand::execute(Project& project) {
    const auto loc = project.find_clip(clip_id_);
    if (!loc.clip || loc.track->locked) {
        return false;
    }

    snapshot_tracks_ = project.tracks;
    const TrackId primary_track_id = loc.track->id;
    const double gap_start = loc.clip->timeline_start;
    const double gap_len = loc.clip->duration();

    std::unordered_set<ClipId> linked_group;
    linked_group.insert(clip_id_);
    std::vector<ClipId> frontier = {clip_id_};
    while (!frontier.empty()) {
        const ClipId cur = frontier.back();
        frontier.pop_back();
        for (const auto& tr : project.tracks) {
            for (const auto& c : tr.clips) {
                if (c.id == cur && c.linked_clip.has_value() &&
                    linked_group.insert(*c.linked_clip).second) {
                    frontier.push_back(*c.linked_clip);
                } else if (c.linked_clip.has_value() && *c.linked_clip == cur &&
                           linked_group.insert(c.id).second) {
                    frontier.push_back(c.id);
                }
            }
        }
    }

    std::unordered_set<TrackId> affected_tracks;
    affected_tracks.insert(primary_track_id);

    if (include_linked_) {
        for (auto& tr : project.tracks) {
            if (tr.locked) continue;
            const size_t before_sz = tr.clips.size();
            std::erase_if(tr.clips, [&](const Clip& c) {
                return linked_group.count(c.id) > 0;
            });
            if (tr.clips.size() != before_sz) {
                affected_tracks.insert(tr.id);
            }
        }
    } else {
        loc.track->clips.erase(loc.track->clips.begin() + static_cast<ptrdiff_t>(loc.clip_index));
        for (auto& tr : project.tracks) {
            for (auto& c : tr.clips) {
                if (c.linked_clip == clip_id_) {
                    c.linked_clip.reset();
                }
            }
        }
    }

    const double gap_end = gap_start + gap_len;
    constexpr double kEps = 1e-4;

    for (auto& track : project.tracks) {
        const bool should_shift =
            (scope_ == RippleScope::CurrentTrack)
                ? (affected_tracks.count(track.id) > 0)
                : (!track.locked && track.sync_locked);
        if (!should_shift) {
            continue;
        }
        if (scope_ == RippleScope::AllSyncedTracks) {
            // Cut out the [gap_start, gap_end) range on synced tracks (e.g. A2, A3
            // from multi-track recordings not directly linked to V1) so shifting
            // subsequent clips left never overlays them onto un-deleted clips.
            std::vector<Clip> updated;
            updated.reserve(track.clips.size());
            for (auto& c : track.clips) {
                const double cs = c.timeline_start;
                const double ce = c.timeline_end();
                if (ce <= gap_start + kEps) {
                    // Entirely before gap
                    updated.push_back(std::move(c));
                } else if (cs >= gap_end - kEps) {
                    // Entirely after gap — shift left
                    c.timeline_start = std::max(0.0, cs - gap_len);
                    updated.push_back(std::move(c));
                } else if (cs >= gap_start - kEps && ce <= gap_end + kEps) {
                    // Entirely inside gap — remove so nothing overlays
                    continue;
                } else if (cs < gap_start - kEps && ce > gap_end + kEps) {
                    // Spans across the entire gap — keep left half + shifted right half
                    Clip right = c;
                    c.out_point = c.in_point + (gap_start - cs);
                    right.id = project.next_id();
                    right.linked_clip.reset();
                    right.in_point = right.in_point + (gap_end - cs);
                    right.timeline_start = gap_start;
                    updated.push_back(std::move(c));
                    updated.push_back(std::move(right));
                } else if (cs < gap_start - kEps) {
                    // Overlaps left side of gap — trim right edge
                    c.out_point = c.in_point + (gap_start - cs);
                    updated.push_back(std::move(c));
                } else {
                    // Overlaps right side of gap — trim left edge and align to gap_start
                    const double cut = gap_end - cs;
                    c.in_point += cut;
                    c.timeline_start = gap_start;
                    updated.push_back(std::move(c));
                }
            }
            track.clips = std::move(updated);
        } else {
            for (auto& c : track.clips) {
                if (c.timeline_start >= gap_start - kEps) {
                    c.timeline_start = std::max(0.0, c.timeline_start - gap_len);
                }
            }
        }
        track.sort_clips();
    }

    has_snapshot_ = true;
    return true;
}

void RippleDeleteCommand::undo(Project& project) {
    if (has_snapshot_) {
        project.tracks = snapshot_tracks_;
    }
}

// ---------------------------------------------------------------------------
// InsertClipCommand
// ---------------------------------------------------------------------------

InsertClipCommand::InsertClipCommand(TrackId track_id, Clip new_clip, EditInsertMode mode)
    : track_id_(track_id), new_clip_(std::move(new_clip)), mode_(mode) {}

bool InsertClipCommand::execute(Project& project) {
    Track* track = project.find_track(track_id_);
    if (!track || track->locked || new_clip_.duration() <= 0.0) {
        return false;
    }

    snapshot_tracks_ = project.tracks;

    Clip clip = new_clip_;
    if (clip.id == 0) {
        clip.id = project.next_id();
    }
    clip.track_id = track_id_;

    const double ins_start = clip.timeline_start;
    const double ins_end = clip.timeline_end();
    const double ins_len = clip.duration();

    if (mode_ == EditInsertMode::Insert) {
        for (auto& c : track->clips) {
            if (c.timeline_start >= ins_start) {
                c.timeline_start += ins_len;
            }
        }
        track->clips.push_back(std::move(clip));
    } else {
        // Overwrite mode: trim or remove overlapping spans on target track
        std::vector<Clip> updated;
        updated.reserve(track->clips.size() + 2);
        for (auto& c : track->clips) {
            const double c_start = c.timeline_start;
            const double c_end = c.timeline_end();
            if (c_end <= ins_start || c_start >= ins_end) {
                updated.push_back(std::move(c));
            } else if (c_start < ins_start && c_end > ins_end) {
                // Split around overwritten middle
                Clip right = c;
                right.id = project.next_id();
                right.linked_clip.reset();
                right.in_point = c.in_point + (ins_end - c_start);
                right.timeline_start = ins_end;

                c.out_point = c.in_point + (ins_start - c_start);
                updated.push_back(std::move(c));
                updated.push_back(std::move(right));
            } else if (c_start < ins_start) {
                c.out_point = c.in_point + (ins_start - c_start);
                updated.push_back(std::move(c));
            } else if (c_end > ins_end) {
                c.in_point = c.in_point + (ins_end - c_start);
                c.timeline_start = ins_end;
                updated.push_back(std::move(c));
            }
            // else fully covered -> dropped
        }
        updated.push_back(std::move(clip));
        track->clips = std::move(updated);
    }

    track->sort_clips();
    has_snapshot_ = true;
    return true;
}

void InsertClipCommand::undo(Project& project) {
    if (has_snapshot_) {
        project.tracks = snapshot_tracks_;
    }
}

// ---------------------------------------------------------------------------
// MoveClipCommand
// ---------------------------------------------------------------------------

MoveClipCommand::MoveClipCommand(ClipId clip_id, double new_start,
                                 std::optional<TrackId> target_track)
    : clip_id_(clip_id), new_start_(std::max(0.0, new_start)), target_track_(target_track) {}

bool MoveClipCommand::execute(Project& project) {
    const auto loc = project.find_clip(clip_id_);
    if (!loc.clip || loc.track->locked) {
        return false;
    }

    snapshot_tracks_ = project.tracks;

    if (target_track_.has_value() && *target_track_ != loc.track->id) {
        Track* dst = project.find_track(*target_track_);
        if (!dst || dst->locked || dst->type != loc.track->type) {
            return false;
        }
        Clip moved = std::move(*loc.clip);
        loc.track->clips.erase(loc.track->clips.begin() + static_cast<ptrdiff_t>(loc.clip_index));
        moved.track_id = dst->id;
        moved.timeline_start = new_start_;
        dst->clips.push_back(std::move(moved));
        dst->sort_clips();
    } else {
        loc.clip->timeline_start = new_start_;
        loc.track->sort_clips();
    }

    has_snapshot_ = true;
    return true;
}

void MoveClipCommand::undo(Project& project) {
    if (has_snapshot_) {
        project.tracks = snapshot_tracks_;
    }
}

// ---------------------------------------------------------------------------
// AttachDetachLinkCommand
// ---------------------------------------------------------------------------

std::unique_ptr<AttachDetachLinkCommand> AttachDetachLinkCommand::attach(ClipId clip_a,
                                                                         ClipId clip_b) {
    return std::unique_ptr<AttachDetachLinkCommand>(
        new AttachDetachLinkCommand(true, clip_a, clip_b));
}

std::unique_ptr<AttachDetachLinkCommand> AttachDetachLinkCommand::detach(ClipId clip_id) {
    return std::unique_ptr<AttachDetachLinkCommand>(
        new AttachDetachLinkCommand(false, clip_id, 0));
}

bool AttachDetachLinkCommand::execute(Project& project) {
    snapshot_tracks_ = project.tracks;

    if (is_attach_) {
        if (clip_a_ == clip_b_) {
            return false;
        }
        auto la = project.find_clip(clip_a_);
        auto lb = project.find_clip(clip_b_);
        if (!la.clip || !lb.clip) {
            return false;
        }
        la.clip->linked_clip = clip_b_;
        lb.clip->linked_clip = clip_a_;
    } else {
        auto la = project.find_clip(clip_a_);
        if (!la.clip || !la.clip->linked_clip.has_value()) {
            return false;
        }
        const ClipId partner = *la.clip->linked_clip;
        la.clip->linked_clip.reset();
        auto lb = project.find_clip(partner);
        if (lb.clip && lb.clip->linked_clip == clip_a_) {
            lb.clip->linked_clip.reset();
        }
    }

    has_snapshot_ = true;
    return true;
}

void AttachDetachLinkCommand::undo(Project& project) {
    if (has_snapshot_) {
        project.tracks = snapshot_tracks_;
    }
}

// ---------------------------------------------------------------------------
// SetKeyframeCommand / RemoveKeyframeCommand
// ---------------------------------------------------------------------------

SetKeyframeCommand::SetKeyframeCommand(ClipId clip_id, std::string param_name, Keyframe<float> kf)
    : clip_id_(clip_id), param_name_(std::move(param_name)), new_kf_(kf) {}

bool SetKeyframeCommand::execute(Project& project) {
    auto loc = project.find_clip(clip_id_);
    if (!loc.clip) {
        return false;
    }
    auto* track = loc.clip->effects.param_by_name(param_name_);
    if (!track) {
        return false;
    }
    prev_track_ = *track;
    track->set_keyframe(new_kf_);
    has_prev_ = true;
    return true;
}

void SetKeyframeCommand::undo(Project& project) {
    if (!has_prev_) {
        return;
    }
    auto loc = project.find_clip(clip_id_);
    if (!loc.clip) {
        return;
    }
    if (auto* track = loc.clip->effects.param_by_name(param_name_)) {
        *track = prev_track_;
    }
}

RemoveKeyframeCommand::RemoveKeyframeCommand(ClipId clip_id, std::string param_name, double time)
    : clip_id_(clip_id), param_name_(std::move(param_name)), time_(time) {}

bool RemoveKeyframeCommand::execute(Project& project) {
    auto loc = project.find_clip(clip_id_);
    if (!loc.clip) {
        return false;
    }
    auto* track = loc.clip->effects.param_by_name(param_name_);
    if (!track) {
        return false;
    }
    prev_track_ = *track;
    if (!track->remove_keyframe(time_)) {
        return false;
    }
    has_prev_ = true;
    return true;
}

void RemoveKeyframeCommand::undo(Project& project) {
    if (!has_prev_) {
        return;
    }
    auto loc = project.find_clip(clip_id_);
    if (!loc.clip) {
        return;
    }
    if (auto* track = loc.clip->effects.param_by_name(param_name_)) {
        *track = prev_track_;
    }
}

// ---------------------------------------------------------------------------
// RippleTrimCommand (Q / E)
// ---------------------------------------------------------------------------

RippleTrimCommand::RippleTrimCommand(double playhead, Side side, RippleScope scope,
                                     std::optional<ClipId> target_clip)
    : playhead_(playhead), side_(side), scope_(scope), target_clip_(target_clip) {}

bool RippleTrimCommand::execute(Project& project) {
    constexpr double kMinLen = 1e-4;
    std::vector<ClipId> to_trim;

    auto matches_side = [&](const Clip& c) -> bool {
        if (side_ == Side::Left) {
            // Match clips straddling playhead OR ending right at the split playhead.
            return c.timeline_start < playhead_ - kMinLen &&
                   c.timeline_end() >= playhead_ - kMinLen;
        }
        // Match clips straddling playhead OR starting right at the split playhead.
        return c.timeline_start <= playhead_ + kMinLen &&
               c.timeline_end() > playhead_ + kMinLen;
    };

    if (scope_ == RippleScope::CurrentTrack && target_clip_.has_value()) {
        const auto loc = project.find_clip(*target_clip_);
        if (loc.track && !loc.track->locked) {
            if (loc.clip && matches_side(*loc.clip)) {
                to_trim.push_back(loc.clip->id);
                if (loc.clip->linked_clip.has_value()) {
                    const auto ploc = project.find_clip(*loc.clip->linked_clip);
                    if (ploc.clip && !ploc.track->locked && matches_side(*ploc.clip)) {
                        to_trim.push_back(ploc.clip->id);
                    }
                }
            } else {
                // Standard NLE behavior: if target_clip isn't under the playhead,
                // trim the clip under/adjacent to the playhead on target_clip's track.
                for (const auto& c : loc.track->clips) {
                    if (matches_side(c)) {
                        to_trim.push_back(c.id);
                    }
                }
            }
        }
    } else {
        // In AllSyncedTracks mode (default): trim ALL clips under/adjacent to playhead
        // across all unlocked sync-locked tracks so V1 + A1 + A2 + A3 stay aligned!
        for (const auto& t : project.tracks) {
            if (t.locked) continue;
            if (scope_ == RippleScope::AllSyncedTracks && !t.sync_locked) continue;
            for (const auto& c : t.clips) {
                if (matches_side(c)) {
                    to_trim.push_back(c.id);
                }
            }
        }
    }

    if (to_trim.empty()) {
        return false;
    }

    snapshot_tracks_ = project.tracks;

    // Use the SHORTEST removed span (closest split edge to playhead) so an unsplit
    // track can NEVER over-shift a split track onto its previous clip!
    double gap_start = playhead_;
    double gap_len = 1e30;
    TrackId primary_track = 0;

    for (const ClipId cid : to_trim) {
        const auto loc = project.find_clip(cid);
        if (!loc.clip || loc.track->locked) continue;
        if (primary_track == 0) primary_track = loc.track->id;

        if (side_ == Side::Left) {
            const double removed = playhead_ - loc.clip->timeline_start;
            if (removed <= kMinLen) continue;
            gap_len = std::min(gap_len, removed);
        } else {
            const double removed = loc.clip->timeline_end() - playhead_;
            if (removed <= kMinLen) continue;
            gap_len = std::min(gap_len, removed);
        }
    }

    if (gap_len <= kMinLen || gap_len > 1e29) {
        return false;
    }

    if (side_ == Side::Left) {
        gap_start = std::max(0.0, playhead_ - gap_len);
    } else {
        gap_start = playhead_;
    }

    for (const ClipId cid : to_trim) {
        const auto loc = project.find_clip(cid);
        if (!loc.clip || loc.track->locked) continue;

        if (side_ == Side::Left) {
            const double removed = std::min(gap_len, playhead_ - loc.clip->timeline_start);
            if (removed <= kMinLen) continue;
            if (loc.clip->timeline_start >= gap_start - kMinLen) {
                // Entire [timeline_start, playhead_] is inside the removed gap
                loc.clip->in_point += removed;
                loc.clip->timeline_start += removed;
            } else {
                // Clip starts before gap_start — trim its tail before playhead
                loc.clip->out_point -= removed;
            }
            if (loc.clip->duration() <= kMinLen) {
                loc.track->clips.erase(loc.track->clips.begin() + static_cast<ptrdiff_t>(loc.clip_index));
            }
        } else {
            const double removed = std::min(gap_len, loc.clip->timeline_end() - playhead_);
            if (removed <= kMinLen) continue;
            loc.clip->out_point = loc.clip->in_point + (playhead_ - loc.clip->timeline_start);
            if (loc.clip->duration() <= kMinLen) {
                loc.track->clips.erase(loc.track->clips.begin() + static_cast<ptrdiff_t>(loc.clip_index));
            }
        }
    }

    for (auto& track : project.tracks) {
        const bool should_shift =
            (scope_ == RippleScope::CurrentTrack)
                ? (track.id == primary_track)
                : (!track.locked && track.sync_locked);
        if (!should_shift) continue;
        for (auto& c : track.clips) {
            if (c.timeline_start >= gap_start + (side_ == Side::Right ? kMinLen : -kMinLen)) {
                c.timeline_start = std::max(0.0, c.timeline_start - gap_len);
            }
        }
        track.sort_clips();
    }

    has_snapshot_ = true;
    return true;
}

void RippleTrimCommand::undo(Project& project) {
    if (has_snapshot_) {
        project.tracks = snapshot_tracks_;
    }
}

// ---------------------------------------------------------------------------
// DeleteUnderPlayheadCommand
// ---------------------------------------------------------------------------

DeleteUnderPlayheadCommand::DeleteUnderPlayheadCommand(double playhead, bool ripple, RippleScope scope)
    : playhead_(playhead), ripple_(ripple), scope_(scope) {}

bool DeleteUnderPlayheadCommand::execute(Project& project) {
    double min_start = 1e30;
    double max_end = -1e30;
    bool found_any = false;
    TrackId first_track = 0;

    for (const auto& t : project.tracks) {
        if (t.locked) continue;
        for (const auto& c : t.clips) {
            if (c.contains_time(playhead_)) {
                found_any = true;
                if (first_track == 0) first_track = t.id;
                min_start = std::min(min_start, c.timeline_start);
                max_end = std::max(max_end, c.timeline_end());
            }
        }
    }

    if (!found_any) {
        return false;
    }

    snapshot_tracks_ = project.tracks;

    for (auto& t : project.tracks) {
        if (t.locked) continue;
        std::erase_if(t.clips, [&](const Clip& c) { return c.contains_time(playhead_); });
    }

    if (ripple_ && max_end > min_start) {
        const double gap_len = max_end - min_start;
        for (auto& t : project.tracks) {
            const bool should_shift =
                (scope_ == RippleScope::CurrentTrack)
                    ? (t.id == first_track)
                    : (!t.locked && t.sync_locked);
            if (!should_shift) continue;
            for (auto& c : t.clips) {
                if (c.timeline_start >= min_start) {
                    c.timeline_start = std::max(0.0, c.timeline_start - gap_len);
                }
            }
            t.sort_clips();
        }
    }

    has_snapshot_ = true;
    return true;
}

void DeleteUnderPlayheadCommand::undo(Project& project) {
    if (has_snapshot_) {
        project.tracks = snapshot_tracks_;
    }
}

// ---------------------------------------------------------------------------
// ProjectSnapshotCommand
// ---------------------------------------------------------------------------

ProjectSnapshotCommand::ProjectSnapshotCommand(std::string label,
                                               std::vector<Track> before,
                                               std::vector<Track> after)
    : label_(std::move(label)), before_(std::move(before)), after_(std::move(after)) {}

bool ProjectSnapshotCommand::execute(Project& project) {
    project.tracks = after_;
    return true;
}

void ProjectSnapshotCommand::undo(Project& project) {
    project.tracks = before_;
}

// ---------------------------------------------------------------------------
// SplitUnderPlayheadCommand
// ---------------------------------------------------------------------------

SplitUnderPlayheadCommand::SplitUnderPlayheadCommand(double playhead)
    : playhead_(playhead) {}

bool SplitUnderPlayheadCommand::execute(Project& project) {
    std::vector<ClipId> to_split;
    for (const auto& t : project.tracks) {
        if (t.locked) continue;
        for (const auto& c : t.clips) {
            if (playhead_ > c.timeline_start + 1e-4 && playhead_ < c.timeline_end() - 1e-4) {
                to_split.push_back(c.id);
            }
        }
    }
    if (to_split.empty()) {
        return false;
    }

    snapshot_tracks_ = project.tracks;
    std::vector<std::pair<ClipId, ClipId>> old_links;
    std::vector<std::pair<ClipId, ClipId>> old_to_right;
    for (const ClipId cid : to_split) {
        if (const auto loc = project.find_clip(cid); loc.clip && loc.clip->linked_clip.has_value()) {
            old_links.emplace_back(cid, *loc.clip->linked_clip);
        }
    }

    bool any_split = false;
    for (const ClipId cid : to_split) {
        ClipId right_id = 0;
        if (split_single_clip_at(project, cid, playhead_, right_id)) {
            old_to_right.emplace_back(cid, right_id);
            any_split = true;
        }
    }
    if (!any_split) {
        project.tracks = snapshot_tracks_;
        return false;
    }

    // Preserve all links between split clips on their new right-hand halves
    auto lookup_right = [&](ClipId old_id) -> ClipId {
        for (const auto& [oid, rid] : old_to_right) {
            if (oid == old_id) return rid;
        }
        return 0;
    };
    for (const auto& [old_id, old_partner] : old_links) {
        const ClipId ra = lookup_right(old_id);
        const ClipId rb = lookup_right(old_partner);
        if (ra != 0 && rb != 0) {
            if (auto rloc = project.find_clip(ra); rloc.clip) {
                rloc.clip->linked_clip = rb;
            }
        }
    }

    has_snapshot_ = true;
    return true;
}

void SplitUnderPlayheadCommand::undo(Project& project) {
    if (has_snapshot_) {
        project.tracks = snapshot_tracks_;
    }
}

// ---------------------------------------------------------------------------
// MarkersSnapshotCommand
// ---------------------------------------------------------------------------

MarkersSnapshotCommand::MarkersSnapshotCommand(std::string label,
                                               std::vector<TimelineMarker> before,
                                               std::vector<TimelineMarker> after)
    : label_(std::move(label)), before_(std::move(before)), after_(std::move(after)) {}

bool MarkersSnapshotCommand::execute(Project& project) {
    project.markers = after_;
    return true;
}

void MarkersSnapshotCommand::undo(Project& project) {
    project.markers = before_;
}

// ---------------------------------------------------------------------------
// MediaBinSnapshotCommand
// ---------------------------------------------------------------------------

MediaBinSnapshotCommand::MediaBinSnapshotCommand(std::string label,
                                                 std::vector<MediaItem> before_media,
                                                 std::vector<MediaFolder> before_folders,
                                                 std::vector<MediaItem> after_media,
                                                 std::vector<MediaFolder> after_folders)
    : label_(std::move(label)),
      before_media_(std::move(before_media)),
      before_folders_(std::move(before_folders)),
      after_media_(std::move(after_media)),
      after_folders_(std::move(after_folders)) {}

bool MediaBinSnapshotCommand::execute(Project& project) {
    project.media_bin = after_media_;
    project.media_folders = after_folders_;
    return true;
}

void MediaBinSnapshotCommand::undo(Project& project) {
    project.media_bin = before_media_;
    project.media_folders = before_folders_;
}

// ---------------------------------------------------------------------------
// CompoundSnapshotCommand
// ---------------------------------------------------------------------------

CompoundSnapshotCommand::CompoundSnapshotCommand(std::string label,
                                                 std::vector<Track> before_tracks,
                                                 std::vector<TimelineMarker> before_markers,
                                                 std::vector<TimelineSequence> before_sequences,
                                                 std::vector<Track> after_tracks,
                                                 std::vector<TimelineMarker> after_markers,
                                                 std::vector<TimelineSequence> after_sequences)
    : label_(std::move(label)),
      before_tracks_(std::move(before_tracks)),
      before_markers_(std::move(before_markers)),
      before_sequences_(std::move(before_sequences)),
      after_tracks_(std::move(after_tracks)),
      after_markers_(std::move(after_markers)),
      after_sequences_(std::move(after_sequences)) {}

bool CompoundSnapshotCommand::execute(Project& project) {
    project.tracks = after_tracks_;
    project.markers = after_markers_;
    project.sequences = after_sequences_;
    return true;
}

void CompoundSnapshotCommand::undo(Project& project) {
    project.tracks = before_tracks_;
    project.markers = before_markers_;
    project.sequences = before_sequences_;
}

} // namespace splice::core
