#!/bin/sh
# Builds android/java/input.dex from android/java/ml/Input.java (embedded in libmodloader.so by android/menu.cpp).
# Run it after changing Input.java; the dex is committed so the native build needs no Java tools.
set -e
cd "$(dirname "$0")/.."
SDK=${ANDROID_HOME:-$HOME/Library/Android/sdk}
JAR=$SDK/platforms/android-34/android.jar
D8=$(ls -d "$SDK"/build-tools/*/ | tail -1)d8
OUT=$(mktemp -d)
javac --release 11 -cp "$JAR" -d "$OUT" android/java/ml/Input.java
"$D8" --min-api 26 --lib "$JAR" --output "$OUT" "$OUT"/ml/*.class
cp "$OUT/classes.dex" android/java/input.dex
rm -rf "$OUT"
