/* R4 native: the GTE's commands, integer, after psx-spx (results and flags as the console's).
   Replaces the WipEout XL rewrite's gte.c, whose float precise-vertex machinery cost most of a race frame. */
#include "gte.h"

#ifndef R4_XLATE   /* (else beside the RAM, xlate_mem.S) */
GteRegs gte;
#endif
int gtePrecision;

static uint32_t flag;
static int sf, lm;
static uint8_t unr[257];
static int unrReady;
unsigned depthRecords, depthLookups, depthHits;
uint32_t depthSampleKey[8], depthSampleQuery[8];
static inline void DepthRecord(uint32_t sxy, uint32_t z);

#define D gte.d
#define C gte.c

static inline int16_t Lo16(int32_t v) { return (int16_t)(v & 0xFFFF); }
static inline int16_t Hi16(int32_t v) { return (int16_t)((uint32_t)v >> 16); }

/* MAC1-3 accumulate in 44 bits; overflow flags per component */
static inline int64_t A(int i, int64_t v)
{
    if (v > 0x7FFFFFFFFFFLL) flag |= 1u << (30 - i);
    else if (v < -0x80000000000LL) flag |= 1u << (27 - i);
    return (v << 20) >> 20;
}

static inline int32_t Lim(int i, int64_t v, int lmOn)
{
    int32_t lo = lmOn ? 0 : -0x8000;
    if (v < lo) { flag |= 1u << (24 - i); return lo; }
    if (v > 0x7FFF) { flag |= 1u << (24 - i); return 0x7FFF; }
    return (int32_t)v;
}

static inline int64_t F(int64_t v)   /* MAC0 */
{
    if (v > 0x7FFFFFFFLL) flag |= 1u << 16;
    else if (v < -0x80000000LL) flag |= 1u << 15;
    return v;
}

static inline void SetMacIr(int64_t m1, int64_t m2, int64_t m3, int lmOn)
{
    D[25] = (int32_t)(m1 >> sf), D[26] = (int32_t)(m2 >> sf), D[27] = (int32_t)(m3 >> sf);
    D[9] = Lim(0, D[25], lmOn), D[10] = Lim(1, D[26], lmOn), D[11] = Lim(2, D[27], lmOn);
}

static void Matrix(int base, int32_t m[3][3])
{
    m[0][0] = Lo16(C[base]), m[0][1] = Hi16(C[base]), m[0][2] = Lo16(C[base + 1]);
    m[1][0] = Hi16(C[base + 1]), m[1][1] = Lo16(C[base + 2]), m[1][2] = Hi16(C[base + 2]);
    m[2][0] = Lo16(C[base + 3]), m[2][1] = Hi16(C[base + 3]), m[2][2] = Lo16(C[base + 4]);
}

static inline void Vertex(int n, int32_t v[3])
{
    v[0] = Lo16(D[2 * n]), v[1] = Hi16(D[2 * n]), v[2] = Lo16(D[2 * n + 1]);
}

static uint32_t Divide(uint32_t h, uint32_t sz3)
{
    if (h >= sz3 * 2) {
        flag |= 1u << 17;
        return 0x1FFFF;
    }
    if (!unrReady) {
        for (int i = 0; i < 257; i++) {
            int v = (0x40000 / (i + 0x100) + 1) / 2 - 0x101;
            unr[i] = (uint8_t)(v < 0 ? 0 : v);
        }
        unrReady = 1;
    }
    int z = __builtin_clz(sz3 & 0xFFFF) - 16;
    uint32_t n = h << z, d = sz3 << z;
    uint32_t u = unr[(d - 0x7FC0) >> 7] + 0x101;
    d = (0x2000080 - d * u) >> 8;
    d = (0x0000080 + d * u) >> 8;
    uint32_t r = (uint32_t)(((uint64_t)n * d + 0x8000) >> 16);
    return r > 0x1FFFF ? 0x1FFFF : r;
}

