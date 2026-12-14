#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Build the DisplayXR Marble Android APK.
#   scripts/build_android.sh            debug APK (default)
#   scripts/build_android.sh release    release APK (needs a v* tag + signing env)
#
# Needs: JDK 17+, the Android SDK (ANDROID_HOME / ANDROID_SDK_ROOT or
# local.properties sdk.dir), NDK 26.3.11579264 + CMake 3.22.1 from the SDK
# manager, and glslangValidator on PATH (Vulkan SDK or `brew install glslang`).
# No SDK path is hard-coded: the OpenXR loader comes from Maven, pinned to the
# vendored header revision by android/build.gradle.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

VARIANT="${1:-debug}"

if [[ ! -f local.properties ]]; then
  SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}"
  if [[ -z "$SDK" && -d "$HOME/Library/Android/sdk" ]]; then SDK="$HOME/Library/Android/sdk"; fi
  if [[ -z "$SDK" && -d "$HOME/Android/Sdk" ]]; then SDK="$HOME/Android/Sdk"; fi
  if [[ -z "$SDK" ]]; then
    echo "error: no Android SDK found (set ANDROID_HOME or write local.properties)" >&2
    exit 1
  fi
  echo "sdk.dir=$SDK" > local.properties
fi

command -v glslangValidator >/dev/null || { echo "error: glslangValidator not on PATH" >&2; exit 1; }

# Vendored OpenXR headers must match their pinned runtime commit (skipped when
# no runtime checkout is next to this repo).
python3 scripts/check_vendored_headers.py || { echo "error: vendored headers drifted" >&2; exit 1; }

# Optional runtime wake AAR (lets a cold launch start the DisplayXR runtime).
if ! ls android/libs/DisplayXR-Client-*.aar >/dev/null 2>&1; then
  bash android/fetch-client-aar.sh || echo "warning: client AAR not fetched; building without the runtime wake"
fi

case "$VARIANT" in
  debug)   ./gradlew :android:assembleDebug ;;
  release) ./gradlew :android:assembleRelease ;;
  *) echo "usage: $0 [debug|release]" >&2; exit 2 ;;
esac

find android/build/outputs/apk -name '*.apk' -print
