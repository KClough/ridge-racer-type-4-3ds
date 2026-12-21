/* R4 native: the BIOS functions the game's library stubs call (A0h/B0h/C0h tables), and the kernel's events.
   Memory cards are absent for now (every card operation reports "no card"). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include <dirent.h>
#include <sys/stat.h>

/* ---- memory card 1 as files (host_card_dir()/<name>), card 2 absent ---- */
const char *host_card_dir(void);
static FILE *cardFiles[8];
static char findPattern[32];
static DIR *findDir;
#define DIRENT_ADDR 0x8000E200u   /* (BIOS RAM: unused) */

static void GuestStr(uint32_t a, char *out, int size)
{
    int i = 0;
    for (; i < size - 1 && (out[i] = (char)LB(a + (uint32_t)i)); i++) {}
    out[i] = 0;
}

/* "bu00:NAME" -> host path; 0 for anything but card 1 */
static int CardPath(uint32_t guestName, char *path, int size, char *nameOut)
{
    char name[64];
    GuestStr(guestName, name, sizeof(name));
    if (strncmp(name, "bu00:", 5) != 0) {
        return 0;
    }
    if (nameOut) snprintf(nameOut, 32, "%s", name + 5);
    snprintf(path, (size_t)size, "%s/%s", host_card_dir(), name + 5);
    return 1;
}

/* A card answers a few milliseconds after the request (and libcard clears pending events right after asking): the
   answer is delivered on the next field (bios_field). */
static uint32_t cardPending;
static int cardListed;   /* the game has looked at the card's files (firstfile) */

/* The card folder laid out as a card: each file (sorted by name) takes whole 8 KB blocks from block 1 on; sector 0
   is the "MC" header, sectors 1-15 the directory frames, block n's data at sectors n*64 on. */
static void CardRawSector(uint32_t n, uint8_t s[128])
{
    struct { char name[21]; uint32_t size; } files[15];
    int count = 0;
    memset(s, 0, 128);
    DIR *d = opendir(host_card_dir());
    struct dirent *e;
    while (d && (e = readdir(d)) && count < 15) {
        if (e->d_name[0] == '.' || strlen(e->d_name) > 20) continue;
        char path[300];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", host_card_dir(), e->d_name);
        if (stat(path, &st) != 0 || st.st_size <= 0) continue;
        snprintf(files[count].name, sizeof(files[count].name), "%s", e->d_name);
        files[count].size = (uint32_t)st.st_size;
        count++;
    }
    if (d) closedir(d);
    for (int i = 0; i < count; i++)   /* (sorted, so blocks stay put between calls) */
        for (int j = i + 1; j < count; j++)
            if (strcmp(files[j].name, files[i].name) < 0) { __typeof__(files[0]) t = files[i]; files[i] = files[j]; files[j] = t; }
    int blockFile[16], blockIndex[16], blockCount[16];
    for (int i = 0; i < 16; i++) blockFile[i] = -1;
    int next = 1;
    for (int f = 0; f < count; f++) {
        int blocks = (int)((files[f].size + 8191) / 8192);
        for (int k = 0; k < blocks && next < 16; k++, next++) {
            blockFile[next] = f, blockIndex[next] = k, blockCount[next] = blocks;
        }
    }
    if (n == 0) {
        s[0] = 'M', s[1] = 'C';
    } else if (n < 16) {
        int f = blockFile[n];
        if (f < 0) {
            s[0] = 0xA0, s[8] = 0xFF, s[9] = 0xFF;
        } else {
            int k = blockIndex[n], last = k == blockCount[n] - 1;
            s[0] = k == 0 ? 0x51 : last ? 0x53 : 0x52;
            if (k == 0) {
                memcpy(s + 4, &files[f].size, 4);
                memcpy(s + 10, files[f].name, strlen(files[f].name));
            }
            uint16_t nx = last ? 0xFFFF : (uint16_t)(n);   /* (next block, 0-based: n + 1 - 1) */
            s[8] = (uint8_t)nx, s[9] = (uint8_t)(nx >> 8);
        }
    } else if (n < 36) {
        s[0] = s[1] = s[2] = s[3] = 0xFF;
        s[8] = s[9] = 0xFF;
    } else if (n >= 64 && n < 1024) {
        int blk = (int)(n / 64), f = blockFile[blk];
        if (f >= 0) {
            char path[300];
            snprintf(path, sizeof(path), "%s/%s", host_card_dir(), files[f].name);
            FILE *fp = fopen(path, "rb");
            if (fp) {
                fseek(fp, (long)blockIndex[blk] * 8192 + (long)(n % 64) * 128, SEEK_SET);
                if (fread(s, 1, 128, fp) == 0) {}
                fclose(fp);
            }
        }
        return;
    }
    if (n < 64) {
        uint8_t x = 0;
        for (int i = 0; i < 127; i++) x ^= s[i];
        s[127] = x;
    }
}

