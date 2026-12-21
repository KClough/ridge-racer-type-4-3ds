/* R4 native: the MDEC (motion decoder) the movie player's libpress drives: run-length coded blocks in through DMA
   channel 0, 16x16 macroblocks of 15- or 24-bit pixels out through channel 1. The input is copied and its
   macroblocks found when it arrives; the output DMA decodes those it needs. On the New 3DS a thread on the third core
   decodes ahead meanwhile, each side taking the next free macroblock. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <stdio.h>
#include "hle.h"
#ifdef __3DS__
#include <3ds.h>
#endif

static uint8_t quantY[64], quantC[64];
static int16_t scale[64];
static uint32_t command, paramsLeft, paramsKind;
static uint8_t paramBytes[128];
static int paramCount;
static uint32_t *out;
static size_t outLen, outCap, outPos;
static int idctReady;

static const uint8_t zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

static void Emit(uint32_t w)
{
    if (outLen == outCap) {
        outCap = outCap ? outCap * 2 : 65536;
        out = realloc(out, outCap * 4);
    }
    out[outLen++] = w;
}

static int Signed10(uint32_t v) { return (int)((int32_t)(v << 22) >> 22); }

static int32_t cosT[8][8];   /* cosT[u][x]: the IDCT basis in 12-bit fixed point */

static void IdctInit(void)
{
    if (!idctReady) {
        for (int u = 0; u < 8; u++) {
            for (int x = 0; x < 8; x++) {
                cosT[u][x] = (int32_t)lrint(4096.0 * (u == 0 ? sqrt(0.125) : 0.5) * cos((2 * x + 1) * u * M_PI / 16));
            }
        }
        idctReady = 1;
    }
}

/* one block from the run-length halfwords into 8x8 pixels (fixed-point IDCT); halfwords used, 0 at the end */
static int Block(const uint16_t *in, int avail, const uint8_t *q, int16_t blk[64])
{
    int i = 0, k = 0;
    int32_t coef[64];
    uint32_t rows = 0;          /* the rows with a coefficient */
    uint8_t rowEnd[8] = {0};    /* one past each row's last */
    memset(coef, 0, sizeof(coef));
    while (i < avail && in[i] == 0xFE00) {
        i++;
    }
    if (i >= avail) {
        return 0;
    }
    uint32_t n = in[i++];
    int qs = (int)(n >> 10);
    int val = Signed10(n) * q[0];
    for (;;) {
        if (qs == 0) {
            val = Signed10(n) * 2;
        }
        if (val < -0x400) val = -0x400;
        if (val > 0x3FF) val = 0x3FF;
        {
            int at = qs ? zigzag[k] : k, row = at >> 3, col = (at & 7) + 1;
            coef[at] = val;
            rows |= 1u << row;
            if (rowEnd[row] < col) rowEnd[row] = (uint8_t)col;
        }
        if (i >= avail) {
            break;
        }
        n = in[i++];
        k += (int)(n >> 10) + 1;
        if (k > 63) {
            break;
        }
        val = (Signed10(n) * q[k] * qs + 4) / 8;
    }
    /* Rows, then columns; rows and columns past the last coefficient are skipped (most blocks are sparse). The basis is
       even or odd about the middle: each pair of outputs comes from one sum of the even and one of the odd terms. */
    int lastRow = 31 - __builtin_clz(rows);
    if (rows == 1 && rowEnd[0] == 1) {   /* one flat colour */
        int32_t dc = (coef[0] * cosT[0][0] + 2048) >> 12;
        int16_t v = (int16_t)((dc * cosT[0][0] + 2048) >> 12);
        for (int x = 0; x < 64; x++) blk[x] = v;
        return i;
    }
    int32_t tmp[64];
    for (int y = 0; y <= lastRow; y++) {   /* tmp[y][x] = sum_u coef[y][u] cos[u][x] */
        const int32_t *c = coef + y * 8;
        int32_t *t = tmp + y * 8;
        int e = rowEnd[y];
        if (e == 0) {
            memset(t, 0, 8 * sizeof(t[0]));
        } else if (e == 1) {
            int32_t dc = (c[0] * cosT[0][0] + 2048) >> 12;
            for (int x = 0; x < 8; x++) t[x] = dc;
        } else {
            for (int x = 0; x < 4; x++) {
                int32_t a = c[0] * cosT[0][x] + 2048, b = c[1] * cosT[1][x];
                for (int u = 2; u < e; u += 2) {
                    a += c[u] * cosT[u][x];
                    b += c[u + 1] * cosT[u + 1][x];
                }
                t[x] = (a + b) >> 12;
                t[7 - x] = (a - b) >> 12;
            }
        }
    }
    for (int x = 0; x < 8; x++) {   /* columns, over the rows that have anything */
        const int32_t *t = tmp + x;
        if (lastRow == 0) {
            int16_t v = (int16_t)((t[0] * cosT[0][0] + 2048) >> 12);
            for (int y = 0; y < 8; y++) blk[y * 8 + x] = v;
            continue;
        }
        for (int y = 0; y < 4; y++) {
            int32_t a = t[0] * cosT[0][y] + 2048, b = t[8] * cosT[1][y];
            for (int v = 2; v <= lastRow; v += 2) {
                a += t[v * 8] * cosT[v][y];
                if (v < lastRow) b += t[v * 8 + 8] * cosT[v + 1][y];
            }
            blk[y * 8 + x] = (int16_t)((a + b) >> 12);
            blk[(7 - y) * 8 + x] = (int16_t)((a - b) >> 12);
        }
    }
    return i;
}

