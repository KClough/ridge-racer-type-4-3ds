/* R4 native: the GPU's command ports (GP0/GP1) and DMA channel 2, decoded into the WipEout XL rewrite's drawing
   backend (platform/psx/gpu.h): the software rasteriser (n3ds/gpu_soft.h) now, citro3d (gpu_3ds.c) on the 3DS. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "hud.h"
#include "psx/gpu.h"

uint16_t psxVram[VRAM_HEIGHT][VRAM_STRIDE] __attribute__((aligned(32)));
uint16_t psxVramHigh[VRAM_HEIGHT][VRAM_WIDTH];

static struct {
    /* E1-E6 */
    uint32_t texpage;      /* E1 bits 0-11 */
    int dither;
    int winMaskX, winMaskY, winOffX, winOffY;
    int areaX0, areaY0, areaX1, areaY1;
    int offX, offY;
    int maskSet, maskCheck;
    /* display (GP1) */
    int dispX, dispY, dispW, dispH, depth24, enabled;
    uint32_t hrange, vrange, mode;
    /* the command being assembled */
    uint32_t cmd[64];
    int have, need;
    int polyline;
    /* VRAM transfer */
    int xferMode;            /* 0 none, 1 CPU->VRAM, 2 VRAM->CPU */
    int xX, xY, xW, xH, xI;
    uint32_t status;
} g;

static int xferCol, xferRow;
uint64_t gpu_primitives;
int gpuShow24, gpuShow24Dirty;   /* (the 3DS backend) a 24-bit display, shown by the CPU; and written since */
int psxHudLayer, psxHudPacket, psxHudShift;
#ifdef __3DS__
int hudWide = 1, hudBelow = 1;
#else
int hudWide, hudBelow;   /* (the Mac checks compare the plain picture; R4_WIDE) */
#endif
int hudSpeedBelow = 0, gpuWideNow, raceHudNow, trackDrawn;   /* (speedometer on the top screen by default; a tap in a race moves it, 1x below) */
uint32_t hudBackground = 0x101010FF;

void gpu_reset(void)
{
    memset(&g, 0, sizeof(g));
    g.areaX1 = 1023;
    g.areaY1 = 511;
    g.dispW = 320;
    g.dispH = 240;
    GpuInit();
}

static void ApplyArea(void)
{
    GpuSetDrawArea(g.areaX0, g.areaY0, g.areaX1 - g.areaX0 + 1, g.areaY1 - g.areaY0 + 1, g.offX, g.offY);
}

static int SignExtend11(uint32_t v) { return (int)((int32_t)(v << 21) >> 21); }

static void State(GpuDrawState *s, int textured, int raw, int semi, uint32_t page, uint32_t clut)
{
    memset(s, 0, sizeof(*s));
    s->textured = textured;
    s->raw = raw;
    s->semi = semi ? (int)((page >> 5) & 3) : -1;
    s->depth = (int)((page >> 7) & 3);
    if (s->depth == 3) {
        s->depth = 2;
    }
    s->pageX = (int)(page & 15) * 64;
    s->pageY = (int)((page >> 4) & 1) * 256;
    s->clutX = (int)(clut & 0x3F) * 16;
    s->clutY = (int)((clut >> 6) & 0x1FF);
    s->windowMaskX = g.winMaskX;
    s->windowMaskY = g.winMaskY;
    s->windowOffsetX = g.winOffX;
    s->windowOffsetY = g.winOffY;
    s->dither = g.dither;
}

/* (stereo) the drawn vertices' depths, for the plane that follows the scene */
static uint32_t depthHist[256];
static int gpuDepthWalk = 1;
static int flatPrimitive;   /* a sprite: the HUD, in the scene's own table. Its corner can land on a 3D vertex's spot: no depth */
static int walkIndex;
static uint32_t walkPrims[8];   /* (gpu_dma_linked) this table gets depths */
static float stereoPlaneNow = 1000.0f;
void N3dsStereoPlane(float plane);

