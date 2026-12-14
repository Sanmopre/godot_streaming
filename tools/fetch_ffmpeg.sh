#!/usr/bin/env bash
# Downloads the prebuilt LGPL shared FFmpeg (BtbN FFmpeg-Builds) for this platform into third_party/ffmpeg:
# headers, import libraries and the shared libraries the extension ships next to itself.
#   tools/fetch_ffmpeg.sh [version]        (default 8.1; Windows x64 under Git Bash / MSYS, Linux x86_64)
# Only LGPL builds: no libx264/libx265 (GPL). Users who want them can drop a GPL build into the addon's bin.
set -euo pipefail
VERSION="${1:-8.1}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="$ROOT/third_party/ffmpeg"
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) PLATFORM=win64; EXT=zip ;;
  Linux) PLATFORM=linux64; EXT=tar.xz ;;
  *) echo "unsupported platform $(uname -s)" >&2; exit 1 ;;
esac
NAME="ffmpeg-n${VERSION}-latest-${PLATFORM}-lgpl-shared-${VERSION}"
if [ -f "$DEST/VERSION.txt" ] && grep -qx "$NAME" "$DEST/VERSION.txt"; then
  echo "FFmpeg $NAME already in $DEST"
  exit 0
fi
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
URL="https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/${NAME}.${EXT}"
echo "Downloading $URL"
curl -fsSL --retry 3 -o "$TMP/ffmpeg.$EXT" "$URL"
if [ "$EXT" = zip ]; then
  # Python rather than unzip: Git Bash on the GitHub runners has no unzip
  PY="$(command -v python3 || command -v python)"
  "$PY" -c "import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])" "$TMP/ffmpeg.$EXT" "$TMP"
else
  tar -xJf "$TMP/ffmpeg.$EXT" -C "$TMP"
fi
rm -rf "$DEST"
mkdir -p "$(dirname "$DEST")"
mv "$TMP/$NAME" "$DEST"
echo "$NAME" > "$DEST/VERSION.txt"
echo "FFmpeg in $DEST"
