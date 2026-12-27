/* R4 native, Nintendo 3DS host: loads SLUS_007.97 from the disc image and runs the lifted game.

   Files: sdmc:/3ds/r4native/disc.txt names the .cue (default sdmc:/roms/psx/R4 - Ridge Racer Type 4 (USA).cue);
   log.txt gets the runtime's messages. Fields are paced to the NTSC rate (59.94 a second) when the game is ahead.
   The test harness (test_3ds.c) runs when sdmc:/3ds/r4native/test/script.txt exists. */
#include <3ds.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "hle.h"
#ifdef R4_XLATE
#include <malloc.h>
#include "xlate.h"
#else
#include "lifted.h"
#endif
#include "psx/disc.h"

#define R4_DIR "sdmc:/3ds/r4native/"

u32 n3dsTestKeys(void);
void n3dsTestStick(int *x);
void N3dsTrace(const char *fmt, ...);

double n3dsTimeDisc;   /* (disc.c) seconds spent reading the disc */
static char discPath[256] = "sdmc:/roms/psx/R4 - Ridge Racer Type 4 (USA).cue";
static u64 nextField;
static u64 fieldEnd;
double mainBusyMax, mainBusyBigSum; unsigned mainBusyOver8, mainBusyOver12;
static u64 fieldTicks;
static unsigned slowFields, presented;
static u64 statStart;

const char *host_disc_path(void) { return discPath; }
const char *host_card_dir(void) { return R4_DIR "card"; }

uint64_t host_ticks(void) { return svcGetSystemTick(); }

/* Sound: NDSP pulls the SPU's mix (audio_render) on a thread of its own, on the New 3DS's second core, in small pieces
   so the SPU's lock (the game's register writes take it too) is held briefly; after the WipEout XL port's host. */
#define AUDIO_RATE 44100
#define AUDIO_FRAMES 512
#define AUDIO_BUFFERS 4
static LightLock audioLock;
static ndspWaveBuf waveBufs[AUDIO_BUFFERS];
static int16_t *audioPcm;
static LightEvent audioEvent;
static volatile bool audioRunning;
double n3dsTimeAudio;

/* The mixer let the lock go between pieces and took it straight back before a waiting thread woke, so the game
   could wait for whole buffers of mixing (WipEout XL lost ~15% that way). Waiters are counted; the mixer steps aside
   while anyone waits (at most 2 ms). n3dsTimeLockWait: the game's time waiting, for the profile. */
static int lockWaiters;
double n3dsTimeLockWait;
void host_audio_lock(void)
{
    if (!audioPcm) return;
    if (LightLock_TryLock(&audioLock) == 0) return;
    u64 t0 = svcGetSystemTick();
    __atomic_fetch_add(&lockWaiters, 1, __ATOMIC_SEQ_CST);
    LightLock_Lock(&audioLock);
    __atomic_fetch_sub(&lockWaiters, 1, __ATOMIC_SEQ_CST);
    n3dsTimeLockWait += (double)(svcGetSystemTick() - t0) / SYSCLOCK_ARM11;
}
static void LockYield(void)
{
    for (int i = 0; i < 100 && __atomic_load_n(&lockWaiters, __ATOMIC_SEQ_CST); i++) {
        svcSleepThread(20000);
    }
}
void host_audio_unlock(void) { if (audioPcm) LightLock_Unlock(&audioLock); }
void host_audio_field(void) {}

static void AudioFrame(void *data)
{
    (void)data;
    LightEvent_Signal(&audioEvent);
}

static void AudioMain(void *arg)
{
    (void)arg;
    while (audioRunning) {
        for (int i = 0; i < AUDIO_BUFFERS; i++) {
            ndspWaveBuf *wb = &waveBufs[i];
            if (wb->status == NDSP_WBUF_DONE || wb->status == NDSP_WBUF_FREE) {
                u64 t0 = svcGetSystemTick();
                for (int k = 0; k < AUDIO_FRAMES; k += 32) {
                    audio_render(wb->data_pcm16 + k * 2, 32);   /* (the game waits for the lock at most this long) */
                    LockYield();
                }
                n3dsTimeAudio += (double)(svcGetSystemTick() - t0) / SYSCLOCK_ARM11;
                DSP_FlushDataCache(wb->data_pcm16, AUDIO_FRAMES * 4);
                ndspChnWaveBufAdd(0, wb);
            }
        }
        LightEvent_Wait(&audioEvent);
    }
}

/* the disc read-ahead: a low-priority thread on the system core */
static volatile bool prefetchRunning = true;
static Thread prefetchThread, audioThread;

