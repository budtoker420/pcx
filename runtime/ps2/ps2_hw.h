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

/* ==== Round R4: vector units, VIF, GIF PATH1/PATH2 (docs/ps2-plan.md) ====
 * Interrupt causes (INTC bits): VIF0 4, VIF1 5, VU0 6, VU1 7. Each block
 * raises its own with ee_intc_raise and runs handlers with
 * ee_kernel_intc_irq. */

/* ---- VU0 and VU1: vu.c (micro mode), vu0_macro.c (COP2 in the EE)
 * VU0: 4 KB micro memory, 4 KB data memory; VU1: 16 KB of each.
 * EE window 0x11000000: VU0 micro 0x0000, VU0 data 0x4000, VU1 micro 0x8000,
 * VU1 data 0xC000 (offsets from 0x11000000). */
#define VU0_MEM_SIZE 0x1000u
#define VU1_MEM_SIZE 0x4000u
void vu_reset(void);
uint8_t *vu_micro_mem(int unit);
uint8_t *vu_data_mem(int unit);
uint8_t *vu_ee_ptr(uint32_t off, uint32_t len);   /* EE access at 0x11000000 + off, or NULL */
void vu_start(int unit, int addr);          /* start micro code at addr (bytes); addr < 0 continues at TPC (MSCNT) */
int vu_running(int unit);                   /* 1 while the unit executes micro code (VPU_STAT E bit) */
void vu_run(int ee_cycles);                 /* advance running micro programs */

/* ---- VIF0 and VIF1: vif.c
 * Registers at a = 0x3800-0x3BFF (VIF0) and 0x3C00-0x3FFF (VIF1); the FIFOs
 * at 0x4000 (VIF0) and 0x5000 (VIF1) take 128-bit accesses. */
void vif_reset(void);
uint32_t vif_io_rd(uint32_t a);
void vif_io_wr(uint32_t a, uint32_t v);
void vif_fifo_write(int unit, const uint64_t *qw);         /* one quadword written to the FIFO */
void vif_fifo_read(int unit, uint64_t *qw);                /* one quadword read from the FIFO (VIF1 local-to-host) */
int vif_dma_write(int unit, const uint64_t *qw, int n);    /* DMA channel 0/1 to the VIF: takes up to n quadwords, returns how many (0 = stalled) */
int vif_dma_tag(int unit, uint64_t hi);                    /* TTE: the DMAtag's upper 64 bits (two VIFcodes); 0 = stalled, retry */
int vif_dma_read(uint64_t *qw, int n);                     /* DMA channel 1 from VIF1 (CHCR.DIR 0): returns quadwords produced */
void vif_run(int ee_cycles);                               /* continue stalled VIFcode streams (waiting for a VU, the GIF) */
uint32_t vif_itop(int unit);                               /* ITOP, read by the VU's XITOP */
uint32_t vif_top(void);                                    /* VIF1 TOP, read by VU1's XTOP */

/* ---- GIF PATH1 and PATH2: gif.c (owner: the VIF agent) */
void gif_path1_kick(uint32_t addr);         /* VU1 XGKICK: GIF packets from VU1 data memory at addr (bytes, wraps at 16 KB) up to an EOP */
int gif_path2_ready(void);                  /* PATH2 (VIF1 DIRECT/DIRECTHL) may take data now */
void gif_path2_write(const uint64_t *qw, int n);
