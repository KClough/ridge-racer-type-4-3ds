/* R4 native: translates the game's MIPS code to ARMv6 code on the console itself, from the player's own disc.

   The same functions as tools/lift.py makes in C (xlate_meta.inc lists where they start; addresses only), with the same
   meaning: guest registers live in cpu.r[], and calls, returns and tail calls find them there. Inside a function they
   are kept in ARM registers. One pass, no intermediate files:
     body      the instructions reachable from the entry, in address order
     ops       one or more small operations per instruction; constants and base + offset sums are folded
     liveness  backwards over the ops
     code      registers are assigned as the code is written: the value whose next use is farthest goes first. Every
               label has the register state its first jump brought (a loop's head: the values the loop reads); other
               jumps to it are fixed up to that state.

   r0 r1 lr scratch; r2-r9 r12 guest values; r10 = guest RAM; r11 = its end = cpu, gte, scratchpad (xlate_mem.S). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "xlate.h"

typedef struct { uint32_t jr, table, count; } XlSwitch;
typedef struct { uint32_t addr; int kind; } XlPatch;
typedef struct {
    int module;
    uint32_t base, lo, hi, bytes, crc;
    const uint16_t *entries;   /* distances */
    int entry_count;
    const XlSwitch *switches;
    int switch_count;
} XlImageMeta;
#include "xlate_meta.inc"

void xl_enter(const uint32_t *code);
extern int trackDrawn;

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define OVL_BASE 0x801149A8u
#define OVL_END 0x80130000u
#define SCRATCH_OFF 0x400
#define GTE_D(n) (0x140 + 4 * (n))
#define GTE_C(n) (0x1C0 + 4 * (n))
#define LINK_OFF 264

/* ---------------------------------------------------------------- the images and what is known of them */
typedef struct {
    const uint32_t *text;
    uint32_t **code;          /* per instruction: the function that starts there */
    uint8_t *entry;           /* per instruction: 1 a function starts here */
} Image;
static Image img[XL_IMAGES];
static uint32_t *out, *outStart, *outEnd;
static const char *failure;
static uint32_t failureAt;

static void Fail(const char *why, uint32_t at)
{
    if (!failure) {
        failure = why;
        failureAt = at;
    }
}

int xl_module_id(int image) { return image_meta[image].module; }

static inline int InText(int i, uint32_t a) { return a - image_meta[i].base < image_meta[i].bytes; }
static inline int InCode(int i, uint32_t a) { return a >= image_meta[i].lo && a < image_meta[i].hi && !(a & 3); }
static inline uint32_t Word(int i, uint32_t a) { return img[i].text[(a - image_meta[i].base) >> 2]; }
static inline int IsEntry(int i, uint32_t a) { return InCode(i, a) && img[i].entry[(a - image_meta[i].base) >> 2]; }

/* ---------------------------------------------------------------- the ops */
enum { V_HI = 32, V_LO = 33, V_T0 = 34, V_T1 = 35, V_SP = 36 /* the host address behind sp */, V_N = 37 };
#define BIT(v) (1ull << (v))
#define ALL (((1ull << 34) - 1) & ~1ull)

enum {
    O_NOP, O_LI, O_MOVE, O_ADDI, O_ADD, O_SUB, O_AND, O_OR, O_XOR, O_NOR, O_ANDI, O_ORI, O_XORI,
    O_SLL, O_SRL, O_SRA, O_SLLV, O_SRLV, O_SRAV, O_SLT, O_SLTU, O_SLTI, O_SLTIU, O_MULT, O_MULTU, O_DIV, O_DIVU,
    O_LOAD, O_STORE, O_LWL, O_LWR, O_SWL, O_SWR, O_MFC2, O_CFC2, O_MTC2, O_CTC2, O_LWC2, O_SWC2, O_GTE, O_MFC0, O_MTC0,
    O_BR, O_JUMP, O_CALL, O_CALLR, O_TAIL, O_JR, O_RET, O_SYSCALL, O_BREAK, O_ILLEGAL, O_HOOK
};
enum { M_W, M_H, M_HU, M_B, M_BU, M_N };                       /* O_LOAD, O_STORE: the access */
enum { B_EQ, B_NE, B_LEZ, B_GTZ, B_LTZ, B_GEZ };               /* O_BR */

typedef struct {
    uint8_t op, d, s, t, sub, patch;
    uint32_t imm, pc;
    int32_t target;    /* O_BR, O_JUMP: an op's index */
} Op;

#define OPS_MAX 12000
#define BODY_MAX 0x10000
static Op *ops;
static int opCount;
static uint64_t *live;          /* before each op (one more at the end) */
static uint8_t *isLabel;        /* 1 a jump comes here, 2 through a table: everything is in memory */
static int32_t *loopEnd;        /* the last op that jumps back here, -1 */
static int32_t *stateOf;        /* states[], -1 */
static uint32_t **opCode;
static int32_t *labelOp;        /* per instruction of the body's span: its op, -1 */
static uint8_t *inBody;         /* per instruction of the span: 1 in the body, 2 a delay slot */

/* ---------------------------------------------------------------- ARM encoding */
enum { C_EQ, C_NE, C_HS, C_LO, C_MI, C_PL, C_VS, C_VC, C_HI, C_LS, C_GE, C_LT, C_GT, C_LE, C_AL };
enum { A_AND, A_EOR, A_SUB, A_RSB, A_ADD, A_ADC, A_SBC, A_RSC, A_TST, A_TEQ, A_CMP, A_CMN, A_ORR, A_MOV, A_BIC, A_MVN };
#define LR 14
#define SP 13
#define PC 15
#define RAM 10
#define CTX 11

static inline void E(uint32_t w)
{
    if (out < outEnd) {
        *out++ = w;
    } else {
        Fail("the code buffer is full", 0);
    }
}
static int Imm8(uint32_t v)   /* the 12-bit form of a rotated immediate, -1 */
{
    if (v < 256) return (int)v;
    for (int r = 1; r < 16; r++) {
        uint32_t x = v << (2 * r) | v >> (32 - 2 * r);
        if (x < 256) return r << 8 | (int)x;
    }
    return -1;
}
static inline void AluR(int c, int op, int rd, int rn, int rm) { E((uint32_t)c << 28 | op << 21 | (op >= A_TST && op <= A_CMN) << 20 | rn << 16 | rd << 12 | rm); }
static inline void AluI(int c, int op, int rd, int rn, int enc) { E((uint32_t)c << 28 | 1 << 25 | op << 21 | (op >= A_TST && op <= A_CMN) << 20 | rn << 16 | rd << 12 | enc); }
static inline void MovR(int rd, int rm) { if (rd != rm) AluR(C_AL, A_MOV, rd, 0, rm); }
static inline void Shift(int rd, int rm, int type, int n) { E(0xE1A00000u | rd << 12 | n << 7 | type << 5 | rm); }          /* 0 lsl 1 lsr 2 asr */
static inline void ShiftR(int rd, int rm, int type, int rs) { E(0xE1A00010u | rd << 12 | rs << 8 | type << 5 | rm); }
/* ldr/str with an immediate offset (the caller keeps it in range) */
static inline void MemI(int c, int load, int byte, int rd, int rn, int off) { E((uint32_t)c << 28 | 0x05000000u | (off >= 0) << 23 | byte << 22 | load << 20 | rn << 16 | rd << 12 | (uint32_t)(off < 0 ? -off : off)); }
static inline void Ldr(int rd, int rn, int off) { MemI(C_AL, 1, 0, rd, rn, off); }
static inline void Str(int rd, int rn, int off) { MemI(C_AL, 0, 0, rd, rn, off); }
static const uint8_t extraBits[M_N] = {0, 0xF0, 0xB0, 0xD0, 0};   /* ldrsh, ldrh, ldrsb */
static void AccessI(int load, int m, int rd, int rn, int off)
{
    if (m == M_W || m == M_BU || (!load && m == M_B)) {
        MemI(C_AL, load, m != M_W, rd, rn, off);
        return;
    }
    unsigned o = (unsigned)(off < 0 ? -off : off);
    E(0xE1400000u | (off >= 0) << 23 | load << 20 | rn << 16 | rd << 12 | (o & 0xF0) << 4 | (load ? extraBits[m] : 0xB0) | (o & 15));
}
static void AccessR(int c, int load, int m, int rd, int rn, int rm)
{
    if (m == M_W || m == M_BU || (!load && m == M_B)) {
        E((uint32_t)c << 28 | 0x07800000u | (m != M_W) << 22 | load << 20 | rn << 16 | rd << 12 | rm);
        return;
    }
    E((uint32_t)c << 28 | 0x01800000u | load << 20 | rn << 16 | rd << 12 | (load ? extraBits[m] : 0xB0) | rm);
}
static inline int AccessReach(int load, int m) { return m == M_W || m == M_BU || (!load && m == M_B) ? 4095 : 255; }

static void PatchBranch(uint32_t *at, const uint32_t *to) { *at = (*at & 0xFF000000u) | (((uint32_t)(to - at) - 2) & 0xFFFFFFu); }
static void Branch(int c, int link, const uint32_t *to)
{
    E((uint32_t)c << 28 | 0x0A000000u | link << 24);
    PatchBranch(out - 1, to);
}

