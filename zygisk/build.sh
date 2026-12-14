#!/bin/sh
# Builds the Zygisk module zip: zygisk/out/gtasa-modloader-zygisk.zip. Needs ../build.sh run first.
set -e
cd "$(dirname "$0")"
NDK="${ANDROID_NDK:-$HOME/Library/Android/sdk/ndk/27.3.13750724}"
BIN="$(echo "$NDK"/toolchains/llvm/prebuilt/*/bin)"
[ -f ../build/libmodloader.so ] || { echo "missing ../build/libmodloader.so, run ../build.sh" >&2; exit 1; }
rm -rf out && mkdir -p out/stage/zygisk out/stage/libs
"$BIN/aarch64-linux-android30-clang++" -shared -fPIC -O2 -std=c++17 -fno-exceptions -fno-rtti \
  -static-libstdc++ -Wl,-z,max-page-size=16384 -s -llog jni/main.cpp -o out/stage/zygisk/arm64-v8a.so
cp -R module/. out/stage/
cp ../build/libmodloader.so ../build/libstd.*.so ../build/libAML.so ../build/libshadowhook_nothing.so out/stage/libs/
"$BIN/llvm-strip" --strip-debug out/stage/libs/*.so
(cd out/stage && zip -qr ../gtasa-modloader-zygisk.zip .)
echo "zygisk/out/gtasa-modloader-zygisk.zip"
