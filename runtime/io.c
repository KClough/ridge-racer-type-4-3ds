/* R4 native: the I/O ports the lifted libraries still touch (GPU, SPU, DMA, timers, interrupt registers).
   Every device answers at once: a DMA transfer is done when it is started, the GPU is always ready. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "psx/spu.h"

void hle_dma_done(int channel);
void cd_field(void);
void mdec_write_command(uint32_t w);
void mdec_write_control(uint32_t w);
uint32_t mdec_status(void);
void mdec_dma_in(uint32_t addr, uint32_t words);
void mdec_dma_out(uint32_t addr, uint32_t words);
void pad_field(void);

Spu *psx_spu;
static uint32_t memctrl[16], ramSize = 0xB88;
static uint32_t istat, imask;
static uint32_t dmaMadr[7], dmaBcr[7], dmaChcr[7], dpcr = 0x07654321u, dicr;
static uint32_t timerMode[3], timerTarget[3], timerCount[3];
static uint32_t unknownLogged[64];
static uint32_t dmaPending;
void io_interrupts(void);
static int unknownCount;

void io_reset(void)
{
    if (!psx_spu) {
        psx_spu = calloc(1, sizeof(Spu));
    }
    SpuReset(psx_spu);
    gpu_reset();
}

void io_field(void)
{
    timerCount[1] = 0;
    cd_field();
    pad_field();
    { void bios_field(void); bios_field(); }
    host_audio_field();
}

static void Unknown(const char *what, uint32_t phys, uint32_t value)
{
    for (int i = 0; i < unknownCount; i++) {
        if (unknownLogged[i] == phys) {
            return;
        }
    }
    if (unknownCount < 64) {
        unknownLogged[unknownCount++] = phys;
    }
    guest_log("io: %s %08x (%08x) ra=%08x", what, phys, value, cpu.r[31]);
}

static void OrderingTableClear(uint32_t addr, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        uint32_t a = addr - 4 * i;
        SW(a, i == count - 1 ? 0x00FFFFFFu : ((a - 4) & 0xFFFFFF));
    }
}

static void Dma(int ch)
{
    if (hle_trace > 1) guest_log("DMA%d madr %08x bcr %08x chcr %08x", ch, dmaMadr[ch], dmaBcr[ch], dmaChcr[ch]);
    uint32_t chcr = dmaChcr[ch], madr = dmaMadr[ch] & 0x1FFFFC, bcr = dmaBcr[ch];
    int toDevice = chcr & 1, mode = (chcr >> 9) & 3;
    uint32_t words = mode == 0 ? (bcr & 0xFFFF ? bcr & 0xFFFF : 0x10000) : (bcr & 0xFFFF) * (bcr >> 16);
    switch (ch) {
    case 2:
        if (mode == 2) {
            gpu_dma_linked(madr);
        } else {
            gpu_dma_block(madr, words, toDevice);
        }
        break;
    case 4:
        if (toDevice) {
            spu_transfer(G2H(madr), words * 4);
        } else {
            Unknown("SPU read DMA", 0x1F8010C8, chcr);
        }
        break;
    case 0:
        mdec_dma_in(madr, words);
        break;
    case 1:
        mdec_dma_out(madr, words);
        break;
    case 6:
        OrderingTableClear(madr, bcr & 0xFFFF ? bcr & 0xFFFF : 0x10000);
        break;
    default:
        Unknown("DMA channel", 0x1F801088 + 16u * (uint32_t)ch, chcr);
        break;
    }
    dmaChcr[ch] &= ~0x11000000u;
    if (dicr & (1u << (16 + ch))) {
        dicr |= 1u << (24 + ch);
    }
    dmaPending |= 1u << ch;   /* the completion interrupt comes later, as on the console (io_interrupts) */
}

/* Deliver what the console would have interrupted with by now. Called where the guest waits or asks the kernel. */
void io_interrupts(void)
{
    extern int hle_callback_depth;
    if (hle_callback_depth) {
        return;   /* inside a callback: the next interrupt is taken when it returns (this loop, one level up) */
    }
    while (dmaPending) {
        int ch = __builtin_ctz(dmaPending);
        dmaPending &= dmaPending - 1;
        hle_dma_done(ch);
    }
}

