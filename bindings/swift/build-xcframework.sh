#!/bin/sh
# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
#
# Builds CLaminaPDF.xcframework: the static C library for macOS (arm64, x86_64), iOS (arm64) and the iOS
# simulator (arm64, x86_64), with the C header and a module map for module CLaminaPDF.
#
# Usage: bindings/swift/build-xcframework.sh
# Environment:
#   BUILD_DIR    where the per-platform builds go (default: <repository>/build/swift)
#   OUTPUT       the XCFramework to write (default: bindings/swift/CLaminaPDF.xcframework)
#   SLICES       platforms to build (default: "macos ios ios-simulator")
#   JOBS         parallel build jobs (default: the number of cores)
set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
build_dir=${BUILD_DIR:-$root/build/swift}
output=${OUTPUT:-$here/CLaminaPDF.xcframework}
slices=${SLICES:-"macos ios ios-simulator"}
jobs=${JOBS:-$(sysctl -n hw.ncpu)}

for tool in cmake ninja xcodebuild lipo xcrun; do
    command -v "$tool" >/dev/null 2>&1 || { echo "error: $tool not found" >&2; exit 1; }
done
if ! command -v nasm >/dev/null 2>&1; then
    echo "note: nasm not found: the x86_64 slices are built without JPEG SIMD" >&2
fi

common="-G Ninja -DCMAKE_BUILD_TYPE=Release -DLAMINA_TESTS=OFF -DLAMINA_TOOLS=OFF -DLAMINA_AI_TOOLS=OFF"

# build_one <name> <cmake arguments...>: configures and builds the merged archive of one architecture.
build_one() {
    name=$1
    shift
    dir=$build_dir/$name
    echo "== $name" >&2
    # shellcheck disable=SC2086
    cmake -S "$root" -B "$dir" $common "$@" >&2
    cmake --build "$dir" --target laminapdf_merged -j "$jobs" >&2
    test -f "$dir/package/liblaminapdf.a" || { echo "error: $dir/package/liblaminapdf.a missing" >&2; exit 1; }
}

# combine <output archive>: one archive with every architecture listed in $archs.
combine() {
    out=$1
    shift
    mkdir -p "$(dirname "$out")"
    set --
    for n in $archs; do
        set -- "$@" "$build_dir/$n/package/liblaminapdf.a"
    done
    if [ $# -eq 1 ]; then
        cp "$1" "$out"
    else
        lipo -create "$@" -output "$out"
    fi
    lipo -info "$out"
}

headers=$build_dir/headers
xcargs=""

for slice in $slices; do
    case $slice in
        macos)
            build_one macos-arm64 -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0
            build_one macos-x86_64 -DCMAKE_OSX_ARCHITECTURES=x86_64 -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0
            archs="macos-arm64 macos-x86_64"
            ;;
        ios)
            build_one ios-arm64 -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=iphoneos \
                -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0
            archs="ios-arm64"
            ;;
        ios-simulator)
            build_one ios-simulator-arm64 -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=iphonesimulator \
                -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0
            build_one ios-simulator-x86_64 -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=iphonesimulator \
                -DCMAKE_OSX_ARCHITECTURES=x86_64 -DCMAKE_SYSTEM_PROCESSOR=x86_64 -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0
            archs="ios-simulator-arm64 ios-simulator-x86_64"
            ;;
        *)
            echo "error: unknown slice '$slice'" >&2
            exit 1
            ;;
    esac
    lib=$build_dir/lib/$slice/liblaminapdf.a
    combine "$lib"
    xcargs="$xcargs -library $lib -headers $headers"
    first=${archs%% *}
    version_header=$build_dir/$first/include/laminapdf/laminapdf_version.h
done

# Headers: laminapdf/laminapdf.h includes "laminapdf/laminapdf_version.h", so both live in a laminapdf/
# directory under the headers root, next to the module map.
rm -rf "$headers"
mkdir -p "$headers/laminapdf"
cp "$root/include/laminapdf/laminapdf.h" "$headers/laminapdf/"
cp "$version_header" "$headers/laminapdf/"
cat > "$headers/module.modulemap" <<'EOF'
module CLaminaPDF {
    umbrella header "laminapdf/laminapdf.h"
    export *
    link "c++"
}
EOF

rm -rf "$output"
# shellcheck disable=SC2086
xcodebuild -create-xcframework $xcargs -output "$output"
du -sh "$output"
