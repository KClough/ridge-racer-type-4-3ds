/* R4 native: the guest machine the lifted code runs against.

   The lifted functions (gen/, tools/lift.py) keep the MIPS registers in `cpu` and the PlayStation's memory map:
   2 MB of RAM (mirrored through KUSEG/KSEG0/KSEG1), the 1 KB scratchpad, and the I/O ports, which go to io.c.
   There is no timing model: time passes only where the PsyQ replacements (hle_*.c) say so. */
#pragma once
#include <stdint.h>
#include <string.h>

typedef struct {
    uint32_t r[32];
    uint32_t hi, lo;
    uint32_t cop0[32];
    uint32_t link;   /* the return address of the call being made (each function keeps its own as _ret) */
} Cpu;

extern Cpu cpu;
extern int stereo_margin;   /* pixels the polygon culls reach past the sides (0: 2D) */
extern uint8_t psx_ram[0x200000];
extern uint8_t psx_scratch[0x400];

typedef void (*GuestFnPtr)(void);
typedef struct {
    uint32_t addr;
    GuestFnPtr fn;
} GuestFn;

/* runtime.c */
void dispatch(uint32_t addr);
void jump_register(uint32_t target, uint32_t ret);   /* an unresolved `jr`: a return when it targets ret */
void illegal(uint32_t pc, uint32_t word);
void hle_syscall(uint32_t pc);
void hle_break(uint32_t pc, uint32_t code);
void hle_rfe(void);
void cop0_write(int reg, uint32_t value);
void guest_fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
void guest_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* io.c */
uint32_t io_read(uint32_t phys, int size);
void io_write(uint32_t phys, uint32_t value, int size);

/* gte.c: the GTE, registers inline */
#include "gte.h"

#if defined(__clang__) || (defined(__GNUC__) && __GNUC__ >= 15)
#define TAIL __attribute__((musttail)) return
#else
#define TAIL return
#endif

/* The arrays behind guest addresses. On the 3DS their base is hidden from the compiler when the address is not a
   constant: GCC would fold `array + (register + constant)` into a relocation outside the program, which the 3DSX
   format cannot hold (the file does not load; tools/check3dsx.py looks for it). */
#ifdef __3DS__
static inline __attribute__((always_inline)) uint8_t *HostBase(uint8_t *array)
{
    __asm__("" : "+r"(array));
    return array;
}
#define HOST_BASE(array, p) (__builtin_constant_p(p) ? (array) : HostBase(array))
#else
#define HOST_BASE(array, p) (array)
#endif

/* A guest address as a host pointer (RAM or scratchpad only). */
static inline void *G2H(uint32_t a)
{
    uint32_t p = a & 0x1FFFFFFFu;
    if (p < 0x00800000u) {
        return HOST_BASE(psx_ram, p) + (p & 0x1FFFFFu);
    }
    if ((p & 0xFFFFFC00u) == 0x1F800000u) {
        return HOST_BASE(psx_scratch, p) + (p & 0x3FFu);
    }
    return 0;
}

static inline int is_ram(uint32_t p) { return p < 0x00800000u; }
static inline int is_scratch(uint32_t p) { return (p & 0xFFFFFC00u) == 0x1F800000u; }

static inline uint32_t LW(uint32_t a)
{
    uint32_t p = a & 0x1FFFFFFFu, v;
    if (is_ram(p)) { memcpy(&v, HOST_BASE(psx_ram, p) + (p & 0x1FFFFCu), 4); return v; }
    if (is_scratch(p)) { memcpy(&v, HOST_BASE(psx_scratch, p) + (p & 0x3FCu), 4); return v; }
    return io_read(p, 4);
}

static inline uint32_t LH(uint32_t a)
{
    uint32_t p = a & 0x1FFFFFFFu;
    uint16_t v;
    if (is_ram(p)) { memcpy(&v, HOST_BASE(psx_ram, p) + (p & 0x1FFFFEu), 2); return v; }
    if (is_scratch(p)) { memcpy(&v, HOST_BASE(psx_scratch, p) + (p & 0x3FEu), 2); return v; }
    return io_read(p, 2) & 0xFFFFu;
}

static inline uint32_t LB(uint32_t a)
{
    uint32_t p = a & 0x1FFFFFFFu;
    if (is_ram(p)) return HOST_BASE(psx_ram, p)[p & 0x1FFFFFu];
    if (is_scratch(p)) return HOST_BASE(psx_scratch, p)[p & 0x3FFu];
    return io_read(p, 1) & 0xFFu;
}

