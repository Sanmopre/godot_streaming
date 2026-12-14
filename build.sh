#!/usr/bin/env bash
# Builds the extension into project/addons/godot_streaming/bin (Linux x86_64; also works from Git Bash on
# Windows when a Visual Studio developer environment is active). Fetches FFmpeg the first time.
#   ./build.sh [cmake --build arguments]
set -euo pipefail
cd "$(dirname "$0")"
[ -f third_party/ffmpeg/include/libavcodec/avcodec.h ] || tools/fetch_ffmpeg.sh
if [ ! -f build/build.ninja ]; then
  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
fi
cmake --build build "$@"