/* constants from a pool behind the code */
typedef struct { uint32_t *at, value; } Lit;
static Lit lits[1024];
static int litCount;
static void Literal(int rd, uint32_t v)
{
    if (litCount == COUNT(lits)) {
        Fail("too many constants", v);
        return;
    }
    lits[litCount++] = (Lit){out, v};
    Ldr(rd, PC, 0);
}
static void PoolFlush(int reachable)
{
    if (!litCount) return;
    uint32_t *over = out;
    if (reachable) E(0xEA000000u);
    for (int i = 0; i < litCount; i++) {
        uint32_t *slot = NULL;
        for (int k = 0; k < i && !slot; k++) {
            if (lits[k].value == lits[i].value) slot = lits[k].at;
        }
        if (!slot) {
            slot = out;
            E(lits[i].value);
        }
        *lits[i].at |= (uint32_t)((slot - lits[i].at - 2) * 4) & 0xFFF;
        if ((slot - lits[i].at - 2) * 4 > 4095) Fail("a constant is out of reach", lits[i].value);
        lits[i].at = slot;
    }
    litCount = 0;
    if (reachable) PatchBranch(over, out);
}
static void PoolCheck(int reachable)
{
    if (litCount && out - lits[0].at + litCount > 700) PoolFlush(reachable);
}
static void Const(int rd, uint32_t v)
{
    int e = Imm8(v);
    if (e >= 0) { AluI(C_AL, A_MOV, rd, 0, e); return; }
    e = Imm8(~v);
    if (e >= 0) { AluI(C_AL, A_MVN, rd, 0, e); return; }
    uint32_t lo = v & 0xFFu << (__builtin_ctz(v) & ~1);
    if (Imm8(v & ~lo) >= 0 && Imm8(lo) >= 0) {
        AluI(C_AL, A_MOV, rd, 0, Imm8(v & ~lo));
        AluI(C_AL, A_ORR, rd, rd, Imm8(lo));
        return;
    }
    Literal(rd, v);
}
/* rd = rn + v; uses tmp (may be rd unless rd is rn) for an awkward constant */
static void AddImm(int rd, int rn, uint32_t v, int tmp)
{
    if (!v) { MovR(rd, rn); return; }
    for (int neg = 0; neg < 2; neg++) {
        uint32_t x = neg ? 0u - v : v;
        int op = neg ? A_SUB : A_ADD;
        if (Imm8(x) >= 0) { AluI(C_AL, op, rd, rn, Imm8(x)); return; }
    }
    for (int neg = 0; neg < 2; neg++) {
        uint32_t x = neg ? 0u - v : v;
        int op = neg ? A_SUB : A_ADD;
        uint32_t lo = x & 0xFFu << (__builtin_ctz(x) & ~1);
        if (Imm8(x & ~lo) >= 0) {
            AluI(C_AL, op, rd, rn, Imm8(x & ~lo));
            AluI(C_AL, op, rd, rd, Imm8(lo));
            return;
        }
    }
    Literal(tmp, v);
    AluR(C_AL, A_ADD, rd, rn, tmp);
}

/* ---------------------------------------------------------------- helpers at the start of the code */
static uint32_t *loadHelper[M_N][16], *storeHelper[M_N][16], *spHelper[16];
typedef struct { void *fn; uint32_t *code; } Veneer;
static Veneer veneers[160];
static int veneerCount;

static uint32_t *VeneerFor(void *fn)
{
    for (int i = 0; i < veneerCount; i++) {
        if (veneers[i].fn == fn) return veneers[i].code;
    }
    Fail("no veneer", (uint32_t)(uintptr_t)fn);
    return out;
}
static void MakeVeneer(void *fn)
{
    for (int i = 0; i < veneerCount; i++) {
        if (veneers[i].fn == fn) return;
    }
    veneers[veneerCount++] = (Veneer){fn, out};
    Ldr(PC, PC, -4);
    E((uint32_t)(uintptr_t)fn);
}
static void CallC(void *fn) { Branch(C_AL, 1, VeneerFor(fn)); }

static uint32_t SlowLW(uint32_t p) { return LW(p); }
static uint32_t SlowLH(uint32_t p) { return (uint32_t)(int32_t)(int16_t)LH(p); }
static uint32_t SlowLHU(uint32_t p) { return LH(p); }
static uint32_t SlowLB(uint32_t p) { return (uint32_t)(int32_t)(int8_t)LB(p); }
static uint32_t SlowLBU(uint32_t p) { return LB(p); }
static void SlowSW(uint32_t p, uint32_t v) { SW(p, v); }
static void SlowSH(uint32_t p, uint32_t v) { SH(p, (uint16_t)v); }
static void SlowSB(uint32_t p, uint32_t v) { SB(p, (uint8_t)v); }
static uint32_t SlowLWL(uint32_t a, uint32_t old) { return LWL(a, old); }
static uint32_t SlowLWR(uint32_t a, uint32_t old) { return LWR(a, old); }
static void SlowSWL(uint32_t a, uint32_t v) { SWL(a, v); }
static void SlowSWR(uint32_t a, uint32_t v) { SWR(a, v); }
static void SlowDiv(uint32_t a, uint32_t b) { mips_div(a, b); }
static void SlowDivu(uint32_t a, uint32_t b) { mips_divu(a, b); }
static uint32_t SlowGteRead(int reg) { return (uint32_t)GteReadData(reg); }
static void SlowGteWrite(int reg, int32_t v) { GteWriteData(reg, v); }
static void SlowGteControl(int reg, int32_t v) { GteWriteControl(reg, v); }
static uint32_t SpBad(uint32_t p) { guest_fatal("sp points at %08x", p); }

static void Helpers(void)
{
    static void *const loads[M_N] = {SlowLW, SlowLH, SlowLHU, SlowLB, SlowLBU};
    static void *const stores[M_N] = {SlowSW, SlowSH, SlowSH, SlowSB, SlowSB};
    static void *const others[] = {SlowLWL, SlowLWR, SlowSWL, SlowSWR, SlowDiv, SlowDivu, SlowGteRead, SlowGteWrite,
        SlowGteControl, dispatch, jump_register, illegal, hle_syscall, hle_break, hle_rfe, cop0_write, GteExecute,
        GteRtps, GteRtpt, GteNclip, GteAvsz3, GteAvsz4, GteDpcs, GteDpct, GteIntpl, io_interrupts};
    static const uint8_t regs[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 12};
    for (int i = 0; i < COUNT(others); i++) MakeVeneer(others[i]);
    for (int i = 0; i < COUNT(hle_functions); i++) MakeVeneer((void *)hle_functions[i].fn);
    /* r0: the address without its segment, not in RAM. Scratchpad here, the rest in C. Keeps all but r0 r1 lr. */
    for (int m = 0; m < M_N; m++) {
        for (int k = 0; k < COUNT(regs); k++) {
            int r = regs[k];
            for (int load = 0; load < 2; load++) {
                if (!load && r == 1) continue;
                (load ? loadHelper : storeHelper)[m][r] = out;
                AluI(C_AL, A_SUB, 1, 0, Imm8(0x1F800000u));
                AluI(C_AL, A_CMP, 0, 1, Imm8(0x400));
                AluI(C_LO, A_ADD, 1, 1, Imm8(SCRATCH_OFF));
                AccessR(C_LO, load, m, r, CTX, 1);
                E(0x312FFF1Eu);                       /* bxlo lr */
                E(0xE92D500Cu);                       /* push {r2, r3, r12, lr} */
                if (!load) MovR(1, r);
                Ldr(12, PC, 8);
                E(0xE12FFF3Cu);                       /* blx r12 */
                if (load) {
                    MovR(1, 0);
                    E(0xE8BD500Cu);                   /* pop {r2, r3, r12, lr} */
                    uint32_t *ld = out - 4;
                    MovR(r, 1);
                    E(0xE12FFF1Eu);
                    *ld = 0xE59FC000u | (uint32_t)((out - ld - 2) * 4);
                } else {
                    uint32_t *ld = out - 2;
                    E(0xE8BD900Cu);                   /* pop {r2, r3, r12, pc} */
                    *ld = 0xE59FC000u | (uint32_t)((out - ld - 2) * 4);
                }
                E((uint32_t)(uintptr_t)(load ? loads[m] : stores[m]));
            }
        }
    }
    /* the host address behind sp (r0 as above): the end of the RAM, or the scratchpad and its end */
    for (int k = 0; k < COUNT(regs); k++) {
        int r = regs[k];
        spHelper[r] = out;
        AluI(C_AL, A_CMP, 0, 0, Imm8(0x200000));
        AluR(C_EQ, A_ADD, r, RAM, 0);
        E(0x012FFF1Eu);                               /* bxeq lr */
        AluI(C_AL, A_SUB, 1, 0, Imm8(0x1F800000u));
        AluI(C_AL, A_CMP, 0, 1, Imm8(0x400));
        AluR(C_LS, A_ADD, r, CTX, 1);
        AluI(C_LS, A_ADD, r, r, Imm8(SCRATCH_OFF));
        E(0x912FFF1Eu);                               /* bxls lr */
        Ldr(PC, PC, -4);
        E((uint32_t)(uintptr_t)SpBad);
    }
}

/* ---------------------------------------------------------------- the register state */
typedef struct {
    int8_t reg[V_N];   /* a value's register, -1 */
    int8_t val[16];    /* a register's value, -1 */
    uint64_t dirty;    /* values cpu.r[] doesn't have yet */
} State;
static State cur;
static int curValid;
static State *states;
static int stateCount, stateMax;
static uint64_t flagsHold;   /* values the flags still tell: value != 0 is flagsCond */
static int flagsCond;
static unsigned pinned;
static int at;               /* the op being written */
static const uint8_t pool[] = {4, 5, 6, 7, 8, 9, 2, 3, 12};
#define CALLER_SAVED ((1u << 2) | (1u << 3) | (1u << 12))

static void Clear(State *s)
{
    memset(s->reg, -1, sizeof(s->reg));
    memset(s->val, -1, sizeof(s->val));
    s->dirty = 0;
}
static inline int Home(int v) { return 4 * v; }

static uint64_t Reads(const Op *o);
static uint64_t Writes(const Op *o);

static void Drop(int r)
{
    int v = cur.val[r];
    if (v < 0) return;
    cur.val[r] = -1;
    cur.reg[v] = -1;
    cur.dirty &= ~BIT(v);
}
static void Evict(int r)
{
    int v = cur.val[r];
    if (v >= 0 && (cur.dirty & BIT(v))) Str(r, CTX, Home(v));
    Drop(r);
}
static int NextUse(int v)
{
    int end = at + 64 < opCount ? at + 64 : opCount;
    for (int i = at + 1; i < end; i++) {
        const Op *o = &ops[i];
        if (v == V_SP ? ((o->op == O_LOAD || o->op == O_STORE || o->op == O_LWC2 || o->op == O_SWC2) && o->s == 29)
                      : (Reads(o) & BIT(v)) || (v == 0 && (o->t == 0 && (o->op == O_STORE || o->op == O_BR)))) return i - at;
        if (v == V_SP ? o->d == 29 && o->op != O_ADDI : (Writes(o) & BIT(v)) != 0) return 1000;
        if (o->op == O_CALL || o->op == O_CALLR || o->op == O_RET || o->op == O_TAIL || o->op == O_JR) return 1000;
    }
    return 500;
}
static int Alloc(unsigned avoid)
{
    int best = -1, score = -1;
    for (int k = 0; k < COUNT(pool); k++) {
        int r = pool[k];
        if ((pinned | avoid) & (1u << r)) continue;
        if (cur.val[r] < 0) { best = r; break; }
        int v = cur.val[r], n = NextUse(v) * 2 + !(cur.dirty & BIT(v));
        if (n > score) score = n, best = r;
    }
    if (best < 0) { Fail("out of registers", ops[at].pc); return 4; }
    Evict(best);
    pinned |= 1u << best;
    return best;
}
static inline void Map(int v, int r) { cur.reg[v] = (int8_t)r; cur.val[r] = (int8_t)v; }

