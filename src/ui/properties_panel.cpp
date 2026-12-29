#include "ui/properties_panel.hpp"
#include "ui/precision_widgets.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>

#include <imgui.h>

namespace splice::ui {

namespace {

void keyframe_controls(const char* id,
                       core::Project& project,
                       core::CommandStack& commands,
                       core::Clip& clip,
                       TimelineViewState& tl_state,
                       const char* param_name,
                       const char* linked_param_name,
                       double local_time,
                       float current_val,
                       const SvgIconSet* icons) {
    auto* kt = clip.effects.param_by_name(param_name);
    if (!kt) return;

    const bool has_key_here = (kt->find_keyframe(local_time, 0.02) != nullptr);
    const bool has_any_keys = !kt->empty();

    double prev_t = -1.0;
    double next_t = -1.0;
    for (const auto& kf : kt->keyframes()) {
        if (kf.time < local_time - 0.02) {
            prev_t = kf.time;
        } else if (kf.time > local_time + 0.02 && next_t < 0.0) {
            next_t = kf.time;
        }
    }

    ImGui::PushID(id);

    // Previous keyframe button (<)
    ImGui::PushStyleColor(ImGuiCol_Text,
                          prev_t >= 0.0 ? ImVec4(0.90f, 0.93f, 0.96f, 1.0f)
                                        : ImVec4(0.40f, 0.45f, 0.52f, 0.6f));
    if (ImGui::SmallButton("<") && prev_t >= 0.0) {
        tl_state.playhead = clip.timeline_start + prev_t;
        tl_state.playhead_scrubbed = true;
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(prev_t >= 0.0 ? "Jump to previous keyframe" : "No previous keyframe");
    }

    ImGui::SameLine(0.0f, 2.0f);

    // Add / remove keyframe diamond button (SVG)
    const ImTextureID tex = icons ? icons->get(has_key_here ? "keyframe_on" : "keyframe_off")
                                  : ImTextureID_Invalid;
    bool clicked = false;
    if (tex != ImTextureID_Invalid) {
        const ImVec4 tint = has_key_here
                                ? ImVec4(0.95f, 0.65f, 0.24f, 1.0f)
                                : (has_any_keys ? ImVec4(0.24f, 0.76f, 0.82f, 1.0f)
                                                : ImVec4(0.62f, 0.68f, 0.76f, 0.90f));
        clicked = SvgIconSet::icon_button("##kf", tex, ImVec2(14.0f, 14.0f), tint,
                                          ImVec4(0.20f, 0.25f, 0.32f, 0.75f),
                                          has_key_here ? "Remove keyframe at playhead"
                                                       : "Add keyframe at playhead");
    } else {
        clicked = ImGui::SmallButton(has_key_here ? "◆" : "◇");
    }

    if (clicked) {
        if (has_key_here) {
            commands.execute(
                std::make_unique<core::RemoveKeyframeCommand>(clip.id, param_name, local_time),
                project);
            if (linked_param_name) {
                commands.execute(
                    std::make_unique<core::RemoveKeyframeCommand>(clip.id, linked_param_name, local_time),
                    project);
            }
        } else {
            core::Keyframe<float> kf{};
            kf.time = local_time;
            kf.value = current_val;
            kf.interp = core::InterpMode::CubicBezier;
            commands.execute(
                std::make_unique<core::SetKeyframeCommand>(clip.id, param_name, kf),
                project);
            if (linked_param_name) {
                commands.execute(
                    std::make_unique<core::SetKeyframeCommand>(clip.id, linked_param_name, kf),
                    project);
            }
        }
    }

    ImGui::SameLine(0.0f, 2.0f);

    // Next keyframe button (>)
    ImGui::PushStyleColor(ImGuiCol_Text,
                          next_t >= 0.0 ? ImVec4(0.90f, 0.93f, 0.96f, 1.0f)
                                        : ImVec4(0.40f, 0.45f, 0.52f, 0.6f));
    if (ImGui::SmallButton(">") && next_t >= 0.0) {
        tl_state.playhead = clip.timeline_start + next_t;
        tl_state.playhead_scrubbed = true;
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(next_t >= 0.0 ? "Jump to next keyframe" : "No next keyframe");
    }

    ImGui::PopID();
}

void sync_keyframe_if_animated(core::Project& project,
                               core::CommandStack& commands,
                               core::Clip& clip,
                               const char* param_name,
                               double local_time,
                               float new_val) {
    auto* kt = clip.effects.param_by_name(param_name);
    if (!kt || kt->empty()) return;
    core::Keyframe<float> kf{};
    kf.time = local_time;
    kf.value = new_val;
    kf.interp = core::InterpMode::CubicBezier;
    commands.execute(
        std::make_unique<core::SetKeyframeCommand>(clip.id, param_name, kf),
        project);
}

bool keyable_slider(const char* label,
                    const char* param_name,
                    float* value,
                    float v_min,
                    float v_max,
                    const char* fmt,
                    core::Project& project,
                    core::CommandStack& commands,
                    core::Clip& clip,
                    TimelineViewState& tl_state,
                    double local_time,
                    const SvgIconSet* icons,
                    const char* linked_param_name = nullptr) {
    const float content_max_x = ImGui::GetWindowContentRegionMax().x;
    const float kf_group_w = 68.0f;
    const float label_col_w = 88.0f;
    const float slider_w = std::max(72.0f, ImGui::GetContentRegionAvail().x - label_col_w - kf_group_w - 8.0f);

    static std::vector<core::Track> drag_before_tracks;
    ImGui::SetNextItemWidth(slider_w);
    const auto sres = precision_slider_float(label, value, v_min, v_max, fmt);
    if (sres.drag_started) {
        drag_before_tracks = project.tracks;
    }
    if (sres.changed) {
        sync_keyframe_if_animated(project, commands, clip, param_name, local_time, *value);
        if (linked_param_name) {
            auto* primary = clip.effects.param_by_name(param_name);
            if (primary && !primary->empty()) {
                core::Keyframe<float> kf{};
                kf.time = local_time;
                kf.value = *value;
                kf.interp = core::InterpMode::CubicBezier;
                commands.execute(
                    std::make_unique<core::SetKeyframeCommand>(clip.id, linked_param_name, kf),
                    project);
            }
        }
    }
    if (sres.drag_ended && !drag_before_tracks.empty()) {
        commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>(
                std::string("Edit ") + param_name, drag_before_tracks, project.tracks),
            project);
        drag_before_tracks.clear();
    }
    ImGui::SameLine();
    ImGui::SetCursorPosX(content_max_x - kf_group_w);
    keyframe_controls(param_name, project, commands, clip, tl_state,
                      param_name, linked_param_name, local_time, *value, icons);
    return sres.changed;
}

} // namespace

