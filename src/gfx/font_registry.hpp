#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/timeline.hpp"

namespace splice::gfx {

struct FontEntry {
    std::string display_name;
    std::string path;
    bool bundled = false;
};

// Discovers the 2 bundled fonts in assets/fonts/ plus all system .ttf/.otf fonts,
// and rasterizes Title / LowerThird / SolidColor generator clips to RGBA8 using
// Dear ImGui's bundled stb_truetype (zero external dependencies).
class FontRegistry {
public:
    void scan(const std::string& bundled_font_dir);
    [[nodiscard]] const std::vector<FontEntry>& fonts() const noexcept { return fonts_; }
    [[nodiscard]] std::string resolve_path(const std::string& display_name) const;

    // Rasterizes a generator clip (Title / LowerThird / SolidColor) at (width x height) RGBA8.
    bool render_generator_rgba(const core::Clip& clip, int width, int height,
                               std::vector<uint8_t>& out_rgba) const;

private:
    std::vector<FontEntry> fonts_;
};

} // namespace splice::gfx
