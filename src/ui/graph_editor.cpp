#include "ui/graph_editor.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>

#include <imgui.h>

namespace splice::ui {

namespace {

struct ParamSpec {
    const char* name;
    const char* label;
    float min_val;
    float max_val;
};

constexpr std::array<ParamSpec, 9> kParams = {{
    {"pos_x", "Position X", -600.0f, 600.0f},
    {"pos_y", "Position Y", -400.0f, 400.0f},
    {"scale_x", "Scale X", 0.1f, 3.0f},
    {"scale_y", "Scale Y", 0.1f, 3.0f},
    {"rotation_deg", "Rotation (deg)", -180.0f, 180.0f},
    {"brightness", "Brightness", -0.5f, 0.5f},
    {"contrast", "Contrast", 0.0f, 2.5f},
    {"saturation", "Saturation", 0.0f, 2.5f},
    {"opacity", "Opacity", 0.0f, 1.0f},
}};

void draw_diamond(ImDrawList* dl, ImVec2 center, float r, ImU32 fill, ImU32 border) {
    ImVec2 pts[4] = {
        {center.x, center.y - r},
        {center.x + r, center.y},
        {center.x, center.y + r},
        {center.x - r, center.y},
    };
    dl->AddConvexPolyFilled(pts, 4, fill);
    dl->AddPolyline(pts, 4, border, ImDrawFlags_Closed, 1.5f);
}

} // namespace

void draw_graph_editor_panel(core::Project& project,
                             core::CommandStack& commands,
                             TimelineViewState& tl_state) {
    if (!ImGui::Begin("Graph Editor")) {
        ImGui::End();
        return;
    }

    if (!tl_state.selected_clip.has_value()) {
        ImGui::TextDisabled("Select a clip on the Timeline to edit its keyframe curves.");
        ImGui::End();
        return;
    }

    auto loc = project.find_clip(*tl_state.selected_clip);
    if (!loc.clip) {
        ImGui::TextDisabled("Selected clip no longer exists.");
        ImGui::End();
        return;
    }

    core::Clip& clip = *loc.clip;
    const double clip_dur = std::max(0.1, clip.duration());
    const double local_time = std::clamp(tl_state.playhead - clip.timeline_start, 0.0, clip_dur);

    static int param_idx = 8; // default: Opacity
    static int selected_kf = -1;
    static int drag_mode = 0; // 0=none, 1=keyframe, 2=out_handle, 3=in_handle
    static int drag_kf_idx = -1;
    static double drag_orig_time = 0.0;
    static core::Keyframe<float> drag_kf_preview{};

    ImGui::SetNextItemWidth(145.0f);
    if (ImGui::BeginCombo("Param", kParams[param_idx].label)) {
        for (int i = 0; i < static_cast<int>(kParams.size()); ++i) {
            if (ImGui::Selectable(kParams[i].label, i == param_idx)) {
                param_idx = i;
                selected_kf = -1;
                drag_mode = 0;
            }
        }
        ImGui::EndCombo();
    }

    const ParamSpec& spec = kParams[param_idx];
    auto* track = clip.effects.param_by_name(spec.name);
    if (!track) {
        ImGui::End();
        return;
    }

    ImGui::SameLine();
    if (ImGui::SmallButton("+ Key")) {
        core::Keyframe<float> kf{};
        kf.time = local_time;
        kf.value = track->evaluate(local_time);
        kf.interp = core::InterpMode::CubicBezier;
        commands.execute(std::make_unique<core::SetKeyframeCommand>(clip.id, spec.name, kf), project);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Del Key") && selected_kf >= 0 &&
        selected_kf < static_cast<int>(track->size())) {
        const double t = track->keyframes()[static_cast<size_t>(selected_kf)].time;
        commands.execute(std::make_unique<core::RemoveKeyframeCommand>(clip.id, spec.name, t), project);
        selected_kf = -1;
    }

    if (selected_kf >= 0 && selected_kf < static_cast<int>(track->size())) {
        ImGui::SameLine();
        const auto& kf = track->keyframes()[static_cast<size_t>(selected_kf)];
        const char* modes[] = {"Linear", "Bezier", "Step"};
        int m = static_cast<int>(kf.interp);
        ImGui::SetNextItemWidth(90.0f);
        if (ImGui::Combo("##interp", &m, modes, 3)) {
            core::Keyframe<float> updated = kf;
            updated.interp = static_cast<core::InterpMode>(m);
            commands.execute(
                std::make_unique<core::SetKeyframeCommand>(clip.id, spec.name, updated), project);
        }
    }

    const ImVec2 canvas_min = ImGui::GetCursorScreenPos();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    if (avail.x < 80.0f || avail.y < 60.0f) {
        ImGui::End();
        return;
    }

    const float pad_l = 42.0f;
    const float pad_r = 12.0f;
    const float pad_t = 12.0f;
    const float pad_b = 20.0f;
    const ImVec2 plot_min(canvas_min.x + pad_l, canvas_min.y + pad_t);
    const ImVec2 plot_max(canvas_min.x + avail.x - pad_r, canvas_min.y + avail.y - pad_b);
    const float plot_w = std::max(10.0f, plot_max.x - plot_min.x);
    const float plot_h = std::max(10.0f, plot_max.y - plot_min.y);

    auto to_screen = [&](double t, float val) -> ImVec2 {
        const float nx = static_cast<float>(std::clamp(t / clip_dur, 0.0, 1.0));
        const float ny = std::clamp((val - spec.min_val) / (spec.max_val - spec.min_val), 0.0f, 1.0f);
        return ImVec2(plot_min.x + nx * plot_w, plot_max.y - ny * plot_h);
    };

    auto to_time = [&](float sx) -> double {
        const double nx = std::clamp(static_cast<double>((sx - plot_min.x) / plot_w), 0.0, 1.0);
        return nx * clip_dur;
    };

    auto to_value = [&](float sy) -> float {
        const float ny = std::clamp((plot_max.y - sy) / plot_h, 0.0f, 1.0f);
        return spec.min_val + ny * (spec.max_val - spec.min_val);
    };

    ImGui::InvisibleButton("##graph_canvas", avail);
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const ImU32 col_bg = IM_COL32(14, 17, 22, 255);
    const ImU32 col_grid = IM_COL32(38, 46, 58, 200);
    const ImU32 col_curve = IM_COL32(62, 194, 210, 255);
    const ImU32 col_handle = IM_COL32(226, 154, 58, 255);
    const ImU32 col_text_dim = IM_COL32(138, 152, 172, 255);
    const ImU32 col_playhead = IM_COL32(236, 96, 78, 220);

    dl->AddRectFilled(canvas_min, ImVec2(canvas_min.x + avail.x, canvas_min.y + avail.y), col_bg, 4.0f);

    // Grid
    for (int i = 0; i <= 4; ++i) {
        const float u = static_cast<float>(i) / 4.0f;
        const float gy = plot_max.y - u * plot_h;
        dl->AddLine(ImVec2(plot_min.x, gy), ImVec2(plot_max.x, gy), col_grid, 1.0f);
        char lbl[16]{};
        std::snprintf(lbl, sizeof(lbl), "%.2f", spec.min_val + u * (spec.max_val - spec.min_val));
        dl->AddText(ImVec2(canvas_min.x + 4.0f, gy - 7.0f), col_text_dim, lbl);

        const float gx = plot_min.x + u * plot_w;
        dl->AddLine(ImVec2(gx, plot_min.y), ImVec2(gx, plot_max.y), col_grid, 1.0f);
        std::snprintf(lbl, sizeof(lbl), "%.1fs", u * clip_dur);
        dl->AddText(ImVec2(gx - 10.0f, plot_max.y + 3.0f), col_text_dim, lbl);
    }

    // Playhead indicator
    const ImVec2 ph_p = to_screen(local_time, spec.min_val);
    dl->AddLine(ImVec2(ph_p.x, plot_min.y), ImVec2(ph_p.x, plot_max.y), col_playhead, 1.5f);

    // Sampled curve
    constexpr int kSamples = 120;
    ImVec2 prev_pt{};
    for (int i = 0; i <= kSamples; ++i) {
        const double t = (static_cast<double>(i) / kSamples) * clip_dur;
        const float v = track->evaluate(t);
        const ImVec2 pt = to_screen(t, v);
        if (i > 0) {
            dl->AddLine(prev_pt, pt, col_curve, 2.0f);
        }
        prev_pt = pt;
    }

    const auto dist_sq = [](ImVec2 a, ImVec2 b) {
        const float dx = a.x - b.x;
        const float dy = a.y - b.y;
        return dx * dx + dy * dy;
    };

    // Draw bezier handles & keyframe diamonds
    const auto& kfs = track->keyframes();
    for (size_t i = 0; i < kfs.size(); ++i) {
        const auto& kf = kfs[i];
        const ImVec2 kp = to_screen(kf.time, kf.value);

        // If this segment uses CubicBezier and has a next keyframe, draw tangent handles
        if (kf.interp == core::InterpMode::CubicBezier && i + 1 < kfs.size()) {
            const auto& knext = kfs[i + 1];
            const double span_t = knext.time - kf.time;
            const float span_v = knext.value - kf.value;

            const ImVec2 h1 = to_screen(kf.time + span_t * kf.out_tx, kf.value + span_v * kf.out_ty);
            const ImVec2 h2 = to_screen(kf.time + span_t * kf.in_tx, kf.value + span_v * kf.in_ty);
            const ImVec2 np = to_screen(knext.time, knext.value);

            dl->AddLine(kp, h1, col_handle, 1.2f);
            dl->AddLine(np, h2, col_handle, 1.2f);
            dl->AddCircleFilled(h1, 4.5f, col_handle);
            dl->AddCircleFilled(h2, 4.5f, col_handle);

            if (hovered && drag_mode == 0 && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                if (dist_sq(mouse, h1) <= 81.0f) {
                    drag_mode = 2;
                    drag_kf_idx = static_cast<int>(i);
                    selected_kf = drag_kf_idx;
                    drag_orig_time = kf.time;
                    drag_kf_preview = kf;
                } else if (dist_sq(mouse, h2) <= 81.0f) {
                    drag_mode = 3;
                    drag_kf_idx = static_cast<int>(i);
                    selected_kf = drag_kf_idx;
                    drag_orig_time = kf.time;
                    drag_kf_preview = kf;
                }
            }
        }

        const bool is_sel = (static_cast<int>(i) == selected_kf);
        draw_diamond(dl, kp, is_sel ? 7.0f : 5.5f,
                     is_sel ? col_handle : col_curve,
                     IM_COL32(255, 255, 255, is_sel ? 255 : 180));

        if (hovered && drag_mode == 0 && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
            dist_sq(mouse, kp) <= 100.0f) {
            drag_mode = 1;
            drag_kf_idx = static_cast<int>(i);
            selected_kf = drag_kf_idx;
            drag_orig_time = kf.time;
            drag_kf_preview = kf;
        }
    }

    // Handle active drag (commits via SetKeyframeCommand / RemoveKeyframeCommand on release)
    if (drag_mode != 0 && drag_kf_idx >= 0 && drag_kf_idx < static_cast<int>(kfs.size())) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (drag_mode == 1) {
                drag_kf_preview.time = to_time(mouse.x);
                drag_kf_preview.value = to_value(mouse.y);
                track->keyframes()[static_cast<size_t>(drag_kf_idx)] = drag_kf_preview;
            } else if (drag_kf_idx + 1 < static_cast<int>(kfs.size())) {
                const auto& k0 = kfs[static_cast<size_t>(drag_kf_idx)];
                const auto& k1 = kfs[static_cast<size_t>(drag_kf_idx + 1)];
                const double span_t = std::max(1e-4, k1.time - k0.time);
                const float span_v = (std::abs(k1.value - k0.value) > 1e-4f) ? (k1.value - k0.value) : 1.0f;
                const float tx = static_cast<float>(std::clamp((to_time(mouse.x) - k0.time) / span_t, 0.0, 1.0));
                const float ty = std::clamp((to_value(mouse.y) - k0.value) / span_v, -0.5f, 1.5f);
                if (drag_mode == 2) {
                    drag_kf_preview.out_tx = tx;
                    drag_kf_preview.out_ty = ty;
                } else {
                    drag_kf_preview.in_tx = tx;
                    drag_kf_preview.in_ty = ty;
                }
                track->keyframes()[static_cast<size_t>(drag_kf_idx)] = drag_kf_preview;
            }
        } else {
            // Restore original keyframe and commit cleanly via CommandStack
            if (drag_mode == 1 && std::abs(drag_kf_preview.time - drag_orig_time) > 1e-5) {
                commands.execute(
                    std::make_unique<core::RemoveKeyframeCommand>(clip.id, spec.name, drag_orig_time),
                    project);
            }
            commands.execute(
                std::make_unique<core::SetKeyframeCommand>(clip.id, spec.name, drag_kf_preview),
                project);
            drag_mode = 0;
        }
    }

    ImGui::End();
}

} // namespace splice::ui
