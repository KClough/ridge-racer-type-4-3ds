#!/bin/sh
# One step from your own Ridge Racer Type 4 disc image to a folder for the RG DS Plus's SD card.
#
#   tools/make-rgds.sh "path/to/R4 - Ridge Racer Type 4 (USA).cue"
#
# Reads the disc (tools/extract.py), translates its code (tools/lift.py), builds the program in Docker
# (tools/build-rgds.sh), copies your CUE and BIN in, and leaves out-rgds/card/roms/ with a zip of it next to it.
# Unzip that zip at the top of the card that holds BananaOS. What it makes contains the game's code: don't share it.
set -e
cd "$(dirname "$0")/.."

die() { echo "make-rgds: $*" >&2; exit 1; }
[ $# -eq 1 ] || die 'usage: tools/make-rgds.sh "R4 - Ridge Racer Type 4 (USA).cue"'
[ -f "$1" ] || die "no such file: $1"

# The CUE and its BIN (one MODE2/2352 track), from either one of them.
case "$1" in
  *.cue|*.CUE)
    CUE="$1"
    NAME=$(sed -n 's/^[[:space:]]*FILE[[:space:]]*"\(.*\)".*/\1/p' "$CUE" | head -1)
    [ -n "$NAME" ] || die "no FILE line in $CUE"
    BIN="$(dirname "$CUE")/$NAME"
    [ "$(grep -c '^[[:space:]]*FILE' "$CUE")" -eq 1 ] || die "the CUE lists more than one file; the US disc has one track"
    ;;
  *.bin|*.BIN)
    BIN="$1"
    CUE="${BIN%.*}.cue"
    [ -f "$CUE" ] || die "no CUE next to the BIN: $CUE"
    ;;
  *) die "give the disc's .cue (or .bin); CHD and ISO aren't read" ;;
esac
[ -f "$BIN" ] || die "the BIN the CUE names is missing: $BIN"

command -v python3 >/dev/null || die "Python 3 is needed"
command -v docker >/dev/null || die "Docker is needed"
docker info >/dev/null 2>&1 || die "Docker is installed but not running: start it first"
if [ ! -f third_party/wipeout-xl-rewrite/CMakeLists.txt ]; then
  echo "== fetching the submodule"
  git submodule update --init --recursive
fi

echo "== reading the disc"
python3 -I tools/extract.py "$BIN"
echo "== translating its code (a few minutes)"
python3 -I tools/lift.py
echo "== building in Docker (the first time takes a while)"
tools/build-rgds.sh

echo "== putting it together"
cp "$CUE" "$BIN" out-rgds/r4native/disc/
rm -rf out-rgds/card out-rgds/r4-rgds-for-your-card.zip
mkdir -p out-rgds/card/roms/ports
cp -R out-rgds/r4native "out-rgds/Ridge Racer Type 4.sh" out-rgds/card/roms/ports/
(cd out-rgds/card && find . -name .DS_Store -delete && zip -q -X -r ../r4-rgds-for-your-card.zip roms)

cat <<EOF

Done. Unzip out-rgds/r4-rgds-for-your-card.zip at the top of the SD card that holds BananaOS
(the one with the roms folder in it), or copy what is in out-rgds/card/ there. Restart the handheld if
Ridge Racer Type 4 isn't in Ports. When updating, keep the card's r4native/card/ (your saves) and r4.cfg.

It contains the game's code, translated from your disc: keep it to yourself.
EOF
