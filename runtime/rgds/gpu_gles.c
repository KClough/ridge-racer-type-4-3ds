/* R4 native, RG DS Plus: the PlayStation's GPU (psx/gpu.h) on OpenGL ES 3, at the screen's own resolution.

   After runtime/n3ds/gpu_3ds_r4.inc. What is the same: each picture buffer of the game (320x240 at 0,0 and 0,240, the
   320x480 menus) is a render target the size of the screen; textures are blocks (16 to 256 texels) of the console's pages
   decoded through their palettes by the CPU and cached; a frame's draws are recorded and replayed at the present, so that
   no texture is written while the tiler holds a half-drawn picture.

   What differs:
   - Blocks of one size are the layers of one array texture, so few draws change a texture.
   - Texels are premultiplied RGBA8 with the blend mode baked in: one blend function (ONE, ONE_MINUS_SRC_ALPHA) does
     opaque texels, transparent ones and the modes B/2+F/2, B+F, B+F/4 in one pass, with soft edges when filtered. Only
     B-F needs a second pass.
   - Sprites and other one-to-one pictures keep the texels' shape, with an antialiased step between them (SPRITE).
   - Drawing areas that are no picture buffer are drawn by the software renderer into psxVram, as on the 3DS. */
#include <stddef.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <SDL3/SDL.h>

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
#include "n3ds/gpu_soft.h"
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

#include "hud.h"
#include "host.h"

extern int gtePrecision, gpuShow24;

int gfxAa = 1, gfxBilinear = 1, gfxPerspective = 1, gfxMipmaps = 1, gfxSeams = 1;
double gpuTimeSubmit, gpuTimeSwap, gpuTimeGpu;
unsigned gpuDraws, gpuPictures, gpuDecodes, gpuVerts, gpuTimed;

static int outW = 1024, outH = 768;   /* a picture's size: the screen's, 4:3 */
static int winW, winH;
static int soft;
int gpuSkip;

#define VERTS_MAX (3 * 24000)
#define CMDS_MAX 8192
#define CLASSES 5
static int classCount[CLASSES] = {1024, 1024, 512, 128, 48};
#define BLOCKS_MAX (1024 + 1024 + 512 + 128 + 48)
#define HASH_SIZE 4096
#define BUFFERS_MAX 4
#define STAGING_MAX 8
#define STAGING_W 640
#define STAGING_H 512

typedef struct {
    float x, y, w;              /* picture pixels; w: perspective (1 none) */
    float s, t;                 /* scene: 0-1 in the block; sprite: texels in the block */
    uint8_t r, g, b, a;
    uint16_t layer;
    uint8_t limit;              /* the colour's limit where the texel's alpha is 0: 255 x the mode's factor (0: opaque, B/2) */
    uint8_t size;               /* sprite: the block's size / 16 */
    uint8_t u0, v0, u1, v1;     /* sprite: the texels it may show, inclusive */
} HwVertex;

typedef struct {
    uint64_t key;               /* 0: free */
    uint32_t used;
    int16_t next;
    uint16_t layer;
    uint8_t cls;
    uint8_t has;                /* HAS_* */
} Block;
enum { HAS_OPAQUE = 1, HAS_SEMI = 2, HAS_HOLES = 4 };

enum { KIND_CLEAR, KIND_FLAT, KIND_SCENE, KIND_SPRITE, KIND_UPLOAD };
enum { BLEND_NONE, BLEND_OVER, BLEND_SUBTRACT };

typedef struct {
    uint8_t buffer, kind, blend, cls;   /* cls: the array texture (KIND_UPLOAD: the staging texture) */
    int16_t sx0, sy0, sx1, sy1;
    uint32_t first, count;              /* (KIND_CLEAR: first is the colour) */
} Cmd;

typedef struct {
    int x, y, w, h;
    float sx, sy;               /* picture pixels per video memory pixel */
    GLuint fbo, tex;
} Buffer;

static HwVertex verts[VERTS_MAX];
static Cmd cmds[CMDS_MAX];
static uint32_t vertsLen;
static int cmdsLen;

static Block blocks[BLOCKS_MAX];
static int classFirst[CLASSES], classHand[CLASSES];
static int16_t hashHead[HASH_SIZE];
static GLuint arrays[CLASSES], staging[STAGING_MAX];
static uint32_t stagingUsed[STAGING_MAX];
static GLuint vbo, vaoScene, progScene, progFlat, progSprite, progShow;
static GLint showRect;
static GLuint movieTex;
static Buffer buffers[BUFFERS_MAX];
static int buffersLen;
static uint32_t frame = 4;
static int lastShown = -1;
static int areaBuffer = -1, areaX0, areaY0, areaX1, areaY1;

#define TIMERS 4
static GLuint timers[TIMERS];
static int timerBusy[TIMERS], timerNext, timersOk;
typedef void (*GetQuery64)(GLuint, GLenum, GLuint64 *);
static GetQuery64 getQuery64;
typedef void (*TexMs)(GLenum, GLenum, GLenum, GLuint, GLint, GLsizei);
static TexMs texMs;

static double Seconds(void) { return (double)SDL_GetTicksNS() * 1e-9; }

static void Warn(const char *what)
{
    static const char *said[16];
    static int n;
    for (int i = 0; i < n; i++) if (said[i] == what) return;
    if (n < 16) said[n++] = what;
    fprintf(stderr, "gpu: %s (picture %u)\n", what, frame);
}

/* Texture blocks ----------------------------------------------------------------------------------------------- */

/* A block's variant: how its texels are stored.
   0 drawn opaque; 1-3, 5 semi-transparent: modes B/2+F/2, B+F, (4, 5: B-F in two passes) and B+F/4. */
enum { VAR_OPAQUE, VAR_HALF, VAR_ADD, VAR_QUARTER, VAR_SUB_OPAQUE, VAR_SUB_SEMI };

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
    key |= (uint64_t)cls << 46;
    key |= (uint64_t)((bu >> 4) & 15) << 49 | (uint64_t)((bv >> 4) & 15) << 53;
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