/* rotation, translation, perspective of vertex n (last: depth cue too) */
static void Rtp(int n, int last)
{
    int32_t m[3][3], v[3];
    Matrix(0, m);
    Vertex(n, v);
    int64_t mac[3];
    for (int i = 0; i < 3; i++) {
        int64_t a = (int64_t)C[5 + i] << 12;
        a = A(i, a + (int64_t)m[i][0] * v[0]);
        a = A(i, a + (int64_t)m[i][1] * v[1]);
        a = A(i, a + (int64_t)m[i][2] * v[2]);
        mac[i] = a;
    }
    D[25] = (int32_t)(mac[0] >> sf), D[26] = (int32_t)(mac[1] >> sf), D[27] = (int32_t)(mac[2] >> sf);
    D[9] = Lim(0, D[25], lm);
    D[10] = Lim(1, D[26], lm);
    /* IR3's flag is from MAC3 SAR 12 whatever sf is */
    {
        int32_t z = D[27];
        int32_t lo = lm ? 0 : -0x8000;
        D[11] = z < lo ? lo : z > 0x7FFF ? 0x7FFF : z;
        int64_t f = mac[2] >> 12;
        if (f < -0x8000 || f > 0x7FFF) flag |= 1u << 22;
    }
    int64_t zs = mac[2] >> 12;
    D[16] = D[17], D[17] = D[18], D[18] = D[19];
    if (zs < 0) { zs = 0; flag |= 1u << 18; }
    if (zs > 0xFFFF) { zs = 0xFFFF; flag |= 1u << 18; }
    D[19] = (int32_t)zs;
    uint32_t q = Divide((uint16_t)C[26], (uint32_t)D[19]);
    int64_t x = F((int64_t)q * D[9] + C[24]) >> 16;
    int64_t y = F((int64_t)q * D[10] + C[25]) >> 16;
    if (x < -0x400) { x = -0x400; flag |= 1u << 14; }
    if (x > 0x3FF) { x = 0x3FF; flag |= 1u << 14; }
    if (y < -0x400) { y = -0x400; flag |= 1u << 13; }
    if (y > 0x3FF) { y = 0x3FF; flag |= 1u << 13; }
    D[12] = D[13], D[13] = D[14];
    D[14] = (int32_t)(((uint32_t)y << 16) | ((uint32_t)x & 0xFFFF));
    if (gtePrecision && D[19] > 0) {
        DepthRecord((uint32_t)D[14], (uint32_t)D[19]);
    }
    if (last) {
        int64_t m0 = F((int64_t)q * (int16_t)C[27] + C[28]);
        D[24] = (int32_t)m0;
        int64_t ir0 = m0 >> 12;
        if (ir0 < 0) { ir0 = 0; flag |= 1u << 12; }
        if (ir0 > 0x1000) { ir0 = 0x1000; flag |= 1u << 12; }
        D[8] = (int32_t)ir0;
    }
}

/* ---- depths for the stereo: each projection's screen position and depth, found again by the GPU (gpu.c) ---- */
#define DEPTHS 16384
static uint32_t depthKey[DEPTHS], depthGen[DEPTHS];
static uint16_t depthZ[DEPTHS];
static uint8_t depthMixed[DEPTHS];   /* vertices of different depths at this position: no telling whose it is */
static uint32_t gen = 1;

static inline unsigned DepthSlot(uint32_t sxy)
{
    return (sxy * 2654435761u) >> 18;   /* (14 bits) */
}

static inline void DepthRecord(uint32_t sxy, uint32_t z)
{
    depthRecords++;
#ifndef __3DS__
    if (depthRecords % 100003 < 8) depthSampleKey[depthRecords % 100003] = sxy;
#endif
    unsigned s = DepthSlot(sxy);
    for (int k = 0; k < 8; k++, s = (s + 1) & (DEPTHS - 1)) {
        if (depthGen[s] != gen || depthKey[s] == sxy) {
            if (depthGen[s] == gen) {
                uint32_t other = depthZ[s];
                if ((other > z ? other - z : z - other) > z / 16 + 1) {
                    depthMixed[s] = 1;
                }
                if (other < z) {
                    return;   /* (two at one position: the nearer) */
                }
            } else {
                depthMixed[s] = 0;
            }
            depthKey[s] = sxy, depthZ[s] = (uint16_t)z, depthGen[s] = gen;
            return;
        }
    }
}

int GteDepthAt(uint32_t sxy, int *mixed)
{
    depthLookups++;
#ifndef __3DS__
    if (depthLookups % 100003 < 8) depthSampleQuery[depthLookups % 100003] = sxy;
#endif
    unsigned s = DepthSlot(sxy);
    for (int k = 0; k < 8; k++, s = (s + 1) & (DEPTHS - 1)) {
        if (depthGen[s] != gen && depthGen[s] != gen - 1) {
            return 0;   /* (the picture being drawn was projected in the generation before, or this one) */
        }
        if (depthKey[s] == sxy) {
            depthHits++;
            *mixed = depthMixed[s];
            return depthZ[s];
        }
    }
    return 0;
}