uint32_t io_read(uint32_t p, int size)
{
    if (p >= 0x1F801C00u && p < 0x1F801E80u) {
        uint32_t v = spu_read(p - 0x1F801C00u);
        if (size == 4) {
            v |= (uint32_t)spu_read(p - 0x1F801C00u + 2) << 16;
        }
        return v;
    }
    if (p >= 0x1F801080u && p < 0x1F8010F0u) {
        int ch = (int)((p - 0x1F801080u) >> 4);
        io_interrupts();
        switch (p & 0xF) {
        case 0: return dmaMadr[ch];
        case 4: return dmaBcr[ch];
        case 8: return dmaChcr[ch];
        }
        return 0;
    }
    if (p >= 0x1F801100u && p < 0x1F801130u) {
        int t = (int)((p - 0x1F801100u) >> 4);
        switch (p & 0xF) {
        case 0: timerCount[t] += t == 1 ? 1 : 64; return timerCount[t] & 0xFFFF;
        case 4: return timerMode[t] | 0x1800;
        case 8: return timerTarget[t];
        }
        return 0;
    }
    switch (p) {
    case 0x1F801070: return istat;
    case 0x1F801074: return imask;
    case 0x1F8010F0: return dpcr;
    case 0x1F8010F4: return dicr;
    case 0x1F801060: return ramSize;
    case 0x1F801810: return gpu_read();
    case 0x1F801820: return 0;
    case 0x1F801824: return mdec_status();
    case 0x1F801814: return gpu_status();
    case 0x1F801044: return 0x5;   /* SIO: ready to send, transfer done */
    }
    if (p >= 0x1F801000u && p < 0x1F801040u) {
        return memctrl[(p - 0x1F801000u) >> 2];
    }
    if (p >= 0x1FC00000u && p < 0x1FC80000u) {
        return 0;   /* the BIOS ROM (not loaded) */
    }
    Unknown("read", p, 0);
    return 0;
}

void io_write(uint32_t p, uint32_t v, int size)
{
    if (p >= 0x1F801C00u && p < 0x1F801E80u) {
        if (hle_trace > 1 && (p == 0x1F801DB0u || p == 0x1F801DB2u)) guest_log("spu cd volume %08x <- %04x ra %08x field %llu", p, v, cpu.r[31], (unsigned long long)field_count);
        spu_write(p - 0x1F801C00u, (uint16_t)v);
        if (size == 4) {
            spu_write(p - 0x1F801C00u + 2, (uint16_t)(v >> 16));
        }
        return;
    }
    if (p >= 0x1F801080u && p < 0x1F8010F0u) {
        int ch = (int)((p - 0x1F801080u) >> 4);
        switch (p & 0xF) {
        case 0: dmaMadr[ch] = v; break;
        case 4: dmaBcr[ch] = v; break;
        case 8:
            if ((v & 0x01000000u) && dmaPending) {
                io_interrupts();   /* earlier transfers' interrupts came long before this one starts */
            }
            dmaChcr[ch] = v;
            if (v & 0x01000000u) {
                Dma(ch);
            }
            break;
        }
        return;
    }
    if (p >= 0x1F801100u && p < 0x1F801130u) {
        int t = (int)((p - 0x1F801100u) >> 4);
        switch (p & 0xF) {
        case 0: timerCount[t] = v & 0xFFFF; break;
        case 4: timerMode[t] = v; timerCount[t] = 0; break;
        case 8: timerTarget[t] = v & 0xFFFF; break;
        }
        return;
    }
    switch (p) {
    case 0x1F801070: istat &= v; return;
    case 0x1F801074: imask = v; return;
    case 0x1F8010F0: dpcr = v; return;
    case 0x1F8010F4: dicr = (dicr & 0x7F000000u & ~v) | (v & 0x00FFFFFFu); return;
    case 0x1F801060: ramSize = v; return;
    case 0x1F801810: gpu_gp0(v); return;
    case 0x1F801820: mdec_write_command(v); return;
    case 0x1F801824: mdec_write_control(v); return;
    case 0x1F801814: gpu_gp1(v); return;
    }
    if (p >= 0x1F801000u && p < 0x1F801040u) {
        memctrl[(p - 0x1F801000u) >> 2] = v;
        return;
    }
    if (p >= 0x1F801040u && p < 0x1F801060u) {
        return;   /* SIO (pads and cards are served at the library level) */
    }
    if (p == 0xFFFE0130u || p == 0x1FFE0130u) {
        return;   /* cache control */
    }
    Unknown("write", p, v);
}
