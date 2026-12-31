#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/timeline.hpp"

namespace splice::core {

class Command {
public:
    virtual ~Command() = default;
    virtual bool execute(Project& project) = 0;
    virtual void undo(Project& project) = 0;
    [[nodiscard]] virtual std::string name() const = 0;
};

class CommandStack {
public:
    bool execute(std::unique_ptr<Command> cmd, Project& project);
    bool undo(Project& project);
    bool redo(Project& project);
    void clear();

    [[nodiscard]] bool can_undo() const noexcept { return !undo_stack_.empty(); }
    [[nodiscard]] bool can_redo() const noexcept { return !redo_stack_.empty(); }
    [[nodiscard]] size_t undo_count() const noexcept { return undo_stack_.size(); }
    [[nodiscard]] size_t redo_count() const noexcept { return redo_stack_.size(); }
    [[nodiscard]] std::string undo_name() const;
    [[nodiscard]] std::string redo_name() const;

private:
    std::vector<std::unique_ptr<Command>> undo_stack_;
    std::vector<std::unique_ptr<Command>> redo_stack_;
};

// Razor/split clip at timeline time `split_time`. If the clip has a linked pair
// spanning the same time, splits both atomically as one command.
class SplitClipCommand final : public Command {
public:
    SplitClipCommand(ClipId clip_id, double split_time, bool include_linked = true);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return "Split Clip"; }

private:
    ClipId clip_id_;
    double split_time_;
    bool include_linked_;
    std::vector<Track> snapshot_tracks_;
    bool has_snapshot_ = false;
};

// Deletes a clip (leaving a gap). Optionally deletes linked pair atomically.
class DeleteClipCommand final : public Command {
public:
    DeleteClipCommand(ClipId clip_id, bool include_linked = true);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return "Delete Clip"; }

private:
    ClipId clip_id_;
    bool include_linked_;
    std::vector<Track> snapshot_tracks_;
    bool has_snapshot_ = false;
};

// Removes clip(s) and shifts subsequent clips left atomically across either
// the current track only or all sync-locked tracks.
class RippleDeleteCommand final : public Command {
public:
    RippleDeleteCommand(ClipId clip_id, RippleScope scope, bool include_linked = true);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return "Ripple Delete"; }

private:
    ClipId clip_id_;
    RippleScope scope_;
    bool include_linked_;
    std::vector<Track> snapshot_tracks_;
    bool has_snapshot_ = false;
};

// Inserts a clip onto a track in either Insert (ripple right) or Overwrite mode.
class InsertClipCommand final : public Command {
public:
    InsertClipCommand(TrackId track_id, Clip new_clip, EditInsertMode mode);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override {
        return mode_ == EditInsertMode::Insert ? "Insert Clip" : "Overwrite Clip";
    }

private:
    TrackId track_id_;
    Clip new_clip_;
    EditInsertMode mode_;
    std::vector<Track> snapshot_tracks_;
    bool has_snapshot_ = false;
};

// Moves a clip to a new timeline_start (and optionally to a different track of the same type).
class MoveClipCommand final : public Command {
public:
    MoveClipCommand(ClipId clip_id, double new_start, std::optional<TrackId> target_track = std::nullopt);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return "Move Clip"; }

private:
    ClipId clip_id_;
    double new_start_;
    std::optional<TrackId> target_track_;
    std::vector<Track> snapshot_tracks_;
    bool has_snapshot_ = false;
};

// Attaches two clips' linked_clip references, or detaches a clip from its link.
class AttachDetachLinkCommand final : public Command {
public:
    // Attach mode: links clip_a <-> clip_b
    static std::unique_ptr<AttachDetachLinkCommand> attach(ClipId clip_a, ClipId clip_b);
    // Detach mode: clears link on clip_id (and its partner if mutual)
    static std::unique_ptr<AttachDetachLinkCommand> detach(ClipId clip_id);

    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return is_attach_ ? "Attach Link" : "Detach Link"; }

private:
    AttachDetachLinkCommand(bool is_attach, ClipId a, ClipId b)
        : is_attach_(is_attach), clip_a_(a), clip_b_(b) {}

    bool is_attach_;
    ClipId clip_a_;
    ClipId clip_b_;
    std::vector<Track> snapshot_tracks_;
    bool has_snapshot_ = false;
};

// Adds or updates a keyframe on a named ClipEffects parameter.
class SetKeyframeCommand final : public Command {
public:
    SetKeyframeCommand(ClipId clip_id, std::string param_name, Keyframe<float> kf);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return "Set Keyframe"; }

private:
    ClipId clip_id_;
    std::string param_name_;
    Keyframe<float> new_kf_;
    KeyframeTrack<float> prev_track_;
    bool has_prev_ = false;
};

