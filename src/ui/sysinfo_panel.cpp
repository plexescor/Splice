#include "ui/sysinfo_panel.hpp"
#include "ui/precision_widgets.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/utsname.h>
#include <unistd.h>

#include <SDL3/SDL.h>
#include <imgui.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace splice::ui {

namespace {

struct SysSample {
    double last_poll_sec = -10.0;

    // CPU
    std::string cpu_model = "Unknown CPU";
    int cpu_threads = 0;
    double cpu_mhz = 0.0;
    float cpu_usage_pct = 0.0f;
    uint64_t prev_idle = 0;
    uint64_t prev_total = 0;
    std::string load_avg;

    // System RAM & Swap (bytes)
    uint64_t mem_total = 0;
    uint64_t mem_avail = 0;
    uint64_t mem_free = 0;
    uint64_t mem_buffers = 0;
    uint64_t mem_cached = 0;
    uint64_t swap_total = 0;
    uint64_t swap_free = 0;

    // Splice process (bytes)
    uint64_t proc_rss = 0;
    uint64_t proc_peak = 0;
    uint64_t proc_vms = 0;
    int proc_threads = 0;

    // OS / Uptime
    std::string os_pretty = "Linux";
    std::string kernel_str;
    std::string hostname;
    double uptime_sec = 0.0;

    // GPU sysfs / DRM telemetry
    std::string drm_dev_path;   // e.g. /sys/class/drm/card1/device
    std::string drm_hwmon_path; // e.g. /sys/class/drm/card1/device/hwmon/hwmonX
    int gpu_busy_pct = -1;      // -1 = unavailable
    int vcn_busy_pct = -1;      // -1 = unavailable (AMD VCN encode/decode)
    int gpu_temp_c = -1;
    double gpu_sclk_mhz = 0.0;
    double gpu_power_w = 0.0;
    uint64_t drm_vram_used = 0;
    uint64_t drm_vram_total = 0;
    uint64_t drm_gtt_used = 0;
    uint64_t drm_gtt_total = 0;

    // Splice per-process DRM fdinfo telemetry
    uint64_t prev_proc_gfx_ns = 0;
    uint64_t prev_proc_comp_ns = 0;
    uint64_t prev_proc_dec_ns = 0;
    uint64_t prev_proc_enc_ns = 0;
    double prev_fdinfo_time_sec = -1.0;
    float proc_gfx_pct = 0.0f;
    float proc_comp_pct = 0.0f;
    float proc_dec_pct = 0.0f;
    float proc_enc_pct = 0.0f;
    bool has_proc_fdinfo = false;
    bool has_proc_dec_enc = false;

    // Static flags
    bool static_loaded = false;
};

std::string fmt_bytes(uint64_t b) {
    char buf[48]{};
    const double d = static_cast<double>(b);
    if (d >= 1024.0 * 1024.0 * 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.2f GiB", d / (1024.0 * 1024.0 * 1024.0));
    } else if (d >= 1024.0 * 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.1f MiB", d / (1024.0 * 1024.0));
    } else if (d >= 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.0f KiB", d / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(b));
    }
    return std::string(buf);
}

std::string fmt_uptime(double sec) {
    const uint64_t s = static_cast<uint64_t>(sec);
    const uint64_t d = s / 86400;
    const uint64_t h = (s % 86400) / 3600;
    const uint64_t m = (s % 3600) / 60;
    char buf[64]{};
    if (d > 0) std::snprintf(buf, sizeof(buf), "%llud %lluh %llum",
                             static_cast<unsigned long long>(d),
                             static_cast<unsigned long long>(h),
                             static_cast<unsigned long long>(m));
    else std::snprintf(buf, sizeof(buf), "%lluh %llum %llus",
                       static_cast<unsigned long long>(h),
                       static_cast<unsigned long long>(m),
                       static_cast<unsigned long long>(s % 60));
    return std::string(buf);
}

void load_static_info(SysSample& s) {
    if (s.static_loaded) return;
    s.static_loaded = true;

    struct utsname uts{};
    if (uname(&uts) == 0) {
        s.kernel_str = std::string(uts.sysname) + " " + uts.release + " (" + uts.machine + ")";
        s.hostname = uts.nodename;
    }

    if (std::ifstream os("/etc/os-release"); os.is_open()) {
        std::string line;
        while (std::getline(os, line)) {
            if (line.rfind("PRETTY_NAME=", 0) == 0) {
                std::string val = line.substr(12);
                if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
                    val = val.substr(1, val.size() - 2);
                }
                s.os_pretty = val;
                break;
            }
        }
    }

