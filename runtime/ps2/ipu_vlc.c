/* IPU variable length codes: macroblock address increment, macroblock type,
 * motion code, DMV, coded block pattern, DC size and the two DCT coefficient
 * tables, plus the escape codes.
 *
 * Source: ISO/IEC 13818-2 (MPEG-2 video) Annex B, tables B-1, B-2, B-3, B-4,
 * B-9, B-10, B-11, B-12, B-13, B-14, B-15 and B-16, taken from the standard's
 * published tables (as reproduced publicly); the MPEG-1 escape rules from
 * ISO/IEC 11172-2. The tables are data, no decoder code was copied. */
#include <string.h>
#include "ipu_dec.h"

typedef struct { uint16_t c; uint8_t l; } Vc;          /* code (right aligned) and its length; l = 0: no such code */
typedef struct { uint8_t c, l, f; } Mt;                /* macroblock type code */

/* B-1, indexed by increment - 1 */
static const Vc k_mbai[33] = {
    {1,1},{3,3},{2,3},{3,4},{2,4},{3,5},{2,5},{7,7},{6,7},{0xb,8},{0xa,8},{9,8},{8,8},{7,8},{6,8},{0x17,10},{0x16,10},
    {0x15,10},{0x14,10},{0x13,10},{0x12,10},{0x23,11},{0x22,11},{0x21,11},{0x20,11},{0x1f,11},{0x1e,11},{0x1d,11},
    {0x1c,11},{0x1b,11},{0x1a,11},{0x19,11},{0x18,11} };
/* B-9, indexed by coded_block_pattern */
static const Vc k_cbp[64] = {
    {1,9},{0xb,5},{9,5},{0xd,6},{0xd,4},{0x17,7},{0x13,7},{0x1f,8},{0xc,4},{0x16,7},{0x12,7},{0x1e,8},{0x13,5},{0x1b,8},{0x17,8},{0x13,8},
    {0xb,4},{0x15,7},{0x11,7},{0x1d,8},{0x11,5},{0x19,8},{0x15,8},{0x11,8},{0xf,6},{0xf,8},{0xd,8},{3,9},{0xf,5},{0xb,8},{7,8},{7,9},
    {0xa,4},{0x14,7},{0x10,7},{0x1c,8},{0xe,6},{0xe,8},{0xc,8},{2,9},{0x10,5},{0x18,8},{0x14,8},{0x10,8},{0xe,5},{0xa,8},{6,8},{6,9},
    {0x12,5},{0x1a,8},{0x16,8},{0x12,8},{0xd,5},{9,8},{5,8},{5,9},{0xc,5},{8,8},{4,8},{4,9},{7,3},{0xa,5},{8,5},{0xc,6} };
/* B-10 magnitudes 0-16 (the sign bit follows for non-zero) */
static const Vc k_motion[17] = {
    {1,1},{1,2},{1,3},{1,4},{3,6},{5,7},{4,7},{3,7},{0xb,9},{0xa,9},{9,9},{0x11,10},{0x10,10},{0xf,10},{0xe,10},{0xd,10},{0xc,10} };
/* B-12 and B-13, indexed by dct_dc_size */
static const Vc k_dclum[12] = { {4,3},{0,2},{1,2},{5,3},{6,3},{0xe,4},{0x1e,5},{0x3e,6},{0x7e,7},{0xfe,8},{0x1fe,9},{0x1ff,9} };
static const Vc k_dcchr[12] = { {0,2},{1,2},{2,2},{6,3},{0xe,4},{0x1e,5},{0x3e,6},{0x7e,7},{0xfe,8},{0x1fe,9},{0x3fe,10},{0x3ff,10} };
/* B-2, B-3, B-4 */
static const Mt k_mbt_i[] = { {1,1,MBT_INTRA}, {1,2,MBT_INTRA|MBT_QUANT} };
static const Mt k_mbt_p[] = { {1,1,MBT_FWD|MBT_PATTERN}, {1,2,MBT_PATTERN}, {1,3,MBT_FWD}, {3,5,MBT_INTRA},
    {2,5,MBT_QUANT|MBT_FWD|MBT_PATTERN}, {1,5,MBT_QUANT|MBT_PATTERN}, {1,6,MBT_QUANT|MBT_INTRA} };
