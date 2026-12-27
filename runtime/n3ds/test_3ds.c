/* WipEout XL 3DS port: the test harness. Only when sdmc:/3ds/r4native/test/script.txt exists.
   Lines: "<frame> <BUTTON> <frames held>", "<frame> shot", "<frame> quit"; frames are presented pictures.
   Buttons: A B X Y L R ZL ZR START SELECT UP DOWN LEFT RIGHT. Screenshots go to test/shot_<frame>.ppm;
   test/log.txt gets the time between pictures every 60 of them. */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define TEST_DIR "sdmc:/3ds/r4native/test/"
#define EVENTS_MAX 512

typedef struct { uint32_t frame, hold; u32 key; int kind; } Event;   /* kind 0 key, 1 shot, 2 quit, 3 touch (key: x << 16 | y), 4 Circle Pad (key: x) */
static Event events[EVENTS_MAX];
static int eventsLen, testOn, testInitDone;
static uint32_t frame;
static FILE *logFile;
static u64 lastTick;
static double sum, worst;

static void TestInit(void)
{
    static const struct { const char *name; u32 key; } names[] = {
        {"A", KEY_A}, {"B", KEY_B}, {"X", KEY_X}, {"Y", KEY_Y}, {"L", KEY_L}, {"R", KEY_R}, {"ZL", KEY_ZL},
        {"ZR", KEY_ZR}, {"START", KEY_START}, {"SELECT", KEY_SELECT}, {"UP", KEY_DUP}, {"DOWN", KEY_DDOWN},
        {"LEFT", KEY_DLEFT}, {"RIGHT", KEY_DRIGHT},
    };
    char line[128], word[32];
    FILE *f;

    testInitDone = 1;
    f = fopen(TEST_DIR "script.txt", "r");
    if (!f) {
        /* profile mode: test/profile alone (no script): played by hand, timings to trace.txt and log.txt only */
        FILE *profile = fopen(TEST_DIR "profile", "r");
        if (profile) {
            fclose(profile);
            testOn = 1;
            logFile = fopen(TEST_DIR "log.txt", "w");
            lastTick = svcGetSystemTick();
        }
        return;
    }
    while (fgets(line, sizeof(line), f) && eventsLen < EVENTS_MAX) {
        unsigned at = 0, hold = 1;
        if (line[0] == '#' || sscanf(line, "%u %31s %u", &at, word, &hold) < 2) {
            continue;
        }
        Event *e = &events[eventsLen];
        *e = (Event){at, hold, 0, -1};
        if (!strcmp(word, "shot")) e->kind = 1;
        else if (!strcmp(word, "quit")) e->kind = 2;
        else if (!strncmp(word, "TOUCH:", 6)) {
            unsigned tx, ty;
            if (sscanf(word + 6, "%u,%u", &tx, &ty) == 2) { e->kind = 3; e->key = tx << 16 | ty; }
        } else if (!strncmp(word, "STICK:", 6)) {
            e->kind = 4; e->key = (u32)atoi(word + 6);
        } else {
            for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
                if (!strcmp(word, names[i].name)) { e->kind = 0; e->key = names[i].key; }
            }
        }
        if (e->kind >= 0) {
            eventsLen++;
        }
    }
    fclose(f);
    testOn = 1;
    logFile = fopen(TEST_DIR "log.txt", "w");
    lastTick = svcGetSystemTick();
}

/* test runs: a line per event. Lines go to a RAM buffer; a lowest-priority thread on core 1 appends them to
   trace.txt every 100 ms (WipEout XL: fflush per line cost ~8%, and the SD card's file growth stalled the caller).
   A stall of the game still reaches the file; a crash loses at most the last 100 ms. Never preallocate the file. */
#define TRACE_BUF (256 * 1024)
static char traceBuf[TRACE_BUF], traceOut[TRACE_BUF];
static size_t traceLen;
static unsigned traceDropped;
static LightLock traceLock;
static LightEvent traceEvent;
static Thread traceThread;
static volatile int traceRunning;
static FILE *traceFile;