static void Vertex(GpuVertex *v, uint32_t xy, uint32_t colour, uint32_t uv)
{
    v->noDepth = v->backFacing = v->exactDepth = 0;
    v->x = (float)(SignExtend11(xy) + g.offX);
    v->y = (float)(SignExtend11(xy >> 16) + g.offY);
    v->w = 0;   /* no depth: on the screen's plane (2D, the HUD) */
    if (gtePrecision && gpuDepthWalk && !flatPrimitive) {
        int mixed = 0, z = GteDepthAt(xy, &mixed);
        if (z > 0) {
            v->w = (float)z;
            v->exactDepth = !mixed;
            depthHist[z >> 8]++;
        }
    }
    v->r = (uint8_t)colour;
    v->g = (uint8_t)(colour >> 8);
    v->b = (uint8_t)(colour >> 16);
    v->a = 255;
    v->u = (float)(uv & 0xFF);
    v->v = (float)((uv >> 8) & 0xFF);
}

/* The race HUD on the 3DS's screens ------------------------------------------------------------------------------ */

/* The HUD is the end of the scene's own table: opaque textured sprites in the picture's corners (and the needle, a flat
   polygon, after its dial). Each corner's group moves as one. A race is known by the dial of the picture before. */
enum { HUD_NONE, HUD_RANK, HUD_TIMES, HUD_MAP, HUD_SPEED };
static int hudGroup;                       /* the group of the primitive being drawn */
static int dialSeen, trackAge = 99, dialAge = 99;

static int HudGroup(int x, int y)
{
    if (x < 96) return y < 64 ? HUD_RANK : y >= 160 ? HUD_MAP : HUD_NONE;
    if (x >= 224) return y < 96 ? HUD_TIMES : y >= 140 ? HUD_SPEED : HUD_NONE;
    return HUD_NONE;
}

static void Draw(const GpuDrawState *s, const GpuVertex *v, int count)
{
    /* from (fromX, fromY) in the game's picture to (x, y) on the bottom screen, scale times as big */
    static const struct Place { float fromX, fromY, x, y, scale; } places[2][5] = {
        {{0}, {0}, {230, 14, 231, 8, 1}, {8, 174, 14, -20, 2}, {0}},          /* (2026-12-21: times at 1x, both groups at the top) */
        {{0}, {0}, {230, 14, 8, 8, 1}, {8, 174, -6, 62, 2}, {224, 140, 216, 8, 1}}};   /* (speedometer 1x, the original size, 2026-12-21) */
    GpuVertex moved[6];
    const GpuVertex *out = v;
    if (hudGroup) {
        psxHudPacket = 1;
        if (hudBelow && (hudGroup == HUD_TIMES || hudGroup == HUD_MAP || (hudGroup == HUD_SPEED && hudSpeedBelow))) {
            const struct Place *p = &places[hudSpeedBelow != 0][hudGroup];
            psxHudLayer = 1;
            for (int i = 0; i < count; i++) {
                moved[i] = v[i];
                moved[i].x = (v[i].x - (float)g.offX - p->fromX) * p->scale + p->x + (float)g.offX;
                moved[i].y = (v[i].y - (float)g.offY - p->fromY) * p->scale + p->y + (float)g.offY;
            }
            out = moved;
        } else if (gpuWideNow) {
            psxHudShift = hudGroup == HUD_RANK || hudGroup == HUD_MAP ? -40 : 40;
        }
    }
#ifdef __3DS__
    GpuTriangles(s, out, count);
#else
    GpuTriangles(s, v, count);
    {
        extern int previewOn;
        extern void PreviewTriangles(const GpuDrawState *, const GpuVertex *, int, int, int, int, int, int);
        if (previewOn) {
            int oy = g.areaY0 >= 240 ? 240 : 0, x0 = g.areaX0, x1 = g.areaX1 + 1;
            GpuVertex r[6];
            for (int i = 0; i < count; i++) r[i] = out[i], r[i].y -= (float)oy, r[i].x += (float)psxHudShift;
            if (gpuWideNow && x0 == 0 && x1 == 320) x0 = -40, x1 = 360;
            PreviewTriangles(s, r, count, psxHudLayer, x0, psxHudLayer ? 0 : g.areaY0 - oy, x1, psxHudLayer ? 240 : g.areaY1 + 1 - oy);
        }
    }
#endif
    psxHudLayer = psxHudPacket = psxHudShift = 0;
}

