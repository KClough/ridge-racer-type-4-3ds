/* R4 native's copy of the WipEout XL rewrite's citro3d backend (n3ds/gpu_3ds.c), changed for R4: a buffer keeps
   its real size and is scaled onto the screen (320x480 interlaced menus at half height, 512/640-wide modes into 320
   columns), and a buffer is resized in place when the game changes mode.

   WipEout XL rewrite, Nintendo 3DS: the PlayStation's GPU (platform/psx/gpu.h) on the 3DS's GPU (citro3d).

   What the game does with video memory decides the design (measured with the software renderer, 2026-12-14): it
   draws its pictures into two buffers (320x240 at 0,0 and 0,256) and never reads back or textures from what it drew
   there; textures, palettes and the rare loading-screen pictures are written by the CPU (LoadImage), and fills
   clear areas.

   - Each picture buffer is a render target the size and orientation of the top screen; the console's 320 columns go
     in the middle of its 400. Presenting a buffer is citro3d's display transfer of its target to the screen.
   - Textures are the console's pages decoded through their palettes on the CPU into 256x256 RGBA5551 textures (the
     texture window baked in), cached by page, palette, depth, window and variant, dropped when the CPU writes video
     memory under them. Texel alpha: 0 for the transparent 0x0000. A semi-transparent textured primitive is drawn in
     two passes, its opaque texels (variant 1) and then its semi-transparent ones (variant 2) with the blend.
   - Fills write psxVram too (the CPU's copy, which textures come from) and clear the target where they cover it.
     Pictures the CPU writes into a buffer go to the target through a staging texture.
   - The frame's draws are recorded and replayed at the present inside one citro3d frame (as the WipEout 1 port does;
     stereo is a second replay with each vertex shifted by its depth, and the replay can move to another core).
   - A race's HUD (libgpu.c's psxHudLayer) goes to the bottom screen: each buffer has a 320x240 target for it beside
     its picture, cleared when the buffer is drawn into, shown with the buffer (sdmc:/3ds/wipeoutxl/hudtop keeps it
     on the top screen).
   - Quality (sdmc:/3ds/r4native/gfx.txt, "<aa> <bilinear>", changed by tapping the bottom screen's upper half:
     left third toggles bilinear, middle perspective, right cycles aa): aa 1 = none, 2 = targets twice as tall in landscape (480 rows, RGBA8) averaged down
     by the display transfer, 4 = 2x2 (RGB565, for video memory); bilinear filters the 3D scene's textures (not the HUD
     or 1:1 sprites), with transparent texels given a neighbour's colour and coordinates on texel centres.
   - Anything else (a drawing area that is not a buffer) is drawn by the software renderer into psxVram (gpu_soft.h),
     as is everything when sdmc:/3ds/wipeoutxl/softgpu exists (to compare). */
#include <citro3d.h>

/* the software renderer, its gpu.h functions under other names */
#define GpuInit SoftInit
#define GpuVramChanged SoftVramChanged
#define GpuSetDrawArea SoftSetDrawArea
#define GpuTriangles SoftTriangles
#define GpuLine SoftLine
#define GpuClearArea SoftClearArea
#define GpuFill SoftFill
#define GpuReadBack SoftReadBack
#define GpuWriteFramebuffer SoftWriteFramebuffer
#define GpuMoveFramebuffer SoftMoveFramebuffer
#define GpuInterpolating SoftInterpolating
#define GpuDisplayShake SoftDisplayShake
#define GpuPresent SoftPresent
#include "gpu_soft.h"
#undef GpuInit
#undef GpuVramChanged
#undef GpuSetDrawArea
#undef GpuTriangles
#undef GpuLine
#undef GpuClearArea
#undef GpuFill
#undef GpuReadBack
#undef GpuWriteFramebuffer
#undef GpuMoveFramebuffer
#undef GpuInterpolating
#undef GpuDisplayShake
#undef GpuPresent

#include "gpu_shbin.h"

#define DISPLAY_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

/* Quality (gfx.txt): anti-aliasing 1, 2 or 4, and bilinear filtering of the scene */
static int aaMode = 2, aaWanted = 2, aaX = 1, aaY = 2;   /* aaX landscape columns, aaY rows, per screen pixel */
static int bilinear = 1;
static int stereoNow;   /* (R4) the 3D slider is up: perspective textures come free with the depths */
static int perspective = 1;        /* textures in perspective, where the GTE's depths are known (gpu.c) */
static u32 TopTransferFlags(void)
{
    return GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
           GX_TRANSFER_IN_FORMAT(aaMode == 4 ? GX_TRANSFER_FMT_RGB565 : GX_TRANSFER_FMT_RGBA8) |
           GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
           GX_TRANSFER_SCALING(aaMode == 4 ? GX_TRANSFER_SCALE_XY : aaMode == 2 ? GX_TRANSFER_SCALE_X : GX_TRANSFER_SCALE_NO);
}

#define VERTS_MAX (3 * 24000)   /* a frame's */
#define CMDS_MAX 8192
/* cached texture blocks by size (16 << class): 7.3 MB of linear memory */
#define CLASSES 5
static int classCount[CLASSES] = {1024, 1024, 512, 96, 32};
#define BLOCKS_MAX (1024 + 1024 + 512 + 96 + 32)
#define HASH_SIZE 2048
#define STAGING_MAX 4
#define BUFFERS_MAX 4
#define LEFT ((SCREEN_W - 320) / 2)

typedef struct {
    float x, y, z;
    float w;                      /* perspective: the depth (1: none, affine) */
    float s, t;
    uint8_t r, g, b, a;
} HwVertex;

typedef struct {
    uint64_t key;      /* 0: free */
    uint32_t used;     /* the last frame that drew with it */
    int16_t next;      /* the hash chain */
    uint8_t cls;
    C3D_Tex tex;
} Block;

enum { KIND_FLAT, KIND_TEXTURED, KIND_RAW, KIND_UPLOAD };

/* a draw of the frame being recorded: vertices [first, first + count); buffer from BUFFERS_MAX on: that buffer's HUD
   (the bottom screen's target, HUD + BUFFERS_MAX) */
#define HUD(buffer) ((buffer) + BUFFERS_MAX)
#define HUD_BACKGROUND 0x000042FF   /* (RGBA) the menus' and loading screens' dark blue, 0,0,66 */
typedef struct {
    uint8_t buffer, kind, semi;   /* semi: -1 (255) opaque, 0-3 the console's modes */
    uint8_t twoPass;              /* textured semi: opaque texels then the blended ones */
    uint8_t filter;               /* bilinear */
    C3D_Tex *tex, *tex2;          /* (twoPass: tex the opaque texels', tex2 the semi-transparent ones') */
    int16_t sx0, sy0, sx1, sy1;   /* scissor, screen pixels (landscape) */
    uint32_t first, count;
} Cmd;

typedef struct {
    int x, y, w, h;               /* the area of video memory */
    float sx, sy;                 /* (R4) screen pixels per video memory pixel */
    C3D_RenderTarget *target[2];  /* left eye, right eye (made and used on the render thread) */
    int cleared[2];
    C3D_RenderTarget *hud;        /* the race HUD drawn with this picture, for the bottom screen (render thread) */
} Buffer;

static int soft;                  /* everything in software */
static DVLB_s *shaderDvlb;
static shaderProgram_s shader;
static int uProjection;
static C3D_AttrInfo attrInfo;
static C3D_Mtx projection, projectionBottom;
static int hudBottom;             /* the race HUD on the bottom screen */
#include "../hud.h"
static int putHud;                /* Put: a HUD vertex (bottom screen: no margin, no depth) */
static float putShift;            /* Put: columns added (the speedometer's move) */
static int recordFilter;          /* NewCmd: the draw is filtered */
/* Frames in flight: the one being recorded, the one the render thread replays, the one the GPU draws. */
#define SLOTS 3
static HwVertex *vbos[SLOTS];
static Cmd cmdStore[SLOTS][CMDS_MAX];
static int slot;                  /* being recorded */
static HwVertex *vbo;             /* ... its vertices */
static Cmd *cmds;                 /* ... and draws */
static uint32_t vertsLen;
static int cmdsLen;

/* what the render thread is handed */
typedef struct {
    const Cmd *cmds;
    int cmdsLen;
    HwVertex *vbo;
    int buffers;                  /* buffers in use (their targets are made on the render thread) */
    int shown;
    float eye;                    /* stereo: pixels of shift at factor 1 (0: 2D) */
    uint32_t bottom;              /* the bottom screen's background (RGBA) */
} Frame;
static uint32_t bottomWanted;     /* N3dsBottomColour's for the frame being built (0: HUD_BACKGROUND) */
static int titleSeen;             /* until the title screen, the bottom screen stays black */
static Frame posted;
double n3dsTimeWaitRender;        /* seconds the main thread waited for the render thread (the profile) */
static Thread renderThread;
static LightEvent renderWork, renderDone;
static volatile int renderBusy, renderQuit;
double n3dsTimeRender;            /* seconds the render thread spent (the profile) */
double n3dsTimeGpuWait, n3dsTimeDrawing;   /* of it, waiting for the GPU; and the GPU's own time */
/* 60 fps study: worst frame per profile window (render thread, GPU), frames drawn, of them stereo, slider sum, aa mode */
double n3dsRenderMax, n3dsGpuMax, n3dsSliderSum; unsigned n3dsSliderN, n3dsFrames, n3dsStereoFrames; int n3dsAaNow(void);

/* Stereo: a vertex's factor is 1 - STEREO_PLANE / depth (0 at the screen's plane, the HUD's); the slider gives up to
   STEREO_PIXELS of shift each side at factor 1. */
