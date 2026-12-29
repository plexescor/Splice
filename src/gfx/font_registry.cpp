#include "gfx/font_registry.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_set>

#define STB_TRUETYPE_IMPLEMENTATION
#include <imstb_truetype.h>

namespace splice::gfx {

namespace {

std::vector<uint8_t> read_font_bytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return {};
    const auto sz = in.tellg();
    if (sz <= 0) return {};
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    in.read(reinterpret_cast<char*>(buf.data()), sz);
    return buf;
}

void blend_px(std::vector<uint8_t>& rgba, int w, int h, int x, int y,
              uint8_t r, uint8_t g, uint8_t b, float a) {
    if (x < 0 || y < 0 || x >= w || y >= h || a <= 0.0f) return;
    a = std::clamp(a, 0.0f, 1.0f);
    const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
    const float da = static_cast<float>(rgba[idx + 3]) / 255.0f;
    const float oa = a + da * (1.0f - a);
    if (oa > 1e-6f) {
        const float dr = static_cast<float>(rgba[idx + 0]) / 255.0f;
        const float dg = static_cast<float>(rgba[idx + 1]) / 255.0f;
        const float db = static_cast<float>(rgba[idx + 2]) / 255.0f;
        rgba[idx + 0] = static_cast<uint8_t>(std::clamp(((r / 255.0f) * a + dr * da * (1.0f - a)) / oa * 255.0f, 0.0f, 255.0f));
        rgba[idx + 1] = static_cast<uint8_t>(std::clamp(((g / 255.0f) * a + dg * da * (1.0f - a)) / oa * 255.0f, 0.0f, 255.0f));
        rgba[idx + 2] = static_cast<uint8_t>(std::clamp(((b / 255.0f) * a + db * da * (1.0f - a)) / oa * 255.0f, 0.0f, 255.0f));
    }
    rgba[idx + 3] = static_cast<uint8_t>(std::clamp(oa * 255.0f, 0.0f, 255.0f));
}

void fill_rounded_rect(std::vector<uint8_t>& rgba, int w, int h,
                       int x0, int y0, int x1, int y1, int rad,
                       const float col[4]) {
    const uint8_t cr = static_cast<uint8_t>(std::clamp(col[0] * 255.0f, 0.0f, 255.0f));
    const uint8_t cg = static_cast<uint8_t>(std::clamp(col[1] * 255.0f, 0.0f, 255.0f));
    const uint8_t cb = static_cast<uint8_t>(std::clamp(col[2] * 255.0f, 0.0f, 255.0f));
    const float ca = std::clamp(col[3], 0.0f, 1.0f);
    const float cx = (x0 + x1) * 0.5f;
    const float cy = (y0 + y1) * 0.5f;
    const float hx = std::max(0.0f, (x1 - x0) * 0.5f - rad);
    const float hy = std::max(0.0f, (y1 - y0) * 0.5f - rad);
    for (int y = std::max(0, y0 - 1); y < std::min(h, y1 + 1); ++y) {
        for (int x = std::max(0, x0 - 1); x < std::min(w, x1 + 1); ++x) {
            const float qx = std::abs(x - cx) - hx;
            const float qy = std::abs(y - cy) - hy;
            const float d = std::sqrt(std::max(qx, 0.0f) * std::max(qx, 0.0f) +
                                      std::max(qy, 0.0f) * std::max(qy, 0.0f)) +
                            std::min(std::max(qx, qy), 0.0f) - rad;
            if (d < 0.5f) {
                const float cov = std::clamp(0.5f - d, 0.0f, 1.0f);
                blend_px(rgba, w, h, x, y, cr, cg, cb, ca * cov);
            }
        }
    }
}

int measure_text_width(const stbtt_fontinfo& fi, const std::string& text, float scale) {
    float x = 0.0f;
    for (size_t i = 0; i < text.size(); ++i) {
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&fi, static_cast<unsigned char>(text[i]), &adv, &lsb);
        x += adv * scale;
        if (i + 1 < text.size()) {
            x += stbtt_GetCodepointKernAdvance(&fi, static_cast<unsigned char>(text[i]),
                                               static_cast<unsigned char>(text[i + 1])) * scale;
        }
    }
    return static_cast<int>(std::ceil(x));
}

