/* R4 native: libcd served from the disc image (the WipEout XL rewrite's disc.c reads CUE/BIN and CHD).

   Reads finish when they are asked for. Streaming reads (ReadN/ReadS with a ready callback) deliver their sectors a
   few per field, as the drive would at double speed. XA audio sectors are skipped for now (no music yet). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "psx/disc.h"

#define CDL_NOINTR 0
#define CDL_DATAREADY 1
#define CDL_COMPLETE 2
#define CDL_DISKERROR 5

/* guest memory for results handed to callbacks: the BIOS's RAM, unused with the BIOS served natively */
#define CD_RESULT_ADDR 0x8000E000u

static Disc *disc;
static int32_t pos;             /* the next sector */
static int32_t target = -1;     /* Setloc's position, -1 none: used by the next read or seek. A stream that still plays
                                   does not move it (the new-car screen's speech moved a car's file by 5 sectors). */
static uint8_t mode, lastCommand, status = 0x02;
static uint32_t readyCallback, syncCallback, readCallback, dataCallback;
static int streaming;           /* ReadN/ReadS with sectors delivered per field */
static int syncPending, readPending;
static uint8_t sector[2352];
static uint8_t mix[4];
static uint8_t filterFile, filterChannel;
static uint8_t lastResult[8];   /* the last command's result bytes (CdSync and CdReady hand them out again) */
static double sectorsOwed;

static void GoToTarget(void)
{
    if (target >= 0) {
        pos = target;
        target = -1;
    }
}

static int Bcd(int v) { return (v / 10) * 16 + v % 10; }
static int FromBcd(int v) { return (v >> 4) * 10 + (v & 15); }

static void ResultStatus(uint32_t result)
{
    if (result) {
        SB(result, status);
    }
}

/* Read-ahead (3DS): while a stream plays, a host thread (cd_prefetch_step) keeps the sectors after the read position
   in this cache, so the game's thread copies from memory instead of waiting for the SD card. */
#define AHEAD 64
static struct { int32_t lba; uint8_t data[2352]; } cache[AHEAD];
static volatile int32_t cacheLba[AHEAD];   /* the sector in each slot, -1 none */
static volatile int32_t streamPos = -1;     /* where the stream reads now (-1 not streaming) */

void cd_prefetch_init(void)
{
    for (int i = 0; i < AHEAD; i++) cacheLba[i] = -1;
}

/* (host thread) fetch one missing sector ahead of the stream; 0 when there is nothing to do */
int cd_prefetch_step(void)
{
    int32_t base = streamPos;
    if (base < 0 || !disc) {
        return 0;
    }
    for (int32_t l = base; l < base + AHEAD; l++) {
        int slot = (int)(l % AHEAD);
        if (cacheLba[slot] == l) {
            continue;
        }
        const uint8_t *raw = DiscRawSector(disc, l);
        if (!raw) {
            return 0;
        }
        cacheLba[slot] = -1;
        __sync_synchronize();
        memcpy(cache[slot].data, raw, 2352);
        __sync_synchronize();
        cacheLba[slot] = l;
        return 1;
    }
    return 0;
}

static int LoadSector(int32_t lba)
{
    uint64_t t0 = host_ticks();
    int slot = (int)(lba % AHEAD);
    if (lba >= 0 && cacheLba[slot] == lba) {
        memcpy(sector, cache[slot].data, 2352);
        __sync_synchronize();
        if (cacheLba[slot] == lba) {   /* (not replaced while copying) */
            prof_ticks[PROF_CD] += host_ticks() - t0;
            return 1;
        }
    }
    const uint8_t *raw = disc ? DiscRawSector(disc, lba) : NULL;
    uint64_t dt = host_ticks() - t0;
    prof_ticks[PROF_CD] += dt;
    if (dt > host_tick_rate() / 20) {   /* (a read over 50 ms: the SD card stalled; see trace.txt "write") */
        extern void N3dsTrace(const char *fmt, ...);
        N3dsTrace("cd: slow read lba %ld %.0f ms (streaming %d, ahead from %ld)", (long)lba, dt * 1000.0 / host_tick_rate(),
                  streaming, (long)streamPos);
    }
    if (!raw) {
        return 0;
    }
    memcpy(sector, raw, 2352);
    return 1;
}

static int IsAudioSector(void)
{
    return (sector[15] == 2) && (sector[18] & 0x04);   /* mode 2, XA audio submode */
}

static void CommandInto(uint8_t com, uint32_t param, uint8_t *r);
static int stStreamingFlag(void);