static inline int Clamp(int v) { return v < -128 ? -128 : v > 127 ? 127 : v; }

/* Colour pictures: the macroblocks of the input being decoded, each with its place in the output */
#define PIECES_MAX 1200               /* (640x480) */
static uint16_t *pieceIn;             /* the input, copied: the game fills its buffer again meanwhile */
static int pieceAt[PIECES_MAX + 1], pieceCap;
static int pieces, pieceWords;        /* how many, and the output words of each */
static volatile int pieceNext;        /* the next to be taken (atomic) */
static volatile uint8_t pieceDone[PIECES_MAX];

static void Piece(const uint16_t *in, int count, uint32_t *to)
{
    int depth = (int)((command >> 27) & 3), sign = (command >> 26) & 1, bit15 = (command >> 25) & 1;
    int16_t cr[64], cb[64], y[4][64];
    int pos = Block(in, count, quantC, cr);
    pos += Block(in + pos, count - pos, quantC, cb);
    for (int b = 0; b < 4; b++) {
        pos += Block(in + pos, count - pos, quantY, y[b]);
    }
    uint32_t small[16 * 16 * 3 / 4], *rgbWords = depth == 2 ? to : small;   /* 24-bit: straight into the output */
    uint8_t (*rgb)[16][3] = (uint8_t (*)[16][3])rgbWords;
    int bias = sign ? 0 : 128;
    for (int py = 0; py < 16; py++) {
        uint8_t *o = &rgb[py][0][0];
        const int16_t *luma = &y[(py >> 3) * 2][(py & 7) * 8];
        const int16_t *red = &cr[(py >> 1) * 8], *blue = &cb[(py >> 1) * 8];
        for (int cx = 0; cx < 8; cx++) {   /* two pixels share a colour */
            if (cx == 4) luma += 64 - 8;   /* (the block to the right) */
            int R = red[cx], B = blue[cx];
            int dr = (359 * R) >> 8, dg = (88 * B + 183 * R) >> 8, db = (454 * B) >> 8;
            for (int k = 0; k < 2; k++, o += 3) {
                int Y = *luma++;
                o[0] = (uint8_t)(Clamp(Y + dr) + bias);
                o[1] = (uint8_t)(Clamp(Y - dg) + bias);
                o[2] = (uint8_t)(Clamp(Y + db) + bias);
            }
        }
    }
    if (depth == 3) {   /* 15-bit */
        for (int py = 0; py < 16; py++) {
            for (int px = 0; px < 16; px += 2) {
                uint32_t a = (rgb[py][px][0] >> 3) | ((rgb[py][px][1] >> 3) << 5) | ((rgb[py][px][2] >> 3) << 10) | (bit15 << 15);
                uint32_t c = (rgb[py][px + 1][0] >> 3) | ((rgb[py][px + 1][1] >> 3) << 5) | ((rgb[py][px + 1][2] >> 3) << 10) | (bit15 << 15);
                *to++ = a | (c << 16);
            }
        }
    }
}

