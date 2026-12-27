/* Developer self-test for the PCRTC read-out (runtime/ps2/pcrtc.c): where the picture goes on the screen, the two
 * fields of a frame-mode picture, the merge of two circuits. Not part of pcx.exe. Build (from a VS developer prompt, in
 * the repo root):
 *   cl /nologo /W3 /Iruntime /Iruntime\ps2 /D_CRT_SECURE_NO_WARNINGS tools\pcrtc_selftest.c runtime\ps2\pcrtc.c /Fe:<out>\pcrtc_selftest.exe
 * It prints PASS or FAIL per check. The registers and local memory are stand-ins: a pixel's colour says where it was
 * read from (red the buffer, green the row, blue the column). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps2_hw.h"
#include "gs_priv.h"
#include "gs_draw.h"

int g_gs_vmode = 2;
static uint64_t g_pmode, g_smode2, g_bg, g_fb[2], g_dp[2];
static int g_field, g_alpha = 0x80, g_scroll, g_stray, g_fail;
static uint32_t *g_px;
static HostFrame g_f;

uint64_t gs_priv_rd(uint32_t pa) {
    switch (pa & 0x1FFF) {
    case 0x0000: return g_pmode;
    case 0x0020: return g_smode2;
    case 0x0070: return g_fb[0];
    case 0x0080: return g_dp[0];
    case 0x0090: return g_fb[1];
    case 0x00A0: return g_dp[1];
    case 0x00E0: return g_bg;
    case 0x1000: return (uint64_t)g_field << 13;
    }
    return 0;
}
void gs_surf(Surf *s, int psm, uint32_t bp, int bw) { (void)s; (void)psm; (void)bp; (void)bw; }
void gs_sync(void) {}
int gs_queue_on(void) { return 0; }
void gs_queue_readout(void) {}
void gs_read_row(int psm, uint32_t bp, int bw, int x, int y, int n, uint32_t *out) {
    int c = bp / 32 == 2, x0, y0, x1, y1;
    Surf s;
    (void)psm; (void)bw;
    if (!pcrtc_area(c, &s, &x0, &y0, &x1, &y1) || x < x0 || y < y0 || x + n - 1 > x1 || y > y1) g_stray++;
    for (int i = 0; i < n; i++) out[i] = (uint32_t)g_alpha << 24 | (uint32_t)(x + i & 0xFF) << 16 | (uint32_t)(y + g_scroll & 0xFF) << 8 | (bp / 32 + 1);
}

static void check(int ok, const char *what) { printf("%s: %s\n", ok ? "PASS" : "FAIL", what); if (!ok) g_fail++; }
static void mode(int vmode, int interlaced, int frame) { g_gs_vmode = vmode; g_smode2 = (uint64_t)(interlaced | frame << 1); }
static void circuit(int n, int dx, int dy, int magh, int magv, int dw, int dh) {
    g_fb[n] = (uint64_t)(n + 1) | 10 << 9;                              /* FBP 1 or 2: red 2 or 3 */
    g_dp[n] = (uint64_t)dx | (uint64_t)dy << 12 | (uint64_t)(magh - 1) << 23 | (uint64_t)(magv - 1) << 27 | (uint64_t)(dw - 1) << 32 | (uint64_t)(dh - 1) << 44;
}
static void show(int fresh) { gs_present(&g_f); gs_present_finish(&g_f, fresh); g_field ^= 1; }
static uint32_t at(int x, int y) { return g_px[y * g_f.w + x]; }
static uint32_t src(int n, int x, int y) { return (uint32_t)(n + 2) << 16 | (uint32_t)(y & 0xFF) << 8 | (uint32_t)(x & 0xFF); }
static int size(int w, int h, double aspect) { return g_f.w == w && g_f.h == h && fabs(g_f.aspect - aspect) < 1e-6; }

