#!/bin/sh
# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
#
# Builds the LeyendaPdf NuGet package with the native library for this machine.
# Native libraries built elsewhere can be added: NATIVE_DIRS lists folders that each hold
# runtimes/<rid>/native/<library>, as this script leaves in build/dotnet/native.
#   DOTNET      dotnet executable (default: dotnet from the PATH)
#   BUILD_DIR   output directory (default: build/dotnet in the repository)
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
B="${BUILD_DIR:-$ROOT/build/dotnet}"
DOTNET="${DOTNET:-dotnet}"
VERSION="$(sed -n 's/^project(LeyendaPDF VERSION \([0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")"

case "$(uname -s)-$(uname -m)" in
  Darwin-arm64) RID=osx-arm64; LIB=libleyendapdf.dylib ;;
  Darwin-x86_64) RID=osx-x64; LIB=libleyendapdf.dylib ;;
  Linux-x86_64) RID=linux-x64; LIB=libleyendapdf.so ;;
  Linux-aarch64) RID=linux-arm64; LIB=libleyendapdf.so ;;
  MINGW*-x86_64|MSYS*-x86_64|CYGWIN*-x86_64) RID=win-x64; LIB=leyendapdf.dll ;;
  MINGW*-aarch64|MSYS*-aarch64) RID=win-arm64; LIB=leyendapdf.dll ;;
  *) echo "unknown platform $(uname -s)-$(uname -m)" >&2; exit 1 ;;
esac

cmake -S "$ROOT" -B "$B/native-build-$RID" -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON \
  -DLEYENDA_TESTS=OFF -DLEYENDA_TOOLS=OFF -DLEYENDA_AI_TOOLS=OFF -DLEYENDA_INSTALL=OFF >/dev/null
cmake --build "$B/native-build-$RID" --config Release --target leyendapdf --parallel
OUT="$B/native/runtimes/$RID/native"
mkdir -p "$OUT"
cp "$(find "$B/native-build-$RID" -name "$LIB" -not -path '*/_deps/*' | head -1)" "$OUT/"
case "$RID" in
  osx-*) strip -x "$OUT/$LIB" ;;
  linux-*) strip --strip-unneeded "$OUT/$LIB" ;;
esac

for d in ${NATIVE_DIRS:-}; do
  cp -R "$d/runtimes" "$B/native/"
done

"$DOTNET" pack "$HERE/LeyendaPdf/LeyendaPdf.csproj" -c Release -p:Version="$VERSION" -p:LeyendaNativeDir="$B/native" \
  -p:PackageOutputPath="$B" -v quiet
echo "$B/LeyendaPdf.$VERSION.nupkg"
