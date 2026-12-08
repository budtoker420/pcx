/* GS local memory: 4 MB organised as 16384 blocks of 256 bytes; 32 blocks make
 * a page (8 KB). Each pixel format has its own page and block ordering and a
 * column layout inside the block (the "swizzle"). Also the host/local and
 * local/local image transfers (BITBLTBUF, TRXPOS, TRXREG, TRXDIR, HWREG).
 * Source: ps2tek "GS" (public) for registers and formats; the block and column
 * orderings are the publicly documented ones (see docs/SOURCES.md). */
#include <stdlib.h>
#include <string.h>
#include "ps2_hw.h"
#include "gs_draw.h"

uint8_t *g_gs_mem;

/* ---- page layouts: block number for (row, column of blocks) in a page ---- */
static const uint8_t k_blk32[4][8] = {
    { 0, 1, 4, 5,16,17,20,21}, { 2, 3, 6, 7,18,19,22,23},
    { 8, 9,12,13,24,25,28,29}, {10,11,14,15,26,27,30,31} };
static const uint8_t k_blk16[8][4] = {
    { 0, 2, 8,10}, { 1, 3, 9,11}, { 4, 6,12,14}, { 5, 7,13,15},
    {16,18,24,26}, {17,19,25,27}, {20,22,28,30}, {21,23,29,31} };
static const uint8_t k_blk16s[8][4] = {
    { 0, 2,16,18}, { 1, 3,17,19}, { 8,10,24,26}, { 9,11,25,27},
    { 4, 6,20,22}, { 5, 7,21,23}, {12,14,28,30}, {13,15,29,31} };
static const uint8_t k_blk16sz[8][4] = {
    {24,26, 8,10}, {25,27, 9,11}, {28,30,12,14}, {29,31,13,15},
    {16,18, 0, 2}, {17,19, 1, 3}, {20,22, 4, 6}, {21,23, 5, 7} };
static uint8_t g_blk32z[4][8], g_blk16z[8][4];

/* word position inside a 64-byte column (8 pixels wide, 2 rows, 32-bit) */
static const uint8_t k_col32[2][8] = { {0,1,4,5,8,9,12,13}, {2,3,6,7,10,11,14,15} };

enum { K32, K16, K8, K4 };
/* page and block sizes are powers of two: the *_sh fields are their log2 so locate() shifts instead of dividing */
typedef struct { int kind, pw, ph, bwid, bhei; int pw_sh, ph_sh, bwid_sh, bhei_sh, bcols_sh; const uint8_t *tab; } Fmt;
static Fmt g_fmt[64];
static uint8_t g_valid[64];
static int g_init;

static int ilog2(int v) { int n = 0; while (v > 1) { v >>= 1; n++; } return n; }

static void fmt_set(int psm, int kind, const uint8_t *tab) {
    static const int dim[4][4] = { {64,32,8,8}, {64,64,16,8}, {128,64,16,16}, {128,128,32,16} };
    Fmt *f = &g_fmt[psm];
    f->kind = kind; f->pw = dim[kind][0]; f->ph = dim[kind][1];
    f->bwid = dim[kind][2]; f->bhei = dim[kind][3]; f->tab = tab;
    f->pw_sh = ilog2(f->pw); f->ph_sh = ilog2(f->ph); f->bwid_sh = ilog2(f->bwid); f->bhei_sh = ilog2(f->bhei);
    f->bcols_sh = f->pw_sh - f->bwid_sh;
    g_valid[psm] = 1;
}

