#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

namespace splice::ui {

struct KeyChord {
    ImGuiKey key = ImGuiKey_None;
    bool ctrl = false;
    bool shift = false;
    bool alt = false;

    bool operator==(const KeyChord& o) const noexcept {
        return key == o.key && ctrl == o.ctrl && shift == o.shift && alt == o.alt;
    }
};

struct KeybindingEntry {
    std::string action_id;
    std::string label;
    std::string category;
    KeyChord chord;
};

class KeybindingManager {
public:
    KeybindingManager();

    void reset_defaults();
    bool load_from_file(const std::string& path = "splice_keybindings.cfg");
    bool save_to_file(const std::string& path = "splice_keybindings.cfg") const;

    [[nodiscard]] bool is_action_pressed(std::string_view action_id, bool repeat = false) const;
    [[nodiscard]] const KeybindingEntry* find(std::string_view action_id) const noexcept;
    [[nodiscard]] std::string format_chord(const KeyChord& chord) const;
    [[nodiscard]] std::string format_action_shortcut(std::string_view action_id) const;
    [[nodiscard]] const std::vector<KeybindingEntry>& entries() const noexcept { return entries_; }

    // Renders the dockable Keyboard Shortcuts / Rebind panel documenting every
    // action and allowing live key capture & persistence to splice_keybindings.cfg.
    void draw_panel(bool* p_open = nullptr);

private:
    std::vector<KeybindingEntry> entries_;
    std::string rebinding_action_id_;
    std::string status_message_;
    std::string config_path_ = "splice_keybindings.cfg";
};

} // namespace splice::ui
