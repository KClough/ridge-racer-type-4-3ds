/* R4 native on the Mac: headless bring-up host. Loads SLUS_007.97, runs the lifted game, writes the shown picture
   every R4_SHOT_EVERY fields to R4_OUT (default /tmp/r4native), stops after R4_FIELDS fields.
   Pads: R4_PADS=file with lines "<field> <buttons hex>" (PlayStation bits, active high), held until the next line. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include "../hle.h"
#include "../hud.h"
#include "psx/spu.h"
#ifdef R4_XLATE
#include <sys/mman.h>
#include "xlate.h"
#else
#include "../../gen/lifted.h"
#endif

static const char *outDir = "/tmp/r4native";
static long maxFields = 600, shotEvery = 60;
static uint64_t shotFrom;
static const char *discPath;
int previewOn;
int PreviewWanted(void) { return shotEvery > 0 && field_count + 8 >= shotFrom && (field_count + 8) % (uint64_t)shotEvery < 9; }
static struct { long field; unsigned buttons; } padScript[2048];
static int padLines;

const char *host_disc_path(void) { return discPath; }
const char *host_card_dir(void) { return "/tmp/r4native/card"; }

/* sound: single-threaded, a field's samples rendered as the field passes; R4_WAV=path captures them */
void host_audio_lock(void) {}
void host_audio_unlock(void) {}

static FILE *wav;
static uint32_t wavFrames;
static double audioOwed;

static void WavHeader(void)
{
    uint32_t bytes = wavFrames * 4, v;
    fseek(wav, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, wav); v = 36 + bytes; fwrite(&v, 4, 1, wav);
    fwrite("WAVEfmt ", 1, 8, wav); v = 16; fwrite(&v, 4, 1, wav);
    uint16_t fmt[2] = {1, 2}; fwrite(fmt, 2, 2, wav);
    v = 44100; fwrite(&v, 4, 1, wav); v = 44100 * 4; fwrite(&v, 4, 1, wav);
    uint16_t blk[2] = {4, 16}; fwrite(blk, 2, 2, wav);
    fwrite("data", 1, 4, wav); fwrite(&bytes, 4, 1, wav);
    fseek(wav, 0, SEEK_END);
}

static void WavClose(void)
{
    if (wav) {
        WavHeader();
        fclose(wav);
        wav = NULL;
    }
}

static void AudioField(void)
{
    if (getenv("R4_PEEK") && field_count % 100 == 0) {
        uint32_t a = (uint32_t)strtoul(getenv("R4_PEEK"), NULL, 16);
        guest_log("f%llu peek %08x: %08x %08x %08x %08x", (unsigned long long)field_count, a, LW(a), LW(a + 4), LW(a + 8), LW(a + 12));
    }
    if (getenv("R4_STEER") && field_count % 10 == 0) {   /* the car's controls: steering, accelerator, brake, flags */
        extern int raceHudNow;
        fprintf(stderr, "steer %llu race %d: %d %u %u %02x\n", (unsigned long long)field_count, raceHudNow,
                (int8_t)psx_ram[0xADC88], psx_ram[0xADC89], psx_ram[0xADC8A], psx_ram[0xADC8B]);
    }
    if (getenv("R4_MUSICDBG") && field_count % 120 == 0) {
        char line[512];
        int o = snprintf(line, sizeof(line), "f%llu music", (unsigned long long)field_count);
        for (uint32_t a = 0x800F75C0u; a < 0x800F7630u && o < 480; a += 4) o += snprintf(line + o, sizeof(line) - o, " %x", LW(a));
        guest_log("%s", line);
    }
    int16_t buf[2 * 800];
    audioOwed += 44100.0 / 59.94;
    int n = (int)audioOwed;
    audioOwed -= n;
    audio_render(buf, n);
    if (hle_trace > 1 && field_count % 600 == 0) {
        extern Spu *psx_spu;
        extern unsigned xa_pushed; guest_log("xa pushed %u", xa_pushed);
        guest_log("spu: cnt %04x main %04x/%04x cd %04x/%04x kon-latch %08x", psx_spu->reg[0x1AA / 2], psx_spu->reg[0x180 / 2],
                  psx_spu->reg[0x182 / 2], psx_spu->reg[0x1B0 / 2], psx_spu->reg[0x1B2 / 2], psx_spu->key_latch);
        for (int v = 0; v < 24; v++) {
            SpuVoice *sv = &psx_spu->voice[v];
            if (psx_spu->key_latch & (1u << v))
                guest_log("  voice %d: vol %04x/%04x pitch %04x start %04x adsr %04x %04x level %04x phase %d addr %05x last %d",
                          v, sv->reg[0], sv->reg[1], sv->reg[2], sv->reg[3], sv->reg[4], sv->reg[5], sv->reg[6], (int)sv->phase, sv->address, sv->last);
        }
    }
    if (!wav && getenv("R4_WAV")) {
        wav = fopen(getenv("R4_WAV"), "wb");
        if (wav) {
            WavHeader();
            atexit(WavClose);
        }
    }
    if (wav) {
        fwrite(buf, 4, (size_t)n, wav);
        wavFrames += (uint32_t)n;
    }
}