static void mem_init(void) {
    int r, c;
    if (g_init) return;
    g_init = 1;
    /* Z layouts: the colour layouts with the block number XOR 24 (both halves
     * of the page swapped); 16S depth has its own table */
    for (r = 0; r < 4; r++) for (c = 0; c < 8; c++) g_blk32z[r][c] = k_blk32[r][c] ^ 24;
    for (r = 0; r < 8; r++) for (c = 0; c < 4; c++) g_blk16z[r][c] = k_blk16[r][c] ^ 24;
    fmt_set(GS_PSMCT32, K32, &k_blk32[0][0]);
    fmt_set(GS_PSMCT24, K32, &k_blk32[0][0]);
    fmt_set(GS_PSMT8H, K32, &k_blk32[0][0]);
    fmt_set(GS_PSMT4HL, K32, &k_blk32[0][0]);
    fmt_set(GS_PSMT4HH, K32, &k_blk32[0][0]);
    fmt_set(GS_PSMCT16, K16, &k_blk16[0][0]);
    fmt_set(GS_PSMCT16S, K16, &k_blk16s[0][0]);
    fmt_set(GS_PSMT8, K8, &k_blk32[0][0]);
    fmt_set(GS_PSMT4, K4, &k_blk16[0][0]);
    fmt_set(GS_PSMZ32, K32, &g_blk32z[0][0]);
    fmt_set(GS_PSMZ24, K32, &g_blk32z[0][0]);
    fmt_set(GS_PSMZ16, K16, &g_blk16z[0][0]);
    fmt_set(GS_PSMZ16S, K16, &k_blk16sz[0][0]);
}

int gs_psm_valid(int psm) { mem_init(); return psm >= 0 && psm < 64 && g_valid[psm]; }

/* Byte offset of the block holding pixel (x, y), and the position inside it. */
static uint32_t locate(const Fmt *f, uint32_t bp, int bw, int x, int y, int *bx, int *by) {
    int ppr = (bw * 64) >> f->pw_sh;      /* pages per row (x, y >= 0 here, so shifts equal the divisions) */
    int page, px, py, blk;
    if (ppr < 1) ppr = 1;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    page = (y >> f->ph_sh) * ppr + (x >> f->pw_sh);
    px = x & (f->pw - 1); py = y & (f->ph - 1);
    blk = f->tab[(py >> f->bhei_sh << f->bcols_sh) + (px >> f->bwid_sh)];
    *bx = px & (f->bwid - 1); *by = py & (f->bhei - 1);
    return ((bp + (uint32_t)page * 32 + (uint32_t)blk) & 0x3FFF) * 256;
}

/* word index (0-63) inside a block for the 8-bit and 4-bit formats; the
 * second return is the byte (8-bit) or nibble (4-bit) inside that word */
static inline int sub_word(int bx, int by, int *sub) {
    int col = by >> 2, yy = by & 3;
    int flip = (col & 1) ^ ((yy >> 1) & 1);
    int w = col * 16 + k_col32[yy & 1][(bx & 7) ^ (flip ? 4 : 0)];
    *sub = ((bx >> 3) << 1) | (yy >> 1);
    return w;
}

/* Byte offset of pixel (x, y) in the 32-bit-per-pixel formats (CT32, CT24, Z32, Z24: 64 x 32 pixel pages of 8 x 8
 * pixel blocks, tab = the block order). The same as locate() followed by the word position inside the block, with
 * the page and block sizes as constants: this is the path nearly every drawn pixel takes. */
static inline uint32_t addr32(const uint8_t *tab, uint32_t bp, int bw, int x, int y) {
    int ppr = bw < 1 ? 1 : bw;                     /* pages per row: bw * 64 pixels / 64 */
    int page, blk;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    page = (y >> 5) * ppr + (x >> 6);
    blk = tab[((y & 31) >> 3) * 8 + ((x & 63) >> 3)];
    return (((bp + (uint32_t)page * 32 + (uint32_t)blk) & 0x3FFF) << 8) + (uint32_t)(((y & 7) >> 1) * 16 + k_col32[y & 1][x & 7]) * 4;
}

