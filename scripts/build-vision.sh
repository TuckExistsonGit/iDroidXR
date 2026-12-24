#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the visionOS guest interpose shim (guest/vision/VisionShim.c) into
# build/guest-installer/idroid-vision.dylib using the standard iphoneos SDK (>= 17.0).
set -e
cd "$(dirname "$0")/.."
O=build/guest-installer
mkdir -p "$O"
xcrun --sdk iphoneos --show-sdk-version
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=17.0 -Os -Wall -Werror \
  -dynamiclib -install_name /usr/libexec/idroid-vision.dylib \
  guest/vision/VisionShim.c -o "$O/idroid-vision.dylib"
codesign -f -s - "$O/idroid-vision.dylib"
ls -l "$O/idroid-vision.dylib"
