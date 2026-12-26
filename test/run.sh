#!/bin/sh
# Test window under Wine. Needs 32-bit wine and a display (Xvfb). Arguments: width height msaa format [send].
# Formats: 22 is X8R8G8B8, 35 is A2R10G10B10. send delivers F8 past the message queue.
set -e
cd "$(dirname "$0")/.."
i686-w64-mingw32-g++-posix -O1 -static -w test/harness.cpp -o build/harness.exe -ld3d9 -lgdi32
cd build
wine harness.exe ghost-shot.asi "${1:-1280}" "${2:-720}" "${3:-0}" "${4:-35}" $5
cat ghost-shot.log