uint32_t gs_mem_rd(int psm, uint32_t bp, int bw, int x, int y) {
    const Fmt *f; int bx, by, w, sub; uint32_t base;
    if (!g_gs_mem) return 0;
    if (!g_init) mem_init();     /* tested here so the per-pixel path makes no call */
    switch (psm) {               /* the 32-bit formats take the short path above */
    case GS_PSMCT32: return *(uint32_t *)(g_gs_mem + addr32(&k_blk32[0][0], bp, bw, x, y));
    case GS_PSMCT24: return *(uint32_t *)(g_gs_mem + addr32(&k_blk32[0][0], bp, bw, x, y)) & 0xFFFFFF;
    case GS_PSMZ32: return *(uint32_t *)(g_gs_mem + addr32(&g_blk32z[0][0], bp, bw, x, y));
    case GS_PSMZ24: return *(uint32_t *)(g_gs_mem + addr32(&g_blk32z[0][0], bp, bw, x, y)) & 0xFFFFFF;
    default: break;
    }
    if (psm < 0 || psm >= 64 || !g_valid[psm]) return 0;
    f = &g_fmt[psm];
    base = locate(f, bp, bw, x, y, &bx, &by);
    switch (f->kind) {
    case K32: {
        uint32_t v = *(uint32_t *)(g_gs_mem + base + ((by >> 1) * 16 + k_col32[by & 1][bx]) * 4);
        switch (psm) {
        case GS_PSMCT24: case GS_PSMZ24: return v & 0xFFFFFF;
        case GS_PSMT8H: return v >> 24;
        case GS_PSMT4HL: return (v >> 24) & 15;
        case GS_PSMT4HH: return v >> 28;
        default: return v;
        }
    }
    case K16:
        return *(uint16_t *)(g_gs_mem + base + (((by >> 1) * 16 + k_col32[by & 1][bx & 7]) * 2 + (bx >> 3)) * 2);
    case K8:
        w = sub_word(bx, by, &sub);
        return g_gs_mem[base + w * 4 + sub];
    default:
        w = sub_word(bx, by, &sub);
        return (g_gs_mem[base + w * 4 + (sub >> 1)] >> ((sub & 1) * 4)) & 15;
    }
}

void gs_mem_wr(int psm, uint32_t bp, int bw, int x, int y, uint32_t v) {
    const Fmt *f; int bx, by, w, sub; uint32_t base;
    if (!g_gs_mem) return;
    if (!g_init) mem_init();
    switch (psm) {               /* the 32-bit formats take the short path (see addr32) */
    case GS_PSMCT32: *(uint32_t *)(g_gs_mem + addr32(&k_blk32[0][0], bp, bw, x, y)) = v; return;
    case GS_PSMZ32: *(uint32_t *)(g_gs_mem + addr32(&g_blk32z[0][0], bp, bw, x, y)) = v; return;
    case GS_PSMCT24: case GS_PSMZ24: {
        uint32_t *p = (uint32_t *)(g_gs_mem + addr32(psm == GS_PSMCT24 ? &k_blk32[0][0] : &g_blk32z[0][0], bp, bw, x, y));
        *p = (*p & 0xFF000000u) | (v & 0xFFFFFF);
        return;
    }
    default: break;
    }
    if (psm < 0 || psm >= 64 || !g_valid[psm]) return;
    f = &g_fmt[psm];
    base = locate(f, bp, bw, x, y, &bx, &by);
    switch (f->kind) {
    case K32: {
        uint32_t *p = (uint32_t *)(g_gs_mem + base + ((by >> 1) * 16 + k_col32[by & 1][bx]) * 4);
        switch (psm) {
        case GS_PSMCT24: case GS_PSMZ24: *p = (*p & 0xFF000000u) | (v & 0xFFFFFF); break;
        case GS_PSMT8H: *p = (*p & 0x00FFFFFFu) | (v << 24); break;
        case GS_PSMT4HL: *p = (*p & 0xF0FFFFFFu) | ((v & 15) << 24); break;
        case GS_PSMT4HH: *p = (*p & 0x0FFFFFFFu) | ((v & 15) << 28); break;
        default: *p = v; break;
        }
        break;
    }
    case K16:
        *(uint16_t *)(g_gs_mem + base + (((by >> 1) * 16 + k_col32[by & 1][bx & 7]) * 2 + (bx >> 3)) * 2) = (uint16_t)v;
        break;
    case K8:
        w = sub_word(bx, by, &sub);
        g_gs_mem[base + w * 4 + sub] = (uint8_t)v;
        break;
    default: {
        uint8_t *p;
        w = sub_word(bx, by, &sub);
        p = g_gs_mem + base + w * 4 + (sub >> 1);
        if (sub & 1) *p = (uint8_t)((*p & 0x0F) | ((v & 15) << 4));
        else *p = (uint8_t)((*p & 0xF0) | (v & 15));
        break;
    }
    }
}

/* One pixel as 32-bit ABGR (CT32 word order: R in the low byte). 16-bit
 * pixels are expanded by shifting each 5-bit channel left by 3, the alpha
 * bit becomes 0x80 or 0; 24-bit pixels get alpha 0x80. bp is in 64-word
 * blocks (a frame buffer pointer FBP is 32 blocks). */