static void Command(uint8_t com, uint32_t param, uint32_t result)
{
    memset(lastResult, 0, sizeof(lastResult));
    CommandInto(com, param, lastResult);
    if (result) {
        for (int i = 0; i < 8; i++) SB(result + (uint32_t)i, lastResult[i]);
    }
    syncPending = 1;
}

static void CommandInto(uint8_t com, uint32_t param, uint8_t *r)
{
    lastCommand = com;
    switch (com) {
    case 0x02: /* Setloc */
        target = (FromBcd((int)LB(param)) * 60 + FromBcd((int)LB(param + 1))) * 75 + FromBcd((int)LB(param + 2)) - 150;
        break;
    case 0x06: /* ReadN */
    case 0x1B: /* ReadS */
        if (param) {
            CommandInto(0x02, param, r);
            lastCommand = com;
        }
        GoToTarget();
        streaming = 1;
        status = 0x22;
        sectorsOwed = 0;
        xa_reset();
        break;
    case 0x08: /* Stop */
    case 0x09: /* Pause */
        if (streaming && stStreamingFlag()) {
            xa_reset();   /* the movie's sound decoded ahead is not played */
        }
        streaming = 0;
        status = 0x02;
        break;
    case 0x0E: /* Setmode */
        mode = (uint8_t)LB(param);
        break;
    case 0x0D: /* Setfilter */
        filterFile = (uint8_t)LB(param);
        filterChannel = (uint8_t)LB(param + 1);
        break;
    case 0x15: case 0x16: /* SeekL, SeekP: to the parameter's position when there is one */
    case 0x03:            /* Play (CD-DA: none on this disc) */
        if (param && com != 0x03) {
            CommandInto(0x02, param, r);
            lastCommand = com;
        }
        GoToTarget();
        streaming = 0;
        status = 0x02;
        break;
    case 0x0B: case 0x0C: /* Mute, Demute */
    case 0x01: case 0x0A: case 0x1A: /* Nop, Init, GetID */
        break;
    case 0x13: /* GetTN */
        r[1] = 1, r[2] = 1;
        break;
    case 0x14: /* GetTD */
        r[1] = 0, r[2] = 2;
        break;
    case 0x10: /* GetlocL: the last sector's header and subheader */
        memcpy(r, sector + 12, 8);
        return;
    case 0x11: { /* GetlocP: track, index, position in the track, position on the disc */
        int32_t rel = pos, abs = pos + 150;
        r[0] = 1, r[1] = 1;
        r[2] = (uint8_t)Bcd(rel / 75 / 60), r[3] = (uint8_t)Bcd(rel / 75 % 60), r[4] = (uint8_t)Bcd(rel % 75);
        r[5] = (uint8_t)Bcd(abs / 75 / 60), r[6] = (uint8_t)Bcd(abs / 75 % 60), r[7] = (uint8_t)Bcd(abs % 75);
        return;
    }
    default:
        guest_log("CdControl %02x not served", com);
        break;
    }
    r[0] = status;
}

static int stStreamingFlag(void);
static int StreamSectorFwd(void);

/* A movie's sound is taken from the disc ahead of its pictures, to keep MOVIE_AHEAD seconds decoded: a picture that
   comes late (the decoder is close to the 3DS's limit) then leaves no gap in the sound. */
#define MOVIE_AHEAD 0.3
static int32_t audioPos = -1;   /* the next sector whose sound is not decoded yet */

static int AudioWanted(const uint8_t *raw)
{
    return (mode & 0x40) && raw[15] == 2 && (raw[18] & 0x04) &&
           (!(mode & 0x08) || (raw[16] == filterFile && raw[17] == filterChannel));
}

