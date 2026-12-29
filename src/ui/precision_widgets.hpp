#pragma once

#include <imgui.h>

namespace splice::ui {

struct PrecisionSliderResult {
    bool changed = false;      // value changed this frame
    bool drag_started = false; // user started dragging (good time to capture undo snapshot)
    bool drag_ended = false;   // user finished dragging or committed typed input (commit undo!)
};

// DaVinci/Blender-style float slider:
//   - Normal drag: standard slider across [v_min, v_max]
//   - Hold Shift while dragging: 10x slower precision sliding
//   - Double-click (or Ctrl+click): unrestricted numeric input (any valid float!)
PrecisionSliderResult precision_slider_float(const char* label,
                                             float* value,
                                             float v_min,
                                             float v_max,
                                             const char* format = "%.2f");

} // namespace splice::ui
