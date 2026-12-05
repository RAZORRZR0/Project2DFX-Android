#!/bin/sh
# Builds build/libSALodLights.so. Needs a built modloader-android checkout (it links against
# libmodloader.so): ML=/path/to/modloader-android, default ../modloader-android.
set -e
cd "$(dirname "$0")"
NDK=${ANDROID_NDK:-$HOME/Library/Android/sdk/ndk/27.3.13750724}
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
      -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release \
      ${ML:+-DML=$ML} >/dev/null
cmake --build build "$@"