static void MovieSound(void)
{
    if (audioPos < pos || audioPos > pos + AHEAD) {
        audioPos = pos;
    }
    while (audioPos < pos + AHEAD - 4 && xa_buffered() < MOVIE_AHEAD) {
        const uint8_t *raw = cache[audioPos % AHEAD].data;
        if (cacheLba[audioPos % AHEAD] != audioPos) {
#ifdef __3DS__
            break;   /* the read-ahead thread has not come this far */
#else
            raw = DiscRawSector(disc, audioPos);
            if (!raw) break;
#endif
        }
        if (AudioWanted(raw)) {
            xa_push_sector(raw);
        }
        audioPos++;
    }
}
/* Called once per field (hle_etc.c via io_field). */
void cd_field(void)
{
    if (syncPending && syncCallback) {
        syncPending = 0;
        SB(CD_RESULT_ADDR, status);
        call_guest(syncCallback, CDL_COMPLETE, CD_RESULT_ADDR);
    }
    syncPending = 0;
    if (readPending) {
        readPending = 0;
        if (readCallback) {
            SB(CD_RESULT_ADDR, status);
            call_guest(readCallback, CDL_COMPLETE, CD_RESULT_ADDR);
        }
    }
    streamPos = streaming ? pos : -1;
    if (!streaming) {
        return;
    }
    sectorsOwed += ((mode & 0x80) ? 150.0 : 75.0) / 60.0;
    if (stStreamingFlag()) {
        MovieSound();
        if (audioPos - pos > (int)(MOVIE_AHEAD * 150) + 6) {
            sectorsOwed += 1;   /* fields were lost: the pictures catch up with the sound */
        }
    }
    while (sectorsOwed >= 1 && streaming) {
        sectorsOwed -= 1;
        if (!LoadSector(pos)) {
            streaming = 0;
            break;
        }
        if (IsAudioSector()) {
            if (hle_trace > 1) {
                static int n;
                if (n++ % 50 == 0) guest_log("xa sector %d: file %u ch %u, mode %02x, filter %u/%u", pos, sector[16], sector[17], mode, filterFile, filterChannel);
            }
            pos++;
            if (stStreamingFlag() && pos <= audioPos) {
                continue;   /* (a movie: decoded ahead) */
            }
            if (AudioWanted(sector)) {
                xa_push_sector(sector);   /* XA-ADPCM on, the filter's file and channel: to the SPU's CD input */
            }
            continue;
        }
        if (stStreamingFlag()) {
            if (!StreamSectorFwd()) {
                /* the ring is full: read this sector again next time, and catch up with what was not read */
                sectorsOwed += 1;
                if (sectorsOwed > 30) sectorsOwed = 30;
                break;
            }
            pos++;
            continue;
        }
        pos++;
        if (readyCallback) {
            SB(CD_RESULT_ADDR, status);
            call_guest(readyCallback, CDL_DATAREADY, CD_RESULT_ADDR);
        }
    }
}

void hle_CdInit(void)
{
    char error[256];
    cd_prefetch_init();
    if (!disc) {
        disc = DiscOpen(host_disc_path(), error, sizeof(error));
        if (!disc) {
            guest_fatal("cannot open the disc: %s", error);
        }
    }
    RET(1);
}

void hle_CdStatus(void) { RET(status); }
void hle_CdMode(void) { RET(mode); }
void hle_CdLastCom(void) { RET(lastCommand); }
void hle_CdLastPos(void) { RET(0); }
void hle_CdReset(void) { streaming = 0; RET(1); }
void hle_CdFlush(void) { RET(0); }
void hle_CdSetDebug(void) { RET(0); }
void hle_CdComstr(void) { RET(0); }
void hle_CdIntstr(void) { RET(0); }

void hle_CdSync(void)
{
    if (A1) {
        for (int i = 0; i < 8; i++) SB(A1 + (uint32_t)i, lastResult[i]);
    }
    RET(CDL_COMPLETE);
}

void hle_CdReady(void)
{
    ResultStatus(A1);
    RET(CDL_NOINTR);
}

void hle_CdSyncCallback(void) { uint32_t o = syncCallback; syncCallback = A0; RET(o); }
void hle_CdReadyCallback(void) { uint32_t o = readyCallback; readyCallback = A0; RET(o); }
void hle_CdReadCallback(void) { uint32_t o = readCallback; readCallback = A0; RET(o); }
void hle_CdDataCallback(void) { uint32_t o = dataCallback; dataCallback = A0; RET(o); }

void hle_CdControl(void)
{
    if (hle_trace) {
        guest_log("CdControl(%02x, %08x) ra=%08x f%llu", A0 & 0xFF, A1, cpu.r[31], (unsigned long long)field_count);
    }
    Command((uint8_t)A0, A1, A2);
    RET(1);
}

void hle_CdControlF(void)
{
    if (hle_trace) guest_log("CdControlF(%02x, %08x) ra=%08x f%llu", A0 & 0xFF, A1, cpu.r[31], (unsigned long long)field_count);
    Command((uint8_t)A0, A1, 0);
    RET(1);
}
void hle_CdControlB(void)
{
    if (hle_trace) guest_log("CdControlB(%02x, %08x) ra=%08x f%llu", A0 & 0xFF, A1, cpu.r[31], (unsigned long long)field_count);
    Command((uint8_t)A0, A1, A2);
    RET(1);
}

void hle_CdMix(void)
{
    for (int i = 0; i < 4; i++) {
        mix[i] = (uint8_t)LB(A0 + (uint32_t)i);
    }
    xa_set_mix(mix);
    RET(1);
}