static int PolygonWords(uint32_t c)
{
    int verts = (c & 8) ? 4 : 3, tex = (c & 4) != 0, gour = (c & 0x10) != 0;
    return 1 + verts * (1 + tex) + (gour ? verts - 1 : 0);
}

unsigned depthPolygons[2];   /* (the profile) without and with exact depths */

static void Polygon(const uint32_t *w)
{
    uint32_t c = w[0] >> 24;
    int verts = (c & 8) ? 4 : 3, tex = (c & 4) != 0, gour = (c & 0x10) != 0;
    GpuVertex v[4];
    uint32_t clut = 0, page = g.texpage;
    int i = 1;
    uint32_t colour = w[0];
    for (int k = 0; k < verts; k++) {
        if (k > 0 && gour) {
            colour = w[i++];
        }
        uint32_t xy = w[i++], uv = 0;
        if (tex) {
            uv = w[i++];
            if (k == 0) {
                clut = uv >> 16;
            } else if (k == 1) {
                page = (g.texpage & ~0x1FFu) | ((uv >> 16) & 0x1FF);
                g.texpage = page;
            }
        }
        Vertex(&v[k], xy, colour, uv);
    }
    GpuDrawState s;
    State(&s, tex, tex && (c & 1), (c & 2) != 0, page, clut);
    if (!gour) {
        s.dither = 0;
    }
    if (gtePrecision) {   /* (stereo) depth only when every corner has one */
        int all = 1;
        for (int k = 0; k < verts; k++) all &= v[k].w > 0;
        if (!all) for (int k = 0; k < verts; k++) v[k].w = 0;
        for (int k = 0; k < verts; k++) all &= v[k].exactDepth;
        for (int k = 0; k < verts; k++) v[k].exactDepth = (uint8_t)all;   /* (the texture in perspective: all corners or none) */
        depthPolygons[all]++;
#ifndef __3DS__
        {   /* (Mac test: R4_EYE=pixels draws one eye's picture, as gpu_3ds_r4.inc's Put and the shader shift it) */
            static float eye = 1e9f;
            if (eye == 1e9f) eye = getenv("R4_EYE") ? (float)atof(getenv("R4_EYE")) : 0.0f;
            float plane = stereoPlaneNow < 64.0f ? 64.0f : stereoPlaneNow;
            if (all && eye != 0.0f) for (int k = 0; k < verts; k++) {
                float f = 1.0f - plane / v[k].w;
                v[k].x += f < 0.0f ? 0.0f : eye * f;
            }
        }
#endif
    }
    /* the needle: the one flat polygon after the dial */
    hudGroup = raceHudNow && gpuDepthWalk && dialSeen && !tex ? HudGroup((int)v[0].x - g.offX, (int)v[0].y - g.offY) : HUD_NONE;
    if (verts == 4) {   /* both triangles in one call: one texture lookup, one draw record */
        GpuVertex t[6] = {v[0], v[1], v[2], v[1], v[2], v[3]};
        Draw(&s, t, 6);
    } else {
        Draw(&s, v, 3);
    }
    hudGroup = HUD_NONE;
    gpu_primitives++;
}

