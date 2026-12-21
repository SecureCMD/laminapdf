#!/bin/sh
# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
#
# Builds laminapdf-<version>.aar (the Kotlin bindings and liblaminapdf_jni.so for each ABI) without Gradle.
# Needs the Android SDK (a build-tools and a platform), the NDK, CMake, kotlinc and a JDK 17 or later.
#   ANDROID_HOME   SDK location (default: ~/Library/Android/sdk)
#   JAVA_HOME      JDK location (default: tools from the PATH)
#   KOTLINC        Kotlin compiler (default: kotlinc from the PATH)
#   ABIS           ABIs to build (default: arm64-v8a armeabi-v7a x86_64)
#   BUILD_DIR      output directory (default: build/kotlin in the repository)
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
NDK="${ANDROID_NDK_HOME:-$SDK/ndk/$(ls "$SDK/ndk" | sort -V | tail -1)}"
BT="$SDK/build-tools/$(ls "$SDK/build-tools" | sort -V | tail -1)"
JAR="$SDK/platforms/$(ls "$SDK/platforms" | sort -V | tail -1)/android.jar"
LLVM="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)"
KOTLINC="${KOTLINC:-kotlinc}"
ABIS="${ABIS:-arm64-v8a armeabi-v7a x86_64}"
B="${BUILD_DIR:-$ROOT/build/kotlin}"
VERSION="$(sed -n 's/^project(LaminaPDF VERSION \([0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")"
AAR="$B/laminapdf-$VERSION.aar"
STAGE="$B/aar"
rm -rf "$STAGE" && mkdir -p "$STAGE"

for ABI in $ABIS; do
  echo "liblaminapdf_jni.so ($ABI)"
  cmake -S "$ROOT" -B "$B/native-$ABI" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI="$ABI" \
    -DANDROID_PLATFORM=android-24 -DLAMINA_TESTS=OFF -DLAMINA_TOOLS=OFF -DLAMINA_AI_TOOLS=OFF \
    -DLAMINA_INSTALL=OFF -DLAMINA_KOTLIN=ON >/dev/null
  cmake --build "$B/native-$ABI" --target laminapdf_jni --parallel >/dev/null
  mkdir -p "$STAGE/jni/$ABI"
  SO="$STAGE/jni/$ABI/liblaminapdf_jni.so"
  cp "$B/native-$ABI/bindings/kotlin/liblaminapdf_jni.so" "$SO"
  "$LLVM/llvm-strip" --strip-unneeded "$SO"
  # The library must export JNI_OnLoad and the native methods, and nothing of the C library.
  SYMS="$("$LLVM/llvm-nm" -D --defined-only "$SO")"
  echo "$SYMS" | grep -q ' JNI_OnLoad$' || { echo "$SO: JNI_OnLoad missing" >&2; exit 1; }
  N="$(echo "$SYMS" | grep -c ' Java_com_securecmd_laminapdf_Native_' || true)"
  [ "$N" -gt 0 ] || { echo "$SO: no JNI methods" >&2; exit 1; }
  if echo "$SYMS" | grep -q ' lp_'; then echo "$SO: exports the C API" >&2; exit 1; fi
  echo "  $N JNI methods"
done

echo "classes.jar"
"$KOTLINC" -Werror -jvm-target 11 -language-version 2.3 -api-version 2.3 -module-name laminapdf \
  -d "$STAGE/classes.jar" "$HERE/src/main/kotlin"
# The JVM declarations the native library calls must match the JNI functions it exports.
NATIVE="$("${JAVA_HOME:+$JAVA_HOME/bin/}javap" -cp "$STAGE/classes.jar" com.securecmd.laminapdf.Native |
  sed -n 's/.* native .* \([A-Za-z0-9]*\)(.*/\1/p' | sort)"
EXPORTED="$("$LLVM/llvm-nm" -D --defined-only "$STAGE/jni/$(echo $ABIS | cut -d' ' -f1)/liblaminapdf_jni.so" |
  sed -n 's/.* Java_com_securecmd_laminapdf_Native_//p' | sort)"
[ "$NATIVE" = "$EXPORTED" ] || { echo "native methods and JNI functions differ" >&2; exit 1; }

# The classes must convert to DEX for the minimum API level.
KOTLIN_HOME="$(cd "$(dirname "$(readlink -f "$(command -v "$KOTLINC")")")/.." && pwd)"
STDLIB="$(ls "$KOTLIN_HOME"/lib/kotlin-stdlib.jar "$KOTLIN_HOME"/libexec/lib/kotlin-stdlib.jar 2>/dev/null | head -1)"
rm -rf "$B/dex" && mkdir -p "$B/dex"
"$BT/d8" --release --min-api 24 --lib "$JAR" ${STDLIB:+--classpath "$STDLIB"} --output "$B/dex" \
  "$STAGE/classes.jar"
echo "  d8: $(ls "$B/dex")"

cat >"$STAGE/AndroidManifest.xml" <<EOF
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="com.securecmd.laminapdf"
    android:versionName="$VERSION">
    <uses-sdk android:minSdkVersion="24" />
</manifest>
EOF
: >"$STAGE/R.txt"
# Rules for apps that shrink their code: names the native library looks up must stay.
cat >"$STAGE/proguard.txt" <<EOF
-keepclasseswithmembernames class com.securecmd.laminapdf.Native { native <methods>; }
-keep class com.securecmd.laminapdf.LaminaException { <init>(int, byte[]); }
-keep interface com.securecmd.laminapdf.SearchSink { *; }
-keep interface com.securecmd.laminapdf.ChunkSink { *; }
-keep interface com.securecmd.laminapdf.ToolSink { *; }
-keep interface com.securecmd.laminapdf.DocumentReader { *; }
-keep class com.securecmd.laminapdf.Packed { <init>(int[], double[], byte[][]); }
EOF

rm -f "$AAR"
(cd "$STAGE" && zip -q -X -r "$AAR" AndroidManifest.xml classes.jar R.txt proguard.txt jni)
echo "$AAR"
