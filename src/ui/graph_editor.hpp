#pragma once

#include "core/commands.hpp"
#include "core/timeline.hpp"
#include "ui/timeline_panel.hpp"

namespace splice::ui {

// Draws the dockable Graph Editor panel showing keyframe curves, draggable
// keyframes, and draggable cubic bezier tangent handles for the selected clip.
void draw_graph_editor_panel(core::Project& project,
                             core::CommandStack& commands,
                             TimelineViewState& tl_state);

} // namespace splice::ui