// Removes a keyframe at `time` from a named ClipEffects parameter.
class RemoveKeyframeCommand final : public Command {
public:
    RemoveKeyframeCommand(ClipId clip_id, std::string param_name, double time);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return "Remove Keyframe"; }

private:
    ClipId clip_id_;
    std::string param_name_;
    double time_;
    KeyframeTrack<float> prev_track_;
    bool has_prev_ = false;
};

// Ripple-trims left (Q: remove [clip.start, playhead]) or right (E: remove [playhead, clip.end])
// and shifts subsequent clips left atomically across the active RippleScope.
class RippleTrimCommand final : public Command {
public:
    enum class Side { Left, Right };

    RippleTrimCommand(double playhead, Side side, RippleScope scope,
                      std::optional<ClipId> target_clip = std::nullopt);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override {
        return side_ == Side::Left ? "Ripple Trim Left" : "Ripple Trim Right";
    }

private:
    double playhead_;
    Side side_;
    RippleScope scope_;
    std::optional<ClipId> target_clip_;
    std::vector<Track> snapshot_tracks_;
    bool has_snapshot_ = false;
};

// Deletes all clips under the given playhead (or ripples them) atomically as one command.
class DeleteUnderPlayheadCommand final : public Command {
public:
    DeleteUnderPlayheadCommand(double playhead, bool ripple, RippleScope scope);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override {
        return ripple_ ? "Ripple Delete Under Playhead" : "Delete Under Playhead";
    }

private:
    double playhead_;
    bool ripple_;
    RippleScope scope_;
    std::vector<Track> snapshot_tracks_;
    bool has_snapshot_ = false;
};

// Generic atomic snapshot command for ANY track/clip/property mutation
// (add/delete/rename/reorder track, mute/lock/sync-lock, volume, blend mode, etc.).
class ProjectSnapshotCommand final : public Command {
public:
    ProjectSnapshotCommand(std::string label, std::vector<Track> before, std::vector<Track> after);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return label_; }

private:
    std::string label_;
    std::vector<Track> before_;
    std::vector<Track> after_;
};

// Atomic snapshot command for ANY timeline marker mutation
// (add, delete, recolor, rename marker).
class MarkersSnapshotCommand final : public Command {
public:
    MarkersSnapshotCommand(std::string label,
                           std::vector<TimelineMarker> before,
                           std::vector<TimelineMarker> after);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return label_; }

private:
    std::string label_;
    std::vector<TimelineMarker> before_;
    std::vector<TimelineMarker> after_;
};

// Atomic snapshot command for ANY Media Bin / virtual folder mutation
// (create/rename/recolor/delete folder, move media into folder, remove media from bin).
class MediaBinSnapshotCommand final : public Command {
public:
    MediaBinSnapshotCommand(std::string label,
                            std::vector<MediaItem> before_media,
                            std::vector<MediaFolder> before_folders,
                            std::vector<MediaItem> after_media,
                            std::vector<MediaFolder> after_folders);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return label_; }

private:
    std::string label_;
    std::vector<MediaItem> before_media_;
    std::vector<MediaFolder> before_folders_;
    std::vector<MediaItem> after_media_;
    std::vector<MediaFolder> after_folders_;
};

// Atomic snapshot command for compound clip / nested timeline mutations
// (create compound clip, rename/delete sequence, edit sequence list).
class CompoundSnapshotCommand final : public Command {
public:
    CompoundSnapshotCommand(std::string label,
                            std::vector<Track> before_tracks,
                            std::vector<TimelineMarker> before_markers,
                            std::vector<TimelineSequence> before_sequences,
                            std::vector<Track> after_tracks,
                            std::vector<TimelineMarker> after_markers,
                            std::vector<TimelineSequence> after_sequences);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return label_; }

private:
    std::string label_;
    std::vector<Track> before_tracks_;
    std::vector<TimelineMarker> before_markers_;
    std::vector<TimelineSequence> before_sequences_;
    std::vector<Track> after_tracks_;
    std::vector<TimelineMarker> after_markers_;
    std::vector<TimelineSequence> after_sequences_;
};

// Splits all clips under the given playhead atomically as one command.
class SplitUnderPlayheadCommand final : public Command {
public:
    explicit SplitUnderPlayheadCommand(double playhead);
    bool execute(Project& project) override;
    void undo(Project& project) override;
    [[nodiscard]] std::string name() const override { return "Split Under Playhead"; }

private:
    double playhead_;
    std::vector<Track> snapshot_tracks_;
    bool has_snapshot_ = false;
};

} // namespace splice::core
