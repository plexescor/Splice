### ⚠️ This shit is fully vibe coded 🥀

<p align="center">
  <img src="assets/icons/splice_logo.svg" alt="Splice logo" width="96" height="96" />
</p>

<h1 align="center">Splice</h1>

A native, Linux-first non-linear video editor written in **C++23** and engineered for **integrated GPUs** (unified memory architecture). Uses **Vulkan compute shaders**, **zero-copy VAAPI → DRM-PRIME → Vulkan DMA-BUF import**, **VMA** memory budget management, **SDL3** (Wayland-first), **FFmpeg**, and **Dear ImGui** (docking branch) — with zero Qt or GTK dependencies.

---

## Why Splice Exists

1. **DaVinci Resolve (Free) on Linux falls short** — poor performance on iGPUs and frustratingly limited codec support (e.g., H.264/H.265/AAC hardware workflows).
2. **Not a fan of Qt / Kdenlive** — I didn't want to use a Qt-based editor, and Kdenlive felt awkward to work with.
3. **Didn't bother wrestling with other alternatives** — rather than compromising around tools that weren't built for this setup, I vibecoded the shit out of the one I wanted to use.
4. **Built specifically for iGPUs & a clean workflow** — designed from the ground up for integrated GPUs (even single-channel unified memory), with a customizable, uncramped UI layout where optional panels stay hidden until you ask for them.

---

## Key Features

- **Zero-copy iGPU video pipeline** — VAAPI hardware decode (`H.264`, `H.265/HEVC`, `AV1` when supported) imported directly into Vulkan compute with live memory-budget tracking, LRU eviction, and per-codec software fallback.
- **Effects, keyframes & fades** — GPU-accelerated transform, color, and blend compositing, a Bezier **Graph Editor**, and video/audio Fade In & Fade Out.
- **Non-destructive timeline** — Split Video (`V1, V2, …` upward) and Audio (`A1, A2, …` downward) panes with a resizable divider, synced ripple editing, drag-and-drop from the Media Bin, and atomic Undo/Redo.
- **Multi-track audio** — Auto-splits multi-stream recordings (e.g., OBS) onto separate tracks with live PipeWire mixing, per-track volume, and draggable waveform gain lines.
- **Hardware-accelerated export** — Non-blocking VAAPI `H.264`/`H.265` encoding by default (with `libx264`/`libx265` fallback), `CBR`/`VBR`/`CQP`, configurable keyframe interval, `MP4`/`MKV`/`MOV` containers, and mixed stereo AAC audio.
- **Lightweight, customizable UI** — Zero Qt/GTK dependencies, embedded SVG icons & logo, dockable layout, global UI scale, and rebindable keyboard shortcuts.

---

## Requirements

- Linux (Wayland recommended) with a Vulkan-capable driver & `/dev/dri/renderD128` (for VAAPI)
- C++23 compiler (GCC 14+ / Clang 17+)
- CMake 3.24+
- `glslc` (shaderc) for compiling GLSL compute shaders to SPIR-V
- FFmpeg development headers (`libavcodec`, `libavformat`, `libavutil`, `libswscale`, `libswresample`)
- Dependencies fetched automatically via CMake `FetchContent`:
  - `SDL3` (`release-3.2.10`, static, `SDL_WAYLAND_LIBDECOR=OFF`)
  - `VulkanMemoryAllocator` (`v3.2.1`)
  - `Dear ImGui` (`docking` branch)
  - `Vulkan-Headers` (`v1.4.309`, fetched automatically if system headers are absent)

---

## Build & Run

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure
./build/splice
```

For offline rebuilds after the first configure:

```bash
cmake -B build -DFETCHCONTENT_UPDATES_DISCONNECTED=ON
cmake --build build -j$(nproc)
```

Optional CLI smoke test (renders N frames and exits):

```bash
./build/splice --frames 5
```

---

## Default Keyboard Shortcuts

All shortcuts can be viewed and rebound live in the **Shortcuts** panel (saved to `splice_keybindings.cfg`).

| Shortcut | Action |
|---|---|
| `Space` | Play / Pause |
| `J` | Shuttle slower (`0.75x`, `0.5x`, `0.25x`, `0.1x`) |
| `K` | Pause & reset playback speed to `1x` |
| `L` | Shuttle faster (`1x`, `2x`, `4x`, `8x`, `16x`) |
| `S` | Split clip at playhead |
| `Q` | Ripple delete left (to previous split / start) |
| `E` | Ripple delete right (to next split / end) |
| `Backspace` | Delete selected clip (or all under playhead) |
| `Delete` | Ripple delete selected clip (or all under playhead) |
| `I` | Toggle Insert / Overwrite mode |
| `R` | Toggle Ripple scope (All Synced / Current Track) |
| `Alt+L` | Attach / Detach A/V link |
| `N` | Toggle timeline snapping |
| `A` | Toggle audio skimming during scrub |
| `M` | Drop marker at playhead |
| `D` | Enable / Disable selected clip(s) |
| `` ` `` | Jump playhead to last split / delete / Q / E |
| `Ctrl+Z` | Undo |
| `Ctrl+Shift+Z` / `Ctrl+Y` | Redo |
| `Left` / `Right` | Step playhead ±1 frame (`Shift` for ±10 frames in timeline, ±5 s in Preview Fullscreen) |
| `Home` / `End` | Jump to start / end |
| `=` / `-` | Zoom timeline in / out |
| `Ctrl+F` | Toggle Preview Fullscreen (`Esc` to exit) |
| `F11` | Toggle Window Fullscreen |
| `Ctrl+O` | Import Media |
| `Ctrl+Shift+O` | Open Project |
| `Ctrl+S` | Save Project |
| `Esc` | Exit Preview Fullscreen / Deselect clips |
| `Ctrl+Q` | Exit Splice |

---

## Configuration Files

Created in the working directory at runtime:

| File | Purpose |
|---|---|
| `splice_settings.cfg` | Export defaults (codec, rate control, bitrate/CQP, keyframe interval, container, audio mix) and remembered project/export directories |
| `splice_keybindings.cfg` | Custom keyboard shortcut bindings |
| `splice_recent.cfg` | Recent `.splice` projects shown on the Start screen |
| `splice_layout.ini` | Saved Dear ImGui docking layout |

---

## Project Layout

```text
Splice/
├── assets/
│   ├── icons/          # Editable SVG UI icons
│   └── logos/          # SVG logo candidates (candidate_3_playhead_knot.svg selected)
├── shaders/
│   ├── transform_color.comp
│   └── composite.comp
├── src/
│   ├── core/           # Pure C++23 timeline, keyframes, undo commands, project IO, settings
│   ├── gfx/            # Vulkan context, VMA, DMA-BUF frame import, compute pipelines, thumbnails
│   ├── media/          # VAAPI hwaccel, decoder, encoder, multi-track SDL3 audio mixer
│   ├── ui/             # Theme, ImGui layer, Timeline, Properties, Graph, Precision widgets, SVG, Keybinds, Sysinfo
│   └── main.cpp        # App loop, Start screen, Preview/Fullscreen, Media Bin, Export job
├── tests/
│   └── timeline_tests.cpp
└── CMakeLists.txt
```
