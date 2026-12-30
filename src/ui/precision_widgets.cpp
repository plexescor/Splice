#include "ui/precision_widgets.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>

namespace splice::ui {

namespace {

bool g_tooltips_enabled = true;

struct EditState {
    bool typing = false;
    bool typing_just_started = false;
    bool was_dragging = false;
    bool shift_drag = false;          // true once Shift has been used during this drag
    bool shift_released_stop = false; // stop sliding once Shift is released mid-drag until mouse up
    float last_mouse_x = 0.0f;
    float value_at_press = 0.0f;
    double last_press_time = -1.0;
};

std::unordered_map<ImGuiID, EditState>& states() {
    static std::unordered_map<ImGuiID, EditState> s;
    return s;
}

std::string visible_label_text(const char* label) {
    if (!label) return {};
    const char* hash = label;
    while (*hash) {
        if (hash[0] == '#' && hash[1] == '#') {
            return std::string(label, static_cast<size_t>(hash - label));
        }
        ++hash;
    }
    return std::string(label);
}

} // namespace

void set_tooltips_enabled(bool enabled) noexcept {
    g_tooltips_enabled = enabled;
}

bool tooltips_enabled() noexcept {
    return g_tooltips_enabled;
}

PrecisionSliderResult precision_slider_float(const char* label,
                                             float* value,
                                             float v_min,
                                             float v_max,
                                             const char* format) {
    PrecisionSliderResult res{};
    if (!value) return res;

    const ImGuiID id = ImGui::GetID(label);
    auto& st = states()[id];
    const ImGuiIO& io = ImGui::GetIO();
    const ImGuiStyle& style = ImGui::GetStyle();

    if (st.typing) {
        if (st.typing_just_started) {
            ImGui::SetKeyboardFocusHere();
        }
        const bool enter = ImGui::InputFloat(label, value, 0.0f, 0.0f, "%.4f",
                                             ImGuiInputTextFlags_EnterReturnsTrue |
                                                 ImGuiInputTextFlags_AutoSelectAll);
        const bool active_or_focused = ImGui::IsItemActive() || ImGui::IsItemFocused();
        if (enter || ImGui::IsItemDeactivatedAfterEdit()) {
            res.changed = true;
            res.drag_ended = true;
            st.typing = false;
            st.typing_just_started = false;
        } else if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            st.typing = false;
            st.typing_just_started = false;
        } else if (!st.typing_just_started && !active_or_focused) {
            st.typing = false;
        }
        st.typing_just_started = false;
        if (g_tooltips_enabled && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
            ImGui::SetTooltip("Type any value and press Enter (Esc to cancel)");
        }
        return res;
    }

    const std::string text_label = visible_label_text(label);
    const float slider_w = ImGui::CalcItemWidth();
    const float frame_h = ImGui::GetFrameHeight();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 label_size = text_label.empty() ? ImVec2(0.0f, 0.0f) : ImGui::CalcTextSize(text_label.c_str());

    // Keep the slider hitbox identical across normal & Shift-drag so ActiveId never drops mid-drag.
    ImGui::PushID(id);
    ImGui::InvisibleButton("##prec_slider", ImVec2(slider_w, frame_h));
    ImGui::PopID();

    const bool active = ImGui::IsItemActive();
    const bool hovered = ImGui::IsItemHovered();

