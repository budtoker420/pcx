/* VU0 and VU1 micro mode (round R4 stub: memories only, nothing runs).
 * Contract in ps2_hw.h. Written from public documentation only. */
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"

static uint8_t g_micro0[VU0_MEM_SIZE], g_data0[VU0_MEM_SIZE];
static uint8_t g_micro1[VU1_MEM_SIZE], g_data1[VU1_MEM_SIZE];

void vu_reset(void) {
    memset(g_micro0, 0, sizeof g_micro0); memset(g_data0, 0, sizeof g_data0);
    memset(g_micro1, 0, sizeof g_micro1); memset(g_data1, 0, sizeof g_data1);
}
uint8_t *vu_micro_mem(int unit) { return unit ? g_micro1 : g_micro0; }
uint8_t *vu_data_mem(int unit) { return unit ? g_data1 : g_data0; }

uint8_t *vu_ee_ptr(uint32_t off, uint32_t len) {
    uint8_t *base; uint32_t size, o = off & 0x3FFF;
    switch ((off >> 14) & 3) {
    case 0: base = g_micro0; size = VU0_MEM_SIZE; break;
    case 1: base = g_data0; size = VU0_MEM_SIZE; break;
    case 2: base = g_micro1; size = VU1_MEM_SIZE; break;
    default: base = g_data1; size = VU1_MEM_SIZE; break;
    }
    return o + len <= size ? base + o : NULL;
}

void vu_start(int unit, int addr) {
    static int once;
    if (!once) { once = 1; LOG("vu: micro mode is not implemented (VU%d at %d)", unit, addr); }
}
int vu_running(int unit) { (void)unit; return 0; }
void vu_run(int ee_cycles) { (void)ee_cycles; }
