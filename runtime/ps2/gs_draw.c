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

void gs_draw_reset(void) {
    memset(&S, 0, sizeof S);
    S.rgbaq = 0x3F80000000000000ull;     /* Q = 1.0 */
    S.prmodecont = 1;                    /* PRIM supplies the attributes (the state after console start-up) */
    memset(g_clut, 0, sizeof g_clut);
    g_clut_gen++;
}

/* ---- CLUT loading (TEX0 / TEX2 with CLD) ---- */
static int psm_indexed(int psm) {
    return psm == GS_PSMT8 || psm == GS_PSMT4 || psm == GS_PSMT8H || psm == GS_PSMT4HL || psm == GS_PSMT4HH;
}
static inline int swap34(int e) { return (e & ~0x18) | ((e & 8) << 1) | ((e & 0x10) >> 1); }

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
    for (i = 0; i < n; i++) {
        int dst = is8 ? i : ((csa & (is32 ? 15 : 31)) * 16 + i), x, y;
        uint32_t raw;
        if (csm == 0) {
            int e;
            if (is32) e = swap34(dst);
            else e = is8 ? swap34(i) : dst;
            x = e & 15; y = e >> 4;
            raw = gs_mem_rd(is32 ? GS_PSMCT32 : (cpsm == 0xA ? GS_PSMCT16S : GS_PSMCT16), cbp, 1, x, y);
        } else {
            int cbw = (int)(S.texclut & 63), cou = (int)((S.texclut >> 6) & 63), cov = (int)((S.texclut >> 12) & 0x3FF);
            raw = gs_mem_rd(GS_PSMCT16, cbp, cbw, cou * 16 + i, cov);
        }
        g_clut[dst & 511] = raw;
    }
    g_clut_gen++;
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
    const uint32_t *clutx;          /* the CLUT as RGBA words (g_clutx) */
} Tex;

static inline uint32_t expand_px(const Tex *t, int fam, uint32_t raw);

/* The CLUT with the stored entries already turned into RGBA (expand_px below), so a CLUT texel is one lookup.
 * It depends on the CLUT contents, its pixel format and TEXA; it is rebuilt when any of them changed. */
static uint32_t g_clutx[512];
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
    t->ta0 = (int)(S.texa & 255); t->aem = (int)((S.texa >> 15) & 1); t->ta1 = (int)((S.texa >> 32) & 255);
    t->indexed = psm_indexed(t->psm);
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
            uint64_t key = (uint64_t)(t->cpsm == 1 ? 1 : is32 ? 0 : 2) | ((uint64_t)t->ta0 << 2) | ((uint64_t)t->ta1 << 10) | ((uint64_t)t->aem << 18) | (1ull << 19);
            if (g_clutx_gen != g_clut_gen || g_clutx_key != key) {
                int fam = is32 ? (t->cpsm == 1 ? GS_PSMCT24 : GS_PSMCT32) : GS_PSMCT16;
                for (i = 0; i < 512; i++) g_clutx[i] = expand_px(t, fam, g_clut[i]);
                g_clutx_gen = g_clut_gen; g_clutx_key = key;
            }
            t->clutx = g_clutx;
        }
    }
}

