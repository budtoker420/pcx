/* The PlayStation 2 disc image and the rom0 data files (round R5 stub:
 * nothing opens). Contract in ps2_hw.h. Written from public documentation only. */
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"

int ps2_disc_open(const char *path) { (void)path; return 0; }
void ps2_disc_close(void) {}
int ps2_disc_is_open(void) { return 0; }
uint32_t ps2_disc_sectors(void) { return 0; }
int ps2_disc_is_dvd(void) { return 0; }
uint32_t ps2_disc_layer1_start(void) { return 0; }
int ps2_disc_read(uint32_t lsn, int count, uint8_t *out) { (void)lsn; (void)count; (void)out; return 0; }
int ps2_disc_find(const char *path, uint32_t *lsn, uint32_t *size) { (void)path; *lsn = 0; *size = 0; return 0; }
const uint8_t *ps2_rom0_file(const char *name, uint32_t *size) { (void)name; *size = 0; return NULL; }
