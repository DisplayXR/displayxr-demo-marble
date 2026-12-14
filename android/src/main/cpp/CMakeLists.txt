# SPDX-License-Identifier: Apache-2.0
#
# Native build for DXR Marble (libmarble.so). OpenXR session + Vulkan
# renderer + NDK sensors, linking the game core (core/, a pure C++17 static
# library owned by the core workstream) as marble_core.

cmake_minimum_required(VERSION 3.22.1)
project(marble_android C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Repo root is four levels up from android/src/main/cpp.
get_filename_component(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../.." ABSOLUTE)

# ── OpenXR header/loader pin check ────────────────────────────────────────
# build.gradle derives the loader AAR version from the vendored openxr.h and
# passes it here; re-check so a hand-edited gradle line cannot slip through.
file(STRINGS "${REPO_ROOT}/openxr_includes/openxr/openxr.h" _xr_ver_line
     REGEX "#define XR_CURRENT_API_VERSION XR_MAKE_VERSION")
string(REGEX MATCH "\\(([0-9]+), ([0-9]+), ([0-9]+)\\)" _m "${_xr_ver_line}")
set(MARBLE_HEADER_API_VERSION "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
if(DEFINED MARBLE_OPENXR_LOADER_VERSION AND NOT MARBLE_OPENXR_LOADER_VERSION STREQUAL MARBLE_HEADER_API_VERSION)
    message(FATAL_ERROR "OpenXR loader ${MARBLE_OPENXR_LOADER_VERSION} != vendored headers ${MARBLE_HEADER_API_VERSION}")
endif()
message(STATUS "marble: OpenXR headers ${MARBLE_HEADER_API_VERSION}")

# ── Game core ─────────────────────────────────────────────────────────────
# core/ is a pure C++17 static library (marble_core) owned by the core
# workstream; its own CMakeLists defines the target.
set(_core_dir "${REPO_ROOT}/core")
if(NOT EXISTS "${_core_dir}/CMakeLists.txt")
    message(FATAL_ERROR "marble: core/ is missing (${_core_dir})")
endif()
add_subdirectory(${_core_dir} ${CMAKE_CURRENT_BINARY_DIR}/marble_core)

# ── Third-party (header-only, pinned) ─────────────────────────────────────
include(FetchContent)
# displayxr-common: vk_frame_ring.h (INV-4.10), dxr_view_config.h (INV-3.1/3.4),
# mode_switch.h (INV-2.9), stb_image.h (HDR environment). Sources only; its
# CMake is never run. Appended LAST to the include path.
FetchContent_Declare(displayxr_common
    GIT_REPOSITORY https://github.com/DisplayXR/displayxr-common.git
    GIT_TAG        v2.42.0
    GIT_SHALLOW    TRUE)
FetchContent_GetProperties(displayxr_common)
if(NOT displayxr_common_POPULATED)
    FetchContent_Populate(displayxr_common)
endif()
# earcut.hpp: polygon-with-holes triangulation for deck tops with holes.
FetchContent_Declare(earcut
    GIT_REPOSITORY https://github.com/mapbox/earcut.hpp.git
    GIT_TAG        v2.2.4
    GIT_SHALLOW    TRUE)
FetchContent_GetProperties(earcut)
if(NOT earcut_POPULATED)
    FetchContent_Populate(earcut)
endif()
# cgltf: single-header glTF 2.0 / GLB parser for the level beauty meshes.
FetchContent_Declare(cgltf
    GIT_REPOSITORY https://github.com/jkuhlmann/cgltf.git
    GIT_TAG        v1.15
    GIT_SHALLOW    TRUE)
FetchContent_GetProperties(cgltf)
if(NOT cgltf_POPULATED)
    FetchContent_Populate(cgltf)
endif()

# ── Shaders → SPIR-V header arrays ────────────────────────────────────────
find_program(GLSLANGVALIDATOR glslangValidator)
if(NOT GLSLANGVALIDATOR)
    message(FATAL_ERROR "glslangValidator required (Vulkan SDK or brew install glslang)")
endif()
set(SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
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

# ── NativeActivity glue ───────────────────────────────────────────────────
add_library(native_app_glue STATIC
    ${ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c)
target_include_directories(native_app_glue PUBLIC
    ${ANDROID_NDK}/sources/android/native_app_glue)

# Khronos OpenXR loader (prefab module from openxr_loader_for_android).
find_package(OpenXR REQUIRED CONFIG)

add_library(marble SHARED
    main.cpp
    renderer.cpp
    perf_hint.cpp
    level_mesh.cpp
    gltf_mesh.cpp
    textures.cpp
    audio.cpp
    ibl.cpp
    sensors.cpp
    assets.cpp
    ${SHADER_HEADERS})

target_compile_options(marble PRIVATE -Wall -Wno-unused-function -O2)

# Vendored DisplayXR headers BEFORE the loader AAR's stock headers, so
# <openxr/...> resolves to the same revision everywhere.
target_include_directories(marble BEFORE PRIVATE ${REPO_ROOT}/openxr_includes)
target_include_directories(marble PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
    ${earcut_SOURCE_DIR}/include
    ${cgltf_SOURCE_DIR}
    ${displayxr_common_SOURCE_DIR}/common)

set_target_properties(marble PROPERTIES LINK_FLAGS "-u ANativeActivity_onCreate")

target_link_libraries(marble
    marble_core
    native_app_glue
    OpenXR::openxr_loader
    vulkan
    android
    aaudio
    log)
