/* VU0 and VU1: state shared by vu.c (micro mode) and vu0_macro.c (COP2).
 * Private to runtime/ps2/; the contract with the rest of the machine is ps2_hw.h. */
#pragma once
#include <stdint.h>

typedef struct { uint64_t rdy; uint16_t mac; uint8_t kind, clip; } VuPend;   /* a flag update on its way (kind 1: MAC and status, 2: one CLIP result) */

typedef struct Vu {
    uint32_t vf[32][4];            /* lane 0 = x */
    uint32_t acc[4], i, q, p, r;   /* r holds the 23 mantissa bits only */
    uint32_t mac, status, clip;
    uint16_t vi[16];
    uint32_t cmsar, pc;            /* pc: next instruction (8-byte units), what TPC reads */
    int unit, running, e_slots;    /* e_slots: instructions left to run after an E bit */
    int br_pending; uint32_t br_target;
    int dbit, tbit, fb_de, fb_te;  /* debug/trap break flags (VPU_STAT) and their enables (FBRST) */
    uint64_t cyc; int64_t bud;     /* VU cycles run so far, cycles still to spend */
    uint64_t vf_rdy[32][4];        /* cycle at which a result in a VF lane may be read */
    int q_busy, p_busy; uint64_t q_rdy, p_rdy; uint32_t q_new, p_new, q_flg;
    VuPend pq[16]; int pq_head, pq_n;
} Vu;

extern Vu g_vu[2];

/* macro mode (VU0 from the EE) */
void vu0_wait(void);                          /* let a running VU0 program finish (the COP2 interlock) */
void vu0_wait_m(void);                        /* QMTC2.I/CTC2.I: run VU0 until a pair with the M bit or the end */
void vu0_sync(void);                          /* run VU0 up to the EE's current cycle (before the EE looks at it) */
void vu_macro_upper(uint32_t op);             /* a COP2 CO upper operation, executed at once */
void vu_macro_lower(uint32_t op);             /* a COP2 CO lower operation */
const void *vu_macro_fn(uint32_t op);         /* a routine (uint32_t op) doing vu_macro_upper's work for this operation, or NULL */
uint32_t vu0_cfc(int n);                      /* CFC2 / CTC2 register numbers 0-31 */
void vu0_ctc(int n, uint32_t v);
void vu0_cop2(uint32_t op);                   /* vu0_macro.c: COP2 opcode 18 */
void vu0_lqc2(uint32_t op);
void vu0_sqc2(uint32_t op);

/* micro mode internals shared by the interpreter (vu.c) and the recompiler (vu_jit.c) */
typedef struct { int fd, acc, lm, mac_upd, clip_upd, clip; uint32_t v[4], mac; } VuUpRes;   /* an upper result before it is written */
typedef struct { uint32_t hi, lo; uint8_t valid, n, qw, pw, reg[4], lanes[4]; } VuNeed;     /* what a pair waits for (vu.c: need_decode) */
void vu_step(Vu *u);                           /* the interpreter: one instruction pair */
const uint32_t *vu_micro_words(int unit);      /* micro memory for reading (vu_micro_mem marks it as written) */
void vu_need_decode(VuNeed *nd, uint32_t hi, uint32_t lo);
void vu_jx_pump(Vu *u, uint64_t cyc);          /* land the flag, Q and P results due by cycle cyc */
void vu_jx_stop(Vu *u);
int vu_jx_dt(Vu *u, uint32_t hi);              /* the D/T bit check of step(): 1 if the unit stopped */
void vu_jx_up(Vu *u, uint32_t hi);             /* upper instruction, result written at once */
void vu_jx_up_tmp(Vu *u, uint32_t hi);         /* upper instruction, result held until vu_jx_up_commit */
void vu_jx_up_commit(Vu *u);
void vu_jx_lo(Vu *u, uint32_t lo);             /* lower instruction other than a branch */
const void *vu_jx_lo_fn(uint32_t lo);          /* a routine (Vu *, uint32_t lo) for the lower instruction alone, or NULL */
void vu_jx_br(Vu *u, uint32_t lo, uint32_t pc);/* a branch at pc: sets br_pending/br_target when taken */
const void *vu_jx_up_fn(uint32_t hi);          /* a four-lane routine (Vu *, uint32_t hi) for the upper instruction, or NULL */
enum { UK_ADD, UK_SUB, UK_MUL, UK_MADD, UK_MSUB, UK_MAX, UK_MINI, UK_ITOF, UK_FTOI };   /* vu_jx_up_decode's kinds */
enum { US_BC, US_I, US_Q, US_FT };             /* and sources: ft's broadcast lane, I, Q, ft */
int vu_jx_up_decode(uint32_t hi, int *toacc, int *src);
void vu_jx_up_stash(Vu *u, uint32_t hi, uint32_t *out);   /* the upper result to out (the flags go on their way) */
void vu_jx_selftest(void);                     /* compares those routines with the interpreter's (logs the result) */
#define VU_KICK_LOG 64
extern int g_vu_ref;                           /* checker: 1 records XGKICKs, 2 also drops them and the D/T interrupts (reference run) */
extern uint32_t g_vu_kicks[VU_KICK_LOG];
extern int g_vu_nkicks;

/* the recompiler: vu_jit.c */
#define VU_JIT_MAXLEN 64                       /* most pairs in one block */
extern int g_vu_jit;                           /* 1 unless PCX_VU_INTERP=1 */
extern int g_vu_check;                         /* PCX_VU_CHECK=1 */
void vu_jit_reset(void);
void vu_jit_dirty(int unit);                   /* micro memory may have been written */
int vu_jit_run(Vu *u, uint64_t limit, uint32_t maxpairs);   /* run blocks from u->pc (no branch or E bit pending)
                                                  until cyc >= limit, at most maxpairs (>= VU_JIT_MAXLEN) pairs;
                                                  returns the pairs run, 0 if it could not */