void draw_text_line(std::vector<uint8_t>& rgba, int w, int h,
                    const stbtt_fontinfo& fi, const std::string& text,
                    float pixel_size, int start_x, int baseline_y, const float col[4]) {
    if (text.empty()) return;
    const float scale = stbtt_ScaleForPixelHeight(&fi, pixel_size);
    const uint8_t cr = static_cast<uint8_t>(std::clamp(col[0] * 255.0f, 0.0f, 255.0f));
    const uint8_t cg = static_cast<uint8_t>(std::clamp(col[1] * 255.0f, 0.0f, 255.0f));
    const uint8_t cb = static_cast<uint8_t>(std::clamp(col[2] * 255.0f, 0.0f, 255.0f));
    const float ca = std::clamp(col[3], 0.0f, 1.0f);

    float pen_x = static_cast<float>(start_x);
    for (size_t i = 0; i < text.size(); ++i) {
        const int cp = static_cast<unsigned char>(text[i]);
        int gw = 0, gh = 0, ox = 0, oy = 0;
        unsigned char* bmp = stbtt_GetCodepointBitmap(&fi, 0.0f, scale, cp, &gw, &gh, &ox, &oy);
        if (bmp) {
            const int gx0 = static_cast<int>(std::round(pen_x)) + ox;
            const int gy0 = baseline_y + oy;
            for (int y = 0; y < gh; ++y) {
                for (int x = 0; x < gw; ++x) {
                    const float cov = static_cast<float>(bmp[y * gw + x]) / 255.0f;
                    if (cov > 0.0f) {
                        blend_px(rgba, w, h, gx0 + x, gy0 + y, cr, cg, cb, ca * cov);
                    }
                }
            }
            stbtt_FreeBitmap(bmp, nullptr);
        }
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&fi, cp, &adv, &lsb);
        pen_x += adv * scale;
        if (i + 1 < text.size()) {
            pen_x += stbtt_GetCodepointKernAdvance(&fi, cp, static_cast<unsigned char>(text[i + 1])) * scale;
        }
    }
}

} // namespace

void FontRegistry::scan(const std::string& bundled_font_dir) {
    fonts_.clear();
    std::unordered_set<std::string> seen;

    auto add_font = [&](const std::filesystem::path& p, bool bundled) {
        std::string stem = p.stem().string();
        if (bundled) {
            if (stem == "NotoSans-Bold") stem = "Noto Sans Bold (Bundled)";
            else if (stem == "NotoSans-Regular") stem = "Noto Sans (Bundled)";
            else stem += " (Bundled)";
        }
        if (seen.insert(stem).second) {
            fonts_.push_back({stem, p.string(), bundled});
        }
    };

    std::error_code ec;
    // 1. Only a couple of bundled fonts inside assets/fonts/
    if (std::filesystem::exists(bundled_font_dir, ec)) {
        std::vector<std::filesystem::path> bundled_list;
        for (const auto& e : std::filesystem::directory_iterator(bundled_font_dir, ec)) {
            const auto ext = e.path().extension().string();
            if (e.is_regular_file(ec) && (ext == ".ttf" || ext == ".otf")) {
                bundled_list.push_back(e.path());
            }
        }
        std::sort(bundled_list.begin(), bundled_list.end());
        for (const auto& p : bundled_list) add_font(p, true);
    }

    // 2. Fetch the rest dynamically from system font directories
    std::vector<std::string> roots = {"/usr/share/fonts", "/usr/local/share/fonts"};
    if (const char* home = std::getenv("HOME")) {
        roots.push_back(std::string(home) + "/.local/share/fonts");
    }

    std::vector<std::filesystem::path> sys_fonts;
    for (const auto& root : roots) {
        if (!std::filesystem::exists(root, ec)) continue;
        for (const auto& e : std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (!e.is_regular_file(ec)) continue;
            const auto ext = e.path().extension().string();
            if (ext == ".ttf" || ext == ".otf") {
                const std::string s = e.path().stem().string();
                // Skip obscure/icon fonts to keep the dropdown crisp & usable
                if (s.find("Icon") != std::string::npos || s.find("Symbols") != std::string::npos ||
                    s.find("devicons") != std::string::npos || s.find("octicons") != std::string::npos ||
                    s.find("pomicons") != std::string::npos) {
                    continue;
                }
                sys_fonts.push_back(e.path());
            }
        }
    }
    std::sort(sys_fonts.begin(), sys_fonts.end(), [](const auto& a, const auto& b) {
        return a.stem().string() < b.stem().string();
    });
    for (const auto& p : sys_fonts) {
        if (fonts_.size() >= 180) break; // keep UI dropdown snappy
        add_font(p, false);
    }
}

std::string FontRegistry::resolve_path(const std::string& display_name) const {
    for (const auto& f : fonts_) {
        if (f.display_name == display_name) return f.path;
    }
    if (!fonts_.empty()) return fonts_.front().path;
    return {};
}

