#pragma once

#include "core/commands.hpp"
#include "core/timeline.hpp"
#include "gfx/compute_pipeline.hpp"
#include "gfx/font_registry.hpp"
#include "ui/svg_icons.hpp"
#include "ui/timeline_panel.hpp"

namespace splice::ui {

struct PropertiesPanelResult {
    bool params_changed = false;
    bool open_graph_requested = false;
};

// Draws the context-aware DaVinci-style Properties / Inspector panel for the
// selected clip (Video, Audio, or future clip types) with linked Zoom X/Y,
// per-property SVG diamond keyframe buttons, and quick jump to Graph Editor.
PropertiesPanelResult draw_properties_panel(core::Project& project,
                                            core::CommandStack& commands,
                                            TimelineViewState& tl_state,
                                            gfx::TransformColorParams& tc,
                                            float& rotation_deg,
                                            gfx::CompositeParams& cp,
                                            const SvgIconSet* icons = nullptr,
                                            bool* p_open = nullptr,
                                            const gfx::FontRegistry* fonts = nullptr);

} // namespace splice::ui
