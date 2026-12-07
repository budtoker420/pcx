/* GS privileged registers and the PCRTC (stub for round R3: registers read
 * back, the picture is black). Owner: the GIF/GS-registers/PCRTC agent.
 * Source: ps2tek "GS" (public). */
#include <stdio.h>
#include <string.h>
#include "ps2_hw.h"

static uint64_t g_priv[0x2000 >> 3];    /* 0x12000000-0x12001FFF */

void gs_priv_reset(void) { memset(g_priv, 0, sizeof g_priv); }
uint64_t gs_priv_rd(uint32_t pa) { return g_priv[(pa & 0x1FFF) >> 3]; }
void gs_priv_wr(uint32_t pa, uint64_t v) { g_priv[(pa & 0x1FFF) >> 3] = v; }
void gs_priv_event(int reg, uint64_t v) { (void)reg; (void)v; }
void gs_vblank(int start) { (void)start; }

void gs_present(HostFrame *f) {
    f->w = 640; f->h = 448; f->aspect = 4.0 / 3.0;
    memset(f->px, 0, (size_t)f->w * f->h * 4);
    snprintf(f->info, sizeof f->info, "no GS output yet");
}