PropertiesPanelResult draw_properties_panel(core::Project& project,
                                            core::CommandStack& commands,
                                            TimelineViewState& tl_state,
                                            gfx::TransformColorParams& tc,
                                            float& rotation_deg,
                                            gfx::CompositeParams& cp,
                                            const SvgIconSet* icons,
                                            bool* p_open) {
    PropertiesPanelResult res{};
    if (p_open && !*p_open) {
        return res;
    }
    if (!ImGui::Begin("Properties", p_open)) {
        ImGui::End();
        return res;
    }

    if (!tl_state.selected_clip.has_value()) {
        ImGui::TextDisabled("Select any clip on the Timeline to inspect its properties.");
        ImGui::End();
        return res;
    }

    auto loc = project.find_clip(*tl_state.selected_clip);
    if (!loc.clip || !loc.track) {
        ImGui::TextDisabled("Selected clip is no longer on the timeline.");
        ImGui::End();
        return res;
    }

    core::Clip& clip = *loc.clip;
    core::Track& track = *loc.track;
    const double clip_dur = std::max(0.001, clip.duration());
    const double local_time = std::clamp(tl_state.playhead - clip.timeline_start, 0.0, clip_dur);

    static bool link_zoom = true; // default: linked so scaling doesn't stretch!

    // Header badge + clip metadata
    const bool is_video = (track.type == core::TrackType::Video);
    ImGui::TextColored(is_video ? ImVec4(0.24f, 0.76f, 0.82f, 1.0f)
                                : ImVec4(0.89f, 0.60f, 0.23f, 1.0f),
                       is_video ? "VIDEO CLIP" : "AUDIO CLIP");
    ImGui::SameLine();
    ImGui::TextDisabled("(%s)", track.name.c_str());
    ImGui::TextWrapped("%s", clip.label.c_str());
    ImGui::TextDisabled("Start %.2fs  •  Dur %.2fs  •  In %.2fs / Out %.2fs",
                        clip.timeline_start, clip.duration(), clip.in_point, clip.out_point);

    if (is_video) {
        ImGui::SeparatorText("Transform");

        // Linked Zoom (X & Y locked by default) with SVG link/unlink icon
        const ImTextureID link_tex = icons ? icons->get(link_zoom ? "link" : "unlink")
                                           : ImTextureID_Invalid;
        if (link_tex != ImTextureID_Invalid) {
            if (SvgIconSet::icon_button("##zoom_link", link_tex, ImVec2(16.0f, 16.0f),
                                        link_zoom ? ImVec4(0.24f, 0.76f, 0.82f, 1.0f)
                                                  : ImVec4(0.60f, 0.66f, 0.74f, 1.0f),
                                        ImVec4(0.20f, 0.25f, 0.32f, 0.75f),
                                        "Toggle Zoom X/Y Link")) {
                link_zoom = !link_zoom;
            }
            ImGui::SameLine();
            ImGui::TextDisabled(link_zoom ? "Zoom Linked" : "Zoom Unlinked");
        } else if (ImGui::SmallButton(link_zoom ? "Zoom Linked [ON]" : "Zoom Linked [OFF]")) {
            link_zoom = !link_zoom;
        }

        if (link_zoom) {
            float uniform = tc.scale_x;
            if (keyable_slider("Zoom", "scale_x", &uniform, 0.10f, 4.00f, "%.2fx",
                               project, commands, clip, tl_state, local_time, icons, "scale_y")) {
                tc.scale_x = uniform;
                tc.scale_y = uniform;
                res.params_changed = true;
            }
        } else {
            res.params_changed |= keyable_slider("Zoom X", "scale_x", &tc.scale_x, 0.10f, 4.00f, "%.2fx",
                                                 project, commands, clip, tl_state, local_time, icons);
            res.params_changed |= keyable_slider("Zoom Y", "scale_y", &tc.scale_y, 0.10f, 4.00f, "%.2fx",
                                                 project, commands, clip, tl_state, local_time, icons);
        }

        res.params_changed |= keyable_slider("Position X", "pos_x", &tc.pos_x, -1920.0f, 1920.0f, "%.0f px",
                                             project, commands, clip, tl_state, local_time, icons);
        res.params_changed |= keyable_slider("Position Y", "pos_y", &tc.pos_y, -1200.0f, 1200.0f, "%.0f px",
                                             project, commands, clip, tl_state, local_time, icons);
        res.params_changed |= keyable_slider("Rotation", "rotation_deg", &rotation_deg, -180.0f, 180.0f, "%.1f deg",
                                             project, commands, clip, tl_state, local_time, icons);

        if (ImGui::SmallButton("Reset Transform")) {
            tc.pos_x = 0.0f;
            tc.pos_y = 0.0f;
            tc.scale_x = 1.0f;
            tc.scale_y = 1.0f;
            rotation_deg = 0.0f;
            res.params_changed = true;
        }

        ImGui::SeparatorText("Color");
        res.params_changed |= keyable_slider("Brightness", "brightness", &tc.brightness, -0.5f, 0.5f, "%.2f",
                                             project, commands, clip, tl_state, local_time, icons);
        res.params_changed |= keyable_slider("Contrast", "contrast", &tc.contrast, 0.0f, 2.5f, "%.2f",
                                             project, commands, clip, tl_state, local_time, icons);
        res.params_changed |= keyable_slider("Saturation", "saturation", &tc.saturation, 0.0f, 2.5f, "%.2f",
                                             project, commands, clip, tl_state, local_time, icons);
        if (ImGui::SmallButton("Reset Color")) {
            tc.brightness = 0.0f;
            tc.contrast = 1.0f;
            tc.saturation = 1.0f;
            res.params_changed = true;
        }

        ImGui::SeparatorText("Composite");
        res.params_changed |= keyable_slider("Opacity", "opacity", &cp.opacity, 0.0f, 1.0f, "%.2f",
                                             project, commands, clip, tl_state, local_time, icons);
        const char* modes[] = {"Normal", "Add", "Multiply", "Screen"};
        int mode_idx = static_cast<int>(cp.blend_mode);
        if (ImGui::Combo("Blend Mode", &mode_idx, modes, 4)) {
            cp.blend_mode = static_cast<uint32_t>(mode_idx);
            res.params_changed = true;
        }

        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        if (ImGui::Button("Edit Keyframes in Graph", ImVec2(-1.0f, 0.0f))) {
            res.open_graph_requested = true;
        }
    } else {
        // Audio-clip specific Inspector (all changes undoable via ProjectSnapshotCommand)
        ImGui::SeparatorText("Audio");
        const float db = (track.volume > 1e-4f) ? 20.0f * std::log10(track.volume) : -96.0f;
        char vol_fmt[32]{};
        std::snprintf(vol_fmt, sizeof(vol_fmt), "%.2fx (%.1f dB)", track.volume, db);
        static std::vector<core::Track> audio_vol_before;
        const auto vres = precision_slider_float("Track Volume", &track.volume, 0.0f, 2.0f, vol_fmt);
        if (vres.drag_started) audio_vol_before = project.tracks;
        if (vres.drag_ended && !audio_vol_before.empty()) {
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>(
                    "Track Volume", audio_vol_before, project.tracks),
                project);
            audio_vol_before.clear();
        }
        bool mute_copy = track.muted;
        if (ImGui::Checkbox("Mute Track", &mute_copy)) {
            auto before = project.tracks;
            track.muted = mute_copy;
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Toggle Mute", before, project.tracks),
                project);
        }
        bool sync_copy = track.sync_locked;
        if (ImGui::Checkbox("Sync-Lock Track", &sync_copy)) {
            auto before = project.tracks;
            track.sync_locked = sync_copy;
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Toggle Sync-Lock", before, project.tracks),
                project);
        }
        ImGui::TextDisabled("Source Audio Stream: #%d", clip.audio_stream_index);
        if (ImGui::SmallButton("Reset Volume (0 dB)")) {
            auto before = project.tracks;
            track.volume = 1.0f;
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Reset Volume", before, project.tracks),
                project);
        }
    }

    // Shared Fade In / Fade Out sliders (for BOTH Video and Audio clips — DaVinci style)
    ImGui::SeparatorText("Fade");
    static std::vector<core::Track> fade_before_tracks;
    const float max_fade = static_cast<float>(std::max(0.05, clip.duration()));
    float fi = static_cast<float>(std::clamp(clip.fade_in, 0.0, clip.duration()));
    const auto fi_res = precision_slider_float("Fade In", &fi, 0.0f, max_fade, "%.2f s");
    if (fi_res.drag_started) fade_before_tracks = project.tracks;
    if (fi_res.changed) {
        clip.fade_in = std::clamp(static_cast<double>(fi), 0.0, clip.duration());
        res.params_changed = true;
    }
    if (fi_res.drag_ended && !fade_before_tracks.empty()) {
        commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>(
                "Edit Fade In", fade_before_tracks, project.tracks),
            project);
        fade_before_tracks.clear();
    }

    float fo = static_cast<float>(std::clamp(clip.fade_out, 0.0, clip.duration()));
    const auto fo_res = precision_slider_float("Fade Out", &fo, 0.0f, max_fade, "%.2f s");
    if (fo_res.drag_started) fade_before_tracks = project.tracks;
    if (fo_res.changed) {
        clip.fade_out = std::clamp(static_cast<double>(fo), 0.0, clip.duration());
        res.params_changed = true;
    }
    if (fo_res.drag_ended && !fade_before_tracks.empty()) {
        commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>(
                "Edit Fade Out", fade_before_tracks, project.tracks),
            project);
        fade_before_tracks.clear();
    }

    if (ImGui::SmallButton("Reset Fades")) {
        auto before = project.tracks;
        clip.fade_in = 0.0;
        clip.fade_out = 0.0;
        commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>("Reset Fades", before, project.tracks),
            project);
        res.params_changed = true;
    }

    ImGui::End();
    return res;
}

} // namespace splice::ui
