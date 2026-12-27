/* GS drawing: the general registers and the software rasteriser (the
 * reference renderer). Points, lines, triangles, sprites; flat and Gouraud;
 * textures with CLUT, clamp modes, nearest/bilinear, basic mipmaps; fog; alpha
 * test, destination alpha test, depth test; alpha blending; dithering; write
 * masks. Source: ps2tek "GS" (public); written fresh, see docs/SOURCES.md
 * and docs/ps2-hardware.md for what is exact and what is approximate. */
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <immintrin.h>
#include "ps2_hw.h"
#include "gs_draw.h"
#include "ps2_state.h"

typedef struct { int32_t x, y; uint32_t z; int r, g, b, a, f; float s, t, q; int u, v; } Vtx;

static struct {
    uint64_t prim, prmode, prmodecont, rgbaq, st, uv, fog;
    uint64_t tex0[2], tex1[2], clamp[2], xyoff[2], mip1[2], mip2[2], scissor[2];
    uint64_t alpha[2], test[2], fba[2], frame[2], zbuf[2];
    uint64_t texclut, texa, fogcol, dimx, dthe, colclamp, pabe, scanmsk;
    Vtx q[3]; int nq;
    uint32_t cbp0, cbp1;
} S;

static uint32_t g_clut[512];     /* raw CLUT entries (16-bit or 32-bit as loaded) */
static uint32_t g_clut_gen = 1;  /* changes whenever g_clut does (the expanded copy below is rebuilt when it is out of date) */

/* the band threads ("several drawing threads" below) */
static int g_nb;                 /* how many; 0 = the dispatching thread draws everything itself */
static int g_dirty = 1;         /* a register the set-up depends on changed since the last set-up block */
static uint64_t g_min_done;     /* the least band thread's progress, as last seen (dispatching thread only) */
static void bands_wait(uint64_t target);
static void bands_mem_read(int psm, uint32_t bp, int bw, int x0, int y0, int x1, int y1);
static void bands_state_loaded(void);

void gs_draw_reset(void) {
    memset(&S, 0, sizeof S);
    S.rgbaq = 0x3F80000000000000ull;     /* Q = 1.0 */
    S.prmodecont = 1;                    /* PRIM supplies the attributes (the state after console start-up) */
    memset(g_clut, 0, sizeof g_clut);
    g_clut_gen++;
    g_dirty = 1;
}

/* ---- CLUT loading (TEX0 / TEX2 with CLD) ---- */
static int psm_indexed(int psm) {
    return psm == GS_PSMT8 || psm == GS_PSMT4 || psm == GS_PSMT8H || psm == GS_PSMT4HL || psm == GS_PSMT4HH;
}
static inline int swap34(int e) { return (e & ~0x18) | ((e & 8) << 1) | ((e & 0x10) >> 1); }

/* CSM1 palettes lie at CBP as a picture 16 pixels wide in which entries 8-15 of each 32 are in the row below entries 0-7
 * (swap34), in every palette format: 16x16 for an 8-bit texture, 8x2 for a 4-bit one (gsKit gsTexture.c uploads them so,
 * whatever the palette's format; a test disc's 16-bit palettes are stored so). With a CSA of not 0 a 4-bit texture's
 * palette is read where that entry of the 16 wide picture lies, not at CBP itself: assumed, console test booked. */
static void clut_load(uint64_t t0) {
    int psm = (int)((t0 >> 20) & 63), cld = (int)((t0 >> 61) & 7);
    uint32_t cbp = (uint32_t)((t0 >> 37) & 0x3FFF);
    int cpsm = (int)((t0 >> 51) & 15), csm = (int)((t0 >> 55) & 1), csa = (int)((t0 >> 56) & 31);
    int is8, i, n, is32;
    if (!psm_indexed(psm) || cld == 0) return;
    switch (cld) {
    case 2: S.cbp0 = cbp; break;
    case 3: S.cbp1 = cbp; break;
    case 4: if (cbp == S.cbp0) return; S.cbp0 = cbp; break;
    case 5: if (cbp == S.cbp1) return; S.cbp1 = cbp; break;
    default: break;
    }
    is8 = (psm == GS_PSMT8 || psm == GS_PSMT8H);
    n = is8 ? 256 : 16;
    is32 = (cpsm == 0 || cpsm == 1);
    if (g_nb) {                 /* the entries below come from local memory: the drawing before this must be in it */
        if (csm == 0) bands_mem_read(is32 ? GS_PSMCT32 : (cpsm == 0xA ? GS_PSMCT16S : GS_PSMCT16), cbp, 1, 0, 0, 15, 31);
        else {
            int cbw = (int)(S.texclut & 63), cou = (int)((S.texclut >> 6) & 63), cov = (int)((S.texclut >> 12) & 0x3FF);
            bands_mem_read(GS_PSMCT16, cbp, cbw, cou * 16, cov, cou * 16 + n - 1, cov);
        }
    }
    {   /* the layout is set up once for all the entries; the CLUT only counts as changed when an entry differs */
        Surf cs;
        int changed = 0, cbw = (int)(S.texclut & 63), cou = (int)((S.texclut >> 6) & 63), cov = (int)((S.texclut >> 12) & 0x3FF);
        int rpsm = csm == 0 ? (is32 ? GS_PSMCT32 : (cpsm == 0xA ? GS_PSMCT16S : GS_PSMCT16)) : GS_PSMCT16;
        gs_surf(&cs, rpsm, cbp, csm == 0 ? 1 : cbw);
        for (i = 0; i < n; i++) {
            int dst = is8 ? i : ((csa & (is32 ? 15 : 31)) * 16 + i), x, y;
            uint32_t raw;
            if (csm == 0) { int e = swap34(dst); x = e & 15; y = e >> 4; } else { x = cou * 16 + i; y = cov; }
            raw = g_gs_mem ? surf_rd(&cs, rpsm, x, y) : 0;   /* what gs_mem_rd gives (x and y are not negative) */
            if (g_clut[dst & 511] != raw) { g_clut[dst & 511] = raw; changed = 1; }
        }
        if (changed) { g_clut_gen++; g_dirty = 1; }
    }
}

/* ---- textures ---- */
typedef struct {
    int psm, tw, th, tcc, tfx, cpsm, csa;
    int wms, wmt, minu, maxu, minv, maxv;
    int lcm, mxl, mmag, mmin, l, k;
    uint32_t mbp[7]; int mbw[7];
    int ta0, ta1, aem;
    int indexed, csaoff;            /* a CLUT texture; the CLUT offset added to a 4-bit index */
    int w[7], h[7];                 /* size of each mip level */
    Surf ms[7];                     /* where each level is */
    const uint32_t *clutx;          /* the CLUT entries this texture's indices reach, as RGBA words (g_clx): entry csaoff + i at i */
    const uint8_t *mem;             /* where the texels are read: local memory, or a copy of it (bands_dispatch) */
} Tex;

static __forceinline uint32_t expand_px(const Tex *t, int fam, uint32_t raw);

/* The CLUT entries a texture's indices reach (256 from 0 for an 8-bit index, 16 from the CSA offset for a 4-bit one)
 * with the stored entries already turned into RGBA (expand_px below), so a CLUT texel is one lookup. They depend on
 * the CLUT contents, its pixel format, TEXA and that range; they are rebuilt when any of them changed. With band
 * threads each rebuild goes into the next of several copies (commands still being drawn keep pointing at theirs);
 * a copy is reused once the last command that used it is done. A copy is only made with a new set-up block, so with
 * more copies than set-up blocks (SB_N) the set-up block ring has always waited for that already. */
#define CLX_N 2048
static uint32_t g_clx[CLX_N][256];
static uint64_t g_clx_use[CLX_N];  /* the last command that reads each copy */
static int g_clx_cur;
static uint32_t g_clutx_gen;
static uint64_t g_clutx_key;

static void tex_setup(Tex *t, int c) {
    uint64_t t0 = S.tex0[c], t1 = S.tex1[c], cl = S.clamp[c];
    int i;
    memset(t, 0, sizeof *t);
    t->psm = (int)((t0 >> 20) & 63);
    t->tw = (int)((t0 >> 26) & 15); if (t->tw > 10) t->tw = 10;
    t->th = (int)((t0 >> 30) & 15); if (t->th > 10) t->th = 10;
    t->tcc = (int)((t0 >> 34) & 1); t->tfx = (int)((t0 >> 35) & 3);
    t->cpsm = (int)((t0 >> 51) & 15); t->csa = (int)((t0 >> 56) & 31);
    t->wms = (int)(cl & 3); t->wmt = (int)((cl >> 2) & 3);
    t->minu = (int)((cl >> 4) & 0x3FF); t->maxu = (int)((cl >> 14) & 0x3FF);
    t->minv = (int)((cl >> 24) & 0x3FF); t->maxv = (int)((cl >> 34) & 0x3FF);
    t->lcm = (int)(t1 & 1); t->mxl = (int)((t1 >> 2) & 7); t->mmag = (int)((t1 >> 5) & 1);
    t->mmin = (int)((t1 >> 6) & 7); t->l = (int)((t1 >> 19) & 3);
    t->k = (int)((int32_t)((uint32_t)((t1 >> 32) & 0xFFF) << 20) >> 20);
    if (t->mxl > 6) t->mxl = 6;
    t->mbp[0] = (uint32_t)(t0 & 0x3FFF); t->mbw[0] = (int)((t0 >> 14) & 63);
    for (i = 0; i < 3; i++) {
        t->mbp[1 + i] = (uint32_t)((S.mip1[c] >> (i * 20)) & 0x3FFF);
        t->mbw[1 + i] = (int)((S.mip1[c] >> (14 + i * 20)) & 63);
        t->mbp[4 + i] = (uint32_t)((S.mip2[c] >> (i * 20)) & 0x3FFF);
        t->mbw[4 + i] = (int)((S.mip2[c] >> (14 + i * 20)) & 63);
    }
    if ((t1 >> 9) & 1) {
        /* MTBA (TEX1 bit 9, ps2tek: "automatic calculation of mipmap levels 1-3"): levels 1-3 lie one after another
         * straight after level 0 instead of where MIPTBP1 says. The public PCSX2 GS discussion #5604 (test programs
         * posted there): the texture is taken as square at its width (TW), TBW as (1 << TW) / 64, each level starts at
         * the previous one's base plus its size in whole blocks (128x128 CT32 at 0: 256, 320, 336, widths 1, 1, 1;
         * 32x32 T4: +2, +1, +1 blocks); depth formats do not use it; a 1024-wide texture does not work with it (taken
         * as MIPTBP1 staying in use: assumed). Formats stored in 32-bit pixels (T8H, T4HL, T4HH) take 32 bits a
         * texel (assumed). */
        int bits = t->psm == GS_PSMT4 ? 4 : t->psm == GS_PSMT8 ? 8 : (t->psm == GS_PSMCT16 || t->psm == GS_PSMCT16S) ? 16 : 32;
        if ((t->psm & 0x30) != 0x30 && t->tw < 10) {
            int w = 1 << t->tw;
            uint32_t bp = t->mbp[0];
            for (i = 1; i <= 3; i++) {
                bp += (uint32_t)(((int64_t)w * w * bits / 8 + 255) / 256);
                w = w > 1 ? w >> 1 : 1;
                t->mbp[i] = bp & 0x3FFF; t->mbw[i] = w >= 64 ? w / 64 : 1;
            }
        }
    }
    t->ta0 = (int)(S.texa & 255); t->aem = (int)((S.texa >> 15) & 1); t->ta1 = (int)((S.texa >> 32) & 255);
    t->indexed = psm_indexed(t->psm);
    t->mem = g_gs_mem;
    {
        int is32 = (t->cpsm == 0 || t->cpsm == 1);
        t->csaoff = (t->psm == GS_PSMT4 || t->psm == GS_PSMT4HL || t->psm == GS_PSMT4HH) ? (t->csa & (is32 ? 15 : 31)) * 16 : 0;
        for (i = 0; i < 7; i++) {   /* the levels a mipmapped texture can use; without mipmaps only level 0 is ever read */
            if (i > 0 && t->mmin < 2) break;
            t->w[i] = (1 << t->tw) >> i; if (t->w[i] < 1) t->w[i] = 1;
            t->h[i] = (1 << t->th) >> i; if (t->h[i] < 1) t->h[i] = 1;
            gs_surf(&t->ms[i], t->psm, t->mbp[i], t->mbw[i]);
        }
        if (t->indexed) {
            int is8 = t->psm == GS_PSMT8 || t->psm == GS_PSMT8H, lo = is8 ? 0 : t->csaoff, n = is8 ? 256 : 16;
            uint64_t key = (uint64_t)(t->cpsm == 1 ? 1 : is32 ? 0 : 2) | ((uint64_t)t->ta0 << 2) | ((uint64_t)t->ta1 << 10) | ((uint64_t)t->aem << 18) | (1ull << 19) |
                           ((uint64_t)lo << 20) | ((uint64_t)is8 << 29);
            if (g_clutx_gen != g_clut_gen || g_clutx_key != key) {
                int fam = is32 ? (t->cpsm == 1 ? GS_PSMCT24 : GS_PSMCT32) : GS_PSMCT16;
                if (g_nb) {
                    g_clx_cur = (g_clx_cur + 1) & (CLX_N - 1);
                    if (g_clx_use[g_clx_cur] > g_min_done) bands_wait(g_clx_use[g_clx_cur]);
                }
                for (i = 0; i < n; i++) g_clx[g_clx_cur][i] = expand_px(t, fam, g_clut[lo + i]);
                g_clutx_gen = g_clut_gen; g_clutx_key = key;
            }
            t->clutx = g_clx[g_clx_cur];
        }
    }
}

static __forceinline int wrap_coord(int i, int size, int mode, int mn, int mx) {
    switch (mode) {
    case 0: return i & (size - 1);
    case 1: return i < 0 ? 0 : (i >= size ? size - 1 : i);
    case 2: return i < mn ? mn : (i > mx ? mx : i);
    default: return (i & mn) | mx;
    }
}

/* floor of a double as an int, with what (int)floor(x) gives for every input (an out-of-range or NaN value
 * becomes INT_MIN); two compares instead of a library call */
static inline int ifloor(double x) {
    int i = (int)x;
    return (x < (double)i && i != INT_MIN) ? i - 1 : i;
}

/* stored colour -> RGBA (R in the low byte) with the TEXA alpha rules */
static __forceinline uint32_t expand_px(const Tex *t, int fam, uint32_t raw) {
    switch (fam) {
    case GS_PSMCT24: case GS_PSMZ24:
        return (raw & 0xFFFFFF) | ((uint32_t)((t->aem && (raw & 0xFFFFFF) == 0) ? 0 : t->ta0) << 24);
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S:
        return ((raw & 31) << 3) | (((raw >> 5) & 31) << 11) | (((raw >> 10) & 31) << 19) |
               ((uint32_t)((t->aem && (raw & 0x7FFF) == 0) ? 0 : ((raw & 0x8000) ? t->ta1 : t->ta0)) << 24);
    default:
        return raw;
    }
}

/* one texel of a mip level as RGBA (what the old texel() gave in o[0..3]) */
/* a texel at coordinates already wrapped */
static __forceinline uint32_t texel_at(const Tex *t, int lvl, int iu, int iv) {
    uint32_t raw = surf_rd_in(t->mem, &t->ms[lvl], t->psm, iu, iv);
    if (t->indexed) return t->clutx[raw];   /* (raw + csaoff) & 511 of the whole CLUT: raw is below 16 or 256, csaoff at most 496 */
    return expand_px(t, t->psm, raw);
}
static __forceinline uint32_t texel_px(const Tex *t, int lvl, int iu, int iv) {
    return texel_at(t, lvl, wrap_coord(iu, t->w[lvl], t->wms, t->minu, t->maxu), wrap_coord(iv, t->h[lvl], t->wmt, t->minv, t->maxv));
}

static inline void unpack_px(uint32_t p, int o[4]) { o[0] = p & 255; o[1] = (p >> 8) & 255; o[2] = (p >> 16) & 255; o[3] = (int)(p >> 24); }

/* The bilinear sum of sample_level, (a*(16-wu)*(16-wv) + b*wu*(16-wv) + c*(16-wu)*wv + d*wu*wv) >> 8 per channel, for
 * weights 0-15. Each product is at most 255 * 256, and so is the sum of the four (the weights add up to 256), so
 * unsigned 16-bit lanes hold every product and partial sum exactly: the same values as the int sums. */
static __forceinline void bilerp(uint32_t a, uint32_t b, uint32_t c, uint32_t d, int wu, int wv, int o[4]) {
    __m128i t = _mm_set_epi32((int)d, (int)c, (int)b, (int)a), z = _mm_setzero_si128();
    short wa = (short)((16 - wu) * (16 - wv)), wb = (short)(wu * (16 - wv)), wc = (short)((16 - wu) * wv), wd = (short)(wu * wv);
    __m128i s = _mm_add_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(t, z), _mm_set_epi16(wb, wb, wb, wb, wa, wa, wa, wa)),
                              _mm_mullo_epi16(_mm_unpackhi_epi8(t, z), _mm_set_epi16(wd, wd, wd, wd, wc, wc, wc, wc)));
    s = _mm_srli_epi16(_mm_add_epi16(s, _mm_srli_si128(s, 8)), 8);
    unpack_px((uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(s, s)), o);
}
/* the same with any weights (out of 0-15 only for huge or NaN coordinates): the int sums themselves */
static __forceinline void bilerp_any(uint32_t pa, uint32_t pb, uint32_t pc, uint32_t pd, int wu, int wv, int o[4]) {
    int a[4], b[4], cc[4], d[4], c;
    if ((unsigned)wu < 16u && (unsigned)wv < 16u) { bilerp(pa, pb, pc, pd, wu, wv, o); return; }
    unpack_px(pa, a); unpack_px(pb, b); unpack_px(pc, cc); unpack_px(pd, d);
    for (c = 0; c < 4; c++)
        o[c] = (a[c] * (16 - wu) * (16 - wv) + b[c] * wu * (16 - wv) + cc[c] * (16 - wu) * wv + d[c] * wu * wv) >> 8;
}

/* texel_at for a texture format known at the call (PSM; -1 any): the same read, with the page shape and the access
 * width of that format as constants (gs_mem.c's K32 64x32, K16 64x64, K8 128x64, K4 128x128 pixel pages) */
#define TPW(P) ((P) == GS_PSMT8 || (P) == GS_PSMT4 ? 7 : 6)
#define TPH(P) ((P) == GS_PSMT4 ? 7 : ((P) == GS_PSMT8 || (P) == GS_PSMCT16 || (P) == GS_PSMCT16S || (P) == GS_PSMZ16 || (P) == GS_PSMZ16S) ? 6 : 5)
static __forceinline uint32_t texel_k(const Tex *t, int lvl, int iu, int iv, int PSM) {
    const Surf *s = &t->ms[lvl];
    uint32_t raw;
    if (PSM < 0) return texel_at(t, lvl, iu, iv);
    raw = surf_rd_at(t->mem, s, PSM, s->loc ? surf_off_sh(s, iu, iv, TPW(PSM), TPH(PSM)) : 0);
    if (PSM == GS_PSMT8 || PSM == GS_PSMT4 || PSM == GS_PSMT8H || PSM == GS_PSMT4HL || PSM == GS_PSMT4HH) return t->clutx[raw];
    return expand_px(t, PSM, raw);
}

/* ifloor of two values at once, and (int)((x - ifloor(x)) * 16.0) of each: the same conversions (cvttpd truncates as
 * cvttsd2si does, out of range or NaN giving INT_MIN; the compare is ifloor's) */
static __forceinline void ifloor2_frac16(double u, double v, int *iu, int *iv, int *wu, int *wv) {
    const __m128d x = _mm_set_pd(v, u);
    __m128i i = _mm_cvttpd_epi32(x), w;
    const __m128i lt = _mm_shuffle_epi32(_mm_castpd_si128(_mm_cmplt_pd(x, _mm_cvtepi32_pd(i))), 0x08);
    i = _mm_add_epi32(i, _mm_andnot_si128(_mm_cmpeq_epi32(i, _mm_set1_epi32(INT_MIN)), lt));   /* - 1 where x < i, i not INT_MIN */
    w = _mm_cvttpd_epi32(_mm_mul_pd(_mm_sub_pd(x, _mm_cvtepi32_pd(i)), _mm_set1_pd(16.0)));
    *iu = _mm_cvtsi128_si32(i); *iv = _mm_cvtsi128_si32(_mm_shuffle_epi32(i, 1));
    *wu = _mm_cvtsi128_si32(w); *wv = _mm_cvtsi128_si32(_mm_shuffle_epi32(w, 1));
}

/* the texels u0..u1 of texel row v as texel_at gives them (u, v already wrapped): the row's part of each address once */
static __forceinline void texel_row_k(const Tex *t, int lvl, int v, int u0, int u1, uint32_t *__restrict o, int PSM) {
    const Surf *s = &t->ms[lvl];
    const uint8_t *const mem = t->mem;
    const uint32_t *const cl = t->clutx;
    const int pw = TPW(PSM), ph = TPH(PSM), idx = PSM == GS_PSMT8 || PSM == GS_PSMT4;
    const uint16_t *const l = s->loc + ((v & ((1 << ph) - 1)) << pw);
    const uint32_t pg = s->bp + (uint32_t)((v >> ph) * s->ppr) * 32;
    int u;
    for (u = u0; u <= u1; u++) {
        const uint32_t e = l[u & ((1 << pw) - 1)], a = (((pg + (uint32_t)(u >> pw) * 32 + (e >> 9)) & 0x3FFF) << 8) + (e & 255);
        const uint32_t raw = surf_rd_at(mem, s, PSM, a | ((e & 256) << 15));
        *o++ = idx ? cl[raw] : expand_px(t, PSM, raw);
    }
}
static void texel_row(const Tex *t, int lvl, int v, int u0, int u1, uint32_t *o) {
    switch (t->psm) {
    case GS_PSMCT32: texel_row_k(t, lvl, v, u0, u1, o, GS_PSMCT32); break;
    case GS_PSMCT24: texel_row_k(t, lvl, v, u0, u1, o, GS_PSMCT24); break;
    case GS_PSMCT16: texel_row_k(t, lvl, v, u0, u1, o, GS_PSMCT16); break;
    case GS_PSMT8: texel_row_k(t, lvl, v, u0, u1, o, GS_PSMT8); break;
    case GS_PSMT4: texel_row_k(t, lvl, v, u0, u1, o, GS_PSMT4); break;
    default: for (; u0 <= u1; u0++) *o++ = texel_at(t, lvl, u0, v); break;
    }
}

static __forceinline void sample_level_k(const Tex *t, int lvl, double u, double v, int bilinear, int o[4], int PSM) {
    if (lvl) { double sc = 1.0 / (double)(1 << lvl); u *= sc; v *= sc; }   /* level 0: sc is 1.0, multiplying changes nothing */
    if (!bilinear) {
        unpack_px(texel_k(t, lvl, wrap_coord(ifloor(u), t->w[lvl], t->wms, t->minu, t->maxu), wrap_coord(ifloor(v), t->h[lvl], t->wmt, t->minv, t->maxv), PSM), o);
    } else {
        int iu, iv, wu, wv;
        ifloor2_frac16(u - 0.5, v - 0.5, &iu, &iv, &wu, &wv);
        {   /* each of the two columns and two rows is wrapped once for the four texels (the same coordinates) */
            int u0 = wrap_coord(iu, t->w[lvl], t->wms, t->minu, t->maxu), u1 = wrap_coord(iu + 1, t->w[lvl], t->wms, t->minu, t->maxu);
            int v0 = wrap_coord(iv, t->h[lvl], t->wmt, t->minv, t->maxv), v1 = wrap_coord(iv + 1, t->h[lvl], t->wmt, t->minv, t->maxv);
            bilerp_any(texel_k(t, lvl, u0, v0, PSM), texel_k(t, lvl, u1, v0, PSM), texel_k(t, lvl, u0, v1, PSM), texel_k(t, lvl, u1, v1, PSM), wu, wv, o);
        }
    }
}

