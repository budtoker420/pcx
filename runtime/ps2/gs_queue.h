/* The producer side of the GS register queue (gs_thread.c), inline for code that writes many registers in a row (the
 * GIF decoder). gs_put does what gs_write_reg does when the write only needs an entry; whenever gs_write_reg would do
 * more (the queue not started or turned off, no room, the publish due every 64 entries) it calls gs_write_reg, so the
 * queue sees the same entries and the same publishes either way. Never for registers 0x60-0x62 (SIGNAL, FINISH,
 * LABEL): gs_write_reg handles those at once, in order. Never include psx.h. */
#pragma once
#include <stdint.h>
#include "ps2_hw.h"

#define GS_QSIZE (1u << 18)                       /* entries (16 bytes each) */
typedef struct { uint64_t v; uint32_t reg, pad; } GsQEnt;
typedef struct { __declspec(align(64)) uint64_t pend, tail_seen; } GsQProd;   /* a cache line of its own */
extern GsQEnt g_gsq[GS_QSIZE];
extern GsQProd g_gsq_prod;                        /* the producer's write position and its last look at the worker's */
extern int g_gsq_on;                              /* the queue runs (a worker thread applies it) */

static __forceinline void gs_put(int reg, uint64_t v) {
    uint64_t p = g_gsq_prod.pend;
    if (g_gsq_on && ((p + 1) & 63) && p - g_gsq_prod.tail_seen < GS_QSIZE) {
        GsQEnt *e = &g_gsq[p & (GS_QSIZE - 1)];
        e->v = v; e->reg = (uint32_t)reg;
        g_gsq_prod.pend = p + 1;
    } else gs_write_reg(reg, v);
}