#define STEREO_PIXELS 10.0f
static float stereoPlane = 1000.0f;   /* (the ship's depth, about: it sits on the screen; /3ds/wipeoutxl/stereo_plane.txt overrides) */
extern int gtePrecision;
static Block blocks[BLOCKS_MAX];
static int classFirst[CLASSES], classHand[CLASSES];
static int16_t hashHead[HASH_SIZE];
static C3D_Tex staging[STAGING_MAX];
static uint32_t stagingUsed[STAGING_MAX];
static Buffer buffers[BUFFERS_MAX];
static int buffersLen;
static uint32_t frame = 4;        /* pictures presented (from 4: a block's "used" 0 is long ago) */
static int lastShown = -1;

/* the drawing area: a buffer (and the clip within it), or -1 (software) */
static int areaBuffer = -1;
static int areaX0, areaY0, areaX1, areaY1;
static int hwInterpolating;

static inline uint16_t To5551(uint16_t c, int alpha)
{
    return (uint16_t)((c & 31) << 11 | ((c >> 5) & 31) << 6 | ((c >> 10) & 31) << 1 | (alpha ? 1 : 0));
}

/* Texture blocks ----------------------------------------------------------------------------------------------- */

/* A block: a square of a page's texels (size 16-256, from a 16-texel boundary), decoded through the palette, the texture
   window baked in. variant: 0 all texels but 0x0000, 1 those without the semi-transparency bit, 2 those with it. */
static uint64_t BlockKey(const GpuDrawState *s, int variant, int cls, int bu, int bv)
{
    uint64_t key = 1;
    key |= (uint64_t)(s->depth & 3) << 1;
    key |= (uint64_t)((s->pageX >> 6) & 15) << 3;
    key |= (uint64_t)((s->pageY >> 8) & 1) << 7;
    if (s->depth < 2) {
        key |= (uint64_t)((s->clutX >> 4) & 63) << 8;
        key |= (uint64_t)(s->clutY & 511) << 14;
    }
    key |= (uint64_t)(s->windowMaskX & 31) << 23 | (uint64_t)(s->windowMaskY & 31) << 28;
    key |= (uint64_t)(s->windowOffsetX & 31) << 33 | (uint64_t)(s->windowOffsetY & 31) << 38;
    key |= (uint64_t)variant << 43;
    key |= (uint64_t)cls << 45;
    key |= (uint64_t)((bu >> 4) & 15) << 48 | (uint64_t)((bv >> 4) & 15) << 52;
    return key;
}

static inline uint32_t HashOf(uint64_t key)
{
    key ^= key >> 31;
    key *= 0x9E3779B97F4A7C15ull;
    return (uint32_t)(key >> 40) & (HASH_SIZE - 1);
}

static void Unhash(int id)
{
    int16_t *link = &hashHead[HashOf(blocks[id].key)];
    while (*link >= 0) {
        if (*link == id) {
            *link = blocks[id].next;
            return;
        }
        link = &blocks[*link].next;
    }
}

static uint16_t lin[256 * 256];   /* the block decoded, untiled (bilinear's transparent texels, the upscaled weapon) */

/* Mipmaps (gfx.txt's fifth number): a block's halves and quarters, for what is drawn smaller than its texels. Only two
   levels: a block holds a piece of a page, and smaller ones would mix in its neighbours. A texel is the mean of the opaque
   ones under it, opaque when half of them are. */
static int mipmaps = 1;
static int MipLevels(int cls) { return cls >= 2 ? 2 : cls; }

static void Mipmaps(Block *e, int size)
{
    for (int level = 1, n = size / 2; level <= e->tex.maxLevel; level++, n /= 2) {
        uint16_t *out = C3D_Tex2DGetImagePtr(&e->tex, level, NULL);
        for (int y = 0; y < n; y++) {
            uint32_t yb = (uint32_t)(n - 1 - y);
            uint32_t ty = ((yb >> 3) * (uint32_t)(n >> 3) << 6) | ((yb & 1) << 1) | ((yb & 2) << 2) | ((yb & 4) << 3);
            const uint16_t *a = &lin[2 * y * 2 * n], *b = a + 2 * n;
            uint16_t *half = &lin[y * n];   /* (in place: written behind what is read) */
            for (int x = 0; x < n; x++) {
                uint32_t t[4] = {a[2 * x], a[2 * x + 1], b[2 * x], b[2 * x + 1]}, sum = 0, count = 0;
                for (int k = 0; k < 4; k++) {
                    if (t[k] & 1) {   /* the three colours apart, in one word */
                        sum += (t[k] >> 11) | (t[k] >> 6 & 31) << 10 | (t[k] >> 1 & 31) << 20;
                        count++;
                    }
                }
                uint32_t c = 0;
                if (count) {
                    uint32_t h = count / 2;
                    c = (((sum & 1023) + h) / count) << 11 | (((sum >> 10 & 1023) + h) / count) << 6 |
                        (((sum >> 20) + h) / count) << 1;
                }
                uint16_t texel = (uint16_t)(c | (count >= 2));
                uint32_t m = (uint32_t)x & 7;
                out[ty + ((((uint32_t)x >> 3) << 6) | (m & 1) | ((m & 2) << 1) | ((m & 4) << 2))] = texel;
                half[x] = texel;
            }
        }
    }
}

/* a block decoded into lin, and into e's texture (none: lin only) */
static void Decode(Block *e, int size, const GpuDrawState *s, int variant, int bu, int bv)
{
    uint16_t *out = e ? e->tex.data : NULL;
    unsigned mU = (unsigned)s->windowMaskX * 8, mV = (unsigned)s->windowMaskY * 8;
    unsigned oU = (unsigned)s->windowOffsetX * 8 & mU, oV = (unsigned)s->windowOffsetY * 8 & mV;
    const uint16_t *clut;
    {
        int cx = s->clutX & (VRAM_WIDTH - 1), n = s->depth == 0 ? 16 : 256;
        if (cx + n > VRAM_WIDTH) {
            cx = VRAM_WIDTH - n;
        }
        clut = &psxVram[s->clutY & (VRAM_HEIGHT - 1)][cx];
    }
    for (int y = 0; y < size; y++) {
        unsigned v = (unsigned)(bv + y) & 255, vv = (v & ~mV) | oV;
        const uint16_t *row = psxVram[(s->pageY + vv) & (VRAM_HEIGHT - 1)];
        uint32_t yb = (uint32_t)(size - 1 - y);   /* (rows from the bottom) */
        uint32_t ty = ((yb >> 3) * (uint32_t)(size >> 3) << 6) | ((yb & 1) << 1) | ((yb & 2) << 2) | ((yb & 4) << 3);
        uint16_t *linRow = &lin[y * size];
        for (int x = 0; x < size; x++) {
            unsigned u = (unsigned)(bu + x) & 255, uu = (u & ~mU) | oU;
            uint32_t m = (uint32_t)x & 7;
            uint32_t tx = (((uint32_t)x >> 3) << 6) | (m & 1) | ((m & 2) << 1) | ((m & 4) << 2);
            uint16_t c;
            if (s->depth == 0) {
                c = clut[(row[(s->pageX + (uu >> 2)) & (VRAM_WIDTH - 1)] >> ((uu & 3) * 4)) & 15];
            } else if (s->depth == 1) {
                c = clut[(row[(s->pageX + (uu >> 1)) & (VRAM_WIDTH - 1)] >> ((uu & 1) * 8)) & 255];
            } else {
                c = row[(s->pageX + uu) & (VRAM_WIDTH - 1)];
            }
            int a = c != 0 && (variant == 0 || (variant == 1 ? !(c & 0x8000) : (c & 0x8000)));
            linRow[x] = To5551(c, a);
            if (out) out[ty + tx] = linRow[x];
        }
    }
    if (!out) {
        return;
    }
    if (bilinear) {
        /* a transparent texel takes the colour of an opaque one beside it (filtering blends its colour into the
           edge: black fringes otherwise) */
        for (int y = 0; y < size; y++) {
            uint32_t yb = (uint32_t)(size - 1 - y);
            uint32_t ty = ((yb >> 3) * (uint32_t)(size >> 3) << 6) | ((yb & 1) << 1) | ((yb & 2) << 2) | ((yb & 4) << 3);
            const uint16_t *r = &lin[y * size];
            for (int x = 0; x < size; x++) {
                if (r[x] & 1) {
                    continue;
                }
                uint16_t n = 0;
                if (x > 0 && (r[x - 1] & 1)) n = r[x - 1];
                else if (x + 1 < size && (r[x + 1] & 1)) n = r[x + 1];
                else if (y > 0 && (r[x - size] & 1)) n = r[x - size];
                else if (y + 1 < size && (r[x + size] & 1)) n = r[x + size];
                if (n) {
                    uint32_t m = (uint32_t)x & 7;
                    uint32_t tx = (((uint32_t)x >> 3) << 6) | (m & 1) | ((m & 2) << 1) | ((m & 4) << 2);
                    out[ty + tx] = (uint16_t)(n & ~1);
                }
            }
        }
    }
    Mipmaps(e, size);
    C3D_TexFlush(&e->tex);
}

