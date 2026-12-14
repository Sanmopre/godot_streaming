#!/usr/bin/env bash
# Runs the Godot tests (project/tests/test_streaming.gd) and fails on a failed check, a script error or a leak
# reported at exit. GODOT = the Godot binary. Extra arguments go to Godot, e.g.:
#   tools/run_godot_tests.sh --headless                       API, encoders, errors (no capture)
#   tools/run_godot_tests.sh --rendering-driver vulkan         everything (needs a GPU or lavapipe)
#   tools/run_godot_tests.sh --rendering-driver opengl3        the CPU fallback (Compatibility)
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GODOT="${GODOT:-godot}"
LOG="$(mktemp)"
# The first run imports the project (registers the extension's classes)
"$GODOT" --headless --path "$ROOT/project" --import > /dev/null 2>&1 || true
timeout 900 "$GODOT" --path "$ROOT/project" --resolution 1280x720 -s res://tests/test_streaming.gd "$@" > "$LOG" 2>&1
code=$?
grep -v "^Svt\[" "$LOG"
if [ "$code" != 0 ] || ! grep -q "== all passed" "$LOG" || grep -qE "SCRIPT ERROR|still in use at exit|Leaked instance|RID allocations .* leaked" "$LOG"; then
  echo "::error::Godot tests failed ($*; exit code $code)"
  exit 1
fi