static void CardEvents(int present)
{
    cardPending = present ? 0x0004 : 0x0100;
}

void bios_field(void)
{
    if (cardPending) {
        uint32_t spec = cardPending;
        cardPending = 0;
        bios_deliver_event(0xF4000001u, spec);
        bios_deliver_event(0xF0000011u, spec);
    }
}

/* struct DIRENTRY {char name[20]; long attr; long size; DIRENTRY *next; long head; char system[4];} */
static uint32_t NextEntry(uint32_t out)
{
    struct dirent *e;
    while (findDir && (e = readdir(findDir))) {
        if (e->d_name[0] == '.') continue;
        size_t n = strlen(findPattern);
        int star = n && findPattern[n - 1] == '*';
        if (star ? strncmp(e->d_name, findPattern, n - 1) != 0 : strcmp(e->d_name, findPattern) != 0) continue;
        char path[300];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", host_card_dir(), e->d_name);
        if (stat(path, &st) != 0) continue;
        for (int i = 0; i < 20; i++) SB(out + (uint32_t)i, (uint8_t)(i < (int)strlen(e->d_name) ? e->d_name[i] : 0));
        SW(out + 20, 0x50);
        SW(out + 24, (uint32_t)st.st_size);
        SW(out + 28, 0);
        SW(out + 32, 0);
        return out;
    }
    if (findDir) { closedir(findDir); findDir = NULL; }
    return 0;
}

static int critical;

int hle_enter_critical(void)
{
    int was = critical;
    critical = 1;
    return !was;
}

void hle_exit_critical(void)
{
    critical = 0;
}

/* ---- events ---- */

#define EVENTS 32
static struct {
    int used, enabled, ready;
    uint32_t cls, spec, mode, func;
} events[EVENTS];

static uint32_t OpenEvent(uint32_t cls, uint32_t spec, uint32_t mode, uint32_t func)
{
    for (int i = 0; i < EVENTS; i++) {
        if (!events[i].used) {
            events[i].used = 1;
            events[i].enabled = 0;
            events[i].ready = 0;
            events[i].cls = cls;
            events[i].spec = spec;
            events[i].mode = mode;
            events[i].func = func;
            if (hle_trace) {
                guest_log("OpenEvent %08x %04x mode %04x func %08x -> %d", cls, spec, mode, func, i);
            }
            return 0xF1000000u | (uint32_t)i;
        }
    }
    return 0xFFFFFFFFu;
}

static int EventIndex(uint32_t handle)
{
    uint32_t i = handle & 0xFFFF;
    return (handle & 0xFFFF0000u) == 0xF1000000u && i < EVENTS && events[i].used ? (int)i : -1;
}

void bios_deliver_event(uint32_t cls, uint32_t spec)
{
    for (int i = 0; i < EVENTS; i++) {
        if (events[i].used && events[i].cls == cls && (events[i].spec & spec)) {
            if (events[i].mode == 0x1000 && events[i].enabled && events[i].func) {   /* EvMdINTR: call the handler */
                call_guest(events[i].func, 0, 0);
            } else if (events[i].enabled) {
                events[i].ready = 1;
            }
            if (hle_trace > 1 && (cls & 0xFFFF0000u) != 0xF0000000u + 0) guest_log("deliver %08x/%04x -> event %d enabled %d mode %04x", cls, spec, i, events[i].enabled, events[i].mode);
        }
    }
}

/* ---- the guest's printf ---- */

static void GuestString(uint32_t a, char *out, int size)
{
    int i = 0;
    for (; i < size - 1; i++) {
        char c = (char)LB(a + (uint32_t)i);
        if (!c) {
            break;
        }
        out[i] = c;
    }
    out[i] = 0;
}

