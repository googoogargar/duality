#!/bin/sh
# Build all variants: host, Android arm64-v8a and Android x86_64.
set -eu

cd "$(dirname "$0")"

cmake -S . -B build/.cmake/host -DCMAKE_BUILD_TYPE=Release
cmake --build build/.cmake/host

cmake -S . -B build/.cmake/android-arm64 -DCMAKE_TOOLCHAIN_FILE=android.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build/.cmake/android-arm64

cmake -S . -B build/.cmake/android-x86_64 -DCMAKE_TOOLCHAIN_FILE=android.cmake -DANDROID_ABI=x86_64 -DCMAKE_BUILD_TYPE=Release
cmake --build build/.cmake/android-x86_64
