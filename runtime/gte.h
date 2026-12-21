/* R4 native: the GTE (geometry coprocessor), integer and lean, after psx-spx. The lifted code reaches its registers
   through these inline accessors (mfc2/mtc2/cfc2/ctc2/lwc2/swc2) and runs commands with GteExecute. */
#pragma once
#include <stdint.h>

typedef struct {
    int32_t d[32];   /* data registers as stored */
    int32_t c[32];   /* control registers as stored */
} GteRegs;

extern GteRegs gte;
extern int gtePrecision;   /* (the citro3d backend sets it when the 3D slider is up) */

void GteExecute(uint32_t command);
void GteRtps(void);
void GteRtpt(void);
void GteNclip(void);
void GteAvsz3(void);
void GteAvsz4(void);
void GteDpcs(void);
void GteDpct(void);
void GteIntpl(void);

/* (the lifted code's commands are constants: the frequent ones go straight to their own functions) */
static inline __attribute__((always_inline)) void GteCommand(uint32_t command)
{
    switch (command) {
    case 0x0180001: GteRtps(); break;
    case 0x0280030: GteRtpt(); break;
    case 0x1400006: GteNclip(); break;
    case 0x158002d: GteAvsz3(); break;
    case 0x168002e: GteAvsz4(); break;
    case 0x0780010: GteDpcs(); break;
    case 0x0f8002a: GteDpct(); break;
    case 0x0980011: GteIntpl(); break;
    default: GteExecute(command); break;
    }
}
void GteWriteLzcs(int32_t value);
int GteDepthAt(uint32_t sxy, int *mixed);        /* (stereo) the depth projected to this screen position this frame, 0 none */
void GteDepthNextFrame(void);

static inline int32_t GteReadData(int reg)
{
    switch (reg) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11:
        return (int16_t)gte.d[reg];
    case 7: case 16: case 17: case 18: case 19:
        return (uint16_t)gte.d[reg];
    case 15:
        return gte.d[14];
    case 28: case 29: {
        int32_t r = gte.d[9] >> 7, g = gte.d[10] >> 7, b = gte.d[11] >> 7;
        r = r < 0 ? 0 : r > 0x1F ? 0x1F : r;
        g = g < 0 ? 0 : g > 0x1F ? 0x1F : g;
        b = b < 0 ? 0 : b > 0x1F ? 0x1F : b;
        return r | g << 5 | b << 10;
    }
    default:
        return gte.d[reg];
    }
}

static inline void GteWriteData(int reg, int32_t v)
{
    switch (reg) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11:
        gte.d[reg] = (int16_t)v;
        break;
    case 7: case 16: case 17: case 18: case 19:
        gte.d[reg] = (uint16_t)v;
        break;
    case 15:
        gte.d[12] = gte.d[13];
        gte.d[13] = gte.d[14];
        gte.d[14] = v;
        break;
    case 28:
        gte.d[9] = (v & 0x1F) << 7;
        gte.d[10] = ((v >> 5) & 0x1F) << 7;
        gte.d[11] = ((v >> 10) & 0x1F) << 7;
        break;
    case 29: case 31:
        break;
    case 30:
        GteWriteLzcs(v);
        break;
    default:
        gte.d[reg] = v;
        break;
    }
}

static inline int32_t GteReadControl(int reg)
{
    return gte.c[reg];
}

static inline void GteWriteControl(int reg, int32_t v)
{
    switch (reg) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30:
        gte.c[reg] = (int16_t)v;
        break;
    case 31:
        gte.c[31] = (int32_t)(((uint32_t)v & 0x7FFFF000u) | (((uint32_t)v & 0x7F87E000u) ? 0x80000000u : 0));
        break;
    default:
        gte.c[reg] = v;
        break;
    }
}
