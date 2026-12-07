/* The CDVD drive as the IOP sees it (round R5 stub: no disc, registers read 0).
 * Contract in ps2_hw.h. Written from public documentation only. */
#include "ee.h"
#include "ps2_hw.h"

void cdvd_reset(void) {}
uint8_t cdvd_io_rd(uint32_t a) { (void)a; return 0; }
void cdvd_io_wr(uint32_t a, uint8_t v) { (void)a; (void)v; }
int cdvd_dma_read(uint8_t *out, uint32_t bytes) { (void)out; (void)bytes; return 0; }
void cdvd_run(int iop_cycles) { (void)iop_cycles; }
