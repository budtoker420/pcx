/* Coprocessor and multiply/divide timing: pcx.ini [timing] cop (coptime.c).
 *
 * The interpreter (cpu.c) calls these only when g_timing_cop is set. Each
 * operation runs at once, so results are what they were without the
 * setting; only the CPU's cycle count changes. Times count from the end of
 * the instruction that starts the operation: after an N-cycle operation, N
 * other instructions of one cycle each can run before a read stops the CPU
 * (the MULTU/MFLO example in psx-spx). In exec_body the instruction's own
 * cycle is already counted when these run, so c->cyc is the cycle at which
 * the instruction ends. */
#pragma once
#include "recomp.h"

extern int g_timing_cop;
extern uint64_t g_md_end;        /* cycle at which a MFHI/MFLO can end without waiting */
extern uint64_t g_gte_end;       /* same for a GTE register read or a new GTE command */
extern const uint8_t g_gte_cycles[64];

/* MULT/MULTU: 6, 9 or 13 cycles by the size of rs (psx-spx). For MULT the
 * size of a negative rs is that of its ones' complement (FFFFF800h is fast). */
static FORCEINLINE void ct_mult(CPU *c, uint32_t rs, int sign) {
    uint32_t x = sign ? rs ^ (uint32_t)((int32_t)rs >> 31) : rs;
    g_md_end = c->cyc + 1 + (x < 0x800 ? 6 : x < 0x100000 ? 9 : 13);
}
/* DIV/DIVU: 36 cycles, whatever the operands (psx-spx). */
static FORCEINLINE void ct_div(CPU *c) { g_md_end = c->cyc + 1 + 36; }
/* MFHI/MFLO wait for a multiply or divide in progress. */
static FORCEINLINE void ct_md_read(CPU *c) { if (c->cyc < g_md_end) c->cyc = g_md_end; }

/* MFC2, CFC2, SWC2 wait for a GTE command in progress. */
static FORCEINLINE void ct_gte_read(CPU *c) { if (c->cyc < g_gte_end) c->cyc = g_gte_end; }
/* A GTE command waits for the one in progress, then keeps the GTE busy for
 * its own time (psx-spx command list, by the real command number). */
static FORCEINLINE void ct_gte_cmd(CPU *c, uint32_t op) {
    ct_gte_read(c);
    g_gte_end = c->cyc + 1 + g_gte_cycles[op & 63];
}