/* the last delivered sector's data (2048 bytes, or 2340 with the whole-sector mode) */
void hle_CdGetSector(void)
{
    uint32_t bytes = A1 * 4;
    int whole = (mode & 0x20) != 0;
    const uint8_t *src = sector + (whole ? 12 : 24);
    for (uint32_t i = 0; i < bytes && i < 2340; i++) {
        SB(A0 + i, src[i]);
    }
    RET(1);
}

void hle_CdGetSector2(void) { hle_CdGetSector(); }
void hle_CdDataSync(void) { RET(0); }

/* CdlFILE: CdlLOC pos (minute, second, sector, track), u_long size, char name[16] */
void hle_CdSearchFile(void)
{
    char name[64];
    int i;
    for (i = 0; i < 63; i++) {
        name[i] = (char)LB(A1 + (uint32_t)i);
        if (!name[i]) {
            break;
        }
    }
    name[i] = 0;
    char *semi = strchr(name, ';');
    if (semi) {
        *semi = 0;
    }
    int32_t lba;
    uint32_t size;
    if (!disc || !DiscFindFile(disc, name[0] == '\\' ? name + 1 : name, &lba, &size)) {
        guest_log("CdSearchFile(%s): not found", name);
        RET(0);
        return;
    }
    int32_t l = lba + 150;
    SB(A0 + 0, (uint8_t)Bcd(l / 75 / 60));
    SB(A0 + 1, (uint8_t)Bcd(l / 75 % 60));
    SB(A0 + 2, (uint8_t)Bcd(l % 75));
    SB(A0 + 3, 1);
    SW(A0 + 4, size);
    for (i = 0; i < 16; i++) {
        SB(A0 + 8 + (uint32_t)i, (uint8_t)(i < (int)strlen(name) ? name[i] : 0));
    }
    if (hle_trace) {
        guest_log("CdSearchFile(%s) = lba %d, %u bytes", name, lba, size);
    }
    RET(A0);
}

void hle_CdRead(void)
{
    uint32_t sectors = A0, buf = A1, m = A2;
    int whole = (m & 0x20) != 0;
    uint32_t per = whole ? 2340 : 2048;
    if (hle_trace) guest_log("CdRead(%u sectors, %08x..%08x, mode %02x) lba %d f%llu", sectors, buf, buf + sectors * per, m, target >= 0 ? target : pos, (unsigned long long)field_count);
    GoToTarget();
    streaming = 0;   /* a file's read ends a stream that was playing; the drive pauses after it */
    status = 0x02;
    for (uint32_t s = 0; s < sectors; s++) {
        if (!LoadSector(pos)) {
            guest_log("CdRead: sector %d out of the disc", pos);
            break;
        }
        const uint8_t *src = sector + (whole ? 12 : 24);
        uint8_t *dst = G2H(buf + s * per);
        if (dst) {
            memcpy(dst, src, per);
        }
        pos++;
    }
    mode = (uint8_t)m;
    readPending = 1;
    RET(1);
}

void hle_CdReadSync(void)
{
    ResultStatus(A1);
    RET(0);
}

void hle_CdReadBreak(void) { RET(0); }
void hle_CdReadMode(void) { RET(mode); }
void hle_CdDiskReady(void) { RET(CDL_COMPLETE); }
void hle_CdGetDiskType(void) { RET(2); }

/* ---- streaming (St*): movie frames gathered from their sectors into the game's ring buffer ---- */

#define ST_HEADERS 0x8000E100u   /* the 32-byte sector header of each slot's frame (BIOS RAM, unused) */
static uint32_t ringAddr, ringBytes;
static uint32_t stFunc1, stFunc2, stEndFrame = 0xFFFFFFFFu;
static int stStreaming;
static struct {
    int state;            /* 0 free, 1 filling, 2 ready, 3 handed to the game */
    uint32_t frame, sectorsSeen, sectors;
} slot[2];
static int fillSlot = -1;

static uint32_t SlotData(int s) { return ringAddr + (uint32_t)s * (ringBytes / 2); }

void hle_StSetRing(void)
{
    ringAddr = A0;
    ringBytes = A1 * 2048;
    memset(slot, 0, sizeof(slot));
    fillSlot = -1;
    if (hle_trace) guest_log("StSetRing(%08x, %u sectors)", A0, A1);
}

void hle_StClearRing(void) { memset(slot, 0, sizeof(slot)); fillSlot = -1; }
void hle_StUnSetRing(void) { stStreaming = 0; streaming = 0; ringAddr = 0; }

