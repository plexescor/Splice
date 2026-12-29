#include "ui/svg_icons.hpp"
#include "embedded_svgs.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <print>
#include <sstream>

namespace splice::ui {

namespace {

struct Vec2 {
    float x = 0.0f;
    float y = 0.0f;
};

struct ShapeStyle {
    bool has_stroke = true;
    bool has_fill = false;
    float stroke_width = 2.0f;
};

float dist_to_segment(Vec2 p, Vec2 a, Vec2 b) noexcept {
    const float abx = b.x - a.x;
    const float aby = b.y - a.y;
    const float len2 = abx * abx + aby * aby;
    if (len2 < 1e-8f) {
        const float dx = p.x - a.x;
        const float dy = p.y - a.y;
        return std::sqrt(dx * dx + dy * dy);
    }
    const float t = std::clamp(((p.x - a.x) * abx + (p.y - a.y) * aby) / len2, 0.0f, 1.0f);
    const float cx = a.x + t * abx;
    const float cy = a.y + t * aby;
    const float dx = p.x - cx;
    const float dy = p.y - cy;
    return std::sqrt(dx * dx + dy * dy);
}

float sd_rounded_rect(Vec2 p, float x, float y, float w, float h, float r) noexcept {
    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    const float hx = std::max(0.0f, w * 0.5f - r);
    const float hy = std::max(0.0f, h * 0.5f - r);
    const float qx = std::abs(p.x - cx) - hx;
    const float qy = std::abs(p.y - cy) - hy;
    const float ox = std::max(qx, 0.0f);
    const float oy = std::max(qy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
}

bool point_in_polygon(Vec2 p, const std::vector<Vec2>& poly) noexcept {
    bool inside = false;
    const size_t n = poly.size();
    for (size_t i = 0, j = n - 1; i < n; j = i++) {
        const Vec2& a = poly[i];
        const Vec2& b = poly[j];
        if (((a.y > p.y) != (b.y > p.y)) &&
            (p.x < (b.x - a.x) * (p.y - a.y) / ((b.y - a.y) + 1e-12f) + a.x)) {
            inside = !inside;
        }
    }
    return inside;
}

std::string get_attr(const std::string& tag, const std::string& attr) {
    const std::string key = attr + "=";
    size_t pos = 0;
    while ((pos = tag.find(key, pos)) != std::string::npos) {
        if (pos > 0 && !std::isspace(static_cast<unsigned char>(tag[pos - 1]))) {
            pos += key.size();
            continue;
        }
        pos += key.size();
        if (pos >= tag.size()) return "";
        const char q = tag[pos];
        if (q != '"' && q != '\'') return "";
        const size_t end = tag.find(q, pos + 1);
        if (end == std::string::npos) return "";
        return tag.substr(pos + 1, end - pos - 1);
    }
    return "";
}

float get_attr_f(const std::string& tag, const std::string& attr, float def = 0.0f) {
    const std::string s = get_attr(tag, attr);
    if (s.empty()) return def;
    try {
        return std::stof(s);
    } catch (...) {
        return def;
    }
}

std::vector<float> parse_floats(const std::string& s) {
    std::vector<float> out;
    std::string cleaned;
    cleaned.reserve(s.size());
    for (char c : s) {
        cleaned.push_back((c == ',' || c == '\t' || c == '\n' || c == '\r') ? ' ' : c);
    }
    std::istringstream ss(cleaned);
    float v = 0.0f;
    while (ss >> v) out.push_back(v);
    return out;
}

std::vector<Vec2> parse_points(const std::string& s) {
    const auto vals = parse_floats(s);
    std::vector<Vec2> pts;
    for (size_t i = 0; i + 1 < vals.size(); i += 2) {
        pts.push_back({vals[i], vals[i + 1]});
    }
    return pts;
}

std::vector<Vec2> parse_path_polyline(const std::string& d, bool& out_closed) {
    std::vector<Vec2> pts;
    out_closed = false;
    Vec2 cur{};
    size_t i = 0;
    char cmd = 'M';

    auto skip = [&]() {
        while (i < d.size() && (std::isspace(static_cast<unsigned char>(d[i])) || d[i] == ',')) ++i;
    };
    auto read_num = [&]() -> float {
        skip();
        size_t start = i;
        while (i < d.size() && (std::isdigit(static_cast<unsigned char>(d[i])) ||
                                d[i] == '.' || d[i] == '-' || d[i] == '+' || d[i] == 'e' || d[i] == 'E')) {
            ++i;
        }
        return std::stof(d.substr(start, i - start));
    };

    while (i < d.size()) {
        skip();
        if (i >= d.size()) break;
        if (std::isalpha(static_cast<unsigned char>(d[i]))) {
            cmd = d[i++];
        }
        if (cmd == 'M' || cmd == 'L') {
            cur.x = read_num();
            cur.y = read_num();
            pts.push_back(cur);
            if (cmd == 'M') cmd = 'L';
        } else if (cmd == 'H') {
            cur.x = read_num();
            pts.push_back(cur);
        } else if (cmd == 'V') {
            cur.y = read_num();
            pts.push_back(cur);
        } else if (cmd == 'Z' || cmd == 'z') {
            out_closed = true;
            break;
        } else {
            ++i;
        }
    }
    return pts;
}

ShapeStyle parse_style(const std::string& tag, const ShapeStyle& root) {
    ShapeStyle s = root;
    const std::string fill = get_attr(tag, "fill");
    if (!fill.empty()) s.has_fill = (fill != "none");
    const std::string stroke = get_attr(tag, "stroke");
    if (!stroke.empty()) s.has_stroke = (stroke != "none");
    const std::string sw = get_attr(tag, "stroke-width");
    if (!sw.empty()) {
        try {
            s.stroke_width = std::stof(sw);
        } catch (...) {}
    }
    return s;
}

void rasterize_svg(const std::string& svg_text, uint32_t size, std::vector<uint8_t>& out_rgba) {
    out_rgba.assign(static_cast<size_t>(size) * size * 4, 0);

    float vb_w = 24.0f;
    float vb_h = 24.0f;
    ShapeStyle root_style{};

    std::vector<float> alpha_buf(static_cast<size_t>(size) * size, 0.0f);
    const float aa = 24.0f / static_cast<float>(size);

    auto blend_alpha = [&](uint32_t px, uint32_t py, float a) {
        if (a <= 0.0f) return;
        float& dst = alpha_buf[static_cast<size_t>(py) * size + px];
        dst = std::max(dst, std::clamp(a, 0.0f, 1.0f));
    };

    auto cov_stroke = [&](float d, float sw) {
        return std::clamp(0.5f - (d - sw * 0.5f) / aa, 0.0f, 1.0f);
    };

    auto cov_fill = [&](float sd) {
        return std::clamp(0.5f - sd / aa, 0.0f, 1.0f);
    };

    auto draw_poly = [&](const std::vector<Vec2>& pts, bool closed, const ShapeStyle& st) {
        if (pts.size() < 2) return;
        for (uint32_t py = 0; py < size; ++py) {
            const float sy = (static_cast<float>(py) + 0.5f) / size * vb_h;
            for (uint32_t px = 0; px < size; ++px) {
                const Vec2 p{(static_cast<float>(px) + 0.5f) / size * vb_w, sy};
                float min_d = 1e9f;
                const size_t segs = closed ? pts.size() : (pts.size() - 1);
                for (size_t i = 0; i < segs; ++i) {
                    min_d = std::min(min_d, dist_to_segment(p, pts[i], pts[(i + 1) % pts.size()]));
                }
                if (st.has_stroke) {
                    blend_alpha(px, py, cov_stroke(min_d, st.stroke_width));
                }
                if (st.has_fill && closed) {
                    const bool inside = point_in_polygon(p, pts);
                    blend_alpha(px, py, cov_fill(inside ? -min_d : min_d));
                }
            }
        }
    };

    size_t pos = 0;
    while ((pos = svg_text.find('<', pos)) != std::string::npos) {
        const size_t end = svg_text.find('>', pos);
        if (end == std::string::npos) break;
        const std::string tag = svg_text.substr(pos + 1, end - pos - 1);
        pos = end + 1;
        if (tag.empty() || tag[0] == '/' || tag[0] == '?') continue;

        size_t name_end = 0;
        while (name_end < tag.size() && !std::isspace(static_cast<unsigned char>(tag[name_end])) &&
               tag[name_end] != '/') {
            ++name_end;
        }
        const std::string name = tag.substr(0, name_end);

        if (name == "svg") {
            const std::string vb = get_attr(tag, "viewBox");
            if (!vb.empty()) {
                const auto v = parse_floats(vb);
                if (v.size() >= 4 && v[2] > 0.0f && v[3] > 0.0f) {
                    vb_w = v[2];
                    vb_h = v[3];
                }
            }
            root_style = parse_style(tag, root_style);
        } else if (name == "line") {
            const ShapeStyle st = parse_style(tag, root_style);
            draw_poly({{get_attr_f(tag, "x1"), get_attr_f(tag, "y1")},
                       {get_attr_f(tag, "x2"), get_attr_f(tag, "y2")}},
                      false, st);
        } else if (name == "rect") {
            const ShapeStyle st = parse_style(tag, root_style);
            const float x = get_attr_f(tag, "x");
            const float y = get_attr_f(tag, "y");
            const float w = get_attr_f(tag, "width");
            const float h = get_attr_f(tag, "height");
            const float r = get_attr_f(tag, "rx");
            for (uint32_t py = 0; py < size; ++py) {
                const float sy = (static_cast<float>(py) + 0.5f) / size * vb_h;
                for (uint32_t px = 0; px < size; ++px) {
                    const Vec2 p{(static_cast<float>(px) + 0.5f) / size * vb_w, sy};
                    const float sd = sd_rounded_rect(p, x, y, w, h, r);
                    if (st.has_fill) blend_alpha(px, py, cov_fill(sd));
                    if (st.has_stroke) blend_alpha(px, py, cov_stroke(std::abs(sd), st.stroke_width));
                }
            }
        } else if (name == "circle") {
            const ShapeStyle st = parse_style(tag, root_style);
            const Vec2 c{get_attr_f(tag, "cx"), get_attr_f(tag, "cy")};
            const float r = get_attr_f(tag, "r");
            for (uint32_t py = 0; py < size; ++py) {
                const float sy = (static_cast<float>(py) + 0.5f) / size * vb_h;
                for (uint32_t px = 0; px < size; ++px) {
                    const float dx = (static_cast<float>(px) + 0.5f) / size * vb_w - c.x;
                    const float dy = sy - c.y;
                    const float sd = std::sqrt(dx * dx + dy * dy) - r;
                    if (st.has_fill) blend_alpha(px, py, cov_fill(sd));
                    if (st.has_stroke) blend_alpha(px, py, cov_stroke(std::abs(sd), st.stroke_width));
                }
            }
        } else if (name == "polyline") {
            draw_poly(parse_points(get_attr(tag, "points")), false, parse_style(tag, root_style));
        } else if (name == "polygon") {
            draw_poly(parse_points(get_attr(tag, "points")), true, parse_style(tag, root_style));
        } else if (name == "path") {
            bool closed = false;
            const auto pts = parse_path_polyline(get_attr(tag, "d"), closed);
            draw_poly(pts, closed, parse_style(tag, root_style));
        }
    }

    for (size_t i = 0; i < alpha_buf.size(); ++i) {
        const uint8_t a = static_cast<uint8_t>(std::clamp(alpha_buf[i] * 255.0f, 0.0f, 255.0f));
        out_rgba[i * 4 + 0] = 255;
        out_rgba[i * 4 + 1] = 255;
        out_rgba[i * 4 + 2] = 255;
        out_rgba[i * 4 + 3] = a;
    }
}

struct ColorRGBA {
    float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
};

struct GradStop {
    float offset = 0.0f;
    ColorRGBA col;
};

struct LinearGrad {
    float x1 = 0.0f, y1 = 0.0f, x2 = 1.0f, y2 = 0.0f;
    std::vector<GradStop> stops;
};

bool parse_hex_color(const std::string& s, ColorRGBA& out) {
    if (s.size() != 7 || s[0] != '#') return false;
    auto hx = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    const int r1 = hx(s[1]), r2 = hx(s[2]);
    const int g1 = hx(s[3]), g2 = hx(s[4]);
    const int b1 = hx(s[5]), b2 = hx(s[6]);
    if (r1 < 0 || r2 < 0 || g1 < 0 || g2 < 0 || b1 < 0 || b2 < 0) return false;
    out.r = static_cast<float>(r1 * 16 + r2) / 255.0f;
    out.g = static_cast<float>(g1 * 16 + g2) / 255.0f;
    out.b = static_cast<float>(b1 * 16 + b2) / 255.0f;
    out.a = 1.0f;
    return true;
}

void rasterize_svg_color(const std::string& svg_text, uint32_t size, std::vector<uint8_t>& out_rgba) {
    out_rgba.assign(static_cast<size_t>(size) * size * 4, 0);
    std::vector<ColorRGBA> fb(static_cast<size_t>(size) * size, {0.0f, 0.0f, 0.0f, 0.0f});

    float vb_w = 256.0f, vb_h = 256.0f;
    std::unordered_map<std::string, LinearGrad> grads;
    std::string cur_grad_id;

    auto blend_px = [&](uint32_t px, uint32_t py, ColorRGBA src, float cov) {
        const float sa = std::clamp(src.a * cov, 0.0f, 1.0f);
        if (sa <= 0.0f) return;
        ColorRGBA& d = fb[static_cast<size_t>(py) * size + px];
        const float out_a = sa + d.a * (1.0f - sa);
        if (out_a > 1e-6f) {
            d.r = (src.r * sa + d.r * d.a * (1.0f - sa)) / out_a;
            d.g = (src.g * sa + d.g * d.a * (1.0f - sa)) / out_a;
            d.b = (src.b * sa + d.b * d.a * (1.0f - sa)) / out_a;
        }
        d.a = out_a;
    };

    auto eval_paint = [&](const std::string& paint, float u, float v, float elem_opacity) -> ColorRGBA {
        ColorRGBA c{1.0f, 1.0f, 1.0f, 1.0f};
        if (paint.rfind("url(#", 0) == 0) {
            const auto close = paint.find(')');
            const std::string id = paint.substr(5, (close == std::string::npos ? paint.size() : close) - 5);
            if (auto it = grads.find(id); it != grads.end() && !it->second.stops.empty()) {
                const auto& g = it->second;
                const float dx = g.x2 - g.x1, dy = g.y2 - g.y1;
                const float denom = std::max(1e-6f, dx * dx + dy * dy);
                const float t = std::clamp(((u - g.x1) * dx + (v - g.y1) * dy) / denom, 0.0f, 1.0f);
                const auto& st = g.stops;
                c = st.front().col;
                if (t >= st.back().offset) {
                    c = st.back().col;
                } else {
                    for (size_t i = 0; i + 1 < st.size(); ++i) {
                        if (t >= st[i].offset && t <= st[i + 1].offset) {
                            const float f = (t - st[i].offset) / std::max(1e-6f, st[i + 1].offset - st[i].offset);
                            c.r = st[i].col.r + (st[i + 1].col.r - st[i].col.r) * f;
                            c.g = st[i].col.g + (st[i + 1].col.g - st[i].col.g) * f;
                            c.b = st[i].col.b + (st[i + 1].col.b - st[i].col.b) * f;
                            c.a = st[i].col.a + (st[i + 1].col.a - st[i].col.a) * f;
                            break;
                        }
                    }
                }
            }
        } else {
            parse_hex_color(paint, c);
        }
        c.a *= elem_opacity;
        return c;
    };

    const float aa = vb_w / static_cast<float>(size);
    size_t pos = 0;
    while ((pos = svg_text.find('<', pos)) != std::string::npos) {
        const size_t end = svg_text.find('>', pos + 1);
        if (end == std::string::npos) break;
        const std::string tag = svg_text.substr(pos + 1, end - pos - 1);
        pos = end + 1;
        if (tag.empty() || tag[0] == '?' || tag[0] == '!') continue;
        if (tag[0] == '/') {
            if (tag.rfind("/linearGradient", 0) == 0) cur_grad_id.clear();
            continue;
        }
        size_t ns = 0;
        while (ns < tag.size() && std::isspace(static_cast<unsigned char>(tag[ns]))) ++ns;
        size_t ne = ns;
        while (ne < tag.size() && !std::isspace(static_cast<unsigned char>(tag[ne])) && tag[ne] != '/') ++ne;
        const std::string name = tag.substr(ns, ne - ns);

        if (name == "svg") {
            const auto vb = parse_floats(get_attr(tag, "viewBox"));
            if (vb.size() >= 4) { vb_w = vb[2]; vb_h = vb[3]; }
        } else if (name == "linearGradient") {
            cur_grad_id = get_attr(tag, "id");
            if (!cur_grad_id.empty()) {
                LinearGrad g{};
                g.x1 = get_attr_f(tag, "x1", 0.0f);
                g.y1 = get_attr_f(tag, "y1", 0.0f);
                g.x2 = get_attr_f(tag, "x2", 1.0f);
                g.y2 = get_attr_f(tag, "y2", 0.0f);
                grads[cur_grad_id] = g;
            }
        } else if (name == "stop" && !cur_grad_id.empty()) {
            std::string off_s = get_attr(tag, "offset");
            float off = 0.0f;
            if (!off_s.empty()) {
                const bool pct = (off_s.back() == '%');
                if (pct) off_s.pop_back();
                try { off = std::stof(off_s) / (pct ? 100.0f : 1.0f); } catch (...) {}
            }
            ColorRGBA sc{};
            if (parse_hex_color(get_attr(tag, "stop-color"), sc)) {
                grads[cur_grad_id].stops.push_back({off, sc});
            }
        } else if (name == "rect") {
            const float x = get_attr_f(tag, "x"), y = get_attr_f(tag, "y");
            const float w = get_attr_f(tag, "width"), h = get_attr_f(tag, "height");
            const float rx = get_attr_f(tag, "rx", 0.0f);
            const float op = get_attr_f(tag, "opacity", 1.0f);
            const std::string fill = get_attr(tag, "fill");
            const std::string stroke = get_attr(tag, "stroke");
            const float sw = get_attr_f(tag, "stroke-width", 0.0f);
            const float half_aa = std::max(0.5f, aa);
            for (uint32_t py = 0; py < size; ++py) {
                for (uint32_t px = 0; px < size; ++px) {
                    const Vec2 p{(px + 0.5f) * vb_w / size, (py + 0.5f) * vb_h / size};
                    const float d = sd_rounded_rect(p, x, y, w, h, rx);
                    const float u = (w > 1e-4f) ? (p.x - x) / w : 0.0f;
                    const float v = (h > 1e-4f) ? (p.y - y) / h : 0.0f;
                    if (!fill.empty() && fill != "none") {
                        const float cov = std::clamp(0.5f - d / half_aa, 0.0f, 1.0f);
                        if (cov > 0.0f) blend_px(px, py, eval_paint(fill, u, v, op), cov);
                    }
                    if (!stroke.empty() && stroke != "none" && sw > 0.0f) {
                        const float cov = std::clamp(0.5f - (std::abs(d) - sw * 0.5f) / half_aa, 0.0f, 1.0f);
                        if (cov > 0.0f) blend_px(px, py, eval_paint(stroke, u, v, op), cov);
                    }
                }
            }
        } else if (name == "line") {
            const Vec2 a{get_attr_f(tag, "x1"), get_attr_f(tag, "y1")};
            const Vec2 b{get_attr_f(tag, "x2"), get_attr_f(tag, "y2")};
            const std::string stroke = get_attr(tag, "stroke");
            const float sw = get_attr_f(tag, "stroke-width", 2.0f);
            const float op = get_attr_f(tag, "opacity", 1.0f);
            if (!stroke.empty() && stroke != "none") {
                const float half_aa = std::max(0.5f, aa);
                for (uint32_t py = 0; py < size; ++py) {
                    for (uint32_t px = 0; px < size; ++px) {
                        const Vec2 p{(px + 0.5f) * vb_w / size, (py + 0.5f) * vb_h / size};
                        const float d = dist_to_segment(p, a, b);
                        const float cov = std::clamp(0.5f - (d - sw * 0.5f) / half_aa, 0.0f, 1.0f);
                        if (cov > 0.0f) blend_px(px, py, eval_paint(stroke, 0.5f, 0.5f, op), cov);
                    }
                }
            }
        } else if (name == "polygon") {
            const auto pts = parse_points(get_attr(tag, "points"));
            const std::string fill = get_attr(tag, "fill");
            const float op = get_attr_f(tag, "opacity", 1.0f);
            if (!pts.empty() && !fill.empty() && fill != "none") {
                const float half_aa = std::max(0.5f, aa);
                for (uint32_t py = 0; py < size; ++py) {
                    for (uint32_t px = 0; px < size; ++px) {
                        const Vec2 p{(px + 0.5f) * vb_w / size, (py + 0.5f) * vb_h / size};
                        float min_d = 1e9f;
                        for (size_t i = 0; i < pts.size(); ++i) {
                            min_d = std::min(min_d, dist_to_segment(p, pts[i], pts[(i + 1) % pts.size()]));
                        }
                        const float sd = point_in_polygon(p, pts) ? -min_d : min_d;
                        const float cov = std::clamp(0.5f - sd / half_aa, 0.0f, 1.0f);
                        if (cov > 0.0f) blend_px(px, py, eval_paint(fill, 0.5f, 0.5f, op), cov);
                    }
                }
            }
        }
    }

    for (size_t i = 0; i < fb.size(); ++i) {
        out_rgba[i * 4 + 0] = static_cast<uint8_t>(std::clamp(fb[i].r * 255.0f, 0.0f, 255.0f));
        out_rgba[i * 4 + 1] = static_cast<uint8_t>(std::clamp(fb[i].g * 255.0f, 0.0f, 255.0f));
        out_rgba[i * 4 + 2] = static_cast<uint8_t>(std::clamp(fb[i].b * 255.0f, 0.0f, 255.0f));
        out_rgba[i * 4 + 3] = static_cast<uint8_t>(std::clamp(fb[i].a * 255.0f, 0.0f, 255.0f));
    }
}

} // namespace

SvgIconSet::~SvgIconSet() {
    shutdown();
}

void SvgIconSet::shutdown() {
    if (!vk_ || !vk_->device()) {
        icons_.clear();
        return;
    }
    for (auto& [name, e] : icons_) {
        if (imgui_ && e.tex_id != ImTextureID_Invalid) {
            imgui_->unregister_texture(e.tex_id);
        }
        if (e.view != VK_NULL_HANDLE) {
            vkDestroyImageView(vk_->device(), e.view, nullptr);
        }
        if (e.image != VK_NULL_HANDLE && e.alloc != nullptr) {
            vmaDestroyImage(vk_->allocator(), e.image, e.alloc);
        }
    }
    icons_.clear();
    vk_ = nullptr;
    imgui_ = nullptr;
}

bool SvgIconSet::upload_rgba(const std::string& name, const std::vector<uint8_t>& rgba,
                             uint32_t pixel_size) {
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {pixel_size, pixel_size, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_LINEAR;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;

    VmaAllocationCreateInfo aci = gfx::VulkanContext::unified_alloc_info(true);
    IconEntry entry{};
    VmaAllocationInfo info{};
    if (vmaCreateImage(vk_->allocator(), &ici, &aci, &entry.image, &entry.alloc, &info) != VK_SUCCESS) {
        return false;
    }

    VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(vk_->device(), entry.image, &sub, &layout);
    auto* dst = static_cast<uint8_t*>(info.pMappedData) + layout.offset;
    for (uint32_t y = 0; y < pixel_size; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * layout.rowPitch,
                    rgba.data() + static_cast<size_t>(y) * pixel_size * 4,
                    static_cast<size_t>(pixel_size) * 4);
    }

    vk_->execute_immediate([&](VkCommandBuffer cmd) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = entry.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
    });

    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = entry.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(vk_->device(), &ivci, nullptr, &entry.view) != VK_SUCCESS) {
        vmaDestroyImage(vk_->allocator(), entry.image, entry.alloc);
        return false;
    }

