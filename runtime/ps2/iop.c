/* The I/O processor (round R5 stub: nothing runs; the EE's SIF stand-in in
 * ee_sif.c answers for it). Contract in ps2_hw.h. Written from public
 * documentation only. */
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"

static uint8_t g_ram[2u << 20];

void iop_reset(void) { memset(g_ram, 0, sizeof g_ram); }
void iop_run(int ee_cycles) { (void)ee_cycles; }
void iop_vblank(int start) { (void)start; }
void iop_intc_raise(int bit) { (void)bit; }
uint8_t *iop_ram(void) { return g_ram; }
