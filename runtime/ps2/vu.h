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
void vu_macro_upper(uint32_t op);             /* a COP2 CO upper operation, executed at once */
void vu_macro_lower(uint32_t op);             /* a COP2 CO lower operation */
uint32_t vu0_cfc(int n);                      /* CFC2 / CTC2 register numbers 0-31 */
void vu0_ctc(int n, uint32_t v);
void vu0_cop2(uint32_t op);                   /* vu0_macro.c: COP2 opcode 18 */
void vu0_lqc2(uint32_t op);
void vu0_sqc2(uint32_t op);
