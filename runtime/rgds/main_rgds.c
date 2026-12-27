/* R4 native on the RG DS Plus (SDL3, OpenGL ES 3, the top screen): loads SLUS_007.97 from the user's disc image and runs
   the lifted game.

   Everything is in one folder (R4_DIR, default the current one): disc/ with the .cue and .bin, card/ (memory card 1),
   r4.cfg (settings), gamecontrollerdb.txt. Select + Start held half a second quits.
   Tests: R4_PADS, R4_FIELDS, R4_SHOT_EVERY, R4_SHOT_FROM, R4_OUT, R4_HASH as in runtime/mac/main_mac.c; R4_FAST=1 runs
   unpaced and without sound; R4_SOFT=1 draws with the software renderer; R4_WAV=path captures the sound (with R4_FAST). */
#include <SDL3/SDL.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "lifted.h"
#include "psx/disc.h"
#include "host.h"

static char dir[400] = ".", discPath[900], cardDir[500];
static SDL_Window *window;
static SDL_GLContext context;
static SDL_AudioStream *audio;
static SDL_Mutex *audioLock;
static SDL_Gamepad *pad;
static SDL_Thread *prefetchThread;
static volatile int running = 1;
static int fast, stats = 1;
static double fieldSeconds = 1.0 / 59.94;
static double audioSeconds;

const char *host_disc_path(void) { return discPath; }
const char *host_card_dir(void) { return cardDir; }

static uint64_t Now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
uint64_t host_ticks(void) { return Now(); }
double host_tick_rate(void) { return 1e9; }

/* what gpu.c's test code and gpu_soft.h expect of their hosts */
int previewOn;
void PreviewNewPicture(void) {}
void PreviewTriangles(const void *s, const void *v, int a, int b, int c, int d, int e, int f)
{
    (void)s; (void)v; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
}
void N3dsAfterPresent(void) {}
void N3dsStereoPlane(float plane) { (void)plane; }
void N3dsTrace(const char *fmt, ...) { (void)fmt; }
uint8_t *gfxGetFramebuffer(int screen, int side, uint16_t *w, uint16_t *h)
{
    static uint8_t none[400 * 240 * 3];
    (void)screen; (void)side;
    if (w) *w = 240;
    if (h) *h = 400;
    return none;
}

/* Sound: SDL's audio thread pulls the SPU's mix in small pieces, so that the game never waits long for the lock */
void host_audio_lock(void) { if (audioLock) SDL_LockMutex(audioLock); }
void host_audio_unlock(void) { if (audioLock) SDL_UnlockMutex(audioLock); }

static FILE *wav;
static uint32_t wavFrames;
static void WavClose(void)
{
    uint32_t bytes = wavFrames * 4, head[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746D66, 16, 2 << 16 | 1, 44100,
                                               44100 * 4, 16 << 16 | 4, 0x61746164, bytes};
    if (!wav) return;
    fseek(wav, 0, SEEK_SET);
    fwrite(head, 4, 11, wav);
    fclose(wav);
    wav = NULL;
}

void host_audio_field(void)
{
    static double owed;
    static int16_t buf[2 * 800];
    if (!fast) return;
    owed += 44100.0 / 59.94;
    int n = (int)owed;
    owed -= n;
    audio_render(buf, n);
    if (wav) fwrite(buf, 4, (size_t)n, wav), wavFrames += (uint32_t)n;
}

static void SDLCALL AudioMain(void *user, SDL_AudioStream *stream, int more, int total)
{
    int16_t buf[2 * 64];
    uint64_t t0 = Now();
    (void)user; (void)total;
    for (; more > 0; more -= (int)sizeof(buf)) {
        audio_render(buf, 64);
        SDL_PutAudioStreamData(stream, buf, sizeof(buf));
    }
    audioSeconds += (double)(Now() - t0) * 1e-9;
}

static void AudioStart(void)
{
    SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, 44100};
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "1024");
    audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, AudioMain, NULL);
    if (!audio) {
        fprintf(stderr, "no sound: %s\n", SDL_GetError());
        return;
    }
    SDL_AudioSpec got;
    int frames = 0;
    SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(audio), &got, &frames);
    fprintf(stderr, "sound: %s, %d Hz, %d frames\n", SDL_GetCurrentAudioDriver(), got.freq, frames);
    SDL_ResumeAudioStreamDevice(audio);
}