static __forceinline int tex_pick(const Tex *t, double q, int *lvl, int *bil, int *fr) {
    double lod;
    int mmin = t->mmin, l;
    /* With no mipmapping the level is always 0, and the minification and magnification filters are the same
     * kind, the LOD below cannot change the result, so the log2 is skipped. */
    if (mmin < 2 && (mmin == 1) == t->mmag) { *lvl = 0; *bil = t->mmag; return 1; }
    if (t->lcm) lod = t->k / 16.0;
    else if (q == 1.0) lod = t->k / 16.0;   /* log2(1) is 0, so this is exactly what the line below gives (every ST-less and most sprite fragments) */
    else lod = (q != 0.0 ? -log2(fabs(q)) * (double)(1 << t->l) : 0.0) + t->k / 16.0;
    if (!(lod >= 0.0)) { *lvl = 0; *bil = t->mmag; return 1; }   /* negative or NaN (a Q of NaN made (int)lod negative and indexed outside the mip tables) */
    if (mmin < 2) { *lvl = 0; *bil = mmin == 1; return 1; }
    l = lod >= 7.0 ? 7 : (int)lod;
    if (l >= t->mxl) { *lvl = t->mxl; *bil = mmin >= 4; return 1; }
    /* the *_MIPMAP_NEAREST filters (2, 4) take the level by truncating the LOD; whether the console rounds instead (the
     * OpenGL rule of the same-named filters) is not in any GS documentation in reach: console test booked */
    if (mmin == 2 || mmin == 4) { *lvl = l; *bil = mmin == 4; return 1; }
    *lvl = l; *bil = mmin == 5; *fr = (int)((lod - l) * 16.0);
    return 2;
}

static __forceinline void tex_sample_k(const Tex *t, double u, double v, double q, int o[4], int PSM) {
    int lvl, bil, fr = 0;
    if (tex_pick(t, q, &lvl, &bil, &fr) == 1) { sample_level_k(t, lvl, u, v, bil, o, PSM); return; }
    {
        int a[4], b[4], c;
        sample_level_k(t, lvl, u, v, bil, a, PSM);
        sample_level_k(t, lvl + 1, u, v, bil, b, PSM);
        for (c = 0; c < 4; c++) o[c] = (a[c] * (16 - fr) + b[c] * fr) >> 4;
    }
}
/* compiled per texture format */
static void tex_sample(const Tex *t, double u, double v, double q, int o[4]) {
    switch (t->psm) {
    case GS_PSMCT32: tex_sample_k(t, u, v, q, o, GS_PSMCT32); break;
    case GS_PSMCT24: tex_sample_k(t, u, v, q, o, GS_PSMCT24); break;
    case GS_PSMCT16: tex_sample_k(t, u, v, q, o, GS_PSMCT16); break;
    case GS_PSMCT16S: tex_sample_k(t, u, v, q, o, GS_PSMCT16S); break;
    case GS_PSMT8: tex_sample_k(t, u, v, q, o, GS_PSMT8); break;
    case GS_PSMT4: tex_sample_k(t, u, v, q, o, GS_PSMT4); break;
    case GS_PSMT8H: tex_sample_k(t, u, v, q, o, GS_PSMT8H); break;
    case GS_PSMT4HL: tex_sample_k(t, u, v, q, o, GS_PSMT4HL); break;
    case GS_PSMT4HH: tex_sample_k(t, u, v, q, o, GS_PSMT4HH); break;
    default: tex_sample_k(t, u, v, q, o, -1); break;
    }
}

/* The columns of a sprite for spr_hrow_y, padded by eight on either side with the first and the last one (u0, u1, w), and
 * per group x & ~7 .. x | 7 where its texels lie in a row of the decoded box: from b0 (u0) and b1 (u1) on, eight texels
 * and the lanes i0, i1 to take from them (in the order 0 1 4 5 2 3 6 7), or b0 < 0 when a group's texels spread wider. */
typedef struct {
    __m256i i0[257], i1[257];
    uint64_t w[2048 + 16];          /* 16 - wu and wu, four times, as bytes */
    int u0[2048 + 16], u1[2048 + 16], b0[257], b1[257];
} ColY;

/* A sprite's texture lookups worked out once per column and once per row (draw_sprite): a sprite samples one mip level
 * with one filter (its Q is the second vertex's), and its U depends only on the column and its V only on the row, so
 * the wrapped texel columns u0/u1 and weight wu of sample_level are the same down a column, v0/v1/wv along a row. The
 * texels come from local memory (texel_at) or from a decoded copy of the box they lie in (tc, made by the band thread
 * that draws the rows, see draw_sprite); with the copy u0/u1 are offsets into a row of it and v0/v1 offsets of rows. */
typedef struct {
    const int *u0, *u1;             /* per column (index x - x0) */
    const __m128i *wq;              /* per column: 16 - wu in the low four 16-bit lanes, wu in the high four */
    int v0, v1;                     /* the current row */
    __m128i wv0, wv1;               /* the current row: 16 - wv and wv in every lane */
    int lvl, bil;
    const uint32_t *tc;             /* the decoded box, or NULL */
    __m128i col;                    /* the sprite's colour: R, G, B, A in the low four 16-bit lanes (for frag's spm 3) */
    const uint16_t *fl, *zl;        /* for spm 3 and 4, the current row: its line of the frame and depth layout tables */
    uint32_t fpg, zpg;              /* and the block number of its first page (row_off) */
    const uint32_t *fl32, *zl32;    /* for spr_row_v: the same lines of the 32-bit tables (loc32) */
    uint32_t *wb;                   /* for spr_row_v: the row's texture colours (per column) */
    __m128i *hb[2]; int hk[2];      /* spr_hrow's last two texel rows and their offsets (-1: none) */
    const ColY *cy;                 /* for spr_row_avx2: the columns' set-up */
    int a0skip;                     /* a texel alpha of 0 changes nothing (spr_row_avx2) */
    uint64_t hn[2][5];              /* spr_hrow_y: per group of eight pixels of hb's rows, some texel's alpha is not 0 */
} SprTex;

/* surf_off_sh for a pixel of a row whose line of the layout table (l) and first page's block number (pg: the base plus
 * the row's pages above it times 32) are worked out already, for formats with 64-pixel-wide pages and no nibble bit
 * (every frame and depth format): the page part of the sum is split into the row's and the column's, the same total
 * modulo 2^32 before the mask, and bit 8 of the entry (the PSMT4 nibble) is 0, so its term is 0. */
static __forceinline uint32_t row_off(const uint16_t *l, uint32_t pg, int x) {
    uint32_t e = l[x & 63];
    return (((pg + (uint32_t)(x >> 6) * 32 + (e >> 9)) & 0x3FFF) << 8) | (e & 255);
}
/* the row's part of it (s->loc not NULL) */
static __forceinline void row_base(const Surf *s, int y, const uint16_t **l, uint32_t *pg) {
    *l = s->loc + ((y & ((1 << s->ph_sh) - 1)) << s->pw_sh);
    *pg = s->bp + (uint32_t)((y >> s->ph_sh) * s->ppr) * 32;
}

/* The texel a sprite fragment reads, as sample_level gives it, as RGBA: mode 1 from local memory, mode 2 from the
 * decoded box. The weights are 0-15 (draw_sprite checks), so the bilinear sum is bilerp's, with the column's and the
 * row's factors multiplied together first (at most 256, and ready before the texels are): a*(16-wu)*(16-wv) is at most
 * 65280, so every product and partial sum is exact in unsigned 16-bit lanes, and the sum is the same. */
static __forceinline __m128i spr_sample_v(const Tex *t, const SprTex *sp, int mode, int k) {
#define SPR_TX(U, V) (mode == 2 ? sp->tc[(V) + (U)] : texel_at(t, sp->lvl, (U), (V)))
    __m128i z = _mm_setzero_si128();
    if (!sp->bil) return _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)SPR_TX(sp->u0[k], sp->v0)), z);
    {
        __m128i w = sp->wq[k], s;
        __m128i ab = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128((int)SPR_TX(sp->u0[k], sp->v0)), _mm_cvtsi32_si128((int)SPR_TX(sp->u1[k], sp->v0))), z);
        __m128i cd = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128((int)SPR_TX(sp->u0[k], sp->v1)), _mm_cvtsi32_si128((int)SPR_TX(sp->u1[k], sp->v1))), z);
        s = _mm_add_epi16(_mm_mullo_epi16(ab, _mm_mullo_epi16(w, sp->wv0)), _mm_mullo_epi16(cd, _mm_mullo_epi16(w, sp->wv1)));
        return _mm_srli_epi16(_mm_add_epi16(s, _mm_srli_si128(s, 8)), 8);
    }
#undef SPR_TX
}
/* the same texel packed (spr_sample_v gives it in the low four 16-bit lanes, each 0-255) */
static __forceinline uint32_t spr_sample(const Tex *t, const SprTex *sp, int mode, int k) {
    __m128i s = spr_sample_v(t, sp, mode, k);
    return (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(s, s));
}

/* ---- per-primitive state ---- */
typedef struct {
    int tme, fge, abe, fst, iip, ctx;
    int fpsm, fbw, zpsm, zmsk, zte, ztst, ate, atst, aref, afail, date, datm;
    uint32_t fbp, zbp, fbmsk, zmask;
    int sx0, sy0, sx1, sy1, aa, ab, ac, ad, afix, fba, dthe, clamp, pabe, scanmsk;
    int fogr, fogg, fogb;
    int zacc, wold;                 /* the depth buffer is read or written; frag reads the old frame pixel */
    int bsel;                       /* the blend's A, B and D selections as A * 9 + B * 3 + D (3, "0", counted as 2) */
    int vec, fbaor;                 /* frag's colour steps can run in vector lanes (spm 3 and 4); 0x80 with FBA */
    uint8_t acode[256];             /* with vec: what a fragment of each alpha writes (AC_ bits, acode_build) */
    const uint32_t *fl32, *zl32;    /* the frame and depth layout tables as 32-bit entries (loc32), or NULL */
    int dm[16];
    Surf fs, zs;                    /* the frame buffer and the depth buffer */
    Tex tx;
} Draw;

/* acode: the alpha test fails and drops the fragment, or writes no frame pixel, or only its RGB, or no depth (also
 * with ZMSK); the fragment is blended (ABE, and PABE lets it) */
#define AC_DROP 1
#define AC_NOFB 2
#define AC_RGB 4
#define AC_NOZ 8
#define AC_BLEND 16
static void acode_build(Draw *d);
static const uint32_t *loc32(const Surf *s);

static void draw_setup(Draw *d) {
    uint64_t at = (S.prmodecont & 1) ? S.prim : S.prmode;
    int c, i;
    d->iip = (int)((at >> 3) & 1); d->tme = (int)((at >> 4) & 1); d->fge = (int)((at >> 5) & 1);
    d->abe = (int)((at >> 6) & 1); d->fst = (int)((at >> 8) & 1); d->ctx = c = (int)((at >> 9) & 1);
    d->fbp = (uint32_t)(S.frame[c] & 0x1FF) * 32; d->fbw = (int)((S.frame[c] >> 16) & 63);
    d->fpsm = (int)((S.frame[c] >> 24) & 63); d->fbmsk = (uint32_t)(S.frame[c] >> 32);
    d->zbp = (uint32_t)(S.zbuf[c] & 0x1FF) * 32; d->zpsm = 0x30 | (int)((S.zbuf[c] >> 24) & 15);
    d->zmsk = (int)((S.zbuf[c] >> 32) & 1);
    d->zmask = d->zpsm == GS_PSMZ32 ? 0xFFFFFFFFu : (d->zpsm == GS_PSMZ24 ? 0xFFFFFFu : 0xFFFFu);
    {
        uint64_t t = S.test[c];
        d->ate = (int)(t & 1); d->atst = (int)((t >> 1) & 7); d->aref = (int)((t >> 4) & 255);
        d->afail = (int)((t >> 12) & 3); d->date = (int)((t >> 14) & 1); d->datm = (int)((t >> 15) & 1);
        d->zte = (int)((t >> 16) & 1); d->ztst = (int)((t >> 17) & 3);
    }
    d->sx0 = (int)(S.scissor[c] & 0x7FF); d->sx1 = (int)((S.scissor[c] >> 16) & 0x7FF);
    d->sy0 = (int)((S.scissor[c] >> 32) & 0x7FF); d->sy1 = (int)((S.scissor[c] >> 48) & 0x7FF);
    d->aa = (int)(S.alpha[c] & 3); d->ab = (int)((S.alpha[c] >> 2) & 3);
    d->ac = (int)((S.alpha[c] >> 4) & 3); d->ad = (int)((S.alpha[c] >> 6) & 3);
    d->afix = (int)((S.alpha[c] >> 32) & 255);
    d->bsel = (d->aa > 2 ? 2 : d->aa) * 9 + (d->ab > 2 ? 2 : d->ab) * 3 + (d->ad > 2 ? 2 : d->ad);
    d->fba = (int)(S.fba[c] & 1); d->dthe = (int)(S.dthe & 1); d->clamp = (int)(S.colclamp & 1);
    d->pabe = (int)(S.pabe & 1); d->scanmsk = (int)(S.scanmsk & 3);
    d->fogr = (int)(S.fogcol & 255); d->fogg = (int)((S.fogcol >> 8) & 255); d->fogb = (int)((S.fogcol >> 16) & 255);
    for (i = 0; i < 16; i++) { int n = (int)((S.dimx >> (i * 4)) & 7); d->dm[i] = n >= 4 ? n - 8 : n; }
    gs_surf(&d->fs, d->fpsm, d->fbp, d->fbw);
    gs_surf(&d->zs, d->zpsm, d->zbp, d->fbw);   /* the depth buffer shares the frame buffer's width */
    d->zacc = (d->zte && d->ztst >= 2) || !d->zmsk;
    d->wold = d->date || d->abe || d->fbmsk || (d->ate && d->afail == 3);
    if (d->tme) tex_setup(&d->tx, c);
    d->fbaor = d->fba ? 0x80 : 0;
    d->vec = d->tme && !d->fge && (d->fpsm == GS_PSMCT32 || d->fpsm == GS_PSMZ32);
    if (d->vec) acode_build(d);
    d->fl32 = loc32(&d->fs); d->zl32 = loc32(&d->zs);
}

/* ---- the pixel pipeline ---- */
static __forceinline void fb_decode(int psm, uint32_t raw, int o[4]) {
    switch (psm) {
    case GS_PSMCT24: case GS_PSMZ24:
        o[0] = raw & 255; o[1] = (raw >> 8) & 255; o[2] = (raw >> 16) & 255; o[3] = 0x80; break;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S:
        o[0] = (raw & 31) << 3; o[1] = ((raw >> 5) & 31) << 3; o[2] = ((raw >> 10) & 31) << 3;
        o[3] = (raw & 0x8000) ? 0x80 : 0; break;
    default:
        o[0] = raw & 255; o[1] = (raw >> 8) & 255; o[2] = (raw >> 16) & 255; o[3] = raw >> 24; break;
    }
}
static __forceinline uint32_t fb_encode(int psm, uint32_t m) {       /* m = ABGR8888 */
    switch (psm) {
    case GS_PSMCT24: case GS_PSMZ24: return m & 0xFFFFFF;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S:
        return ((m >> 3) & 31) | (((m >> 11) & 31) << 5) | (((m >> 19) & 31) << 10) | (((m >> 31) & 1) << 15);
    default: return m;
    }
}
static inline int clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

/* Format classes, so frag can be compiled for one frame and one depth format (its FK and ZK, constants at the call):
 * FK 1 CT32 or Z32, 2 CT24 or Z24, 3 CT16 or CT16S, 0 any (d->fpsm); ZK 1 the depth buffer is not touched (!zacc),
 * 2 Z32, 3 Z24, 4 Z16 or Z16S, 0 any (d->zpsm). The formats of a class take the same path through every step of frag
 * (the access width, fb_decode, fb_encode, the destination alpha bit, the dither, the depth mask) and have the same page
 * shape (64x32 pixels for the 32-bit ones, 64x64 for the 16-bit ones); only their layout table differs, and that comes
 * from the surface. So the class's first format stands for all of them. */
/* A layout table (Surf.loc) as 32-bit entries, block * 256 + byte: for an offset that is the entry plus the page part
 * shifted left 8, cut to 22 bits (row_off's sum; the nibble bit is 0 in every frame and depth layout). Built once per
 * table by the dispatching thread (draw_setup) and never changed; NULL when there is no room. */
static struct { const uint16_t *loc; uint32_t *t; } g_l32[16];
static const uint32_t *loc32(const Surf *s) {
    int i, j, n;
    uint32_t *t;
    if (!s->loc) return NULL;
    for (i = 0; i < 16 && g_l32[i].loc; i++) if (g_l32[i].loc == s->loc) return g_l32[i].t;
    if (i == 16) return NULL;
    n = 1 << (s->pw_sh + s->ph_sh);
    if (!(t = (uint32_t *)malloc((size_t)n * sizeof *t))) return NULL;
    for (j = 0; j < n; j++) t[j] = ((uint32_t)(s->loc[j] >> 9) << 8) | (s->loc[j] & 255u);
    g_l32[i].t = t; g_l32[i].loc = s->loc;
    return t;
}

static int fk_of(int psm) {
    switch (psm) {
    case GS_PSMCT32: case GS_PSMZ32: return 1;
    case GS_PSMCT24: case GS_PSMZ24: return 2;
    case GS_PSMCT16: case GS_PSMCT16S: return 3;
    default: return 0;
    }
}
static int zk_of(const Draw *d) {
    if (!d->zacc) return 1;
    switch (d->zpsm) {
    case GS_PSMZ32: return 2;
    case GS_PSMZ24: return 3;
    case GS_PSMZ16: case GS_PSMZ16S: return 4;
    default: return 0;
    }
}
#define FK_PSM(FK, d) ((FK) == 1 ? GS_PSMCT32 : (FK) == 2 ? GS_PSMCT24 : (FK) == 3 ? GS_PSMCT16 : (d)->fpsm)
#define ZK_PSM(ZK, d) ((ZK) == 2 ? GS_PSMZ32 : (ZK) == 3 ? GS_PSMZ24 : (ZK) == 4 ? GS_PSMZ16 : (d)->zpsm)

/* The tests that need the old frame pixel and the depth buffer: the destination alpha test and the depth test
 * (the frame pixel is read only when something uses it). *z is cut to the depth format's width. Returns 0 when
 * the fragment is dropped. fpsm and zpsm are the formats (FK_PSM, ZK_PSM), ZK the depth class. */
static __forceinline int frag_tests(const Draw *d, int fpsm, int zpsm, int ZK, uint32_t fo, uint32_t zo, uint32_t *z, int want_old, uint32_t *oldraw, int dest[4]) {
    if (want_old) {
        *oldraw = surf_rd_at(g_gs_mem, &d->fs, fpsm, fo);
        fb_decode(fpsm, *oldraw, dest);
    } else { *oldraw = 0; dest[0] = dest[1] = dest[2] = dest[3] = 0; }
    if (d->date && fpsm != GS_PSMCT24 && fpsm != GS_PSMZ24) {
        int bit = (fpsm == GS_PSMCT32 || fpsm == GS_PSMZ32) ? (int)((*oldraw >> 31) & 1) : (int)((*oldraw >> 15) & 1);
        if (bit != d->datm) return 0;
    }
    if (ZK == 1) return !(d->zte && d->ztst == 0);   /* no depth read (a test other than NEVER or ALWAYS would be one), no write */
    *z &= ZK == 2 ? 0xFFFFFFFFu : ZK == 3 ? 0xFFFFFFu : ZK == 4 ? 0xFFFFu : d->zmask;
    if (d->zte && d->ztst != 1) {           /* ALWAYS passes without looking at the old depth */
        uint32_t zold;
        if (d->ztst == 0) return 0;
        zold = surf_rd_at(g_gs_mem, &d->zs, zpsm, zo) & (ZK == 2 ? 0xFFFFFFFFu : ZK == 3 ? 0xFFFFFFu : ZK == 4 ? 0xFFFFu : d->zmask);
        if (d->ztst == 2 ? *z < zold : *z <= zold) return 0;
    }
    return 1;
}

/* the alpha test's comparison (TEST.ATST) */
static __forceinline int ate_pass(const Draw *d, int av) {
    switch (d->atst) {
    case 0: return 0;
    case 1: return 1;
    case 2: return av < d->aref;
    case 3: return av <= d->aref;
    case 4: return av == d->aref;
    case 5: return av >= d->aref;
    case 6: return av > d->aref;
    default: return av != d->aref;
    }
}

/* frag's alpha decisions for each fragment alpha, as frag takes them (ate_pass, AFAIL, PABE, ZMSK) */
static void acode_build(Draw *d) {
    int av;
    for (av = 0; av < 256; av++) {
        int c = 0;
        if (d->ate && !ate_pass(d, av)) {
            switch (d->afail) {
            case 0: c = AC_DROP; break;
            case 1: c = AC_NOZ; break;
            case 2: c = AC_NOFB; break;
            default: c = AC_NOZ | AC_RGB; break;
            }
        }
        if (d->abe && !(d->pabe && !(av & 0x80))) c |= AC_BLEND;
        if (d->zmsk) c |= AC_NOZ;
        d->acode[av] = (uint8_t)c;
    }
}

/* spm: 0 the texture is sampled from s, t, q, u, v; 1 or 2 from a sprite's per-column and per-row lookups (sp, column
 * k), mode 1 reading local memory and mode 2 the decoded box (spr_sample); 3 as 2, with the colour steps in vector
 * lanes (d->vec: a CT32 frame buffer, FK 1, and no fog); 4 as 3 for the blend (Cs - Cd) * C + Cd. FK, ZK: the format classes (fk_of, zk_of) or 0. nosc: x and y
 * are known to be inside the scissor. All constants at the call. */
