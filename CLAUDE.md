# CLAUDE.md: DXR Marble

A two-deck tilt labyrinth for DisplayXR on Android (phone and tablet). The shared
contract between the three workstreams is `docs/CONTRACT.md`; read it first.

| Directory | Owner | What |
|---|---|---|
| `core/` | core workstream | Pure C++17 static library `marble_core`: level loading, physics, tilt model, game state. Host tests. See `docs/core.md`. |
| `android/`, `openxr_includes/`, Gradle files, `scripts/`, top-level build files, this file, `README.md` | app workstream | The Android Vulkan app and renderer. See `docs/app.md`. |
| `levels/`, `assets/`, `tools/` | asset workstream | Level JSON, textures, environment map, Blender tooling. |

Do not write in another workstream's directory. Nobody runs `git add/commit/push` except the supervising session.

## Build (Android, debug)

```bash
scripts/build_android.sh            # = ./gradlew :android:assembleDebug, plus checks
# APK: android/build/outputs/apk/debug/android-debug.apk
```

Needs JDK 17+, the Android SDK (`ANDROID_HOME` or `local.properties` `sdk.dir`; the
script writes `local.properties` if missing), NDK `26.3.11579264` and CMake `3.22.1`
from the SDK manager, and `glslangValidator` on `PATH` (Vulkan SDK or `brew install glslang`).
Release builds (`scripts/build_android.sh release`) refuse to build without a `v*` tag
and read signing from the `ANDROID_KEYSTORE_FILE` / `ANDROID_KEYSTORE_PASSWORD` /
`ANDROID_KEY_ALIAS` / `ANDROID_KEY_PASSWORD` env vars (see `android/build.gradle`).

Host tests for the core: `cmake -S core -B core/build-host && cmake --build core/build-host && ctest --test-dir core/build-host`.

## Pins (keep these equal)

- `openxr_includes/openxr/*.h` are vendored verbatim from a pinned `displayxr-runtime`
  commit, listed in `openxr_includes/VENDORED.json`. `scripts/check_vendored_headers.py`
  diffs them against a sibling runtime clone (the build script runs it; it skips when
  no clone exists).
- The Khronos loader (`org.khronos.openxr:openxr_loader_for_android`) is NOT pinned by
  hand: `android/build.gradle` reads `XR_CURRENT_API_VERSION` from the vendored
  `openxr.h` and uses it as the AAR version, and `android/src/main/cpp/CMakeLists.txt`
  re-checks the two and fails on a mismatch. To move the loader, re-vendor the headers.
- No SDK paths are hard-coded anywhere. Vulkan comes from the NDK.
- `displayxr-common` (header-only: `vk_frame_ring.h`, `mode_switch.h`,
  `dxr_view_config.h`, `stb_image.h`), `earcut.hpp` and `cgltf.h` are fetched by CMake at
  pinned tags (`v2.42.0`, `v2.2.4`, `v1.15`). Audio uses the NDK's AAudio (no Oboe).
- Optional runtime-wake AAR: `android/fetch-client-aar.sh` puts
  `DisplayXR-Client-<tag>.aar` in `android/libs/` (gitignored). Without it the app
  builds and runs, but a cold launch cannot wake a stopped runtime.

## Architecture (Android leg)

- `android/src/main/cpp/main.cpp`: NativeActivity entry, OpenXR bring-up, frame loop,
  JNI. Follows the runtime's reference handle-class Android app
  (`displayxr-runtime/test_apps/handle/cube_handle_vk_android`): `XR_KHR_vulkan_enable2`,
  the app's own `ANativeWindow` via `XR_DXR_android_surface_binding`
  (`xrSetAndroidSurfaceDXR` on window init/term, `xrSetAndroidWindowGeometryDXR` from the
  Choreographer-sampled rect, the #1396 mini-window hint), rendering modes from
  `XR_DXR_display_info`, `PRIMARY_MULTIVIEW_DXR`, one tiled atlas swapchain sized
  worst case over modes and orientations, `DxrAliasInactiveViews` (INV-3.4).
- FIXED view rig: `XrDisplayRigDXR` with identity pose and
  `virtualDisplayHeight` = the canvas's physical height, so scene units are metres and
  the glass is z = 0 (the contract frame). No drag-orbit. `xrLocateViews` runs exactly
  once per frame; the app never computes its own off-axis projection.
- `renderer.cpp`: per frame the ball's 64 px dynamic cubemap, then one render pass with
  two subpasses (2x MSAA HDR scene + blended glass lid resolved on tile, then a PBR
  Neutral tone map into the sRGB swapchain); GPU timestamps per pass. Render scale 1 by
  default (`scale` < 1 adds an upscale pass; see docs/app.md: measure 5 min, the GPU clock
  ramps for ~40 s). Wood relief/grain/finish and crystal gems in `scene.frag`
  behind specialisation constants. `ibl.cpp` prefilters the
  environment at start-up. `textures.cpp` decodes the material PNGs. `level_mesh.cpp`
  uses the level's beauty mesh (`gltf_mesh.cpp`) when its `.glb` AND lightmap are in the
  APK, else builds the grey-box from `Level` accessors, and always adds the frame above
  the glass and the lid. `audio.cpp` is the AAudio procedural synth. `sensors.cpp` runs
  the NDK sensors on their own looper thread.
- Kotlin `MainActivity.kt`: window-rect sampling, rotation, touch forwarding (with
  pointer count), haptics (`onBallHit`), test-hook intent extras (`level`, `autowin_s`)
  and the rendering / input launch options (`msaa`, `scale`, `upscale`, `cube`, `lid`,
  `scene`, `order`, `lite`, `aniso`, `wood`, `relief_gain`, `crystal`, `depth_mm`,
  `head_x_mm`, `head_y_mm`, `view_mm`, `jolt_src`, `jolt_log`, `gem_scale`, `exit`,
  `frame_mm`, `lid_ripple`): table and measured costs in
  `docs/app.md` "Performance options". Defaults are the shipped configuration.
- Level order and win flow live in `main.cpp` (`kLevelStems`).

## App rules

Lint before calling the app done:
`python3 ../displayxr-runtime/scripts/check_displayxr_app.py .` (currently 0 errors; the
one INV-9.1 warning is about desktop workspace manifests and does not apply to the
Android leg).

## Device testing (shared Leia devices)

- Take the pad lock first (`displayxr-installer/android-bundle/scripts/pad-lock.sh take
  <handle> "<what, how long>"`, with `ANDROID_SERIAL`/`PAD_SERIAL` set to the device),
  read it back, release it when done. If it is held, do not wait long and never force it.
- Always `adb -s <serial>`, never bare `adb`. Tablet NP02J = `327343950099`.
- Install only this app. Never reinstall or restart the DisplayXR runtime or vendor
  services, never change device settings (rotation included).
- Capture logcat to a file, kill that logcat by PID afterwards, force-stop the app.
- To exercise level switching without playing: `am start -n
  com.displayxr.demo.marble/.MainActivity --ef autowin_s 7` (and `--ei level N`).
- Device lock comments: give a realistic duration and refresh the lock if you run over.
- What a log proves: bring-up, rendering mode, frame rate, sensor rates, tracking state.
  What it cannot: whether the 3D looks right or the tilt feels right. A person has to
  look, with a tracked face (an untracked panel shows the nominal viewer only).
