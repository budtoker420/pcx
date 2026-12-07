/* EE DMAC (stub for round R3: registers read back what was written; no
 * transfers yet). Owner: the DMAC agent. Source: ps2tek "DMAC" (public). */
#include <string.h>
#include "ps2_hw.h"

static uint32_t g_dregs[0x8000 >> 2];   /* 0x8000-0xFFFF */

void dmac_reset(void) { memset(g_dregs, 0, sizeof g_dregs); }
uint32_t dmac_io_rd(uint32_t a) { return g_dregs[((a - 0x8000) & 0x7FFF) >> 2]; }
void dmac_io_wr(uint32_t a, uint32_t v) { g_dregs[((a - 0x8000) & 0x7FFF) >> 2] = v; }
void dmac_run(int ee_cycles) { (void)ee_cycles; }
