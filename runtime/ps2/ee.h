/* The Emotion Engine (EE, MIPS R5900): shared declarations for runtime/ps2/.
 * Written from public documentation only (see docs/SOURCES.md). Never
 * includes psx.h. */
#pragma once
#include <stdint.h>
#include "host.h"

typedef union Reg128 {
    uint64_t d[2]; int64_t sd[2];
    uint32_t w[4]; int32_t sw[4];
    uint16_t h[8]; int16_t sh[8];
    uint8_t b[16]; int8_t sb[16];
} Reg128;

/* COP0 register numbers */
enum { C0_INDEX = 0, C0_RANDOM = 1, C0_ENTRYLO0 = 2, C0_ENTRYLO1 = 3, C0_CONTEXT = 4, C0_PAGEMASK = 5,
       C0_WIRED = 6, C0_BADVADDR = 8, C0_COUNT = 9, C0_ENTRYHI = 10, C0_COMPARE = 11, C0_STATUS = 12,
       C0_CAUSE = 13, C0_EPC = 14, C0_PRID = 15, C0_CONFIG = 16, C0_BADPADDR = 23, C0_DEBUG = 24,
       C0_PERF = 25, C0_TAGLO = 28, C0_TAGHI = 29, C0_ERROREPC = 30 };

typedef struct EE {
    Reg128 r[32];
    Reg128 hi, lo;            /* HI/LO are 128 bits: d[0] = HI/LO, d[1] = HI1/LO1 */
    uint64_t sa;
    uint32_t pc, npc;         /* next instruction to fetch / the one after it */
    uint32_t cop0[32];
    uint32_t fpr[32], acc, fcr31;
    int in_delay;             /* the instruction being executed is in a delay slot */
    int branch_next;          /* the instruction just executed was a branch (next one is the slot) */
    int exc;                  /* a memory access raised an exception: abandon the instruction */
    uint64_t cycles;
    int halted;
    int idle;                 /* every thread is waiting: nothing to execute until a handler wakes one */
    uint32_t pccr, pcr[2];    /* performance counters (COP0 register 25: MFPS/MTPS/MFPC/MTPC) */
    int perf_en;              /* bit 0: counter 0 counts cycles, bit 1: counter 1 */
    int fcc_wait, fcc_val;    /* a compare result on its way to FCR31 bit 23 */
} EE;

extern EE g_ee;

/* ee_mem.c */
extern uint8_t *g_ee_ram;     /* 32 MB */
extern uint8_t g_ee_spr[16384];
void ee_mem_init(void);
uint64_t ee_rd(uint32_t va, int size);          /* size 1,2,4,8 (alignment checked by the caller) */
void ee_wr(uint32_t va, int size, uint64_t v);
void ee_rd128(uint32_t va, Reg128 *out);
void ee_wr128(uint32_t va, const Reg128 *v);
uint32_t ee_fetch(uint32_t va);
uint8_t *ee_ptr(uint32_t va, uint32_t len);     /* host pointer into RAM/scratchpad, or NULL */
void ee_intc_raise(uint32_t bits);
uint32_t ee_io_rd(uint32_t pa, int size);
void ee_io_wr(uint32_t pa, int size, uint32_t v);
void ee_tty_putc(int ch);
void ee_tty_open(const char *path);
void ee_tty_flush(void);
int ee_read_is_pure(uint32_t va);               /* 1 if reading va has no side effect and only changes when something else runs: RAM, scratchpad, INTC_STAT/MASK */

/* ee_cpu.c */
void ee_cpu_reset(uint32_t pc);
void ee_run_slice(int n);                       /* execute n instructions */
void ee_exception(int code, uint32_t badva);
void ee_set_pc(uint32_t pc);

/* ee_kernel.c */
void ee_kernel_init(void);
void ee_kernel_osd_reset(void);              /* the OSD configuration of a console of ps2_region() */
int ee_syscall(void);                           /* the SYSCALL instruction: HLE kernel call (1 = handled) */
void ee_kernel_exit(int code);
uint32_t ee_kernel_load_elf(const char *path);  /* 0 on failure, else the entry point */
uint32_t ee_kernel_load_elf_mem(const uint8_t *d, uint32_t size);   /* the same from an image in memory (a program read from a disc) */
void ee_kernel_set_args(const char *arg0);      /* argv[0] of the program (argc 1), handed over by SetupThread */
int ee_kernel_ended(void);
uint32_t ee_call_guest(uint32_t addr, uint32_t a0, uint32_t a1, uint32_t a2);   /* run a guest callback to completion, returns v0 */
void ee_kernel_vblank_start(void);              /* VBLANK start (INTC 2): its handlers, SetVSyncFlag */
void ee_kernel_vblank_end(void);                /* VBLANK end (INTC 3): its handlers */
int ee_kernel_signal_sema(int id);              /* what an interrupt handler's iSignalSema does */
void ee_kernel_run(int cycles);                 /* this much EE time has passed: alarms expire */
int ee_kernel_tick(void);                       /* called between slices */
void ee_kernel_dmac_irq(void);                  /* the DMAC raised its interrupt: run DMAC handlers for D_STAT bits that are set and unmasked */
int ee_kernel_dmac_handled(uint32_t pend);      /* a handler is registered for one of these D_STAT bits */
void ee_kernel_intc_irq(int cause);             /* an INTC source (timers: 9-12) fired: run its INTC handlers */
void ee_kernel_irq_poll(void);                  /* deliver interrupts that waited while COP0 Status masked them */

/* ee_dmac.c */
int dmac_cpcond(void);                          /* COP0 condition for BC0F/BC0T */

/* ee_sif.c: the EE side of the SIF (real transfers through DMA channels 5 and 6) */
void ee_sif_init(void);
uint32_t ee_sif_set_dma(uint32_t list, int count);   /* SifSetDma: returns the transfer id (0 = failed) */
int ee_sif_dma_stat(int id);
void ee_sif_set_dchain(void);
void ee_sif_tick(void);                         /* between slices: start the next queued transfer */
uint32_t ee_sif_get_reg(uint32_t n);
void ee_sif_set_reg(uint32_t n, uint32_t v);
uint32_t ee_sif_reg_rd(int off);
void ee_sif_reg_wr(int off, uint32_t v);
/* FIFO access for the DMAC (iop_sif.c): channels 5, 6, 7 */
int sif_ee_fifo_push(int fifo, const uint32_t *qw4);   /* 1 = taken, 0 = full */
int sif_ee_fifo_pop(int fifo, uint32_t *qw4);          /* 1 = got a quadword, 0 = empty */