static uint32_t GuestArg(int n)
{
    return n < 4 ? cpu.r[4 + n] : LW(cpu.r[29] + 4u * (uint32_t)n);
}

static void GuestFormat(uint32_t fmt, int first, char *out, int size)
{
    char f[512], spec[32];
    int arg = first, o = 0;
    GuestString(fmt, f, sizeof(f));
    for (char *p = f; *p && o < size - 1; p++) {
        if (*p != '%') {
            out[o++] = *p;
            continue;
        }
        int s = 0;
        spec[s++] = *p++;
        while (*p && strchr("-+ #0123456789.l", *p) && s < 30) {
            if (*p != 'l') {
                spec[s++] = *p;
            }
            p++;
        }
        if (!*p) {
            break;
        }
        spec[s++] = *p;
        spec[s] = 0;
        char tmp[256];
        if (*p == 's') {
            char str[200];
            GuestString(GuestArg(arg++), str, sizeof(str));
            snprintf(tmp, sizeof(tmp), spec, str);
        } else if (*p == '%') {
            strcpy(tmp, "%");
        } else {
            snprintf(tmp, sizeof(tmp), spec, GuestArg(arg++));
        }
        for (char *t = tmp; *t && o < size - 1; t++) {
            out[o++] = *t;
        }
    }
    out[o] = 0;
}

/* ---- the tables ---- */

static uint32_t randomSeed = 1;
static uint32_t heapStart, heapSize;

static void BiosA0(uint32_t fn)
{
    char buf[512];
    switch (fn) {
    case 0x17: { /* strcmp */
        uint32_t a = A0, b = A1;
        int r = 0;
        for (;; a++, b++) {
            int ca = (int)LB(a), cb = (int)LB(b);
            if (ca != cb || !ca) { r = ca - cb; break; }
        }
        RET(r);
        break;
    }
    case 0x18: { /* strncmp */
        uint32_t a = A0, b = A1, n = A2;
        int r = 0;
        for (; n; n--, a++, b++) {
            int ca = (int)LB(a), cb = (int)LB(b);
            if (ca != cb || !ca) { r = ca - cb; break; }
        }
        RET(r);
        break;
    }
    case 0x19: { /* strcpy */
        uint32_t d = A0, s = A1;
        uint8_t c;
        do { c = (uint8_t)LB(s++); SB(d++, c); } while (c);
        RET(A0);
        break;
    }
    case 0x1B: { /* strlen */
        uint32_t n = 0;
        while (LB(A0 + n)) n++;
        RET(n);
        break;
    }
    case 0x28: /* bzero */
        for (uint32_t i = 0; i < A1; i++) SB(A0 + i, 0);
        break;
    case 0x2A: /* memcpy */
        for (uint32_t i = 0; i < A2; i++) SB(A0 + i, (uint8_t)LB(A1 + i));
        RET(A0);
        break;
    case 0x2B: /* memset */
        for (uint32_t i = 0; i < A2; i++) SB(A0 + i, (uint8_t)A1);
        RET(A0);
        break;
    case 0x2C: /* memmove */
        if (A0 < A1) {
            for (uint32_t i = 0; i < A2; i++) SB(A0 + i, (uint8_t)LB(A1 + i));
        } else {
            for (uint32_t i = A2; i-- > 0;) SB(A0 + i, (uint8_t)LB(A1 + i));
        }
        RET(A0);
        break;
    case 0x2E: { /* memchr */
        uint32_t r = 0;
        for (uint32_t i = 0; i < A2; i++) {
            if ((LB(A0 + i) & 0xFF) == (A1 & 0xFF)) { r = A0 + i; break; }
        }
        RET(r);
        break;
    }
    case 0x2F: /* rand */
        randomSeed = randomSeed * 1103515245u + 12345u;
        RET((randomSeed >> 16) & 0x7FFF);
        break;
    case 0x30: /* srand */
        randomSeed = A0;
        break;
    case 0x39: /* InitHeap */
        heapStart = A0;
        heapSize = A1;
        break;
    case 0x3E: /* puts */
        GuestString(A0, buf, sizeof(buf));
        guest_log("[guest] %s", buf);
        break;
    case 0x3F: /* printf */
        GuestFormat(A0, 1, buf, sizeof(buf));
        fprintf(stderr, "[guest] %s", buf);
        break;
    case 0x44: /* FlushCache */
    case 0x49: /* GPU_cw */
    case 0x72: /* _96_remove */
    case 0x9F: /* SetMemSize */
        break;
    case 0x70: /* _bu_init */
        break;
    case 0xAB: { /* _card_info(channel): the first look at card 1 since power-on finds a new card */
        static int seen;
        if ((A0 & 0x10) == 0 && !seen) {
            seen = 1;
            cardPending = 0x2000;   /* EvSpNEW: the first look since power-on */
        } else {
            CardEvents((A0 & 0x10) == 0);
        }
        RET(1);
        break;
    }
    case 0xAC: /* _card_load(channel) */
    case 0xAF: /* _card_clear (card_write_test) */
        CardEvents((A0 & 0x10) == 0);
        RET(1);
        break;
    case 0x3A: /* _exit */
        guest_fatal("guest exit(%d)", (int)A0);
    default:
        guest_log("BIOS A0:%02x not served (a0=%08x a1=%08x) ra=%08x", fn, A0, A1, cpu.r[31]);
        RET(0);
        break;
    }
}

