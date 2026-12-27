/* Developer self-test for the PS2 GS local memory and software rasteriser.
 * Not part of pcx.exe. Build (from a VS developer prompt, in the repo root):
 *   cl /nologo /W3 /Iruntime /Iruntime\ps2 /D_CRT_SECURE_NO_WARNINGS tools\gs_selftest.c ^
 *      runtime\ps2\gs_mem.c runtime\ps2\gs_draw.c runtime\ps2\gs_thread.c /Fe:<out>\gs_selftest.exe
 * Run: gs_selftest.exe <output folder>   (writes scene*.bmp there, prints PASS/FAIL).
 * The memory tests check that every pixel format round-trips through the
 * swizzled layout, through host transfers and local-to-local copies. The
 * scene drawn into local memory (flat, Gouraud, CLUT-textured and bilinear
 * sprites, alpha blending, depth test, 16-bit with dithering) is dumped via
 * gs_read_pixel for visual inspection. Random sprites are drawn with one thread
 * and with the band threads, with and without AVX2: local memory must match. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps2_hw.h"
#include "gs_draw.h"
#include "ps2_state.h"

void gs_priv_event(int reg, uint64_t v) { (void)reg; (void)v; }
void gs_priv_reset(void) {}
int g_log_level;
void log_msg(const char *fmt, ...) { (void)fmt; }
void st_io(StIO *s, void *p, size_t n) { (void)s; (void)p; (void)n; }
void st_fail(StIO *s, const char *why) { (void)s; (void)why; }
int pcrtc_height(void) { return 0; }        /* no PCRTC read-out here */
int pcrtc_area(int n, Surf *s, int *x0, int *y0, int *x1, int *y1) { (void)n; (void)s; (void)x0; (void)y0; (void)x1; (void)y1; return 0; }
void pcrtc_row(int y) { (void)y; }
void pcrtc_rows_done(int n) { (void)n; }

