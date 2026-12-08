/* IPU block decoding and pixel output: the zigzag and alternate scans, the
 * default quantiser matrices, inverse quantisation (MPEG-1 and MPEG-2 rules,
 * including the MPEG-2 mismatch control), an integer IDCT and the YCbCr to
 * RGB conversion with dithering and the alpha thresholds.
 *
 * Source: ISO/IEC 13818-2 sections 7.3 (inverse scan), 7.4 (inverse
 * quantisation), 7.5 (saturation, mismatch control), 7.6 and Annex A (IDCT),
 * Table 7-2 (non-linear quantiser scale); ISO/IEC 11172-2 for the MPEG-1
 * oddification; ITU-R BT.601 for the colour matrix; ps2tek for the IPU's
 * output formats. The IDCT is a separable 8x8 transform with 13-bit constants
 * and a 64-bit second pass, so it stays well inside the IEEE 1180 limits. */
#include <math.h>
#include <string.h>
#include "ipu_dec.h"

const uint8_t ipu_zigzag[64] = {
     0, 1, 8,16, 9, 2, 3,10,17,24,32,25,18,11, 4, 5,12,19,26,33,40,48,41,34,27,20,13, 6, 7,14,21,28,
    35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63 };
const uint8_t ipu_altscan[64] = {
     0, 8,16,24, 1, 9, 2,10,17,25,32,40,48,56,57,49,41,33,26,18, 3,11, 4,12,19,27,34,42,50,58,35,43,
    51,59,20,28, 5,13, 6,14,21,29,36,44,52,60,37,45,53,61,22,30, 7,15,23,31,38,46,54,62,39,47,55,63 };
static const uint8_t k_intra_default[64] = {
     8,16,19,22,26,27,29,34, 16,16,22,24,27,29,34,37, 19,22,26,27,29,34,34,38, 22,22,26,27,29,34,37,40,
    22,26,27,29,32,35,40,48, 26,27,29,32,35,40,48,58, 26,27,29,34,38,46,56,69, 27,29,35,38,46,56,69,83 };

uint8_t g_ipu_iq[2][64];
static int32_t g_cm[8][8];       /* cm[k][n] = 0.5 * C(k) * cos((2n+1) k pi / 16) * 2^13 */

void ipu_dct_init(void) {
    const double pi = 3.14159265358979323846;
    for (int k = 0; k < 8; k++) for (int n = 0; n < 8; n++)
        g_cm[k][n] = (int32_t)floor(0.5 * (k ? 1.0 : 0.70710678118654752440) * cos((2 * n + 1) * k * pi / 16.0) * 8192.0 + 0.5);
    memcpy(g_ipu_iq[0], k_intra_default, 64);
    memset(g_ipu_iq[1], 16, 64);
}

static void idct8x8(const int32_t *f, int16_t *out) {
    int64_t acc;
    int32_t t[64];
    int dc_only = 1;
    for (int i = 1; i < 64; i++) if (f[i]) { dc_only = 0; break; }
    if (dc_only) {
        int16_t v = (int16_t)(((int64_t)f[0] * g_cm[0][0] * g_cm[0][0] + (1 << 25)) >> 26);
        if (v < -256) v = -256; else if (v > 255) v = 255;
        for (int i = 0; i < 64; i++) out[i] = v;
        return;
    }
    for (int r = 0; r < 8; r++) {                  /* rows: skip the all-zero ones */
        const int32_t *p = f + r * 8;
        int nz = 0;
        for (int u = 0; u < 8; u++) nz |= p[u] != 0;
        for (int x = 0; x < 8; x++) {
            int32_t s = 0;
            if (nz) for (int u = 0; u < 8; u++) s += g_cm[u][x] * p[u];
            t[r * 8 + x] = s;
        }
    }
    for (int x = 0; x < 8; x++) for (int y = 0; y < 8; y++) {
        acc = 1 << 25;
        for (int v = 0; v < 8; v++) acc += (int64_t)g_cm[v][y] * t[v * 8 + x];
        acc >>= 26;
        out[y * 8 + x] = (int16_t)(acc < -256 ? -256 : acc > 255 ? 255 : acc);
    }
}