static const Mt k_mbt_b[] = { {2,2,MBT_FWD|MBT_BWD}, {3,2,MBT_FWD|MBT_BWD|MBT_PATTERN}, {2,3,MBT_BWD}, {3,3,MBT_BWD|MBT_PATTERN},
    {2,4,MBT_FWD}, {3,4,MBT_FWD|MBT_PATTERN}, {3,5,MBT_INTRA}, {2,5,MBT_QUANT|MBT_FWD|MBT_BWD|MBT_PATTERN},
    {3,6,MBT_QUANT|MBT_FWD|MBT_PATTERN}, {2,6,MBT_QUANT|MBT_BWD|MBT_PATTERN}, {1,6,MBT_QUANT|MBT_INTRA} };

/* B-14 (table 0) and B-15 (table 1): runs 0 and 1 have up to 40 and 18 levels, runs 2-31 up to 5 */
static const Vc k_ac0_r01[2][40] = {
  { {3,2},{4,4},{5,5},{6,7},{0x26,8},{0x21,8},{0xa,10},{0x1d,12},{0x18,12},{0x13,12},{0x10,12},{0x1a,13},{0x19,13},{0x18,13},{0x17,13},
    {0x1f,14},{0x1e,14},{0x1d,14},{0x1c,14},{0x1b,14},{0x1a,14},{0x19,14},{0x18,14},{0x17,14},{0x16,14},{0x15,14},{0x14,14},{0x13,14},
    {0x12,14},{0x11,14},{0x10,14},{0x18,15},{0x17,15},{0x16,15},{0x15,15},{0x14,15},{0x13,15},{0x12,15},{0x11,15},{0x10,15} },
  { {3,3},{6,6},{0x25,8},{0xc,10},{0x1b,12},{0x16,13},{0x15,13},{0x1f,15},{0x1e,15},{0x1d,15},{0x1c,15},{0x1b,15},{0x1a,15},{0x19,15},
    {0x13,16},{0x12,16},{0x11,16},{0x10,16} } };
static const Vc k_ac0_r2[30][5] = {
  {{5,4},{4,7},{0xb,10},{0x14,12},{0x14,13}}, {{7,5},{0x24,8},{0x1c,12},{0x13,13}}, {{6,5},{0xf,10},{0x12,12}}, {{7,6},{9,10},{0x12,13}},
  {{5,6},{0x1e,12},{0x14,16}}, {{4,6},{0x15,12}}, {{7,7},{0x11,12}}, {{5,7},{0x11,13}}, {{0x27,8},{0x10,13}}, {{0x23,8},{0x1a,16}},
  {{0x22,8},{0x19,16}}, {{0x20,8},{0x18,16}}, {{0xe,10},{0x17,16}}, {{0xd,10},{0x16,16}}, {{8,10},{0x15,16}}, {{0x1f,12}}, {{0x1a,12}},
  {{0x19,12}}, {{0x17,12}}, {{0x16,12}}, {{0x1f,13}}, {{0x1e,13}}, {{0x1d,13}}, {{0x1c,13}}, {{0x1b,13}}, {{0x1f,16}}, {{0x1e,16}},
  {{0x1d,16}}, {{0x1c,16}}, {{0x1b,16}} };