static int MipLevels(int cls) { return cls >= 2 ? 2 : cls; }   /* (a block is a piece of a page: smaller ones would smear) */

static inline uint32_t Rgb8(uint16_t c)
{
    uint32_t r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    r = r << 3 | r >> 2, g = g << 3 | g >> 2, b = b << 3 | b >> 2;
    return r | g << 8 | b << 16;
}

static inline uint32_t Texel(uint16_t c, int variant, int *has)
{
    if (c == 0) {
        *has |= HAS_HOLES;
        return 0;
    }
    uint32_t rgb = Rgb8(c);
    if (variant == VAR_OPAQUE) {
        *has |= HAS_OPAQUE;
        return rgb | 0xFF000000u;
    }
    if (!(c & 0x8000)) {
        *has |= HAS_OPAQUE;
        return variant == VAR_SUB_SEMI ? 0 : rgb | 0xFF000000u;
    }
    *has |= HAS_SEMI;
    switch (variant) {
    case VAR_HALF: return ((rgb >> 1) & 0x7F7F7F) | 0x80000000u;
    case VAR_QUARTER: return (rgb >> 2) & 0x3F3F3F;
    case VAR_SUB_OPAQUE: return 0;
    default: return rgb;   /* added or subtracted whole */
    }
}

static uint32_t lin[256 * 256];

static void Decode(Block *e, const GpuDrawState *s, int variant, int bu, int bv)
{
    int size = 16 << e->cls, has = 0;
    unsigned mU = (unsigned)s->windowMaskX * 8, mV = (unsigned)s->windowMaskY * 8;
    unsigned oU = (unsigned)s->windowOffsetX * 8 & mU, oV = (unsigned)s->windowOffsetY * 8 & mV;
    uint32_t pal[256];
    int palHas[256];
    if (s->depth < 2) {
        int cx = s->clutX & (VRAM_WIDTH - 1), n = s->depth == 0 ? 16 : 256;
        if (cx + n > VRAM_WIDTH) cx = VRAM_WIDTH - n;
        const uint16_t *clut = &psxVram[s->clutY & (VRAM_HEIGHT - 1)][cx];
        for (int i = 0; i < n; i++) {
            palHas[i] = 0;
            pal[i] = Texel(clut[i], variant, &palHas[i]);
        }
    }
    for (int y = 0; y < size; y++) {
        unsigned v = (unsigned)(bv + y) & 255, vv = (v & ~mV) | oV;
        const uint16_t *row = psxVram[((unsigned)s->pageY + vv) & (VRAM_HEIGHT - 1)];
        uint32_t *out = &lin[y * size];
        for (int x = 0; x < size; x++) {
            unsigned u = (unsigned)(bu + x) & 255, uu = (u & ~mU) | oU;
            if (s->depth == 0) {
                unsigned i = (row[((unsigned)s->pageX + (uu >> 2)) & (VRAM_WIDTH - 1)] >> ((uu & 3) * 4)) & 15;
                out[x] = pal[i], has |= palHas[i];
            } else if (s->depth == 1) {
                unsigned i = (row[((unsigned)s->pageX + (uu >> 1)) & (VRAM_WIDTH - 1)] >> ((uu & 1) * 8)) & 255;
                out[x] = pal[i], has |= palHas[i];
            } else {
                out[x] = Texel(row[((unsigned)s->pageX + uu) & (VRAM_WIDTH - 1)], variant, &has);
            }
        }
    }
    e->has = (uint8_t)has;
    glBindTexture(GL_TEXTURE_2D_ARRAY, arrays[e->cls]);
    glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, e->layer, size, size, 1, GL_RGBA, GL_UNSIGNED_BYTE, lin);
    if (gfxMipmaps) {
        for (int level = 1, n = size / 2; level <= MipLevels(e->cls); level++, n /= 2) {
            for (int y = 0; y < n; y++) {
                const uint32_t *a = &lin[2 * y * 2 * n], *b = a + 2 * n;
                uint32_t *half = &lin[y * n];   /* (in place: written behind what is read) */
                for (int x = 0; x < n; x++) {
                    uint32_t p = a[2 * x], q = a[2 * x + 1], r = b[2 * x], t = b[2 * x + 1];
                    uint32_t even = (p & 0xFF00FF) + (q & 0xFF00FF) + (r & 0xFF00FF) + (t & 0xFF00FF) + 0x20002;
                    uint32_t odd = (p >> 8 & 0xFF00FF) + (q >> 8 & 0xFF00FF) + (r >> 8 & 0xFF00FF) + (t >> 8 & 0xFF00FF) + 0x20002;
                    half[x] = (even >> 2 & 0xFF00FF) | (odd >> 2 & 0xFF00FF) << 8;
                }
            }
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY, level, 0, 0, e->layer, n, n, 1, GL_RGBA, GL_UNSIGNED_BYTE, lin);
        }
    }
    gpuDecodes++;
}

static Block *BlockFor(const GpuDrawState *s, int variant, int cls, int bu, int bv)
{
    uint64_t key = BlockKey(s, variant, cls, bu, bv);
    uint32_t h = HashOf(key);

    for (int id = hashHead[h]; id >= 0; id = blocks[id].next) {
        if (blocks[id].key == key) {
            blocks[id].used = frame;
            return &blocks[id];
        }
    }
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
        Warn("texture blocks full");
        return NULL;
    }
    Block *e = &blocks[id];
    if (e->key) Unhash(id);
    e->key = key;
    e->used = frame;
    e->next = hashHead[h];
    hashHead[h] = (int16_t)id;
    Decode(e, s, variant, bu, bv);
    return e;
}