    // Double-click or Ctrl+Click -> unrestricted text entry (restoring pre-click value)
    if (hovered && (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) ||
                    (io.KeyCtrl && ImGui::IsMouseClicked(ImGuiMouseButton_Left)))) {
        if (st.last_press_time > 0.0 && (ImGui::GetTime() - st.last_press_time) < 0.6) {
            *value = st.value_at_press;
        }
        st.typing = true;
        st.typing_just_started = true;
        st.was_dragging = false;
        res.drag_started = true;
        if (g_tooltips_enabled && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
            ImGui::SetTooltip("Type any value and press Enter (Esc to cancel)");
        }
        return res;
    }

    const float grab_w = std::max(8.0f, style.GrabMinSize);
    const float pad = style.FramePadding.y * 0.5f;
    const float track_min_x = pos.x + pad + grab_w * 0.5f;
    const float track_max_x = pos.x + slider_w - pad - grab_w * 0.5f;
    const float track_w = std::max(1.0f, track_max_x - track_min_x);

    // Allow out-of-range typed values to remain visible without clamping them back.
    const float cur_min = std::min(v_min, *value);
    const float cur_max = std::max(v_max, *value);
    const float display_span = std::max(1e-5f, cur_max - cur_min);
    const float base_span = std::max(1e-5f, v_max - v_min);

    if (active && !st.was_dragging) {
        st.was_dragging = true;
        st.shift_drag = io.KeyShift;
        st.shift_released_stop = false;
        st.last_mouse_x = io.MousePos.x;
        // Record value at press so a double-click doesn't leave a stray click jump.
        if (st.last_press_time < 0.0 || (ImGui::GetTime() - st.last_press_time) > 0.45) {
            st.value_at_press = *value;
        }
        st.last_press_time = ImGui::GetTime();
        res.drag_started = true;
    } else if (!active && st.was_dragging) {
        st.was_dragging = false;
        st.shift_drag = false;
        st.shift_released_stop = false;
        res.drag_ended = true;
    }

    if (active && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        if (io.KeyShift && !st.shift_released_stop) {
            st.shift_drag = true;
        } else if (st.shift_drag && !io.KeyShift) {
            // User released Shift before lifting Left Mouse: freeze the value until release.
            st.shift_released_stop = true;
        }

        if (!st.shift_released_stop) {
            const float prev_val = *value;
            const float dx = io.MousePos.x - st.last_mouse_x;
            if (io.KeyShift) {
                // Precision mode: strictly 0.1x relative delta from the actual value.
                const float fine_delta = (dx / track_w) * base_span * 0.10f;
                *value = prev_val + fine_delta;
                if (g_tooltips_enabled) ImGui::SetTooltip("Precision mode (Shift): 0.1x speed");
            } else {
                // Normal drag: direct mapping along the slider track.
                const float t = std::clamp((io.MousePos.x - track_min_x) / track_w, 0.0f, 1.0f);
                *value = cur_min + t * display_span;
            }
            st.last_mouse_x = io.MousePos.x;
            if (std::abs(*value - prev_val) > 1e-7f) {
                res.changed = true;
            }
        } else {
            st.last_mouse_x = io.MousePos.x;
        }
    }

    // Draw frame, grab thumb, and value text strictly from *value (never from a raw mouse copy).
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 bb_max(pos.x + slider_w, pos.y + frame_h);
    const ImU32 frame_col = ImGui::GetColorU32(
        active ? ImGuiCol_FrameBgActive : (hovered ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg));
    dl->AddRectFilled(pos, bb_max, frame_col, style.FrameRounding);
    if (style.FrameBorderSize > 0.0f) {
        dl->AddRect(pos, bb_max, ImGui::GetColorU32(ImGuiCol_Border), style.FrameRounding, 0,
                    style.FrameBorderSize);
    }

    const float frac = std::clamp((*value - cur_min) / display_span, 0.0f, 1.0f);
    const float grab_cx = track_min_x + frac * track_w;
    const ImVec2 grab_min(grab_cx - grab_w * 0.5f, pos.y + pad);
    const ImVec2 grab_max(grab_cx + grab_w * 0.5f, bb_max.y - pad);
    const ImU32 grab_col = ImGui::GetColorU32(
        (active && ImGui::IsMouseDown(ImGuiMouseButton_Left)) ? ImGuiCol_SliderGrabActive
                                                              : ImGuiCol_SliderGrab);
    dl->AddRectFilled(grab_min, grab_max, grab_col, style.GrabRounding);

    char val_buf[64]{};
    std::snprintf(val_buf, sizeof(val_buf), format ? format : "%.2f", *value);
    const ImVec2 val_sz = ImGui::CalcTextSize(val_buf);
    const ImVec2 val_pos(pos.x + (slider_w - val_sz.x) * 0.5f,
                         pos.y + (frame_h - val_sz.y) * 0.5f);
    dl->AddText(val_pos, ImGui::GetColorU32(ImGuiCol_Text), val_buf);

    if (!text_label.empty()) {
        ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
        const ImVec2 cur = ImGui::GetCursorScreenPos();
        dl->AddText(ImVec2(cur.x, pos.y + (frame_h - label_size.y) * 0.5f),
                    ImGui::GetColorU32(ImGuiCol_Text), text_label.c_str());
        ImGui::Dummy(ImVec2(label_size.x, frame_h));
    }

    if (g_tooltips_enabled && hovered && !active && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::SetTooltip("Drag to adjust  •  Hold Shift for 0.1x precision  •  Double-click to type any value");
    }

    return res;
}

} // namespace splice::ui