void GteDepthNextFrame(void)
{
    gen++;
}

static void PushColour(int64_t r, int64_t g, int64_t b)
{
    int32_t c[3] = {(int32_t)(r >> 4), (int32_t)(g >> 4), (int32_t)(b >> 4)};
    uint32_t out = (uint32_t)D[6] & 0xFF000000u;
    for (int i = 0; i < 3; i++) {
        if (c[i] < 0) { c[i] = 0; flag |= 1u << (21 - i); }
        if (c[i] > 255) { c[i] = 255; flag |= 1u << (21 - i); }
        out |= (uint32_t)c[i] << (8 * i);
    }
    D[20] = D[21], D[21] = D[22], D[22] = (int32_t)out;
}

/* [MAC] = (translation SHL 12 + matrix * vector) SAR sf, IR = saturated */
static void MulMatrix(const int32_t m[3][3], const int32_t v[3], const int64_t t[3])
{
    int64_t r[3];
    for (int i = 0; i < 3; i++) {
        int64_t a = t[i];
        if ((uint64_t)(a + (1LL << 42)) < (1ULL << 43)) {   /* (no step can overflow) */
            r[i] = a + (int64_t)m[i][0] * v[0] + (int64_t)m[i][1] * v[1] + (int64_t)m[i][2] * v[2];
            continue;
        }
        a = A(i, a + (int64_t)m[i][0] * v[0]);
        a = A(i, a + (int64_t)m[i][1] * v[1]);
        a = A(i, a + (int64_t)m[i][2] * v[2]);
        r[i] = a;
    }
    SetMacIr(r[0], r[1], r[2], lm);
}

static void Light(int n)
{
    int32_t m[3][3], v[3], ir[3];
    int64_t zero[3] = {0, 0, 0}, bk[3] = {(int64_t)C[13] << 12, (int64_t)C[14] << 12, (int64_t)C[15] << 12};
    Matrix(8, m);
    Vertex(n, v);
    MulMatrix(m, v, zero);
    ir[0] = D[9], ir[1] = D[10], ir[2] = D[11];
    Matrix(16, m);
    MulMatrix(m, ir, bk);
}

static void Cc(void)   /* BK + LCM * IR */
{
    int32_t m[3][3], ir[3] = {D[9], D[10], D[11]};
    int64_t bk[3] = {(int64_t)C[13] << 12, (int64_t)C[14] << 12, (int64_t)C[15] << 12};
    Matrix(16, m);
    MulMatrix(m, ir, bk);
}

/* depth cue of the unshifted [m] toward the far colour by IR0, then MAC/IR and the colour FIFO */
static void Cue(int64_t m0, int64_t m1, int64_t m2)
{
    int64_t m[3] = {m0, m1, m2};
    int32_t ir0 = (int16_t)D[8];
    for (int i = 0; i < 3; i++) {
        int64_t fc = (int64_t)C[21 + i] << 12;
        int32_t t = Lim(i, A(i, fc - m[i]) >> sf, 0);
        m[i] = A(i, (int64_t)t * ir0 + m[i]);
    }
    SetMacIr(m[0], m[1], m[2], lm);
    PushColour(D[25], D[26], D[27]);
}

static void ColourTimes(int64_t out[3])
{
    uint32_t rgbc = (uint32_t)D[6];
    out[0] = ((int64_t)(rgbc & 0xFF) * D[9]) << 4;
    out[1] = ((int64_t)((rgbc >> 8) & 0xFF) * D[10]) << 4;
    out[2] = ((int64_t)((rgbc >> 16) & 0xFF) * D[11]) << 4;
}

static void Nccs(int n)
{
    int64_t m[3];
    Light(n);
    ColourTimes(m);
    SetMacIr(m[0], m[1], m[2], lm);
    PushColour(D[25], D[26], D[27]);
}

static void Ncds(int n)
{
    int64_t m[3];
    Light(n);
    ColourTimes(m);
    Cue(m[0], m[1], m[2]);
}

