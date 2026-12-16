# DXR Marble: the Windows app

Owner: app workstream. Code under `windows/`. Released as `DisplayXRMarbleSetup-X.Y.Z.exe` (see "Installer").

## Build and run

```bat
scripts\build_windows.bat          REM configure on first run, then build: windows\build\dxr_marble.exe
scripts\build_windows.bat test     REM also build and run the core host tests with MSVC
windows\build\dxr_marble.exe           REM borderless full screen on the monitor the window opens on
windows\build\dxr_marble.exe --windowed 1 --level 2
```

You need Visual Studio 2022 with the C++ workload (the script uses its CMake and Ninja and finds it
with `vswhere`), the Vulkan SDK (`VULKAN_SDK`) and git. Nothing else is installed by hand:

- The **Khronos OpenXR loader** is fetched from `KhronosGroup/OpenXR-SDK` and built at tag
  `release-<XR_CURRENT_API_VERSION>`, read from the vendored `openxr_includes/openxr/openxr.h` (the
  same rule as `android/build.gradle`). `openxr_loader.dll` is copied next to `dxr_marble.exe`.
- `displayxr-common`, `earcut.hpp` and `cgltf` are fetched at the Android build's tags.
- The build copies `levels/`, `assets/{env,textures,meshes,lightmaps}` and the workspace manifest
  (`windows/displayxr/`: `dxr_marble.displayxr.json`, `icon.png`, `icon_sbs.png` from the logo kit) next to
  the exe. Assets are read next to the exe first, then from the repo root the exe was built from.
- The vendored headers gained `XR_DXR_win32_window_binding.h`, pinned in `VENDORED.json` at the same
  runtime commit as the others.

The log goes to `%LOCALAPPDATA%\DXRMarble\marble.log` (rewritten at each start). The depth offset is
saved in `%LOCALAPPDATA%\DXRMarble\depth_offset_mm.txt`.

## How it is built

- `windows/main.cpp` is `android/src/main/cpp/main.cpp` ported: game flow, effects, fit and inset,
  frame loop and stats are the same code. Kept identical in behaviour: the FIXED view rig (identity
  pose, `virtualDisplayHeight` = the canvas's physical height, so scene units are metres and the glass is
  z = 0), `PRIMARY_MULTIVIEW_DXR`, one tiled atlas swapchain, `DxrAliasInactiveViews`, one
  `xrLocateViews` per frame, the 3D-mode request through `dxr::ModeSwitch`, `dxr::VkFrameRing`.
- Handle class: the app creates its own window and passes the HWND with
  `XR_DXR_win32_window_binding` (reference: the runtime's `test_apps/handle/cube_handle_vk_win`). The
  canvas is the window's client area (per-monitor-v2 DPI aware). The atlas is sized worst case over the
  modes at the display's size (the panel does not rotate). Threads: the window thread pumps messages;
  `marble-render` runs OpenXR, Vulkan and the sim, so moving or resizing the window does not stop frames.
- The renderer, IBL, textures, meshes and the audio synth are the Android sources, compiled in place.
  `windows/compat/` supplies `<android/log.h>` (to the log file) and the subset of `<aaudio/AAudio.h>`
  that `audio.cpp` uses, implemented over shared-mode event-driven WASAPI (`aaudio_wasapi.cpp`), so the
  synth runs unchanged. The one change to a shared file: `textures.cpp`'s thread count is
  `static constexpr` so MSVC accepts it in a capture-less lambda (no behaviour change).
- Room orientation (`env_rot`) is identity, as for a flat tablet: the game's metaphor is a box lying flat
  that you look down into (gravity into the screen, flat = level).

## Controls

| Input | Action |
|---|---|
| Mouse position | Tilts the board: offset from the window centre / the short side, soft knee `12 deg x r / (1 + r^4)^(1/4)`, r = offset / 40 %, critically damped spring (omega 40 rad/s, about 150 ms). The cursor is hidden over the window (option `cursor 1` shows it). |
| Left click | Thump: 2 g for 40 ms along the board normal (lift pads throw the ball back up). |
| Hold right button | See-through upper deck (immediately; a dedicated button needs no hold delay). |
| Mouse wheel | Depth offset, 0.5 mm (level units) per notch, -5 to 20 mm; saved 0.6 s after the wheel stops. |
| Gamepad (XInput) | Left stick tilts (full stick about 11 deg), A thump, B see-through, Start restart. Hits rumble the pad. |
| R / N | Restart the level / next level. |
| F11, Esc | Full screen toggle, quit. |
| Ctrl+Shift+3 | The runtime's 2D/3D shortcut (the app adds no key for it). |

The mouse wins when it moves, the stick when it is deflected. With the window not in the foreground the
target goes to level.

**Physics:** this is the Android "touch tilt" mode (docs/app.md) with another input. The core gets world
gravity in the tilted board frame; after every level load the sim is recalibrated flat (true-gravity
mode, no tare) and the hand-held re-tare rules are switched off in `Tuning`: `steady_retare_s = 0` (a
pose held still more than 12 deg from level for 1.5 s would otherwise become level, and a mouse can
hold 12 deg), `retare_s = 0`, and `true_gravity_exit_deg = 90` (the input tops out at 12 deg, under
the 30 deg exit, but this makes it certain).

## Board size

The board is fitted exactly as on Android (`fit_level`: the largest uniform scale that keeps the frame,
rim and the ball's highest point inside the screen for the head range, with the touch-tilt inset of
12 deg), from the live canvas, so it follows the window. The head range for the inset is the tablet's
angular range at a laptop distance: +-150 mm x, +-80 mm y at 550 mm (options `head_x_mm`, `head_y_mm`,
`view_mm`). Option `max_scale` caps the scale (no cap by default).

## Options

`--name value` or `name=value` on the command line. The Android launch options carry over: `msaa`,
`scale`, `upscale`, `cube`, `lid`, `scene`, `order`, `lite`, `aniso`, `wood`, `relief_gain`,
`wood_spec`, `rustic`, `rustic_oak`, `rustic_walnut`, `rustic_brass`, `xray`, `fif`, `crystal`,
`gem_scale`, `exit`, `frame_mm`, `lid_ripple`, `depth_mm`, `head_x_mm`, `head_y_mm`, `view_mm`,
`thump_g`, `thump_ms`, and the test hooks `level`, `autowin_s`, `autothump_s`, `lift_start`. New:
`windowed`, `cursor`, `max_scale`. Not carried over (no IMU / no Android): `tilt_src`, `jolt_src`,
`jolt_log`, `head_*` defaults differ (above), `adpf`.

## Installer

`installer/build-installer.bat` packs `windows\build` into `installer/DisplayXRMarbleSetup-<VERSION>.exe`
(NSIS; set `VERSION=X.Y.Z` before both the build and the installer script). It needs the DisplayXR runtime
2.70.7 or newer, the first release with the extension versions of the vendored headers, and stops with exit
code 4 (no runtime) or 5 (too old) in silent mode. It installs to `Program Files\DisplayXR\Demos\Marble`, adds
Start menu and desktop shortcuts, and registers the app for the DisplayXR Shell under
`%ProgramData%\DisplayXR\apps`. The C++ runtime is linked statically, so nothing else has to be installed.

`.github/workflows/build-windows.yml` builds it on pull requests, on `main` and on `v*` tags; a tag attaches
it to the GitHub release. CI builds are unsigned; with `SIGN_CMD` set, the script signs the exe, the loader,
the uninstaller and the installer.
