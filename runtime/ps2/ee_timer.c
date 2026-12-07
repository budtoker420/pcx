/* EE timers 0-3 (stub for round R3: registers read back what was written).
 * Owner: the DMAC/timers agent. Source: ps2tek "Timers" (public). */
#include <string.h>
#include "ps2_hw.h"

static uint32_t g_tregs[0x2000 >> 2];   /* 0x0000-0x1FFF */

void timer_reset(void) { memset(g_tregs, 0, sizeof g_tregs); }
uint32_t timer_io_rd(uint32_t a) { return g_tregs[(a & 0x1FFF) >> 2]; }
void timer_io_wr(uint32_t a, uint32_t v) { g_tregs[(a & 0x1FFF) >> 2] = v; }
void timer_run(int ee_cycles) { (void)ee_cycles; }
void timer_vblank(int start) { (void)start; }
