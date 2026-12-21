#!/usr/bin/env bash
# Run the R4 native 3DS build in Azahar with the test harness (a separate Azahar instance; only ours is stopped).
#   tools/azahar-run.sh <script name in tools/scripts>
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SD="$HOME/Library/Application Support/Azahar/sdmc"
PIDF="$ROOT/tools/.azahar.pid"
if [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF")" 2>/dev/null; then kill -9 "$(cat "$PIDF")"; sleep 1; fi
rm -f "$PIDF"; rm -rf "$SD/3ds/r4native/test"; mkdir -p "$SD/3ds/r4native/test"
cp "$ROOT/tools/scripts/${1:?script}.txt" "$SD/3ds/r4native/test/script.txt"
[ -n "${SLIDER:-}" ] && echo "$SLIDER" > "$SD/3ds/r4native/test/slider.txt"
cp "$ROOT/r4native.3dsx" "$SD/3ds/r4native/r4native.3dsx"
# (through `open`: run directly, Azahar stops at a warning until someone clicks OK; -g: the window stays behind)
BEFORE=" $({ pgrep -f "MacOS/azahar $SD/3ds/r4native/" || true; } | tr '\n' ' ')"
open -n -g -a /Applications/Azahar.app --args "$SD/3ds/r4native/r4native.3dsx"
for _ in $(seq 20); do
    for p in $(pgrep -f "MacOS/azahar $SD/3ds/r4native/"); do case "$BEFORE" in *" $p "*) ;; *) echo "$p" > "$PIDF"; break 2;; esac; done
    sleep 0.5
done
echo "azahar pid $(cat "$PIDF")"
