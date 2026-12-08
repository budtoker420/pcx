/* Internal interface between gs_mem.c (local memory, swizzling, transfers) and
 * gs_draw.c (registers and the software rasteriser). Not part of the contract
 * in ps2_hw.h. Never include psx.h. */
#pragma once
#include <stdint.h>

/* pixel storage formats (PSM field values) */
enum {
    GS_PSMCT32 = 0x00, GS_PSMCT24 = 0x01, GS_PSMCT16 = 0x02, GS_PSMCT16S = 0x0A,
    GS_PSMT8 = 0x13, GS_PSMT4 = 0x14, GS_PSMT8H = 0x1B, GS_PSMT4HL = 0x24, GS_PSMT4HH = 0x2C,
    GS_PSMZ32 = 0x30, GS_PSMZ24 = 0x31, GS_PSMZ16 = 0x32, GS_PSMZ16S = 0x3A
};

int gs_psm_valid(int psm);
/* One pixel in its stored form (CT32 word, CT24 low 24 bits, 16-bit halfword,
 * index byte/nibble, ...). bp is in 64-word blocks, bw in 64-pixel units. */
uint32_t gs_mem_rd(int psm, uint32_t bp, int bw, int x, int y);
void gs_mem_wr(int psm, uint32_t bp, int bw, int x, int y, uint32_t v);
/* n pixels of a row as gs_read_pixel (ps2_hw.h) gives them: the PCRTC read-out */
void gs_read_row(int psm, uint32_t bp, int bw, int x, int y, int n, uint32_t *out);

/* transfer registers (BITBLTBUF 0x50, TRXPOS 0x51, TRXREG 0x52, TRXDIR 0x53) */
void gs_trx_reg(int reg, uint64_t v);
void gs_trx_reset(void);

/* the drawing side (gs_draw.c) */
void gs_draw_reset(void);
