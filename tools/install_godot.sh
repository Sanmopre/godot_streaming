#!/usr/bin/env bash
# Installs the Godot editor <version> into <dest> and writes GODOT (the binary) to $GITHUB_ENV (CI).
#   tools/install_godot.sh 4.7.2 "$RUNNER_TEMP/godot"
set -euo pipefail
VERSION="$1" DEST="$2"
TAG="$VERSION-stable"
mkdir -p "$DEST"
cd "$DEST"
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) ZIP="Godot_v${TAG}_win64.exe.zip"; BIN="Godot_v${TAG}_win64_console.exe" ;;
  *) ZIP="Godot_v${TAG}_linux.x86_64.zip"; BIN="Godot_v${TAG}_linux.x86_64" ;;
esac
if [ ! -f "$BIN" ]; then
  curl -fsSL --retry 3 -o "$ZIP" "https://github.com/godotengine/godot-builds/releases/download/${TAG}/${ZIP}"
  # Python, not unzip: Git Bash on the Windows runners has no unzip
  "$(command -v python3 || command -v python)" -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(".")' "$ZIP"
  rm -f "$ZIP"
  chmod +x "$BIN" || true
fi
[ -n "${GITHUB_ENV:-}" ] && echo "GODOT=$PWD/$BIN" >> "$GITHUB_ENV"
"$PWD/$BIN" --version