static inline int wrap_coord(int i, int size, int mode, int mn, int mx) {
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
static inline uint32_t expand_px(const Tex *t, int fam, uint32_t raw) {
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
static inline uint32_t texel_px(const Tex *t, int lvl, int iu, int iv) {
    uint32_t raw;
    iu = wrap_coord(iu, t->w[lvl], t->wms, t->minu, t->maxu);
    iv = wrap_coord(iv, t->h[lvl], t->wmt, t->minv, t->maxv);
    raw = surf_rd(&t->ms[lvl], t->psm, iu, iv);
    if (t->indexed) return t->clutx[(int)(raw + (uint32_t)t->csaoff) & 511];
    return expand_px(t, t->psm, raw);
}

static inline void unpack_px(uint32_t p, int o[4]) { o[0] = p & 255; o[1] = (p >> 8) & 255; o[2] = (p >> 16) & 255; o[3] = (int)(p >> 24); }

static void sample_level(const Tex *t, int lvl, double u, double v, int bilinear, int o[4]) {
    if (lvl) { double sc = 1.0 / (double)(1 << lvl); u *= sc; v *= sc; }   /* level 0: sc is 1.0, multiplying changes nothing */
    if (!bilinear) {
        unpack_px(texel_px(t, lvl, ifloor(u), ifloor(v)), o);
    } else {
        double fu = u - 0.5, fv = v - 0.5;
        int iu = ifloor(fu), iv = ifloor(fv);
        int wu = (int)((fu - iu) * 16.0), wv = (int)((fv - iv) * 16.0), c;
        int a[4], b[4], cc[4], d[4];
        unpack_px(texel_px(t, lvl, iu, iv), a); unpack_px(texel_px(t, lvl, iu + 1, iv), b);
        unpack_px(texel_px(t, lvl, iu, iv + 1), cc); unpack_px(texel_px(t, lvl, iu + 1, iv + 1), d);
        for (c = 0; c < 4; c++)
            o[c] = (a[c] * (16 - wu) * (16 - wv) + b[c] * wu * (16 - wv) + cc[c] * (16 - wu) * wv + d[c] * wu * wv) >> 8;
    }
}

static void tex_sample(const Tex *t, double u, double v, double q, int o[4]) {
    double lod;
    int mmin = t->mmin, lvl;
    /* With no mipmapping the level is always 0, and the minification and magnification filters are the same
     * kind, the LOD below cannot change the result, so the log2 is skipped. */
    if (mmin < 2 && (mmin == 1) == t->mmag) { sample_level(t, 0, u, v, t->mmag, o); return; }
    if (t->lcm) lod = t->k / 16.0;
    else if (q == 1.0) lod = t->k / 16.0;   /* log2(1) is 0, so this is exactly what the line below gives (every ST-less and most sprite fragments) */
    else lod = (q != 0.0 ? -log2(fabs(q)) * (double)(1 << t->l) : 0.0) + t->k / 16.0;
    if (!(lod >= 0.0)) { sample_level(t, 0, u, v, t->mmag, o); return; }   /* negative or NaN (a Q of NaN made (int)lod negative and indexed outside the mip tables) */
    if (mmin < 2) { sample_level(t, 0, u, v, mmin == 1, o); return; }
    lvl = lod >= 7.0 ? 7 : (int)lod;
    if (lvl >= t->mxl) { sample_level(t, t->mxl, u, v, mmin >= 4, o); return; }
    if (mmin == 2 || mmin == 4) { sample_level(t, lvl, u, v, mmin == 4, o); return; }
    {
        int a[4], b[4], c, fr = (int)((lod - lvl) * 16.0);
        sample_level(t, lvl, u, v, mmin == 5, a);
        sample_level(t, lvl + 1, u, v, mmin == 5, b);
        for (c = 0; c < 4; c++) o[c] = (a[c] * (16 - fr) + b[c] * fr) >> 4;
    }
}

/* ---- per-primitive state ---- */
typedef struct {
    int tme, fge, abe, fst, iip, ctx;
    int fpsm, fbw, zpsm, zmsk, zte, ztst, ate, atst, aref, afail, date, datm;
    uint32_t fbp, zbp, fbmsk, zmask;
    int sx0, sy0, sx1, sy1, aa, ab, ac, ad, afix, fba, dthe, clamp, pabe, scanmsk;
    int fogr, fogg, fogb;
    int dm[16];
    Surf fs, zs;                    /* the frame buffer and the depth buffer */
    Tex tx;
} Draw;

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
    d->fba = (int)(S.fba[c] & 1); d->dthe = (int)(S.dthe & 1); d->clamp = (int)(S.colclamp & 1);
    d->pabe = (int)(S.pabe & 1); d->scanmsk = (int)(S.scanmsk & 3);
    d->fogr = (int)(S.fogcol & 255); d->fogg = (int)((S.fogcol >> 8) & 255); d->fogb = (int)((S.fogcol >> 16) & 255);
    for (i = 0; i < 16; i++) { int n = (int)((S.dimx >> (i * 4)) & 7); d->dm[i] = n >= 4 ? n - 8 : n; }
    gs_surf(&d->fs, d->fpsm, d->fbp, d->fbw);
    gs_surf(&d->zs, d->zpsm, d->zbp, d->fbw);   /* the depth buffer shares the frame buffer's width */
    if (d->tme) tex_setup(&d->tx, c);
}

/* ---- the pixel pipeline ---- */
static void fb_decode(int psm, uint32_t raw, int o[4]) {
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
static uint32_t fb_encode(int psm, uint32_t m) {       /* m = ABGR8888 */
    switch (psm) {
    case GS_PSMCT24: case GS_PSMZ24: return m & 0xFFFFFF;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S:
        return ((m >> 3) & 31) | (((m >> 11) & 31) << 5) | (((m >> 19) & 31) << 10) | (((m >> 31) & 1) << 15);
    default: return m;
    }
}
static inline int clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

/* The tests that need the old frame pixel and the depth buffer: the destination alpha test and the depth test
 * (the frame pixel is read only when something uses it). *z is cut to the depth format's width. Returns 0 when
 * the fragment is dropped. */
static __forceinline int frag_tests(const Draw *d, int x, int y, uint32_t *z, int want_old, uint32_t *oldraw, int dest[4]) {
    if (want_old) {
        *oldraw = surf_rd(&d->fs, d->fpsm, x, y);
        fb_decode(d->fpsm, *oldraw, dest);
    } else { *oldraw = 0; dest[0] = dest[1] = dest[2] = dest[3] = 0; }
    if (d->date && d->fpsm != GS_PSMCT24 && d->fpsm != GS_PSMZ24) {
        int bit = (d->fpsm == GS_PSMCT32 || d->fpsm == GS_PSMZ32) ? (int)((*oldraw >> 31) & 1) : (int)((*oldraw >> 15) & 1);
        if (bit != d->datm) return 0;
    }
    *z &= d->zmask;
    if (d->zte) {
        uint32_t zold = surf_rd(&d->zs, d->zpsm, x, y) & d->zmask;
        switch (d->ztst) {
        case 0: return 0;
        case 1: break;
        case 2: if (*z < zold) return 0; break;
        default: if (*z <= zold) return 0; break;
        }
    }
    return 1;
}

static __forceinline void frag(const Draw *d, int x, int y, uint32_t z, int r, int g, int b, int a, int f,
                 double s, double t, double q, double u, double v) {
    int cv[3], av, c, pass_fb = 1, pass_z = 1, rgbonly = 0;
    int dest[4];
    uint32_t oldraw;
    if (x < d->sx0 || x > d->sx1 || y < d->sy0 || y > d->sy1) return;
    if (d->scanmsk == 2 && !(y & 1)) return;
    if (d->scanmsk == 3 && (y & 1)) return;
    /* Without an alpha test nothing the texture gives can stop the fragment (the alpha test is the only thing
     * that looks at the colour before the write), so the destination alpha and depth tests go first and a hidden
     * fragment costs no texture work. With an alpha test they run after it, as the hardware orders them. */
    if (!d->ate && !frag_tests(d, x, y, &z, d->date || d->abe || d->fbmsk, &oldraw, dest)) return;
    cv[0] = r; cv[1] = g; cv[2] = b; av = a;
    if (d->tme) {
        int ct[4];
        const Tex *tx = &d->tx;
        double tu, tv, tq = 1.0;
        if (d->fst) { tu = u; tv = v; }
        else {
            tq = q != 0.0 ? q : 1.0;
            tu = s / tq * (double)(1 << tx->tw); tv = t / tq * (double)(1 << tx->th);
        }
        tex_sample(tx, tu, tv, tq, ct);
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
    if (d->fge) {
        cv[0] = (f * cv[0] + (256 - f) * d->fogr) >> 8;
        cv[1] = (f * cv[1] + (256 - f) * d->fogg) >> 8;
        cv[2] = (f * cv[2] + (256 - f) * d->fogb) >> 8;
    }
    if (d->ate) {
        int ok;
        switch (d->atst) {
        case 0: ok = 0; break;
        case 1: ok = 1; break;
        case 2: ok = av < d->aref; break;
        case 3: ok = av <= d->aref; break;
        case 4: ok = av == d->aref; break;
        case 5: ok = av >= d->aref; break;
        case 6: ok = av > d->aref; break;
        default: ok = av != d->aref; break;
        }
        if (!ok) {
            switch (d->afail) {
            case 0: return;
            case 1: pass_z = 0; break;
            case 2: pass_fb = 0; break;
            default: pass_z = 0; rgbonly = 1; break;
            }
        }
        /* The old pixel is only used by the destination alpha test, blending, the frame mask and RGB-only writes
         * (the last needs the mask too), so a plain write skips the read; dest[] is then unused. */
        if (!frag_tests(d, x, y, &z, d->date || d->abe || d->fbmsk || rgbonly, &oldraw, dest)) return;
    }
    if (pass_fb) {
        uint32_t m, o32, mask = d->fbmsk;
        if (d->abe && !(d->pabe && !(av & 0x80))) {
            for (c = 0; c < 3; c++) {
                int A = d->aa == 0 ? cv[c] : (d->aa == 1 ? dest[c] : 0);
                int B = d->ab == 0 ? cv[c] : (d->ab == 1 ? dest[c] : 0);
                int C = d->ac == 0 ? av : (d->ac == 1 ? dest[3] : d->afix);
                int D = d->ad == 0 ? cv[c] : (d->ad == 1 ? dest[c] : 0);
                int res = (((A - B) * C) >> 7) + D;
                cv[c] = d->clamp ? clamp255(res) : (res & 255);
            }
        }
        if (d->dthe && (d->fpsm == GS_PSMCT16 || d->fpsm == GS_PSMCT16S)) {
            int dv = d->dm[(y & 3) * 4 + (x & 3)];
            for (c = 0; c < 3; c++) cv[c] = clamp255(cv[c] + dv);
        }
        if (d->fba) av |= 0x80;
        m = (uint32_t)cv[0] | ((uint32_t)cv[1] << 8) | ((uint32_t)cv[2] << 16) | ((uint32_t)(av & 255) << 24);
        o32 = (uint32_t)dest[0] | ((uint32_t)dest[1] << 8) | ((uint32_t)dest[2] << 16) | ((uint32_t)dest[3] << 24);
        if (d->fpsm == GS_PSMCT32 || d->fpsm == GS_PSMZ32) o32 = oldraw;
        if (rgbonly) mask |= 0xFF000000u;
        m = (m & ~mask) | (o32 & mask);
        surf_wr(&d->fs, d->fpsm, x, y, fb_encode(d->fpsm, m));
    }
    if (pass_z && !d->zmsk) surf_wr(&d->zs, d->zpsm, x, y, z);
}

/* ---- primitives ---- */
typedef struct { double r, g, b, a, f, z, s, t, q, u, v; } Attr;

static void emit(const Draw *d, int x, int y, const Attr *A, const Vtx *flat, int gouraud) {
    int r, g, b, a;
    double z = A->z;
    uint32_t zi = z <= 0.0 ? 0 : (z >= 4294967295.0 ? 0xFFFFFFFFu : (uint32_t)z);
    if (gouraud) { r = clamp255((int)A->r); g = clamp255((int)A->g); b = clamp255((int)A->b); a = clamp255((int)A->a); }
    else { r = flat->r; g = flat->g; b = flat->b; a = flat->a; }
    frag(d, x, y, zi, r, g, b, a, clamp255((int)A->f), A->s, A->t, A->q, A->u, A->v);
}

#define ATTR_LERP(A, P0, P1, T0) do { \
    (A).r = (P0)->r + ((P1)->r - (P0)->r) * (T0); (A).g = (P0)->g + ((P1)->g - (P0)->g) * (T0); \
    (A).b = (P0)->b + ((P1)->b - (P0)->b) * (T0); (A).a = (P0)->a + ((P1)->a - (P0)->a) * (T0); \
    (A).f = (P0)->f + ((P1)->f - (P0)->f) * (T0); (A).z = (double)(P0)->z + ((double)(P1)->z - (double)(P0)->z) * (T0); \
    (A).s = (P0)->s + ((P1)->s - (P0)->s) * (T0); (A).t = (P0)->t + ((P1)->t - (P0)->t) * (T0); \
    (A).q = (P0)->q + ((P1)->q - (P0)->q) * (T0); (A).u = ((P0)->u + ((P1)->u - (P0)->u) * (T0)) / 16.0; \
    (A).v = ((P0)->v + ((P1)->v - (P0)->v) * (T0)) / 16.0; } while (0)

static void draw_point(const Draw *d, const Vtx *v) {
    Attr A;
    ATTR_LERP(A, v, v, 0.0);
    emit(d, v->x >> 4, v->y >> 4, &A, v, 0);
}

static void draw_line(const Draw *d, const Vtx *a, const Vtx *b) {
    double x0 = a->x / 16.0, y0 = a->y / 16.0, x1 = b->x / 16.0, y1 = b->y / 16.0;
    double dx = x1 - x0, dy = y1 - y0;
    int major_x = fabs(dx) >= fabs(dy), first, last, p;
    double lo = major_x ? fmin(x0, x1) : fmin(y0, y1), hi = major_x ? fmax(x0, x1) : fmax(y0, y1);
    first = (int)ceil(lo - 0.5); last = (int)ceil(hi - 0.5) - 1;
    if (last < first) { first = (int)floor((lo + hi) * 0.5); last = first; }
    for (p = first; p <= last; p++) {
        double c = p + 0.5, t = 0.0;
        Attr A;
        if (major_x && dx != 0.0) t = (c - x0) / dx;
        else if (!major_x && dy != 0.0) t = (c - y0) / dy;
        if (t < 0.0) t = 0.0;
        if (t > 1.0) t = 1.0;
        ATTR_LERP(A, a, b, t);
        if (major_x) emit(d, p, (int)floor(y0 + dy * t), &A, b, d->iip);
        else emit(d, (int)floor(x0 + dx * t), p, &A, b, d->iip);
    }
}

static void draw_tri(const Draw *d, const Vtx *a, const Vtx *b, const Vtx *c) {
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
            int64_t Py = (int64_t)py * 16 + 8, Px0 = (int64_t)minx * 16 + 8;
            int64_t w0 = (int64_t)(v2->x - v1->x) * (Py - v1->y) - (int64_t)(v2->y - v1->y) * (Px0 - v1->x);
            int64_t w1 = (int64_t)(v0->x - v2->x) * (Py - v2->y) - (int64_t)(v0->y - v2->y) * (Px0 - v2->x);
            int64_t w2 = (int64_t)(v1->x - v0->x) * (Py - v0->y) - (int64_t)(v1->y - v0->y) * (Px0 - v0->x);
            int rx0 = minx, rx1 = maxx;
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
                emit(d, px, py, &A, c, d->iip);
            }
        }
    }
}

