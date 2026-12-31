#include "core/project_io.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace splice::core {

namespace {

std::string escape_field(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '|') out += "\\p";
        else if (c == '\n') out += "\\n";
        else out += c;
    }
    return out;
}

std::string unescape_field(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char n = s[i + 1];
            if (n == 'p') out += '|';
            else if (n == 'n') out += '\n';
            else out += n;
            ++i;
        } else {
            out += s[i];
        }
    }
    return out;
}

std::vector<std::string> split_fields(const std::string& line) {
    std::vector<std::string> fields;
    std::string cur;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '|') {
            fields.push_back(std::move(cur));
            cur.clear();
        } else if (line[i] == '\\' && i + 1 < line.size()) {
            cur += line[i];
            cur += line[i + 1];
            ++i;
        } else {
            cur += line[i];
        }
    }
    fields.push_back(std::move(cur));
    return fields;
}

void write_keyframe_track(std::ostream& out, const char* param_name,
                          const KeyframeTrack<float>& track,
                          float neutral_default) {
    const bool has_non_default = (std::abs(track.default_value() - neutral_default) > 1e-6f);
    if (track.empty() && !has_non_default) {
        return;
    }
    out << "KFTRACK|" << param_name << '|' << track.default_value() << '\n';
    for (const auto& kf : track.keyframes()) {
        out << "KF|" << param_name << '|'
            << kf.time << '|'
            << kf.value << '|'
            << static_cast<int>(kf.interp) << '|'
            << kf.out_tx << '|'
            << kf.out_ty << '|'
            << kf.in_tx << '|'
            << kf.in_ty << '\n';
    }
}

void save_recent_list(const std::vector<RecentProjectEntry>& list, const std::string& config_path) {
    std::ofstream out(config_path);
    if (!out.is_open()) return;
    out << "# Splice recent projects\n";
    for (const auto& e : list) {
        out << escape_field(e.name) << '|' << escape_field(e.path) << '\n';
    }
}

} // namespace