int ipu_block(int16_t *out, int comp, int intra, int *dcpred, int idp, int ivf, int as, int mp1, int qscale, int coded) {
    int32_t f[64];
    memset(f, 0, sizeof f);
    const uint8_t *scan = as ? ipu_altscan : ipu_zigzag, *w = g_ipu_iq[intra ? 0 : 1];
    int pos = 0, run, lev, tab = intra && ivf, ci = comp < 4 ? 0 : comp - 3;
    if (!coded) { memset(out, 0, 128); return 1; }
    if (intra) {
        int size = ipu_vlc_dc(comp >= 4);
        if (size < 0) return 0;
        int diff = 0;
        if (size) {
            int bits = (int)ipu_peek(size);
            ipu_skip(size);
            diff = bits < (1 << (size - 1)) ? bits - ((1 << size) - 1) : bits;
        }
        dcpred[ci] += diff;
        f[0] = dcpred[ci] * (8 >> idp);
        pos = 1;
    }
    for (int first = !intra;; first = 0) {
        int r = ipu_vlc_ac(tab, first, mp1, &run, &lev);
        if (r < 0) return 0;
        if (!r) break;
        pos += run;
        if (pos > 63) { g_ipu_err = 1; return 0; }
        int idx = scan[pos++], v;
        if (intra) v = lev * w[idx] * qscale / (mp1 ? 8 : 16);
        else v = (2 * lev + (lev > 0 ? 1 : -1)) * w[idx] * qscale / (mp1 ? 16 : 32);
        if (mp1 && !(v & 1) && v) v -= v > 0 ? 1 : -1;         /* MPEG-1 oddification */
        f[idx] = v < -2048 ? -2048 : v > 2047 ? 2047 : v;
    }
    if (!mp1) {                                    /* mismatch control: an even sum toggles the last coefficient */
        int sum = 0;
        for (int i = 0; i < 64; i++) sum += f[i];
        if (!(sum & 1)) f[63] ^= 1;
    }
    idct8x8(f, out);
    return 1;
}

/* ---- colour conversion */
static const int8_t k_dither[4][4] = { {-4, 0,-3, 1}, { 2,-2, 3,-1}, {-3, 1,-4, 0}, { 3,-1, 2,-2} };
static int clip8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

void ipu_csc(const uint8_t *y, const uint8_t *cb, const uint8_t *cr, uint8_t *out, int rgb16, int dither, int sgn, int th0, int th1) {
    for (int py = 0; py < 16; py++) for (int px = 0; px < 16; px++) {
        int Y = y[py * 16 + px], u = cb[(py >> 1) * 8 + (px >> 1)] - 128, v = cr[(py >> 1) * 8 + (px >> 1)] - 128;
        int l = 149 * (Y - 16);
        int r = clip8((l + 204 * v + 64) >> 7), g = clip8((l - 104 * v - 50 * u + 64) >> 7), b = clip8((l + 258 * u + 64) >> 7);
        int a = Y < th0 ? 0 : Y < th1 ? 0x40 : 0x80;
        if (sgn) { r ^= 0x80; g ^= 0x80; b ^= 0x80; }
        if (!rgb16) {
            uint8_t *o = out + (py * 16 + px) * 4;
            o[0] = (uint8_t)r; o[1] = (uint8_t)g; o[2] = (uint8_t)b; o[3] = (uint8_t)a;
        } else {
            if (dither) { int d = k_dither[py & 3][px & 3]; r = clip8(r + d); g = clip8(g + d); b = clip8(b + d); }
            uint16_t p = (uint16_t)((r >> 3) | (g >> 3) << 5 | (b >> 3) << 10 | ((a >> 6) & 1) << 15);
            memcpy(out + (py * 16 + px) * 2, &p, 2);
        }
    }
}
