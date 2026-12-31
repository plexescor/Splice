#include "ui/keybindings.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace splice::ui {

namespace {

KeyChord parse_chord(const std::string& str) {
    KeyChord c{};
    std::istringstream ss(str);
    std::string token;
    while (std::getline(ss, token, '+')) {
        if (token == "Ctrl") {
            c.ctrl = true;
        } else if (token == "Shift") {
            c.shift = true;
        } else if (token == "Alt") {
            c.alt = true;
        } else {
            for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k) {
                const auto key = static_cast<ImGuiKey>(k);
                const char* name = ImGui::GetKeyName(key);
                if (name && token == name) {
                    c.key = key;
                    break;
                }
            }
        }
    }
    return c;
}

bool is_modifier_key(ImGuiKey key) noexcept {
    return key == ImGuiKey_LeftCtrl || key == ImGuiKey_RightCtrl ||
           key == ImGuiKey_LeftShift || key == ImGuiKey_RightShift ||
           key == ImGuiKey_LeftAlt || key == ImGuiKey_RightAlt ||
           key == ImGuiKey_LeftSuper || key == ImGuiKey_RightSuper;
}

} // namespace

KeybindingManager::KeybindingManager() {
    reset_defaults();
    load_from_file(config_path_);
}

void KeybindingManager::reset_defaults() {
    entries_ = {
        {"playback.toggle", "Play / Pause timeline", "Playback", {ImGuiKey_Space}},
        {"playback.shuttle_slower", "Shuttle slower (J)", "Playback", {ImGuiKey_J}},
        {"playback.shuttle_pause", "Pause & reset speed to 1x (K)", "Playback", {ImGuiKey_K}},
        {"playback.shuttle_faster", "Shuttle faster 1x/2x/4x/8x/16x (L)", "Playback", {ImGuiKey_L}},
        {"edit.split", "Split clip at playhead", "Editing", {ImGuiKey_S}},
        {"edit.ripple_trim_left", "Ripple delete left (until split)", "Editing", {ImGuiKey_Q}},
        {"edit.ripple_trim_right", "Ripple delete right (until next split)", "Editing", {ImGuiKey_E}},
        {"edit.delete", "Delete (selected, else all under playhead)", "Editing", {ImGuiKey_Backspace}},
        {"edit.ripple_delete", "Ripple delete (selected, else under playhead)", "Editing", {ImGuiKey_Delete}},
        {"edit.close_all_gaps", "Close all gaps across timeline", "Editing", {ImGuiKey_F3}},
        {"edit.create_compound_clip", "Create compound clip from selection", "Editing", {ImGuiKey_N, false, true, false}},
        {"edit.unpack_compound_clip", "Unpack compound clip(s) one layer", "Editing", {ImGuiKey_N, true, true, false}},
        {"timeline.open_compound", "Open selected compound clip tab", "Timeline View", {ImGuiKey_Enter}},
        {"timeline.close_tab", "Close active timeline tab", "Timeline View", {ImGuiKey_W, true, false, false}},
        {"edit.toggle_insert_mode", "Toggle Insert / Overwrite mode", "Editing", {ImGuiKey_I}},
        {"edit.toggle_ripple_scope", "Toggle Ripple scope (All / Track)", "Editing", {ImGuiKey_R}},
        {"edit.toggle_link", "Attach / Detach A/V link", "Editing", {ImGuiKey_L, false, false, true}},
        {"edit.toggle_snap", "Toggle timeline snapping", "Editing", {ImGuiKey_N}},
        {"edit.toggle_audio_skim", "Toggle audio skimming during scrub", "Editing", {ImGuiKey_A}},
        {"timeline.add_marker", "Add marker at playhead", "Timeline View", {ImGuiKey_M}},
        {"edit.toggle_disable", "Enable / Disable selected clip(s)", "Editing", {ImGuiKey_D}},
        {"edit.copy", "Copy selected clip(s)", "Editing", {ImGuiKey_C, true, false, false}},
        {"edit.cut", "Cut selected clip(s)", "Editing", {ImGuiKey_X, true, false, false}},
        {"edit.paste", "Paste clip(s) at playhead", "Editing", {ImGuiKey_V, true, false, false}},
        {"edit.paste_attributes", "Paste attributes onto selected clip(s)", "Editing", {ImGuiKey_V, true, true, false}},
        {"edit.duplicate", "Duplicate selected clip(s)", "Editing", {ImGuiKey_D, true, false, false}},
        {"select.all", "Select all clips", "Selection", {ImGuiKey_A, true, false, false}},
        {"edit.undo", "Undo", "History", {ImGuiKey_Z, true, false, false}},
        {"edit.redo", "Redo", "History", {ImGuiKey_Z, true, true, false}},
        {"edit.redo_alt", "Redo (alternate)", "History", {ImGuiKey_Y, true, false, false}},
        {"nav.step_back", "Step playhead -1 frame", "Navigation", {ImGuiKey_LeftArrow}},
        {"nav.step_fwd", "Step playhead +1 frame", "Navigation", {ImGuiKey_RightArrow}},
        {"nav.home", "Jump playhead to start", "Navigation", {ImGuiKey_Home}},
        {"nav.end", "Jump playhead to end", "Navigation", {ImGuiKey_End}},
        {"nav.jump_last_edit", "Jump playhead to last split/delete/Q/E", "Navigation", {ImGuiKey_GraveAccent}},
        {"view.zoom_in", "Zoom timeline in", "Timeline View", {ImGuiKey_Equal}},
        {"view.zoom_out", "Zoom timeline out", "Timeline View", {ImGuiKey_Minus}},
        {"view.preview_fullscreen", "Toggle Preview Fullscreen", "Preview", {ImGuiKey_F, true, false, false}},
        {"select.clear", "Deselect clips", "Selection", {ImGuiKey_Escape}},
        {"app.quit", "Exit Splice", "Application", {ImGuiKey_Q, true, false, false}},
    };
}