static void draw_sprite(const Draw *d, const Vtx *a, const Vtx *b) {
    int xmin = a->x < b->x ? a->x : b->x, xmax = a->x < b->x ? b->x : a->x;
    int ymin = a->y < b->y ? a->y : b->y, ymax = a->y < b->y ? b->y : a->y;
    int x0 = (xmin - 8 + 15) >> 4, x1 = ((xmax - 8 + 15) >> 4) - 1;
    int y0 = (ymin - 8 + 15) >> 4, y1 = ((ymax - 8 + 15) >> 4) - 1, px, py;
    if (x0 < d->sx0) x0 = d->sx0;
    if (x1 > d->sx1) x1 = d->sx1;
    if (y0 < d->sy0) y0 = d->sy0;
    if (y1 > d->sy1) y1 = d->sy1;
    /* Sprites are flat (the second vertex's colour) and every fragment has the same Z and fog, so the
     * fragment's fixed parts are built once; the texture coordinates only depend on the column (s, u) or on
     * the row (t, v), so they are computed once per column and per row (the same expressions as per pixel). */
    {
        static double cs[2048], cu[2048];
        double z = b->z;
        uint32_t zi = z <= 0.0 ? 0 : (z >= 4294967295.0 ? 0xFFFFFFFFu : (uint32_t)z);
        int f = clamp255((int)(double)b->f);
        if (x1 - x0 >= 2048) return;    /* cannot happen: the scissor is 11 bits wide */
        if (!d->tme) {   /* the texture coordinates are not used */
            for (py = y0; py <= y1; py++)
                for (px = x0; px <= x1; px++) frag(d, px, py, zi, b->r, b->g, b->b, b->a, f, 0.0, 0.0, 1.0, 0.0, 0.0);
            return;
        }
        for (px = x0; px <= x1; px++) {
            double tx = b->x != a->x ? ((double)(px * 16 + 8 - a->x)) / (double)(b->x - a->x) : 0.0;
            cs[px - x0] = a->s + (b->s - a->s) * tx;
            cu[px - x0] = (a->u + (b->u - a->u) * tx) / 16.0;
        }
        for (py = y0; py <= y1; py++) {
            double ty = b->y != a->y ? ((double)(py * 16 + 8 - a->y)) / (double)(b->y - a->y) : 0.0;
            double st = a->t + (b->t - a->t) * ty, sv = (a->v + (b->v - a->v) * ty) / 16.0;
            for (px = x0; px <= x1; px++) frag(d, px, py, zi, b->r, b->g, b->b, b->a, f, cs[px - x0], st, b->q, cu[px - x0], sv);
        }
    }
}