uint32_t gs_read_pixel(int psm, uint32_t bp, int bw, int x, int y) {
    uint32_t v = gs_mem_rd(psm, bp, bw, x, y);
    switch (psm) {
    case GS_PSMCT24: case GS_PSMZ24: return 0x80000000u | v;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S:
        return ((v & 0x8000) ? 0x80000000u : 0) | ((v & 0x7C00) << 9) | ((v & 0x3E0) << 6) | ((v & 0x1F) << 3);
    default: return v;
    }
}

/* n pixels of one row starting at (x, y), each as gs_read_pixel gives it. The formats a display uses (CT32, CT24, CT16, CT16S) work block by block:
 * the block is located once for the (up to 16) pixels of the row that fall in it. The other formats, and negative coordinates, take the per-pixel path, so the result is always the same. */
void gs_read_row(int psm, uint32_t bp, int bw, int x, int y, int n, uint32_t *out) {
    const Fmt *f; int i = 0;
    mem_init();
    f = (psm >= 0 && psm < 64) ? &g_fmt[psm] : NULL;
    if (!g_gs_mem || !f || !g_valid[psm] || x < 0 || y < 0 ||
        (psm != GS_PSMCT32 && psm != GS_PSMCT24 && psm != GS_PSMCT16 && psm != GS_PSMCT16S)) {
        for (; i < n; i++) out[i] = gs_read_pixel(psm, bp, bw, x + i, y);
        return;
    }
    while (i < n) {
        int bx, by, run, j;
        uint32_t base = locate(f, bp, bw, x + i, y, &bx, &by);
        const uint8_t *col = k_col32[by & 1];
        run = f->bwid - bx;
        if (run > n - i) run = n - i;
        if (f->kind == K32) {
            const uint8_t *rb = g_gs_mem + base + (by >> 1) * 64;
            for (j = 0; j < run; j++) out[i + j] = *(const uint32_t *)(rb + col[bx + j] * 4);
        } else {
            const uint8_t *rb = g_gs_mem + base + (by >> 1) * 32 * 2;
            for (j = 0; j < run; j++) { int b = bx + j; out[i + j] = *(const uint16_t *)(rb + (col[b & 7] * 2 + (b >> 3)) * 2); }
        }
        i += run;
    }
    for (i = 0; i < n; i++) {   /* the same conversions as gs_read_pixel (the per-pixel path above already did them) */
        uint32_t v = out[i];
        switch (psm) {
        case GS_PSMCT24: case GS_PSMZ24: v = 0x80000000u | (v & 0xFFFFFF); break;
        case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S:
            v = ((v & 0x8000) ? 0x80000000u : 0) | ((v & 0x7C00) << 9) | ((v & 0x3E0) << 6) | ((v & 0x1F) << 3); break;
        default: break;
        }
        out[i] = v;
    }
}

/* ---- transfers ---- */
static struct {
    uint32_t sbp, dbp; int sbw, dbw, spsm, dpsm;
    int ssax, ssay, dsax, dsay, dir, rrw, rrh;
    int mode;                       /* 0 idle, 1 host->local, 2 local->host */
    uint32_t cnt, total, part; int partn;
} T;

void gs_trx_reset(void) { memset(&T, 0, sizeof T); }

static int psm_bytes(int psm) {      /* bytes per pixel in the host stream, 0 = 4-bit */
    switch (psm) {
    case GS_PSMCT32: case GS_PSMZ32: return 4;
    case GS_PSMCT24: case GS_PSMZ24: return 3;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S: return 2;
    case GS_PSMT4: case GS_PSMT4HL: case GS_PSMT4HH: return 0;
    default: return 1;
    }
}

static void trx_put(uint32_t raw) {
    uint32_t xi = T.rrw ? T.cnt % (uint32_t)T.rrw : 0, yi = T.rrw ? T.cnt / (uint32_t)T.rrw : 0;
    gs_mem_wr(T.dpsm, T.dbp, T.dbw, T.dsax + (int)xi, T.dsay + (int)yi, raw);
    if (++T.cnt >= T.total) T.mode = 0;
}

