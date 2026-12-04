#!/bin/sh
# Builds lib/arm64-v8a/libmodloader.so with the Android NDK.
set -e
cd "$(dirname "$0")"
NDK=${ANDROID_NDK:-$HOME/Library/Android/sdk/ndk/27.3.13750724}
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
      -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=RelWithDebInfo >/dev/null
cmake --build build "$@"
