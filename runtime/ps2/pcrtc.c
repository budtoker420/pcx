/* PCRTC read-out: the two output circuits read the displayed framebuffers
 * from GS local memory (DISPFB1/2, DISPLAY1/2), are merged according to
 * PMODE (ALP, SLBG, MMOD) with BGCOLOR, and handed to the host as one
 * picture (gs_present).
 *
 * Sources: ps2tek (psi-rockin.github.io/ps2tek, register map and SetGsCrt),
 * ps2sdk gs_privileged.h (AFL 2.0, bit layouts), the published PCRTC
 * description in the ps2sdk docs for the merge formula
 * Cout = (Cs - Cd) * A / 128 + Cd, with Cs the circuit 1 colour and Cd the
 * circuit 2 colour (SLBG = 0) or BGCOLOR (SLBG = 1). See docs/SOURCES.md.
 *
 * The picture has the size of the source pixels, without any analogue scaling: the part of the signal a television
 * shows (k_area), with BGCOLOR where no circuit is. Field-read interlace (FFMD = 0) shows the whole frame buffer at
 * once; frame-read interlace puts the fields together in gs_present_finish. The output alpha (AMOD) and the EXT inputs
 * are not modelled.
 *
 * The registers are taken at the call (setup). The rows are then read either at once (gs_present) or by the GS
 * threads in the order of the drawing queue (gs_present_start; gs_readout in gs_draw.c), while the EE goes on. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "ps2_hw.h"
#include "gs_priv.h"
#include "gs_draw.h"

typedef struct Circuit {
    int en;                                /* on, with a rectangle of at least one pixel */
    uint32_t fbp, fbw, psm, dbx, dby;      /* DISPFB */
    int dx, dy, dh, mh, mv, w, h;          /* DISPLAY: position and last line, clocks per pixel, lines per row; pixels in a row, rows */
} Circuit;

static Circuit get_circuit(int n) {
    uint64_t fb = gs_priv_rd(n ? 0x12000090u : 0x12000070u), dp = gs_priv_rd(n ? 0x120000A0u : 0x12000080u);
    uint64_t pm = gs_priv_rd(0x12000000u);
    int dw = (int)(dp >> 32 & 0xFFF);
    Circuit c;
    c.fbp = (uint32_t)(fb & 0x1FF); c.fbw = (uint32_t)(fb >> 9 & 0x3F); c.psm = (uint32_t)(fb >> 15 & 0x1F);
    c.dbx = (uint32_t)(fb >> 32 & 0x7FF); c.dby = (uint32_t)(fb >> 43 & 0x7FF);
    c.dx = (int)(dp & 0xFFF); c.dy = (int)(dp >> 12 & 0x7FF); c.dh = (int)(dp >> 44 & 0x7FF);
    c.mh = (int)(dp >> 23 & 0xF) + 1; c.mv = (int)(dp >> 27 & 3) + 1;
    c.w = (dw + 1) / c.mh; c.h = (c.dh + 1) / c.mv;
    c.en = (pm >> n & 1) && dw > 0 && c.dh > 0 && c.w > 0 && c.h > 0;
    return c;
}

/* The part of the signal a television shows, per video mode, in DISPLAY's units (clocks, raster lines; the interlaced
 * modes' lines are those of both fields): the positions ps2sdk's libgs sets for a 640-pixel picture
 * (GsSetDefaultDisplayEnv) and the size ps2sdk's graph library gives the mode. 480p: libgs's 640 pixels in the middle of
 * the 720, with the lines of the PAL test disc's 480p mode (its 50 to 497 of the signal's 35 to 514). tx, ty: how far off
 * that place a picture still counts as in place (assumed: ps2sdk's two libraries and the test discs differ by up to 24
 * clocks and 8 lines, and a television hides more than that at each edge). total: lines of a frame. */
static const struct Area { int mode, x, y, w, h, tx, ty, total; } k_area[] = {
    { 2,    636, 50, 2560, 448, 24, 8, 525 },
    { 3,    656, 72, 2560, 512, 24, 8, 625 },
    { 0x50, 312, 50, 1280, 448, 12, 8, 525 },
};

/* the picture being read out: its registers as they were at the call. One at a time: the host waits for a picture
 * (gs_present_wait) before it asks for the next. */
static struct {
    Circuit c[2];
    uint32_t bgc, *px;
    int off, alp, mmod, slbg;
    int w, h, rows;                 /* the output picture; rows read into px */
    int x0, y0, sh, sv;             /* its first pixel in DISPLAY's units, and the size of a pixel in them */
    int cx, cy, cw, ch;             /* the circuits' part of it: the rest is border */
    int frame, first;               /* one field of a frame-mode picture: px gets its rows, the output's first, first + 2, ... */
} P;
static volatile LONG g_left;            /* rows not read yet */
static HANDLE g_ready;                  /* set when there are none left */

