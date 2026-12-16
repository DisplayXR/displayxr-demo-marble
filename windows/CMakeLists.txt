# SPDX-License-Identifier: Apache-2.0
#
# DXR Marble for Windows (dxr_marble.exe): a handle-class Vulkan OpenXR app with its
# own HWND (XR_DXR_win32_window_binding). The renderer, IBL, textures, meshes and
# the audio synth are the Android app's sources, compiled in place from
# android/src/main/cpp; windows/compat supplies <android/log.h> and the AAudio
# subset audio.cpp uses (over WASAPI). The game core is core/ (marble_core).
#
#   scripts\build_windows.bat            (configure + build, Release)
#
# Pins: the Khronos OpenXR loader is built from OpenXR-SDK at the tag matching
# XR_CURRENT_API_VERSION in the vendored openxr_includes/openxr/openxr.h (the
# same rule as android/build.gradle). Vulkan comes from the Vulkan SDK
# (VULKAN_SDK, found by FindVulkan). No SDK path is hard-coded.

cmake_minimum_required(VERSION 3.24)
project(marble_windows C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Static C++ runtime for everything below (the loader too): the installed app then needs no
# Visual C++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Version resource: VERSION=X.Y.Z in the environment (CI and the signing build set it). A
# versioned build is a release build: it does not look for assets in the source tree.
set(MARBLE_VERSION "$ENV{VERSION}")
if(MARBLE_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    set(MARBLE_RELEASE ON)
else()
    set(MARBLE_VERSION "0.0.0")
    set(MARBLE_RELEASE OFF)
endif()
string(REPLACE "." "," MARBLE_VERSION_COMMAS "${MARBLE_VERSION},0")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/marble_version.h"
    "#define MARBLE_VERSION_COMMAS ${MARBLE_VERSION_COMMAS}\n#define MARBLE_VERSION_STRING \"${MARBLE_VERSION}\"\n")
message(STATUS "marble: version ${MARBLE_VERSION}, release ${MARBLE_RELEASE}")

get_filename_component(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(SHARED_SRC "${REPO_ROOT}/android/src/main/cpp")

# ── OpenXR loader, pinned to the vendored headers ─────────────────────────
file(STRINGS "${REPO_ROOT}/openxr_includes/openxr/openxr.h" _xr_ver_line
     REGEX "#define XR_CURRENT_API_VERSION XR_MAKE_VERSION")
string(REGEX MATCH "\\(([0-9]+), ([0-9]+), ([0-9]+)\\)" _m "${_xr_ver_line}")
set(MARBLE_HEADER_API_VERSION "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
message(STATUS "marble: OpenXR headers ${MARBLE_HEADER_API_VERSION} -> OpenXR-SDK release-${MARBLE_HEADER_API_VERSION}")

include(FetchContent)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD) # FetchContent_Populate for source-only deps, as the Android build
endif()
# A DLL, as every DisplayXR app ships it. The loader defaults to a static library on Windows, which
# always uses the dynamic C++ runtime; as a DLL it uses the static one.
set(DYNAMIC_LOADER ON CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
set(BUILD_CONFORMANCE_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(OpenXR
    GIT_REPOSITORY https://github.com/KhronosGroup/OpenXR-SDK.git
    GIT_TAG        release-${MARBLE_HEADER_API_VERSION}
    GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(OpenXR)

find_package(Vulkan REQUIRED)

# ── Game core ─────────────────────────────────────────────────────────────
add_subdirectory(${REPO_ROOT}/core ${CMAKE_CURRENT_BINARY_DIR}/marble_core)

# ── Third-party (header-only, pinned; the same tags as the Android build) ──
FetchContent_Declare(displayxr_common
    GIT_REPOSITORY https://github.com/DisplayXR/displayxr-common.git
    GIT_TAG        v2.42.0
    GIT_SHALLOW    TRUE)
FetchContent_Declare(earcut
    GIT_REPOSITORY https://github.com/mapbox/earcut.hpp.git
    GIT_TAG        v2.2.4
    GIT_SHALLOW    TRUE)
FetchContent_Declare(cgltf
    GIT_REPOSITORY https://github.com/jkuhlmann/cgltf.git
    GIT_TAG        v1.15
    GIT_SHALLOW    TRUE)
foreach(_dep displayxr_common earcut cgltf)
    FetchContent_GetProperties(${_dep})
    if(NOT ${_dep}_POPULATED)
        FetchContent_Populate(${_dep}) # sources only; their CMake is never run (CMP0169 OLD)
    endif()
endforeach()

# ── Shaders -> SPIR-V header arrays (shared with Android) ─────────────────
find_program(GLSLANGVALIDATOR glslangValidator HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")
if(NOT GLSLANGVALIDATOR)
    message(FATAL_ERROR "glslangValidator required (Vulkan SDK)")
endif()
set(SHADER_DIR "${SHARED_SRC}/shaders")
set(SHADERS scene.vert scene.frag cube.frag tonemap.vert tonemap.frag tonemap_up.frag)
set(SHADER_HEADERS "")
foreach(S ${SHADERS})
    string(REPLACE "." "_" VN "${S}")
    set(HDR "${CMAKE_CURRENT_BINARY_DIR}/shaders/${S}.h")
    add_custom_command(
        OUTPUT ${HDR}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/shaders
        COMMAND ${GLSLANGVALIDATOR} -V --target-env vulkan1.0 -I${SHADER_DIR}
                ${SHADER_DIR}/${S} --vn ${VN}_spv -o ${HDR}
        DEPENDS ${SHADER_DIR}/${S} ${SHADER_DIR}/common.glsl ${SHADER_DIR}/tonemap_common.glsl
        COMMENT "SPIR-V: ${S}")
    list(APPEND SHADER_HEADERS ${HDR})
endforeach()

# ── dxr_marble.exe ────────────────────────────────────────────────────────────
add_executable(marble WIN32
    main.cpp
    log_win.cpp
    aaudio_wasapi.cpp
    assets_win.cpp
    marble.rc
    ${SHARED_SRC}/renderer.cpp
    ${SHARED_SRC}/level_mesh.cpp
    ${SHARED_SRC}/gltf_mesh.cpp
    ${SHARED_SRC}/textures.cpp
    ${SHARED_SRC}/audio.cpp
    ${SHARED_SRC}/ibl.cpp
    ${SHADER_HEADERS})

target_compile_definitions(marble PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _USE_MATH_DEFINES)
if(NOT MARBLE_RELEASE)
    target_compile_definitions(marble PRIVATE MARBLE_DEV_ROOT="${REPO_ROOT}")
endif()
set_target_properties(marble PROPERTIES OUTPUT_NAME dxr_marble)
if(MSVC)
    target_compile_options(marble PRIVATE /W3 /utf-8 /wd4244 /wd4267 /wd4305)
endif()

# compat/ first so <android/log.h> and <aaudio/AAudio.h> resolve to the shims;
# the vendored DisplayXR headers before the loader's stock ones.
target_include_directories(marble BEFORE PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/compat
    ${REPO_ROOT}/openxr_includes)
target_include_directories(marble PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${SHARED_SRC}
    ${CMAKE_CURRENT_BINARY_DIR}
    ${earcut_SOURCE_DIR}/include
    ${cgltf_SOURCE_DIR}
    ${displayxr_common_SOURCE_DIR}/common)

target_link_libraries(marble PRIVATE
    marble_core
    openxr_loader
    Vulkan::Vulkan
    xinput
    shell32
    ole32
    winmm)

# Manifest: per-monitor-v2 DPI awareness (window sizes are real pixels).
if(MSVC)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/marble.manifest" "${CMAKE_CURRENT_BINARY_DIR}/marble.manifest" COPYONLY)
    target_link_options(marble PRIVATE /MANIFEST:EMBED /MANIFESTINPUT:marble.manifest)
endif()

# Next to the exe: the loader DLL, the levels, the assets the app reads, and the
# DisplayXR workspace manifest + logos.
add_custom_command(TARGET marble POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:openxr_loader> $<TARGET_FILE_DIR:marble>
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${REPO_ROOT}/levels $<TARGET_FILE_DIR:marble>/levels
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${REPO_ROOT}/assets/env $<TARGET_FILE_DIR:marble>/assets/env
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${REPO_ROOT}/assets/textures $<TARGET_FILE_DIR:marble>/assets/textures
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${REPO_ROOT}/assets/meshes $<TARGET_FILE_DIR:marble>/assets/meshes
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${REPO_ROOT}/assets/lightmaps $<TARGET_FILE_DIR:marble>/assets/lightmaps
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/displayxr $<TARGET_FILE_DIR:marble>
    COMMENT "Staging the loader, levels, assets and the workspace manifest next to dxr_marble.exe")