int main(void) {
    const double tv = 4.0 / 3.0;
    int i, y, ok;
    g_px = g_f.px = calloc((size_t)4096 * 2048, 4);
    uint32_t *old = calloc((size_t)4096 * 2048, 4);
    g_bg = 0x00302010;                                                  /* red 10, green 20, blue 30 */
#define BG 0x102030u

    g_pmode = 2; mode(2, 1, 1);
    circuit(1, 636, 50, 4, 1, 2560, 448); show(1);
    check(size(640, 448, tv) && at(0, 0) == src(1, 0, 0) && at(639, 447) == src(1, 639, 223), "NTSC at libgs's place fills the picture");
    circuit(1, 652, 58, 5, 1, 2560, 448); show(1);
    check(size(512, 448, tv) && at(0, 0) == src(1, 0, 0) && at(511, 447) == src(1, 511, 223), "so does one 16 clocks and 8 lines off");
    circuit(1, 636, 82, 4, 1, 2560, 384); show(1);
    check(size(640, 448, tv) && at(5, 31) == BG && at(5, 32) == src(1, 5, 0) && at(5, 415) == src(1, 5, 191) && at(5, 416) == BG, "a short picture has borders above and below");
    circuit(1, 636 + 400, 50, 4, 1, 2560, 448); show(1);
    check(g_f.w == 640 + 94 && at(93, 0) == BG && at(94, 0) == src(1, 0, 0) && at(733, 0) == src(1, 639, 0), "a picture moved far to the right is not cut");
    circuit(1, 492, 34, 4, 1, 2880, 480); show(1);
    check(size(720, 480, tv * 1.125 / (480.0 / 448)) && at(719, 479) == src(1, 719, 239), "a 720x480 picture is shown whole, in shape");
    mode(2, 0, 0); circuit(1, 636, 25, 4, 1, 2560, 224); show(1);
    check(size(640, 224, tv) && at(0, 223) == src(1, 0, 223), "240p fills the picture");
    mode(3, 1, 1); circuit(1, 656, 72, 4, 1, 2560, 512); show(1);
    check(size(640, 512, tv), "PAL at libgs's place fills the picture");
    circuit(1, 656, 104, 4, 1, 2560, 448); show(1);
    check(size(640, 512, tv) && at(0, 31) == BG && at(0, 32) == src(1, 0, 0) && at(0, 480) == BG, "448 lines on PAL have borders");
    mode(0x50, 0, 1); circuit(1, 312, 50, 2, 1, 1280, 448); show(1);
    check(size(640, 448, tv) && at(0, 447) == src(1, 0, 447), "480p fills the picture");
    mode(0x52, 0, 1); circuit(1, 306, 24, 1, 1, 1280, 720); show(1);
    check(size(1280, 720, tv), "a mode without a known place fills the picture");
    mode(2, 1, 0); circuit(1, 636, 50, 4, 1, 2560, 448); show(1);
    check(size(640, 448, tv) && at(0, 1) == src(1, 0, 1) && at(0, 447) == src(1, 0, 447), "field mode shows the whole buffer");

    mode(2, 1, 1);
    for (i = 0; i < 6; i++) { memcpy(old, g_px, 640 * 448 * 4); show(i & 1); }
    check(!memcmp(old, g_px, 640 * 448 * 4) && at(0, 2) == src(1, 0, 1) && at(0, 3) == src(1, 0, 1), "a picture held for two fields stays where it is");
    for (i = 0; i < 6; i++) { memcpy(old, g_px, 640 * 448 * 4); g_scroll = g_field * 100; show(1); }     /* the lower field's rows are others */
    for (ok = !memcmp(old, g_px, 640 * 448 * 4), y = 0; y < 448; y++) ok &= at(7, y) == src(1, 7, y / 2 + (y & 1) * 100);
    check(ok, "a still scene drawn anew for each field stands still, each field's rows on its own lines");
    for (i = 0; i < 6 || g_field; i++) { g_scroll = i * 3; show(1); }                                      /* ends with the lower field */
    for (ok = 1, y = 1; y < 448; y++) ok &= at(7, y) == src(1, 7, (y - 1) / 2 + g_scroll);
    check(ok, "in a moving one the lower field is one line lower");
    g_scroll = 0;
    mode(2, 1, 1); circuit(1, 636, 51, 4, 1, 2560, 446);
    for (ok = 1, i = 0; i < 4; i++) {
        const uint32_t *p; int c = 0;
        show(0);
        for (y = 0; (p = gs_picture_row(y, &c)) != NULL; y++) ok &= c == 640 && p[3] == src(1, 3, y / 2);
        ok &= y == 446;
    }
    check(ok, "the rows compared from field to field are the program's own");

    g_pmode = 3 | 1 << 5 | 0x40 << 8; mode(2, 0, 0);                    /* both circuits, ALP 0.5 */
    circuit(0, 636, 25, 8, 1, 1280, 112); circuit(1, 636 + 640, 25 + 56, 4, 1, 1920, 168); show(1);
    check(size(640, 224, tv) && at(0, 0) == ((0x102030u + src(0, 0, 0)) >> 1 & 0x7F7F7F) && at(639, 223) == src(1, 479, 167) && at(0, 223) == BG && at(639, 0) == BG,
          "the picture holds both circuits, the background around them");
    check(at(319, 111) == (((0x02u + 3) / 2) << 16 | (111 + 55) / 2 << 8 | (159 + 159) / 2), "they are merged where both are");
    g_pmode |= 1 << 7; show(1);
    check(at(319, 111) == (((0x02u + 0x10) / 2) << 16 | (111 + 0x20) / 2 << 8 | (159 + 0x30) / 2), "SLBG merges circuit 1 with the background");
    g_pmode = 1; g_alpha = 0; circuit(0, 636, 25, 4, 1, 2560, 224); show(1);
    check(at(9, 9) == BG, "circuit 1's own alpha counts without MMOD");
    g_pmode = 0; show(1);
    check(size(640, 448, tv) && at(1, 1) == BG, "no circuit on: the background");
    check(!g_stray, "nothing is read outside the area given to the page tracking");
    printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail != 0;
}
