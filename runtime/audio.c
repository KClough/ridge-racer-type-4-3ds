/* R4 native: sound. The SPU (the WipEout XL rewrite's spu.c) is mixed by audio_render, with the CD's XA music as its
   CD input: XA ADPCM sectors the drive reads (hle_cd.c) are decoded here, resampled to 44.1 kHz and kept in a ring.
   The game's thread writes SPU registers and pushes sectors; the host's audio thread renders; host_audio_lock
   (a no-op on the single-threaded Mac host) keeps them apart. */
#include <string.h>

#include "hle.h"
#include "psx/spu.h"

extern Spu *psx_spu;

#define RING 32768   /* stereo frames of resampled XA (0.74 s) */
static int16_t ring[RING][2];
static volatile unsigned ringHead, ringTail;   /* head: written by the game's thread, tail: read by the renderer */
static uint8_t cdMix[4] = {0x80, 0, 0x80, 0};   /* L->L, L->R, R->R, R->L */

/* decoder and resampler state */
static int32_t hist[2][2];
static double phase;
static int16_t prev[2];

void xa_reset(void)
{
    host_audio_lock();
    memset(hist, 0, sizeof(hist));
    phase = 0;
    prev[0] = prev[1] = 0;
    ringHead = ringTail = 0;
    host_audio_unlock();
}

/* seconds of decoded XA waiting to be played */
double xa_buffered(void) { return (double)((ringHead + RING - ringTail) % RING) / 44100.0; }

void xa_set_mix(const uint8_t mix[4])
{
    memcpy(cdMix, mix, 4);
}

static void Put(int16_t l, int16_t r)
{
    unsigned next = (ringHead + 1) % RING;
    if (next == ringTail) {
        return;   /* full: the renderer is behind */
    }
    ring[ringHead][0] = l;
    ring[ringHead][1] = r;
    ringHead = next;
}

/* one XA audio sector (raw 2352 bytes): 18 sound groups of 128 bytes, 4-bit ADPCM */
unsigned xa_pushed;

void xa_push_sector(const uint8_t *raw)
{
    xa_pushed++;
    static const int posTable[4] = {0, 60, 115, 98}, negTable[4] = {0, 0, -52, -55};
    uint8_t coding = raw[19];
    int stereo = coding & 1, rate = (coding & 4) ? 18900 : 37800;
    if ((coding >> 4) & 3) {
        return;   /* 8-bit XA: not used by R4 */
    }
    static int16_t pcm[2][18 * 8 * 28];
    int n[2] = {0, 0};
    const uint8_t *data = raw + 24;
    for (int g = 0; g < 18; g++) {
        const uint8_t *grp = data + 128 * g;
        for (int u = 0; u < 8; u++) {
            int ch = stereo ? (u & 1) : 0;
            uint8_t head = grp[4 + u];
            int range = head & 15, filter = (head >> 4) & 3;
            if (range > 12) range = 9;   /* (reserved values act as 9) */
            for (int j = 0; j < 28; j++) {
                int nib = (grp[16 + j * 4 + u / 2] >> ((u & 1) * 4)) & 15;
                int32_t s = (int32_t)((uint32_t)nib << 28) >> 28;
                s = (s << 12) >> range;
                s += (hist[ch][0] * posTable[filter] + hist[ch][1] * negTable[filter] + 32) >> 6;
                if (s > 32767) s = 32767;
                if (s < -32768) s = -32768;
                hist[ch][1] = hist[ch][0];
                hist[ch][0] = s;
                pcm[ch][n[ch]++] = (int16_t)s;
            }
        }
    }
    int frames = n[0];
    double step = (double)rate / 44100.0;
    host_audio_lock();
    for (int i = 0; i < frames; i++) {
        int16_t l = pcm[0][i], r = stereo ? pcm[1][i] : l;
        while (phase < 1.0) {   /* output samples between prev and this one */
            int16_t ol = (int16_t)(prev[0] + (l - prev[0]) * phase), orr = (int16_t)(prev[1] + (r - prev[1]) * phase);
            int32_t ml = (ol * cdMix[0] + orr * cdMix[3]) >> 7, mr = (orr * cdMix[2] + ol * cdMix[1]) >> 7;
            Put((int16_t)(ml > 32767 ? 32767 : ml < -32768 ? -32768 : ml), (int16_t)(mr > 32767 ? 32767 : mr < -32768 ? -32768 : mr));
            phase += step;
        }
        phase -= 1.0;
        prev[0] = l, prev[1] = r;
    }
    host_audio_unlock();
}

/* The game's SPU register writes go through a queue the audio thread applies before it mixes, so the game never
   waits for a mix in progress. Reads and DMA transfers drain it first (under the lock), so the game sees its own
   writes. */
#define QUEUE 8192
static uint32_t queue[QUEUE];
static volatile unsigned queueHead, queueTail;
unsigned spu_reads, spu_writes;

static void Drain(void)   /* (lock held) */
{
    while (queueTail != queueHead) {
        uint32_t e = queue[queueTail];
        SpuWriteRegister(psx_spu, e >> 16, (uint16_t)e);
        __sync_synchronize();
        queueTail = (queueTail + 1) % QUEUE;
    }
}

void spu_write(uint32_t offset, uint16_t value)
{
    unsigned next = (queueHead + 1) % QUEUE;
    spu_writes++;
    if (next == queueTail) {
        host_audio_lock();
        Drain();
        host_audio_unlock();
    }
    queue[queueHead] = offset << 16 | value;
    __sync_synchronize();
    queueHead = next;
}

uint16_t spu_read(uint32_t offset)
{
    spu_reads++;
    host_audio_lock();
    Drain();
    uint16_t v = SpuReadRegister(psx_spu, offset);
    host_audio_unlock();
    return v;
}

void spu_transfer(const void *data, size_t size)
{
    host_audio_lock();
    Drain();
    SpuTransfer(psx_spu, data, size);
    host_audio_unlock();
}

/* frames of the mix: the SPU with the XA ring as its CD input */
void audio_render(int16_t *out, int frames)
{
    host_audio_lock();
    Drain();
    for (int i = 0; i < frames; i++) {
        int16_t cd[2] = {0, 0};
        if (ringTail != ringHead) {
            cd[0] = ring[ringTail][0];
            cd[1] = ring[ringTail][1];
            ringTail = (ringTail + 1) % RING;
        }
        SpuSample(psx_spu, cd, out + 2 * i);
    }
    host_audio_unlock();
}
