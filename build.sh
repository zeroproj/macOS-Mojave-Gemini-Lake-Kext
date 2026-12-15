#!/bin/bash
# Usage: ./build.sh <Lilu.kext (DEBUG build, for its headers)> <MacKernelSDK> [output folder, default build]
set -euo pipefail
cd "$(dirname "$0")"
LILU="$1/Contents/Resources"; SDK="$2"; OUT="${3:-build}"
VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" src/Info.plist)
OBJ="$OUT/obj"; K="$OUT/GLKFBPatch.kext/Contents"
rm -rf "$OUT/GLKFBPatch.kext" "$OBJ"; mkdir -p "$OBJ" "$K/MacOS"
CF=(-arch x86_64 -target x86_64-apple-macos10.14 -mkernel -nostdinc -fno-builtin -fno-common
    -mno-red-zone -fno-stack-protector -O2 -Wall -Wno-unused-parameter
    -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
    -DPRODUCT_NAME=GLKFBPatch -DMODULE_VERSION="$VER"
    -I "$SDK/Headers" -I "$LILU" -I src)
CXF=(-std=c++17 -fno-rtti -fno-exceptions -fapple-kext -Wno-inconsistent-missing-override)
for f in GLKFBPatch glkdiag bmi2hook backlight; do clang++ "${CF[@]}" "${CXF[@]}" -c "src/$f.cpp" -o "$OBJ/$f.o"; done
clang++ "${CF[@]}" "${CXF[@]}" -c "$LILU/Library/plugin_start.cpp" -o "$OBJ/plugin_start.o"
clang "${CF[@]}" -c src/kmod_info.c -o "$OBJ/kmod_info.o"
clang++ -arch x86_64 -target x86_64-apple-macos10.14 -nostdlib -Xlinker -kext -Xlinker -no_uuid \
    "$OBJ"/*.o "$SDK/Library/x86_64/libkmod.a" -lcc_kext -o "$K/MacOS/GLKFBPatch" 2>&1 | grep -v 'cc_kext' || true
test -s "$K/MacOS/GLKFBPatch"
cp src/Info.plist "$K/Info.plist"
echo "OK: $OUT/GLKFBPatch.kext ($VER)"