static void PrefetchMain(void *arg)
{
    (void)arg;
    while (prefetchRunning) {
        if (!cd_prefetch_step()) {
            svcSleepThread(4000000);   /* nothing to read: look again in 4 ms */
        }
    }
}

static void AudioStart(void)
{
    FILE *off = fopen(R4_DIR "nosound", "r");
    if (off) {
        fclose(off);
        return;
    }
    if (R_FAILED(ndspInit())) {
        printf("ndspInit failed (no /3ds/dspfirm.cdc?): no sound\n");
        return;
    }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_NONE);
    ndspChnSetRate(0, AUDIO_RATE);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    float mix[12] = {1.0f, 1.0f};
    ndspChnSetMix(0, mix);
    LightLock_Init(&audioLock);
    int16_t *pcm = linearAlloc(AUDIO_BUFFERS * AUDIO_FRAMES * 4);
    memset(pcm, 0, AUDIO_BUFFERS * AUDIO_FRAMES * 4);
    memset(waveBufs, 0, sizeof(waveBufs));
    for (int i = 0; i < AUDIO_BUFFERS; i++) {
        waveBufs[i].data_pcm16 = pcm + i * AUDIO_FRAMES * 2;
        waveBufs[i].nsamples = AUDIO_FRAMES;
        waveBufs[i].status = NDSP_WBUF_FREE;
    }
    LightEvent_Init(&audioEvent, RESET_ONESHOT);
    ndspSetCallback(AudioFrame, NULL);
    audioRunning = true;
    audioPcm = pcm;   /* (from here on the lock is used) */
    s32 priority = 0x30;
    bool isNew = false;
    svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
    APT_CheckNew3DS(&isNew);
    /* the second core, beside the render thread: on the system core it is preempted while holding the SPU lock and the
       game waits (hardware, 2026-12-15); sdmc:/3ds/r4native/audiocore.txt "1" puts it there anyway */
    int core = isNew ? 2 : 0;
    FILE *cf = fopen(R4_DIR "audiocore.txt", "r");
    int want = 2;
    if (cf) {
        if (fscanf(cf, "%d", &want) != 1) want = 1;
        fclose(cf);
    }
    if (want == 1 && R_SUCCEEDED(APT_SetAppCpuTimeLimit(70))) {
        core = 1;
    }
    Thread t = audioThread = threadCreate(AudioMain, NULL, 64 * 1024, priority - 1, core, false);
    N3dsTrace("audio thread %p on core %d", (void *)t, core);
}
double host_tick_rate(void) { return SYSCLOCK_ARM11; }

extern double n3dsTimeGpuWait, n3dsTimeDrawing;
extern double n3dsTimeGpu, n3dsTimePresent, n3dsTimeRender, n3dsTimeWaitRender, n3dsTimeAudio;
extern uint64_t gpu_primitives;

