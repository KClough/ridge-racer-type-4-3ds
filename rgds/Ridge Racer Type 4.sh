#!/bin/sh
# Ridge Racer Type 4 (R4 native, own arm64 KMSDRM/GLES build) for BananaOS on the RG DS Plus: the top screen
DIR="$(cd "$(dirname "$0")" && pwd)/r4native"
cd "$DIR" || exit 1
# the menu's launch sound may still hold the speaker (no dmix): wait up to 3 s for it
i=0
while [ $i -lt 30 ] && ls -l /proc/[0-9]*/fd 2>/dev/null | grep -q '/dev/snd/pcmC[0-9]D[0-9]p'; do
  sleep 0.1; i=$((i+1))
done
export HOME="$DIR" R4_DIR="$DIR" R4_DISPLAY="${BANANA_TOP:-DSI-2}"
export SDL_VIDEO_DRIVER=kmsdrm SDL_AUDIO_DRIVER=alsa
# the bottom screen stays dark while the game runs
BL=/sys/class/backlight/backlight0/bl_power
OLD_BL=$(cat $BL 2>/dev/null)
echo 4 > $BL 2>/dev/null
# local overrides (tests)
[ -f "$DIR/env.sh" ] && . "$DIR/env.sh"
[ -f "$DIR/log.txt" ] && mv -f "$DIR/log.txt" "$DIR/log.old.txt"
./r4native > "$DIR/log.txt" 2>&1
[ -n "$OLD_BL" ] && echo "$OLD_BL" > $BL 2>/dev/null
exit 0
