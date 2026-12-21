/* The race on the 3DS's two screens (gpu.c decides, n3ds/gpu_3ds_r4.inc and mac/preview.c draw). */
#pragma once
#include <stdint.h>

extern int hudWide;         /* setting: the race 40 columns wider each side (the top screen's whole 400) */
extern int hudBelow;        /* setting: lap times and map on the bottom screen */
extern int hudSpeedBelow;   /* setting: the speedometer too */
extern uint32_t hudBackground;   /* the bottom screen's colour in a race, RGBA */

extern int gpuWideNow;      /* the picture being drawn is a race's: its sides are drawn */
extern int raceHudNow;      /* it has a race HUD */
extern int trackDrawn;      /* (the lifted track functions, lift.py) the game drew the track for this picture */

/* for the polygon being drawn */
extern int psxHudLayer;     /* 1: the bottom screen's (its place there in the vertices) */
extern int psxHudPacket;    /* a piece of the HUD: not filtered */
extern int psxHudShift;     /* columns added in widescreen (the corners' pieces) */