bool KeybindingManager::load_from_file(const std::string& path) {
    config_path_ = path;
    std::ifstream in(path);
    if (!in.is_open()) {
        return false;
    }

    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string id = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);
        for (auto& e : entries_) {
            if (e.action_id == id) {
                e.chord = parse_chord(val);
                break;
            }
        }
    }
    status_message_ = "Loaded " + path;
    return true;
}

bool KeybindingManager::save_to_file(const std::string& path) const {
    std::ofstream out(path);
    if (!out.is_open()) {
        return false;
    }
    out << "# Splice keyboard shortcuts (auto-generated)\n";
    for (const auto& e : entries_) {
        out << e.action_id << '=' << format_chord(e.chord) << '\n';
    }
    return true;
}

const KeybindingEntry* KeybindingManager::find(std::string_view action_id) const noexcept {
    for (const auto& e : entries_) {
        if (e.action_id == action_id) return &e;
    }
    return nullptr;
}

std::string KeybindingManager::format_chord(const KeyChord& chord) const {
    if (chord.key == ImGuiKey_None) {
        return "Unbound";
    }
    std::string out;
    if (chord.ctrl) out += "Ctrl+";
    if (chord.shift) out += "Shift+";
    if (chord.alt) out += "Alt+";
    const char* name = ImGui::GetKeyName(chord.key);
    out += name ? name : "Unknown";
    return out;
}

std::string KeybindingManager::format_action_shortcut(std::string_view action_id) const {
    const auto* e = find(action_id);
    return e ? format_chord(e->chord) : "";
}

bool KeybindingManager::is_action_pressed(std::string_view action_id, bool repeat) const {
    if (!rebinding_action_id_.empty()) {
        return false;
    }
    const auto* e = find(action_id);
    if (!e || e->chord.key == ImGuiKey_None) {
        return false;
    }
    const ImGuiIO& io = ImGui::GetIO();
    if (io.KeyCtrl != e->chord.ctrl || io.KeyAlt != e->chord.alt) {
        return false;
    }
    // Allow Shift to be used for coarse stepping on arrow keys without breaking exact match
    if (e->chord.shift && !io.KeyShift) {
        return false;
    }
    if (!e->chord.shift && io.KeyShift &&
        action_id != "nav.step_back" && action_id != "nav.step_fwd") {
        return false;
    }
    return ImGui::IsKeyPressed(e->chord.key, repeat);
}

void KeybindingManager::draw_panel(bool* p_open) {
    if (p_open && !*p_open) {
        return;
    }
    if (!ImGui::Begin("Shortcuts", p_open)) {
        ImGui::End();
        return;
    }

    if (ImGui::SmallButton("Save Config")) {
        if (save_to_file(config_path_)) {
            status_message_ = "Saved to " + config_path_;
        } else {
            status_message_ = "Failed to save " + config_path_;
        }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Reload")) {
        load_from_file(config_path_);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset Defaults")) {
        reset_defaults();
        rebinding_action_id_.clear();
        status_message_ = "Defaults restored (click Save Config to persist).";
    }
    if (!status_message_.empty()) {
        ImGui::SameLine(0.0f, 12.0f);
        ImGui::TextDisabled("%s", status_message_.c_str());
    }

    // Handle active key capture
    if (!rebinding_action_id_.empty()) {
        ImGui::Separator();
        ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.28f, 1.0f),
                           "Press any key combination for '%s' (Esc to cancel)...",
                           rebinding_action_id_.c_str());
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            rebinding_action_id_.clear();
            status_message_ = "Rebind cancelled.";
        } else {
            const ImGuiIO& io = ImGui::GetIO();
            for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k) {
                const auto key = static_cast<ImGuiKey>(k);
                if (is_modifier_key(key)) continue;
                if (ImGui::IsKeyPressed(key, false)) {
                    KeyChord chord{key, io.KeyCtrl, io.KeyShift, io.KeyAlt};
                    for (auto& e : entries_) {
                        if (e.action_id == rebinding_action_id_) {
                            e.chord = chord;
                            break;
                        }
                    }
                    save_to_file(config_path_);
                    status_message_ = "Bound " + rebinding_action_id_ + " -> " + format_chord(chord);
                    rebinding_action_id_.clear();
                    break;
                }
            }
        }
    }

    ImGui::Separator();
    if (ImGui::BeginTable("##shortcuts_table", 4,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                              ImGuiTableFlags_ScrollY)) {
        ImGui::TableSetupColumn("Category", ImGuiTableColumnFlags_WidthFixed, 100.0f);
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Shortcut", ImGuiTableColumnFlags_WidthFixed, 130.0f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 76.0f);
        ImGui::TableHeadersRow();

        for (auto& e : entries_) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextDisabled("%s", e.category.c_str());

            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%s", e.label.c_str());

            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%s", format_chord(e.chord).c_str());

            ImGui::TableSetColumnIndex(3);
            ImGui::PushID(e.action_id.c_str());
            const bool is_cap = (rebinding_action_id_ == e.action_id);
            if (ImGui::SmallButton(is_cap ? "Press..." : "Rebind")) {
                rebinding_action_id_ = is_cap ? "" : e.action_id;
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    ImGui::End();
}

} // namespace splice::ui