unsigned n3dsDecodes[CLASSES], n3dsChosen[CLASSES];   /* blocks decoded, and blocks drawn with, by size (the profile) */
static C3D_Tex *BlockFor(const GpuDrawState *s, int variant, int cls, int bu, int bv)
{
    uint64_t key = BlockKey(s, variant, cls, bu, bv);
    uint32_t h = HashOf(key);

    for (int id = hashHead[h]; id >= 0; id = blocks[id].next) {
        if (blocks[id].key == key) {
            blocks[id].used = frame;
            return &blocks[id].tex;
        }
    }
    /* the class's next block not drawn with in the last two frames (round the class) */
    int first = classFirst[cls], n = classCount[cls], id = -1;
    for (int k = 0; k < n; k++) {
        int i = first + (classHand[cls] + k) % n;
        if (blocks[i].used + 3 <= frame) {
            id = i;
            classHand[cls] = (classHand[cls] + k + 1) % n;
            break;
        }
    }
    if (id < 0) {
        static int warned;
        if (!warned++) N3dsTrace("gpu: texture blocks of %d full", 16 << cls);
        return NULL;
    }
    Block *e = &blocks[id];
    if (e->key) {
        Unhash(id);
    }
    e->key = key;
    e->used = frame;
    e->next = hashHead[h];
    hashHead[h] = (int16_t)id;
    Decode(e, 16 << e->cls, s, variant, bu, bv);
    n3dsDecodes[cls]++;
    return &e->tex;
}

/* the CPU wrote video memory: blocks of pages and palettes under it are dropped (kept from reuse until the GPU is past
   them) */
/* whether the CPU's write to video memory touches a block's texels or palette */
static int KeyHit(uint64_t key, int x, int y, int w, int h)
{
    int depth = (int)(key >> 1) & 3;
    int px = (int)((key >> 3) & 15) << 6, py = (int)((key >> 7) & 1) << 8;
    int pw = depth == 0 ? 64 : depth == 1 ? 128 : 256, ph = 256;
    if (!((key >> 23) & 0xFFFFF)) {
        /* no texture window: only the block's own texels (an animated texture written each frame beside it on
           the page left the page's big blocks decoded again every picture) */
        int shift = 2 - depth, size = 16 << ((key >> 45) & 7);
        int bu = (int)((key >> 48) & 15) << 4, bv = (int)((key >> 52) & 15) << 4;
        px += bu >> shift;
        pw = size >> shift;
        py += bv;
        ph = size;
    }
    int hit = x < px + pw && x + w > px && y < py + ph && y + h > py;
    if (!hit && depth < 2) {
        int cx = (int)((key >> 8) & 63) << 4, cy = (int)((key >> 14) & 511);
        int cw = depth == 0 ? 16 : 256;
        hit = x < cx + cw && x + w > cx && y <= cy && y + h > cy;
    }
    return hit;
}

/* The bottom screen's weapon, drawn at three times its texels: its block upscaled with Scale3x (AdvMAME3x: edges
   and diagonals follow the art, every texel one of its own colours: no blur), once per texture, kept in a few
   256x256 textures (192 used) */
#define UP_MAX 8
static struct {
    uint64_t key;
    uint32_t used;
    C3D_Tex tex;
} ups[UP_MAX];
static uint16_t lin3[192 * 192];

static void Scale3x(const uint16_t *in, int size, uint16_t *out)
{
    int w3 = size * 3;
    for (int y = 0; y < size; y++) {
        int ym = y > 0 ? y - 1 : y, yp = y + 1 < size ? y + 1 : y;
        for (int x = 0; x < size; x++) {
            int xm = x > 0 ? x - 1 : x, xp = x + 1 < size ? x + 1 : x;
            uint16_t A = in[ym * size + xm], B = in[ym * size + x], C = in[ym * size + xp];
            uint16_t D = in[y * size + xm], E = in[y * size + x], F = in[y * size + xp];
            uint16_t G = in[yp * size + xm], H = in[yp * size + x], I = in[yp * size + xp];
            uint16_t e[9] = {E, E, E, E, E, E, E, E, E};
            if (B != H && D != F) {
                e[0] = D == B ? D : E;
                e[1] = (D == B && E != C) || (B == F && E != A) ? B : E;
                e[2] = B == F ? F : E;
                e[3] = (D == B && E != G) || (D == H && E != A) ? D : E;
                e[5] = (B == F && E != I) || (H == F && E != C) ? F : E;
                e[6] = D == H ? D : E;
                e[7] = (D == H && E != I) || (H == F && E != G) ? H : E;
                e[8] = H == F ? F : E;
            }
            uint16_t *o = &out[(y * 3) * w3 + x * 3];
            for (int j = 0; j < 3; j++) {
                o[j * w3 + 0] = e[j * 3 + 0];
                o[j * w3 + 1] = e[j * 3 + 1];
                o[j * w3 + 2] = e[j * 3 + 2];
            }
        }
    }
}

