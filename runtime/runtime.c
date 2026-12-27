/* R4 native: dispatch of guest addresses, CPU odds and ends, logging. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "cpu.h"
#ifndef R4_XLATE
#include "lifted.h"
#endif
#include "hle.h"

#ifndef R4_XLATE   /* (else in one block, xlate_mem.S) */
Cpu cpu;
uint8_t psx_ram[0x200000] __attribute__((aligned(64)));
uint8_t psx_scratch[0x400] __attribute__((aligned(64)));
#endif
int stereo_margin;
uint64_t prof_ticks[PROF_N];
uint64_t prof_gte_ops;

#define OVL_BASE 0x801149A8u
#define OVL_END 0x80130000u

#ifdef R4_XLATE
const uint32_t *xl_lookup(uint32_t addr);
int xl_return_address(uint32_t addr);
void xl_enter(const uint32_t *code);
#else
extern const uint32_t return_addresses[];
extern const int return_address_count;
#endif

void guest_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

void guest_fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "FATAL: ");
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n  ra=%08x sp=%08x v0=%08x a0=%08x a1=%08x a2=%08x a3=%08x\n", cpu.r[31], cpu.r[29],
            cpu.r[2], cpu.r[4], cpu.r[5], cpu.r[6], cpu.r[7]);
    hle_dump_state();
    exit(1);
}

#ifndef R4_XLATE
static GuestFnPtr find(const GuestFn *table, int count, uint32_t addr)
{
    int lo = 0, hi = count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (table[mid].addr == addr) {
            return table[mid].fn;
        }
        if (table[mid].addr < addr) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return 0;
}

static const struct {
    int id;
    const GuestFn *table;
    const int *count;
} modules[] = {
    {6, ovl_06_table, &ovl_06_count},   {8, ovl_08_table, &ovl_08_count},   {9, ovl_09_table, &ovl_09_count},
    {10, ovl_10_table, &ovl_10_count},  {11, ovl_11_table, &ovl_11_count}, {12, ovl_12_table, &ovl_12_count},
    {13, ovl_13_table, &ovl_13_count},  {14, ovl_14_table, &ovl_14_count}, {15, ovl_15_table, &ovl_15_count},
};

#endif

int loaded_module(void)
{
    return (int)LW(OVL_BASE);
}

#ifndef R4_XLATE
GuestFnPtr lookup(uint32_t addr)
{
    uint32_t a = addr | 0x80000000u;
    GuestFnPtr f = hle_lookup(a);
    if (f) {
        return f;
    }
    if (a >= OVL_BASE && a < OVL_END) {
        int id = loaded_module();
        for (unsigned i = 0; i < sizeof(modules) / sizeof(modules[0]); i++) {
            if (modules[i].id == id) {
                return find(modules[i].table, *modules[i].count, a);
            }
        }
        return 0;
    }
    return find(exe_table, exe_count, a);
}

#endif

void dispatch(uint32_t addr)
{
#ifdef R4_S3WATCH
    { static uint32_t last; if (cpu.r[19] != last) { if (last == 0x8009EBCCu) guest_log("s3 %08x -> %08x at dispatch(%08x) ra %08x module %d", last, cpu.r[19], addr, cpu.r[31], loaded_module()); last = cpu.r[19]; } }
#endif
    if (addr == 0) {
        uint32_t mode = LH(0x800F4E1Au), sub = LH(0x800F3BD6u), t = LW(0x8009EBCCu + 4 * mode);
        guest_log("dispatch(0): mode %u sub %u table %08x entry %08x s3 %08x", mode, sub, t, LW(t + 4 * sub), cpu.r[19]);
    }
    uint32_t a = addr & 0x1FFFFFFFu;
    if (a == 0xA0 || a == 0xB0 || a == 0xC0) {
        bios_call(a, cpu.r[9]);
        return;
    }
#ifdef R4_XLATE
    GuestFnPtr f = hle_lookup(addr | 0x80000000u);
    if (f) {
        f();
        return;
    }
    const uint32_t *code = xl_lookup(addr | 0x80000000u);
    if (code) {
        xl_enter(code);
        return;
    }
#else
    GuestFnPtr f = lookup(addr);
#endif
    if (!f) {
        guest_fatal("no function at %08x (module %d, game mode %u/%u); add it to data/seeds.txt", addr, loaded_module(),
                    LH(0x800F4E1Au), LH(0x800F3BD6u));
    }
    if (!f) {
    }
    f();
}

void jump_register(uint32_t target, uint32_t ret)
{
    uint32_t t = target | 0x80000000u;
    if (t == (ret | 0x80000000u)) {
        return;   /* a return through a register other than ra (Namco's renderer links through t8 and others) */
    }
#ifdef R4_XLATE
    if (!hle_lookup(t) && !xl_lookup(t) && xl_return_address(t)) {
        guest_log("jump to return address %08x (not this function's %08x)", t, ret);
        return;
    }
#else
    if (!lookup(target)) {
        /* not a function: a return to a caller further up? (a call's return address) */
        int lo = 0, hi = return_address_count - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (return_addresses[mid] == t) {
                guest_log("jump to return address %08x (not this function's %08x)", t, ret);
                return;
            }
            if (return_addresses[mid] < t) lo = mid + 1; else hi = mid - 1;
        }
    }
#endif
    cpu.link = ret;
    dispatch(target);
}

void illegal(uint32_t pc, uint32_t word)
{
    guest_fatal("illegal instruction %08x at %08x", word, pc);
}

void hle_syscall(uint32_t pc)
{
    (void)pc;
    switch (cpu.r[4]) {
    case 1:   /* EnterCriticalSection */
        cpu.r[2] = hle_enter_critical();
        break;
    case 2:   /* ExitCriticalSection */
        hle_exit_critical();
        break;
    default:
        guest_log("syscall %u at %08x", cpu.r[4], pc);
        break;
    }
}

void hle_break(uint32_t pc, uint32_t code)
{
    guest_fatal("break %u at %08x", code, pc);
}

void hle_rfe(void)
{
}

void cop0_write(int reg, uint32_t value)
{
    cpu.cop0[reg] = value;
}

#ifdef R4_WATCH
void watch_hit(uint32_t addr, uint32_t value)
{
    guest_log("watch: %08x <- %08x (ra=%08x, field %llu, module %d)", addr, value, cpu.r[31],
              (unsigned long long)field_count, loaded_module());
}
#endif

void saved_mismatch(uint32_t entry, int reg, uint32_t was, uint32_t now)
{
    static int count;
    if (count++ < 40) {
        guest_log("saved: %08x returns with r%d %08x (was %08x), ra %08x, module %d", entry, reg, now, was, cpu.r[31],
                  loaded_module());
    }
}

void s3_check(uint32_t entry)
{
    static uint32_t last, prev[8];
    static int n;
    if (cpu.r[19] != last && last == 0x8009EBCCu) {
        guest_log("s3 %08x -> %08x entering %08x (ra %08x); entered before:", last, cpu.r[19], entry, cpu.r[31]);
        for (int i = 0; i < 8; i++) guest_log("   %08x", prev[(n + i) % 8]);
    }
    last = cpu.r[19];
    prev[n++ % 8] = entry;
}
