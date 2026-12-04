#!/bin/sh
# Dev loop (rooted device): copy built .so files into the installed app's lib dir. No reinstall needed.
set -e
D=${ADB_DEVICE:?set ADB_DEVICE to your device, e.g. 192.168.1.2:5555}
PKG=com.rockstargames.gtasa
B=$(cd "$(dirname "$0")/../build" && pwd)
NDK=${ANDROID_NDK:-$HOME/Library/Android/sdk/ndk/27.3.13750724}
# Push stripped copies; build/ keeps the debug info for symbolizing crashes
S="$B/stripped"; mkdir -p "$S"; rm -f "$S"/lib*.so
for f in "$B"/lib*.so; do "$NDK"/toolchains/llvm/prebuilt/*/bin/llvm-strip --strip-debug -o "$S/$(basename "$f")" "$f"; done
adb -s $D push "$S"/lib*.so /data/local/tmp/ >/dev/null
adb -s $D shell "su -c 'L=\$(dirname \$(pm path $PKG | cut -d: -f2))/lib/arm64; am force-stop $PKG;
for f in /data/local/tmp/lib*.so; do cp \$f \$L/ && chown system:system \$L/\$(basename \$f) && chmod 755 \$L/\$(basename \$f) && chcon u:object_r:apk_data_file:s0 \$L/\$(basename \$f); rm \$f; done; ls \$L | grep -E \"modloader|std\"'"
