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
void gs_present(HostFrame *f);              /* PCRTC: read out the displayed framebuffer(s); gs_present_finish makes f of them */
int gs_present_start(HostFrame *f);         /* the same, by the GS threads while the EE goes on: 0 = not possible, use gs_present */
void gs_present_wait(void);                 /* until the rows of the picture gs_present_start began are read (any thread) */
const uint32_t *gs_picture_row(int y, int *n);   /* then: its rows as the program displays them (pcrtc.c), NULL past the last */
void gs_present_finish(const HostFrame *f, int fresh);   /* and the output picture, in f->px; fresh: it is a new one */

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
int vu_running(int unit);                   /* 1 while the unit executes micro code (VPU_STAT E bit); VU0 is run up to the EE's cycle first */
void vu_run(int ee_cycles);                 /* the end of a sub-step of ee_cycles: VU0 gets what it has not had, VU1 runs */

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

/* ==== Round R5: IOP, SIF, CDVD, booting a disc (docs/ps2-plan.md) ====
 * Two owners: the IOP side (iop_*.c, ee_sif.c) and the disc side
 * (ps2_disc.c, cdvd.c, the EE boot in ps2_core.c and the EE kernel).
 * The IOP runs at 36.864 MHz, one eighth of the EE clock. */

/* ---- The disc image: ps2_disc.c (disc side)
 * Opens an .iso (2048-byte sectors) or a raw 2352-byte .bin/.cue as a
 * sequence of 2048-byte user-data sectors (LSN 16 holds the ISO 9660 volume descriptor). */
int ps2_disc_open(const char *path);        /* 1 = ok */
void ps2_disc_close(void);
int ps2_disc_is_open(void);
uint32_t ps2_disc_sectors(void);            /* user-data sectors on the disc (both layers) */
int ps2_disc_is_dvd(void);                  /* 1 = DVD, 0 = CD */
uint32_t ps2_disc_layer1_start(void);       /* first LSN of layer 1 on a dual-layer DVD, 0 for a single layer */
int ps2_disc_read(uint32_t lsn, int count, uint8_t *out);   /* count x 2048 bytes; 1 = ok, 0 = out of range */
int ps2_disc_find(const char *path, uint32_t *lsn, uint32_t *size);   /* ISO 9660, "\DIR\FILE.EXT;1", case-insensitive, ";1" optional */
/* rom0: files a program may read from the console ROM that are not modules */
const uint8_t *ps2_rom0_file(const char *name, uint32_t *size);       /* "ROMVER", "EXTINFO", ...; NULL if absent */
/* the console's region as ROMVER's region letter: 'A' North America (the default), 'E' Europe, 'J' Japan */
void ps2_set_region(char r);
char ps2_region(void);

/* ---- The CDVD drive on the IOP bus: cdvd.c (disc side)
 * Registers at IOP physical 0x1F402000-0x1F4020FF, a = offset (0x00-0xFF). */
void cdvd_reset(void);
uint8_t cdvd_io_rd(uint32_t a);
void cdvd_io_wr(uint32_t a, uint8_t v);
int cdvd_dma_read(uint8_t *out, uint32_t bytes);   /* IOP DMA channel 3: bytes delivered now (0 = no data yet, retry) */
void cdvd_run(int iop_cycles);              /* seeks, reads and command completion; raises IOP INTC bit 2 */

/* ---- The IOP: iop_*.c (IOP side) */
void iop_reset(void);                       /* the console's start-up state: ROM modules loaded, SIF up */
void iop_run(int ee_cycles);                /* run the IOP and its devices for this much EE time */
void iop_vblank(int start);                 /* IOP INTC VBLANK (bit 0) and EVBLANK (bit 11) */
void iop_intc_raise(int bit);               /* raise an IOP INTC source (CDVD 2, DMA 3, ...) */
uint8_t *iop_ram(void);                     /* 2 MB IOP RAM (the EE also sees it at 0x1C000000) */

/* ==== Round R6: SPU2 sound (docs/ps2-plan.md) ====
 * The SPU2 on the IOP bus: spu2.c (the sound agent). Registers at IOP
 * physical 0x1F900000-0x1F900FFF, a = offset, 16-bit. IOP DMA channel 4
 * feeds core 0 and channel 7 core 1. Output runs at 48 kHz (768 IOP cycles
 * a sample); host_audio_push takes 44.1 kHz stereo. The SPU2 interrupt is
 * IOP INTC bit 9. */
void spu2_reset(void);
uint16_t spu2_io_rd(uint32_t a);
void spu2_io_wr(uint32_t a, uint16_t v);
int spu2_dma_write(int core, const uint16_t *data, uint32_t halfwords);   /* RAM to SPU2: halfwords taken now (0 = retry) */
int spu2_dma_read(int core, uint16_t *out, uint32_t halfwords);           /* SPU2 to RAM: halfwords delivered now */
void spu2_run(int iop_cycles);              /* voices, mixing, effects, output, interrupts */