static void Ncs(int n)
{
    Light(n);
    PushColour(D[25], D[26], D[27]);
}

static void Dpcs(uint32_t rgb)
{
    Cue((int64_t)(rgb & 0xFF) << 16, (int64_t)((rgb >> 8) & 0xFF) << 16, (int64_t)((rgb >> 16) & 0xFF) << 16);
}

static void Mvmva(uint32_t cmd)
{
    int mx = (cmd >> 17) & 3, vv = (cmd >> 15) & 3, cv = (cmd >> 13) & 3;
    int32_t m[3][3], v[3];
    if (mx == 3) {
        int32_t r = (int32_t)((uint32_t)D[6] & 0xFF) << 4;
        m[0][0] = -r, m[0][1] = r, m[0][2] = (int16_t)D[8];
        m[1][0] = m[1][1] = m[1][2] = Lo16(C[1]);
        m[2][0] = m[2][1] = m[2][2] = Lo16(C[2]);
    } else {
        Matrix(mx * 8, m);
    }
    if (vv == 3) {
        v[0] = D[9], v[1] = D[10], v[2] = D[11];
    } else {
        Vertex(vv, v);
    }
    int64_t t[3] = {0, 0, 0};
    if (cv == 0 || cv == 1 || cv == 2) {
        int base = cv == 0 ? 5 : cv == 1 ? 13 : 21;
        for (int i = 0; i < 3; i++) t[i] = (int64_t)C[base + i] << 12;
    }
    if (cv == 2) {
        /* the far colour vector: the first column's product only sets flags (a console bug) */
        int64_t r[3];
        for (int i = 0; i < 3; i++) {
            Lim(i, A(i, t[i] + (int64_t)m[i][0] * v[0]) >> sf, 0);
            int64_t a = A(i, (int64_t)m[i][1] * v[1]);
            r[i] = A(i, a + (int64_t)m[i][2] * v[2]);
        }
        SetMacIr(r[0], r[1], r[2], lm);
        return;
    }
    MulMatrix(m, v, t);
}

void GteWriteLzcs(int32_t v)
{
    D[30] = v;
    uint32_t u = (uint32_t)(v < 0 ? ~v : v);
    D[31] = u ? __builtin_clz(u) : 32;
}

extern uint64_t prof_gte_ops;

unsigned gteOpCount[64];

/* ---- the commands a race is made of, with the same results and flags as the general code below ----
   Their translations are far inside the 44-bit range in practice; when one is not, the general code runs. */
#define FAST static inline __attribute__((always_inline))

FAST int32_t Dot(int32_t a, int32_t b, int32_t c, int32_t x, int32_t y, int32_t z)   /* (a*x + b*y + c*z) >> 12 */
{
    int64_t t = (int64_t)(a * x) + (b * y);
    t += c * z;
    return (int32_t)(t >> 12);
}

FAST int32_t Sat16(int32_t v, uint32_t bit, uint32_t *fl)
{
    if (__builtin_expect(v != (int16_t)v, 0)) {
        *fl |= bit;
        return v < 0 ? -0x8000 : 0x7FFF;
    }
    return v;
}

FAST void Over32(int64_t v, uint32_t *fl)   /* F() */
{
    if (__builtin_expect((int32_t)(v >> 32) != (int32_t)v >> 31, 0)) {
        *fl |= v < 0 ? 1u << 15 : 1u << 16;
    }
}

FAST int32_t Screen(uint32_t q, int32_t ir, int32_t offset, uint32_t bit, uint32_t *fl)
{
    int64_t v = (int64_t)(int32_t)q * ir + offset;
    Over32(v, fl);
    int32_t x = (int32_t)(v >> 16);
    if (__builtin_expect((uint32_t)(x + 0x400) > 0x7FF, 0)) {
        *fl |= bit;
        x = x < 0 ? -0x400 : 0x3FF;
    }
    return x;
}

FAST void Finish(uint32_t fl)
{
    C[31] = (int32_t)(fl & 0x7F87E000u ? fl | 0x80000000u : fl);
}