static const Vc k_ac1_r01[2][40] = {
  { {2,2},{6,3},{7,4},{0x1c,5},{0x1d,5},{5,6},{4,6},{0x7b,7},{0x7c,7},{0x23,8},{0x22,8},{0xfa,8},{0xfb,8},{0xfe,8},{0xff,8},
    {0x1f,14},{0x1e,14},{0x1d,14},{0x1c,14},{0x1b,14},{0x1a,14},{0x19,14},{0x18,14},{0x17,14},{0x16,14},{0x15,14},{0x14,14},{0x13,14},
    {0x12,14},{0x11,14},{0x10,14},{0x18,15},{0x17,15},{0x16,15},{0x15,15},{0x14,15},{0x13,15},{0x12,15},{0x11,15},{0x10,15} },
  { {2,3},{6,5},{0x79,7},{0x27,8},{0x20,8},{0x16,13},{0x15,13},{0x1f,15},{0x1e,15},{0x1d,15},{0x1c,15},{0x1b,15},{0x1a,15},{0x19,15},
    {0x13,16},{0x12,16},{0x11,16},{0x10,16} } };
static const Vc k_ac1_r2[30][5] = {
  {{5,5},{7,7},{0xfc,8},{0xc,10},{0x14,13}}, {{7,5},{0x26,8},{0x1c,12},{0x13,13}}, {{6,6},{0xfd,8},{0x12,12}}, {{7,6},{4,9},{0x12,13}},
  {{6,7},{0x1e,12},{0x14,16}}, {{4,7},{0x15,12}}, {{5,7},{0x11,12}}, {{0x78,7},{0x11,13}}, {{0x7a,7},{0x10,13}}, {{0x21,8},{0x1a,16}},
  {{0x25,8},{0x19,16}}, {{0x24,8},{0x18,16}}, {{5,9},{0x17,16}}, {{7,9},{0x16,16}}, {{0xd,10},{0x15,16}}, {{0x1f,12}}, {{0x1a,12}},
  {{0x19,12}}, {{0x17,12}}, {{0x16,12}}, {{0x1f,13}}, {{0x1e,13}}, {{0x1d,13}}, {{0x1c,13}}, {{0x1b,13}}, {{0x1f,16}}, {{0x1e,16}},
  {{0x1d,16}}, {{0x1c,16}}, {{0x1b,16}} };

/* 16-bit lookup: len = code length without the sign bit; run 0xFE = end of block, 0xFF = escape; len 0 = no code */
typedef struct { uint8_t len, run; int16_t level; } AcEnt;
static AcEnt g_lut[2][65536];
static int g_vlc_ready;

static void lut_put(int t, int code, int len, int run, int level) {
    int base = code << (16 - len), n = 1 << (16 - len);
    for (int i = 0; i < n; i++) { g_lut[t][base + i].len = (uint8_t)len; g_lut[t][base + i].run = (uint8_t)run; g_lut[t][base + i].level = (int16_t)level; }
}

void ipu_vlc_init(void) {
    if (g_vlc_ready) return;
    g_vlc_ready = 1;
    for (int t = 0; t < 2; t++) {
        const Vc (*r01)[40] = t ? k_ac1_r01 : k_ac0_r01;
        const Vc (*r2)[5] = t ? k_ac1_r2 : k_ac0_r2;
        for (int r = 0; r < 2; r++) for (int l = 0; l < 40; l++) if (r01[r][l].l) lut_put(t, r01[r][l].c, r01[r][l].l, r, l + 1);
        for (int r = 0; r < 30; r++) for (int l = 0; l < 5; l++) if (r2[r][l].l) lut_put(t, r2[r][l].c, r2[r][l].l, r + 2, l + 1);
        if (t) lut_put(1, 6, 4, 0xFE, 0); else lut_put(0, 2, 2, 0xFE, 0);   /* end of block: B-14 "10", B-15 "0110" */
        lut_put(t, 1, 6, 0xFF, 0);                                          /* escape "000001" */
    }
}

/* find the code at the head of the stream in a table of n codes of at most maxl bits; -1 if none */
static int find(const Vc *t, int n, int maxl) {
    uint32_t v = ipu_peek(maxl);
    if (g_ipu_starved) return -1;
    for (int i = 0; i < n; i++) if (t[i].l && (v >> (maxl - t[i].l)) == t[i].c) { ipu_skip(t[i].l); return i; }
    g_ipu_err = 1;
    return -1;
}

