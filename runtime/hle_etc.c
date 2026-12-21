/* R4 native: libetc (VSync and the interrupt callbacks) and the passing of time.

   Nothing interrupts the lifted code. A field (a vertical blank) passes when the game waits for one (VSync), and
   that is where everything the console's interrupts did happens: the vertical-blank callbacks, the libraries'
   interrupt handlers, root-counter events, the pads, the sound, the picture. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"

uint64_t field_count;
int hle_trace;

#define LINES_PER_FIELD 263

static uint32_t vsyncCallbacks[8];
static uint32_t interruptCallbacks[11];
static uint32_t dmaCallbacks[8];
static uint32_t videoMode;
static uint32_t linesSinceVsync;     /* scanlines since the last VSync(0) */
static uint32_t lineInField;
static uint64_t fieldAtVsync;
static int inField;

int hle_callback_depth;   /* > 0 while a callback (an interrupt's work) runs: no other interrupt comes in */

void call_guest(uint32_t addr, uint32_t a0, uint32_t a1)
{
    hle_callback_depth++;
    Cpu saved = cpu;
    cpu.r[4] = a0;
    cpu.r[5] = a1;
    cpu.r[29] = (saved.r[29] - 0x800u) & ~7u;   /* below the interrupted code's frame */
    cpu.r[31] = 0;
    cpu.link = 0;
    dispatch(addr);
    cpu = saved;
    hle_callback_depth--;
}

void field_advance(void)
{
    if (inField) {
        return;   /* a callback waiting for a field: the field it is in counts */
    }
    inField = 1;
    io_interrupts();
    field_count++;
    lineInField = 0;
    io_field();
    for (int i = 0; i < 8; i++) {
        if (vsyncCallbacks[i]) {
            call_guest(vsyncCallbacks[i], 0, 0);
        }
    }
    if (interruptCallbacks[0]) {
        call_guest(interruptCallbacks[0], 0, 0);
    }
    bios_deliver_event(0xF2000003u, 0x0002);   /* RCnt3: the vertical blank */
    gpu_field();
    inField = 0;
}

/* A fraction of a scanline (a poll of a library function in a busy loop costs about a thirty-second of one). */
void time_pass_fraction(uint32_t per_line)
{
    static uint32_t polls;
    if (++polls >= per_line) {
        polls = 0;
        time_pass_lines(1);
    }
}

/* Advance the scanline clock (busy-waits on VSync(1) make time pass). */
void time_pass_lines(uint32_t lines)
{
    linesSinceVsync += lines;
    lineInField += lines;
    while (lineInField >= LINES_PER_FIELD) {
        uint32_t rest = lineInField - LINES_PER_FIELD;
        field_advance();
        lineInField = rest;
    }
}

/* jump to the next field (a busy-wait that can only end when a field's events come) */
void time_next_field(void)
{
    time_pass_lines(LINES_PER_FIELD - lineInField);
}

void hle_VSync(void)
{
    io_interrupts();
    int32_t mode = (int32_t)A0;
    if (mode < 0) {
        RET((uint32_t)field_count);
        return;
    }
    if (mode == 1) {
        RET(linesSinceVsync);
        time_pass_lines(8);
        return;
    }
    uint32_t elapsed = linesSinceVsync;
    if (mode == 0) {
        gpu_new_picture();
        GteDepthNextFrame();   /* (stereo) a picture: its projections are looked up as it is drawn, after this */
        time_pass_lines(LINES_PER_FIELD - lineInField);
    } else {
        while (field_count < fieldAtVsync + (uint64_t)mode) {
            time_pass_lines(LINES_PER_FIELD - lineInField);
        }
    }
    fieldAtVsync = field_count;
    linesSinceVsync = 0;
    RET(elapsed);
}

void hle_ResetCallback(void)
{
    if (hle_trace) guest_log("ResetCallback ra=%08x", cpu.r[31]);
    static int done;
    if (!done) {   /* (libetc initialises once; later calls, from ResetGraph for one, change nothing) */
        done = 1;
        memset(vsyncCallbacks, 0, sizeof(vsyncCallbacks));
        memset(interruptCallbacks, 0, sizeof(interruptCallbacks));
        memset(dmaCallbacks, 0, sizeof(dmaCallbacks));
    }
    RET(0);
}

void hle_InterruptCallback(void)
{
    uint32_t irq = A0;
    uint32_t old = irq < 11 ? interruptCallbacks[irq] : 0;
    if (irq < 11) {
        interruptCallbacks[irq] = A1;
    }
    if (hle_trace) {
        guest_log("InterruptCallback(%u, %08x)", irq, A1);
    }
    RET(old);
}

void hle_DMACallback(void)
{
    uint32_t ch = A0;
    uint32_t old = ch < 8 ? dmaCallbacks[ch] : 0;
    if (ch < 8) {
        dmaCallbacks[ch] = A1;
    }
    if (hle_trace) {
        guest_log("DMACallback(%u, %08x) ra=%08x", ch, A1, cpu.r[31]);
    }
    RET(old);
}

/* (io.c) a DMA channel finished: its callback runs as the interrupt's would have */
void hle_dma_done(int channel)
{
    if (hle_trace > 1) guest_log("dma%d done -> %08x (spu cb %08x, a00 %08x, 9c4 %08x)", channel, channel < 8 ? dmaCallbacks[channel] : 0, LW(0x800a49c8), LW(0x800a4a00), LW(0x800a49c4));
    if (channel >= 0 && channel < 8 && dmaCallbacks[channel]) {
        call_guest(dmaCallbacks[channel], 0, 0);
    }
}

void hle_VSyncCallback(void)
{
    uint32_t old = vsyncCallbacks[0];
    vsyncCallbacks[0] = A0;
    if (hle_trace) {
        guest_log("VSyncCallback(%08x)", A0);
    }
    RET(old);
}

void hle_VSyncCallbacks(void)
{
    uint32_t i = A0 & 7, old = vsyncCallbacks[i];
    vsyncCallbacks[i] = A1;
    if (hle_trace) {
        guest_log("VSyncCallbacks(%u, %08x)", i, A1);
    }
    RET(old);
}

void hle_StopCallback(void) { RET(0); }
void hle_RestartCallback(void) { RET(0); }
void hle_CheckCallback(void) { RET(inField); }
void hle_GetIntrMask(void) { RET(0xFFFF); }
void hle_SetIntrMask(void) { RET(0xFFFF); }

void hle_SetVideoMode(void)
{
    uint32_t old = videoMode;
    videoMode = A0;
    RET(old);
}

void hle_dump_state(void)
{
    fprintf(stderr, "  field %llu, module %d\n", (unsigned long long)field_count, loaded_module());
}
