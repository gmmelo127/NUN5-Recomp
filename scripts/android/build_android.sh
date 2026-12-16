#!/bin/sh
# Builds the local Android APK (arm64-v8a).
#
# Requirements:
#   - Android SDK with platform 35, build-tools 35, NDK 27.2.12479018,
#     CMake 3.22.1 and platform-tools;
#   - SDL2 2.30.x source with the Android project (android-project/);
#   - wgpu-native Android aarch64 release (v29.0.1.1);
#   - generated/naruto (from scripts/port.sh) and the GSdx runner.
#
# The dependencies can be anywhere; point the script at them with
#   PS2_SDL2_DIR=/path/to/SDL2-2.30.11
#   PS2_WGPU_DIR=/path/to/wgpu-android
# The generated game code defaults to generated/naruto.
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)

: "${ANDROID_HOME:=${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}}"
export ANDROID_HOME
if [ -z "${JAVA_HOME:-}" ]; then
    for candidate in /usr/lib/jvm/java-21-openjdk /usr/lib/jvm/java-17-openjdk; do
        [ -x "$candidate/bin/java" ] && JAVA_HOME=$candidate && break
    done
fi
export JAVA_HOME
NDK_VERSION=${ANDROID_NDK_VERSION:-27.2.12479018}

PS2_GENERATED=${PS2_GENERATED:-$ROOT/generated/naruto}
PS2_SDL2_DIR=${PS2_SDL2_DIR:-$ROOT/android/third_party/SDL2-2.30.11}
PS2_WGPU_DIR=${PS2_WGPU_DIR:-$ROOT/android/third_party/wgpu-native}

for path in "$ANDROID_HOME/ndk/$NDK_VERSION" "$PS2_SDL2_DIR/CMakeLists.txt" \
            "$PS2_WGPU_DIR/lib/libwgpu_native.so" "$PS2_GENERATED"; do
    if [ ! -e "$path" ]; then
        echo "missing: $path" >&2
        exit 1
    fi
done

# Gradle packages prebuilt .so files from jniLibs.
mkdir -p "$ROOT/android/app/src/main/jniLibs/arm64-v8a"
cp -f "$PS2_WGPU_DIR/lib/libwgpu_native.so" "$ROOT/android/app/src/main/jniLibs/arm64-v8a/"

# GSdx hardware backend (GPL): build it first with
# scripts/android/build_android_gsrunner.sh, or point PS2_GSRUNNER_BIN at the binary.
if [ -n "${PS2_GSRUNNER_BIN:-}" ]; then
    cp -f "$PS2_GSRUNNER_BIN" "$ROOT/android/app/src/main/jniLibs/arm64-v8a/libgsrunner.so"
fi
if [ ! -f "$ROOT/android/app/src/main/jniLibs/arm64-v8a/libgsrunner.so" ]; then
    echo "missing: android/app/src/main/jniLibs/arm64-v8a/libgsrunner.so" >&2
    echo "  run scripts/android/build_android_gsrunner.sh first (needs the ARMSX2 source)." >&2
    echo "  Without it the app still builds and falls back to the internal WebGPU GS." >&2
fi
if [ ! -f "$ROOT/android/app/src/main/assets/armsx2/resources/shaders/vulkan/tfx.glsl" ]; then
    ARMSX2_DIR=${ARMSX2_DIR:-$ROOT/../ARMSX2-master/ARMSX2-master}
    if [ -d "$ARMSX2_DIR/bin/resources/shaders" ]; then
        mkdir -p "$ROOT/android/app/src/main/assets/armsx2/resources"
        cp -r "$ARMSX2_DIR/bin/resources/shaders" "$ARMSX2_DIR/bin/resources/fonts" \
            "$ROOT/android/app/src/main/assets/armsx2/resources/"
    fi
fi

cd "$ROOT/android"
exec ./gradlew assembleRelease \
    -PPS2_GENERATED="$PS2_GENERATED" \
    -PSDL2_DIR="$PS2_SDL2_DIR" \
    -PPS2_WGPU_DIR="$PS2_WGPU_DIR" \
    "$@"