static void SpHost(int r, int spReg)
{
    AluI(C_AL, A_BIC, 0, spReg, Imm8(0xE0000000u));
    AluI(C_AL, A_CMP, 0, 0, Imm8(0x200000));
    AluR(C_LO, A_ADD, r, RAM, 0);
    Branch(C_HS, 1, spHelper[r]);
    flagsHold = 0;
}
static int Use(int v);
static void LoadValue(int v, int r)
{
    if (v == 0) AluI(C_AL, A_MOV, r, 0, 0);
    else Ldr(r, CTX, Home(v));
}
static int Use(int v)
{
    int r = cur.reg[v];
    if (r >= 0) { pinned |= 1u << r; return r; }
    if (v == V_SP) {
        int s = Use(29);
        r = Alloc(0);
        SpHost(r, s);
    } else {
        r = Alloc(0);
        LoadValue(v, r);
    }
    Map(v, r);
    return r;
}
static int Def(int v)
{
    int r = cur.reg[v];
    if (r < 0) { r = Alloc(0); Map(v, r); }
    pinned |= 1u << r;
    if (v != 29) cur.dirty |= BIT(v);
    flagsHold &= ~BIT(v);
    return r;
}
/* after sp got a new value in register r */
static void SpWritten(int r) { Str(r, CTX, Home(29)); if (cur.reg[V_SP] >= 0) Drop(cur.reg[V_SP]); }
static void StoreDirty(uint64_t mask)
{
    for (int k = 0; k < COUNT(pool); k++) {
        int v = cur.val[pool[k]];
        if (v >= 0 && (cur.dirty & BIT(v) & mask)) { Str(pool[k], CTX, Home(v)); cur.dirty &= ~BIT(v); }
    }
}
/* before a call into C that leaves cpu.r[] alone: nothing of value in the registers it may use */
static void FreeCallerSaved(void)
{
    for (int k = 6; k < 9; k++) {
        int r = pool[k], v = cur.val[r];
        if (v < 0) continue;
        int to = -1;
        for (int j = 0; j < 6 && to < 0; j++) if (cur.val[pool[j]] < 0 && !(pinned & 1u << pool[j])) to = pool[j];
        if (to >= 0 && (live[at + 1] & BIT(v) || v == V_SP || !v)) {
            int d = (cur.dirty & BIT(v)) != 0;
            MovR(to, r);
            Drop(r);
            Map(v, to);
            if (d) cur.dirty |= BIT(v);
        } else {
            Evict(r);
        }
    }
    flagsHold = 0;
}

/* from state `f` (a copy) to the label's state */
static int EdgeWork(const State *f, const State *to, uint64_t want)
{
    for (int k = 0; k < COUNT(pool); k++) {
        int r = pool[k], v = f->val[r];
        if (v >= 0 && (f->dirty & BIT(v) & want) && !(to->reg[v] >= 0 && (to->dirty & BIT(v)))) return 1;
        if (to->val[r] >= 0 && to->val[r] != v) return 1;
    }
    return 0;
}
static void Edge(const State *from, const State *to, uint64_t want)
{
    State f = *from;
    int pend[16], n = 0;
    for (int k = 0; k < COUNT(pool); k++) {
        int r = pool[k], v = f.val[r];
        if (v >= 0 && (f.dirty & BIT(v) & want) && !(to->reg[v] >= 0 && (to->dirty & BIT(v)))) Str(r, CTX, Home(v));
        if (to->val[r] >= 0 && to->val[r] != v) pend[n++] = r;
    }
    int src[16];
    for (int i = 0; i < n; i++) src[i] = f.reg[(int)to->val[pend[i]]];   /* -1: from memory */
    int left = 0;
    for (int i = 0; i < n; i++) left += src[i] >= 0;
    while (left) {
        int moved = 0;
        for (int i = 0; i < n; i++) {
            if (src[i] < 0) continue;
            int busy = 0;
            for (int j = 0; j < n; j++) busy |= j != i && src[j] == pend[i];
            if (busy) continue;
            MovR(pend[i], src[i]);
            src[i] = -2;
            left--, moved = 1;
        }
        if (!moved) {   /* a cycle: one value waits in r1 */
            for (int i = 0; i < n; i++) {
                if (src[i] < 0 || src[i] == 1) continue;
                int from1 = src[i];
                MovR(1, from1);
                for (int j = 0; j < n; j++) if (src[j] == from1) src[j] = 1;
                break;
            }
        }
    }
    int host = -1;
    for (int i = 0; i < n; i++) {
        if (src[i] != -1) continue;
        if (to->val[pend[i]] == V_SP) host = pend[i];
        else LoadValue(to->val[pend[i]], pend[i]);
    }
    if (host >= 0) {
        int s = to->reg[29];
        if (s < 0) { Ldr(1, CTX, Home(29)); s = 1; }
        SpHost(host, s);
    }
}
static int NewState(void)
{
    if (stateCount == stateMax) {
        stateMax = stateMax ? stateMax * 2 : 512;
        states = realloc(states, (size_t)stateMax * sizeof(State));
    }
    Clear(&states[stateCount]);
    return stateCount++;
}
/* the first jump (or fall) to a label decides its state */
static const State *StateAt(int label, const State *from)
{
    if (stateOf[label] >= 0) return &states[stateOf[label]];
    int n = NewState();
    stateOf[label] = n;
    State *s = &states[n];
    if ((isLabel[label] & 2) || !from) return s;
    if (loopEnd[label] < 0) {
        for (int k = 0; k < COUNT(pool); k++) {
            int r = pool[k], v = from->val[r];
            if (v < 0 || !(v == 0 || v == V_SP || (live[label] & BIT(v)))) continue;
            s->val[r] = (int8_t)v, s->reg[v] = (int8_t)r;
            s->dirty |= from->dirty & BIT(v);
        }
        return s;
    }
    /* a loop: the values it reads before writing them, the most used first */
    int count[V_N] = {0}, spOther = 0;
    uint64_t written = 0, first = 0;
    int end = loopEnd[label] < label + 600 ? loopEnd[label] : label + 600;
    for (int i = label; i <= end; i++) {
        const Op *o = &ops[i];
        uint64_t r = Reads(o), w = Writes(o);
        if (o->op == O_CALL || o->op == O_CALLR || o->op == O_RET || o->op == O_TAIL || o->op == O_JR) {
            if (o->op == O_CALL || o->op == O_CALLR) break;
            continue;
        }
        if ((o->op == O_LOAD || o->op == O_STORE || o->op == O_LWC2 || o->op == O_SWC2) && o->s == 29) count[V_SP]++, r &= ~BIT(29);
        if (w & BIT(29)) spOther = 1;
        first |= r & ~written;
        written |= w;
        for (uint64_t m = r | w; m; m &= m - 1) count[__builtin_ctzll(m)]++;
    }
    first &= live[label] & ALL;
    if (count[V_SP] > 1 && !spOther) first |= BIT(V_SP);
    unsigned used = 0;
    int chosen[8], c = 0;
    while (c < 8 && first) {
        int best = -1;
        for (uint64_t m = first; m; m &= m - 1) {
            int v = __builtin_ctzll(m);
            if (best < 0 || count[v] > count[best]) best = v;
        }
        first &= ~BIT(best);
        chosen[c++] = best;
        if (from->reg[best] >= 0) {
            int r = from->reg[best];
            s->reg[best] = (int8_t)r, s->val[r] = (int8_t)best;
            used |= 1u << r;
        }
    }
    for (int i = 0; i < c; i++) {
        int v = chosen[i];
        if (s->reg[v] < 0) {
            for (int k = 0; k < COUNT(pool); k++) {
                if (used & 1u << pool[k]) continue;
                used |= 1u << pool[k];
                s->reg[v] = (int8_t)pool[k], s->val[pool[k]] = (int8_t)v;
                break;
            }
        }
        if (v != 29 && v != V_SP && ((written | from->dirty) & BIT(v))) s->dirty |= BIT(v);
    }
    return s;
}

/* ---------------------------------------------------------------- building the ops */
static uint64_t Reads(const Op *o)
{
    uint64_t s = BIT(o->s) & ~1ull, t = BIT(o->t) & ~1ull;
    switch (o->op) {
    case O_MOVE: case O_ADDI: case O_ANDI: case O_ORI: case O_XORI: case O_SLTI: case O_SLTIU: case O_LOAD: case O_LWC2:
    case O_SWC2: case O_CALLR: case O_JR: return s;
    case O_SLL: case O_SRL: case O_SRA: case O_MTC2: case O_CTC2: return t;
    case O_ADD: case O_SUB: case O_AND: case O_OR: case O_XOR: case O_NOR: case O_SLLV: case O_SRLV: case O_SRAV: case O_SLT:
    case O_SLTU: case O_MULT: case O_MULTU: case O_DIV: case O_DIVU: case O_STORE: case O_LWL: case O_LWR: case O_SWL:
    case O_SWR: return s | t;
    case O_BR: return o->sub <= B_NE ? s | t : s;
    }
    return 0;
}
static uint64_t Writes(const Op *o)
{
    switch (o->op) {
    case O_MULT: case O_MULTU: case O_DIV: case O_DIVU: return BIT(V_HI) | BIT(V_LO);
    case O_LI: case O_MOVE: case O_ADDI: case O_ADD: case O_SUB: case O_AND: case O_OR: case O_XOR: case O_NOR: case O_ANDI:
    case O_ORI: case O_XORI: case O_SLL: case O_SRL: case O_SRA: case O_SLLV: case O_SRLV: case O_SRAV: case O_SLT: case O_SLTU:
    case O_SLTI: case O_SLTIU: case O_LOAD: case O_LWL: case O_LWR: case O_MFC2: case O_CFC2: case O_MFC0:
        return BIT(o->d) & ~1ull;
    }
    return 0;
}
/* everything must be in cpu.r[] here */
static inline int Syncs(int op) { return (op >= O_CALL && op <= O_ILLEGAL && op != O_JUMP) || op == O_MTC0 || op == O_HOOK; }

static Op *Add(int op, int d, int s, int t, uint32_t imm, uint32_t pc)
{
    static Op none;
    if (opCount >= OPS_MAX) { Fail("a function is too long", pc); return &none; }
    Op *o = &ops[opCount++];
    *o = (Op){(uint8_t)op, (uint8_t)d, (uint8_t)s, (uint8_t)t, 0, 0, imm, pc, -1};
    return o;
}

