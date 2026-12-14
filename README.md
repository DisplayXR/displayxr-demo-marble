# DXR Marble

A tilt labyrinth for glasses-free 3D displays running DisplayXR on Android. A chrome
ball rolls through a walnut-and-brass box that sits behind the screen; tilting the
device moves the ball, and head tracking lets you look around the box and under its
overhangs.

## Build

```bash
scripts/build_android.sh
adb -s <serial> install -r android/build/outputs/apk/debug/android-debug.apk
```

Requirements: JDK 17+, Android SDK with NDK 26.3.11579264 and CMake 3.22.1,
`glslangValidator`. The DisplayXR runtime must be installed on the device.

## Play

Tilt the device to roll the ball. Collect the gems, then reach the exit on the lower
floor; the next level follows after a short pause (three levels, looping). Double tap
to take the current pose as level; tap with three fingers to restart the level.

## Layout

- `core/`: the game simulation (portable C++17, host-tested).
- `android/`: the Android app and Vulkan renderer.
- `levels/`, `assets/`: level files and art.
- `docs/`: the shared contract and per-component notes.