/* R4_LATE=n: n fields in every 60 are lost (as when the 3DS is behind): the sound plays on without the game */
void host_audio_field(void)
{
    static int late = -1;
    if (late < 0) late = getenv("R4_LATE") ? atoi(getenv("R4_LATE")) : 0;
    AudioField();
    if (late && field_count % 60 == 0) {
        for (int i = 0; i < late; i++) AudioField();
    }
}

uint64_t host_ticks(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
double host_tick_rate(void) { return 1e9; }

uint16_t host_pad_buttons(int port)
{
    unsigned b = 0;
    if (port != 0) return 0;
    for (int i = 0; i < padLines && padScript[i].field <= (long)field_count; i++) {
        b = padScript[i].buttons;
    }
    return (uint16_t)b;
}

/* a pad line's bits 16-23: the stick's left-right position (0..255), when bit 24 is set */
int host_pad_analog(int port, uint8_t out[4])
{
    unsigned b = 0;
    if (port != 0) return 0;
    for (int i = 0; i < padLines && padScript[i].field <= (long)field_count; i++) {
        b = padScript[i].buttons;
    }
    if (!(b & 0x1000000u)) return 0;
    out[2] = (uint8_t)(b >> 16);
    return b & 0xA0u ? 2 : 1;
}

static uint8_t topScreen[400 * 240 * 3];
uint8_t *gfxGetFramebuffer(int screen, int side, uint16_t *w, uint16_t *h)
{
    (void)screen; (void)side;
    if (w) *w = 240;
    if (h) *h = 400;
    return topScreen;
}
void N3dsAfterPresent(void) {}
void N3dsStereoPlane(float plane) { static int n; if (getenv("R4_PLANE_LOG") && n++ % 60 == 0) fprintf(stderr, "plane %.0f at field %llu\n", plane, (unsigned long long)field_count); }
void N3dsTrace(const char *fmt, ...) { (void)fmt; }

extern uint64_t gpu_primitives;

void host_present(const uint16_t *vram, int stride, int x, int y, int w, int h, int depth24)
{
    (void)vram; (void)stride; (void)depth24;
    if (shotEvery > 0 && field_count >= shotFrom && field_count % (uint64_t)shotEvery == 0) {
        char path[512];
        snprintf(path, sizeof(path), "%s/shot_%05llu.ppm", outDir, (unsigned long long)field_count);
        gpu_dump_display(path);
        snprintf(path, sizeof(path), "%s/vram_%05llu.ppm", outDir, (unsigned long long)field_count);
        if (!getenv("R4_NOVRAM")) gpu_dump_vram(path);
        if (previewOn) {
            extern void PreviewDump(const char *);
            snprintf(path, sizeof(path), "%s/wide_%05llu.ppm", outDir, (unsigned long long)field_count);
            PreviewDump(path);
        }
        fprintf(stderr, "field %llu: display %d,%d %dx%d, %llu primitives so far, module %d\n",
                (unsigned long long)field_count, x, y, w, h, (unsigned long long)gpu_primitives, loaded_module());
    }
    if (getenv("R4_HASH") && field_count % 50 == 0) {   /* the whole guest state, to compare two builds */
        uint64_t h = 1469598103934665603ull;
        const uint64_t *q = (const uint64_t *)psx_ram;
        for (size_t i = 0; i < sizeof(psx_ram) / 8; i++) h = (h ^ q[i]) * 1099511628211ull;
        q = (const uint64_t *)psx_scratch;
        for (size_t i = 0; i < sizeof(psx_scratch) / 8; i++) h = (h ^ q[i]) * 1099511628211ull;
        q = (const uint64_t *)vram;
        for (size_t i = 0; i < (size_t)stride * 512 / 4; i++) h = (h ^ q[i]) * 1099511628211ull;
        fprintf(stderr, "hash %llu %016llx %llu\n", (unsigned long long)field_count, (unsigned long long)h, (unsigned long long)gpu_primitives);
    }
    if ((long)field_count >= maxFields) {
        { extern unsigned gteOpCount[64]; for (int i = 0; i < 64; i++) if (gteOpCount[i]) fprintf(stderr, "gte op %02x: %u\n", i, gteOpCount[i]); }
        { extern unsigned depthRecords, depthLookups, depthHits; extern uint32_t depthSampleKey[8], depthSampleQuery[8]; fprintf(stderr, "depth records %u lookups %u hits %u; OFX %d OFY %d H %d\n", depthRecords, depthLookups, depthHits, gte.c[24] >> 16, gte.c[25] >> 16, gte.c[26]); for (int i = 0; i < 8; i++) fprintf(stderr, "  rec %08x  query %08x\n", depthSampleKey[i], depthSampleQuery[i]); }
        { extern unsigned spu_reads, spu_writes; fprintf(stderr, "spu reads %u writes %u\n", spu_reads, spu_writes); }
        fprintf(stderr, "stopping after %ld fields\n", maxFields);
        exit(0);
    }
}

#ifdef R4_XLATE
#include <signal.h>
#include <ucontext.h>
static uint32_t *codeBase;
static void Crash(int sig, siginfo_t *si, void *u)
{
    const mcontext_t *m = &((ucontext_t *)u)->uc_mcontext;
    const unsigned long *r = &m->arm_r0;
    fprintf(stderr, "signal %d at %p, pc %08lx (code + %lx), lr %08lx (code + %lx), field %llu\n", sig, si->si_addr, m->arm_pc,
            m->arm_pc - (unsigned long)codeBase, m->arm_lr, m->arm_lr - (unsigned long)codeBase, (unsigned long long)field_count);
    for (int i = 0; i < 16; i++) fprintf(stderr, "r%d %08lx%c", i, r[i], i % 8 == 7 ? 10 : 32);
    { extern void xl_where(unsigned long); xl_where(m->arm_pc); xl_where(m->arm_lr); }
    _exit(1);
}
#endif

int main(int argc, char **argv)
{
#ifdef R4_XLATE
    { struct sigaction sa = {.sa_sigaction = Crash, .sa_flags = SA_SIGINFO}; sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL); }
#endif
    if (argc < 3) {
        fprintf(stderr, "usage: %s SLUS_007.97 DISC.cue\n", argv[0]);
        return 2;
    }
    discPath = argv[2];
    if (getenv("R4_OUT")) outDir = getenv("R4_OUT");
    if (getenv("R4_FIELDS")) maxFields = atol(getenv("R4_FIELDS"));
    if (getenv("R4_SHOT_EVERY")) shotEvery = atol(getenv("R4_SHOT_EVERY"));
    if (getenv("R4_SHOT_FROM")) shotFrom = (uint64_t)atol(getenv("R4_SHOT_FROM"));
    if (getenv("R4_TRACE")) hle_trace = atoi(getenv("R4_TRACE"));
    if (getenv("R4_PADS")) {
        FILE *f = fopen(getenv("R4_PADS"), "r");
        while (f && padLines < 2048 && fscanf(f, "%ld %x", &padScript[padLines].field, &padScript[padLines].buttons) == 2) {
            padLines++;
        }
        if (f) fclose(f);
    }
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s' /tmp/r4native/card", outDir);
    if (system(cmd) != 0) return 1;

    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    uint8_t header[0x800];
    if (fread(header, 1, sizeof(header), f) != sizeof(header)) return 1;
    uint32_t pc, load, size, sp;
    memcpy(&pc, header + 0x10, 4);
    memcpy(&load, header + 0x18, 4);
    memcpy(&size, header + 0x1C, 4);
    memcpy(&sp, header + 0x30, 4);
    if (fread(G2H(load), 1, size, f) != size) return 1;
    fclose(f);

#ifdef R4_XLATE
    {
        const uint32_t *text[XL_IMAGES];
        size_t bytes[XL_IMAGES], room = 16 << 20;
        for (int i = 0; i < XL_IMAGES; i++) {
            char path[600];
            snprintf(path, sizeof(path), "%.*s/ovl_%02d.bin", (int)(strrchr(argv[1], '/') - argv[1]), argv[1], xl_module_id(i));
            f = fopen(i ? path : argv[1], "rb");
            if (!f) { perror(path); return 1; }
            void *b = malloc(0x100000);
            if (!i) fseek(f, 0x800, SEEK_SET);
            bytes[i] = fread(b, 1, 0x100000, f);
            text[i] = b;
            fclose(f);
        }
        uint32_t *code = mmap(NULL, room, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        XlStats st;
        codeBase = code;
        const char *wrong = xl_translate(text, bytes, code, room, NULL, &st);
        fprintf(stderr, "translated %u functions, %u instructions to %u bytes in %.2f s\n", st.functions, st.instructions, st.code_bytes, st.seconds);
        if (wrong) { fprintf(stderr, "%s\n", wrong); return 1; }
        __builtin___clear_cache((char *)code, (char *)code + room);
        if (getenv("R4_DUMPCODE")) { FILE *o = fopen(getenv("R4_DUMPCODE"), "wb"); fwrite(code, 1, st.code_bytes, o); fclose(o); fprintf(stderr, "code at %p\n", (void *)code); }
    }
#endif
    { extern int gtePrecision; gtePrecision = getenv("R4_PRECISE") != NULL; }
    if (getenv("R4_MARGIN")) { extern int stereo_margin; stereo_margin = atoi(getenv("R4_MARGIN")); }
    if (getenv("R4_WIDE")) {
        extern int stereo_margin;
        previewOn = hudWide = hudBelow = 1;
        hudSpeedBelow = getenv("R4_SPEEDTOP") == NULL;
        stereo_margin += 40;
    }
    io_reset();
    memset(&cpu, 0, sizeof(cpu));
    cpu.r[29] = sp;
    cpu.r[30] = sp;
    cpu.r[31] = 0;
    fprintf(stderr, "R4 native: entry %08x, %u bytes at %08x\n", pc, size, load);
    dispatch(pc);
    fprintf(stderr, "the game returned from its entry point\n");
    return 0;
}
