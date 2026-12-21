/* R4's copy of the WipEout XL rewrite's citro3d backend (gpu_3ds_r4.inc), its settings files read from R4's folder */
#include <stdio.h>
#include <string.h>

static FILE *R4Fopen(const char *path, const char *mode)
{
    static const char xl[] = "sdmc:/3ds/wipeoutxl/";
    char moved[256];
    if (!strncmp(path, xl, sizeof(xl) - 1)) {
        snprintf(moved, sizeof(moved), "sdmc:/3ds/r4native/%s", path + sizeof(xl) - 1);
        path = moved;
    }
    return fopen(path, mode);
}
#define fopen(p, m) R4Fopen(p, m)
#include "gpu_3ds_r4.inc"
