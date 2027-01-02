#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Khronos's OpenXR loader and headers, for visionOS in a headset (app/jni/xr.c): its release on
# Maven Central, of a fixed version and checksum, unpacked in build/openxr.
set -eu
cd "$(dirname "$0")/.."
VERSION=1.1.67
SHA256=0922d6c2ab25191437cc67658e853abae85d4e7e8987730b2f334e8053ba712e
OUT=build/openxr
[ "$(cat "$OUT/version" 2>/dev/null || true)" = "$SHA256" ] && exit 0
rm -rf "$OUT" && mkdir -p "$OUT/include" "$OUT/lib"
curl -fsSL --retry 5 --retry-delay 8 -o "$OUT/loader.aar" \
  "https://repo1.maven.org/maven2/org/khronos/openxr/openxr_loader_for_android/$VERSION/openxr_loader_for_android-$VERSION.aar"
GOT="$(python3 -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest())' "$OUT/loader.aar")"
[ "$GOT" = "$SHA256" ] || { echo "fetch-openxr.sh: the loader's checksum is $GOT, not $SHA256" >&2; exit 1; }
unzip -qj "$OUT/loader.aar" 'prefab/modules/headers/include/openxr/*' -d "$OUT/include/openxr"
unzip -qj "$OUT/loader.aar" prefab/modules/openxr_loader/libs/android.arm64-v8a/libopenxr_loader.so -d "$OUT/lib"
{
  echo "== KhronosGroup/OpenXR-SDK-Source $VERSION (OpenXR loader)"
  echo "Copyright The Khronos Group Inc. Used under the Apache License, Version 2.0."
  unzip -p "$OUT/loader.aar" META-INF/LICENSE
  echo
} > "$OUT/LICENSES.txt"
rm "$OUT/loader.aar"
echo "$SHA256" > "$OUT/version"