#define OP(x) ((x) >> 26)
#define RS(x) (((x) >> 21) & 31)
#define RT(x) (((x) >> 16) & 31)
#define RD(x) (((x) >> 11) & 31)
#define SA(x) (((x) >> 6) & 31)
#define FN(x) ((x) & 63)
static inline uint32_t Sx(uint32_t x) { return (uint32_t)(int32_t)(int16_t)x; }
static inline uint32_t BranchTo(uint32_t a, uint32_t x) { return a + 4 + 4 * Sx(x); }
static inline uint32_t JumpTo(uint32_t a, uint32_t x) { return ((a + 4) & 0xF0000000u) | (x & 0x3FFFFFFu) << 2; }
enum { K_NONE, K_B, K_BAL, K_J, K_JAL, K_JR, K_JALR };
static int Kind(uint32_t x)
{
    switch (OP(x)) {
    case 0: return FN(x) == 8 ? K_JR : FN(x) == 9 ? K_JALR : K_NONE;
    case 1: return RT(x) == 0x10 || RT(x) == 0x11 ? K_BAL : K_B;
    case 2: return K_J;
    case 3: return K_JAL;
    case 4: case 5: case 6: case 7: return K_B;
    }
    return K_NONE;
}

static int PatchKind(uint32_t a)
{
    int lo = 0, hi = COUNT(exe_patches) - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (exe_patches[m].addr == a) return exe_patches[m].kind;
        if (exe_patches[m].addr < a) lo = m + 1; else hi = m - 1;
    }
    return 0;
}

/* one instruction that is not a branch or jump */
static void Instruction(uint32_t a, uint32_t x)
{
    int s = (int)RS(x), t = (int)RT(x), d = (int)RD(x), first = opCount;
    uint32_t si = Sx(x), ui = x & 0xFFFF;
    if (!x) return;
    switch (OP(x)) {
    case 0:
        switch (FN(x)) {
        case 0x00: if (d) Add(O_SLL, d, 0, t, SA(x), a); return;
        case 0x02: if (d) Add(O_SRL, d, 0, t, SA(x), a); return;
        case 0x03: if (d) Add(O_SRA, d, 0, t, SA(x), a); return;
        case 0x04: if (d) Add(O_SLLV, d, s, t, 0, a); return;
        case 0x06: if (d) Add(O_SRLV, d, s, t, 0, a); return;
        case 0x07: if (d) Add(O_SRAV, d, s, t, 0, a); return;
        case 0x0C: Add(O_SYSCALL, 0, 0, 0, a, a); return;
        case 0x0D: Add(O_BREAK, 0, 0, 0, (x >> 6) & 0xFFFFF, a); return;
        case 0x10: if (d) Add(O_MOVE, d, V_HI, 0, 0, a); return;
        case 0x11: Add(O_MOVE, V_HI, s, 0, 0, a); return;
        case 0x12: if (d) Add(O_MOVE, d, V_LO, 0, 0, a); return;
        case 0x13: Add(O_MOVE, V_LO, s, 0, 0, a); return;
        case 0x18: Add(O_MULT, 0, s, t, 0, a); return;
        case 0x19: Add(O_MULTU, 0, s, t, 0, a); return;
        case 0x1A: Add(O_DIV, 0, s, t, 0, a); return;
        case 0x1B: Add(O_DIVU, 0, s, t, 0, a); return;
        case 0x20: case 0x21: if (d) Add(O_ADD, d, s, t, 0, a); return;
        case 0x22: case 0x23: if (d) Add(O_SUB, d, s, t, 0, a); return;
        case 0x24: if (d) Add(O_AND, d, s, t, 0, a); return;
        case 0x25: if (d) Add(O_OR, d, s, t, 0, a); return;
        case 0x26: if (d) Add(O_XOR, d, s, t, 0, a); return;
        case 0x27: if (d) Add(O_NOR, d, s, t, 0, a); return;
        case 0x2A: if (d) Add(O_SLT, d, s, t, 0, a)->patch = (uint8_t)PatchKind(a); return;
        case 0x2B: if (d) Add(O_SLTU, d, s, t, 0, a); return;
        }
        break;
    case 8: case 9: if (t) Add(O_ADDI, t, s, 0, si, a); return;
    case 0x0A: if (t) Add(O_SLTI, t, s, 0, si, a)->patch = (uint8_t)PatchKind(a); return;
    case 0x0B: if (t) Add(O_SLTIU, t, s, 0, si, a); return;
    case 0x0C: if (t) Add(O_ANDI, t, s, 0, ui, a); return;
    case 0x0D: if (t) Add(O_ORI, t, s, 0, ui, a); return;
    case 0x0E: if (t) Add(O_XORI, t, s, 0, ui, a); return;
    case 0x0F: if (t) Add(O_LI, t, 0, 0, ui << 16, a); return;
    case 0x10:
        if (s == 0) { if (t) Add(O_MFC0, t, 0, 0, (uint32_t)d, a); return; }
        if (s == 4) { Add(O_MTC0, 0, 0, t, (uint32_t)d, a); return; }
        if (s == 0x10 && FN(x) == 0x10) return;                               /* rfe */
        break;
    case 0x12:
        if (x & (1u << 25)) { Add(O_GTE, 0, 0, 0, x & 0x1FFFFFFu, a); return; }
        if (s == 0) { if (t) Add(O_MFC2, t, 0, 0, (uint32_t)d, a); return; }
        if (s == 2) { if (t) Add(O_CFC2, t, 0, 0, (uint32_t)d, a); return; }
        if (s == 4) { Add(O_MTC2, 0, 0, t, (uint32_t)d, a); return; }
        if (s == 6) { Add(O_CTC2, 0, 0, t, (uint32_t)d, a); return; }
        break;
    case 0x20: case 0x21: case 0x23: case 0x24: case 0x25: {
        static const uint8_t mode[] = {M_B, M_H, 0, M_W, M_BU, M_HU};
        if (!t) return;
        Op *o = Add(O_LOAD, t, s, 0, si, a);
        o->sub = mode[OP(x) - 0x20];
        o->patch = (uint8_t)PatchKind(a);
        return;
    }
    case 0x28: Add(O_STORE, 0, s, t, si, a)->sub = M_B; return;
    case 0x29: Add(O_STORE, 0, s, t, si, a)->sub = M_H; return;
    case 0x2B: Add(O_STORE, 0, s, t, si, a)->sub = M_W; return;
    case 0x22: case 0x26: case 0x2A: case 0x2E: {
        int load = OP(x) < 0x28, left = OP(x) == 0x22 || OP(x) == 0x2A;
        if (load && !t) return;
        /* both halves of an unaligned word, one after the other: one unaligned access */
        Op *p = first ? &ops[first - 1] : NULL;
        if (p && p->pc == a - 4 && p->op == (load ? left ? O_LWR : O_LWL : left ? O_SWR : O_SWL) && p->s == s && p->t == t &&
            p->imm == (left ? si - 3 : si + 3) && !(load && s == t)) {
            p->patch = 0x80;   /* (joined later, when it is known that nothing jumps between them) */
        }
        Op *o = Add(load ? left ? O_LWL : O_LWR : left ? O_SWL : O_SWR, load ? t : 0, s, t, si, a);
        (void)o;
        return;
    }
    case 0x32: Add(O_LWC2, t, s, 0, si, a); return;
    case 0x3A: Add(O_SWC2, 0, s, t, si, a); return;
    }
    Add(O_ILLEGAL, 0, 0, 0, x, a);
}

typedef struct { uint32_t *at; int image; uint32_t addr; } CallFix;
static CallFix *callFix;
static int callFixCount, callFixMax;

static uint32_t spanLo, spanHi;      /* the body's addresses */
static uint32_t *work;
static int workMax;
static uint32_t *jumpTo;             /* per op: the address a jump goes to (0: none) */
static uint32_t *switchTargets;
static int switchTargetCount;

#define SLOT(a) (((a) - spanBase) >> 2)
static uint32_t spanBase;            /* the image's code start: inBody and labelOp are indexed from it */

static const XlSwitch *FindSwitch(int im, uint32_t jr, int *count)
{
    const XlImageMeta *m = &image_meta[im];
    int lo = 0, hi = m->switch_count - 1;
    while (lo < hi) {
        int k = (lo + hi) / 2;
        if (m->switches[k].jr < jr) lo = k + 1; else hi = k;
    }
    *count = 0;
    if (hi < 0 || m->switches[lo].jr != jr) return NULL;
    while (lo + *count < m->switch_count && m->switches[lo + *count].jr == jr) (*count)++;
    return &m->switches[lo];
}

static void Traverse(int im, uint32_t entry)
{
    int n = 0;
    spanLo = spanHi = entry;
    work[n++] = entry;
    while (n) {
        uint32_t a = work[--n];
        while (InCode(im, a) && !(inBody[SLOT(a)] & 1)) {
            uint32_t x = Word(im, a);
            int k = Kind(x);
            inBody[SLOT(a)] |= 1;
            if (a < spanLo) spanLo = a;
            if (a > spanHi) spanHi = a;
            if (k == K_NONE) { a += 4; continue; }
            inBody[SLOT(a + 4)] |= 1 | 2;
            if (a + 4 > spanHi) spanHi = a + 4;
            if (n + 2 > workMax) { Fail("the work list is full", a); return; }
            if (k == K_B) {
                work[n++] = BranchTo(a, x);
                a += 8;
            } else if (k == K_JAL || k == K_BAL || k == K_JALR) {
                a += 8;
            } else if (k == K_J) {
                uint32_t t = JumpTo(a, x);
                if (!IsEntry(im, t) && InCode(im, t)) work[n++] = t;
                break;
            } else {
                int c;
                const XlSwitch *s = RS(x) != 31 ? FindSwitch(im, a, &c) : (c = 0, (const XlSwitch *)NULL);
                for (int i = 0; i < c; i++) {
                    for (uint32_t j = 0; j < s[i].count; j++) {
                        if (n + 2 > workMax) { Fail("the work list is full", a); return; }
                        work[n++] = Word(im, s[i].table + 4 * j);
                    }
                }
                break;
            }
        }
    }
}
/* (a delay slot reached first as a slot and then as a branch's target must still be walked from) */

static inline int InBody(int im, uint32_t a) { return InCode(im, a) && a >= spanLo && a <= spanHi && (inBody[SLOT(a)] & 1); }

static void Jump(int im, uint32_t t, uint32_t pc)
{
    if (InBody(im, t)) jumpTo[opCount] = t, Add(O_JUMP, 0, 0, 0, 0, pc);
    else Add(O_TAIL, 0, 0, 0, t, pc);
}