bool save_project(const Project& project, const std::string& path, std::string* out_error) {
    std::ofstream out(path);
    if (!out.is_open()) {
        if (out_error) *out_error = "Failed to open project file for writing: " + path;
        return false;
    }

    out << "SPLICE_PROJECT|1\n";
    out << "META|" << escape_field(project.name) << '|'
        << project.fps << '|'
        << project.width << '|'
        << project.height << '|'
        << project.next_id_counter << '\n';

    out << "VIEW|"
        << project.saved_playhead << '|'
        << project.saved_zoom_pps << '|'
        << project.saved_scroll_x << '|'
        << project.saved_video_scroll_y << '|'
        << project.saved_audio_scroll_y << '|'
        << project.saved_video_pane_frac << '\n';

    for (const auto& mk : project.markers) {
        out << "MARKER|" << mk.id << '|'
            << mk.time << '|'
            << mk.color_rgba << '|'
            << escape_field(mk.label) << '\n';
    }

    for (const auto& fd : project.media_folders) {
        out << "FOLDER|" << fd.id << '|'
            << escape_field(fd.name) << '|'
            << fd.parent_id << '|'
            << fd.color_rgba << '\n';
    }

    for (const auto& m : project.media_bin) {
        out << "MEDIA|" << m.id << '|'
            << escape_field(m.name) << '|'
            << escape_field(m.path) << '|'
            << m.duration << '|'
            << m.width << '|'
            << m.height << '|'
            << m.fps << '|'
            << (m.has_video ? 1 : 0) << '|'
            << (m.has_audio ? 1 : 0) << '|'
            << m.audio_stream_count << '|'
            << m.folder_id << '\n';
    }

    auto write_track_list = [&](const std::vector<Track>& tracks) {
        for (const auto& t : tracks) {
            out << "TRACK|" << t.id << '|'
                << escape_field(t.name) << '|'
                << static_cast<int>(t.type) << '|'
                << (t.muted ? 1 : 0) << '|'
                << (t.locked ? 1 : 0) << '|'
                << (t.sync_locked ? 1 : 0) << '|'
                << static_cast<int>(t.blend_mode) << '|'
                << t.opacity << '|'
                << t.volume << '|'
                << (t.solo ? 1 : 0) << '\n';

            for (const auto& c : t.clips) {
                out << "CLIP|" << c.id << '|'
                    << c.media_id << '|'
                    << c.track_id << '|'
                    << escape_field(c.label) << '|'
                    << c.timeline_start << '|'
                    << c.in_point << '|'
                    << c.out_point << '|'
                    << (c.linked_clip.has_value() ? *c.linked_clip : 0) << '|'
                    << c.audio_stream_index << '|'
                    << c.fade_in << '|'
                    << c.fade_out << '\n';

                {
                    // Always persist full extended clip metadata so no property is ever lost.
                    const auto& tp = c.text_props;
                    out << "CLIPEXT|"
                        << static_cast<int>(c.kind) << '|'
                        << escape_field(tp.text) << '|'
                        << escape_field(tp.subtitle) << '|'
                        << escape_field(tp.font_name) << '|'
                        << tp.font_size << '|'
                        << tp.color[0] << '|' << tp.color[1] << '|' << tp.color[2] << '|' << tp.color[3] << '|'
                        << tp.bg_color[0] << '|' << tp.bg_color[1] << '|' << tp.bg_color[2] << '|' << tp.bg_color[3] << '|'
                        << tp.accent_color[0] << '|' << tp.accent_color[1] << '|' << tp.accent_color[2] << '|' << tp.accent_color[3] << '|'
                        << (tp.bg_enabled ? 1 : 0) << '|'
                        << static_cast<int>(c.transition_in) << '|' << c.transition_in_dur << '|'
                        << static_cast<int>(c.transition_out) << '|' << c.transition_out_dur << '|'
                        << c.blur_strength << '|' << c.vignette_strength << '|' << c.vignette_radius << '|'
                        << (c.enabled ? 1 : 0) << '|' << c.speed << '|' << (c.reversed ? 1 : 0) << '|'
                        << c.crop_left << '|' << c.crop_right << '|' << c.crop_top << '|'
                        << c.crop_bottom << '|' << c.crop_feather << '|'
                        << (c.chroma_enabled ? 1 : 0) << '|'
                        << c.chroma_color[0] << '|' << c.chroma_color[1] << '|' << c.chroma_color[2] << '|'
                        << c.chroma_similarity << '|' << c.chroma_smoothness << '|' << c.chroma_spill << '|'
                        << c.volume << '|'
                        << (c.compound_timeline_id.has_value() ? *c.compound_timeline_id : 0ULL) << '\n';
                }

                write_keyframe_track(out, "pos_x", c.effects.pos_x, 0.0f);
                write_keyframe_track(out, "pos_y", c.effects.pos_y, 0.0f);
                write_keyframe_track(out, "scale_x", c.effects.scale_x, 1.0f);
                write_keyframe_track(out, "scale_y", c.effects.scale_y, 1.0f);
                write_keyframe_track(out, "rotation_deg", c.effects.rotation_deg, 0.0f);
                write_keyframe_track(out, "brightness", c.effects.brightness, 0.0f);
                write_keyframe_track(out, "contrast", c.effects.contrast, 1.0f);
                write_keyframe_track(out, "saturation", c.effects.saturation, 1.0f);
                write_keyframe_track(out, "opacity", c.effects.opacity, 1.0f);
                write_keyframe_track(out, "blur_strength", c.effects.blur_strength, 0.0f);
                write_keyframe_track(out, "vignette_strength", c.effects.vignette_strength, 0.0f);
                write_keyframe_track(out, "vignette_radius", c.effects.vignette_radius, 0.68f);
                write_keyframe_track(out, "crop_left", c.effects.crop_left, 0.0f);
                write_keyframe_track(out, "crop_right", c.effects.crop_right, 0.0f);
                write_keyframe_track(out, "crop_top", c.effects.crop_top, 0.0f);
                write_keyframe_track(out, "crop_bottom", c.effects.crop_bottom, 0.0f);
                write_keyframe_track(out, "crop_feather", c.effects.crop_feather, 0.0f);
                write_keyframe_track(out, "speed", c.effects.speed, 1.0f);
                write_keyframe_track(out, "chroma_similarity", c.effects.chroma_similarity, 0.40f);
                write_keyframe_track(out, "chroma_smoothness", c.effects.chroma_smoothness, 0.10f);
                write_keyframe_track(out, "chroma_spill", c.effects.chroma_spill, 0.50f);
            }
        }
    };

    // Write active/main timeline tracks (backward compatible with existing .splice files)
    const TimelineSequence* main_seq = project.find_sequence(project.main_timeline_id);
    if (main_seq) {
        out << "MAINSEQ|" << main_seq->id << '|'
            << escape_field(main_seq->name) << '|'
            << main_seq->folder_id << '\n';
    }
    const std::vector<Track>& main_tracks =
        (project.active_timeline_id == project.main_timeline_id || !main_seq)
            ? project.tracks
            : main_seq->tracks;
    write_track_list(main_tracks);

    // Write all additional nested / compound timelines
    for (const auto& seq : project.sequences) {
        if (seq.id == project.main_timeline_id) continue;
        out << "SEQ|" << seq.id << '|'
            << escape_field(seq.name) << '|'
            << seq.folder_id << '\n';
        const std::vector<Track>& seq_tracks =
            (seq.id == project.active_timeline_id) ? project.tracks : seq.tracks;
        write_track_list(seq_tracks);
    }

    return true;
}