static C3D_Tex *UpscaledFor(const GpuDrawState *s, int cls, int bu, int bv)
{
    uint64_t key = BlockKey(s, 0, cls, bu, bv);
    int id = -1;

    for (int i = 0; i < UP_MAX; i++) {
        if (ups[i].key == key) {
            ups[i].used = frame;
            return &ups[i].tex;
        }
    }
    for (int i = 0; i < UP_MAX; i++) {
        if (ups[i].used + 3 <= frame && (id < 0 || ups[i].used < ups[id].used)) {
            id = i;
        }
    }
    if (id < 0) {
        return NULL;
    }
    if (!ups[id].tex.data) {
        if (!C3D_TexInit(&ups[id].tex, 256, 256, GPU_RGBA5551)) {
            return NULL;
        }
        C3D_TexSetFilter(&ups[id].tex, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&ups[id].tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    }
    int size = 16 << cls, w3 = size * 3;
    Decode(NULL, size, s, 0, bu, bv);
    Scale3x(lin, size, lin3);
    uint16_t *out = ups[id].tex.data;
    for (int y = 0; y < w3; y++) {
        uint32_t yb = (uint32_t)(255 - y);   /* (rows from the bottom) */
        uint32_t ty = ((yb >> 3) * 32 << 6) | ((yb & 1) << 1) | ((yb & 2) << 2) | ((yb & 4) << 3);
        for (int x = 0; x < w3; x++) {
            uint32_t m = (uint32_t)x & 7;
            uint32_t tx = (((uint32_t)x >> 3) << 6) | (m & 1) | ((m & 2) << 1) | ((m & 4) << 2);
            out[ty + tx] = lin3[y * w3 + x];
        }
    }
    C3D_TexFlush(&ups[id].tex);
    ups[id].key = key;
    ups[id].used = frame;
    return &ups[id].tex;
}

static void Invalidate(int x, int y, int w, int h)
{
    for (int i = 0; i < BLOCKS_MAX; i++) {
        Block *p = &blocks[i];
        if (p->key && KeyHit(p->key, x, y, w, h)) {
            Unhash(i);
            p->key = 0;   /* (p->used keeps it from reuse until the GPU is past it) */
        }
    }
    for (int i = 0; i < UP_MAX; i++) {
        if (ups[i].key && KeyHit(ups[i].key, x, y, w, h)) {
            ups[i].key = 0;
        }
    }
}

/* every block dropped (bilinear switched: the transparent texels' colours differ) */
static void InvalidateAll(void)
{
    for (int i = 0; i < BLOCKS_MAX; i++) {
        if (blocks[i].key) {
            Unhash(i);
            blocks[i].key = 0;
        }
    }
}

/* The block a primitive's texels are in, and its texture coordinates' origin and size */
static int BlockOf(const GpuVertex *v, int count, int *bu, int *bv)
{
    /* (whole numbers from 0 up here: the packets' bytes, and a sprite's size added) */
    int iu0 = (int)v[0].u, iu1 = iu0, iv0 = (int)v[0].v, iv1 = iv0;
    for (int i = 1; i < count; i++) {
        int u = (int)v[i].u, w = (int)v[i].v;
        iu0 = u < iu0 ? u : iu0, iu1 = u > iu1 ? u : iu1;
        iv0 = w < iv0 ? w : iv0, iv1 = w > iv1 ? w : iv1;
    }
    iu1--, iv1--;
    if (iu1 < iu0) iu1 = iu0;
    if (iv1 < iv0) iv1 = iv0;
    if (iu0 >= 0 && iv0 >= 0 && iu1 < 256 && iv1 < 256) {
        /* the smallest size that holds it, from the 16-texel boundary at or before it (not aligned to its size: one
           across 128 took the whole page), moved back to stay inside the page */
        int span = (iu1 - (iu0 & ~15) > iv1 - (iv0 & ~15) ? iu1 - (iu0 & ~15) : iv1 - (iv0 & ~15)) + 1;
        for (int cls = 0; cls < CLASSES; cls++) {
            int size = 16 << cls;
            if (span <= size) {
                int au = iu0 & ~15, av = iv0 & ~15;
                *bu = au + size > 256 ? 256 - size : au;
                *bv = av + size > 256 ? 256 - size : av;
                n3dsChosen[cls]++;
                return cls;
            }
        }
    }
    n3dsChosen[CLASSES - 1]++;
    *bu = 0, *bv = 0;   /* (beyond the page: wraps, the whole page repeated) */
    return CLASSES - 1;
}

/* Buffers ------------------------------------------------------------------------------------------------------ */

static unsigned sidesDrawn;   /* (R4) buffers whose sides hold a race's widescreen picture */
static int resizeShown;   /* (R4) the display's rectangle sets its buffer's size (not drawing areas inside it) */

static void BufferSize(Buffer *b, int w, int h)
{
    b->w = w > 640 ? 640 : w, b->h = h > 480 ? 480 : h;
    b->sx = b->w > 320 ? 320.0f / (float)b->w : 1.0f;
    b->sy = b->h > 240 ? 240.0f / (float)b->h : 1.0f;
    N3dsTrace("gpu: buffer at %d,%d now %dx%d", b->x, b->y, b->w, b->h);
}

/* the buffer the rectangle starts in */
static int BufferAt(int x, int y, int w, int h)
{
    for (int i = 0; i < buffersLen; i++) {
        Buffer *b = &buffers[i];
        if (resizeShown && x == b->x && y == b->y && w >= 256 && h >= 200 && (w != b->w || h != b->h)) {
            BufferSize(b, w, h);   /* (R4) the same picture in another display mode */
            return i;
        }
        if (x >= b->x && y >= b->y && x < b->x + b->w && y < b->y + b->h) {
            return i;
        }
    }
    return -1;
}

static int BufferNew(int x, int y, int w, int h)
{
    if (buffersLen == BUFFERS_MAX) {
        return -1;
    }
    Buffer *b = &buffers[buffersLen];
    b->x = x, b->y = y;
    BufferSize(b, w, h);
    b->target[0] = b->target[1] = NULL;
    b->hud = NULL;
    b->cleared[0] = b->cleared[1] = 0;
    N3dsTrace("gpu: buffer %d at %d,%d %dx%d", buffersLen, x, y, b->w, b->h);
    return buffersLen++;
}

/* Widescreen (gfx.txt's third number): the game draws its scene 40 columns wider each side (PortScreenMargin: it
   culls and projects for them), drawn across the top screen's whole 400 */
#define WIDE_MARGIN 40
#define wide hudWide

int PortScreenMargin(void)
{
    return wide && !soft ? WIDE_MARGIN : 0;   /* (R4: the culls only; what is drawn there, gpuWideNow) */
}

static int ScreenRect(int buffer, int x, int y, int w, int h, int r[4]);

/* ScreenRect, a rectangle across the whole buffer reaching over the sides too with widescreen (the scene's drawing
   area, its clears) */
static int ScreenRectWide(int buffer, int x, int y, int w, int h, int r[4])
{
    if (!ScreenRect(buffer, x, y, w, h, r)) {
        return 0;
    }
    if (gpuWideNow && r[0] == LEFT && r[2] == LEFT + buffers[buffer].w && buffers[buffer].w == 320) {
        r[0] = LEFT - WIDE_MARGIN;
        r[2] = LEFT + 320 + WIDE_MARGIN;
    }
    return 1;
}

/* the overlap of a rectangle of video memory with a buffer, in screen pixels; 0 if none */
static int ScreenRect(int buffer, int x, int y, int w, int h, int r[4])
{
    const Buffer *b = &buffers[buffer];
    int x0 = x > b->x ? x : b->x, y0 = y > b->y ? y : b->y;
    int x1 = x + w < b->x + b->w ? x + w : b->x + b->w, y1 = y + h < b->y + b->h ? y + h : b->y + b->h;
    if (x0 >= x1 || y0 >= y1) {
        return 0;
    }
    r[0] = LEFT + (int)floorf((float)(x0 - b->x) * b->sx), r[1] = (int)floorf((float)(y0 - b->y) * b->sy);
    r[2] = LEFT + (int)ceilf((float)(x1 - b->x) * b->sx), r[3] = (int)ceilf((float)(y1 - b->y) * b->sy);
    return 1;
}

/* Recording ---------------------------------------------------------------------------------------------------- */

static Cmd *NewCmd(int buffer, int kind, int semi, const int scissor[4], uint32_t verts)
{
    if (cmdsLen == CMDS_MAX || vertsLen + verts > VERTS_MAX) {
        static int warned;
        if (!warned++) N3dsTrace("gpu: frame full (%d draws, %lu vertices)", cmdsLen, (unsigned long)vertsLen);
        return NULL;
    }
    Cmd *c = &cmds[cmdsLen];
    /* a draw like the last one, straight after it, joins it */
    if (cmdsLen > 0) {
        Cmd *l = &cmds[cmdsLen - 1];
        if (l->buffer == buffer && l->kind == kind && l->semi == (uint8_t)semi && l->first + l->count == vertsLen &&
            l->sx0 == scissor[0] && l->sy0 == scissor[1] && l->sx1 == scissor[2] && l->sy1 == scissor[3] &&
            l->filter == recordFilter && kind != KIND_UPLOAD) {
            return l;   /* (the caller checks the textures) */
        }
    }
    memset(c, 0, sizeof(*c));
    c->buffer = (uint8_t)buffer, c->kind = (uint8_t)kind, c->semi = (uint8_t)semi;
    c->sx0 = (int16_t)scissor[0], c->sy0 = (int16_t)scissor[1], c->sx1 = (int16_t)scissor[2], c->sy1 = (int16_t)scissor[3];
    c->filter = (uint8_t)recordFilter;
    c->first = vertsLen;
    cmdsLen++;
    return c;
}

static Cmd *Begin(int buffer, int kind, int semi, int twoPass, C3D_Tex *tex, C3D_Tex *tex2, const int scissor[4],
                  uint32_t verts)
{
    Cmd *c = NewCmd(buffer, kind, semi, scissor, verts);
    if (!c) {
        return NULL;
    }
    if (c->count && (c->tex != tex || c->tex2 != tex2 || c->twoPass != twoPass)) {
        /* (same kind, other texture: a draw of its own) */
        if (cmdsLen == CMDS_MAX) {
            return NULL;
        }
        Cmd *n = &cmds[cmdsLen++];
        *n = *c;
        n->first = vertsLen;
        n->count = 0;
        c = n;
    }
    c->tex = tex, c->tex2 = tex2, c->twoPass = (uint8_t)twoPass;
    return c;
}

static inline void Put(const Buffer *b, const GpuVertex *v, float s, float t)
{
    HwVertex *o = &vbo[vertsLen++];
    o->x = (float)(putHud ? 0 : LEFT) + putShift + (v->x - (float)b->x) * b->sx;
    o->y = (v->y - (float)b->y) * b->sy;
    if (putHud) {
        o->z = 0.0f;
    } else if (v->w > 0.0f) {
        float f = 1.0f - stereoPlane / v->w;
        o->z = f < 0.0f ? 0.0f : f;   /* (nothing in front of the screen: the ship and what is nearer on it) */
    } else {
        o->z = 0.0f;   /* no depth (the HUD, pictures, fills): on the screen's plane */
    }
    o->w = perspective && !putHud && v->exactDepth ? v->w * (1.0f / 256.0f) : 1.0f;   /* (R4: with the slider up too, the depths are there) */
    o->s = s, o->t = t;
    o->r = v->r, o->g = v->g, o->b = v->b, o->a = 255;
}

static void ClearBuffer(int buffer, int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t bl)
{
    int rect[4];
    if (!ScreenRectWide(buffer, x, y, w, h, rect)) {
        return;
    }
    Cmd *c = Begin(buffer, KIND_FLAT, 255, 0, NULL, NULL, rect, 6);
    if (!c) {
        return;
    }
    const Buffer *b = &buffers[buffer];
    GpuVertex q[4];
    float xs[2] = {(float)(x > b->x ? x : b->x), (float)(x + w < b->x + b->w ? x + w : b->x + b->w)};
    float ys[2] = {(float)(y > b->y ? y : b->y), (float)(y + h < b->y + b->h ? y + h : b->y + b->h)};
    if (rect[0] == LEFT - WIDE_MARGIN) {   /* (widescreen clears reach over the sides) */
        xs[0] = (float)(rect[0] - LEFT) / b->sx + (float)b->x, xs[1] = (float)(rect[2] - LEFT) / b->sx + (float)b->x;
    }
    memset(q, 0, sizeof(q));
    for (int i = 0; i < 4; i++) {
        q[i].x = xs[i & 1], q[i].y = ys[i >> 1];
        q[i].r = r, q[i].g = g, q[i].b = bl;
    }
    Put(b, &q[0], 0, 0), Put(b, &q[1], 0, 0), Put(b, &q[2], 0, 0);
    Put(b, &q[1], 0, 0), Put(b, &q[3], 0, 0), Put(b, &q[2], 0, 0);
    c->count += 6;
}

/* pixels the CPU wrote into a buffer's area of video memory, to its target */
static void UploadStrip(int buffer, int x0, int y0, int rw, int rh);

static void Upload(int buffer, int x, int y, int w, int h)
{
    const Buffer *b = &buffers[buffer];
    int x0 = x > b->x ? x : b->x, y0 = y > b->y ? y : b->y;
    int x1 = x + w < b->x + b->w ? x + w : b->x + b->w, y1 = y + h < b->y + b->h ? y + h : b->y + b->h;
    for (int sy = y0; sy < y1; sy += 256) {
        for (int sx = x0; sx < x1; sx += 512) {
            UploadStrip(buffer, sx, sy, x1 - sx < 512 ? x1 - sx : 512, y1 - sy < 256 ? y1 - sy : 256);
        }
    }
}

static void UploadStrip(int buffer, int x0, int y0, int rw, int rh)
{
    int rect[4];
    if (!ScreenRect(buffer, x0, y0, rw, rh, rect)) {
        return;
    }
    const Buffer *b = &buffers[buffer];
    int slot = -1;
    for (int i = 0; i < STAGING_MAX; i++) {
        if (stagingUsed[i] + 3 <= frame) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        static int warned;
        if (!warned++) N3dsTrace("gpu: out of staging textures");
        return;
    }
    stagingUsed[slot] = frame;
    /* 512x256: rows from the bottom, 64 tiles across */
    uint16_t *out = staging[slot].data;
    for (int j = 0; j < rh; j++) {
        uint32_t yb = 255 - (uint32_t)j;
        uint32_t ty = ((yb >> 3) * 64 << 6) | ((yb & 1) << 1) | ((yb & 2) << 2) | ((yb & 4) << 3);
        const uint16_t *row = psxVram[(y0 + j) & (VRAM_HEIGHT - 1)];
        for (int i = 0; i < rw; i++) {
            uint32_t m = (uint32_t)i & 7;
            uint32_t tx = (((uint32_t)i >> 3) << 6) | (m & 1) | ((m & 2) << 1) | ((m & 4) << 2);
            out[ty + tx] = To5551(row[(x0 + i) & (VRAM_WIDTH - 1)], 1);
        }
    }
    C3D_TexFlush(&staging[slot]);
    Cmd *c = Begin(buffer, KIND_UPLOAD, 255, 0, &staging[slot], NULL, rect, 6);
    if (!c) {
        return;
    }
    GpuVertex q[4];
    memset(q, 0, sizeof(q));
    float ss[2] = {0.0f, (float)rw / 512.0f}, ts[2] = {0.0f, (float)rh / 256.0f};
    for (int i = 0; i < 4; i++) {
        q[i].x = (float)(x0 + (i & 1) * rw), q[i].y = (float)(y0 + (i >> 1) * rh);
        q[i].r = q[i].g = q[i].b = 128;
    }
    Put(b, &q[0], ss[0], ts[0]), Put(b, &q[1], ss[1], ts[0]), Put(b, &q[2], ss[0], ts[1]);
    Put(b, &q[1], ss[1], ts[0]), Put(b, &q[3], ss[1], ts[1]), Put(b, &q[2], ss[0], ts[1]);
    c->count += 6;
}

/* Replay ------------------------------------------------------------------------------------------------------- */

static void Scissor(const Cmd *c)
{
    /* a target is the screen's framebuffer: 240 wide, 400 high (the bottom's 320), landscape x down it from the top
       and y across it from the right */
    if (c->buffer >= BUFFERS_MAX) {
        C3D_SetScissor(GPU_SCISSOR_NORMAL, 240 - c->sy1, 320 - c->sx1, 240 - c->sy0, 320 - c->sx0);
    } else {
        C3D_SetScissor(GPU_SCISSOR_NORMAL, (240 - c->sy1) * aaY, (400 - c->sx1) * aaX, (240 - c->sy0) * aaY,
                       (400 - c->sx0) * aaX);
    }
}

static void HwBlend(int semi)
{
    switch (semi) {
    case 0: /* B/2 + F/2 */
        C3D_BlendingColor(0x80808080);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_CONSTANT_ALPHA, GPU_ONE_MINUS_CONSTANT_ALPHA, GPU_ONE, GPU_ZERO);
        break;
    case 1: /* B + F */
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ONE, GPU_ZERO);
        break;
    case 2: /* B - F */
        C3D_AlphaBlend(GPU_BLEND_REVERSE_SUBTRACT, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ONE, GPU_ZERO);
        break;
    case 3: /* B + F/4 */
        C3D_BlendingColor(0x40404040);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_CONSTANT_ALPHA, GPU_ONE, GPU_ONE, GPU_ZERO);
        break;
    default:
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
        break;
    }
}

