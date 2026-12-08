/* The SPU2 (round R6 stub: registers read back, each core's STATX reads
 * ready, DMA data is taken and dropped, no sound). Contract in ps2_hw.h.
 * Written from public documentation only. */
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"

static uint16_t g_reg[0x800];

void spu2_reset(void) { memset(g_reg, 0, sizeof g_reg); }
uint16_t spu2_io_rd(uint32_t a) {
    a &= 0xFFE;
    if ((a & 0x3FE) == 0x344 && a < 0x800) return 0x80;   /* each core's STATX: ready for data, never busy, so the driver's polling ends */
    return g_reg[a >> 1];
}
void spu2_io_wr(uint32_t a, uint16_t v) { g_reg[(a & 0xFFE) >> 1] = v; }
int spu2_dma_write(int core, const uint16_t *data, uint32_t halfwords) { (void)core; (void)data; return (int)halfwords; }
int spu2_dma_read(int core, uint16_t *out, uint32_t halfwords) { (void)core; memset(out, 0, halfwords * 2); return (int)halfwords; }
void spu2_run(int iop_cycles) { (void)iop_cycles; }
