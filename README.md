# DXR Marble

A tilt labyrinth for glasses-free 3D displays running DisplayXR, on Android and Windows. A chrome
ball rolls through a walnut-and-brass box that sits behind the screen; tilting the
device (or moving the mouse) moves the ball, and head tracking lets you look around the box and under its
overhangs.

## Install

Download `DisplayXRMarble-X.Y.Z.apk` from the
[latest release](https://github.com/DisplayXR/displayxr-demo-marble/releases/latest) and
install it on a device that has the DisplayXR runtime.

On Windows, run `DisplayXRMarbleSetup-X.Y.Z.exe` from the same page. It needs the DisplayXR
runtime 2.70.7 or newer. The mouse tilts the board, a left click thumps the ball, and holding the
right button shows the lower deck; `docs/windows.md` lists all controls.

## Build

```bash
scripts/build_android.sh
adb -s <serial> install -r android/build/outputs/apk/debug/android-debug.apk
```

Requirements: JDK 17+, Android SDK with NDK 26.3.11579264 and CMake 3.22.1,
`glslangValidator`. The DisplayXR runtime must be installed on the device.

## Play

- Tilt the device to roll the ball. Collect the gems, then reach the exit on the lower
  floor; the next level follows after a short pause (three levels, looping).
- To get back to the upper deck, park the ball on a glowing pad and jolt the device.
- Hold one finger still to see through the upper deck.
- Hold the device still at a new angle for a moment, or double tap, to make that pose level.
- Table mode: lay the device flat and double tap. Flat is then level and stays level, so the
  ball follows real gravity. A double tap while the device is tilted ends it.
- Tap with three fingers to restart the level.
- Tap with four fingers to switch to touch tilt: drag to tilt the board, add a second
  finger to thump the ball. The same tap switches back.

## Layout

- `core/`: the game simulation (portable C++17, host-tested).
- `android/`: the Android app and Vulkan renderer.
- `windows/`, `installer/`: the Windows app and its installer.
- `levels/`, `assets/`: level files and art.
- `docs/`: the shared contract and per-component notes.

## License

Apache License 2.0; see `LICENSE` and `NOTICE`. Texture sources are in `assets/CREDITS.md`.