/* the last four fields of a frame-mode picture (g_cur the newest), and which of them had a new picture */
static uint32_t *g_fld[4];
static size_t g_fld_size;
static int g_cur;
static unsigned g_fresh;

/* one axis of the visible area, a to b, moved by up to tol towards the picture c0 to c1, then widened to hold all of it */
static void fit(int *a, int *b, int c0, int c1, int tol) {
    int s = 0;
    if (c1 - c0 <= *b - *a) {
        if (c1 > *b) s = c1 - *b < tol ? c1 - *b : tol;
        else if (c0 < *a) s = *a - c0 < tol ? c0 - *a : -tol;
    }
    *a += s; *b += s;
    if (c0 < *a) *a = c0;
    if (c1 > *b) *b = c1;
}

static int next_field(size_t n) {       /* room for a field of n pixels: 0 = no memory */
    if (n > g_fld_size) {
        for (int i = 0; i < 4; i++) { free(g_fld[i]); g_fld[i] = calloc(n, 4); }
        g_fld_size = g_fld[0] && g_fld[1] && g_fld[2] && g_fld[3] ? n : 0;
        g_fresh = 0;
    }
    g_cur = (g_cur + 1) & 3;
    return g_fld_size != 0;
}

static void setup(HostFrame *f) {
    uint64_t pmode = gs_priv_rd(0x12000000u), smode2 = gs_priv_rd(0x12000020u), bg = gs_priv_rd(0x120000E0u);
    const int was[] = { P.frame, P.first, P.w, P.h, P.y0, P.cx, P.cy, P.cw, P.ch };
    int interlaced = (int)(smode2 & 1);
    P.bgc = (uint32_t)(bg & 0xFF) << 16 | (uint32_t)(bg >> 8 & 0xFF) << 8 | (uint32_t)(bg >> 16 & 0xFF);
    P.c[0] = get_circuit(0); P.c[1] = get_circuit(1);
    P.alp = (int)(pmode >> 8 & 0xFF); P.mmod = (int)(pmode >> 5 & 1); P.slbg = (int)(pmode >> 7 & 1);
    P.px = f->px; f->aspect = 4.0 / 3.0;
    P.frame = 0; P.first = 0;
    P.off = !P.c[0].en && !P.c[1].en;
    if (P.off) {                                                       /* nothing enabled yet: the video mode's size, background colour */
        P.w = 640; P.h = g_gs_vmode == 3 ? 512 : g_gs_vmode == 0x1A || g_gs_vmode == 0x50 ? 480 : 448;
        P.cx = P.cy = 0; P.cw = P.w; P.ch = P.h;
        snprintf(f->info, sizeof f->info, "PCRTC: display off");
    } else {
        /* The output pixel is the smaller circuit pixel, on that circuit's grid (hx, hy); a frame-mode picture is laid
         * out in raster lines, as its two fields do not show the same ones. */
        const Circuit *hx = NULL, *hy = NULL, *c;
        int x0 = 4096, y0 = 2048, x1 = 0, y1 = 0, ax, ay, bx, by, i;
        P.frame = interlaced && (smode2 >> 1 & 1);
        for (c = P.c; c < P.c + 2; c++) {
            if (!c->en) continue;
            if (!hx || c->mh < hx->mh) hx = c;
            if (!hy || c->mv < hy->mv) hy = c;
            if (c->dx < x0) x0 = c->dx;
            if (c->dy < y0) y0 = c->dy;
            if (c->dx + c->w * c->mh > x1) x1 = c->dx + c->w * c->mh;
            if (c->dy + c->h * c->mv > y1) y1 = c->dy + c->h * c->mv;
        }
        ax = x0; ay = y0; bx = x1; by = y1;                            /* an unknown mode or place: the picture fills the output */
        for (i = 0; i < (int)(sizeof k_area / sizeof k_area[0]); i++) {
            const struct Area *a = &k_area[i];
            int half = !interlaced && a->mode != 0x50;                 /* one field's lines only (240p) */
            if (a->mode != g_gs_vmode || y1 > a->total >> half) continue;
            ax = a->x; bx = a->x + a->w; ay = a->y >> half; by = ay + (a->h >> half);
            fit(&ax, &bx, x0, x1, a->tx); fit(&ay, &by, y0, y1, a->ty >> half);
            f->aspect *= (double)(bx - ax) / a->w / ((double)(by - ay) / (a->h >> half));
        }
        P.sh = hx->mh; P.sv = P.frame ? 1 : hy->mv;
        P.x0 = hx->dx - (hx->dx - ax) / P.sh * P.sh; P.y0 = hy->dy - (hy->dy - ay) / P.sv * P.sv;
        P.cx = (x0 - P.x0) / P.sh; P.cw = (x1 - P.x0 + P.sh - 1) / P.sh - P.cx;
        P.cy = (y0 - P.y0) / P.sv; P.ch = (y1 - P.y0 + P.sv - 1) / P.sv - P.cy;
        P.w = (bx - P.x0) / P.sh; P.h = (by - P.y0) / P.sv;
        if (P.w < P.cx + P.cw) P.w = P.cx + P.cw;
        if (P.h < P.cy + P.ch) P.h = P.cy + P.ch;
        if (P.w > 4096) P.w = 4096;                                    /* the host's buffer: only with two circuits far apart */
        if (P.h > 2048) P.h = 2048;
        if (P.cw > P.w - P.cx) P.cw = P.w - P.cx;
        if (P.ch > P.h - P.cy) P.ch = P.h - P.cy;
        snprintf(f->info, sizeof f->info, "PCRTC %dx%d%s en=%d%d, %dx%d at %d,%d", P.w, P.h,
                 interlaced ? (P.frame ? " i/frame" : " i/field") : "", P.c[0].en, P.c[1].en, P.cw, P.ch, P.cx, P.cy);
    }
    P.rows = P.h;
    if (P.frame) {
        /* Raster line r belongs to the field CSR.FIELD = r & 1: the read-out is at the end of the blanking, so FIELD (it
         * flips where the blanking starts) is already that of the field about to be shown. */
        P.first = ((int)(gs_priv_rd(0x12001000u) >> 13) ^ P.y0) & 1;
        P.rows = (P.h - P.first + 1) / 2;
        if (P.rows > 0 && next_field((size_t)P.w * ((P.h + 1) / 2))) {
            const int now[] = { P.frame, P.first ^ 1, P.w, P.h, P.y0, P.cx, P.cy, P.cw, P.ch };
            if (memcmp(now, was, sizeof now)) g_fresh = 0;             /* the fields before are of no use */
            P.px = g_fld[g_cur];
        } else { P.frame = 0; P.off = 1; P.rows = P.h; }
    }
    f->w = P.w; f->h = P.h;
}

