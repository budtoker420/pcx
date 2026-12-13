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
 * line); the output alpha (AMOD) and the EXT inputs are not modelled. */
#include <stdio.h>
#include <string.h>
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

static uint32_t sample(const Circuit *c, int x, int y, int frame_rep) {
    if (frame_rep) y >>= 1;
    /* FBP counts 2048-word pages = 32 blocks; FBW is the buffer width in 64-pixel units */
    return gs_read_pixel((int)c->psm, c->fbp * 32u, (int)c->fbw, (int)c->dbx + x, (int)c->dby + y);
}

void gs_present(HostFrame *f) {
    uint64_t pmode = gs_priv_rd(0x12000000u), smode2 = gs_priv_rd(0x12000020u), bg = gs_priv_rd(0x120000E0u);
    uint32_t bgc = (uint32_t)(bg & 0xFF) << 16 | (uint32_t)(bg >> 8 & 0xFF) << 8 | (uint32_t)(bg >> 16 & 0xFF);
    Circuit c[2] = { get_circuit(0), get_circuit(1) };
    int interlaced = (int)(smode2 & 1), frame_rep = interlaced && (smode2 >> 1 & 1);
    int ref = c[0].en ? 0 : 1;
    int w = 0, h = 0;
    if (c[ref].en && c[ref].dw > 0 && c[ref].dh > 0) {
        w = (c[ref].dw + 1) / (c[ref].magh + 1);
        h = (c[ref].dh + 1) / (c[ref].magv + 1);
    }
    if (w < 1 || h < 1 || w > 4096 || h > 2048) {                      /* nothing enabled yet: the video mode's size, background colour */
        w = 640; h = g_gs_vmode == 3 ? 512 : g_gs_vmode == 0x1A || g_gs_vmode == 0x50 ? 480 : 448;
        for (int i = 0; i < w * h; i++) f->px[i] = bgc;
        f->w = w; f->h = h; f->aspect = 4.0 / 3.0;
        snprintf(f->info, sizeof f->info, "PCRTC: display off");
        return;
    }
    int alp = (int)(pmode >> 8 & 0xFF), mmod = (int)(pmode >> 5 & 1), slbg = (int)(pmode >> 7 & 1);
    int rdx = c[ref].dx, rdy = c[ref].dy, rmh = c[ref].magh + 1, rmv = c[ref].magv + 1;
    static uint32_t refrow[4096];   /* the reference circuit's source row, read in one go (w <= 4096 here) */
    for (int y = 0; y < h; y++) {
        uint32_t *row = f->px + (size_t)y * w;
        if (c[ref].en) {   /* the same pixels sample() would read one by one for n == ref */
            const Circuit *r = &c[ref];
            gs_read_row((int)r->psm, r->fbp * 32u, (int)r->fbw, (int)r->dbx, (int)r->dby + (frame_rep ? y >> 1 : y), w, refrow);
        }
        if (c[ref].en && !c[ref ^ 1].en) {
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
            continue;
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
                uint32_t p = n == ref ? refrow[x] : sample(&c[n], sx, sy, frame_rep);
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
    f->w = w; f->h = h; f->aspect = 4.0 / 3.0;
    snprintf(f->info, sizeof f->info, "PCRTC %dx%d%s en=%d%d", w, h, interlaced ? (frame_rep ? " i/frame" : " i/field") : "", c[0].en, c[1].en);
}
