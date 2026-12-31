#include "core/timeline.hpp"

#include <algorithm>

namespace splice::core {

EvaluatedClipEffects ClipEffects::evaluate(double clip_local_time) const noexcept {
    return EvaluatedClipEffects{
        .pos_x = pos_x.evaluate(clip_local_time),
        .pos_y = pos_y.evaluate(clip_local_time),
        .scale_x = scale_x.evaluate(clip_local_time),
        .scale_y = scale_y.evaluate(clip_local_time),
        .rotation_deg = rotation_deg.evaluate(clip_local_time),
        .brightness = brightness.evaluate(clip_local_time),
        .contrast = contrast.evaluate(clip_local_time),
        .saturation = saturation.evaluate(clip_local_time),
        .opacity = opacity.evaluate(clip_local_time),
        .blur_strength = blur_strength.evaluate(clip_local_time),
        .vignette_strength = vignette_strength.evaluate(clip_local_time),
        .vignette_radius = vignette_radius.evaluate(clip_local_time),
        .crop_left = crop_left.evaluate(clip_local_time),
        .crop_right = crop_right.evaluate(clip_local_time),
        .crop_top = crop_top.evaluate(clip_local_time),
        .crop_bottom = crop_bottom.evaluate(clip_local_time),
        .crop_feather = crop_feather.evaluate(clip_local_time),
        .speed = speed.evaluate(clip_local_time),
        .chroma_similarity = chroma_similarity.evaluate(clip_local_time),
        .chroma_smoothness = chroma_smoothness.evaluate(clip_local_time),
        .chroma_spill = chroma_spill.evaluate(clip_local_time),
    };
}

void ClipEffects::split_at(double clip_local_time, ClipEffects& out_right) {
    auto split_track = [&](KeyframeTrack<float>& left, KeyframeTrack<float>& right) {
        if (left.empty()) {
            right = left;
            return;
        }
        const float split_val = left.evaluate(clip_local_time);

        std::vector<Keyframe<float>> left_kfs;
        std::vector<Keyframe<float>> right_kfs;
        for (const auto& kf : left.keyframes()) {
            if (kf.time < clip_local_time - 1e-6) {
                left_kfs.push_back(kf);
            } else if (std::abs(kf.time - clip_local_time) <= 1e-6) {
                left_kfs.push_back(kf);
                Keyframe<float> rkf = kf;
                rkf.time = 0.0;
                right_kfs.push_back(rkf);
            } else {
                Keyframe<float> rkf = kf;
                rkf.time = kf.time - clip_local_time;
                right_kfs.push_back(rkf);
            }
        }

        const bool had_after = !right_kfs.empty();
        const bool left_has_at_split =
            (!left_kfs.empty() && std::abs(left_kfs.back().time - clip_local_time) <= 1e-6);
        if (had_after && !left_has_at_split) {
            Keyframe<float> end_kf{};
            end_kf.time = clip_local_time;
            end_kf.value = split_val;
            left_kfs.push_back(end_kf);
        }
        left.keyframes() = std::move(left_kfs);

        if (right_kfs.empty()) {
            // Split after all keyframes: right clip holds the final value with zero keyframes.
            right.keyframes().clear();
            right.set_default(split_val);
        } else {
            const bool right_has_at_zero = (std::abs(right_kfs.front().time) <= 1e-6);
            if (!right_has_at_zero) {
                Keyframe<float> start_kf{};
                start_kf.time = 0.0;
                start_kf.value = split_val;
                right_kfs.insert(right_kfs.begin(), start_kf);
            }
            right.set_default(split_val);
            right.keyframes() = std::move(right_kfs);
        }
    };

    split_track(pos_x, out_right.pos_x);
    split_track(pos_y, out_right.pos_y);
    split_track(scale_x, out_right.scale_x);
    split_track(scale_y, out_right.scale_y);
    split_track(rotation_deg, out_right.rotation_deg);
    split_track(brightness, out_right.brightness);
    split_track(contrast, out_right.contrast);
    split_track(saturation, out_right.saturation);
    split_track(opacity, out_right.opacity);
    split_track(blur_strength, out_right.blur_strength);
    split_track(vignette_strength, out_right.vignette_strength);
    split_track(vignette_radius, out_right.vignette_radius);
    split_track(crop_left, out_right.crop_left);
    split_track(crop_right, out_right.crop_right);
    split_track(crop_top, out_right.crop_top);
    split_track(crop_bottom, out_right.crop_bottom);
    split_track(crop_feather, out_right.crop_feather);
    split_track(speed, out_right.speed);
    split_track(chroma_similarity, out_right.chroma_similarity);
    split_track(chroma_smoothness, out_right.chroma_smoothness);
    split_track(chroma_spill, out_right.chroma_spill);
}

KeyframeTrack<float>* ClipEffects::param_by_name(std::string_view name) noexcept {
    if (name == "pos_x") return &pos_x;
    if (name == "pos_y") return &pos_y;
    if (name == "scale_x") return &scale_x;
    if (name == "scale_y") return &scale_y;
    if (name == "rotation_deg") return &rotation_deg;
    if (name == "brightness") return &brightness;
    if (name == "contrast") return &contrast;
    if (name == "saturation") return &saturation;
    if (name == "opacity") return &opacity;
    if (name == "blur_strength") return &blur_strength;
    if (name == "vignette_strength") return &vignette_strength;
    if (name == "vignette_radius") return &vignette_radius;
    if (name == "crop_left") return &crop_left;
    if (name == "crop_right") return &crop_right;
    if (name == "crop_top") return &crop_top;
    if (name == "crop_bottom") return &crop_bottom;
    if (name == "crop_feather") return &crop_feather;
    if (name == "speed") return &speed;
    if (name == "chroma_similarity") return &chroma_similarity;
    if (name == "chroma_smoothness") return &chroma_smoothness;
    if (name == "chroma_spill") return &chroma_spill;
    return nullptr;
}

const KeyframeTrack<float>* ClipEffects::param_by_name(std::string_view name) const noexcept {
    if (name == "pos_x") return &pos_x;
    if (name == "pos_y") return &pos_y;
    if (name == "scale_x") return &scale_x;
    if (name == "scale_y") return &scale_y;
    if (name == "rotation_deg") return &rotation_deg;
    if (name == "brightness") return &brightness;
    if (name == "contrast") return &contrast;
    if (name == "saturation") return &saturation;
    if (name == "opacity") return &opacity;
    if (name == "blur_strength") return &blur_strength;
    if (name == "vignette_strength") return &vignette_strength;
    if (name == "vignette_radius") return &vignette_radius;
    if (name == "crop_left") return &crop_left;
    if (name == "crop_right") return &crop_right;
    if (name == "crop_top") return &crop_top;
    if (name == "crop_bottom") return &crop_bottom;
    if (name == "crop_feather") return &crop_feather;
    if (name == "speed") return &speed;
    if (name == "chroma_similarity") return &chroma_similarity;
    if (name == "chroma_smoothness") return &chroma_smoothness;
    if (name == "chroma_spill") return &chroma_spill;
    return nullptr;
}

void Track::sort_clips() {
    std::sort(clips.begin(), clips.end(),
              [](const Clip& a, const Clip& b) { return a.timeline_start < b.timeline_start; });
}

MediaId Project::add_media(MediaItem item) {
    if (item.id == 0) {
        item.id = next_id();
    }
    const MediaId id = item.id;
    media_bin.push_back(std::move(item));
    return id;
}

FolderId Project::add_folder(std::string name, FolderId parent_id, uint32_t color_rgba) {
    MediaFolder f{};
    f.id = next_id();
    f.name = std::move(name);
    f.parent_id = parent_id;
    f.color_rgba = color_rgba;
    media_folders.push_back(std::move(f));
    return media_folders.back().id;
}

MediaFolder* Project::find_folder(FolderId id) noexcept {
    for (auto& f : media_folders) {
        if (f.id == id) return &f;
    }
    return nullptr;
}

const MediaFolder* Project::find_folder(FolderId id) const noexcept {
    for (const auto& f : media_folders) {
        if (f.id == id) return &f;
    }
    return nullptr;
}

void Project::ensure_main_timeline() {
    if (main_timeline_id != 0 && find_sequence(main_timeline_id) != nullptr) {
        if (active_timeline_id == 0 || find_sequence(active_timeline_id) == nullptr) {
            active_timeline_id = main_timeline_id;
        }
        return;
    }
    TimelineSequence main_seq{};
    main_seq.id = (main_timeline_id != 0) ? main_timeline_id : next_id();
    main_seq.name = "Timeline";
    main_seq.folder_id = 0;
    main_seq.tracks = tracks;
    main_seq.markers = markers;
    main_timeline_id = main_seq.id;
    active_timeline_id = main_seq.id;
    sequences.insert(sequences.begin(), std::move(main_seq));
}

void Project::sync_active_to_sequence() {
    ensure_main_timeline();
    if (auto* seq = find_sequence(active_timeline_id)) {
        seq->tracks = tracks;
        seq->markers = markers;
    }
}

bool Project::switch_active_timeline(TimelineId id) {
    ensure_main_timeline();
    if (id == active_timeline_id) return true;
    auto* dst = find_sequence(id);
    if (!dst) return false;
    // Save current active timeline first
    if (auto* cur = find_sequence(active_timeline_id)) {
        cur->tracks = tracks;
        cur->markers = markers;
    }
    // Load target timeline into active tracks/markers
    tracks = dst->tracks;
    markers = dst->markers;
    active_timeline_id = id;
    return true;
}

TimelineId Project::add_sequence(std::string name, FolderId folder_id) {
    ensure_main_timeline();
    TimelineSequence seq{};
    seq.id = next_id();
    seq.name = std::move(name);
    seq.folder_id = folder_id;
    sequences.push_back(std::move(seq));
    return sequences.back().id;
}

TimelineSequence* Project::find_sequence(TimelineId id) noexcept {
    for (auto& s : sequences) {
        if (s.id == id) return &s;
    }
    return nullptr;
}

const TimelineSequence* Project::find_sequence(TimelineId id) const noexcept {
    for (const auto& s : sequences) {
        if (s.id == id) return &s;
    }
    return nullptr;
}

double Project::sequence_duration(TimelineId id) const noexcept {
    if (id == active_timeline_id) {
        return duration();
    }
    if (const auto* s = find_sequence(id)) {
        return s->duration();
    }
    return 0.0;
}

bool Project::sequence_references(TimelineId root_id, TimelineId target_id) const noexcept {
    if (root_id == 0 || target_id == 0) return false;
    if (root_id == target_id) return true;
    std::vector<TimelineId> stack = {root_id};
    std::vector<TimelineId> visited;
    while (!stack.empty()) {
        const TimelineId cur = stack.back();
        stack.pop_back();
        if (std::find(visited.begin(), visited.end(), cur) != visited.end()) continue;
        visited.push_back(cur);
        const auto& trs = (cur == active_timeline_id)
                              ? tracks
                              : (find_sequence(cur) ? find_sequence(cur)->tracks : tracks);
        if (cur != active_timeline_id && !find_sequence(cur)) continue;
        for (const auto& tr : trs) {
            for (const auto& c : tr.clips) {
                if (c.is_compound()) {
                    if (*c.compound_timeline_id == target_id) return true;
                    stack.push_back(*c.compound_timeline_id);
                }
            }
        }
    }
    return false;
}

TrackId Project::add_track(std::string name, TrackType type) {
    Track t{};
    t.id = next_id();
    t.name = std::move(name);
    t.type = type;
    const TrackId id = t.id;
    if (type == TrackType::Video) {
        // Video tracks grow upwards: highest number at the top, V1 above audio.
        tracks.insert(tracks.begin(), std::move(t));
    } else {
        // Audio tracks grow downwards: A1 below video, highest number at the bottom.
        tracks.push_back(std::move(t));
    }
    renumber_default_tracks();
    return id;
}

void Project::renumber_default_tracks() {
    auto is_default_name = [](std::string_view name, char prefix, std::string_view suffix) -> bool {
        if (name.size() < 2 + suffix.size()) return false;
        if (name.front() != prefix) return false;
        if (name.substr(name.size() - suffix.size()) != suffix) return false;
        const std::string_view digits = name.substr(1, name.size() - 1 - suffix.size());
        if (digits.empty()) return false;
        for (char ch : digits) {
            if (ch < '0' || ch > '9') return false;
        }
        return true;
    };

    // Video tracks: bottom-to-top (V1 right above audio, V2 above V1, ...)
    int v_num = 1;
    for (auto it = tracks.rbegin(); it != tracks.rend(); ++it) {
        if (it->type != TrackType::Video) continue;
        if (is_default_name(it->name, 'V', "  Video") ||
            is_default_name(it->name, 'V', " Video")) {
            it->name = "V" + std::to_string(v_num) + "  Video";
        }
        ++v_num;
    }

    // Audio tracks: top-to-bottom (A1 right below video, A2 below A1, ...)
    int a_num = 1;
    for (auto& t : tracks) {
        if (t.type != TrackType::Audio) continue;
        if (is_default_name(t.name, 'A', "  Audio") ||
            is_default_name(t.name, 'A', " Audio")) {
            t.name = "A" + std::to_string(a_num) + "  Audio";
        }
        ++a_num;
    }
}

const MediaItem* Project::find_media(MediaId id) const noexcept {
    for (const auto& m : media_bin) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

Track* Project::find_track(TrackId id) noexcept {
    for (auto& t : tracks) {
        if (t.id == id) return &t;
    }
    return nullptr;
}

const Track* Project::find_track(TrackId id) const noexcept {
    for (const auto& t : tracks) {
        if (t.id == id) return &t;
    }
    return nullptr;
}

ClipLocation Project::find_clip(ClipId id) noexcept {
    for (size_t ti = 0; ti < tracks.size(); ++ti) {
        auto& clips = tracks[ti].clips;
        for (size_t ci = 0; ci < clips.size(); ++ci) {
            if (clips[ci].id == id) {
                return ClipLocation{&tracks[ti], &clips[ci], ti, ci};
            }
        }
    }
    return {};
}

double Project::duration() const noexcept {
    double max_end = 0.0;
    for (const auto& t : tracks) {
        for (const auto& c : t.clips) {
            max_end = std::max(max_end, c.timeline_end());
        }
    }
    return max_end;
}

} // namespace splice::core