static int SDLCALL PrefetchMain(void *arg)
{
    (void)arg;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    while (running) {
        if (!cd_prefetch_step()) SDL_Delay(4);
    }
    return 0;
}

static void Shutdown(void)
{
    static int done;
    if (done) return;
    done = 1;
    running = 0;
    if (prefetchThread) SDL_WaitThread(prefetchThread, NULL);
    if (audio) SDL_DestroyAudioStream(audio);
    WavClose();
    if (context) SDL_GL_DestroyContext(context);
    if (window) SDL_DestroyWindow(window);
    SDL_Quit();
}

static void Quit(int code)
{
    Shutdown();
    fflush(NULL);
    _exit(code);
}

static void Fail(const char *what, const char *why)
{
    fprintf(stderr, "%s: %s\n", what, why);
    Quit(1);
}

/* Window -------------------------------------------------------------------------------------------------------- */

void HostWindowSize(int *w, int *h) { SDL_GetWindowSizeInPixels(window, w, h); }

void HostSwap(void)
{
    SDL_GL_SwapWindow(window);
}

static void WindowOpen(void)
{
    const char *wanted = getenv("R4_DISPLAY");
    SDL_DisplayID chosen = 0;
    int count = 0;
    SDL_DisplayID *displays = SDL_GetDisplays(&count);
    for (int i = 0; displays && i < count; i++) {
        const char *name = SDL_GetDisplayName(displays[i]);
        const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(displays[i]);
        fprintf(stderr, "display %d: %s, %dx%d at %.3f Hz\n", i, name ? name : "?", m ? m->w : 0, m ? m->h : 0, m ? m->refresh_rate : 0);
        if (wanted && name && strstr(name, wanted)) chosen = displays[i];
    }
    if (!chosen && count) {
        if (wanted) fprintf(stderr, "no display %s: the first one\n", wanted);
        chosen = displays[0];
    }
    SDL_free(displays);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
    int full = SDL_strcmp(SDL_GetCurrentVideoDriver(), "offscreen") != 0;
    SDL_PropertiesID p = SDL_CreateProperties();
    SDL_SetStringProperty(p, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "R4");
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(chosen));
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(chosen));
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, 1024);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, 768);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, (Sint64)(SDL_WINDOW_OPENGL | (full ? SDL_WINDOW_FULLSCREEN : 0)));
    window = SDL_CreateWindowWithProperties(p);
    SDL_DestroyProperties(p);
    if (!window) Fail("window", SDL_GetError());
    context = SDL_GL_CreateContext(window);
    if (!context) Fail("OpenGL ES", SDL_GetError());
    SDL_GL_MakeCurrent(window, context);
    SDL_GL_SetSwapInterval(fast ? 0 : 1);
    SDL_HideCursor();
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
    /* the game's fields at the screen's own rate when that is close to 59.94 (no picture then shows a refresh longer) */
    if (m && m->refresh_rate > 58.5f && m->refresh_rate < 61.5f) {
        fieldSeconds = m->refresh_rate_numerator > 0 && m->refresh_rate_denominator > 0
                           ? (double)m->refresh_rate_denominator / m->refresh_rate_numerator : 1.0 / m->refresh_rate;
    }
    fprintf(stderr, "window on %s: %.3f fields a second\n", SDL_GetDisplayName(SDL_GetDisplayForWindow(window)), 1.0 / fieldSeconds);
}

/* Pads ---------------------------------------------------------------------------------------------------------- */

static struct { long field; unsigned buttons; } padScript[2048];
static int padLines;

static void Events(void)
{
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_QUIT) {
            fprintf(stderr, "quit\n");
            Quit(0);
        } else if (e.type == SDL_EVENT_GAMEPAD_ADDED && !pad) {
            pad = SDL_OpenGamepad(e.gdevice.which);
            fprintf(stderr, "pad: %s\n", pad ? SDL_GetGamepadName(pad) : SDL_GetError());
        } else if (e.type == SDL_EVENT_GAMEPAD_REMOVED && pad && SDL_GetGamepadID(pad) == e.gdevice.which) {
            SDL_CloseGamepad(pad);
            pad = NULL;
        }
    }
}