static void BuildOps(int im, uint32_t entry)
{
    static uint32_t targets[8192];
    int targetCount = 0;
    opCount = 0;
    memset(jumpTo, 0, OPS_MAX * sizeof(*jumpTo));
    if (im == 0) {
        for (int i = 0; i < COUNT(track_functions); i++) {
            if (track_functions[i] == entry) Add(O_HOOK, 0, 0, 0, 1, entry);
        }
    }
    if (spanLo != entry) jumpTo[opCount] = entry, Add(O_JUMP, 0, 0, 0, 0, entry);
    int flows = 0;
    uint32_t next = 0;
    for (uint32_t a = spanLo; a <= spanHi && !failure; a += 4) {
        if ((inBody[SLOT(a)] & 3) != 1) continue;
        uint32_t x = Word(im, a);
        if (flows && a != next) Jump(im, next, a);
        labelOp[SLOT(a)] = opCount;
        if (image_meta[im].module == 6 && a == 0x801154A8u) Add(O_HOOK, 0, 0, 0, 2, a);
        int k = Kind(x);
        if (k == K_NONE) {
            Instruction(a, x);
            flows = 1, next = a + 4;
            if (!InBody(im, next)) { Add(O_TAIL, 0, 0, 0, next, a); flows = 0; }
            continue;
        }
        uint32_t dx = Word(im, a + 4), after = a + 8;
        int slotBad = Kind(dx) != K_NONE, slot0, s = (int)RS(x), t = (int)RT(x);
        if (slotBad) { Add(O_ILLEGAL, 0, 0, 0, dx, a + 4); dx = 0; }
        flows = 1, next = after;
        switch (k) {
        case K_B: {
            uint32_t to = BranchTo(a, x);
            int c = OP(x) == 4 ? B_EQ : OP(x) == 5 ? B_NE : OP(x) == 6 ? B_LEZ : OP(x) == 7 ? B_GTZ : t & 1 ? B_GEZ : B_LTZ;
            /* the slot runs before the jump, after the test: keep the tested values if it changes them */
            slot0 = opCount;
            Instruction(a + 4, dx);
            uint64_t w = 0;
            for (int i = slot0; i < opCount; i++) w |= Writes(&ops[i]);
            if ((w & BIT(s) & ~1ull) || (c <= B_NE && (w & BIT(t) & ~1ull))) {
                opCount = slot0;
                int s0 = s, t0 = t;
                if (w & BIT(s0) & ~1ull) { Add(O_MOVE, V_T0, s0, 0, 0, a); s = V_T0; }
                if (c <= B_NE && (w & BIT(t0) & ~1ull)) { Add(O_MOVE, V_T1, t0, 0, 0, a); t = V_T1; }
                Instruction(a + 4, dx);
            }
            if (c <= B_NE && s == 0 && t != 0) s = t, t = 0;
            if (c <= B_NE && s == t && s < V_T0) {   /* always, or never */
                if (c == B_EQ) { Jump(im, to, a); }
                break;
            }
            if (!InBody(im, to)) {   /* out of the function: a branch around the tail call */
                static const uint8_t opposite[] = {B_NE, B_EQ, B_GTZ, B_LEZ, B_GEZ, B_LTZ};
                Op *o = Add(O_BR, 0, s, c <= B_NE ? t : 0, 0, a);
                o->sub = opposite[c], o->patch = (uint8_t)PatchKind(a);
                int br = opCount - 1;
                Add(O_TAIL, 0, 0, 0, to, a);
                ops[br].target = opCount;
                break;
            }
            jumpTo[opCount] = to;
            Op *o = Add(O_BR, 0, s, c <= B_NE ? t : 0, 0, a);
            o->sub = (uint8_t)c, o->patch = (uint8_t)PatchKind(a);
            break;
        }
        case K_BAL:
            Fail("branch and link", a);
            break;
        case K_JAL:
            Instruction(a + 4, dx);
            Add(O_CALL, 31, 0, 0, JumpTo(a, x), a);
            break;
        case K_JALR:
            Add(O_MOVE, V_T0, s, 0, 0, a);
            Instruction(a + 4, dx);
            Add(O_CALLR, (int)RD(x), V_T0, 0, 0, a);
            break;
        case K_J:
            Instruction(a + 4, dx);
            Jump(im, JumpTo(a, x), a);
            flows = 0;
            break;
        case K_JR:
            flows = 0;
            if (s == 31) {
                Instruction(a + 4, dx);
                Add(O_RET, 0, 0, 0, 0, a);
            } else {
                Add(O_MOVE, V_T0, s, 0, 0, a);
                Instruction(a + 4, dx);
                Add(O_JR, 0, V_T0, 0, 0, a);
                int c;
                const XlSwitch *sw = FindSwitch(im, a, &c);
                for (int i = 0; i < c; i++) {
                    for (uint32_t j = 0; j < sw[i].count && targetCount < COUNT(targets); j++) targets[targetCount++] = Word(im, sw[i].table + 4 * j);
                }
                if (targetCount == COUNT(targets)) Fail("too many switch targets", a);
            }
            break;
        }
        if (flows && !InBody(im, after)) { Add(O_TAIL, 0, 0, 0, after, a); flows = 0; }
        /* a jump into the delay slot has its own copy: the slot's instruction, then on */
        if (inBody[SLOT(a + 4)] & 4) {
            if (flows) Jump(im, after, a);
            labelOp[SLOT(a + 4)] = opCount;
            Instruction(a + 4, dx);
            Jump(im, after, a);
            flows = 0;
        }
    }
    if (flows) Jump(im, next, next - 4);
    Add(O_RET, 0, 0, 0, 0, spanHi);   /* (never reached: something for jumps to the very end) */
    memset(isLabel, 0, (size_t)opCount + 1);
    for (int i = 0; i <= opCount; i++) loopEnd[i] = -1, stateOf[i] = -1;
    for (int i = 0; i < opCount; i++) {
        if (jumpTo[i]) {
            ops[i].target = labelOp[SLOT(jumpTo[i])];
            if (ops[i].target < 0) { ops[i].op = O_ILLEGAL; Fail("a jump into nothing", jumpTo[i]); }
        }
        if ((ops[i].op == O_BR || ops[i].op == O_JUMP) && ops[i].target >= 0) {
            int t = ops[i].target;
            isLabel[t] |= 1;
            if (t <= i && i > loopEnd[t]) loopEnd[t] = i;
        }
    }
    for (int i = 0; i < targetCount; i++) {
        if (InBody(im, targets[i]) && labelOp[SLOT(targets[i])] >= 0) isLabel[labelOp[SLOT(targets[i])]] |= 2;
        else Fail("a switch into nothing", targets[i]);
    }
}

/* constants and base + offset sums, within straight runs of code */
static void Fold(void)
{
    uint32_t val[V_N], off[V_N];
    int8_t base[V_N];
    uint64_t known = 1, sum = 0;
    val[0] = 0;
    for (int i = 0; i < opCount; i++) {
        Op *o = &ops[i];
        if (isLabel[i]) known = 1, sum = 0;
#define KN(v) (known & BIT(v))
        /* unaligned pairs */
        if (o->patch == 0x80 && o->op >= O_LWL && o->op <= O_SWR && i + 1 < opCount && !isLabel[i + 1] && ops[i + 1].pc == o->pc + 4) {
            uint32_t imm = o->op == O_LWR || o->op == O_SWR ? o->imm : ops[i + 1].imm;
            int load = o->op <= O_LWR;
            *o = (Op){(uint8_t)(load ? O_LOAD : O_STORE), load ? o->t : 0, o->s, load ? 0 : o->t, M_W, 0, imm, o->pc, -1};
            ops[i + 1].op = O_NOP;
        }
        switch (o->op) {
        case O_ADD:
            if (KN(o->s)) { uint8_t t = o->s; o->s = o->t; o->t = t; }
            if (KN(o->t)) o->op = O_ADDI, o->imm = val[o->t], o->t = 0;
            break;
        case O_SUB: if (KN(o->t)) o->op = O_ADDI, o->imm = 0u - val[o->t], o->t = 0; break;
        case O_OR: case O_XOR:
            if (o->s == 0) { o->s = o->t; o->t = 0; }
            if (o->t == 0) o->op = O_MOVE;
            break;
        case O_ORI: if (KN(o->s)) o->op = O_LI, o->imm |= val[o->s]; else if (!o->imm) o->op = O_MOVE; break;
        case O_ANDI: if (KN(o->s)) o->op = O_LI, o->imm &= val[o->s]; break;
        case O_SLL: if (KN(o->t)) o->op = O_LI, o->imm = val[o->t] << o->imm; break;
        }
        if (o->op == O_ADDI) {
            if (KN(o->s)) o->op = O_LI, o->imm += val[o->s], o->s = 0;
            else if (!o->imm) o->op = O_MOVE;
        }
        if (o->op == O_MOVE && KN(o->s)) o->op = O_LI, o->imm = val[o->s], o->s = 0;
        if (o->op == O_LOAD || o->op == O_STORE || o->op == O_LWC2 || o->op == O_SWC2) {
            if (KN(o->s)) o->imm += val[o->s], o->s = 0;
            else if (sum & BIT(o->s)) o->imm += off[o->s], o->s = (uint8_t)base[o->s];
        }
        uint64_t w = Writes(o);
        int b = o->s;
        uint32_t c = o->imm;
        int isSum = o->op == O_ADDI && b != o->d, isLi = o->op == O_LI;
        if (isSum && (sum & BIT(b))) c += off[b], b = base[b], isSum = b != o->d;
        for (uint64_t m = sum; w && m; m &= m - 1) {
            int v = __builtin_ctzll(m);
            if (w & BIT(base[v])) sum &= ~BIT(v);
        }
        known &= ~w, sum &= ~w;
        if (Syncs(o->op) || o->op == O_CALL || o->op == O_CALLR) known = 1, sum = 0;
        if (isLi) known |= BIT(o->d), val[o->d] = o->imm;
        if (isSum) sum |= BIT(o->d), base[o->d] = (int8_t)b, off[o->d] = c;
    }
#undef KN
}

static void Liveness(void)
{
    memset(live, 0, ((size_t)opCount + 1) * sizeof(*live));
    int changed = 1;
    while (changed) {
        changed = 0;
        uint64_t after = 0;
        for (int i = opCount - 1; i >= 0; i--) {
            const Op *o = &ops[i];
            uint64_t l;
            if (o->op == O_JUMP) l = live[o->target];
            else if (o->op == O_RET || o->op == O_TAIL) l = ALL;
            else if (o->op == O_JR) l = ALL | BIT(o->s);
            else {
                l = after;
                if (o->op == O_BR) l |= live[o->target];
                if (o->op == O_CALL) l = ALL & ~BIT(31);
                else if (o->op == O_CALLR) l = (ALL & ~(BIT(o->d) & ~1ull)) | Reads(o);
                else if (Syncs(o->op)) l = ALL;
                else l = (l & ~Writes(o)) | Reads(o);
            }
            if (l != live[i]) {
                live[i] = l;
                if (isLabel[i] && loopEnd[i] >= 0) changed = 1;
            }
            after = l;
        }
    }
    /* values nobody reads */
    for (int i = 0; i < opCount; i++) {
        Op *o = &ops[i];
        if (((o->op >= O_LI && o->op <= O_SLTIU) || o->op == O_MFC2 || o->op == O_CFC2) && !(live[i + 1] & BIT(o->d))) o->op = O_NOP;
    }
}

