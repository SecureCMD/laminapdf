#!/bin/sh
# SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
# SPDX-License-Identifier: MIT
# Runs the test programs of an Android build on a connected device:
#   tests/run-on-android.sh BUILD_DIR [DEVICE_SERIAL]
# BUILD_DIR is a build configured with the NDK toolchain file; the substitute fonts go with the programs.
set -eu
build=$1
adb=${ADB:-adb}
if [ $# -ge 2 ]; then adb="$adb -s $2"; fi
dir=/data/local/tmp/leyenda-tests
fonts=$(sed -n 's/^LEYENDA_SUBSTITUTE_FONT_DIR:[A-Z]*=//p' "$build/CMakeCache.txt")
$adb shell "rm -rf $dir && mkdir -p $dir/fonts"
$adb push "$build/tests/leyenda_tests" "$build/tests/leyenda_c_api_test" "$dir/" >/dev/null
$adb push "$fonts/." "$dir/fonts/" >/dev/null
status=0
$adb shell "cd $dir && ./leyenda_tests && ./leyenda_c_api_test; echo exit=\$?" | tee /dev/stderr | grep -q '^exit=0' || status=1
$adb shell "rm -rf $dir"
exit $status