static void BiosB0(uint32_t fn)
{
    int i;
    switch (fn) {
    case 0x07: /* DeliverEvent */
        bios_deliver_event(A0, A1);
        break;
    case 0x08: /* OpenEvent */
        RET(OpenEvent(A0, A1, A2, A3));
        break;
    case 0x09: /* CloseEvent */
        if ((i = EventIndex(A0)) >= 0) events[i].used = 0;
        RET(1);
        break;
    case 0x0A: /* WaitEvent */
        if ((i = EventIndex(A0)) >= 0) {
            for (int n = 0; n < 600 && !events[i].ready; n++) {
                field_advance();
            }
            events[i].ready = 0;
        }
        RET(1);
        break;
    case 0x0B: /* TestEvent */
        if (hle_trace > 1 && (i = EventIndex(A0)) >= 1 && i <= 8 && events[i].ready) guest_log("TestEvent %d ready (ra %08x)", i, cpu.r[31]);
        if ((i = EventIndex(A0)) >= 0 && events[i].ready) {
            events[i].ready = 0;
            RET(1);
        } else {
            RET(0);
            if (cardPending) {
                time_pass_fraction(32);   /* a busy wait for the card: its answer comes with the next field */
            }
        }
        break;
    case 0x0C: /* EnableEvent */
        if ((i = EventIndex(A0)) >= 0) events[i].enabled = 1;
        RET(1);
        break;
    case 0x0D: /* DisableEvent */
        if ((i = EventIndex(A0)) >= 0) events[i].enabled = 0;
        RET(1);
        break;
    case 0x12: /* InitPAD */
    case 0x13: /* StartPAD */
    case 0x14: /* StopPAD */
    case 0x17: /* ReturnFromException */
    case 0x18: /* ResetEntryInt */
    case 0x19: /* HookEntryInt */
    case 0x5B: /* ChangeClearPad */
        RET(1);
        break;
    case 0x4A: /* InitCard */
    case 0x4B: /* StartCard */
    case 0x4C: /* StopCard */
    case 0x50: /* allow_new_card */
        RET(1);
        break;
    case 0x4F: { /* read_card_sector(port, sector, buf): the card folder as a formatted card */
        uint8_t s[128];
        CardRawSector(A1, s);
        for (int i = 0; i < 128; i++) SB(A2 + (uint32_t)i, s[i]);
        CardEvents((A0 & 0x10) == 0);
        RET(1);
        break;
    }
    case 0x4E: /* write_card_sector */
        CardEvents((A0 & 0x10) == 0);
        RET(1);
        break;
    case 0x5C: /* get_card_status */
        RET(1);
        break;
    case 0x32: { /* open(name, mode): bit0 read, bit1 write, 0x200 create (blocks in the high half) */
        char path[300];
        int fd = -1;
        if (CardPath(A0, path, sizeof(path), NULL)) {
            for (int i = 0; i < 8; i++) {
                if (!cardFiles[i]) { fd = i; break; }
            }
            if (fd >= 0) {
                FILE *f = NULL;
                if (A1 & 0x200) {
                    f = fopen(path, "rb");
                    if (f) { fclose(f); f = NULL; fd = -1; }   /* (exists: create fails) */
                    else if ((f = fopen(path, "w+b"))) {
                        uint32_t blocks = (A1 >> 16) ? (A1 >> 16) : 1;
                        static uint8_t zero[8192];
                        for (uint32_t k = 0; k < blocks; k++) fwrite(zero, 1, sizeof(zero), f);
                        fflush(f);
                        fseek(f, 0, SEEK_SET);
                    }
                } else {
                    f = fopen(path, "r+b");
                }
                if (f) cardFiles[fd] = f; else fd = -1;
            }
        }
        if (hle_trace) { char n[64]; GuestStr(A0, n, 64); guest_log("card open(%s, %x) = %d", n, A1, fd); }
        RET((uint32_t)fd);
        break;
    }
    case 0x33: /* lseek(fd, offset, whence) */
        if (A0 < 8 && cardFiles[A0] && fseek(cardFiles[A0], (long)(int32_t)A1, A2 == 1 ? SEEK_CUR : A2 == 2 ? SEEK_END : SEEK_SET) == 0) {
            RET((uint32_t)ftell(cardFiles[A0]));
        } else RET(0xFFFFFFFFu);
        break;
    case 0x34: case 0x35: { /* read(fd, buf, n), write(fd, buf, n) */
        uint8_t *p = G2H(A1);
        size_t n = 0;
        if (A0 < 8 && cardFiles[A0] && p) {
            n = fn == 0x34 ? fread(p, 1, A2, cardFiles[A0]) : fwrite(p, 1, A2, cardFiles[A0]);
            if (fn == 0x35) fflush(cardFiles[A0]);
        }
        CardEvents(1);   /* (async reads and writes, mode 0x8000, are waited for with the card's events) */
        RET(A0 < 8 && cardFiles[A0] ? (uint32_t)n : 0xFFFFFFFFu);
        break;
    }
    case 0x36: /* close */
        if (A0 < 8 && cardFiles[A0]) { fclose(cardFiles[A0]); cardFiles[A0] = NULL; RET(A0); } else RET(0xFFFFFFFFu);
        break;
    case 0x42: { /* firstfile(pattern, direntry) */
        char path[300], name[32];
        if (!CardPath(A0, path, sizeof(path), name)) { RET(0); break; }
        snprintf(findPattern, sizeof(findPattern), "%s", name[0] ? name : "*");
        cardListed = 1;
        if (findDir) closedir(findDir);
        findDir = opendir(host_card_dir());
        RET(NextEntry(A1));
        break;
    }
    case 0x43: /* nextfile(direntry) */
        RET(NextEntry(A0));
        break;
    case 0x45: { /* erase(name) */
        char path[300];
        RET(CardPath(A0, path, sizeof(path), NULL) && remove(path) == 0 ? 1 : 0);
        break;
    }
    default:
        guest_log("BIOS B0:%02x not served (a0=%08x a1=%08x) ra=%08x", fn, A0, A1, cpu.r[31]);
        RET(0);
        break;
    }
}