int pcrtc_height(void) { return P.rows; }

/* the pixels circuit n's rows can read: 0 when it reads none */
int pcrtc_area(int n, Surf *s, int *x0, int *y0, int *x1, int *y1) {
    const Circuit *c = &P.c[n];
    if (P.off || !c->en) return 0;
    gs_surf(s, (int)c->psm, c->fbp * 32u, (int)c->fbw);
    *x0 = (int)c->dbx; *y0 = (int)c->dby;
    *x1 = *x0 + c->w - 1; *y1 = *y0 + (c->dh >> P.frame) / c->mv;
    return 1;
}

static uint32_t rgb(uint32_t p) { return (p & 0xFF) << 16 | (p >> 8 & 0xFF) << 8 | (p >> 16 & 0xFF); }

/* a over b by alpha (0x80 = 1.0): (a * alpha + b * (128 - alpha)) / 128 per colour */
static uint32_t merge(uint32_t a, uint32_t b, int alpha) {
    uint32_t out = 0;
    if (alpha >= 0x80) return a;
    for (int s = 0; s <= 16; s += 8) out |= (uint32_t)(((int)(a >> s & 0xFF) * alpha + (int)(b >> s & 0xFF) * (128 - alpha)) / 128) << s;
    return out;
}

/* one row of the picture (of the field, in frame mode), from local memory as it is now */
void pcrtc_row(int y) {
    const int w = P.w, r = P.frame ? P.y0 + P.first + 2 * y : P.y0 + y * P.sv;
    uint32_t src[2][4096], tmp[4096], *row = P.px + (size_t)y * w;
    int from[2] = { 0, 0 }, to[2] = { 0, 0 }, n, x;     /* each circuit's part of the row */
    for (n = 0; n < 2 && !P.off; n++) {
        const Circuit *c = &P.c[n];
        int l = r - c->dy, left = (c->dx - P.x0 + P.sh - 1) / P.sh, end = (c->dx + c->w * c->mh - P.x0 + P.sh - 1) / P.sh;
        if (!c->en || l < 0 || l >= c->h * c->mv) continue;
        if (end > w) end = w;
        if (left >= end) continue;
        from[n] = left; to[n] = end;
        /* in frame mode every line of a field is the next source row */
        l = (int)c->dby + (l >> P.frame) / c->mv;
        if (c->mh == P.sh) gs_read_row((int)c->psm, c->fbp * 32u, (int)c->fbw, (int)c->dbx, l, end - left, src[n] + left);
        else {
            gs_read_row((int)c->psm, c->fbp * 32u, (int)c->fbw, (int)c->dbx, l, c->w, tmp);
            for (x = left; x < end; x++) src[n][x] = tmp[(P.x0 + x * P.sh - c->dx) / c->mh];
        }
    }
    /* circuit 2 on the background, then circuit 1 over that, or over the background alone (SLBG) */
    for (x = 0; x < from[1]; x++) row[x] = P.bgc;
    for (; x < to[1]; x++) row[x] = rgb(src[1][x]);
    for (; x < w; x++) row[x] = P.bgc;
    for (x = from[0]; x < to[0]; x++) row[x] = merge(rgb(src[0][x]), P.slbg ? P.bgc : row[x], P.mmod ? P.alp : (int)(src[0][x] >> 24));
}