bool FontRegistry::render_generator_rgba(const core::Clip& clip, int width, int height,
                                         std::vector<uint8_t>& out_rgba) const {
    if (width <= 0 || height <= 0) return false;
    out_rgba.assign(static_cast<size_t>(width) * height * 4, 0);

    const auto& tp = clip.text_props;
    if (clip.kind == core::ClipKind::SolidColor) {
        const uint8_t cr = static_cast<uint8_t>(std::clamp(tp.bg_color[0] * 255.0f, 0.0f, 255.0f));
        const uint8_t cg = static_cast<uint8_t>(std::clamp(tp.bg_color[1] * 255.0f, 0.0f, 255.0f));
        const uint8_t cb = static_cast<uint8_t>(std::clamp(tp.bg_color[2] * 255.0f, 0.0f, 255.0f));
        const uint8_t ca = static_cast<uint8_t>(std::clamp(tp.bg_color[3] * 255.0f, 0.0f, 255.0f));
        for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
            out_rgba[i * 4 + 0] = cr;
            out_rgba[i * 4 + 1] = cg;
            out_rgba[i * 4 + 2] = cb;
            out_rgba[i * 4 + 3] = ca;
        }
        return true;
    }

    const std::string font_path = resolve_path(tp.font_name);
    if (font_path.empty()) return false;
    const auto font_bytes = read_font_bytes(font_path);
    if (font_bytes.empty()) return false;

    stbtt_fontinfo fi{};
    if (!stbtt_InitFont(&fi, font_bytes.data(), stbtt_GetFontOffsetForIndex(font_bytes.data(), 0))) {
        return false;
    }

    const float px_size = std::clamp(tp.font_size, 12.0f, 360.0f);
    const float scale = stbtt_ScaleForPixelHeight(&fi, px_size);
    int ascent = 0, descent = 0, line_gap = 0;
    stbtt_GetFontVMetrics(&fi, &ascent, &descent, &line_gap);

    if (clip.kind == core::ClipKind::Title) {
        const int tw = measure_text_width(fi, tp.text, scale);
        const int th = static_cast<int>(std::ceil((ascent - descent) * scale));
        const int tx = (width - tw) / 2;
        const int ty = (height - th) / 2;
        const int baseline = ty + static_cast<int>(ascent * scale);
        if (tp.bg_enabled) {
            fill_rounded_rect(out_rgba, width, height,
                              tx - 32, ty - 18, tx + tw + 32, ty + th + 18,
                              14, tp.bg_color);
        }
        draw_text_line(out_rgba, width, height, fi, tp.text, px_size, tx, baseline, tp.color);
        return true;
    }

    if (clip.kind == core::ClipKind::LowerThird) {
        const float sub_px = std::max(14.0f, px_size * 0.56f);
        const float sub_scale = stbtt_ScaleForPixelHeight(&fi, sub_px);
        const int tw1 = measure_text_width(fi, tp.text, scale);
        const int tw2 = measure_text_width(fi, tp.subtitle, sub_scale);
        const int th1 = static_cast<int>(std::ceil((ascent - descent) * scale));
        const int th2 = static_cast<int>(std::ceil((ascent - descent) * sub_scale));
        const int pad_x = 34;
        const int pad_y = 20;
        const int box_w = std::max(tw1, tw2) + pad_x * 2 + 12;
        const int box_h = th1 + th2 + pad_y * 2 + 8;
        const int bx0 = static_cast<int>(width * 0.06f);
        const int by1 = static_cast<int>(height * 0.88f);
        const int by0 = by1 - box_h;

        if (tp.bg_enabled) {
            fill_rounded_rect(out_rgba, width, height, bx0, by0, bx0 + box_w, by1, 10, tp.bg_color);
        }
        fill_rounded_rect(out_rgba, width, height, bx0, by0, bx0 + 10, by1, 4, tp.accent_color);

        const int text_x = bx0 + pad_x;
        const int base1 = by0 + pad_y + static_cast<int>(ascent * scale);
        const int base2 = by0 + pad_y + th1 + 8 + static_cast<int>(ascent * sub_scale);
        draw_text_line(out_rgba, width, height, fi, tp.text, px_size, text_x, base1, tp.color);
        const float sub_col[4] = {tp.color[0] * 0.85f, tp.color[1] * 0.85f, tp.color[2] * 0.85f, tp.color[3] * 0.9f};
        draw_text_line(out_rgba, width, height, fi, tp.subtitle, sub_px, text_x, base2, sub_col);
        return true;
    }

    return false;
}

} // namespace splice::gfx
