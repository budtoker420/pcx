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
 * Approximations: the picture is read at the source pixel size of the
 * display rectangle (DW+1)/(MAGH+1) by (DH+1)/(MAGV+1), without any
 * analogue scaling; an interlaced picture is shown as the full frame (field
 * read mode reads the frame buffer as it is; frame read mode repeats each
 * line); the output alpha (AMOD) and the EXT inputs are not modelled.
 *
 * The registers are taken at the call (setup). The rows are then read either at once (gs_present) or by the GS
 * threads in the order of the drawing queue (gs_present_start; gs_readout in gs_draw.c), while the EE goes on. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include "ps2_hw.h"
#include "gs_priv.h"
#include "gs_draw.h"

typedef struct Circuit {
    int en;
    uint32_t fbp, fbw, psm, dbx, dby;      /* DISPFB */
    int dx, dy, magh, magv, dw, dh;        /* DISPLAY */
} Circuit;

static Circuit get_circuit(int n) {
    uint64_t fb = gs_priv_rd(n ? 0x12000090u : 0x12000070u), dp = gs_priv_rd(n ? 0x120000A0u : 0x12000080u);
    uint64_t pm = gs_priv_rd(0x12000000u);
    Circuit c;
    c.en = (int)(pm >> n & 1);
    c.fbp = (uint32_t)(fb & 0x1FF); c.fbw = (uint32_t)(fb >> 9 & 0x3F); c.psm = (uint32_t)(fb >> 15 & 0x1F);
    c.dbx = (uint32_t)(fb >> 32 & 0x7FF); c.dby = (uint32_t)(fb >> 43 & 0x7FF);
    c.dx = (int)(dp & 0xFFF); c.dy = (int)(dp >> 12 & 0x7FF); c.magh = (int)(dp >> 23 & 0xF); c.magv = (int)(dp >> 27 & 3);
    c.dw = (int)(dp >> 32 & 0xFFF); c.dh = (int)(dp >> 44 & 0x7FF);
    return c;
}

/* the picture being read out: its registers as they were at the call. One at a time: the host waits for a picture
 * (gs_present_wait) before it asks for the next. */
static struct {
    Circuit c[2];
    uint32_t bgc, *px;
    int off, ref, w, h, frame_rep, alp, mmod, slbg;
} P;
static volatile LONG g_left;            /* rows not read yet */
static HANDLE g_ready;                  /* set when there are none left */

static uint32_t sample(const Circuit *c, int x, int y) {
    if (P.frame_rep) y >>= 1;
    /* FBP counts 2048-word pages = 32 blocks; FBW is the buffer width in 64-pixel units */
    return gs_pixel((int)c->psm, c->fbp * 32u, (int)c->fbw, (int)c->dbx + x, (int)c->dby + y);
}

static void setup(HostFrame *f) {
    uint64_t pmode = gs_priv_rd(0x12000000u), smode2 = gs_priv_rd(0x12000020u), bg = gs_priv_rd(0x120000E0u);
    P.bgc = (uint32_t)(bg & 0xFF) << 16 | (uint32_t)(bg >> 8 & 0xFF) << 8 | (uint32_t)(bg >> 16 & 0xFF);
    P.c[0] = get_circuit(0); P.c[1] = get_circuit(1);
    int interlaced = (int)(smode2 & 1);
    P.frame_rep = interlaced && (smode2 >> 1 & 1);
    P.ref = P.c[0].en ? 0 : 1;
    P.alp = (int)(pmode >> 8 & 0xFF); P.mmod = (int)(pmode >> 5 & 1); P.slbg = (int)(pmode >> 7 & 1);
    P.px = f->px;
    const Circuit *r = &P.c[P.ref];
    int w = 0, h = 0;
    if (r->en && r->dw > 0 && r->dh > 0) {
        w = (r->dw + 1) / (r->magh + 1);
        h = (r->dh + 1) / (r->magv + 1);
    }
    P.off = w < 1 || h < 1 || w > 4096 || h > 2048;                    /* nothing enabled yet: the video mode's size, background colour */
    if (P.off) {
        w = 640; h = g_gs_vmode == 3 ? 512 : g_gs_vmode == 0x1A || g_gs_vmode == 0x50 ? 480 : 448;
        snprintf(f->info, sizeof f->info, "PCRTC: display off");
    } else
        snprintf(f->info, sizeof f->info, "PCRTC %dx%d%s en=%d%d", w, h, interlaced ? (P.frame_rep ? " i/frame" : " i/field") : "", P.c[0].en, P.c[1].en);
    f->w = P.w = w; f->h = P.h = h; f->aspect = 4.0 / 3.0;
}

int pcrtc_height(void) { return P.h; }

/* the pixels circuit n's rows can read: 0 when it reads none */
int pcrtc_area(int n, Surf *s, int *x0, int *y0, int *x1, int *y1) {
    const Circuit *c = &P.c[n];
    if (P.off || !c->en) return 0;
    gs_surf(s, (int)c->psm, c->fbp * 32u, (int)c->fbw);
    *x0 = (int)c->dbx; *y0 = (int)c->dby;
    *x1 = *x0 + (c->dw + 1) / (c->magh + 1) - 1; *y1 = *y0 + (c->dh + 1) / (c->magv + 1) - 1;
    return 1;
}

