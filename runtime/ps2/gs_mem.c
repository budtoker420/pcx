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
#include "ps2_state.h"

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

static void loc_build(void);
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
     * of the page swapped); 16S depth has its own table (k_blk16sz), which is
     * NOT CT16S XOR 24 (its rows 2-3 and 4-5 are swapped against that). No
     * public source for it was found: assumed, console test booked. */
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
    loc_build();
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

/* ---- pixel position tables ----
 * For each format the position of every pixel of a page, as one 16-bit entry: bits 9-13 the block, bit 8 the
 * nibble (PSMT4), bits 0-7 the byte inside the block. They are filled with the layout code above (the column
 * orderings in k_col32/sub_word), so they hold exactly what that code gives; gs_mem_rd/wr and the rasteriser's
 * Surf (gs_draw.h) only look them up. Formats with the same kind and block order share a table. */
static uint16_t g_locbuf[8][16384];
static const uint16_t *g_loc[64];
static void loc_build(void) {
    const Fmt *seen[8]; int n = 0, psm;
    for (psm = 0; psm < 64; psm++) {
        const Fmt *f; int i, x, y;
        uint16_t *t = NULL;
        if (!g_valid[psm]) continue;
        f = &g_fmt[psm];
        for (i = 0; i < n; i++) if (seen[i]->kind == f->kind && seen[i]->tab == f->tab) { t = g_locbuf[i]; break; }
        if (!t) {
            t = g_locbuf[n]; seen[n++] = f;
            for (y = 0; y < f->ph; y++) for (x = 0; x < f->pw; x++) {
                int bx = x & (f->bwid - 1), by = y & (f->bhei - 1), w, sub, nib = 0, off;
                int blk = f->tab[(y >> f->bhei_sh << f->bcols_sh) + (x >> f->bwid_sh)];
                switch (f->kind) {
                case K32: off = ((by >> 1) * 16 + k_col32[by & 1][bx]) * 4; break;
                case K16: off = (((by >> 1) * 16 + k_col32[by & 1][bx & 7]) * 2 + (bx >> 3)) * 2; break;
                case K8: w = sub_word(bx, by, &sub); off = w * 4 + sub; break;
                default: w = sub_word(bx, by, &sub); off = w * 4 + (sub >> 1); nib = sub & 1; break;
                }
                t[(y << f->pw_sh) | x] = (uint16_t)((blk << 9) | (nib << 8) | off);
            }
        }
        g_loc[psm] = t;
    }
}

void gs_surf(Surf *s, int psm, uint32_t bp, int bw) {
    const Fmt *f;
    if (!g_init) mem_init();
    f = (psm >= 0 && psm < 64 && g_valid[psm]) ? &g_fmt[psm] : NULL;
    s->bp = bp;
    s->loc = f ? g_loc[psm] : NULL;
    if (!f) { s->pw_sh = s->ph_sh = 0; s->ppr = 1; return; }
    s->pw_sh = f->pw_sh; s->ph_sh = f->ph_sh;
    s->ppr = (bw * 64) >> f->pw_sh;      /* pages per row */
    if (s->ppr < 1) s->ppr = 1;
}

uint32_t gs_mem_rd(int psm, uint32_t bp, int bw, int x, int y) {
    Surf s;
    if (!g_gs_mem) return 0;
    gs_surf(&s, psm, bp, bw);
    return surf_rd(&s, psm, x < 0 ? 0 : x, y < 0 ? 0 : y);
}

void gs_mem_wr(int psm, uint32_t bp, int bw, int x, int y, uint32_t v) {
    Surf s;
    if (!g_gs_mem) return;
    gs_surf(&s, psm, bp, bw);
    surf_wr(&s, psm, x < 0 ? 0 : x, y < 0 ? 0 : y, v);
}

/* One pixel as 32-bit ABGR (CT32 word order: R in the low byte). 16-bit
 * pixels are expanded by shifting each 5-bit channel left by 3, the alpha
 * bit becomes 0x80 or 0; 24-bit pixels get alpha 0x80. bp is in 64-word
 * blocks (a frame buffer pointer FBP is 32 blocks). */
uint32_t gs_read_pixel(int psm, uint32_t bp, int bw, int x, int y) { gs_sync(); return gs_pixel(psm, bp, bw, x, y); }
uint32_t gs_pixel(int psm, uint32_t bp, int bw, int x, int y) {   /* without the wait */
    uint32_t v = gs_mem_rd(psm, bp, bw, x, y);
    switch (psm) {
    case GS_PSMCT24: case GS_PSMZ24: return 0x80000000u | v;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S:
        return ((v & 0x8000) ? 0x80000000u : 0) | ((v & 0x7C00) << 9) | ((v & 0x3E0) << 6) | ((v & 0x1F) << 3);
    default: return v;
    }
}

