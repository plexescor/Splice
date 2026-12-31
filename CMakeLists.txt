cmake_minimum_required(VERSION 3.25)

project(Splice
    VERSION 0.1.0
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(FetchContent)
find_package(PkgConfig REQUIRED)

# ---------------------------------------------------------------------------
# System dependencies: FFmpeg dev headers & Vulkan driver/loader
# ---------------------------------------------------------------------------
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavcodec
    libavformat
    libavutil
    libswscale
    libswresample
)

# Check for system Vulkan headers; fetch KhronosGroup/Vulkan-Headers if missing
# (some distros ship libvulkan.so + vulkan.pc without /usr/include/vulkan/vulkan.h).
find_package(Vulkan QUIET)
if(Vulkan_FOUND)
    message(STATUS "Splice: Using system Vulkan (${Vulkan_VERSION})")
    add_library(splice_vulkan INTERFACE)
    target_link_libraries(splice_vulkan INTERFACE Vulkan::Vulkan)
else()
    message(STATUS "Splice: System Vulkan headers not found; fetching Vulkan-Headers via FetchContent")
    pkg_check_modules(VULKAN_LOADER REQUIRED IMPORTED_TARGET vulkan)

    FetchContent_Declare(
        VulkanHeaders
        GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
        GIT_TAG        v1.4.309
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(VulkanHeaders)

    add_library(splice_vulkan INTERFACE)
    target_link_libraries(splice_vulkan INTERFACE
        Vulkan::Headers
        PkgConfig::VULKAN_LOADER
    )
endif()

# ---------------------------------------------------------------------------
# FetchContent: SDL3 (Wayland-first Linux windowing & input)
# ---------------------------------------------------------------------------
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_WAYLAND_LIBDECOR OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG        release-3.2.10
    GIT_SHALLOW    TRUE
)

# ---------------------------------------------------------------------------
# FetchContent: Vulkan Memory Allocator (VMA)
# ---------------------------------------------------------------------------
FetchContent_Declare(
    VulkanMemoryAllocator
    GIT_REPOSITORY https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git
    GIT_TAG        v3.2.1
    GIT_SHALLOW    TRUE
)

# ---------------------------------------------------------------------------
# FetchContent: Dear ImGui (docking branch)
# ---------------------------------------------------------------------------
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        docking
    GIT_SHALLOW    TRUE
)

FetchContent_MakeAvailable(SDL3 VulkanMemoryAllocator imgui)

# Build Dear ImGui as a static library with SDL3 + Vulkan backends
add_library(imgui_splice STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_demo.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp
)
target_include_directories(imgui_splice PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)
target_link_libraries(imgui_splice PUBLIC
    SDL3::SDL3
    splice_vulkan
)

# ---------------------------------------------------------------------------
# Compute shaders (GLSL -> SPIR-V via glslc)
# ---------------------------------------------------------------------------
find_program(GLSLC_EXECUTABLE glslc REQUIRED)
set(SPLICE_SHADER_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/shaders)
file(MAKE_DIRECTORY ${SPLICE_SHADER_OUT_DIR})

set(SPLICE_SHADER_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/transform_color.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/composite.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rgba_to_nv12.comp
)

set(SPLICE_SHADER_SPVS)
foreach(SHADER_SRC ${SPLICE_SHADER_SOURCES})
    get_filename_component(SHADER_NAME ${SHADER_SRC} NAME)
    set(SHADER_SPV ${SPLICE_SHADER_OUT_DIR}/${SHADER_NAME}.spv)
    add_custom_command(
        OUTPUT ${SHADER_SPV}
        COMMAND ${GLSLC_EXECUTABLE} ${SHADER_SRC} -o ${SHADER_SPV}
        DEPENDS ${SHADER_SRC}
        COMMENT "Compiling shader ${SHADER_NAME} -> ${SHADER_NAME}.spv"
        VERBATIM
    )
    list(APPEND SPLICE_SHADER_SPVS ${SHADER_SPV})