    if (std::ifstream ci("/proc/cpuinfo"); ci.is_open()) {
        std::string line;
        int cores = 0;
        while (std::getline(ci, line)) {
            if (line.rfind("model name", 0) == 0) {
                const auto col = line.find(':');
                if (col != std::string::npos && s.cpu_model == "Unknown CPU") {
                    s.cpu_model = line.substr(col + 2);
                }
                ++cores;
            } else if (line.rfind("processor", 0) == 0) {
                ++s.cpu_threads;
            } else if (line.rfind("cpu MHz", 0) == 0 && s.cpu_mhz <= 0.0) {
                const auto col = line.find(':');
                if (col != std::string::npos) {
                    try { s.cpu_mhz = std::stod(line.substr(col + 2)); } catch (...) {}
                }
            }
        }
        if (s.cpu_threads == 0) s.cpu_threads = cores;
    }

    // Locate DRM GPU device directory (preferring one exposing gpu_busy_percent / vcn_busy_percent)
    std::error_code ec;
    if (std::filesystem::exists("/sys/class/drm", ec)) {
        for (const auto& entry : std::filesystem::directory_iterator("/sys/class/drm", ec)) {
            const std::string name = entry.path().filename().string();
            if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) continue;
            const auto dev = entry.path() / "device";
            if (!std::filesystem::exists(dev / "gpu_busy_percent", ec) &&
                !std::filesystem::exists(dev / "vcn_busy_percent", ec)) {
                continue;
            }
            s.drm_dev_path = dev.string();
            const auto hwmon_root = dev / "hwmon";
            if (std::filesystem::exists(hwmon_root, ec)) {
                for (const auto& h : std::filesystem::directory_iterator(hwmon_root, ec)) {
                    if (h.is_directory(ec)) {
                        s.drm_hwmon_path = h.path().string();
                        break;
                    }
                }
            }
            break;
        }
    }
}

bool read_u64_file(const std::string& path, uint64_t& out) {
    std::ifstream f(path);
    if (!f.is_open()) return false;
    return static_cast<bool>(f >> out);
}

bool read_int_file(const std::string& path, int& out) {
    std::ifstream f(path);
    if (!f.is_open()) return false;
    return static_cast<bool>(f >> out);
}

void poll_drm_fdinfo(SysSample& s, double now_sec) {
    uint64_t gfx_ns = 0, comp_ns = 0, dec_ns = 0, enc_ns = 0;
    bool found_any = false;
    bool found_dec_enc = false;

    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fdinfo", ec)) {
        std::ifstream f(entry.path());
        if (!f.is_open()) continue;
        std::string line;
        bool is_drm = false;
        while (std::getline(f, line)) {
            if (line.rfind("drm-driver:", 0) == 0) {
                is_drm = true;
                found_any = true;
                continue;
            }
            if (!is_drm) continue;
            auto parse_ns = [](const std::string& l) -> uint64_t {
                const auto col = l.find(':');
                if (col == std::string::npos) return 0;
                std::istringstream ss(l.substr(col + 1));
                uint64_t v = 0;
                ss >> v;
                return v;
            };
            if (line.rfind("drm-engine-gfx:", 0) == 0) gfx_ns += parse_ns(line);
            else if (line.rfind("drm-engine-compute:", 0) == 0) comp_ns += parse_ns(line);
            else if (line.rfind("drm-engine-dec:", 0) == 0) {
                dec_ns += parse_ns(line);
                found_dec_enc = true;
            } else if (line.rfind("drm-engine-enc:", 0) == 0 ||
                       line.rfind("drm-engine-enc_1:", 0) == 0) {
                enc_ns += parse_ns(line);
                found_dec_enc = true;
            }
        }
    }

    s.has_proc_fdinfo = found_any;
    s.has_proc_dec_enc = found_dec_enc;
    if (found_any && s.prev_fdinfo_time_sec > 0.0 && now_sec > s.prev_fdinfo_time_sec) {
        const double dt_ns = (now_sec - s.prev_fdinfo_time_sec) * 1e9;
        auto pct = [dt_ns](uint64_t cur, uint64_t prev) -> float {
            if (cur < prev || dt_ns <= 0.0) return 0.0f;
            return std::clamp(static_cast<float>(100.0 * static_cast<double>(cur - prev) / dt_ns),
                              0.0f, 100.0f);
        };
        s.proc_gfx_pct = pct(gfx_ns, s.prev_proc_gfx_ns);
        s.proc_comp_pct = pct(comp_ns, s.prev_proc_comp_ns);
        s.proc_dec_pct = pct(dec_ns, s.prev_proc_dec_ns);
        s.proc_enc_pct = pct(enc_ns, s.prev_proc_enc_ns);
    }
    s.prev_proc_gfx_ns = gfx_ns;
    s.prev_proc_comp_ns = comp_ns;
    s.prev_proc_dec_ns = dec_ns;
    s.prev_proc_enc_ns = enc_ns;
    s.prev_fdinfo_time_sec = now_sec;
}

