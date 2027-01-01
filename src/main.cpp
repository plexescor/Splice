#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <list>
#include <mutex>
#include <print>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_internal.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}

#include "core/commands.hpp"
#include "core/project_io.hpp"
#include "core/settings.hpp"
#include "core/timeline.hpp"
#include "gfx/compute_pipeline.hpp"
#include "gfx/font_registry.hpp"
#include "app/cli_verify.hpp"
#include "gfx/gpu_frame.hpp"
#include "gfx/nv12_lru_cache.hpp"
#include "gfx/gpu_frame_cache.hpp"
#include "gfx/thumbnail_cache.hpp"
#include "gfx/vulkan_context.hpp"
#include "media/audio_player.hpp"
#include "media/async_decoder.hpp"
#include "media/decoder.hpp"
#include "media/encoder.hpp"
#include "media/hwaccel.hpp"
#include "ui/audio_panel.hpp"
#include "ui/effects_panel.hpp"
#include "ui/graph_editor.hpp"
#include "ui/imgui_layer.hpp"
#include "ui/keybindings.hpp"
#include "ui/precision_widgets.hpp"
#include "ui/properties_panel.hpp"
#include "ui/svg_icons.hpp"
#include "ui/sysinfo_panel.hpp"
#include "ui/timeline_panel.hpp"

namespace {

struct PendingImports {
    std::mutex mutex;
    std::queue<std::string> paths;

    void push(const std::string& p) {
        std::lock_guard<std::mutex> lock(mutex);
        paths.push(p);
    }

    bool pop(std::string& out) {
        std::lock_guard<std::mutex> lock(mutex);
        if (paths.empty()) return false;
        out = std::move(paths.front());
        paths.pop();
        return true;
    }
};

void SDLCALL on_file_dialog_result(void* userdata, const char* const* filelist, int /*filter*/) {
    if (!userdata || !filelist) return;
    auto* pending = static_cast<PendingImports*>(userdata);
    for (int i = 0; filelist[i] != nullptr; ++i) {
        pending->push(filelist[i]);
    }
}

struct WindowDragState {
    int bar_height = 28;
    int left_reserved = 120;
    int right_reserved = 156;
};

SDL_HitTestResult SDLCALL titlebar_hit_test(SDL_Window* win, const SDL_Point* area, void* data) {
    auto* st = static_cast<WindowDragState*>(data);
    int w = 0;
    int h = 0;
    SDL_GetWindowSize(win, &w, &h);
    if (area->y >= 0 && area->y < st->bar_height &&
        area->x > st->left_reserved && area->x < (w - st->right_reserved)) {
        return SDL_HITTEST_DRAGGABLE;
    }
    return SDL_HITTEST_NORMAL;
}

int run_splice_app(const std::string& media_path, int max_frames) {
    // Persistent application settings (splice_settings.cfg) — loaded early to restore window state.
    splice::core::AppSettings settings;
    splice::core::load_settings(settings);
    splice::ui::set_tooltips_enabled(settings.show_tooltips);

    // Ensure Wayland/XDG desktop shells match this window's app_id to splice.desktop & its icon
    SDL_SetAppMetadata("Splice", "0.1.0", "splice");
    SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_TYPE_STRING, "application");

    splice::gfx::VulkanContext vk;
    if (!vk.initialize("Splice — Video Editor",
                       std::max(640, settings.win_w),
                       std::max(400, settings.win_h))) {
        std::println(stderr, "Vulkan init failed: {}", vk.last_error());
        return 1;
    }

    // Borderless custom title bar with native Wayland drag area & window controls
    WindowDragState drag_state{};
    SDL_SetWindowBordered(vk.window(), false);
    SDL_SetWindowHitTest(vk.window(), titlebar_hit_test, &drag_state);
    if (settings.win_x >= 0 && settings.win_y >= 0) {
        SDL_SetWindowPosition(vk.window(), settings.win_x, settings.win_y);
    }
    bool is_fullscreen = settings.win_fullscreen;
    bool is_maximized = settings.win_maximized;
    if (is_fullscreen) {
        SDL_SetWindowFullscreen(vk.window(), true);
    } else if (is_maximized) {
        SDL_MaximizeWindow(vk.window());
    }

    std::string err;
    splice::gfx::ComputePipeline compute;
    if (!compute.initialize(vk, SPLICE_SHADER_DIR, &err)) {
        std::println(stderr, "ComputePipeline init failed: {}", err);
        return 1;
    }

    splice::ui::ImGuiLayer imgui;
    if (!imgui.initialize(vk, &err)) {
        std::println(stderr, "ImGuiLayer init failed: {}", err);
        return 1;
    }

    // Load vector SVG icons & full-color Playhead Knot logo (embedded in binary)
    splice::ui::SvgIconSet icons;
    icons.load_directory(vk, imgui, SPLICE_ICON_DIR, 32);
    {
        std::vector<uint8_t> logo_rgba;
        if (splice::ui::SvgIconSet::rasterize_embedded_color_rgba("splice_logo", 64, logo_rgba)) {
            SDL_Surface* icon_surf = SDL_CreateSurfaceFrom(
                64, 64, SDL_PIXELFORMAT_RGBA32, logo_rgba.data(), 64 * 4);
            if (icon_surf) {
                SDL_SetWindowIcon(vk.window(), icon_surf);
                SDL_DestroySurface(icon_surf);
            }
        }
    }

    // Lazy 10-second video thumbnail cache for Timeline video clips
    splice::gfx::ThumbnailCache thumbs;

    // Bundled (2 Noto Sans fonts) + system font scanner for Titles / Lower Thirds
    splice::gfx::FontRegistry font_registry;
    font_registry.scan(SPLICE_FONT_DIR);
    std::println("[fonts] Loaded {} font(s) (2 bundled + system)", font_registry.fonts().size());
    thumbs.initialize(vk, imgui, 10.0);

    // Pure C++23 Timeline data model + CommandStack
    splice::core::Project project;
    project.name = "Splice Project";
    project.add_track("V1  Video", splice::core::TrackType::Video);
    project.add_track("A1  Audio", splice::core::TrackType::Audio);
    splice::core::CommandStack cmd_stack;
    splice::ui::TimelineViewState tl_state;
    tl_state.playhead = 0.0;
    splice::ui::KeybindingManager keybinds;

    // Snapshot baseline unscaled ImGuiStyle so global UI scaling never drifts.
    const ImGuiStyle base_ui_style = ImGui::GetStyle();
    float applied_ui_scale = -1.0f;
    auto apply_ui_scale = [&](float scale) {
        const float s = std::clamp(scale, 0.75f, 2.0f);
        if (std::abs(s - applied_ui_scale) < 1e-4f) return;
        applied_ui_scale = s;
        ImGui::GetIO().FontGlobalScale = s;
        ImGui::GetStyle() = base_ui_style;
        ImGui::GetStyle().ScaleAllSizes(s);
    };
    apply_ui_scale(settings.ui_scale);

    // Panel open/closed states restored from splice_settings.cfg
    bool show_media_bin = settings.show_media_bin;
    bool show_effects = settings.show_effects;
    bool show_audio_panel = settings.show_audio_panel;
    bool show_properties = settings.show_properties;
    bool show_graph_editor = settings.show_graph_editor;
    bool show_shortcuts = settings.show_shortcuts;
    bool show_settings = settings.show_settings;
    bool show_sysinfo = settings.show_sysinfo;
    bool preview_fullscreen = false;
    double last_preview_mouse_move = -10.0;
    ImVec2 prev_preview_mouse_pos(-1.0f, -1.0f);
    bool show_export_dialog = false;

    // Background-threaded ExportJob with 3-slot NV12/RGBA ring buffer so GPU
    // decode/compute overlaps continuously with VCN encode + MP4 muxing!
    struct PendingExportFrame {
        int frame_idx = 0;
        bool is_nv12 = false;
        std::vector<uint8_t> y_buf;
        int y_pitch = 0;
        std::vector<uint8_t> uv_buf;
        int uv_pitch = 0;
        std::vector<uint8_t> rgba_buf;
    };
    struct ExportJob {
        bool active = false;
        int current_frame = 0;
        std::atomic<int> encoded_frames{0};
        int total_frames = 0;
        int fps = 60;
        int width = 0;
        int height = 0;
        double total_duration = 0.0;
        std::string output_path;
        std::string encoder_name;
        splice::media::EncodePath encode_path = splice::media::EncodePath::None;
        splice::media::MediaEncoder encoder;
        std::vector<uint8_t> rgba_buf;
        uint64_t start_time_ns = 0;
        uint64_t last_sample_ns = 0;
        int last_sample_frame = 0;
        double current_fps = 0.0;

        // Producer (main thread Vulkan GPU) -> Consumer (background VCN encode thread)
        std::mutex q_mtx;
        std::condition_variable q_cv;
        std::queue<PendingExportFrame> queue;
        bool input_done = false;
        bool cancel = false;
        std::atomic<bool> worker_done{false};
        std::thread worker;
        enum { kMaxQueued = 3 };

        void cancel_and_join() {
            {
                std::lock_guard<std::mutex> lk(q_mtx);
                cancel = true;
                input_done = true;
            }
            q_cv.notify_all();
            if (worker.joinable()) {
                worker.join();
            }
            std::queue<PendingExportFrame> empty;
            queue.swap(empty);
            encoder.close();
            active = false;
            worker_done.store(false);
        }
    };
    ExportJob export_job;
    std::string export_status;

    // Non-blocking background project loader (keeps UI at 60 FPS while parsing .splice
    // and extracting per-stream audio waveforms on a worker thread, with live progress bar!)
    struct ProjectLoadJob {
        bool active = false;
        bool is_create = false;
        std::atomic<bool> done{false};
        std::atomic<bool> ok{false};
        std::atomic<float> progress{0.0f};
        std::mutex mtx;
        std::string status_text;
        std::string error_text;
        std::string path;
        splice::core::Project loaded_project;
        std::thread worker;
        double create_start_sec = 0.0;

        void join_if_needed() {
            if (worker.joinable()) {
                worker.join();
            }
        }
    };
    ProjectLoadJob proj_load_job;

    // Non-blocking background media importer (keeps UI at 60 FPS while probing
    // container metadata and extracting per-stream audio waveforms for hours of footage!)
    struct MediaImportJob {
        struct QueuedImport {
            std::string path;
            bool place_on_timeline = false;
            splice::core::FolderId target_folder_id = 0;
        };
        bool active = false;
        bool place_on_timeline = false;
        splice::core::FolderId target_folder_id = 0;
        std::atomic<bool> done{false};
        std::atomic<bool> ok{false};
        std::atomic<float> progress{0.0f};
        std::mutex mtx;
        std::string status_text;
        std::string error_text;
        std::string path;
        splice::core::MediaItem item{};
        std::vector<splice::media::AudioStreamInfo> audio_streams;
        std::deque<QueuedImport> queue;
        std::thread worker;

        void join_if_needed() {
            if (worker.joinable()) {
                worker.join();
            }
        }
    };
    MediaImportJob media_import_job;

    // Real SDL3 Audio playback (PipeWire/PulseAudio/ALSA via 48 kHz float32)
    splice::media::AudioPlayer audio_player;
    std::string audio_err;
    if (!audio_player.init_device(&audio_err)) {
        std::println(stderr, "[audio] WARNING: {}", audio_err);
    }
    float master_volume = settings.master_volume;
    std::string active_audio_path;
    bool was_playing = false;

    // Thread-safe queues for file pickers & drag-and-drop
    PendingImports pending_imports;
    PendingImports pending_open_project;
    PendingImports pending_save_dir;
    PendingImports pending_export_dir;
    std::string status_toast;

    // Start screen & project save state
    bool in_start_screen = true;
    bool show_save_project_dialog = false;
    std::string current_project_path;
    char new_proj_name[128] = "Untitled Project";
    int new_proj_res_idx = 0; // 0=1920x1080, 1=1920x1200, 2=1280x720, 3=3840x2160
    int new_proj_fps_idx = 2; // 0=24, 1=30, 2=60
    std::vector<splice::core::RecentProjectEntry> recent_projects =
        splice::core::load_recent_projects();

    // Default save/export directories = remembered settings dirs or $HOME (never filename!)
    const char* home_env = std::getenv("HOME");
    const std::string default_dir = (home_env && home_env[0] != '\0') ? std::string(home_env) : ".";
    char save_dir_buf[512]{};
    char save_name_buf[256] = "";
    std::snprintf(save_dir_buf, sizeof(save_dir_buf), "%s",
                  settings.project_dir.empty() ? default_dir.c_str() : settings.project_dir.c_str());
    char export_dir_buf[512]{};
    char export_name_buf[256] = "";
    std::snprintf(export_dir_buf, sizeof(export_dir_buf), "%s",
                  settings.export_dir.empty() ? default_dir.c_str() : settings.export_dir.c_str());

    // Persistent decoder + GPU frame state for smooth Space playback & fast scrubbing
    splice::media::MediaDecoder decoder;
    std::string active_video_path;
    int active_audio_stream_index = -1;
    uint64_t last_scrub_seek_ns = 0;
    double last_scrub_target_sec = -1.0;
    bool was_scrubbing = false;
    bool await_scrub_frame = false;
    bool multi_await_scrub_frame = false;
    splice::core::ClipId last_async_clip_id = 0;
    uint64_t last_layer_sig = 0;
    splice::core::FolderId active_media_folder_id = 0; // 0 = root of Media Bin
    splice::gfx::GpuFrame src_frame;
    const splice::gfx::GpuFrame* cached_preview_override = nullptr;
    splice::gfx::GpuFrame retired_src_frames[2];
    // Double-buffered preview targets per frame-in-flight slot so frame N+1
    // can NEVER overwrite the VkImage that frame N's ImGui::Image() is sampling.
    splice::gfx::RenderTarget transformed_ring[2], composited_ring[2];
    splice::gfx::RenderTarget transformed, base, comp_ping, composited;
    splice::gfx::RenderTarget export_nv12_y, export_nv12_uv;
    splice::media::AsyncVideoDecoder async_decoder;
    splice::media::AsyncVideoDecoder async_partner_decoder; // 2nd background decode thread for Cross Dissolve
    std::unordered_map<splice::core::TrackId, splice::media::MediaDecoder> layer_decoders;
    std::unordered_map<splice::core::TrackId, double> layer_last_pts;
    std::unordered_map<splice::core::TrackId, splice::core::ClipId> layer_last_clip_id;
    std::unordered_map<splice::core::TrackId, std::string> layer_last_path;
    std::unordered_map<splice::core::TrackId, splice::gfx::GpuFrame> layer_gpu_cache;
    std::unordered_map<std::string, splice::gfx::GpuFrame> still_gpu_cache;
    std::unordered_map<splice::core::TrackId, uint64_t> layer_last_seek_ns;
    std::unordered_map<splice::core::TrackId, double> layer_last_seek_target;
    auto get_or_load_still_gpu = [&](const std::string& path) -> const splice::gfx::GpuFrame* {
        if (path.empty()) return nullptr;
        if (auto it = still_gpu_cache.find(path); it != still_gpu_cache.end() && it->second.is_valid()) {
            return &it->second;
        }
        splice::media::MediaDecoder sdec;
        if (!sdec.open(path, false)) {
            return nullptr;
        }
        AVFrame* sf = av_frame_alloc();
        splice::media::DecodedFrameInfo info{};
        const bool decoded = sf && sdec.decode_next_video_frame(sf, &info, true);
        sdec.close();
        if (!decoded) {
            if (sf) av_frame_free(&sf);
            return nullptr;
        }
        splice::gfx::GpuFrame gf;
        VkResult vr = VK_SUCCESS;
        const bool uploaded = gf.upload_cpu_frame_linear_mapped(vk, sf, 0.0, &vr, &err);
        av_frame_free(&sf);
        if (!uploaded) {
            return nullptr;
        }
        auto [it, _] = still_gpu_cache.insert_or_assign(path, std::move(gf));
        return &it->second;
    };
    struct CachedGenFrame {
        std::string sig;
        splice::gfx::GpuFrame gpu;
    };
    std::unordered_map<splice::core::ClipId, CachedGenFrame> gen_gpu_cache;

    using splice::gfx::Nv12LruCache;
    Nv12LruCache frame_cache;

    auto query_total_vram_bytes = [&]() -> uint64_t {
        const auto snap = vk.query_memory_budget();
        return snap.total_budget_bytes > 0 ? snap.total_budget_bytes : (512ULL * 1024ULL * 1024ULL);
    };
    auto compute_cache_budget_bytes = [&]() -> size_t {
        const uint64_t total = query_total_vram_bytes();
        if (settings.cache_limit_mode == 0) {
            const double frac = std::clamp(static_cast<double>(settings.cache_vram_percent) / 100.0, 0.10, 1.0);
            return static_cast<size_t>(static_cast<double>(total) * frac);
        }
        const double total_gib = static_cast<double>(total) / (1024.0 * 1024.0 * 1024.0);
        const double clamped_gib = std::clamp(static_cast<double>(settings.cache_manual_gib), 0.10, total_gib);
        return static_cast<size_t>(clamped_gib * 1024.0 * 1024.0 * 1024.0);
    };
    ImTextureID preview_tex_ring[2] = {ImTextureID_Invalid, ImTextureID_Invalid};
    ImTextureID preview_tex = ImTextureID_Invalid;
    uint32_t last_preview_slot = 0;
    std::string loaded_media_label = "(no media loaded)";
    double last_decoded_src_time = -1.0;

    AVFrame* scratch_av = av_frame_alloc();
    AVFrame* sw_transfer_av = av_frame_alloc();