int ipu_vlc_mbai(void) {
    int i = find(k_mbai, 33, 11);
    if (i >= 0) return i + 1;
    if (g_ipu_starved) return 0;
    /* the two 11-bit codes past the table: 35 = macroblock_escape "00000001000" (add 33 and go on), 34 =
     * macroblock_stuffing "00000001111" (MPEG-1; read it and go on). Those values are what the PAL fighting game's
     * MPEG library tests the VDEC result for (assumed to be the hardware's; ps2tek gives no VDEC result values) */
    uint32_t c = ipu_peek(11);
    if (c == 8 || c == 15) { g_ipu_err = 0; ipu_skip(11); return c == 8 ? 35 : 34; }
    return 0;
}

int ipu_vlc_mbtype(int pct) {
    const Mt *t = k_mbt_i; int n = 2;
    if (pct == 2) { t = k_mbt_p; n = 7; } else if (pct == 3) { t = k_mbt_b; n = 11; }
    uint32_t v = ipu_peek(6);
    if (g_ipu_starved) return -1;
    if (pct == 4) { if (v >> 5) { ipu_skip(1); return MBT_INTRA; } g_ipu_err = 1; return -1; }   /* D pictures: one "1" bit */
    for (int i = 0; i < n; i++) if ((v >> (6 - t[i].l)) == t[i].c) { ipu_skip(t[i].l); return t[i].f; }
    g_ipu_err = 1;
    return -1;
}

int ipu_vlc_motion(void) {
    int m = find(k_motion, 17, 10);
    if (m < 0) return 99;
    if (!m) return 0;
    uint32_t s = ipu_peek(1);
    ipu_skip(1);
    return s ? -m : m;
}

int ipu_vlc_dmv(void) {   /* B-11: "0" = 0, "10" = 1, "11" = -1 */
    uint32_t v = ipu_peek(2);
    if (g_ipu_starved) return 0;
    if (!(v >> 1)) { ipu_skip(1); return 0; }
    ipu_skip(2);
    return (v & 1) ? -1 : 1;
}

int ipu_vlc_cbp(void) { return find(k_cbp, 64, 9); }
int ipu_vlc_dc(int chroma) { return find(chroma ? k_dcchr : k_dclum, 12, chroma ? 10 : 9); }

int ipu_vlc_ac(int tab, int first, int mp1, int *run, int *level) {
    uint32_t v = ipu_peek(16);
    if (g_ipu_starved) return -1;
    if (tab == 0 && first && (v >> 15)) {          /* first coefficient of a non-intra block: "1s" is run 0, level 1 */
        ipu_skip(2); *run = 0; *level = (v >> 14 & 1) ? -1 : 1; return 1;
    }
    AcEnt e = g_lut[tab][v];
    if (!e.len) { g_ipu_err = 1; return -1; }
    if (e.run == 0xFE) { ipu_skip(e.len); return 0; }
    if (e.run == 0xFF) {                           /* escape: B-16 (MPEG-2: 6 bit run, 12 bit level; MPEG-1: 6 bit run, 8 or 16 bit level) */
        ipu_skip(6);
        uint32_t r = ipu_peek(6);
        ipu_skip(6);
        int l;
        if (!mp1) { l = (int)ipu_peek(12); ipu_skip(12); if (l & 0x800) l -= 4096; }
        else {
            l = (int)ipu_peek(8); ipu_skip(8);
            if (l == 0) { l = (int)ipu_peek(8); ipu_skip(8); }
            else if (l == 0x80) { l = (int)ipu_peek(8); ipu_skip(8); l -= 256; }
            else if (l & 0x80) l -= 256;
        }
        if (g_ipu_starved) return -1;
        if (!l) { g_ipu_err = 1; return -1; }
        *run = (int)r; *level = l;
        return 1;
    }
    ipu_skip(e.len);
    uint32_t s = ipu_peek(1);
    ipu_skip(1);
    *run = e.run; *level = s ? -e.level : e.level;
    return 1;
}