uint16_t host_pad_buttons(int port)
{
    /* (positional: the lower button is the cross, the right one the circle) */
    static const struct { SDL_GamepadButton button; uint16_t psx; } map[] = {
        {SDL_GAMEPAD_BUTTON_BACK, 0x0001}, {SDL_GAMEPAD_BUTTON_START, 0x0008},
        {SDL_GAMEPAD_BUTTON_DPAD_UP, 0x0010}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, 0x0020},
        {SDL_GAMEPAD_BUTTON_DPAD_DOWN, 0x0040}, {SDL_GAMEPAD_BUTTON_DPAD_LEFT, 0x0080},
        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 0x0400}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 0x0800},
        {SDL_GAMEPAD_BUTTON_NORTH, 0x1000}, {SDL_GAMEPAD_BUTTON_EAST, 0x2000},
        {SDL_GAMEPAD_BUTTON_SOUTH, 0x4000}, {SDL_GAMEPAD_BUTTON_WEST, 0x8000},
    };
    uint16_t b = 0;
    if (port != 0) return 0;
    for (int i = 0; i < padLines && padScript[i].field <= (long)field_count; i++) b = (uint16_t)padScript[i].buttons;
    if (!pad) return b;
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (SDL_GetGamepadButton(pad, map[i].button)) b |= map[i].psx;
    }
    if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8000) b |= 0x0100;
    if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 8000) b |= 0x0200;
    int x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX), y = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
    if (x < -12000) b |= 0x0080;
    if (x > 12000) b |= 0x0020;
    if (y < -16000) b |= 0x0010;
    if (y > 16000) b |= 0x0040;
    return b;
}

/* The stick's left-right position; STICK_FULL is where it counts as all the way. A script line's bits 16-23 are the position when bit 24 is set. */
#define STICK_FULL 30000
int host_pad_analog(int port, uint8_t out[4])
{
    unsigned b = 0;
    int x;

    if (port != 0) return 0;
    for (int i = 0; i < padLines && padScript[i].field <= (long)field_count; i++) b = padScript[i].buttons;
    if (b & 0x1000000u) {
        out[2] = (uint8_t)(b >> 16);
        return b & 0xA0u ? 2 : 1;
    }
    if (!pad) return 0;
    x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX) * 128 / STICK_FULL;
    out[2] = (uint8_t)(x < -128 ? 0 : x > 127 ? 255 : x + 128);
    return SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT) || SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) ? 2 : 1;
}

/* Select + Start held half a second */
static void QuitCombo(void)
{
    static uint64_t since;
    if (pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK) && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START)) {
        uint64_t now = Now();
        if (!since) since = now;
        if (now - since > 500000000ull) {
            fprintf(stderr, "quit (Select + Start)\n");
            Quit(0);
        }
    } else {
        since = 0;
    }
}

/* A field passed ----------------------------------------------------------------------------------------------- */

static long maxFields, shotEvery, shotFrom;
static const char *outDir = "/tmp/r4rgds";
static unsigned slow;
static double worst;   /* the longest field's work, seconds */
static uint64_t idle;

static void Profile(double seconds, unsigned fields)
{
    static uint64_t lastTicks[PROF_N], lastIdle, lastPrims;
    static double lastSubmit, lastSwap, lastGpu, lastAudio;
    static unsigned lastDraws, lastPictures, lastDecodes, lastTimed;
    extern uint64_t gpu_primitives;
    double f = 1000.0 / fields, ot = (double)(prof_ticks[PROF_OT] - lastTicks[PROF_OT]) * 1e-9 * f;
    unsigned pictures = gpuPictures - lastPictures, timed = gpuTimed - lastTimed;
    fprintf(stderr, "fields %llu: %.2f fields/s, %.2f pictures/s, %u late, worst %.1f ms, module %d | ms/field: idle %.1f, "
            "table walk %.1f, submit %.1f, swap %.1f, sound %.1f | GPU %.1f ms/picture | %u draws, %u prims, %u decodes a picture\n",
            (unsigned long long)field_count, fields / seconds, pictures / seconds, slow, worst * 1000, loaded_module(),
            (double)(idle - lastIdle) * 1e-9 * f, ot, (gpuTimeSubmit - lastSubmit) * f, (gpuTimeSwap - lastSwap) * f,
            (audioSeconds - lastAudio) * f, timed ? (gpuTimeGpu - lastGpu) * 1000 / timed : 0.0,
            pictures ? (gpuDraws - lastDraws) / pictures : 0, pictures ? (unsigned)((gpu_primitives - lastPrims) / pictures) : 0,
            pictures ? (gpuDecodes - lastDecodes) / pictures : 0);
    memcpy(lastTicks, prof_ticks, sizeof(lastTicks));
    lastIdle = idle, lastPrims = gpu_primitives, lastSubmit = gpuTimeSubmit, lastSwap = gpuTimeSwap, lastGpu = gpuTimeGpu;
    lastAudio = audioSeconds, lastDraws = gpuDraws, lastPictures = gpuPictures, lastDecodes = gpuDecodes, lastTimed = gpuTimed;
}