static void TraceWrite(void)
{
    size_t n;
    unsigned dropped;
    LightLock_Lock(&traceLock);
    n = traceLen;
    memcpy(traceOut, traceBuf, n);
    traceLen = 0;
    dropped = traceDropped;
    traceDropped = 0;
    LightLock_Unlock(&traceLock);
    u64 t0 = svcGetSystemTick();
    if (n) fwrite(traceOut, 1, n, traceFile);
    if (dropped) fprintf(traceFile, "trace: %u lines dropped (buffer full)\n", dropped);
    if (n || dropped) fflush(traceFile);
    double ms = (double)(svcGetSystemTick() - t0) / SYSCLOCK_ARM11 * 1000;
    if (ms > 50) {   /* (the SD card stalled this write: logged with the next one) */
        int len = snprintf(traceOut, 128, "%.3f trace: write took %.0f ms\n", (double)t0 / SYSCLOCK_ARM11, ms);
        fwrite(traceOut, 1, len, traceFile);
    }
}

static void TraceMain(void *arg)
{
    (void)arg;
    while (traceRunning) {
        LightEvent_WaitTimeout(&traceEvent, 100000000LL);
        TraceWrite();
    }
    TraceWrite();
}

static void TraceExit(void)
{
    if (traceThread) {
        traceRunning = 0;
        LightEvent_Signal(&traceEvent);
        threadJoin(traceThread, U64_MAX);
        threadFree(traceThread);
        traceThread = NULL;
    } else if (traceFile) {
        TraceWrite();
    }
    if (traceFile) fclose(traceFile);
    traceFile = NULL;
}

void N3dsTrace(const char *fmt, ...)
{
    static int traceFailed;
    char line[512];
    int len;
    va_list ap;
    if (!testInitDone) {
        TestInit();
    }
    if (!testOn || traceFailed) {
        return;
    }
    if (!traceFile) {
        traceFile = fopen(TEST_DIR "trace.txt", "w");
        if (!traceFile) { traceFailed = 1; return; }
        LightLock_Init(&traceLock);
        LightEvent_Init(&traceEvent, RESET_ONESHOT);
        traceRunning = 1;
        traceThread = threadCreate(TraceMain, NULL, 16 * 1024, 0x3F, 1, false);
        if (!traceThread) traceThread = threadCreate(TraceMain, NULL, 16 * 1024, 0x3F, 0, false);
        atexit(TraceExit);
    }
    {
        u32 tid = 0;
        svcGetThreadId(&tid, CUR_THREAD_HANDLE);
        len = snprintf(line, sizeof(line), "%.3f t%lu ", (double)svcGetSystemTick() / SYSCLOCK_ARM11, (unsigned long)tid);
    }
    va_start(ap, fmt);
    len += vsnprintf(line + len, sizeof(line) - len - 1, fmt, ap);
    va_end(ap);
    if (len > (int)sizeof(line) - 2) len = sizeof(line) - 2;
    line[len++] = '\n';
    LightLock_Lock(&traceLock);
    if (traceLen + len <= TRACE_BUF) {
        memcpy(traceBuf + traceLen, line, len);
        traceLen += len;
    } else {
        traceDropped++;
    }
    LightLock_Unlock(&traceLock);
    if (!traceThread) {   /* (no thread: write in place, as before) */
        TraceWrite();
    }
}

u32 n3dsTestKeys(void)
{
    u32 keys = 0;

    if (!testInitDone) {
        TestInit();
    }
    for (int i = 0; i < eventsLen; i++) {
        if (events[i].kind == 0 && frame >= events[i].frame && frame < events[i].frame + events[i].hold) {
            keys |= events[i].key;
        }
    }
    return keys;
}

/* test runs: the Circle Pad's left-right position now (script "STICK:x", -155..155) */
void n3dsTestStick(int *x)
{
    for (int i = 0; i < eventsLen; i++) {
        if (events[i].kind == 4 && frame >= events[i].frame && frame < events[i].frame + events[i].hold) {
            *x = (int)events[i].key;
        }
    }
}