/* ---------------------------------------------------------------- writing the code */
static int needsRet;
typedef struct { uint32_t *at; int op; } JumpFix;
static JumpFix jumpFix[OPS_MAX * 2];
static int jumpFixCount;

static void JumpToOp(int c, int target)
{
    if (opCode[target]) { Branch(c, 0, opCode[target]); return; }
    if (jumpFixCount == COUNT(jumpFix)) { Fail("too many jumps", 0); return; }
    jumpFix[jumpFixCount++] = (JumpFix){out, target};
    E((uint32_t)c << 28 | 0x0A000000u);
}
static void Goto(int c, int target)
{
    /* (a copy: StateAt may move states[]) */
    State to = *StateAt(target, &cur);
    uint64_t want = live[target];
    if (isLabel[target] & 2) want |= ALL & live[target];
    if (!EdgeWork(&cur, &to, want)) { JumpToOp(c, target); return; }
    uint32_t *over = out;
    if (c != C_AL) E((uint32_t)(c ^ 1) << 28 | 0x0A000000u);
    Edge(&cur, &to, want);
    JumpToOp(C_AL, target);
    if (c != C_AL) PatchBranch(over, out);
}

/* a guest address in r0 (segment removed) -> the access */
static void Checked(int load, int m, int r)
{
    AluI(C_AL, A_CMP, 0, 0, Imm8(0x200000));
    AccessR(C_LO, load, m, r, RAM, 0);
    Branch(C_HS, 1, (load ? loadHelper : storeHelper)[m][r]);
    flagsHold = 0;
}
/* rn + off, off any size below 2 MB */
static void Reach(int load, int m, int r, int rn, int off)
{
    int max = AccessReach(load, m), mag = off < 0 ? -off : off, op = off < 0 ? A_SUB : A_ADD;
    if (mag > max) {
        int hi = mag & ~max;
        for (int part = 0; part < 2 && hi; part++) {
            int piece = part ? hi : hi & 0xFF000;
            if (!part && !piece) continue;
            if (Imm8((uint32_t)piece) < 0) { Fail("reach", (uint32_t)off); return; }
            AluI(C_AL, op, 0, rn, Imm8((uint32_t)piece));
            rn = 0;
            hi &= ~piece;
        }
        mag &= max;
    }
    AccessI(load, m, r, rn, off < 0 ? -mag : mag);
}
/* the value's register r is settled by the caller; op->s is the base (0: imm is the address) */
static void Access(const Op *o, int load, int m, int base, int r)
{
    if (o->s == 0) {
        uint32_t p = o->imm & 0x1FFFFFFFu;
        if (p < 0x800000u) {
            int off = (int)(p & 0x1FFFFF);
            if (off < 0x100000) Reach(load, m, r, RAM, off);
            else Reach(load, m, r, CTX, off - 0x200000);
        } else if ((p & 0xFFFFFC00u) == 0x1F800000u) {
            Reach(load, m, r, CTX, SCRATCH_OFF + (int)(p & 0x3FF));
        } else {
            Const(0, p);
            Branch(C_AL, 1, (load ? loadHelper : storeHelper)[m][r]);
            flagsHold = 0;
        }
        return;
    }
    if (o->s == 29) { Reach(load, m, r, base, (int)o->imm); return; }
    int from = base;
    if (o->imm) { AddImm(0, base, o->imm, 0); from = 0; }
    AluI(C_AL, A_BIC, 0, from, Imm8(0xE0000000u));
    Checked(load, m, r);
}
static int BaseReg(const Op *o) { return o->s == 0 ? -1 : o->s == 29 && (int32_t)o->imm < 0x10000 && (int32_t)o->imm > -0x10000 ? Use(V_SP) : Use(o->s); }

static void AluConst(int op, int rd, int rn, uint32_t v)   /* and, orr, eor */
{
    if (op == A_AND) {
        if (v == 0xFFFF) { E(0xE6FF0070u | rd << 12 | rn); return; }
        if (Imm8(v) >= 0) { AluI(C_AL, A_AND, rd, rn, Imm8(v)); return; }
        if (Imm8(~v) >= 0) { AluI(C_AL, A_BIC, rd, rn, Imm8(~v)); return; }
        Const(1, v);
        AluR(C_AL, A_AND, rd, rn, 1);
        return;
    }
    if (Imm8(v) >= 0) { AluI(C_AL, op, rd, rn, Imm8(v)); return; }
    AluI(C_AL, op, rd, rn, Imm8(v & 0xFF00));
    AluI(C_AL, op, rd, rd, Imm8(v & 0xFF));
}
static void Compare(int rn, uint32_t v)
{
    if (Imm8(v) >= 0) AluI(C_AL, A_CMP, 0, rn, Imm8(v));
    else if (Imm8(0u - v) >= 0) AluI(C_AL, A_CMN, 0, rn, Imm8(0u - v));
    else { Const(1, v); AluR(C_AL, A_CMP, 0, rn, 1); }
}
static void Margin(int r) { Literal(r, (uint32_t)(uintptr_t)&stereo_margin); Ldr(r, r, 0); }
static void SetFromFlags(int d, int c)
{
    int r = Def(d);
    AluI(C_AL, A_MOV, r, 0, 0);
    AluI(c, A_MOV, r, 0, 1);
    flagsHold = BIT(d);
    flagsCond = c;
}
/* r1 (or register v) into a GTE data register */
static void GteWrite(int reg, int r)
{
    switch (reg) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11:
        E(0xE6BF0070u | 0 << 12 | r); Str(0, CTX, GTE_D(reg)); return;       /* sxth */
    case 7: case 16: case 17: case 18: case 19:
        E(0xE6FF0070u | 0 << 12 | r); Str(0, CTX, GTE_D(reg)); return;       /* uxth */
    case 15:
        Ldr(0, CTX, GTE_D(13)); Ldr(LR, CTX, GTE_D(14));
        Str(0, CTX, GTE_D(12)); Str(LR, CTX, GTE_D(13)); Str(r, CTX, GTE_D(14));
        return;
    case 29: case 31: return;
    case 28: case 30:
        FreeCallerSaved();   /* (r stays readable: nothing is written over it) */
        MovR(1, r);
        AluI(C_AL, A_MOV, 0, 0, reg);
        CallC(SlowGteWrite);
        return;
    }
    Str(r, CTX, GTE_D(reg));
}
static int GteRead(int reg, int r)   /* 0: needs C */
{
    switch (reg) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11: Ldr(r, CTX, GTE_D(reg)); E(0xE6BF0070u | r << 12 | r); return 1;
    case 7: case 16: case 17: case 18: case 19: Ldr(r, CTX, GTE_D(reg)); E(0xE6FF0070u | r << 12 | r); return 1;
    case 15: Ldr(r, CTX, GTE_D(14)); return 1;
    case 28: case 29: return 0;
    }
    Ldr(r, CTX, GTE_D(reg));
    return 1;
}
static void GteCall(uint32_t cmd)
{
    void *f = NULL;
    switch (cmd) {
    case 0x0180001: f = GteRtps; break;
    case 0x0280030: f = GteRtpt; break;
    case 0x1400006: f = GteNclip; break;
    case 0x158002d: f = GteAvsz3; break;
    case 0x168002e: f = GteAvsz4; break;
    case 0x0780010: f = GteDpcs; break;
    case 0x0f8002a: f = GteDpct; break;
    case 0x0980011: f = GteIntpl; break;
    default: Const(0, cmd); f = GteExecute;
    }
    CallC(f);
}
static void Epilogue(int withLink)
{
    if (withLink) { Ldr(0, SP, 4); Str(0, CTX, LINK_OFF); }
}
static void CallTo(int im, uint32_t t, int link)
{
    for (int i = 0; i < COUNT(hle_functions); i++) {
        if (hle_functions[i].addr == t) { Branch(C_AL, link, VeneerFor((void *)hle_functions[i].fn)); return; }
    }
    int to = IsEntry(0, t) ? 0 : im && IsEntry(im, t) ? im : -1;
    if (to < 0) {
        Const(0, t);
        Branch(C_AL, link, VeneerFor(dispatch));
        return;
    }
    uint32_t *code = img[to].code[(t - image_meta[to].base) >> 2];
    if (code) { Branch(C_AL, link, code); return; }
    if (callFixCount == callFixMax) {
        callFixMax = callFixMax ? callFixMax * 2 : 8192;
        callFix = realloc(callFix, (size_t)callFixMax * sizeof(*callFix));
    }
    callFix[callFixCount++] = (CallFix){out, to, t};
    E((uint32_t)C_AL << 28 | 0x0A000000u | link << 24);
}
static void Sync(void) { StoreDirty(ALL & live[at]); }
static void AfterCall(void) { Clear(&cur); flagsHold = 0; }