    entry.tex_id = imgui_->register_texture(entry.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    icons_[name] = entry;
    return true;
}

bool SvgIconSet::load_one_xml(const std::string& name, const std::string& svg,
                              uint32_t pixel_size, bool color) {
    std::vector<uint8_t> rgba;
    if (color) {
        rasterize_svg_color(svg, pixel_size, rgba);
    } else {
        rasterize_svg(svg, pixel_size, rgba);
    }
    return upload_rgba(name, rgba, pixel_size);
}

bool SvgIconSet::load_one(const std::string& name, const std::string& path, uint32_t pixel_size) {
    std::ifstream in(path);
    if (!in.is_open()) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    return load_one_xml(name, ss.str(), pixel_size, name == "splice_logo");
}

bool SvgIconSet::rasterize_embedded_color_rgba(const std::string& name, uint32_t pixel_size,
                                               std::vector<uint8_t>& out_rgba) {
    for (std::size_t i = 0; i < embedded::kEmbeddedSvgCount; ++i) {
        if (name == embedded::kEmbeddedSvgs[i].name) {
            rasterize_svg_color(embedded::kEmbeddedSvgs[i].xml, pixel_size, out_rgba);
            return true;
        }
    }
    return false;
}

bool SvgIconSet::load_directory(gfx::VulkanContext& vk, ImGuiLayer& imgui,
                                const std::string& icon_dir, uint32_t pixel_size) {
    shutdown();
    vk_ = &vk;
    imgui_ = &imgui;

    // Primary path: load ALL SVGs embedded directly inside the Splice binary.
    size_t loaded = 0;
    for (std::size_t i = 0; i < embedded::kEmbeddedSvgCount; ++i) {
        const std::string name = embedded::kEmbeddedSvgs[i].name;
        const bool is_logo = (name == "splice_logo");
        const uint32_t sz = is_logo ? 128u : pixel_size;
        if (load_one_xml(name, embedded::kEmbeddedSvgs[i].xml, sz, is_logo)) {
            ++loaded;
        }
    }

    // Optional override/extras if an icon folder happens to exist on disk.
    if (std::filesystem::exists(icon_dir)) {
        for (const auto& entry : std::filesystem::directory_iterator(icon_dir)) {
            if (entry.is_regular_file() && entry.path().extension() == ".svg") {
                const std::string name = entry.path().stem().string();
                if (icons_.find(name) == icons_.end()) {
                    if (load_one(name, entry.path().string(), pixel_size)) {
                        ++loaded;
                    }
                }
            }
        }
    }
    std::println("[svg] Loaded {} embedded SVG asset(s) (with full-color logo)", loaded);
    return loaded > 0;
}

ImTextureID SvgIconSet::get(const std::string& name) const noexcept {
    if (auto it = icons_.find(name); it != icons_.end()) {
        return it->second.tex_id;
    }
    return ImTextureID_Invalid;
}

bool SvgIconSet::icon_button(const char* id, ImTextureID tex, ImVec2 size,
                             ImVec4 tint, ImVec4 hover_bg, const char* tooltip) {
    if (tex == ImTextureID_Invalid) {
        return ImGui::SmallButton(id);
    }
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover_bg);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(hover_bg.x, hover_bg.y, hover_bg.z, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f, 4.0f));
    const bool clicked = ImGui::ImageButton(id, tex, size, ImVec2(0, 0), ImVec2(1, 1),
                                            ImVec4(0, 0, 0, 0), tint);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);
    if (tooltip && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", tooltip);
    }
    return clicked;
}

} // namespace splice::ui
