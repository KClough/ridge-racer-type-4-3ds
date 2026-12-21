/* Mac test: the 3DS's two screens as gpu_3ds_r4.inc would show them (widescreen, the race HUD moved), drawn in
   software beside the normal picture. R4_WIDE=1 turns it on; R4_SPEEDLOW=1 puts the speedometer below. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "psx/gpu.h"
#include "../hud.h"

extern uint16_t psxVram[512][1024];
typedef struct { int w; uint8_t p[240][400][3]; } Picture;
static Picture now[2] = {{400, {{{0}}}}, {320, {{{0}}}}}, done[2];
static int drawn;

static float Edge(const GpuVertex *a, const GpuVertex *b, float x, float y)
{
    return (b->x - a->x) * (y - a->y) - (b->y - a->y) * (x - a->x);
}

/* v: relative to the picture's corner; x0..x1, y0..y1 the clip */
void PreviewTriangles(const GpuDrawState *s, const GpuVertex *v, int count, int below, int x0, int y0, int x1, int y1)
{
    extern int PreviewWanted(void);
    if (!PreviewWanted()) return;
    Picture *o = &now[below];
    int left = below ? 0 : 40;
    drawn++;
    for (; count >= 3; count -= 3, v += 3) {
        float area = Edge(&v[0], &v[1], v[2].x, v[2].y);
        if (area == 0) continue;
        float lx = fminf(v[0].x, fminf(v[1].x, v[2].x)), hx = fmaxf(v[0].x, fmaxf(v[1].x, v[2].x));
        float ly = fminf(v[0].y, fminf(v[1].y, v[2].y)), hy = fmaxf(v[0].y, fmaxf(v[1].y, v[2].y));
        int bx = (int)fmaxf(floorf(lx), (float)(x0 < -left ? -left : x0)), by = (int)fmaxf(floorf(ly), (float)(y0 < 0 ? 0 : y0));
        for (int y = by; y < y1 && y < 240 && y <= hy; y++) for (int x = bx; x < x1 && x + left < o->w && x <= hx; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float a = Edge(&v[1], &v[2], px, py) / area, b = Edge(&v[2], &v[0], px, py) / area, c = 1 - a - b;
            if (a < 0 || b < 0 || c < 0) continue;
            float k[3] = {a * v[0].r + b * v[1].r + c * v[2].r, a * v[0].g + b * v[1].g + c * v[2].g, a * v[0].b + b * v[1].b + c * v[2].b};
            int semi = s->semi >= 0;
            if (s->textured) {
                unsigned u = (unsigned)(int)(a * v[0].u + b * v[1].u + c * v[2].u) & 255, t = (unsigned)(int)(a * v[0].v + b * v[1].v + c * v[2].v) & 255;
                u = (u & ~((unsigned)s->windowMaskX * 8)) | ((unsigned)(s->windowOffsetX & s->windowMaskX) * 8);
                t = (t & ~((unsigned)s->windowMaskY * 8)) | ((unsigned)(s->windowOffsetY & s->windowMaskY) * 8);
                const uint16_t *row = psxVram[((unsigned)s->pageY + t) & 511], *clut = psxVram[s->clutY & 511];
                uint16_t texel = s->depth == 0 ? clut[(s->clutX + ((row[(s->pageX + (int)(u >> 2)) & 1023] >> ((u & 3) * 4)) & 15)) & 1023]
                               : s->depth == 1 ? clut[(s->clutX + ((row[(s->pageX + (int)(u >> 1)) & 1023] >> ((u & 1) * 8)) & 255)) & 1023]
                               : row[(s->pageX + (int)u) & 1023];
                if (!texel) continue;
                semi = semi && (texel & 0x8000);
                for (int i = 0; i < 3; i++) {
                    float e = (float)((texel >> (5 * i)) & 31) * 8.2258f;
                    k[i] = s->raw ? e : e * k[i] / 128.0f;
                }
            }
            uint8_t *d = o->p[y][x + left];
            for (int i = 0; i < 3; i++) {
                float f = k[i];
                if (semi) f = s->semi == 0 ? (d[i] + f) / 2 : s->semi == 1 ? d[i] + f : s->semi == 2 ? d[i] - f : d[i] + f / 4;
                d[i] = (uint8_t)(f < 0 ? 0 : f > 255 ? 255 : f);
            }
        }
    }
}

void PreviewNewPicture(void)
{
    if (!drawn) return;
    memcpy(done, now, sizeof(done));
    for (int y = 0; y < 240; y++) {
        memset(now[0].p[y], 0, sizeof(now[0].p[y]));
        for (int x = 0; x < 320; x++) for (int i = 0; i < 3; i++) now[1].p[y][x][i] = (uint8_t)(hudBackground >> (24 - 8 * i));
    }
    drawn = 0;
}

void PreviewDump(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n720 240\n255\n");
    for (int y = 0; y < 240; y++) { fwrite(done[0].p[y], 3, 400, f); fwrite(done[1].p[y], 3, 320, f); }
    fclose(f);
}