static void Rectangle(const uint32_t *w)
{
    uint32_t c = w[0] >> 24;
    int tex = (c & 4) != 0, size = (c >> 3) & 3, i = 1;
    uint32_t xy = w[i++], uv = tex ? w[i++] : 0;
    int width, height;
    if (size == 0) {
        width = (int)(w[i] & 0x3FF);
        height = (int)((w[i] >> 16) & 0x1FF);
    } else {
        width = height = size == 1 ? 1 : size == 2 ? 8 : 16;
    }
    GpuVertex v[4];
    flatPrimitive = 1;
    for (int k = 0; k < 4; k++) {
        Vertex(&v[k], xy, w[0], uv);
    }
    flatPrimitive = 0;
    v[1].x += (float)width;
    v[3].x += (float)width;
    v[2].y += (float)height;
    v[3].y += (float)height;
    v[1].u += (float)width;
    v[3].u += (float)width;
    v[2].v += (float)height;
    v[3].v += (float)height;
    GpuDrawState s;
    State(&s, tex, tex && (c & 1), (c & 2) != 0, g.texpage, uv >> 16);
    s.dither = 0;
    if (gpuDepthWalk && tex && !(c & 2)) {
        int x = (int)v[0].x - g.offX, y = (int)v[0].y - g.offY;
        if (x >= 224 && y >= 140 && width >= 64 && height >= 48) {
            dialSeen = 1;
        }
        hudGroup = raceHudNow ? HudGroup(x, y) : HUD_NONE;
    }
    GpuVertex t[6] = {v[0], v[1], v[2], v[1], v[2], v[3]};
    if (gpuWideNow && !tex && width >= 320 && v[0].x <= (float)g.offX) {   /* (a fade: the sides too) */
        t[0].x -= 40, t[2].x -= 40, t[4].x -= 40, t[1].x += 40, t[3].x += 40, t[5].x += 40;
    }
    Draw(&s, t, 6);
    hudGroup = HUD_NONE;
    gpu_primitives++;
    if (g.depth24 && !tex && !(c & 2)) {
        /* a 24-bit picture (the movies) is shown from video memory, where the 3DS's GPU does not draw: the black
           rectangle that clears a frame's letterbox goes there too */
        uint16_t colour = (uint16_t)(((w[0] >> 3) & 31) | ((w[0] >> 11) & 31) << 5 | ((w[0] >> 19) & 31) << 10);
        int x0 = (int)v[0].x, y0 = (int)v[0].y, x1 = x0 + width, y1 = y0 + height;
        if (x0 < g.areaX0) x0 = g.areaX0;
        if (y0 < g.areaY0) y0 = g.areaY0;
        if (x1 > g.areaX1 + 1) x1 = g.areaX1 + 1;
        if (y1 > g.areaY1 + 1) y1 = g.areaY1 + 1;
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                psxVram[y & 511][x & 1023] = colour;
            }
        }
    }
}

static void Line(const uint32_t *w, int words)
{
    uint32_t c = w[0] >> 24;
    int gour = (c & 0x10) != 0;
    GpuDrawState s;
    State(&s, 0, 0, (c & 2) != 0, g.texpage, 0);
    GpuVertex a, b;
    int i = 1;
    uint32_t colour = w[0];
    Vertex(&a, w[i++], colour, 0);
    while (i < words) {
        if (gour) {
            colour = w[i++];
        }
        if (i >= words) {
            break;
        }
        Vertex(&b, w[i++], colour, 0);
        GpuLine(&s, &a, &b);
        a = b;
    }
    gpu_primitives++;
}

static void Environment(uint32_t w)
{
    switch (w >> 24) {
    case 0xE1:
        g.texpage = w & 0x3FFF;
        g.dither = (w >> 9) & 1;
        break;
    case 0xE2:
        g.winMaskX = (int)(w & 31);
        g.winMaskY = (int)((w >> 5) & 31);
        g.winOffX = (int)((w >> 10) & 31);
        g.winOffY = (int)((w >> 15) & 31);
        break;
    case 0xE3:
        g.areaX0 = (int)(w & 0x3FF);
        g.areaY0 = (int)((w >> 10) & 0x1FF);
        ApplyArea();
        break;
    case 0xE4:
        g.areaX1 = (int)(w & 0x3FF);
        g.areaY1 = (int)((w >> 10) & 0x1FF);
        ApplyArea();
        break;
    case 0xE5:
        g.offX = SignExtend11(w);
        g.offY = SignExtend11(w >> 11);
        ApplyArea();
        break;
    case 0xE6:
        g.maskSet = w & 1;
        g.maskCheck = (w >> 1) & 1;
        break;
    }
}

