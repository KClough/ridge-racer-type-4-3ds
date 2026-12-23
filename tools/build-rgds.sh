#!/bin/sh
# Builds the RG DS Plus version in an arm64 container (Docker) and puts what goes on the handheld in out-rgds/.
# First: tools/extract.py and tools/lift.py, as for the 3DS. What it makes contains the game's code: do not share it.
set -e
cd "$(dirname "$0")/.."
[ -f gen/exe_table.c ] || { echo "no gen/ yet: run tools/extract.py and tools/lift.py first" >&2; exit 1; }
docker build --platform linux/arm64 -t r4-rgds rgds
docker run --rm --platform linux/arm64 -v "$PWD:/src" -w /src r4-rgds sh -c '
  make -s -f Makefile.rgds -j$(nproc) && strip -o build-rgds/r4native.stripped build-rgds/r4native'
mkdir -p out-rgds
cp -R rgds/r4native "rgds/Ridge Racer Type 4.sh" out-rgds/
cp build-rgds/r4native.stripped out-rgds/r4native/r4native
mkdir -p out-rgds/r4native/disc
echo "out-rgds/ is ready; the disc's .cue and .bin go in out-rgds/r4native/disc/"
