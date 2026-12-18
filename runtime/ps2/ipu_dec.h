/* IPU internals shared by ipu.c (state, FIFOs, commands), ipu_vlc.c (variable
 * length codes) and ipu_dct.c (scans, quantisation, IDCT, colour conversion). */
#pragma once
#include <stdint.h>

/* bit reader over the input FIFO (ipu.c). Reading past the data sets g_ipu_starved (the unit is retried
 * when more data arrives); an undecodable code sets g_ipu_err. */
extern int g_ipu_starved, g_ipu_err;
uint32_t ipu_peek(int n);                       /* the next n (1-32) bits, MSB first */
void ipu_skip(int n);

/* macroblock type flags returned by ipu_vlc_mbtype */
enum { MBT_INTRA = 1, MBT_PATTERN = 2, MBT_BWD = 4, MBT_FWD = 8, MBT_QUANT = 16 };

/* ipu_vlc.c: every function consumes the code it decodes */
void ipu_vlc_init(void);
int ipu_vlc_mbai(void);                         /* 1-33, 34 = stuffing, 35 = escape (add 33), 0 = invalid */
int ipu_vlc_mbtype(int pct);                    /* flags, -1 invalid; pct 1 = I, 2 = P, 3 = B */
int ipu_vlc_motion(void);                       /* signed motion_code, 99 = invalid */
int ipu_vlc_dmv(void);
int ipu_vlc_cbp(void);                          /* 0-63, -1 invalid */
int ipu_vlc_dc(int chroma);                     /* dct_dc_size, -1 invalid */
int ipu_vlc_ac(int tab, int first, int mp1, int *run, int *level);   /* 1 = coefficient, 0 = end of block, -1 invalid */

/* ipu_dct.c */
extern uint8_t g_ipu_iq[2][64];                 /* quantiser matrices in raster order: [0] intra, [1] non-intra */
extern const uint8_t ipu_zigzag[64], ipu_altscan[64];
void ipu_dct_init(void);
/* decode one block's coefficients from the bitstream, dequantise and run the IDCT; out = 64 samples.
 * comp: 0-3 luma, 4 Cb, 5 Cr. dcpred: the three intra DC predictors. qscale is the final quantiser_scale. */
int ipu_block(int16_t *out, int comp, int intra, int *dcpred, int idp, int ivf, int as, int mp1, int qscale, int coded);
/* 16x16 macroblock colour conversion: y 256 bytes, cb and cr 64 each -> out (1024 bytes RGBA, or 512 bytes RGB16) */
void ipu_csc(const uint8_t *y, const uint8_t *cb, const uint8_t *cr, uint8_t *out, int rgb16, int dither, int sgn, int th0, int th1);