void hle_StSetStream(void)
{
    stFunc1 = A3;
    stFunc2 = ARG(4);
    stEndFrame = A2 ? A2 : 0xFFFFFFFFu;
    if (hle_trace) guest_log("StSetStream(%x, %u, %u, %08x, %08x)", A0, A1, A2, A3, stFunc2);
}

void hle_StSetMask(void) { }

void hle_StGetBackloc(void)
{
    int32_t l = pos + 150;
    SB(A0 + 0, (uint8_t)Bcd(l / 75 / 60));
    SB(A0 + 1, (uint8_t)Bcd(l / 75 % 60));
    SB(A0 + 2, (uint8_t)Bcd(l % 75));
    RET(0);
}

/* StGetNext(u_long **addr, u_long **header): 0 and the oldest complete frame, or 1 when none is ready */
void hle_StGetNext(void)
{
    int best = -1;
    for (int s = 0; s < 2; s++) {
        if (slot[s].state == 2 && (best < 0 || slot[s].frame < slot[best].frame)) {
            best = s;
        }
    }
    if (best < 0) {
        if (stStreaming && streaming) {
            time_next_field();          /* a frame can only come with the drive's next sectors (each field) */
        } else {
            time_pass_fraction(32);     /* no stream: the poll loop's own time (its timeout restarts the stream) */
        }
        RET(1);
        return;
    }
    slot[best].state = 3;
    if (hle_trace) guest_log("StGetNext -> slot %d frame %u", best, slot[best].frame);
    SW(A0, SlotData(best));
    SW(A1, ST_HEADERS + 32u * (uint32_t)best);
    RET(0);
}

void hle_StFreeRing(void)
{
    if (hle_trace) guest_log("StFreeRing(%08x)", A0);
    for (int s = 0; s < 2; s++) {
        if (SlotData(s) == (A0 | 0x80000000u) || SlotData(s) == A0) {
            slot[s].state = 0;
            RET(0);
            return;
        }
    }
    RET(1);
}

void hle_CdRead2(void)
{
    for (int s = 0; s < 2; s++) {
        if (slot[s].state == 1 || slot[s].state == 2) {
            slot[s].state = 0;   /* a new stream: frames of the old one are dropped */
        }
    }
    fillSlot = -1;
    GoToTarget();
    mode = (uint8_t)A0;
    stStreaming = 1;
    streaming = 1;
    status = 0x22;
    sectorsOwed = 0;
    audioPos = -1;
    xa_reset();
    RET(1);
}

/* (cd_field) one sector of a stream: a movie frame's piece goes to its slot */
static int StreamSector(void)
{
    const uint8_t *h = sector + 24;
    uint16_t id = (uint16_t)(h[0] | h[1] << 8), chunk = (uint16_t)(h[4] | h[5] << 8), count = (uint16_t)(h[6] | h[7] << 8);
    uint32_t frame = (uint32_t)(h[8] | h[9] << 8 | h[10] << 16 | (uint32_t)h[11] << 24);
    if (hle_trace > 1) guest_log("stream sector %d: id %04x frame %u chunk %u/%u submode %02x", pos, id, frame, chunk, count, sector[18]);
    if (id != 0x0160 || count == 0) {
        return 1;
    }
    if (fillSlot < 0 || slot[fillSlot].frame != frame) {
        fillSlot = -1;
        for (int s = 0; s < 2; s++) {
            if (slot[s].state == 0) {
                fillSlot = s;
                break;
            }
        }
        if (fillSlot < 0) {
            return 0;   /* both slots taken: the drive waits */
        }
        slot[fillSlot].state = 1;
        slot[fillSlot].frame = frame;
        slot[fillSlot].sectorsSeen = 0;
        slot[fillSlot].sectors = count;
        for (int i = 0; i < 32; i++) {
            SB(ST_HEADERS + 32u * (uint32_t)fillSlot + (uint32_t)i, h[i]);
        }
    }
    uint8_t *dst = G2H(SlotData(fillSlot) + chunk * 2016u);
    if (dst && (chunk + 1u) * 2016u <= ringBytes / 2) {
        memcpy(dst, h + 32, 2016);
    }
    if (++slot[fillSlot].sectorsSeen >= slot[fillSlot].sectors) {
        slot[fillSlot].state = 2;
        fillSlot = -1;
        if (stFunc1) {
            call_guest(stFunc1, 0, 0);
        }
        if (frame >= stEndFrame && stFunc2) {
            call_guest(stFunc2, 0, 0);
        }
    }
    return 1;
}

static int stStreamingFlag(void) { return stStreaming; }
static int StreamSectorFwd(void) { return StreamSector(); }