void poll_dynamic_info(SysSample& s, double now_sec) {
    // CPU usage from /proc/stat
    if (std::ifstream st("/proc/stat"); st.is_open()) {
        std::string label;
        uint64_t user = 0, nice = 0, sys = 0, idle = 0, iow = 0, irq = 0, sirq = 0, steal = 0;
        if (st >> label >> user >> nice >> sys >> idle >> iow >> irq >> sirq >> steal) {
            const uint64_t total = user + nice + sys + idle + iow + irq + sirq + steal;
            const uint64_t idle_all = idle + iow;
            if (s.prev_total > 0 && total > s.prev_total) {
                const uint64_t dt = total - s.prev_total;
                const uint64_t di = idle_all - s.prev_idle;
                s.cpu_usage_pct = std::clamp(
                    100.0f * static_cast<float>(dt - di) / static_cast<float>(dt), 0.0f, 100.0f);
            }
            s.prev_total = total;
            s.prev_idle = idle_all;
        }
    }

    // Load avg
    if (std::ifstream la("/proc/loadavg"); la.is_open()) {
        std::getline(la, s.load_avg);
    }

    // Uptime
    if (std::ifstream up("/proc/uptime"); up.is_open()) {
        up >> s.uptime_sec;
    }

    // System RAM & Swap from /proc/meminfo
    if (std::ifstream mi("/proc/meminfo"); mi.is_open()) {
        std::string key, unit;
        uint64_t kb = 0;
        while (mi >> key >> kb >> unit) {
            const uint64_t bytes = kb * 1024;
            if (key == "MemTotal:") s.mem_total = bytes;
            else if (key == "MemAvailable:") s.mem_avail = bytes;
            else if (key == "MemFree:") s.mem_free = bytes;
            else if (key == "Buffers:") s.mem_buffers = bytes;
            else if (key == "Cached:") s.mem_cached = bytes;
            else if (key == "SwapTotal:") s.swap_total = bytes;
            else if (key == "SwapFree:") s.swap_free = bytes;
        }
    }

    // Splice process RAM & threads from /proc/self/status
    if (std::ifstream ps("/proc/self/status"); ps.is_open()) {
        std::string line;
        while (std::getline(ps, line)) {
            auto parse_kb = [](const std::string& l) -> uint64_t {
                std::istringstream ss(l);
                std::string k;
                uint64_t v = 0;
                ss >> k >> v;
                return v * 1024;
            };
            if (line.rfind("VmRSS:", 0) == 0) s.proc_rss = parse_kb(line);
            else if (line.rfind("VmHWM:", 0) == 0) s.proc_peak = parse_kb(line);
            else if (line.rfind("VmSize:", 0) == 0) s.proc_vms = parse_kb(line);
            else if (line.rfind("Threads:", 0) == 0) {
                std::istringstream ss(line);
                std::string k;
                ss >> k >> s.proc_threads;
            }
        }
    }

    // GPU busy / VCN encode-decode / VRAM & GTT from DRM sysfs
    if (!s.drm_dev_path.empty()) {
        int val = -1;
        if (read_int_file(s.drm_dev_path + "/gpu_busy_percent", val)) s.gpu_busy_pct = val;
        if (read_int_file(s.drm_dev_path + "/vcn_busy_percent", val)) s.vcn_busy_pct = val;
        read_u64_file(s.drm_dev_path + "/mem_info_vram_used", s.drm_vram_used);
        read_u64_file(s.drm_dev_path + "/mem_info_vram_total", s.drm_vram_total);
        read_u64_file(s.drm_dev_path + "/mem_info_gtt_used", s.drm_gtt_used);
        read_u64_file(s.drm_dev_path + "/mem_info_gtt_total", s.drm_gtt_total);
    }
    if (!s.drm_hwmon_path.empty()) {
        uint64_t raw = 0;
        if (read_u64_file(s.drm_hwmon_path + "/temp1_input", raw)) {
            s.gpu_temp_c = static_cast<int>(raw / 1000);
        }
        if (read_u64_file(s.drm_hwmon_path + "/freq1_input", raw)) {
            s.gpu_sclk_mhz = static_cast<double>(raw) / 1e6;
        }
        if (read_u64_file(s.drm_hwmon_path + "/power1_average", raw) ||
            read_u64_file(s.drm_hwmon_path + "/power1_input", raw)) {
            s.gpu_power_w = static_cast<double>(raw) / 1e6;
        }
    }

    poll_drm_fdinfo(s, now_sec);
}

