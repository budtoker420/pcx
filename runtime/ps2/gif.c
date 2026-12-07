/* GIF (stub for round R3: registers read back, PATH3 data is dropped).
 * Owner: the GIF/GS-registers/PCRTC agent. Source: ps2tek "GIF" (public). */
#include <string.h>
#include "ps2_hw.h"

static uint32_t g_gregs[0x800 >> 2];    /* 0x3000-0x37FF */

void gif_reset(void) { memset(g_gregs, 0, sizeof g_gregs); }
uint32_t gif_io_rd(uint32_t a) { return g_gregs[(a & 0x7FF) >> 2]; }
void gif_io_wr(uint32_t a, uint32_t v) { g_gregs[(a & 0x7FF) >> 2] = v; }
int gif_path3_ready(void) { return 1; }
void gif_path3_write(const uint64_t *qw, int n) { (void)qw; (void)n; }
