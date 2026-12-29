#include <cassert>
#include <cmath>
#include <memory>
#include <print>

#include "core/commands.hpp"
#include "core/keyframe.hpp"
#include "core/project_io.hpp"
#include "core/timeline.hpp"

namespace {

bool approx(double a, double b, double eps = 1e-4) {
    return std::abs(a - b) <= eps;
}

void test_keyframe_interpolation() {
    splice::core::KeyframeTrack<float> track(1.0f);
    assert(approx(track.evaluate(5.0), 1.0));

    // Linear
    track.set_keyframe({0.0, 0.0f, splice::core::InterpMode::Linear});
    track.set_keyframe({10.0, 100.0f, splice::core::InterpMode::Linear});
    assert(approx(track.evaluate(-1.0), 0.0));
    assert(approx(track.evaluate(2.5), 25.0));
    assert(approx(track.evaluate(5.0), 50.0));
    assert(approx(track.evaluate(12.0), 100.0));

    // Step
    track.set_keyframe({0.0, 10.0f, splice::core::InterpMode::Step});
    assert(approx(track.evaluate(4.9), 10.0));
    assert(approx(track.evaluate(10.0), 100.0));

    // Cubic bezier (ease-in-out)
    splice::core::Keyframe<float> k0{0.0, 0.0f, splice::core::InterpMode::CubicBezier,
                                     0.42f, 0.0f, 0.58f, 1.0f};
    track.set_keyframe(k0);
    assert(approx(track.evaluate(0.0), 0.0));
    assert(approx(track.evaluate(5.0), 50.0, 1.0));
    assert(approx(track.evaluate(10.0), 100.0));
    // Early value should be below linear (ease-in starts slow)
    assert(track.evaluate(2.0) < 20.0f);
    // Late value should be above linear (ease-out slows near top)
    assert(track.evaluate(8.0) > 80.0f);

    std::println("  [PASS] test_keyframe_interpolation");
}

void test_split_and_link() {
    splice::core::Project proj;
    auto m = proj.add_media({0, "clip.mp4", "/clip.mp4", 10.0, 1920, 1200, 60.0, true, true, {}});
    auto vt = proj.add_track("V1", splice::core::TrackType::Video);
    auto at = proj.add_track("A1", splice::core::TrackType::Audio);

    splice::core::Clip vc{proj.next_id(), m, vt, "V", 0.0, 0.0, 10.0, std::nullopt, {}};
    splice::core::Clip ac{proj.next_id(), m, at, "A", 0.0, 0.0, 10.0, std::nullopt, {}};
    vc.linked_clip = ac.id;
    ac.linked_clip = vc.id;
    proj.find_track(vt)->clips.push_back(vc);
    proj.find_track(at)->clips.push_back(ac);

    splice::core::CommandStack stack;
    assert(stack.execute(std::make_unique<splice::core::SplitClipCommand>(vc.id, 4.0, true), proj));
    assert(proj.find_track(vt)->clips.size() == 2);
    assert(proj.find_track(at)->clips.size() == 2);
    assert(approx(proj.find_track(vt)->clips[0].out_point, 4.0));
    assert(approx(proj.find_track(vt)->clips[1].timeline_start, 4.0));
    assert(approx(proj.find_track(vt)->clips[1].in_point, 4.0));
    // Right halves must be linked together
    assert(proj.find_track(vt)->clips[1].linked_clip == proj.find_track(at)->clips[1].id);

    // Undo restores single linked pair atomically
    assert(stack.undo(proj));
    assert(proj.find_track(vt)->clips.size() == 1);
    assert(proj.find_track(at)->clips.size() == 1);
    assert(approx(proj.find_track(vt)->clips[0].out_point, 10.0));

    // Redo reapplies
    assert(stack.redo(proj));
    assert(proj.find_track(vt)->clips.size() == 2);
    assert(proj.find_track(at)->clips.size() == 2);

    std::println("  [PASS] test_split_and_link");
}

void test_delete_and_ripple_delete() {
    splice::core::Project proj;
    auto m = proj.add_media({0, "clip.mp4", "/clip.mp4", 20.0, 1920, 1200, 60.0, true, true, {}});
    auto vt = proj.add_track("V1", splice::core::TrackType::Video);
    auto at = proj.add_track("A1", splice::core::TrackType::Audio);

    splice::core::Clip v1{proj.next_id(), m, vt, "V1", 0.0, 0.0, 5.0, std::nullopt, {}};
    splice::core::Clip v2{proj.next_id(), m, vt, "V2", 5.0, 5.0, 10.0, std::nullopt, {}};
    splice::core::Clip a2{proj.next_id(), m, at, "A2", 5.0, 5.0, 10.0, std::nullopt, {}};
    proj.find_track(vt)->clips = {v1, v2};
    proj.find_track(at)->clips = {a2};

    splice::core::CommandStack stack;

    // Delete leaves gap
    assert(stack.execute(std::make_unique<splice::core::DeleteClipCommand>(v1.id, false), proj));
    assert(proj.find_track(vt)->clips.size() == 1);
    assert(approx(proj.find_track(vt)->clips[0].timeline_start, 5.0));
    assert(stack.undo(proj));
    assert(proj.find_track(vt)->clips.size() == 2);

    // Ripple delete (CurrentTrack only) shifts V2 left, leaves A2 alone
    assert(stack.execute(std::make_unique<splice::core::RippleDeleteCommand>(
                             v1.id, splice::core::RippleScope::CurrentTrack, false),
                         proj));
    assert(approx(proj.find_track(vt)->clips[0].timeline_start, 0.0));
    assert(approx(proj.find_track(at)->clips[0].timeline_start, 5.0));
    assert(stack.undo(proj));

    // Ripple delete (AllSyncedTracks) shifts BOTH V2 and A2 left atomically
    assert(stack.execute(std::make_unique<splice::core::RippleDeleteCommand>(
                             v1.id, splice::core::RippleScope::AllSyncedTracks, false),
                         proj));
    assert(approx(proj.find_track(vt)->clips[0].timeline_start, 0.0));
    assert(approx(proj.find_track(at)->clips[0].timeline_start, 0.0));
    assert(stack.undo(proj));
    assert(approx(proj.find_track(vt)->clips[1].timeline_start, 5.0));
    assert(approx(proj.find_track(at)->clips[0].timeline_start, 5.0));

    std::println("  [PASS] test_delete_and_ripple_delete");
}

void test_insert_overwrite_move_attach_keyframes() {
    splice::core::Project proj;
    auto m = proj.add_media({0, "clip.mp4", "/clip.mp4", 20.0, 1920, 1200, 60.0, true, true, {}});
    auto vt = proj.add_track("V1", splice::core::TrackType::Video);
    auto at = proj.add_track("A1", splice::core::TrackType::Audio);

    splice::core::Clip base{proj.next_id(), m, vt, "Base", 0.0, 0.0, 10.0, std::nullopt, {}};
    splice::core::Clip audio{proj.next_id(), m, at, "Aud", 0.0, 0.0, 10.0, std::nullopt, {}};
    proj.find_track(vt)->clips = {base};
    proj.find_track(at)->clips = {audio};

    splice::core::CommandStack stack;

    // Overwrite middle [3, 6]
    splice::core::Clip ov{0, m, vt, "OV", 3.0, 0.0, 3.0, std::nullopt, {}};
    assert(stack.execute(std::make_unique<splice::core::InsertClipCommand>(
                             vt, ov, splice::core::EditInsertMode::Overwrite),
                         proj));
    assert(proj.find_track(vt)->clips.size() == 3);
    assert(approx(proj.find_track(vt)->clips[0].duration(), 3.0));
    assert(approx(proj.find_track(vt)->clips[1].timeline_start, 3.0));
    assert(approx(proj.find_track(vt)->clips[2].timeline_start, 6.0));
    assert(stack.undo(proj));
    assert(proj.find_track(vt)->clips.size() == 1);

    // Insert at 0 pushes existing clip right
    splice::core::Clip ins{0, m, vt, "Ins", 0.0, 0.0, 2.0, std::nullopt, {}};
    assert(stack.execute(std::make_unique<splice::core::InsertClipCommand>(
                             vt, ins, splice::core::EditInsertMode::Insert),
                         proj));
    assert(proj.find_track(vt)->clips.size() == 2);
    assert(approx(proj.find_track(vt)->clips[1].timeline_start, 2.0));

    // Move
    assert(stack.execute(std::make_unique<splice::core::MoveClipCommand>(base.id, 4.0), proj));
    assert(approx(proj.find_clip(base.id).clip->timeline_start, 4.0));
    assert(stack.undo(proj));
    assert(approx(proj.find_clip(base.id).clip->timeline_start, 2.0));

    // Attach / Detach link
    assert(stack.execute(splice::core::AttachDetachLinkCommand::attach(base.id, audio.id), proj));
    assert(proj.find_clip(base.id).clip->linked_clip == audio.id);
    assert(proj.find_clip(audio.id).clip->linked_clip == base.id);
    assert(stack.execute(splice::core::AttachDetachLinkCommand::detach(base.id), proj));
    assert(!proj.find_clip(base.id).clip->linked_clip.has_value());
    assert(!proj.find_clip(audio.id).clip->linked_clip.has_value());
    assert(stack.undo(proj));
    assert(proj.find_clip(base.id).clip->linked_clip == audio.id);

    // Set / Remove keyframe
    splice::core::Keyframe<float> kf{1.0, 0.5f, splice::core::InterpMode::Linear};
    assert(stack.execute(std::make_unique<splice::core::SetKeyframeCommand>(base.id, "opacity", kf), proj));
    assert(approx(proj.find_clip(base.id).clip->effects.opacity.evaluate(1.0), 0.5));
    assert(stack.execute(std::make_unique<splice::core::RemoveKeyframeCommand>(base.id, "opacity", 1.0), proj));
    assert(proj.find_clip(base.id).clip->effects.opacity.empty());
    assert(stack.undo(proj));
    assert(proj.find_clip(base.id).clip->effects.opacity.size() == 1);

    std::println("  [PASS] test_insert_overwrite_move_attach_keyframes");
}

void test_stage9_playhead_commands() {
    splice::core::Project proj;
    auto m = proj.add_media({0, "clip.mp4", "/clip.mp4", 20.0, 1920, 1200, 60.0, true, true, {}});
    auto vt = proj.add_track("V1", splice::core::TrackType::Video);
    auto at = proj.add_track("A1", splice::core::TrackType::Audio);

    splice::core::Clip v1{proj.next_id(), m, vt, "V1", 0.0, 0.0, 10.0, std::nullopt, {}};
    splice::core::Clip a1{proj.next_id(), m, at, "A1", 0.0, 0.0, 10.0, std::nullopt, {}};
    v1.linked_clip = a1.id;
    a1.linked_clip = v1.id;
    proj.find_track(vt)->clips = {v1};
    proj.find_track(at)->clips = {a1};

    splice::core::CommandStack stack;

    // Q: Ripple trim left at t=3.0 removes [0, 3] and shifts clip to t=0
    assert(stack.execute(std::make_unique<splice::core::RippleTrimCommand>(
                             3.0, splice::core::RippleTrimCommand::Side::Left,
                             splice::core::RippleScope::AllSyncedTracks, v1.id),
                         proj));
    assert(approx(proj.find_track(vt)->clips[0].timeline_start, 0.0));
    assert(approx(proj.find_track(vt)->clips[0].in_point, 3.0));
    assert(approx(proj.find_track(vt)->clips[0].duration(), 7.0));
    assert(approx(proj.find_track(at)->clips[0].timeline_start, 0.0));
    assert(stack.undo(proj));
    assert(approx(proj.find_track(vt)->clips[0].duration(), 10.0));

    // E: Ripple trim right at t=6.0 removes [6, 10]
    assert(stack.execute(std::make_unique<splice::core::RippleTrimCommand>(
                             6.0, splice::core::RippleTrimCommand::Side::Right,
                             splice::core::RippleScope::AllSyncedTracks, v1.id),
                         proj));
    assert(approx(proj.find_track(vt)->clips[0].duration(), 6.0));
    assert(stack.undo(proj));

    // S: Split under playhead (both V1 and A1)
    assert(stack.execute(std::make_unique<splice::core::SplitUnderPlayheadCommand>(4.0), proj));
    assert(proj.find_track(vt)->clips.size() == 2);
    assert(proj.find_track(at)->clips.size() == 2);
    assert(stack.undo(proj));

    // Backspace/Delete under playhead
    assert(stack.execute(std::make_unique<splice::core::DeleteUnderPlayheadCommand>(
                             2.0, false, splice::core::RippleScope::AllSyncedTracks),
                         proj));
    assert(proj.find_track(vt)->clips.empty());
    assert(proj.find_track(at)->clips.empty());
    assert(stack.undo(proj));
    assert(proj.find_track(vt)->clips.size() == 1);

    std::println("  [PASS] test_stage9_playhead_commands");
}

void test_project_save_load_roundtrip() {
    splice::core::Project proj;
    proj.name = "My Edit | Test";
    proj.fps = 60.0;
    proj.width = 1920;
    proj.height = 1080;

    auto m = proj.add_media({0, "clip.mp4", "/path/to/clip.mp4", 12.5, 1920, 1080, 60.0, true, true, {}});
    auto vt = proj.add_track("V1", splice::core::TrackType::Video);
    auto at = proj.add_track("A1", splice::core::TrackType::Audio);

    splice::core::Clip vc{proj.next_id(), m, vt, "Intro", 1.5, 0.5, 6.5, std::nullopt, {}};
    splice::core::Clip ac{proj.next_id(), m, at, "Intro Audio", 1.5, 0.5, 6.5, std::nullopt, {}};
    vc.linked_clip = ac.id;
    ac.linked_clip = vc.id;
    vc.effects.opacity.set_keyframe({0.0, 0.0f, splice::core::InterpMode::CubicBezier, 0.42f, 0.0f, 0.58f, 1.0f});
    vc.effects.opacity.set_keyframe({2.0, 1.0f, splice::core::InterpMode::Linear});
    proj.find_track(vt)->clips = {vc};
    proj.find_track(at)->clips = {ac};

    const std::string path = "/tmp/splice_roundtrip_test.splice";
    assert(splice::core::save_project(proj, path));

    splice::core::Project loaded;
    assert(splice::core::load_project(path, loaded));
    assert(loaded.name == "My Edit | Test");
    assert(loaded.width == 1920 && loaded.height == 1080);
    assert(loaded.media_bin.size() == 1);
    assert(loaded.tracks.size() == 2);
    assert(loaded.tracks[0].clips.size() == 1);
    assert(loaded.tracks[0].clips[0].linked_clip == ac.id);
    assert(approx(loaded.tracks[0].clips[0].timeline_start, 1.5));
    assert(loaded.tracks[0].clips[0].effects.opacity.size() == 2);
    assert(loaded.tracks[0].clips[0].effects.opacity.keyframes()[0].interp == splice::core::InterpMode::CubicBezier);
    assert(approx(loaded.tracks[0].clips[0].effects.opacity.keyframes()[0].out_tx, 0.42));

    std::remove(path.c_str());
    std::println("  [PASS] test_project_save_load_roundtrip");
}

} // namespace

int main() {
    std::println("Running Splice Stage 7 core timeline tests...");
    test_keyframe_interpolation();
    test_split_and_link();
    test_delete_and_ripple_delete();
    test_insert_overwrite_move_attach_keyframes();
    test_stage9_playhead_commands();
    test_project_save_load_roundtrip();
    std::println("All Stage 7+9+IO tests passed!");
    return 0;
}
