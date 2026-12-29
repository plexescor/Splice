#include "ui/theme.hpp"

#include <array>
#include <filesystem>
#include <print>

#include <imgui.h>

namespace splice::ui {

void apply_splice_theme() {
    ImGuiIO& io = ImGui::GetIO();

    constexpr std::array<const char*, 3> kFontCandidates = {
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
    };

    bool loaded_font = false;
    for (const char* path : kFontCandidates) {
        if (std::filesystem::exists(path)) {
            if (io.Fonts->AddFontFromFileTTF(path, 16.0f)) {
                std::println("[ui] Loaded font: {}", path);
                loaded_font = true;
                break;
            }
        }
    }
    if (!loaded_font) {
        io.Fonts->AddFontDefault();
        std::println("[ui] Using ImGui default font (no system TTF candidate found)");
    }

    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowPadding = ImVec2(10.0f, 10.0f);
    s.FramePadding = ImVec2(8.0f, 5.0f);
    s.ItemSpacing = ImVec2(8.0f, 6.0f);
    s.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
    s.IndentSpacing = 18.0f;
    s.ScrollbarSize = 12.0f;
    s.GrabMinSize = 10.0f;

    s.WindowRounding = 6.0f;
    s.ChildRounding = 5.0f;
    s.FrameRounding = 4.0f;
    s.PopupRounding = 5.0f;
    s.ScrollbarRounding = 6.0f;
    s.GrabRounding = 4.0f;
    s.TabRounding = 5.0f;

    s.WindowBorderSize = 1.0f;
    s.ChildBorderSize = 1.0f;
    s.FrameBorderSize = 0.0f;
    s.TabBorderSize = 0.0f;

    // Splice custom palette: obsidian base, slate panels, crisp cyan-teal & amber accents
    ImVec4* c = s.Colors;
    const ImVec4 bg_deep(0.055f, 0.067f, 0.086f, 1.00f);
    const ImVec4 bg_panel(0.086f, 0.106f, 0.137f, 1.00f);
    const ImVec4 bg_elevated(0.122f, 0.149f, 0.192f, 1.00f);
    const ImVec4 border(0.180f, 0.220f, 0.278f, 1.00f);
    const ImVec4 text_main(0.902f, 0.925f, 0.953f, 1.00f);
    const ImVec4 text_dim(0.545f, 0.600f, 0.678f, 1.00f);
    const ImVec4 accent(0.176f, 0.659f, 0.722f, 1.00f);
    const ImVec4 accent_hi(0.243f, 0.761f, 0.824f, 1.00f);
    const ImVec4 accent_dim(0.129f, 0.431f, 0.478f, 1.00f);
    const ImVec4 amber(0.886f, 0.604f, 0.227f, 1.00f);

    c[ImGuiCol_Text] = text_main;
    c[ImGuiCol_TextDisabled] = text_dim;
    c[ImGuiCol_WindowBg] = bg_panel;
    c[ImGuiCol_ChildBg] = bg_deep;
    c[ImGuiCol_PopupBg] = ImVec4(0.098f, 0.118f, 0.153f, 0.98f);
    c[ImGuiCol_Border] = border;
    c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);

    c[ImGuiCol_FrameBg] = bg_deep;
    c[ImGuiCol_FrameBgHovered] = bg_elevated;
    c[ImGuiCol_FrameBgActive] = ImVec4(0.145f, 0.180f, 0.231f, 1.00f);

    c[ImGuiCol_TitleBg] = bg_deep;
    c[ImGuiCol_TitleBgActive] = ImVec4(0.075f, 0.094f, 0.122f, 1.00f);
    c[ImGuiCol_TitleBgCollapsed] = bg_deep;
    c[ImGuiCol_MenuBarBg] = bg_deep;

    c[ImGuiCol_ScrollbarBg] = bg_deep;
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.200f, 0.243f, 0.306f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered] = accent_dim;
    c[ImGuiCol_ScrollbarGrabActive] = accent;

    c[ImGuiCol_CheckMark] = accent_hi;
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = accent_hi;

    c[ImGuiCol_Button] = bg_elevated;
    c[ImGuiCol_ButtonHovered] = accent_dim;
    c[ImGuiCol_ButtonActive] = accent;

    c[ImGuiCol_Header] = ImVec4(0.145f, 0.180f, 0.231f, 1.00f);
    c[ImGuiCol_HeaderHovered] = accent_dim;
    c[ImGuiCol_HeaderActive] = accent;

    c[ImGuiCol_Separator] = border;
    c[ImGuiCol_SeparatorHovered] = accent_dim;
    c[ImGuiCol_SeparatorActive] = accent;

    c[ImGuiCol_ResizeGrip] = ImVec4(0.176f, 0.659f, 0.722f, 0.20f);
    c[ImGuiCol_ResizeGripHovered] = ImVec4(0.176f, 0.659f, 0.722f, 0.60f);
    c[ImGuiCol_ResizeGripActive] = accent_hi;

    c[ImGuiCol_Tab] = bg_deep;
    c[ImGuiCol_TabHovered] = bg_elevated;
    c[ImGuiCol_TabSelected] = bg_elevated;
    c[ImGuiCol_TabSelectedOverline] = accent_hi;
    c[ImGuiCol_TabDimmed] = bg_deep;
    c[ImGuiCol_TabDimmedSelected] = bg_panel;

    c[ImGuiCol_DockingPreview] = ImVec4(0.176f, 0.659f, 0.722f, 0.35f);
    c[ImGuiCol_DockingEmptyBg] = bg_deep;

    c[ImGuiCol_PlotLines] = accent_hi;
    c[ImGuiCol_PlotLinesHovered] = amber;
    c[ImGuiCol_PlotHistogram] = amber;
}

} // namespace splice::ui