/* every 300 fields: where the time went, in ms per field */
static void R4Profile(double seconds, unsigned fields)
{
    static uint64_t lastTicks[PROF_N], lastOps, lastPrims;
    static double lastGpuWait, lastDrawing;
    static double lastGpu, lastPresent, lastRender, lastWaitRender, lastAudio, lastLockWait;
    double ms[PROF_N], f = 1000.0 / fields;
    for (int i = 0; i < PROF_N; i++) {
        ms[i] = (double)(prof_ticks[i] - lastTicks[i]) / SYSCLOCK_ARM11 * f;
        lastTicks[i] = prof_ticks[i];
    }
    double gpu = (n3dsTimeGpu - lastGpu) * f, present = (n3dsTimePresent - lastPresent) * f;
    double render = (n3dsTimeRender - lastRender) * f, waitRender = (n3dsTimeWaitRender - lastWaitRender) * f;
    double wall = seconds * f;
    N3dsTrace("prof ms/field: wall %.1f idle %.1f | ot %.1f (gpu record %.1f) gte %.1f cd %.1f present %.1f "
              "waitrender %.1f | game rest %.1f | render thread %.1f (gpu wait %.1f) gpu %.1f audio %.1f lockwait %.2f | %llu prims, %llu gte ops per field",
              wall, ms[PROF_WAIT], ms[PROF_OT], gpu, ms[PROF_GTE], ms[PROF_CD], present, waitRender,
              wall - ms[PROF_WAIT] - ms[PROF_OT] - ms[PROF_GTE] - ms[PROF_CD] - present - waitRender, render,
              (n3dsTimeGpuWait - lastGpuWait) * f, (n3dsTimeDrawing - lastDrawing) * f,
              (n3dsTimeAudio - lastAudio) * f,
              (n3dsTimeLockWait - lastLockWait) * f,
              (unsigned long long)((gpu_primitives - lastPrims) / fields),
              (unsigned long long)((prof_gte_ops - lastOps) / fields));
    {   /* 60 fps study: worst cases of the window (main core busy per field, render thread and GPU per frame), stereo share, slider */
        extern double n3dsRenderMax, n3dsGpuMax, n3dsSliderSum; extern unsigned n3dsSliderN, n3dsFrames, n3dsStereoFrames; extern int n3dsAaNow(void);
        extern double mainBusyMax, mainBusyBigSum; extern unsigned mainBusyOver8, mainBusyOver12;
        N3dsTrace("peak: main busy max %.1f ms/field (%u fields > 8.3, avg %.1f; %u > 12) | render thread max %.1f gpu max %.1f ms/frame | "
                  "%u frames, %u stereo, slider avg %.2f, aa %d",
                  mainBusyMax * 1000.0, mainBusyOver8, mainBusyOver8 ? mainBusyBigSum * 1000.0 / mainBusyOver8 : 0.0, mainBusyOver12, n3dsRenderMax * 1000.0, n3dsGpuMax * 1000.0,
                  n3dsFrames, n3dsStereoFrames, n3dsSliderN ? n3dsSliderSum / n3dsSliderN : 0.0, n3dsAaNow());
        mainBusyMax = mainBusyBigSum = 0; mainBusyOver8 = mainBusyOver12 = 0; n3dsRenderMax = n3dsGpuMax = n3dsSliderSum = 0; n3dsSliderN = 0; n3dsFrames = n3dsStereoFrames = 0;
    }
    lastGpuWait = n3dsTimeGpuWait, lastDrawing = n3dsTimeDrawing;
    lastGpu = n3dsTimeGpu, lastPresent = n3dsTimePresent, lastRender = n3dsTimeRender, lastWaitRender = n3dsTimeWaitRender;
    lastOps = prof_gte_ops, lastPrims = gpu_primitives, lastAudio = n3dsTimeAudio, lastLockWait = n3dsTimeLockWait;
}

uint16_t host_pad_buttons(int port)
{
    static const struct { u32 key; uint16_t psx; } map[] = {
        {KEY_SELECT, 0x0001}, {KEY_START, 0x0008}, {KEY_DUP, 0x0010}, {KEY_DRIGHT, 0x0020}, {KEY_DDOWN, 0x0040},
        {KEY_DLEFT, 0x0080}, {KEY_ZL, 0x0100}, {KEY_ZR, 0x0200}, {KEY_L, 0x0400}, {KEY_R, 0x0800},
        {KEY_X, 0x1000}, {KEY_A, 0x2000}, {KEY_B, 0x4000}, {KEY_Y, 0x8000},   /* positional: B cross, A circle */
    };
    if (port != 0) {
        return 0;
    }
    hidScanInput();
    u32 held = hidKeysHeld() | n3dsTestKeys();
    circlePosition c;
    hidCircleRead(&c);
    if (c.dx < -60) held |= KEY_DLEFT;
    if (c.dx > 60) held |= KEY_DRIGHT;
    if (c.dy > 60) held |= KEY_DUP;
    if (c.dy < -60) held |= KEY_DDOWN;
    uint16_t b = 0;
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (held & map[i].key) {
            b |= map[i].psx;
        }
    }
    return b;
}

/* The Circle Pad reaches about 155 either way and rests within about 20 of 0. */
#define CIRCLE_FULL 145
int host_pad_analog(int port, uint8_t out[4])
{
    int x;
    circlePosition c;

    if (port != 0) {
        return 0;
    }
    hidCircleRead(&c);
    x = c.dx;
    n3dsTestStick(&x);
    x = x * 128 / CIRCLE_FULL;
    out[2] = (uint8_t)(x < -128 ? 0 : x > 127 ? 255 : x + 128);
    return (hidKeysHeld() | n3dsTestKeys()) & (KEY_DLEFT | KEY_DRIGHT) ? 2 : 1;
}

/* Leaving (HOME menu close, power): every thread of ours stops before libctru shuts its services down */
void N3dsGpuExit(void);
void mdec_exit(void);
static void Shutdown(void)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;
    prefetchRunning = false;
    if (prefetchThread) {
        threadJoin(prefetchThread, U64_MAX);
        threadFree(prefetchThread);
    }
    if (audioPcm) {
        audioRunning = false;
        LightEvent_Signal(&audioEvent);
        if (audioThread) {
            threadJoin(audioThread, U64_MAX);
            threadFree(audioThread);
        }
        ndspChnWaveBufClear(0);
        ndspExit();
    }
    mdec_exit();
    N3dsGpuExit();
    gfxExit();
}