/* whether the CPU's write to video memory touches a block's texels or palette */
static int KeyHit(uint64_t key, int x, int y, int w, int h)
{
    int depth = (int)(key >> 1) & 3;
    int px = (int)((key >> 3) & 15) << 6, py = (int)((key >> 7) & 1) << 8;
    int pw = depth == 0 ? 64 : depth == 1 ? 128 : 256, ph = 256;
    if (!((key >> 23) & 0xFFFFF)) {   /* no texture window: only the block's own texels */
        int shift = 2 - depth, size = 16 << ((key >> 46) & 7);
        int bu = (int)((key >> 49) & 15) << 4, bv = (int)((key >> 53) & 15) << 4;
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

static void Invalidate(int x, int y, int w, int h)
{
    for (int i = 0; i < BLOCKS_MAX; i++) {
        if (blocks[i].key && KeyHit(blocks[i].key, x, y, w, h)) {
            Unhash(i);
            blocks[i].key = 0;   /* (used keeps its layer until the GPU is past it) */
        }
    }
}

/* The block a primitive's texels are in, and its origin */
static int BlockOf(const GpuVertex *v, int count, int *bu, int *bv, int range[4])
{
    int iu0 = (int)v[0].u, iu1 = iu0, iv0 = (int)v[0].v, iv1 = iv0;
    for (int i = 1; i < count; i++) {
        int u = (int)v[i].u, w = (int)v[i].v;
        iu0 = u < iu0 ? u : iu0, iu1 = u > iu1 ? u : iu1;
        iv0 = w < iv0 ? w : iv0, iv1 = w > iv1 ? w : iv1;
    }
    iu1--, iv1--;
    if (iu1 < iu0) iu1 = iu0;
    if (iv1 < iv0) iv1 = iv0;
    range[0] = iu0, range[1] = iv0, range[2] = iu1, range[3] = iv1;
    if (iu0 >= 0 && iv0 >= 0 && iu1 < 256 && iv1 < 256) {
        int su = iu1 - (iu0 & ~15), sv = iv1 - (iv0 & ~15), span = (su > sv ? su : sv) + 1;
        for (int cls = 0; cls < CLASSES; cls++) {
            int size = 16 << cls;
            if (span <= size) {
                int au = iu0 & ~15, av = iv0 & ~15;
                *bu = au + size > 256 ? 256 - size : au;
                *bv = av + size > 256 ? 256 - size : av;
                return cls;
            }
        }
    }
    *bu = 0, *bv = 0;   /* (beyond the page: wraps) */
    return CLASSES - 1;
}

/* Buffers ------------------------------------------------------------------------------------------------------ */

static int resizeShown;

static void BufferSize(Buffer *b, int w, int h)
{
    b->w = w > 640 ? 640 : w, b->h = h > 480 ? 480 : h;
    b->sx = (float)outW / (float)b->w;
    b->sy = (float)outH / (float)b->h;
    fprintf(stderr, "gpu: buffer at %d,%d is %dx%d\n", b->x, b->y, b->w, b->h);
}

static int BufferAt(int x, int y, int w, int h)
{
    for (int i = 0; i < buffersLen; i++) {
        Buffer *b = &buffers[i];
        if (resizeShown && x == b->x && y == b->y && w >= 256 && h >= 200 && (w != b->w || h != b->h)) {
            BufferSize(b, w, h);   /* the same picture in another display mode */
            return i;
        }
        if (x >= b->x && y >= b->y && x < b->x + b->w && y < b->y + b->h) return i;
    }
    return -1;
}

static int BufferNew(int x, int y, int w, int h)
{
    if (buffersLen == BUFFERS_MAX) {
        Warn("out of picture buffers");
        return -1;
    }
    Buffer *b = &buffers[buffersLen];
    b->x = x, b->y = y;
    BufferSize(b, w, h);
    glGenTextures(1, &b->tex);
    glBindTexture(GL_TEXTURE_2D, b->tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, outW, outH);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &b->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, b->fbo);
    if (gfxAa > 1 && texMs) {
        texMs(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, b->tex, 0, gfxAa);
    } else {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, b->tex, 0);
    }
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) Warn("a picture buffer is incomplete");
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    return buffersLen++;
}

/* the overlap of a rectangle of video memory with a buffer, in picture pixels; 0 if none */
static int PictureRect(int buffer, int x, int y, int w, int h, int r[4])
{
    const Buffer *b = &buffers[buffer];
    int x0 = x > b->x ? x : b->x, y0 = y > b->y ? y : b->y;
    int x1 = x + w < b->x + b->w ? x + w : b->x + b->w, y1 = y + h < b->y + b->h ? y + h : b->y + b->h;
    if (x0 >= x1 || y0 >= y1) return 0;
    /* (a pixel belongs to the side its centre is on, as in the triangles: areas next to each other meet) */
    r[0] = (int)ceilf((float)(x0 - b->x) * b->sx - 0.5f), r[1] = (int)ceilf((float)(y0 - b->y) * b->sy - 0.5f);
    r[2] = (int)ceilf((float)(x1 - b->x) * b->sx - 0.5f), r[3] = (int)ceilf((float)(y1 - b->y) * b->sy - 0.5f);
    return 1;
}

/* Recording ---------------------------------------------------------------------------------------------------- */

static Cmd *Begin(int buffer, int kind, int blend, int cls, const int rect[4], uint32_t count)
{
    if (vertsLen + count > VERTS_MAX) {
        Warn("frame full (vertices)");
        return NULL;
    }
    if (cmdsLen > 0) {
        Cmd *l = &cmds[cmdsLen - 1];
        if (l->buffer == buffer && l->kind == kind && l->blend == blend && l->cls == cls && kind != KIND_CLEAR &&
            l->sx0 == rect[0] && l->sy0 == rect[1] && l->sx1 == rect[2] && l->sy1 == rect[3]) {
            return l;
        }
    }
    if (cmdsLen == CMDS_MAX) {
        Warn("frame full (draws)");
        return NULL;
    }
    Cmd *c = &cmds[cmdsLen++];
    *c = (Cmd){(uint8_t)buffer, (uint8_t)kind, (uint8_t)blend, (uint8_t)cls,
               (int16_t)rect[0], (int16_t)rect[1], (int16_t)rect[2], (int16_t)rect[3], vertsLen, 0};
    return c;
}

