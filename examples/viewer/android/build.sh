#!/bin/sh
# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
#
# Builds leyenda-viewer.apk (arm64-v8a, debug-signed) without Gradle.
# Needs the Android SDK (a build-tools and a platform), the NDK, CMake and a JDK 17 or later.
#   ANDROID_HOME   SDK location (default: ~/Library/Android/sdk)
#   JAVA_HOME      JDK location (default: javac from the PATH)
#   BUILD_DIR      output directory (default: build/android-viewer in the repository)
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
NDK="${ANDROID_NDK_HOME:-$SDK/ndk/$(ls "$SDK/ndk" | sort -V | tail -1)}"
BT="$SDK/build-tools/$(ls "$SDK/build-tools" | sort -V | tail -1)"
JAR="$SDK/platforms/$(ls "$SDK/platforms" | sort -V | tail -1)/android.jar"
JDK_BIN="${JAVA_HOME:+$JAVA_HOME/bin/}"
B="${BUILD_DIR:-$ROOT/build/android-viewer}"
ABI="${ABI:-arm64-v8a}"

cmake -S "$ROOT" -B "$B/native" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=$ABI -DANDROID_PLATFORM=android-24 \
  -DLEYENDA_VIEWER=ON -DLEYENDA_TESTS=OFF -DLEYENDA_TOOLS=OFF >/dev/null
cmake --build "$B/native" --target main --parallel >/dev/null

STRIP="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)/llvm-strip"
APK="$B/apk"
rm -rf "$APK" && mkdir -p "$APK/lib/$ABI" "$APK/classes"
cp "$B/native/examples/viewer/libmain.so" "$(find "$B/native" -name libSDL3.so | head -1)" "$APK/lib/$ABI/"
"$STRIP" --strip-unneeded "$APK/lib/$ABI/"*.so

# SDL's Java side comes from the SDL sources CMake fetched; it must match the native library.
SDL_JAVA="$(find "$B/native/_deps" -path '*android-project/app/src/main/java' -type d | head -1)"
"${JDK_BIN}javac" -nowarn --release 11 -cp "$JAR" -d "$APK/classes" \
  $(find "$SDL_JAVA" "$HERE/src" -name '*.java')
"$BT/d8" --release --min-api 24 --lib "$JAR" --output "$APK" $(find "$APK/classes" -name '*.class')

"$BT/aapt2" link --manifest "$HERE/AndroidManifest.xml" -I "$JAR" -o "$APK/base.apk"
(cd "$APK" && zip -q base.apk classes.dex lib/$ABI/*.so)
"$BT/zipalign" -f -P 16 4 "$APK/base.apk" "$APK/aligned.apk"

KS="$B/debug.keystore"
[ -f "$KS" ] || "${JDK_BIN}keytool" -genkeypair -keystore "$KS" -storepass android -keypass android -alias debug \
  -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=leyenda-viewer debug" >/dev/null 2>&1
"$BT/apksigner" sign --ks "$KS" --ks-pass pass:android --key-pass pass:android \
  --out "$B/leyenda-viewer.apk" "$APK/aligned.apk"
echo "$B/leyenda-viewer.apk"