/* the halfwords of one block, as Block counts them */
static int BlockLength(const uint16_t *in, int avail)
{
    int i = 0, k = 0;
    while (i < avail && in[i] == 0xFE00) {
        i++;
    }
    if (i >= avail) {
        return 0;
    }
    i++;
    while (i < avail) {
        k += (in[i++] >> 10) + 1;
        if (k > 63) {
            break;
        }
    }
    return i;
}

/* takes the next macroblock and decodes it; 0: none left */
static int TakePiece(void)
{
    if (pieceNext >= pieces) {
        return 0;
    }
    int n = __atomic_fetch_add(&pieceNext, 1, __ATOMIC_ACQ_REL);
    if (n >= pieces) {
        return 0;
    }
    Piece(pieceIn + pieceAt[n], pieceAt[n + 1] - pieceAt[n], out + (size_t)n * (size_t)pieceWords);
    __atomic_store_n(&pieceDone[n], 1, __ATOMIC_RELEASE);
    return 1;
}

#ifdef __3DS__
static Thread helper;
static LightEvent helperGo;
static volatile int helperBusy, helperQuit;

static void HelperMain(void *arg)
{
    (void)arg;
    for (;;) {
        LightEvent_Wait(&helperGo);
        if (helperQuit) {
            return;
        }
        while (TakePiece()) { }
        __atomic_store_n(&helperBusy, 0, __ATOMIC_RELEASE);
    }
}

static void HelperStart(void)
{
    static int tried;
    if (!tried) {
        tried = 1;
        bool isNew = false;
        s32 priority = 0x30;
        APT_CheckNew3DS(&isNew);
        svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
        LightEvent_Init(&helperGo, RESET_ONESHOT);
        if (isNew) {
            helper = threadCreate(HelperMain, NULL, 32 * 1024, priority, 2, false);
        }
    }
    if (helper) {
        helperBusy = 1;
        LightEvent_Signal(&helperGo);
    }
}

static void HelperWait(void) { svcSleepThread(50000); }

/* nothing of the picture is being decoded any more (what was not taken stays undone) */
static void StopPieces(void)
{
    __atomic_store_n(&pieceNext, pieces, __ATOMIC_RELEASE);
    while (__atomic_load_n(&helperBusy, __ATOMIC_ACQUIRE)) {
        HelperWait();
    }
    pieces = 0;
}

void mdec_exit(void)
{
    if (helper) {
        StopPieces();
        helperQuit = 1;
        LightEvent_Signal(&helperGo);
        threadJoin(helper, U64_MAX);
        threadFree(helper);
        helper = NULL;
    }
}
#else
static void HelperStart(void) { }
static void HelperWait(void) { }
static void StopPieces(void) { pieces = 0; }
#endif

/* every output word before this one decoded */
static void FinishPieces(size_t words)
{
    int need = pieces && words ? (int)((words - 1) / (size_t)pieceWords) + 1 : 0;
    if (need > pieces) {
        need = pieces;
    }
    for (int n = 0; n < need; n++) {
        while (!__atomic_load_n(&pieceDone[n], __ATOMIC_ACQUIRE)) {
            if (!TakePiece()) {
                HelperWait();   /* (the helper has it) */
            }
        }
    }
}

