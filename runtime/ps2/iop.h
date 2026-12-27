/* The I/O processor (IOP, MIPS R3000A at 36.864 MHz): shared declarations for
 * runtime/ps2/iop*.c. Written from public documentation only (ps2tek, the
 * ps2sdk headers for numbers, the IRX file format); see docs/SOURCES.md.
 * Never includes psx.h. */
#pragma once
#include <stdint.h>
#include <string.h>
#include "host.h"
#include "ps2_hw.h"

#define IOP_RAM_SIZE (2u << 20)

typedef struct IopCpu {
    uint32_t r[32], hi, lo, pc, npc;
    uint32_t sr, cause, epc, badv, prid;       /* COP0 12, 13, 14, 8, 15 */
    uint32_t cop0[32];                          /* the rest, stored only */
    uint32_t ld_reg, ld_val;                    /* load in its delay slot */
    int idle;                                   /* nothing to run until an interrupt or a timeout */
    int stop;                                   /* leave the interpreter loop (after a trap changed the flow) */
    uint64_t cycles;                            /* IOP clock ticks since reset (the system clock) */
} IopCpu;
extern IopCpu g_iop;

/* iop_cpu.c */
void iop_cpu_reset(void);
void iop_step(void);                            /* one instruction */
void iop_steps(int n);                          /* n instructions (fewer if it idles), then a pending delay slot */
uint32_t iop_rd(uint32_t va, int size);         /* 1, 2, 4 */
void iop_wr(uint32_t va, int size, uint32_t v);
uint32_t iop_fetch(uint32_t va);
uint8_t *iop_ptr(uint32_t va, uint32_t len);    /* host pointer into RAM (or scratchpad), NULL if not there */
int iop_cstr(uint32_t va, char *out, int max);  /* copy a guest C string */
uint32_t iop_call_guest(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);   /* run guest code to its return (interrupt handlers, callbacks) */
int iop_in_nested(void);
#define IOP_BREAK_HLE 0x10000u                  /* BREAK codes from here on are HLE traps */

/* iop_mem.c: the I/O window, INTC, DMA, timers */
void iop_dev_reset(void);
void iop_dev_run(int iop_cycles);
int iop_irq_line(void);                         /* an unmasked INTC source is pending */
uint32_t iop_io_rd(uint32_t pa, int size);
void iop_io_wr(uint32_t pa, int size, uint32_t v);
void iop_intc_ack(int bit);
uint32_t iop_intc_stat(void);
void iop_timer_setup_hook(void);

/* memcard.c */
void mc_reset(void);
void mc_tick(int iop_cycles);                    /* writes changed card data to disk soon after a change */
void mc_flush(void);
void mc_ecc(const uint8_t *d128, uint8_t *e3);   /* ECC of 128 bytes */
void mc_page_ecc(const uint8_t *page512, uint8_t *e16);
int mc_xfer(int port, const uint8_t *tx, int txn, uint8_t *rx, int rxn);

/* sio2.c: the controller and memory card port */
void sio2_reset(void);
void sio2_run(int iop_cycles);
uint32_t sio2_rd(uint32_t off);                   /* off = address - 0x1F808200 */
void sio2_wr(uint32_t off, int size, uint32_t v);
int sio2_dma_in(const uint8_t *p, int n);          /* IOP DMA 11: bytes into the transmit FIFO */
void sio2_dma_setup(int ch, uint32_t bcr);         /* IOP DMA 11/12 starts: block size and count */
int sio2_dma_out(uint8_t *p, int n);               /* IOP DMA 12: bytes from the receive FIFO (0 until the answer is there) */

/* iop_sif.c: SIF FIFOs, SBUS registers, IOP DMA channels 2, 9, 10 */
void sif_reset(void);
uint32_t sif_reg_rd(int iop_side, uint32_t off);
void sif_reg_wr(int iop_side, uint32_t off, uint32_t v);
int sif_dma_run(int ch, uint32_t *regs);        /* IOP DMA channel 2, 9 or 10 step; regs = madr, bcr, chcr, tadr. returns 1 when finished */

/* HLE (iop_hle.c and friends): the ROM modules, the kernel services, threads */
typedef uint32_t (*HleFn)(void);                /* arguments in g_iop.r[4..7] and on the stack; returns v0 */
#define HLE_NORET 0x7FFFFFF1u                   /* the handler set pc itself (blocked, switched, called) */
void hle_reset(void);                           /* the console's state after start-up */
void hle_run_boot(void);
/* threads, alarms, delays: called by the run loop after devices ran (every 32 IOP cycles). Nothing to do until a
 * reschedule is wanted or the clock reaches the earliest delay or alarm (iop_thread.c keeps both); the test is here so
 * the run loop does not call out for it. */
extern int g_thr_want;
extern uint64_t g_thr_next_due;
void hle_tick_scan(void);
static __forceinline void hle_tick(void) { if (!g_thr_want && g_thr_next_due && g_iop.cycles < g_thr_next_due) return; hle_tick_scan(); }
int hle_trap(uint32_t code);                    /* a BREAK with code >= IOP_BREAK_HLE; 1 = handled */
void hle_irq(void);                             /* an unmasked INTC source is pending and the CPU can take it */
void hle_exception(int code, uint32_t badva);   /* a CPU exception that is not an interrupt */
void hle_vblank(int start);
extern int g_vb_wait;                           /* VBLANK interrupts held back while the IOP has its interrupts off (bit 0 end, bit 1 start) */
void hle_vblank_late(void);                     /* interrupts are back on: run them */
static __forceinline int iop_takes_irq(void) { return (g_iop.sr & 1) || g_iop.idle; }
int hle_runnable(void);                         /* a thread can run */
void iop_hle_boot_from_image(const char *arg);  /* UDNL reboot: the module image path from the disc ("" = ROM modules only) */
void iop_reset_request(const char *arg);        /* the EE asked for an IOP reset (SifIopReset) */