/* RTPS and RTPT, sf 12, lm 0 */
FAST void Project(int count)
{
    int32_t tx = C[5], ty = C[6], tz = C[7];
    uint32_t fl = 0;
    int32_t c0 = C[0], c1 = C[1], c2 = C[2], c3 = C[3], m22 = Lo16(C[4]);
    int32_t m00 = Lo16(c0), m01 = Hi16(c0), m02 = Lo16(c1), m10 = Hi16(c1), m11 = Lo16(c2), m12 = Hi16(c2);
    int32_t m20 = Lo16(c3), m21 = Hi16(c3);
    uint32_t h = (uint16_t)C[26], q = 0;
    int32_t ofx = C[24], ofy = C[25], mx = 0, my = 0, mz = 0, ix = 0, iy = 0;
    if (count == 3) {
        D[16] = D[19];
    } else {
        D[16] = D[17], D[17] = D[18], D[18] = D[19];
        D[12] = D[13], D[13] = D[14];
    }
    for (int n = 0; n < count; n++) {
        int32_t xy = D[2 * n], vx = Lo16(xy), vy = Hi16(xy), vz = Lo16(D[2 * n + 1]);
        mx = tx + Dot(m00, m01, m02, vx, vy, vz);
        my = ty + Dot(m10, m11, m12, vx, vy, vz);
        mz = tz + Dot(m20, m21, m22, vx, vy, vz);
        ix = Sat16(mx, 1u << 24, &fl);
        iy = Sat16(my, 1u << 23, &fl);
        uint32_t z = (uint32_t)mz;
        if (__builtin_expect(z > 0x7FFF, 0)) {
            if (mz > 0x7FFF || mz < -0x8000) fl |= 1u << 22;
            if (z > 0xFFFF) {
                fl |= 1u << 18;
                z = mz < 0 ? 0 : 0xFFFF;
            }
        }
        if (h >= z * 2) {
            fl |= 1u << 17;
            q = 0x1FFFF;
        } else {
            int sh = __builtin_clz(z) - 16;
            uint32_t d = z << sh, u = unr[(d - 0x7FC0) >> 7] + 0x101u;
            d = (0x2000080 - d * u) >> 8;
            d = (0x0000080 + d * u) >> 8;
            q = (uint32_t)(((uint64_t)(h << sh) * d + 0x8000) >> 16);
            if (q > 0x1FFFF) q = 0x1FFFF;
        }
        int32_t x = Screen(q, ix, ofx, 1u << 14, &fl);
        int32_t y = Screen(q, iy, ofy, 1u << 13, &fl);
        uint32_t sxy = ((uint32_t)y << 16) | ((uint32_t)x & 0xFFFF);
        int slot = count == 3 ? n : 2;
        D[17 + slot] = (int32_t)z;
        D[12 + slot] = (int32_t)sxy;
        if (gtePrecision && z) {
            DepthRecord(sxy, z);
        }
    }
    D[25] = mx, D[26] = my, D[27] = mz;
    D[9] = ix, D[10] = iy;
    D[11] = mz < -0x8000 ? -0x8000 : mz > 0x7FFF ? 0x7FFF : mz;
    int64_t m0 = (int64_t)(int32_t)q * (int16_t)C[27] + C[28];
    Over32(m0, &fl);
    D[24] = (int32_t)m0;
    int32_t ir0 = (int32_t)(m0 >> 12);
    if ((uint32_t)ir0 > 0x1000) {
        fl |= 1u << 12;
        ir0 = ir0 < 0 ? 0 : 0x1000;
    }
    D[8] = ir0;
    Finish(fl);
}

static void UnrInit(void)
{
    for (int i = 0; i < 257; i++) {
        int v = (0x40000 / (i + 0x100) + 1) / 2 - 0x101;
        unr[i] = (uint8_t)(v < 0 ? 0 : v);
    }
    unrReady = 1;
}

FAST int Ordinary(void)   /* the translation inside 31 bits (no overflow possible), the table ready */
{
    if (__builtin_expect(!unrReady, 0)) UnrInit();
    return (int32_t)(((uint32_t)C[5] + 0x40000000u) | ((uint32_t)C[6] + 0x40000000u) | ((uint32_t)C[7] + 0x40000000u)) >= 0;
}

void GteRtps(void)
{
    if (!Ordinary()) { GteExecute(0x0180001); return; }
    prof_gte_ops++;
    Project(1);
}

void GteRtpt(void)
{
    if (!Ordinary()) { GteExecute(0x0280030); return; }
    prof_gte_ops++;
    Project(3);
}