static void Execute(const uint32_t *w, int words)
{
    uint32_t c = w[0] >> 24;
    if (c >= 0x20 && c < 0x40) {
        Polygon(w);
    } else if (c >= 0x40 && c < 0x60) {
        Line(w, words);
    } else if (c >= 0x60 && c < 0x80) {
        Rectangle(w);
    } else if (c == 0x02) {
        int x = (int)(w[1] & 0x3F0), y = (int)((w[1] >> 16) & 0x1FF);
        int width = (int)(((w[2] & 0x3FF) + 15) & ~15), height = (int)((w[2] >> 16) & 0x1FF);
        GpuFill(x, y, width, height, (uint8_t)w[0], (uint8_t)(w[0] >> 8), (uint8_t)(w[0] >> 16));
    } else if (c >= 0xE1 && c <= 0xE6) {
        Environment(w[0]);
    } else if (c == 0x80) {   /* VRAM to VRAM */
        int sx = (int)(w[1] & 0x3FF), sy = (int)((w[1] >> 16) & 0x1FF);
        int dx = (int)(w[2] & 0x3FF), dy = (int)((w[2] >> 16) & 0x1FF);
        int ww = (int)(((w[3] - 1) & 0x3FF) + 1), hh = (int)((((w[3] >> 16) - 1) & 0x1FF) + 1);
        for (int y = 0; y < hh; y++) {
            for (int x = 0; x < ww; x++) {
                psxVram[(dy + y) & 511][(dx + x) & 1023] = psxVram[(sy + y) & 511][(sx + x) & 1023];
            }
        }
        GpuVramChanged(dx, dy, ww, hh);
    } else if (c == 0xA0 || c == 0xC0) {
        g.xX = (int)(w[1] & 0x3FF);
        g.xY = (int)((w[1] >> 16) & 0x1FF);
        g.xW = (int)(((w[2] - 1) & 0x3FF) + 1);
        g.xH = (int)((((w[2] >> 16) - 1) & 0x1FF) + 1);
        g.xI = 0;
        xferCol = xferRow = 0;
        g.xferMode = c == 0xA0 ? 1 : 2;
        if (hle_trace > 2) guest_log("gpu: %s %d,%d %dx%d", c == 0xA0 ? "load" : "store", g.xX, g.xY, g.xW, g.xH);
    }
}

static int CommandWords(uint32_t c)
{
    if (c >= 0x20 && c < 0x40) return PolygonWords(c);
    if (c >= 0x40 && c < 0x60) return (c & 8) ? 256 : ((c & 0x10) ? 4 : 3);
    if (c >= 0x60 && c < 0x80) return 2 + ((c & 4) ? 1 : 0) + (((c >> 3) & 3) == 0 ? 1 : 0);
    if (c == 0x02) return 3;
    if (c == 0x80) return 4;
    if (c == 0xA0 || c == 0xC0) return 3;
    return 1;
}

/* (xferCol, xferRow: the next pixel of the current VRAM transfer) */

static void VramWrite(uint32_t word)
{
    for (int h = 0; h < 2 && g.xferMode == 1; h++) {
        psxVram[(g.xY + xferRow) & 511][(g.xX + xferCol) & 1023] = (uint16_t)(word >> (16 * h));
        if (++xferCol == g.xW) {
            xferCol = 0;
            if (++xferRow == g.xH) {
                GpuVramChanged(g.xX, g.xY, g.xW, g.xH);
                gpuShow24Dirty = 1;
                g.xferMode = 0;
            }
        }
    }
}

uint32_t gpu_read(void)
{
    uint32_t out = 0;
    for (int h = 0; h < 2 && g.xferMode == 2; h++) {
        int x = g.xX + g.xI % g.xW, y = g.xY + g.xI / g.xW;
        out |= (uint32_t)psxVram[y & 511][x & 1023] << (16 * h);
        if (++g.xI >= g.xW * g.xH) {
            g.xferMode = 0;
        }
    }
    return out;
}

