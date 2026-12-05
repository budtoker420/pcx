/* Interface between the GPU command processor (gpu.c) and the D3D11 back end
 * (gpu_d3d11.c): window output for both renderers, and the hardware renderer
 * that keeps VRAM on the graphics card. */
#pragma once
#include <stdint.h>

/* One vertex of a hardware-rendered primitive (native VRAM pixel units). */
typedef struct HwVert {
    float x, y;          /* position, drawing offset applied */
    uint32_t color;      /* r | g << 8 | b << 16 (0..255 each) */
    float u, v;          /* texel coordinates within the texture page */
    uint32_t tex;        /* tpx/64 (0-3) | tpy/256 (4) | depth (5-6) | clutx/16 (7-12) | cluty (13-21);
                            hw_tris replaces bits 7-21 with the cached palette's slot */
    uint32_t misc;       /* HWM_* flags | texture window twmx (8-12) twmy (13-17) twox (18-22) twoy (23-27) */
} HwVert;

enum {
    HWM_TEXTURED = 1 << 0,
    HWM_RAW      = 1 << 1,   /* texture without colour modulation */
    HWM_DITHER   = 1 << 2,
    HWM_MASKSET  = 1 << 3,   /* force the mask bit on written pixels */
    HWM_SEMI     = 1 << 4,   /* semi-transparent (textured: only texels with bit 15) */
    HWM_MASKCHK  = 1 << 5,   /* leave pixels whose mask bit (bit 15) is set */
    HWM_SMODE_SH = 29        /* bits 29-30: semi-transparency mode 0..3 */
};

/* Per-primitive state the back end needs besides the vertices. */
typedef struct HwPrim {
    int da_x1, da_y1, da_x2, da_y2;  /* drawing area (inclusive) */
    int semi, smode, mask_check;
    int textured, tpx, tpy, depth, clutx, cluty;  /* texture footprint (hazards); the palette is hw_clut_load's */
} HwPrim;

extern int g_gpu_hw;   /* 1 while the hardware renderer is active */

/* window output (both renderers) */
void d3d_set_adapter(const char *s);          /* pcx.ini [video] adapter: auto | warp | index | name part */
int  d3d_init(void *hwnd);                    /* 1 on success */
int  d3d_active(void);                        /* window output through D3D11 (else GDI) */
void d3d_resize(void);
int  d3d_present_soft(const uint32_t *px, int w, int h, double aspect);  /* 0x00RRGGBB; 0: not shown, use GDI */

/* hardware renderer */
int  hw_start(int scale);                     /* uploads g_vram; 1 on success */
void hw_set_scale(int scale);
int  hw_scale(void);
void hw_tris(const HwVert *v, int n, const HwPrim *p);   /* n = 3 * triangles */
/* gpu.c's CLUT cache loads n (16 or 256) entries from (x, y): the following
 * 4/8-bit primitives draw with a copy of them taken now, until the next load */
void hw_clut_load(int x, int y, int n);
void hw_fill(int x, int y, int w, int h, uint16_t col);
/* VRAM copy and CPU upload honour GP0(E6h): mask_set forces bit 15 on the
 * written pixels, mask_check leaves pixels whose bit 15 is set */
void hw_copy(int sx, int sy, int dx, int dy, int w, int h, int mask_set, int mask_check);
void hw_upload(int x, int y, int w, int h, int mask_set, int mask_check);  /* from g_vram */
void hw_readback(int x, int y, int w, int h);              /* into g_vram */
void hw_present(int x, int y, int w, int h, int depth24, int enabled, double aspect);
void hw_capture(uint32_t *out, int *w, int *h);            /* last presented image; also reads VRAM back into g_vram */
int  gpu_upload_active(void);
/* gpu.c: a triangle's colour/UV planes (12 fractional bits) from native
 * vertex positions X, Y and attributes A[vertex] = r, g, b, u, v */
void gpu_tri_planes(const int X[3], const int Y[3], const int A[3][5], int32_t ga[5], int32_t gb[5], int32_t gc[5]);                 /* gpu.c: a CPU-to-VRAM transfer is still filling g_vram */
