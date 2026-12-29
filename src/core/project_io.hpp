#pragma once

#include <string>
#include <vector>

#include "core/timeline.hpp"

namespace splice::core {

struct RecentProjectEntry {
    std::string name;
    std::string path;
};

// Saves/loads a Project (metadata, media bin, tracks, clips, links, and all
// keyframe curves) in a human-readable .splice format. Pure C++23.
bool save_project(const Project& project, const std::string& path, std::string* out_error = nullptr);
bool load_project(const std::string& path, Project& out_project, std::string* out_error = nullptr);

// Recent projects list persistence (most-recent-first, deduplicated, max 10).
std::vector<RecentProjectEntry> load_recent_projects(const std::string& config_path = "splice_recent.cfg");
void add_recent_project(const std::string& name, const std::string& path,
                        const std::string& config_path = "splice_recent.cfg");
void remove_recent_project(const std::string& path,
                           const std::string& config_path = "splice_recent.cfg");

} // namespace splice::core