bool load_project(const std::string& path, Project& out_project, std::string* out_error) {
    std::ifstream in(path);
    if (!in.is_open()) {
        if (out_error) *out_error = "Failed to open project file: " + path;
        return false;
    }

    Project proj{};
    std::string line;
    std::vector<Track>* target_tracks = &proj.tracks;
    std::string loaded_main_name = "Timeline";
    FolderId loaded_main_folder = 0;
    bool header_ok = false;

    while (std::getline(in, line)) {
        if (line.empty()) continue;
        const auto f = split_fields(line);
        if (f.empty()) continue;

        if (f[0] == "SPLICE_PROJECT" && f.size() >= 2) {
            header_ok = true;
        } else if (f[0] == "META" && f.size() >= 6) {
            proj.name = unescape_field(f[1]);
            proj.fps = std::stod(f[2]);
            proj.width = std::stoi(f[3]);
            proj.height = std::stoi(f[4]);
            proj.next_id_counter = std::stoull(f[5]);
        } else if (f[0] == "VIEW" && f.size() >= 3) {
            proj.saved_playhead = std::max(0.0, std::stod(f[1]));
            proj.saved_zoom_pps = std::max(0.05f, std::stof(f[2]));
            if (f.size() >= 4) proj.saved_scroll_x = std::max(0.0f, std::stof(f[3]));
            if (f.size() >= 5) proj.saved_video_scroll_y = std::max(0.0f, std::stof(f[4]));
            if (f.size() >= 6) proj.saved_audio_scroll_y = std::max(0.0f, std::stof(f[5]));
            if (f.size() >= 7) proj.saved_video_pane_frac = std::clamp(std::stof(f[6]), 0.1f, 0.9f);
        } else if (f[0] == "MARKER" && f.size() >= 5) {
            TimelineMarker mk{};
            mk.id = std::stoull(f[1]);
            mk.time = std::max(0.0, std::stod(f[2]));
            mk.color_rgba = static_cast<uint32_t>(std::stoul(f[3]));
            mk.label = unescape_field(f[4]);
            proj.markers.push_back(std::move(mk));
        } else if (f[0] == "MEDIA" && f.size() >= 10) {
            MediaItem m{};
            m.id = std::stoull(f[1]);
            m.name = unescape_field(f[2]);
            m.path = unescape_field(f[3]);
            m.duration = std::stod(f[4]);
            m.width = std::stoi(f[5]);
            m.height = std::stoi(f[6]);
            m.fps = std::stod(f[7]);
            m.has_video = (f[8] != "0");
            m.has_audio = (f[9] != "0");
            if (f.size() >= 11) m.audio_stream_count = std::stoi(f[10]);
            if (f.size() >= 12) m.folder_id = std::stoull(f[11]);
            proj.media_bin.push_back(std::move(m));
        } else if (f[0] == "FOLDER" && f.size() >= 5) {
            MediaFolder fd{};
            fd.id = std::stoull(f[1]);
            fd.name = unescape_field(f[2]);
            fd.parent_id = std::stoull(f[3]);
            fd.color_rgba = static_cast<uint32_t>(std::stoul(f[4]));
            proj.media_folders.push_back(std::move(fd));
        } else if (f[0] == "MAINSEQ" && f.size() >= 4) {
            proj.main_timeline_id = std::stoull(f[1]);
            loaded_main_name = unescape_field(f[2]);
            loaded_main_folder = std::stoull(f[3]);
            target_tracks = &proj.tracks;
        } else if (f[0] == "SEQ" && f.size() >= 4) {
            TimelineSequence seq{};
            seq.id = std::stoull(f[1]);
            seq.name = unescape_field(f[2]);
            seq.folder_id = std::stoull(f[3]);
            proj.sequences.push_back(std::move(seq));
            target_tracks = &proj.sequences.back().tracks;
        } else if (f[0] == "TRACK" && f.size() >= 9) {
            Track t{};
            t.id = std::stoull(f[1]);
            t.name = unescape_field(f[2]);
            t.type = static_cast<TrackType>(std::stoi(f[3]));
            t.muted = (f[4] != "0");
            t.locked = (f[5] != "0");
            t.sync_locked = (f[6] != "0");
            t.blend_mode = static_cast<BlendMode>(std::stoi(f[7]));
            t.opacity = std::stof(f[8]);
            if (f.size() >= 10) t.volume = std::stof(f[9]);
            if (f.size() >= 11) t.solo = (f[10] != "0");
            target_tracks->push_back(std::move(t));
        } else if (f[0] == "CLIP" && f.size() >= 9 && !target_tracks->empty()) {
            Clip c{};
            c.id = std::stoull(f[1]);
            c.media_id = std::stoull(f[2]);
            c.track_id = std::stoull(f[3]);
            c.label = unescape_field(f[4]);
            c.timeline_start = std::stod(f[5]);
            c.in_point = std::stod(f[6]);
            c.out_point = std::stod(f[7]);
            const ClipId link = std::stoull(f[8]);
            if (link != 0) c.linked_clip = link;
            if (f.size() >= 10) c.audio_stream_index = std::stoi(f[9]);
            if (f.size() >= 11) c.fade_in = std::stod(f[10]);
            if (f.size() >= 12) c.fade_out = std::stod(f[11]);
            target_tracks->back().clips.push_back(std::move(c));
        } else if (f[0] == "CLIPEXT" && f.size() >= 25 &&
                   !target_tracks->empty() && !target_tracks->back().clips.empty()) {
            auto& c = target_tracks->back().clips.back();
            c.kind = static_cast<ClipKind>(std::clamp(std::stoi(f[1]), 0, 5));
            c.text_props.text = unescape_field(f[2]);
            c.text_props.subtitle = unescape_field(f[3]);
            c.text_props.font_name = unescape_field(f[4]);
            c.text_props.font_size = std::stof(f[5]);
            for (int k = 0; k < 4; ++k) c.text_props.color[k] = std::stof(f[6 + k]);
            for (int k = 0; k < 4; ++k) c.text_props.bg_color[k] = std::stof(f[10 + k]);
            for (int k = 0; k < 4; ++k) c.text_props.accent_color[k] = std::stof(f[14 + k]);
            c.text_props.bg_enabled = (f[18] != "0");
            c.transition_in = static_cast<TransitionKind>(std::clamp(std::stoi(f[19]), 0, 3));
            c.transition_in_dur = std::max(0.0, std::stod(f[20]));
            c.transition_out = static_cast<TransitionKind>(std::clamp(std::stoi(f[21]), 0, 3));
            c.transition_out_dur = std::max(0.0, std::stod(f[22]));
            c.blur_strength = std::clamp(std::stof(f[23]), 0.0f, 1.0f);
            c.vignette_strength = std::clamp(std::stof(f[24]), 0.0f, 1.0f);
            if (f.size() >= 26) c.vignette_radius = std::clamp(std::stof(f[25]), 0.1f, 1.2f);
            if (f.size() >= 29) {
                c.enabled = (f[26] != "0");
                c.speed = std::stof(f[27]); // unrestricted custom speed (negative = reverse)
                c.reversed = (f[28] != "0");
            }
            if (f.size() >= 34) {
                c.crop_left = std::clamp(std::stof(f[29]), 0.0f, 0.49f);
                c.crop_right = std::clamp(std::stof(f[30]), 0.0f, 0.49f);
                c.crop_top = std::clamp(std::stof(f[31]), 0.0f, 0.49f);
                c.crop_bottom = std::clamp(std::stof(f[32]), 0.0f, 0.49f);
                c.crop_feather = std::clamp(std::stof(f[33]), 0.0f, 0.25f);
            }
            if (f.size() >= 41) {
                c.chroma_enabled = (f[34] != "0");
                c.chroma_color[0] = std::clamp(std::stof(f[35]), 0.0f, 1.0f);
                c.chroma_color[1] = std::clamp(std::stof(f[36]), 0.0f, 1.0f);
                c.chroma_color[2] = std::clamp(std::stof(f[37]), 0.0f, 1.0f);
                c.chroma_similarity = std::clamp(std::stof(f[38]), 0.0f, 1.0f);
                c.chroma_smoothness = std::clamp(std::stof(f[39]), 0.0f, 0.5f);
                c.chroma_spill = std::clamp(std::stof(f[40]), 0.0f, 1.0f);
            }
            if (f.size() >= 42) {
                c.volume = std::max(0.0f, std::stof(f[41]));
            }
            if (f.size() >= 43) {
                const TimelineId ctid = std::stoull(f[42]);
                if (ctid != 0) c.compound_timeline_id = ctid;
            }
        } else if (f[0] == "KFTRACK" && f.size() >= 3 &&
                   !target_tracks->empty() && !target_tracks->back().clips.empty()) {
            auto& c = target_tracks->back().clips.back();
            if (auto* kt = c.effects.param_by_name(f[1])) {
                kt->set_default(std::stof(f[2]));
            }
        } else if (f[0] == "KF" && f.size() >= 9 &&
                   !target_tracks->empty() && !target_tracks->back().clips.empty()) {
            auto& c = target_tracks->back().clips.back();
            if (auto* kt = c.effects.param_by_name(f[1])) {
                Keyframe<float> kf{};
                kf.time = std::stod(f[2]);
                kf.value = std::stof(f[3]);
                kf.interp = static_cast<InterpMode>(std::stoi(f[4]));
                kf.out_tx = std::stof(f[5]);
                kf.out_ty = std::stof(f[6]);
                kf.in_tx = std::stof(f[7]);
                kf.in_ty = std::stof(f[8]);
                kt->set_keyframe(kf);
            }
        }
    }

    if (!header_ok) {
        if (out_error) *out_error = "Invalid .splice project file: " + path;
        return false;
    }

    proj.renumber_default_tracks();
    proj.ensure_main_timeline();
    if (auto* ms = proj.find_sequence(proj.main_timeline_id)) {
        ms->name = loaded_main_name;
        ms->folder_id = loaded_main_folder;
        ms->tracks = proj.tracks;
        ms->markers = proj.markers;
    }
    out_project = std::move(proj);
    return true;
}

std::vector<RecentProjectEntry> load_recent_projects(const std::string& config_path) {
    std::vector<RecentProjectEntry> list;
    std::ifstream in(config_path);
    if (!in.is_open()) {
        return list;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto f = split_fields(line);
        if (f.size() >= 2) {
            list.push_back({unescape_field(f[0]), unescape_field(f[1])});
        }
    }
    return list;
}

void add_recent_project(const std::string& name, const std::string& path,
                        const std::string& config_path) {
    auto list = load_recent_projects(config_path);
    std::erase_if(list, [&](const RecentProjectEntry& e) { return e.path == path; });
    list.insert(list.begin(), RecentProjectEntry{name, path});
    if (list.size() > 10) {
        list.resize(10);
    }
    save_recent_list(list, config_path);
}

void remove_recent_project(const std::string& path, const std::string& config_path) {
    auto list = load_recent_projects(config_path);
    std::erase_if(list, [&](const RecentProjectEntry& e) { return e.path == path; });
    save_recent_list(list, config_path);
}

} // namespace splice::core