static inline HwVertex *Put(Cmd *c, const Buffer *b, const GpuVertex *v)
{
    HwVertex *o = &verts[vertsLen++];
    c->count++;
    memset(o, 0, sizeof(*o));
    o->x = (v->x - (float)b->x) * b->sx;
    o->y = (v->y - (float)b->y) * b->sy;
    o->w = gfxPerspective && v->exactDepth ? v->w * (1.0f / 256.0f) : 1.0f;
    o->r = v->r, o->g = v->g, o->b = v->b, o->a = 255;
    return o;
}

static const uint8_t quadOrder[6] = {0, 1, 2, 1, 3, 2};

static void ClearBuffer(int buffer, int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t bl)
{
    int rect[4];
    if (!PictureRect(buffer, x, y, w, h, rect)) return;
    if (rect[0] == 0 && rect[1] == 0 && rect[2] == outW && rect[3] == outH) {
        /* all of it: what was drawn there before in this frame is not needed, nor is the old picture */
        while (cmdsLen && cmds[cmdsLen - 1].buffer == buffer) cmdsLen--;
    }
    Cmd *c = Begin(buffer, KIND_CLEAR, BLEND_NONE, 0, rect, 0);
    if (c) c->first = (uint32_t)(r | g << 8 | bl << 16);
}

/* pixels the CPU wrote into a buffer's area of video memory, to its picture */
static void Replay(void);
static void Upload(int buffer, int x, int y, int w, int h)
{
    const Buffer *b = &buffers[buffer];
    int x0 = x > b->x ? x : b->x, y0 = y > b->y ? y : b->y;
    int x1 = x + w < b->x + b->w ? x + w : b->x + b->w, y1 = y + h < b->y + b->h ? y + h : b->y + b->h;
    int rect[4], id = -1;
    static uint32_t pixels[STAGING_W * STAGING_H];
    if (!PictureRect(buffer, x0, y0, x1 - x0, y1 - y0, rect)) return;
    for (int i = 0; i < STAGING_MAX && id < 0; i++) {
        if (stagingUsed[i] + 3 <= frame) id = i;
    }
    if (id < 0) {   /* (the start: many small loads before the first picture) what is recorded goes out, one is used again */
        static int hand;
        Replay();
        id = hand++ % STAGING_MAX;
    }
    stagingUsed[id] = frame;
    int rw = x1 - x0, rh = y1 - y0;
    for (int j = 0; j < rh; j++) {
        const uint16_t *row = psxVram[(y0 + j) & (VRAM_HEIGHT - 1)];
        for (int i = 0; i < rw; i++) pixels[j * rw + i] = Rgb8(row[(x0 + i) & (VRAM_WIDTH - 1)]) | 0xFF000000u;
    }
    glBindTexture(GL_TEXTURE_2D_ARRAY, staging[id]);
    glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, rw, rh, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    Cmd *c = Begin(buffer, KIND_UPLOAD, BLEND_NONE, id, rect, 6);
    if (!c) return;
    for (int k = 0; k < 6; k++) {
        int i = quadOrder[k];
        GpuVertex q = {0};
        q.x = (float)(x0 + (i & 1) * rw), q.y = (float)(y0 + (i >> 1) * rh);
        q.r = q.g = q.b = 128;
        HwVertex *o = Put(c, b, &q);
        o->s = (float)((i & 1) * rw) / STAGING_W, o->t = (float)((i >> 1) * rh) / STAGING_H;
    }
}

/* Replay ------------------------------------------------------------------------------------------------------- */

static void TimersRead(void)
{
    for (int i = 0; i < TIMERS; i++) {
        GLuint ready = 0;
        if (!timerBusy[i]) continue;
        glGetQueryObjectuiv(timers[i], GL_QUERY_RESULT_AVAILABLE, &ready);
        if (ready) {
            GLuint64 ns = 0;
            getQuery64(timers[i], GL_QUERY_RESULT, &ns);
            gpuTimeGpu += (double)ns * 1e-9;
            gpuTimed++;
            timerBusy[i] = 0;
        }
    }
}

static void Replay(void)
{
    int target = -1, kind = -1, blend = -1, cls = -1, test = 0;
    if (!cmdsLen) return;
    if (gpuSkip) {   /* (tests: not drawn yet) */
        cmdsLen = 0, vertsLen = 0;
        return;
    }
    glBindVertexArray(vaoScene);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    if (vertsLen) {
        glBufferData(GL_ARRAY_BUFFER, VERTS_MAX / 4 * sizeof(HwVertex) > vertsLen * sizeof(HwVertex)
                     ? VERTS_MAX / 4 * sizeof(HwVertex) : sizeof(verts), NULL, GL_STREAM_DRAW);
        glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)(vertsLen * sizeof(HwVertex)), verts);
    }
    glViewport(0, 0, outW, outH);
    glActiveTexture(GL_TEXTURE0);
    for (int i = 0; i < cmdsLen; i++) {
        const Cmd *c = &cmds[i];
        if (c->kind != KIND_CLEAR && !c->count) continue;
        if (c->buffer != target) {
            target = c->buffer;
            glBindFramebuffer(GL_FRAMEBUFFER, buffers[target].fbo);
        }
        int whole = c->sx0 <= 0 && c->sy0 <= 0 && c->sx1 >= outW && c->sy1 >= outH;
        if (whole == test) {
            test = !whole;
            if (test) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
        }
        if (!whole) glScissor(c->sx0, c->sy0, c->sx1 - c->sx0, c->sy1 - c->sy0);   /* (pictures are stored top row first) */
        if (c->kind == KIND_CLEAR) {
            glClearColor((float)(c->first & 255) / 255.0f, (float)(c->first >> 8 & 255) / 255.0f, (float)(c->first >> 16 & 255) / 255.0f, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            continue;
        }
        if (c->kind != kind || c->cls != cls) {
            if (c->kind != kind) {
                glUseProgram(c->kind == KIND_FLAT ? progFlat : c->kind == KIND_SPRITE ? progSprite : progScene);
            }
            kind = c->kind, cls = c->cls;
            if (kind != KIND_FLAT) glBindTexture(GL_TEXTURE_2D_ARRAY, kind == KIND_UPLOAD ? staging[cls] : arrays[cls]);
        }
        if (c->blend != blend) {
            blend = c->blend;
            if (blend == BLEND_NONE) {
                glDisable(GL_BLEND);
            } else {
                glEnable(GL_BLEND);
                if (blend == BLEND_OVER) {
                    glBlendEquation(GL_FUNC_ADD);
                    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                } else {
                    glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
                    glBlendFunc(GL_ONE, GL_ONE);
                }
            }
        }
        glDrawArrays(GL_TRIANGLES, (GLint)c->first, (GLsizei)c->count);
        gpuDraws++;
    }
    gpuVerts += vertsLen;
    if (test) glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    cmdsLen = 0;
    vertsLen = 0;
}

