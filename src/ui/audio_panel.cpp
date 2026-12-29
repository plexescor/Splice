#include "ui/audio_panel.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

#include <imgui.h>

#include "ui/precision_widgets.hpp"

namespace splice::ui {

void draw_audio_panel(core::Project& project,
                      core::CommandStack& commands,
                      TimelineViewState& tl_state,
                      float& master_volume,
                      bool* p_open) {
    if (p_open && !*p_open) return;
    if (!ImGui::Begin("Audio", p_open)) {
        ImGui::End();
        return;
    }

    ImGui::SeparatorText("Master Output");
    const float mdb = (master_volume > 1e-4f) ? 20.0f * std::log10(master_volume) : -96.0f;
    char mfmt[32]{};
    std::snprintf(mfmt, sizeof(mfmt), "%.2fx (%.1f dB)", master_volume, mdb);
    precision_slider_float("Master Vol", &master_volume, 0.0f, 1.5f, mfmt);

    ImGui::SeparatorText("Audio Tracks");
    size_t audio_count = 0;
    for (size_t ti = 0; ti < project.tracks.size(); ++ti) {
        auto& track = project.tracks[ti];
        if (track.type != core::TrackType::Audio) continue;
        ++audio_count;

        ImGui::PushID(static_cast<int>(track.id));
        ImGui::BeginChild("##atrack_card", ImVec2(-1.0f, 82.0f), ImGuiChildFlags_Borders);

        ImGui::TextColored(ImVec4(0.886f, 0.604f, 0.227f, 1.0f), "%s", track.name.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("(%zu clip%s)", track.clips.size(), track.clips.size() == 1 ? "" : "s");

        const float db = (track.volume > 1e-4f) ? 20.0f * std::log10(track.volume) : -96.0f;
        char vfmt[32]{};
        std::snprintf(vfmt, sizeof(vfmt), "%.2fx (%.1f dB)", track.volume, db);
        static std::vector<core::Track> vol_before;
        ImGui::SetNextItemWidth(std::max(100.0f, ImGui::GetContentRegionAvail().x - 148.0f));
        const auto vres = precision_slider_float("##vol", &track.volume, 0.0f, 2.0f, vfmt);
        if (vres.drag_started) vol_before = project.tracks;
        if (vres.drag_ended && !vol_before.empty()) {
            commands.execute(
                std::make_unique<core::ProjectSnapshotCommand>("Track Volume", vol_before, project.tracks),
                project);
            vol_before.clear();
        }

        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button,
                              track.muted ? ImVec4(0.88f, 0.36f, 0.30f, 1.0f)
                                          : ImVec4(0.16f, 0.20f, 0.26f, 1.0f));
        if (ImGui::SmallButton("M")) {
            auto before = project.tracks;
            track.muted = !track.muted;
            commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Toggle Mute", before, project.tracks), project);
        }
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Mute track");

        ImGui::SameLine(0.0f, 4.0f);
        ImGui::PushStyleColor(ImGuiCol_Button,
                              track.solo ? ImVec4(0.92f, 0.72f, 0.22f, 1.0f)
                                         : ImVec4(0.16f, 0.20f, 0.26f, 1.0f));
        if (ImGui::SmallButton("S")) {
            auto before = project.tracks;
            track.solo = !track.solo;
            commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Toggle Solo", before, project.tracks), project);
        }
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Solo track (only soloed tracks play/export)");

        ImGui::SameLine(0.0f, 6.0f);
        if (ImGui::SmallButton("0 dB")) {
            auto before = project.tracks;
            track.volume = 1.0f;
            commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Reset Track Volume", before, project.tracks), project);
        }

        ImGui::TextDisabled("Fade All:");
        auto apply_fade = [&](double sec, const char* lbl) {
            ImGui::SameLine(0.0f, 4.0f);
            if (ImGui::SmallButton(lbl)) {
                auto before = project.tracks;
                for (auto& c : track.clips) {
                    const double d = std::min(sec, c.duration() * 0.5);
                    c.fade_in = d;
                    c.fade_out = d;
                }
                commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Apply Fade Preset", before, project.tracks), project);
            }
        };
        apply_fade(0.5, "0.5s");
        apply_fade(1.0, "1.0s");
        apply_fade(2.0, "2.0s");
        apply_fade(0.0, "Clear");

        ImGui::EndChild();
        ImGui::PopID();
    }

    if (audio_count == 0) {
        ImGui::TextDisabled("No audio tracks on the timeline.");
    }

    // Selected audio clip fade quick controls
    if (tl_state.selected_clip.has_value()) {
        if (auto loc = project.find_clip(*tl_state.selected_clip);
            loc.clip && loc.track && loc.track->type == core::TrackType::Audio) {
            ImGui::SeparatorText("Selected Audio Clip");
            ImGui::TextWrapped("%s", loc.clip->label.c_str());
            const float max_f = static_cast<float>(std::max(0.05, loc.clip->duration()));
            static std::vector<core::Track> af_before;
            float fi = static_cast<float>(loc.clip->fade_in);
            auto fi_r = precision_slider_float("Clip Fade In", &fi, 0.0f, max_f, "%.2f s");
            if (fi_r.drag_started) af_before = project.tracks;
            if (fi_r.changed) loc.clip->fade_in = fi;
            if (fi_r.drag_ended && !af_before.empty()) {
                commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Edit Clip Fade In", af_before, project.tracks), project);
                af_before.clear();
            }
            float fo = static_cast<float>(loc.clip->fade_out);
            auto fo_r = precision_slider_float("Clip Fade Out", &fo, 0.0f, max_f, "%.2f s");
            if (fo_r.drag_started) af_before = project.tracks;
            if (fo_r.changed) loc.clip->fade_out = fo;
            if (fo_r.drag_ended && !af_before.empty()) {
                commands.execute(std::make_unique<core::ProjectSnapshotCommand>("Edit Clip Fade Out", af_before, project.tracks), project);
                af_before.clear();
            }
        }
    }

    ImGui::End();
}

} // namespace splice::ui