static void Generate(int im, uint32_t entry)
{
    jumpFixCount = 0, stateCount = 0, litCount = 0, flagsHold = 0;
    memset(opCode, 0, ((size_t)opCount + 1) * sizeof(*opCode));
    Clear(&cur);
    curValid = 1;
    needsRet = 0;
    for (int i = 0; i < opCount; i++) needsRet |= ops[i].op == O_TAIL || ops[i].op == O_JR;
    MemI(C_AL, 0, 0, LR, SP, 0);
    out[-1] = 0xE52DE008u;                               /* str lr, [sp, #-8]! */
    if (needsRet) { Ldr(0, CTX, LINK_OFF); Str(0, SP, 4); }
    for (at = 0; at < opCount && !failure; at++) {
        const Op *o = &ops[at];
        if (isLabel[at]) {
            int had = stateOf[at] >= 0;
            if (!curValid && !had && !(isLabel[at] & 2) && loopEnd[at] < 0) { /* only dead code jumps here */ }
            State to = *StateAt(at, curValid ? &cur : NULL);
            if (curValid) Edge(&cur, &to, live[at]);
            cur = to;
            curValid = 1;
            flagsHold = 0;
            PoolCheck(1);
            opCode[at] = out;
        } else {
            if (!curValid) continue;                     /* nothing comes here */
            PoolCheck(1);
        }
        pinned = 0;
        int s, t, d, m;
        switch (o->op) {
        case O_NOP: break;
        case O_LI: d = Def(o->d); Const(d, o->imm); if (o->d == 29) SpWritten(d); break;
        case O_MOVE: {
            int hold = (flagsHold & BIT(o->s)) != 0;
            s = Use(o->s), d = Def(o->d);
            MovR(d, s);
            if (hold && o->d != o->s) flagsHold |= BIT(o->d);
            if (o->d == 29) SpWritten(d);
            break;
        }
        case O_ADDI:
            s = Use(o->s);
            if (o->d == 29 && o->s == 29) {
                int h = cur.reg[V_SP];
                d = Def(29);
                AddImm(d, s, o->imm, 0);
                Str(d, CTX, Home(29));
                if (h >= 0) AddImm(h, h, o->imm, 0);
                break;
            }
            d = Def(o->d);
            AddImm(d, s, o->imm, 0);
            if (o->d == 29) SpWritten(d);
            break;
        case O_ADD: case O_SUB: case O_AND: case O_OR: case O_XOR: {
            static const uint8_t alu[] = {A_ADD, A_SUB, A_AND, A_ORR, A_EOR};
            if (o->op == O_SUB && !o->s) { t = Use(o->t), d = Def(o->d); AluI(C_AL, A_RSB, d, t, 0); }
            else { s = Use(o->s), t = Use(o->t), d = Def(o->d); AluR(C_AL, alu[o->op - O_ADD], d, s, t); }
            if (o->d == 29) SpWritten(d);
            break;
        }
        case O_NOR:
            s = Use(o->s), t = Use(o->t), d = Def(o->d);
            if (!o->t || !o->s) { AluR(C_AL, A_MVN, d, 0, o->t ? t : s); break; }
            AluR(C_AL, A_ORR, d, s, t);
            AluR(C_AL, A_MVN, d, 0, d);
            break;
        case O_ANDI: s = Use(o->s), d = Def(o->d); AluConst(A_AND, d, s, o->imm); break;
        case O_ORI: s = Use(o->s), d = Def(o->d); AluConst(A_ORR, d, s, o->imm); break;
        case O_XORI: s = Use(o->s), d = Def(o->d); AluConst(A_EOR, d, s, o->imm); break;
        case O_SLL: case O_SRL: case O_SRA:
            t = Use(o->t), d = Def(o->d);
            if (!o->imm) MovR(d, t); else Shift(d, t, o->op - O_SLL, (int)o->imm);
            break;
        case O_SLLV: case O_SRLV: case O_SRAV:
            s = Use(o->s), t = Use(o->t), d = Def(o->d);
            AluI(C_AL, A_AND, 1, s, 31);
            ShiftR(d, t, o->op - O_SLLV, 1);
            break;
        case O_SLT: case O_SLTU:
            if (o->patch == 2) {   /* s < 0 - margin */
                s = Use(o->s); Margin(1); AluR(C_AL, A_CMN, 0, s, 1); SetFromFlags(o->d, C_LT);
                break;
            }
            s = Use(o->s), t = Use(o->t);
            AluR(C_AL, A_CMP, 0, s, t);
            SetFromFlags(o->d, o->op == O_SLT ? C_LT : C_LO);
            break;
        case O_SLTI: case O_SLTIU:
            s = Use(o->s);
            if (o->patch) {
                Margin(1);
                if (o->patch == 1) { AluI(C_AL, A_ADD, 1, 1, Imm8(320)); AluR(C_AL, A_CMP, 0, s, 1); }
                else AluR(C_AL, A_CMN, 0, s, 1);
            } else if (o->op == O_SLTIU && Imm8(o->imm) < 0) {
                Const(1, o->imm); AluR(C_AL, A_CMP, 0, s, 1);
            } else {
                Compare(s, o->imm);
            }
            SetFromFlags(o->d, o->op == O_SLTI ? C_LT : C_LO);
            break;
        case O_MULT: case O_MULTU: {
            s = Use(o->s), t = Use(o->t);
            int lo = Def(V_LO), hi = Def(V_HI);
            /* (s and t are never hi or lo; RdLo, RdHi differ) */
            E((o->op == O_MULT ? 0xE0C00090u : 0xE0800090u) | hi << 16 | lo << 12 | s << 8 | t);
            break;
        }
        case O_DIV: case O_DIVU:
            s = Use(o->s), t = Use(o->t);
            MovR(0, s), MovR(1, t);
            if (cur.reg[V_HI] >= 0) Drop(cur.reg[V_HI]);
            if (cur.reg[V_LO] >= 0) Drop(cur.reg[V_LO]);
            FreeCallerSaved();
            CallC(o->op == O_DIV ? (void *)SlowDiv : (void *)SlowDivu);
            break;
        case O_LOAD:
            m = o->sub;
            s = BaseReg(o);
            d = Def(o->d);
            Access(o, 1, m, s, d);
            if (o->patch == 3 || o->patch == 4) { Margin(1); AluR(C_AL, o->patch == 3 ? A_SUB : A_ADD, d, d, 1); }
            if (o->d == 29) SpWritten(d);
            break;
        case O_STORE:
            s = BaseReg(o);
            t = Use(o->t);
            Access(o, 0, o->sub, s, t);
            break;
        case O_LWL: case O_LWR: case O_SWL: case O_SWR: {
            static void *const f[] = {SlowLWL, SlowLWR, SlowSWL, SlowSWR};
            s = Use(o->s), t = Use(o->t);
            AddImm(0, s, o->imm, 0);
            MovR(1, t);
            FreeCallerSaved();
            CallC(f[o->op - O_LWL]);
            if (o->op <= O_LWR) { pinned = 0; d = Def(o->d); MovR(d, 0); }
            break;
        }
        case O_MFC2:
            if (o->imm == 28 || o->imm == 29) {
                FreeCallerSaved();
                AluI(C_AL, A_MOV, 0, 0, (int)o->imm);
                CallC(SlowGteRead);
                d = Def(o->d);
                MovR(d, 0);
            } else {
                d = Def(o->d);
                GteRead((int)o->imm, d);
            }
            break;
        case O_CFC2: d = Def(o->d); Ldr(d, CTX, GTE_C((int)o->imm)); break;
        case O_MTC2: t = Use(o->t); GteWrite((int)o->imm, t); break;
        case O_CTC2:
            t = Use(o->t);
            switch (o->imm) {
            case 4: case 12: case 20: case 26: case 27: case 29: case 30:
                E(0xE6BF0070u | t); Str(0, CTX, GTE_C((int)o->imm)); break;
            case 31:
                MovR(1, t); FreeCallerSaved(); AluI(C_AL, A_MOV, 0, 0, 31); CallC(SlowGteControl); break;
            default: Str(t, CTX, GTE_C((int)o->imm));
            }
            break;
        case O_LWC2:
            s = BaseReg(o);
            Access(o, 1, M_W, s, 1);
            GteWrite(o->d, 1);
            break;
        case O_SWC2:
            s = BaseReg(o);
            t = Alloc(o->t == 28 || o->t == 29 ? CALLER_SAVED : 0);
            if (!GteRead(o->t, t)) {
                FreeCallerSaved();
                AluI(C_AL, A_MOV, 0, 0, o->t);
                CallC(SlowGteRead);
                MovR(t, 0);
                pinned = 1u << t;
                s = BaseReg(o);
            }
            Access(o, 0, M_W, s, t);
            break;
        case O_GTE:
            FreeCallerSaved();
            GteCall(o->imm);
            break;
        case O_MFC0: d = Def(o->d); Ldr(d, CTX, 136 + 4 * (int)o->imm); break;
        case O_MTC0:
            Sync();
            if (o->t) Ldr(1, CTX, Home(o->t)); else AluI(C_AL, A_MOV, 1, 0, 0);
            AluI(C_AL, A_MOV, 0, 0, (int)o->imm);
            CallC(cop0_write);
            AfterCall();
            break;
        case O_BR: {
            int c;
            static const uint8_t cc[] = {C_EQ, C_NE, C_LE, C_GT, C_LT, C_GE};
            if (o->sub <= B_NE && !o->t && (flagsHold & BIT(o->s))) {
                c = o->sub == B_NE ? flagsCond : flagsCond ^ 1;
            } else {
                s = Use(o->s);
                if (o->patch == 2) { Margin(1); AluR(C_AL, A_CMN, 0, s, 1); }
                else if (o->sub <= B_NE && o->t) { t = Use(o->t); AluR(C_AL, A_CMP, 0, s, t); }
                else AluI(C_AL, A_CMP, 0, s, 0);
                c = cc[o->sub];
                flagsHold = 0;
            }
            uint64_t keep = flagsHold;
            Goto(c, o->target);
            flagsHold = o->sub <= B_NE ? keep : 0;
            break;
        }
        case O_JUMP:
            if (o->target == at + 1) break;
            Goto(C_AL, o->target);
            curValid = 0;
            break;
        case O_CALL:
            Sync();
            Const(0, o->pc + 8);
            Str(0, CTX, Home(31));
            Str(0, CTX, LINK_OFF);
            CallTo(im, o->imm, 1);
            AfterCall();
            break;
        case O_CALLR:
            s = Use(o->s);
            Sync();
            Const(1, o->pc + 8);
            if (o->d) Str(1, CTX, Home(o->d));
            Str(1, CTX, LINK_OFF);
            MovR(0, s);
            CallC(dispatch);
            AfterCall();
            break;
        case O_TAIL:
            Sync();
            Epilogue(1);
            for (int i = 0; i < COUNT(hle_functions); i++) {
                if (hle_functions[i].addr == o->imm) { out -= 2; break; }        /* (a native function has no link) */
            }
            E(0xE49DE008u);                              /* ldr lr, [sp], #8 */
            CallTo(im, o->imm, 0);
            curValid = 0;
            break;
        case O_RET:
            Sync();
            E(0xE49DF008u);                              /* ldr pc, [sp], #8 */
            curValid = 0;
            break;
        case O_JR: {
            int c;
            const XlSwitch *sw = FindSwitch(im, o->pc, &c);
            s = Use(o->s);
            Sync();
            MovR(0, s);
            if (c) {
                uint32_t lo = ~0u, hi = 0;
                for (int i = 0; i < c; i++) {
                    for (uint32_t j = 0; j < sw[i].count; j++) {
                        uint32_t v = Word(im, sw[i].table + 4 * j);
                        if (v < lo) lo = v;
                        if (v > hi) hi = v;
                    }
                }
                uint32_t n = (hi - lo) / 4 + 1;
                PoolFlush(1);
                Const(1, lo);
                AluR(C_AL, A_SUB, 1, 0, 1);
                Const(LR, 4 * n);
                AluR(C_AL, A_CMP, 0, 1, LR);
                uint32_t *none = out;
                E((uint32_t)C_HS << 28 | 0x0A000000u);
                uint32_t *base = out;
                AluI(C_AL, A_ADD, LR, PC, 0);            /* lr = the table */
                AccessR(C_AL, 1, M_W, PC, LR, 1);
                PoolFlush(0);                            /* (the table may be longer than a constant's reach) */
                *base |= (uint32_t)(out - base - 2) * 4;
                uint32_t *table = out;
                for (uint32_t i = 0; i < n; i++) E(0);
                PatchBranch(none, out);
                /* holes go where a value outside the table goes */
                for (uint32_t i = 0; i < n && !failure; i++) table[i] = (uint32_t)(uintptr_t)out;
                for (int i = 0; i < c && !failure; i++) {
                    for (uint32_t j = 0; j < sw[i].count; j++) {
                        uint32_t v = Word(im, sw[i].table + 4 * j);
                        table[(v - lo) / 4] = 0x80000000u | (uint32_t)labelOp[SLOT(v)];
                    }
                }
                if (switchTargetCount < 4096) switchTargets[switchTargetCount++] = (uint32_t)(table - outStart), switchTargets[switchTargetCount++] = n;
                else Fail("too many tables", o->pc);
            }
            Ldr(1, SP, 4);
            E(0xE49DE008u);
            Branch(C_AL, 0, VeneerFor(jump_register));
            curValid = 0;
            break;
        }
        case O_SYSCALL: case O_BREAK: case O_ILLEGAL:
            Sync();
            Const(0, o->pc);
            if (o->op != O_SYSCALL) Const(1, o->imm);
            CallC(o->op == O_SYSCALL ? (void *)hle_syscall : o->op == O_BREAK ? (void *)hle_break : (void *)illegal);
            AfterCall();
            break;
        case O_HOOK:
            Sync();
            if (o->imm == 1) {
                Literal(0, (uint32_t)(uintptr_t)&trackDrawn);
                AluI(C_AL, A_MOV, 1, 0, 1);
                Str(1, 0, 0);
            } else {
                CallC(io_interrupts);
                AfterCall();
            }
            break;
        default: Fail("an unknown op", o->pc);
        }
        if (curValid) {   /* forget what nobody needs any more */
            uint64_t l = live[at + 1] | 1 | BIT(V_SP);
            for (int k = 0; k < COUNT(pool); k++) {
                int v = cur.val[pool[k]];
                if (v >= 0 && !(l & BIT(v))) Drop(pool[k]);
            }
        } else {
            PoolFlush(0);
        }
    }
    PoolFlush(0);
    for (int i = 0; i < jumpFixCount && !failure; i++) {
        if (!opCode[jumpFix[i].op]) { Fail("a jump to code that was not written", ops[jumpFix[i].op].pc); break; }
        PatchBranch(jumpFix[i].at, opCode[jumpFix[i].op]);
    }
    for (int i = 0; i < switchTargetCount && !failure; i += 2) {
        uint32_t *table = outStart + switchTargets[i];
        for (uint32_t k = 0; k < switchTargets[i + 1]; k++) {
            if (table[k] & 0x80000000u) table[k] = (uint32_t)(uintptr_t)opCode[table[k] & 0x7FFFFFFF];
        }
    }
    switchTargetCount = 0;
    (void)entry;
}