static int g_fail;
static void check(int ok, const char *what) {
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

static void R(int reg, uint64_t v) { gs_write_reg(reg, v); }
#define XY(x, y) ((uint64_t)((x) * 16) | ((uint64_t)((y) * 16) << 16))
static void vtx(double x, double y, uint32_t z) { R(0x05, (uint64_t)(int)(x * 16) | ((uint64_t)(int)(y * 16) << 16) | ((uint64_t)z << 32)); }
static void rgba(int r, int g, int b, int a) { R(0x01, (uint64_t)r | ((uint64_t)g << 8) | ((uint64_t)b << 16) | ((uint64_t)a << 24) | 0x3F80000000000000ull); }
static void st(double s, double t) { float f[2]; uint64_t q; f[0] = (float)s; f[1] = (float)t; memcpy(&q, f, 8); R(0x02, q); }
static void uv(double u, double v) { R(0x03, (uint64_t)(int)(u * 16) | ((uint64_t)(int)(v * 16) << 16)); }

static int psm_bpp(int psm) {
    switch (psm) {
    case GS_PSMCT32: case GS_PSMZ32: return 32;
    case GS_PSMCT24: case GS_PSMZ24: return 24;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S: return 16;
    case GS_PSMT4: case GS_PSMT4HL: case GS_PSMT4HH: return 4;
    default: return 8;
    }
}
/* upload a w*h image of the given format from a stored-pixel array */
static void upload(int psm, uint32_t bp, int bw, int x0, int y0, int w, int h, const uint32_t *px) {
    int i, bpp = psm_bpp(psm);
    uint8_t *bytes = calloc((size_t)w * h * 4 + 16, 1);
    size_t n = 0, nb, k;
    for (i = 0; i < w * h; i++) {
        uint32_t p = px[i];
        if (bpp == 4) { if (i & 1) bytes[n - 1] |= (uint8_t)((p & 15) << 4); else bytes[n++] = (uint8_t)(p & 15); }
        else { int j; for (j = 0; j < bpp / 8; j++) bytes[n++] = (uint8_t)(p >> (8 * j)); }
    }
    R(0x50, ((uint64_t)bp << 32) | ((uint64_t)bw << 48) | ((uint64_t)psm << 56));
    R(0x51, ((uint64_t)x0 << 32) | ((uint64_t)y0 << 48));
    R(0x52, (uint64_t)w | ((uint64_t)h << 32));
    R(0x53, 0);
    nb = (n + 7) & ~(size_t)7;
    for (k = 0; k < nb; k += 8) { uint64_t q = 0; memcpy(&q, bytes + k, 8); gs_write_hwreg(q); }
    gs_sync();                                           /* the tests read local memory directly: the drawing thread must be done */
    free(bytes);
}

static void download_check(int psm, uint32_t bp, int bw, int w, int h, const uint32_t *ref, const char *name) {
    int bpp = psm_bpp(psm);
    size_t total = ((size_t)w * h * bpp + 7) / 8, got = 0;
    uint8_t *buf = calloc(total + 16, 1);
    uint64_t q;
    int i, ok = 1;
    R(0x50, ((uint64_t)bp << 0) | ((uint64_t)bw << 16) | ((uint64_t)psm << 24));
    R(0x51, 0);
    R(0x52, (uint64_t)w | ((uint64_t)h << 32));
    R(0x53, 1);
    while (gs_read_hwreg(&q)) { if (got + 8 <= total + 16) memcpy(buf + got, &q, 8); got += 8; }
    for (i = 0; i < w * h && ok; i++) {
        uint32_t p = 0;
        if (bpp == 4) p = (buf[i >> 1] >> ((i & 1) * 4)) & 15;
        else { int j; for (j = 0; j < bpp / 8; j++) p |= (uint32_t)buf[i * (bpp / 8) + j] << (8 * j); }
        if (p != ref[i]) ok = 0;
    }
    check(ok, name);
    free(buf);
}

static uint32_t rnd(void) { static uint32_t s = 12345; s = s * 1664525u + 1013904223u; return s >> 8; }

static void fmt_tests(void) {
    static const struct { int psm; uint32_t mask; const char *name; int w, h; } F[] = {
        { GS_PSMCT32, 0xFFFFFFFFu, "CT32", 128, 96 }, { GS_PSMCT24, 0xFFFFFFu, "CT24", 128, 96 },
        { GS_PSMCT16, 0xFFFF, "CT16", 128, 96 }, { GS_PSMCT16S, 0xFFFF, "CT16S", 128, 96 },
        { GS_PSMT8, 0xFF, "T8", 128, 96 }, { GS_PSMT4, 0xF, "T4", 128, 96 },
        { GS_PSMT8H, 0xFF, "T8H", 128, 96 }, { GS_PSMT4HL, 0xF, "T4HL", 128, 96 }, { GS_PSMT4HH, 0xF, "T4HH", 128, 96 },
        { GS_PSMZ32, 0xFFFFFFFFu, "Z32", 128, 96 }, { GS_PSMZ24, 0xFFFFFFu, "Z24", 128, 96 },
        { GS_PSMZ16, 0xFFFF, "Z16", 128, 96 }, { GS_PSMZ16S, 0xFFFF, "Z16S", 128, 96 } };
    int f, i;
    for (f = 0; f < (int)(sizeof F / sizeof F[0]); f++) {
        int n = F[f].w * F[f].h, x, y, ok = 1;
        uint32_t *ref = malloc(sizeof(uint32_t) * n);
        char nm[64];
        for (i = 0; i < n; i++) ref[i] = rnd() & F[f].mask;
        /* host upload then pixel reads */
        gs_reset();
        upload(F[f].psm, 64, 2, 0, 0, F[f].w, F[f].h, ref);
        for (y = 0; y < F[f].h && ok; y++) for (x = 0; x < F[f].w; x++)
            if (gs_mem_rd(F[f].psm, 64, 2, x, y) != ref[y * F[f].w + x]) { ok = 0; break; }
        sprintf(nm, "%s upload -> read", F[f].name); check(ok, nm);
        /* the layout is a bijection: distinct pixels never share storage */
        {
            uint8_t *seen = calloc(1, GS_MEM_SIZE);
            int collide = 0;
            gs_reset();
            for (y = 0; y < F[f].h; y++) for (x = 0; x < F[f].w; x++)
                gs_mem_wr(F[f].psm, 0, 2, x, y, (uint32_t)(x + y * 131) & F[f].mask);
            for (y = 0; y < F[f].h; y++) for (x = 0; x < F[f].w; x++)
                if (gs_mem_rd(F[f].psm, 0, 2, x, y) != ((uint32_t)(x + y * 131) & F[f].mask)) collide++;
            (void)seen; free(seen);
            sprintf(nm, "%s pixel write/read independent", F[f].name); check(collide == 0, nm);
        }
        /* host download */
        if (F[f].psm < GS_PSMZ32 || 1) {
            gs_reset();
            upload(F[f].psm, 64, 2, 0, 0, F[f].w, F[f].h, ref);
            sprintf(nm, "%s upload -> download", F[f].name);
            download_check(F[f].psm, 64, 2, F[f].w, F[f].h, ref, nm);
        }
        free(ref);
    }
    /* local to local copy, with and without overlap direction */
    {
        uint32_t ref[32 * 16];
        int ok = 1, x, y;
        for (i = 0; i < 32 * 16; i++) ref[i] = rnd();
        gs_reset();
        upload(GS_PSMCT32, 0, 1, 0, 0, 32, 16, ref);
        R(0x50, (0ull) | (1ull << 16) | (0ull << 24) | (256ull << 32) | (1ull << 48) | (0ull << 56));
        R(0x51, 0); R(0x52, 32ull | (16ull << 32)); R(0x53, 2); gs_sync();
        for (y = 0; y < 16; y++) for (x = 0; x < 32; x++)
            if (gs_mem_rd(GS_PSMCT32, 256, 1, x, y) != ref[y * 32 + x]) ok = 0;
        check(ok, "local-to-local copy CT32");
    }
}

/* ---- PNG writer (stored deflate blocks) ---- */
static uint32_t crc_tab[256];
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) {
    size_t i;
    if (!crc_tab[1]) { uint32_t k, j; for (k = 0; k < 256; k++) { uint32_t v = k; for (j = 0; j < 8; j++) v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1; crc_tab[k] = v; } }
    c = ~c;
    for (i = 0; i < n; i++) c = crc_tab[(c ^ p[i]) & 255] ^ (c >> 8);
    return ~c;
}
static void chunk(FILE *f, const char *t, const uint8_t *d, uint32_t n) {
    uint8_t h[8] = { (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n, (uint8_t)t[0], (uint8_t)t[1], (uint8_t)t[2], (uint8_t)t[3] };
    uint32_t c;
    uint8_t cb[4];
    fwrite(h, 1, 8, f); if (n) fwrite(d, 1, n, f);
    c = crc(0, (const uint8_t *)h + 4, 4);
    { uint32_t cc = ~c, i; /* continue crc over data */
      cc = ~crc(0, (const uint8_t *)h + 4, 4); (void)cc; (void)i; }
    { uint8_t *tmp = malloc(n + 4); memcpy(tmp, t, 4); if (n) memcpy(tmp + 4, d, n); c = crc(0, tmp, n + 4); free(tmp); }
    cb[0] = (uint8_t)(c >> 24); cb[1] = (uint8_t)(c >> 16); cb[2] = (uint8_t)(c >> 8); cb[3] = (uint8_t)c;
    fwrite(cb, 1, 4, f);
}
static void write_png(const char *path, const uint32_t *abgr, int w, int h, int scale) {
    int W = w * scale, H = h * scale, x, y;
    size_t rawn = (size_t)H * (1 + (size_t)W * 3), pos = 0, i;
    uint8_t *raw = malloc(rawn), *z, hdr[13];
    size_t zn, zp = 0;
    uint32_t a = 1, b = 0;
    FILE *f;
    for (y = 0; y < H; y++) {
        raw[pos++] = 0;
        for (x = 0; x < W; x++) { uint32_t p = abgr[(y / scale) * w + x / scale]; raw[pos++] = (uint8_t)p; raw[pos++] = (uint8_t)(p >> 8); raw[pos++] = (uint8_t)(p >> 16); }
    }
    zn = 2 + rawn + (rawn / 65535 + 1) * 5 + 4;
    z = malloc(zn);
    z[zp++] = 0x78; z[zp++] = 1;
    for (i = 0; i < rawn; i += 65535) {
        size_t n = rawn - i < 65535 ? rawn - i : 65535;
        z[zp++] = (i + n >= rawn); z[zp++] = (uint8_t)n; z[zp++] = (uint8_t)(n >> 8); z[zp++] = (uint8_t)~n; z[zp++] = (uint8_t)(~n >> 8);
        memcpy(z + zp, raw + i, n); zp += n;
    }
    for (i = 0; i < rawn; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
    z[zp++] = (uint8_t)(b >> 8); z[zp++] = (uint8_t)b; z[zp++] = (uint8_t)(a >> 8); z[zp++] = (uint8_t)a;
    hdr[0] = (uint8_t)(W >> 24); hdr[1] = (uint8_t)(W >> 16); hdr[2] = (uint8_t)(W >> 8); hdr[3] = (uint8_t)W;
    hdr[4] = (uint8_t)(H >> 24); hdr[5] = (uint8_t)(H >> 16); hdr[6] = (uint8_t)(H >> 8); hdr[7] = (uint8_t)H;
    hdr[8] = 8; hdr[9] = 2; hdr[10] = hdr[11] = hdr[12] = 0;
    f = fopen(path, "wb");
    if (f) {
        fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
        chunk(f, "IHDR", hdr, 13); chunk(f, "IDAT", z, (uint32_t)zp); chunk(f, "IEND", NULL, 0);
        fclose(f);
    }
    free(raw); free(z);
}

static void dump(const char *dir, const char *name, int psm, uint32_t bp, int bw, int w, int h, int scale) {
    uint32_t *px = malloc(sizeof(uint32_t) * w * h);
    int x, y;
    char path[512];
    for (y = 0; y < h; y++) for (x = 0; x < w; x++) px[y * w + x] = gs_read_pixel(psm, bp, bw, x, y);
    sprintf(path, "%s\\%s.png", dir, name);
    write_png(path, px, w, h, scale);
    free(px);
}

static int swap34(int e) { return (e & ~0x18) | ((e & 8) << 1) | ((e & 0x10) >> 1); }

static void scene(const char *dir) {
    uint32_t tex8[64 * 64], clut[256], c4[32 * 32], i;
    int x, y;
    gs_reset();
    /* frame: 320x240 CT32 at page 0, Z32 at page 40; context 1 */
    R(0x4C, 0ull | (5ull << 16) | ((uint64_t)GS_PSMCT32 << 24));
    R(0x4E, 40ull | (0ull << 24));                      /* Z32 */
    R(0x18, 0);
    R(0x40, 0ull | (319ull << 16) | (0ull << 32) | (239ull << 48));
   R(0x46, 1);
    /* background gradient via a Gouraud sprite-less pair of triangles: flat grey sprite */
    R(0x00, 6); rgba(40, 40, 60, 128); vtx(0, 0, 0); vtx(320, 240, 0);
    R(0x47, (1ull << 16) | (3ull << 17));               /* ZTE, GREATER */
    /* depth test pair: near (z=2000) first, far (z=1000) later must stay hidden */
    R(0x00, 3);
    rgba(255, 0, 0, 128); vtx(10, 10, 2000); vtx(110, 20, 2000); vtx(40, 100, 2000);
    rgba(0, 255, 0, 128); vtx(20, 30, 1000); vtx(120, 50, 1000); vtx(60, 120, 1000);
    /* Gouraud triangle */
    R(0x00, 3 | 8);
    rgba(255, 0, 0, 128); vtx(140, 10, 3000); rgba(0, 255, 0, 128); vtx(230, 30, 3000); rgba(0, 0, 255, 128); vtx(170, 110, 3000);
    /* palette (256 entries, CSM1): raster position swap34(i) holds entry i */
    for (i = 0; i < 256; i++) {
        uint32_t r = (i * 3) & 255, g = (255 - i) & 255, b = ((i >> 4) * 17) & 255;
        clut[swap34((int)i)] = 0x80000000u | (b << 16) | (g << 8) | r;
    }
    upload(GS_PSMCT32, 5000, 1, 0, 0, 16, 16, clut);
    for (y = 0; y < 64; y++) for (x = 0; x < 64; x++) tex8[y * 64 + x] = (uint32_t)(((x >> 3) ^ (y >> 3)) & 1 ? (x + y * 2) & 255 : (x * 4) & 255);
    upload(GS_PSMT8, 4096, 1, 0, 0, 64, 64, tex8);
    /* TEX0: TBP0 4096, TBW 1, T8, 64x64, TCC, DECAL; CBP 5000, CT32, CSM1, CLD 1 */
    R(0x06, 4096ull | (1ull << 14) | ((uint64_t)GS_PSMT8 << 20) | (6ull << 26) | (6ull << 30) | (1ull << 34) | (1ull << 35) |
            (5000ull << 37) | (0ull << 51) | (1ull << 61));
    R(0x08, 0);
    R(0x00, 6 | 16 | 256);                               /* sprite, TME, FST */
    rgba(128, 128, 128, 128); uv(0, 0); vtx(10, 130, 4000); uv(64, 64); vtx(74, 194, 4000);
    /* the same texture scaled 2x with bilinear filtering (TEX1 MMAG=1) */
    R(0x14, (1ull << 5) | (1ull << 6));
    uv(0, 0); vtx(90, 130, 4000); uv(64, 64); vtx(218, 258 - 0, 4000);
    R(0x14, 0);
    /* 4-bit texture with its own 16-colour CLUT (CSA 1), ST coordinates, modulate */
    for (i = 0; i < 32 * 32; i++) c4[i] = ((i % 32) / 4 + (i / 32) / 4) & 15;
    upload(GS_PSMT4, 4200, 1, 0, 0, 32, 32, c4);
    for (i = 0; i < 16; i++) clut[i] = 0;
    {   /* 4-bit CLUT, CSA 1: entry n sits at raster position swap34(n) */
        uint32_t pal[256]; memset(pal, 0, sizeof pal);
        for (i = 0; i < 16; i++) pal[swap34((int)(16 + i))] = 0x80000000u | ((i * 17) << 16) | ((255 - i * 17) << 8) | (i * 17);
        upload(GS_PSMCT32, 5100, 1, 0, 0, 16, 16, pal);
    }
    R(0x06, 4200ull | (1ull << 14) | ((uint64_t)GS_PSMT4 << 20) | (5ull << 26) | (5ull << 30) | (1ull << 34) | (0ull << 35) |
            (5100ull << 37) | (1ull << 56) | (1ull << 61));
    R(0x00, 6 | 16);                                     /* sprite, TME, ST */
    rgba(200, 255, 200, 128);
    R(0x02, 0); R(0x01, 0x3F80000000000000ull | 0xC8 | (0xFFull << 8) | (0xC8ull << 16) | (0x80ull << 24));
    vtx(240, 10, 4000);
    R(0x02, 0x3F8000003F800000ull);
    vtx(304, 74, 4000);
    /* alpha blended quad over the texture: Cs*As + Cd*(1-As) with As = 0x40 */
    R(0x42, 0ull | (1ull << 2) | (0ull << 4) | (1ull << 6));
    R(0x00, 6 | 64);
    rgba(255, 255, 0, 0x40); vtx(40, 160, 5000); vtx(150, 220, 5000);
    /* point, lines, a fan */
    R(0x00, 1); rgba(255, 255, 255, 128); vtx(230, 130, 6000); vtx(300, 200, 6000);
    R(0x00, 2); rgba(0, 255, 255, 128); vtx(240, 210, 6000); vtx(260, 230, 6000); vtx(300, 215, 6000);
    R(0x00, 0); rgba(255, 128, 0, 128); vtx(310.5, 120.5, 6000);
    printf("bg pixel %08x\n", gs_read_pixel(GS_PSMCT32, 0, 5, 300, 100));
    dump(dir, "scene", GS_PSMCT32, 0, 5, 320, 240, 2);

    /* 16-bit frame with ordered dithering: a grey ramp */
    R(0x4C, 100ull | (1ull << 16) | ((uint64_t)GS_PSMCT16 << 24));
    R(0x4E, 0ull | (1ull << 32));
    R(0x45, 1);
    R(0x44, 0x0000000000000000ull | 0x0A0B0A0B0A0Bull * 0);   /* default matrix: zeros */
    R(0x44, 0x7C4A3F2D5B1ED069ull & 0x7777777777777777ull);
    R(0x47, 0); R(0x46, 1);
    R(0x00, 3 | 8);
    rgba(0, 0, 0, 128); vtx(0, 0, 0); rgba(250, 250, 250, 128); vtx(63, 0, 0); rgba(0, 0, 0, 128); vtx(0, 31, 0);
    rgba(250, 250, 250, 128); vtx(63, 0, 0); rgba(250, 250, 250, 128); vtx(63, 31, 0); vtx(0, 31, 0);
    dump(dir, "scene16", GS_PSMCT16, 3200, 1, 64, 32, 8);
}

/* CLUT palettes: each is uploaded at CBP the way gsKit (gsKit_texture_upload) and librw do it, 8x2 for a 4-bit texture and
 * 16x16 with entries 8-15 and 16-23 of each 32 exchanged for an 8-bit one, whatever the palette's format, then a texture
 * whose texels are their own index is drawn one to one; every pixel must have its own entry's colour. CSM2: one row.
 * With csa the 256 entries are loaded for an 8-bit texture first; the 4-bit one loads nothing (CLD 0) and picks its 16 by
 * CSA (ps2tek: "CLUT entry offset/16"). What a load itself reads with a CSA of not 0 is assumed and not tested here. */
static void clut_case(int tpsm, int cpsm, int csm2, int csa, const char *name) {
    static const uint32_t cbp = 5000, tbp = 4096;
    int n = tpsm == GS_PSMT4 && !csa ? 16 : 256, is32 = cpsm == GS_PSMCT32, i, ok = 1;
    uint32_t pal[256], up[256], tex[256];
    gs_reset();
    for (i = 0; i < 64 * 64; i++) gs_mem_wr(cpsm, cbp, 1, i & 63, i >> 6, 0xDEAD);     /* what lies around the palette shows when read */
    for (i = 0; i < 256; i++) { tex[i] = (uint32_t)(i & (tpsm == GS_PSMT4 ? 15 : 255)); pal[i] = is32 ? 0x80000000u | (uint32_t)(i * 0x010203 + 0x100) : 0x8000u | (uint32_t)(i * 97 + 5); }
    for (i = 0; i < n; i++) up[n == 256 && !csm2 ? swap34(i) : i] = pal[i];
    if (csm2) upload(cpsm, cbp, 1, 0, 0, n, 1, up);
    else upload(cpsm, cbp, 1, 0, 0, n == 16 ? 8 : 16, n == 16 ? 2 : 16, up);
    upload(tpsm, tbp, 2, 0, 0, 16, 16, tex);
    R(0x4C, 1ull << 16); R(0x4E, 40ull | (1ull << 32)); R(0x18, 0); R(0x40, (15ull << 16) | (15ull << 48));
    R(0x1A, 1); R(0x46, 1); R(0x47, 0); R(0x14, 0); R(0x08, 0); R(0x3B, 0x80ull << 32);
    R(0x1C, 1);                                          /* TEXCLUT: CBW 1, row 0 (CSM2) */
    for (i = csa ? 0 : 1; i < 2; i++)
        R(0x06, tbp | (2ull << 14) | ((uint64_t)(i ? tpsm : GS_PSMT8) << 20) | (4ull << 26) | (4ull << 30) | (1ull << 34) | (1ull << 35) |
                ((uint64_t)cbp << 37) | ((uint64_t)cpsm << 51) | ((uint64_t)csm2 << 55) | ((uint64_t)(i ? csa : 0) << 56) | ((uint64_t)(i ? !csa : 1) << 61));
    R(0x00, 6 | 16 | 256); uv(0, 0); vtx(0, 0, 0); uv(16, 16); vtx(16, 16, 0);
    for (i = 0; i < 256; i++) {
        uint32_t p = pal[csa * 16 + tex[i]], want = is32 ? p : ((p & 31) << 3) | ((p >> 5 & 31) << 11) | ((p >> 10 & 31) << 19) | 0x80000000u;
        if (gs_read_pixel(GS_PSMCT32, 0, 1, i & 15, i >> 4) != want) ok = 0;
    }
    check(ok, name);
}
static void clut_tests(void) {
    clut_case(GS_PSMT4, GS_PSMCT32, 0, 0, "CLUT T4, CT32 palette 8x2");
    clut_case(GS_PSMT4, GS_PSMCT16, 0, 0, "CLUT T4, CT16 palette 8x2");
    clut_case(GS_PSMT4, GS_PSMCT16S, 0, 0, "CLUT T4, CT16S palette 8x2");
    clut_case(GS_PSMT8, GS_PSMCT32, 0, 0, "CLUT T8, CT32 palette 16x16");
    clut_case(GS_PSMT8, GS_PSMCT16, 0, 0, "CLUT T8, CT16 palette 16x16");
    clut_case(GS_PSMT8, GS_PSMCT16S, 0, 0, "CLUT T8, CT16S palette 16x16");
    clut_case(GS_PSMT4, GS_PSMCT16, 1, 0, "CLUT T4, CSM2 palette 16x1");
    clut_case(GS_PSMT4, GS_PSMCT32, 0, 5, "CLUT T4, CSA 5 of a loaded CT32 palette");
    clut_case(GS_PSMT4, GS_PSMCT16, 0, 15, "CLUT T4, CSA 15 of a loaded CT16 palette");
}

/* Random textured sprites with random settings (blend, alpha, destination alpha and depth tests, AFAIL, masks, FBA, PABE,
 * COLCLAMP, SCANMSK, dither, texture function, filter, wrap, formats), magnified or one to one so that the band threads draw
 * them with their row routines, some without a texture, at any start and width. Prints a checksum of local memory every 50 sprites. */
static uint32_t pick(const uint32_t *v, int n) { return v[rnd() % (uint32_t)n]; }
static int fuzz(void) {
    static const uint32_t alphas[] = { 0, 0, 0, 1, 64, 127, 128, 129, 254, 255 }, zv[] = { 0, 1, 0x7FFF, 0x8000, 0xFFFF, 0x10000, 0x7FFFFFFF, 0x80000000u, 0xFFFFFFFFu };
    static const uint32_t zpsm[] = { GS_PSMZ32, GS_PSMZ24, GS_PSMZ16, GS_PSMZ16S }, fpsm[] = { GS_PSMCT32, GS_PSMCT32, GS_PSMCT32, GS_PSMCT32, GS_PSMZ32, GS_PSMCT24, GS_PSMCT16, GS_PSMCT16S };
    uint32_t px[64 * 64], clut[256], i, n;
    gs_reset();
    for (n = 0; n < 8000; n++) {
        if (!(n % 400)) {                                /* fresh contents; depths and alphas from short lists, so that tests go both ways */
            gs_sync();
            for (i = 0; i < GS_MEM_SIZE / 4; i++) ((uint32_t *)g_gs_mem)[i] = (rnd() & 0xFFFFFF) | pick(alphas, 10) << 24;
            for (i = 150 * 2048; i < 170 * 2048; i++) ((uint32_t *)g_gs_mem)[i] = pick(zv, 9) ^ (rnd() & 1 ? 0 : rnd() & 0x10001);
            for (i = 0; i < 256; i++) clut[i] = (rnd() & 0xFFFFFF) | pick(alphas, 10) << 24;
            for (i = 0; i < 64 * 64; i++) px[i] = rnd() & 255;
            upload(GS_PSMCT32, 13000, 1, 0, 0, 16, 16, clut); upload(GS_PSMT8, 12000, 1, 0, 0, 64, 64, px);
            for (i = 0; i < 64 * 64; i++) px[i] = clut[px[i]];
            upload(GS_PSMCT32, 12200, 1, 0, 0, 64, 64, px);
        }
        if (!(rnd() & 1) || !(n % 400)) {
            uint32_t fp = pick(fpsm, 8), zp = pick(zpsm, 4), t8 = rnd() & 1, same = fp == GS_PSMZ32 && zp == GS_PSMZ32 && (rnd() & 1);
            uint64_t msk = rnd() & 1 ? 0 : (uint64_t)(rnd() & 1 ? 0xFF000000u : rnd() << 12 ^ rnd()) << 32;
            R(0x4C, (5ull << 16) | (uint64_t)fp << 24 | msk);
            R(0x4E, (same ? 0ull : 150ull) | (uint64_t)(zp & 15) << 24 | (uint64_t)(rnd() & 1) << 32);
            R(0x47, (rnd() & 1) | (rnd() & 7) << 1 | pick(alphas, 10) << 4 | (rnd() & 3) << 12 | (uint32_t)!(rnd() & 3) << 14 | (rnd() & 1) << 15 | 1u << 16 | (rnd() & 7 ? 1 + rnd() % 3 : 0) << 17);
            R(0x42, (rnd() & 1 ? 0x44 : rnd() & 255) | (uint64_t)(rnd() & 255) << 32);
            R(0x49, !(rnd() & 3)); R(0x46, (rnd() & 3) != 0); R(0x4A, !(rnd() & 3)); R(0x22, rnd() % 12 == 0 ? 2 + (rnd() & 1) : 0);
            R(0x06, (t8 ? 12000ull | (uint64_t)GS_PSMT8 << 20 : 12200ull) | (1ull << 14) | (6ull << 26) | (6ull << 30) | (uint64_t)(rnd() & 3 ? 1 : 0) << 34 |
                    (uint64_t)(rnd() & 1 ? 0 : rnd() & 3) << 35 | (13000ull << 37) | (1ull << 61));
            R(0x14, rnd() & 3 ? 0x60 : 0); R(0x08, (rnd() & 15) | (uint64_t)(rnd() & 63) << 4 | (uint64_t)(rnd() & 63) << 14 | (uint64_t)(rnd() & 63) << 24 | (uint64_t)(rnd() & 63) << 34);
            R(0x18, 0); R(0x40, (uint64_t)(rnd() % 20) | (uint64_t)(300 + rnd() % 20) << 16 | (uint64_t)(rnd() % 8) << 32 | (uint64_t)(56 + rnd() % 8) << 48);
            R(0x45, rnd() & 1); R(0x44, (uint64_t)rnd() << 40 ^ (uint64_t)rnd() << 20 ^ rnd());
            R(0x00, 6 | (rnd() & 7 ? 16 : 0) | (rnd() & 1 ? 256 : 0) | (rnd() & 7 ? 64 : 0));
        }
        {
            double x = (rnd() % 5000) / 16.0, y = (rnd() % 900) / 16.0, w = (rnd() & 3 ? rnd() % 5000 : rnd() % 300) / 16.0, h = (rnd() % 1000) / 16.0;
            double u = (rnd() % 1200) / 16.0, v = (rnd() % 1200) / 16.0, du = (rnd() % 640) / 16.0, dv = (rnd() % 200) / 16.0;
            uint32_t z = pick(zv, 9), m = rnd() & 3;
            if (!m) { du = w; dv = h; } else if (m == 1) { du = -du; dv = -dv; }     /* one to one; turned round */
            rgba((int)(rnd() & 255), (int)(rnd() & 255), (int)(rnd() & 255), rnd() & 1 ? 128 : (int)(rnd() & 255));
            /* (ST: the same texels moved left and up, so that some coordinates are negative) */
            uv(u, v); st((u - 40) / 64, (v - 40) / 64); vtx(x, y, z);
            uv(u + du, v + dv); st((u + du - 40) / 64, (v + dv - 40) / 64); vtx(x + w, y + h, z);
        }
        if (n % 50 == 49) {
            uint32_t c = 0;
            gs_sync();
            for (i = 0; i < GS_MEM_SIZE / 4; i++) c = _rotl(c, 5) * 0x9E3779B1u ^ ((uint32_t *)g_gs_mem)[i];
            printf("%u:%08x\n", n, c);
        }
    }
    return 0;
}
/* the same sprites in child processes: one thread (frag, a pixel at a time) against the band threads' row routines */
static void fuzz_tests(const char *exe) {
    static const char *const env[3][3] = { { "PCX_GS_THREADS=1", "PCX_GS_NOAVX=0", "one thread" }, { "PCX_GS_THREADS=3", "PCX_GS_NOAVX=0", "band threads" }, { "PCX_GS_THREADS=3", "PCX_GS_NOAVX=1", "band threads without AVX2" } };
    static char out[3][8192];
    char cmd[600], nm[100];
    int i;
    snprintf(cmd, sizeof cmd, "\"%s\" --fuzz", exe);
    for (i = 0; i < 3; i++) {
        FILE *f;
        _putenv(env[i][0]); _putenv(env[i][1]);
        if (!(f = _popen(cmd, "r"))) { check(0, "random sprites: cannot start"); return; }
        fread(out[i], 1, sizeof out[i] - 1, f); _pclose(f);
        if (i) { sprintf(nm, "random sprites: %s as one thread", env[i][2]); check(strstr(out[0], "7999:") && !strcmp(out[0], out[i]), nm); }
    }
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--fuzz")) return fuzz();
    fmt_tests();
    clut_tests();
    fuzz_tests(argv[0]);
    if (argc > 1) scene(argv[1]);
    printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail != 0;
}