/* libapi's own firstfile/nextfile (they walk the BIOS's device table): the card folder's files */
void hle_card_firstfile(void) { BiosB0(0x42); }
void hle_card_nextfile(void) { BiosB0(0x43); }

static void BiosC0(uint32_t fn)
{
    switch (fn) {
    case 0x02: /* SysEnqIntRP */
    case 0x03: /* SysDeqIntRP */
    case 0x0A: /* ChangeClearRCnt */
        RET(0);
        break;
    default:
        guest_log("BIOS C0:%02x not served (a0=%08x) ra=%08x", fn, A0, cpu.r[31]);
        RET(0);
        break;
    }
}

void bios_call(uint32_t vector, uint32_t function)
{
    io_interrupts();
    if (hle_trace > 1 || (getenv("R4_BIOSWIN") && field_count >= 3150 && field_count <= 3800 && !(vector == 0xB0 && function == 0x0B))) {
        guest_log("f%llu BIOS %02X:%02x a0=%08x a1=%08x a2=%08x ra=%08x", (unsigned long long)field_count, vector, function, A0, A1, A2, cpu.r[31]);
    }
    if (vector == 0xA0) {
        BiosA0(function);
    } else if (vector == 0xB0) {
        BiosB0(function);
    } else {
        BiosC0(function);
    }
}