/* a texture across the window's 4:3 picture, its first row at the top */
static void Show(GLuint tex, float s, float t)
{
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, winW, winH);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glViewport((winW - outW) / 2, (winH - outH) / 2, outW, outH);
    glUseProgram(progShow);
    glUniform2f(showRect, s, t);
    glBindTexture(GL_TEXTURE_2D, tex);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

static char shotPath[512];
static void Shot(void)   /* (test runs: the window's picture as a PPM) */
{
    if (!shotPath[0]) return;
    uint8_t *p = malloc((size_t)winW * (size_t)winH * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadPixels(0, 0, winW, winH, GL_RGBA, GL_UNSIGNED_BYTE, p);
    FILE *f = fopen(shotPath, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", winW, winH);
        for (int y = winH - 1; y >= 0; y--) {
            for (int x = 0; x < winW; x++) fwrite(p + (y * winW + x) * 4, 1, 3, f);
        }
        fclose(f);
    }
    free(p);
    shotPath[0] = 0;
}

static int softShown;   /* the shown rectangle comes from psxVram (R4_SOFT) */
static int seenX, seenY, seenW, seenH;

static void ShowVram(int x, int y, int w, int h, int depth24)
{
    static uint32_t pixels[STAGING_W * STAGING_H];
    if (w > STAGING_W) w = STAGING_W;
    if (h > STAGING_H) h = STAGING_H;
    for (int j = 0; j < h; j++) {
        const uint16_t *row = psxVram[(y + j) & (VRAM_HEIGHT - 1)];
        uint32_t *out = &pixels[j * w];
        if (!depth24) {
            for (int i = 0; i < w; i++) out[i] = Rgb8(row[(x + i) & (VRAM_WIDTH - 1)]) | 0xFF000000u;
        } else {
            const uint8_t *b = (const uint8_t *)row;
            for (int i = 0; i < w; i++) {
                int at = x * 2 + i * 3;
                out[i] = at > 2045 ? 0xFF000000u : (uint32_t)(b[at] | b[at + 1] << 8 | b[at + 2] << 16) | 0xFF000000u;
            }
        }
    }
    static GLuint pair[2];
    static int turn;
    if (!pair[0]) {
        glGenTextures(2, pair);
        for (int i = 0; i < 2; i++) {
            glBindTexture(GL_TEXTURE_2D, pair[i]);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, STAGING_W, STAGING_H);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
    }
    movieTex = pair[turn ^= 1];
    glBindTexture(GL_TEXTURE_2D, movieTex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    /* (half a texel in: the filter takes nothing from beyond the picture) */
    Show(movieTex, ((float)w - 0.5f) / STAGING_W, ((float)h - 0.5f) / STAGING_H);
}

static void Swap(void)
{
    double t0 = Seconds();
    Shot();
    HostSwap();
    gpuTimeSwap += Seconds() - t0;
    gpuPictures++;
    frame++;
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

/* The game rounds its corners to the console's pixels, so where a corner of one polygon lies on the side of another there is a
   gap, up to a pixel or two of this screen's. Opaque polygons of the scene are drawn SEAM pixels larger on each side (the
   texture's corners stay): what is drawn after covers what is too much. v: one triangle, or a quad's two (0 1 2, 1 2 3). */
#define SEAM 0.75f
static void Widen(HwVertex *v, int count)
{
    static const uint8_t loops[2][4] = {{0, 1, 2, 2}, {0, 1, 5, 2}}, owner[6] = {0, 1, 3, 1, 3, 2};
    const uint8_t *loop = loops[count == 6];
    float x[4], y[4], ox[4] = {0}, oy[4] = {0};
    int n = 0, at[4], corners = count == 6 ? 4 : 3;
    for (int i = 0; i < corners; i++) {   /* (corners in one place count once) */
        const HwVertex *p = &v[loop[i]];
        if (n && fabsf(x[n - 1] - p->x) + fabsf(y[n - 1] - p->y) < 0.01f) {
            at[i] = n - 1;
            continue;
        }
        at[i] = n, x[n] = p->x, y[n] = p->y, n++;
    }
    if (n > 1 && fabsf(x[n - 1] - x[0]) + fabsf(y[n - 1] - y[0]) < 0.01f) {
        for (int i = 0; i < corners; i++) if (at[i] == n - 1) at[i] = 0;
        n--;
    }
    if (n < 3) return;
    float turn = 0;
    for (int i = 0; i < n; i++) {
        int a = (i + n - 1) % n, b = (i + 1) % n;
        float c = (x[i] - x[a]) * (y[b] - y[i]) - (y[i] - y[a]) * (x[b] - x[i]);
        if (turn * c < 0) return;   /* (not convex: left as it is) */
        if (c != 0) turn = c;
    }
    if (turn == 0) return;
    float side = turn > 0 ? SEAM : -SEAM;
    for (int i = 0; i < n; i++) {
        int a = (i + n - 1) % n, b = (i + 1) % n;
        float ax = x[i] - x[a], ay = y[i] - y[a], bx = x[b] - x[i], by = y[b] - y[i];
        float la = 1.0f / sqrtf(ax * ax + ay * ay), lb = 1.0f / sqrtf(bx * bx + by * by);
        float nx = ay * la + by * lb, ny = -ax * la - bx * lb;         /* the two sides' normals */
        float k = 1.0f + (ax * bx + ay * by) * la * lb;                /* (a sharp corner goes out no further than twice) */
        ox[i] = nx * side / (k < 0.5f ? 0.5f : k), oy[i] = ny * side / (k < 0.5f ? 0.5f : k);
    }
    for (int i = 0; i < count; i++) {
        int c = at[count == 6 ? owner[i] : i];
        v[i].x += ox[c], v[i].y += oy[c];
    }
}

/* Set-up ------------------------------------------------------------------------------------------------------- */

#define VS_IN "#version 300 es\nprecision highp float;\n" \
    "layout(location=0) in vec3 pos; layout(location=1) in vec2 uv; layout(location=2) in vec4 colour;\n" \
    "layout(location=3) in float layer; layout(location=4) in vec2 extra; layout(location=5) in vec4 range;\n" \
    "uniform vec2 screen;\n" \
    "#define PLACE gl_Position = vec4((pos.xy * screen - 1.0) * pos.z, 0.0, pos.z);\n"
static const char vsScene[] = VS_IN
    "out vec3 at; out mediump vec4 col;\n"
    "void main() { PLACE at = vec3(uv, layer); col = vec4(colour.rgb * 1.9921875, extra.x); }\n";
static const char fsScene[] = "#version 300 es\nprecision mediump float; precision mediump sampler2DArray;\n"
    "uniform sampler2DArray tex; in highp vec3 at; in vec4 col; out vec4 o;\n"
    "void main() { vec4 t = texture(tex, at); o = vec4(min(t.rgb * col.rgb, vec3(mix(col.a, 1.0, t.a))), t.a); }\n";
static const char vsFlat[] = VS_IN
    "out mediump vec4 col;\n"
    "void main() { PLACE col = colour; }\n";
static const char fsFlat[] = "#version 300 es\nprecision mediump float; in vec4 col; out vec4 o; void main() { o = col; }\n";
/* a texel keeps its shape: one pixel of the screen's is blended at its edges; nothing outside the sprite's own texels */
static const char vsSprite[] = VS_IN
    "out highp vec2 at; out mediump vec4 col; flat out highp vec4 lim; flat out highp vec2 block;\n"
    "void main() { PLACE at = uv; col = vec4(colour.rgb * 1.9921875, extra.x);\n"
    " lim = vec4(range.xy + 0.5, range.zw + 0.5); block = vec2(1.0 / (extra.y * 255.0 * 16.0), layer); }\n";
static const char fsSprite[] = "#version 300 es\nprecision highp float; precision mediump sampler2DArray;\n"
    "uniform sampler2DArray tex; in vec2 at; in mediump vec4 col; flat in vec4 lim; flat in vec2 block; out mediump vec4 o;\n"
    "void main() { vec2 e = floor(at + 0.5); vec2 p = e + clamp((at - e) / max(fwidth(at), 0.0001), -0.5, 0.5);\n"
    " p = clamp(p, lim.xy, lim.zw); mediump vec4 t = textureLod(tex, vec3(p * block.x, block.y), 0.0);\n"
    " o = vec4(min(t.rgb * col.rgb, vec3(mix(col.a, 1.0, t.a))), t.a); }\n";
static const char vsShow[] = "#version 300 es\nprecision highp float; uniform vec2 rect; out vec2 at;\n"
    "void main() { vec2 p = vec2(float(gl_VertexID & 1) * 2.0, float(gl_VertexID >> 1) * 2.0);\n"
    " gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); at = vec2(p.x, 1.0 - p.y) * rect; }\n";
static const char fsShow[] = "#version 300 es\nprecision mediump float; uniform sampler2D tex; in highp vec2 at; out vec4 o;\n"
    "void main() { o = vec4(texture(tex, at).rgb, 1.0); }\n";

static GLuint Program(const char *vs, const char *fs)
{
    GLuint p = glCreateProgram();
    const char *src[2] = {vs, fs};
    char log[1024];
    GLint ok;
    for (int i = 0; i < 2; i++) {
        GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(s, 1, &src[i], NULL);
        glCompileShader(s);
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            glGetShaderInfoLog(s, sizeof(log), NULL, log);
            fprintf(stderr, "gpu: shader: %s\n%s\n", log, src[i]);
            exit(1);
        }
        glAttachShader(p, s);
    }
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        glGetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "gpu: program: %s\n", log);
        exit(1);
    }
    glUseProgram(p);
    glUniform2f(glGetUniformLocation(p, "screen"), 2.0f / (float)outW, 2.0f / (float)outH);
    glUniform1i(glGetUniformLocation(p, "tex"), 0);
    return p;
}

