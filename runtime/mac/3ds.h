/* Just enough of libctru for the WipEout XL software renderer (n3ds/gpu_soft.h) to build on the Mac. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
#define SYSCLOCK_ARM11 268111856.0
enum { GFX_TOP = 0, GFX_BOTTOM = 1 };
enum { GFX_LEFT = 0, GFX_RIGHT = 1 };
static inline u64 svcGetSystemTick(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)((t.tv_sec + t.tv_nsec * 1e-9) * SYSCLOCK_ARM11);
}
u8 *gfxGetFramebuffer(int screen, int side, u16 *width, u16 *height);
static inline void gfxSetDoubleBuffering(int screen, bool on) { (void)screen; (void)on; }
static inline void gfxFlushBuffers(void) {}
static inline void gfxSwapBuffers(void) {}