endforeach()
add_custom_target(splice_shaders ALL DEPENDS ${SPLICE_SHADER_SPVS})

# ---------------------------------------------------------------------------
# Pure C++23 core library (timeline model + keyframes + command/undo)
# Zero rendering, UI, or FFmpeg dependencies.
# ---------------------------------------------------------------------------
add_library(splice_core STATIC
    src/core/timeline.cpp
    src/core/commands.cpp
    src/core/project_io.cpp
    src/core/settings.cpp
)
target_include_directories(splice_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_options(splice_core PRIVATE
    -Wall -Wextra -Wpedantic
)

# ---------------------------------------------------------------------------
# Splice executable
# ---------------------------------------------------------------------------
add_executable(splice
    src/main.cpp
    src/app/cli_verify.cpp
    src/media/hwaccel.cpp
    src/media/decoder.cpp
    src/media/async_decoder.cpp
    src/media/encoder.cpp
    src/media/audio_player.cpp
    src/gfx/vma_impl.cpp
    src/gfx/vulkan_context.cpp
    src/gfx/gpu_frame.cpp
    src/gfx/gpu_frame_cache.cpp
    src/gfx/compute_pipeline.cpp
    src/gfx/thumbnail_cache.cpp
    src/gfx/font_registry.cpp
    src/ui/theme.cpp
    src/ui/imgui_layer.cpp
    src/ui/svg_icons.cpp
    src/ui/precision_widgets.cpp
    src/ui/timeline_actions.cpp
    src/ui/timeline_panel.cpp
    src/ui/properties_panel.cpp
    src/ui/effects_panel.cpp
    src/ui/audio_panel.cpp
    src/ui/graph_editor.cpp
    src/ui/keybindings.cpp
    src/ui/sysinfo_panel.cpp
)
add_dependencies(splice splice_shaders)

target_compile_definitions(splice PRIVATE
    SPLICE_SHADER_DIR="${SPLICE_SHADER_OUT_DIR}"
    SPLICE_ICON_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets/icons"
    SPLICE_FONT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts"
)

# Embed all SVGs directly into the binary as a generated header
set(SPLICE_EMBEDDED_SVG_HPP "${CMAKE_BINARY_DIR}/generated/embedded_svgs.hpp")
execute_process(
    COMMAND ${CMAKE_COMMAND}
            -DICON_DIR=${CMAKE_CURRENT_SOURCE_DIR}/assets/icons
            -DOUTPUT_HPP=${SPLICE_EMBEDDED_SVG_HPP}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_svgs.cmake
)
add_custom_target(splice_embed_svgs
    COMMAND ${CMAKE_COMMAND}
            -DICON_DIR=${CMAKE_CURRENT_SOURCE_DIR}/assets/icons
            -DOUTPUT_HPP=${SPLICE_EMBEDDED_SVG_HPP}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_svgs.cmake
    BYPRODUCTS "${SPLICE_EMBEDDED_SVG_HPP}"
    COMMENT "Embedding SVG icons & logo into binary"
)
add_dependencies(splice splice_embed_svgs)

target_include_directories(splice PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_BINARY_DIR}/generated
)

target_compile_options(splice PRIVATE
    -Wall -Wextra -Wpedantic
)
set_source_files_properties(src/gfx/vma_impl.cpp PROPERTIES
    COMPILE_OPTIONS "-w"
)

target_link_libraries(splice PRIVATE
    splice_core
    SDL3::SDL3
    GPUOpen::VulkanMemoryAllocator
    imgui_splice
    splice_vulkan
    PkgConfig::FFMPEG
)

# ---------------------------------------------------------------------------
# Unit tests (pure C++23)
# ---------------------------------------------------------------------------
enable_testing()
add_executable(splice_tests tests/timeline_tests.cpp)
target_compile_options(splice_tests PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(splice_tests PRIVATE splice_core)
add_test(NAME timeline_tests COMMAND splice_tests)
