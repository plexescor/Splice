#include "core/settings.hpp"

#include <algorithm>
#include <fstream>

namespace splice::core {

bool load_settings(AppSettings& out, const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) {
        return false;
    }

    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);

        try {
            if (key == "mix_all_audio_tracks") {
                out.mix_all_audio_tracks = (val != "0" && val != "false");
            } else if (key == "export_codec_idx") {
                out.export_codec_idx = std::clamp(std::stoi(val), 0, 1);
            } else if (key == "export_prefer_vaapi") {
                out.export_prefer_vaapi = (val != "0" && val != "false");
            } else if (key == "export_rc_mode") {
                out.export_rc_mode = static_cast<RateControlMode>(std::clamp(std::stoi(val), 0, 2));
            } else if (key == "export_target_bitrate_kbps") {
                out.export_target_bitrate_kbps = std::clamp(std::stoi(val), 500, 100000);
            } else if (key == "export_max_bitrate_kbps") {
                out.export_max_bitrate_kbps = std::clamp(std::stoi(val), 500, 150000);
            } else if (key == "export_cqp_level") {
                out.export_cqp_level = std::clamp(std::stoi(val), 1, 51);
            } else if (key == "export_audio_bitrate_kbps") {
                out.export_audio_bitrate_kbps = std::clamp(std::stoi(val), 64, 512);
            } else if (key == "export_keyframe_interval_sec") {
                out.export_keyframe_interval_sec = std::clamp(std::stoi(val), 1, 10);
            } else if (key == "export_container_idx") {
                out.export_container_idx = std::clamp(std::stoi(val), 0, 2);
            } else if (key == "master_volume") {
                out.master_volume = std::clamp(std::stof(val), 0.0f, 2.0f);
            } else if (key == "ui_scale") {
                out.ui_scale = std::clamp(std::stof(val), 0.75f, 2.0f);
            } else if (key == "win_x") {
                out.win_x = std::stoi(val);
            } else if (key == "win_y") {
                out.win_y = std::stoi(val);
            } else if (key == "win_w") {
                out.win_w = std::max(640, std::stoi(val));
            } else if (key == "win_h") {
                out.win_h = std::max(400, std::stoi(val));
            } else if (key == "win_maximized") {
                out.win_maximized = (val != "0" && val != "false");
            } else if (key == "win_fullscreen") {
                out.win_fullscreen = (val != "0" && val != "false");
            } else if (key == "export_dir") {
                out.export_dir = val;
            } else if (key == "project_dir") {
                out.project_dir = val;
            }
        } catch (...) {
            // Skip malformed line gracefully
        }
    }
    return true;
}

bool save_settings(const AppSettings& s, const std::string& path) {
    std::ofstream out(path);
    if (!out.is_open()) {
        return false;
    }
    out << "# Splice application settings\n";
    out << "mix_all_audio_tracks=" << (s.mix_all_audio_tracks ? 1 : 0) << '\n';
    out << "export_codec_idx=" << s.export_codec_idx << '\n';
    out << "export_prefer_vaapi=" << (s.export_prefer_vaapi ? 1 : 0) << '\n';
    out << "export_rc_mode=" << static_cast<int>(s.export_rc_mode) << '\n';
    out << "export_target_bitrate_kbps=" << s.export_target_bitrate_kbps << '\n';
    out << "export_max_bitrate_kbps=" << s.export_max_bitrate_kbps << '\n';
    out << "export_cqp_level=" << s.export_cqp_level << '\n';
    out << "export_audio_bitrate_kbps=" << s.export_audio_bitrate_kbps << '\n';
    out << "export_keyframe_interval_sec=" << s.export_keyframe_interval_sec << '\n';
    out << "export_container_idx=" << s.export_container_idx << '\n';
    out << "master_volume=" << s.master_volume << '\n';
    out << "ui_scale=" << s.ui_scale << '\n';
    out << "win_x=" << s.win_x << '\n';
    out << "win_y=" << s.win_y << '\n';
    out << "win_w=" << s.win_w << '\n';
    out << "win_h=" << s.win_h << '\n';
    out << "win_maximized=" << (s.win_maximized ? 1 : 0) << '\n';
    out << "win_fullscreen=" << (s.win_fullscreen ? 1 : 0) << '\n';
    out << "export_dir=" << s.export_dir << '\n';
    out << "project_dir=" << s.project_dir << '\n';
    return true;
}

} // namespace splice::core