static uint64_t Fnv(uint64_t h, const void *data, size_t size)
{
    const uint64_t *q = data;
    for (size_t i = 0; i < size / 8; i++) h = (h ^ q[i]) * 1099511628211ull;
    return h;
}

void host_present(const uint16_t *vram, int stride, int x, int y, int w, int h, int depth24)
{
    static uint64_t next, statStart, last;
    (void)x; (void)y; (void)w; (void)h; (void)depth24;
    Events();
    QuitCombo();
    if (fast && shotFrom) gpuSkip = (long)field_count < shotFrom - 30;
    if (shotEvery > 0) {
        if ((long)field_count >= shotFrom && (long)field_count % shotEvery == 0) {
            char path[600];
            snprintf(path, sizeof(path), "%s/gl_%05llu.ppm", outDir, (unsigned long long)field_count + 1);
            GpuShot(path);   /* (the next field's present) */
        }
    }
    if (getenv("R4_DUMP") && (long)field_count == atol(getenv("R4_DUMP"))) {   /* the guest's state, to compare two builds */
        char path[600];
        snprintf(path, sizeof(path), "%s/ram.bin", outDir);
        FILE *f = fopen(path, "wb");
        if (f) {
            fwrite(psx_ram, 1, sizeof(psx_ram), f);
            fwrite(psx_scratch, 1, sizeof(psx_scratch), f);
            fwrite(vram, 2, (size_t)stride * 512, f);
            fclose(f);
        }
    }
    if (getenv("R4_STEER") && field_count % 10 == 0) {   /* the car's controls: steering, accelerator, brake, flags */
        extern int raceHudNow;
        fprintf(stderr, "steer %llu race %d: %d %u %u %02x\n", (unsigned long long)field_count, raceHudNow,
                (int8_t)psx_ram[0xADC88], psx_ram[0xADC89], psx_ram[0xADC8A], psx_ram[0xADC8B]);
    }
    if (getenv("R4_HASH") && field_count % 50 == 0) {
        uint64_t r = Fnv(Fnv(1469598103934665603ull, psx_ram, sizeof(psx_ram)), psx_scratch, sizeof(psx_scratch));
        fprintf(stderr, "hash %llu %016llx ram %016llx\n", (unsigned long long)field_count,
                (unsigned long long)Fnv(r, vram, (size_t)stride * 512 * 2), (unsigned long long)r);
    }
    uint64_t now = Now(), field = (uint64_t)(fieldSeconds * 1e9);
    if (!next) next = statStart = last = now;
    if ((double)(now - last) * 1e-9 > worst) worst = (double)(now - last) * 1e-9;
    if (!fast) {
        next += field;
        if (now < next) {
            struct timespec t = {(time_t)(next / 1000000000ull), (long)(next % 1000000000ull)};
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
            idle += Now() - now;
        } else {
            slow++;
            if (now > next + field * 4) next = now;   /* far behind: don't try to catch up */
        }
    }
    last = Now();
    if (stats && field_count % 300 == 0) {
        Profile((double)(last - statStart) * 1e-9, 300);
        statStart = last;
        slow = 0;
        worst = 0;
    }
    if (maxFields && (long)field_count >= maxFields) {
        fprintf(stderr, "stopping after %ld fields\n", maxFields);
        Quit(0);
    }
}

/* Start ---------------------------------------------------------------------------------------------------------- */

static void Settings(void)
{
    static const struct { const char *name; int *value; int low, high; } keys[] = {
        {"aa", &gfxAa, 1, 4}, {"bilinear", &gfxBilinear, 0, 1}, {"perspective", &gfxPerspective, 0, 1},
        {"mipmaps", &gfxMipmaps, 0, 2}, {"seams", &gfxSeams, 0, 1}, {"stats", &stats, 0, 1},
    };
    char path[500], name[32];
    int value;
    snprintf(path, sizeof(path), "%s/r4.cfg", dir);
    FILE *f = fopen(path, "r");
    char line[200];
    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, " %31[a-z] = %d", name, &value) != 2) continue;
        for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            if (!strcmp(name, keys[i].name) && value >= keys[i].low && value <= keys[i].high) *keys[i].value = value;
        }
    }
    if (f) fclose(f);
}

