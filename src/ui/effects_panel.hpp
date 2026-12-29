#pragma once

#include <cstdint>

#include "core/commands.hpp"
#include "core/timeline.hpp"
#include "ui/timeline_panel.hpp"

namespace splice::ui {

enum class EffectDragType : uint8_t {
    Generator = 0,  // sub_id = core::ClipKind
    Transition = 1, // sub_id = core::TransitionKind
    VideoFx = 2,    // sub_id: 0=Soft Blur, 1=Vignette, 2=Black & White, 3=Vivid Color
};

struct EffectDragPayload {
    EffectDragType type = EffectDragType::Generator;
    uint8_t sub_id = 0;
    char label[48]{};
};

// Draws the dockable Effects panel: Titles/Generators (Basic Title, Lower Third,
// Solid Color), Video Transitions (Cross Dissolve, Dip to Black/White), and
// quick Video Effects / Color presets. All items support drag-and-drop onto the Timeline.
bool draw_effects_panel(core::Project& project,
                        core::CommandStack& commands,
                        TimelineViewState& tl_state,
                        bool* p_open);

} // namespace splice::ui