/* test runs: a touch of the bottom screen held now (script "TOUCH:x,y") */
int n3dsTestTouch(int *x, int *y)
{
    for (int i = 0; i < eventsLen; i++) {
        if (events[i].kind == 3 && frame >= events[i].frame && frame < events[i].frame + events[i].hold) {
            *x = (int)(events[i].key >> 16), *y = (int)(events[i].key & 0xFFFF);
            return 1;
        }
    }
    return 0;
}

static void ScreenshotSide(gfx3dSide_t side, const char *suffix);
static void Screenshot(void)
{
    ScreenshotSide(GFX_LEFT, "");
    if (gfxIs3D()) {
        ScreenshotSide(GFX_RIGHT, "_r");
    }
    {
        /* the bottom screen (the race HUD), when it has the top's format */
        u16 fw, fh;
        u8 *fb = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fw, &fh);
        char name[96];
        static u8 row[320 * 3];
        FILE *f;

        if (gfxGetScreenFormat(GFX_BOTTOM) != GSP_BGR8_OES) {
            return;
        }
        snprintf(name, sizeof(name), TEST_DIR "shot_%05lu_b.ppm", (unsigned long)frame);
        f = fopen(name, "wb");
        if (!f) {
            return;
        }
        fprintf(f, "P6\n320 240\n255\n");
        for (int y = 0; y < 240; y++) {
            for (int x = 0; x < 320; x++) {
                u8 *p = fb + (x * 240 + (239 - y)) * 3;   /* BGR8 */
                row[x * 3 + 0] = p[2];
                row[x * 3 + 1] = p[1];
                row[x * 3 + 2] = p[0];
            }
            fwrite(row, 1, sizeof(row), f);
        }
        fclose(f);
    }
}

static void ScreenshotSide(gfx3dSide_t side, const char *suffix)
{
    u16 fw, fh;
    u8 *fb = gfxGetFramebuffer(GFX_TOP, side, &fw, &fh);
    char name[96];
    static u8 row[400 * 3];
    FILE *f;

    snprintf(name, sizeof(name), TEST_DIR "shot_%05lu%s.ppm", (unsigned long)frame, suffix);
    f = fopen(name, "wb");
    if (!f) {
        return;
    }
    fprintf(f, "P6\n400 240\n255\n");
    for (int y = 0; y < 240; y++) {
        for (int x = 0; x < 400; x++) {
            u8 *p = fb + (x * 240 + (239 - y)) * 3;   /* BGR8 */
            row[x * 3 + 0] = p[2];
            row[x * 3 + 1] = p[1];
            row[x * 3 + 2] = p[0];
        }
        fwrite(row, 1, sizeof(row), f);
    }
    fclose(f);
}

void N3dsAfterPresent(void)
{
    u64 now;
    double dt;

    if (!testInitDone) {
        TestInit();
    }
    if (!testOn) {
        return;
    }
    now = svcGetSystemTick();
    dt = (double)(now - lastTick) / SYSCLOCK_ARM11;
    lastTick = now;
    sum += dt;
    worst = dt > worst ? dt : worst;
    frame++;
    if (frame < 400) N3dsTrace("present %lu", (unsigned long)frame);
    if (logFile && frame % 60 == 0) {
        fprintf(logFile, "picture %lu: avg %.1f ms, max %.1f ms\n", (unsigned long)frame, sum / 60 * 1000, worst * 1000);
        fflush(logFile);
        sum = worst = 0;
    }
    for (int i = 0; i < eventsLen; i++) {
        if (events[i].frame != frame) {
            continue;
        }
        if (events[i].kind == 1) {
            void N3dsGpuSettle(void);
            N3dsGpuSettle();
            Screenshot();
        } else if (events[i].kind == 2) {
            FILE *d = fopen(TEST_DIR "done", "w");
            if (d) fclose(d);
            if (logFile) fclose(logFile);
            exit(0);
        }
    }
}