void gpu_gp0(uint32_t word)
{
    if (g.xferMode == 1) {
        VramWrite(word);
        return;
    }
    if (g.have == 0) {
        g.need = CommandWords(word >> 24);
        g.polyline = (word >> 24) >= 0x48 && (word >> 24) < 0x60 && ((word >> 24) & 8);
    }
    if (g.polyline && g.have >= 3 && (word & 0xF000F000u) == 0x50005000u) {
        Execute(g.cmd, g.have);
        g.have = 0;
        return;
    }
    if (g.have < 64) {
        g.cmd[g.have] = word;
    }
    g.have++;
    if (g.have >= g.need) {
        Execute(g.cmd, g.have);
        g.have = 0;
    }
}

void gpu_gp1(uint32_t w)
{
    switch (w >> 24) {
    case 0x00:
        g.have = 0;
        g.xferMode = 0;
        g.enabled = 0;
        break;
    case 0x01:
        g.have = 0;
        break;
    case 0x03:
        g.enabled = !(w & 1);
        break;
    case 0x05:
        g.dispX = (int)(w & 0x3FE);
        g.dispY = (int)((w >> 10) & 0x1FF);
        break;
    case 0x06:
        g.hrange = w & 0xFFFFFF;
        break;
    case 0x07:
        g.vrange = w & 0xFFFFF;
        break;
    case 0x08: {
        static const int widths[4] = {256, 320, 512, 640};
        g.mode = w & 0xFF;
        g.dispW = (w & 0x40) ? 368 : widths[w & 3];
        g.dispH = (w & 4) && (w & 0x20) ? 480 : 240;
        g.depth24 = (w >> 4) & 1;
        break;
    }
    default:
        break;
    }
}

uint32_t gpu_status(void)
{
    /* ready for commands, VRAM reads and DMA; the odd/even line bit alternates per field */
    return 0x1C000000u | ((uint32_t)(field_count & 1) << 31) | (g.enabled ? 0 : 0x00800000u) |
           ((uint32_t)g.depth24 << 21);
}

/* (stereo) depth only in the big ordering tables (the scene): the HUD's small tables have GTE-drawn gauges whose
   depths would move with the following plane every frame. Tables are counted per picture (reset at VSync(0)). */

void gpu_new_picture(void)
{
    trackAge = trackDrawn ? 0 : trackAge + 1;
    dialAge = dialSeen ? 0 : dialAge + 1;
    trackDrawn = dialSeen = 0;
    raceHudNow = dialAge < 3 && trackAge < 3;
    gpuWideNow = hudWide && raceHudNow;   /* (races only: menus with the track behind them stay 4:3 like the 2D ones, 2026-12-21) */
#ifndef __3DS__
    { extern void PreviewNewPicture(void); PreviewNewPicture(); }
#endif
    walkIndex = 0;
}