/* n pixels of one row starting at (x, y), each as gs_pixel gives it (no wait either). The formats a display uses (CT32, CT24, CT16, CT16S) work block by block:
 * the block is located once for the (up to 16) pixels of the row that fall in it. The other formats, and negative coordinates, take the per-pixel path, so the result is always the same. */
void gs_read_row(int psm, uint32_t bp, int bw, int x, int y, int n, uint32_t *out) {
    const Fmt *f; int i = 0;
    mem_init();
    f = (psm >= 0 && psm < 64) ? &g_fmt[psm] : NULL;
    if (!g_gs_mem || !f || !g_valid[psm] || x < 0 || y < 0 ||
        (psm != GS_PSMCT32 && psm != GS_PSMCT24 && psm != GS_PSMCT16 && psm != GS_PSMCT16S)) {
        for (; i < n; i++) out[i] = gs_pixel(psm, bp, bw, x + i, y);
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
    if (psm == GS_PSMCT32) return;     /* stored as it is read */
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

/* Host-to-local writes go through the destination surface and the position of the next pixel, worked out once and
 * then stepped (the same pixels as the division by the width gives). Rebuilt when a transfer register is written, after
 * a state load, and whenever the count is not where the step left it. */
static Surf g_tdst;
static int g_tdst_ok;
static uint32_t g_tpos_cnt = ~0u, g_tpos_x, g_tpos_y;

void gs_trx_reset(void) { memset(&T, 0, sizeof T); g_tdst_ok = 0; g_tpos_cnt = ~0u; }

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
    if (!g_tdst_ok) { gs_surf(&g_tdst, T.dpsm, T.dbp, T.dbw); g_tdst_ok = 1; }
    if (g_tpos_cnt != T.cnt) {
        g_tpos_x = T.rrw ? T.cnt % (uint32_t)T.rrw : 0; g_tpos_y = T.rrw ? T.cnt / (uint32_t)T.rrw : 0;
    }
    if (g_gs_mem) surf_wr(&g_tdst, T.dpsm, T.dsax + (int)g_tpos_x, T.dsay + (int)g_tpos_y, raw);   /* as gs_mem_wr (never negative) */
    g_tpos_cnt = ++T.cnt;
    if (T.rrw && ++g_tpos_x >= (uint32_t)T.rrw) { g_tpos_x = 0; g_tpos_y++; }   /* width 0 (TRXREG rewritten mid-transfer): stays at 0,0 */
    if (T.cnt >= T.total) T.mode = 0;
}

void gs_exec_hwreg(uint64_t v) {
    int i, n;
    if (T.mode != 1) return;
    gs_bands_trx_write();
    n = psm_bytes(T.dpsm);
    if ((n == 4 || n == 2) && T.partn == 0) {   /* whole pixels in the doubleword: what the byte loop below gives */
        for (i = 0; i < 64 && T.mode == 1; i += n * 8) trx_put((uint32_t)(v >> i) & (n == 4 ? 0xFFFFFFFFu : 0xFFFFu));
        return;
    }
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
    gs_sync();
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
    g_tdst_ok = 0; g_tpos_cnt = ~0u;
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
        if ((v & 3) == 0) gs_bands_trx_begin(0, T.dpsm, T.dbp, T.dbw, T.dsax, T.dsay, T.dsax + T.rrw - 1, T.dsay + T.rrh - 1);
        else gs_bands_trx_begin((int)(v & 3), 0, 0, 0, 0, 0, 0, 0);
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
    gs_sync();
    mem_init();
    if (!g_gs_mem && (g_gs_mem = _aligned_malloc(GS_MEM_SIZE, 64)) != NULL) memset(g_gs_mem, 0, GS_MEM_SIZE);
    if (g_gs_mem) memset(g_gs_mem, 0, GS_MEM_SIZE);
    gs_trx_reset();
    gs_draw_reset();
}

/* save states: local memory and the image transfer in progress (the caller has drained the worker with gs_sync;
 * the layout tables are built from constants and not stored) */
void gs_mem_state(StIO *s) {
    mem_init();
    if (!g_gs_mem && (g_gs_mem = _aligned_malloc(GS_MEM_SIZE, 64)) != NULL) memset(g_gs_mem, 0, GS_MEM_SIZE);
    if (!g_gs_mem) { st_fail(s, "out of memory"); return; }
    st_io(s, g_gs_mem, GS_MEM_SIZE);
    ST(s, T);
    if (st_loading(s)) { g_tdst_ok = 0; g_tpos_cnt = ~0u; }
}
