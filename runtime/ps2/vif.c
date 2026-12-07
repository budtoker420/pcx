/* VIF0 and VIF1 (round R4 stub: registers read back, data is dropped).
 * Contract in ps2_hw.h. Written from public documentation only. */
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"

static uint32_t g_reg[2][64];

void vif_reset(void) { memset(g_reg, 0, sizeof g_reg); }
uint32_t vif_io_rd(uint32_t a) { return g_reg[(a >> 10) & 1][(a >> 4) & 63]; }
void vif_io_wr(uint32_t a, uint32_t v) { g_reg[(a >> 10) & 1][(a >> 4) & 63] = v; }

static void dropped(int unit) {
    static int once[2];
    if (!once[unit & 1]) { once[unit & 1] = 1; LOG("vif: VIF%d is not implemented: data is dropped", unit & 1); }
}
void vif_fifo_write(int unit, const uint64_t *qw) { (void)qw; dropped(unit); }
void vif_fifo_read(int unit, uint64_t *qw) { (void)unit; qw[0] = qw[1] = 0; }
int vif_dma_write(int unit, const uint64_t *qw, int n) { (void)qw; dropped(unit); return n; }
int vif_dma_tag(int unit, uint64_t hi) { (void)hi; dropped(unit); return 1; }
int vif_dma_read(uint64_t *qw, int n) { (void)qw; (void)n; return 0; }
void vif_run(int ee_cycles) { (void)ee_cycles; }
uint32_t vif_itop(int unit) { (void)unit; return 0; }
uint32_t vif_top(void) { return 0; }