void gs_write_hwreg(uint64_t v) {
    int i, n;
    if (T.mode != 1) return;
    n = psm_bytes(T.dpsm);
    for (i = 0; i < 8 && T.mode == 1; i++) {
        uint32_t b = (uint32_t)(v >> (i * 8)) & 0xFF;
        if (n == 0) { trx_put(b & 15); if (T.mode == 1) trx_put(b >> 4); }
        else if (n == 1) trx_put(b);
        else {
            T.part |= b << (8 * T.partn);
            if (++T.partn == n) { uint32_t p = T.part; T.part = 0; T.partn = 0; trx_put(p); }
        }
    }
}

/* next pixel of a local->host transfer, -1 when finished */
static int64_t trx_get(void) {
    uint32_t xi, yi;
    if (T.cnt >= T.total) return -1;
    xi = T.cnt % (uint32_t)T.rrw; yi = T.cnt / (uint32_t)T.rrw;
    T.cnt++;
    return gs_mem_rd(T.spsm, T.sbp, T.sbw, T.ssax + (int)xi, T.ssay + (int)yi);
}

int gs_read_hwreg(uint64_t *out) {
    uint64_t v = 0;
    int i, n;
    if (T.mode != 2) return 0;
    n = psm_bytes(T.spsm);
    for (i = 0; i < 8; i++) {
        uint32_t b;
        if (n == 0) {
            int64_t p0 = trx_get(), p1;
            if (p0 < 0) break;
            p1 = trx_get();
            b = (uint32_t)p0 | (p1 < 0 ? 0 : (uint32_t)p1 << 4);
        } else if (n == 1) {
            int64_t p = trx_get();
            if (p < 0) break;
            b = (uint32_t)p;
        } else {
            if (T.partn == 0) {
                int64_t p = trx_get();
                if (p < 0) break;
                T.part = (uint32_t)p;
            }
            b = (T.part >> (8 * T.partn)) & 0xFF;
            if (++T.partn == n) T.partn = 0;
        }
        v |= (uint64_t)b << (i * 8);
    }
    if (i == 0) { T.mode = 0; return 0; }
    if (T.cnt >= T.total && T.partn == 0) T.mode = 0;
    *out = v;
    return 1;
}

static void trx_copy(void) {
    int xs = (T.dir & 2) != 0, yr = (T.dir & 1) != 0, i, j;
    for (j = 0; j < T.rrh; j++) {
        int yy = yr ? T.rrh - 1 - j : j;
        for (i = 0; i < T.rrw; i++) {
            int xx = xs ? T.rrw - 1 - i : i;
            uint32_t p = gs_mem_rd(T.spsm, T.sbp, T.sbw, T.ssax + xx, T.ssay + yy);
            gs_mem_wr(T.dpsm, T.dbp, T.dbw, T.dsax + xx, T.dsay + yy, p);
        }
    }
}

void gs_trx_reg(int reg, uint64_t v) {
    switch (reg) {
    case 0x50:
        T.sbp = (uint32_t)(v & 0x3FFF); T.sbw = (int)((v >> 16) & 63); T.spsm = (int)((v >> 24) & 63);
        T.dbp = (uint32_t)((v >> 32) & 0x3FFF); T.dbw = (int)((v >> 48) & 63); T.dpsm = (int)((v >> 56) & 63);
        break;
    case 0x51:
        T.ssax = (int)(v & 0x7FF); T.ssay = (int)((v >> 16) & 0x7FF);
        T.dsax = (int)((v >> 32) & 0x7FF); T.dsay = (int)((v >> 48) & 0x7FF);
        T.dir = (int)((v >> 59) & 3);
        break;
    case 0x52:
        T.rrw = (int)(v & 0xFFF); T.rrh = (int)((v >> 32) & 0xFFF);
        break;
    case 0x53:
        T.mode = 0; T.cnt = 0; T.part = 0; T.partn = 0;
        T.total = (uint32_t)T.rrw * (uint32_t)T.rrh;
        if (!T.total) break;
        switch (v & 3) {
        case 0: T.mode = 1; break;
        case 1: T.mode = 2; break;
        case 2: trx_copy(); break;
        default: break;
        }
        break;
    }
}

void gs_reset(void) {
    mem_init();
    if (!g_gs_mem) g_gs_mem = calloc(1, GS_MEM_SIZE);
    if (g_gs_mem) memset(g_gs_mem, 0, GS_MEM_SIZE);
    gs_trx_reset();
    gs_draw_reset();
}
