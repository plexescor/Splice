#include "ui/effects_panel.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>

#include <imgui.h>

namespace splice::ui {

namespace {

core::TrackId find_or_create_video_track_at(core::Project& project, double start, double dur) {
    const double end = start + dur;
    for (auto it = project.tracks.rbegin(); it != project.tracks.rend(); ++it) {
        if (it->type != core::TrackType::Video || it->locked) continue;
        bool overlap = false;
        for (const auto& c : it->clips) {
            if (c.timeline_start < end && c.timeline_end() > start) {
                overlap = true;
                break;
            }
        }
        if (!overlap) return it->id;
    }
    int count = 1;
    for (const auto& t : project.tracks) {
        if (t.type == core::TrackType::Video) ++count;
    }
    return project.add_track("V" + std::to_string(count) + "  Video", core::TrackType::Video);
}

void insert_generator_clip(core::Project& project, core::CommandStack& commands,
                           TimelineViewState& tl_state, core::ClipKind kind,
                           const char* label, double dur_sec = 4.0) {
    auto before = project.tracks;
    const double start = std::max(0.0, tl_state.playhead);
    const core::TrackId tid = find_or_create_video_track_at(project, start, dur_sec);

    core::Clip c{};
    c.id = project.next_id();
    c.track_id = tid;
    c.label = label;
    c.kind = kind;
    c.timeline_start = start;
    c.in_point = 0.0;
    c.out_point = dur_sec;

    if (kind == core::ClipKind::Title) {
        c.text_props.text = "Your Title";
        c.text_props.font_size = 84.0f;
        c.text_props.bg_enabled = false;
    } else if (kind == core::ClipKind::LowerThird) {
        c.text_props.text = "Name Here";
        c.text_props.subtitle = "Subtitle or Role";
        c.text_props.font_size = 54.0f;
        c.text_props.bg_enabled = true;
        c.text_props.bg_color[0] = 0.05f;
        c.text_props.bg_color[1] = 0.07f;
        c.text_props.bg_color[2] = 0.11f;
        c.text_props.bg_color[3] = 0.85f;
    } else if (kind == core::ClipKind::SolidColor) {
        c.text_props.bg_enabled = true;
        c.text_props.bg_color[0] = 0.0f;
        c.text_props.bg_color[1] = 0.0f;
        c.text_props.bg_color[2] = 0.0f;
        c.text_props.bg_color[3] = 1.0f;
    }

    tl_state.selected_clip = c.id;
    tl_state.second_selected_clip.reset();
    if (auto* tr = project.find_track(tid)) {
        tr->clips.push_back(std::move(c));
        tr->sort_clips();
    }
    commands.execute(
        std::make_unique<core::ProjectSnapshotCommand>(std::string("Add ") + label, before, project.tracks),
        project);
}

} // namespace

bool draw_effects_panel(core::Project& project,
                        core::CommandStack& commands,
                        TimelineViewState& tl_state,
                        bool* p_open) {
    bool changed = false;
    if (p_open && !*p_open) return false;
    if (!ImGui::Begin("Effects", p_open)) {
        ImGui::End();
        return false;
    }

    if (ImGui::BeginTabBar("##effects_tabs")) {
        // -------------------------------------------------------------------
        // Tab 1: Titles & Generators
        // -------------------------------------------------------------------
        if (ImGui::BeginTabItem("Titles")) {
            ImGui::TextDisabled("Click to add at playhead (auto-creates a Video track if needed):");
            ImGui::Dummy(ImVec2(0.0f, 4.0f));

            auto gen_card = [&](const char* title, const char* desc, core::ClipKind kind, const ImVec4& col) {
                ImGui::PushID(title);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(col.x * 0.25f, col.y * 0.25f, col.z * 0.25f, 0.95f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(col.x * 0.42f, col.y * 0.42f, col.z * 0.42f, 1.0f));
                if (ImGui::Button(title, ImVec2(-1.0f, 34.0f))) {
                    insert_generator_clip(project, commands, tl_state, kind, title, 4.0);
                    changed = true;
                }
                if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
                    EffectDragPayload pl{};
                    pl.type = EffectDragType::Generator;
                    pl.sub_id = static_cast<uint8_t>(kind);
                    std::snprintf(pl.label, sizeof(pl.label), "%s", title);
                    ImGui::SetDragDropPayload("SPLICE_EFFECT_ITEM", &pl, sizeof(pl));
                    ImGui::Text("[+] %s (drop onto Video track)", title);
                    ImGui::EndDragDropSource();
                }
                ImGui::PopStyleColor(2);
                ImGui::TextDisabled("  %s", desc);
                ImGui::Dummy(ImVec2(0.0f, 4.0f));
                ImGui::PopID();
            };

            gen_card("Basic Title", "Centered customizable text overlay (bundled & system fonts)",
                     core::ClipKind::Title, ImVec4(0.24f, 0.76f, 0.82f, 1.0f));
            gen_card("Lower Third", "Title + subtitle card with accent bar",
                     core::ClipKind::LowerThird, ImVec4(0.32f, 0.68f, 0.92f, 1.0f));
            gen_card("Solid Color", "Full-frame color matte (black, white, or custom)",
                     core::ClipKind::SolidColor, ImVec4(0.55f, 0.60f, 0.70f, 1.0f));

            ImGui::EndTabItem();
        }

        // -------------------------------------------------------------------
        // Tab 2: Transitions
        // -------------------------------------------------------------------
        if (ImGui::BeginTabItem("Transitions")) {
            ImGui::TextDisabled("Drag onto the left (In) or right (Out) edge of any video clip:");
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
            auto loc = tl_state.selected_clip.has_value()
                           ? project.find_clip(*tl_state.selected_clip)
                           : core::ClipLocation{};
            const bool has_video_sel = (loc.clip && loc.track && loc.track->type == core::TrackType::Video);

            auto trans_row = [&](const char* name, core::TransitionKind kind) {
                ImGui::PushID(name);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.22f, 0.30f, 0.95f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.34f, 0.46f, 1.0f));
                ImGui::Button(name, ImVec2(has_video_sel ? (ImGui::GetContentRegionAvail().x - 86.0f) : -1.0f, 28.0f));
                if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
                    EffectDragPayload pl{};
                    pl.type = EffectDragType::Transition;
                    pl.sub_id = static_cast<uint8_t>(kind);
                    std::snprintf(pl.label, sizeof(pl.label), "%s", name);
                    ImGui::SetDragDropPayload("SPLICE_EFFECT_ITEM", &pl, sizeof(pl));
                    ImGui::Text("[Transition] %s — drop on cut (3s total) or clip edge (1.5s)", name);
                    ImGui::EndDragDropSource();
                }
                ImGui::PopStyleColor(2);
                if (has_video_sel) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("In")) {
                        auto before = project.tracks;
                        loc.clip->transition_in = kind;
                        if (loc.clip->transition_in_dur <= 0.05) loc.clip->transition_in_dur = 1.5;
                        commands.execute(
                            std::make_unique<core::ProjectSnapshotCommand>("Apply Transition In", before, project.tracks),
                            project);
                        changed = true;
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Out")) {
                        auto before = project.tracks;
                        loc.clip->transition_out = kind;
                        if (loc.clip->transition_out_dur <= 0.05) loc.clip->transition_out_dur = 1.5;
                        commands.execute(
                            std::make_unique<core::ProjectSnapshotCommand>("Apply Transition Out", before, project.tracks),
                            project);
                        changed = true;
                    }
                }
                ImGui::PopID();
            };

            trans_row("Cross Dissolve", core::TransitionKind::CrossDissolve);
            trans_row("Dip to Black", core::TransitionKind::DipToBlack);
            trans_row("Dip to White", core::TransitionKind::DipToWhite);

            if (has_video_sel) {
                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                if (ImGui::SmallButton("Clear Transitions")) {
                    auto before = project.tracks;
                    loc.clip->transition_in = core::TransitionKind::None;
                    loc.clip->transition_out = core::TransitionKind::None;
                    commands.execute(
                        std::make_unique<core::ProjectSnapshotCommand>("Clear Transitions", before, project.tracks),
                        project);
                    changed = true;
                }
            }
            ImGui::EndTabItem();
        }

        // -------------------------------------------------------------------
        // Tab 3: Video Effects & Color Looks (Adjustment Layers on top tracks)
        // -------------------------------------------------------------------
        if (ImGui::BeginTabItem("Video FX")) {
            ImGui::TextDisabled("Drag onto a Video track above your video (or click to add at playhead):");
            ImGui::Dummy(ImVec2(0.0f, 4.0f));

            auto fx_btn = [&](const char* name, const char* desc, uint8_t fx_id, const ImVec4& col, auto apply_fn) {
                ImGui::PushID(name);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(col.x * 0.28f, col.y * 0.20f, col.z * 0.34f, 0.95f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(col.x * 0.44f, col.y * 0.32f, col.z * 0.54f, 1.0f));
                if (ImGui::Button(name, ImVec2(-1.0f, 32.0f))) {
                    auto before = project.tracks;
                    const double start = std::max(0.0, tl_state.playhead);
                    const double dur = 4.0;
                    const core::TrackId tid = find_or_create_video_track_at(project, start, dur);
                    core::Clip c{};
                    c.id = project.next_id();
                    c.track_id = tid;
                    c.label = name;
                    c.kind = core::ClipKind::AdjustmentLayer;
                    c.timeline_start = start;
                    c.in_point = 0.0;
                    c.out_point = dur;
                    apply_fn(c);
                    tl_state.selected_clip = c.id;
                    tl_state.second_selected_clip.reset();
                    if (auto* tr = project.find_track(tid)) {
                        tr->clips.push_back(std::move(c));
                        tr->sort_clips();
                    }
                    commands.execute(
                        std::make_unique<core::ProjectSnapshotCommand>(std::string("Add FX ") + name, before, project.tracks),
                        project);
                    changed = true;
                }
                if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
                    EffectDragPayload pl{};
                    pl.type = EffectDragType::VideoFx;
                    pl.sub_id = fx_id;
                    std::snprintf(pl.label, sizeof(pl.label), "%s", name);
                    ImGui::SetDragDropPayload("SPLICE_EFFECT_ITEM", &pl, sizeof(pl));
                    ImGui::Text("[FX] %s (drop onto Video track above video)", name);
                    ImGui::EndDragDropSource();
                }
                ImGui::PopStyleColor(2);
                ImGui::TextDisabled("  %s", desc);
                ImGui::Dummy(ImVec2(0.0f, 3.0f));
                ImGui::PopID();
            };

            fx_btn("Soft Blur", "13-tap Gaussian-weighted blur over everything below", 0,
                   ImVec4(0.75f, 0.45f, 0.95f, 1.0f),
                   [](core::Clip& c) { c.blur_strength = 0.55f; });
            fx_btn("Vignette", "Smooth radial edge darkening over video below", 1,
                   ImVec4(0.85f, 0.40f, 0.72f, 1.0f),
                   [](core::Clip& c) { c.vignette_strength = 0.65f; c.vignette_radius = 0.62f; });
            fx_btn("Black & White", "Desaturate everything below with crisp contrast", 2,
                   ImVec4(0.60f, 0.64f, 0.72f, 1.0f),
                   [](core::Clip& c) {
                       c.effects.saturation.set_default(0.0f);
                       c.effects.contrast.set_default(1.12f);
                   });
            fx_btn("Vivid Color", "Boost saturation & contrast over video below", 3,
                   ImVec4(0.95f, 0.55f, 0.35f, 1.0f),
                   [](core::Clip& c) {
                       c.effects.saturation.set_default(1.40f);
                       c.effects.contrast.set_default(1.10f);
                   });
            fx_btn("Adjustment Layer", "Empty FX layer — dial in custom Blur/Vignette/Color", 4,
                   ImVec4(0.45f, 0.72f, 0.95f, 1.0f),
                   [](core::Clip&) {});

            auto loc = tl_state.selected_clip.has_value()
                           ? project.find_clip(*tl_state.selected_clip)
                           : core::ClipLocation{};
            const bool has_video_sel = (loc.clip && loc.track && loc.track->type == core::TrackType::Video);
            if (has_video_sel) {
                ImGui::Dummy(ImVec2(0.0f, 4.0f));
                if (ImGui::SmallButton("Reset Video FX")) {
                    auto before = project.tracks;
                    loc.clip->blur_strength = 0.0f;
                    loc.clip->vignette_strength = 0.0f;
                    loc.clip->effects.brightness.set_default(0.0f);
                    loc.clip->effects.contrast.set_default(1.0f);
                    loc.clip->effects.saturation.set_default(1.0f);
                    commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Reset Video FX", before, project.tracks), project);
                    changed = true;
                }
            }
            ImGui::TextDisabled("Fine-tune all values in Properties.");
            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }

    ImGui::End();
    return changed;
}

} // namespace splice::ui