static void do_draw(int type) {
    static Draw d;
    draw_setup(&d);
    switch (type) {
    case 0: draw_point(&d, &S.q[0]); break;
    case 1: case 2: draw_line(&d, &S.q[0], &S.q[1]); break;
    case 3: case 4: case 5: draw_tri(&d, &S.q[0], &S.q[1], &S.q[2]); break;
    case 6: draw_sprite(&d, &S.q[0], &S.q[1]); break;
    }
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
void gs_exec_reg(int reg, uint64_t v) {
    int c;
    switch (reg) {
    case 0x00: S.prim = v & 0x7FF; S.nq = 0; break;
    case 0x01: S.rgbaq = v; break;
    case 0x02: S.st = v; break;
    case 0x03: S.uv = v; break;
    case 0x04: kick(v, 1, 1); break;
    case 0x05: kick(v, 0, 1); break;
    case 0x06: case 0x07: S.tex0[reg - 6] = v; clut_load(v); break;
    case 0x08: case 0x09: S.clamp[reg - 8] = v; break;
    case 0x0A: S.fog = v; break;
    case 0x0C: kick(v, 1, 0); break;
    case 0x0D: kick(v, 0, 0); break;
    case 0x14: case 0x15: S.tex1[reg - 0x14] = v; break;
    case 0x16: case 0x17: {     /* TEX2: PSM, CBP, CPSM, CSM, CSA and CLD of TEX0 */
        const uint64_t m = (0x3Full << 20) | (~0ull << 37);
        c = reg - 0x16;
        S.tex0[c] = (S.tex0[c] & ~m) | (v & m);
        clut_load(S.tex0[c]);
        break;
    }
    case 0x18: case 0x19: S.xyoff[reg - 0x18] = v; break;
    case 0x1A: S.prmodecont = v & 1; break;
    case 0x1B: S.prmode = v & 0x7F8; break;
    case 0x1C: S.texclut = v; break;
    case 0x22: S.scanmsk = v; break;
    case 0x34: case 0x35: S.mip1[reg - 0x34] = v; break;
    case 0x36: case 0x37: S.mip2[reg - 0x36] = v; break;
    case 0x3B: S.texa = v; break;
    case 0x3D: S.fogcol = v; break;
    case 0x3F: break;    /* TEXFLUSH: nothing is cached */
    case 0x40: case 0x41: S.scissor[reg - 0x40] = v; break;
    case 0x42: case 0x43: S.alpha[reg - 0x42] = v; break;
    case 0x44: S.dimx = v; break;
    case 0x45: S.dthe = v; break;
    case 0x46: S.colclamp = v; break;
    case 0x47: case 0x48: S.test[reg - 0x47] = v; break;
    case 0x49: S.pabe = v; break;
    case 0x4A: case 0x4B: S.fba[reg - 0x4A] = v; break;
    case 0x4C: case 0x4D: S.frame[reg - 0x4C] = v; break;
    case 0x4E: case 0x4F: S.zbuf[reg - 0x4E] = v; break;
    case 0x50: case 0x51: case 0x52: case 0x53: gs_trx_reg(reg, v); break;
    case 0x54: gs_exec_hwreg(v); break;
    case 0x60: case 0x61: case 0x62: gs_priv_event(reg, v); break;
    default: break;
    }
}

/* save states: the general registers with the vertex queue, and the CLUT (the caller has drained the worker with
 * gs_sync). The expanded CLUT is a cache: a new generation number makes the next textured draw rebuild it. */
void gs_draw_state(StIO *s) {
    ST(s, S); ST(s, g_clut);
    if (st_loading(s)) g_clut_gen++;
}