/* one row of the picture, from local memory as it is now */
void pcrtc_row(int y) {
    const Circuit *c = P.c;
    const int ref = P.ref, w = P.w, alp = P.alp, mmod = P.mmod, slbg = P.slbg;
    const uint32_t bgc = P.bgc;
    int rdx = c[ref].dx, rdy = c[ref].dy, rmh = c[ref].magh + 1, rmv = c[ref].magv + 1;
    uint32_t refrow[4096];          /* the reference circuit's source row, read in one go (w <= 4096 here) */
    uint32_t *row = P.px + (size_t)y * w;
    if (P.off) { for (int x = 0; x < w; x++) row[x] = bgc; return; }
    {   /* the same pixels sample() would read one by one for n == ref (which is on, or the display is off) */
        const Circuit *r = &c[ref];
        gs_read_row((int)r->psm, r->fbp * 32u, (int)r->fbw, (int)r->dbx, (int)r->dby + (P.frame_rep ? y >> 1 : y), w, refrow);
    }
    if (!c[ref ^ 1].en) {
        /* One circuit on (nearly every game): its row blended with the background by the pixel's alpha (circuit
         * 0, as below with have[1] = 0, so the colour behind is BGCOLOR) or shown as it is (circuit 1). The same
         * results as the general loop below, without its work for the other circuit; alpha 0x80 or more leaves
         * the colour unchanged ((cs * 128 + cd * 0) / 128 = cs). */
        for (int x = 0; x < w; x++) {
            uint32_t p = refrow[x], col = (p & 0xFF) << 16 | (p >> 8 & 0xFF) << 8 | (p >> 16 & 0xFF), out = col;
            if (ref == 0) {
                int a = mmod ? alp : (int)(p >> 24);
                if (a > 0x80) a = 0x80;
                if (a < 0x80) {
                    out = 0;
                    for (int s = 0; s <= 16; s += 8) out |= (uint32_t)((((int)(col >> s & 0xFF)) * a + ((int)(bgc >> s & 0xFF)) * (128 - a)) / 128) << s;
                }
            }
            row[x] = out;
        }
        return;
    }
    for (int x = 0; x < w; x++) {
        uint32_t col[2]; int have[2] = { 0, 0 }, a1 = 0x80;
        int px = rdx + x * rmh, py = rdy + y * rmv;                /* the position in display (VCK/line) units */
        for (int n = 0; n < 2; n++) {
            if (!c[n].en) continue;
            int sx, sy;
            if (n == ref) { sx = x; sy = y; }
            else {
                int dx = px - c[n].dx, dy = py - c[n].dy;
                if (dx < 0 || dy < 0) continue;
                sx = dx / (c[n].magh + 1); sy = dy / (c[n].magv + 1);
                if (sx >= (c[n].dw + 1) / (c[n].magh + 1) || sy >= (c[n].dh + 1) / (c[n].magv + 1)) continue;
            }
            uint32_t p = n == ref ? refrow[x] : sample(&c[n], sx, sy);
            have[n] = 1;
            col[n] = (p & 0xFF) << 16 | (p >> 8 & 0xFF) << 8 | (p >> 16 & 0xFF);
            if (n == 0) a1 = (int)(p >> 24);
        }
        uint32_t out;
        if (have[0]) {
            uint32_t cd = (!slbg && have[1]) ? col[1] : bgc;
            if (!c[1].en && !slbg) cd = bgc;
            int a = mmod ? alp : a1;
            if (a > 0x80) a = 0x80;
            out = 0;
            for (int s = 0; s <= 16; s += 8) {
                int cs = (int)(col[0] >> s & 0xFF), cdd = (int)(cd >> s & 0xFF);
                out |= (uint32_t)((cs * a + cdd * (128 - a)) / 128) << s;
            }
        } else out = have[1] ? col[1] : bgc;
        row[x] = out;
    }
}

/* n rows have been read (any GS thread, which touches the picture no more for them) */
void pcrtc_rows_done(int n) { if (InterlockedExchangeAdd(&g_left, -n) == n) SetEvent(g_ready); }

void gs_present(HostFrame *f) {
    setup(f);
    gs_sync();
    for (int y = 0; y < P.h; y++) pcrtc_row(y);
}

/* The same picture without waiting for it: the read-out joins the drawing queue, so it sees the memory gs_present
 * would, and f->px is complete once gs_present_wait (any thread, once per picture) returns. f's size is set at once.
 * 0: no GS thread, nothing done. */
int gs_present_start(HostFrame *f) {
    if (!g_ready && !(g_ready = CreateEventA(NULL, FALSE, FALSE, NULL))) return 0;
    if (!gs_queue_on()) return 0;
    setup(f);
    g_left = P.h;
    gs_queue_readout();
    return 1;
}
void gs_present_wait(void) { WaitForSingleObject(g_ready, INFINITE); }
