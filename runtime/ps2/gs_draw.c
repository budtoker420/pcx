/* GS drawing and local memory (stub for round R3: 4 MB of local memory,
 * register writes are ignored). Owner: the GS drawing agent; it may split
 * this into gs_mem.c and gs_draw.c. Source: ps2tek "GS" (public). */
#include <stdlib.h>
#include <string.h>
#include "ps2_hw.h"

uint8_t *g_gs_mem;

void gs_reset(void) {
    if (!g_gs_mem) g_gs_mem = calloc(1, GS_MEM_SIZE);
    memset(g_gs_mem, 0, GS_MEM_SIZE);
}
void gs_write_reg(int reg, uint64_t v) { (void)reg; (void)v; }
void gs_write_hwreg(uint64_t v) { (void)v; }
int gs_read_hwreg(uint64_t *v) { (void)v; return 0; }
uint32_t gs_read_pixel(int psm, uint32_t bp, int bw, int x, int y) { (void)psm; (void)bp; (void)bw; (void)x; (void)y; return 0; }