int GpuInit(void)
{
    static int done;
    if (done) return 1;   /* (ResetGraph calls it again) */
    done = 1;
    SoftInit();
    soft = getenv("R4_SOFT") != NULL;
    HostWindowSize(&winW, &winH);
    outW = winW, outH = winH;
    if (outW * 3 > outH * 4) outW = outH * 4 / 3; else outH = outW * 3 / 4;
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    GLint layers = 256;
    glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &layers);
    fprintf(stderr, "gpu: %s, %s; window %dx%d, picture %dx%d, %d layers\n", glGetString(GL_RENDERER), glGetString(GL_VERSION),
            winW, winH, outW, outH, layers);
    if (gfxAa > 1 && ext && strstr(ext, "GL_EXT_multisampled_render_to_texture")) {
        texMs = (TexMs)SDL_GL_GetProcAddress("glFramebufferTexture2DMultisampleEXT");
    }
    if (ext && strstr(ext, "GL_EXT_disjoint_timer_query") && !getenv("R4_NOTIMER")) {
        getQuery64 = (GetQuery64)SDL_GL_GetProcAddress("glGetQueryObjectui64vEXT");
        timersOk = getQuery64 != NULL;
        if (timersOk) glGenQueries(TIMERS, timers);
    }
    fprintf(stderr, "gpu: aa %d, bilinear %d, perspective %d, mipmaps %d, timer %d\n", texMs ? gfxAa : 1, gfxBilinear,
            gfxPerspective, gfxMipmaps, timersOk);
    progScene = Program(vsScene, fsScene);
    progFlat = Program(vsFlat, fsFlat);
    progSprite = Program(vsSprite, fsSprite);
    progShow = Program(vsShow, fsShow);
    showRect = glGetUniformLocation(progShow, "rect");
    glGenVertexArrays(1, &vaoScene);
    glBindVertexArray(vaoScene);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, VERTS_MAX / 4 * sizeof(HwVertex), NULL, GL_STREAM_DRAW);