static __forceinline void frag(const Draw *d, int x, int y, uint32_t z, int r, int g, int b, int a, int f,
                 double s, double t, double q, double u, double v, const SprTex *sp, int spm, int k, int FK, int ZK, int nosc) {
    int cv[3], av, c, pass_fb = 1, pass_z = 1, rgbonly = 0;
    int dest[4];
    const int fpsm = FK_PSM(FK, d), zpsm = ZK_PSM(ZK, d);
    uint32_t oldraw, fo, zo;
    if (!nosc && (x < d->sx0 || x > d->sx1 || y < d->sy0 || y > d->sy1)) return;
    if (d->scanmsk == 2 && !(y & 1)) return;
    if (d->scanmsk == 3 && (y & 1)) return;
    /* the pixel's place in the frame buffer, for the read and the write, and in the depth buffer */
    if (spm >= 3) { fo = row_off(sp->fl, sp->fpg, x); zo = ZK >= 2 ? row_off(sp->zl, sp->zpg, x) : 0; }   /* (FK 1; ZK 0 is not used) */
    else {
        fo = FK ? surf_off_sh(&d->fs, x, y, 6, FK == 3 ? 6 : 5) : surf_off0(&d->fs, x, y);
        zo = ZK == 1 ? 0 : ZK ? surf_off_sh(&d->zs, x, y, 6, ZK == 4 ? 6 : 5) : (d->zacc ? surf_off0(&d->zs, x, y) : 0);
    }
    /* The destination alpha and depth tests go first, also with an alpha test (the hardware runs them after it): they
     * only read, and a fragment either of them drops is dropped whatever the alpha test gives, so the order changes
     * nothing but the work spent on hidden fragments (no texture work). The old pixel is read when the destination
     * alpha test, blending, the frame mask or an RGB-only write (a failed alpha test with AFAIL 3) can use it;
     * otherwise dest[] is unused. */
    if (!frag_tests(d, fpsm, zpsm, ZK, fo, zo, &z, d->wold, &oldraw, dest)) return;
    if (spm >= 3) {
        /* A CT32 frame buffer and no fog (d->vec, draw_sprite checks): the colour steps below on the four channels at
         * once, in 16-bit lanes, with the alpha worked out on its own as below. Each lane gives the scalar value:
         *  - modulate: T * C is at most 255 * 255 = 65025, exact unsigned; >> 7 is at most 508, and the minimum with
         *    255 is clamp255 of a value that cannot be negative; highlight adds A (at most 763) first;
         *  - blend: A - B is -255 to 255 and C 0 to 255, so the 32-bit product is mulhi:mullo and its >> 7 (arithmetic,
         *    as the scalar int) fits in 16 bits: (lo >> 7 logical) | (hi << 9) is exactly that value; adding D keeps
         *    it in -508..763; the saturating pack is clamp255 and & 255 keeps the same low 8 bits;
         *  - the old pixel's channels are its bytes (fb_decode of CT32), dest[3] its top byte;
         *  - the alpha test with its AFAIL, PABE and ZMSK give what is written from the fragment's alpha alone: that is
         *    d->acode[av] (draw_setup), the same decisions taken once per alpha value. */
        const Tex *tx = &d->tx;
        __m128i z0 = _mm_setzero_si128(), m255 = _mm_set1_epi16(255), T = spr_sample_v(tx, sp, 2, k), cs;
        int t3 = _mm_extract_epi16(T, 3), acd;
        switch (tx->tfx) {
        case 0:
            cs = _mm_min_epi16(_mm_srli_epi16(_mm_mullo_epi16(T, sp->col), 7), m255);
            /* with TCC the alpha is lane 3 of cs: the same min(t3 * A >> 7, 255), the colour's lane 3 being A */
            av = tx->tcc ? _mm_extract_epi16(cs, 3) : a;
            break;
        case 1:
            cs = T;
            av = tx->tcc ? t3 : a;
            break;
        default:
            cs = _mm_min_epi16(_mm_add_epi16(_mm_srli_epi16(_mm_mullo_epi16(T, sp->col), 7), _mm_set1_epi16((short)a)), m255);
            if (tx->tfx == 2) av = tx->tcc ? clamp255(t3 + a) : a;
            else av = tx->tcc ? t3 : a;
            break;
        }
        acd = d->acode[av];
        if (acd & AC_DROP) return;
        if (!(acd & AC_NOFB)) {
            uint32_t m, mask = d->fbmsk | ((acd & AC_RGB) ? 0xFF000000u : 0u);
            if (acd & AC_BLEND) {
                __m128i cd = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)oldraw), z0), A, B, D, df, cc, rs;
                int C = d->ac == 0 ? av : (d->ac == 1 ? (int)(oldraw >> 24) : d->afix);
                /* C is av (AC 0) with modulate and TCC: lane 3 of cs, spread to lanes 0-3 (only lanes 0-2 are used) */
                cc = (d->ac == 0 && tx->tfx == 0 && tx->tcc) ? _mm_shufflelo_epi16(cs, 0xFF) : _mm_set1_epi16((short)C);
                if (spm == 4) { A = cs; B = cd; D = cd; }   /* d->bsel 0 * 9 + 1 * 3 + 1: (Cs - Cd) * C + Cd */
                else {
                    A = d->aa == 0 ? cs : (d->aa == 1 ? cd : z0);
                    B = d->ab == 0 ? cs : (d->ab == 1 ? cd : z0);
                    D = d->ad == 0 ? cs : (d->ad == 1 ? cd : z0);
                }
                df = _mm_sub_epi16(A, B);
                rs = _mm_add_epi16(_mm_or_si128(_mm_srli_epi16(_mm_mullo_epi16(df, cc), 7), _mm_slli_epi16(_mm_mulhi_epi16(df, cc), 9)), D);
                cs = d->clamp ? rs : _mm_and_si128(rs, m255);
            }
            m = ((uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(cs, cs)) & 0xFFFFFFu) | ((uint32_t)(av | d->fbaor) << 24);
            m = (m & ~mask) | (oldraw & mask);
            surf_wr_at(&d->fs, fpsm, fo, m);
        }
        if (ZK != 1 && !(acd & AC_NOZ)) surf_wr_at(&d->zs, zpsm, zo, z);
        return;
    }
    cv[0] = r; cv[1] = g; cv[2] = b; av = a;
    if (d->tme) {
        int ct[4];
        const Tex *tx = &d->tx;
        if (spm) {   /* (separate values, not an array: an array here was stored and read back through memory) */
            uint32_t p = spr_sample(tx, sp, spm, k);
            int t0 = (int)(p & 255), t1 = (int)((p >> 8) & 255), t2 = (int)((p >> 16) & 255), t3 = (int)(p >> 24);
            switch (tx->tfx) {
            case 0:
                cv[0] = clamp255((t0 * cv[0]) >> 7); cv[1] = clamp255((t1 * cv[1]) >> 7); cv[2] = clamp255((t2 * cv[2]) >> 7);
                av = tx->tcc ? clamp255((t3 * a) >> 7) : a;
                break;
            case 1:
                cv[0] = t0; cv[1] = t1; cv[2] = t2;
                av = tx->tcc ? t3 : a;
                break;
            default:
                cv[0] = clamp255(((t0 * cv[0]) >> 7) + a); cv[1] = clamp255(((t1 * cv[1]) >> 7) + a); cv[2] = clamp255(((t2 * cv[2]) >> 7) + a);
                if (tx->tfx == 2) av = tx->tcc ? clamp255(t3 + a) : a;
                else av = tx->tcc ? t3 : a;
                break;
            }
            goto textured;
        }
        {
            double tu, tv, tq = 1.0;
            if (d->fst) { tu = u; tv = v; }
            else {
                tq = q != 0.0 ? q : 1.0;
                tu = s / tq * (double)(1 << tx->tw); tv = t / tq * (double)(1 << tx->th);
            }
            tex_sample(tx, tu, tv, tq, ct);
        }
        switch (tx->tfx) {
        case 0:
            for (c = 0; c < 3; c++) cv[c] = clamp255((ct[c] * cv[c]) >> 7);
            av = tx->tcc ? clamp255((ct[3] * a) >> 7) : a;
            break;
        case 1:
            for (c = 0; c < 3; c++) cv[c] = ct[c];
            av = tx->tcc ? ct[3] : a;
            break;
        default:
            for (c = 0; c < 3; c++) cv[c] = clamp255(((ct[c] * cv[c]) >> 7) + a);
            if (tx->tfx == 2) av = tx->tcc ? clamp255(ct[3] + a) : a;
            else av = tx->tcc ? ct[3] : a;
            break;
        }
    }
textured:
    if (d->fge) {
        /* ps2tek gives ((F * C) >> 8) + (((255 - F) * FOGCOL) >> 8) and also says F = 0xFF leaves the colour unchanged,
         * which that formula does not (C - 1). Taken literally it darkened nearly every pixel of the NTSC test disc by
         * about 1 a channel (up to 17 over the three channels where fogged layers stack), so the 256 - F form stays
         * until a console test settles it (assumed; docs/ps2-hardware.md, Fog) */
        cv[0] = (f * cv[0] + (256 - f) * d->fogr) >> 8;
        cv[1] = (f * cv[1] + (256 - f) * d->fogg) >> 8;
        cv[2] = (f * cv[2] + (256 - f) * d->fogb) >> 8;
    }
    if (d->ate) {
        if (!ate_pass(d, av)) {
            switch (d->afail) {
            case 0: return;
            case 1: pass_z = 0; break;
            case 2: pass_fb = 0; break;
            default: pass_z = 0; rgbonly = 1; break;
            }
        }
    }
    if (pass_fb) {
        uint32_t m, o32, mask = d->fbmsk;
        if (d->abe && !(d->pabe && !(av & 0x80))) {
            int C = d->ac == 0 ? av : (d->ac == 1 ? dest[3] : d->afix), res[3];
            /* (A - B) * C >> 7 + D per channel; the common selections written out (the same sums) */
            switch (d->bsel) {
            case 0 * 9 + 1 * 3 + 1:         /* (Cs - Cd) * C + Cd */
                for (c = 0; c < 3; c++) res[c] = (((cv[c] - dest[c]) * C) >> 7) + dest[c];
                break;
            case 0 * 9 + 2 * 3 + 1:         /* Cs * C + Cd */
                for (c = 0; c < 3; c++) res[c] = (((cv[c] - 0) * C) >> 7) + dest[c];
                break;
            case 2 * 9 + 0 * 3 + 1:         /* (0 - Cs) * C + Cd */
                for (c = 0; c < 3; c++) res[c] = (((0 - cv[c]) * C) >> 7) + dest[c];
                break;
            default:
                for (c = 0; c < 3; c++) {
                    int A = d->aa == 0 ? cv[c] : (d->aa == 1 ? dest[c] : 0);
                    int B = d->ab == 0 ? cv[c] : (d->ab == 1 ? dest[c] : 0);
                    int D = d->ad == 0 ? cv[c] : (d->ad == 1 ? dest[c] : 0);
                    res[c] = (((A - B) * C) >> 7) + D;
                }
                break;
            }
            for (c = 0; c < 3; c++) cv[c] = d->clamp ? clamp255(res[c]) : (res[c] & 255);
        }
        if (d->dthe && (fpsm == GS_PSMCT16 || fpsm == GS_PSMCT16S)) {
            int dv = d->dm[(y & 3) * 4 + (x & 3)];
            for (c = 0; c < 3; c++) cv[c] = clamp255(cv[c] + dv);
        }
        if (d->fba) av |= 0x80;
        m = (uint32_t)cv[0] | ((uint32_t)cv[1] << 8) | ((uint32_t)cv[2] << 16) | ((uint32_t)(av & 255) << 24);
        o32 = (uint32_t)dest[0] | ((uint32_t)dest[1] << 8) | ((uint32_t)dest[2] << 16) | ((uint32_t)dest[3] << 24);
        if (fpsm == GS_PSMCT32 || fpsm == GS_PSMZ32) o32 = oldraw;
        if (rgbonly) mask |= 0xFF000000u;
        m = (m & ~mask) | (o32 & mask);
        surf_wr_at(&d->fs, fpsm, fo, fb_encode(fpsm, m));
    }
    if (ZK != 1 && pass_z && !d->zmsk) surf_wr_at(&d->zs, zpsm, zo, z);
}
/* A row of texels' horizontal bilinear sums for a sprite's columns 0..kb (and one more when that is an odd count):
 * a * (16 - wu) + b * wu per channel (at most 255 * 16), with a, b the texels at u0, u1 of texel row v (an offset in
 * the decoded box), two columns per vector. sample_level's sum a*(16-wu)*(16-wv) + b*wu*(16-wv) + c*(16-wu)*wv +
 * d*wu*wv is (16 - wv) * h(v0) + wv * h(v1): the same integer. Neighbouring pixel rows of a magnified texture read the
 * same texel rows, so the last two rows worked out are kept (sp->hk, reset per sprite). other: the row the caller
 * also needs, kept. */
static const __m128i *spr_hrow(SprTex *sp, int v, int other, int kb) {
    const uint32_t *const tc = sp->tc + v;
    const int *const u0 = sp->u0, *const u1 = sp->u1;
    const __m128i *const wq = sp->wq, zr = _mm_setzero_si128();
    __m128i *h;
    int s, k;
    if (sp->hk[0] == v) return sp->hb[0];
    if (sp->hk[1] == v) return sp->hb[1];
    s = sp->hk[0] == other ? 1 : 0;
    h = sp->hb[s]; sp->hk[s] = v;
    for (k = 0; k <= kb; k += 2) {
        const int k1 = k < kb ? k + 1 : k;
        __m128i p0 = _mm_mullo_epi16(_mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128((int)tc[u0[k]]), _mm_cvtsi32_si128((int)tc[u1[k]])), zr), wq[k]);
        __m128i p1 = _mm_mullo_epi16(_mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128((int)tc[u0[k1]]), _mm_cvtsi32_si128((int)tc[u1[k1]])), zr), wq[k1]);
        _mm_store_si128(h + (k >> 1), _mm_add_epi16(_mm_unpacklo_epi64(p0, p1), _mm_unpackhi_epi64(p0, p1)));
    }
    return h;
}

/* frag's spm 3 and 4 (FK 1) for the pixels xa..xb of a sprite row (column k = x - x0), in two passes. The first works
 * out each pixel's texture colour as frag does (spr_sample_v and the texture function) into sp->wb[k]: the R, G, B of
 * cs and the fragment's alpha av in the top byte (cs is 0-255 in every lane). That needs nothing from memory but the
 * decoded box, so it is done for every pixel of the row, two at a time in 16-bit lanes (0-3 the first pixel's, 4-7
 * the second's; the bilinear sum's two halves added per pixel), also for pixels the tests then drop (no side effects).
 * The second pass is the rest of frag, again two pixels at a time: the destination alpha and depth tests, acode[av],
 * the blend on each pixel's lanes (C = av is that pixel's alpha lane, C = the old alpha its old pixel's), the writes.
 * The two pixels are different words of the frame buffer and of the depth buffer (a command drawn by every band thread
 * has one-to-one layouts, and a depth buffer sharing pages with the frame buffer shares its layout, so a pixel's depth
 * word is never the other pixel's frame word), so reading both before writing either reads what frag reads; each
 * pixel writes its frame word before its depth word, as frag does. Every setting is read into locals once (frag read
 * them from the set-up per pixel, as its stores could alias them). An odd first or last pixel goes to frag. P: plain, no
 * destination alpha test, frame mask or FBA (constants). */
static __forceinline void spr_row_v(const Draw *d, SprTex *sp, int x0, int xa, int xb, int y, uint32_t z, int a, int f, int SPM, int ZK, int P) {
    uint8_t *const mem = g_gs_mem;
    uint32_t *const wb = sp->wb;
    const int tfx = d->tx.tfx, tcc = d->tx.tcc;
    const __m128i zr = _mm_setzero_si128(), m255 = _mm_set1_epi16(255), ca = _mm_set1_epi16((short)a);
    int x, k;
    if ((d->scanmsk == 2 && !(y & 1)) || (d->scanmsk == 3 && (y & 1))) return;
    if (d->zte && d->ztst == 0) return;     /* frag_tests drops every fragment */
    {   /* the first pass */
        const uint32_t *const tc = sp->tc;
        const int *const u0 = sp->u0, bil = sp->bil, v0 = sp->v0;
        const __m128i col = _mm_unpacklo_epi64(sp->col, sp->col), wv0 = sp->wv0, wv1 = sp->wv1;
        const __m128i mrgb = _mm_setr_epi16(-1, -1, -1, 0, -1, -1, -1, 0);
        const int kb = xb - x0;
        const __m128i *h0 = NULL, *h1 = NULL;
        if (bil) { h0 = spr_hrow(sp, sp->v0, sp->v1, kb); h1 = spr_hrow(sp, sp->v1, sp->v0, kb); }
        for (k = xa - x0; k <= kb; k += 2) {
            __m128i T, cs, av;
            if (!bil) {
                const int k1 = k < kb ? k + 1 : k;  /* an odd last pixel: the pair is that pixel twice */
                T = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128((int)tc[v0 + u0[k]]), _mm_cvtsi32_si128((int)tc[v0 + u0[k1]])), zr);
            } else {   /* (16 - wv) * h0 + wv * h1: at most 4080 * 16 = 65280, exact in unsigned 16-bit lanes */
                const __m128i a0 = _mm_loadu_si128(h0 + (k >> 1)), a1 = _mm_loadu_si128(h1 + (k >> 1));
                T = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(a0, wv0), _mm_mullo_epi16(a1, wv1)), 8);
            }
            /* frag's cs and av: av is lane 3 of cs with modulate and TCC, of T with decal or highlight2 and TCC,
             * min(t3 + A, 255) (clamp255: neither is negative) with highlight and TCC, A without TCC */
            if (tfx == 0) cs = _mm_min_epi16(_mm_srli_epi16(_mm_mullo_epi16(T, col), 7), m255);
            else if (tfx == 1) cs = T;
            else cs = _mm_min_epi16(_mm_add_epi16(_mm_srli_epi16(_mm_mullo_epi16(T, col), 7), ca), m255);
            av = !tcc ? ca : tfx == 0 ? cs : tfx == 2 ? _mm_min_epi16(_mm_add_epi16(T, ca), m255) : T;
            cs = _mm_or_si128(_mm_and_si128(cs, mrgb), _mm_andnot_si128(mrgb, av));
            _mm_storel_epi64((__m128i *)(wb + k), _mm_packus_epi16(cs, cs));
        }
    }
    x = xa;
    if (x & 1) { frag(d, x, y, z, 0, 0, 0, a, f, 0.0, 0.0, 1.0, 0.0, 0.0, sp, SPM, x - x0, 1, ZK, 1); x++; }
    {   /* the second pass, from an even x: a pair is in one 64-pixel column of pages, so it shares the page part of the
         * offset; its two words are its line's entries (lf/lz, loc32) plus that part, cut to 22 bits (row_off) */
        const uint32_t *const lf = sp->fl32, *const lz = sp->zl32;
        const uint32_t fpg = sp->fpg, zpg = sp->zpg;
        const int wold = d->wold, date = P ? 0 : d->date, datm = d->datm;
        const int ztest = ZK != 1 && d->zte && d->ztst != 1, zgt = d->ztst == 3;
        const int ac = d->ac, aa = SPM == 4 ? 0 : d->aa, ab = SPM == 4 ? 1 : d->ab, ad = SPM == 4 ? 1 : d->ad, clamp = d->clamp;
        const uint32_t fbmsk = P ? 0u : d->fbmsk, fbaor = P ? 0u : (uint32_t)d->fbaor << 24;
        const uint8_t *const acode = d->acode;
        const uint32_t zz = z & (ZK == 2 ? 0xFFFFFFFFu : ZK == 3 ? 0xFFFFFFu : 0xFFFFu);
        const __m128i cfix = _mm_set1_epi16((short)d->afix);
        for (; x < xb; x += 2) {
            const uint32_t g = (uint32_t)(x >> 6) * 32, i = (uint32_t)x & 63;
            const uint32_t bf = (fpg + g) << 8, fo0 = (bf + lf[i]) & 0x3FFFFFu, fo1 = (bf + lf[i + 1]) & 0x3FFFFFu;
            uint32_t o0 = 0, o1 = 0, zo0 = 0, zo1 = 0, w0, w1, r0, r1, mask;
            int p0 = 1, p1 = 1, c0, c1;
            __m128i wv, pb;
            k = x - x0;
            if (wold) { o0 = *(const uint32_t *)(mem + fo0); o1 = *(const uint32_t *)(mem + fo1); }
            if (date) { p0 = (int)(o0 >> 31) == datm; p1 = (int)(o1 >> 31) == datm; }
            if (ZK != 1) {
                const uint32_t bz = (zpg + g) << 8;
                zo0 = (bz + lz[i]) & 0x3FFFFFu; zo1 = (bz + lz[i + 1]) & 0x3FFFFFu;
                if (ztest) {
                    uint32_t q0, q1;
                    if (ZK == 4) { q0 = *(const uint16_t *)(mem + zo0); q1 = *(const uint16_t *)(mem + zo1); }
                    else {
                        q0 = *(const uint32_t *)(mem + zo0); q1 = *(const uint32_t *)(mem + zo1);
                        if (ZK == 3) { q0 &= 0xFFFFFFu; q1 &= 0xFFFFFFu; }
                    }
                    if (zgt) { p0 &= zz > q0; p1 &= zz > q1; } else { p0 &= zz >= q0; p1 &= zz >= q1; }
                }
            }
            if (!(p0 | p1)) continue;
            w0 = wb[k]; w1 = wb[k + 1];
            c0 = p0 ? acode[w0 >> 24] : AC_DROP;
            c1 = p1 ? acode[w1 >> 24] : AC_DROP;
            wv = _mm_loadl_epi64((const __m128i *)(wb + k));
            pb = wv;
            if ((c0 | c1) & AC_BLEND) {
                const __m128i cs = _mm_unpacklo_epi8(wv, zr);
                const __m128i cd = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128((int)o0), _mm_cvtsi32_si128((int)o1)), zr);
                __m128i cc, A, B, D, df, rs;
                if (ac == 0) cc = _mm_shufflehi_epi16(_mm_shufflelo_epi16(cs, 0xFF), 0xFF);   /* av */
                else if (ac == 1) cc = _mm_shufflehi_epi16(_mm_shufflelo_epi16(cd, 0xFF), 0xFF);   /* the old pixel's alpha */
                else cc = cfix;
                A = aa == 0 ? cs : (aa == 1 ? cd : zr);
                B = ab == 0 ? cs : (ab == 1 ? cd : zr);
                D = ad == 0 ? cs : (ad == 1 ? cd : zr);
                df = _mm_sub_epi16(A, B);
                rs = _mm_add_epi16(_mm_or_si128(_mm_srli_epi16(_mm_mullo_epi16(df, cc), 7), _mm_slli_epi16(_mm_mulhi_epi16(df, cc), 9)), D);
                pb = _mm_packus_epi16(clamp ? rs : _mm_and_si128(rs, m255), zr);
            }
            /* the colour written: R, G, B (blended or not) and av | FBA's bit in the top byte (w's top byte is av) */
            r0 = (c0 & AC_BLEND) ? (((uint32_t)_mm_cvtsi128_si32(pb) & 0xFFFFFFu) | (w0 & 0xFF000000u)) : w0;
            r1 = (c1 & AC_BLEND) ? (((uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(pb, 4)) & 0xFFFFFFu) | (w1 & 0xFF000000u)) : w1;
            if (!(c0 & (AC_DROP | AC_NOFB))) {
                mask = fbmsk | ((c0 & AC_RGB) ? 0xFF000000u : 0u);
                *(uint32_t *)(mem + fo0) = ((r0 | fbaor) & ~mask) | (o0 & mask);
            }
            if (ZK != 1 && !(c0 & (AC_DROP | AC_NOZ))) {
                if (ZK == 4) *(uint16_t *)(mem + zo0) = (uint16_t)zz;
                else if (ZK == 3) { uint32_t *q = (uint32_t *)(mem + zo0); *q = (*q & 0xFF000000u) | zz; }
                else *(uint32_t *)(mem + zo0) = zz;
            }
            if (!(c1 & (AC_DROP | AC_NOFB))) {
                mask = fbmsk | ((c1 & AC_RGB) ? 0xFF000000u : 0u);
                *(uint32_t *)(mem + fo1) = ((r1 | fbaor) & ~mask) | (o1 & mask);
            }
            if (ZK != 1 && !(c1 & (AC_DROP | AC_NOZ))) {
                if (ZK == 4) *(uint16_t *)(mem + zo1) = (uint16_t)zz;
                else if (ZK == 3) { uint32_t *q = (uint32_t *)(mem + zo1); *q = (*q & 0xFF000000u) | zz; }
                else *(uint32_t *)(mem + zo1) = zz;
            }
        }
    }
    if (x == xb) frag(d, x, y, z, 0, 0, 0, a, f, 0.0, 0.0, 1.0, 0.0, 0.0, sp, SPM, x - x0, 1, ZK, 1);
}

/* spr_row_v with AVX2, eight pixels at a time: the pixels x & ~7 .. x | 7 of a row are one 64-byte column of the 32-bit
 * layouts, the 8-byte words 0, 2, 4, 6 of it (1, 3, 5, 7 in the odd rows) holding two neighbouring pixels each, so two
 * loads read them all; in the 16-bit depth layouts they are the low half of the same 32-bit words (the high half for
 * x & 8). Unpacked, the pixels lie in the order 0 1 4 5 2 3 6 7, which is also the order the byte packs give two
 * vectors of four in. The whole column is written back: its other row belongs to the same strip, so to this thread.
 * The steps are spr_row_v's, with no branch on a pixel: the tests give a lane mask, the alpha test a second one
 * (each comparison of ATST is a range of alphas or its complement), and what is not written keeps its old bits. The
 * blend's product is (A - B) * 128 times C * 4 with the upper half kept: >> 7 of the product, floored as there.
 * An unfiltered texel is bilinear with the weights 16 and 0: (t * 16 * 16) >> 8. FAST: modulate with TCC and the blend
 * (Cs - Cd) * C + Cd with COLCLAMP, CT32 (constant).
 * A 16-bit frame buffer lies like a 16-bit depth buffer; its pixels are spread to RGBA as fb_decode gives them and
 * packed again as fb_encode does, which gives an unwritten pixel its own bits back. Dither adds the row's four DIMX
 * entries with a saturating byte sum, clamp255's. Without a texture the colour is the sprite's in every pixel. */
static int g_avx2;                  /* the processor and the system have AVX2 (bands_start; PCX_GS_NOAVX=1 turns it off) */
static int avx2_there(void) {
    const char *e = getenv("PCX_GS_NOAVX");
    int r[4];
    if (e && atoi(e)) return 0;
    __cpuid(r, 0);
    if (r[0] < 7) return 0;
    __cpuid(r, 1);
    if (!(r[2] >> 27 & 1) || !(r[2] >> 28 & 1) || (_xgetbv(0) & 6) != 6) return 0;   /* OSXSAVE, AVX, XMM and YMM state saved */
    __cpuidex(r, 7, 0);
    return r[1] >> 5 & 1;
}
/* draw_sprite's texel columns, their weights and the columns' range, four at a time: the same double operations lane by
 * lane (cvttpd truncates as the scalar conversion does). 0 when a coordinate is huge or NaN or a weight is not 0-15:
 * then nothing here is used. */