    auto import_decoded_frame = [&](AVFrame* raw, double pts_sec) -> bool {
        splice::gfx::GpuFrame next;
        bool ok = false;
        if (raw->format == AV_PIX_FMT_VAAPI) {
            // Transfer the finished VAAPI surface into a Vulkan-owned unified-memory image
            // (avoids RADV/VCN implicit dma-buf sync races that cause playback jitter).
            av_frame_unref(sw_transfer_av);
            if (av_hwframe_transfer_data(sw_transfer_av, raw, 0) == 0) {
                VkResult vr = VK_SUCCESS;
                ok = next.upload_cpu_frame_linear_mapped(vk, sw_transfer_av, pts_sec, &vr, &err);
                if (ok && !active_video_path.empty()) {
                    const std::string ckey = Nv12LruCache::make_key(active_video_path, pts_sec, project.fps);
                    frame_cache.put_from_sw_frame(vk, ckey, sw_transfer_av, pts_sec, compute_cache_budget_bytes());
                }
            }
            av_frame_unref(sw_transfer_av);
        } else {
            VkResult vr = VK_SUCCESS;
            ok = next.upload_cpu_frame_linear_mapped(vk, raw, pts_sec, &vr, &err);
            if (ok && !active_video_path.empty() && raw->format == AV_PIX_FMT_NV12) {
                const std::string ckey = Nv12LruCache::make_key(active_video_path, pts_sec, project.fps);
                frame_cache.put_from_sw_frame(vk, ckey, raw, pts_sec, compute_cache_budget_bytes());
            }
        }
        if (!ok) {
            std::println(stderr, "[preview-err] import_decoded_frame failed: fmt={} err={}", raw->format, err);
            return false;
        }

        // Always keep canvas targets locked to project resolution so overlaying an
        // image/video with a different aspect ratio never resizes the timeline canvas.
        const uint32_t canvas_w = static_cast<uint32_t>(std::max(2, project.width) & ~1);
        const uint32_t canvas_h = static_cast<uint32_t>(std::max(2, project.height) & ~1);
        const bool size_changed = !composited.is_valid() ||
                                  composited.width() != canvas_w ||
                                  composited.height() != canvas_h;
        if (size_changed) {
            vk.wait_idle();
            if (preview_tex != ImTextureID_Invalid) {
                imgui.unregister_texture(preview_tex);
                preview_tex = ImTextureID_Invalid;
            }
            for (int s = 0; s < 2; ++s) {
                if (preview_tex_ring[s] != ImTextureID_Invalid) {
                    imgui.unregister_texture(preview_tex_ring[s]);
                    preview_tex_ring[s] = ImTextureID_Invalid;
                }
                transformed_ring[s].create(vk, canvas_w, canvas_h, &err);
                composited_ring[s].create(vk, canvas_w, canvas_h, &err);
                preview_tex_ring[s] = imgui.register_texture(
                    composited_ring[s].view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
            transformed.create(vk, canvas_w, canvas_h, &err);
            base.create(vk, canvas_w, canvas_h, &err);
            comp_ping.create(vk, canvas_w, canvas_h, &err);
            composited.create(vk, canvas_w, canvas_h, &err);
            base.clear_cpu(0, 0, 0, 255);
            if (canvas_w >= 2 && canvas_h >= 2) {
                export_nv12_y.create(vk, canvas_w, canvas_h, nullptr, VK_FORMAT_R8_UNORM);
                export_nv12_uv.create(vk, canvas_w / 2, canvas_h / 2, nullptr, VK_FORMAT_R8G8_UNORM);
            }
            preview_tex = imgui.register_texture(
                composited.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }

        retired_src_frames[vk.current_frame_index()] = std::move(src_frame);
        src_frame = std::move(next);
        cached_preview_override = nullptr;
        last_decoded_src_time = pts_sec;
        return true;
    };

    auto decode_at_source_time = [&](const std::string& path, double target_src_time,
                                     bool force_seek, bool exact_seek = true) -> bool {
        if (!scratch_av || path.empty()) {
            return false;
        }
        if (active_video_path != path || !decoder.is_open()) {
            if (!decoder.open(path, true)) {
                return false;
            }
            active_video_path = path;
            last_decoded_src_time = -1.0;
            force_seek = true;
        }
        // Sequential decode when advancing forward smoothly during playback
        const double delta = target_src_time - last_decoded_src_time;
        const bool sequential_ok = !force_seek && last_decoded_src_time >= 0.0 &&
                                   delta >= 0.0 && delta < 0.35;
        if (!sequential_ok) {
            decoder.seek_seconds(target_src_time, exact_seek, nullptr);
        }
        splice::media::DecodedFrameInfo info{};
        if (decoder.decode_next_video_frame(scratch_av, &info, false)) {
            const bool ok = import_decoded_frame(scratch_av, info.pts_seconds);
            av_frame_unref(scratch_av);
            return ok;
        }
        return false;
    };

    auto start_next_media_import = [&]() {
        if (media_import_job.active || media_import_job.queue.empty()) return;
        const auto req = media_import_job.queue.front();
        media_import_job.queue.pop_front();
        media_import_job.join_if_needed();
        media_import_job.active = true;
        media_import_job.place_on_timeline = req.place_on_timeline;
        media_import_job.target_folder_id = req.target_folder_id;
        media_import_job.path = req.path;
        const std::string& path = req.path;
        media_import_job.done.store(false);
        media_import_job.ok.store(false);
        media_import_job.progress.store(0.05f);
        media_import_job.item = splice::core::MediaItem{};
        media_import_job.audio_streams.clear();
        const std::string fname = std::filesystem::path(path).filename().string();
        {
            std::lock_guard<std::mutex> lk(media_import_job.mtx);
            media_import_job.status_text = "Probing " + fname + "...";
            media_import_job.error_text.clear();
        }
        media_import_job.worker = std::thread([&, path, fname]() {
            splice::media::MediaDecoder probe;
            if (!probe.open(path, true)) {
                {
                    std::lock_guard<std::mutex> lk(media_import_job.mtx);
                    media_import_job.error_text = "Unsupported media: " + path;
                }
                media_import_job.ok.store(false);
                media_import_job.progress.store(1.0f);
                media_import_job.done.store(true, std::memory_order_release);
                return;
            }
            const bool is_img = splice::core::is_still_image_path(path);
            const double dur = is_img ? 5.0 : std::max(0.5, probe.duration_seconds());
            const bool has_v = probe.has_video();
            const int vw = probe.video_width();
            const int vh = probe.video_height();
            probe.close();
            media_import_job.progress.store(0.12f);

            const auto audio_streams = is_img
                                           ? std::vector<splice::media::AudioStreamInfo>{}
                                           : splice::media::AudioPlayer::probe_audio_streams(path);
            const bool has_a = !audio_streams.empty();
            media_import_job.progress.store(0.20f);

            std::vector<std::pair<int, std::vector<float>>> stream_peaks;
            std::vector<float> first_peaks;
            const size_t wave_bins = std::clamp(
                static_cast<size_t>(dur * 100.0), size_t{2048}, size_t{65536});
            for (size_t i = 0; i < audio_streams.size(); ++i) {
                {
                    std::lock_guard<std::mutex> lk(media_import_job.mtx);
                    media_import_job.status_text =
                        "Extracting waveform " + std::to_string(i + 1) + "/" +
                        std::to_string(audio_streams.size()) + " for " + fname + "...";
                }
                auto p = splice::media::AudioPlayer::extract_waveform_peaks(
                    path, wave_bins, audio_streams[i].stream_index);
                if (i == 0) first_peaks = p;
                stream_peaks.emplace_back(audio_streams[i].stream_index, std::move(p));
                const float frac = static_cast<float>(i + 1) /
                                   static_cast<float>(std::max<size_t>(1, audio_streams.size()));
                media_import_job.progress.store(0.20f + frac * 0.78f);
            }

            splice::core::MediaItem item{};
            item.name = fname;
            item.path = path;
            item.duration = dur;
            item.width = vw;
            item.height = vh;
            item.fps = 60.0;
            item.has_video = has_v;
            item.has_audio = has_a;
            item.audio_stream_count = static_cast<int>(audio_streams.size());
            item.audio_peaks = std::move(first_peaks);
            item.audio_stream_peaks = std::move(stream_peaks);

            media_import_job.item = std::move(item);
            media_import_job.audio_streams = std::move(audio_streams);
            media_import_job.ok.store(true);
            media_import_job.progress.store(1.0f);
            media_import_job.done.store(true, std::memory_order_release);
        });
    };

    auto finalize_media_import = [&](splice::core::MediaItem item,
                                     const std::vector<splice::media::AudioStreamInfo>& audio_streams,
                                     bool place_on_timeline,
                                     splice::core::FolderId target_folder_id = 0) {
        const std::string path = item.path;
        const std::string fname = item.name;
        const double dur = item.duration;
        const bool has_v = item.has_video;
        const int vw = item.width;
        const int vh = item.height;
        item.folder_id = (target_folder_id != 0 && project.find_folder(target_folder_id) != nullptr)
                             ? target_folder_id
                             : active_media_folder_id;
        const auto media_id = project.add_media(std::move(item));

        if (place_on_timeline) {
            const double insert_at = tl_state.playhead;
            const double clip_len = dur; // Full clip duration (no 20s cap)

            auto find_or_create_track = [&](splice::core::TrackType type) -> splice::core::TrackId {
                const double ins_end = insert_at + clip_len;
                for (const auto& t : project.tracks) {
                    if (t.type != type || t.locked) continue;
                    bool overlaps = false;
                    for (const auto& c : t.clips) {
                        if (c.timeline_start < ins_end && c.timeline_end() > insert_at) {
                            overlaps = true;
                            break;
                        }
                    }
                    if (!overlaps) {
                        return t.id;
                    }
                }
                int count = 1;
                for (const auto& t : project.tracks) {
                    if (t.type == type) ++count;
                }
                const std::string tname = (type == splice::core::TrackType::Video)
                                              ? ("V" + std::to_string(count) + "  Video")
                                              : ("A" + std::to_string(count) + "  Audio");
                return project.add_track(tname, type);
            };

            std::optional<splice::core::ClipId> new_v_id;
            splice::core::TrackId target_v_track = 0;
            splice::core::Clip vc{};
            if (has_v) {
                target_v_track = find_or_create_track(splice::core::TrackType::Video);
                vc = {project.next_id(), media_id, target_v_track, fname,
                      insert_at, 0.0, clip_len, std::nullopt, {}, -1};
                new_v_id = vc.id;
            }

            // Place EVERY audio stream on its own track (A1, A2, A3...)
            for (size_t i = 0; i < audio_streams.size(); ++i) {
                const auto& as = audio_streams[i];
                const auto ta = find_or_create_track(splice::core::TrackType::Audio);
                const std::string alabel = (audio_streams.size() > 1)
                                               ? (fname + " [" + as.title + "]")
                                               : (fname + " (Audio)");
                splice::core::Clip ac{project.next_id(), media_id, ta, alabel,
                                      insert_at, 0.0, clip_len, std::nullopt,
                                      {}, as.stream_index};
                if (new_v_id.has_value()) {
                    if (i == 0) vc.linked_clip = ac.id;
                    ac.linked_clip = *new_v_id;
                }
                cmd_stack.execute(std::make_unique<splice::core::InsertClipCommand>(
                                      ta, std::move(ac), tl_state.insert_mode),
                                  project);
                if (!new_v_id && i == 0) {
                    tl_state.selected_clip = project.find_track(ta)->clips.back().id;
                }
            }

            if (new_v_id) {
                cmd_stack.execute(std::make_unique<splice::core::InsertClipCommand>(
                                      target_v_track, std::move(vc), tl_state.insert_mode),
                                  project);
                tl_state.selected_clip = *new_v_id;
                loaded_media_label = fname;
                decode_at_source_time(path, 0.0, true, true);
            }
        }
        status_toast = "Imported " + fname;
        std::println("[import] {} ({}x{}, {:.2f}s, V={} A={} tracks)",
                     fname, vw, vh, dur, has_v ? "Y" : "N", audio_streams.size());
    };

    auto import_media_file = [&](const std::string& path, bool place_on_timeline,
                                 splice::core::FolderId target_folder_id = 0) -> bool {
        if (path.empty() || !std::filesystem::exists(path)) {
            status_toast = "File not found: " + path;
            return false;
        }
        const splice::core::FolderId fid =
            (target_folder_id != 0) ? target_folder_id : active_media_folder_id;
        media_import_job.queue.push_back({path, place_on_timeline, fid});
        start_next_media_import();
        return true;
    };

    auto is_supported_media_ext = [](const std::filesystem::path& fp) -> bool {
        std::string ext = fp.extension().string();
        for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return ext == ".mp4" || ext == ".mkv" || ext == ".mov" || ext == ".webm" ||
               ext == ".avi" || ext == ".m4v" || ext == ".mp3" || ext == ".wav" ||
               ext == ".flac" || ext == ".ogg" || ext == ".m4a" || ext == ".aac" ||
               ext == ".opus" || ext == ".png" || ext == ".jpg" || ext == ".jpeg" ||
               ext == ".webp" || ext == ".bmp" || ext == ".tif" || ext == ".tiff";
    };

    auto import_os_folder = [&](const std::string& dir_path) {
        std::error_code ec;
        if (!std::filesystem::is_directory(dir_path, ec)) return;
        const auto before_m = project.media_bin;
        const auto before_f = project.media_folders;
        bool created_folder = false;
        int queued_count = 0;

        std::function<void(const std::filesystem::path&, splice::core::FolderId)> walk_dir =
            [&](const std::filesystem::path& cur_dir, splice::core::FolderId parent_fid) {
                std::string fname = cur_dir.filename().string();
                if (fname.empty()) fname = cur_dir.string();
                const auto new_fid = project.add_folder(fname, parent_fid, 0xFF8C6B42u);
                created_folder = true;

                std::vector<std::filesystem::directory_entry> entries;
                for (const auto& e : std::filesystem::directory_iterator(cur_dir, ec)) {
                    entries.push_back(e);
                }
                std::sort(entries.begin(), entries.end(),
                          [](const auto& a, const auto& b) { return a.path().filename() < b.path().filename(); });
                for (const auto& e : entries) {
                    if (e.is_directory(ec)) {
                        walk_dir(e.path(), new_fid);
                    } else if (e.is_regular_file(ec) && is_supported_media_ext(e.path())) {
                        media_import_job.queue.push_back({e.path().string(), false, new_fid});
                        ++queued_count;
                    }
                }
            };

        walk_dir(std::filesystem::path(dir_path), active_media_folder_id);
        if (created_folder) {
            cmd_stack.execute(
                std::make_unique<splice::core::MediaBinSnapshotCommand>(
                    "Import Folder", before_m, before_f, project.media_bin, project.media_folders),
                project);
            show_media_bin = true;
            start_next_media_import();
            status_toast = "Imported folder (" + std::to_string(queued_count) + " media file(s) queued)";
        }
    };

    auto open_import_dialog = [&]() {
        static const SDL_DialogFileFilter kFilters[] = {
            {"Media Files", "mp4;mkv;mov;webm;avi;mp3;wav;flac;ogg;m4a;aac"},
            {"Video Files", "mp4;mkv;mov;webm;avi"},
            {"Audio Files", "mp3;wav;flac;ogg;m4a;aac"},
            {"All Files", "*"},
        };
        SDL_ShowOpenFileDialog(on_file_dialog_result, &pending_imports, vk.window(),
                               kFilters, 4, nullptr, true);
    };

    auto open_project_dialog = [&]() {
        static const SDL_DialogFileFilter kProjFilters[] = {
            {"Splice Project", "splice"},
            {"All Files", "*"},
        };
        SDL_ShowOpenFileDialog(on_file_dialog_result, &pending_open_project, vk.window(),
                               kProjFilters, 2, nullptr, false);
    };

    auto save_project_as_dialog = [&]() {
        std::snprintf(save_name_buf, sizeof(save_name_buf), "%s.splice",
                      project.name.empty() ? "Untitled Project" : project.name.c_str());
        show_save_project_dialog = true;
    };

    auto browse_save_folder = [&]() {
        SDL_ShowOpenFolderDialog(on_file_dialog_result, &pending_save_dir, vk.window(),
                                 save_dir_buf[0] != '\0' ? save_dir_buf : nullptr, false);
    };

    auto browse_export_folder = [&]() {
        SDL_ShowOpenFolderDialog(on_file_dialog_result, &pending_export_dir, vk.window(),
                                 export_dir_buf[0] != '\0' ? export_dir_buf : nullptr, false);
    };

    auto reset_media_runtime_state = [&]() {
        audio_player.pause();
        audio_player.clear_feeds();
        active_audio_path.clear();
        active_video_path.clear();
        decoder.close();
        async_decoder.close();
        layer_decoders.clear();
        layer_last_pts.clear();
        layer_last_clip_id.clear();
        layer_last_path.clear();
        layer_gpu_cache.clear();
        gen_gpu_cache.clear();
        cached_preview_override = nullptr;
        frame_cache.clear();
        src_frame.destroy();
        loaded_media_label = "(no media loaded)";
        last_decoded_src_time = -1.0;
        last_scrub_target_sec = -1.0;
        last_scrub_seek_ns = 0;
        was_scrubbing = false;
        await_scrub_frame = false;
        multi_await_scrub_frame = false;
        last_async_clip_id = 0;
        last_layer_sig = 0;
        last_preview_slot = 0;
        active_media_folder_id = 0;
        tl_state.playhead = 0.0;
        tl_state.playing = false;
        tl_state.selected_clip.reset();
        tl_state.second_selected_clip.reset();
        cmd_stack.clear();
    };

    auto create_new_project = [&](const std::string& name, int w, int h, double fps) {
        proj_load_job.join_if_needed();
        proj_load_job.active = true;
        proj_load_job.is_create = true;
        proj_load_job.done.store(false);
        proj_load_job.ok.store(true);
        proj_load_job.progress.store(0.25f);
        proj_load_job.create_start_sec = ImGui::GetTime();
        {
            std::lock_guard<std::mutex> lk(proj_load_job.mtx);
            proj_load_job.status_text = "Creating project \"" + (name.empty() ? "Untitled Project" : name) + "\"...";
        }
        reset_media_runtime_state();
        project = splice::core::Project{};
        project.name = name.empty() ? "Untitled Project" : name;
        project.width = w;
        project.height = h;
        project.fps = fps;
        project.add_track("V1  Video", splice::core::TrackType::Video);
        project.add_track("A1  Audio", splice::core::TrackType::Audio);
        current_project_path.clear();
        in_start_screen = false;
        status_toast = "Created project: " + project.name;
    };

    auto do_load_project = [&](const std::string& path) -> bool {
        proj_load_job.join_if_needed();
        proj_load_job.active = true;
        proj_load_job.is_create = false;
        proj_load_job.done.store(false);
        proj_load_job.ok.store(false);
        proj_load_job.progress.store(0.05f);
        proj_load_job.path = path;
        proj_load_job.loaded_project = splice::core::Project{};
        {
            std::lock_guard<std::mutex> lk(proj_load_job.mtx);
            proj_load_job.status_text = "Opening " + std::filesystem::path(path).filename().string() + "...";
            proj_load_job.error_text.clear();
        }

        proj_load_job.worker = std::thread([&proj_load_job, path]() {
            splice::core::Project loaded;
            std::string load_err;
            if (!splice::core::load_project(path, loaded, &load_err)) {
                {
                    std::lock_guard<std::mutex> lk(proj_load_job.mtx);
                    proj_load_job.error_text = load_err;
                    proj_load_job.status_text = load_err;
                }
                proj_load_job.ok.store(false);
                proj_load_job.progress.store(1.0f);
                proj_load_job.done.store(true, std::memory_order_release);
                return;
            }
            proj_load_job.progress.store(0.20f);

            // Count audio media items for smooth progress reporting
            size_t total_audio_items = 0;
            for (const auto& m : loaded.media_bin) {
                if (m.has_audio && std::filesystem::exists(m.path)) {
                    ++total_audio_items;
                }
            }

            size_t done_audio = 0;
            for (auto& m : loaded.media_bin) {
                if (m.has_audio && std::filesystem::exists(m.path)) {
                    {
                        std::lock_guard<std::mutex> lk(proj_load_job.mtx);
                        proj_load_job.status_text =
                            "Analyzing audio: " + m.name + " (" +
                            std::to_string(done_audio + 1) + "/" +
                            std::to_string(total_audio_items) + ")...";
                    }
                    const auto streams = splice::media::AudioPlayer::probe_audio_streams(m.path);
                    m.audio_stream_count = static_cast<int>(streams.size());
                    m.audio_stream_peaks.clear();
                    m.audio_peaks.clear();
                    const size_t wave_bins = std::clamp(
                        static_cast<size_t>(std::max(1.0, m.duration) * 100.0), size_t{2048}, size_t{65536});
                    for (size_t i = 0; i < streams.size(); ++i) {
                        auto p = splice::media::AudioPlayer::extract_waveform_peaks(
                            m.path, wave_bins, streams[i].stream_index);
                        if (i == 0) m.audio_peaks = p;
                        m.audio_stream_peaks.emplace_back(streams[i].stream_index, std::move(p));
                        const float sub_p = static_cast<float>(i + 1) / static_cast<float>(std::max<size_t>(1, streams.size()));
                        const float frac = (static_cast<float>(done_audio) + sub_p) /
                                           static_cast<float>(std::max<size_t>(1, total_audio_items));
                        proj_load_job.progress.store(0.20f + 0.75f * frac);
                    }
                    ++done_audio;
                }
            }

            {
                std::lock_guard<std::mutex> lk(proj_load_job.mtx);
                proj_load_job.status_text = "Finalizing project...";
            }
            proj_load_job.loaded_project = std::move(loaded);
            proj_load_job.progress.store(1.0f);
            proj_load_job.ok.store(true);
            proj_load_job.done.store(true, std::memory_order_release);
        });
        return true;
    };

    static double last_autosave_time = 0.0;
    constexpr double kAutosaveIntervalSec = 120.0; // 2 minutes
    constexpr int kMaxBackupCopies = 5;

    auto do_save_project = [&](const std::string& path, bool is_autosave = false) -> bool {
        std::string target = path;
        if (target.size() < 7 || target.substr(target.size() - 7) != ".splice") {
            target += ".splice";
        }
        // Derive project title from filename stem when still using default placeholder
        if (project.name.empty() || project.name == "Untitled Project") {
            const std::string stem = std::filesystem::path(target).stem().string();
            if (!stem.empty()) {
                project.name = stem;
            }
        }
        // Rotate up to 5 rolling backup copies in <parent>/Backups/ before overwriting
        if (std::filesystem::exists(target)) {
            std::error_code ec;
            const std::filesystem::path tp(target);
            const std::filesystem::path bdir = tp.parent_path() / "Backups";
            const std::string stem = tp.stem().string();
            std::filesystem::create_directories(bdir, ec);
            if (!ec) {
                for (int bi = kMaxBackupCopies; bi >= 2; --bi) {
                    const std::filesystem::path src = bdir / (stem + ".backup" + std::to_string(bi - 1) + ".splice");
                    const std::filesystem::path dst = bdir / (stem + ".backup" + std::to_string(bi) + ".splice");
                    if (std::filesystem::exists(src, ec)) {
                        std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
                    }
                }
                const std::filesystem::path dst1 = bdir / (stem + ".backup1.splice");
                std::filesystem::copy_file(tp, dst1, std::filesystem::copy_options::overwrite_existing, ec);
            }
        }
        // Save current view state into active sequence before writing project
        project.ensure_main_timeline();
        if (auto* cur_seq = project.find_sequence(project.active_timeline_id)) {
            cur_seq->saved_playhead = tl_state.playhead;
            cur_seq->saved_zoom_pps = tl_state.pixels_per_second;
            cur_seq->saved_scroll_x = tl_state.scroll_x;
            cur_seq->saved_video_scroll_y = tl_state.video_scroll_y;
            cur_seq->saved_audio_scroll_y = tl_state.audio_scroll_y;
            cur_seq->saved_video_pane_frac = tl_state.video_pane_frac;
        }
        project.sync_active_to_sequence();

        // Persist per-project timeline playhead, zoom, scroll, and divider state
        project.saved_playhead = tl_state.playhead;
        project.saved_zoom_pps = tl_state.pixels_per_second;
        project.saved_scroll_x = tl_state.scroll_x;
        project.saved_video_scroll_y = tl_state.video_scroll_y;
        project.saved_audio_scroll_y = tl_state.audio_scroll_y;
        project.saved_video_pane_frac = tl_state.video_pane_frac;

        std::string save_err;
        if (!splice::core::save_project(project, target, &save_err)) {
            status_toast = save_err;
            return false;
        }
        current_project_path = target;
        last_autosave_time = ImGui::GetTime();
        const std::string parent_dir = std::filesystem::path(target).parent_path().string();
        if (!parent_dir.empty()) {
            settings.project_dir = parent_dir;
            std::snprintf(save_dir_buf, sizeof(save_dir_buf), "%s", parent_dir.c_str());
            splice::core::save_settings(settings);
        }
        splice::core::add_recent_project(project.name, target);
        recent_projects = splice::core::load_recent_projects();
        if (is_autosave) {
            status_toast = "Auto-saved (5 backups in Backups/)";
            std::println("[autosave] Saved: {}", target);
        } else {
            status_toast = "Saved " + target;
            std::println("[project] Saved: {}", target);
        }
        return true;
    };

    if (!media_path.empty() && std::filesystem::exists(media_path)) {
        if (media_path.size() >= 7 && media_path.substr(media_path.size() - 7) == ".splice") {
            do_load_project(media_path);
        } else {
            in_start_screen = false;
            import_media_file(media_path, true);
            cmd_stack.clear();
        }
    }

    // Live push-constant parameters (updated from Properties or selected clip keyframes)
    splice::gfx::TransformColorParams tc{};
    float rotation_deg = 0.0f;
    splice::gfx::CompositeParams cp{};
    bool dirty = true;
    bool build_default_dock = !std::filesystem::exists("splice_layout.ini");

    auto setup_default_dock_layout = [](ImGuiID dockspace_id) {
        ImGui::DockBuilderRemoveNode(dockspace_id);
        ImGui::DockBuilderAddNode(dockspace_id, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodeSize(dockspace_id, ImGui::GetMainViewport()->WorkSize);

        ImGuiID dock_top = dockspace_id;
        ImGuiID dock_bottom = 0;
        ImGui::DockBuilderSplitNode(dock_top, ImGuiDir_Down, 0.34f, &dock_bottom, &dock_top);

        ImGuiID dock_right = 0;
        ImGui::DockBuilderSplitNode(dock_top, ImGuiDir_Right, 0.27f, &dock_right, &dock_top);

        // Default workspace: Preview (top-left) + Properties Inspector (top-right) + Timeline (bottom)
        ImGui::DockBuilderDockWindow("Preview", dock_top);
        ImGui::DockBuilderDockWindow("Properties", dock_right);
        ImGui::DockBuilderDockWindow("Timeline", dock_bottom);

        // Pre-assign dock slots for optional panels when toggled on
        ImGuiID dock_left = 0;
        ImGui::DockBuilderSplitNode(dock_top, ImGuiDir_Left, 0.22f, &dock_left, &dock_top);
        ImGui::DockBuilderDockWindow("Media Bin", dock_left);
        ImGui::DockBuilderDockWindow("Shortcuts", dock_right);

        ImGuiID dock_graph = 0;
        ImGui::DockBuilderSplitNode(dock_bottom, ImGuiDir_Right, 0.34f, &dock_graph, &dock_bottom);
        ImGui::DockBuilderDockWindow("Graph Editor", dock_graph);
        ImGui::DockBuilderFinish(dockspace_id);
    };

    auto dispatch_preview = [&]() {
        if (!src_frame.is_valid() || !composited.is_valid()) {
            return;
        }
        tc.rotation_rad = rotation_deg * (3.14159265f / 180.0f);
        splice::gfx::TransformColorParams ptc = tc;
        if (src_frame.width() > 0 && src_frame.height() > 0) {
            const float src_a = static_cast<float>(src_frame.width()) / static_cast<float>(src_frame.height());
            const float dst_a = static_cast<float>(composited.width()) / static_cast<float>(composited.height());
            if (src_a > dst_a) {
                ptc.src_fit_x = 1.0f;
                ptc.src_fit_y = dst_a / src_a;
            } else {
                ptc.src_fit_x = src_a / dst_a;
                ptc.src_fit_y = 1.0f;
            }
        }
        compute.run_preview_pass(src_frame, transformed, base, composited, ptc, cp, &err);
        dirty = false;
    };

    struct ActiveVideoLayer {
        const splice::core::Track* track = nullptr;
        const splice::core::Clip* clip = nullptr;
        double override_src_time = -1.0;   // >= 0 for CrossDissolve pre-roll/post-roll
        float transition_opacity = -1.0f;  // >= 0 overrides clip's own CrossDissolve fade
        bool is_dissolve_layer = false;    // keys decoder/GPU cache by clip->id so A/B never swap at cut!
    };

    // Returns ALL active video layers at time `t` in bottom-to-top compositing order
    // (V1 first, then V2 on top, V3 on top, ...).
    // For true Cross Dissolve at a cut, emits BOTH clips simultaneously (outgoing A at 1.0,
    // incoming B blended on top with u in [0..1]) so it NEVER dips through black!
    // Resolve nested compound clip timelines recursively (max depth 8) so preview & export
    // render compound clips seamlessly with their inner video layers.
    std::function<void(const std::vector<splice::core::Track>&, double, float, int,
                       std::vector<ActiveVideoLayer>&)>
        collect_video_layers_recursive =
            [&](const std::vector<splice::core::Track>& tracks,
                double t, float parent_opacity, int depth,
                std::vector<ActiveVideoLayer>& layers) {
        if (depth > 8) return;
        for (auto it = tracks.rbegin(); it != tracks.rend(); ++it) {
            if (it->type != splice::core::TrackType::Video || it->muted) {
                continue;
            }
            const size_t n = it->clips.size();
            for (size_t ci = 0; ci < n; ++ci) {
                const auto& c = it->clips[ci];
                if (!c.enabled || !c.contains_time(t)) continue;

                const double local_t = t - c.timeline_start;
                if (c.is_compound()) {
                    if (*c.compound_timeline_id == project.active_timeline_id) continue;
                    const double inner_t = c.source_time_at(local_t);
                    const float comp_op = (parent_opacity < 0.0f ? 1.0f : parent_opacity) * c.fade_multiplier(local_t);
                    if (const auto* seq = project.find_sequence(*c.compound_timeline_id)) {
                        collect_video_layers_recursive(seq->tracks, inner_t, comp_op, depth + 1, layers);
                    }
                    continue;
                }
                const double dur = std::max(1e-4, c.duration());
                const double rem = dur - local_t;
                bool emitted_dissolve = false;

                // Outgoing half of a Cross Dissolve cut: [cut - d_out, cut)
                if (c.transition_out == splice::core::TransitionKind::CrossDissolve &&
                    c.transition_out_dur > 1e-4 && rem < c.transition_out_dur) {
                    const splice::core::Clip* next_c = nullptr;
                    for (const auto& nc : it->clips) {
                        if (nc.enabled && nc.id != c.id &&
                            std::abs(nc.timeline_start - c.timeline_end()) <= 0.15) {
                            next_c = &nc;
                            break;
                        }
                    }
                    if (next_c) {
                        const double d_out = c.transition_out_dur;
                        const double d_in = (next_c->transition_in == splice::core::TransitionKind::CrossDissolve &&
                                             next_c->transition_in_dur > 1e-4)
                                                ? next_c->transition_in_dur
                                                : 0.0;
                        const double total_d = std::max(1e-4, d_out + d_in);
                        const float u_lin = std::clamp(static_cast<float>((d_out - rem) / total_d), 0.0f, 1.0f);
                        const float u = u_lin * u_lin * (3.0f - 2.0f * u_lin); // smooth S-curve dissolve
                        const double next_spd = std::max(1e-4, static_cast<double>(std::abs(next_c->speed)));
                        const double partner_t = std::max(0.0, next_c->in_point - rem * next_spd);
                        const float op_mul = (parent_opacity < 0.0f) ? 1.0f : parent_opacity;
                        layers.push_back({&(*it), &c, -1.0, op_mul, true});
                        layers.push_back({&(*it), next_c, partner_t, op_mul * u, true});
                        emitted_dissolve = true;
                    }
                }

                // Incoming half of a Cross Dissolve cut: [cut, cut + d_in)
                if (!emitted_dissolve &&
                    c.transition_in == splice::core::TransitionKind::CrossDissolve &&
                    c.transition_in_dur > 1e-4 && local_t < c.transition_in_dur) {
                    const splice::core::Clip* prev_c = nullptr;
                    for (const auto& pc : it->clips) {
                        if (pc.enabled && pc.id != c.id &&
                            std::abs(pc.timeline_end() - c.timeline_start) <= 0.15) {
                            prev_c = &pc;
                            break;
                        }
                    }
                    if (prev_c) {
                        const double d_in = c.transition_in_dur;
                        const double d_out = (prev_c->transition_out == splice::core::TransitionKind::CrossDissolve &&
                                              prev_c->transition_out_dur > 1e-4)
                                                 ? prev_c->transition_out_dur
                                                 : 0.0;
                        const double total_d = std::max(1e-4, d_out + d_in);
                        const float u_lin = std::clamp(static_cast<float>((d_out + local_t) / total_d), 0.0f, 1.0f);
                        const float u = u_lin * u_lin * (3.0f - 2.0f * u_lin); // smooth S-curve dissolve
                        const double prev_spd = std::max(1e-4, static_cast<double>(std::abs(prev_c->speed)));
                        double partner_t = prev_c->out_point + local_t * prev_spd;
                        if (const auto* pm = project.find_media(prev_c->media_id); pm && pm->duration > 0.1) {
                            partner_t = std::min(partner_t, std::max(0.0, pm->duration - 0.05));
                        }
                        const float op_mul = (parent_opacity < 0.0f) ? 1.0f : parent_opacity;
                        layers.push_back({&(*it), prev_c, partner_t, op_mul, true});
                        layers.push_back({&(*it), &c, -1.0, op_mul * u, true});
                        emitted_dissolve = true;
                    }
                }

                if (!emitted_dissolve) {
                    const double eff_src_override =
                        (depth > 0 && !c.is_generator()) ? c.source_time_at(local_t) : -1.0;
                    layers.push_back({&(*it), &c, eff_src_override, parent_opacity, false});
                }
                break;
            }
        }
    };

    auto find_active_video_clips = [&](double t) -> std::vector<ActiveVideoLayer> {
        std::vector<ActiveVideoLayer> layers;
        collect_video_layers_recursive(project.tracks, t, -1.0f, 0, layers);
        return layers;
    };

    auto find_active_video_clip = [&](double t) -> const splice::core::Clip* {
        for (const auto& track : project.tracks) {
            if (track.type != splice::core::TrackType::Video || track.muted) {
                continue;
            }
            for (const auto& c : track.clips) {
                if (c.enabled && c.contains_time(t)) {
                    return &c;
                }
            }
        }
        return nullptr;
    };

    // Composites ALL active video layers bottom-to-top with each clip's keyframes,
    // fade multiplier, and track blend mode + opacity into `composited`.
    // (multi_await_scrub_frame is declared above so reset_media_runtime_state() clears it)
    uint64_t multi_last_seek_ns = 0;
    double multi_last_seek_target = -1.0;
    std::unordered_map<splice::core::TrackId, bool> multi_await_partner;
    std::unordered_map<splice::core::TrackId, uint64_t> multi_partner_seek_ns;
    std::unordered_map<splice::core::TrackId, double> multi_partner_seek_target;
    auto compose_video_stack = [&](double t, bool force_seek, bool exact_seek,
                                   bool use_async_base = false,
                                   bool finish_for_sample = false) -> bool {
        const auto layers = find_active_video_clips(t);
        if (layers.empty()) {
            return false;
        }

        std::vector<splice::gfx::ComputePipeline::LayerPass> gpu_passes;
        gpu_passes.reserve(layers.size());
        bool any_drawn = false;
        const size_t n = layers.size();
        for (size_t li = 0; li < n; ++li) {
            const auto& layer = layers[li];
            const double local_t = t - layer.clip->timeline_start;
            const double dur = std::max(1e-4, layer.clip->duration());

            const splice::gfx::GpuFrame* active_layer_gpu = nullptr;
            bool got_frame = false;

            if (layer.clip->is_adjustment_layer()) {
                // Adjustment Layer: queued as a null-src pass inside the batched command buffer!
                if (!any_drawn || !composited.is_valid()) {
                    continue;
                }
                const auto ev = layer.clip->effects.evaluate(local_t);
                splice::gfx::TransformColorParams ltc{};
                ltc.brightness = ev.brightness;
                ltc.contrast = ev.contrast;
                ltc.saturation = ev.saturation;
                ltc.blur_strength = layer.clip->effects.blur_strength.empty()
                                        ? layer.clip->blur_strength
                                        : ev.blur_strength;
                ltc.vignette_strength = layer.clip->effects.vignette_strength.empty()
                                            ? layer.clip->vignette_strength
                                            : ev.vignette_strength;
                ltc.vignette_radius = layer.clip->effects.vignette_radius.empty()
                                          ? layer.clip->vignette_radius
                                          : ev.vignette_radius;

                splice::gfx::CompositeParams lcp{};
                lcp.opacity = ev.opacity * layer.clip->fade_multiplier(local_t) * layer.track->opacity;
                lcp.blend_mode = static_cast<uint32_t>(layer.track->blend_mode);

                gpu_passes.push_back({nullptr, ltc, lcp});
                any_drawn = true;
                continue;
            } else if (layer.clip->is_generator()) {
                // Ensure we have a canvas size (default to project dimensions)
                const uint32_t gw = composited.is_valid() ? composited.width()
                                                          : static_cast<uint32_t>(std::max(2, project.width));
                const uint32_t gh = composited.is_valid() ? composited.height()
                                                          : static_cast<uint32_t>(std::max(2, project.height));
                const auto& tp = layer.clip->text_props;
                char sig_buf[256]{};
                std::snprintf(sig_buf, sizeof(sig_buf),
                              "%d|%u|%u|%.1f|%d|%.3f,%.3f,%.3f,%.3f|%.3f,%.3f,%.3f,%.3f|%.3f,%.3f,%.3f,%.3f|",
                              static_cast<int>(layer.clip->kind), gw, gh, tp.font_size,
                              tp.bg_enabled ? 1 : 0,
                              tp.color[0], tp.color[1], tp.color[2], tp.color[3],
                              tp.bg_color[0], tp.bg_color[1], tp.bg_color[2], tp.bg_color[3],
                              tp.accent_color[0], tp.accent_color[1], tp.accent_color[2], tp.accent_color[3]);
                std::string sig = sig_buf;
                sig += tp.font_name;
                sig.push_back('|');
                sig += tp.text;
                sig.push_back('|');
                sig += tp.subtitle;

                auto& cached = gen_gpu_cache[layer.clip->id];
                if (cached.sig == sig && cached.gpu.is_valid()) {
                    active_layer_gpu = &cached.gpu;
                    got_frame = true;
                } else {
                    std::vector<uint8_t> gen_rgba;
                    if (font_registry.render_generator_rgba(*layer.clip, static_cast<int>(gw), static_cast<int>(gh), gen_rgba)) {
                        AVFrame* af = av_frame_alloc();
                        af->format = AV_PIX_FMT_RGBA;
                        af->width = static_cast<int>(gw);
                        af->height = static_cast<int>(gh);
                        if (av_frame_get_buffer(af, 32) == 0) {
                            for (uint32_t y = 0; y < gh; ++y) {
                                std::memcpy(af->data[0] + static_cast<size_t>(y) * af->linesize[0],
                                            gen_rgba.data() + static_cast<size_t>(y) * gw * 4,
                                            static_cast<size_t>(gw) * 4);
                            }
                            VkResult vr = VK_SUCCESS;
                            got_frame = cached.gpu.upload_cpu_frame_linear_mapped(vk, af, 0.0, &vr, &err);
                            if (got_frame) {
                                cached.sig = std::move(sig);
                                active_layer_gpu = &cached.gpu;
                            }
                        }
                        av_frame_free(&af);
                    }
                }
            } else {
                const auto* media = project.find_media(layer.clip->media_id);
                if (!media) continue;

                const bool is_still = splice::core::is_still_image_path(media->path);
                const double src_t = is_still
                                         ? 0.0
                                         : (layer.override_src_time >= 0.0
                                                ? layer.override_src_time
                                                : layer.clip->source_time_at(local_t));
                // Key CrossDissolve layers by clip->id (with high-bit tag) so Clip A and Clip B
                // each keep their OWN decoder & GPU buffer smoothly across the midpoint cut
                // without swapping or jumping at t == cut_t!
                const splice::core::TrackId tid_key = layer.is_dissolve_layer
                                                          ? (layer.clip->id | (1ULL << 63))
                                                          : layer.track->id;
                auto& lgpu = layer_gpu_cache[tid_key];
                bool decoded_new = false;

                if (is_still) {
                    if (const auto* sg = get_or_load_still_gpu(media->path)) {
                        active_layer_gpu = sg;
                        got_frame = true;
                    }
                } else if (const auto* cf = frame_cache.get(Nv12LruCache::make_key(media->path, src_t, project.fps));
                           cf && cf->gpu.is_valid()) {
                    // Instant zero-copy VRAM cache hit (especially smooth for scrubbing/replaying cuts!)
                    active_layer_gpu = &cf->gpu;
                    got_frame = true;
                    layer_last_pts[tid_key] = cf->pts_sec;
                    if (li == 0 && !layer.is_dissolve_layer) {
                        last_decoded_src_time = cf->pts_sec;
                    }
                } else if (use_async_base && li == 0 && !layer.is_dissolve_layer && !settings.decode_on_main_thread) {
                    // Reuse the background async_decoder for the base video layer so entering/leaving
                    // Text, Image, or FX overlays never re-opens a decoder or blocks the UI thread!
                    const double frame_tol = 1.0 / std::max(1.0, project.fps);
                    const bool need_open = (!async_decoder.is_open() || async_decoder.path() != media->path);
                    const bool clip_changed = (layer_last_clip_id[tid_key] != layer.clip->id);
                    const bool target_moved = (std::abs(src_t - multi_last_seek_target) >= frame_tol * 0.5);
                    const uint64_t now_ns = SDL_GetTicksNS();
                    const bool throttle_ok = (now_ns - multi_last_seek_ns) >= 65'000'000ULL;

                    if (need_open) {
                        async_decoder.open(media->path, true);
                        async_decoder.request_seek(src_t, true);
                        active_video_path = media->path;
                        layer_last_clip_id[tid_key] = layer.clip->id;
                        layer_last_path[tid_key] = media->path;
                        multi_last_seek_target = src_t;
                        multi_last_seek_ns = now_ns;
                        multi_await_scrub_frame = true;
                    } else if (clip_changed) {
                        const bool contiguous_split =
                            (layer_last_pts[tid_key] >= 0.0 &&
                             std::abs(src_t - layer_last_pts[tid_key]) <= 0.12 &&
                             layer_last_path[tid_key] == media->path && !force_seek);
                        layer_last_clip_id[tid_key] = layer.clip->id;
                        layer_last_path[tid_key] = media->path;
                        if (!contiguous_split) {
                            async_decoder.request_seek(src_t, true);
                            multi_last_seek_target = src_t;
                            multi_last_seek_ns = now_ns;
                            multi_await_scrub_frame = true;
                        }
                    } else if (force_seek && (exact_seek || (target_moved && throttle_ok))) {
                        async_decoder.request_seek(src_t, exact_seek);
                        multi_last_seek_target = src_t;
                        multi_last_seek_ns = now_ns;
                        multi_await_scrub_frame = true;
                    }

                    splice::media::DecodedFrameInfo info{};
                    const bool need_initial_frame = !lgpu.is_valid();
                    bool got_async = false;
                    if (multi_await_scrub_frame || need_initial_frame) {
                        got_async = async_decoder.try_pop_for_time(src_t, frame_tol, scratch_av, &info, true);
                        if (got_async) {
                            multi_await_scrub_frame = false;
                        }
                    } else if (tl_state.playing && !force_seek) {
                        got_async = async_decoder.try_pop_next(scratch_av, &info);
                    }
                    if (got_async) {
                        if (scratch_av->format == AV_PIX_FMT_VAAPI) {
                            av_frame_unref(sw_transfer_av);
                            if (av_hwframe_transfer_data(sw_transfer_av, scratch_av, 0) == 0) {
                                VkResult vr = VK_SUCCESS;
                                decoded_new = lgpu.upload_cpu_frame_linear_mapped(vk, sw_transfer_av, info.pts_seconds, &vr, &err);
                            }
                            av_frame_unref(sw_transfer_av);
                        } else {
                            VkResult vr = VK_SUCCESS;
                            decoded_new = lgpu.upload_cpu_frame_linear_mapped(vk, scratch_av, info.pts_seconds, &vr, &err);
                        }
                        av_frame_unref(scratch_av);
                        layer_last_pts[tid_key] = info.pts_seconds;
                        last_decoded_src_time = info.pts_seconds;
                    }
                } else if (use_async_base && !settings.decode_on_main_thread &&
                           ((layer.is_dissolve_layer && (li == 0 || li == 1)) ||
                            (!layer.is_dissolve_layer && li == 1))) {
                    // Dedicated background decode thread for the 2nd stacked video layer (or both
                    // halves of a Cross Dissolve) so stacked clips never block the UI/playhead!
                    auto& adec = (li == 0) ? async_decoder : async_partner_decoder;
                    const double frame_tol = 1.0 / std::max(1.0, project.fps);
                    const bool need_open = (!adec.is_open() || adec.path() != media->path);
                    const bool clip_changed = (layer_last_clip_id[tid_key] != layer.clip->id);
                    const bool target_moved = (std::abs(src_t - multi_partner_seek_target[tid_key]) >= frame_tol * 0.5);
                    const uint64_t now_ns = SDL_GetTicksNS();
                    const bool throttle_ok = (now_ns - multi_partner_seek_ns[tid_key]) >= 65'000'000ULL;

                    if (need_open) {
                        adec.open(media->path, true);
                        adec.request_seek(src_t, true);
                        if (li == 0) active_video_path = media->path;
                        layer_last_clip_id[tid_key] = layer.clip->id;
                        layer_last_path[tid_key] = media->path;
                        multi_partner_seek_target[tid_key] = src_t;
                        multi_partner_seek_ns[tid_key] = now_ns;
                        multi_await_partner[tid_key] = true;
                    } else if (clip_changed) {
                        layer_last_clip_id[tid_key] = layer.clip->id;
                        layer_last_path[tid_key] = media->path;
                        adec.request_seek(src_t, true);
                        multi_partner_seek_target[tid_key] = src_t;
                        multi_partner_seek_ns[tid_key] = now_ns;
                        multi_await_partner[tid_key] = true;
                    } else if (force_seek && (exact_seek || (target_moved && throttle_ok))) {
                        adec.request_seek(src_t, exact_seek);
                        multi_partner_seek_target[tid_key] = src_t;
                        multi_partner_seek_ns[tid_key] = now_ns;
                        multi_await_partner[tid_key] = true;
                    }

                    splice::media::DecodedFrameInfo info{};
                    const bool need_initial = !lgpu.is_valid();
                    bool got_async = false;
                    if (multi_await_partner[tid_key] || need_initial) {
                        got_async = adec.try_pop_for_time(src_t, frame_tol, scratch_av, &info, true);
                        if (got_async) multi_await_partner[tid_key] = false;
                    } else if (tl_state.playing && !force_seek) {
                        got_async = adec.try_pop_next(scratch_av, &info);
                    }
                    if (got_async) {
                        if (scratch_av->format == AV_PIX_FMT_VAAPI) {
                            av_frame_unref(sw_transfer_av);
                            if (av_hwframe_transfer_data(sw_transfer_av, scratch_av, 0) == 0) {
                                VkResult vr = VK_SUCCESS;
                                decoded_new = lgpu.upload_cpu_frame_linear_mapped(vk, sw_transfer_av, info.pts_seconds, &vr, &err);
                                if (decoded_new) {
                                    frame_cache.put_from_sw_frame(
                                        vk, Nv12LruCache::make_key(media->path, info.pts_seconds, project.fps),
                                        sw_transfer_av, info.pts_seconds, compute_cache_budget_bytes());
                                }
                            }
                            av_frame_unref(sw_transfer_av);
                        } else {
                            VkResult vr = VK_SUCCESS;
                            decoded_new = lgpu.upload_cpu_frame_linear_mapped(vk, scratch_av, info.pts_seconds, &vr, &err);
                            if (decoded_new && scratch_av->format == AV_PIX_FMT_NV12) {
                                frame_cache.put_from_sw_frame(
                                    vk, Nv12LruCache::make_key(media->path, info.pts_seconds, project.fps),
                                    scratch_av, info.pts_seconds, compute_cache_budget_bytes());
                            }
                        }
                        av_frame_unref(scratch_av);
                        layer_last_pts[tid_key] = info.pts_seconds;
                    }
                    if (multi_await_partner[tid_key]) {
                        multi_await_scrub_frame = true;
                    }
                } else {
                    // Per-track decoder & persistent GPU frame buffer (avoids collisions when two
                    // stacked tracks reference the exact same media file!).
                    auto& ldec = layer_decoders[tid_key];
                    if (!ldec.is_open() || layer_last_path[tid_key] != media->path) {
                        ldec.close();
                        if (!ldec.open(media->path, true)) continue;
                        layer_last_pts[tid_key] = -1.0;
                        layer_last_clip_id[tid_key] = 0;
                        layer_last_path[tid_key] = media->path;
                        layer_last_seek_ns[tid_key] = 0;
                        layer_last_seek_target[tid_key] = -1.0;
                    }
                    const double prev_pts = layer_last_pts[tid_key];
                    const double frame_tol = 1.0 / std::max(1.0, project.fps);
                    const double delta = src_t - prev_pts;
                    const bool same_clip = (layer_last_clip_id[tid_key] == layer.clip->id);
                    const uint64_t now_ns = SDL_GetTicksNS();
                    const bool seek_moved = std::abs(src_t - layer_last_seek_target[tid_key]) >= frame_tol * 0.5;
                    const bool seek_throttle_ok = (now_ns - layer_last_seek_ns[tid_key]) >= 65'000'000ULL;
                    const bool skip_scrub_seek = force_seek && !exact_seek && lgpu.is_valid() &&
                                                 same_clip && (!seek_moved || !seek_throttle_ok);
                    const bool hold_current = skip_scrub_seek ||
                                              (!force_seek && same_clip && lgpu.is_valid() &&
                                               prev_pts >= 0.0 && std::abs(delta) <= frame_tol * 0.5);
                    if (hold_current) {
                        // Slow-mo / freeze frame / throttled scrub frame: reuse current decoded frame
                        decoded_new = false;
                    } else {
                        const bool seq_ok = !force_seek && same_clip && prev_pts >= 0.0 &&
                                            delta > frame_tol * 0.5 && delta < 0.35;
                        if (!seq_ok) {
                            ldec.seek_seconds(src_t, exact_seek, nullptr);
                            layer_last_clip_id[tid_key] = layer.clip->id;
                            layer_last_seek_ns[tid_key] = now_ns;
                            layer_last_seek_target[tid_key] = src_t;
                        }
                        // Advance decoder until PTS reaches target src_t (handles fast-forward 2x/4x/etc.
                        // smoothly without playing 1x and hard-jumping every 0.35s!).
                        splice::media::DecodedFrameInfo info{};
                        bool got_any = false;
                        while (ldec.decode_next_video_frame(scratch_av, &info, false)) {
                            got_any = true;
                            layer_last_pts[tid_key] = info.pts_seconds;
                            if (!exact_seek || info.pts_seconds >= src_t - frame_tol * 0.5) {
                                break;
                            }
                            av_frame_unref(scratch_av);
                        }
                        if (got_any) {
                            if (scratch_av->format == AV_PIX_FMT_VAAPI) {
                                av_frame_unref(sw_transfer_av);
                                if (av_hwframe_transfer_data(sw_transfer_av, scratch_av, 0) == 0) {
                                    VkResult vr = VK_SUCCESS;
                                    decoded_new = lgpu.upload_cpu_frame_linear_mapped(vk, sw_transfer_av, info.pts_seconds, &vr, &err);
                                }
                                av_frame_unref(sw_transfer_av);
                            } else {
                                VkResult vr = VK_SUCCESS;
                                decoded_new = lgpu.upload_cpu_frame_linear_mapped(vk, scratch_av, info.pts_seconds, &vr, &err);
                            }
                            av_frame_unref(scratch_av);
                        }
                    }
                }
                if (!is_still && !active_layer_gpu) {
                    got_frame = decoded_new || lgpu.is_valid();
                    if (got_frame && lgpu.is_valid()) {
                        active_layer_gpu = &lgpu;
                    } else if (li == 0 && src_frame.is_valid() && active_video_path == media->path) {
                        // Seamless handoff from single-layer preview while the first multi-layer
                        // frame is still in flight on the background decode thread.
                        active_layer_gpu = &src_frame;
                        got_frame = true;
                    }
                }
            }
            if (!got_frame || !active_layer_gpu) continue;
            const splice::gfx::GpuFrame& layer_gpu = *active_layer_gpu;

            // Keep canvas targets at project resolution so overlaid images/videos with
            // different aspect ratios never resize the canvas or video tracks below.
            const uint32_t canvas_w = static_cast<uint32_t>(std::max(2, project.width) & ~1);
            const uint32_t canvas_h = static_cast<uint32_t>(std::max(2, project.height) & ~1);
            if (!composited.is_valid() || composited.width() != canvas_w ||
                composited.height() != canvas_h) {
                vk.wait_idle();
                if (preview_tex != ImTextureID_Invalid) {
                    imgui.unregister_texture(preview_tex);
                    preview_tex = ImTextureID_Invalid;
                }
                for (int s = 0; s < 2; ++s) {
                    if (preview_tex_ring[s] != ImTextureID_Invalid) {
                        imgui.unregister_texture(preview_tex_ring[s]);
                        preview_tex_ring[s] = ImTextureID_Invalid;
                    }
                    transformed_ring[s].create(vk, canvas_w, canvas_h, &err);
                    composited_ring[s].create(vk, canvas_w, canvas_h, &err);
                    preview_tex_ring[s] = imgui.register_texture(
                        composited_ring[s].view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                }
                transformed.create(vk, canvas_w, canvas_h, &err);
                base.create(vk, canvas_w, canvas_h, &err);
                comp_ping.create(vk, canvas_w, canvas_h, &err);
                composited.create(vk, canvas_w, canvas_h, &err);
                base.clear_cpu(0, 0, 0, 255);
                if (canvas_w >= 2 && canvas_h >= 2) {
                    export_nv12_y.create(vk, canvas_w, canvas_h, nullptr, VK_FORMAT_R8_UNORM);
                    export_nv12_uv.create(vk, canvas_w / 2, canvas_h / 2, nullptr, VK_FORMAT_R8G8_UNORM);
                }
                preview_tex = imgui.register_texture(
                    composited.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }

            const auto ev = layer.clip->effects.evaluate(local_t);
            splice::gfx::TransformColorParams ltc{};
            ltc.pos_x = ev.pos_x;
            ltc.pos_y = ev.pos_y;
            ltc.scale_x = ev.scale_x;
            ltc.scale_y = ev.scale_y;
            ltc.rotation_rad = ev.rotation_deg * (3.14159265f / 180.0f);
            ltc.brightness = ev.brightness;
            ltc.contrast = ev.contrast;
            ltc.saturation = ev.saturation;
            if (layer_gpu.width() > 0 && layer_gpu.height() > 0 && canvas_w > 0 && canvas_h > 0) {
                const float src_a = static_cast<float>(layer_gpu.width()) / static_cast<float>(layer_gpu.height());
                const float dst_a = static_cast<float>(canvas_w) / static_cast<float>(canvas_h);
                if (src_a > dst_a) {
                    ltc.src_fit_x = 1.0f;
                    ltc.src_fit_y = dst_a / src_a;
                } else {
                    ltc.src_fit_x = src_a / dst_a;
                    ltc.src_fit_y = 1.0f;
                }
            }

            // Transition multiplier:
            // - CrossDissolve at a cut is already blended simultaneously via layer.transition_opacity!
            // - DipToBlack fades opacity to 0 over pure black.
            // - DipToWhite keeps opacity at 1.0 and ramps contrast -> 0, brightness -> +0.5 (100% pure white!).
            float trans_mul = 1.0f;
            if (layer.transition_opacity >= 0.0f) {
                trans_mul = layer.transition_opacity;
            } else {
                if (layer.clip->transition_in != splice::core::TransitionKind::None &&
                    layer.clip->transition_in_dur > 1e-4 && local_t < layer.clip->transition_in_dur) {
                    const float p = std::clamp(static_cast<float>(local_t / layer.clip->transition_in_dur), 0.0f, 1.0f);
                    if (layer.clip->transition_in == splice::core::TransitionKind::DipToWhite) {
                        ltc.contrast *= p;
                        ltc.brightness = ltc.brightness * p + (1.0f - p) * 0.5f;
                    } else {
                        trans_mul = std::min(trans_mul, p);
                    }
                }
                const double rem = dur - local_t;
                if (layer.clip->transition_out != splice::core::TransitionKind::None &&
                    layer.clip->transition_out_dur > 1e-4 && rem < layer.clip->transition_out_dur) {
                    const float p = std::clamp(static_cast<float>(rem / layer.clip->transition_out_dur), 0.0f, 1.0f);
                    if (layer.clip->transition_out == splice::core::TransitionKind::DipToWhite) {
                        ltc.contrast *= p;
                        ltc.brightness = ltc.brightness * p + (1.0f - p) * 0.5f;
                    } else {
                        trans_mul = std::min(trans_mul, p);
                    }
                }
            }
            ltc.blur_strength = layer.clip->effects.blur_strength.empty()
                                    ? layer.clip->blur_strength
                                    : ev.blur_strength;
            ltc.vignette_strength = layer.clip->effects.vignette_strength.empty()
                                        ? layer.clip->vignette_strength
                                        : ev.vignette_strength;
            ltc.vignette_radius = layer.clip->effects.vignette_radius.empty()
                                      ? layer.clip->vignette_radius
                                      : ev.vignette_radius;
            ltc.crop_left = layer.clip->effects.crop_left.empty()
                                ? layer.clip->crop_left
                                : ev.crop_left;
            ltc.crop_right = layer.clip->effects.crop_right.empty()
                                 ? layer.clip->crop_right
                                 : ev.crop_right;
            ltc.crop_top = layer.clip->effects.crop_top.empty()
                               ? layer.clip->crop_top
                               : ev.crop_top;
            ltc.crop_bottom = layer.clip->effects.crop_bottom.empty()
                                  ? layer.clip->crop_bottom
                                  : ev.crop_bottom;
            ltc.crop_feather = layer.clip->effects.crop_feather.empty()
                                   ? layer.clip->crop_feather
                                   : ev.crop_feather;
            ltc.chroma_enabled = layer.clip->chroma_enabled ? 1u : 0u;
            ltc.chroma_r = layer.clip->chroma_color[0];
            ltc.chroma_g = layer.clip->chroma_color[1];
            ltc.chroma_b = layer.clip->chroma_color[2];
            ltc.chroma_similarity = layer.clip->effects.chroma_similarity.empty()
                                        ? layer.clip->chroma_similarity
                                        : ev.chroma_similarity;
            ltc.chroma_smoothness = layer.clip->effects.chroma_smoothness.empty()
                                        ? layer.clip->chroma_smoothness
                                        : ev.chroma_smoothness;
            ltc.chroma_spill = layer.clip->effects.chroma_spill.empty()
                                   ? layer.clip->chroma_spill
                                   : ev.chroma_spill;

            splice::gfx::CompositeParams lcp{};
            lcp.opacity = ev.opacity * layer.clip->fade_multiplier(local_t) * trans_mul * layer.track->opacity;
            lcp.blend_mode = static_cast<uint32_t>(layer.track->blend_mode);

            gpu_passes.push_back({&layer_gpu, ltc, lcp});
            any_drawn = true;
        }
        if (gpu_passes.empty()) {
            return false;
        }
        return compute.run_layer_stack(
            gpu_passes, transformed, base, comp_ping, composited, finish_for_sample, &err);
    };

    auto find_active_audio_clip = [&](double t) -> const splice::core::Clip* {
        for (const auto& track : project.tracks) {
            if (track.type != splice::core::TrackType::Audio || track.muted) {
                continue;
            }
            for (const auto& c : track.clips) {
                if (c.enabled && c.contains_time(t)) {
                    return &c;
                }
            }
        }
        return nullptr;
    };

    auto start_export_job = [&]() {
        if (export_job.active) return;
        const double total_dur = project.duration();
        if (total_dur <= 0.0 || !composited.is_valid()) {
            export_status = "Nothing to export on timeline.";
            return;
        }
        const int ew = static_cast<int>(composited.width());
        const int eh = static_cast<int>(composited.height());
        const int efps = static_cast<int>(std::max(1.0, project.fps));
        const int total_frames = std::max(1, static_cast<int>(std::ceil(total_dur * efps)));

        constexpr const char* kExt[] = {".mp4", ".mkv", ".mov"};
        constexpr const char* kMux[] = {"mp4", "matroska", "mov"};
        const int cidx = std::clamp(settings.export_container_idx, 0, 2);

        std::string out_file = export_name_buf;
        if (out_file.empty()) out_file = "splice_export";
        // Strip existing known extension before appending selected container extension
        for (const char* ext : kExt) {
            const std::string es(ext);
            if (out_file.size() >= es.size() &&
                out_file.substr(out_file.size() - es.size()) == es) {
                out_file.resize(out_file.size() - es.size());
                break;
            }
        }
        out_file += kExt[cidx];
        const std::string resolved_export_path =
            (std::filesystem::path(export_dir_buf) / out_file).string();

        // Persist export preferences
        settings.export_dir = export_dir_buf;
        settings.master_volume = master_volume;
        splice::core::save_settings(settings);

        splice::media::ExportConfig cfg{};
        cfg.output_path = resolved_export_path;
        cfg.container_format = kMux[cidx];
        cfg.width = ew;
        cfg.height = eh;
        cfg.fps = efps;
        cfg.keyframe_interval_sec = settings.export_keyframe_interval_sec;
        cfg.codec = (settings.export_codec_idx == 1)
                        ? splice::media::ExportVideoCodec::HEVC
                        : splice::media::ExportVideoCodec::H264;
        cfg.prefer_vaapi = settings.export_prefer_vaapi;
        cfg.rate_control = static_cast<splice::media::ExportRateControl>(settings.export_rc_mode);
        cfg.video_bitrate = static_cast<int64_t>(settings.export_target_bitrate_kbps) * 1000;
        cfg.max_video_bitrate = static_cast<int64_t>(settings.export_max_bitrate_kbps) * 1000;
        cfg.cqp_level = settings.export_cqp_level;
        cfg.audio_bitrate = static_cast<int64_t>(settings.export_audio_bitrate_kbps) * 1000;

        export_job.cancel_and_join();

        if (!export_job.encoder.open(cfg)) {
            export_status = "Export failed: " + export_job.encoder.last_error();
            return;
        }

        tl_state.playing = false;
        audio_player.pause();

        export_job.active = true;
        export_job.current_frame = 0;
        export_job.encoded_frames.store(0);
        export_job.total_frames = total_frames;
        export_job.fps = efps;
        export_job.width = ew;
        export_job.height = eh;
        export_job.total_duration = total_dur;
        export_job.output_path = resolved_export_path;
        export_job.encoder_name = export_job.encoder.video_encoder_name();
        export_job.encode_path = export_job.encoder.video_encode_path();
        export_job.start_time_ns = SDL_GetTicksNS();
        export_job.last_sample_ns = export_job.start_time_ns;
        export_job.last_sample_frame = 0;
        export_job.current_fps = 0.0;
        export_job.input_done = false;
        export_job.cancel = false;
        export_job.worker_done.store(false);
        export_job.worker = std::thread([&export_job]() {
            while (true) {
                PendingExportFrame pf{};
                {
                    std::unique_lock<std::mutex> lk(export_job.q_mtx);
                    export_job.q_cv.wait(lk, [&]() {
                        return export_job.cancel || !export_job.queue.empty() || export_job.input_done;
                    });
                    if (export_job.cancel) {
                        break;
                    }
                    if (export_job.queue.empty()) {
                        if (export_job.input_done) break;
                        continue;
                    }
                    pf = std::move(export_job.queue.front());
                    export_job.queue.pop();
                }
                export_job.q_cv.notify_all();

                if (pf.is_nv12) {
                    export_job.encoder.encode_nv12_frame(
                        pf.y_buf.data(), pf.y_pitch,
                        pf.uv_buf.data(), pf.uv_pitch,
                        pf.frame_idx);
                } else {
                    export_job.encoder.encode_rgba_frame(
                        pf.rgba_buf.data(), export_job.width * 4, pf.frame_idx);
                }
                export_job.encoded_frames.fetch_add(1, std::memory_order_relaxed);
            }
            export_job.worker_done.store(true, std::memory_order_release);
        });
        export_status = "Exporting via " + export_job.encoder_name + "...";
    };

    auto step_export_job = [&]() {
        if (!export_job.active) return;

        // Time-budgeted producer loop: renders & converts frames to NV12 on the GPU
        // and hands them off to the background VCN encode thread via a 3-slot ring!
        const uint64_t batch_start_ns = SDL_GetTicksNS();
        constexpr uint64_t kBatchBudgetNs = 65'000'000ULL;
        bool rendered_any = false;

        while (export_job.current_frame < export_job.total_frames) {
            {
                const size_t max_q = static_cast<size_t>(std::clamp(settings.export_queue_frames, 4, 256));
                std::lock_guard<std::mutex> lk(export_job.q_mtx);
                if (export_job.queue.size() >= max_q) {
                    break; // let VCN worker drain while UI paints progress smoothly
                }
            }
            const int i = export_job.current_frame;
            const double t = static_cast<double>(i) / export_job.fps;
            if (!compose_video_stack(t, i == 0, true, false, false)) {
                composited.clear_cpu(0, 0, 0, 255);
            }
            if (composited.is_valid()) {
                PendingExportFrame pf{};
                pf.frame_idx = i;
                bool queued_nv12 = false;
                if (export_job.encode_path == splice::media::EncodePath::Vaapi &&
                    compute.has_nv12_pipeline() &&
                    export_nv12_y.is_valid() && export_nv12_uv.is_valid()) {
                    if (compute.run_rgba_to_nv12(composited, export_nv12_y, export_nv12_uv, &err)) {
                        const uint8_t* y_ptr = nullptr;
                        const uint8_t* uv_ptr = nullptr;
                        int y_pitch = 0, uv_pitch = 0;
                        if (export_nv12_y.mapped_plane(y_ptr, y_pitch) &&
                            export_nv12_uv.mapped_plane(uv_ptr, uv_pitch)) {
                            const size_t y_bytes = static_cast<size_t>(y_pitch) * export_nv12_y.height();
                            const size_t uv_bytes = static_cast<size_t>(uv_pitch) * export_nv12_uv.height();
                            pf.is_nv12 = true;
                            pf.y_pitch = y_pitch;
                            pf.uv_pitch = uv_pitch;
                            pf.y_buf.assign(y_ptr, y_ptr + y_bytes);
                            pf.uv_buf.assign(uv_ptr, uv_ptr + uv_bytes);
                            queued_nv12 = true;
                        }
                    }
                }
                if (!queued_nv12) {
                    composited.readback_rgba(pf.rgba_buf, &err);
                }
                {
                    std::lock_guard<std::mutex> lk(export_job.q_mtx);
                    export_job.queue.push(std::move(pf));
                }
                export_job.q_cv.notify_one();
                rendered_any = true;
            }
            ++export_job.current_frame;
            if ((SDL_GetTicksNS() - batch_start_ns) >= kBatchBudgetNs) {
                break;
            }
        }

        if (rendered_any && composited.is_valid()) {
            compute.transition_for_sample(composited);
        }

        const int done_frames = export_job.encoded_frames.load(std::memory_order_relaxed);
        const uint64_t now_exp = SDL_GetTicksNS();
        const double sample_dt = static_cast<double>(now_exp - export_job.last_sample_ns) * 1e-9;
        if (sample_dt >= 0.25) {
            const int df = done_frames - export_job.last_sample_frame;
            const double inst_fps = static_cast<double>(df) / sample_dt;
            export_job.current_fps = (export_job.current_fps <= 0.0)
                                         ? inst_fps
                                         : (export_job.current_fps * 0.7 + inst_fps * 0.3);
            export_job.last_sample_ns = now_exp;
            export_job.last_sample_frame = done_frames;
        }

        if (export_job.current_frame >= export_job.total_frames) {
            {
                std::lock_guard<std::mutex> lk(export_job.q_mtx);
                export_job.input_done = true;
            }
            export_job.q_cv.notify_all();
        }

        if (export_job.current_frame >= export_job.total_frames &&
            export_job.worker_done.load(std::memory_order_acquire)) {
            if (export_job.worker.joinable()) {
                export_job.worker.join();
            }
            // Mix & encode ALL real unmuted timeline audio clips into ONE stereo AAC track
            std::vector<splice::media::ExportAudioSegment> audio_segs;
            size_t active_audio_tracks = 0;
            bool any_audio_solo = false;
            for (const auto& t : project.tracks) {
                if (t.type == splice::core::TrackType::Audio && t.solo) {
                    any_audio_solo = true;
                    break;
                }
            }
            for (const auto& track : project.tracks) {
                if (track.type != splice::core::TrackType::Audio || track.muted) continue;
                if (any_audio_solo && !track.solo) continue;
                bool track_had_clip = false;
                for (const auto& c : track.clips) {
                    if (!c.enabled) continue;
                    if (const auto* m = project.find_media(c.media_id)) {
                        audio_segs.push_back({m->path, c.audio_stream_index,
                                              c.timeline_start, c.in_point, c.out_point,
                                              c.volume * track.volume * master_volume,
                                              c.fade_in, c.fade_out,
                                              c.speed, c.reversed});
                        track_had_clip = true;
                    }
                }
                if (track_had_clip) ++active_audio_tracks;
            }
            export_job.encoder.encode_timeline_audio(
                audio_segs, export_job.total_duration, settings.mix_all_audio_tracks);
            export_job.encoder.finalize();
            export_job.active = false;

            export_status = "Done! Exported " + std::to_string(export_job.total_frames) +
                            " frames | mixed " + std::to_string(audio_segs.size()) +
                            " audio clip(s) from " + std::to_string(active_audio_tracks) +
                            " track(s) into 1 stereo AAC via " + export_job.encoder_name +
                            " (" + splice::media::encode_path_name(export_job.encode_path) +
                            ") -> " + export_job.output_path;
            std::println("[export] {}", export_status);
        }
    };

    if (src_frame.is_valid()) {
        dispatch_preview();
    }

    bool running = true;
    int rendered_frames = 0;
    uint64_t last_ticks = SDL_GetTicksNS();

    while (running) {
        const uint64_t now_ticks = SDL_GetTicksNS();
        const double dt = std::clamp(
            static_cast<double>(now_ticks - last_ticks) / 1e9, 0.0, 0.1);
        last_ticks = now_ticks;

        static uint64_t last_touchpad_wheel_ns = 0;
        bool frame_wheel_touchpad = false;
        bool frame_saw_wheel = false;
        SDL_Event event{};
        while (SDL_PollEvent(&event)) {
            imgui.process_event(event);
            if (event.type == SDL_EVENT_QUIT) {
                running = false;
            } else if (event.type == SDL_EVENT_MOUSE_WHEEL) {
                const float wx = event.wheel.x;
                const float wy = event.wheel.y;
                const bool fractional = (std::abs(wx - std::round(wx)) > 1e-3f) ||
                                        (std::abs(wy - std::round(wy)) > 1e-3f);
                const bool both_axes = (std::abs(wx) > 1e-4f) && (std::abs(wy) > 1e-4f);
                if (fractional || both_axes) {
                    last_touchpad_wheel_ns = now_ticks;
                }
                const bool is_tp = (last_touchpad_wheel_ns != 0) &&
                                   ((now_ticks - last_touchpad_wheel_ns) < 250'000'000ULL);
                frame_saw_wheel = true;
                if (is_tp) frame_wheel_touchpad = true;
            } else if (event.type == SDL_EVENT_DROP_FILE && event.drop.data != nullptr) {
                pending_imports.push(event.drop.data);
            } else if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_F11) {
                is_fullscreen = !is_fullscreen;
                SDL_SetWindowFullscreen(vk.window(), is_fullscreen);
            } else if (event.type == SDL_EVENT_WINDOW_RESIZED ||
                       event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
                vk.request_resize();
            }
        }
        tl_state.wheel_is_touchpad =
            frame_saw_wheel ? frame_wheel_touchpad
                            : ((last_touchpad_wheel_ns != 0) &&
                               ((now_ticks - last_touchpad_wheel_ns) < 250'000'000ULL));

        // Process any queued file dialog or drag-and-drop events
        {
            std::string p;
            while (pending_imports.pop(p)) {
                if (in_start_screen) {
                    in_start_screen = false;
                }
                std::error_code ec;
                if (std::filesystem::is_directory(p, ec)) {
                    import_os_folder(p);
                } else {
                    import_media_file(p, false);
                }
            }
            while (pending_open_project.pop(p)) {
                do_load_project(p);
            }
            while (pending_save_dir.pop(p)) {
                std::snprintf(save_dir_buf, sizeof(save_dir_buf), "%s", p.c_str());
                settings.project_dir = p;
                splice::core::save_settings(settings);
            }
            while (pending_export_dir.pop(p)) {
                std::snprintf(export_dir_buf, sizeof(export_dir_buf), "%s", p.c_str());
                settings.export_dir = p;
                splice::core::save_settings(settings);
            }
        }

        imgui.begin_frame();
        thumbs.begin_frame();
        if (keybinds.is_action_pressed("app.quit")) {
            running = false;
        }
        if (!in_start_screen) {
            if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S, false)) {
                if (current_project_path.empty()) save_project_as_dialog();
                else do_save_project(current_project_path);
            }
            if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_O, false)) {
                if (ImGui::GetIO().KeyShift) open_project_dialog();
                else open_import_dialog();
            }
            if (keybinds.is_action_pressed("view.preview_fullscreen")) {
                preview_fullscreen = !preview_fullscreen;
                last_preview_mouse_move = ImGui::GetTime();
            }
            if (preview_fullscreen && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                preview_fullscreen = false;
            } else if (preview_fullscreen && ImGui::GetIO().KeyShift) {
                const double dur = std::max(0.01, project.duration());
                if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true)) {
                    tl_state.playhead = std::max(0.0, tl_state.playhead - 5.0);
                    tl_state.playhead_scrubbed = true;
                    last_preview_mouse_move = ImGui::GetTime();
                } else if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, true)) {
                    tl_state.playhead = std::min(dur, tl_state.playhead + 5.0);
                    tl_state.playhead_scrubbed = true;
                    last_preview_mouse_move = ImGui::GetTime();
                }
            }
            splice::ui::handle_timeline_shortcuts(project, cmd_stack, tl_state, keybinds);
        }

        // Advance playhead during playback (scales by J/K/L shuttle speed: 1x..16x)
        if (tl_state.playing && !tl_state.playhead_scrubbed) {
            const double proj_dur = project.duration();
            tl_state.playhead += std::min(dt, 0.05) * static_cast<double>(std::max(0.01f, tl_state.playback_speed));
            if (proj_dur > 0.0 && tl_state.playhead >= proj_dur) {
                tl_state.playhead = 0.0;
                tl_state.playhead_scrubbed = true;
            }
        }

        // Synchronize multi-track SDL3 Audio mixer with ALL unmuted audio tracks.
        // Skip audio re-seeking while actively dragging the playhead unless Audio Skimming
        // is enabled (A), in which case play a short snippet whenever the playhead moves.
        static double last_skim_playhead = -1.0;
        static double skim_hold_until = 0.0;
        const bool scrub_released_audio = was_scrubbing && !tl_state.playhead_scrubbed;
        if (!tl_state.playhead_scrubbed || tl_state.audio_skim_enabled) {
            bool any_solo = false;
            for (const auto& t : project.tracks) {
                if (t.type == splice::core::TrackType::Audio && t.solo) {
                    any_solo = true;
                    break;
                }
            }
            std::vector<splice::media::ActiveAudioFeed> feeds;
            std::function<void(const std::vector<splice::core::Track>&, double, float, float, int)>
                collect_audio_feeds = [&](const std::vector<splice::core::Track>& tracks,
                                          double t, float parent_gain, float parent_speed, int depth) {
                if (depth > 8) return;
                bool local_solo = false;
                for (const auto& st : tracks) {
                    if (st.type == splice::core::TrackType::Audio && st.solo) {
                        local_solo = true;
                        break;
                    }
                }
                for (const auto& track : tracks) {
                    if (track.muted) continue;
                    if (track.type == splice::core::TrackType::Audio && local_solo && !track.solo) {
                        continue;
                    }
                    for (const auto& c : track.clips) {
                        if (!c.enabled || !c.contains_time(t)) continue;
                        const double local_t = t - c.timeline_start;
                        if (c.is_compound()) {
                            if (*c.compound_timeline_id == project.active_timeline_id) continue;
                            const double eff_sp = (c.reversed ? -static_cast<double>(c.speed) : static_cast<double>(c.speed)) *
                                                  static_cast<double>(parent_speed);
                            if (eff_sp > 1e-4) {
                                if (const auto* seq = project.find_sequence(*c.compound_timeline_id)) {
                                    collect_audio_feeds(seq->tracks, c.source_time_at(local_t),
                                                        parent_gain * c.volume * c.fade_multiplier(local_t),
                                                        static_cast<float>(eff_sp), depth + 1);
                                }
                            }
                            continue;
                        }
                        if (track.type != splice::core::TrackType::Audio) continue;
                        const double eff_sp = (c.reversed ? -static_cast<double>(c.speed) : static_cast<double>(c.speed)) *
                                              static_cast<double>(parent_speed);
                        if (std::abs(eff_sp) > 1e-4 && eff_sp > 0.0) {
                            if (const auto* am = project.find_media(c.media_id)) {
                                const double asrc_t = c.source_time_at(local_t);
                                const float fade_g = c.fade_multiplier(local_t);
                                feeds.push_back({track.id, c.id, am->path, c.audio_stream_index,
                                                 asrc_t, parent_gain * c.volume * track.volume * fade_g,
                                                 static_cast<float>(eff_sp)});
                            }
                        }
                        break;
                    }
                }
            };
            collect_audio_feeds(project.tracks, tl_state.playhead, 1.0f,
                                std::max(0.01f, tl_state.playback_speed), 0);
            (void)any_solo;
            audio_player.set_volume(master_volume);
            if (tl_state.playhead_scrubbed && tl_state.audio_skim_enabled) {
                const double now_skim = ImGui::GetTime();
                if (!feeds.empty() && std::abs(tl_state.playhead - last_skim_playhead) > 0.004) {
                    last_skim_playhead = tl_state.playhead;
                    skim_hold_until = now_skim + 0.075;
                    audio_player.update_feeds(feeds, true);
                    if (!audio_player.is_playing()) audio_player.play();
                } else if (feeds.empty() || now_skim >= skim_hold_until) {
                    if (audio_player.is_playing()) audio_player.pause();
                }
            } else {
                last_skim_playhead = -1.0;
                const bool force_audio_seek =
                    (tl_state.playing && !was_playing) || scrub_released_audio;
                audio_player.update_feeds(feeds, force_audio_seek);
                if (tl_state.playing && !feeds.empty()) {
                    if (!audio_player.is_playing()) audio_player.play();
                } else if (audio_player.is_playing()) {
                    audio_player.pause();
                }
            }
        } else if (audio_player.is_playing()) {
            last_skim_playhead = -1.0;
            audio_player.pause();
        }
        was_playing = tl_state.playing;

        // Decode active video frame & evaluate keyframes when playing or scrubbing:
        // - Active scrub drag: fast keyframe seek throttled to ~50 ms so playhead stays buttery smooth!
        // - Scrub release: single exact seek to land on the exact frame.
        const bool scrub_released = was_scrubbing && !tl_state.playhead_scrubbed;
        was_scrubbing = tl_state.playhead_scrubbed;

        const auto cur_active_layers = find_active_video_clips(tl_state.playhead);
        uint64_t cur_layer_sig = 1469598103934665603ULL;
        for (const auto& l : cur_active_layers) {
            cur_layer_sig ^= l.clip->id;
            cur_layer_sig *= 1099511628211ULL;
            cur_layer_sig ^= static_cast<uint64_t>(l.clip->kind);
            cur_layer_sig *= 1099511628211ULL;
        }
        const bool layers_changed = (cur_layer_sig != last_layer_sig);
        last_layer_sig = cur_layer_sig;

        const bool cur_is_multi_layer =
            cur_active_layers.size() > 1 ||
            (cur_active_layers.size() == 1 && cur_active_layers[0].clip->is_generator());
        bool rendered_multi_layer_this_frame = false;

        if (tl_state.playing || tl_state.playhead_scrubbed || scrub_released ||
            layers_changed || await_scrub_frame || multi_await_scrub_frame ||
            (dirty && !cur_active_layers.empty())) {
            const auto& active_layers = cur_active_layers;
            if (cur_is_multi_layer) {
                // Multi-track video stacking & generator clips (Title / Lower Third / Solid Color / FX).
                // IMPORTANT: scrubbing auto-pauses (tl_state.playing == false), so exact_seek must be
                // FALSE while actively dragging the playhead and TRUE only on scrub release or pause!
                const bool need_base_seek = scrub_released || tl_state.playhead_scrubbed;
                const bool want_exact = scrub_released || (!tl_state.playhead_scrubbed && !tl_state.playing);
                if (compose_video_stack(tl_state.playhead,
                                        need_base_seek,
                                        want_exact,
                                        true,
                                        true)) {
                    last_preview_slot = 2; // sentinel: display `composited` (already transitioned in run_layer_stack!)
                    rendered_multi_layer_this_frame = true;
                    dirty = multi_await_scrub_frame;
                } else {
                    // Keep polling until the first decoded frame lands from the background worker.
                    dirty = true;
                }
            } else if (active_layers.size() == 1) {
                multi_await_scrub_frame = false;
                const auto* active = active_layers[0].clip;
                if (const auto* vmedia = project.find_media(active->media_id)) {
                    const bool is_still_single = splice::core::is_still_image_path(vmedia->path);
                    if (is_still_single) {
                        if (const auto* sg = get_or_load_still_gpu(vmedia->path)) {
                            const uint32_t canvas_w = static_cast<uint32_t>(std::max(2, project.width) & ~1);
                            const uint32_t canvas_h = static_cast<uint32_t>(std::max(2, project.height) & ~1);
                            if (!composited.is_valid() || composited.width() != canvas_w ||
                                composited.height() != canvas_h) {
                                vk.wait_idle();
                                if (preview_tex != ImTextureID_Invalid) {
                                    imgui.unregister_texture(preview_tex);
                                    preview_tex = ImTextureID_Invalid;
                                }
                                for (int s = 0; s < 2; ++s) {
                                    if (preview_tex_ring[s] != ImTextureID_Invalid) {
                                        imgui.unregister_texture(preview_tex_ring[s]);
                                        preview_tex_ring[s] = ImTextureID_Invalid;
                                    }
                                    transformed_ring[s].create(vk, canvas_w, canvas_h, &err);
                                    composited_ring[s].create(vk, canvas_w, canvas_h, &err);
                                    preview_tex_ring[s] = imgui.register_texture(
                                        composited_ring[s].view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                                }
                                transformed.create(vk, canvas_w, canvas_h, &err);
                                base.create(vk, canvas_w, canvas_h, &err);
                                comp_ping.create(vk, canvas_w, canvas_h, &err);
                                composited.create(vk, canvas_w, canvas_h, &err);
                                base.clear_cpu(0, 0, 0, 255);
                                preview_tex = imgui.register_texture(
                                    composited.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            }
                            if (cached_preview_override != sg || last_preview_slot == 2) {
                                cached_preview_override = sg;
                                dirty = true;
                            }
                            active_video_path = vmedia->path;
                            last_decoded_src_time = -1.0;
                        }
                    } else {
                    if (cached_preview_override &&
                        still_gpu_cache.count(active_video_path) > 0 &&
                        cached_preview_override == &still_gpu_cache[active_video_path]) {
                        cached_preview_override = nullptr;
                        dirty = true;
                    }
                    const double src_t = (active_layers[0].override_src_time >= 0.0)
                                             ? active_layers[0].override_src_time
                                             : active->source_time_at(tl_state.playhead - active->timeline_start);
                    const bool path_changed = settings.decode_on_main_thread
                                                  ? (active_video_path != vmedia->path || !decoder.is_open())
                                                  : (!async_decoder.is_open() || async_decoder.path() != vmedia->path);
                    const double frame_tol = 1.0 / std::max(1.0, project.fps);
                    const bool scrub_throttle_ok = (now_ticks - last_scrub_seek_ns) >= 33'000'000ULL;
                    const bool scrub_target_moved = std::abs(src_t - last_scrub_target_sec) >= (frame_tol * 0.5);

                    if (settings.decode_on_main_thread) {
                        const bool frame_due = std::abs(src_t - last_decoded_src_time) >= (frame_tol * 0.5);
                        if (path_changed || scrub_released) {
                            if (decode_at_source_time(vmedia->path, src_t, true, true)) {
                                dirty = true;
                                last_scrub_target_sec = src_t;
                                last_scrub_seek_ns = now_ticks;
                            }
                        } else if (tl_state.playhead_scrubbed && scrub_target_moved && scrub_throttle_ok) {
                            if (decode_at_source_time(vmedia->path, src_t, true, false)) {
                                dirty = true;
                                last_scrub_target_sec = src_t;
                                last_scrub_seek_ns = now_ticks;
                            }
                        } else if (tl_state.playing && frame_due) {
                            if (decode_at_source_time(vmedia->path, src_t, false, false)) {
                                dirty = true;
                            }
                        }
                    } else {
                        const bool clip_changed = (active->id != last_async_clip_id);
                        const double drift_check = (last_decoded_src_time >= 0.0)
                                                       ? (src_t - last_decoded_src_time)
                                                       : 0.0;
                        if (path_changed) {
                            async_decoder.open(vmedia->path, true);
                            async_decoder.request_seek(src_t, true);
                            active_video_path = vmedia->path;
                            last_async_clip_id = active->id;
                            last_decoded_src_time = -1.0;
                            last_scrub_target_sec = src_t;
                            last_scrub_seek_ns = now_ticks;
                            await_scrub_frame = true;
                        } else if (clip_changed && !tl_state.playhead_scrubbed) {
                            // If this is a contiguous split (next clip picks up right where the
                            // previous frame left off), keep streaming without flushing or seeking
                            // so there is zero black-frame flash or hitch at the cut!
                            const bool contiguous_split =
                                (last_decoded_src_time >= 0.0 &&
                                 std::abs(src_t - last_decoded_src_time) <= 0.12);
                            last_async_clip_id = active->id;
                            if (!contiguous_split) {
                                async_decoder.request_seek(src_t, true);
                                last_decoded_src_time = -1.0;
                                last_scrub_target_sec = src_t;
                                last_scrub_seek_ns = now_ticks;
                                await_scrub_frame = true;
                            }
                        } else if (scrub_released) {
                            const std::string ckey = Nv12LruCache::make_key(vmedia->path, src_t, project.fps);
                            if (const auto* cf = frame_cache.get(ckey); cf && cf->gpu.is_valid()) {
                                // True zero-copy GPU cache hit!
                                cached_preview_override = &cf->gpu;
                                last_decoded_src_time = cf->pts_sec;
                                dirty = true;
                                await_scrub_frame = false;
                            } else {
                                async_decoder.request_seek(src_t, true);
                                await_scrub_frame = true;
                            }
                            last_async_clip_id = active->id;
                            last_scrub_target_sec = src_t;
                            last_scrub_seek_ns = now_ticks;
                        } else if (tl_state.playhead_scrubbed && scrub_target_moved) {
                            const std::string ckey = Nv12LruCache::make_key(vmedia->path, src_t, project.fps);
                            if (const auto* cf = frame_cache.get(ckey); cf && cf->gpu.is_valid()) {
                                // True zero-copy GPU cache hit!
                                cached_preview_override = &cf->gpu;
                                last_decoded_src_time = cf->pts_sec;
                                dirty = true;
                                last_async_clip_id = active->id;
                                last_scrub_target_sec = src_t;
                                await_scrub_frame = false;
                            } else if (scrub_throttle_ok) {
                                async_decoder.request_seek(src_t, false);
                                last_async_clip_id = active->id;
                                last_scrub_target_sec = src_t;
                                last_scrub_seek_ns = now_ticks;
                                await_scrub_frame = true;
                            }
                        } else if (tl_state.playing && !await_scrub_frame && std::abs(drift_check) > 0.25) {
                            async_decoder.request_seek(src_t, true);
                            last_decoded_src_time = -1.0;
                            last_scrub_target_sec = src_t;
                            last_scrub_seek_ns = now_ticks;
                            await_scrub_frame = true;
                        }

                        // Non-blocking pop from background decode thread ring buffer:
                        // - Normal 1.0x playback: pop 1:1 with Wayland FIFO V-sync (try_pop_next).
                        // - Custom speed / slow-mo / fast-forward / reverse / freeze: drive decode
                        //   directly from active->source_time_at(local_t)!
                        const double eff_speed = (active->reversed
                                                      ? -static_cast<double>(active->speed)
                                                      : static_cast<double>(active->speed)) *
                                                 static_cast<double>(std::max(0.01f, tl_state.playback_speed));
                        const bool is_normal_1x = (std::abs(eff_speed - 1.0) <= 1e-3);
                        splice::media::DecodedFrameInfo dinfo{};
                        bool got_async = false;
                        if (await_scrub_frame) {
                            got_async = async_decoder.try_pop_for_time(src_t, frame_tol, scratch_av, &dinfo, true);
                            if (got_async) {
                                await_scrub_frame = false;
                            }
                        } else if (tl_state.playing && !tl_state.playhead_scrubbed && !scrub_released) {
                            if (is_normal_1x) {
                                got_async = async_decoder.try_pop_next(scratch_av, &dinfo);
                            } else if (std::abs(eff_speed) <= 1e-4) {
                                // Freeze frame: hold the frame at in_point
                                if (last_decoded_src_time < 0.0) {
                                    async_decoder.request_seek(src_t, true);
                                    await_scrub_frame = true;
                                }
                            } else if (eff_speed > 0.0 && eff_speed < 1.0) {
                                // Slow motion: advance only when source time reaches next frame
                                if (last_decoded_src_time < 0.0 || src_t >= last_decoded_src_time + frame_tol * 0.5) {
                                    got_async = async_decoder.try_pop_for_time(src_t, frame_tol, scratch_av, &dinfo, false);
                                }
                            } else {
                                // Fast-forward (>1x) or Reverse (<0x): seek/skip to exact target time
                                const bool speed_seek_due = (now_ticks - last_scrub_seek_ns) >= 33'000'000ULL;
                                const double delta_src = src_t - last_decoded_src_time;
                                if (eff_speed > 1.0 && delta_src > 0.0 && delta_src < 0.5) {
                                    got_async = async_decoder.try_pop_for_time(src_t, frame_tol, scratch_av, &dinfo, false);
                                } else if (speed_seek_due) {
                                    async_decoder.request_seek(src_t, false);
                                    last_scrub_seek_ns = now_ticks;
                                    await_scrub_frame = true;
                                }
                            }
                        }
                        if (got_async) {
                            if (import_decoded_frame(scratch_av, dinfo.pts_seconds)) {
                                dirty = true;
                            }
                            av_frame_unref(scratch_av);
                        }
                    }
                    } // end !is_still_single

                    // Always evaluate active clip's OWN transform/color/FX/fades so properties
                    // edited on another selected clip (e.g. a Text layer) NEVER leak onto this clip!
                    const double local_t = tl_state.playhead - active->timeline_start;
                    const double clip_dur = std::max(1e-4, active->duration());
                    const auto ev = active->effects.evaluate(local_t);
                    float trans_mul = 1.0f;
                    float trans_contrast_mul = 1.0f;
                    float trans_bright_p = 1.0f;
                    if (active->transition_in != splice::core::TransitionKind::None &&
                        active->transition_in_dur > 1e-4 && local_t < active->transition_in_dur) {
                        const float p = std::clamp(static_cast<float>(local_t / active->transition_in_dur), 0.0f, 1.0f);
                        if (active->transition_in == splice::core::TransitionKind::DipToWhite) {
                            trans_contrast_mul = std::min(trans_contrast_mul, p);
                            trans_bright_p = std::min(trans_bright_p, p);
                        } else {
                            trans_mul = std::min(trans_mul, p);
                        }
                    }
                    const double rem = clip_dur - local_t;
                    if (active->transition_out != splice::core::TransitionKind::None &&
                        active->transition_out_dur > 1e-4 && rem < active->transition_out_dur) {
                        const float p = std::clamp(static_cast<float>(rem / active->transition_out_dur), 0.0f, 1.0f);
                        if (active->transition_out == splice::core::TransitionKind::DipToWhite) {
                            trans_contrast_mul = std::min(trans_contrast_mul, p);
                            trans_bright_p = std::min(trans_bright_p, p);
                        } else {
                            trans_mul = std::min(trans_mul, p);
                        }
                    }
                    const float new_rot = ev.rotation_deg;
                    const float new_op = ev.opacity * active->fade_multiplier(local_t) * trans_mul;
                    const float new_br = ev.brightness * trans_bright_p + (1.0f - trans_bright_p) * 0.5f;
                    const float new_ct = ev.contrast * trans_contrast_mul;
                    const float ev_blur = active->effects.blur_strength.empty()
                                              ? active->blur_strength
                                              : ev.blur_strength;
                    const float ev_vig = active->effects.vignette_strength.empty()
                                             ? active->vignette_strength
                                             : ev.vignette_strength;
                    const float ev_vig_r = active->effects.vignette_radius.empty()
                                               ? active->vignette_radius
                                               : ev.vignette_radius;
                    const float ev_cl = active->effects.crop_left.empty()
                                            ? active->crop_left
                                            : ev.crop_left;
                    const float ev_cr = active->effects.crop_right.empty()
                                            ? active->crop_right
                                            : ev.crop_right;
                    const float ev_ct = active->effects.crop_top.empty()
                                            ? active->crop_top
                                            : ev.crop_top;
                    const float ev_cb = active->effects.crop_bottom.empty()
                                            ? active->crop_bottom
                                            : ev.crop_bottom;
                    const float ev_cf = active->effects.crop_feather.empty()
                                            ? active->crop_feather
                                            : ev.crop_feather;
                    const uint32_t ev_ck_on = active->chroma_enabled ? 1u : 0u;
                    const float ev_ck_sim = active->effects.chroma_similarity.empty()
                                                ? active->chroma_similarity
                                                : ev.chroma_similarity;
                    const float ev_ck_sm = active->effects.chroma_smoothness.empty()
                                               ? active->chroma_smoothness
                                               : ev.chroma_smoothness;
                    const float ev_ck_sp = active->effects.chroma_spill.empty()
                                               ? active->chroma_spill
                                               : ev.chroma_spill;
                    const bool params_diff =
                        (std::abs(tc.pos_x - ev.pos_x) > 1e-4f) ||
                        (std::abs(tc.pos_y - ev.pos_y) > 1e-4f) ||
                        (std::abs(tc.scale_x - ev.scale_x) > 1e-4f) ||
                        (std::abs(tc.scale_y - ev.scale_y) > 1e-4f) ||
                        (std::abs(rotation_deg - new_rot) > 1e-4f) ||
                        (std::abs(tc.brightness - new_br) > 1e-4f) ||
                        (std::abs(tc.contrast - new_ct) > 1e-4f) ||
                        (std::abs(tc.saturation - ev.saturation) > 1e-4f) ||
                        (std::abs(tc.blur_strength - ev_blur) > 1e-4f) ||
                        (std::abs(tc.vignette_strength - ev_vig) > 1e-4f) ||
                        (std::abs(tc.vignette_radius - ev_vig_r) > 1e-4f) ||
                        (std::abs(tc.crop_left - ev_cl) > 1e-4f) ||
                        (std::abs(tc.crop_right - ev_cr) > 1e-4f) ||
                        (std::abs(tc.crop_top - ev_ct) > 1e-4f) ||
                        (std::abs(tc.crop_bottom - ev_cb) > 1e-4f) ||
                        (std::abs(tc.crop_feather - ev_cf) > 1e-4f) ||
                        (tc.chroma_enabled != ev_ck_on) ||
                        (std::abs(tc.chroma_r - active->chroma_color[0]) > 1e-4f) ||
                        (std::abs(tc.chroma_g - active->chroma_color[1]) > 1e-4f) ||
                        (std::abs(tc.chroma_b - active->chroma_color[2]) > 1e-4f) ||
                        (std::abs(tc.chroma_similarity - ev_ck_sim) > 1e-4f) ||
                        (std::abs(tc.chroma_smoothness - ev_ck_sm) > 1e-4f) ||
                        (std::abs(tc.chroma_spill - ev_ck_sp) > 1e-4f) ||
                        (std::abs(cp.opacity - new_op) > 1e-4f);
                    tc.pos_x = ev.pos_x;
                    tc.pos_y = ev.pos_y;
                    tc.scale_x = ev.scale_x;
                    tc.scale_y = ev.scale_y;
                    rotation_deg = new_rot;
                    tc.brightness = new_br;
                    tc.contrast = new_ct;
                    tc.saturation = ev.saturation;
                    tc.blur_strength = ev_blur;
                    tc.vignette_strength = ev_vig;
                    tc.vignette_radius = ev_vig_r;
                    tc.crop_left = ev_cl;
                    tc.crop_right = ev_cr;
                    tc.crop_top = ev_ct;
                    tc.crop_bottom = ev_cb;
                    tc.crop_feather = ev_cf;
                    tc.chroma_enabled = ev_ck_on;
                    tc.chroma_r = active->chroma_color[0];
                    tc.chroma_g = active->chroma_color[1];
                    tc.chroma_b = active->chroma_color[2];
                    tc.chroma_similarity = ev_ck_sim;
                    tc.chroma_smoothness = ev_ck_sm;
                    tc.chroma_spill = ev_ck_sp;
                    cp.opacity = new_op;
                    if (params_diff) {
                        dirty = true;
                    }
                }
            }
        }

        bool need_pipelined_preview = false;
        const uint32_t preview_slot = vk.current_frame_index() & 1u;
        if (export_job.active) {
            step_export_job();
        } else if (dirty && !cur_is_multi_layer && !rendered_multi_layer_this_frame &&
                   (src_frame.is_valid() || (cached_preview_override && cached_preview_override->is_valid())) &&
                   composited_ring[preview_slot].is_valid()) {
            // Defer preview compute pass directly into the swapchain command buffer
            // using this frame slot's OWN composited/transformed image (zero CPU fence stall
            // AND zero overwrite race with the previous frame in flight!).
            tc.rotation_rad = rotation_deg * (3.14159265f / 180.0f);
            need_pipelined_preview = true;
            // Do NOT clear `dirty` or switch `last_preview_slot` until vk.render_frame()
            // confirms record_pre_pass actually executed (swapchain recreate can skip it).
        }
        const ImTextureID active_preview_tex =
            (last_preview_slot < 2 && preview_tex_ring[last_preview_slot] != ImTextureID_Invalid)
                ? preview_tex_ring[last_preview_slot]
                : preview_tex;

        // Match top-bar rounding to the rest of the editor panels
        const float bar_round = base_ui_style.WindowRounding * settings.ui_scale;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, bar_round);
        if (ImGui::BeginMainMenuBar()) {
            const ImVec2 bar_pos = ImGui::GetWindowPos();
            const float bar_h = ImGui::GetWindowHeight();
            const float win_w = ImGui::GetWindowWidth();
            drag_state.bar_height = static_cast<int>(bar_h);
            if (ImGui::BeginMenu("File")) {
                if (ImGui::MenuItem("New Project")) {
                    reset_media_runtime_state();
                    in_start_screen = true;
                }
                if (ImGui::MenuItem("Open Project...", "Ctrl+Shift+O")) {
                    open_project_dialog();
                }
                if (!in_start_screen) {
                    if (ImGui::MenuItem("Save Project", "Ctrl+S")) {
                        if (current_project_path.empty()) save_project_as_dialog();
                        else do_save_project(current_project_path);
                    }
                    if (ImGui::MenuItem("Save Project As...")) {
                        save_project_as_dialog();
                    }
                    ImGui::Separator();
                    if (ImGui::MenuItem("Import Media...", "Ctrl+O")) {
                        open_import_dialog();
                    }
                    if (ImGui::MenuItem("Export...", nullptr)) {
                        show_export_dialog = true;
                    }
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Exit", keybinds.format_action_shortcut("app.quit").c_str())) {
                    running = false;
                }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Track")) {
                if (ImGui::MenuItem("Add Video Track")) {
                    int count = 1;
                    for (const auto& t : project.tracks) {
                        if (t.type == splice::core::TrackType::Video) ++count;
                    }
                    project.add_track("V" + std::to_string(count) + "  Video",
                                      splice::core::TrackType::Video);
                }
                if (ImGui::MenuItem("Add Audio Track")) {
                    int count = 1;
                    for (const auto& t : project.tracks) {
                        if (t.type == splice::core::TrackType::Audio) ++count;
                    }
                    project.add_track("A" + std::to_string(count) + "  Audio",
                                      splice::core::TrackType::Audio);
                }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("View")) {
                if (ImGui::MenuItem("Preview Fullscreen",
                                    keybinds.format_action_shortcut("view.preview_fullscreen").c_str(),
                                    &preview_fullscreen)) {
                    last_preview_mouse_move = ImGui::GetTime();
                }
                if (ImGui::MenuItem("Fullscreen", "F11", &is_fullscreen)) {
                    SDL_SetWindowFullscreen(vk.window(), is_fullscreen);
                }
                if (ImGui::MenuItem("Reset Layout")) {
                    build_default_dock = true;
                }
                ImGui::EndMenu();
            }

            // Dedicated top-bar panel & action buttons (not hidden inside menus!)
            if (!in_start_screen) {
                ImGui::SameLine(0.0f, 14.0f);
                if (ImGui::SmallButton(show_media_bin ? "[Media Bin]" : "Media Bin")) {
                    show_media_bin = !show_media_bin;
                }
                ImGui::SameLine(0.0f, 4.0f);
                if (ImGui::SmallButton(show_effects ? "[Effects]" : "Effects")) {
                    show_effects = !show_effects;
                }
                ImGui::SameLine(0.0f, 4.0f);
                if (ImGui::SmallButton(show_audio_panel ? "[Audio]" : "Audio")) {
                    show_audio_panel = !show_audio_panel;
                }
                ImGui::SameLine(0.0f, 4.0f);
                if (ImGui::SmallButton(show_graph_editor ? "[Graph]" : "Graph")) {
                    show_graph_editor = !show_graph_editor;
                }
                ImGui::SameLine(0.0f, 4.0f);
                if (ImGui::SmallButton(show_properties ? "[Properties]" : "Properties")) {
                    show_properties = !show_properties;
                }
                ImGui::SameLine(0.0f, 4.0f);
                if (ImGui::SmallButton(show_shortcuts ? "[Shortcuts]" : "Shortcuts")) {
                    show_shortcuts = !show_shortcuts;
                }
                ImGui::SameLine(0.0f, 4.0f);
                if (ImGui::SmallButton(show_settings ? "[Settings]" : "Settings")) {
                    show_settings = !show_settings;
                }
                ImGui::SameLine(0.0f, 4.0f);
                if (ImGui::SmallButton(show_sysinfo ? "[Sysinfo]" : "Sysinfo")) {
                    show_sysinfo = !show_sysinfo;
                }
                ImGui::SameLine(0.0f, 8.0f);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.176f, 0.659f, 0.722f, 0.85f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.243f, 0.761f, 0.824f, 1.0f));
                if (ImGui::SmallButton(" Export ")) {
                    show_export_dialog = true;
                }
                ImGui::PopStyleColor(2);
            }
            drag_state.left_reserved = static_cast<int>(ImGui::GetCursorPosX()) + 12;

            // Pixel-perfect centered Playhead Knot logo + "Splice - <project>" title (drawn on draw list)
            const float ui_s = settings.ui_scale;
            const ImTextureID bar_logo = icons.get("splice_logo");
            const float logo_sz = 18.0f * ui_s;
            const float logo_gap = 6.0f * ui_s;
            const std::string title_text =
                (!in_start_screen && !project.name.empty())
                    ? ("Splice - " + project.name)
                    : std::string("Splice");
            const ImVec2 txt_sz = ImGui::CalcTextSize(title_text.c_str());
            const float group_w = txt_sz.x + (bar_logo != ImTextureID_Invalid ? (logo_sz + logo_gap) : 0.0f);
            float cx = bar_pos.x + (win_w - group_w) * 0.5f;
            ImDrawList* bdl = ImGui::GetWindowDrawList();
            if (bar_logo != ImTextureID_Invalid) {
                const float ly = bar_pos.y + (bar_h - logo_sz) * 0.5f;
                bdl->AddImage(bar_logo, ImVec2(cx, ly), ImVec2(cx + logo_sz, ly + logo_sz));
                cx += logo_sz + logo_gap;
            }
            bdl->AddText(ImVec2(cx, bar_pos.y + (bar_h - txt_sz.y) * 0.5f),
                         IM_COL32(219, 230, 242, 235), title_text.c_str());

            // Window control buttons anchored flush to the right edge & vertically centered
            const ImVec2 ic_sz(14.0f * ui_s, 14.0f * ui_s);
            const float btn_pad = 4.0f * ui_s;
            const float btn_w = ic_sz.x + btn_pad * 2.0f;
            const float btn_h = ic_sz.y + btn_pad * 2.0f;
            const float btn_gap = 3.0f * ui_s;
            const float right_margin = 6.0f * ui_s;
            const float controls_w = btn_w * 4.0f + btn_gap * 3.0f + right_margin;
            ImGui::SetCursorPos(ImVec2(win_w - controls_w, (bar_h - btn_h) * 0.5f));
            drag_state.right_reserved = static_cast<int>(controls_w) + 6;

            const ImVec4 ic_tint(0.86f, 0.90f, 0.95f, 1.0f);
            const ImVec4 ic_hover(0.22f, 0.27f, 0.34f, 0.85f);

            if (splice::ui::SvgIconSet::icon_button("##win_min", icons.get("minimize"),
                                                    ic_sz, ic_tint, ic_hover, "Minimize")) {
                SDL_MinimizeWindow(vk.window());
            }
            ImGui::SameLine(0.0f, btn_gap);
            ImGui::SetCursorPosY((bar_h - btn_h) * 0.5f);
            if (splice::ui::SvgIconSet::icon_button("##win_max",
                                                    icons.get(is_maximized ? "restore" : "maximize"),
                                                    ic_sz, ic_tint, ic_hover,
                                                    is_maximized ? "Restore" : "Maximize")) {
                is_maximized = !is_maximized;
                if (is_maximized) SDL_MaximizeWindow(vk.window());
                else SDL_RestoreWindow(vk.window());
            }
            ImGui::SameLine(0.0f, btn_gap);
            ImGui::SetCursorPosY((bar_h - btn_h) * 0.5f);
            if (splice::ui::SvgIconSet::icon_button("##win_fs",
                                                    icons.get(is_fullscreen ? "exit_fullscreen" : "fullscreen"),
                                                    ic_sz, ic_tint, ic_hover,
                                                    is_fullscreen ? "Exit Fullscreen (F11)" : "Fullscreen (F11)")) {
                is_fullscreen = !is_fullscreen;
                SDL_SetWindowFullscreen(vk.window(), is_fullscreen);
            }
            ImGui::SameLine(0.0f, btn_gap);
            ImGui::SetCursorPosY((bar_h - btn_h) * 0.5f);
            if (splice::ui::SvgIconSet::icon_button("##win_close", icons.get("close"),
                                                    ic_sz, ic_tint,
                                                    ImVec4(0.82f, 0.24f, 0.22f, 0.95f),
                                                    "Close (Ctrl+Q)")) {
                running = false;
            }

            ImGui::EndMainMenuBar();
        }
        ImGui::PopStyleVar();

        if (in_start_screen) {
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(vp->WorkPos);
            ImGui::SetNextWindowSize(vp->WorkSize);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.055f, 0.067f, 0.090f, 1.0f));
            ImGui::Begin("##start_screen", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);

            const float left_w = 420.0f;
            const float right_w = 500.0f;
            const float gap_w = 28.0f;
            const float total_w = left_w + gap_w + right_w;
            const float card_h = 340.0f;
            const float content_h = 92.0f + card_h;
            const float start_x = std::max(28.0f, (vp->WorkSize.x - total_w) * 0.5f);
            const float start_y = std::max(28.0f, (vp->WorkSize.y - content_h) * 0.5f);

            // Hero header with locked-in Playhead Knot SVG logo
            ImGui::SetCursorPos(ImVec2(start_x, start_y));
            const ImTextureID hero_logo = icons.get("splice_logo");
            if (hero_logo != ImTextureID_Invalid) {
                ImGui::Image(hero_logo, ImVec2(58.0f, 58.0f));
                ImGui::SameLine(0.0f, 16.0f);
            }
            ImGui::BeginGroup();
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
            ImGui::SetWindowFontScale(1.45f);
            ImGui::TextColored(ImVec4(0.92f, 0.96f, 0.99f, 1.0f), "SPLICE");
            ImGui::SetWindowFontScale(1.0f);
            ImGui::TextColored(ImVec4(0.42f, 0.55f, 0.66f, 1.0f),
                               "Native Linux Video Editor  •  Vulkan + VAAPI Zero-Copy");
            ImGui::EndGroup();

            // Left card: New Project
            ImGui::SetCursorPos(ImVec2(start_x, start_y + 84.0f));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.082f, 0.102f, 0.135f, 1.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f, 20.0f));
            ImGui::BeginChild("##new_proj_card", ImVec2(left_w, card_h), ImGuiChildFlags_Borders);
            ImGui::TextColored(ImVec4(0.243f, 0.761f, 0.824f, 1.0f), "NEW PROJECT");
            ImGui::Separator();
            ImGui::Dummy(ImVec2(0.0f, 8.0f));

            const float lbl_w = 104.0f;
            const float input_w = ImGui::GetContentRegionAvail().x - lbl_w;

            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("Project Name");
            ImGui::SameLine(lbl_w + 22.0f);
            ImGui::SetNextItemWidth(input_w);
            ImGui::InputText("##proj_name", new_proj_name, sizeof(new_proj_name));

            ImGui::Dummy(ImVec2(0.0f, 4.0f));
            const char* res_labels[] = {"1920 x 1080 (1080p)", "1920 x 1200 (16:10)",
                                        "1280 x 720 (720p)", "3840 x 2160 (4K)"};
            const int res_w[] = {1920, 1920, 1280, 3840};
            const int res_h[] = {1080, 1200, 720, 2160};
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("Resolution");
            ImGui::SameLine(lbl_w + 22.0f);
            ImGui::SetNextItemWidth(input_w);
            ImGui::Combo("##proj_res", &new_proj_res_idx, res_labels, 4);

            ImGui::Dummy(ImVec2(0.0f, 4.0f));
            const char* fps_labels[] = {"24 fps", "30 fps", "60 fps"};
            const double fps_vals[] = {24.0, 30.0, 60.0};
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("Frame Rate");
            ImGui::SameLine(lbl_w + 22.0f);
            ImGui::SetNextItemWidth(input_w);
            ImGui::Combo("##proj_fps", &new_proj_fps_idx, fps_labels, 3);

            // Quick preset chips
            ImGui::Dummy(ImVec2(0.0f, 8.0f));
            ImGui::TextDisabled("Quick Presets");
            if (ImGui::SmallButton("1080p60")) { new_proj_res_idx = 0; new_proj_fps_idx = 2; }
            ImGui::SameLine(0.0f, 6.0f);
            if (ImGui::SmallButton("16:10 60")) { new_proj_res_idx = 1; new_proj_fps_idx = 2; }
            ImGui::SameLine(0.0f, 6.0f);
            if (ImGui::SmallButton("4K60")) { new_proj_res_idx = 3; new_proj_fps_idx = 2; }
            ImGui::SameLine(0.0f, 6.0f);
            if (ImGui::SmallButton("1080p30")) { new_proj_res_idx = 0; new_proj_fps_idx = 1; }

            // Primary action buttons
            ImGui::Dummy(ImVec2(0.0f, 18.0f));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.176f, 0.659f, 0.722f, 0.95f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.243f, 0.761f, 0.824f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.140f, 0.560f, 0.620f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.04f, 0.06f, 0.08f, 1.0f));
            const float btn_w = (ImGui::GetContentRegionAvail().x - 10.0f) * 0.5f;
            if (ImGui::Button("Create Project", ImVec2(btn_w, 38.0f))) {
                create_new_project(new_proj_name, res_w[new_proj_res_idx],
                                   res_h[new_proj_res_idx], fps_vals[new_proj_fps_idx]);
            }
            ImGui::PopStyleColor(4);
            ImGui::SameLine(0.0f, 10.0f);
            if (ImGui::Button("Open Project...", ImVec2(btn_w, 38.0f))) {
                open_project_dialog();
            }

            if (!status_toast.empty()) {
                ImGui::Dummy(ImVec2(0.0f, 10.0f));
                ImGui::TextWrapped("%s", status_toast.c_str());
            }
            ImGui::EndChild();

            // Right card: Recent Projects
            ImGui::SetCursorPos(ImVec2(start_x + left_w + gap_w, start_y + 84.0f));
            ImGui::BeginChild("##recent_card", ImVec2(right_w, card_h), ImGuiChildFlags_Borders);
            ImGui::TextColored(ImVec4(0.886f, 0.604f, 0.227f, 1.0f), "RECENT PROJECTS");
            ImGui::Separator();
            ImGui::Dummy(ImVec2(0.0f, 6.0f));
            if (recent_projects.empty()) {
                ImGui::Dummy(ImVec2(0.0f, 64.0f));
                ImGui::TextDisabled("No recent projects yet.");
                ImGui::TextDisabled("Create a new project on the left or open an existing .splice file.");
            } else {
                std::string to_remove;
                std::string to_open;
                ImDrawList* rdl = ImGui::GetWindowDrawList();
                for (const auto& r : recent_projects) {
                    ImGui::PushID(r.path.c_str());
                    const bool exists = std::filesystem::exists(r.path);
                    const std::string display_name =
                        (r.name.empty() || r.name == "Untitled Project")
                            ? std::filesystem::path(r.path).stem().string()
                            : r.name;

                    const float row_w = ImGui::GetContentRegionAvail().x;
                    const float row_h = 54.0f;
                    const ImVec2 p0 = ImGui::GetCursorScreenPos();
                    const ImVec2 p1(p0.x + row_w, p0.y + row_h);

                    const float rm_w = 64.0f;
                    ImGui::InvisibleButton("##open_row", ImVec2(row_w - rm_w - 8.0f, row_h));
                    const bool hov = ImGui::IsItemHovered();
                    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                        if (exists) to_open = r.path;
                        else status_toast = "Project file missing: " + r.path;
                    }

                    rdl->AddRectFilled(p0, p1,
                                       hov ? IM_COL32(34, 42, 54, 255) : IM_COL32(24, 30, 39, 255),
                                       7.0f);
                    rdl->AddRectFilled(p0, ImVec2(p0.x + 4.0f, p1.y),
                                       exists ? IM_COL32(62, 184, 204, 235)
                                              : IM_COL32(226, 96, 82, 220),
                                       7.0f, ImDrawFlags_RoundCornersLeft);
                    rdl->AddText(ImVec2(p0.x + 14.0f, p0.y + 9.0f),
                                 exists ? IM_COL32(232, 238, 246, 255)
                                        : IM_COL32(180, 140, 136, 230),
                                 display_name.c_str());
                    rdl->PushClipRect(ImVec2(p0.x + 14.0f, p0.y + 28.0f),
                                      ImVec2(p1.x - rm_w - 14.0f, p1.y - 4.0f), true);
                    rdl->AddText(ImVec2(p0.x + 14.0f, p0.y + 30.0f),
                                 IM_COL32(128, 144, 164, 230),
                                 exists ? r.path.c_str() : (r.path + " (missing)").c_str());
                    rdl->PopClipRect();

                    ImGui::SetCursorScreenPos(ImVec2(p1.x - rm_w - 6.0f, p0.y + 15.0f));
                    if (ImGui::SmallButton("Remove")) {
                        to_remove = r.path;
                    }
                    ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 8.0f));
                    ImGui::Dummy(ImVec2(0.0f, 0.0f));
                    ImGui::PopID();
                }
                if (!to_open.empty()) {
                    do_load_project(to_open);
                } else if (!to_remove.empty()) {
                    // Delete waveform (.wfk) and thumbnail (.thk) disk caches for all media in this
                    // project while keeping the .splice project file itself untouched.
                    splice::core::Project tmp_proj{};
                    if (splice::core::load_project(to_remove, tmp_proj)) {
                        for (const auto& m : tmp_proj.media_bin) {
                            splice::gfx::ThumbnailCache::remove_cached_for_media(m.path);
                            splice::media::AudioPlayer::remove_cached_waveforms_for_media(m.path);
                        }
                    }
                    splice::core::remove_recent_project(to_remove);
                    recent_projects = splice::core::load_recent_projects();
                    status_toast = "Removed from recent & cleared waveform/thumbnail cache";
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor();

            ImGui::End();
            ImGui::PopStyleColor();
        } else if (preview_fullscreen) {
            // Mirror draw_timeline_panel(): reset each frame so fullscreen scrubbing
            // doesn't leave playhead_scrubbed stuck true forever.
            tl_state.playhead_scrubbed = false;
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            const float top_bar_h = 30.0f;
            ImGui::SetNextWindowPos(ImVec2(vp->Pos.x, vp->Pos.y + (is_fullscreen ? 0.0f : top_bar_h)));
            ImGui::SetNextWindowSize(ImVec2(vp->Size.x, vp->Size.y - (is_fullscreen ? 0.0f : top_bar_h)));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
            ImGui::Begin("##preview_fullscreen", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                             ImGuiWindowFlags_NoScrollWithMouse);

            const ImVec2 win_pos = ImGui::GetWindowPos();
            const ImVec2 avail = ImGui::GetContentRegionAvail();
            const ImVec2 mouse = ImGui::GetIO().MousePos;
            const double now_ui = ImGui::GetTime();
            if (std::abs(mouse.x - prev_preview_mouse_pos.x) > 1.0f ||
                std::abs(mouse.y - prev_preview_mouse_pos.y) > 1.0f) {
                prev_preview_mouse_pos = mouse;
                last_preview_mouse_move = now_ui;
            }

            // Centered aspect-preserving video frame (pure black when no video clip at playhead)
            const bool has_video_at_ph_fs = (find_active_video_clip(tl_state.playhead) != nullptr);
            if (has_video_at_ph_fs && active_preview_tex != ImTextureID_Invalid) {
                const float src_w = static_cast<float>(composited.width());
                const float src_h = static_cast<float>(composited.height());
                const float scale = std::min(avail.x / std::max(1.0f, src_w),
                                             avail.y / std::max(1.0f, src_h));
                const ImVec2 draw_size(std::max(1.0f, src_w * scale),
                                       std::max(1.0f, src_h * scale));
                const ImVec2 img_pos((avail.x - draw_size.x) * 0.5f,
                                     (avail.y - draw_size.y) * 0.5f);
                ImGui::SetCursorPos(img_pos);
                ImGui::Image(active_preview_tex, draw_size);
                if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    preview_fullscreen = false;
                } else if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    tl_state.playing = !tl_state.playing;
                    last_preview_mouse_move = now_ui;
                }
            } else {
                // Keep full area clickable to toggle play/pause over black gaps
                ImGui::SetCursorPos(ImVec2(0.0f, 0.0f));
                ImGui::InvisibleButton("##fs_black_hit", ImVec2(std::max(1.0f, avail.x), std::max(1.0f, avail.y)));
                if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    preview_fullscreen = false;
                } else if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    tl_state.playing = !tl_state.playing;
                    last_preview_mouse_move = now_ui;
                }
            }

            // Minor translucent on-screen control bar (visible when paused, hovered, or moving mouse)
            const float bar_w = std::min(avail.x - 40.0f, 700.0f);
            const float bar_h = 62.0f;
            const ImVec2 bar_pos(win_pos.x + (avail.x - bar_w) * 0.5f,
                                 win_pos.y + avail.y - bar_h - 18.0f);
            const bool over_bar = (mouse.x >= bar_pos.x && mouse.x <= bar_pos.x + bar_w &&
                                   mouse.y >= bar_pos.y && mouse.y <= bar_pos.y + bar_h);
            const bool show_bar = (!tl_state.playing) || over_bar || ((now_ui - last_preview_mouse_move) < 2.2);
            if (show_bar) {
                ImGui::SetCursorScreenPos(bar_pos);
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.06f, 0.08f, 0.11f, 0.82f));
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
                ImGui::BeginChild("##preview_fs_hud", ImVec2(bar_w, bar_h),
                                  ImGuiChildFlags_Borders,
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

                const double total_dur = std::max(0.01, project.duration());
                if (ImGui::SmallButton("<< 5s")) {
                    tl_state.playhead = std::max(0.0, tl_state.playhead - 5.0);
                    tl_state.playhead_scrubbed = true;
                }
                ImGui::SameLine();
                const ImTextureID pp_tex = icons.get(tl_state.playing ? "pause" : "play");
                if (pp_tex != ImTextureID_Invalid) {
                    if (splice::ui::SvgIconSet::icon_button(
                            "##fs_play", pp_tex, ImVec2(16.0f, 16.0f),
                            ImVec4(0.95f, 0.97f, 1.0f, 1.0f),
                            ImVec4(0.24f, 0.76f, 0.82f, 0.40f),
                            tl_state.playing ? "Pause (Space)" : "Play (Space)")) {
                        tl_state.playing = !tl_state.playing;
                    }
                } else if (ImGui::SmallButton(tl_state.playing ? "Pause" : "Play")) {
                    tl_state.playing = !tl_state.playing;
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("5s >>")) {
                    tl_state.playhead = std::min(total_dur, tl_state.playhead + 5.0);
                    tl_state.playhead_scrubbed = true;
                }
                ImGui::SameLine();

                static bool fs_scrubbing = false;
                static bool fs_resume_after_scrub = false;
                float scrub_t = static_cast<float>(std::clamp(tl_state.playhead, 0.0, total_dur));
                const float scrub_w = std::max(80.0f, ImGui::GetContentRegionAvail().x - 165.0f);
                ImGui::SetNextItemWidth(scrub_w);
                if (ImGui::SliderFloat("##fs_scrub", &scrub_t, 0.0f, static_cast<float>(total_dur), "")) {
                    tl_state.playhead = static_cast<double>(scrub_t);
                    tl_state.playhead_scrubbed = true;
                }
                const bool fs_active = ImGui::IsItemActive();
                if (fs_active && !fs_scrubbing) {
                    fs_scrubbing = true;
                    fs_resume_after_scrub = tl_state.playing;
                    tl_state.playing = false;
                } else if (!fs_active && fs_scrubbing) {
                    fs_scrubbing = false;
                    if (fs_resume_after_scrub) {
                        tl_state.playing = true;
                        fs_resume_after_scrub = false;
                    }
                }
                if (fs_scrubbing) {
                    tl_state.playhead_scrubbed = true;
                }
                ImGui::SameLine();
                const int cur_m = static_cast<int>(tl_state.playhead) / 60;
                const double cur_s = std::fmod(tl_state.playhead, 60.0);
                const int tot_m = static_cast<int>(total_dur) / 60;
                const double tot_s = std::fmod(total_dur, 60.0);
                ImGui::Text("%02d:%04.1f / %02d:%04.1f", cur_m, cur_s, tot_m, tot_s);
                ImGui::SameLine();
                if (ImGui::SmallButton("Exit")) {
                    preview_fullscreen = false;
                }

                ImGui::TextDisabled("Space: Play/Pause  •  Left/Right: +/-1 frame  •  Shift+Left/Right: +/-5s  •  Home/End  •  Ctrl+F / Esc: Exit");

                ImGui::EndChild();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor();
            }

            ImGui::End();
            ImGui::PopStyleColor();
            ImGui::PopStyleVar();
        } else {
        const ImGuiID dockspace_id = ImGui::DockSpaceOverViewport(0, ImGui::GetMainViewport());
        if (build_default_dock) {
            setup_default_dock_layout(dockspace_id);
            build_default_dock = false;
        }
        // Core panel 1: Preview (panel keeps theme bg; video canvas itself is black when empty/gap)
        if (ImGui::Begin("Preview")) {
            const ImVec2 avail = ImGui::GetContentRegionAvail();
            const bool has_video_at_ph = (find_active_video_clip(tl_state.playhead) != nullptr);
            const float src_w = static_cast<float>(
                (has_video_at_ph && composited.width() > 0) ? composited.width()
                                                             : std::max(1, project.width));
            const float src_h = static_cast<float>(
                (has_video_at_ph && composited.height() > 0) ? composited.height()
                                                              : std::max(1, project.height));
            const float scale = std::min(avail.x / src_w, avail.y / src_h);
            const ImVec2 draw_size(std::max(1.0f, src_w * scale),
                                   std::max(1.0f, src_h * scale));
            const ImVec2 cursor = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(cursor.x + (avail.x - draw_size.x) * 0.5f,
                                       cursor.y + (avail.y - draw_size.y) * 0.5f));
            if (has_video_at_ph && active_preview_tex != ImTextureID_Invalid) {
                ImGui::Image(active_preview_tex, draw_size);
            } else {
                const ImVec2 p0 = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddRectFilled(
                    p0, ImVec2(p0.x + draw_size.x, p0.y + draw_size.y),
                    IM_COL32(0, 0, 0, 255));
                ImGui::Dummy(draw_size);
            }
            if (std::abs(tl_state.playback_speed - 1.0f) > 0.01f) {
                char spd_buf[24]{};
                if (tl_state.playback_speed > 1.0f) {
                    std::snprintf(spd_buf, sizeof(spd_buf), ">> %.0fx", tl_state.playback_speed);
                } else {
                    std::snprintf(spd_buf, sizeof(spd_buf), "< %.2gx", tl_state.playback_speed);
                }
                const bool is_fast = (tl_state.playback_speed > 1.0f);
                const ImVec2 wp = ImGui::GetWindowPos();
                const ImVec2 ws = ImGui::GetWindowSize();
                const ImVec2 tsz = ImGui::CalcTextSize(spd_buf);
                const ImVec2 bmin(wp.x + ws.x - tsz.x - 24.0f, wp.y + 32.0f);
                const ImVec2 bmax(wp.x + ws.x - 10.0f, wp.y + 32.0f + tsz.y + 8.0f);
                ImDrawList* pdl = ImGui::GetWindowDrawList();
                pdl->AddRectFilled(bmin, bmax, IM_COL32(18, 22, 28, 210), 4.0f);
                pdl->AddRect(bmin, bmax,
                             is_fast ? IM_COL32(255, 196, 64, 230) : IM_COL32(110, 185, 255, 230),
                             4.0f, 0, 1.2f);
                pdl->AddText(ImVec2(bmin.x + 7.0f, bmin.y + 4.0f),
                             is_fast ? IM_COL32(255, 212, 92, 255) : IM_COL32(165, 215, 255, 255),
                             spd_buf);
            }
        }
        ImGui::End();

        // Core panel 2: Timeline (with nested compound clip tab switching / Ctrl+W closing)
        project.ensure_main_timeline();
        if (tl_state.open_tab_ids.empty()) {
            tl_state.open_tab_ids.push_back(project.main_timeline_id);
        }
        // Drop any stale tab IDs (e.g. after Ctrl+Z undoing compound clip creation)
        std::erase_if(tl_state.open_tab_ids, [&](splice::core::TimelineId tid) {
            return project.find_sequence(tid) == nullptr;
        });
        if (tl_state.open_tab_ids.empty()) {
            tl_state.open_tab_ids.push_back(project.main_timeline_id);
        }
        tl_state.active_tab_id = project.active_timeline_id;

        auto switch_to_tab = [&](splice::core::TimelineId dst_id) {
            if (dst_id == 0 || !project.find_sequence(dst_id)) return;
            if (std::find(tl_state.open_tab_ids.begin(), tl_state.open_tab_ids.end(), dst_id) ==
                tl_state.open_tab_ids.end()) {
                tl_state.open_tab_ids.push_back(dst_id);
            }
            if (dst_id != project.active_timeline_id) {
                if (auto* cur = project.find_sequence(project.active_timeline_id)) {
                    cur->saved_playhead = tl_state.playhead;
                    cur->saved_zoom_pps = tl_state.pixels_per_second;
                    cur->saved_scroll_x = tl_state.scroll_x;
                    cur->saved_video_scroll_y = tl_state.video_scroll_y;
                    cur->saved_audio_scroll_y = tl_state.audio_scroll_y;
                    cur->saved_video_pane_frac = tl_state.video_pane_frac;
                }
                project.switch_active_timeline(dst_id);
                if (const auto* dst = project.find_sequence(dst_id)) {
                    tl_state.playhead = std::max(0.0, dst->saved_playhead);
                    tl_state.pixels_per_second = std::max(0.05f, dst->saved_zoom_pps);
                    tl_state.scroll_x = std::max(0.0f, dst->saved_scroll_x);
                    tl_state.video_scroll_y = std::max(0.0f, dst->saved_video_scroll_y);
                    tl_state.audio_scroll_y = std::max(0.0f, dst->saved_audio_scroll_y);
                    tl_state.video_pane_frac = std::clamp(dst->saved_video_pane_frac, 0.1f, 0.9f);
                }
                tl_state.clear_selection();
                tl_state.playing = false;
                tl_state.playhead_scrubbed = false;
                async_decoder.close();
                decoder.close();
                active_video_path.clear();
                last_decoded_src_time = -1.0;
                last_layer_sig = 0;
                await_scrub_frame = false;
                multi_await_scrub_frame = false;
                dirty = true;
                tl_state.active_tab_id = dst_id;
                tl_state.focus_tab_id = dst_id;
            }
        };

        auto close_tab = [&](splice::core::TimelineId close_id) {
            if (tl_state.open_tab_ids.size() <= 1) return;
            auto it = std::find(tl_state.open_tab_ids.begin(), tl_state.open_tab_ids.end(), close_id);
            if (it == tl_state.open_tab_ids.end()) return;
            const bool was_active = (close_id == project.active_timeline_id);
            const size_t idx = static_cast<size_t>(it - tl_state.open_tab_ids.begin());
            tl_state.open_tab_ids.erase(it);
            if (was_active) {
                const size_t next_idx = (idx > 0) ? (idx - 1) : 0;
                switch_to_tab(tl_state.open_tab_ids[next_idx]);
            }
        };

        if (tl_state.request_open_timeline_id.has_value()) {
            const auto oid = *tl_state.request_open_timeline_id;
            tl_state.request_open_timeline_id.reset();
            switch_to_tab(oid);
        }
        if (tl_state.request_switch_tab_id.has_value()) {
            const auto sid = *tl_state.request_switch_tab_id;
            tl_state.request_switch_tab_id.reset();
            switch_to_tab(sid);
        }
        if (tl_state.request_close_tab_id.has_value()) {
            const auto cid = *tl_state.request_close_tab_id;
            tl_state.request_close_tab_id.reset();
            close_tab(cid);
        }
        if (tl_state.request_close_active_tab) {
            tl_state.request_close_active_tab = false;
            close_tab(project.active_timeline_id);
        }

        tl_state.show_overlap_indicator = settings.show_overlap_indicator;
        tl_state.scroll_speed = settings.timeline_scroll_speed;
        tl_state.touchpad_scroll_speed = settings.touchpad_scroll_speed;
        splice::ui::draw_timeline_panel(project, cmd_stack, tl_state, &keybinds, &thumbs);

        // Optional panels (hidden by default; toggle via View menu)
        if (show_media_bin) {
            if (ImGui::Begin("Media Bin", &show_media_bin)) {
                // Keep active folder valid after undo/redo or project load
                if (active_media_folder_id != 0 && !project.find_folder(active_media_folder_id)) {
                    active_media_folder_id = 0;
                }

                static splice::core::FolderId ctx_folder_id = 0;
                static splice::core::MediaId ctx_media_id = 0;
                static splice::core::FolderId rename_folder_id = 0;
                static char rename_folder_buf[128]{};
                static bool open_rename_folder_popup = false;
                static std::unordered_set<splice::core::MediaId> selected_media_ids;
                static bool mb_marquee_active = false;
                static ImVec2 mb_marquee_p0{};
                static ImVec2 mb_marquee_p1{};

                // Drop stale IDs after undo/redo or project load
                for (auto it = selected_media_ids.begin(); it != selected_media_ids.end();) {
                    if (!project.find_media(*it)) it = selected_media_ids.erase(it);
                    else ++it;
                }

                auto create_folder_in_active = [&]() {
                    auto before_m = project.media_bin;
                    auto before_f = project.media_folders;
                    int num = 1;
                    for (const auto& fd : project.media_folders) {
                        if (fd.parent_id == active_media_folder_id) ++num;
                    }
                    const auto new_fid = project.add_folder(
                        "New Folder " + std::to_string(num), active_media_folder_id, 0xFF8C6B42u);
                    cmd_stack.execute(
                        std::make_unique<splice::core::MediaBinSnapshotCommand>(
                            "New Folder", before_m, before_f, project.media_bin, project.media_folders),
                        project);
                    rename_folder_id = new_fid;
                    if (auto* f = project.find_folder(new_fid)) {
                        std::snprintf(rename_folder_buf, sizeof(rename_folder_buf), "%s", f->name.c_str());
                    }
                    open_rename_folder_popup = true;
                };

                auto move_media_to_folder = [&](splice::core::MediaId mid, splice::core::FolderId dst_fid) {
                    auto before_m = project.media_bin;
                    auto before_f = project.media_folders;
                    std::unordered_set<splice::core::MediaId> targets;
                    if (selected_media_ids.count(mid) > 0) {
                        targets = selected_media_ids;
                    } else {
                        targets.insert(mid);
                    }
                    bool changed = false;
                    for (auto& mi : project.media_bin) {
                        if (targets.count(mi.id) > 0 && mi.folder_id != dst_fid) {
                            mi.folder_id = dst_fid;
                            changed = true;
                        }
                    }
                    if (changed) {
                        cmd_stack.execute(
                            std::make_unique<splice::core::MediaBinSnapshotCommand>(
                                targets.size() > 1 ? "Move Selected Media to Folder" : "Move Media to Folder",
                                before_m, before_f, project.media_bin, project.media_folders),
                            project);
                    }
                };

                auto delete_virtual_folder = [&](splice::core::FolderId fid) {
                    const auto* target = project.find_folder(fid);
                    if (!target) return;
                    const splice::core::FolderId parent_id = target->parent_id;
                    auto before_m = project.media_bin;
                    auto before_f = project.media_folders;
                    // Collect folder and all descendant virtual folders
                    std::unordered_set<splice::core::FolderId> dead;
                    dead.insert(fid);
                    bool grew = true;
                    while (grew) {
                        grew = false;
                        for (const auto& f : project.media_folders) {
                            if (dead.count(f.parent_id) > 0 && dead.insert(f.id).second) {
                                grew = true;
                            }
                        }
                    }
                    // Move media items inside deleted virtual folder(s) up to parent (never delete from disk!)
                    for (auto& mi : project.media_bin) {
                        if (dead.count(mi.folder_id) > 0) {
                            mi.folder_id = parent_id;
                        }
                    }
                    std::erase_if(project.media_folders, [&](const splice::core::MediaFolder& f) {
                        return dead.count(f.id) > 0;
                    });
                    if (dead.count(active_media_folder_id) > 0) {
                        active_media_folder_id = parent_id;
                    }
                    cmd_stack.execute(
                        std::make_unique<splice::core::MediaBinSnapshotCommand>(
                            "Delete Folder", before_m, before_f, project.media_bin, project.media_folders),
                        project);
                };

                auto remove_media_from_bin = [&](splice::core::MediaId mid) {
                    auto before_m = project.media_bin;
                    auto before_f = project.media_folders;
                    std::unordered_set<splice::core::MediaId> targets;
                    if (selected_media_ids.count(mid) > 0) {
                        targets = selected_media_ids;
                    } else {
                        targets.insert(mid);
                    }
                    const size_t old_sz = project.media_bin.size();
                    std::erase_if(project.media_bin, [&](const splice::core::MediaItem& mi) {
                        return targets.count(mi.id) > 0;
                    });
                    if (project.media_bin.size() != old_sz) {
                        for (const auto rid : targets) selected_media_ids.erase(rid);
                        cmd_stack.execute(
                            std::make_unique<splice::core::MediaBinSnapshotCommand>(
                                targets.size() > 1 ? "Remove Selected Media from Bin" : "Remove Media from Bin",
                                before_m, before_f, project.media_bin, project.media_folders),
                            project);
                    }
                };

                if (ImGui::Button("Import Media... (Ctrl+O)")) {
                    open_import_dialog();
                }
                splice::ui::hover_tooltip("Import video, audio, or image files into the current folder (Ctrl+O)");
                ImGui::SameLine();
                if (ImGui::Button("+ Folder")) {
                    create_folder_in_active();
                }
                splice::ui::hover_tooltip("Create a virtual folder inside the current Media Bin view");
                ImGui::SameLine();
                ImGui::TextDisabled("Drag clips onto Timeline or Folders");

                // Folder breadcrumb bar (each crumb is also a drop target to move items up/out)
                std::vector<splice::core::FolderId> crumbs;
                for (splice::core::FolderId cur = active_media_folder_id; cur != 0;) {
                    const auto* f = project.find_folder(cur);
                    if (!f) break;
                    crumbs.push_back(cur);
                    cur = f->parent_id;
                }
                std::reverse(crumbs.begin(), crumbs.end());

                if (ImGui::SmallButton("Root")) {
                    active_media_folder_id = 0;
                }
                if (ImGui::BeginDragDropTarget()) {
                    if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload("SPLICE_MEDIA_ID")) {
                        if (pl->DataSize == sizeof(splice::core::MediaId)) {
                            move_media_to_folder(*static_cast<const splice::core::MediaId*>(pl->Data), 0);
                        }
                    }
                    ImGui::EndDragDropTarget();
                }
                splice::ui::hover_tooltip("Root Media Bin folder (drop media here to move to Root)");
                for (const auto cid : crumbs) {
                    const auto* f = project.find_folder(cid);
                    if (!f) continue;
                    ImGui::SameLine(0.0f, 4.0f);
                    ImGui::TextDisabled(">");
                    ImGui::SameLine(0.0f, 4.0f);
                    ImGui::PushID(static_cast<int>(cid + 0x100000));
                    if (ImGui::SmallButton(f->name.c_str())) {
                        active_media_folder_id = cid;
                    }
                    if (ImGui::BeginDragDropTarget()) {
                        if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload("SPLICE_MEDIA_ID")) {
                            if (pl->DataSize == sizeof(splice::core::MediaId)) {
                                move_media_to_folder(*static_cast<const splice::core::MediaId*>(pl->Data), cid);
                            }
                        }
                        ImGui::EndDragDropTarget();
                    }
                    splice::ui::hover_tooltip("Drop media here to move into this folder");
                    ImGui::PopID();
                }
                ImGui::Separator();

                // Collect value IDs (never raw pointers!) so creating/deleting/moving folders or media
                // mid-frame can never dangle on std::vector reallocation.
                project.ensure_main_timeline();
                std::vector<splice::core::FolderId> visible_folder_ids;
                for (const auto& fd : project.media_folders) {
                    if (fd.parent_id == active_media_folder_id) visible_folder_ids.push_back(fd.id);
                }
                std::vector<splice::core::TimelineId> visible_seq_ids;
                for (const auto& sq : project.sequences) {
                    if (sq.folder_id == active_media_folder_id) visible_seq_ids.push_back(sq.id);
                }
                std::vector<splice::core::MediaId> visible_media_ids;
                for (const auto& mi : project.media_bin) {
                    if (mi.folder_id == active_media_folder_id) visible_media_ids.push_back(mi.id);
                }

                static splice::core::TimelineId ctx_seq_id = 0;
                static splice::core::TimelineId rename_seq_id = 0;
                static char rename_seq_buf[128]{};
                static bool open_rename_seq_popup = false;

                // Right-click on empty Media Bin area
                if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup) &&
                    !ImGui::IsAnyItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    ImGui::OpenPopup("##media_bin_empty_ctx");
                }
                if (ImGui::BeginPopup("##media_bin_empty_ctx")) {
                    if (ImGui::MenuItem("New Folder")) {
                        create_folder_in_active();
                    }
                    if (ImGui::MenuItem("Import Media...", "Ctrl+O")) {
                        open_import_dialog();
                    }
                    if (active_media_folder_id != 0) {
                        ImGui::Separator();
                        if (ImGui::MenuItem("Back to Root")) {
                            active_media_folder_id = 0;
                        }
                    }
                    ImGui::EndPopup();
                }

                if (visible_folder_ids.empty() && visible_seq_ids.empty() && visible_media_ids.empty()) {
                    ImGui::TextDisabled(active_media_folder_id == 0
                                            ? "No media imported. Click Import Media, + Folder, or drop files onto the window."
                                            : "Empty folder. Drag items here or drop files onto the window.");
                } else {
                    const float avail_w = ImGui::GetContentRegionAvail().x;
                    const float gap = 8.0f;
                    const float card_w = 136.0f;
                    const float thumb_h = 84.0f;
                    const float card_h = thumb_h + 34.0f;
                    const int cols = std::max(1, static_cast<int>((avail_w + gap) / (card_w + gap)));
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    struct MediaCardRect {
                        splice::core::MediaId id = 0;
                        ImVec2 p0{};
                        ImVec2 p1{};
                    };
                    std::vector<MediaCardRect> media_card_rects;
                    media_card_rects.reserve(visible_media_ids.size());

                    int col = 0;
                    // Draw virtual folder cards first
                    for (const auto fid_iter : visible_folder_ids) {
                        const auto* fd = project.find_folder(fid_iter);
                        if (!fd) continue;
                        if (col > 0) ImGui::SameLine(0.0f, gap);
                        ImGui::PushID(static_cast<int>(fd->id + 0x200000));

                        const ImVec2 p0 = ImGui::GetCursorScreenPos();
                        const ImVec2 p1(p0.x + card_w, p0.y + card_h);
                        const ImVec2 t1(p1.x, p0.y + thumb_h);

                        ImGui::InvisibleButton("##folder_card", ImVec2(card_w, card_h));
                        const bool hov = ImGui::IsItemHovered();

                        const ImVec4 fc = ImGui::ColorConvertU32ToFloat4(fd->color_rgba);
                        const ImU32 fill_col = ImGui::ColorConvertFloat4ToU32(
                            ImVec4(fc.x * 0.42f, fc.y * 0.42f, fc.z * 0.42f, 1.0f));
                        const ImU32 tab_col = ImGui::ColorConvertFloat4ToU32(
                            ImVec4(fc.x * 0.85f, fc.y * 0.85f, fc.z * 0.85f, 1.0f));
                        const ImU32 border_col = hov ? IM_COL32(255, 255, 255, 255)
                                                     : ImGui::ColorConvertFloat4ToU32(fc);

                        dl->AddRectFilled(p0, p1,
                                          hov ? IM_COL32(34, 42, 54, 255) : IM_COL32(22, 27, 35, 255),
                                          6.0f);
                        // Folder silhouette inside thumbnail area
                        const float fx0 = p0.x + 18.0f;
                        const float fx1 = p1.x - 18.0f;
                        const float fy0 = p0.y + 18.0f;
                        const float fy1 = t1.y - 10.0f;
                        dl->AddRectFilled(ImVec2(fx0, fy0), ImVec2(fx0 + 38.0f, fy0 + 12.0f), tab_col, 3.0f);
                        dl->AddRectFilled(ImVec2(fx0, fy0 + 8.0f), ImVec2(fx1, fy1), fill_col, 5.0f);
                        dl->AddRect(ImVec2(fx0, fy0 + 8.0f), ImVec2(fx1, fy1), border_col, 5.0f, 0, 1.6f);

                        // Item count badge
                        int count = 0;
                        for (const auto& mi : project.media_bin) if (mi.folder_id == fd->id) ++count;
                        for (const auto& sf : project.media_folders) if (sf.parent_id == fd->id) ++count;
                        char cnt_buf[24]{};
                        std::snprintf(cnt_buf, sizeof(cnt_buf), "%d item%s", count, count == 1 ? "" : "s");
                        const ImVec2 csz = ImGui::CalcTextSize(cnt_buf);
                        dl->AddText(ImVec2((fx0 + fx1 - csz.x) * 0.5f, (fy0 + 8.0f + fy1 - csz.y) * 0.5f),
                                    IM_COL32(238, 242, 248, 240), cnt_buf);

                        // Folder name
                        dl->PushClipRect(ImVec2(p0.x + 6.0f, t1.y + 4.0f),
                                         ImVec2(p1.x - 6.0f, p1.y - 4.0f), true);
                        dl->AddText(ImVec2(p0.x + 6.0f, t1.y + 7.0f),
                                    IM_COL32(226, 232, 240, 255), fd->name.c_str());
                        dl->PopClipRect();

                        dl->AddRect(p0, p1, border_col, 6.0f, 0, hov ? 2.0f : 1.1f);

                        // Drop target: drag existing media cards into this folder!
                        if (ImGui::BeginDragDropTarget()) {
                            if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload("SPLICE_MEDIA_ID")) {
                                if (pl->DataSize == sizeof(splice::core::MediaId)) {
                                    move_media_to_folder(*static_cast<const splice::core::MediaId*>(pl->Data), fd->id);
                                }
                            }
                            ImGui::EndDragDropTarget();
                        }

                        if (hov && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                            active_media_folder_id = fd->id;
                        } else if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                            ctx_folder_id = fd->id;
                            ImGui::OpenPopup("##folder_ctx_menu");
                        } else if (hov && splice::ui::tooltips_enabled()) {
                            ImGui::SetTooltip("%s (%s)\nDouble-click to open  •  Drop clips here  •  Right-click to rename/recolor/delete",
                                              fd->name.c_str(), cnt_buf);
                        }

                        if (ImGui::BeginPopup("##folder_ctx_menu")) {
                            if (auto* fmut = project.find_folder(ctx_folder_id)) {
                                if (ImGui::MenuItem("Open Folder")) {
                                    active_media_folder_id = fmut->id;
                                }
                                if (ImGui::MenuItem("Rename...")) {
                                    rename_folder_id = fmut->id;
                                    std::snprintf(rename_folder_buf, sizeof(rename_folder_buf), "%s", fmut->name.c_str());
                                    open_rename_folder_popup = true;
                                }
                                if (ImGui::BeginMenu("Color")) {
                                    static constexpr uint32_t kFolderColors[10] = {
                                        0xFF8C6B42u, 0xFFE29A3Au, 0xFF52B8CCu, 0xFF59C734u, 0xFF5A5AF0u,
                                        0xFFE048B8u, 0xFF5288F0u, 0xFF42D0A0u, 0xFFF0D042u, 0xFF98A3B4u,
                                    };
                                    for (int ci = 0; ci < 10; ++ci) {
                                        if (ci % 5 != 0) ImGui::SameLine(0.0f, 4.0f);
                                        ImGui::PushID(ci);
                                        const ImVec4 c4 = ImGui::ColorConvertU32ToFloat4(kFolderColors[ci]);
                                        if (ImGui::ColorButton("##fc", c4, ImGuiColorEditFlags_NoTooltip, ImVec2(22.0f, 22.0f))) {
                                            auto bm = project.media_bin;
                                            auto bf = project.media_folders;
                                            fmut->color_rgba = kFolderColors[ci];
                                            cmd_stack.execute(
                                                std::make_unique<splice::core::MediaBinSnapshotCommand>(
                                                    "Recolor Folder", bm, bf, project.media_bin, project.media_folders),
                                                project);
                                        }
                                        ImGui::PopID();
                                    }
                                    ImGui::Separator();
                                    ImVec4 custom = ImGui::ColorConvertU32ToFloat4(fmut->color_rgba);
                                    if (ImGui::ColorEdit4("Custom##fcol", &custom.x, ImGuiColorEditFlags_NoInputs)) {
                                        auto bm = project.media_bin;
                                        auto bf = project.media_folders;
                                        fmut->color_rgba = ImGui::ColorConvertFloat4ToU32(custom);
                                        cmd_stack.execute(
                                            std::make_unique<splice::core::MediaBinSnapshotCommand>(
                                                "Recolor Folder", bm, bf, project.media_bin, project.media_folders),
                                            project);
                                    }
                                    ImGui::EndMenu();
                                }
                                ImGui::Separator();
                                if (ImGui::MenuItem("Delete Folder (keep files on disk)")) {
                                    delete_virtual_folder(fmut->id);
                                }
                            }
                            ImGui::EndPopup();
                        }

                        ImGui::PopID();
                        col = (col + 1) % cols;
                    }

                    // Draw timeline cards (main Timeline + Compound Clip timelines)
                    for (const auto sid_iter : visible_seq_ids) {
                        const auto* sq = project.find_sequence(sid_iter);
                        if (!sq) continue;
                        if (col > 0) ImGui::SameLine(0.0f, gap);
                        ImGui::PushID(static_cast<int>(sq->id + 0x300000));

                        const ImVec2 p0 = ImGui::GetCursorScreenPos();
                        const ImVec2 p1(p0.x + card_w, p0.y + card_h);
                        const ImVec2 t1(p1.x, p0.y + thumb_h);

                        ImGui::InvisibleButton("##seq_card", ImVec2(card_w, card_h));
                        const bool hov = ImGui::IsItemHovered();
                        const bool is_main_tl = (sq->id == project.main_timeline_id);
                        const bool is_active_tl = (sq->id == project.active_timeline_id);
                        const ImU32 bg_col = is_main_tl ? IM_COL32(28, 62, 76, 255) : IM_COL32(62, 46, 108, 255);
                        const ImU32 bd_col = is_active_tl ? IM_COL32(255, 255, 255, 255)
                                                          : (is_main_tl ? IM_COL32(62, 184, 204, 255)
                                                                        : IM_COL32(168, 124, 240, 255));

                        dl->AddRectFilled(p0, p1,
                                          hov ? IM_COL32(36, 44, 58, 255) : IM_COL32(22, 27, 35, 255),
                                          6.0f);
                        dl->AddRectFilled(p0, t1, bg_col, 6.0f, ImDrawFlags_RoundCornersTop);
                        const char* seq_lbl = is_main_tl ? "TIMELINE" : "COMPOUND";
                        const ImVec2 ssz = ImGui::CalcTextSize(seq_lbl);
                        dl->AddText(ImVec2((p0.x + p1.x - ssz.x) * 0.5f, (p0.y + t1.y - ssz.y) * 0.5f),
                                    IM_COL32(236, 242, 252, 235), seq_lbl);

                        // Top-left badge (TL / CC)
                        dl->AddRectFilled(ImVec2(p0.x + 5.0f, p0.y + 5.0f),
                                          ImVec2(p0.x + 30.0f, p0.y + 21.0f),
                                          IM_COL32(10, 13, 18, 210), 3.0f);
                        dl->AddText(ImVec2(p0.x + 9.0f, p0.y + 5.0f), bd_col, is_main_tl ? "TL" : "CC");

                        // Duration pill
                        const double sdur = project.sequence_duration(sq->id);
                        char sdur_buf[16]{};
                        std::snprintf(sdur_buf, sizeof(sdur_buf), "%02d:%02d",
                                      static_cast<int>(sdur) / 60, static_cast<int>(sdur) % 60);
                        const ImVec2 dsz = ImGui::CalcTextSize(sdur_buf);
                        dl->AddRectFilled(ImVec2(t1.x - dsz.x - 10.0f, t1.y - dsz.y - 6.0f),
                                          ImVec2(t1.x - 4.0f, t1.y - 3.0f),
                                          IM_COL32(10, 13, 18, 215), 3.0f);
                        dl->AddText(ImVec2(t1.x - dsz.x - 7.0f, t1.y - dsz.y - 5.0f),
                                    IM_COL32(236, 240, 246, 245), sdur_buf);

                        // Name
                        dl->PushClipRect(ImVec2(p0.x + 6.0f, t1.y + 4.0f),
                                         ImVec2(p1.x - 6.0f, p1.y - 4.0f), true);
                        dl->AddText(ImVec2(p0.x + 6.0f, t1.y + 7.0f),
                                    IM_COL32(226, 232, 240, 255), sq->name.c_str());
                        dl->PopClipRect();

                        dl->AddRect(p0, p1, bd_col, 6.0f, 0, (hov || is_active_tl) ? 2.0f : 1.1f);

                        if (hov && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                            tl_state.request_open_timeline_id = sq->id;
                        } else if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                            ctx_seq_id = sq->id;
                            ImGui::OpenPopup("##seq_ctx_menu");
                        } else if (hov && splice::ui::tooltips_enabled()) {
                            ImGui::SetTooltip("%s (%s)\nDouble-click to open tab  •  Right-click to rename/move/delete",
                                              sq->name.c_str(), sdur_buf);
                        }

                        if (ImGui::BeginPopup("##seq_ctx_menu")) {
                            if (auto* smut = project.find_sequence(ctx_seq_id)) {
                                if (ImGui::MenuItem("Open in Timeline Tab")) {
                                    tl_state.request_open_timeline_id = smut->id;
                                }
                                if (ImGui::MenuItem("Rename...")) {
                                    rename_seq_id = smut->id;
                                    std::snprintf(rename_seq_buf, sizeof(rename_seq_buf), "%s", smut->name.c_str());
                                    open_rename_seq_popup = true;
                                }
                                if (ImGui::BeginMenu("Move to Folder")) {
                                    if (ImGui::MenuItem("Root", nullptr, smut->folder_id == 0)) {
                                        auto bt = project.tracks;
                                        auto bm = project.markers;
                                        auto bs = project.sequences;
                                        smut->folder_id = 0;
                                        cmd_stack.execute(
                                            std::make_unique<splice::core::CompoundSnapshotCommand>(
                                                "Move Timeline to Folder", bt, bm, bs,
                                                project.tracks, project.markers, project.sequences),
                                            project);
                                    }
                                    for (const auto& fd : project.media_folders) {
                                        if (ImGui::MenuItem(fd.name.c_str(), nullptr, smut->folder_id == fd.id)) {
                                            auto bt = project.tracks;
                                            auto bm = project.markers;
                                            auto bs = project.sequences;
                                            smut->folder_id = fd.id;
                                            cmd_stack.execute(
                                                std::make_unique<splice::core::CompoundSnapshotCommand>(
                                                    "Move Timeline to Folder", bt, bm, bs,
                                                    project.tracks, project.markers, project.sequences),
                                                project);
                                        }
                                    }
                                    ImGui::EndMenu();
                                }
                                if (smut->id != project.main_timeline_id) {
                                    ImGui::Separator();
                                    if (ImGui::MenuItem("Delete Compound Timeline (keep media on disk)")) {
                                        auto bt = project.tracks;
                                        auto bm = project.markers;
                                        auto bs = project.sequences;
                                        const auto del_id = smut->id;
                                        if (project.active_timeline_id == del_id) {
                                            project.switch_active_timeline(project.main_timeline_id);
                                        }
                                        std::erase_if(project.sequences, [&](const splice::core::TimelineSequence& s) {
                                            return s.id == del_id;
                                        });
                                        cmd_stack.execute(
                                            std::make_unique<splice::core::CompoundSnapshotCommand>(
                                                "Delete Compound Timeline", bt, bm, bs,
                                                project.tracks, project.markers, project.sequences),
                                            project);
                                    }
                                }
                            }
                            ImGui::EndPopup();
                        }

                        ImGui::PopID();
                        col = (col + 1) % cols;
                    }

                    for (const auto mid_iter : visible_media_ids) {
                        const auto* mp = project.find_media(mid_iter);
                        if (!mp) continue;
                        const auto& m = *mp;
                        if (col > 0) ImGui::SameLine(0.0f, gap);
                        ImGui::PushID(static_cast<int>(m.id));

                        const ImVec2 p0 = ImGui::GetCursorScreenPos();
                        const ImVec2 p1(p0.x + card_w, p0.y + card_h);
                        const ImVec2 t1(p1.x, p0.y + thumb_h);

                        ImGui::InvisibleButton("##media_card", ImVec2(card_w, card_h));
                        const bool hov = ImGui::IsItemHovered();
                        const bool active = ImGui::IsItemActive();
                        const bool is_sel = (selected_media_ids.count(m.id) > 0);
                        media_card_rects.push_back({m.id, p0, p1});

                        if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                            if (ImGui::GetIO().KeyShift) {
                                if (is_sel) selected_media_ids.erase(m.id);
                                else selected_media_ids.insert(m.id);
                            } else if (!is_sel) {
                                selected_media_ids.clear();
                                selected_media_ids.insert(m.id);
                            }
                        }

                        // Card frame
                        dl->AddRectFilled(p0, p1,
                                          is_sel ? IM_COL32(30, 56, 70, 255)
                                                 : (hov ? IM_COL32(34, 42, 54, 255) : IM_COL32(22, 27, 35, 255)),
                                          6.0f);

                        // Thumbnail or audio-only graphic
                        const bool is_img = splice::core::is_still_image_path(m.path);
                        if (m.has_video) {
                            const double sample_t = is_img ? 0.0 : std::max(0.0, m.duration * 0.12);
                            ImTextureID ttex = thumbs.get_or_request(m.path, sample_t);
                            if (ttex == ImTextureID_Invalid && !is_img) {
                                ttex = thumbs.get_or_request(m.path, 0.0);
                            }
                            if (ttex != ImTextureID_Invalid) {
                                dl->AddImageRounded(ttex, p0, t1, ImVec2(0, 0), ImVec2(1, 1),
                                                    IM_COL32(255, 255, 255, 255), 6.0f,
                                                    ImDrawFlags_RoundCornersTop);
                            } else {
                                dl->AddRectFilled(p0, t1, IM_COL32(28, 60, 74, 255), 6.0f,
                                                  ImDrawFlags_RoundCornersTop);
                                dl->AddText(ImVec2(p0.x + card_w * 0.5f - 18.0f, p0.y + thumb_h * 0.5f - 8.0f),
                                            IM_COL32(140, 204, 218, 220), "VIDEO");
                            }
                        } else {
                            dl->AddRectFilled(p0, t1, IM_COL32(72, 50, 22, 255), 6.0f,
                                              ImDrawFlags_RoundCornersTop);
                            // Simple decorative waveform bars for audio-only items
                            const float mid_y = p0.y + thumb_h * 0.5f;
                            for (int bi = 0; bi < 16; ++bi) {
                                const float bx = p0.x + 12.0f + bi * 7.2f;
                                const float bh = 6.0f + 20.0f * std::abs(std::sin(bi * 0.9f + static_cast<float>(m.id)));
                                dl->AddRectFilled(ImVec2(bx, mid_y - bh * 0.5f),
                                                  ImVec2(bx + 4.0f, mid_y + bh * 0.5f),
                                                  IM_COL32(236, 172, 82, 220), 2.0f);
                            }
                        }

                        // Top-left type badge (IMG / V+A / V / A)
                        const char* badge = is_img ? "IMG"
                                            : (m.has_video && m.has_audio) ? "V+A"
                                            : (m.has_video ? "V" : "A");
                        const ImU32 badge_col = is_img ? IM_COL32(150, 224, 150, 235)
                                                : (m.has_video ? IM_COL32(42, 162, 182, 230)
                                                               : IM_COL32(220, 148, 52, 230));
                        dl->AddRectFilled(ImVec2(p0.x + 5.0f, p0.y + 5.0f),
                                          ImVec2(p0.x + 34.0f, p0.y + 21.0f),
                                          IM_COL32(10, 13, 18, 210), 3.0f);
                        dl->AddText(ImVec2(p0.x + 9.0f, p0.y + 5.0f), badge_col, badge);

                        // Bottom-right duration pill
                        const int dm = static_cast<int>(m.duration) / 60;
                        const int ds = static_cast<int>(m.duration) % 60;
                        char dur_buf[16]{};
                        std::snprintf(dur_buf, sizeof(dur_buf), "%02d:%02d", dm, ds);
                        const ImVec2 dsz = ImGui::CalcTextSize(dur_buf);
                        dl->AddRectFilled(ImVec2(t1.x - dsz.x - 10.0f, t1.y - dsz.y - 6.0f),
                                          ImVec2(t1.x - 4.0f, t1.y - 3.0f),
                                          IM_COL32(10, 13, 18, 215), 3.0f);
                        dl->AddText(ImVec2(t1.x - dsz.x - 7.0f, t1.y - dsz.y - 5.0f),
                                    IM_COL32(236, 240, 246, 245), dur_buf);

                        // Clip name clipped inside bottom strip
                        dl->PushClipRect(ImVec2(p0.x + 6.0f, t1.y + 4.0f),
                                         ImVec2(p1.x - 6.0f, p1.y - 4.0f), true);
                        dl->AddText(ImVec2(p0.x + 6.0f, t1.y + 7.0f),
                                    IM_COL32(226, 232, 240, 255), m.name.c_str());
                        dl->PopClipRect();

                        // Crisp border (white/cyan when selected, cyan on hover/drag)
                        dl->AddRect(p0, p1,
                                    is_sel ? IM_COL32(255, 255, 255, 255)
                                           : ((hov || active) ? IM_COL32(62, 184, 204, 255)
                                                              : IM_COL32(48, 58, 74, 255)),
                                    6.0f, 0, is_sel ? 2.2f : (hov ? 1.8f : 1.0f));

                        // Drag source -> Timeline drop target (or Folder drop target for bulk move!)
                        if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
                            const splice::core::MediaId payload_id = m.id;
                            ImGui::SetDragDropPayload("SPLICE_MEDIA_ID", &payload_id, sizeof(payload_id));
                            if (selected_media_ids.count(m.id) > 0 && selected_media_ids.size() > 1) {
                                ImGui::Text("Moving %zu selected items", selected_media_ids.size());
                            } else {
                                if (m.has_video) {
                                    const double preview_t = is_img ? 0.0 : std::max(0.0, m.duration * 0.12);
                                    const ImTextureID ptex = thumbs.get_or_request(m.path, preview_t);
                                    if (ptex != ImTextureID_Invalid) {
                                        ImGui::Image(ptex, ImVec2(96.0f, 54.0f));
                                    }
                                }
                                ImGui::Text("%s (%s)", m.name.c_str(), dur_buf);
                            }
                            ImGui::EndDragDropSource();
                        }

                        // Double-click inserts directly at playhead
                        if (hov && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                            if (m.has_video) {
                                splice::ui::action_insert_from_media(project, cmd_stack, tl_state, m.id);
                            } else if (m.has_audio) {
                                splice::core::TrackId target_at = 0;
                                for (const auto& tr : project.tracks) {
                                    if (tr.type == splice::core::TrackType::Audio && !tr.locked) {
                                        target_at = tr.id;
                                        break;
                                    }
                                }
                                if (target_at == 0) {
                                    auto before = project.tracks;
                                    int acount = 1;
                                    for (const auto& tr : project.tracks) {
                                        if (tr.type == splice::core::TrackType::Audio) ++acount;
                                    }
                                    target_at = project.add_track("A" + std::to_string(acount) + "  Audio",
                                                                  splice::core::TrackType::Audio);
                                    cmd_stack.execute(
                                        std::make_unique<splice::core::ProjectSnapshotCommand>(
                                            "Add Audio Track", before, project.tracks),
                                        project);
                                }
                                splice::core::Clip ac{project.next_id(), m.id, target_at, m.name,
                                                      tl_state.playhead, 0.0, m.duration,
                                                      std::nullopt, {}};
                                tl_state.selected_clip = ac.id;
                                cmd_stack.execute(
                                    std::make_unique<splice::core::InsertClipCommand>(
                                        target_at, std::move(ac), tl_state.insert_mode),
                                    project);
                            }
                        } else if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                            ctx_media_id = m.id;
                            if (selected_media_ids.count(m.id) == 0) {
                                selected_media_ids.clear();
                                selected_media_ids.insert(m.id);
                            }
                            ImGui::OpenPopup("##media_ctx_menu");
                        } else if (hov && splice::ui::tooltips_enabled()) {
                            ImGui::SetTooltip("%s\n%dx%d • %.2fs • %s\nShift+Click or drag box to multi-select  •  Double-click/drag to Timeline  •  Right-click for options",
                                              m.name.c_str(), m.width, m.height, m.duration, badge);
                        }

                        if (ImGui::BeginPopup("##media_ctx_menu")) {
                            if (const auto* cm = project.find_media(ctx_media_id)) {
                                if (ImGui::MenuItem("Add to Timeline at Playhead")) {
                                    if (cm->has_video) {
                                        splice::ui::action_insert_from_media(project, cmd_stack, tl_state, cm->id);
                                    } else if (cm->has_audio) {
                                        splice::core::TrackId target_at = 0;
                                        for (const auto& tr : project.tracks) {
                                            if (tr.type == splice::core::TrackType::Audio && !tr.locked) {
                                                target_at = tr.id;
                                                break;
                                            }
                                        }
                                        if (target_at != 0) {
                                            splice::core::Clip ac{project.next_id(), cm->id, target_at, cm->name,
                                                                  tl_state.playhead, 0.0, cm->duration,
                                                                  std::nullopt, {}};
                                            tl_state.selected_clip = ac.id;
                                            cmd_stack.execute(
                                                std::make_unique<splice::core::InsertClipCommand>(
                                                    target_at, std::move(ac), tl_state.insert_mode),
                                                project);
                                        }
                                    }
                                }
                                const size_t sel_n = (selected_media_ids.count(cm->id) > 0) ? selected_media_ids.size() : 1;
                                const std::string move_lbl = (sel_n > 1)
                                                                 ? ("Move " + std::to_string(sel_n) + " Selected to Folder")
                                                                 : "Move to Folder";
                                if (ImGui::BeginMenu(move_lbl.c_str())) {
                                    if (ImGui::MenuItem("Root", nullptr, cm->folder_id == 0)) {
                                        move_media_to_folder(cm->id, 0);
                                    }
                                    for (const auto& fd : project.media_folders) {
                                        if (ImGui::MenuItem(fd.name.c_str(), nullptr, cm->folder_id == fd.id)) {
                                            move_media_to_folder(cm->id, fd.id);
                                        }
                                    }
                                    ImGui::EndMenu();
                                }
                                ImGui::Separator();
                                const std::string rem_lbl = (sel_n > 1)
                                                                ? ("Remove " + std::to_string(sel_n) + " Selected from Media Bin (keep files on disk)")
                                                                : "Remove from Media Bin (keep file on disk)";
                                if (ImGui::MenuItem(rem_lbl.c_str())) {
                                    remove_media_from_bin(cm->id);
                                }
                            }
                            ImGui::EndPopup();
                        }

                        ImGui::PopID();
                        col = (col + 1) % cols;
                    }

                    // Click/drag empty Media Bin space to deselect or draw marquee selection box
                    if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                        !ImGui::IsAnyItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                        if (!ImGui::GetIO().KeyShift) {
                            selected_media_ids.clear();
                        }
                        mb_marquee_active = true;
                        mb_marquee_p0 = ImGui::GetIO().MousePos;
                        mb_marquee_p1 = mb_marquee_p0;
                    }
                    if (mb_marquee_active) {
                        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                            mb_marquee_p1 = ImGui::GetIO().MousePos;
                            const ImVec2 rmin(std::min(mb_marquee_p0.x, mb_marquee_p1.x),
                                              std::min(mb_marquee_p0.y, mb_marquee_p1.y));
                            const ImVec2 rmax(std::max(mb_marquee_p0.x, mb_marquee_p1.x),
                                              std::max(mb_marquee_p0.y, mb_marquee_p1.y));
                            if ((rmax.x - rmin.x) > 3.0f || (rmax.y - rmin.y) > 3.0f) {
                                dl->AddRectFilled(rmin, rmax, IM_COL32(62, 184, 204, 42), 2.0f);
                                dl->AddRect(rmin, rmax, IM_COL32(62, 184, 204, 220), 2.0f, 0, 1.4f);
                            }
                        } else {
                            const ImVec2 rmin(std::min(mb_marquee_p0.x, mb_marquee_p1.x),
                                              std::min(mb_marquee_p0.y, mb_marquee_p1.y));
                            const ImVec2 rmax(std::max(mb_marquee_p0.x, mb_marquee_p1.x),
                                              std::max(mb_marquee_p0.y, mb_marquee_p1.y));
                            if ((rmax.x - rmin.x) > 4.0f || (rmax.y - rmin.y) > 4.0f) {
                                for (const auto& cr : media_card_rects) {
                                    const bool overlaps =
                                        !(cr.p1.x < rmin.x || cr.p0.x > rmax.x ||
                                          cr.p1.y < rmin.y || cr.p0.y > rmax.y);
                                    if (overlaps) selected_media_ids.insert(cr.id);
                                }
                            }
                            mb_marquee_active = false;
                        }
                    }
                }

                if (open_rename_seq_popup) {
                    ImGui::OpenPopup("Rename Timeline##seq_rename");
                    open_rename_seq_popup = false;
                }
                if (ImGui::BeginPopupModal("Rename Timeline##seq_rename", nullptr,
                                             ImGuiWindowFlags_AlwaysAutoResize)) {
                    ImGui::SetNextItemWidth(240.0f);
                    const bool enter = ImGui::InputText("Name", rename_seq_buf, sizeof(rename_seq_buf),
                                                        ImGuiInputTextFlags_EnterReturnsTrue |
                                                            ImGuiInputTextFlags_AutoSelectAll);
                    if (enter || ImGui::Button("OK")) {
                        if (auto* smut = project.find_sequence(rename_seq_id)) {
                            const std::string new_name(rename_seq_buf);
                            if (!new_name.empty() && new_name != smut->name) {
                                auto bt = project.tracks;
                                auto bm = project.markers;
                                auto bs = project.sequences;
                                smut->name = new_name;
                                cmd_stack.execute(
                                    std::make_unique<splice::core::CompoundSnapshotCommand>(
                                        "Rename Timeline", bt, bm, bs,
                                        project.tracks, project.markers, project.sequences),
                                    project);
                            }
                        }
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel")) {
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::EndPopup();
                }

                if (open_rename_folder_popup) {
                    ImGui::OpenPopup("Rename Folder##media_folder_rename");
                    open_rename_folder_popup = false;
                }
                if (ImGui::BeginPopupModal("Rename Folder##media_folder_rename", nullptr,
                                             ImGuiWindowFlags_AlwaysAutoResize)) {
                    ImGui::SetNextItemWidth(240.0f);
                    const bool enter = ImGui::InputText("Name", rename_folder_buf, sizeof(rename_folder_buf),
                                                        ImGuiInputTextFlags_EnterReturnsTrue |
                                                            ImGuiInputTextFlags_AutoSelectAll);
                    if (enter || ImGui::Button("OK")) {
                        if (auto* fmut = project.find_folder(rename_folder_id)) {
                            const std::string new_name(rename_folder_buf);
                            if (!new_name.empty() && new_name != fmut->name) {
                                auto bm = project.media_bin;
                                auto bf = project.media_folders;
                                fmut->name = new_name;
                                cmd_stack.execute(
                                    std::make_unique<splice::core::MediaBinSnapshotCommand>(
                                        "Rename Folder", bm, bf, project.media_bin, project.media_folders),
                                    project);
                            }
                        }
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel")) {
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::EndPopup();
                }
            }
            ImGui::End();
        }

        if (show_save_project_dialog) {
            if (ImGui::Begin("Save Project As", &show_save_project_dialog, ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::InputText("Folder", save_dir_buf, sizeof(save_dir_buf));
                ImGui::SameLine();
                if (ImGui::Button("Browse...##save_dir")) {
                    browse_save_folder();
                }
                ImGui::InputText("File Name", save_name_buf, sizeof(save_name_buf));
                const std::string resolved =
                    (std::filesystem::path(save_dir_buf) / save_name_buf).string();
                ImGui::TextDisabled("Path: %s", resolved.c_str());
                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                if (ImGui::Button("Save", ImVec2(110.0f, 0.0f))) {
                    if (do_save_project(resolved)) {
                        show_save_project_dialog = false;
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(110.0f, 0.0f))) {
                    show_save_project_dialog = false;
                }
            }
            ImGui::End();
        }

        if (show_settings) {
            if (ImGui::Begin("Settings", &show_settings, ImGuiWindowFlags_AlwaysAutoResize)) {
                bool changed = false;
                ImGui::SeparatorText("Appearance");
                if (ImGui::SliderFloat("Global UI Scale", &settings.ui_scale, 0.75f, 2.00f, "%.2fx")) {
                    apply_ui_scale(settings.ui_scale);
                    changed = true;
                }
                splice::ui::hover_tooltip("Scale the entire editor interface (fonts, buttons, spacing, panels)");
                ImGui::SameLine();
                if (ImGui::SmallButton("Reset 1.0x")) {
                    settings.ui_scale = 1.0f;
                    apply_ui_scale(settings.ui_scale);
                    changed = true;
                }
                splice::ui::hover_tooltip("Reset Global UI Scale to 1.0x");
                if (ImGui::Checkbox("Show hover tooltips", &settings.show_tooltips)) {
                    splice::ui::set_tooltips_enabled(settings.show_tooltips);
                    changed = true;
                }
                splice::ui::hover_tooltip("Enable or disable hover tooltips across buttons, sliders, and panels");
                changed |= ImGui::Checkbox("Show clip overlap indicator", &settings.show_overlap_indicator);
                splice::ui::hover_tooltip("Highlight overlapping parts of clips (and their linked clips) in red on the timeline");
                changed |= splice::ui::precision_slider_float(
                    "Timeline Scroll Speed", &settings.timeline_scroll_speed, 10.0f, 300.0f, "%.0f px").changed;
                splice::ui::hover_tooltip("Horizontal scroll speed in pixels per mouse-wheel notch (Shift-drag for precision, double-click for custom value)");
                changed |= splice::ui::precision_slider_float(
                    "Touchpad Scroll Speed", &settings.touchpad_scroll_speed, 10.0f, 300.0f, "%.0f px").changed;
                splice::ui::hover_tooltip("Touchpad horizontal & vertical scroll speed (Shift-drag for precision, double-click for custom value)");
                ImGui::SeparatorText("Playback");
                if (ImGui::Checkbox("Decode on main thread", &settings.decode_on_main_thread)) {
                    async_decoder.close();
                    decoder.close();
                    active_video_path.clear();
                    last_decoded_src_time = -1.0;
                    last_scrub_target_sec = -1.0;
                    changed = true;
                }
                splice::ui::hover_tooltip("If you experience jitters during playback, turn this option on.");
                ImGui::SeparatorText("Memory & Cache");
                const uint64_t total_vram_b = query_total_vram_bytes();
                const float total_vram_gib = std::max(0.25f, static_cast<float>(total_vram_b) / (1024.0f * 1024.0f * 1024.0f));
                const char* cache_modes[] = {"Auto (% of VRAM)", "Manual (GiB)"};
                changed |= ImGui::Combo("Cache Limit Mode", &settings.cache_limit_mode, cache_modes, 2);
                splice::ui::hover_tooltip("Choose whether the frame cache limit is a % of system GPU budget or a fixed GiB value");
                if (settings.cache_limit_mode == 0) {
                    changed |= splice::ui::precision_slider_float(
                        "VRAM Cache %", &settings.cache_vram_percent, 10.0f, 100.0f, "%.0f%%").changed;
                    splice::ui::hover_tooltip("Percentage of detected system GPU/VRAM budget reserved lazily for cached frames");
                } else {
                    settings.cache_manual_gib = std::clamp(settings.cache_manual_gib, 0.10f, total_vram_gib);
                    changed |= splice::ui::precision_slider_float(
                        "Max Cache (GiB)", &settings.cache_manual_gib, 0.10f, total_vram_gib, "%.2f GiB").changed;
                    splice::ui::hover_tooltip("Manual lazy LRU NV12 frame cache cap (max = detected system GPU budget)");
                }
                changed |= ImGui::SliderInt("Export Queue Frames", &settings.export_queue_frames, 4, 256, "%d frames");
                splice::ui::hover_tooltip("Number of rendered NV12 frames buffered ahead of the background VCN export encoder");
                if (ImGui::SmallButton("Clear Frame Cache")) {
                    cached_preview_override = nullptr;
                    frame_cache.clear();
                }
                splice::ui::hover_tooltip("Immediately free all cached decoded NV12 frames");

                ImGui::SeparatorText("Audio");
                changed |= ImGui::Checkbox("Mix all unmuted audio tracks into one AAC track on export",
                                           &settings.mix_all_audio_tracks);
                splice::ui::hover_tooltip("Mixes all unmuted (or soloed) audio tracks into a single stereo AAC stream on export");
                if (ImGui::SliderFloat("Master Volume", &master_volume, 0.0f, 1.5f, "%.2f")) {
                    settings.master_volume = master_volume;
                    changed = true;
                }
                splice::ui::hover_tooltip("Master playback and export audio gain multiplier (1.00 = 0 dB)");
                ImGui::SeparatorText("Default Export");
                const char* codecs[] = {"H.264", "H.265 / HEVC"};
                changed |= ImGui::Combo("Codec", &settings.export_codec_idx, codecs, 2);
                splice::ui::hover_tooltip("Default video codec selected in the Export Video dialog");
                changed |= ImGui::Checkbox("Prefer VAAPI Hardware Encode", &settings.export_prefer_vaapi);
                splice::ui::hover_tooltip("Use AMD VCN hardware encoding via VAAPI when available (falls back to CPU otherwise)");
                if (changed || ImGui::Button("Save Settings")) {
                    splice::core::save_settings(settings);
                }
                splice::ui::hover_tooltip("Persist current settings to splice_settings.cfg");
                ImGui::TextDisabled("Saved to splice_settings.cfg");
            }
            ImGui::End();
        }

        if (show_export_dialog) {
            if (ImGui::Begin("Export Video", &show_export_dialog, ImGuiWindowFlags_AlwaysAutoResize)) {
                bool cfg_changed = false;
                ImGui::InputText("Folder", export_dir_buf, sizeof(export_dir_buf));
                ImGui::SameLine();
                if (ImGui::Button("Browse...##export_dir")) {
                    browse_export_folder();
                }
                ImGui::InputText("File Name", export_name_buf, sizeof(export_name_buf));
                constexpr const char* kExt[] = {".mp4", ".mkv", ".mov"};
                const int cidx = std::clamp(settings.export_container_idx, 0, 2);
                std::string disp_file = export_name_buf;
                if (disp_file.empty()) disp_file = "splice_export";
                for (const char* ext : kExt) {
                    const std::string es(ext);
                    if (disp_file.size() >= es.size() &&
                        disp_file.substr(disp_file.size() - es.size()) == es) {
                        disp_file.resize(disp_file.size() - es.size());
                        break;
                    }
                }
                disp_file += kExt[cidx];
                const std::string resolved =
                    (std::filesystem::path(export_dir_buf) / disp_file).string();
                ImGui::TextDisabled("Output: %s", resolved.c_str());

                const char* containers[] = {"MP4 (.mp4)", "MKV (.mkv)", "MOV / QuickTime (.mov)"};
                cfg_changed |= ImGui::Combo("Container", &settings.export_container_idx, containers, 3);

                ImGui::SeparatorText("Video Encoding");
                const char* codecs[] = {"H.264", "H.265 / HEVC"};
                cfg_changed |= ImGui::Combo("Codec", &settings.export_codec_idx, codecs, 2);
                cfg_changed |= ImGui::Checkbox("Use VAAPI Hardware Encode (default)",
                                               &settings.export_prefer_vaapi);
                cfg_changed |= ImGui::SliderInt("Keyframe Interval (s)",
                                                &settings.export_keyframe_interval_sec,
                                                1, 10, "%d s");

                const char* rc_modes[] = {"CBR (Constant Bitrate)",
                                          "VBR (Target + Max Sustained)",
                                          "CQP (Constant Quality)"};
                int rc_idx = static_cast<int>(settings.export_rc_mode);
                if (ImGui::Combo("Rate Control", &rc_idx, rc_modes, 3)) {
                    settings.export_rc_mode = static_cast<splice::core::RateControlMode>(rc_idx);
                    cfg_changed = true;
                }

                if (settings.export_rc_mode == splice::core::RateControlMode::CBR) {
                    cfg_changed |= ImGui::SliderInt("Target Bitrate (kbps)",
                                                    &settings.export_target_bitrate_kbps,
                                                    1000, 60000, "%d kbps");
                } else if (settings.export_rc_mode == splice::core::RateControlMode::VBR) {
                    cfg_changed |= ImGui::SliderInt("Target Bitrate (kbps)",
                                                    &settings.export_target_bitrate_kbps,
                                                    1000, 60000, "%d kbps");
                    cfg_changed |= ImGui::SliderInt("Max / Sustained Bitrate (kbps)",
                                                    &settings.export_max_bitrate_kbps,
                                                    1000, 80000, "%d kbps");
                } else {
                    cfg_changed |= ImGui::SliderInt("CQP Level (lower = better)",
                                                    &settings.export_cqp_level,
                                                    1, 51, "QP %d");
                }

                ImGui::SeparatorText("Audio Encoding");
                cfg_changed |= ImGui::SliderInt("Audio Bitrate (kbps)",
                                                &settings.export_audio_bitrate_kbps,
                                                64, 320, "%d kbps");
                cfg_changed |= ImGui::Checkbox("Mix all unmuted audio tracks into one AAC track",
                                               &settings.mix_all_audio_tracks);

                if (cfg_changed) {
                    settings.export_dir = export_dir_buf;
                    splice::core::save_settings(settings);
                }

                // Estimated file size
                const double dur = project.duration();
                double est_video_kbps = static_cast<double>(settings.export_target_bitrate_kbps);
                if (settings.export_rc_mode == splice::core::RateControlMode::CQP) {
                    // Rough empirical estimate for CQP relative to QP 22 @ ~10 Mbps
                    est_video_kbps = 10000.0 * std::pow(2.0, (22.0 - settings.export_cqp_level) / 6.0);
                    if (settings.export_codec_idx == 1) est_video_kbps *= 0.65;
                }
                const double total_kbps = est_video_kbps + settings.export_audio_bitrate_kbps;
                const double est_mib = (total_kbps * 1000.0 / 8.0) * dur / (1024.0 * 1024.0);
                ImGui::Separator();
                if (est_mib >= 1024.0) {
                    ImGui::Text("Estimated Size: %.2f GiB  (Duration: %.1fs)", est_mib / 1024.0, dur);
                } else {
                    ImGui::Text("Estimated Size: %.1f MiB  (Duration: %.1fs)", est_mib, dur);
                }

                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                if (export_job.active) {
                    const float prog =
                        export_job.total_frames > 0
                            ? static_cast<float>(export_job.current_frame) /
                                  static_cast<float>(export_job.total_frames)
                            : 0.0f;
                    char ov[64]{};
                    std::snprintf(ov, sizeof(ov), "%d / %d (%.0f%%)",
                                  export_job.current_frame, export_job.total_frames, prog * 100.0f);
                    ImGui::ProgressBar(prog, ImVec2(320.0f, 22.0f), ov);
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel")) {
                        export_job.cancel_and_join();
                        export_status = "Export cancelled.";
                    }
                    const double elapsed_s = static_cast<double>(SDL_GetTicksNS() - export_job.start_time_ns) * 1e-9;
                    const double avg_fps = (elapsed_s > 0.05)
                                               ? (static_cast<double>(export_job.current_frame) / elapsed_s)
                                               : 0.0;
                    const double disp_fps = (export_job.current_fps > 0.0) ? export_job.current_fps : avg_fps;
                    const int rem_frames = std::max(0, export_job.total_frames - export_job.current_frame);
                    if (disp_fps > 0.1) {
                        const int eta_s = static_cast<int>(std::ceil(static_cast<double>(rem_frames) / disp_fps));
                        const int eta_h = eta_s / 3600;
                        const int eta_m = (eta_s / 60) % 60;
                        const int eta_sec = eta_s % 60;
                        if (eta_h > 0) {
                            ImGui::TextDisabled("%.1f fps  •  ETA %d:%02d:%02d  •  Elapsed %02d:%02d",
                                                disp_fps, eta_h, eta_m, eta_sec,
                                                static_cast<int>(elapsed_s) / 60,
                                                static_cast<int>(elapsed_s) % 60);
                        } else {
                            ImGui::TextDisabled("%.1f fps  •  ETA %02d:%02d  •  Elapsed %02d:%02d",
                                                disp_fps, eta_m, eta_sec,
                                                static_cast<int>(elapsed_s) / 60,
                                                static_cast<int>(elapsed_s) % 60);
                        }
                    } else {
                        ImGui::TextDisabled("Measuring export speed...");
                    }
                } else {
                    if (ImGui::Button("Export Now", ImVec2(140.0f, 0.0f))) {
                        start_export_job();
                    }
                }

                if (!export_status.empty()) {
                    ImGui::Separator();
                    ImGui::TextWrapped("%s", export_status.c_str());
                }
            }
            ImGui::End();
        }

        if (show_properties) {
            const auto pres = splice::ui::draw_properties_panel(
                project, cmd_stack, tl_state, tc, rotation_deg, cp, &icons, &show_properties,
                &font_registry);
            if (pres.params_changed) {
                dirty = true;
            }
            if (pres.open_graph_requested) {
                show_graph_editor = true;
            }
        }

        if (show_effects) {
            if (splice::ui::draw_effects_panel(project, cmd_stack, tl_state, &show_effects)) {
                dirty = true;
            }
        }

        if (show_audio_panel) {
            splice::ui::draw_audio_panel(project, cmd_stack, tl_state, master_volume, &show_audio_panel);
        }

        if (show_graph_editor) {
            splice::ui::draw_graph_editor_panel(project, cmd_stack, tl_state);
        }

        if (show_shortcuts) {
            keybinds.draw_panel(&show_shortcuts);
        }

        if (show_sysinfo) {
            splice::ui::draw_sysinfo_panel(vk, project, export_dir_buf, &show_sysinfo,
                                           frame_cache.used_bytes,
                                           compute_cache_budget_bytes(),
                                           frame_cache.lru.size());
        }
        } // end editor (not start screen)

        if (!in_start_screen && !current_project_path.empty() &&
            !export_job.active && !proj_load_job.active) {
            if (last_autosave_time <= 0.0) {
                last_autosave_time = ImGui::GetTime();
            } else if ((ImGui::GetTime() - last_autosave_time) >= kAutosaveIntervalSec) {
                do_save_project(current_project_path, true);
            }
        }

        // Poll background project load / create progress bar (runs on BOTH Start Screen & Editor!)
        if (proj_load_job.active) {
            if (proj_load_job.is_create) {
                const double elapsed = ImGui::GetTime() - proj_load_job.create_start_sec;
                const float p = std::clamp(static_cast<float>(elapsed / 0.25), 0.25f, 1.0f);
                proj_load_job.progress.store(p);
                if (elapsed >= 0.25) {
                    proj_load_job.active = false;
                }
            } else if (proj_load_job.done.load(std::memory_order_acquire)) {
                proj_load_job.join_if_needed();
                proj_load_job.active = false;
                if (proj_load_job.ok.load()) {
                    reset_media_runtime_state();
                    project = std::move(proj_load_job.loaded_project);
                    project.ensure_main_timeline();
                    tl_state.open_tab_ids = {project.main_timeline_id};
                    tl_state.active_tab_id = project.main_timeline_id;
                    tl_state.playhead = std::max(0.0, project.saved_playhead);
                    tl_state.pixels_per_second = std::max(0.05f, project.saved_zoom_pps);
                    tl_state.scroll_x = std::max(0.0f, project.saved_scroll_x);
                    tl_state.video_scroll_y = std::max(0.0f, project.saved_video_scroll_y);
                    tl_state.audio_scroll_y = std::max(0.0f, project.saved_audio_scroll_y);
                    tl_state.video_pane_frac = std::clamp(project.saved_video_pane_frac, 0.1f, 0.9f);
                    // Do NOT set playhead_scrubbed=true here — dirty=true + last_layer_sig=0 triggers
                    // one clean open+seek on Frame 1 without causing a spurious scrub_released double-seek on Frame 2.
                    tl_state.playhead_scrubbed = false;
                    current_project_path = proj_load_job.path;
                    last_autosave_time = ImGui::GetTime();
                    in_start_screen = false;
                    dirty = true;
                    splice::core::add_recent_project(project.name, proj_load_job.path);
                    recent_projects = splice::core::load_recent_projects();
                    status_toast = "Opened " + proj_load_job.path;
                } else {
                    std::lock_guard<std::mutex> lk(proj_load_job.mtx);
                    status_toast = proj_load_job.error_text;
                }
            }
        }

        if (proj_load_job.active) {
            const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
            ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(400.0f, 0.0f), ImGuiCond_Always);
            if (ImGui::Begin("##proj_load_overlay", nullptr,
                             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
                ImGui::Text("%s", proj_load_job.is_create ? "Creating Project" : "Loading Project");
                std::string st_copy;
                {
                    std::lock_guard<std::mutex> lk(proj_load_job.mtx);
                    st_copy = proj_load_job.status_text;
                }
                ImGui::TextDisabled("%s", st_copy.c_str());
                const float p = std::clamp(proj_load_job.progress.load(), 0.0f, 1.0f);
                char pct_buf[32]{};
                std::snprintf(pct_buf, sizeof(pct_buf), "%.0f%%", p * 100.0f);
                ImGui::ProgressBar(p, ImVec2(-1.0f, 20.0f), pct_buf);
            }
            ImGui::End();
        }

        // Poll background media importer & show non-blocking progress bar overlay
        if (media_import_job.active && media_import_job.done.load(std::memory_order_acquire)) {
            media_import_job.join_if_needed();
            media_import_job.active = false;
            if (media_import_job.ok.load()) {
                finalize_media_import(std::move(media_import_job.item),
                                      media_import_job.audio_streams,
                                      media_import_job.place_on_timeline,
                                      media_import_job.target_folder_id);
            } else {
                std::lock_guard<std::mutex> lk(media_import_job.mtx);
                status_toast = media_import_job.error_text;
            }
            start_next_media_import();
        }

        if (media_import_job.active) {
            const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
            const float y_off = proj_load_job.active ? 96.0f : 0.0f;
            ImGui::SetNextWindowPos(ImVec2(center.x, center.y + y_off), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(420.0f, 0.0f), ImGuiCond_Always);
            if (ImGui::Begin("##media_import_overlay", nullptr,
                             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
                if (media_import_job.queue.empty()) {
                    ImGui::Text("Importing Media");
                } else {
                    ImGui::Text("Importing Media (%zu more queued)", media_import_job.queue.size());
                }
                std::string st_copy;
                {
                    std::lock_guard<std::mutex> lk(media_import_job.mtx);
                    st_copy = media_import_job.status_text;
                }
                ImGui::TextDisabled("%s", st_copy.c_str());
                const float p = std::clamp(media_import_job.progress.load(), 0.0f, 1.0f);
                char pct_buf[32]{};
                std::snprintf(pct_buf, sizeof(pct_buf), "%.0f%%", p * 100.0f);
                ImGui::ProgressBar(p, ImVec2(-1.0f, 20.0f), pct_buf);
            }
            ImGui::End();
        }

        bool pre_pass_ran = false;
        const bool rendered = vk.render_frame(
            0.055f, 0.067f, 0.086f, 1.0f,
            [&](VkCommandBuffer cmd) {
                imgui.end_frame_and_render(cmd);
            },
            need_pipelined_preview
                ? std::function<void(VkCommandBuffer)>([&](VkCommandBuffer cmd) {
                      const splice::gfx::GpuFrame& active_preview_src =
                          (cached_preview_override && cached_preview_override->is_valid())
                              ? *cached_preview_override
                              : src_frame;
                      splice::gfx::TransformColorParams preview_tc = tc;
                      const uint32_t dw = composited_ring[preview_slot].width();
                      const uint32_t dh = composited_ring[preview_slot].height();
                      if (active_preview_src.width() > 0 && active_preview_src.height() > 0 && dw > 0 && dh > 0) {
                          const float src_a = static_cast<float>(active_preview_src.width()) /
                                              static_cast<float>(active_preview_src.height());
                          const float dst_a = static_cast<float>(dw) / static_cast<float>(dh);
                          if (src_a > dst_a) {
                              preview_tc.src_fit_x = 1.0f;
                              preview_tc.src_fit_y = dst_a / src_a;
                          } else {
                              preview_tc.src_fit_x = src_a / dst_a;
                              preview_tc.src_fit_y = 1.0f;
                          }
                      }
                      compute.record_preview_pass(cmd, preview_slot,
                                                  active_preview_src,
                                                  transformed_ring[preview_slot],
                                                  base,
                                                  composited_ring[preview_slot],
                                                  preview_tc, cp);
                  })
                : std::function<void(VkCommandBuffer)>{},
            &pre_pass_ran);
        if (need_pipelined_preview && pre_pass_ran) {
            last_preview_slot = preview_slot;
            dirty = false;
        }
        if (!rendered) {
            std::println(stderr, "Render failed: {}", vk.last_error());
            break;
        }

        ++rendered_frames;
        if (max_frames > 0 && rendered_frames >= max_frames) {
            running = false;
        }
    }

    // Persist window geometry, maximized, fullscreen status, and open panels for next launch
    {
        settings.show_media_bin = show_media_bin;
        settings.show_effects = show_effects;
        settings.show_audio_panel = show_audio_panel;
        settings.show_properties = show_properties;
        settings.show_graph_editor = show_graph_editor;
        settings.show_shortcuts = show_shortcuts;
        settings.show_settings = show_settings;
        settings.show_sysinfo = show_sysinfo;
        const SDL_WindowFlags wf = SDL_GetWindowFlags(vk.window());
        settings.win_fullscreen = (wf & SDL_WINDOW_FULLSCREEN) != 0;
        settings.win_maximized = (wf & SDL_WINDOW_MAXIMIZED) != 0;
        if (!settings.win_fullscreen && !settings.win_maximized) {
            int wx = 0, wy = 0, ww = 0, wh = 0;
            if (SDL_GetWindowPosition(vk.window(), &wx, &wy)) {
                settings.win_x = wx;
                settings.win_y = wy;
            }
            if (SDL_GetWindowSize(vk.window(), &ww, &wh) && ww >= 640 && wh >= 400) {
                settings.win_w = ww;
                settings.win_h = wh;
            }
        }
        splice::core::save_settings(settings);
    }

    vk.wait_idle();
    media_import_job.join_if_needed();
    proj_load_job.join_if_needed();
    export_job.cancel_and_join();
    async_decoder.close();
    async_partner_decoder.close();
    layer_decoders.clear();
    layer_gpu_cache.clear();
    gen_gpu_cache.clear();
    cached_preview_override = nullptr;
    frame_cache.clear();
    thumbs.shutdown();
    icons.shutdown();
    for (int s = 0; s < 2; ++s) {
        if (preview_tex_ring[s] != ImTextureID_Invalid) {
            imgui.unregister_texture(preview_tex_ring[s]);
        }
    }
    if (preview_tex != ImTextureID_Invalid) {
        imgui.unregister_texture(preview_tex);
    }
    av_frame_free(&scratch_av);
    av_frame_free(&sw_transfer_av);
    std::println("[splice] Rendered {} frame(s) cleanly.", rendered_frames);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    av_log_set_level(AV_LOG_ERROR);
    std::println("Splice v0.1.0");

    std::string media_path;
    int max_frames = -1;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--stage12" && i + 3 < argc) {
            const std::string in_path = argv[++i];
            const std::string hw_out = argv[++i];
            const std::string sw_out = argv[++i];
            const int frames = (i + 1 < argc) ? std::atoi(argv[++i]) : 30;
            const auto codec = (i + 1 < argc && std::string(argv[i + 1]) == "hevc")
                                   ? splice::media::ExportVideoCodec::HEVC
                                   : splice::media::ExportVideoCodec::H264;
            return splice::app::run_stage12_verify(in_path, hw_out, sw_out, frames, codec);
        } else if (arg == "--frames" && i + 1 < argc) {
            max_frames = std::atoi(argv[++i]);
        } else if (arg == "--probe") {
            splice::media::VaapiDevice vaapi;
            vaapi.initialize();
            splice::media::VaapiDevice::print_probe_report(vaapi);
            return 0;
        } else if (arg == "--meminfo") {
            splice::gfx::VulkanContext vk;
            if (!vk.initialize("Splice — meminfo", 640, 360)) return 1;
            vk.dump_memory_and_interop_info();
            return 0;
        } else if (arg.rfind("--", 0) != 0) {
            media_path = arg;
        }
    }

    return run_splice_app(media_path, max_frames);
}