void draw_disk_bar(const char* label, const std::string& path) {
    std::error_code ec;
    const auto sp = std::filesystem::space(path, ec);
    if (ec || sp.capacity == 0) {
        ImGui::TextDisabled("%s (%s): unavailable", label, path.c_str());
        return;
    }
    const uint64_t used = sp.capacity - sp.available;
    const float frac = static_cast<float>(static_cast<double>(used) / static_cast<double>(sp.capacity));
    char ov[96]{};
    std::snprintf(ov, sizeof(ov), "%s / %s (%.0f%% free)",
                  fmt_bytes(used).c_str(), fmt_bytes(sp.capacity).c_str(),
                  (1.0f - frac) * 100.0f);
    ImGui::Text("%s", label);
    ImGui::ProgressBar(frac, ImVec2(-1.0f, 18.0f), ov);
}

} // namespace

void draw_sysinfo_panel(const gfx::VulkanContext& vk,
                        const core::Project& project,
                        const std::string& export_dir,
                        bool* p_open,
                        size_t cache_used_bytes,
                        size_t cache_budget_bytes,
                        size_t cache_frame_count) {
    if (p_open && !*p_open) {
        return;
    }
    if (!ImGui::Begin("Sysinfo", p_open)) {
        ImGui::End();
        return;
    }

    static SysSample sample;
    load_static_info(sample);
    const double now = static_cast<double>(SDL_GetTicksNS()) / 1e9;
    if (now - sample.last_poll_sec >= 0.1) {
        poll_dynamic_info(sample, now);
        sample.last_poll_sec = now;
    }

    // Smooth bar fill fractions every frame (60 Hz) so all bars glide linearly at the same rate
    const float lerp_k = std::clamp(ImGui::GetIO().DeltaTime * 10.0f, 0.0f, 1.0f);
    auto smooth_bar = [&](float& state_val, float target) -> float {
        state_val += (target - state_val) * lerp_k;
        return std::clamp(state_val, 0.0f, 1.0f);
    };
    static float s_cpu = 0.0f, s_gpu = 0.0f, s_vcn = 0.0f, s_dec = 0.0f, s_enc = 0.0f;
    static float s_ram = 0.0f, s_vram = 0.0f, s_cache = 0.0f;

    const auto budget = vk.query_memory_budget();
    const uint64_t ram_used = (sample.mem_total > sample.mem_avail)
                                  ? (sample.mem_total - sample.mem_avail)
                                  : 0;
    const float ram_frac = sample.mem_total > 0
                               ? static_cast<float>(static_cast<double>(ram_used) /
                                                    static_cast<double>(sample.mem_total))
                               : 0.0f;
    const float vram_frac = budget.total_budget_bytes > 0
                                ? static_cast<float>(static_cast<double>(budget.total_usage_bytes) /
                                                     static_cast<double>(budget.total_budget_bytes))
                                : 0.0f;

    // -----------------------------------------------------------------------
    // Readable At-a-Glance Summary (TOP)
    // -----------------------------------------------------------------------
    ImGui::SeparatorText("Overview");

    ImGui::Text("CPU: %s (%d threads)", sample.cpu_model.c_str(), sample.cpu_threads);
    char cpu_ov[48]{};
    std::snprintf(cpu_ov, sizeof(cpu_ov), "%.1f%%", sample.cpu_usage_pct);
    ImGui::ProgressBar(smooth_bar(s_cpu, sample.cpu_usage_pct / 100.0f), ImVec2(-1.0f, 18.0f), cpu_ov);
    hover_tooltip("Total system CPU utilization across all logical threads");

    ImGui::Text("GPU: %s", vk.device_name().c_str());
    if (sample.gpu_temp_c >= 0 || sample.gpu_sclk_mhz > 0.0 || sample.gpu_power_w > 0.0) {
        ImGui::SameLine();
        ImGui::TextDisabled("(%d C  •  %.0f MHz  •  %.1f W)",
                            sample.gpu_temp_c, sample.gpu_sclk_mhz, sample.gpu_power_w);
    }
    if (sample.gpu_busy_pct >= 0) {
        char gpu_ov[96]{};
        if (sample.has_proc_fdinfo) {
            std::snprintf(gpu_ov, sizeof(gpu_ov), "GPU %d%%  (Splice GFX %.1f%% / Compute %.1f%%)",
                          sample.gpu_busy_pct, sample.proc_gfx_pct, sample.proc_comp_pct);
        } else {
            std::snprintf(gpu_ov, sizeof(gpu_ov), "GPU %d%%", sample.gpu_busy_pct);
        }
        ImGui::ProgressBar(smooth_bar(s_gpu, std::clamp(sample.gpu_busy_pct / 100.0f, 0.0f, 1.0f)),
                           ImVec2(-1.0f, 18.0f), gpu_ov);
        hover_tooltip("GPU shader/compute utilization (GFX = UI rendering, Compute = video effects & compositing)");
    } else {
        ImGui::TextDisabled("GPU Usage: unavailable from sysfs");
    }

    if (sample.vcn_busy_pct >= 0 || sample.has_proc_dec_enc) {
        ImGui::Text("GPU Encode / Decode (VCN)");
        const float enc_dec_val = (sample.vcn_busy_pct >= 0)
                                      ? (sample.vcn_busy_pct / 100.0f)
                                      : std::max(sample.proc_dec_pct, sample.proc_enc_pct) / 100.0f;
        char vcn_ov[112]{};
        if (sample.vcn_busy_pct >= 0 && sample.has_proc_dec_enc) {
            std::snprintf(vcn_ov, sizeof(vcn_ov), "VCN %d%%  (Splice Dec %.1f%% / Enc %.1f%%)",
                          sample.vcn_busy_pct, sample.proc_dec_pct, sample.proc_enc_pct);
        } else if (sample.vcn_busy_pct >= 0) {
            std::snprintf(vcn_ov, sizeof(vcn_ov), "VCN %d%%", sample.vcn_busy_pct);
        } else {
            std::snprintf(vcn_ov, sizeof(vcn_ov), "Splice Dec %.1f%% / Enc %.1f%%",
                          sample.proc_dec_pct, sample.proc_enc_pct);
        }
        ImGui::ProgressBar(smooth_bar(s_vcn, std::clamp(enc_dec_val, 0.0f, 1.0f)), ImVec2(-1.0f, 18.0f), vcn_ov);
        hover_tooltip("Fixed-function AMD VCN hardware video decode & encode block utilization");

        if (sample.has_proc_dec_enc) {
            char dec_ov[48]{}, enc_ov[48]{};
            std::snprintf(dec_ov, sizeof(dec_ov), "Splice Decode %.1f%%", sample.proc_dec_pct);
            std::snprintf(enc_ov, sizeof(enc_ov), "Splice Encode %.1f%%", sample.proc_enc_pct);
            const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            ImGui::ProgressBar(smooth_bar(s_dec, std::clamp(sample.proc_dec_pct / 100.0f, 0.0f, 1.0f)),
                               ImVec2(half, 16.0f), dec_ov);
            ImGui::SameLine();
            ImGui::ProgressBar(smooth_bar(s_enc, std::clamp(sample.proc_enc_pct / 100.0f, 0.0f, 1.0f)),
                               ImVec2(half, 16.0f), enc_ov);
        }
    } else {
        ImGui::TextDisabled("GPU Encode / Decode (VCN): unavailable from sysfs");
    }

    ImGui::TextDisabled("Interop: DMA-BUF=%s  •  MemoryBudget=%s",
                        vk.has_dma_buf_interop() ? "YES" : "NO",
                        vk.has_memory_budget() ? "YES" : "NO");

    ImGui::Text("System RAM (Splice: %s RSS / peak %s)",
                fmt_bytes(sample.proc_rss).c_str(), fmt_bytes(sample.proc_peak).c_str());
    char ram_ov[96]{};
    std::snprintf(ram_ov, sizeof(ram_ov), "%s / %s (%.1f%%)",
                  fmt_bytes(ram_used).c_str(), fmt_bytes(sample.mem_total).c_str(),
                  ram_frac * 100.0f);
    ImGui::ProgressBar(smooth_bar(s_ram, ram_frac), ImVec2(-1.0f, 18.0f), ram_ov);
    hover_tooltip("Total system RAM usage (on integrated GPUs, RAM and VRAM share physical memory)");

    ImGui::Text("GPU Memory / VRAM (Splice + driver heaps)");
    char vram_ov[96]{};
    std::snprintf(vram_ov, sizeof(vram_ov), "%s / %s budget (%s raw)",
                  fmt_bytes(budget.total_usage_bytes).c_str(),
                  fmt_bytes(budget.total_budget_bytes).c_str(),
                  fmt_bytes(budget.total_size_bytes).c_str());
    ImGui::ProgressBar(smooth_bar(s_vram, std::clamp(vram_frac, 0.0f, 1.0f)), ImVec2(-1.0f, 18.0f), vram_ov);
    hover_tooltip("Vulkan GPU memory usage vs live driver heap budget (VK_EXT_memory_budget)");

    ImGui::Text("Frame Cache (NV12 LRU: %zu frames)", cache_frame_count);
    const float cache_frac = (cache_budget_bytes > 0)
                                 ? std::clamp(static_cast<float>(cache_used_bytes) /
                                                  static_cast<float>(cache_budget_bytes),
                                              0.0f, 1.0f)
                                 : 0.0f;
    char cache_ov[96]{};
    std::snprintf(cache_ov, sizeof(cache_ov), "%s / %s (%.1f%%)",
                  fmt_bytes(cache_used_bytes).c_str(),
                  fmt_bytes(cache_budget_bytes).c_str(),
                  cache_frac * 100.0f);
    ImGui::ProgressBar(smooth_bar(s_cache, cache_frac), ImVec2(-1.0f, 18.0f), cache_ov);
    hover_tooltip("Lazy LRU cache of decoded NV12 frames for instant scrubbing & replay (configurable in Settings)");

    draw_disk_bar("Disk (Export Dir)", export_dir.empty() ? "." : export_dir);

    // -----------------------------------------------------------------------
    // Detailed Specs (Collapsible)
    // -----------------------------------------------------------------------
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    if (ImGui::CollapsingHeader("Splice Process & Libraries", ImGuiTreeNodeFlags_DefaultOpen)) {
        size_t total_clips = 0;
        for (const auto& t : project.tracks) total_clips += t.clips.size();

        ImGui::BulletText("PID: %d  |  Threads: %d", static_cast<int>(getpid()), sample.proc_threads);
        ImGui::BulletText("VmRSS: %s  |  VmHWM (Peak): %s  |  VmSize: %s",
                          fmt_bytes(sample.proc_rss).c_str(),
                          fmt_bytes(sample.proc_peak).c_str(),
                          fmt_bytes(sample.proc_vms).c_str());
        ImGui::BulletText("Project: %s (%dx%d @ %.0f fps)",
                          project.name.c_str(), project.width, project.height, project.fps);
        ImGui::BulletText("Tracks: %zu  |  Clips: %zu  |  Media items: %zu",
                          project.tracks.size(), total_clips, project.media_bin.size());
        ImGui::BulletText("SDL3 Video: %s  |  Audio: %s",
                          SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "unknown",
                          SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "unknown");
        ImGui::BulletText("ImGui: %s  |  UI FPS: %.1f", IMGUI_VERSION, ImGui::GetIO().Framerate);
        ImGui::BulletText("FFmpeg: avcodec %d.%d.%d | avformat %d.%d.%d | avutil %d.%d.%d",
                          AV_VERSION_MAJOR(avcodec_version()), AV_VERSION_MINOR(avcodec_version()),
                          AV_VERSION_MICRO(avcodec_version()),
                          AV_VERSION_MAJOR(avformat_version()), AV_VERSION_MINOR(avformat_version()),
                          AV_VERSION_MICRO(avformat_version()),
                          AV_VERSION_MAJOR(avutil_version()), AV_VERSION_MINOR(avutil_version()),
                          AV_VERSION_MICRO(avutil_version()));
        ImGui::BulletText("swscale %d.%d.%d | swresample %d.%d.%d",
                          AV_VERSION_MAJOR(swscale_version()), AV_VERSION_MINOR(swscale_version()),
                          AV_VERSION_MICRO(swscale_version()),
                          AV_VERSION_MAJOR(swresample_version()), AV_VERSION_MINOR(swresample_version()),
                          AV_VERSION_MICRO(swresample_version()));
    }

    if (ImGui::CollapsingHeader("Vulkan Heaps & Memory Types")) {
        if (sample.drm_vram_total > 0 || sample.drm_gtt_total > 0) {
            ImGui::BulletText("DRM Carve-out VRAM: %s / %s",
                              fmt_bytes(sample.drm_vram_used).c_str(),
                              fmt_bytes(sample.drm_vram_total).c_str());
            ImGui::BulletText("DRM GTT (Unified): %s / %s",
                              fmt_bytes(sample.drm_gtt_used).c_str(),
                              fmt_bytes(sample.drm_gtt_total).c_str());
        }
        for (uint32_t i = 0; i < budget.heap_count; ++i) {
            const bool dev_local = (budget.heap_flags[i] & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
            ImGui::BulletText("Heap [%u] %s: usage %s / budget %s (size %s)",
                              i, dev_local ? "[DEVICE_LOCAL]" : "[HOST]",
                              fmt_bytes(budget.heap_usages[i]).c_str(),
                              fmt_bytes(budget.heap_budgets[i]).c_str(),
                              fmt_bytes(budget.heap_sizes[i]).c_str());
        }
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(vk.physical_device(), &mp);
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            ImGui::TextDisabled("  Type [%2u] heap=%u flags=[%s]",
                                i, mp.memoryTypes[i].heapIndex,
                                gfx::VulkanContext::format_memory_property_flags(
                                    mp.memoryTypes[i].propertyFlags).c_str());
        }
    }

    if (ImGui::CollapsingHeader("CPU, RAM, Swap & Disk")) {
        ImGui::BulletText("CPU Freq (sample): %.0f MHz", sample.cpu_mhz);
        ImGui::BulletText("Load Avg: %s", sample.load_avg.c_str());
        ImGui::BulletText("MemFree: %s | Buffers: %s | Cached: %s",
                          fmt_bytes(sample.mem_free).c_str(),
                          fmt_bytes(sample.mem_buffers).c_str(),
                          fmt_bytes(sample.mem_cached).c_str());
        const uint64_t swap_used = (sample.swap_total > sample.swap_free)
                                       ? (sample.swap_total - sample.swap_free)
                                       : 0;
        ImGui::BulletText("Swap: %s / %s",
                          fmt_bytes(swap_used).c_str(), fmt_bytes(sample.swap_total).c_str());
        draw_disk_bar("Root (/)", "/");
        if (const char* home = std::getenv("HOME")) {
            draw_disk_bar("Home ($HOME)", home);
        }
    }

    if (ImGui::CollapsingHeader("OS & Environment")) {
        ImGui::BulletText("OS: %s", sample.os_pretty.c_str());
        ImGui::BulletText("Kernel: %s", sample.kernel_str.c_str());
        ImGui::BulletText("Host: %s", sample.hostname.c_str());
        ImGui::BulletText("Uptime: %s", fmt_uptime(sample.uptime_sec).c_str());
        const char* xdg = std::getenv("XDG_SESSION_TYPE");
        const char* de = std::getenv("XDG_CURRENT_DESKTOP");
        ImGui::BulletText("Session: %s  |  Desktop: %s",
                          xdg ? xdg : "unknown", de ? de : "unknown");
    }

    ImGui::End();
}

} // namespace splice::ui