/* which delay slots are jumped into (bit 4 of inBody) */
static void SlotTargets(int im, uint32_t entry)
{
    if (inBody[SLOT(entry)] & 2) inBody[SLOT(entry)] |= 4;
    for (uint32_t a = spanLo; a <= spanHi; a += 4) {
        if ((inBody[SLOT(a)] & 3) != 1) continue;
        uint32_t x = Word(im, a), t = 0;
        int k = Kind(x), c;
        if (k == K_B) t = BranchTo(a, x);
        else if (k == K_J) t = JumpTo(a, x);
        else if (k == K_JR && RS(x) != 31) {
            const XlSwitch *s = FindSwitch(im, a, &c);
            for (int i = 0; i < c; i++) for (uint32_t j = 0; j < s[i].count; j++) {
                uint32_t v = Word(im, s[i].table + 4 * j);
                if (InBody(im, v) && (inBody[SLOT(v)] & 2)) inBody[SLOT(v)] |= 4;
            }
        }
        if (t && InBody(im, t) && (inBody[SLOT(t)] & 2)) inBody[SLOT(t)] |= 4;
    }
}

static uint32_t Crc(const uint8_t *p, size_t n)
{
    static uint32_t table[256];
    uint32_t c = ~0u;
    if (!table[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = v & 1 ? v >> 1 ^ 0xEDB88320u : v >> 1;
            table[i] = v;
        }
    }
    while (n--) c = table[(c ^ *p++) & 255] ^ c >> 8;
    return ~c;
}

const char *xl_translate(const uint32_t *const text[XL_IMAGES], const size_t bytes[XL_IMAGES], uint32_t *code,
                         size_t code_bytes, void (*progress)(int, int), XlStats *stats)
{
    static char message[160];
    int total = 0, done = 0;
    uint64_t t0 = host_ticks();
    unsigned instructions = 0;
    failure = NULL;
    out = outStart = code;
    outEnd = code + code_bytes / 4;
    veneerCount = callFixCount = 0;
    if (COUNT(image_meta) != XL_IMAGES) return "xlate_meta.inc doesn't fit this program";
    for (int i = 0; i < XL_IMAGES; i++) {
        const XlImageMeta *m = &image_meta[i];
        if (bytes[i] < m->bytes || Crc((const uint8_t *)text[i], m->bytes) != m->crc) {
            snprintf(message, sizeof(message), "the disc's code (part %d) is not the US version's (SLUS-00797)", i);
            return message;
        }
        img[i].text = text[i];
        img[i].entry = calloc(m->bytes / 4 + 2, 1);
        img[i].code = calloc(m->bytes / 4 + 2, sizeof(uint32_t *));
        uint32_t e = 0;
        for (int k = 0; k < m->entry_count; k++) img[i].entry[e += m->entries[k]] = 1;
        total += m->entry_count;
    }
    ops = malloc(OPS_MAX * sizeof(*ops));
    live = malloc((OPS_MAX + 1) * sizeof(*live));
    isLabel = malloc(OPS_MAX + 1);
    loopEnd = malloc((OPS_MAX + 1) * sizeof(*loopEnd));
    stateOf = malloc((OPS_MAX + 1) * sizeof(*stateOf));
    opCode = malloc((OPS_MAX + 1) * sizeof(*opCode));
    jumpTo = malloc(OPS_MAX * sizeof(*jumpTo));
    workMax = 16384;
    work = malloc((size_t)workMax * sizeof(*work));
    switchTargets = malloc(4098 * sizeof(*switchTargets));
    size_t span = (image_meta[0].bytes / 4) + 4;
    inBody = calloc(span, 1);
    labelOp = malloc(span * sizeof(*labelOp));
    memset(labelOp, -1, span * sizeof(*labelOp));
    Helpers();
    for (int i = 0; i < XL_IMAGES && !failure; i++) {
        const XlImageMeta *m = &image_meta[i];
        uint32_t e = m->base;
        spanBase = m->base;
        for (int k = 0; k < m->entry_count && !failure; k++) {
            e += 4u * m->entries[k];
            Traverse(i, e);
            SlotTargets(i, e);
            BuildOps(i, e);
            if (failure) { failureAt = failureAt ? failureAt : e; break; }
            Fold();
            Liveness();
            img[i].code[(e - m->base) >> 2] = out;
            Generate(i, e);
            for (uint32_t a = spanLo; a <= spanHi + 4; a += 4) {
                instructions += inBody[SLOT(a)] & 1;
                inBody[SLOT(a)] = 0;
                labelOp[SLOT(a)] = -1;
            }
            if ((++done & 127) == 0 && progress) progress(done, total);
        }
    }
    for (int i = 0; i < callFixCount && !failure; i++) {
        PatchBranch(callFix[i].at, img[callFix[i].image].code[(callFix[i].addr - image_meta[callFix[i].image].base) >> 2]);
    }
    free(ops), free(live), free(isLabel), free(loopEnd), free(stateOf), free(opCode), free(jumpTo), free(work);
    free(switchTargets), free(inBody), free(labelOp), free(callFix), free(states);
    callFix = NULL, states = NULL, callFixMax = stateMax = 0;
    if (stats) *stats = (XlStats){(double)(host_ticks() - t0) / host_tick_rate(), (unsigned)done, instructions, (unsigned)((out - outStart) * 4)};
    if (failure) {
        snprintf(message, sizeof(message), "translating the game's code failed: %s (%08x)", failure, (unsigned)failureAt);
        return message;
    }
    return NULL;
}

/* ---------------------------------------------------------------- finding functions at run time */
GuestFnPtr hle_lookup(uint32_t addr)
{
    int lo = 0, hi = COUNT(hle_functions) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (hle_functions[mid].addr == addr) return hle_functions[mid].fn;
        if (hle_functions[mid].addr < addr) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}
const uint32_t *xl_lookup(uint32_t a)
{
    if (a & 3) return NULL;
    if (a >= OVL_BASE && a < OVL_END) {
        int id = loaded_module();
        for (int i = 1; i < XL_IMAGES; i++) {
            if (image_meta[i].module == id) return InCode(i, a) ? img[i].code[(a - image_meta[i].base) >> 2] : NULL;
        }
        return NULL;
    }
    return InCode(0, a) ? img[0].code[(a - image_meta[0].base) >> 2] : NULL;
}
/* the address behind a call instruction? */
int xl_return_address(uint32_t a)
{
    int i = 0;
    if (a >= OVL_BASE && a < OVL_END) {
        for (i = 1; i < XL_IMAGES && image_meta[i].module != loaded_module(); i++) { }
        if (i == XL_IMAGES) return 0;
    }
    if (!InCode(i, a - 8)) return 0;
    int k = Kind(Word(i, a - 8));
    return k == K_JAL || k == K_JALR || k == K_BAL;
}
/* (for crash reports) the guest function a host address lies in */
void xl_where(unsigned long pc)
{
    int im = -1, at_ = 0;
    const uint32_t *best = NULL;
    for (int i = 0; i < XL_IMAGES; i++) {
        for (uint32_t k = 0; img[i].code && k < image_meta[i].bytes / 4; k++) {
            const uint32_t *c = img[i].code[k];
            if (c && (unsigned long)(uintptr_t)c <= pc && c > best) best = c, im = i, at_ = (int)k;
        }
    }
    if (best && pc < (unsigned long)(uintptr_t)out) guest_log("  in part %d, function %08x + %lx", im, image_meta[im].base + 4u * (uint32_t)at_, pc - (unsigned long)(uintptr_t)best);
    if (ops) guest_log("  (while translating: op %d of %d, pc %08x)", at, opCount, opCount ? ops[at < opCount ? at : 0].pc : 0);
}
