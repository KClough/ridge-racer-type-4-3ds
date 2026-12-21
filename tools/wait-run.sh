#!/usr/bin/env bash
# Wait (up to $1 seconds) for the harness's "done" file, then stop our Azahar.
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$HOME/Library/Application Support/Azahar/sdmc/3ds/r4native/test"
for i in $(seq 1 "${1:-600}"); do [ -f "$T/done" ] && break; sleep 1; done
[ -f "$ROOT/tools/.azahar.pid" ] && kill -9 "$(cat "$ROOT/tools/.azahar.pid")" 2>/dev/null
ls "$T"