static void Macroblocks(const uint16_t *in, int count)
{
    int depth = (int)((command >> 27) & 3), sign = (command >> 26) & 1;
    int pos = 0;
    IdctInit();
    if (depth >= 2) {
        StopPieces();   /* (a command's input comes in one DMA) */
        if (count > pieceCap) {
            pieceCap = count;
            pieceIn = realloc(pieceIn, (size_t)pieceCap * 2);
        }
        memcpy(pieceIn, in, (size_t)count * 2);
        int found = 0;
        while (found < PIECES_MAX) {
            int at = pos, b = 0;
            for (; b < 6; b++) {
                int used = BlockLength(pieceIn + at, count - at);
                if (!used) break;
                at += used;
            }
            if (b < 6) break;
            pieceAt[found++] = pos;
            pos = at;
        }
        pieceAt[found] = pos;
        pieceWords = depth == 3 ? 16 * 16 / 2 : 16 * 16 * 3 / 4;
        size_t need = (size_t)found * (size_t)pieceWords;
        if (need > outCap) {
            outCap = need;
            out = realloc(out, outCap * 4);
        }
        outPos = 0;
        outLen = need;
        memset((void *)pieceDone, 0, sizeof(pieceDone));
        pieces = found;
        __atomic_store_n(&pieceNext, 0, __ATOMIC_RELEASE);
        HelperStart();
        return;
    }
    while (pos < count) {
        int used;
        int16_t m[64];
        if (!(used = Block(in + pos, count - pos, quantY, m))) break;
        pos += used;
        for (int i = 0; i < 64; i += (depth == 0 ? 8 : 4)) {
            uint32_t w = 0;
            for (int j = 0; j < (depth == 0 ? 8 : 4); j++) {
                int v = Clamp(m[i + j]) + (sign ? 0 : 128);
                w |= depth == 0 ? (uint32_t)((v >> 4) & 15) << (4 * j) : (uint32_t)(v & 255) << (8 * j);
            }
            Emit(w);
        }
    }
}

void mdec_write_command(uint32_t w)
{
    if (paramsLeft) {   /* table words through the command port (when not by DMA) */
        for (int b = 0; b < 4 && paramCount < 128; b++) {
            paramBytes[paramCount++] = (uint8_t)(w >> (8 * b));
        }
        if (--paramsLeft == 0) {
            if (paramsKind == 2) {
                memcpy(quantY, paramBytes, 64);
                if (paramCount >= 128) memcpy(quantC, paramBytes + 64, 64);
            } else {
                memcpy(scale, paramBytes, 128);
            }
        }
        return;
    }
    StopPieces();   /* (the decoding reads the command and the tables) */
    command = w;
    if (hle_trace > 2) guest_log("mdec cmd %08x", w);
    switch (w >> 29) {
    case 1:
        outLen = outPos = 0;
        break;
    case 2:
        paramsKind = 2;
        paramsLeft = (w & 1) ? 32 : 16;
        paramCount = 0;
        break;
    case 3:
        paramsKind = 3;
        paramsLeft = 32;
        paramCount = 0;
        break;
    }
}

void mdec_write_control(uint32_t w)
{
    if (w & 0x80000000u) {
        paramsLeft = 0;
        StopPieces();
        outLen = outPos = 0;
    }
}

uint32_t mdec_status(void)
{
    return (outPos >= outLen ? 0x80000000u : 0) | 0x00040000u;
}

/* DMA channel 0: words into the MDEC (macroblock data or tables) */
void mdec_dma_in(uint32_t addr, uint32_t words)
{
    if (hle_trace > 2) guest_log("mdec in %08x %u words (out %zu)", addr, words, outLen);
    if (paramsLeft) {
        for (uint32_t i = 0; i < words; i++) {
            mdec_write_command(LW(addr + 4 * i));
        }
        return;
    }
    if ((command >> 29) == 1) {
        Macroblocks((const uint16_t *)G2H(addr), (int)(words * 2));
    }
}

/* DMA channel 1: decoded pixels out */
void mdec_dma_out(uint32_t addr, uint32_t words)
{
    if (hle_trace > 2) guest_log("mdec out %08x %u words (pos %zu of %zu)", addr, words, outPos, outLen);
    size_t n = outLen - outPos < words ? outLen - outPos : words;
    uint8_t *dst = G2H(addr);
    FinishPieces(outPos + n);
    if (n) memcpy(dst, out + outPos, n * 4);
    memset(dst + n * 4, 0, (words - n) * 4);
    outPos += n;
}
