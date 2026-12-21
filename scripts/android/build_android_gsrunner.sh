#!/bin/sh
# Builds ARMSX2's arm64 libgsrunner_direct.so (the GPL-3.0 hardware GS backend
# running in the app's separate :gs Service process) with the recomp IPC/FMV
# and direct SurfaceView presentation patches.
#
#   ARMSX2_DIR=/path/to/ARMSX2-master scripts/android/build_android_gsrunner.sh
#
# Requirements: ARMSX2 source tree, Android SDK/NDK 27.2.12479018, CMake 3.22
# (from the SDK), Ninja, JDK for the later Gradle build. The script patches the
# ARMSX2 tree in place, fetches shaderc's missing glslang/SPIR-V sources once,
# builds the gsrunner_direct shared library, strips it to
# android/app/src/main/jniLibs/arm64-v8a/libgsrunner_direct.so and copies the
# GS shader/font resources to android/app/src/main/assets/armsx2/resources.
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
ARMSX2_DIR=${ARMSX2_DIR:-$ROOT/../ARMSX2-master/ARMSX2-master}
BUILD_DIR=${ARMSX2_BUILD_DIR:-$ROOT/build/armsx2-android}

: "${ANDROID_HOME:=${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}}"
export ANDROID_HOME
NDK_VERSION=${ANDROID_NDK_VERSION:-27.2.12479018}
CMAKE_BIN=${CMAKE_BIN:-$ANDROID_HOME/cmake/3.22.1/bin/cmake}
[ -x "$CMAKE_BIN" ] || CMAKE_BIN=$(command -v cmake || true)
[ -n "$CMAKE_BIN" ] || { echo "cmake not found" >&2; exit 1; }

[ -f "$ARMSX2_DIR/pcsx2-gsrunner/Main.cpp" ] || {
    echo "ARMSX2 source not found: $ARMSX2_DIR (set ARMSX2_DIR)" >&2
    exit 1
}
[ -d "$ANDROID_HOME/ndk/$NDK_VERSION" ] || {
    echo "NDK $NDK_VERSION not found in $ANDROID_HOME/ndk" >&2
    exit 1
}

if ! grep -q 'ps2_gsrunner_embedded_main' "$ARMSX2_DIR/pcsx2-gsrunner/Main.cpp"; then
    echo "== applying patches/armsx2-android-gsrunner.patch"
    patch -p1 -d "$ARMSX2_DIR" < "$ROOT/patches/armsx2-android-gsrunner.patch"
fi
if ! grep -q 'No ARMSX2 OSD/notifications' "$ARMSX2_DIR/pcsx2-gsrunner/Main.cpp"; then
    echo "== applying patches/armsx2-disable-osd.patch"
    patch -p1 -d "$ARMSX2_DIR" < "$ROOT/patches/armsx2-disable-osd.patch"
fi

# The recovered ARMSX2 source zip omits shaderc's git submodules.
SHADERC_TP="$ARMSX2_DIR/platforms/android/app/src/main/cpp/3rdparty/shaderc/third_party"
if [ ! -f "$SHADERC_TP/spirv-tools/CMakeLists.txt" ] || [ ! -f "$SHADERC_TP/glslang/CMakeLists.txt" ]; then
    echo "== fetching shaderc dependencies (glslang, SPIRV-Tools, SPIRV-Headers)"
    mkdir -p "$SHADERC_TP/glslang" "$SHADERC_TP/spirv-tools" "$SHADERC_TP/spirv-headers"
    curl -sL https://github.com/KhronosGroup/glslang/archive/09c541ee5b22bbac307987b50d86ec2b4f683d75.tar.gz |
        tar xz --strip-components=1 -C "$SHADERC_TP/glslang"
    curl -sL https://github.com/KhronosGroup/SPIRV-Tools/archive/e4bceacf59fdfe742047e94e41ef65a48999a0dd.tar.gz |
        tar xz --strip-components=1 -C "$SHADERC_TP/spirv-tools"
    curl -sL https://github.com/KhronosGroup/SPIRV-Headers/archive/465055f6c9128772e20082e893d974146acf7a02.tar.gz |
        tar xz --strip-components=1 -C "$SHADERC_TP/spirv-headers"
fi

echo "== configuring $BUILD_DIR"
mkdir -p "$BUILD_DIR"
"$CMAKE_BIN" -S "$ARMSX2_DIR/platforms/android/app/src/main/cpp" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_HOME/ndk/$NDK_VERSION/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_static \
    -DCMAKE_BUILD_TYPE=Release \
    -DENABLE_GSRUNNER=ON \
    -DENABLE_QT_UI=OFF \
    -DLTO_PCSX2_CORE=OFF \
    -DARMSX2_ENABLE_LSFG=OFF \
    -DCMAKE_C_FLAGS="-O3" \
    -DCMAKE_CXX_FLAGS="-O3" \
    -DCMAKE_EXE_LINKER_FLAGS="-Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384"

echo "== building gsrunner_direct"
"$CMAKE_BIN" --build "$BUILD_DIR" --target gsrunner_direct -j "$(nproc 2>/dev/null || echo 4)"

STRIP="$ANDROID_HOME/ndk/$NDK_VERSION/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
OUT="$ROOT/android/app/src/main/jniLibs/arm64-v8a/libgsrunner_direct.so"
mkdir -p "$(dirname "$OUT")"
cp "$BUILD_DIR/pcsx2-gsrunner/libgsrunner_direct.so" "$OUT"
"$STRIP" --strip-unneeded "$OUT"
echo "== installed $OUT"

RES_IN="$ARMSX2_DIR/bin/resources"
RES_OUT="$ROOT/android/app/src/main/assets/armsx2/resources"
if [ -d "$RES_IN/shaders" ] && [ -d "$RES_IN/fonts" ]; then
    rm -rf "$RES_OUT"
    mkdir -p "$RES_OUT"
    cp -r "$RES_IN/shaders" "$RES_IN/fonts" "$RES_OUT/"
    echo "== copied GS resources to $RES_OUT"
else
    echo "WARN: $RES_IN/shaders or fonts missing" >&2
fi