#ifdef R4_WATCH
void watch_hit(uint32_t addr, uint32_t value);
#define WATCH(p, v) do { if (((p) & 0x1FFFFCu) == (R4_WATCH)) watch_hit(p, v); } while (0)
#else
#define WATCH(p, v) do { } while (0)
#endif

static inline void SW(uint32_t a, uint32_t v)
{
    uint32_t p = a & 0x1FFFFFFFu;
    WATCH(p, v);
    if (is_ram(p)) { memcpy(HOST_BASE(psx_ram, p) + (p & 0x1FFFFCu), &v, 4); return; }
    if (is_scratch(p)) { memcpy(HOST_BASE(psx_scratch, p) + (p & 0x3FCu), &v, 4); return; }
    io_write(p, v, 4);
}

static inline void SH(uint32_t a, uint16_t v)
{
    uint32_t p = a & 0x1FFFFFFFu;
    WATCH(p, v);
    if (is_ram(p)) { memcpy(HOST_BASE(psx_ram, p) + (p & 0x1FFFFEu), &v, 2); return; }
    if (is_scratch(p)) { memcpy(HOST_BASE(psx_scratch, p) + (p & 0x3FEu), &v, 2); return; }
    io_write(p, v, 2);
}

static inline void SB(uint32_t a, uint8_t v)
{
    uint32_t p = a & 0x1FFFFFFFu;
    WATCH(p, v);
    if (is_ram(p)) { HOST_BASE(psx_ram, p)[p & 0x1FFFFFu] = v; return; }
    if (is_scratch(p)) { HOST_BASE(psx_scratch, p)[p & 0x3FFu] = v; return; }
    io_write(p, v, 1);
}

/* Unaligned word access (lwl/lwr/swl/swr), little-endian R3000 semantics. */
static inline uint32_t LWL(uint32_t a, uint32_t old)
{
    uint32_t w = LW(a & ~3u), sh = (3 - (a & 3)) * 8;
    uint32_t mask = sh ? (0xFFFFFFFFu >> (32 - sh)) : 0;
    return (old & mask) | (w << sh);
}

static inline uint32_t LWR(uint32_t a, uint32_t old)
{
    uint32_t w = LW(a & ~3u), sh = (a & 3) * 8;
    uint32_t mask = sh ? ~(0xFFFFFFFFu >> sh) : 0;
    return (old & mask) | (w >> sh);
}

static inline void SWL(uint32_t a, uint32_t v)
{
    uint32_t w = LW(a & ~3u), sh = (3 - (a & 3)) * 8;
    uint32_t keep = sh == 24 ? 0xFFFFFF00u : sh == 16 ? 0xFFFF0000u : sh == 8 ? 0xFF000000u : 0;
    SW(a & ~3u, (w & keep) | (v >> sh));
}

static inline void SWR(uint32_t a, uint32_t v)
{
    uint32_t w = LW(a & ~3u), sh = (a & 3) * 8;
    uint32_t keep = sh ? (0xFFFFFFFFu >> (32 - sh)) : 0;
    SW(a & ~3u, (w & keep) | (v << sh));
}

static inline void mips_div(uint32_t a, uint32_t b)
{
    int32_t n = (int32_t)a, d = (int32_t)b;
    if (d == 0) {
        cpu.hi = a;
        cpu.lo = n >= 0 ? 0xFFFFFFFFu : 1u;
    } else if (n == INT32_MIN && d == -1) {
        cpu.hi = 0;
        cpu.lo = 0x80000000u;
    } else {
        cpu.lo = (uint32_t)(n / d);
        cpu.hi = (uint32_t)(n % d);
    }
}

static inline void mips_divu(uint32_t a, uint32_t b)
{
    if (b == 0) {
        cpu.hi = a;
        cpu.lo = 0xFFFFFFFFu;
    } else {
        cpu.lo = a / b;
        cpu.hi = a % b;
    }
}

/* (R4_CHECK_SAVED lifts) a function that returns with a callee-saved register changed */
void saved_mismatch(uint32_t entry, int reg, uint32_t was, uint32_t now);
void s3_check(uint32_t entry);
#define SAVED_ENTER(e) const uint32_t _entry = (e); uint32_t _sv[10]; s3_check(e); \
    for (int _i = 0; _i < 8; _i++) _sv[_i] = cpu.r[16 + _i]; _sv[8] = cpu.r[29]; _sv[9] = cpu.r[30]
#define SAVED_LEAVE() do { for (int _i = 0; _i < 10; _i++) { int _r = _i < 8 ? 16 + _i : _i == 8 ? 29 : 30; \
    if (cpu.r[_r] != _sv[_i]) { saved_mismatch(_entry, _r, _sv[_i], cpu.r[_r]); break; } } } while (0)
