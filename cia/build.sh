#!/usr/bin/env bash
# cia/build.sh   the New 3DS program as r4native.3dsx and r4native.cia, in out-3ds/. No disc needed: neither holds any of the game.
# Needs what Makefile.3ds needs, plus smdhtool (devkitPro 3dstools), perl and makerom (github.com/3DSGuy/Project_CTR); MAKEROM=<path> if it is
# not on the PATH. VERSION=n (0-15) is the last part of the CIA's version: 0 was 3ds-v0.1.0, raise the default for every release.
set -euo pipefail
cd "$(dirname "$0")/.."; mkdir -p out-3ds
make -f Makefile.3ds -j"${JOBS:-4}"
[ -z "$(find build-3ds -name 'exe_0*.o' -o -name 'ovl_*.o')" ] || { echo "build-3ds holds translated game code (an older build?): make -f Makefile.3ds clean"; exit 1; }
cp r4native.3dsx out-3ds/
"$DEVKITARM/bin/arm-none-eabi-strip" -o out-3ds/r4native.elf r4native.elf
smdhtool --create "Ridge Racer Type 4" "Ridge Racer Type 4" "Fan port" cia/icon.png out-3ds/r4native.smdh
"${MAKEROM:-makerom}" -f cia -o out-3ds/r4native.cia -elf out-3ds/r4native.elf -rsf cia/r4.rsf -icon out-3ds/r4native.smdh -banner cia/banner.bnr \
  -exefslogo -target t -major 1 -minor 0 -micro "${VERSION:-1}"
perl cia/check.pl out-3ds/r4native.cia cia/banner.bnr out-3ds/r4native.smdh 000400000F523700
rm out-3ds/r4native.elf out-3ds/r4native.smdh