/* (gpu.c, once per field) keep to the console's field rate; quit on HOME/close */
void host_present(const uint16_t *vram, int stride, int x, int y, int w, int h, int depth24)
{
    (void)vram; (void)stride; (void)x; (void)y; (void)w; (void)h; (void)depth24;
    if (!aptMainLoop()) {
        Shutdown();
        exit(0);
    }
    u64 now = svcGetSystemTick();
    if (fieldEnd) {   /* 60 fps study: the main core's busy time for this field (from the last field's end to now) */
        double b = (double)(now - fieldEnd) / SYSCLOCK_ARM11;
        if (b > mainBusyMax) mainBusyMax = b;
        if (b > 0.0083) { mainBusyOver8++; mainBusyBigSum += b; }
        if (b > 0.012) mainBusyOver12++;
    }
    if (!nextField) {
        nextField = now;
        statStart = now;
    }
    nextField += fieldTicks;
    if (now < nextField) {
        svcSleepThread((s64)((nextField - now) * 1000000000ull / SYSCLOCK_ARM11));
        prof_ticks[PROF_WAIT] += svcGetSystemTick() - now;
    } else {
        slowFields++;
        if (now > nextField + fieldTicks * 4) {
            nextField = now;   /* far behind: don't try to catch up */
        }
    }
    presented++;
    if (presented % 300 == 0) {
        double s = (double)(svcGetSystemTick() - statStart) / SYSCLOCK_ARM11;
        N3dsTrace("fields %u: %.1f fields/s over the last 300, %u late, module %d, stick %d flags %02x", presented, 300.0 / s,
                  slowFields, loaded_module(), (int8_t)LB(0x800ADC88u), LB(0x800ADC8Bu));   /* (the car's controls: 0x80 = by stick) */
        R4Profile(s, 300);
        statStart = svcGetSystemTick();
        slowFields = 0;
    }
    fieldEnd = svcGetSystemTick();   /* (after the trace lines: their writing is not the game's time) */
}

static void Fail(const char *msg)
{
    printf("\n%s\n\nPress START to exit.\n", msg);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) {
            break;
        }
        gspWaitForVBlank();
    }
    gfxExit();
    exit(1);
}

#ifdef R4_XLATE
void CodeSled(void);   /* xlate_mem.S: 64 KB of code that does nothing; running it leaves none of what the code cache held */

static void Progress(int done, int total)
{
    printf("\x1b[8;0HPreparing the game from your disc: %3d%%", done * 100 / total);
    gfxFlushBuffers();
}

/* Translates the disc's code (xlate.c) into executable memory. The program itself holds none of the game. */
static void Translate(Disc *disc, const uint8_t *exe, uint32_t exeBytes)
{
    static const int moduleEntries[XL_IMAGES - 1] = {659, 660, 661, 662, 663, 665, 666, 667, 668};   /* in R4.BIN */
    static char wrong[200];
    const uint32_t *text[XL_IMAGES] = {(const uint32_t *)(exe + 0x800)};
    size_t bytes[XL_IMAGES] = {exeBytes - 0x800};
    int32_t lba;
    uint32_t size, *toc = malloc(4 * 2048);
    if (!DiscFindFile(disc, "R4.BIN", &lba, &size) || !DiscReadData(disc, lba, 4, (uint8_t *)toc) || toc[0] < 669 || toc[0] > 2000) {
        Fail("R4.BIN cannot be read from the disc");
    }
    for (int i = 1; i < XL_IMAGES; i++) {
        uint32_t from = toc[1 + moduleEntries[i - 1]], sectors = toc[2 + moduleEntries[i - 1]] - from;
        uint8_t *b = sectors && sectors < 256 ? malloc(sectors * 2048) : NULL;
        if (!b || !DiscReadData(disc, lba + (int32_t)from, (int)sectors, b)) Fail("R4.BIN's code cannot be read from the disc");
        int k = 1;   /* (a module begins with its number) */
        while (k < XL_IMAGES && xl_module_id(k) != *(const int *)b) k++;
        if (k == XL_IMAGES || text[k]) Fail("R4.BIN is not the US version's (SLUS-00797)");
        text[k] = (const uint32_t *)b, bytes[k] = sectors * 2048;
    }
    free(toc);
    size_t room = 8 << 20;
    uint32_t *code = memalign(0x1000, room);
    if (!code) Fail("not enough memory for the game's code");
    XlStats st = {0};
    const char *problem = xl_translate(text, bytes, code, room, Progress, &st);
    for (int i = 1; i < XL_IMAGES; i++) free((void *)text[i]);
    N3dsTrace("translated %u functions, %u instructions to %u bytes in %.2f s", st.functions, st.instructions, st.code_bytes, st.seconds);
    if (problem) { N3dsTrace("%s", problem); Fail(problem); }
    Handle self = 0;
    Result r = svcDuplicateHandle(&self, CUR_PROCESS_HANDLE);
    if (R_SUCCEEDED(r)) r = svcControlProcessMemory(self, (u32)code, 0, room, MEMOP_PROT, MEMPERM_READWRITE | MEMPERM_EXECUTE);
    if (R_FAILED(r)) {
        snprintf(wrong, sizeof(wrong), "the console refused memory for code (%08lx); Luma3DS is needed", (unsigned long)r);
        Fail(wrong);
    }
    svcCloseHandle(self);
    r = svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)code, st.code_bytes);
    if (R_FAILED(r)) r = GSPGPU_FlushDataCache(code, st.code_bytes);
    if (R_FAILED(r)) Fail("the game's code could not be written back to memory");
    CodeSled();
    CodeSled();
    printf("\x1b[8;0HThe game is ready (%.1f seconds).            \n", st.seconds);
}
#endif

