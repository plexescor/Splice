---
name: splice-feature-checklist
description: Mandatory engineering checklist for adding or modifying any feature, clip property, UI control, effect, or timeline action in Splice. Always read before editing source files in this repository.
---

# Splice Feature & Modification Checklist

Before implementing or modifying any feature in **Splice**, verify every applicable item below. Do not ship half-wired features (e.g. UI without persistence, property without undo, preview without export, or plain float where keyframes belong).

---

## 1. Undo / Redo (`CommandStack`)
- **Every** user-initiated mutation of project state (clips, tracks, properties, checkboxes, preset buttons, FX, fades, crop, speed, enable/disable, links, drags, edge trims, markers, track add/remove/reorder, reset buttons) **MUST** go through `CommandStack` (`ProjectSnapshotCommand` or a dedicated `Command` subclass).
- For continuous drags (sliders, fade handles, edge trims, clip moves): capture `before = project.tracks` on drag start and execute **one** `ProjectSnapshotCommand` on release — do not flood the undo stack per frame.
- Verify `Ctrl+Z` and `Ctrl+Shift+Z` / `Ctrl+Y` restore both data **and** visual state (e.g. clip slide animations, selection validity, preview refresh).

## 2. Keyframe Support (for any applicable numeric property)
- If a new clip property can meaningfully animate over time (transform, color, opacity, blur, vignette, crop, speed, audio volume, font size, etc.):
  1. Add a `KeyframeTrack<float>` to `ClipEffects` in `src/core/timeline.hpp`.
  2. Add the evaluated field to `EvaluatedClipEffects` and evaluate it in `ClipEffects::evaluate()` in `src/core/timeline.cpp`.
  3. Register its string name in **both** `const` and non-`const` overloads of `ClipEffects::param_by_name()`.
  4. Use `keyable_slider(...)` in `src/ui/properties_panel.cpp` (gives `<`, diamond toggle, `>`, `Shift` 0.1x precision, and double-click unrestricted input automatically).
  5. When removing a keyframe in UI, pass the **exact** `existing_kf->time` from `find_keyframe(local_time, 0.02)` so removal never misses due to `RemoveKeyframeCommand`'s tighter `1e-6` epsilon.
  6. Keep any legacy fallback field on `Clip` synced when non-keyframed so Timeline badges/presets stay accurate.
- Ensure playhead/clip snapping works with keyframes when Snap (`N`) is ON.

## 3. Project & Settings Persistence
- **Project state (`.splice` files in `src/core/project_io.cpp`):**
  - Save **every** new `Project`, `MediaItem`, `Track`, `Clip`, and `TimelineMarker` field (`META|`, `VIEW|`, `MARKER|`, `MEDIA|`, `TRACK|`, `CLIP|`, `CLIPEXT|`).
  - Persist `KFTRACK|` whenever a track has keyframes **OR** its `default_value()` differs from neutral (`0.0f` / `1.0f` / etc.) — never skip non-keyframed edits.
  - Always write `CLIPEXT|` for every clip so extended properties are never accidentally omitted.
  - Keep loading **backward-compatible** (guard new fields with `if (f.size() >= N)`).
  - **Do NOT silently clamp** unrestricted user-entered values (e.g. custom speed `-100x..500x+`) on load.
- **App / UI state (`splice_settings.cfg` in `src/core/settings.{hpp,cpp}`):**
  - Persist new preferences, toggles, window geometry, UI scale, optional panel visibility, and cache/export budgets in both `load_settings()` and `save_settings()`.

## 4. Preview, Multi-Layer, Audio & Export Parity
Whenever you add or change a clip property, effect, fade, transition, crop, speed/reverse, disable flag, solo flag, or generator:
- Update **all** execution paths together:
  1. Single-layer preview fast path in `src/main.cpp`
  2. Multi-layer `compose_video_stack()` + `ComputePipeline::run_layer_stack()` in `src/main.cpp` / `src/gfx/compute_pipeline.cpp`
  3. Live audio mixer (`AudioPlayer` in `src/media/audio_player.{hpp,cpp}`)
  4. Video export (including retiming/reverse/hold-frame logic and `rgba_to_nv12.comp`)
  5. Audio export (`ExportAudioSegment` / `MediaEncoder::encode_timeline_audio()` in `src/media/encoder.{hpp,cpp}`)
- Never leave a property working only in Preview or only on Export.
- Verify disabled clips (`!clip.enabled`) are skipped in **all** video and audio paths (live + export).
- Check `paused` preview refresh: changes made while paused must update the preview immediately (`dirty = true`).