static void FindDisc(void)
{
    char path[500];
    snprintf(path, sizeof(path), "%s/disc", dir);
    DIR *d = opendir(path);
    for (struct dirent *e; d && (e = readdir(d));) {
        const char *dot = strrchr(e->d_name, '.');
        if (e->d_name[0] != '.' && dot && !strcasecmp(dot, ".cue")) snprintf(discPath, sizeof(discPath), "%s/%s", path, e->d_name);
    }
    if (d) closedir(d);
    if (!discPath[0]) Fail("no disc", "put the USA disc's .cue and .bin into the folder disc");
}

int main(int argc, char **argv)
{
    char error[256], path[500];
    setvbuf(stderr, NULL, _IOLBF, 0);
    if (getenv("R4_DIR")) snprintf(dir, sizeof(dir), "%s", getenv("R4_DIR"));
    fast = getenv("R4_FAST") != NULL;
    if (getenv("R4_OUT")) outDir = getenv("R4_OUT");
    if (getenv("R4_FIELDS")) maxFields = atol(getenv("R4_FIELDS"));
    if (getenv("R4_SHOT_EVERY")) shotEvery = atol(getenv("R4_SHOT_EVERY")), mkdir(outDir, 0777);
    if (getenv("R4_SHOT_FROM")) shotFrom = atol(getenv("R4_SHOT_FROM"));
    if (getenv("R4_TRACE")) hle_trace = atoi(getenv("R4_TRACE"));
    if (getenv("R4_PADS")) {
        FILE *f = fopen(getenv("R4_PADS"), "r");
        while (f && padLines < 2048 && fscanf(f, "%ld %x", &padScript[padLines].field, &padScript[padLines].buttons) == 2) padLines++;
        if (f) fclose(f);
    }
    snprintf(cardDir, sizeof(cardDir), "%s/card", dir);
    mkdir(cardDir, 0777);
    Settings();
    if (getenv("R4_SEAMS")) gfxSeams = atoi(getenv("R4_SEAMS"));
    if (getenv("R4_AA")) gfxAa = atoi(getenv("R4_AA"));
    if (argc > 1) snprintf(discPath, sizeof(discPath), "%s", argv[1]); else FindDisc();

    SDL_SetAppMetadata("R4", NULL, "r4native");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");   /* (no window focus on the console's bare screen) */
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | (fast ? 0 : SDL_INIT_AUDIO))) {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) Fail("SDL", SDL_GetError());
    }
    snprintf(path, sizeof(path), "%s/gamecontrollerdb.txt", dir);
    SDL_AddGamepadMappingsFromFile(path);
    WindowOpen();

    fprintf(stderr, "disc: %s\n", discPath);
    Disc *disc = DiscOpen(discPath, error, sizeof(error));
    if (!disc) Fail("disc", error);
    int32_t lba;
    uint32_t size;
    if (!DiscFindFile(disc, "SLUS_007.97", &lba, &size) || size < 0x800 || size > 0x100000) {
        Fail("disc", "SLUS_007.97 is not on it (the USA Ridge Racer Type 4 is needed)");
    }
    uint8_t *exe = malloc((size + 2047) & ~2047u);
    if (!DiscReadData(disc, lba, (int)((size + 2047) / 2048), exe)) Fail("disc", "cannot read SLUS_007.97");
    DiscClose(disc);
    uint32_t pc, load, tsize, sp;
    memcpy(&pc, exe + 0x10, 4);
    memcpy(&load, exe + 0x18, 4);
    memcpy(&tsize, exe + 0x1C, 4);
    memcpy(&sp, exe + 0x30, 4);
    if (tsize > size - 0x800) tsize = size - 0x800;
    memcpy(G2H(load), exe + 0x800, tsize);
    free(exe);

    audioLock = SDL_CreateMutex();
    io_reset();
    if (fast) {
        if (getenv("R4_WAV") && (wav = fopen(getenv("R4_WAV"), "wb"))) fseek(wav, 44, SEEK_SET);
    } else {
        AudioStart();
        prefetchThread = SDL_CreateThread(PrefetchMain, "read-ahead", NULL);
    }
    atexit(Shutdown);
    memset(&cpu, 0, sizeof(cpu));
    cpu.r[29] = sp;
    cpu.r[30] = sp;
    fprintf(stderr, "entry %08x\n", pc);
    dispatch(pc);
    Fail("the game", "returned from its entry point");
    return 0;
}