void gpu_dma_linked(uint32_t addr)
{
    uint64_t t0 = host_ticks();
    int w = walkIndex < 8 ? walkIndex : 7;
    uint64_t prims0 = gpu_primitives;
    {   /* only the biggest table of the last picture (the scene; the HUD and the mirror are a second, smaller one) */
        int biggest = 0;
        for (int k = 1; k < 8; k++) if (walkPrims[k] > walkPrims[biggest]) biggest = k;
        gpuDepthWalk = w == biggest && walkPrims[w] >= 150;
    }
    int guard = 0;
    addr &= 0x1FFFFC;
#ifndef __3DS__
    extern uint64_t field_count;
    static int dumpField = -1;
    if (dumpField < 0) dumpField = getenv("R4_DUMPOT") ? atoi(getenv("R4_DUMPOT")) : 0;   /* (Mac test: packets of 2 fields) */
    int dump = dumpField && field_count >= (uint64_t)dumpField && field_count < (uint64_t)dumpField + 2;
    if (dump) fprintf(stderr, "walk %d field %llu\n", walkIndex, (unsigned long long)field_count);
#endif
    for (;;) {
        uint32_t header = LW(addr);
        int words = (int)(header >> 24);
#ifndef __3DS__
        if (dump && words) {
            fprintf(stderr, "ot %06x:", addr);
            for (int i = 0; i < words && i < 16; i++) fprintf(stderr, " %08x", LW(addr + 4u + 4u * (uint32_t)i));
            fputc('\n', stderr);
        }
#endif
        int i = 0;
        if (!g.have && addr + 4u + 4u * (uint32_t)words <= 0x200000u) {
            /* whole commands straight from memory; what is left (lines of many points, uploads) word by word */
            const uint32_t *p = (const uint32_t *)G2H(addr + 4u);
            while (i < words && g.xferMode != 1) {
                uint32_t c = p[i] >> 24;
                int need = CommandWords(c);
                if (i + need > words || (c >= 0x48 && c < 0x60 && (c & 8))) {
                    break;
                }
                g.polyline = 0;
                Execute(p + i, need);
                i += need;
            }
        }
        for (; i < words; i++) {
            gpu_gp0(LW(addr + 4u + 4u * (uint32_t)i));
        }
        if (g.have && words) {
            g.have = 0;   /* a packet's words never carry over to the next */
        }
        if ((header & 0x800000u) || ++guard > 1000000) {
            break;
        }
        addr = header & 0x1FFFFC;
    }
    prof_ticks[PROF_OT] += host_ticks() - t0;
    walkPrims[w] = (uint32_t)(gpu_primitives - prims0);
    walkIndex++;
    if (gtePrecision) {
        /* the plane: the nearest few per cent of what was drawn sit on the screen, the rest behind (smoothed) */
        uint32_t total = 0, run = 0;
        for (int i = 0; i < 256; i++) total += depthHist[i];
        if (total > 200) {
            int i = 0;
            for (; i < 256 && run < total / 50; i++) run += depthHist[i];
            float target = (float)(i * 256);
            stereoPlaneNow += (target - stereoPlaneNow) * 0.15f;
            N3dsStereoPlane(stereoPlaneNow);
        }
        memset(depthHist, 0, sizeof(depthHist));
    }
}

void gpu_dma_block(uint32_t addr, uint32_t words, int to_gpu)
{
    for (uint32_t i = 0; i < words; i++) {
        if (to_gpu && g.xferMode == 1 && xferCol == 0 && !(g.xW & 1) && g.xX + g.xW <= 1024 && xferRow + 1 < g.xH &&
            words - i >= (uint32_t)g.xW / 2) {   /* a whole row but the last: copied at once (the movies' strips) */
            memcpy(&psxVram[(g.xY + xferRow) & 511][g.xX], G2H(addr + 4 * i), (size_t)g.xW * 2);
            xferRow++;
            i += (uint32_t)g.xW / 2 - 1;
            continue;
        }
        if (to_gpu) {
            gpu_gp0(LW(addr + 4 * i));
        } else {
            SW(addr + 4 * i, gpu_read());
        }
    }
}

void gpu_field(void)
{
    if (g.enabled) {
        gpuShow24 = g.depth24;
        GpuPresent(g.dispX, g.dispY, g.dispW, g.dispH);
    }
    host_present(&psxVram[0][0], VRAM_STRIDE, g.dispX, g.dispY, g.dispW, g.dispH, g.depth24 || !g.enabled ? -1 : 0);
}

static void WritePpm(const char *path, int x0, int y0, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint16_t c = psxVram[(y0 + y) & 511][(x0 + x) & 1023];
            uint8_t rgb[3] = {(uint8_t)((c & 31) << 3), (uint8_t)(((c >> 5) & 31) << 3), (uint8_t)(((c >> 10) & 31) << 3)};
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
}

void gpu_dump_vram(const char *path) { WritePpm(path, 0, 0, 1024, 512); }
void gpu_dump_display(const char *path)
{
    if (!g.depth24) {
        WritePpm(path, g.dispX, g.dispY, g.dispW, g.dispH);
        return;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", g.dispW, g.dispH);
    for (int y = 0; y < g.dispH; y++) {
        const uint16_t *row = psxVram[(g.dispY + y) & 511];
        for (int x = 0; x < g.dispW; x++) {
            int b = x * 3;
            uint8_t rgb[3];
            for (int k = 0; k < 3; k++, b++) {
                uint16_t h = row[(g.dispX + b / 2) & 1023];
                rgb[k] = (uint8_t)(b & 1 ? h >> 8 : h);
            }
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
}
