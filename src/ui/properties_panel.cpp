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

    const auto* existing_kf = kt->find_keyframe(local_time, 0.02);
    const bool has_key_here = (existing_kf != nullptr);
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
            const double exact_t = existing_kf ? existing_kf->time : local_time;
            commands.execute(
                std::make_unique<core::RemoveKeyframeCommand>(clip.id, param_name, exact_t),
                project);
            if (linked_param_name) {
                double linked_exact_t = exact_t;
                if (const auto* lkt = clip.effects.param_by_name(linked_param_name)) {
                    if (const auto* lkf = lkt->find_keyframe(local_time, 0.02)) {
                        linked_exact_t = lkf->time;
                    }
                }
                commands.execute(
                    std::make_unique<core::RemoveKeyframeCommand>(clip.id, linked_param_name, linked_exact_t),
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
    if (!kt) return;
    if (kt->empty()) {
        // Always persist non-keyframed slider edits into the clip itself so
        // Titles, Lower Thirds, Solid Colors, stacked Video tracks, Preview,
        // and Export ALL respect every Transform/Color/Opacity property!
        kt->set_default(new_val);
        return;
    }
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
            if (auto* linked_kt = clip.effects.param_by_name(linked_param_name)) {
                if (linked_kt->empty()) {
                    linked_kt->set_default(*value);
                } else {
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
                                            bool* p_open,
                                            const gfx::FontRegistry* fonts) {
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

    // Always drive Inspector sliders directly from the SELECTED clip's own evaluated
    // properties (never from the preview renderer's shared globals `tc`/`rotation_deg`/`cp`).
    // This completely prevents values from reverting or fighting when the playhead sits at
    // a split point or over a different clip than the one selected.
    (void)tc;
    (void)rotation_deg;
    (void)cp;
    auto ev = clip.effects.evaluate(local_time);
    float ui_pos_x = ev.pos_x;
    float ui_pos_y = ev.pos_y;
    float ui_scale_x = ev.scale_x;
    float ui_scale_y = ev.scale_y;
    float ui_rot_deg = ev.rotation_deg;
    float ui_brightness = ev.brightness;
    float ui_contrast = ev.contrast;
    float ui_saturation = ev.saturation;
    float ui_opacity = ev.opacity;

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
    if (ImGui::Checkbox("Enabled (D)", &clip.enabled)) {
        auto before = project.tracks;
        const bool new_en = clip.enabled;
        clip.enabled = !new_en;
        before = project.tracks;
        clip.enabled = new_en;
        commands.execute(
            std::make_unique<core::ProjectSnapshotCommand>(
                new_en ? "Enable Clip" : "Disable Clip", before, project.tracks),
            project);
        res.params_changed = true;
    }
    if (is_video) {
        if (clip.kind != core::ClipKind::Media && clip.kind != core::ClipKind::AdjustmentLayer) {
            ImGui::SeparatorText(clip.kind == core::ClipKind::SolidColor ? "Solid Color" : "Text / Title");
            if (clip.kind != core::ClipKind::SolidColor) {
                char text_buf[256]{};
                std::snprintf(text_buf, sizeof(text_buf), "%s", clip.text_props.text.c_str());
                if (ImGui::InputText("Text", text_buf, sizeof(text_buf))) {
                    clip.text_props.text = text_buf;
                    res.params_changed = true;
                }
                if (clip.kind == core::ClipKind::LowerThird) {
                    char sub_buf[256]{};
                    std::snprintf(sub_buf, sizeof(sub_buf), "%s", clip.text_props.subtitle.c_str());
                    if (ImGui::InputText("Subtitle", sub_buf, sizeof(sub_buf))) {
                        clip.text_props.subtitle = sub_buf;
                        res.params_changed = true;
                    }
                }
                if (fonts && !fonts->fonts().empty()) {
                    const auto& flist = fonts->fonts();
                    if (ImGui::BeginCombo("Font", clip.text_props.font_name.c_str())) {
                        for (const auto& f : flist) {
                            const bool sel = (f.display_name == clip.text_props.font_name);
                            if (ImGui::Selectable(f.display_name.c_str(), sel)) {
                                clip.text_props.font_name = f.display_name;
                                res.params_changed = true;
                            }
                            if (sel) ImGui::SetItemDefaultFocus();
                        }
                        ImGui::EndCombo();
                    }
                }
                const auto fsr = precision_slider_float("Font Size", &clip.text_props.font_size,
                                                        16.0f, 240.0f, "%.0f px");
                res.params_changed |= fsr.changed;
                res.params_changed |= ImGui::ColorEdit4("Text Color", clip.text_props.color);
                res.params_changed |= ImGui::Checkbox("Background Box", &clip.text_props.bg_enabled);
                if (clip.text_props.bg_enabled) {
                    res.params_changed |= ImGui::ColorEdit4("Box Color", clip.text_props.bg_color);
                }
                if (clip.kind == core::ClipKind::LowerThird) {
                    res.params_changed |= ImGui::ColorEdit4("Accent Bar", clip.text_props.accent_color);
                }
            } else {
                res.params_changed |= ImGui::ColorEdit4("Color", clip.text_props.bg_color);
            }
        }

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
            float uniform = ui_scale_x;
            if (keyable_slider("Zoom", "scale_x", &uniform, 0.10f, 4.00f, "%.2fx",
                               project, commands, clip, tl_state, local_time, icons, "scale_y")) {
                ui_scale_x = uniform;
                ui_scale_y = uniform;
                res.params_changed = true;
            }
        } else {
            res.params_changed |= keyable_slider("Zoom X", "scale_x", &ui_scale_x, 0.10f, 4.00f, "%.2fx",
                                                 project, commands, clip, tl_state, local_time, icons);
            res.params_changed |= keyable_slider("Zoom Y", "scale_y", &ui_scale_y, 0.10f, 4.00f, "%.2fx",
                                                 project, commands, clip, tl_state, local_time, icons);
        }

        res.params_changed |= keyable_slider("Position X", "pos_x", &ui_pos_x, -1920.0f, 1920.0f, "%.0f px",
                                             project, commands, clip, tl_state, local_time, icons);
        res.params_changed |= keyable_slider("Position Y", "pos_y", &ui_pos_y, -1200.0f, 1200.0f, "%.0f px",
                                             project, commands, clip, tl_state, local_time, icons);
        res.params_changed |= keyable_slider("Rotation", "rotation_deg", &ui_rot_deg, -180.0f, 180.0f, "%.1f deg",
                                             project, commands, clip, tl_state, local_time, icons);

        if (ImGui::SmallButton("Reset Transform")) {
            auto before = project.tracks;
            ui_pos_x = 0.0f;
            ui_pos_y = 0.0f;
            ui_scale_x = 1.0f;
            ui_scale_y = 1.0f;
            ui_rot_deg = 0.0f;
            clip.effects.pos_x.set_default(0.0f);
            clip.effects.pos_y.set_default(0.0f);
            clip.effects.scale_x.set_default(1.0f);
            clip.effects.scale_y.set_default(1.0f);
            clip.effects.rotation_deg.set_default(0.0f);
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Reset Transform", before, project.tracks),
                project);
            res.params_changed = true;
        }

        ImGui::SeparatorText("Color");
        res.params_changed |= keyable_slider("Brightness", "brightness", &ui_brightness, -0.5f, 0.5f, "%.2f",
                                             project, commands, clip, tl_state, local_time, icons);
        res.params_changed |= keyable_slider("Contrast", "contrast", &ui_contrast, 0.0f, 2.5f, "%.2f",
                                             project, commands, clip, tl_state, local_time, icons);
        res.params_changed |= keyable_slider("Saturation", "saturation", &ui_saturation, 0.0f, 2.5f, "%.2f",
                                             project, commands, clip, tl_state, local_time, icons);
        if (ImGui::SmallButton("Reset Color")) {
            auto before = project.tracks;
            ui_brightness = 0.0f;
            ui_contrast = 1.0f;
            ui_saturation = 1.0f;
            clip.effects.brightness.set_default(0.0f);
            clip.effects.contrast.set_default(1.0f);
            clip.effects.saturation.set_default(1.0f);
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Reset Color", before, project.tracks),
                project);
            res.params_changed = true;
        }

        ImGui::SeparatorText("Composite");
        res.params_changed |= keyable_slider("Opacity", "opacity", &ui_opacity, 0.0f, 1.0f, "%.2f",
                                             project, commands, clip, tl_state, local_time, icons);
        const char* modes[] = {"Normal", "Add", "Multiply", "Screen"};
        int mode_idx = static_cast<int>(track.blend_mode);
        if (ImGui::Combo("Blend Mode", &mode_idx, modes, 4)) {
            auto before = project.tracks;
            track.blend_mode = static_cast<core::BlendMode>(mode_idx);
            cp.blend_mode = static_cast<uint32_t>(mode_idx);
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Blend Mode", before, project.tracks),
                project);
            res.params_changed = true;
        }

        ImGui::SeparatorText("Transitions & Video FX");
        const char* tr_names[] = {"None", "Cross Dissolve", "Dip to Black", "Dip to White"};
        int ti_idx = static_cast<int>(clip.transition_in);
        if (ImGui::Combo("Transition In", &ti_idx, tr_names, 4)) {
            auto before = project.tracks;
            clip.transition_in = static_cast<core::TransitionKind>(ti_idx);
            commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Transition In", before, project.tracks), project);
            res.params_changed = true;
        }
        if (clip.transition_in != core::TransitionKind::None) {
            float tid = static_cast<float>(clip.transition_in_dur);
            if (precision_slider_float("In Duration", &tid, 0.05f, 5.0f, "%.2f s").changed) {
                clip.transition_in_dur = tid;
                res.params_changed = true;
            }
        }
        int to_idx = static_cast<int>(clip.transition_out);
        if (ImGui::Combo("Transition Out", &to_idx, tr_names, 4)) {
            auto before = project.tracks;
            clip.transition_out = static_cast<core::TransitionKind>(to_idx);
            commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Transition Out", before, project.tracks), project);
            res.params_changed = true;
        }
        if (clip.transition_out != core::TransitionKind::None) {
            float tod = static_cast<float>(clip.transition_out_dur);
            if (precision_slider_float("Out Duration", &tod, 0.05f, 5.0f, "%.2f s").changed) {
                clip.transition_out_dur = tod;
                res.params_changed = true;
            }
        }
        float ui_blur = clip.effects.blur_strength.empty() ? clip.blur_strength : ev.blur_strength;
        float ui_vig = clip.effects.vignette_strength.empty() ? clip.vignette_strength : ev.vignette_strength;
        float ui_vig_rad = clip.effects.vignette_radius.empty() ? clip.vignette_radius : ev.vignette_radius;
        if (keyable_slider("Blur", "blur_strength", &ui_blur, 0.0f, 1.0f, "%.2f",
                           project, commands, clip, tl_state, local_time, icons)) {
            clip.blur_strength = ui_blur;
            res.params_changed = true;
        }
        if (keyable_slider("Vignette", "vignette_strength", &ui_vig, 0.0f, 1.0f, "%.2f",
                           project, commands, clip, tl_state, local_time, icons)) {
            clip.vignette_strength = ui_vig;
            res.params_changed = true;
        }
        if (ui_vig > 0.0f || !clip.effects.vignette_radius.empty()) {
            if (keyable_slider("Vignette Rad", "vignette_radius", &ui_vig_rad, 0.2f, 1.0f, "%.2f",
                               project, commands, clip, tl_state, local_time, icons)) {
                clip.vignette_radius = ui_vig_rad;
                res.params_changed = true;
            }
        }

        ImGui::SeparatorText("Crop");
        float ui_cl = clip.effects.crop_left.empty() ? clip.crop_left : ev.crop_left;
        float ui_cr = clip.effects.crop_right.empty() ? clip.crop_right : ev.crop_right;
        float ui_ct = clip.effects.crop_top.empty() ? clip.crop_top : ev.crop_top;
        float ui_cb = clip.effects.crop_bottom.empty() ? clip.crop_bottom : ev.crop_bottom;
        float ui_cf = clip.effects.crop_feather.empty() ? clip.crop_feather : ev.crop_feather;
        if (keyable_slider("Crop Left", "crop_left", &ui_cl, 0.0f, 0.49f, "%.2f",
                           project, commands, clip, tl_state, local_time, icons)) {
            clip.crop_left = ui_cl; res.params_changed = true;
        }
        if (keyable_slider("Crop Right", "crop_right", &ui_cr, 0.0f, 0.49f, "%.2f",
                           project, commands, clip, tl_state, local_time, icons)) {
            clip.crop_right = ui_cr; res.params_changed = true;
        }
        if (keyable_slider("Crop Top", "crop_top", &ui_ct, 0.0f, 0.49f, "%.2f",
                           project, commands, clip, tl_state, local_time, icons)) {
            clip.crop_top = ui_ct; res.params_changed = true;
        }
        if (keyable_slider("Crop Bottom", "crop_bottom", &ui_cb, 0.0f, 0.49f, "%.2f",
                           project, commands, clip, tl_state, local_time, icons)) {
            clip.crop_bottom = ui_cb; res.params_changed = true;
        }
        if (keyable_slider("Crop Feather", "crop_feather", &ui_cf, 0.0f, 0.20f, "%.3f",
                           project, commands, clip, tl_state, local_time, icons)) {
            clip.crop_feather = ui_cf; res.params_changed = true;
        }
        if (ImGui::SmallButton("Reset Crop")) {
            auto before = project.tracks;
            clip.crop_left = clip.crop_right = clip.crop_top = clip.crop_bottom = clip.crop_feather = 0.0f;
            clip.effects.crop_left.set_default(0.0f);
            clip.effects.crop_right.set_default(0.0f);
            clip.effects.crop_top.set_default(0.0f);
            clip.effects.crop_bottom.set_default(0.0f);
            clip.effects.crop_feather.set_default(0.0f);
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Reset Crop", before, project.tracks),
                project);
            res.params_changed = true;
        }

        ImGui::SeparatorText("Chroma Key (Green Screen)");
        {
            bool ck_on = clip.chroma_enabled;
            if (ImGui::Checkbox("Enable Chroma Key", &ck_on)) {
                auto before = project.tracks;
                clip.chroma_enabled = ck_on;
                commands.execute(
                    std::make_unique<core::ProjectSnapshotCommand>("Toggle Chroma Key", before, project.tracks),
                    project);
                res.params_changed = true;
            }
            hover_tooltip("Remove green screen or any custom color from this image or video");

            if (clip.chroma_enabled) {
                auto apply_key_color = [&](const char* label, float r, float g, float b) {
                    auto before = project.tracks;
                    clip.chroma_color[0] = r;
                    clip.chroma_color[1] = g;
                    clip.chroma_color[2] = b;
                    commands.execute(
                        std::make_unique<core::ProjectSnapshotCommand>(label, before, project.tracks),
                        project);
                    res.params_changed = true;
                };
                if (ImGui::SmallButton("Green")) apply_key_color("Chroma Key Green", 0.0f, 1.0f, 0.0f);
                hover_tooltip("Preset pure green screen (#00FF00)");
                ImGui::SameLine();
                if (ImGui::SmallButton("Blue")) apply_key_color("Chroma Key Blue", 0.0f, 0.0f, 1.0f);
                hover_tooltip("Preset pure blue screen (#0000FF)");
                ImGui::SameLine();
                if (ImGui::SmallButton("Magenta")) apply_key_color("Chroma Key Magenta", 1.0f, 0.0f, 1.0f);
                hover_tooltip("Preset magenta screen (#FF00FF)");
                ImGui::SameLine();
                if (ImGui::SmallButton("Cyan")) apply_key_color("Chroma Key Cyan", 0.0f, 1.0f, 1.0f);
                hover_tooltip("Preset cyan screen (#00FFFF)");

                static std::vector<core::Track> ck_color_before;
                static bool ck_color_dragging = false;
                if (ImGui::ColorEdit3("Key Color", clip.chroma_color)) {
                    res.params_changed = true;
                }
                if (ImGui::IsItemActivated()) {
                    ck_color_before = project.tracks;
                    ck_color_dragging = true;
                }
                if (ck_color_dragging && ImGui::IsItemDeactivatedAfterEdit()) {
                    commands.execute(
                        std::make_unique<core::ProjectSnapshotCommand>("Chroma Key Color", ck_color_before, project.tracks),
                        project);
                    ck_color_dragging = false;
                    res.params_changed = true;
                }
                hover_tooltip("Pick the exact background color to make transparent");

                float ui_sim = clip.effects.chroma_similarity.empty() ? clip.chroma_similarity : ev.chroma_similarity;
                float ui_sm = clip.effects.chroma_smoothness.empty() ? clip.chroma_smoothness : ev.chroma_smoothness;
                float ui_sp = clip.effects.chroma_spill.empty() ? clip.chroma_spill : ev.chroma_spill;
                if (keyable_slider("Similarity", "chroma_similarity", &ui_sim, 0.0f, 1.0f, "%.2f",
                                   project, commands, clip, tl_state, local_time, icons)) {
                    clip.chroma_similarity = ui_sim; res.params_changed = true;
                }
                if (keyable_slider("Smoothness", "chroma_smoothness", &ui_sm, 0.0f, 0.5f, "%.2f",
                                   project, commands, clip, tl_state, local_time, icons)) {
                    clip.chroma_smoothness = ui_sm; res.params_changed = true;
                }
                if (keyable_slider("Spill", "chroma_spill", &ui_sp, 0.0f, 1.0f, "%.2f",
                                   project, commands, clip, tl_state, local_time, icons)) {
                    clip.chroma_spill = ui_sp; res.params_changed = true;
                }
            }
        }

        ImGui::SeparatorText("Speed & Retiming");
        const bool is_frozen = (std::abs(clip.speed) <= 1e-4f);
        auto apply_speed_to_group = [&](float new_sp, bool clear_rev = false) {
            auto before = project.tracks;
            // Rescale clip (and any transitively linked siblings) so timeline length matches speed!
            std::vector<core::ClipId> frontier = {clip.id};
            std::vector<core::ClipId> group = {clip.id};
            auto in_group = [&](core::ClipId id) {
                for (auto g : group) if (g == id) return true;
                return false;
            };
            while (!frontier.empty()) {
                const core::ClipId cur = frontier.back();
                frontier.pop_back();
                for (const auto& tr : project.tracks) {
                    for (const auto& gc : tr.clips) {
                        if (gc.id == cur && gc.linked_clip.has_value() && !in_group(*gc.linked_clip)) {
                            group.push_back(*gc.linked_clip);
                            frontier.push_back(*gc.linked_clip);
                        } else if (gc.linked_clip.has_value() && *gc.linked_clip == cur && !in_group(gc.id)) {
                            group.push_back(gc.id);
                            frontier.push_back(gc.id);
                        }
                    }
                }
            }
            for (const auto gid : group) {
                if (auto gl = project.find_clip(gid); gl.clip) {
                    gl.clip->set_speed_and_rescale(new_sp);
                    if (gl.clip->effects.speed.empty()) {
                        gl.clip->effects.speed.set_default(new_sp);
                    }
                    if (clear_rev) gl.clip->reversed = false;
                }
            }
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Change Clip Speed", before, project.tracks),
                project);
            res.params_changed = true;
        };

        float sp_edit = clip.effects.speed.empty() ? clip.speed : ev.speed;
        if (keyable_slider("Speed", "speed", &sp_edit, -100.0f, 500.0f,
                           is_frozen ? "Freeze (0x)" : "%.2fx",
                           project, commands, clip, tl_state, local_time, icons)) {
            if (clip.effects.speed.empty()) {
                apply_speed_to_group(sp_edit);
            } else {
                clip.speed = sp_edit;
                res.params_changed = true;
            }
        }
        if (ImGui::SmallButton("-1x")) apply_speed_to_group(-1.0f, true);
        ImGui::SameLine();
        if (ImGui::SmallButton("0x")) apply_speed_to_group(0.0f);
        ImGui::SameLine();
        if (ImGui::SmallButton("0.5x")) apply_speed_to_group(0.5f);
        ImGui::SameLine();
        if (ImGui::SmallButton("1x")) apply_speed_to_group(1.0f, true);
        ImGui::SameLine();
        if (ImGui::SmallButton("2x")) apply_speed_to_group(2.0f);
        ImGui::SameLine();
        if (ImGui::SmallButton("4x")) apply_speed_to_group(4.0f);
        if (ImGui::Checkbox("Reverse", &clip.reversed)) {
            const bool new_rev = clip.reversed;
            clip.reversed = !new_rev;
            auto before = project.tracks;
            clip.reversed = new_rev;
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Toggle Reverse", before, project.tracks),
                project);
            res.params_changed = true;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton(is_frozen ? "Unfreeze" : "Freeze Frame")) {
            apply_speed_to_group(is_frozen ? 1.0f : 0.0f);
        }

        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        if (ImGui::Button("Edit Keyframes in Graph", ImVec2(-1.0f, 0.0f))) {
            res.open_graph_requested = true;
        }
    } else {
        // Audio-clip specific Inspector (all changes undoable via ProjectSnapshotCommand)
        ImGui::SeparatorText("Audio");
        const float cdb = (clip.volume > 1e-4f) ? 20.0f * std::log10(clip.volume) : -96.0f;
        char cvol_fmt[32]{};
        std::snprintf(cvol_fmt, sizeof(cvol_fmt), "%.2fx (%.1f dB)", clip.volume, cdb);
        static std::vector<core::Track> clip_vol_before;
        const auto cvres = precision_slider_float("Clip Volume", &clip.volume, 0.0f, 2.0f, cvol_fmt);
        if (cvres.drag_started) clip_vol_before = project.tracks;
        if (cvres.drag_ended && !clip_vol_before.empty()) {
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>(
                    "Clip Volume", clip_vol_before, project.tracks),
                project);
            clip_vol_before.clear();
        }
        hover_tooltip("Volume multiplier for THIS clip only (does not affect other clips on the track)");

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