#define ATTR(n, count, type, norm, field) \
    glEnableVertexAttribArray(n); \
    glVertexAttribPointer(n, count, type, norm, sizeof(HwVertex), (void *)offsetof(HwVertex, field))
    ATTR(0, 3, GL_FLOAT, GL_FALSE, x);
    ATTR(1, 2, GL_FLOAT, GL_FALSE, s);
    ATTR(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, r);
    ATTR(3, 1, GL_UNSIGNED_SHORT, GL_FALSE, layer);
    ATTR(4, 2, GL_UNSIGNED_BYTE, GL_TRUE, limit);
    ATTR(5, 4, GL_UNSIGNED_BYTE, GL_FALSE, u0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DITHER);
    memset(hashHead, 0xFF, sizeof(hashHead));
    glGenTextures(CLASSES, arrays);
    for (int cls = 0, id = 0; cls < CLASSES; cls++) {
        if (classCount[cls] > layers) classCount[cls] = layers;
        glBindTexture(GL_TEXTURE_2D_ARRAY, arrays[cls]);
        glTexStorage3D(GL_TEXTURE_2D_ARRAY, gfxMipmaps ? MipLevels(cls) + 1 : 1, GL_RGBA8, 16 << cls, 16 << cls, classCount[cls]);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, gfxMipmaps ? (gfxMipmaps > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST) : GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLint wrap = cls == CLASSES - 1 ? GL_REPEAT : GL_CLAMP_TO_EDGE;
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, wrap);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, wrap);
        classFirst[cls] = id;
        for (int k = 0; k < classCount[cls]; k++, id++) {
            blocks[id].cls = (uint8_t)cls;
            blocks[id].layer = (uint16_t)k;
            blocks[id].next = -1;
        }
    }
    glGenTextures(STAGING_MAX, staging);
    for (int i = 0; i < STAGING_MAX; i++) {
        glBindTexture(GL_TEXTURE_2D_ARRAY, staging[i]);
        glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, STAGING_W, STAGING_H, 1);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    gtePrecision = gfxPerspective;
    GLenum e = glGetError();
    if (e) fprintf(stderr, "gpu: GL error %04x in the set-up\n", e);
    return 1;
}

void GpuShot(const char *path) { snprintf(shotPath, sizeof(shotPath), "%s", path); lastShown = -1; seenW = 0; }

/* gpu.h -------------------------------------------------------------------------------------------------------- */

static int show24X, show24Y, show24W, show24H, show24Changed;   /* the 24-bit picture on screen (w 0: none) */
static int later24X, later24Y, later24W, later24H;

void GpuVramChanged(int x, int y, int w, int h)
{
    if (show24W && x < show24X + show24W * 3 / 2 && x + w > show24X && y < show24Y + show24H && y + h > show24Y) {
        show24Changed = 1;
    }
    SoftVramChanged(x, y, w, h);
    softShown = 0;
    if (soft) return;
    if (gpuShow24) {
        /* a movie's strips, 20 a picture: the blocks are looked through once, when it ends (GpuPresent) */
        int right = later24X + later24W > x + w ? later24X + later24W : x + w;
        int bottom = later24Y + later24H > y + h ? later24Y + later24H : y + h;
        later24X = later24W && later24X < x ? later24X : x;
        later24Y = later24W && later24Y < y ? later24Y : y;
        later24W = right - later24X, later24H = bottom - later24Y;
        return;
    }
    Invalidate(x, y, w, h);
    if (w * h <= 2) return;   /* (the game writes 2x1 pixels at 0,0 each picture, to wait for the GPU: not a picture) */
    for (int i = 0; i < buffersLen; i++) Upload(i, x, y, w, h);
}

void GpuSetDrawArea(int x, int y, int w, int h, int offsetX, int offsetY)
{
    SoftSetDrawArea(x, y, w, h, offsetX, offsetY);
    if (soft) return;
    areaBuffer = BufferAt(x, y, w, h);
    if (areaBuffer < 0 && w >= 256 && h >= 200 && x + w <= VRAM_WIDTH && y + h <= VRAM_HEIGHT) areaBuffer = BufferNew(x, y, w, h);
    areaX0 = x, areaY0 = y, areaX1 = x + w, areaY1 = y + h;
}