/* n rows have been read (any GS thread, which touches the picture no more for them) */
void pcrtc_rows_done(int n) { if (InterlockedExchangeAdd(&g_left, -n) == n) SetEvent(g_ready); }

void gs_present(HostFrame *f) {
    setup(f);
    gs_sync();
    for (int y = 0; y < P.rows; y++) pcrtc_row(y);
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* row y of the circuits' part of the picture, *n pixels: what a program put on the display, whichever field shows it
 * and wherever it is on the screen. NULL past the last. A frame-mode row is the same for both lines it covers. */
const uint32_t *gs_picture_row(int y, int *n) {
    *n = P.cw;
    if (y >= (P.frame ? P.ch & ~1 : P.ch)) return NULL;
    return P.px + (size_t)(P.frame ? ((P.cy - P.first + 1) >> 1) + (y >> 1) : P.cy + y) * P.w + P.cx;
}

/* Once the rows are read: puts the output picture together. fresh: the picture is not the one of the field before.
 *
 * Frame-mode interlace: a console shows this field's rows on every other line and the next field's on the lines between.
 *  - A program that draws a new picture for every field draws the two half a source row apart, or lets them bob. This
 *    field's rows go to their own lines. A line between them keeps the row the last field put there where nothing moves
 *    (that row, the one above and the one below are what they were a frame before): a still scene stands still, with
 *    all of its lines. Where something moves it repeats the row above, as a television's own deinterlacer would.
 *  - A program that shows each picture for two fields or more gets both lines of a pair from the one row, in either
 *    field, so its picture does not move with the field; on a console the eye makes the same of the two.
 * Three new pictures in the last four fields make it the first kind (assumed: one held field is a late picture). */
void gs_present_finish(const HostFrame *f, int fresh) {
    const int w = P.w;
    int y, x, field, first_row, last_row;
    if (!P.frame) return;
    g_fresh = (g_fresh << 1 | (unsigned)(fresh != 0)) & 15;
    field = 0xE880 >> g_fresh & 1;      /* three or four of the four bits set */
    first_row = (P.cy - P.first + 1) >> 1; last_row = (P.cy + P.ch - 1 - P.first) >> 1;
    for (y = 0; y < P.h; y++) {
        uint32_t *o = f->px + (size_t)y * w;
        const uint32_t *now = g_fld[g_cur];
        if (y < P.cy || y >= P.cy + P.ch) { for (x = 0; x < w; x++) o[x] = P.bgc; continue; }
        if (!field) memcpy(o, now + (size_t)clampi(first_row + ((y - P.cy) >> 1), first_row, last_row) * w, (size_t)w * 4);
        else if (!((y ^ P.first) & 1)) memcpy(o, now + (size_t)((y - P.first) >> 1) * w, (size_t)w * 4);
        else {
            const uint32_t *last = g_fld[(g_cur + 3) & 3], *now2 = g_fld[(g_cur + 2) & 3], *last2 = g_fld[(g_cur + 1) & 3];   /* one, two and three fields ago */
            size_t m = (size_t)(y >> 1) * w, a = (size_t)clampi((y - P.first - 1) >> 1, first_row, last_row) * w;
            size_t b = (size_t)clampi((y - P.first + 1) >> 1, first_row, last_row) * w;
            for (x = 0; x < w; x++) o[x] = ((now[a + x] ^ now2[a + x]) | (now[b + x] ^ now2[b + x]) | (last[m + x] ^ last2[m + x])) ? now[a + x] : last[m + x];
        }
    }
}

/* The same picture without waiting for it: the read-out joins the drawing queue, so it sees the memory gs_present
 * would, and the rows are complete once gs_present_wait (any thread, once per picture) returns. f's size is set at once.
 * 0: no GS thread, nothing done. */
int gs_present_start(HostFrame *f) {
    if (!g_ready && !(g_ready = CreateEventA(NULL, FALSE, FALSE, NULL))) return 0;
    if (!gs_queue_on()) return 0;
    setup(f);
    g_left = P.rows;
    gs_queue_readout();
    return 1;
}
void gs_present_wait(void) { WaitForSingleObject(g_ready, INFINITE); }