static __declspec(noinline) int spr_cols_y(ColY *c, const Draw *d, const Vtx *a, const Vtx *b, double tq, int lvl, int bil, int x0, int n, int *umin, int *umax) {
    const Tex *t = &d->tx;
    const int W = t->w[lvl], mode = t->wms, dx = b->x - a->x;
    const __m256d ax = _mm256_set1_pd((double)a->x), dd = _mm256_set1_pd((double)dx), big = _mm256_set1_pd(1e6), sgn = _mm256_set1_pd(-0.0);
    const __m256d c0 = _mm256_set1_pd(d->fst ? (double)a->u : (double)a->s), c1 = _mm256_set1_pd(d->fst ? (double)(b->u - a->u) : (double)(b->s - a->s));
    const __m256d dv = _mm256_set1_pd(d->fst ? 16.0 : tq), sc = _mm256_set1_pd((double)(1 << t->tw)), ls = _mm256_set1_pd(1.0 / (double)(1 << lvl));
    const __m256d half = _mm256_set1_pd(0.5), k16 = _mm256_set1_pd(16.0);
    const __m128i lo = _mm_set1_epi32(mode == 1 ? 0 : t->minu), hi = _mm_set1_epi32(mode == 1 ? W - 1 : t->maxu), one = _mm_set1_epi32(1), and = _mm_set1_epi32(W - 1);
    __m256d ok = _mm256_castsi256_pd(_mm256_set1_epi64x(-1));
    __m128i mn = _mm_set1_epi32(INT_MAX), mx = _mm_set1_epi32(INT_MIN), bad = _mm_setzero_si128(), px = _mm_add_epi32(_mm_set1_epi32(x0), _mm_setr_epi32(0, 1, 2, 3));
    int k;
    for (k = 0; k < n; k += 4, px = _mm_add_epi32(px, _mm_set1_epi32(4))) {
        /* spr_frac: (double)(p * 16 - a) / (double)(b - a), 0 for a sprite without width */
        const __m256d f = dx ? _mm256_div_pd(_mm256_sub_pd(_mm256_cvtepi32_pd(_mm_slli_epi32(px, 4)), ax), dd) : _mm256_setzero_pd();
        __m256d u = _mm256_div_pd(_mm256_add_pd(c0, _mm256_mul_pd(c1, f)), dv), g;
        __m128i i0, i1, w;
        if (!d->fst) u = _mm256_mul_pd(u, sc);
        if (lvl) u = _mm256_mul_pd(u, ls);
        if (bil) u = _mm256_sub_pd(u, half);
        ok = _mm256_and_pd(ok, _mm256_cmp_pd(_mm256_andnot_pd(sgn, u), big, _CMP_LT_OQ));
        i0 = _mm256_cvttpd_epi32(u); g = _mm256_cvtepi32_pd(i0);
        i0 = _mm_add_epi32(i0, _mm256_cvtpd_epi32(_mm256_and_pd(_mm256_cmp_pd(u, g, _CMP_LT_OQ), _mm256_set1_pd(-1.0))));    /* ifloor */
        i1 = i0; w = _mm_setzero_si128();
        if (bil) { w = _mm256_cvttpd_epi32(_mm256_mul_pd(_mm256_sub_pd(u, _mm256_cvtepi32_pd(i0)), k16)); i1 = _mm_add_epi32(i0, one); }
        switch (mode) {     /* wrap_coord */
        case 0: i0 = _mm_and_si128(i0, and); i1 = _mm_and_si128(i1, and); break;
        case 1: case 2:
            i0 = _mm_blendv_epi8(_mm_min_epi32(i0, hi), lo, _mm_cmplt_epi32(i0, lo)); i1 = _mm_blendv_epi8(_mm_min_epi32(i1, hi), lo, _mm_cmplt_epi32(i1, lo));
            break;
        default: i0 = _mm_or_si128(_mm_and_si128(i0, lo), hi); i1 = _mm_or_si128(_mm_and_si128(i1, lo), hi); break;
        }
        bad = _mm_or_si128(bad, _mm_andnot_si128(_mm_set1_epi32(15), w));
        _mm_storeu_si128((__m128i *)(c->u0 + 8 + k), i0); _mm_storeu_si128((__m128i *)(c->u1 + 8 + k), i1);
        w = _mm_or_si128(_mm_sub_epi32(_mm_set1_epi32(16), w), _mm_slli_epi32(w, 8));
        w = _mm_or_si128(w, _mm_slli_epi32(w, 16));
        _mm256_storeu_si256((__m256i *)(c->w + 8 + k), _mm256_permute4x64_epi64(_mm256_inserti128_si256(_mm256_castsi128_si256(_mm_unpacklo_epi32(w, w)), _mm_unpackhi_epi32(w, w), 1), 0xE4));
    }
    /* (the last vector may run past the sprite: those lanes become copies of the last column below) */
    if (_mm256_movemask_pd(ok) != 15 || !_mm_testz_si128(bad, bad)) { _mm256_zeroupper(); return 0; }
    for (k = 0; k < 8; k++) {
        c->u0[k] = c->u0[8]; c->u1[k] = c->u1[8]; c->w[k] = c->w[8];
        c->u0[8 + n + k] = c->u0[7 + n]; c->u1[8 + n + k] = c->u1[7 + n]; c->w[8 + n + k] = c->w[7 + n];
    }
    for (k = 0; k < n; k += 4) {
        const __m128i i0 = _mm_loadu_si128((const __m128i *)(c->u0 + 8 + k)), i1 = _mm_loadu_si128((const __m128i *)(c->u1 + 8 + k));
        mn = _mm_min_epi32(mn, _mm_min_epi32(i0, i1)); mx = _mm_max_epi32(mx, _mm_max_epi32(i0, i1));
    }
    mn = _mm_min_epi32(mn, _mm_shuffle_epi32(mn, 0x4E)); mn = _mm_min_epi32(mn, _mm_shuffle_epi32(mn, 0xB1));
    mx = _mm_max_epi32(mx, _mm_shuffle_epi32(mx, 0x4E)); mx = _mm_max_epi32(mx, _mm_shuffle_epi32(mx, 0xB1));
    *umin = _mm_cvtsi128_si32(mn); *umax = _mm_cvtsi128_si32(mx);
    {   /* the groups */
        const __m256i order = _mm256_setr_epi32(0, 1, 4, 5, 2, 3, 6, 7), n7 = _mm256_set1_epi32(~7), um = _mm256_set1_epi32(*umin);
        const int ng = ((x0 & 7) + n + 7) >> 3, *u0 = c->u0 + 8 - (x0 & 7), *u1 = c->u1 + 8 - (x0 & 7);
        for (k = 0; k < ng; k++, u0 += 8, u1 += 8) {
            const int m0 = u0[0] < u0[7] ? u0[0] : u0[7], m1 = u1[0] < u1[7] ? u1[0] : u1[7];
            const __m256i i0 = _mm256_sub_epi32(_mm256_loadu_si256((const __m256i *)u0), _mm256_set1_epi32(m0)), i1 = _mm256_sub_epi32(_mm256_loadu_si256((const __m256i *)u1), _mm256_set1_epi32(m1));
            c->b0[k] = _mm256_testz_si256(_mm256_or_si256(i0, i1), n7) ? m0 - *umin : -1; c->b1[k] = m1 - *umin;
            c->i0[k] = _mm256_permutevar8x32_epi32(i0, order); c->i1[k] = _mm256_permutevar8x32_epi32(i1, order);
        }
        /* the decoded box starts at umin */
        for (k = 0; k < n + 16; k += 8) {
            _mm256_storeu_si256((__m256i *)(c->u0 + k), _mm256_sub_epi32(_mm256_loadu_si256((const __m256i *)(c->u0 + k)), um));
            _mm256_storeu_si256((__m256i *)(c->u1 + k), _mm256_sub_epi32(_mm256_loadu_si256((const __m256i *)(c->u1 + k)), um));
        }
    }
    _mm256_zeroupper();
    return 1;
}
/* spr_hrow for spr_row_y, eight columns at a time, from the group x0 lies in on: vectors 2g and 2g + 1 hold the
 * columns 0-3 and 4-7 of group g (the columns next to the sprite's are its first and last one). The two texels' bytes
 * side by side times 16 - wu and wu, added: the same sums. Also notes the groups with an alpha that is not 0. */
static const __m256i *spr_hrow_y(SprTex *sp, int v, int other, int x0, int ng, const uint64_t **nz) {
    const __m256i alane = _mm256_set1_epi64x((long long)0xFFFF000000000000ull);
    const uint32_t *const tc = sp->tc + v;
    const ColY *const c = sp->cy;
    const int pad = 8 - (x0 & 7);
    __m256i *h;
    int s, g;
    if (sp->hk[0] == v) s = 0;
    else if (sp->hk[1] == v) s = 1;
    else {
        s = sp->hk[0] == other ? 1 : 0;
        h = (__m256i *)sp->hb[s]; sp->hk[s] = v;
        memset(sp->hn[s], 0, sizeof sp->hn[s]);
        for (g = 0; g < ng; g++) {
            const __m256i *const w = (const __m256i *)(c->w + pad + g * 8);
            __m256i a, b, h0, h1;
            if (c->b0[g] >= 0) {
                a = _mm256_permutevar8x32_epi32(_mm256_loadu_si256((const __m256i *)(tc + c->b0[g])), c->i0[g]);
                b = _mm256_permutevar8x32_epi32(_mm256_loadu_si256((const __m256i *)(tc + c->b1[g])), c->i1[g]);
            } else {
                const int *const u0 = c->u0 + pad + g * 8, *const u1 = c->u1 + pad + g * 8;
                a = _mm256_setr_epi32((int)tc[u0[0]], (int)tc[u0[1]], (int)tc[u0[4]], (int)tc[u0[5]], (int)tc[u0[2]], (int)tc[u0[3]], (int)tc[u0[6]], (int)tc[u0[7]]);
                b = _mm256_setr_epi32((int)tc[u1[0]], (int)tc[u1[1]], (int)tc[u1[4]], (int)tc[u1[5]], (int)tc[u1[2]], (int)tc[u1[3]], (int)tc[u1[6]], (int)tc[u1[7]]);
            }
            h0 = _mm256_maddubs_epi16(_mm256_unpacklo_epi8(a, b), _mm256_loadu_si256(w)); h1 = _mm256_maddubs_epi16(_mm256_unpackhi_epi8(a, b), _mm256_loadu_si256(w + 1));
            _mm256_storeu_si256(h + g * 2, h0); _mm256_storeu_si256(h + g * 2 + 1, h1);
            if (!_mm256_testz_si256(_mm256_or_si256(h0, h1), alane)) sp->hn[s][g >> 6] |= 1ull << (g & 63);
        }
    }
    *nz = sp->hn[s];
    return (const __m256i *)sp->hb[s];
}
static __forceinline void spr_row_y(const Draw *d, SprTex *sp, int x0, int x1, int y, uint32_t z, int a, int FAST, int Z) {
    uint8_t *const mem = g_gs_mem;
    const int g0 = x0 & ~7, ng = (x1 - g0 + 8) >> 3, odd = y & 1;
    const __m256i *h0 = NULL, *h1 = NULL;
    uint64_t nz[5];                 /* the groups that can change something */
    int wi;
    if ((d->scanmsk == 2 && !odd) || (d->scanmsk == 3 && odd)) return;
    if (d->zte && d->ztst == 0) return;     /* frag_tests drops every fragment */
    for (wi = 0; wi < 5; wi++) nz[wi] = ng >= wi * 64 + 64 ? ~0ull : ng > wi * 64 ? (1ull << (ng & 63)) - 1 : 0;
    if (d->tme) {
        const uint64_t *n0, *n1;
        h0 = spr_hrow_y(sp, sp->v0, sp->v1, x0, ng, &n0); h1 = spr_hrow_y(sp, sp->v1, sp->v0, x0, ng, &n1);
        if (sp->a0skip) for (wi = 0; wi < 5; wi++) nz[wi] &= n0[wi] | n1[wi];
    }
    {
        const uint32_t *const lf = sp->fl32, *const lz = sp->zl32;
        const uint32_t fpg = sp->fpg, zpg = sp->zpg;
        const int tfx = d->tx.tfx, tcc = d->tx.tcc, tme = d->tme, f16 = !FAST && fk_of(d->fpsm) == 3, dthe = f16 && d->dthe, ac = d->ac, aa = d->aa, ab = d->ab, ad = d->ad, clamp = d->clamp, date = d->date;
        const int abe = d->abe, z16 = d->zmask == 0xFFFFu, ztest = Z && d->zte && d->ztst != 1, zgt = d->ztst == 3;
        const __m256i zr = _mm256_setzero_si256(), ones = _mm256_cmpeq_epi32(zr, zr), m255 = _mm256_srli_epi16(ones, 8);
        const __m256i col = _mm256_setr_epi16(sp->col.m128i_i16[0], sp->col.m128i_i16[1], sp->col.m128i_i16[2], sp->col.m128i_i16[3],
                                              sp->col.m128i_i16[0], sp->col.m128i_i16[1], sp->col.m128i_i16[2], sp->col.m128i_i16[3],
                                              sp->col.m128i_i16[0], sp->col.m128i_i16[1], sp->col.m128i_i16[2], sp->col.m128i_i16[3],
                                              sp->col.m128i_i16[0], sp->col.m128i_i16[1], sp->col.m128i_i16[2], sp->col.m128i_i16[3]);
        const __m256i wv0 = _mm256_set1_epi16(sp->wv0.m128i_i16[0]), wv1 = _mm256_set1_epi16(sp->wv1.m128i_i16[0]);
        const __m256i ca = _mm256_set1_epi16((short)a), cfix = _mm256_set1_epi16((short)d->afix);
        const __m256i alane = _mm256_set1_epi64x((long long)0xFFFF000000000000ull);    /* the alpha of each 16-bit pixel */
        const __m256i aspread = _mm256_setr_epi8(6, 7, 6, 7, 6, 7, 6, 7, 14, 15, 14, 15, 14, 15, 14, 15, 6, 7, 6, 7, 6, 7, 6, 7, 14, 15, 14, 15, 14, 15, 14, 15);
        const __m256i order = _mm256_setr_epi32(0, 1, 4, 5, 2, 3, 6, 7);
        /* the alpha test passes for lo < alpha < hi, or (ainv) outside; the bits of the frame and depth word a pixel
         * writes when it passes and when it fails (AFAIL: 0 none, 1 frame only, 2 depth only, 3 RGB only) */
        const int at = d->ate ? d->atst : 1, ref = d->aref;
        const __m256i alo = _mm256_set1_epi32(at == 4 || at == 5 || at == 7 ? ref - 1 : at == 6 ? ref : -1);
        const __m256i ahi = _mm256_set1_epi32(at == 0 ? 0 : at == 2 ? ref : at == 3 || at == 4 || at == 7 ? ref + 1 : 256);
        const __m256i ainv = at == 7 ? ones : zr;
        const uint32_t zm = !Z || d->zmsk ? 0u : d->zmask;
        const __m256i fpass = _mm256_set1_epi32((int)~d->fbmsk);
        const __m256i ffail = _mm256_set1_epi32((int)(d->afail == 1 ? ~d->fbmsk : d->afail == 3 ? ~d->fbmsk & 0xFFFFFFu : 0u));
        const __m256i zmk = _mm256_set1_epi32((int)d->zmask), zz = _mm256_set1_epi32((int)(z & d->zmask));
        const __m256i rgb = _mm256_set1_epi32(0xFFFFFF), fba = _mm256_set1_epi32((int)((uint32_t)d->fbaor << 24)), pabe = d->pabe ? zr : ones;
        const __m256i datm = d->datm ? zr : ones;
        const __m256i c5 = _mm256_set1_epi32(0x1F), c10 = _mm256_set1_epi32(0x3E0), c15 = _mm256_set1_epi32(0x7C00), c16 = _mm256_set1_epi32(0x8000);
        __m256i dp = zr, dn = zr;       /* the dither's positive and negative parts for x & 3 = 0 1 0 1 | 2 3 2 3 */
        if (dthe) {
            const int *const m = d->dm + (y & 3) * 4;
            const __m256i v = _mm256_setr_epi32(m[0], m[1], m[0], m[1], m[2], m[3], m[2], m[3]), b3 = _mm256_set1_epi32(0x010101);
            dp = _mm256_mullo_epi32(_mm256_max_epi32(v, zr), b3); dn = _mm256_mullo_epi32(_mm256_max_epi32(_mm256_sub_epi32(zr, v), zr), b3);
        }
        for (wi = 0; wi < 5; wi++) for (; nz[wi]; nz[wi] &= nz[wi] - 1) {
            unsigned long bit;
            const int gi = (_BitScanForward64(&bit, nz[wi]), wi * 64 + (int)bit), gx = g0 + gi * 8;
            const uint32_t g = (uint32_t)(gx >> 6) * 32, i = (uint32_t)gx & 63;
            __m256i *const fp = (__m256i *)(mem + ((((fpg + g) << 8) + lf[i]) & 0x3FFFC0u)), *zp = NULL;
            const __m256i f0 = _mm256_loadu_si256(fp), f1 = _mm256_loadu_si256(fp + 1);
            const __m256i raw = odd ? _mm256_unpackhi_epi64(f0, f1) : _mm256_unpacklo_epi64(f0, f1);
            const int hi = z16 && (gx & 8);
            __m256i old = raw;
            __m256i t = ones, z0 = zr, z1 = zr, zo = zr, c0, c1, w, pass, wb, n;
            if (gx < x0 || gx + 7 > x1)     /* the row's first and last pixels */
                t = _mm256_andnot_si256(_mm256_cmpgt_epi32(_mm256_set1_epi32(x0 - gx), order), _mm256_cmpgt_epi32(_mm256_set1_epi32(x1 - gx + 1), order));
            if (Z) {
                zp = (__m256i *)(mem + ((((zpg + g) << 8) + lz[i]) & 0x3FFFC0u));
                z0 = _mm256_loadu_si256(zp); z1 = _mm256_loadu_si256(zp + 1);
                zo = odd ? _mm256_unpackhi_epi64(z0, z1) : _mm256_unpacklo_epi64(z0, z1);
                if (ztest) {
                    const __m256i q = _mm256_and_si256(hi ? _mm256_srli_epi32(zo, 16) : zo, zmk), mx = _mm256_max_epu32(q, zz);
                    t = zgt ? _mm256_andnot_si256(_mm256_cmpeq_epi32(mx, q), t) : _mm256_and_si256(_mm256_cmpeq_epi32(mx, zz), t);
                }
            }
            if (f16) {
                const __m256i v = gx & 8 ? _mm256_srli_epi32(raw, 16) : raw;
                old = _mm256_or_si256(_mm256_or_si256(_mm256_slli_epi32(_mm256_and_si256(v, c5), 3), _mm256_slli_epi32(_mm256_and_si256(v, c10), 6)),
                                      _mm256_or_si256(_mm256_slli_epi32(_mm256_and_si256(v, c15), 9), _mm256_slli_epi32(_mm256_and_si256(v, c16), 16)));
            }
            if (date) t = _mm256_and_si256(t, _mm256_xor_si256(_mm256_srai_epi32(old, 31), datm));
            if (_mm256_testz_si256(t, t)) continue;
            if (tme) {                      /* the texture colour: pixels 0-3 in c0, 4-7 in c1 */
                const __m256i *const p0 = h0 + gi * 2, *const p1 = h1 + gi * 2;
                c0 = _mm256_srli_epi16(_mm256_add_epi16(_mm256_mullo_epi16(_mm256_loadu_si256(p0), wv0), _mm256_mullo_epi16(_mm256_loadu_si256(p1), wv1)), 8);
                c1 = _mm256_srli_epi16(_mm256_add_epi16(_mm256_mullo_epi16(_mm256_loadu_si256(p0 + 1), wv0), _mm256_mullo_epi16(_mm256_loadu_si256(p1 + 1), wv1)), 8);
            } else c0 = c1 = col;
            if (FAST) {
                c0 = _mm256_min_epi16(_mm256_srli_epi16(_mm256_mullo_epi16(c0, col), 7), m255);
                c1 = _mm256_min_epi16(_mm256_srli_epi16(_mm256_mullo_epi16(c1, col), 7), m255);
            } else if (tme) {               /* the texture function, the fragment's alpha into the alpha lanes */
                const __m256i t0 = c0, t1 = c1;
                __m256i a0, a1;
                if (tfx != 1) {
                    c0 = _mm256_srli_epi16(_mm256_mullo_epi16(t0, col), 7); c1 = _mm256_srli_epi16(_mm256_mullo_epi16(t1, col), 7);
                    if (tfx) { c0 = _mm256_add_epi16(c0, ca); c1 = _mm256_add_epi16(c1, ca); }
                    c0 = _mm256_min_epi16(c0, m255); c1 = _mm256_min_epi16(c1, m255);
                }
                if (!tcc) a0 = a1 = ca;
                else if (tfx == 0) { a0 = c0; a1 = c1; }
                else if (tfx == 2) { a0 = _mm256_min_epi16(_mm256_add_epi16(t0, ca), m255); a1 = _mm256_min_epi16(_mm256_add_epi16(t1, ca), m255); }
                else { a0 = t0; a1 = t1; }
                c0 = _mm256_blendv_epi8(c0, a0, alane); c1 = _mm256_blendv_epi8(c1, a1, alane);
            }
            w = _mm256_packus_epi16(c0, c1);
            {
                const __m256i av = _mm256_srli_epi32(w, 24);
                pass = _mm256_xor_si256(_mm256_and_si256(_mm256_cmpgt_epi32(av, alo), _mm256_cmpgt_epi32(ahi, av)), ainv);
            }
            wb = _mm256_and_si256(t, _mm256_blendv_epi8(ffail, fpass, pass));
            if (abe) {
                const __m256i d0 = _mm256_unpacklo_epi8(old, zr), d1 = _mm256_unpackhi_epi8(old, zr);
                const __m256i e0 = ac == 0 ? _mm256_shuffle_epi8(c0, aspread) : ac == 1 ? _mm256_shuffle_epi8(d0, aspread) : cfix;
                const __m256i e1 = ac == 0 ? _mm256_shuffle_epi8(c1, aspread) : ac == 1 ? _mm256_shuffle_epi8(d1, aspread) : cfix;
                __m256i r0, r1;
                if (FAST) { r0 = _mm256_sub_epi16(c0, d0); r1 = _mm256_sub_epi16(c1, d1); }
                else {
                    r0 = _mm256_sub_epi16(aa == 0 ? c0 : aa == 1 ? d0 : zr, ab == 0 ? c0 : ab == 1 ? d0 : zr);
                    r1 = _mm256_sub_epi16(aa == 0 ? c1 : aa == 1 ? d1 : zr, ab == 0 ? c1 : ab == 1 ? d1 : zr);
                }
                r0 = _mm256_mulhi_epi16(_mm256_slli_epi16(r0, 7), _mm256_slli_epi16(e0, 2));
                r1 = _mm256_mulhi_epi16(_mm256_slli_epi16(r1, 7), _mm256_slli_epi16(e1, 2));
                if (FAST) { r0 = _mm256_add_epi16(r0, d0); r1 = _mm256_add_epi16(r1, d1); }
                else {
                    r0 = _mm256_add_epi16(r0, ad == 0 ? c0 : ad == 1 ? d0 : zr); r1 = _mm256_add_epi16(r1, ad == 0 ? c1 : ad == 1 ? d1 : zr);
                    if (!clamp) { r0 = _mm256_and_si256(r0, m255); r1 = _mm256_and_si256(r1, m255); }
                }
                /* R, G, B blended (with PABE only where the alpha's top bit is set) */
                w = _mm256_blendv_epi8(w, _mm256_packus_epi16(r0, r1), _mm256_and_si256(rgb, _mm256_or_si256(pabe, _mm256_srai_epi32(w, 31))));
            }
            if (dthe) w = _mm256_subs_epu8(_mm256_adds_epu8(w, dp), dn);
            w = _mm256_or_si256(w, fba);
            n = _mm256_xor_si256(old, _mm256_and_si256(_mm256_xor_si256(old, w), wb));
            if (f16) {
                n = _mm256_or_si256(_mm256_or_si256(_mm256_and_si256(_mm256_srli_epi32(n, 3), c5), _mm256_and_si256(_mm256_srli_epi32(n, 6), c10)),
                                    _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi32(n, 9), c15), _mm256_and_si256(_mm256_srli_epi32(n, 16), c16)));
                n = gx & 8 ? _mm256_blend_epi16(raw, _mm256_slli_epi32(n, 16), 0xAA) : _mm256_blend_epi16(raw, n, 0x55);
            }
            if (odd) {
                _mm256_storeu_si256(fp, _mm256_blend_epi32(f0, _mm256_unpacklo_epi64(n, n), 0xCC));
                _mm256_storeu_si256(fp + 1, _mm256_blend_epi32(f1, n, 0xCC));
            } else {
                _mm256_storeu_si256(fp, _mm256_blend_epi32(f0, n, 0x33));
                _mm256_storeu_si256(fp + 1, _mm256_blend_epi32(f1, _mm256_unpackhi_epi64(n, n), 0x33));
            }
            if (zm) {
                __m256i zw = _mm256_and_si256(t, zmk), zv = zz;
                if (d->afail != 2) zw = _mm256_and_si256(zw, pass);
                if (_mm256_testz_si256(zw, zw)) continue;
                if (hi) { zw = _mm256_slli_epi32(zw, 16); zv = _mm256_slli_epi32(zz, 16); }
                n = _mm256_blendv_epi8(zo, zv, zw);
                if (odd) {
                    _mm256_storeu_si256(zp, _mm256_blend_epi32(z0, _mm256_unpacklo_epi64(n, n), 0xCC));
                    _mm256_storeu_si256(zp + 1, _mm256_blend_epi32(z1, n, 0xCC));
                } else {
                    _mm256_storeu_si256(zp, _mm256_blend_epi32(z0, n, 0x33));
                    _mm256_storeu_si256(zp + 1, _mm256_blend_epi32(z1, _mm256_unpackhi_epi64(n, n), 0x33));
                }
            }
        }
        _mm256_zeroupper();
    }
}
/* the drawing can take that path: CT32 or CT16 frame, a depth format or no depth, no fog, not both in one layout (the
 * depth and the frame word of a pixel could be the same) */
