/* The translator: the disc's MIPS code -> ARMv6 code, on the machine that runs it. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "cpu.h"

#define XL_IMAGES 10   /* the executable, then the nine code modules in image_meta's order */
typedef struct {
    double seconds;
    unsigned functions, instructions, code_bytes;
} XlStats;

int xl_module_id(int image);                                            /* 0: the executable */
/* text[i]: image i as on the disc (the executable without its 0x800 header). Returns 0, or what is wrong. */
const char *xl_translate(const uint32_t *const text[XL_IMAGES], const size_t bytes[XL_IMAGES], uint32_t *code,
                         size_t code_bytes, void (*progress)(int done, int total), XlStats *stats);
