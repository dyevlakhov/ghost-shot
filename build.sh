#!/bin/sh
# Builds build/ghost-shot.asi (32-bit, no extra DLLs). Requires g++-mingw-w64-i686-posix.
set -e
cd "$(dirname "$0")"
mkdir -p build
i686-w64-mingw32-g++-posix -std=c++17 -O2 -msse2 -mfpmath=sse -mstackrealign -fno-exceptions -fno-rtti \
  -Wall -Wextra -Wno-cast-function-type -shared -static -s src/ghost-shot.cpp -o build/ghost-shot.asi \
  -lole32 -lwindowscodecs -lshell32 -lgdi32 -luuid