## 5. Linked Clips, Multi-Selection & Inspector Isolation
- Always use the transitive `collect_linked_group()` helper (supports 1-to-many links like `V1 + A1 + A2 + A3` and multi-hop chains) when highlighting, moving, copying (`Alt+Drag` / `Ctrl+C`/`Ctrl+V`), deleting, disabling (`D`), splitting (`S`), or rescaling speed.
- When moving/copying linked clips to a new track, snapshot source clips **before** calling `project.add_track()` (which can reallocate `project.tracks`), and remap each linked track to its own distinct non-overlapping track.
- **Never** drive `properties_panel.cpp` sliders from shared preview renderer globals (`tc`, `rotation_deg`, `cp`). Always evaluate values directly from the **selected clip's own** `clip.effects.evaluate(local_time)` so edits never revert or leak across clips at split points or cuts.
- **Key per-layer decoders and GPU caches by `TrackId` (not `media->path`)** so two stacked clips from the same source file never collide, overwrite each other's `GpuFrame`, or ping-pong seek.

## 6. UI, Widgets, Precision & Tooltips
- Use `precision_slider_float()` for editable float sliders (`Shift` = `0.1x` precision drag, double-click / `Ctrl+Click` = unrestricted numeric entry).
- Support `Shift` `0.1x` precision (and bypass snapping) on timeline edge-trim drags too.
- Add clear hover tooltips to every new button, checkbox, slider, bar, and menu item using `hover_tooltip(...)` from `src/ui/precision_widgets.hpp` (automatically respects `settings.show_tooltips`).
- If a new action has a keyboard shortcut, register it in `src/ui/keybindings.cpp` (check for conflicts first!) and show the shortcut in the button label/tooltip.
- Keep Video FX as **Adjustment Layer** clips stacked on Video tracks above the video (like Titles/Generators), with a visible `FX` badge on the timeline.

## 7. Performance, GPU & Stack Constraints
- **Mandatory stack:** C++23, CMake + FetchContent (`SDL3`, `VMA`, `Dear ImGui` docking), Vulkan compute shaders (`glslc` -> SPIR-V), FFmpeg with VAAPI hwaccel default + software fallback. **Never add Qt or GTK.**
- Keep video effects, color, crop, blur, vignette, and blending in **Vulkan compute shaders** on unified memory.
- Batch multi-layer GPU dispatches into a single command buffer submission (`ComputePipeline::run_layer_stack()`).
- Cache static generated textures (Text / Lower Third / Solid Color) in `gen_gpu_cache` — never re-rasterize on CPU every frame.
- Store the lazy LRU frame cache as **`splice::gfx::GpuFrame`** objects in Vulkan/VMA memory (not CPU `std::vector` heap buffers), dynamically capped by the detected system GPU budget (`vk.query_memory_budget()`).
- Keep the active `AsyncVideoDecoder` ring small (`kRingCapacity = 4`) so VAAPI's fixed hardware surface pool is never starved.
- Remember `RADV` + `VCN` DMA-BUF implicit sync can cause playback jitter — do not re-enable un-synced DMA-BUF import without explicit sync-file semaphores.
- Export runs through a background worker thread (`export_job.worker`) with a configurable NV12 queue; always call `export_job.cancel_and_join()` **before** `encoder.open(cfg)` (never after!).

## 8. Color & Media Gotchas
- Verify BT.709 **8-bit** limited-range coefficients in `shaders/rgba_to_nv12.comp` (`16 + 46.5594·R + 156.6288·G + 15.8118·B` for Y; `±112` scale for U/V) and keep `AVCOL_RANGE_MPEG` + `BT.709` metadata on the encoder context.
- For still images (`is_still_image_path()`), default duration to `5.0 s`, skip audio probing, sample thumbnails at `0.0 s`, and clamp `src_t = 0.0`.
- For empty/gap preview frames and fades, clear to pure black `(0, 0, 0, 255)` (not theme blue).
- Remember to test offline builds cleanly; never hardcode test clip paths in `src/`.

## 9. Verification Before Finishing
- Run:
  ```bash
  cmake --build build -j16 && ctest --test-dir build --output-on-failure
  ```
- Confirm zero new compiler errors and `100%` passing tests before reporting completion.
- When the user asks **"tell me first"** / **"why"** / **"don't fix yet"**, diagnose and explain **without** modifying files until they approve.
