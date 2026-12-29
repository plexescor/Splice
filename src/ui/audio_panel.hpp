#pragma once

#include "core/commands.hpp"
#include "core/timeline.hpp"
#include "ui/timeline_panel.hpp"

namespace splice::ui {

// Draws the dedicated dockable Audio Mixer & Tools panel:
// Master volume, per-track Volume / Mute / Solo strips, and quick Fade presets.
void draw_audio_panel(core::Project& project,
                      core::CommandStack& commands,
                      TimelineViewState& tl_state,
                      float& master_volume,
                      bool* p_open);

} // namespace splice::ui