static int spr_avx2_ok(const Draw *d) {
    const int fk = fk_of(d->fpsm);
    return g_avx2 && (fk == 1 || fk == 3) && !d->fge && d->fl32 && (!d->zacc || (zk_of(d) && d->zl32 && d->zs.loc != d->fs.loc));
}
static __declspec(noinline) void spr_row_avx2(const Draw *d, SprTex *sp, int x0, int x1, int y, uint32_t z, int a) {
    const int fast = d->tme && d->tx.tfx == 0 && d->tx.tcc && d->abe && d->bsel == 0 * 9 + 1 * 3 + 1 && d->clamp && fk_of(d->fpsm) == 1;
    row_base(&d->fs, y, &sp->fl, &sp->fpg); sp->fl32 = d->fl32 + (sp->fl - d->fs.loc);
    /* a texel alpha of 0 in a whole group leaves every pixel as it is: the fragment's alpha is then 0 (a product, or the
     * texel's own), and such a fragment is dropped, or writes neither depth nor alpha and blends with C = 0 onto Cd */
    sp->a0skip = 0;
    if (d->vec && d->tx.tcc && d->tx.tfx != 2) {
        const int c0 = d->acode[0];
        sp->a0skip = (c0 & AC_DROP) || ((c0 & AC_NOZ) && ((c0 & AC_NOFB) || ((c0 & AC_RGB) && (c0 & AC_BLEND) && d->ac == 0 && d->ad == 1)));
    }
    if (d->zacc) { row_base(&d->zs, y, &sp->zl, &sp->zpg); sp->zl32 = d->zl32 + (sp->zl - d->zs.loc); }
    if (d->zacc) { if (fast) spr_row_y(d, sp, x0, x1, y, z, a, 1, 1); else spr_row_y(d, sp, x0, x1, y, z, a, 0, 1); }
    else { if (fast) spr_row_y(d, sp, x0, x1, y, z, a, 1, 0); else spr_row_y(d, sp, x0, x1, y, z, a, 0, 0); }
}

/* ---- primitives ---- */
typedef struct { double r, g, b, a, f, z, s, t, q, u, v; } Attr;

/* The rows one drawing thread draws (see "several drawing threads" below): all of them, or the rows of the strips
 * it owns (own: its own table, or while it catches up a strip it was given, a table of that strip alone). Also the
 * thread's own scratch space. */
#define TC_MAX (256 * 1024)          /* texels in a band thread's decoded box (draw_sprite) */
#define BAND_SH 3                   /* strips of 8 rows: a multiple of the 2 rows of a 64-byte column, so no cache line is shared */
#define NSTRIP (2048 >> BAND_SH)
typedef struct {
    int all, w;
    const uint8_t *own;             /* per strip: 1 when this thread draws it (ob, or one) */
    uint8_t ob[NSTRIP], one[NSTRIP];
    double cs[2048], cu[2048];
    int su0[2048], su1[2048], swu[2048], rv0[2048], rv1[2048], rwv[2048];   /* draw_sprite's per-column and per-row lookups */
    __m128i swq[2048];
    uint32_t sww[2048 + 2];         /* spr_row_v's row of texture colours (a pair may run one past the last column) */
    __m128i shb[2][1024 + 4];       /* spr_hrow's two texel rows (spr_hrow_y's in whole groups of eight columns) */
    ColY cy;
    uint32_t *tc;                   /* its decoded box (TC_MAX texels, allocated when first needed) */
} Band;
static inline int band_row(const Band *bd, int y) { return bd->all || bd->own[y >> BAND_SH]; }   /* (y is 0-2047) */

/* FK, ZK: frag's format classes (constants at the call, 0 for any) */
static __forceinline void emit_pxk(const Draw *d, int x, int y, const Attr *A, const Vtx *flat, int gouraud, int FK, int ZK) {
    int r, g, b, a;
    double z = A->z;
    uint32_t zi = z <= 0.0 ? 0 : (z >= 4294967295.0 ? 0xFFFFFFFFu : (uint32_t)z);
    if (gouraud) { r = clamp255((int)A->r); g = clamp255((int)A->g); b = clamp255((int)A->b); a = clamp255((int)A->a); }
    else { r = flat->r; g = flat->g; b = flat->b; a = flat->a; }
    frag(d, x, y, zi, r, g, b, a, clamp255((int)A->f), A->s, A->t, A->q, A->u, A->v, NULL, 0, 0, FK, ZK, 0);
}
static void emit_px(const Draw *d, int x, int y, const Attr *A, const Vtx *flat, int gouraud) {
    emit_pxk(d, x, y, A, flat, gouraud, 0, 0);
}

/* a point or a line pixel: only when its row is this thread's (a row outside 0-2047 is outside every scissor) */
static void emit(const Band *bd, const Draw *d, int x, int y, const Attr *A, const Vtx *flat, int gouraud) {
    if (!bd->all && ((unsigned)y > 2047u || !bd->own[y >> BAND_SH])) return;
    emit_px(d, x, y, A, flat, gouraud);
}

#define ATTR_LERP(A, P0, P1, T0) do { \
    (A).r = (P0)->r + ((P1)->r - (P0)->r) * (T0); (A).g = (P0)->g + ((P1)->g - (P0)->g) * (T0); \
    (A).b = (P0)->b + ((P1)->b - (P0)->b) * (T0); (A).a = (P0)->a + ((P1)->a - (P0)->a) * (T0); \
    (A).f = (P0)->f + ((P1)->f - (P0)->f) * (T0); (A).z = (double)(P0)->z + ((double)(P1)->z - (double)(P0)->z) * (T0); \
    (A).s = (P0)->s + ((P1)->s - (P0)->s) * (T0); (A).t = (P0)->t + ((P1)->t - (P0)->t) * (T0); \
    (A).q = (P0)->q + ((P1)->q - (P0)->q) * (T0); (A).u = ((P0)->u + ((P1)->u - (P0)->u) * (T0)) / 16.0; \
    (A).v = ((P0)->v + ((P1)->v - (P0)->v) * (T0)) / 16.0; } while (0)

/* Pixel centres are at integer coordinates (pixel p covers p - 0.5 up to p + 0.5): themaister's 2024 GS write-up
 * ("pixel center is on integer coordinate, just like D3D9") and jbit.net's sprite measurements. */
static void draw_point(const Band *bd, const Draw *d, const Vtx *v) {
    Attr A;
    ATTR_LERP(A, v, v, 0.0);
    /* the nearest pixel (themaister 2024: points snap to the nearest pixel); a coordinate halfway goes to the
     * right/lower pixel, as the top-left rule splits it (assumed, the write-up calls the rounding unclear) */
    emit(bd, d, (v->x + 8) >> 4, (v->y + 8) >> 4, &A, v, 0);
}

static void draw_line(const Band *bd, const Draw *d, const Vtx *a, const Vtx *b) {
    double x0 = a->x / 16.0, y0 = a->y / 16.0, x1 = b->x / 16.0, y1 = b->y / 16.0;
    double dx = x1 - x0, dy = y1 - y0;
    int major_x = fabs(dx) >= fabs(dy), first, last, p;
    double lo = major_x ? fmin(x0, x1) : fmin(y0, y1), hi = major_x ? fmax(x0, x1) : fmax(y0, y1);
    first = (int)ceil(lo); last = (int)ceil(hi) - 1;   /* the pixels whose (integer) centre is in [lo, hi) */
    if (last < first) { first = (int)floor((lo + hi) * 0.5 + 0.5); last = first; }
    for (p = first; p <= last; p++) {
        double c = p, t = 0.0;
        Attr A;
        if (major_x && dx != 0.0) t = (c - x0) / dx;
        else if (!major_x && dy != 0.0) t = (c - y0) / dy;
        if (t < 0.0) t = 0.0;
        if (t > 1.0) t = 1.0;
        ATTR_LERP(A, a, b, t);
        if (major_x) emit(bd, d, p, (int)floor(y0 + dy * t + 0.5), &A, b, d->iip);   /* the nearest pixel centre */
        else emit(bd, d, (int)floor(x0 + dx * t + 0.5), p, &A, b, d->iip);
    }
}

static __forceinline void draw_tri_k(const Band *bd, const Draw *d, const Vtx *a, const Vtx *b, const Vtx *c, int FK, int ZK) {
    const Vtx *v0 = a, *v1 = b, *v2 = c, *tmp;
    int64_t area = (int64_t)(v1->x - v0->x) * (v2->y - v0->y) - (int64_t)(v1->y - v0->y) * (v2->x - v0->x);
    int minx, maxx, miny, maxy, px, py, tl[3];
    double inv;
    if (!area) return;
    if (area < 0) { tmp = v1; v1 = v2; v2 = tmp; area = -area; }
    inv = 1.0 / (double)area;
    {   /* top-left bias: edges v1->v2, v2->v0, v0->v1 */
        const Vtx *e0[3], *e1[3];
        int i;
        e0[0] = v1; e0[1] = v2; e0[2] = v0; e1[0] = v2; e1[1] = v0; e1[2] = v1;
        for (i = 0; i < 3; i++) {
            int dx = e1[i]->x - e0[i]->x, dy = e1[i]->y - e0[i]->y;
            tl[i] = (dy < 0) || (dy == 0 && dx > 0);
        }
    }
    minx = maxx = v0->x; miny = maxy = v0->y;
    if (v1->x < minx) minx = v1->x;
    if (v1->x > maxx) maxx = v1->x;
    if (v2->x < minx) minx = v2->x;
    if (v2->x > maxx) maxx = v2->x;
    if (v1->y < miny) miny = v1->y;
    if (v1->y > maxy) maxy = v1->y;
    if (v2->y < miny) miny = v2->y;
    if (v2->y > maxy) maxy = v2->y;
    minx >>= 4; maxx = (maxx + 15) >> 4; miny >>= 4; maxy = (maxy + 15) >> 4;
    if (minx < d->sx0) minx = d->sx0;
    if (maxx > d->sx1) maxx = d->sx1;
    if (miny < d->sy0) miny = d->sy0;
    if (maxy > d->sy1) maxy = d->sy1;
    /* The edge functions are integers and move by a fixed step per pixel, so each row computes them once at
     * its first pixel and then adds the step (the same values as evaluating them at every pixel). Attributes
     * that this primitive does not use (colour unless Gouraud, fog unless enabled, texture coordinates unless
     * textured) are left out: frag/emit never read them. */
    {
        int64_t s0 = (int64_t)(v2->y - v1->y) * 16, s1 = (int64_t)(v0->y - v2->y) * 16, s2 = (int64_t)(v1->y - v0->y) * 16;
        int need_col = d->iip, need_f = d->fge, need_tex = d->tme;
        for (py = miny; py <= maxy; py++) {
            int64_t Py = (int64_t)py * 16, Px0 = (int64_t)minx * 16;   /* pixel centres at integer coordinates */
            int64_t w0 = (int64_t)(v2->x - v1->x) * (Py - v1->y) - (int64_t)(v2->y - v1->y) * (Px0 - v1->x);
            int64_t w1 = (int64_t)(v0->x - v2->x) * (Py - v2->y) - (int64_t)(v0->y - v2->y) * (Px0 - v2->x);
            int64_t w2 = (int64_t)(v1->x - v0->x) * (Py - v0->y) - (int64_t)(v1->y - v0->y) * (Px0 - v0->x);
            int rx0 = minx, rx1 = maxx;
            if (!band_row(bd, py)) continue;   /* each row is worked out on its own, so leaving one out changes no other */
            if (maxx - minx >= 16) {
                /* The pixels of this row that pass the edge tests below form one run: w moves by -s per pixel and a
                 * pixel is inside when every w is at least its bias (0 on a top or left edge, 1 elsewhere). Work the
                 * run out with integer division instead of testing every pixel of the bounding box; it is exactly
                 * the set of pixels the tests accept. */
                int64_t w[3] = { w0, w1, w2 }, st[3] = { s0, s1, s2 };
                int64_t klo = 0, khi = maxx - minx;
                int e;
                for (e = 0; e < 3; e++) {
                    int64_t bias = tl[e] ? 0 : 1, n = w[e] - bias;
                    if (st[e] > 0) { if (n < 0) khi = -1; else if (n / st[e] < khi) khi = n / st[e]; }
                    else if (st[e] < 0) { int64_t need = -n, m = -st[e]; if (need > 0 && (need + m - 1) / m > klo) klo = (need + m - 1) / m; }
                    else if (n < 0) khi = -1;
                }
                if (klo > khi) continue;
                rx0 = minx + (int)klo; rx1 = minx + (int)khi;
                w0 -= klo * s0; w1 -= klo * s1; w2 -= klo * s2;
            }
            for (px = rx0; px <= rx1; px++, w0 -= s0, w1 -= s1, w2 -= s2) {
                double b1, b2;
                Attr A;
                if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                if ((w0 == 0 && !tl[0]) || (w1 == 0 && !tl[1]) || (w2 == 0 && !tl[2])) continue;
                b1 = (double)w1 * inv; b2 = (double)w2 * inv;
                /* v0 plus the weighted differences, not b0*v0 + b1*v1 + b2*v2: the three rounded weights need not add
                 * up to exactly 1, so the plain sum of a value all three vertices share could land a hair below it
                 * and the truncation then lost a whole step (a Z of 0xFFFFFE became 0xFFFFFD and failed a GEQUAL
                 * test against the same Z drawn before it, which left dark specks in text drawn over its shadow).
                 * With the differences a value shared by all three vertices is exactly that value at every pixel, as
                 * linear interpolation gives it (assumed to match the GS, which interpolates the vertex values linearly;
                 * not measured on a console). */
#define I3(F) ((double)v0->F + b1 * ((double)v1->F - (double)v0->F) + b2 * ((double)v2->F - (double)v0->F))
                A.z = I3(z);
                if (need_col) { A.r = I3(r); A.g = I3(g); A.b = I3(b); A.a = I3(a); } else A.r = A.g = A.b = A.a = 0.0;
                A.f = need_f ? I3(f) : 0.0;
                if (need_tex) { A.s = I3(s); A.t = I3(t); A.q = I3(q); A.u = I3(u) / 16.0; A.v = I3(v) / 16.0; }
                else A.s = A.t = A.q = A.u = A.v = 0.0;
#undef I3
                emit_pxk(d, px, py, &A, c, d->iip, FK, ZK);
            }
        }
    }
}
/* frag compiled for the frame and depth format classes (fk_of, zk_of), as for sprites */
static void draw_tri(const Band *bd, const Draw *d, const Vtx *a, const Vtx *b, const Vtx *c) {
#define TRI_ZK(FK) switch (zk_of(d)) { \
    case 1: draw_tri_k(bd, d, a, b, c, FK, 1); break; case 2: draw_tri_k(bd, d, a, b, c, FK, 2); break; \
    case 3: draw_tri_k(bd, d, a, b, c, FK, 3); break; case 4: draw_tri_k(bd, d, a, b, c, FK, 4); break; \
    default: draw_tri_k(bd, d, a, b, c, FK, 0); break; } break
    switch (fk_of(d->fpsm)) { case 1: TRI_ZK(1); case 2: TRI_ZK(2); case 3: TRI_ZK(3); default: TRI_ZK(0); }
#undef TRI_ZK
}

/* how far pixel p (its centre, at the integer coordinate) is from vertex coordinate a towards b, as a sprite
 * interpolates (12.4 fixed point) */
static inline double spr_frac(int p, int a, int b) { return b != a ? ((double)(p * 16 - a)) / (double)(b - a) : 0.0; }

/* a sprite's S and U at each column */
static void spr_colst(Band *bd, const Vtx *a, const Vtx *b, int x0, int x1) {
    int px;
    for (px = x0; px <= x1; px++) {
        double tx = spr_frac(px, a->x, b->x);
        bd->cs[px - x0] = a->s + (b->s - a->s) * tx;
        bd->cu[px - x0] = (a->u + (b->u - a->u) * tx) / 16.0;
    }
}

static void draw_sprite(Band *bd, const Draw *d, const Vtx *a, const Vtx *b) {
    int xmin = a->x < b->x ? a->x : b->x, xmax = a->x < b->x ? b->x : a->x;
    int ymin = a->y < b->y ? a->y : b->y, ymax = a->y < b->y ? b->y : a->y;
    /* the pixels whose integer centre is in [min, max): the right column and bottom row are not drawn (jbit.net:
     * XY 0,0 to 31,31 fills 31x31 pixels, to 31.0625,31.0625 fills 32x32) */
    int x0 = (xmin + 15) >> 4, x1 = ((xmax + 15) >> 4) - 1;
    int y0 = (ymin + 15) >> 4, y1 = ((ymax + 15) >> 4) - 1, px, py;
    if (x0 < d->sx0) x0 = d->sx0;
    if (x1 > d->sx1) x1 = d->sx1;
    if (y0 < d->sy0) y0 = d->sy0;
    if (y1 > d->sy1) y1 = d->sy1;
    /* Sprites are flat (the second vertex's colour) and every fragment has the same Z and fog, so the
     * fragment's fixed parts are built once; the texture coordinates only depend on the column (s, u) or on
     * the row (t, v), so they are computed once per column and per row (the same expressions as per pixel). */
    {
        double *cs = bd->cs, *cu = bd->cu;
        double z = b->z;
        uint32_t zi = z <= 0.0 ? 0 : (z >= 4294967295.0 ? 0xFFFFFFFFu : (uint32_t)z);
        int f = clamp255((int)(double)b->f);
        int v8 = !bd->all && spr_avx2_ok(d);
        SprTex sp;
        if (x1 - x0 >= 2048) return;    /* cannot happen: the scissor is 11 bits wide */
        sp.col = _mm_setr_epi16((short)b->r, (short)b->g, (short)b->b, (short)b->a, 0, 0, 0, 0);
        if (!d->tme) {   /* the texture coordinates are not used */
            for (py = y0; py <= y1; py++) {
                if (!band_row(bd, py)) continue;
                if (v8) { if (x0 <= x1) spr_row_avx2(d, &sp, x0, x1, py, zi, b->a); continue; }
                for (px = x0; px <= x1; px++) frag(d, px, py, zi, b->r, b->g, b->b, b->a, f, 0.0, 0.0, 1.0, 0.0, 0.0, NULL, 0, 0, 0, 0, 0);
            }
            return;
        }
        {   /* one mip level and filter (the Q frag gives tex_sample is the same for every fragment): the lookups per column and row */
            const Tex *t = &d->tx;
            double tq = d->fst ? 1.0 : ((double)b->q != 0.0 ? (double)b->q : 1.0);
            int lvl, bil, fr = 0;
            if (tex_pick(t, tq, &lvl, &bil, &fr) == 1) {
                int fk, zk, n = x1 - x0 + 1, k, rows = 0, umin = INT_MAX, umax = INT_MIN, vmin = INT_MAX, vmax = INT_MIN, mode = 1;
                int W = t->w[lvl], H = t->h[lvl];
                if (n < 1) return;
                v8 = v8 && spr_cols_y(&bd->cy, d, a, b, tq, lvl, bil, x0, n, &umin, &umax);
                if (!v8) spr_colst(bd, a, b, x0, x1);
                for (k = 0; k < n && !v8; k++) {   /* frag's U, then sample_level's */
                    double uu = d->fst ? cu[k] : cs[k] / tq * (double)(1 << t->tw);
                    int u0, u1;
                    if (lvl) { double sc = 1.0 / (double)(1 << lvl); uu *= sc; }
                    if (bil) {
                        double fu = uu - 0.5;
                        int iu = ifloor(fu);
                        bd->swu[k] = (int)((fu - iu) * 16.0);
                        u0 = wrap_coord(iu, W, t->wms, t->minu, t->maxu); u1 = wrap_coord(iu + 1, W, t->wms, t->minu, t->maxu);
                    } else { u0 = u1 = wrap_coord(ifloor(uu), W, t->wms, t->minu, t->maxu); bd->swu[k] = 0; }
                    bd->su0[k] = u0; bd->su1[k] = u1;
                    if (u0 < umin) umin = u0;
                    if (u0 > umax) umax = u0;
                    if (u1 < umin) umin = u1;
                    if (u1 > umax) umax = u1;
                }
                for (py = y0; py <= y1; py++) {   /* the same for V, on this thread's rows */
                    double ty, vv;
                    int v0, v1, j = py - y0;
                    if (!band_row(bd, py)) continue;
                    ty = spr_frac(py, a->y, b->y);
                    double st = a->t + (b->t - a->t) * ty, sv = (a->v + (b->v - a->v) * ty) / 16.0;
                    vv = d->fst ? sv : st / tq * (double)(1 << t->th);
                    if (lvl) { double sc = 1.0 / (double)(1 << lvl); vv *= sc; }
                    if (bil) {
                        double fv = vv - 0.5;
                        int iv = ifloor(fv);
                        bd->rwv[j] = (int)((fv - iv) * 16.0);
                        v0 = wrap_coord(iv, H, t->wmt, t->minv, t->maxv); v1 = wrap_coord(iv + 1, H, t->wmt, t->minv, t->maxv);
                    } else { v0 = v1 = wrap_coord(ifloor(vv), H, t->wmt, t->minv, t->maxv); bd->rwv[j] = 0; }
                    bd->rv0[j] = v0; bd->rv1[j] = v1;
                    if (v0 < vmin) vmin = v0;
                    if (v0 > vmax) vmax = v0;
                    if (v1 < vmin) vmin = v1;
                    if (v1 > vmax) vmax = v1;
                    rows++;
                }
                if (!rows) return;
                for (k = 0; k < n && !v8; k++) {   /* the weights are 0-15 except for huge or NaN coordinates: those take the general path */
                    if ((unsigned)bd->swu[k] > 15u) break;
                    bd->swq[k] = _mm_set_epi16((short)bd->swu[k], (short)bd->swu[k], (short)bd->swu[k], (short)bd->swu[k],
                                               (short)(16 - bd->swu[k]), (short)(16 - bd->swu[k]), (short)(16 - bd->swu[k]), (short)(16 - bd->swu[k]));
                }
                if (k < n && !v8) goto general;
                for (py = y0; py <= y1; py++) if (band_row(bd, py) && (unsigned)bd->rwv[py - y0] > 15u) goto general;
                /* A band thread drawing its rows of a command drawn by every thread first decodes the texels they read, the
                 * columns umin..umax of each texel row they need, when that is fewer texels than it would read (for the
                 * rows eight pixels at a time: not more than twice as many): nothing writes those texels while the
                 * command runs (a command waits for the writes to its texture pages, a later write waits for it, and a
                 * primitive that writes its own texture is drawn alone or from a copy), so each read gives what texel_at
                 * gives. */
                if (!bd->all && vmax - vmin < 1024) {
                    int slot[1024], bw = umax - umin + 1, nv = 0, v;
                    int64_t box, reads = (int64_t)n * rows * (bil ? 4 : 1);
                    memset(slot, 0xFF, sizeof slot[0] * (size_t)(vmax - vmin + 1));
                    for (py = y0; py <= y1; py++) if (band_row(bd, py)) {
                        int *const s0 = &slot[bd->rv0[py - y0] - vmin], *const s1 = &slot[bd->rv1[py - y0] - vmin];
                        if (*s0 < 0) *s0 = nv++;
                        if (*s1 < 0) *s1 = nv++;
                    }
                    box = (int64_t)bw * nv;
                    if (box <= TC_MAX && (v8 ? box <= reads * 2 : box * 2 <= reads) && (bd->tc || (bd->tc = (uint32_t *)malloc((TC_MAX + 8) * sizeof(uint32_t))) != NULL)) {
                        for (v = vmin; v <= vmax; v++) if (slot[v - vmin] >= 0) {
                            texel_row(t, lvl, v, umin, umax, bd->tc + slot[v - vmin] * bw);
                        }
                        for (k = 0; k < n && !v8; k++) { bd->su0[k] -= umin; bd->su1[k] -= umin; }
                        for (py = y0; py <= y1; py++)
                            if (band_row(bd, py)) { bd->rv0[py - y0] = slot[bd->rv0[py - y0] - vmin] * bw; bd->rv1[py - y0] = slot[bd->rv1[py - y0] - vmin] * bw; }
                        mode = 2;
                    }
                }
                if (v8 && mode == 1) {      /* too many texels to decode: a pixel at a time after all */
                    for (k = 0; k < n; k++) {
                        const int w1 = (int)(bd->cy.w[k + 8] >> 8 & 255);
                        bd->su0[k] = bd->cy.u0[k + 8] + umin; bd->su1[k] = bd->cy.u1[k + 8] + umin;
                        bd->swq[k] = _mm_unpacklo_epi64(_mm_set1_epi16((short)(16 - w1)), _mm_set1_epi16((short)w1));
                    }
                }
                sp.cy = &bd->cy;
                sp.u0 = bd->su0; sp.u1 = bd->su1; sp.wq = bd->swq; sp.wb = bd->sww; sp.hb[0] = bd->shb[0]; sp.hb[1] = bd->shb[1]; sp.hk[0] = sp.hk[1] = -1; sp.lvl = lvl; sp.bil = bil; sp.tc = bd->tc;
                fk = fk_of(d->fpsm); zk = zk_of(d);
                for (py = y0; py <= y1; py++) {
                    int j = py - y0;
                    if (!band_row(bd, py)) continue;
                    sp.v0 = bd->rv0[j]; sp.v1 = bd->rv1[j];
                    sp.wv0 = _mm_set1_epi16((short)(16 - bd->rwv[j])); sp.wv1 = _mm_set1_epi16((short)bd->rwv[j]);
                    if (v8 && mode == 2) { spr_row_avx2(d, &sp, x0, x1, py, zi, b->a); continue; }
                    if (mode == 1) {
                        for (px = x0; px <= x1; px++) frag(d, px, py, zi, b->r, b->g, b->b, b->a, f, 0.0, 0.0, 1.0, 0.0, 0.0, &sp, 1, px - x0, 0, 0, 1);
                        continue;
                    }
                    /* from the decoded box: frag compiled for the frame and depth formats (and with the colour steps in
                     * vector lanes for a CT32 frame buffer without fog) */
#define SPR_ROW(SPM, FK, ZK) for (px = x0; px <= x1; px++) frag(d, px, py, zi, b->r, b->g, b->b, b->a, f, 0.0, 0.0, 1.0, 0.0, 0.0, &sp, SPM, px - x0, FK, ZK, 1); break
#define SPR_ZK(SPM, FK) switch (zk) { case 1: SPR_ROW(SPM, FK, 1); case 2: SPR_ROW(SPM, FK, 2); case 3: SPR_ROW(SPM, FK, 3); case 4: SPR_ROW(SPM, FK, 4); default: SPR_ROW(SPM, FK, 0); } break
                    switch (fk) {
                    case 1:
                        if (d->vec && zk) {
                            row_base(&d->fs, py, &sp.fl, &sp.fpg);
                            if (zk >= 2) row_base(&d->zs, py, &sp.zl, &sp.zpg);
                            if (d->fl32 && (zk < 2 || d->zl32)) {
                                /* plain: no destination alpha test, frame mask or FBA */
                                const int pl = !d->date && !d->fbmsk && !d->fba;
                                sp.fl32 = d->fl32 + (sp.fl - d->fs.loc);
                                sp.zl32 = zk >= 2 ? d->zl32 + (sp.zl - d->zs.loc) : NULL;
#define SPR_V2(SPM, ZK) if (pl) spr_row_v(d, &sp, x0, x0, x1, py, zi, b->a, f, SPM, ZK, 1); else spr_row_v(d, &sp, x0, x0, x1, py, zi, b->a, f, SPM, ZK, 0); break
#define SPR_V(SPM) switch (zk) { case 1: SPR_V2(SPM, 1); case 2: SPR_V2(SPM, 2); case 3: SPR_V2(SPM, 3); default: SPR_V2(SPM, 4); } break
                                if (d->bsel == 0 * 9 + 1 * 3 + 1) { SPR_V(4); }
                                SPR_V(3);
#undef SPR_V
#undef SPR_V2
                            }
                            if (d->bsel == 0 * 9 + 1 * 3 + 1) { SPR_ZK(4, 1); }
                            SPR_ZK(3, 1);
                        }
                        SPR_ZK(2, 1);
                    case 2: SPR_ZK(2, 2);
                    case 3: SPR_ZK(2, 3);
                    default: SPR_ZK(2, 0);
                    }
#undef SPR_ZK
#undef SPR_ROW
                }
                return;
            }
        }
general:
        spr_colst(bd, a, b, x0, x1);
        for (py = y0; py <= y1; py++) {
            double ty;
            if (!band_row(bd, py)) continue;
            ty = spr_frac(py, a->y, b->y);
            double st = a->t + (b->t - a->t) * ty, sv = (a->v + (b->v - a->v) * ty) / 16.0;
            for (px = x0; px <= x1; px++) frag(d, px, py, zi, b->r, b->g, b->b, b->a, f, cs[px - x0], st, b->q, cu[px - x0], sv, NULL, 0, 0, 0, 0, 0);
        }
    }
}

