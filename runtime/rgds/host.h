/* RG DS Plus host (main_rgds.c) <-> renderer (gpu_gles.c) */
#pragma once
void HostWindowSize(int *w, int *h);
void HostSwap(void);
extern int gpuSkip;               /* tests: pictures are not drawn */
void GpuShot(const char *path);   /* the next picture shown goes to this PPM */

extern int gfxAa, gfxBilinear, gfxPerspective, gfxMipmaps, gfxSeams;   /* settings, before GpuInit */
extern double gpuTimeSubmit, gpuTimeSwap, gpuTimeGpu;        /* seconds */
extern unsigned gpuDraws, gpuPictures, gpuDecodes, gpuVerts, gpuTimed;