void GteNclip(void)
{
    uint32_t fl = 0;
    int32_t a = D[12], b = D[13], c = D[14];
    int32_t y0 = Hi16(a), y1 = Hi16(b), y2 = Hi16(c);
    int64_t m = (int64_t)Lo16(a) * (y1 - y2);
    m += (int64_t)Lo16(b) * (y2 - y0);
    m += (int64_t)Lo16(c) * (y0 - y1);
    prof_gte_ops++;
    Over32(m, &fl);
    D[24] = (int32_t)m;
    Finish(fl);
}

FAST void Average(int32_t scale, int32_t sum)
{
    uint32_t fl = 0;
    int64_t m = (int64_t)scale * sum;
    prof_gte_ops++;
    Over32(m, &fl);
    D[24] = (int32_t)m;
    int32_t z = (int32_t)(m >> 12);
    if ((uint32_t)z > 0xFFFF) {
        fl |= 1u << 18;
        z = z < 0 ? 0 : 0xFFFF;
    }
    D[7] = z;
    Finish(fl);
}

void GteAvsz3(void) { Average((int16_t)C[29], D[17] + D[18] + D[19]); }
void GteAvsz4(void) { Average((int16_t)C[30], D[16] + D[17] + D[18] + D[19]); }

/* the depth cue of one colour (20.12) toward the far colour, sf 12, lm 0 */
FAST int32_t CueOne(int32_t m, int32_t fc, int32_t ir0, int i, uint32_t *out, uint32_t *fl)
{
    int32_t t = Sat16(((fc << 12) - m) >> 12, 1u << (24 - i), fl);
    int32_t mac = (t * ir0 + m) >> 12;
    D[25 + i] = mac;
    D[9 + i] = Sat16(mac, 1u << (24 - i), fl);
    int32_t c = mac >> 4;
    if ((uint32_t)c > 255) {
        c = c < 0 ? 0 : 255;
        *fl |= 1u << (21 - i);
    }
    *out |= (uint32_t)c << (8 * i);
    return c;
}

FAST int CueOrdinary(void)
{
    return (((uint32_t)C[21] + 0x20000u) | ((uint32_t)C[22] + 0x20000u) | ((uint32_t)C[23] + 0x20000u)) < 0x40000u;
}

FAST void CueAll(int32_t r, int32_t g, int32_t b, uint32_t *fl)
{
    int32_t ir0 = (int16_t)D[8];
    uint32_t out = (uint32_t)D[6] & 0xFF000000u;
    CueOne(r, C[21], ir0, 0, &out, fl);
    CueOne(g, C[22], ir0, 1, &out, fl);
    CueOne(b, C[23], ir0, 2, &out, fl);
    D[20] = D[21], D[21] = D[22], D[22] = (int32_t)out;
}

void GteDpcs(void)
{
    if (!CueOrdinary()) { GteExecute(0x0780010); return; }
    uint32_t fl = 0, c = (uint32_t)D[6];
    prof_gte_ops++;
    CueAll((int32_t)(c & 0xFF) << 16, (int32_t)((c >> 8) & 0xFF) << 16, (int32_t)((c >> 16) & 0xFF) << 16, &fl);
    Finish(fl);
}

void GteDpct(void)
{
    if (!CueOrdinary()) { GteExecute(0x0F8002A); return; }
    uint32_t fl = 0;
    prof_gte_ops++;
    for (int k = 0; k < 3; k++) {
        uint32_t c = (uint32_t)D[20];
        CueAll((int32_t)(c & 0xFF) << 16, (int32_t)((c >> 8) & 0xFF) << 16, (int32_t)((c >> 16) & 0xFF) << 16, &fl);
    }
    Finish(fl);
}

void GteIntpl(void)
{
    int32_t r = D[9], g = D[10], b = D[11];
    if (!CueOrdinary() || r != (int16_t)r || g != (int16_t)g || b != (int16_t)b) { GteExecute(0x0980011); return; }
    uint32_t fl = 0;
    prof_gte_ops++;
    CueAll(r << 12, g << 12, b << 12, &fl);
    Finish(fl);
}