static void TexEnvFor(int kind)
{
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    if (kind == KIND_FLAT) {
        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    } else if (kind == KIND_TEXTURED) {
        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
        C3D_TexEnvScale(env, C3D_RGB, GPU_TEVSCALE_2);   /* (colour 128 is 1.0) */
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    } else {
        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    }
}

static int uEye;

/* (R4) the state last given to citro3d in this replay: setting any part of it again, even the same, sends about 40
   words to the GPU with the next draw */
static struct { int scissor[5], blend, alpha, filter; const C3D_Tex *tex; } sent;

static void SendScissor(const Cmd *c)
{
    int s[5] = {c->buffer >= BUFFERS_MAX, c->sx0, c->sy0, c->sx1, c->sy1};
    if (memcmp(s, sent.scissor, sizeof(s))) {
        memcpy(sent.scissor, s, sizeof(s));
        Scissor(c);
    }
}

static void SendBlend(int semi)
{
    if (semi != sent.blend) {
        sent.blend = semi;
        HwBlend(semi);
    }
}

static void SendAlpha(int reference)   /* -1: no test */
{
    if (reference != sent.alpha) {
        sent.alpha = reference;
        C3D_AlphaTest(reference >= 0, reference >= 0 ? GPU_GREATER : GPU_ALWAYS, reference >= 0 ? reference : 0);
    }
}

static void SendTexture(C3D_Tex *tex, int filter)
{
    if (tex != sent.tex || filter != sent.filter) {
        sent.tex = tex;
        sent.filter = filter;
        GPU_TEXTURE_FILTER_PARAM f = filter ? GPU_LINEAR : GPU_NEAREST;
        C3D_TexSetFilter(tex, f, f);
        C3D_TexSetFilterMipmap(tex, GPU_NEAREST);
        C3D_TexBind(0, tex);
    }
}

/* One frame's draws into one eye's targets (on the render thread) */
/* layer 0: the top screen's draws, 1: the bottom screen's (once, after both eyes: the second eye's copy below needs one
   target in a row) */
static void ReplayEye(const Frame *f, int eye, int layer)
{
    int target = -1, kind = -1;
    u32 afterFirst = 0;       /* the command buffer's place after the first draw */
    static u32 copyFrom, copyTo;
    static int copyable;      /* eye 0's commands after its first draw can be eye 1's: one target, no bottom screen */

    memset(&sent, 0xFF, sizeof(sent));
    sent.blend = sent.alpha = -2;   /* (-1 is a state: opaque, no test) */
    C3D_FVec shift = FVec4_New(eye ? f->eye : -f->eye, 0.0f, 0.0f, 0.0f);

    for (int i = 0; i < f->cmdsLen; i++) {
        const Cmd *c = &f->cmds[i];
        if (!c->count || (c->buffer >= BUFFERS_MAX) != layer) {
            continue;
        }
        if (c->buffer != target) {
            target = c->buffer;
            memset(sent.scissor, 0xFF, sizeof(sent.scissor));   /* (a target's viewport turns the scissor off) */
            if (target >= BUFFERS_MAX) {
                C3D_FrameDrawOn(buffers[target - BUFFERS_MAX].hud);
                C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uProjection, &projectionBottom);
                C3D_FVUnifSet(GPU_VERTEX_SHADER, uEye, 0.0f, 0.0f, 0.0f, 0.0f);
            } else {
                C3D_FrameDrawOn(buffers[target].target[eye]);
                C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uProjection, &projection);
                C3D_FVUnifSet(GPU_VERTEX_SHADER, uEye, shift.x, shift.y, shift.z, shift.w);
            }
        }
        if (c->kind != kind) {
            kind = c->kind;
            TexEnvFor(kind);
        }
        SendScissor(c);
        if (c->kind == KIND_FLAT) {
            SendAlpha(-1);
            SendBlend(c->semi == 255 ? -1 : c->semi);
            C3D_DrawArrays(GPU_TRIANGLES, (int)c->first, (int)c->count);
        } else if (c->kind == KIND_UPLOAD) {
            SendTexture(c->tex, 0);
            SendAlpha(-1);
            SendBlend(-1);
            C3D_DrawArrays(GPU_TRIANGLES, (int)c->first, (int)c->count);
        } else if (c->twoPass) {
            SendAlpha(c->filter ? 0x7F : 0);
            if (c->tex) {
                SendTexture(c->tex, c->filter);
                SendBlend(-1);
                C3D_DrawArrays(GPU_TRIANGLES, (int)c->first, (int)c->count);
            }
            if (c->tex2) {
                SendTexture(c->tex2, c->filter);
                SendBlend(c->semi);
                C3D_DrawArrays(GPU_TRIANGLES, (int)c->first, (int)c->count);
            }
        } else {
            SendTexture(c->tex, c->filter);
            SendAlpha(c->filter ? 0x7F : 0);
            SendBlend(-1);
            C3D_DrawArrays(GPU_TRIANGLES, (int)c->first, (int)c->count);
        }
        if (!afterFirst) {
            /* The target and the eye's shift are sent before the first draw; everything after it is the same for both
               eyes: the second eye's is a copy of the first's. (The state above is sent in full at each replay's start, so
               citro3d's idea of it being the first draw's does not matter.) */
            u32 *commands, size;
            GPUCMD_GetBuffer(&commands, &size, &afterFirst);
            if (eye && !layer && copyable && afterFirst + (copyTo - copyFrom) < size) {
                memcpy(commands + afterFirst, commands + copyFrom, (copyTo - copyFrom) * 4);
                GPUCMD_SetBufferOffset(afterFirst + (copyTo - copyFrom));
                break;
            }
        }
    }
    if (!eye && !layer) {
        u32 *commands, size;
        copyFrom = afterFirst;
        GPUCMD_GetBuffer(&commands, &size, &copyTo);
        copyable = copyFrom != 0;
        for (int i = 0; i < f->cmdsLen; i++) {
            if (f->cmds[i].count && f->cmds[i].buffer < BUFFERS_MAX && f->cmds[i].buffer != target) copyable = 0;
        }
    }
}

