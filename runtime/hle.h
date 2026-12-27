/* R4 native: the PsyQ/BIOS replacements' shared interface. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "cpu.h"

/* Arguments and result of a guest call served natively. */
#define A0 (cpu.r[4])
#define A1 (cpu.r[5])
#define A2 (cpu.r[6])
#define A3 (cpu.r[7])
#define ARG(n) LW(cpu.r[29] + 4u * (n))   /* stack argument n (n >= 4) */
#define RET(v) (cpu.r[2] = (uint32_t)(v))

GuestFnPtr hle_lookup(uint32_t addr);          /* gen/hle_table.c */
GuestFnPtr lookup(uint32_t addr);              /* runtime.c */
int loaded_module(void);
void hle_dump_state(void);

/* bios.c */
void bios_call(uint32_t vector, uint32_t function);
int hle_enter_critical(void);
void hle_exit_critical(void);
void bios_deliver_event(uint32_t cls, uint32_t spec);

/* hle_etc.c: time and the guest's callbacks */
void call_guest(uint32_t addr, uint32_t a0, uint32_t a1);
void field_advance(void);
void time_pass_lines(uint32_t lines);
void time_pass_fraction(uint32_t per_line);
void time_next_field(void);                       /* idle until the next field's events */      /* one poll: 1/per_line of a scanline */           /* a polling loop's worth of time: fields pass as lines add up */                      /* one vertical blank: callbacks, pads, sound, picture */
extern uint64_t field_count;
extern int hle_trace;

/* io.c */
void io_reset(void);
void io_field(void);
void io_interrupts(void);                       /* pending DMA completions -> their callbacks */                            /* per-field device work (timers, SPU samples) */

/* gpu.c */
void gpu_reset(void);
void gpu_new_picture(void);
void gpu_gp0(uint32_t word);
void gpu_gp1(uint32_t word);
uint32_t gpu_read(void);
uint32_t gpu_status(void);
void gpu_dma_linked(uint32_t addr);
void gpu_dma_block(uint32_t addr, uint32_t words, int to_gpu);
void gpu_field(void);                           /* present what the display shows */
void gpu_dump_vram(const char *path);
void gpu_dump_display(const char *path);

/* profile (per-field breakdown, logged by the host) */
enum { PROF_OT, PROF_GTE, PROF_WAIT, PROF_CD, PROF_N };
extern uint64_t prof_ticks[PROF_N];
extern uint64_t prof_gte_ops;
uint64_t host_ticks(void);
double host_tick_rate(void);

/* hle_cd.c: read-ahead for a host thread */
int cd_prefetch_step(void);

/* audio.c */
void xa_reset(void);
double xa_buffered(void);
void xa_set_mix(const uint8_t mix[4]);
void xa_push_sector(const uint8_t *raw);
void audio_render(int16_t *out, int frames);
void spu_write(uint32_t offset, uint16_t value);   /* (io.c) the game's SPU register accesses */
uint16_t spu_read(uint32_t offset);
void spu_transfer(const void *data, size_t size);

/* host (main_mac.c / main_3ds.c) */
void host_audio_lock(void);
void host_audio_unlock(void);
void host_audio_field(void);                    /* (Mac) a field's samples to the WAV capture */
void host_present(const uint16_t *vram, int stride, int x, int y, int w, int h, int depth24);
uint16_t host_pad_buttons(int port);            /* PlayStation button bits, 1 = pressed */
int host_pad_analog(int port, uint8_t out[4]);  /* RX, RY, LX, LY (0..255, 128 the centre); returns 0 without a stick, 2 with
                                                   left or right held on the D-pad, else 1 */
const char *host_disc_path(void);