#define CMD_PCRTC 8                 /* Cmd.type: the rows of the picture (pcrtc.c) that lie in the thread's strips */
static void readout_rows(const Band *bd) {
    int y, n = 0, h = pcrtc_height();
    for (y = 0; y < h; y++) if (band_row(bd, y)) { pcrtc_row(y); n++; }
    pcrtc_rows_done(n);
}

static void run_prim(Band *bd, const Draw *d, int type, const Vtx *q) {
    switch (type) {
    case 0: draw_point(bd, d, &q[0]); break;
    case 1: case 2: draw_line(bd, d, &q[0], &q[1]); break;
    case 3: case 4: case 5: draw_tri(bd, d, &q[0], &q[1], &q[2]); break;
    case 6: draw_sprite(bd, d, &q[0], &q[1]); break;
    case CMD_PCRTC: readout_rows(bd); break;
    }
}

/* ---- several drawing threads ----
 * The thread that applies the register writes (gs_thread.c, or the main thread with PCX_GS_THREAD=0) sets up the
 * drawing state once (draw_setup into a set-up block, shared read-only by every primitive drawn until a register it
 * depends on changes) and hands each primitive to PCX_GS_THREADS band threads through a ring of commands. Every band thread goes through every command in order but draws only the rows it owns: the screen is
 * cut into strips of 8 rows and strip s belongs to thread s mod N to begin with (a strip can then move to another
 * thread from a given command on: band_steal). Each pixel is therefore drawn by one thread at a time, in
 * the same order as before, and the result is the same as one thread drawing everything, as long as no thread reads
 * or writes memory that another thread writes while they run. What the threads touch is tracked per 8 KB page of
 * local memory (512 pages):
 *  - The frame and depth buffers of a primitive are written (and read) only at its own pixels. A pixel and its memory
 *    word are tied by the buffer's layout (base, width, pixel format); with the same layout the same word is always the
 *    same pixel, so always the same thread. A page written with one layout and then with another (a buffer used as two
 *    formats, the depth buffer over a frame buffer) waits until the earlier writes are done.
 *  - A texel can be read by any thread, so a texture page must not have writes still running (the command waits for
 *    them), and a later write to a page that a running command reads as a texture waits for it. The pages are those
 *    of the texels the primitive's texture coordinates can reach (tex_range), on every mip level it can use.
 *  - Such a wait between commands is made by the band threads, not the dispatching thread: a command carries the
 *    command every thread must have finished before a thread draws it (Cmd.after), and a thread draws nothing until it
 *    has met the largest such mark of every command so far, drawn by it or not (so a later command needs no mark of its
 *    own for what an earlier one waited for). The dispatching thread goes on setting up the next primitives meanwhile.
 *  - A primitive that reads its own frame or depth buffer as a texture, writes two layouts over one page, or whose
 *    layout is not one-to-one over the pixels it can write (a buffer wider than FBW, wrapping round the 4 MB) is drawn
 *    whole by one band thread (every row, in order), once the commands drawn by every thread that touch its pages
 *    are done; later commands touching those pages wait for it. The exception is a sprite whose texture is
 *    its own frame buffer and which only reads texels it has not drawn yet (sprite_reads_ahead): once every earlier
 *    command is done one band thread copies its texture pages (CMD_SNAP) and the band threads draw it reading the copy.
 *  - A block that has drawn a few primitives can switch to block mode: its whole scissor rectangle and its whole
 *    texture are checked once (its first command in block mode carries the wait), and its later primitives skip the
 *    per-page work (block_enter).
 *  - The dispatching thread's own memory work waits for the commands it overlaps: CLUT loads (the pages they read),
 *    host-to-local transfers (the pages they write, also between two IMAGE words when a command touching them was
 *    queued in between), local-to-local copies (everything). Reads from outside (local-to-host, gs_sync) wait
 *    for every command.
 *  - The PCRTC read-out is a command too (CMD_PCRTC, gs_readout): each thread reads the picture's rows that lie in its
 *    strips. It waits for the writes to the pages the picture is in, and a later write to them waits for it.
 * PCX_GS_THREADS=1 draws in the dispatching thread as before. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>

#define MAXB 16
#define BAND_SPIN 2000              /* pause loops before a band thread sleeps: 300 measured slower (wake-ups), 20000 the same as 2000 */
#define STEAL_SPIN 256              /* pause loops with nothing to draw before a band thread asks for a strip (band_steal) */
#define STEAL_BACK 256              /* the most commands a thread taking a strip catches up */
#define DL_SIZE 8192u               /* commands in the ring */
#define SB_N 1024u                  /* set-up blocks in their ring (fewer than CLX_N) */
/* A set-up block: one draw_setup, shared by the primitives drawn while no register it depends on changes, with the
 * pages its texture can read (listed once per block, see state_new) */
typedef struct { Draw d; int zr, nT, clx, nS; uint32_t kF, kZ; uint16_t lsT[512]; } StateBlk;   /* nS: see CMD_SNAP */
#define CMD_SNAP 7                  /* Cmd.type: copy block st's nS pages (listed in lsT) into g_snap (a sprite drawn from a copy) */
static void snap_copy(const StateBlk *b);
/* solo: -1, or the one thread that draws it all; after: every thread must have finished this many commands before a
 * thread draws it (or any later command) */
typedef struct { int type, y0, y1, solo; uint32_t st; uint64_t after; Vtx v[3]; } Cmd;
/* want, dep: the count this thread waits for the others to reach (band_dep_wait) and the event it sleeps on meanwhile */
/* req: a thread asking this one for a strip (its number + 1, see band_steal) */
typedef struct __declspec(align(64)) { volatile uint64_t done; volatile LONG asleep; HANDLE wake; volatile LONGLONG busy, depq; volatile uint64_t want; HANDLE dep; volatile LONG req; } BandT;
/* a thread's request (band_steal: at, how many commands it has drawn) and the answer (band_give): st 1 the strips in
 * sm are its own from command `from` on (need: the giver's largest Cmd.after before it), 2 none */
typedef struct __declspec(align(64)) { volatile LONG st; uint64_t sm[NSTRIP / 64], at, from, need; } Grant;
static Grant g_gr[MAXB];
static volatile LONG g_moved;               /* a strip has moved since the strips last went home (bands_home) */
static Cmd *g_dl;
static StateBlk *g_sb;
static uint64_t g_sb_use[SB_N];             /* the last command that uses each block */
static uint32_t g_sb_cur;
static uint32_t g_mkC[512], g_cstamp;       /* the current block's texture pages */
static uint64_t g_cseq;                     /* the last command of the current block (its texture reads are not in g_lastR yet) */
static int g_ctrx;                          /* the current block's texture overlaps the open host-to-local transfer */
static struct { __declspec(align(64)) volatile uint64_t v; } g_dl_head_l;   /* a cache line of its own: the band threads poll it */
#define g_dl_head g_dl_head_l.v             /* commands handed to the band threads */
static uint64_t g_dl_pend;                  /* commands written (the dispatching thread's own count, >= g_dl_head) */
static uint64_t g_after;                    /* the next command's Cmd.after (the waits worked out for it so far) */
static BandT g_bt[MAXB];
static Band g_band[MAXB], g_band_solo[MAXB], g_band_all = { 1, 0 };   /* g_band_solo: a thread drawing every row */
static int g_bands_ready;
/* per page: the last command that reads it as a texture / writes it, and the layout of those writes (commands drawn
 * by every thread); the last command drawn by one thread alone that reads or writes it */
static uint64_t g_lastR[512], g_lastW[512], g_lastS[512];
static int g_solo_w;                        /* the thread drawing the commands drawn alone */
static uint64_t g_solo_last;                /* the last of those commands */
static const uint16_t *g_wloc[512];
static uint32_t g_wkey[512];
static uint32_t g_stamp, g_mkF[512], g_mkZ[512], g_mkT[512], g_mkX[512];
static uint16_t g_lsF[512], g_lsZ[512], g_lsT[512];
static uint32_t g_trx_stamp;
static int g_trx_on;                        /* a host-to-local transfer is open; its pages are marked in g_mkX */
static int g_trx_all;                       /* an open transfer whose pages are not marked (after a state load): wait for all */
static uint64_t g_trx_wait;                 /* its next IMAGE word waits for this command */
static volatile LONGLONG g_st_cmds, g_st_waits, g_st_serial, g_st_drains, g_st_snap, g_st_deps, g_st_moved;   /* statistics (PCX_GS_STATS) */

static uint64_t bands_min_done(void) {
    uint64_t m = ~0ull;
    int w;
    for (w = 0; w < g_nb; w++) { uint64_t v = g_bt[w].done; if (v < m) m = v; }
    return m;
}

/* The thread that syncs (gs_bands_sync, the EE) and the dispatching thread (bands_wait) spin a
 * little, then sleep on an event that the band thread which gets there sets, instead of polling with SwitchToThread /
 * Sleep(0), which kept a core busy that the band threads need on a loaded machine. Each band thread publishes its count
 * with a full barrier (a LOCK-prefixed exchange) before it looks at the flags, and a waiter raises its flag with one
 * before it looks at the counts, so one of the two always sees the other: no wake-up is lost or late. */
static struct { __declspec(align(64)) volatile LONG sw_on, dw_on, bw_on; volatile uint64_t sw_want, dw_want; } g_wk;   /* read by every band thread after every command: a line of its own */
#define g_sw_on g_wk.sw_on
#define g_sw_want g_wk.sw_want
#define g_dw_on g_wk.dw_on
#define g_dw_want g_wk.dw_want
#define g_bw_on g_wk.bw_on                  /* a bit per band thread waiting for the others (band_dep_wait) */
static HANDLE g_sw_ev, g_dw_ev;
static volatile LONGLONG g_dw_q;            /* QPC ticks the dispatching thread spent in bands_wait (stats only) */

static void bw_check(void) {                /* a band thread, after it moved on: wake a waiting thread if this is it */
    uint64_t m;
    LONG on;
    if (!(g_sw_on | g_dw_on | g_bw_on)) return;
    m = bands_min_done();
    if (g_sw_on && m >= g_sw_want && InterlockedExchange(&g_sw_on, 0)) SetEvent(g_sw_ev);
    if (g_dw_on && m >= g_dw_want && InterlockedExchange(&g_dw_on, 0)) SetEvent(g_dw_ev);
    for (on = g_bw_on; on; on &= on - 1) {
        unsigned long w;
        _BitScanForward(&w, (unsigned long)on);
        if (m >= g_bt[w].want && (InterlockedAnd(&g_bw_on, ~(1L << w)) & (1L << w))) SetEvent(g_bt[w].dep);
    }
}

/* A band thread is about to draw a command that needs every thread to have finished `want` commands (want is less
 * than the command's own number, so the thread furthest behind always has work it may draw: no thread waits for
 * ever). Spins a little, then sleeps until the thread that gets there wakes it, as bands_wait does. Returns the least
 * count it saw. */
static uint64_t band_dep_wait(int w, uint64_t want) {
    BandT *me = &g_bt[w];
    unsigned spins = 0;
    uint64_t m;
    LARGE_INTEGER w0, w1;
    if ((m = bands_min_done()) >= want) return m;
    QueryPerformanceCounter(&w0);
    while ((m = bands_min_done()) < want) {
        if (++spins < 4000) { _mm_pause(); continue; }
        me->want = want;
        InterlockedOr(&g_bw_on, 1L << w);   /* a full barrier: a band thread sees the flag or we see its count */
        if ((m = bands_min_done()) < want) WaitForSingleObject(me->dep, 2);
        InterlockedAnd(&g_bw_on, ~(1L << w));
    }
    QueryPerformanceCounter(&w1);
    me->depq += w1.QuadPart - w0.QuadPart;
    return m;
}

static void bands_publish(void) {
    int w;
    InterlockedExchange64((volatile LONG64 *)&g_dl_head, (LONG64)g_dl_pend);   /* a full barrier: the position is out before we look at the sleep flags (see band_main) */
    for (w = 0; w < g_nb; w++) if (g_bt[w].asleep) SetEvent(g_bt[w].wake);
}

/* wait until every band thread has finished the first `target` commands: spin a little, then sleep until the band
 * thread that gets there wakes us (the 2 ms timeout only guards against a lost wake-up) */
static void bands_wait(uint64_t target) {
    unsigned spins = 0;
    LARGE_INTEGER w0, w1;
    if (g_min_done >= target) return;
    if (g_dl_head != g_dl_pend) bands_publish();
    QueryPerformanceCounter(&w0);
    while ((g_min_done = bands_min_done()) < target) {
        if (++spins < 4000) { _mm_pause(); continue; }
        g_dw_want = target;
        InterlockedExchange(&g_dw_on, 1);   /* a full barrier: a band thread sees the flag or we see its count */
        if ((g_min_done = bands_min_done()) < target) WaitForSingleObject(g_dw_ev, 2);
        InterlockedExchange(&g_dw_on, 0);
    }
    QueryPerformanceCounter(&w1);
    g_dw_q += w1.QuadPart - w0.QuadPart;
}

static int band_hits(const Band *bd, int y0, int y1) {
    int s;
    for (s = y0 >> BAND_SH; s <= y1 >> BAND_SH; s++) if (bd->own[s]) return 1;
    return 0;
}

/* Strips move from a thread that is behind to one that has nothing to draw, so the threads finish together (the
 * screen's rows rarely split evenly into strips, and the threads do not run at the same speed). A strip belongs to one
 * thread up to some command and to another from it on: the giver has drawn every command before it, and the taker
 * draws the strip's part of the commands from there up to where it is, then goes on with the strip as its own. Each
 * pixel is still drawn by one thread at a time, in command order.
 *
 * A thread's published count (BandT.done) must never claim more than it has drawn on any strip it owns. The taker
 * lowers its count to the giver's before it asks, follows the giver's count while it waits for the answer (reading the
 * count before the answer, so a count past the strip's first command is never taken while the answer is unseen), and
 * counts from the strip's first command while it catches up. The giver answers between two commands, before it
 * publishes a count past the strip's first command. */
static void band_decline(int w) {           /* a thread that is asking or catching up gives nothing */
    LONG r = g_bt[w].req;
    if (r && InterlockedCompareExchange(&g_bt[w].req, 0, r) == r) InterlockedExchange(&g_gr[r - 1].st, 2);
}

/* the giver, between commands (it has drawn the first i): of the strips it owns in the first of the next commands it
 * draws, the lower half, from command i on. A strip that moves costs the taker the per-command set-up of every command
 * it catches up, so none move when that command has fewer than two of them, when it draws nothing in the next 64, when
 * the taker is more than STEAL_BACK commands ahead, or when the giver has got past the taker (which would then draw
 * them again from where it is). */
static void band_give(int w, uint64_t i, uint64_t need) {
    Band *bd = &g_band[w];
    Grant *g;
    LONG r = g_bt[w].req;
    uint64_t k, h = g_dl_head, end = h - i > 64 ? i + 64 : h;
    int n = 0, a, t, t0 = 0, t1 = -1, given = 0;
    if (!r || InterlockedCompareExchange(&g_bt[w].req, 0, r) != r) return;
    a = r - 1; g = &g_gr[a];
    if (i > g->at || g->at - i > STEAL_BACK) end = i;
    for (k = i; k < end && !n; k++) {
        const Cmd *c = &g_dl[k & (DL_SIZE - 1)];
        if (c->solo >= 0) continue;
        t0 = c->y0 >> BAND_SH; t1 = c->y1 >> BAND_SH;
        for (t = t0; t <= t1; t++) n += bd->ob[t];
    }
    if (n >= 2) {
        n /= 2;
        memset(g->sm, 0, sizeof g->sm);
        for (t = t1; t >= t0 && n; t--) if (bd->ob[t]) { bd->ob[t] = 0; g->sm[t >> 6] |= 1ull << (t & 63); n--; g_st_moved++; }
        g->from = i; g->need = need; given = 1;
        g_moved = 1;
    }
    InterlockedExchange(&g->st, given ? 1 : 2);   /* a full barrier: the answer is out before our next count */
}

/* The dispatching thread, before a primitive: when strips have moved and every band thread has drawn everything
 * handed over, each strip goes back to thread s mod N. A move helps the tail of the drain it happened in; kept, it
 * leaves the threads' strips uneven for what comes next (in the NTSC test disc's gameplay the band threads then waited
 * for each other twice as long). Safe here: no thread is drawing or catching up (a taker publishes its last count
 * after it has added its strips), a giver with nothing left to draw gives nothing, and the band threads read their
 * table only after the next publish. */
static void bands_home(void) {
    int w, s;
    if (!g_moved || g_dl_head != g_dl_pend || bands_min_done() < g_dl_pend) return;
    g_moved = 0;
    for (w = 0; w < g_nb; w++) for (s = 0; s < NSTRIP; s++) g_band[w].ob[s] = (uint8_t)(s % g_nb == w);
}

/* A thread with nothing to draw (it has drawn the first i commands) asks the thread furthest behind for strips and
 * catches them up. 1 when it took some. */
static int band_steal(int w, uint64_t i, uint64_t *seen) {
    BandT *me = &g_bt[w];
    Band *bd = &g_band[w];
    Grant *g = &g_gr[w];
    uint64_t dv = ~0ull, k, need;
    LARGE_INTEGER b0, b1;
    LONG st;
    int v = -1, x, s;
    for (x = 0; x < g_nb; x++) if (x != w && g_bt[x].done < dv) { dv = g_bt[x].done; v = x; }
    if (v < 0 || dv >= i) return 0;
    if (!(g_sw_on | g_dw_on)) return 0;     /* only while the GS thread or the EE waits for the band threads (not at a mark between band threads: the taker's count can hold those up) */
    g->st = 0; g->at = i;
    InterlockedExchange64((volatile LONG64 *)&me->done, (LONG64)dv);   /* at most the command it can give a strip from */
    if (InterlockedCompareExchange(&g_bt[v].req, w + 1, 0) != 0) {
        InterlockedExchange64((volatile LONG64 *)&me->done, (LONG64)i);
        if (g_sw_on | g_dw_on | g_bw_on) bw_check();
        return 0;
    }
    for (;;) {
        uint64_t d = g_bt[v].done;          /* (before the answer: see above) */
        if ((st = g->st) != 0) break;
        band_decline(w);
        if (d >= i) {                       /* it has caught up: take the request back, unless it has taken it */
            if (InterlockedCompareExchange(&g_bt[v].req, 0, w + 1) == w + 1) { st = 2; break; }
            while ((st = g->st) == 0) _mm_pause();
            break;
        }
        if (d > me->done) {
            InterlockedExchange64((volatile LONG64 *)&me->done, (LONG64)d);
            if (g_sw_on | g_dw_on | g_bw_on) bw_check();
        }
        _mm_pause();
    }
    if (st != 1) {
        InterlockedExchange64((volatile LONG64 *)&me->done, (LONG64)i);
        if (g_sw_on | g_dw_on | g_bw_on) bw_check();
        return 0;
    }
    QueryPerformanceCounter(&b0);
    k = g->from; need = g->need;
    if (k < i) InterlockedExchange64((volatile LONG64 *)&me->done, (LONG64)k);
    for (s = 0; s < NSTRIP; s++) bd->one[s] = (uint8_t)((g->sm[s >> 6] >> (s & 63)) & 1);
    bd->own = bd->one;
    for (; k < i; k++) {                    /* the strips' part of the commands from k up to where we are */
        const Cmd *c = &g_dl[k & (DL_SIZE - 1)];
        if (c->after > need) need = c->after;
        if (c->solo < 0 && band_hits(bd, c->y0, c->y1)) {
            if (need > *seen) *seen = band_dep_wait(w, need);
            run_prim(bd, &g_sb[c->st].d, c->type, c->v);
        }
        if (k + 1 < i) {
            InterlockedExchange64((volatile LONG64 *)&me->done, (LONG64)(k + 1));
            if (g_sw_on | g_dw_on | g_bw_on) bw_check();
            band_decline(w);
        }
    }
    for (s = 0; s < NSTRIP; s++) bd->ob[s] |= bd->one[s];   /* (before the last count: see bands_home) */
    bd->own = bd->ob;
    InterlockedExchange64((volatile LONG64 *)&me->done, (LONG64)i);
    if (g_sw_on | g_dw_on | g_bw_on) bw_check();
    QueryPerformanceCounter(&b1);
    me->busy += b1.QuadPart - b0.QuadPart;
    return 1;
}