/* A recorded frame drawn and shown (on the render thread, or the main one on an old 3DS) */
static void Render(const Frame *f)
{
    u64 t0 = svcGetSystemTick();
    int stereo = f->eye != 0.0f;

    C3D_FrameBegin(0);
    n3dsTimeGpuWait += (double)(svcGetSystemTick() - t0) / SYSCLOCK_ARM11;
    n3dsTimeDrawing += C3D_GetDrawingTime() / 1000.0;   /* (the GPU's time on the last frame) */
    { double g = C3D_GetDrawingTime() / 1000.0; if (g > n3dsGpuMax) n3dsGpuMax = g; }
    n3dsFrames++; if (stereo) n3dsStereoFrames++;
    /* (waits for the GPU to finish the last frame, not for the display: the game paces itself) */
    if (aaWanted != aaMode) {
        /* anti-aliasing switched: the pictures' targets made again at the new size (the GPU is past the old ones) */
        for (int i = 0; i < BUFFERS_MAX; i++) {
            for (int e = 0; e < 2; e++) {
                if (buffers[i].target[e]) {
                    C3D_RenderTargetDelete(buffers[i].target[e]);
                    buffers[i].target[e] = NULL;
                }
                buffers[i].cleared[e] = 0;
            }
        }
        aaMode = aaWanted;
        aaX = aaMode == 4 ? 2 : 1;
        aaY = aaMode == 1 ? 1 : 2;
    }
    for (int i = 0; i < f->buffers; i++) {
        for (int e = 0; e < 2; e++) {
            if (!buffers[i].target[e]) {
                buffers[i].target[e] = C3D_RenderTargetCreate(240 * aaY, 400 * aaX,
                                                              aaMode == 4 ? GPU_RB_RGB565 : GPU_RB_RGBA8, -1);
                if (!buffers[i].target[e]) {
                    N3dsTrace("gpu: no video memory for a %dx%d target", 240 * aaY, 400 * aaX);
                }
            }
        }
        if (hudBottom && !buffers[i].hud) {
            buffers[i].hud = C3D_RenderTargetCreate(240, 320, GPU_RB_RGBA8, -1);
        }
    }
    C3D_BindProgram(&shader);
    C3D_SetAttrInfo(&attrInfo);
    C3D_BufInfo *buf = C3D_GetBufInfo();
    BufInfo_Init(buf);
    BufInfo_Add(buf, f->vbo, sizeof(HwVertex), 3, 0x210);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_CullFace(GPU_CULL_NONE);
    for (int i = 0; i < f->buffers; i++) {
        for (int e = 0; e < 2; e++) {
            if (!buffers[i].cleared[e] && buffers[i].target[e]) {
                C3D_RenderTargetClear(buffers[i].target[e], C3D_CLEAR_ALL, aaMode == 4 ? 0 : 0x000000FF, 0);
                buffers[i].cleared[e] = 1;
            }
        }
    }
    if (hudBottom) {
        /* a buffer drawn into has a new picture: its HUD starts afresh (none outside races) */
        unsigned drawn = 0;
        for (int i = 0; i < f->cmdsLen; i++) {
            drawn |= 1u << (f->cmds[i].buffer % BUFFERS_MAX);
        }
        for (int i = 0; i < f->buffers; i++) {
            if ((drawn >> i) & 1) {
                C3D_RenderTargetClear(buffers[i].hud, C3D_CLEAR_ALL, f->bottom, 0);
            }
        }
    }
    ReplayEye(f, 0, 0);
    float useOne = C3D_GetCmdBufUsage();
    if (stereo) {
        ReplayEye(f, 1, 0);
    }
    ReplayEye(f, 0, 1);
    {   /* (R4) the command buffer's use: a full one breaks (svcBreak in GPUCMD_Add) */
        static float peak, peakOne;
        static int frames, peakCmds;
        float u = C3D_GetCmdBufUsage();
        if (u > peak) peak = u, peakOne = useOne, peakCmds = f->cmdsLen;
        if (++frames % 300 == 0) {
            N3dsTrace("gpu: command buffer peak %.0f%% (first eye %.0f%%, %d draws)", peak * 100, peakOne * 100, peakCmds);
            peak = 0;
        }
    }
    gfxSet3D(stereo);
    C3D_RenderTargetSetOutput(buffers[f->shown].target[0], GFX_TOP, GFX_LEFT, TopTransferFlags());
    C3D_FrameDrawOn(buffers[f->shown].target[0]);   /* (marks it for the transfer even when nothing was drawn on it) */
    if (stereo) {
        C3D_RenderTargetSetOutput(buffers[f->shown].target[1], GFX_TOP, GFX_RIGHT, TopTransferFlags());
        C3D_FrameDrawOn(buffers[f->shown].target[1]);
    }
    if (hudBottom) {
        C3D_RenderTargetSetOutput(buffers[f->shown].hud, GFX_BOTTOM, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
        C3D_FrameDrawOn(buffers[f->shown].hud);
    }
    C3D_FrameEnd(GX_CMDLIST_FLUSH);   /* (the commands only: with 0 the whole cache goes, the game's too; vertices and textures are flushed where they are written) */
    { double r = (double)(svcGetSystemTick() - t0) / SYSCLOCK_ARM11; n3dsTimeRender += r; if (r > n3dsRenderMax) n3dsRenderMax = r; }
}
int n3dsAaNow(void) { return aaMode; }

static void RenderMain(void *arg)
{
    (void)arg;
    for (;;) {
        LightEvent_Wait(&renderWork);
        if (renderQuit) {
            break;
        }
        Render(&posted);
        renderBusy = 0;
        LightEvent_Signal(&renderDone);
    }
}

/* (R4) the stereo plane, following the scene (gpu.c); stereo_plane.txt still overrides it */
static int planeFixed;
void N3dsStereoPlane(float plane)
{
    if (!planeFixed) {
        stereoPlane = plane < 64.0f ? 64.0f : plane;
    }
}

/* (R4) leaving: the render thread finishes its frame and stops, then citro3d is shut down */
void N3dsGpuExit(void)
{
    if (renderThread) {
        while (renderBusy) {
            LightEvent_Wait(&renderDone);
        }
        renderQuit = 1;
        LightEvent_Signal(&renderWork);
        threadJoin(renderThread, U64_MAX);
        threadFree(renderThread);
        renderThread = NULL;
    }
    if (!soft) {
        C3D_Fini();
    }
}

/* The recorded frame handed over, and the next slot to record into */
static void Submit(int shown, float eye)
{
    GSPGPU_FlushDataCache(vbo, sizeof(HwVertex) * vertsLen);
    if (renderThread) {
        double w0 = Now();
        while (renderBusy) {
            LightEvent_Wait(&renderDone);   /* (the frame before this one) */
        }
        n3dsTimeWaitRender += Now() - w0;
    }
    posted.cmds = cmds;
    posted.cmdsLen = cmdsLen;
    posted.vbo = vbo;
    posted.buffers = buffersLen;
    posted.shown = shown;
    posted.eye = eye;
    posted.bottom = raceHudNow && hudBelow ? hudBackground : 0x000000FF;
    bottomWanted = 0;
    if (renderThread) {
        renderBusy = 1;
        LightEvent_Signal(&renderWork);
    } else {
        Render(&posted);
    }
    slot = (slot + 1) % SLOTS;
    vbo = vbos[slot];
    cmds = cmdStore[slot];
    cmdsLen = 0;
    vertsLen = 0;
}

/* test runs: the frames handed over drawn and shown (both eyes' framebuffers of one picture) */
void N3dsGpuSettle(void)
{
    if (soft) {
        return;
    }
    while (renderBusy) {
        LightEvent_Wait(&renderDone);
    }
    gspWaitForVBlank();
    gspWaitForVBlank();
}

static int fopen_exists(const char *path)
{
    FILE *f = fopen(path, "r");
    if (f) fclose(f);
    return f != NULL;
}

/* a primitive drawn at its texels' size (a sprite, a 2D picture): not filtered */
static int OneToOne(const GpuVertex *v)
{
    float sa = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y);
    float ta = (v[1].u - v[0].u) * (v[2].v - v[0].v) - (v[2].u - v[0].u) * (v[1].v - v[0].v);
    if (sa < 0.0f) sa = -sa;
    if (ta < 0.0f) ta = -ta;
    return sa > 0.0f && ta > sa * 0.8f && ta < sa * 1.25f;
}

static void SaveGfx(void)
{
    FILE *g = fopen("sdmc:/3ds/r4native/gfx.txt", "w");
    if (g) {
        fprintf(g, "%d %d %d %d %d %d %d\n", aaWanted, bilinear, wide, perspective, mipmaps, hudBelow, hudSpeedBelow);
        fclose(g);
    }
    N3dsTrace("gpu: aa %d, bilinear %d, perspective %d", aaWanted, bilinear, perspective);
}

/* the race HUD is on the bottom screen (hud.c: its music panel) */
int N3dsHudBottom(void)
{
    return hudBottom;
}

/* the bottom screen's background for the screen being built, when not HUD_BACKGROUND: black under the title, the
   loading screens' blue under them (main.c, progress.c, menus.c call it each frame) */
void N3dsBottomColour(unsigned int rgba)
{
    bottomWanted = rgba;
}

/* the title screen is up (main.c): from now on the bottom screen takes its colours */
void N3dsTitleSeen(void)
{
    titleSeen = 1;
}

/* a new touch of the bottom screen since the last call, and where (hud.c's music panel) */
int N3dsTouchTap(int *x, int *y)
{
    extern int n3dsTestTouch(int *x, int *y);
    static int was;
    int tx, ty, test = n3dsTestTouch(&tx, &ty);
    int now = test || (hidKeysHeld() & KEY_TOUCH) != 0, tap = now && !was;
    was = now;
    if (tap && test) {
        *x = tx, *y = ty;
    } else if (tap) {
        touchPosition tp;
        hidTouchRead(&tp);
        *x = tp.px, *y = tp.py;
    }
    return tap;
}

/* gpu.h -------------------------------------------------------------------------------------------------------- */