void GpuTriangles(const GpuDrawState *s, const GpuVertex *v, int count)
{
    softShown = 0;
    if (soft || areaBuffer < 0) {
        SoftTriangles(s, v, count);
        if (!soft && areaX1 > areaX0 && areaY1 > areaY0) Invalidate(areaX0, areaY0, areaX1 - areaX0, areaY1 - areaY0);
        return;
    }
    if (s->textured && s->depth == 3) return;
    int rect[4];
    if (!PictureRect(areaBuffer, areaX0, areaY0, areaX1 - areaX0, areaY1 - areaY0, rect)) return;
    const Buffer *b = &buffers[areaBuffer];
    int semi = s->semi == 4 ? 0 : s->semi;
    count -= count % 3;

    if (!s->textured) {
        Cmd *c = Begin(areaBuffer, KIND_FLAT, semi == 2 ? BLEND_SUBTRACT : semi < 0 ? BLEND_NONE : BLEND_OVER, 0, rect, (uint32_t)count);
        for (int i = 0; c && i < count; i++) {
            HwVertex *o = Put(c, b, &v[i]);
            if (semi == 0) o->r >>= 1, o->g >>= 1, o->b >>= 1, o->a = 128;
            else if (semi == 3) o->r >>= 2, o->g >>= 2, o->b >>= 2, o->a = 0;
            else if (semi >= 0) o->a = 0;
        }
        return;
    }
    int bu, bv, range[4], cls = BlockOf(v, count, &bu, &bv, range), size = 16 << cls;
    int filter = gfxBilinear && !psxHudPacket && !OneToOne(v);
    static const uint8_t variants[4] = {VAR_HALF, VAR_ADD, VAR_SUB_OPAQUE, VAR_QUARTER}, limits[4] = {0, 255, 255, 64};
    for (int pass = 0; pass < (semi == 2 ? 2 : 1); pass++) {
        const Block *e = BlockFor(s, semi < 0 ? VAR_OPAQUE : pass ? VAR_SUB_SEMI : variants[semi], cls, bu, bv);
        if (!e) return;
        if (semi == 2 && !(e->has & (pass ? HAS_SEMI : HAS_OPAQUE))) continue;
        Cmd *c = Begin(areaBuffer, filter ? KIND_SCENE : KIND_SPRITE, pass ? BLEND_SUBTRACT : BLEND_OVER, cls, rect, (uint32_t)count);
        uint32_t start = vertsLen;
        for (int i = 0; c && i < count; i++) {
            HwVertex *o = Put(c, b, &v[i]);
            o->layer = e->layer;
            o->limit = semi < 0 || (semi == 2 && !pass) ? 0 : limits[semi];
            if (s->raw) o->r = o->g = o->b = 128;
            if (filter) {   /* (the corners' coordinates on texel centres: no texels beyond them blended in) */
                o->s = (v[i].u - (float)bu + 0.5f) / (float)size;
                o->t = (v[i].v - (float)bv + 0.5f) / (float)size;
            } else {
                o->s = v[i].u - (float)bu;
                o->t = v[i].v - (float)bv;
                o->size = (uint8_t)(size / 16);
                int lim[4] = {range[0] - bu, range[1] - bv, range[2] - bu, range[3] - bv};
                for (int k = 0; k < 4; k++) lim[k] = lim[k] < 0 ? 0 : lim[k] > size - 1 ? size - 1 : lim[k];
                o->u0 = (uint8_t)lim[0], o->v0 = (uint8_t)lim[1], o->u1 = (uint8_t)lim[2], o->v1 = (uint8_t)lim[3];
            }
        }
        if (c && gfxSeams && filter && semi < 0 && (count == 3 || count == 6)) Widen(&verts[start], count);
    }
}

void GpuLine(const GpuDrawState *state, const GpuVertex *a, const GpuVertex *b)
{
    GpuVertex q[6], c[4];
    float dx = b->x - a->x, dy = b->y - a->y;
    float length = sqrtf(dx * dx + dy * dy);
    if (length < 0.001f) dx = 1.0f, dy = 0.0f, length = 1.0f;
    float nx = -dy / length * 0.5f, ny = dx / length * 0.5f;
    c[0] = *a, c[1] = *a, c[2] = *b, c[3] = *b;
    c[0].x += nx + 0.5f, c[0].y += ny + 0.5f;
    c[1].x -= nx - 0.5f, c[1].y -= ny - 0.5f;
    c[2].x += nx + 0.5f, c[2].y += ny + 0.5f;
    c[3].x -= nx - 0.5f, c[3].y -= ny - 0.5f;
    for (int i = 0; i < 4; i++) c[i].exactDepth = 0;
    q[0] = c[0], q[1] = c[1], q[2] = c[2], q[3] = c[1], q[4] = c[3], q[5] = c[2];
    GpuTriangles(state, q, 6);
}

void GpuFill(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
    SoftFill(x, y, w, h, r, g, b);   /* (video memory too: what is filled may be read or textured from) */
    softShown = 0;
    if (soft) return;
    Invalidate(x, y, w, h);
    for (int i = 0; i < buffersLen; i++) ClearBuffer(i, x, y, w, h, r, g, b);
}

void GpuClearArea(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b) { GpuFill(x, y, w, h, r, g, b); }

void GpuPresent(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    if (gpuShow24 || soft) {
        int same = x == seenX && y == seenY && w == seenW && h == seenH;
        if (gpuShow24 ? same && show24W && !show24Changed : same && softShown) return;
        show24X = x, show24Y = y, show24W = gpuShow24 ? w : 0, show24H = h, show24Changed = 0;
        seenX = x, seenY = y, seenW = w, seenH = h;
        softShown = 1;
        lastShown = -1;
        double t0 = Seconds();
        Replay();   /* (what was recorded before the movie) */
        glBindVertexArray(vaoScene);
        ShowVram(x, y, w, h, gpuShow24);
        gpuTimeSubmit += Seconds() - t0;
        Swap();
        return;
    }
    show24W = seenW = 0;
    if (later24W) {
        Invalidate(later24X, later24Y, later24W, later24H);
        later24W = later24H = later24X = later24Y = 0;
    }
    resizeShown = 1;
    int shown = BufferAt(x, y, w, h);
    resizeShown = 0;
    if (shown < 0) {
        shown = BufferNew(x, y, w, h);   /* a picture the CPU put in video memory */
        if (shown < 0) return;
        Upload(shown, x, y, w, h);
    }
    if (!cmdsLen && shown == lastShown) return;
    double t0 = Seconds();
    int timed = -1;
    if (timersOk) {
        TimersRead();
        if (!timerBusy[timerNext]) {
            timed = timerNext;
            timerNext = (timerNext + 1) % TIMERS;
            glBeginQuery(GL_TIME_ELAPSED_EXT, timers[timed]);
        }
    }
    int same = shown == lastShown;   /* (the game drew its next picture; the one on screen stays, unless it was drawn into) */
    for (int i = 0; i < cmdsLen && same; i++) same = cmds[i].buffer != shown;
    Replay();
    if (!same) {
        glBindVertexArray(vaoScene);
        Show(buffers[shown].tex, 1, 1);
    }
    if (timed >= 0) {
        glEndQuery(GL_TIME_ELAPSED_EXT);
        timerBusy[timed] = 1;
    }
    gpuTimeSubmit += Seconds() - t0;
    lastShown = shown;
    if (same) {
        glFlush();
        frame++;
    } else {
        Swap();
    }
}
