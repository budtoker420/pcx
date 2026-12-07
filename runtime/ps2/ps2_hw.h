/* Contract between the PS2 hardware blocks of round R3 (docs/ps2-plan.md).
 * Each block has one owner file set; the others only call what is declared
 * here. Register offsets are as in ps2tek (public). Never include psx.h. */
#pragma once
#include <stdint.h>
#include "host.h"   /* HostFrame */

/* ---- DMAC and timers: ee_dmac.c, ee_timer.c
 * EE I/O offsets a = physical address & 0xFFFF:
 *   timers 0x0000-0x1FFF, DMA channels 0x8000-0xDFFF, DMAC 0xE000-0xEFFF,
 *   plus D_ENABLER 0xF520 and D_ENABLEW 0xF590. */
void dmac_reset(void);
uint32_t dmac_io_rd(uint32_t a);
void dmac_io_wr(uint32_t a, uint32_t v);
void dmac_run(int ee_cycles);               /* advance transfers by this many EE cycles */
void timer_reset(void);
uint32_t timer_io_rd(uint32_t a);
void timer_io_wr(uint32_t a, uint32_t v);
void timer_run(int ee_cycles);
void timer_vblank(int start);               /* gate/clock sources tied to VBLANK (1 = start, 0 = end) */

/* ---- GIF, GS privileged registers, PCRTC: gif.c, gs_priv.c
 * GIF registers at a = 0x3000-0x37FF; the GIF FIFO at 0x6000 takes 128-bit writes. */
void gif_reset(void);
uint32_t gif_io_rd(uint32_t a);
void gif_io_wr(uint32_t a, uint32_t v);
int gif_path3_ready(void);                  /* PATH3 may take data now (not masked, no other path busy) */
void gif_path3_write(const uint64_t *qw, int n);   /* n quadwords (2 x u64 each, low first): DMA channel 2 or the FIFO */
/* GS privileged registers, physical 0x12000000-0x12001FFF, 64-bit */
void gs_priv_reset(void);
uint64_t gs_priv_rd(uint32_t pa);
void gs_priv_wr(uint32_t pa, uint64_t v);
void gs_priv_event(int reg, uint64_t v);    /* the drawing side saw SIGNAL (0x60), FINISH (0x61) or LABEL (0x62) */
void gs_vblank(int start);                  /* CSR VSINT/field, IMR, INTC raise; called by the core */
void gs_present(HostFrame *f);              /* PCRTC: read out the displayed framebuffer(s) into f */

/* ---- GS drawing and local memory: gs_mem.c, gs_draw.c */
#define GS_MEM_SIZE (4u << 20)
extern uint8_t *g_gs_mem;                   /* 4 MB local memory, in its swizzled layout */
void gs_reset(void);
void gs_write_reg(int reg, uint64_t v);     /* a general register (A+D address 0x00-0x63); vertex kicks draw */
void gs_write_hwreg(uint64_t v);            /* HWREG: one 64-bit word of a host-to-local IMAGE transfer */
int gs_read_hwreg(uint64_t *v);             /* local-to-host transfer (TRXDIR 1): next word, 0 when none */
uint32_t gs_read_pixel(int psm, uint32_t fbp_or_bp, int bw, int x, int y);   /* one pixel as 32-bit ABGR (PCRTC, tests) */