int GpuInit(void)
{
    static int done;
    FILE *f;

    if (done) {
        return 1;   /* (ResetGraph calls it again) */
    }
    done = 1;
    f = fopen("sdmc:/3ds/wipeoutxl/softgpu", "r");
    SoftInit();
    if (f) {
        fclose(f);
        soft = 1;
        N3dsTrace("gpu: software");
        return 1;
    }
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 20);   /* (R4: about 1 KB of commands a draw, ~1000 draws, twice with the 3D slider up) */
    shaderDvlb = DVLB_ParseFile((u32 *)gpu_shbin, gpu_shbin_size);
    shaderProgramInit(&shader);
    shaderProgramSetVsh(&shader, &shaderDvlb->DVLE[0]);
    uProjection = shaderInstanceGetUniformLocation(shader.vertexShader, "projection");
    uEye = shaderInstanceGetUniformLocation(shader.vertexShader, "eye");
    AttrInfo_Init(&attrInfo);
    AttrInfo_AddLoader(&attrInfo, 0, GPU_FLOAT, 4);
    AttrInfo_AddLoader(&attrInfo, 1, GPU_FLOAT, 2);
    AttrInfo_AddLoader(&attrInfo, 2, GPU_UNSIGNED_BYTE, 4);
    Mtx_OrthoTilt(&projection, 0.0f, 400.0f, 240.0f, 0.0f, -1.0f, 1.0f, true);
    Mtx_OrthoTilt(&projectionBottom, 0.0f, 320.0f, 240.0f, 0.0f, -1.0f, 1.0f, true);
    hudBottom = !fopen_exists("sdmc:/3ds/wipeoutxl/hudtop");
    {
        FILE *g = fopen("sdmc:/3ds/r4native/gfx.txt", "r");
        int aa, bi, wi, pe, mi, hb, hs;
        if (g) {
            int n = fscanf(g, "%d %d %d %d %d %d %d", &aa, &bi, &wi, &pe, &mi, &hb, &hs);
            if (n >= 2) {
                aaWanted = aa == 1 || aa == 4 ? aa : 2;
                bilinear = bi != 0;
            }
            if (n >= 3) {
                wide = wi != 0;
            }
            if (n >= 4) {
                perspective = pe != 0;
            }
            if (n >= 5) {
                mipmaps = mi != 0;
            }
            if (n >= 7) {
                hudBelow = hb != 0, hudSpeedBelow = hs != 0;
            }
            fclose(g);
        }
        aaMode = aaWanted;
        aaX = aaMode == 4 ? 2 : 1;
        aaY = aaMode == 1 ? 1 : 2;
        N3dsTrace("gpu: aa %d, bilinear %d, wide %d, perspective %d, mipmaps %d", aaMode, bilinear, wide, perspective, mipmaps);
    }
    if (hudBottom) {
        /* the bottom screen is the GPU's from now on: the text console (main_3ds.c) writes elsewhere, and the screen
           takes the top's format (RGB565 showed rotated on hardware there) */
        static PrintConsole quiet;
        static u16 quietPixels[320 * 240];
        PrintConsole *was = consoleSelect(&quiet);
        quiet = *was;
        quiet.frameBuffer = quietPixels;
        gfxSetScreenFormat(GFX_BOTTOM, GSP_BGR8_OES);
        gfxSetDoubleBuffering(GFX_BOTTOM, true);
    }
    for (int i = 0; i < SLOTS; i++) {
        vbos[i] = linearAlloc(sizeof(HwVertex) * VERTS_MAX);
    }
    slot = 0;
    vbo = vbos[0];
    cmds = cmdStore[0];
    memset(hashHead, 0xFF, sizeof(hashHead));
    for (int cls = 0, id = 0; cls < CLASSES; cls++) {
        classFirst[cls] = id;
        for (int k = 0; k < classCount[cls]; k++, id++) {
            Block *e = &blocks[id];
            e->cls = (uint8_t)cls;
            e->next = -1;
            if (!C3D_TexInitWithParams(&e->tex, NULL, (C3D_TexInitParams){(u16)(16 << cls), (u16)(16 << cls),
                    (u8)(mipmaps ? MipLevels(cls) : 0), GPU_RGBA5551, GPU_TEX_2D, false})) {
                N3dsTrace("gpu: out of memory for texture blocks of %d", 16 << cls);
                classCount[cls] = k;   /* (not const after all) */
                break;
            }
            C3D_TexSetFilter(&e->tex, GPU_NEAREST, GPU_NEAREST);
            C3D_TexSetWrap(&e->tex, GPU_REPEAT, GPU_REPEAT);
        }
    }
    for (int i = 0; i < STAGING_MAX; i++) {
        C3D_TexInit(&staging[i], 512, 256, GPU_RGBA5551);
        C3D_TexSetFilter(&staging[i], GPU_NEAREST, GPU_NEAREST);
    }
    {
        /* the render thread: on the New 3DS's third core (beside the sound's, which has priority over it) */
        bool isNew = false;
        s32 priority = 0x30;
        APT_CheckNew3DS(&isNew);
        svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
        LightEvent_Init(&renderWork, RESET_ONESHOT);
        LightEvent_Init(&renderDone, RESET_ONESHOT);
        if (isNew && !fopen_exists("sdmc:/3ds/wipeoutxl/onecore")) {
            renderThread = threadCreate(RenderMain, NULL, 64 * 1024, priority, 2, false);
        }
        N3dsTrace("gpu: render thread %p", (void *)renderThread);
    }
    {
        FILE *plane = fopen("sdmc:/3ds/wipeoutxl/stereo_plane.txt", "r");   /* (tuning) */
        if (plane) {
            if (fscanf(plane, "%f", &stereoPlane) != 1) stereoPlane = 1000.0f;
            else planeFixed = 1;
            fclose(plane);
        }
    }
    N3dsTrace("gpu: citro3d, %lu bytes of linear memory left", (unsigned long)linearSpaceFree());
    return 1;
}

static int show24X, show24Y, show24W, show24H, show24Changed;   /* the 24-bit picture on screen (w 0: none) */
static int later24X, later24Y, later24W, later24H;
extern int gpuShow24;

void GpuVramChanged(int x, int y, int w, int h)
{
    if (show24W && x < show24X + show24W * 3 / 2 && x + w > show24X && y < show24Y + show24H && y + h > show24Y) {
        show24Changed = 1;
    }
    SoftVramChanged(x, y, w, h);
    if (gpuShow24 && !soft) {
        /* a movie's strips, 20 a picture: the texture blocks are looked through once, when it ends (GpuPresent) */
        int right = later24X + later24W > x + w ? later24X + later24W : x + w;
        int bottom = later24Y + later24H > y + h ? later24Y + later24H : y + h;
        later24X = later24W && later24X < x ? later24X : x;
        later24Y = later24W && later24Y < y ? later24Y : y;
        later24W = right - later24X, later24H = bottom - later24Y;
        return;
    }
    if (!soft) {
        Invalidate(x, y, w, h);
    }
}

void GpuSetDrawArea(int x, int y, int w, int h, int offsetX, int offsetY)
{
    SoftSetDrawArea(x, y, w, h, offsetX, offsetY);
    if (soft) {
        return;
    }
    areaBuffer = BufferAt(x, y, w, h);
    if (areaBuffer < 0 && w >= 256 && h >= 200) {
        areaBuffer = BufferNew(x, y, w, h);
    }
    areaX0 = x, areaY0 = y, areaX1 = x + w, areaY1 = y + h;
}

void GpuTriangles(const GpuDrawState *s, const GpuVertex *v, int count)
{
    if (soft || areaBuffer < 0) {
        SoftTriangles(s, v, count);
        if (!soft) {
            Invalidate(areaX0, areaY0, areaX1 - areaX0, areaY1 - areaY0);
        }
        return;
    }
    if (hwInterpolating || (s->textured && s->depth == 3)) {
        return;
    }
    int rect[4];
    if (!(hudBottom && psxHudLayer ? ScreenRect : ScreenRectWide)(areaBuffer, areaX0, areaY0, areaX1 - areaX0,
                                                                  areaY1 - areaY0, rect)) {
        return;
    }
    int semi = s->semi < 0 ? 255 : s->semi == 4 ? 0 : s->semi;
    int kind = !s->textured ? KIND_FLAT : s->raw ? KIND_RAW : KIND_TEXTURED;
    C3D_Tex *tex = NULL, *tex2 = NULL;
    int twoPass = 0;
    int bu = 0, bv = 0, size = 256, cls = 0;
    if (s->textured) {
        cls = BlockOf(v, count, &bu, &bv);
        size = 16 << cls;
        if (semi != 255) {
            twoPass = 1;
            tex = BlockFor(s, 1, cls, bu, bv);
            tex2 = BlockFor(s, 2, cls, bu, bv);
        } else {
            tex = BlockFor(s, 0, cls, bu, bv);
        }
        if (!tex && !tex2) {
            return;
        }
    }
    float scale = 1.0f / (float)size;
    if (0 && hudBottom && s->textured && !twoPass && cls <= 2) {   /* (XL's weapon) */
        /* the bottom screen's weapon: its texels upscaled three times, drawn one to one */
        C3D_Tex *up = UpscaledFor(s, cls, bu, bv);
        if (up) {
            tex = up;
            scale = 3.0f / 256.0f;
        }
    }
    float centre = 0.0f;
    recordFilter = bilinear && s->textured && !psxHudPacket && count >= 3 && !OneToOne(v);
    if (recordFilter) {
        centre = 0.5f;   /* (the corners' coordinates on texel centres: no texels beyond them blended in) */
    }
    int layer = areaBuffer;
    putShift = (float)psxHudShift;   /* (the corners' pieces, out to the wide picture's corners) */
    if (hudBottom && psxHudLayer) {
        /* a race HUD packet: the bottom screen's, the console's 320 columns across it */
        layer = HUD(areaBuffer);
        rect[0] -= LEFT, rect[2] -= LEFT;
        putHud = 1;
    }
    Cmd *c = Begin(layer, kind, s->textured && !twoPass ? 255 : semi, twoPass, tex, tex2, rect, (uint32_t)count);
    if (!c) {
        putHud = 0;
        putShift = 0.0f;
        recordFilter = 0;
        return;
    }
    const Buffer *b = &buffers[areaBuffer];
    for (int i = 0; i + 3 <= count; i += 3) {
        for (int k = 0; k < 3; k++) {
            Put(b, &v[i + k], (v[i + k].u - (float)bu + centre) * scale, (v[i + k].v - (float)bv + centre) * scale);   /* (t 0: the texture's first row, stored last) */
        }
        c->count += 3;
    }
    putHud = 0;
    putShift = 0.0f;
    recordFilter = 0;   /* (not timed: two system calls a polygon) */
}