static DWORD WINAPI band_main(LPVOID arg) {
    int w = (int)(intptr_t)arg;
    BandT *me = &g_bt[w];
    Band *bd = &g_band[w];
    uint64_t i = 0, need = 0, seen = 0;    /* the largest Cmd.after so far; the least count seen to be past it */
    for (;;) {
        uint64_t h = g_dl_head;
        LARGE_INTEGER b0, b1;
        if (i == h) {                       /* nothing to do: spin a little (taking a strip from a thread still behind), then sleep until the next publish */
            int spins;
            bw_check();                     /* (our count went out with a full barrier) */
            band_decline(w);
            for (spins = 1; spins <= BAND_SPIN && g_dl_head == i; spins++) {
                if (!(spins % STEAL_SPIN) && band_steal(w, i, &seen)) break;
                _mm_pause();
            }
            if (g_dl_head != i || spins <= BAND_SPIN) continue;
            if (g_dl_head == i) {
                InterlockedExchange(&me->asleep, 1);    /* a full barrier: the publisher sees the flag or we see its position */
                if (g_dl_head == i) WaitForSingleObject(me->wake, 2);
                InterlockedExchange(&me->asleep, 0);
            }
            continue;
        }
        QueryPerformanceCounter(&b0);
        while (i != h) {
            const Cmd *c = &g_dl[i & (DL_SIZE - 1)];
            if (c->after > need) need = c->after;
            if (c->solo < 0 ? band_hits(bd, c->y0, c->y1) : c->solo == w) {
                if (need > seen) seen = band_dep_wait(w, need);
                if (c->type == CMD_SNAP) snap_copy(&g_sb[c->st]);
                else run_prim(c->solo < 0 ? bd : &g_band_solo[w], &g_sb[c->st].d, c->type, c->v);
            }
            InterlockedExchange64((volatile LONG64 *)&me->done, (LONG64)++i);   /* a full barrier: our count is out before we look at the flags */
            if (g_sw_on | g_dw_on | g_bw_on) bw_check();
            if (me->req) band_give(w, i, need);
        }
        QueryPerformanceCounter(&b1);
        me->busy += b1.QuadPart - b0.QuadPart;
    }
    return 0;
}

static void bands_start(void) {
    const char *e = getenv("PCX_GS_THREADS");
    SYSTEM_INFO si;
    int n, w, y;
    g_bands_ready = 1;
    g_avx2 = avx2_there();
    GetSystemInfo(&si);
    n = (int)si.dwNumberOfProcessors - 2;   /* leave the EE and the GS thread a core each */
    if (n > 6) n = 6;                       /* 6 and 8 measured the same; fewer hold up better on a busy machine */
    if (e && *e) n = atoi(e);
    if (n > MAXB) n = MAXB;
    if (n < 2) return;
    g_dl = (Cmd *)_aligned_malloc(sizeof(Cmd) * DL_SIZE, 64);
    g_sb = (StateBlk *)_aligned_malloc(sizeof(StateBlk) * SB_N, 64);
    if (!g_dl || !g_sb) return;
    g_sw_ev = CreateEventA(NULL, FALSE, FALSE, NULL);   /* none: gs_bands_sync only spins */
    g_dw_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!g_dw_ev) return;
    for (w = 0; w < n; w++) {
        g_band[w].all = 0; g_band[w].w = w; g_band[w].own = g_band[w].ob;
        for (y = 0; y < NSTRIP; y++) g_band[w].ob[y] = (uint8_t)(y % n == w);   /* strip s to thread s mod n to begin with */
        g_band_solo[w].all = 1; g_band_solo[w].w = w;
        g_bt[w].wake = CreateEventA(NULL, FALSE, FALSE, NULL);
        g_bt[w].dep = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (!g_bt[w].wake || !g_bt[w].dep) return;
    }
    for (w = 0; w < n; w++)
        if (!CreateThread(NULL, 0, band_main, (LPVOID)(intptr_t)w, 0, NULL)) return;   /* the ones started never get work */
    g_nb = n;
}

static void stamp_next(void) {
    if (++g_stamp == 0) {                   /* wrapped: no mark may look current */
        memset(g_mkF, 0, sizeof g_mkF); memset(g_mkZ, 0, sizeof g_mkZ); memset(g_mkT, 0, sizeof g_mkT);
        g_stamp = 1;
    }
}

/* Adds the pages holding pixels x0..x1, y0..y1 (not negative) of a surface to a list (each page once). */
static int rect_pages(const Surf *s, int x0, int y0, int x1, int y1, uint32_t *mk, uint32_t stamp, uint16_t *ls, int n) {
    int r, c, r0, r1, c0, c1;
    uint32_t base, two;
    if (!s->loc || x1 < x0 || y1 < y0) return n;
    r0 = y0 >> s->ph_sh; r1 = y1 >> s->ph_sh; c0 = x0 >> s->pw_sh; c1 = x1 >> s->pw_sh;
    base = s->bp >> 5; two = (s->bp & 31) != 0;          /* a base inside a page puts each page over two */
    if ((int64_t)(r1 - r0 + 1) * (c1 - c0 + 1) >= 512) {  /* that many covers (nearly) everything: take every page */
        uint32_t p;
        for (p = 0; p < 512; p++) if (mk[p] != stamp) { mk[p] = stamp; ls[n++] = (uint16_t)p; }
        return n;
    }
    for (r = r0; r <= r1; r++)
        for (c = c0; c <= c1; c++) {
            uint32_t p = (base + (uint32_t)r * (uint32_t)s->ppr + (uint32_t)c) & 511, k;
            for (k = 0; k <= two; k++, p = (p + 1) & 511)
                if (mk[p] != stamp) { mk[p] = stamp; ls[n++] = (uint16_t)p; }
        }
    return n;
}

/* The layout of a frame or depth buffer is one-to-one over the pixels x <= x1, y <= y1 (no two of them share a
 * memory word): a frame/depth format, x inside the buffer width, and no wrap round the end of memory. */
static int layout_ok(const Surf *s, int psm, int x1, int y1) {
    if (!s->loc) return 1;                  /* not a pixel format: nothing is read or written */
    switch (psm) {
    case GS_PSMCT32: case GS_PSMCT24: case GS_PSMCT16: case GS_PSMCT16S:
    case GS_PSMZ32: case GS_PSMZ24: case GS_PSMZ16: case GS_PSMZ16S: break;
    default: return 0;
    }
    if (s->bp & 31) return 0;
    if (x1 >= (s->ppr << s->pw_sh)) return 0;
    return (s->bp >> 5) + (uint32_t)(y1 >> s->ph_sh) * (uint32_t)s->ppr + (uint32_t)(x1 >> s->pw_sh) < 512;
}
static inline uint32_t layout_key(const Surf *s) { return (s->bp << 8) | (uint32_t)s->ppr; }

/* The texels of one level that coordinates lo..hi (the level's own units) can read after the wrap mode (texel_px). */
static void wrap_range(int mode, int size, int mn, int mx, int lo, int hi, int *a, int *b) {
    switch (mode) {
    case 0: if (lo >= 0 && hi < size) { *a = lo; *b = hi; } else { *a = 0; *b = size - 1; } break;   /* i & (size - 1) */
    case 1: *a = lo < 0 ? 0 : (lo >= size ? size - 1 : lo); *b = hi < 0 ? 0 : (hi >= size ? size - 1 : hi); break;
    case 2:
        if (mn <= mx) { *a = lo < mn ? mn : (lo > mx ? mx : lo); *b = hi < mn ? mn : (hi > mx ? mx : hi); }
        else { *a = 0; *b = mn; }               /* the result is mn or mx */
        break;
    default: *a = 0; *b = mn | mx; break;       /* (i & mn) | mx */
    }
}

/* The range of a texture coordinate over a primitive, in level-0 texels, from its vertices: inside a primitive the
 * coordinate is a convex combination of the vertices' values (UV, or S/Q and T/Q when every Q has the same sign:
 * S/Q = sum (w_i Q_i / Q) (S_i / Q_i) with positive weights that add up to 1). A sprite's S and T go from one vertex
 * to the other at the second vertex's Q. Returns 0 when there is no such bound (mixed or zero Q, huge or NaN values). */
static int tex_range(const Draw *d, int type, const Vtx *q, int *ulo, int *uhi, int *vlo, int *vhi) {
    int i, n = type == 0 ? 1 : (type <= 2 || type == 6) ? 2 : 3, pos = 0, neg = 0;
    double u[3], v[3], umin, umax, vmin, vmax;
    double su = (double)(1 << d->tx.tw), sv = (double)(1 << d->tx.th);
    for (i = 0; i < n; i++) {
        if (d->fst) { u[i] = q[i].u / 16.0; v[i] = q[i].v / 16.0; continue; }
        {
            double qq = type == 6 ? (double)q[1].q : (double)q[i].q;
            if (qq == 0.0) qq = 1.0;            /* frag: a Q of 0 divides by 1 */
            if (qq > 0.0) pos = 1; else if (qq < 0.0) neg = 1; else return 0;   /* NaN */
            u[i] = (double)q[i].s / qq * su; v[i] = (double)q[i].t / qq * sv;
        }
    }
    if (pos && neg) return 0;
    if (!d->fst && type != 6 && type != 0)       /* an interpolated Q of 0 would divide by 1 instead */
        for (i = 0; i < n; i++) if (q[i].q == 0.0f) return 0;
    umin = umax = u[0]; vmin = vmax = v[0];
    for (i = 1; i < n; i++) {
        if (u[i] < umin) umin = u[i];
        if (u[i] > umax) umax = u[i];
        if (v[i] < vmin) vmin = v[i];
        if (v[i] > vmax) vmax = v[i];
    }
    if (!(umin > -1e6 && umax < 1e6 && vmin > -1e6 && vmax < 1e6)) return 0;
    /* floor, the bilinear neighbour (-0.5 and +1) and rounding in the interpolation: two texels either side */
    *ulo = ifloor(umin) - 2; *uhi = ifloor(umax) + 2; *vlo = ifloor(vmin) - 2; *vhi = ifloor(vmax) + 2;
    return 1;
}

/* The pages a primitive's texture reads: every level the filter settings can reach, each over the texels the
 * primitive's coordinates can give (or the whole level when they give no bound), after the wrap modes. */
static int tex_pages(const Draw *d, int type, const Vtx *q, uint32_t *mk, uint32_t stamp, uint16_t *ls) {
    const Tex *t = &d->tx;
    int l, n = 0, top = t->mmin >= 2 ? t->mxl : 0, ulo = 0, uhi = 0, vlo = 0, vhi = 0;
    int known = q ? tex_range(d, type, q, &ulo, &uhi, &vlo, &vhi) : 0;   /* no vertices: every page any primitive can read */
    for (l = 0; l <= top; l++) {
        int a0, a1, b0, b1;
        if (known) {
            wrap_range(t->wms, t->w[l], t->minu, t->maxu, (ulo >> l) - 1, (uhi >> l) + 1, &a0, &a1);
            wrap_range(t->wmt, t->h[l], t->minv, t->maxv, (vlo >> l) - 1, (vhi >> l) + 1, &b0, &b1);
        } else {
            wrap_range(t->wms, t->w[l], t->minu, t->maxu, -1, t->w[l], &a0, &a1);
            wrap_range(t->wmt, t->h[l], t->minv, t->maxv, -1, t->h[l], &b0, &b1);
        }
        n = rect_pages(&t->ms[l], a0, b0, a1, b1, mk, stamp, ls, n);
    }
    return n;
}

/* the pixels a primitive can draw, inside the scissor; 0 when there are none */
static int prim_box(const Draw *d, int type, const Vtx *q, int *bx0, int *by0, int *bx1, int *by1) {
    int x0, y0, x1, y1, i, n = type == 0 ? 1 : (type <= 2 || type == 6) ? 2 : 3;
    int mnx = q[0].x, mxx = q[0].x, mny = q[0].y, mxy = q[0].y;
    for (i = 1; i < n; i++) {
        if (q[i].x < mnx) mnx = q[i].x;
        if (q[i].x > mxx) mxx = q[i].x;
        if (q[i].y < mny) mny = q[i].y;
        if (q[i].y > mxy) mxy = q[i].y;
    }
    switch (type) {
    case 0: x0 = x1 = (mnx + 8) >> 4; y0 = y1 = (mny + 8) >> 4; break;
    case 1: case 2: x0 = (mnx >> 4) - 1; x1 = (mxx >> 4) + 1; y0 = (mny >> 4) - 1; y1 = (mxy >> 4) + 1; break;   /* draw_line stays inside */
    case 6: x0 = (mnx + 15) >> 4; x1 = ((mxx + 15) >> 4) - 1; y0 = (mny + 15) >> 4; y1 = ((mxy + 15) >> 4) - 1; break;
    default: x0 = mnx >> 4; x1 = (mxx + 15) >> 4; y0 = mny >> 4; y1 = (mxy + 15) >> 4; break;
    }
    if (x0 < d->sx0) x0 = d->sx0;
    if (x1 > d->sx1) x1 = d->sx1;
    if (y0 < d->sy0) y0 = d->sy0;
    if (y1 > d->sy1) y1 = d->sy1;
    *bx0 = x0; *by0 = y0; *bx1 = x1; *by1 = y1;
    return x0 <= x1 && y0 <= y1;
}

/* a page's last pending texture read: the per-page table, or the current block if it reads the page */
static inline uint64_t last_read(int p) {
    uint64_t r = g_lastR[p];
    return (g_mkC[p] == g_cstamp && g_cseq > r) ? g_cseq : r;
}

/* The texels one axis of a sprite reads at each pixel column (or row) p0..p1, worked out as draw_sprite, frag and
 * sample_level work them out, after the wrap mode. Of those inside p0..p1 (the pixels the sprite draws on that axis),
 * *any says whether there are some and *dmin gives the least (texel - pixel); *cmax is the largest texel. */
static void spr_axis(const Draw *d, int lvl, int bil, double tq, int p0, int p1, int va, int vb, float sa, float sb,
                     int ua, int ub, int sz_sh, int size, int mode, int mn, int mx, int *any, int *dmin, int *cmax) {
    int p, k;
    for (p = p0; p <= p1; p++) {
        double f = spr_frac(p, va, vb), c;
        int i;
        if (d->fst) c = (ua + (ub - ua) * f) / 16.0;
        else c = (sa + (sb - sa) * f) / tq * (double)(1 << sz_sh);
        if (lvl) { double sc = 1.0 / (double)(1 << lvl); c *= sc; }
        i = bil ? ifloor(c - 0.5) : ifloor(c);
        for (k = 0; k <= bil; k++) {
            int w = wrap_coord(i + k, size, mode, mn, mx);
            if (w > *cmax) *cmax = w;
            if (w >= p0 && w <= p1) { *any = 1; if (w - p < *dmin) *dmin = w - p; }
        }
    }
}

/* A sprite whose texture is its own frame buffer (the same layout, one level, one-to-one over every texel it reads)
 * and that writes no depth: 1 when each texel it reads that it also draws is drawn at or after the pixel reading it
 * (rows top to bottom, each row left to right). In that order every read sees the memory as it was before the sprite,
 * so the band threads can draw it in any order reading a copy taken before it starts. Columns and rows are
 * independent in a sprite, so it is enough that no in-sprite texel row lies above its pixel row, and none on the same
 * row lies to the left (when a column reads inside the sprite at all). */
static int sprite_reads_ahead(const Draw *d, const Vtx *a, const Vtx *b, int x0, int y0, int x1, int y1) {
    const Tex *t = &d->tx;
    int lvl, bil, fr, anyu = 0, anyv = 0, du = INT_MAX, dv = INT_MAX, umax = x1, vmax = y1;
    double tq = d->fst ? 1.0 : ((double)b->q != 0.0 ? (double)b->q : 1.0);   /* the Q frag gives tex_sample */
    if (!d->zmsk || x1 - x0 >= 2048 || y1 - y0 >= 2048) return 0;
    if (tex_pick(t, tq, &lvl, &bil, &fr) != 1) return 0;
    if (t->ms[lvl].loc != d->fs.loc || t->ms[lvl].bp != d->fs.bp || t->ms[lvl].ppr != d->fs.ppr) return 0;
    spr_axis(d, lvl, bil, tq, x0, x1, a->x, b->x, a->s, b->s, a->u, b->u, t->tw, t->w[lvl], t->wms, t->minu, t->maxu, &anyu, &du, &umax);
    spr_axis(d, lvl, bil, tq, y0, y1, a->y, b->y, a->t, b->t, a->v, b->v, t->th, t->h[lvl], t->wmt, t->minv, t->maxv, &anyv, &dv, &vmax);
    if (!layout_ok(&d->fs, d->fpsm, umax, vmax)) return 0;   /* two texels on one word would break the pixel match */
    if (!anyu || !anyv) return 1;           /* nothing it reads is drawn by it */
    return dv > 0 || (dv == 0 && du >= 0);
}

/* Block mode. A block that has drawn BLOCK_AFTER primitives stops tracking pages per primitive when that can be done
 * once for all its primitives: every page its scissor rectangle covers in the frame and depth buffers counts as
 * written by each of them, every page its texture can reach (all levels, the whole wrap range) as read. That is checked
 * like one big primitive (one-to-one layouts, no texture page among the written ones, not two layouts over one page)
 * and its waits are made once; a primitive then only needs its rows. The writes go into the per-page table when the
 * block ends (or whenever something asks, last_write). A superset of each primitive's pages can only add waits. */
#define BLOCK_AFTER 4
static int g_bmode;                         /* the current block: 0 per primitive so far, 1 block mode, -1 cannot */
static int g_bprims;                        /* primitives the current block has drawn */
static uint64_t g_bseq;                     /* its last command in block mode (0 none yet) */
static int g_bhit;                          /* its pages overlap the open host-to-local transfer */
static uint32_t g_bstamp, g_mkBF[512], g_mkBZ[512];
static uint16_t g_lsBF[512], g_lsBZ[512];
static int g_nBF, g_nBZ;

/* a page's last pending write: the per-page table, or the current block if it writes the page in block mode */
static inline uint64_t last_write(int p) {
    uint64_t w = g_lastW[p];
    return (g_bmode == 1 && g_bseq > w && (g_mkBF[p] == g_bstamp || g_mkBZ[p] == g_bstamp)) ? g_bseq : w;
}

static int block_enter(StateBlk *b) {
    const Draw *d = &b->d;
    int i, n;
    uint64_t wait = 0;
    if (!layout_ok(&d->fs, d->fpsm, d->sx1, d->sy1) || (b->zr && !layout_ok(&d->zs, d->zpsm, d->sx1, d->sy1))) return 0;
    if (++g_bstamp == 0) { memset(g_mkBF, 0, sizeof g_mkBF); memset(g_mkBZ, 0, sizeof g_mkBZ); g_bstamp = 1; }
    g_nBF = rect_pages(&d->fs, d->sx0, d->sy0, d->sx1, d->sy1, g_mkBF, g_bstamp, g_lsBF, 0);
    g_nBZ = b->zr ? rect_pages(&d->zs, d->sx0, d->sy0, d->sx1, d->sy1, g_mkBZ, g_bstamp, g_lsBZ, 0) : 0;
    if (b->zr && (d->zs.loc != d->fs.loc || b->kZ != b->kF))   /* two layouts over one page */
        for (i = 0; i < g_nBZ; i++) if (g_mkBF[g_lsBZ[i]] == g_bstamp) return 0;
    n = 0;
    if (d->tme) {
        stamp_next();
        n = tex_pages(d, 0, NULL, g_mkT, g_stamp, g_lsT);
        for (i = 0; i < n; i++) if (g_mkBF[g_lsT[i]] == g_bstamp || g_mkBZ[g_lsT[i]] == g_bstamp) return 0;
    }
    /* the block's reads so far are among these pages (C), so none of its written pages is in C either */
    for (i = 0; i < n; i++) {
        int p = g_lsT[i];
        if (g_lastS[p] > wait) wait = g_lastS[p];   /* a command drawn alone (it may have written a page the block read before) */
        if (g_mkC[p] == g_cstamp) continue;
        g_mkC[p] = g_cstamp; b->lsT[b->nT++] = (uint16_t)p;
        if (g_lastW[p] > wait) wait = g_lastW[p];
        if (g_trx_on && g_mkX[p] == g_trx_stamp) g_ctrx = 1;
    }
    for (i = 0; i < g_nBF; i++) {
        int p = g_lsBF[i];
        if (g_lastR[p] > wait) wait = g_lastR[p];
        if (g_lastS[p] > wait) wait = g_lastS[p];
        if ((g_wloc[p] != d->fs.loc || g_wkey[p] != b->kF) && g_lastW[p] > wait) wait = g_lastW[p];
    }
    for (i = 0; i < g_nBZ; i++) {
        int p = g_lsBZ[i];
        if (g_lastR[p] > wait) wait = g_lastR[p];
        if (g_lastS[p] > wait) wait = g_lastS[p];
        if ((g_wloc[p] != d->zs.loc || g_wkey[p] != b->kZ) && g_lastW[p] > wait) wait = g_lastW[p];
    }
    if (wait > g_min_done && wait > g_after) { g_after = wait; g_st_deps++; }   /* carried by the block's next command */
    for (i = 0; i < g_nBF; i++) { int p = g_lsBF[i]; g_wloc[p] = d->fs.loc; g_wkey[p] = b->kF; }
    for (i = 0; i < g_nBZ; i++) { int p = g_lsBZ[i]; g_wloc[p] = d->zs.loc; g_wkey[p] = b->kZ; }
    g_bhit = g_ctrx;
    if (g_trx_on) {
        for (i = 0; i < g_nBF && !g_bhit; i++) g_bhit = g_mkX[g_lsBF[i]] == g_trx_stamp;
        for (i = 0; i < g_nBZ && !g_bhit; i++) g_bhit = g_mkX[g_lsBZ[i]] == g_trx_stamp;
    }
    g_bseq = 0;
    g_bmode = 1;
    return 1;
}

/* A new set-up block for the registers as they are now; the old block's texture reads go into the per-page table. */
static void state_new(void) {
    StateBlk *b = &g_sb[g_sb_cur];
    int i;
    if (g_bmode == 1 && g_bseq) {           /* the old block's writes in block mode */
        for (i = 0; i < g_nBF; i++) if (g_lastW[g_lsBF[i]] < g_bseq) g_lastW[g_lsBF[i]] = g_bseq;
        for (i = 0; i < g_nBZ; i++) if (g_lastW[g_lsBZ[i]] < g_bseq) g_lastW[g_lsBZ[i]] = g_bseq;
    }
    g_bmode = 0; g_bprims = 0; g_bseq = 0;
    if (g_cseq) for (i = 0; i < b->nT; i++) if (g_lastR[b->lsT[i]] < g_cseq) g_lastR[b->lsT[i]] = g_cseq;   /* the old block's reads */
    g_cseq = 0;
    g_sb_cur = (g_sb_cur + 1) & (SB_N - 1);
    if (g_sb_use[g_sb_cur] > g_min_done) bands_wait(g_sb_use[g_sb_cur]);
    b = &g_sb[g_sb_cur];
    draw_setup(&b->d);
    /* the depth buffer is read or written: frag reads it only for a depth test of GEQUAL or GREATER and writes it only
     * without ZMSK (draw_setup's zacc), so a test of ALWAYS with ZMSK leaves its pages alone */
    b->zr = b->d.zacc;
    b->kF = layout_key(&b->d.fs); b->kZ = layout_key(&b->d.zs);
    b->clx = g_clx_cur;
    if (++g_cstamp == 0) { memset(g_mkC, 0, sizeof g_mkC); g_cstamp = 1; }
    b->nT = 0; b->nS = 0;                   /* the pages its primitives read are added as they come (bands_dispatch) */
    g_ctrx = 0;
    g_dirty = 0;
}

/* The copy a sprite drawn from a copy reads (bands_dispatch): local memory's layout, holding only the texture pages
 * of the last such sprite. One band thread takes it (a CMD_SNAP command) once every earlier command is done (so also
 * the last sprite that read it), and no thread draws anything after it until it is taken. */
static uint8_t *g_snap;
static int snap_ready(void) { return g_snap || (g_snap = (uint8_t *)_aligned_malloc(GS_MEM_SIZE, 64)) != NULL; }
static void snap_copy(const StateBlk *b) {
    int i;
    for (i = 0; i < b->nS; i++) memcpy(g_snap + (size_t)b->lsT[i] * 8192, g_gs_mem + (size_t)b->lsT[i] * 8192, 8192);
}