int main(void)
{
    char error[256];
    osSetSpeedupEnable(true);
    gfxInitDefault();
    consoleInit(GFX_BOTTOM, NULL);
    printf("R4 native (Ridge Racer Type 4)\n\n");
    mkdir(R4_DIR, 0777);
    mkdir(R4_DIR "card", 0777);
    if (freopen(R4_DIR "log.txt", "w", stderr)) {
        setvbuf(stderr, NULL, _IOLBF, 0);
    }
    fieldTicks = (u64)(SYSCLOCK_ARM11 / 59.94);
    {
        /* XL's precise vertices (float positions per projection): for the stereo later, off for a flat picture */
        extern int gtePrecision;
        FILE *on = fopen(R4_DIR "precise", "r");
        gtePrecision = on != NULL;
        if (on) fclose(on);
    }

    FILE *f = fopen(R4_DIR "disc.txt", "r");
    if (f) {
        if (fgets(discPath, sizeof(discPath), f)) {
            discPath[strcspn(discPath, "\r\n")] = 0;
        }
        fclose(f);
    }
    printf("disc: %s\n", discPath);
    Disc *disc = DiscOpen(discPath, error, sizeof(error));
    if (!disc) {
        Fail(error);
    }
    int32_t lba;
    uint32_t size;
    if (!DiscFindFile(disc, "SLUS_007.97", &lba, &size) || size < 0x800 || size > 0x100000) {
        Fail("SLUS_007.97 is not on this disc (USA Ridge Racer Type 4 needed)");
    }
    uint8_t *exe = malloc((size + 2047) & ~2047u);
    if (!DiscReadData(disc, lba, (int)((size + 2047) / 2048), exe)) {
        Fail("cannot read SLUS_007.97");
    }
#ifdef R4_XLATE
    Translate(disc, exe, size);
#endif
    DiscClose(disc);
    uint32_t pc, load, tsize, sp;
    memcpy(&pc, exe + 0x10, 4);
    memcpy(&load, exe + 0x18, 4);
    memcpy(&tsize, exe + 0x1C, 4);
    memcpy(&sp, exe + 0x30, 4);
    memcpy(G2H(load), exe + 0x800, tsize);
    free(exe);

    io_reset();
    AudioStart();
    atexit(Shutdown);
    {
        s32 prio = 0x30;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        u32 limit = 0;
        if (R_SUCCEEDED(APT_GetAppCpuTimeLimit(&limit)) && limit < 30) APT_SetAppCpuTimeLimit(30);
        prefetchThread = threadCreate(PrefetchMain, NULL, 32 * 1024, prio + 1, 1, false);
        if (!prefetchThread) prefetchThread = threadCreate(PrefetchMain, NULL, 32 * 1024, prio + 1, 0, false);
        N3dsTrace("disc read-ahead thread %p", (void *)prefetchThread);
    }
    memset(&cpu, 0, sizeof(cpu));
    cpu.r[29] = sp;
    cpu.r[30] = sp;
    printf("entry %08lx, starting\n", (unsigned long)pc);
    N3dsTrace("R4 native: entry %08lx", (unsigned long)pc);
    dispatch(pc);
    Fail("the game returned from its entry point");
    return 0;
}