void GpuLine(const GpuDrawState *state, const GpuVertex *a, const GpuVertex *b)
{
    GpuVertex q[4];
    float dx = b->x - a->x, dy = b->y - a->y;
    float length = sqrtf(dx * dx + dy * dy);
    float nx, ny;

    if (length < 0.001f) {
        dx = 1.0f;
        dy = 0.0f;
        length = 1.0f;
    }
    nx = -dy / length * 0.5f;
    ny = dx / length * 0.5f;
    q[0] = *a;
    q[1] = *a;
    q[2] = *b;
    q[3] = *b;
    q[0].x += nx + 0.5f; q[0].y += ny + 0.5f;
    q[1].x -= nx - 0.5f; q[1].y -= ny - 0.5f;
    q[2].x += nx + 0.5f; q[2].y += ny + 0.5f;
    q[3].x -= nx - 0.5f; q[3].y -= ny - 0.5f;
    GpuTriangles(state, q, 3);
    GpuTriangles(state, q + 1, 3);
}

void GpuClearArea(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
    int buffer = soft ? -1 : BufferAt(x, y, 1, 1);
    if (buffer < 0) {
        SoftClearArea(x, y, w, h, r, g, b);
        if (!soft) {
            Invalidate(x, y, w, h);
        }
        return;
    }
    ClearBuffer(buffer, x, y, w, h, r, g, b);
}

void GpuFill(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
    SoftFill(x, y, w, h, r, g, b);   /* (video memory too: what is filled may be read or textured from) */
    if (soft) {
        return;
    }
    Invalidate(x, y, w, h);
    for (int i = 0; i < buffersLen; i++) {
        ClearBuffer(i, x, y, w, h, r, g, b);
    }
}

void GpuReadBack(int x, int y, int w, int h)
{
    if (!soft) {
        for (int i = 0; i < buffersLen; i++) {
            int rect[4];
            static int warned;
            if (ScreenRect(i, x, y, w, h, rect) && warned++ < 8) {
                N3dsTrace("gpu: read back %d,%d %dx%d from buffer %d (what the GPU drew there is not in psxVram)",
                          x, y, w, h, i);
            }
        }
    }
}

void GpuWriteFramebuffer(int x, int y, int w, int h)
{
    if (soft) {
        return;
    }
    for (int i = 0; i < buffersLen; i++) {
        Upload(i, x, y, w, h);
    }
}

void GpuMoveFramebuffer(int x, int y, int w, int h, int toX, int toY)
{
    (void)x;
    (void)y;
    GpuWriteFramebuffer(toX, toY, w, h);   /* (libgpu has moved it in psxVram) */
}

void GpuInterpolating(int on)
{
    SoftInterpolating(on);
    hwInterpolating = on;
}

void GpuDisplayShake(int x, int y)
{
    SoftDisplayShake(x, y);   /* (the GPU's picture does not shake) */
}

/* (R4) a 24-bit display (the movies): copied from video memory to the top screen by the CPU, scaled into 320x240,
   only when the game wrote into the part shown since (not into the picture it is preparing) */
static void Present24(int x, int y, int w, int h)
{
    static int cols[320], rows[240], lastW, lastH;
    if (!show24Changed && x == show24X && y == show24Y && w == show24W && h == show24H) {
        return;
    }
    if (!show24W) {
        N3dsGpuSettle();   /* (from the GPU's pictures to the CPU's: its last one is out; none follow during a movie) */
    }
    if (w != lastW || h != lastH) {
        for (int sx = 0; sx < 320; sx++) cols[sx] = (sx * w / 320) * 3;
        for (int dy = 0; dy < 240; dy++) rows[dy] = dy * h / 240;
        lastW = w, lastH = h;
    }
    show24X = x, show24Y = y, show24W = w, show24H = h;
    show24Changed = 0;
    u16 fw, fh;
    u8 *out = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh);
    memset(out, 0, (size_t)LEFT * 240 * 3);
    memset(out + (size_t)(LEFT + 320) * 240 * 3, 0, (size_t)(fh - LEFT - 320) * 240 * 3);
    for (int dy = 0; dy < 240; dy += 8) {   /* (eight rows at once: the screen's columns are contiguous, bottom up) */
        const uint8_t *row[8];
        for (int k = 0; k < 8; k++) row[k] = (const uint8_t *)psxVram[(y + rows[dy + k]) & (VRAM_HEIGHT - 1)];
        u8 *p = out + (LEFT * 240 + (239 - dy - 7)) * 3;
        for (int sx = 0; sx < 320; sx++, p += 240 * 3) {
            int b = (x * 2 + cols[sx]) & 2047;
            if (b > 2045) continue;
            u8 *q = p;
            for (int k = 7; k >= 0; k--, q += 3) {
                const uint8_t *t = row[k] + b;
                q[0] = t[2], q[1] = t[1], q[2] = t[0];
            }
        }
    }
    gfxFlushBuffers();
    gfxScreenSwapBuffers(GFX_TOP, false);
}

void GpuPresent(int x, int y, int w, int h)
{
    if (gpuShow24 && !soft && w > 0 && h > 0) {
        Present24(x, y, w, h);
        N3dsAfterPresent();
        return;
    }
    show24W = 0;
    if (later24W) {
        Invalidate(later24X, later24Y, later24W, later24H);
        later24W = later24H = later24X = later24Y = 0;
    }
    if (soft) {
        SoftPresent(x, y, w, h);
        return;
    }
    if (hwInterpolating) {
        return;
    }
    if (w <= 0 || h <= 0 || x < 0 || y < 0) {
        N3dsAfterPresent();
        return;
    }
    resizeShown = 1;
    int shown = BufferAt(x, y, w, h);
    resizeShown = 0;
    if (shown >= 0 && gpuWideNow) {
        sidesDrawn |= 1u << shown;
    } else if (shown >= 0 && (sidesDrawn >> shown) & 1) {   /* after a race: its sides go from each buffer once */
        const Buffer *b = &buffers[shown];
        sidesDrawn &= ~(1u << shown);
        for (int side = 0; side < 2; side++) {
            int rect[4] = {side ? LEFT + 320 : 0, 0, side ? 400 : LEFT, 240};
            Cmd *c = Begin(shown, KIND_FLAT, 255, 0, NULL, NULL, rect, 6);
            if (!c) break;
            GpuVertex q[4];
            memset(q, 0, sizeof(q));
            for (int i = 0; i < 4; i++) {
                q[i].x = (float)b->x + (float)(rect[(i & 1) * 2] - LEFT) / b->sx, q[i].y = (float)b->y + (i >> 1 ? 240.0f / b->sy : 0.0f);
            }
            Put(b, &q[0], 0, 0), Put(b, &q[1], 0, 0), Put(b, &q[2], 0, 0);
            Put(b, &q[1], 0, 0), Put(b, &q[3], 0, 0), Put(b, &q[2], 0, 0);
            c->count += 6;
        }
    }
    if (shown < 0) {
        /* a picture the CPU put in video memory (no drawing area there yet): a buffer for it */
        shown = BufferNew(x, y, w, h);
        if (shown < 0) {
            N3dsAfterPresent();
            return;
        }
        Upload(shown, x, y, w, h);
    }
    /* stereo: the slider's shift, and the GTE's precise vertices (their depths) for the frames after this one */
    float slider = osGet3DSliderState();
    {
        static int tested = -1;
        static float testSlider;
        if (tested < 0) {
            FILE *f = fopen("sdmc:/3ds/wipeoutxl/test/slider.txt", "r");   /* (test runs: Azahar's slider) */
            tested = f && fscanf(f, "%f", &testSlider) == 1;
            if (f) fclose(f);
        }
        if (tested) slider = testSlider;
    }
    n3dsSliderSum += slider; n3dsSliderN++;
    {
        extern int n3dsTestTouch(int *x, int *y);
        static int touching;
        int tx, ty, now = (hidKeysHeld() & KEY_TOUCH) != 0 || n3dsTestTouch(&tx, &ty);
        if (now && !touching && raceHudNow) {
            hudSpeedBelow = !hudSpeedBelow;   /* (R4: a tap in a race moves the speedometer to the other screen) */
            SaveGfx();
        }
        touching = now;
    }
    float eye = slider > 0.0f ? slider * STEREO_PIXELS : 0.0f;
    static float lastEye;
    gtePrecision = eye != 0.0f || perspective;
    stereoNow = eye != 0.0f;
    {   /* the game's polygon culls reach as far past the sides as the eyes move */
        extern int stereo_margin;
        stereo_margin = PortScreenMargin() + (eye != 0.0f ? (int)ceilf(eye) + 1 : 0);
    }
    if (cmdsLen || shown != lastShown || eye != lastEye) {
        double t0 = Now();
        Submit(shown, eye);
        n3dsTimePresent += Now() - t0;
        n3dsCopies++;
        lastShown = shown;
        lastEye = eye;
        frame++;
    }
    N3dsAfterPresent();
}