/* the primitive in S.q, drawn with the current block, to the band threads as command seq */
static void push_cmd(int type, int y0, int y1, uint64_t seq, int solo) {
    Cmd *c = &g_dl[g_dl_pend & (DL_SIZE - 1)];
    c->type = type; c->y0 = y0; c->y1 = y1; c->solo = solo; c->st = g_sb_cur;
    c->after = g_after; g_after = 0;
    memcpy(c->v, S.q, sizeof c->v);
    g_dl_pend = seq;
    g_st_cmds++;
    if (g_dl_pend - g_dl_head >= 16) bands_publish();   /* handed over in groups; gs_bands_flush hands over the rest */
}

static void bands_dispatch(int type) {
    StateBlk *b;
    const Draw *d;
    int x0, y0, x1, y1, nF, nZ = 0, nT = 0, serial, self = 0, i;
    uint64_t seq, wait = 0;
    if (g_moved) bands_home();
    if (g_dirty) state_new();
    b = &g_sb[g_sb_cur];
    d = &b->d;
    if (!prim_box(d, type, S.q, &x0, &y0, &x1, &y1)) return;   /* nothing inside the scissor */
    if (g_dl_pend - g_min_done >= DL_SIZE) bands_wait(g_dl_pend - DL_SIZE + 1);   /* the ring is full */
    seq = g_dl_pend + 1;
    if (g_bmode == 0 && ++g_bprims > BLOCK_AFTER && !block_enter(b)) g_bmode = -1;
    if (g_bmode == 1) {                     /* block mode: the pages were dealt with for the whole block */
        g_bseq = seq;
        if (d->tme) g_cseq = seq;
        g_sb_use[g_sb_cur] = seq;
        if (d->tme && d->tx.indexed) g_clx_use[b->clx] = seq;
        if (g_trx_on && g_bhit) g_trx_wait = seq;
        push_cmd(type, y0, y1, seq, -1);
        return;
    }
    stamp_next();
    nF = rect_pages(&d->fs, x0, y0, x1, y1, g_mkF, g_stamp, g_lsF, 0);
    if (b->zr) nZ = rect_pages(&d->zs, x0, y0, x1, y1, g_mkZ, g_stamp, g_lsZ, 0);
    if (d->tme) nT = tex_pages(d, type, S.q, g_mkT, g_stamp, g_lsT);   /* its texture pages */
    serial = !layout_ok(&d->fs, d->fpsm, x1, y1) || (b->zr && !layout_ok(&d->zs, d->zpsm, x1, y1));
    if (b->zr && (d->zs.loc != d->fs.loc || b->kZ != b->kF))   /* two layouts over one page */
        for (i = 0; i < nZ && !serial; i++) if (g_mkF[g_lsZ[i]] == g_stamp) serial = 1;
    if (d->tme && !serial) {                /* writes into a texture the block reads (its own or an earlier primitive's) */
        for (i = 0; i < nF && !self; i++) { int p = g_lsF[i]; if (g_mkT[p] == g_stamp || g_mkC[p] == g_cstamp) self = 1; }
        for (i = 0; i < nZ && !self; i++) { int p = g_lsZ[i]; if (g_mkT[p] == g_stamp || g_mkC[p] == g_cstamp) self = 1; }
        /* A sprite reading its own frame buffer only ahead of where it draws reads, in drawing order, what was there
         * before it: it is drawn by the band threads from a copy of its texture pages (sprite_reads_ahead). */
        if (self && !(type == 6 && sprite_reads_ahead(d, &S.q[0], &S.q[1], x0, y0, x1, y1) && snap_ready())) serial = 1;
    }
    if (serial) {
        /* Drawn whole by one band thread (every row, in order: what one thread drawing everything does), once the
         * commands drawn by every thread that write a page it reads or writes, or read a page it writes, are done.
         * The commands drawn alone all go to the same thread while any of them runs, so they need not wait for each
         * other; a later command drawn by every thread waits for them (g_lastS). */
        int w = g_solo_w;
        if (g_solo_last <= g_min_done) {    /* none is running: the thread furthest ahead takes them */
            uint64_t best = 0;
            for (i = 0; i < g_nb; i++) if (g_bt[i].done >= best) { best = g_bt[i].done; w = i; }
        }
        for (i = 0; i < nF; i++) { int p = g_lsF[i]; uint64_t r = last_read(p), x = last_write(p); if (r > wait) wait = r; if (x > wait) wait = x; }
        for (i = 0; i < nZ; i++) { int p = g_lsZ[i]; uint64_t r = last_read(p), x = last_write(p); if (r > wait) wait = r; if (x > wait) wait = x; }
        for (i = 0; i < nT; i++) { uint64_t x = last_write(g_lsT[i]); if (x > wait) wait = x; }
        if (wait > g_min_done && wait > g_after) { g_after = wait; g_st_deps++; }
        for (i = 0; i < nF; i++) g_lastS[g_lsF[i]] = seq;
        for (i = 0; i < nZ; i++) g_lastS[g_lsZ[i]] = seq;
        for (i = 0; i < nT; i++) g_lastS[g_lsT[i]] = seq;
        g_solo_w = w; g_solo_last = seq;
        g_sb_use[g_sb_cur] = seq;
        if (d->tme && d->tx.indexed) g_clx_use[b->clx] = seq;
        if (g_trx_on) {
            int hit = 0;
            for (i = 0; i < nF && !hit; i++) hit = g_mkX[g_lsF[i]] == g_trx_stamp;
            for (i = 0; i < nZ && !hit; i++) hit = g_mkX[g_lsZ[i]] == g_trx_stamp;
            for (i = 0; i < nT && !hit; i++) hit = g_mkX[g_lsT[i]] == g_trx_stamp;
            if (hit) g_trx_wait = seq;
        }
        g_st_serial++;
        push_cmd(type, y0, y1, seq, w);
        return;
    }
    for (i = 0; i < nT; i++) {              /* texture pages the block has not read yet join its list and wait for writes still running */
        int p = g_lsT[i];
        if (g_lastS[p] > wait) wait = g_lastS[p];
        if (g_mkC[p] == g_cstamp) continue;
        g_mkC[p] = g_cstamp; b->lsT[b->nT++] = (uint16_t)p;
        if (g_lastW[p] > wait) wait = g_lastW[p];
        if (g_trx_on && g_mkX[p] == g_trx_stamp) g_ctrx = 1;
    }
    if (self) {
        /* A block of its own, reading the copy: first a command that copies its texture pages once every earlier command
         * is done (one thread, the one furthest ahead), then the sprite, which no thread draws (nor anything after it)
         * before the copy is taken. The copy reads the pages at that command: a later IMAGE word or transfer waits for it. */
        uint64_t cp = seq, best = 0;
        int w = 0;
        for (i = 0; i < g_nb; i++) if (g_bt[i].done >= best) { best = g_bt[i].done; w = i; }
        state_new();
        b = &g_sb[g_sb_cur];
        d = &b->d;
        b->d.tx.mem = g_snap;
        b->nS = nT;
        memcpy(b->lsT, g_lsT, sizeof *g_lsT * (size_t)nT);   /* (its own texture list stays empty: b->nT is 0) */
        if (g_dl_pend > g_after) g_after = g_dl_pend;
        g_sb_use[g_sb_cur] = cp;
        push_cmd(CMD_SNAP, 0, 0, cp, w);
        for (i = 0; i < nT; i++) {
            int p = g_lsT[i];
            if (g_lastR[p] < cp) g_lastR[p] = cp;
            if (g_trx_on && g_mkX[p] == g_trx_stamp) g_trx_wait = cp;
        }
        if (g_dl_pend - g_min_done >= DL_SIZE) bands_wait(g_dl_pend - DL_SIZE + 1);   /* the ring is full */
        seq = g_dl_pend + 1;
        g_after = cp;
        nT = 0;                             /* it reads the copy, which no later write touches */
        g_dirty = 1;                        /* the next primitive reads local memory again */
        g_st_snap++;
    }
    /* (a page in the current block's texture is not among these pages, or the primitive would be drawn alone) */
    for (i = 0; i < nF; i++) {
        int p = g_lsF[i];
        if (g_lastR[p] > wait) wait = g_lastR[p];
        if (g_lastS[p] > wait) wait = g_lastS[p];
        if ((g_wloc[p] != d->fs.loc || g_wkey[p] != b->kF) && g_lastW[p] > wait) wait = g_lastW[p];
    }
    for (i = 0; i < nZ; i++) {
        int p = g_lsZ[i];
        if (g_lastR[p] > wait) wait = g_lastR[p];
        if (g_lastS[p] > wait) wait = g_lastS[p];
        if ((g_wloc[p] != d->zs.loc || g_wkey[p] != b->kZ) && g_lastW[p] > wait) wait = g_lastW[p];
    }
    if (wait > g_min_done && wait > g_after) { g_after = wait; g_st_deps++; }
    for (i = 0; i < nF; i++) { int p = g_lsF[i]; g_lastW[p] = seq; g_wloc[p] = d->fs.loc; g_wkey[p] = b->kF; }
    for (i = 0; i < nZ; i++) { int p = g_lsZ[i]; g_lastW[p] = seq; g_wloc[p] = d->zs.loc; g_wkey[p] = b->kZ; }
    if (nT) g_cseq = seq;
    g_sb_use[g_sb_cur] = seq;
    if (d->tme && d->tx.indexed) g_clx_use[b->clx] = seq;
    if (g_trx_on) {                         /* an open host-to-local transfer: its next word waits for this command */
        int hit = g_ctrx;
        for (i = 0; i < nF && !hit; i++) hit = g_mkX[g_lsF[i]] == g_trx_stamp;
        for (i = 0; i < nZ && !hit; i++) hit = g_mkX[g_lsZ[i]] == g_trx_stamp;
        if (hit) g_trx_wait = seq;
    }
    push_cmd(type, y0, y1, seq, -1);
}

/* The PCRTC read-out, in the dispatching thread at its place in the queue: a command for the band threads that reads the
 * picture's pages as a texture read does. */
void gs_readout(void) {
    int i, n = 0, c, x0, y0, x1, y1;
    uint64_t seq, wait = 0;
    Surf s;
    if (!g_nb) { readout_rows(&g_band_all); return; }
    stamp_next();
    for (c = 0; c < 2; c++) if (pcrtc_area(c, &s, &x0, &y0, &x1, &y1)) n = rect_pages(&s, x0, y0, x1, y1, g_mkT, g_stamp, g_lsT, n);
    if (g_dl_pend - g_min_done >= DL_SIZE) bands_wait(g_dl_pend - DL_SIZE + 1);   /* the ring is full */
    seq = g_dl_pend + 1;
    for (i = 0; i < n; i++) {
        int p = g_lsT[i];
        uint64_t w = last_write(p);
        if (w > wait) wait = w;
        if (g_lastS[p] > wait) wait = g_lastS[p];
        g_lastR[p] = seq;
        if (g_trx_on && g_mkX[p] == g_trx_stamp) g_trx_wait = seq;   /* an open host-to-local transfer into the picture */
    }
    if (wait > g_min_done && wait > g_after) g_after = wait;
    push_cmd(CMD_PCRTC, 0, pcrtc_height() - 1, seq, -1);
    g_dirty = 1;                            /* a new block: one in block mode would not look at these reads before it writes */
    gs_bands_flush();
}

static void do_draw(int type) {
    static Draw d;
    if (!g_bands_ready) bands_start();
    if (g_nb) { bands_dispatch(type); return; }
    if (g_dirty) { draw_setup(&d); g_dirty = 0; }   /* the same registers give the same set-up */
    run_prim(&g_band_all, &d, type, S.q);
}

/* The dispatching thread is about to read local memory (a CLUT load): wait for the commands that write it. */
static void bands_mem_read(int psm, uint32_t bp, int bw, int x0, int y0, int x1, int y1) {
    Surf s;
    int i, n;
    uint64_t wait = 0;
    if (!g_nb) return;
    gs_surf(&s, psm, bp, bw);
    stamp_next();
    n = rect_pages(&s, x0, y0, x1, y1, g_mkT, g_stamp, g_lsT, 0);
    for (i = 0; i < n; i++) {
        int p = g_lsT[i];
        if (last_write(p) > wait) wait = last_write(p);
        if (g_lastS[p] > wait) wait = g_lastS[p];
    }
    if (wait > g_min_done) { bands_wait(wait); g_st_waits++; }
}

/* TRXDIR (gs_mem.c): host-to-local waits for the commands that read or write the pages it will write, and keeps them
 * marked while it is open; local-to-local waits for everything (it reads and writes in one go). */
void gs_bands_trx_begin(int dir, int psm, uint32_t bp, int bw, int x0, int y0, int x1, int y1) {
    Surf s;
    int i, n;
    uint64_t wait = 0;
    g_trx_on = 0; g_trx_wait = 0; g_ctrx = 0; g_trx_all = 0;
    if (!g_nb) return;
    if (dir == 2) { if (g_dl_pend > g_min_done) { bands_wait(g_dl_pend); g_st_drains++; } return; }
    if (dir != 0) return;
    gs_surf(&s, psm, bp, bw);
    if (++g_trx_stamp == 0) { memset(g_mkX, 0, sizeof g_mkX); g_trx_stamp = 1; }
    stamp_next();
    n = rect_pages(&s, x0, y0, x1, y1, g_mkT, g_stamp, g_lsT, 0);
    for (i = 0; i < n; i++) {
        int p = g_lsT[i];
        uint64_t r = last_read(p);
        g_mkX[p] = g_trx_stamp;
        if (last_write(p) > wait) wait = last_write(p);
        if (r > wait) wait = r;
        if (g_lastS[p] > wait) wait = g_lastS[p];
    }
    if (wait > g_min_done) { bands_wait(wait); g_st_waits++; }
    if (!g_dirty) {                         /* the current block's texture (and in block mode its written pages) against the new transfer */
        const StateBlk *b = &g_sb[g_sb_cur];
        for (i = 0; i < b->nT; i++) if (g_mkX[b->lsT[i]] == g_trx_stamp) g_ctrx = 1;
        if (g_bmode == 1) {
            g_bhit = g_ctrx;
            for (i = 0; i < g_nBF && !g_bhit; i++) g_bhit = g_mkX[g_lsBF[i]] == g_trx_stamp;
            for (i = 0; i < g_nBZ && !g_bhit; i++) g_bhit = g_mkX[g_lsBZ[i]] == g_trx_stamp;
        }
    }
    g_trx_on = 1;
}

/* A save state was loaded (gs_draw_state; the band threads are idle after gs_sync): a transfer that was open when it
 * was saved has no marked pages here, so until the next TRXDIR each IMAGE word waits for all the drawing. */
static void bands_state_loaded(void) { g_trx_on = 0; g_trx_wait = 0; g_ctrx = 0; g_trx_all = 1; }
/* an IMAGE word of a host-to-local transfer is about to be written */
void gs_bands_trx_write(void) {
    if (g_trx_all && g_dl_pend > g_min_done) { bands_wait(g_dl_pend); g_st_drains++; }
    if (g_trx_wait) { if (g_trx_wait > g_min_done) { bands_wait(g_trx_wait); g_st_waits++; } g_trx_wait = 0; }
}

/* the dispatching thread: hand over the commands written so far (before it says it has applied the queue) */
void gs_bands_flush(void) {
    if (g_nb && g_dl_head != g_dl_pend) bands_publish();
}

/* any thread, after the dispatching thread has applied everything queued: wait until the band threads are done */
long long gs_bands_sync(void) {
    uint64_t target;
    unsigned spins = 0;
    LARGE_INTEGER w0, w1;
    if (!g_nb) return 0;
    target = g_dl_head;
    if (bands_min_done() >= target) return 0;
    QueryPerformanceCounter(&w0);
    while (bands_min_done() < target) {     /* spin a little, then sleep until the band threads get there */
        if (++spins < 4000 || !g_sw_ev) { _mm_pause(); continue; }
        g_sw_want = target;
        InterlockedExchange(&g_sw_on, 1);   /* a full barrier: a band thread sees the flag or we see its count */
        if (bands_min_done() < target) WaitForSingleObject(g_sw_ev, 2);
        InterlockedExchange(&g_sw_on, 0);
    }
    QueryPerformanceCounter(&w1);
    return w1.QuadPart - w0.QuadPart;
}

/* statistics since the last call: band threads' busy time (summed) and their time waiting for each other (in the busy
 * time), the dispatching thread's time waiting for them, commands, the dispatching thread's waits, commands that carry
 * a wait for the band threads, primitives drawn by one thread alone, sprites drawn from a copy, strips moved */
void gs_bands_stats(int *threads, double *busy_ms, double *dep_ms, double *wait_ms, long long *cmds, long long *waits, long long *deps, long long *serial, long long *snap, long long *moved) {
    LARGE_INTEGER f;
    LONGLONG b = 0, dq = 0;
    int w;
    QueryPerformanceFrequency(&f);
    for (w = 0; w < g_nb; w++) { b += g_bt[w].busy; g_bt[w].busy = 0; dq += g_bt[w].depq; g_bt[w].depq = 0; }
    *threads = g_nb ? g_nb : 1;
    *busy_ms = (double)b * 1000.0 / (double)f.QuadPart;
    *dep_ms = (double)dq * 1000.0 / (double)f.QuadPart;
    *wait_ms = (double)g_dw_q * 1000.0 / (double)f.QuadPart; g_dw_q = 0;
    *cmds = g_st_cmds; *waits = g_st_waits + g_st_drains; *deps = g_st_deps; *serial = g_st_serial; *snap = g_st_snap; *moved = g_st_moved;
    g_st_cmds = g_st_waits = g_st_drains = g_st_serial = g_st_snap = g_st_deps = g_st_moved = 0;
}

static inline float bits_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static void kick(uint64_t v, int hasf, int doit) {
    static const int need_tab[8] = { 1, 2, 2, 3, 3, 3, 2, 0 };
    uint64_t at = (S.prmodecont & 1) ? S.prim : S.prmode;
    int type = (int)(S.prim & 7), need = need_tab[type], c = (int)((at >> 9) & 1), fst = (int)((at >> 8) & 1);
    Vtx vx;
    if (!need) return;
    memset(&vx, 0, sizeof vx);
    vx.x = (int)(v & 0xFFFF) - (int)(S.xyoff[c] & 0xFFFF);
    vx.y = (int)((v >> 16) & 0xFFFF) - (int)((S.xyoff[c] >> 32) & 0xFFFF);
    if (hasf) { vx.z = (uint32_t)((v >> 32) & 0xFFFFFF); vx.f = (int)(v >> 56); }
    else { vx.z = (uint32_t)(v >> 32); vx.f = (int)((S.fog >> 56) & 255); }
    vx.r = (int)(S.rgbaq & 255); vx.g = (int)((S.rgbaq >> 8) & 255);
    vx.b = (int)((S.rgbaq >> 16) & 255); vx.a = (int)((S.rgbaq >> 24) & 255);
    vx.q = bits_f((uint32_t)(S.rgbaq >> 32));
    if (fst) { vx.u = (int)(S.uv & 0x3FFF); vx.v = (int)((S.uv >> 16) & 0x3FFF); }
    else { vx.s = bits_f((uint32_t)S.st); vx.t = bits_f((uint32_t)(S.st >> 32)); }
    if (S.nq >= need) {
        if (type == 5) { S.q[1] = S.q[2]; S.nq = 2; }
        else { int i; for (i = 0; i < need - 1; i++) S.q[i] = S.q[i + 1]; S.nq = need - 1; }
    }
    S.q[S.nq++] = vx;
    if (doit && S.nq >= need) {
        do_draw(type);
        if (type != 2 && type != 4 && type != 5) S.nq = 0;
    }
}

/* Applies one general register write. gs_write_reg (gs_thread.c) is what the rest of the machine calls: it queues
 * the write for the drawing thread, which calls this in order. */
/* The PRIM attributes in use (PRIM or PRMODE) and the bits of them draw_setup reads (IIP to CTXT). */
static inline uint64_t cur_at(void) { return (S.prmodecont & 1) ? S.prim : S.prmode; }
#define AT_SETUP 0x3F8ull
/* A register draw_setup reads changed: only then is a new set-up block needed. A per-context register counts only
 * for the context in use, a texture register only while texturing is on (a change of either attribute is itself a
 * change). Writing the value a register already holds changes nothing. */
static inline void set_glob(uint64_t *r, uint64_t v) { if (*r != v) { *r = v; g_dirty = 1; } }
static inline void set_ctx(uint64_t *r, uint64_t v, int c, int tex) {
    if (*r != v) {
        uint64_t at = cur_at();
        *r = v;
        if ((int)((at >> 9) & 1) == c && (!tex || ((at >> 4) & 1))) g_dirty = 1;
    }
}
static inline void set_at(uint64_t *r, uint64_t v) {
    uint64_t a0 = cur_at();
    *r = v;
    if ((a0 ^ cur_at()) & AT_SETUP) g_dirty = 1;
}

/* Applies one general register write. gs_write_reg (gs_thread.c) is what the rest of the machine calls: it queues
 * the write for the drawing thread, which calls this in order. */
void gs_exec_reg(int reg, uint64_t v) {
    int c;
    switch (reg) {
    case 0x00: set_at(&S.prim, v & 0x7FF); S.nq = 0; break;
    case 0x01: S.rgbaq = v; break;
    case 0x02: S.st = v; break;
    case 0x03: S.uv = v; break;
    case 0x04: kick(v, 1, 1); break;
    case 0x05: kick(v, 0, 1); break;
    case 0x06: case 0x07: set_ctx(&S.tex0[reg - 6], v, reg - 6, 1); clut_load(v); break;
    case 0x08: case 0x09: set_ctx(&S.clamp[reg - 8], v, reg - 8, 1); break;
    case 0x0A: S.fog = v; break;
    case 0x0C: kick(v, 1, 0); break;
    case 0x0D: kick(v, 0, 0); break;
    case 0x14: case 0x15: set_ctx(&S.tex1[reg - 0x14], v, reg - 0x14, 1); break;
    case 0x16: case 0x17: {     /* TEX2: PSM, CBP, CPSM, CSM, CSA and CLD of TEX0 */
        const uint64_t m = (0x3Full << 20) | (~0ull << 37);
        c = reg - 0x16;
        set_ctx(&S.tex0[c], (S.tex0[c] & ~m) | (v & m), c, 1);
        clut_load(S.tex0[c]);
        break;
    }
    case 0x18: case 0x19: S.xyoff[reg - 0x18] = v; break;   /* used by the vertices, not the set-up */
    case 0x1A: set_at(&S.prmodecont, v & 1); break;
    case 0x1B: set_at(&S.prmode, v & 0x7F8); break;
    case 0x1C: S.texclut = v; break;                         /* used by CLUT loads, not the set-up */
    case 0x22: set_glob(&S.scanmsk, v); break;
    case 0x34: case 0x35: set_ctx(&S.mip1[reg - 0x34], v, reg - 0x34, 1); break;
    case 0x36: case 0x37: set_ctx(&S.mip2[reg - 0x36], v, reg - 0x36, 1); break;
    case 0x3B: set_glob(&S.texa, v); break;
    case 0x3D: set_glob(&S.fogcol, v); break;
    case 0x3F: break;    /* TEXFLUSH: nothing is cached */
    case 0x40: case 0x41: set_ctx(&S.scissor[reg - 0x40], v, reg - 0x40, 0); break;
    case 0x42: case 0x43: set_ctx(&S.alpha[reg - 0x42], v, reg - 0x42, 0); break;
    case 0x44: set_glob(&S.dimx, v); break;
    case 0x45: set_glob(&S.dthe, v); break;
    case 0x46: set_glob(&S.colclamp, v); break;
    case 0x47: case 0x48: set_ctx(&S.test[reg - 0x47], v, reg - 0x47, 0); break;
    case 0x49: set_glob(&S.pabe, v); break;
    case 0x4A: case 0x4B: set_ctx(&S.fba[reg - 0x4A], v, reg - 0x4A, 0); break;
    case 0x4C: case 0x4D: set_ctx(&S.frame[reg - 0x4C], v, reg - 0x4C, 0); break;
    case 0x4E: case 0x4F: set_ctx(&S.zbuf[reg - 0x4E], v, reg - 0x4E, 0); break;
    case 0x50: case 0x51: case 0x52: case 0x53: gs_trx_reg(reg, v); break;
    case 0x54: gs_exec_hwreg(v); break;
    case GS_REG_READOUT: gs_readout(); break;
    case 0x60: case 0x61: case 0x62: gs_priv_event(reg, v); break;
    default: break;
    }
}

/* save states: the general registers with the vertex queue, and the CLUT (the caller has drained the worker with
 * gs_sync). The expanded CLUT is a cache: a new generation number makes the next textured draw rebuild it. */
void gs_draw_state(StIO *s) {
    ST(s, S); ST(s, g_clut);
    if (st_loading(s)) { g_clut_gen++; g_dirty = 1; bands_state_loaded(); }   /* a new set-up block; see bands_state_loaded */
}