void GteExecute(uint32_t cmd)
{
    prof_gte_ops++;
    gteOpCount[cmd & 63]++;
    sf = (cmd >> 19) & 1 ? 12 : 0;
    lm = (cmd >> 10) & 1;
    flag = 0;
    switch (cmd & 0x3F) {
    case 0x01: Rtp(0, 1); break;                                                     /* RTPS */
    case 0x30: Rtp(0, 0); Rtp(1, 0); Rtp(2, 1); break;                              /* RTPT */
    case 0x06: {                                                                     /* NCLIP */
        int64_t x0 = Lo16(D[12]), y0 = Hi16(D[12]), x1 = Lo16(D[13]), y1 = Hi16(D[13]);
        int64_t x2 = Lo16(D[14]), y2 = Hi16(D[14]);
        D[24] = (int32_t)F(x0 * y1 + x1 * y2 + x2 * y0 - x0 * y2 - x1 * y0 - x2 * y1);
        break;
    }
    case 0x0C: {                                                                     /* OP */
        int32_t d1 = Lo16(C[0]), d2 = Lo16(C[2]), d3 = Lo16(C[4]);
        int64_t i1 = D[9], i2 = D[10], i3 = D[11];
        SetMacIr(A(0, i3 * d2 - i2 * d3), A(1, i1 * d3 - i3 * d1), A(2, i2 * d1 - i1 * d2), lm);
        break;
    }
    case 0x10: Dpcs((uint32_t)D[6]); break;                                          /* DPCS */
    case 0x11: Cue((int64_t)D[9] << 12, (int64_t)D[10] << 12, (int64_t)D[11] << 12); break;   /* INTPL */
    case 0x12: Mvmva(cmd); break;                                                    /* MVMVA */
    case 0x13: Ncds(0); break;                                                       /* NCDS */
    case 0x14: { int64_t m[3]; Cc(); ColourTimes(m); Cue(m[0], m[1], m[2]); break; } /* CDP */
    case 0x16: Ncds(0); Ncds(1); Ncds(2); break;                                     /* NCDT */
    case 0x1B: Nccs(0); break;                                                       /* NCCS */
    case 0x1C: {                                                                     /* CC */
        int64_t m[3];
        Cc();
        ColourTimes(m);
        SetMacIr(m[0], m[1], m[2], lm);
        PushColour(D[25], D[26], D[27]);
        break;
    }
    case 0x1E: Ncs(0); break;                                                        /* NCS */
    case 0x20: Ncs(0); Ncs(1); Ncs(2); break;                                        /* NCT */
    case 0x28: {                                                                     /* SQR */
        int64_t a = D[9], b = D[10], c = D[11];
        SetMacIr(a * a, b * b, c * c, lm);
        break;
    }
    case 0x29: { int64_t m[3]; ColourTimes(m); Cue(m[0], m[1], m[2]); break; }       /* DCPL */
    case 0x2A: for (int k = 0; k < 3; k++) Dpcs((uint32_t)D[20]); break;             /* DPCT */
    case 0x2D: case 0x2E: {                                                          /* AVSZ3, AVSZ4 */
        int64_t m0 = (cmd & 0x3F) == 0x2D
            ? F((int64_t)(int16_t)C[29] * (D[17] + D[18] + D[19]))
            : F((int64_t)(int16_t)C[30] * (D[16] + D[17] + D[18] + D[19]));
        D[24] = (int32_t)m0;
        int64_t z = m0 >> 12;
        if (z < 0) { z = 0; flag |= 1u << 18; }
        if (z > 0xFFFF) { z = 0xFFFF; flag |= 1u << 18; }
        D[7] = (int32_t)z;
        break;
    }
    case 0x3D: {                                                                     /* GPF */
        int64_t ir0 = (int16_t)D[8];
        SetMacIr(ir0 * D[9], ir0 * D[10], ir0 * D[11], lm);
        PushColour(D[25], D[26], D[27]);
        break;
    }
    case 0x3E: {                                                                     /* GPL */
        int64_t ir0 = (int16_t)D[8];
        SetMacIr(A(0, ((int64_t)D[25] << sf) + ir0 * D[9]), A(1, ((int64_t)D[26] << sf) + ir0 * D[10]),
                 A(2, ((int64_t)D[27] << sf) + ir0 * D[11]), lm);
        PushColour(D[25], D[26], D[27]);
        break;
    }
    case 0x3F: Nccs(0); Nccs(1); Nccs(2); break;                                     /* NCCT */
    default:
        break;
    }
    if (flag & 0x7F87E000u) {
        flag |= 0x80000000u;
    }
    C[31] = (int32_t)flag;
}
