/* GPU: command processor, software rasterizer for the 1024x512 VRAM, and the
 * hand-off to the hardware renderer (gpu_d3d11.c) when that is active. */
#include "psx.h"
#include "gpu_hw.h"

int video_line(void);

uint16_t g_vram[512 * 1024];
#define VRAM(x, y) g_vram[(((y) & 511) << 10) | ((x) & 1023)]

/* draw state */
static int tp_x, tp_y, semi_mode, tex_depth, dither, draw_to_disp, tex_y2;
static int rect_flip_x, rect_flip_y;
static int tw_mask_x, tw_mask_y, tw_off_x, tw_off_y;
static int da_x1, da_y1, da_x2, da_y2;
static int off_x, off_y;
static int mask_set, mask_check;
static uint32_t e1_raw;
/* GP0(E2h)-(E5h) parameters as written, for GP1(10h): a v2 GPU returns 20
 * bits of texture window and drawing area and 22 bits of offset */
static uint32_t e2_raw, e3_raw, e4_raw, e5_raw;
/* GP1(09h) bit 0 allows E1h bit 11 (older notes: "texture disable", on 2 MB
 * units texture page Y base 2). ps1-tests gpu/gp0-e1, run on a console,
 * shows that E1h and polygon texpage writes store bit 11 (GPUSTAT bit 15)
 * only while GP1(09h) allows it, and that clearing the allow bit keeps the
 * stored value until the next write. */
static int vram2mb;
/* What a retail (1 MB) console draws with the bit set is not shown by any
 * test with real-hardware results, so PCX gives the bit no drawing effect:
 * dropping primitives on a guess could make a game's textures vanish. */
static int tex_absent(int y2) { (void)y2; (void)vram2mb; return 0; }

/* display state */
static int disp_x, disp_y, h_range1 = 0x260, h_range2 = 0xC60, v_range1 = 0x10, v_range2 = 0x100;
static int disp_mode, disp_disabled = 1, dma_dir, irq_flag, field;

/* command fifo */
static uint32_t cmd[16];
static int cmd_len, cmd_need;
static int poly_line_mode;
/* CPU<->VRAM transfer */
static int xfer_x, xfer_y, xfer_w, xfer_h, xfer_cx, xfer_cy, xfer_active;
static int rd_x, rd_y, rd_w, rd_h, rd_cx, rd_cy, rd_active;
static uint32_t gpuread_latch;

/* Drawing-time model, in GPU clocks (53.2 MHz); converted to CPU cycles. */
static uint64_t gpu_clk_pending;
static uint64_t op_clk[256], op_cnt[256];   /* per-opcode drawing time (PSX_IO_TRACE) */
void gpu_trace_frame(char *out, int n) {
    int o = 0;
    for (int k = 0; k < 6; k++) {
        int best = -1;
        for (int i = 0; i < 256; i++) if (op_clk[i] && (best < 0 || op_clk[i] > op_clk[best])) best = i;
        if (best < 0) break;
        o += snprintf(out + o, n - o, " op%02X x%llu=%llu", best, (unsigned long long)op_cnt[best], (unsigned long long)op_clk[best]);
        op_clk[best] = 0;
    }
    memset(op_clk, 0, sizeof op_clk); memset(op_cnt, 0, sizeof op_cnt);
}
uint64_t g_gpu_busy_until;
static void gpu_account(void) {
    static int instant = -1;
    if (instant < 0) instant = getenv("PSX_GPU_INSTANT") != NULL;   /* debugging: no drawing time */
    uint64_t cpu = instant ? 0 : gpu_clk_pending * 5 / 8;
    gpu_clk_pending = 0;
    uint64_t base = g_gpu_busy_until > g_cpu.cyc ? g_gpu_busy_until : g_cpu.cyc;
    op_clk[cmd[0] >> 24] += cpu; op_cnt[cmd[0] >> 24]++;
    g_gpu_busy_until = base + cpu;
}

/* GPU timing model, [timing] gpu in pcx.ini (on by default; --timing-gpu,
 * PSX_TIMING_GPU=0/1). Off: the estimate above is used and nothing below
 * runs.
 *
 * Every GP0 command is costed from its parameters alone, in the command
 * path that both renderers share, so the software and the Direct3D 11
 * renderer give the same timing. Costs are in GPU clocks (CPU clock * 11/7,
 * psx-spx "GPU Timings") times 256. psx-spx gives no drawing rates ("GPU
 * polygon rendering time is unknown"), so the figures are fitted to
 * ps1-tests gpu/bandwidth, recorded on a console: 400 operations on a
 * 320x240 area, timed in scanlines of about 3413 GPU clocks, with the CPU's
 * own time between the operations as PCX's other timing settings give it.
 * Per pixel (GPU clocks):
 *   fill GP0(02h) 8 pixels per clock, 0.48 per row
 *   VRAM-to-VRAM copy 1.98 (+38 per row), CPU-to-VRAM 1.34, VRAM-to-CPU 1.73
 *   flat rectangle or polygon 0.82, semi-transparent 1.25 (read, blend,
 *     write); a polygon partly outside the drawing area costs only the
 *     pixels inside it
 *   textured 0.44 per pixel plus 19.4 per texture cache line loaded, but at
 *     least what the untextured pixel costs (every texel in the two textured
 *     tests is transparent, so nothing was written there)
 * Texture cache (psx-spx / no$psx "GPU Texture Caching", the texel cache
 * below): 256 lines of 16 4-bit, 8 8-bit or 4 15-bit texels, each at fixed
 * VRAM addresses. The model follows the cache's tags as the GPU draws (row
 * by row, see tm_tex_tri) and charges each line loaded; lines stay loaded
 * from one primitive to the next until a command empties the cache. The two
 * textured tests load 20 lines per row (4-bit rectangle, 320 texels wide)
 * and 64 (15-bit quad, 256 texels squeezed into 320 pixels); solving them
 * gives the two textured figures. ps1-tests gpu/benchmark (100 flat
 * triangles of random size, one console screenshot) reads 10.52 ms on the
 * console and 10.32 ms here. Shading and dithering add nothing: no
 * measurement shows a cost. A CLUT load costs 1 CPU clock per entry, as
 * no$psx "GPU Rendering Timings" gives (see clut_use). Setup and per-row
 * costs are small and only roughly known.
 *
 * Earlier versions estimated a primitive's cache lines instead: each
 * pixel row was charged every line it crosses, and nothing was kept between
 * primitives. That doubled the lines of a fight in a 3D fighting game (about 26500 per
 * frame for 218000 4-bit texels, against 13300 followed) and put the end of
 * its drawing past the next vertical blank.
 *
 * FIFO and GPUSTAT (psx-spx "GPU I/O Ports", "GPUSTAT"): the GP0 FIFO holds
 * 16 words. A command that arrives while the GPU is busy waits in it and
 * starts when the one before is done; GP0(00h) and (E3h)-(E5h) take no
 * space and no time. While a command runs, bit 26 (ready for a command)
 * and bit 28 (ready for a DMA block, the DMA2 request in mode 2) are 0;
 * bit 25 in mode 1 is 0 while the FIFO is full. Bit 27 (VRAM-to-CPU data
 * ready) comes on when GP0(C0h) starts. GP0(1Fh) raises its IRQ when it
 * runs. With [timing] dma on as well, DMA to the GPU waits for the GPU's
 * request (mem.c, gpu_dma_request_at): a linked list sends its next node
 * once the FIFO has taken the last one, blocks wait for bit 25. A list ends
 * when its last word fits in the FIFO, not when the drawing is done. The
 * data words of GP0(A0h) and GP0(C0h) still move at once; the transfer's
 * time, counted from the command's start, keeps the GPU busy after them. */
int g_timing_gpu;
#define TQ 256                        /* cost unit: 1/256 GPU clock */
#define T_CMD (16 * TQ)               /* every command that goes through the FIFO */
#define T_PX_FLAT 211                 /* 0.824: untextured, opaque */
#define T_PX_SEMI 319                 /* 1.246: untextured, semi-transparent */
#define T_PX_TEX 113                  /* 0.441: textured, plus cache lines */
#define T_TEX_LINE 4969               /* 19.41: a texture cache line loaded */
#define T_TRI (64 * TQ)               /* triangle setup */
#define T_TRI_ROW (3 * TQ)
#define T_RECT_ROW (2 * TQ)
#define T_LINE (16 * TQ)              /* line setup */
#define T_FILL_ROW 122                /* fill: 8 pixels per clock plus 0.48 per row */
#define T_COPY_PX 508                 /* 1.984 */
#define T_COPY_ROW (38 * TQ)
#define T_UPLOAD_PX 343               /* 1.340 */
#define T_DOWNLOAD_PX 444             /* 1.734 */
#define T_FIFO_WORDS 16
#define TM_QN 1024
static uint64_t tm_end;               /* the GPU is busy until this cycle */
static uint64_t tm_cost;              /* the current command's cost, in TQ */
static uint64_t tm_rem;               /* fraction left over from the conversion to CPU cycles */
static uint64_t tm_rd_ready;          /* GP0(C0h): data readable from this cycle */
static uint64_t tm_rd_cost;           /* GP0(C0h): time to read the area, in CPU cycles */
static uint64_t tm_xfer_start;        /* GP0(A0h): the GPU takes the data from this cycle */
static struct { uint64_t start; int words; } tm_q[TM_QN];   /* commands waiting in the FIFO */
static int tm_qh, tm_qn, tm_qwords;
static uint64_t tm_overflows;

static void tm_pop(void) { tm_qwords -= tm_q[tm_qh].words; tm_qh = (tm_qh + 1) % TM_QN; tm_qn--; }
static void tm_prune(void) { while (tm_qn && tm_q[tm_qh].start <= g_cpu.cyc) tm_pop(); }

static void tm_irq_event(uint64_t when) { (void)when; irq_flag = 1; irq_raise(IRQ_GPU); }

/* Queue the command just received (words: its size in the FIFO, 0 for one
 * that takes no space) and charge tm_cost to it. Returns its start cycle. */
static uint64_t tm_account(int words) {
    uint64_t now = g_cpu.cyc;
    uint64_t start = tm_end > now ? tm_end : now;
    if (words) {
        tm_prune();
        /* The last word is taken into the FIFO once there is room for the
         * whole command: when enough of the commands waiting before it have
         * started. DMA (mem.c) completes a linked list at that time, which
         * it reads from g_gpu_busy_until. */
        uint64_t accept = now;
        for (int j = tm_qn - 1, sum = 0; j >= 0; j--) {
            int k = (tm_qh + j) % TM_QN;
            sum += tm_q[k].words;
            if (sum + words > T_FIFO_WORDS) { accept = tm_q[k].start; break; }
        }
        if (accept > g_gpu_busy_until) g_gpu_busy_until = accept;
        if (start > now) {
            /* DMA is paced by the FIFO; a CPU write to a full FIFO is not
             * expected from a working program (it is not documented) */
            if (tm_qwords >= T_FIFO_WORDS && !dma_busy(2) && !tm_overflows++)
                LOGN(1, "GPU timing: a CPU write found the GP0 FIFO full (command %08X)", cmd[0]);
            if (tm_qn == TM_QN) tm_pop();
            int t = (tm_qh + tm_qn) % TM_QN;
            tm_q[t].start = start; tm_q[t].words = words;
            tm_qn++; tm_qwords += words;
        }
        tm_cost += T_CMD;
    }
    uint64_t q = tm_cost * 7 + tm_rem;          /* GPU clocks -> CPU cycles: * 7/11 */
    uint64_t cyc = q / (11 * TQ);
    tm_rem = q % (11 * TQ);
    tm_cost = 0;
    op_clk[cmd[0] >> 24] += cyc; op_cnt[cmd[0] >> 24]++;
    if (words) tm_end = start + cyc;
    return start;
}

static void tm_reset(void) {
    tm_qh = tm_qn = tm_qwords = 0;
    tm_cost = 0;
    if (tm_end > g_cpu.cyc) tm_end = g_cpu.cyc;
    if (g_gpu_busy_until > g_cpu.cyc) g_gpu_busy_until = g_cpu.cyc;
}

/* pixels of a w x h block at (x, y) inside the drawing area; rows in *rows */
static int64_t tm_clip_rect(int x, int y, int w, int h, int *rows) {
    int x1 = x > da_x1 ? x : da_x1, x2 = x + w - 1 < da_x2 ? x + w - 1 : da_x2;
    int y1 = y > da_y1 ? y : da_y1, y2 = y + h - 1 < da_y2 ? y + h - 1 : da_y2;
    if (x2 < x1 || y2 < y1) { *rows = 0; return 0; }
    *rows = y2 - y1 + 1;
    return (int64_t)(x2 - x1 + 1) * (y2 - y1 + 1);
}

static void tm_pixels(int64_t px, int textured, int semi, uint64_t lines) {
    uint64_t flat = (uint64_t)px * (semi ? T_PX_SEMI : T_PX_FLAT);
    if (textured) {
        uint64_t tex = (uint64_t)px * T_PX_TEX + lines * T_TEX_LINE;
        tm_cost += tex > flat ? tex : flat;
    } else {
        tm_cost += flat;
    }
}

static const int dither_tab[4][4] = {
    { -4, 0, -3, 1 }, { 2, -2, 3, -1 }, { -3, 1, -4, 0 }, { 3, -1, 2, -2 } };

static int sext11(uint32_t v) { return ((int32_t)(v << 21)) >> 21; }

/* ---------------------------------------------------------- pixel ops */
static inline uint16_t blend(uint16_t bg, uint16_t fg, int mode) {
    int br = bg & 31, bgc = (bg >> 5) & 31, bb = (bg >> 10) & 31;
    int fr = fg & 31, fgc = (fg >> 5) & 31, fb = (fg >> 10) & 31;
    int r, g, b;
    switch (mode) {
    case 0: r = (br + fr) >> 1; g = (bgc + fgc) >> 1; b = (bb + fb) >> 1; break;
    case 1: r = br + fr; g = bgc + fgc; b = bb + fb; break;
    case 2: r = br - fr; g = bgc - fgc; b = bb - fb; break;
    default: r = br + (fr >> 2); g = bgc + (fgc >> 2); b = bb + (fb >> 2); break;
    }
    r = r < 0 ? 0 : (r > 31 ? 31 : r);
    g = g < 0 ? 0 : (g > 31 ? 31 : g);
    b = b < 0 ? 0 : (b > 31 ? 31 : b);
    return (uint16_t)(r | (g << 5) | (b << 10) | (fg & 0x8000));
}

/* Drawing state captured per primitive, so high-resolution drawing can be
 * replayed later on worker threads. */
typedef struct DS {
    int16_t da_x1, da_y1, da_x2, da_y2;
    uint8_t dither, mask_set, mask_check;
    uint8_t twmx, twmy, twox, twoy;
} DS;

static DS cur_ds(void) {
    DS d;
    d.da_x1 = (int16_t)da_x1; d.da_y1 = (int16_t)da_y1; d.da_x2 = (int16_t)da_x2; d.da_y2 = (int16_t)da_y2;
    d.dither = (uint8_t)dither; d.mask_set = (uint8_t)mask_set; d.mask_check = (uint8_t)mask_check;
    d.twmx = (uint8_t)tw_mask_x; d.twmy = (uint8_t)tw_mask_y; d.twox = (uint8_t)tw_off_x; d.twoy = (uint8_t)tw_off_y;
    return d;
}

/* High-resolution shadow VRAM. Every draw goes to the native 1024x512 VRAM
 * (which the game reads back and samples textures from) immediately, and is
 * recorded for this scaled copy, which is what gets displayed. Recorded
 * operations are replayed in parallel (interleaved row groups per thread)
 * at frame end and before anything that changes VRAM contents in bulk. */
int g_gpu_scale = 1;                 /* requested scale: 1..8 */
static int hs = 1;                   /* active scale */
static uint16_t *hv;
static int hv_stride = 1024;
/* wrap a hi-res coordinate into 0..n-1 (n = 1024 * hs or 512 * hs: not a power of two at 3x, 5x, 6x, 7x) */
static inline int hv_wrap(int v, int n) { if ((unsigned)v < (unsigned)n) return v; v %= n; return v < 0 ? v + n : v; }
#define HVP(x, y) (&hv[(size_t)hv_wrap((y), 512 * hs) * hv_stride + hv_wrap((x), hv_stride)])

static inline void put(const DS *st, uint16_t *p, uint16_t c, int semi, int smode) {
    if (st->mask_check && (*p & 0x8000)) return;
    if (semi) c = blend(*p, c, smode);
    *p = c | (st->mask_set ? 0x8000 : 0);
}

/* CLUT cache. no$psx "GPU Texture Caching" (problemkaputt.de edition of
 * psx-spx): 256 entries in two lines, "One line with 16 halfwords (shared
 * for 4bpp/8bpp color 00h..0Fh)" and "One line with 240 halfwords (solely
 * used for 8bpp color 10h..FFh)". Each line remembers the CLUT it was loaded
 * from: "Both 4bpp and 8bpp mode will update color 00h..0Fh when color
 * 00h..0Fh had used different CLUT. 8bpp mode will update color 00h..FFh
 * when color 10h..FFh had used different CLUT (that case is always updating
 * ALL colors, even if color 00h..0Fh were already loaded from the desired
 * CLUT)". So:
 *  - 4-bit draw: line 1 reloads (16 entries) if it holds another CLUT;
 *  - 8-bit draw: if line 2 holds another CLUT, all 256 entries reload and
 *    both lines take this CLUT; else line 1 alone reloads if it holds
 *    another CLUT (a 4-bit draw in between), and line 2 keeps its entries;
 *  - 15-bit draws load nothing and leave both lines as they are.
 * A load happens even for a primitive outside the drawing area. Both lines
 * are emptied by GP0(01h) (psx-spx "Clear Cache"), GP1(01h) ("Resets the
 * command buffer and CLUT cache") and GP1(00h); the VRAM copy commands and
 * fills do not touch it, and nothing else is named, so CPU uploads do not
 * either. ps1-tests gpu/clut-cache (recorded on a console) agrees: a fill or
 * a primitive drawn over the CLUT row (even the one using it) does not reach
 * the cache until it reloads, a 4-bit draw after an 8-bit one at the same
 * CLUT keeps it, an 8-bit draw after a 4-bit one reloads (its line 2 held
 * another CLUT), and E1h writes change nothing by themselves. Entries wrap
 * at the right edge of VRAM. Each load costs 1 CPU clock per entry (no$psx
 * "GPU Rendering Timings", "CLUT Cache misses take 1.00 clks per halfword").
 * Both renderers take their palette from here: the software renderer reads
 * cc_pal, the hardware renderer keeps a copy on the graphics card made by
 * hw_clut_load() at the same moment. The 2 KB texel cache is modelled
 * separately (see "texel cache" below). */
#define T_CLUT_ENTRY ((11 * TQ + 3) / 7)   /* 1 CPU clock in GPU clocks * TQ */
static uint16_t cc_pal[256];
static int cc_a, cc_ax, cc_ay;        /* line 1 (entries 0-15): loaded, from CLUT (x, y) */
static int cc_b, cc_bx, cc_by;        /* line 2 (entries 16-255) */
static int cc_hw;                     /* the renderer that loaded them */
static int cc_ref = -1;               /* cc_pal's index in pal_pool (hires replay), -1 if not there */

static const uint16_t *clut_use(int depth, int clut_x, int clut_y) {
    if (depth > 1) return cc_pal;
    if (cc_hw != g_gpu_hw) { cc_a = cc_b = 0; cc_hw = g_gpu_hw; }
    int n = depth == 1 && !(cc_b && cc_bx == clut_x && cc_by == clut_y) ? 256
          : !(cc_a && cc_ax == clut_x && cc_ay == clut_y) ? 16 : 0;
    if (!n) return cc_pal;
    cc_a = 1; cc_ax = clut_x; cc_ay = clut_y;
    if (n == 256) { cc_b = 1; cc_bx = clut_x; cc_by = clut_y; }
    cc_ref = -1;
    if (g_timing_gpu) tm_cost += (uint64_t)n * T_CLUT_ENTRY;
    if (g_gpu_hw) hw_clut_load(clut_x, clut_y, n);   /* g_vram is not current there */
    else for (int i = 0; i < n; i++) cc_pal[i] = VRAM(clut_x + i, clut_y);
    return cc_pal;
}

static void clut_invalidate(void) { cc_a = cc_b = 0; }

/* The texel cache's old copies (see "texel cache"): 4-bit lines at
 * (X & 15, Y & 63), 8/15-bit lines at (X & 31, Y & 31). */
static uint16_t tc_store[64 * 32];

/* the VRAM word at (x, y) as a primitive with texel cache table tt reads it
 * at raster position pos (tt NULL: from VRAM) */
static inline uint16_t tex_word(int x, int y, int depth, const TcTab *tt, uint32_t pos) {
    x &= 1023; y &= 511;
    if (tt) {
        int four = depth == 0;
        int l = four ? (((x >> 2) & 3) | ((y & 63) << 2)) : (((x >> 2) & 7) | ((y & 31) << 3));
        if (tt->e[l].tag == (((uint32_t)y << 10) | (uint32_t)(x & ~3)) && pos < tt->e[l].until)
            return tc_store[(y & (four ? 63 : 31)) * 32 + (x & (four ? 15 : 31))];
    }
    return g_vram[(y << 10) | x];
}

/* fetch texel from native VRAM (palette from clut_use); 0 is transparent */
static inline uint16_t texel(const DS *st, int u, int v, int tpx, int tpy, int depth, const uint16_t *pal,
                             const TcTab *tt, uint32_t pos) {
    u = (u & ~(st->twmx * 8)) | ((st->twox & st->twmx) * 8);
    v = (v & ~(st->twmy * 8)) | ((st->twoy & st->twmy) * 8);
    u &= 255; v &= 255;
    int y = tpy + v;
    switch (depth) {
    case 0: return pal[(tex_word(tpx + (u >> 2), y, 0, tt, pos) >> ((u & 3) * 4)) & 15];
    case 1: return pal[(tex_word(tpx + (u >> 1), y, 1, tt, pos) >> ((u & 1) * 8)) & 255];
    default: return tex_word(tpx + u, y, 2, tt, pos);
    }
}

static inline uint16_t shade(int r, int g, int b, int x, int y, int dith) {
    if (dith) {
        int d = dither_tab[y & 3][x & 3];
        r += d; g += d; b += d;
    }
    r = r < 0 ? 0 : (r > 255 ? 255 : r);
    g = g < 0 ? 0 : (g > 255 ? 255 : g);
    b = b < 0 ? 0 : (b > 255 ? 255 : b);
    return (uint16_t)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));
}

static inline uint16_t modulate(uint16_t t, int r, int g, int b, int x, int y, int dith) {
    int tr = (t & 31) << 3, tg = ((t >> 5) & 31) << 3, tb = ((t >> 10) & 31) << 3;
    uint16_t c = shade((tr * r) >> 7, (tg * g) >> 7, (tb * b) >> 7, x, y, dith);
    return c | (t & 0x8000);
}

/* ------------------------------------------------------------ polygons */
typedef struct Vtx { int x, y, r, g, b, u, v; } Vtx;
typedef struct PolyAttr {
    int shaded, textured, semi, raw;
    int tpx, tpy, depth, smode, clut_x, clut_y;
} PolyAttr;

static int64_t edge(const Vtx *a, const Vtx *b, int x, int y) {
    return (int64_t)(b->x - a->x) * (y - a->y) - (int64_t)(b->y - a->y) * (x - a->x);
}

/* Attribute set-up shared by both renderers (gpu_d3d11.c draws with the
 * same planes). The console steps colour and texture coordinates with 12
 * fractional bits: per-pixel gradients d/dx, d/dy are the plane's exact
 * slopes times 4096, truncated toward zero, and every value starts half a
 * step up (+2048), so it rounds to the nearest instead of down at vertex 0.
 * This reproduces ps1-tests gpu/uv-interpolation exactly (a 2-texel quad
 * reaches texel 1 half way across; long gradients step at the console's
 * coarser positions). Coordinates are native pixels; the products wrap at
 * 32 bits in both renderers.
 * At a higher internal resolution S the native value belongs to the middle
 * of each S x S block: sub-pixels take the plane at their centres,
 * gc + floor((ga*(2dx+1-S) + gb*(2dy+1-S)) / 2S) with dx, dy in scaled
 * pixels from vertex 0, so a 1:1 texture keeps one texel per native pixel
 * and its up-scaled detail in place. Only the top-left sub-pixel takes the
 * exact native value, gc + floor((ga*dx + gb*dy) / S): VRAM read back from
 * the scaled image then equals native drawing. See hires_at(). */
void gpu_tri_planes(const int X[3], const int Y[3], const int A[3][5], int32_t ga[5], int32_t gb[5], int32_t gc[5]) {
    int64_t area = (int64_t)(X[1] - X[0]) * (Y[2] - Y[0]) - (int64_t)(X[2] - X[0]) * (Y[1] - Y[0]);
    int x10 = X[1] - X[0], y10 = Y[1] - Y[0], x20 = X[2] - X[0], y20 = Y[2] - Y[0];
    for (int k = 0; k < 5; k++) {
        ga[k] = gb[k] = 0;
        gc[k] = (A[0][k] << 12) + 2048;
        if (!area) continue;
        int64_t d1 = A[1][k] - A[0][k], d2 = A[2][k] - A[0][k];
        ga[k] = (int32_t)(((d1 * y20 - d2 * y10) * 4096) / area);   /* C division truncates toward zero */
        gb[k] = (int32_t)(((d2 * x10 - d1 * x20) * 4096) / area);
    }
}

/* floor(n / k) of the 32-bit value n (k > 0); sh = log2(k) when k is a power of two, else -1 */
static inline int32_t fdiv32(int32_t n, int k, int sh) {
    if (sh >= 0) return n >> sh;
    int32_t q = n / k;
    return q - (n % k < 0);
}
/* the planes are exact for any scale S >= 1 (any integer, not only powers of
 * two); the D3D11 shader (plane() in gpu_d3d11.hlsl) divides the same way */
static inline int32_t hires_at(int32_t base, int32_t gx, int32_t gy, int dx, int dy, int S, int sh, int nat) {
    if (nat)   /* the native sample (and every pixel at 1x) */
        return base + fdiv32((int32_t)((uint32_t)gx * (uint32_t)dx + (uint32_t)gy * (uint32_t)dy), S, sh);
    uint32_t cx = (uint32_t)(2 * dx + 1 - S), cy = (uint32_t)(2 * dy + 1 - S);
    return base + fdiv32((int32_t)((uint32_t)gx * cx + (uint32_t)gy * cy), 2 * S, sh >= 0 ? sh + 1 : -1);
}

/* The covered span x0..x1 of row y of a triangle (v1, v2 already ordered as
 * in raster()): w_i(x) = w_i(minx) + dd_i * (x - minx) must be >= -bias_i
 * for the three edge functions. 0 if the row is empty. */
static inline int tri_span(const Vtx *v0, const Vtx *v1, const Vtx *v2, const int bias[3], const int64_t dd[3],
                           int minx, int maxx, int y, int *x0, int *x1) {
    int64_t w[3] = { edge(v1, v2, minx, y), edge(v2, v0, minx, y), edge(v0, v1, minx, y) };
    int64_t lo = minx, hi = maxx;
    for (int i = 0; i < 3 && lo <= hi; i++) {
        int64_t need = -bias[i] - w[i];          /* dd*(x-minx) >= need */
        if (dd[i] > 0) {
            int64_t k = need <= 0 ? -((-need) / dd[i]) : (need + dd[i] - 1) / dd[i];
            if (minx + k > lo) lo = minx + k;
        } else if (dd[i] < 0) {
            int64_t m = -dd[i];                  /* m*(x-minx) <= -need */
            int64_t lim = -need;
            int64_t k = lim >= 0 ? lim / m : -((-lim + m - 1) / m);
            if (minx + k < hi) hi = minx + k;
        } else if (need > 0) {
            hi = lo - 1;
        }
    }
    *x0 = (int)lo; *x1 = (int)hi;
    return lo <= hi;
}

/* top-left fill rule: bias edges that are not top or left */
static void tri_bias(const Vtx *v0, const Vtx *v1, const Vtx *v2, int bias[3], int64_t dd[3]) {
    const Vtx *E[3][2] = { { v1, v2 }, { v2, v0 }, { v0, v1 } };
    for (int i = 0; i < 3; i++) {
        const Vtx *a = E[i][0], *b = E[i][1];
        int dy = b->y - a->y, dx = b->x - a->x;
        bias[i] = ((dy < 0) || (dy == 0 && dx > 0)) ? 0 : -1;
    }
    dd[0] = -(int64_t)(v2->y - v1->y); dd[1] = -(int64_t)(v0->y - v2->y); dd[2] = -(int64_t)(v1->y - v0->y);
}

/* Rasterize one triangle into buf (row stride `stride`) at scale S (1..8).
 * Vertex coordinates are already in that buffer's pixel space. tt: texel
 * cache table (NULL: texels from VRAM). */
static void raster(Vtx v0, Vtx v1, Vtx v2, const PolyAttr *pa, const uint16_t *pal, const DS *st, uint16_t *buf, int stride, int S, int tid, int nth,
                   const TcTab *tt) {
    int sh = (S & (S - 1)) ? -1 : (S > 4 ? 3 : S > 2 ? 2 : S > 1 ? 1 : 0);   /* log2(S) or -1 */
    int minx = v0.x, maxx = v0.x, miny = v0.y, maxy = v0.y;
    if (v1.x < minx) minx = v1.x; if (v1.x > maxx) maxx = v1.x;
    if (v2.x < minx) minx = v2.x; if (v2.x > maxx) maxx = v2.x;
    if (v1.y < miny) miny = v1.y; if (v1.y > maxy) maxy = v1.y;
    if (v2.y < miny) miny = v2.y; if (v2.y > maxy) maxy = v2.y;
    int64_t area = edge(&v0, &v1, v2.x, v2.y);
    if (area == 0) return;
    if (area < 0) { Vtx t = v1; v1 = v2; v2 = t; area = -area; }
    int cx1 = st->da_x1 * S, cy1 = st->da_y1 * S, cx2 = (st->da_x2 + 1) * S - 1, cy2 = (st->da_y2 + 1) * S - 1;
    if (minx < cx1) minx = cx1;
    if (miny < cy1) miny = cy1;
    if (maxx > cx2) maxx = cx2;
    if (maxy > cy2) maxy = cy2;
    if (minx > maxx || miny > maxy) return;

    int bias[3];
    int64_t dd[3];
    tri_bias(&v0, &v1, &v2, bias, dd);

    int X[3] = { v0.x / S, v1.x / S, v2.x / S }, Y[3] = { v0.y / S, v1.y / S, v2.y / S };   /* exact: the vertices are native * S */
    int A[3][5] = { { v0.r, v0.g, v0.b, v0.u, v0.v }, { v1.r, v1.g, v1.b, v1.u, v1.v }, { v2.r, v2.g, v2.b, v2.u, v2.v } };
    int32_t gx[5], gy[5], base[5];
    gpu_tri_planes(X, Y, A, gx, gy, base);

    int dith = st->dither && (pa->shaded || (pa->textured && !pa->raw));
    /* Up-scaled sub-pixels take the plane at their centres, which along a
     * triangle's top and left edges lie up to half a native pixel outside it:
     * the texture coordinate there runs past the vertices' range and fetches
     * a neighbouring texel of another image, seen as coloured dots along
     * polygon seams. Those samples stay within the vertices' u and v range;
     * the native sample (every pixel at 1x) is never changed. */
    int32_t ulo = A[0][3], uhi = A[0][3], vlo = A[0][4], vhi = A[0][4];
    for (int i = 1; i < 3; i++) {
        if (A[i][3] < ulo) ulo = A[i][3];
        if (A[i][3] > uhi) uhi = A[i][3];
        if (A[i][4] < vlo) vlo = A[i][4];
        if (A[i][4] > vhi) vhi = A[i][4];
    }
    ulo <<= 12; vlo <<= 12; uhi = (uhi << 12) | 0xFFF; vhi = (vhi << 12) | 0xFFF;
    for (int y = miny; y <= maxy; y++) {
        if (nth > 1 && ((y >> 3) % nth) != tid) continue;
        int x0, x1;
        if (!tri_span(&v0, &v1, &v2, bias, dd, minx, maxx, y, &x0, &x1)) continue;
        uint16_t *row = buf + (size_t)y * stride;
        int ny = y / S;
        for (int x = x0; x <= x1; x++) {
            int32_t at[5];
            int nat = S == 1 || ((x - v0.x) % S == 0 && (y - v0.y) % S == 0);   /* the native sample of its block */
            for (int k = 0; k < 5; k++)
                at[k] = hires_at(base[k], gx[k], gy[k], x - v0.x, y - v0.y, S, sh, nat);
            int r = v0.r, g = v0.g, b = v0.b;
            if (pa->shaded) { r = at[0] >> 12; g = at[1] >> 12; b = at[2] >> 12; }
            uint16_t c;
            int semi = pa->semi;
            int nx = x / S;   /* dither on the native pixel grid keeps the PS1 look */
            if (pa->textured) {
                if (!nat) {   /* not the native sample */
                    if (at[3] < ulo) at[3] = ulo; else if (at[3] > uhi) at[3] = uhi;
                    if (at[4] < vlo) at[4] = vlo; else if (at[4] > vhi) at[4] = vhi;
                }
                uint16_t t = texel(st, at[3] >> 12, at[4] >> 12, pa->tpx, pa->tpy, pa->depth, pal,
                                   tt, ((uint32_t)ny << 10) | (uint32_t)nx);
                if (S == 1) gpu_clk_pending += 1;
                if (!t) continue;
                semi = semi && (t & 0x8000);
                c = pa->raw ? t : modulate(t, r, g, b, nx, ny, dith);
            } else {
                c = shade(r, g, b, nx, ny, dith);
            }
            if (S == 1) gpu_clk_pending += semi ? 2 : 1;
            put(st, row + x, c, semi, pa->smode);
        }
    }
}

/* ------------------------------------------------ hires op recording */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

enum { OP_TRI, OP_BLOCK, OP_FILL };
typedef struct HOp {
    uint8_t type;
    DS st;
    union {
        struct { Vtx v[3]; PolyAttr pa; int pal, tct; } tri;   /* pal: index in pal_pool; tct: in tct_pool, -1 none */
        struct { int16_t x, y; uint16_t c; uint8_t semi, smode; } blk;
        struct { int16_t x, y, w, h; uint16_t c; } fill;
    } u;
} HOp;

#define MAX_OPS 65536
static HOp *ops;
static int nops;
/* the cached palettes the recorded primitives drew with, 256 entries each */
#define MAX_PALS 4096
static uint16_t *pal_pool;
static int npals;
/* the texel cache tables they drew with (rare: only while old copies exist) */
#define MAX_TCTS 64
static TcTab *tct_pool;
static int ntcts;

/* worker pool */
#define MAX_WORKERS 16
static int nworkers;
static HANDLE wk_thread[MAX_WORKERS], wk_go[MAX_WORKERS], wk_done[MAX_WORKERS];
static volatile int wk_quit;

static void block_rows(const HOp *o, int tid, int nth) {
    int X = (o->u.blk.x & 1023) * hs, Y = (o->u.blk.y & 511) * hs;
    for (int j = 0; j < hs; j++) {
        int yy = Y + j;
        if (nth > 1 && ((yy >> 3) % nth) != tid) continue;
        uint16_t *row = HVP(X, yy);
        for (int i = 0; i < hs; i++) put(&o->st, row + i, o->u.blk.c, o->u.blk.semi, o->u.blk.smode);
    }
}

static void run_ops(int tid, int nth) {
    for (int k = 0; k < nops; k++) {
        const HOp *o = &ops[k];
        switch (o->type) {
        case OP_TRI: {
            Vtx v0 = o->u.tri.v[0], v1 = o->u.tri.v[1], v2 = o->u.tri.v[2];
            v0.x *= hs; v0.y *= hs;
            v1.x *= hs; v1.y *= hs;
            v2.x *= hs; v2.y *= hs;
            raster(v0, v1, v2, &o->u.tri.pa, pal_pool + (size_t)o->u.tri.pal * 256, &o->st, hv, hv_stride, hs, tid, nth,
                   o->u.tri.tct >= 0 ? &tct_pool[o->u.tri.tct] : NULL);
            break;
        }
        case OP_BLOCK: block_rows(o, tid, nth); break;
        case OP_FILL: {
            int X = o->u.fill.x * hs, W = o->u.fill.w * hs;
            int Y = o->u.fill.y * hs, H = o->u.fill.h * hs;
            for (int j = 0; j < H; j++) {
                int yy = Y + j;
                if (nth > 1 && ((hv_wrap(yy, 512 * hs) >> 3) % nth) != tid) continue;
                for (int i = 0; i < W; i++) *HVP(X + i, yy) = o->u.fill.c;
            }
            break;
        }
        }
    }
}

static DWORD WINAPI worker_main(LPVOID arg) {
    int tid = (int)(intptr_t)arg;
    for (;;) {
        WaitForSingleObject(wk_go[tid], INFINITE);
        if (wk_quit) return 0;
        run_ops(tid, nworkers + 1);
        SetEvent(wk_done[tid]);
    }
}

static void workers_start(void) {
    if (nworkers) return;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int n = (int)si.dwNumberOfProcessors - 1;
    if (n > MAX_WORKERS) n = MAX_WORKERS;
    if (n < 0) n = 0;
    for (int i = 0; i < n; i++) {
        wk_go[i] = CreateEvent(NULL, FALSE, FALSE, NULL);
        wk_done[i] = CreateEvent(NULL, FALSE, FALSE, NULL);
        wk_thread[i] = CreateThread(NULL, 0, worker_main, (LPVOID)(intptr_t)i, 0, NULL);
    }
    nworkers = n;
}

/* Render all recorded ops into the hires buffer. */
static void hv_flush(void) {
    npals = 0; cc_ref = -1; ntcts = 0;
    if (!nops || hs == 1) { nops = 0; return; }
    for (int i = 0; i < nworkers; i++) SetEvent(wk_go[i]);
    run_ops(nworkers, nworkers + 1);
    if (nworkers) WaitForMultipleObjects(nworkers, wk_done, TRUE, INFINITE);
    nops = 0;
}

/* the CLUT cache's palette in pal_pool (after new_op, which keeps room) */
static int pal_ref(void) {
    if (cc_ref < 0) { memcpy(pal_pool + (size_t)npals * 256, cc_pal, sizeof cc_pal); cc_ref = npals++; }
    return cc_ref;
}

static HOp *new_op(int type) {
    if (nops >= MAX_OPS || npals >= MAX_PALS || ntcts >= MAX_TCTS) hv_flush();
    HOp *o = &ops[nops++];
    o->type = (uint8_t)type;
    o->st = cur_ds();
    return o;
}

/* ------------------------------------------------------- texel cache
 * The GPU's 2 KB texture cache (no$psx documentation, psx-spx "GPU Texture
 * Caching", problemkaputt.de version): 256 cache lines of 4 VRAM halfwords
 * (one horizontal run of 16 4-bit, 8 8-bit or 4 15-bit texels), each line
 * mapped to fixed VRAM addresses:
 *    8/15-bit: line = X AND 1Ch, Y AND 1Fh   (64x32 8-bit or 32x32 15-bit texels)
 *    4-bit:    line = X AND 0Ch, Y AND 3Fh   (64x64 texels)
 * so words 20h halfwords apart (8/15-bit) cannot be cached at once. It is
 * emptied by GP0(01h), by the VRAM copy commands GP0(80h), (A0h) and (C0h)
 * (not by the fill GP0(02h)), by a change of the texture page base X, Y and
 * by a change between 4-bit and other texture modes, from GP0(E1h) or a
 * textured polygon's texpage, even with nothing drawn. Lines load only when
 * pixels are drawn (also pixels a set mask bit protects). Writes to VRAM do
 * not update it, so a primitive can read texels that VRAM no longer has.
 *
 * Model. Not documented, assumed: GP1(00h) empties it too (the document
 * guesses so); pixels are drawn row by row, left to right, as the software
 * renderer draws them (a quad as its two triangles), and each drawn pixel
 * reads its texel's line (loading it on a miss) before the next. Lines held
 * before a primitive keep their old words even where that primitive draws
 * over them; a line loaded while it draws reads VRAM as each renderer has it
 * then (as before: the software renderer sees the primitive's own earlier
 * pixels, the hardware renderer's texture copy does not) and counts as
 * current afterwards. The new 208-pin GPU's write buffer, which can delay
 * VRAM writes past cache loads, is not modelled. Cache contents are tracked
 * here, for both renderers, as tags only (which VRAM words each line holds); the data
 * matter only when VRAM changed after a line was loaded. Such a write saves
 * the affected lines' old words (tc_store; on the graphics card a copy made
 * there, no readback), and primitives drawn while such old copies exist get
 * a table (TcTab) that says, per line, whose old copy they read and up to
 * which pixel. Until then nothing is copied: textured primitives are only
 * recorded, and their pixels walked to find the tags when a write lands on
 * texels read since the cache was emptied. None of the games tested does
 * that, so for them this costs a few comparisons per primitive and changes
 * nothing on screen. */
#define TC_NONE 0xFFFFFFFFu
#define TC_RECS 2048
typedef struct TcRec {                /* a textured primitive whose lines are not walked yet */
    uint8_t rect, depth, flipx, flipy;
    int16_t tpx, tpy;
    DS st;
    Vtx v[3];                         /* rect: v[0] x, y, u, v; v[1].x, .y = width, height */
} TcRec;
static TcRec tc_rec[TC_RECS];
static int tc_nrec;
static int tc_px = -1, tc_py, tc_4;   /* texture page and 4-bit mode since the cache was emptied */
static uint32_t tc_tag[256];          /* VRAM word held by each line: (Y << 10) | X, TC_NONE: empty */
static uint8_t tc_old[256];           /* the line's words are an old copy (tc_store) */
static int tc_nold;                   /* lines with old copies */
static uint16_t tc_rd[16];            /* 16x16-word cells of the page read since emptied (bit = column) */
static int tc_rdany, tc_hw;
static unsigned tc_gen;
static TcTab tc_tab;                  /* table of the primitive being drawn */
static int tc_used;
static uint32_t tc_hwflag;            /* HWM_TCACHE while drawing with tc_tab */

static uint32_t tm_tag[256];          /* the timing model's copy of the tags (tm_tex_tri) */
static void tc_clear(void) {
    tc_nrec = 0; tc_rdany = 0; tc_nold = 0;
    memset(tc_rd, 0, sizeof tc_rd);
    memset(tc_tag, 0xFF, sizeof tc_tag);
    memset(tc_old, 0, sizeof tc_old);
}
static void tc_flush(void) { tc_clear(); memset(tm_tag, 0xFF, sizeof tm_tag); }

/* texture page in use: a new base or a change to or from 4-bit empties it */
static void tc_page(int tpx, int tpy, int depth) {
    int four = depth == 0;
    if (tpx != tc_px || tpy != tc_py || four != tc_4) { tc_flush(); tc_px = tpx; tc_py = tpy; tc_4 = four; }
}

/* old copies are lost when the renderer changes (scale, device, fallback) */
static void tc_check(void) {
    if (tc_nold && (tc_hw != g_gpu_hw || (g_gpu_hw && hw_tc_gen() != tc_gen))) {
        int px = tc_px, py = tc_py, f = tc_4;
        tc_clear(); tc_px = px; tc_py = py; tc_4 = f;   /* the cache itself is unchanged */
    }
}

/* a drawn pixel at raster position pos reads VRAM word (x, y) */
static inline void tc_access(int x, int y, uint32_t pos, int build) {
    x &= 1023; y &= 511;
    int l = tc_4 ? (((x >> 2) & 3) | ((y & 63) << 2)) : (((x >> 2) & 7) | ((y & 31) << 3));
    uint32_t tag = ((uint32_t)y << 10) | (uint32_t)(x & ~3);
    if (tc_tag[l] == tag) { if (tc_old[l]) tc_used = 1; return; }
    if (tc_old[l]) { tc_old[l] = 0; tc_nold--; if (build) tc_tab.e[l].until = pos; }
    tc_tag[l] = tag;
}

static inline void tc_texaddr(const DS *st, int u, int v, int tpx, int tpy, int depth, int *x, int *y) {
    u = ((u & ~(st->twmx * 8)) | ((st->twox & st->twmx) * 8)) & 255;
    v = ((v & ~(st->twmy * 8)) | ((st->twoy & st->twmy) * 8)) & 255;
    *x = tpx + (depth == 0 ? u >> 2 : depth == 1 ? u >> 1 : u);
    *y = tpy + v;
}

/* the pixels raster() draws at 1x, in its order, and their texels */
static void tc_walk(const TcRec *r, int build) {
    const DS *st = &r->st;
    int x, y;
    if (r->rect) {
        int x0 = r->v[0].x, y0 = r->v[0].y, w = r->v[1].x, h = r->v[1].y, u0 = r->v[0].u, v0 = r->v[0].v;
        for (int j = 0; j < h; j++) {
            int py = y0 + j;
            if (py < st->da_y1 || py > st->da_y2) continue;
            for (int i = 0; i < w; i++) {
                int px = x0 + i;
                if (px < st->da_x1 || px > st->da_x2) continue;
                tc_texaddr(st, r->flipx ? u0 + 1 - i : u0 + i, r->flipy ? v0 - j : v0 + j, r->tpx, r->tpy, r->depth, &x, &y);
                tc_access(x, y, ((uint32_t)py << 10) | (uint32_t)px, build);
            }
        }
        return;
    }
    Vtx v0 = r->v[0], v1 = r->v[1], v2 = r->v[2];
    int minx = v0.x, maxx = v0.x, miny = v0.y, maxy = v0.y;
    if (v1.x < minx) minx = v1.x; if (v1.x > maxx) maxx = v1.x;
    if (v2.x < minx) minx = v2.x; if (v2.x > maxx) maxx = v2.x;
    if (v1.y < miny) miny = v1.y; if (v1.y > maxy) maxy = v1.y;
    if (v2.y < miny) miny = v2.y; if (v2.y > maxy) maxy = v2.y;
    int64_t area = edge(&v0, &v1, v2.x, v2.y);
    if (area == 0) return;
    if (area < 0) { Vtx t = v1; v1 = v2; v2 = t; }
    if (minx < st->da_x1) minx = st->da_x1;
    if (miny < st->da_y1) miny = st->da_y1;
    if (maxx > st->da_x2) maxx = st->da_x2;
    if (maxy > st->da_y2) maxy = st->da_y2;
    if (minx > maxx || miny > maxy) return;
    int bias[3];
    int64_t dd[3];
    tri_bias(&v0, &v1, &v2, bias, dd);
    int X[3] = { v0.x, v1.x, v2.x }, Y[3] = { v0.y, v1.y, v2.y };
    int A[3][5] = { { 0, 0, 0, v0.u, v0.v }, { 0, 0, 0, v1.u, v1.v }, { 0, 0, 0, v2.u, v2.v } };
    int32_t gx[5], gy[5], base[5];
    gpu_tri_planes(X, Y, A, gx, gy, base);
    for (int py = miny; py <= maxy; py++) {
        int x0, x1;
        if (!tri_span(&v0, &v1, &v2, bias, dd, minx, maxx, py, &x0, &x1)) continue;
        for (int px = x0; px <= x1; px++) {
            int32_t u = hires_at(base[3], gx[3], gy[3], px - v0.x, py - v0.y, 1, 0, 1);
            int32_t v = hires_at(base[4], gx[4], gy[4], px - v0.x, py - v0.y, 1, 0, 1);
            tc_texaddr(st, u >> 12, v >> 12, r->tpx, r->tpy, r->depth, &x, &y);
            tc_access(x, y, ((uint32_t)py << 10) | (uint32_t)px, build);
        }
    }
}

/* walk the recorded primitives: the tags are then current */
static void tc_resolve(void) {
    for (int i = 0; i < tc_nrec; i++) tc_walk(&tc_rec[i], 0);
    tc_nrec = 0;
}

/* A textured primitive is about to be drawn (r: its pixels, umin..vmax: its
 * texel range). Returns the table to draw with, or NULL if every texel it
 * reads is VRAM's current one. */
static const TcTab *tc_draw(const TcRec *r, int umin, int umax, int vmin, int vmax) {
    tc_check();
    tc_page(r->tpx, r->tpy, r->depth);
    /* texel cells this primitive can read (the window or a wrap: all) */
    if (r->st.twmx || umin < 0 || umax > 255) { umin = 0; umax = 255; }
    if (r->st.twmy || vmin < 0 || vmax > 255) { vmin = 0; vmax = 255; }
    int sh = r->depth == 0 ? 2 : r->depth == 1 ? 1 : 0;
    int c1 = (umin >> sh) >> 4, c2 = (umax >> sh) >> 4;
    uint16_t m = (uint16_t)(((2u << c2) - 1) & ~((1u << c1) - 1));
    for (int cy = vmin >> 4; cy <= vmax >> 4; cy++) tc_rd[cy] |= m;
    tc_rdany = 1;
    if (!tc_nold) {   /* the cache holds what VRAM holds: only record */
        if (tc_nrec == TC_RECS) tc_resolve();
        tc_rec[tc_nrec++] = *r;
        return NULL;
    }
    tc_resolve();
    for (int l = 0; l < 256; l++) { tc_tab.e[l].tag = tc_old[l] ? tc_tag[l] : TC_NONE; tc_tab.e[l].until = TC_NONE; }
    tc_used = 0;
    tc_walk(r, 1);
    return tc_used ? &tc_tab : NULL;
}

/* VRAM rect x1..x2, y1..y2 (inclusive, inside VRAM) is about to be written:
 * lines loaded from it keep their words as an old copy. Triangles pass their
 * bounding box: lines it covers that the triangle leaves alone keep words
 * equal to VRAM's, which is harmless. A textured primitive announces its
 * write before its reads, so texels the cache held before it are read as
 * they were even where it draws over them. */
static void tc_write(int x1, int y1, int x2, int y2) {
    if (tc_px < 0 || !tc_rdany || x1 > x2 || y1 > y2) return;
    int ys = y1 > tc_py ? y1 : tc_py, ye = y2 < tc_py + 255 ? y2 : tc_py + 255;
    if (ys > ye) return;
    uint16_t m = 0;
    for (int c = 0; c < 16; c++) {
        int s = (tc_px + c * 16) & 1023;
        if (s <= x2 && s + 15 >= x1) m |= (uint16_t)(1u << c);
    }
    int any = 0;
    for (int cy = (ys - tc_py) >> 4; cy <= (ye - tc_py) >> 4 && !any; cy++) any = (tc_rd[cy] & m) != 0;
    if (!any) return;
    tc_check();
    tc_resolve();
    int xs[256], yv[256], n = 0;
    for (int l = 0; l < 256; l++) {
        if (tc_tag[l] == TC_NONE || tc_old[l]) continue;
        int x = (int)(tc_tag[l] & 1023), y = (int)(tc_tag[l] >> 10);
        if (y < y1 || y > y2 || x > x2 || x + 3 < x1) continue;
        xs[n] = x; yv[n] = y; n++;
        tc_old[l] = 1; tc_nold++;
    }
    if (!n) return;
    if (g_gpu_hw) hw_tc_save(xs, yv, n, tc_4);
    else {
        if (hs > 1 && nops) hv_flush();   /* recorded hires primitives may read these slots */
        for (int i = 0; i < n; i++)
            memcpy(&tc_store[(yv[i] & (tc_4 ? 63 : 31)) * 32 + (xs[i] & (tc_4 ? 15 : 31))], &VRAM(xs[i], yv[i]), 4 * sizeof(uint16_t));
    }
    tc_hw = g_gpu_hw;
    if (g_gpu_hw) tc_gen = hw_tc_gen();
}

/* the texel cache table in tct_pool (after new_op, which keeps room) */
static int tct_ref(const TcTab *t) {
    if (!t) return -1;
    tct_pool[ntcts] = *t;
    return ntcts++;
}

/* ------------------------------------------------ hardware renderer glue */
static HwPrim hw_prim(int textured, int semi, int smode, int tpx, int tpy, int depth, int clx, int cly) {
    HwPrim p;
    p.da_x1 = da_x1; p.da_y1 = da_y1; p.da_x2 = da_x2; p.da_y2 = da_y2;
    p.semi = semi; p.smode = smode; p.textured = textured; p.mask_check = mask_check;
    p.tpx = tpx; p.tpy = tpy; p.depth = depth; p.clutx = clx; p.cluty = cly;
    return p;
}

static HwVert hw_vert(float x, float y, int r, int g, int b, float u, float v, uint32_t tex, uint32_t misc) {
    HwVert q;
    q.x = x; q.y = y; q.color = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16);
    q.u = u; q.v = v; q.tex = tex; q.misc = misc;
    return q;
}

static uint32_t hw_tex(int tpx, int tpy, int depth, int clx, int cly) {
    return (uint32_t)(tpx / 64) | ((uint32_t)(tpy / 256) << 4) | ((uint32_t)depth << 5) |
           ((uint32_t)(clx / 16) << 7) | ((uint32_t)cly << 13);
}

static uint32_t hw_misc(int textured, int raw, int dith, int semi, int smode) {
    return (textured ? HWM_TEXTURED : 0) | (raw ? HWM_RAW : 0) | (dith ? HWM_DITHER : 0) |
           (mask_set ? HWM_MASKSET : 0) | (mask_check ? HWM_MASKCHK : 0) | (semi ? HWM_SEMI : 0) | ((uint32_t)smode << HWM_SMODE_SH) |
           ((uint32_t)tw_mask_x << 8) | ((uint32_t)tw_mask_y << 13) | ((uint32_t)tw_off_x << 18) | ((uint32_t)tw_off_y << 23) |
           (textured ? tc_hwflag : 0);
}

/* GPU drawing time for the timing model: the software rasterizer counts
 * pixels as it draws; here the count is estimated from the area. */
static void hw_clock(int64_t pixels, int textured, int semi) {
    if (pixels < 0) pixels = -pixels;
    gpu_clk_pending += (uint64_t)pixels * ((textured ? 1 : 0) + (semi ? 2 : 1));
}

static void hw_triangle(Vtx v0, Vtx v1, Vtx v2, const PolyAttr *pa) {
    uint32_t tex = hw_tex(pa->tpx, pa->tpy, pa->depth, pa->clut_x, pa->clut_y);
    int dith = dither && (pa->shaded || (pa->textured && !pa->raw));
    uint32_t misc = hw_misc(pa->textured, pa->raw, dith, pa->semi, pa->smode);
    HwVert q[3] = {
        hw_vert((float)v0.x, (float)v0.y, v0.r, v0.g, v0.b, (float)v0.u, (float)v0.v, tex, misc),
        hw_vert((float)v1.x, (float)v1.y, v1.r, v1.g, v1.b, (float)v1.u, (float)v1.v, tex, misc),
        hw_vert((float)v2.x, (float)v2.y, v2.r, v2.g, v2.b, (float)v2.u, (float)v2.v, tex, misc) };
    HwPrim p = hw_prim(pa->textured, pa->semi, pa->smode, pa->tpx, pa->tpy, pa->depth, pa->clut_x, pa->clut_y);
    hw_tris(q, 3, &p);
    /* the GPU only spends time on pixels inside the drawing area: big
     * polygons close to the camera are mostly off-screen (counting their
     * whole area kept a 3D fighting game waiting on a "busy" GPU for over a second) */
    int64_t area = edge(&v0, &v1, v2.x, v2.y) / 2;
    if (area < 0) area = -area;
    int bx1 = v0.x, bx2 = v0.x, by1 = v0.y, by2 = v0.y;
    if (v1.x < bx1) bx1 = v1.x; if (v1.x > bx2) bx2 = v1.x; if (v2.x < bx1) bx1 = v2.x; if (v2.x > bx2) bx2 = v2.x;
    if (v1.y < by1) by1 = v1.y; if (v1.y > by2) by2 = v1.y; if (v2.y < by1) by1 = v2.y; if (v2.y > by2) by2 = v2.y;
    int64_t bb = (int64_t)(bx2 - bx1 + 1) * (by2 - by1 + 1);
    if (bx1 < da_x1) bx1 = da_x1;
    if (bx2 > da_x2) bx2 = da_x2;
    if (by1 < da_y1) by1 = da_y1;
    if (by2 > da_y2) by2 = da_y2;
    int64_t cb = (bx2 < bx1 || by2 < by1) ? 0 : (int64_t)(bx2 - bx1 + 1) * (by2 - by1 + 1);
    if (cb < bb) area = area * cb / bb;   /* scale by the visible part of the bounding box */
    hw_clock(area, pa->textured, pa->semi);
}

/* axis-aligned quad as two triangles (rectangles, lines) */
static void hw_quad(float x0, float y0, float x1, float y1, int r, int g, int b, float u0, float v0, float u1, float v1,
                    uint32_t tex, uint32_t misc, const HwPrim *p) {
    HwVert q[6] = {
        hw_vert(x0, y0, r, g, b, u0, v0, tex, misc), hw_vert(x1, y0, r, g, b, u1, v0, tex, misc),
        hw_vert(x0, y1, r, g, b, u0, v1, tex, misc), hw_vert(x1, y0, r, g, b, u1, v0, tex, misc),
        hw_vert(x1, y1, r, g, b, u1, v1, tex, misc), hw_vert(x0, y1, r, g, b, u0, v1, tex, misc) };
    hw_tris(q, 6, p);
}

static void tm_triangle(const Vtx *v0, const Vtx *v1, const Vtx *v2, const PolyAttr *pa);
static void draw_triangle(Vtx v0, Vtx v1, Vtx v2, const PolyAttr *pa) {
    int minx = v0.x, maxx = v0.x, miny = v0.y, maxy = v0.y;
    if (v1.x < minx) minx = v1.x; if (v1.x > maxx) maxx = v1.x;
    if (v2.x < minx) minx = v2.x; if (v2.x > maxx) maxx = v2.x;
    if (v1.y < miny) miny = v1.y; if (v1.y > maxy) maxy = v1.y;
    if (v2.y < miny) miny = v2.y; if (v2.y > maxy) maxy = v2.y;
    if (maxx - minx >= 1024 || maxy - miny >= 512) return;
    if (g_timing_gpu) tm_triangle(&v0, &v1, &v2, pa);
    const uint16_t *pal = pa->textured ? clut_use(pa->depth, pa->clut_x, pa->clut_y) : cc_pal;
    DS st = cur_ds();
    const TcTab *tt = NULL;
    tc_write(minx > da_x1 ? minx : da_x1, miny > da_y1 ? miny : da_y1, maxx < da_x2 ? maxx : da_x2, maxy < da_y2 ? maxy : da_y2);
    if (pa->textured) {   /* texel cache: the pixels it writes (above), then the texels it reads */
        TcRec r;
        memset(&r, 0, sizeof r);
        r.depth = (uint8_t)pa->depth; r.tpx = (int16_t)pa->tpx; r.tpy = (int16_t)pa->tpy; r.st = st;
        r.v[0] = v0; r.v[1] = v1; r.v[2] = v2;
        int umin = v0.u, umax = v0.u, vmin = v0.v, vmax = v0.v;
        if (v1.u < umin) umin = v1.u; if (v1.u > umax) umax = v1.u; if (v2.u < umin) umin = v2.u; if (v2.u > umax) umax = v2.u;
        if (v1.v < vmin) vmin = v1.v; if (v1.v > vmax) vmax = v1.v; if (v2.v < vmin) vmin = v2.v; if (v2.v > vmax) vmax = v2.v;
        tt = tc_draw(&r, umin - 1, umax + 1, vmin - 1, vmax + 1);   /* a texel beyond the vertices' at most */
    }
    if (g_gpu_hw) {
        if (tt) { hw_tc_table(tt); tc_hwflag = HWM_TCACHE; }
        hw_triangle(v0, v1, v2, pa);
        tc_hwflag = 0;
        return;
    }
    raster(v0, v1, v2, pa, pal, &st, g_vram, 1024, 1, 0, 1, tt);
    if (hs > 1) {
        HOp *o = new_op(OP_TRI);
        o->u.tri.v[0] = v0; o->u.tri.v[1] = v1; o->u.tri.v[2] = v2;
        o->u.tri.pa = *pa;
        o->u.tri.pal = pa->textured && pa->depth < 2 ? pal_ref() : 0;
        o->u.tri.tct = tct_ref(tt);
    }
}

/* native plot (2D primitives), mirrored as an hs x hs block into hires */
static inline void plot(int x, int y, uint16_t c, int semi, int smode) {
    gpu_clk_pending += semi ? 2 : 1;
    DS st = cur_ds();
    put(&st, &VRAM(x, y), c, semi, smode);
    if (hs > 1) {
        HOp *o = new_op(OP_BLOCK);
        o->u.blk.x = (int16_t)x; o->u.blk.y = (int16_t)y; o->u.blk.c = c;
        o->u.blk.semi = (uint8_t)semi; o->u.blk.smode = (uint8_t)smode;
    }
}

/* direct (unrecorded) hires block write: only after hv_flush() */
static void hv_block_set(int x, int y, uint16_t c) {
    int X = (x & 1023) * hs, Y = (y & 511) * hs;
    for (int j = 0; j < hs; j++) {
        uint16_t *row = HVP(X, Y + j);
        for (int i = 0; i < hs; i++) row[i] = c;
    }
}

void gpu_set_scale(int s) {
    if (g_gpu_hw) { hw_set_scale(s); g_gpu_scale = hw_scale(); return; }   /* 1..8 */
    if (s < 1) s = 1;
    if (s > 8) s = 8;
    if (s == hs && (hv || s == 1)) { g_gpu_scale = s; return; }
    hv_flush();
    free(hv);
    hv = NULL;
    hs = s; hv_stride = 1024 * s;
    g_gpu_scale = s;
    if (s > 1) {
        if (!ops) ops = malloc(sizeof(HOp) * MAX_OPS);
        if (!pal_pool) pal_pool = malloc(sizeof(uint16_t) * 256 * MAX_PALS);
        if (!tct_pool) tct_pool = malloc(sizeof(TcTab) * MAX_TCTS);
        workers_start();
        hv = malloc((size_t)hv_stride * (512 * s) * 2);
        for (int y = 0; y < 512; y++)
            for (int x = 0; x < 1024; x++) hv_block_set(x, y, VRAM(x, y));
    }
}

/* Display source: hires buffer when active (flushed), else native VRAM. */
const uint16_t *gpu_display_buffer(int *scale, int *stride) {
    if (hs > 1) { hv_flush(); *scale = hs; *stride = hv_stride; return hv; }
    *scale = 1; *stride = 1024; return g_vram;
}

/* Timing model: a triangle's cost from the part of it inside the drawing
 * area (the triangle clipped to that rectangle; area and rows). */
static int tm_clip_edge(const double *in, int n, double *out, int axis, double lim, int keep_below) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        const double *a = in + i * 2, *b = in + ((i + 1) % n) * 2;
        int ain = keep_below ? a[axis] <= lim : a[axis] >= lim;
        int bin = keep_below ? b[axis] <= lim : b[axis] >= lim;
        if (ain) { out[m * 2] = a[0]; out[m * 2 + 1] = a[1]; m++; }
        if (ain != bin) {
            double t = (lim - a[axis]) / (b[axis] - a[axis]);
            out[m * 2] = a[0] + (b[0] - a[0]) * t; out[m * 2 + 1] = a[1] + (b[1] - a[1]) * t; m++;
        }
    }
    return m;
}

/* Timing model: texture cache lines a primitive loads. The cache's tags
 * are followed as in tc_walk (row by row, left to right, each texel's line
 * read before the next pixel), with tags of its own (tm_tag) that the same
 * commands empty, so lines stay loaded from one primitive to the next.
 * A row is walked a cache line at a time, not a pixel at a time: along a
 * row the texel coordinates change linearly, so the pixels up to the next
 * line boundary (16, 8 or 4 texels across, one texel down) all read the
 * line already checked. A texture window breaks that, so then every pixel
 * is checked. */
static uint64_t tm_misses;
static inline void tm_access(const DS *st, int u, int v, int tpx, int tpy, int depth) {
    int x, y;
    tc_texaddr(st, u, v, tpx, tpy, depth, &x, &y);
    x &= 1023; y &= 511;
    int l = tc_4 ? (((x >> 2) & 3) | ((y & 63) << 2)) : (((x >> 2) & 7) | ((y & 31) << 3));
    uint32_t tag = ((uint32_t)y << 10) | (uint32_t)(x & ~3);
    if (tm_tag[l] != tag) { tm_tag[l] = tag; tm_misses++; }
}
/* pixels from a plane value a (texel * 4096) stepping by g per pixel until
 * a's texel crosses a multiple of 1 << lg (at most n) */
static inline int64_t tm_run(int32_t a, int32_t g, int lg, int64_t n) {
    if (!g) return n;
    int64_t c = (int64_t)(a >> 12) >> lg, k;
    if (g > 0) { int64_t b = ((c + 1) << lg) * 4096; k = (b - a + g - 1) / g; }
    else { int64_t b = (c << lg) * 4096; k = (a - b) / -(int64_t)g + 1; }
    return k < n ? k : n;
}
static uint64_t tm_tex_tri(Vtx v0, Vtx v1, Vtx v2, const PolyAttr *pa) {
    DS st = cur_ds();
    tc_page(pa->tpx, pa->tpy, pa->depth);
    tm_misses = 0;
    int minx = v0.x, maxx = v0.x, miny = v0.y, maxy = v0.y;
    if (v1.x < minx) minx = v1.x; if (v1.x > maxx) maxx = v1.x;
    if (v2.x < minx) minx = v2.x; if (v2.x > maxx) maxx = v2.x;
    if (v1.y < miny) miny = v1.y; if (v1.y > maxy) maxy = v1.y;
    if (v2.y < miny) miny = v2.y; if (v2.y > maxy) maxy = v2.y;
    int64_t area = edge(&v0, &v1, v2.x, v2.y);
    if (area == 0) return 0;
    if (area < 0) { Vtx t = v1; v1 = v2; v2 = t; }
    if (minx < da_x1) minx = da_x1;
    if (miny < da_y1) miny = da_y1;
    if (maxx > da_x2) maxx = da_x2;
    if (maxy > da_y2) maxy = da_y2;
    if (minx > maxx || miny > maxy) return 0;
    int bias[3];
    int64_t dd[3];
    tri_bias(&v0, &v1, &v2, bias, dd);
    int X[3] = { v0.x, v1.x, v2.x }, Y[3] = { v0.y, v1.y, v2.y };
    int A[3][5] = { { 0, 0, 0, v0.u, v0.v }, { 0, 0, 0, v1.u, v1.v }, { 0, 0, 0, v2.u, v2.v } };
    int32_t gx[5], gy[5], base[5];
    gpu_tri_planes(X, Y, A, gx, gy, base);
    int lg = 4 - pa->depth, win = st.twmx || st.twmy;
    for (int py = miny; py <= maxy; py++) {
        int x0, x1;
        if (!tri_span(&v0, &v1, &v2, bias, dd, minx, maxx, py, &x0, &x1)) continue;
        uint32_t u = (uint32_t)base[3] + (uint32_t)gx[3] * (uint32_t)(x0 - v0.x) + (uint32_t)gy[3] * (uint32_t)(py - v0.y);
        uint32_t v = (uint32_t)base[4] + (uint32_t)gx[4] * (uint32_t)(x0 - v0.x) + (uint32_t)gy[4] * (uint32_t)(py - v0.y);
        for (int64_t left = (int64_t)x1 - x0 + 1; left > 0;) {
            tm_access(&st, (int32_t)u >> 12, (int32_t)v >> 12, pa->tpx, pa->tpy, pa->depth);
            int64_t n = win ? 1 : tm_run((int32_t)v, gx[4], 0, tm_run((int32_t)u, gx[3], lg, left));
            u += (uint32_t)gx[3] * (uint32_t)n; v += (uint32_t)gx[4] * (uint32_t)n;
            left -= n;
        }
    }
    return tm_misses;
}
/* the same for a rectangle: one texel per pixel (flips as in tc_walk) */
static uint64_t tm_tex_rect(int x0, int y0, int w, int h, int u0, int v0, int depth, int fx, int fy) {
    DS st = cur_ds();
    tc_page(tp_x, tp_y, depth);
    tm_misses = 0;
    int i0 = da_x1 - x0 > 0 ? da_x1 - x0 : 0, i1 = da_x2 - x0 < w - 1 ? da_x2 - x0 : w - 1;
    int j0 = da_y1 - y0 > 0 ? da_y1 - y0 : 0, j1 = da_y2 - y0 < h - 1 ? da_y2 - y0 : h - 1;
    int L = 16 >> depth, win = st.twmx || st.twmy;
    for (int j = j0; j <= j1; j++) {
        int v = fy ? v0 - j : v0 + j;
        for (int i = i0; i <= i1;) {
            int u = fx ? u0 + 1 - i : u0 + i;
            tm_access(&st, u, v, tp_x, tp_y, depth);
            int c = u & (L - 1);
            i += win ? 1 : fx ? c + 1 : L - c;
        }
    }
    return tm_misses;
}

static void tm_triangle(const Vtx *v0, const Vtx *v1, const Vtx *v2, const PolyAttr *pa) {
    double p[2][2 * 8];
    int n = 3;
    p[0][0] = v0->x; p[0][1] = v0->y; p[0][2] = v1->x; p[0][3] = v1->y; p[0][4] = v2->x; p[0][5] = v2->y;
    n = tm_clip_edge(p[0], n, p[1], 0, da_x1, 0);
    n = tm_clip_edge(p[1], n, p[0], 0, da_x2 + 1.0, 1);
    n = tm_clip_edge(p[0], n, p[1], 1, da_y1, 0);
    n = tm_clip_edge(p[1], n, p[0], 1, da_y2 + 1.0, 1);
    tm_cost += T_TRI;
    if (n < 3) return;
    double area = 0, ylo = p[0][1], yhi = p[0][1];
    for (int i = 0; i < n; i++) {
        const double *a = p[0] + i * 2, *b = p[0] + ((i + 1) % n) * 2;
        area += a[0] * b[1] - b[0] * a[1];
        if (a[1] < ylo) ylo = a[1];
        if (a[1] > yhi) yhi = a[1];
    }
    int64_t px = (int64_t)((area < 0 ? -area : area) / 2);
    int rows = (int)(yhi - ylo);
    if (px <= 0) return;
    tm_cost += (uint64_t)rows * T_TRI_ROW;
    tm_pixels(px, pa->textured, pa->semi, pa->textured ? tm_tex_tri(*v0, *v1, *v2, pa) : 0);
}

static void cmd_polygon(void) {
    uint32_t op = cmd[0] >> 24;
    int shaded = (op >> 4) & 1, quad = (op >> 3) & 1, textured = (op >> 2) & 1, semi = (op >> 1) & 1, raw = op & 1;
    int nv = quad ? 4 : 3;
    Vtx v[4];
    PolyAttr pa = { shaded, textured, semi, raw && textured, tp_x, tp_y, tex_depth, semi_mode, 0, 0 };
    int i = 0;
    for (int k = 0; k < nv; k++) {
        uint32_t col = (k == 0 || !shaded) ? cmd[0] : cmd[i];
        if (k > 0 && shaded) i++;
        if (k == 0) i = 1;
        uint32_t xy = cmd[i++];
        v[k].r = col & 0xFF; v[k].g = (col >> 8) & 0xFF; v[k].b = (col >> 16) & 0xFF;
        v[k].x = sext11(xy) + off_x;
        v[k].y = sext11(xy >> 16) + off_y;
        if (textured) {
            uint32_t uv = cmd[i++];
            v[k].u = uv & 0xFF; v[k].v = (uv >> 8) & 0xFF;
            if (k == 0) { pa.clut_x = ((uv >> 16) & 0x3F) * 16; pa.clut_y = (uv >> 22) & 0x1FF; }
            if (k == 1) {
                uint32_t tp = uv >> 16;
                pa.tpx = (tp & 15) * 64; pa.tpy = ((tp >> 4) & 1) * 256;
                pa.smode = (tp >> 5) & 3; pa.depth = (tp >> 7) & 3;
                /* polygon tpage also updates the global draw mode */
                tp_x = pa.tpx; tp_y = pa.tpy; semi_mode = pa.smode; tex_depth = pa.depth;
                tex_y2 = vram2mb ? (tp >> 11) & 1 : 0;
                tc_page(tp_x, tp_y, tex_depth);
            }
        } else {
            v[k].u = v[k].v = 0;
        }
    }
    if (pa.depth == 3) pa.depth = 2;
    if (textured && tex_absent(tex_y2)) return;
    if (raw && textured) { for (int k = 0; k < nv; k++) v[k].r = v[k].g = v[k].b = 128; }
    {   /* PSX_TRACE_SPIKES=1: log polygons with a very long edge (debugging) */
        static int on = -1, n;
        if (on < 0) { const char *e = getenv("PSX_TRACE_SPIKES"); on = e && *e == '1'; }
        if (on && n < 400) {
            int mx = 0;
            for (int a = 0; a < nv; a++) for (int b = 0; b < nv; b++) {
                int d = abs(v[a].x - v[b].x) + abs(v[a].y - v[b].y);
                if (d > mx) mx = d;
            }
            if (mx > 300) {
                extern uint32_t g_gpu_packet_addr;
                n++;
                LOG("spike: op %02X pkt %08X  (%d,%d) (%d,%d) (%d,%d) (%d,%d) off (%d,%d)", cmd[0] >> 24, g_gpu_packet_addr,
                    v[0].x, v[0].y, v[1].x, v[1].y, v[2].x, v[2].y, nv > 3 ? v[3].x : 0, nv > 3 ? v[3].y : 0, off_x, off_y);
            }
        }
    }
    draw_triangle(v[0], v[1], v[2], &pa);
    if (quad) draw_triangle(v[1], v[2], v[3], &pa);
}

/* --------------------------------------------------------------- lines */
/* Pixel i (0..steps) of a line: both end points are drawn; colour of the
 * first vertex if the vertices coincide (psx-spx). Shared by both renderers
 * so they draw the same pixels in the same colours.
 * The rules below reproduce ps1-tests gpu/lines (recorded on a console):
 * the minor coordinate steps in 16.16 fixed point from the pixel centre.
 * On an X-major line Y steps by ceil(|dy| * 65536 / steps) from +0x8000, so a
 * tie goes to the next row; on a Y-major line X steps by the truncated value
 * from +0x7FFF, so a tie stays. Colours step like polygon colours: 12
 * fractional bits, truncated step, starting half a step up. */
static void line_pixel(const Vtx *a, const Vtx *b, int shaded, int steps, int i, int *x, int *y, int *r, int *g, int *bl) {
    int dx = b->x - a->x, dy = b->y - a->y;
    *x = a->x; *y = a->y;
    *r = a->r; *g = a->g; *bl = a->b;
    if (!steps) return;
    if (abs(dx) >= abs(dy)) {
        int64_t st = (((int64_t)abs(dy) << 16) + steps - 1) / steps;
        *x = a->x + (dx >= 0 ? i : -i);
        *y = (int)((((int64_t)a->y << 16) + 0x8000 + (dy >= 0 ? st : -st) * i) >> 16);
    } else {
        int64_t st = ((int64_t)abs(dx) << 16) / steps;
        *y = a->y + (dy >= 0 ? i : -i);
        *x = (int)((((int64_t)a->x << 16) + 0x7FFF + (dx >= 0 ? st : -st) * i) >> 16);
    }
    if (shaded) {
        *r = ((a->r << 12) + 2048 + ((b->r - a->r) * 4096 / steps) * i) >> 12;
        *g = ((a->g << 12) + 2048 + ((b->g - a->g) * 4096 / steps) * i) >> 12;
        *bl = ((a->b << 12) + 2048 + ((b->b - a->b) * 4096 / steps) * i) >> 12;
    }
}

/* Hardware renderer: the line's pixels as flat-coloured runs (a run grows
 * along a row or a column while the colour stays the same), so every pixel
 * and colour is exact on any GPU; dithering is applied per pixel by the
 * shader exactly as shade() does. */
static void hw_line(Vtx a, Vtx b, int shaded, int semi, int steps) {
    static HwVert q[6 * 1024];
    int n = 0;
    uint32_t misc = hw_misc(0, 0, dither, semi, semi_mode);
    HwPrim p = hw_prim(0, semi, semi_mode, 0, 0, 0, 0, 0);
    int rx1 = 0, ry1 = 0, rx2 = -1, ry2 = 0, rr = 0, rg = 0, rb = 0, have = 0;
    for (int i = 0; i <= steps + 1; i++) {
        int x = 0, y = 0, r = 0, g = 0, bl = 0, in = 0;
        if (i <= steps) {
            line_pixel(&a, &b, shaded, steps, i, &x, &y, &r, &g, &bl);
            in = x >= da_x1 && x <= da_x2 && y >= da_y1 && y <= da_y2;
            if (in && have && r == rr && g == rg && bl == rb &&
                ((ry1 == ry2 && y == ry1 && (x == rx2 + 1 || x == rx1 - 1)) ||
                 (rx1 == rx2 && x == rx1 && (y == ry2 + 1 || y == ry1 - 1)))) {
                if (x < rx1) rx1 = x; if (x > rx2) rx2 = x;
                if (y < ry1) ry1 = y; if (y > ry2) ry2 = y;
                continue;
            }
        }
        if (have) {   /* emit the finished run */
            float x0 = (float)rx1, y0 = (float)ry1, x1 = (float)(rx2 + 1), y1 = (float)(ry2 + 1);
            q[n++] = hw_vert(x0, y0, rr, rg, rb, 0, 0, 0, misc); q[n++] = hw_vert(x1, y0, rr, rg, rb, 0, 0, 0, misc);
            q[n++] = hw_vert(x0, y1, rr, rg, rb, 0, 0, 0, misc); q[n++] = hw_vert(x1, y0, rr, rg, rb, 0, 0, 0, misc);
            q[n++] = hw_vert(x1, y1, rr, rg, rb, 0, 0, 0, misc); q[n++] = hw_vert(x0, y1, rr, rg, rb, 0, 0, 0, misc);
            have = 0;
        }
        if (in) { rx1 = rx2 = x; ry1 = ry2 = y; rr = r; rg = g; rb = bl; have = 1; }
    }
    if (n) hw_tris(q, n, &p);
    hw_clock(steps + 1, 0, semi);
}

/* Lines longer than 1023 x 511 are not drawn; only the part inside the
 * drawing area is. Monochrome and shaded lines are both dithered. */
static void draw_line(Vtx a, Vtx b, int shaded, int semi) {
    int dx = b.x - a.x, dy = b.y - a.y;
    if (abs(dx) >= 1024 || abs(dy) >= 512) return;
    int steps = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
    if (g_timing_gpu) {   /* timing model: setup plus the pixels inside the drawing area */
        int64_t px = 0;
        for (int i = 0; i <= steps; i++) {
            int x, y, r, g, bl;
            line_pixel(&a, &b, 0, steps, i, &x, &y, &r, &g, &bl);
            px += x >= da_x1 && x <= da_x2 && y >= da_y1 && y <= da_y2;
        }
        tm_cost += T_LINE;
        tm_pixels(px, 0, semi, 0);
    }
    {
        int x1 = a.x < b.x ? a.x : b.x, x2 = a.x < b.x ? b.x : a.x, y1 = a.y < b.y ? a.y : b.y, y2 = a.y < b.y ? b.y : a.y;
        tc_write(x1 > da_x1 ? x1 : da_x1, y1 > da_y1 ? y1 : da_y1, x2 < da_x2 ? x2 : da_x2, y2 < da_y2 ? y2 : da_y2);
    }
    if (g_gpu_hw) { hw_line(a, b, shaded, semi, steps); return; }
    for (int i = 0; i <= steps; i++) {
        int x, y, r, g, bl;
        line_pixel(&a, &b, shaded, steps, i, &x, &y, &r, &g, &bl);
        if (x < da_x1 || x > da_x2 || y < da_y1 || y > da_y2) continue;
        plot(x, y, shade(r, g, bl, x, y, dither), semi, semi_mode);
    }
}

static Vtx line_prev;
static int line_shaded, line_semi, line_have_color;
static uint32_t line_color;

static void line_vertex(uint32_t col, uint32_t xy, int first) {
    Vtx v;
    v.r = col & 0xFF; v.g = (col >> 8) & 0xFF; v.b = (col >> 16) & 0xFF;
    v.x = sext11(xy) + off_x; v.y = sext11(xy >> 16) + off_y;
    v.u = v.v = 0;
    if (!first) draw_line(line_prev, v, line_shaded, line_semi);
    line_prev = v;
}

/* ---------------------------------------------------------- rectangles */
/* Flipped rectangles (E1h bits 12/13) step the texture coordinate down.
 * On the console (ps1-tests gpu/texture-flip, recorded on hardware) an
 * X-flipped rectangle starts one texel to the right, at U+1, U, U-1, ...,
 * while a Y-flipped one starts at V: V, V-1, ... Both renderers draw this. */
static void cmd_rect(void) {
    uint32_t op = cmd[0] >> 24;
    int size = (op >> 3) & 3, textured = (op >> 2) & 1, semi = (op >> 1) & 1, raw = op & 1;
    int i = 1;
    uint32_t xy = cmd[i++];
    int x0 = sext11(xy) + off_x, y0 = sext11(xy >> 16) + off_y;
    int u0 = 0, v0 = 0, clx = 0, cly = 0;
    if (textured) {
        uint32_t uv = cmd[i++];
        u0 = uv & 0xFF; v0 = (uv >> 8) & 0xFF;
        clx = ((uv >> 16) & 0x3F) * 16; cly = (uv >> 22) & 0x1FF;
    }
    int w, h;
    switch (size) {
    case 0: { uint32_t wh = cmd[i++]; w = wh & 0x3FF; h = (wh >> 16) & 0x1FF; break; }
    case 1: w = h = 1; break;
    case 2: w = h = 8; break;
    default: w = h = 16; break;
    }
    if (textured && tex_absent(tex_y2)) return;
    int r = cmd[0] & 0xFF, g = (cmd[0] >> 8) & 0xFF, b = (cmd[0] >> 16) & 0xFF;
    int depth = tex_depth == 3 ? 2 : tex_depth;
    const uint16_t *pal = textured ? clut_use(depth, clx, cly) : cc_pal;
    const TcTab *tt = NULL;
    tc_write(x0 > da_x1 ? x0 : da_x1, y0 > da_y1 ? y0 : da_y1, x0 + w - 1 < da_x2 ? x0 + w - 1 : da_x2, y0 + h - 1 < da_y2 ? y0 + h - 1 : da_y2);
    if (textured) {   /* texel cache: the pixels it writes (above), then the texels it reads */
        TcRec rc;
        memset(&rc, 0, sizeof rc);
        rc.rect = 1; rc.depth = (uint8_t)depth; rc.flipx = (uint8_t)rect_flip_x; rc.flipy = (uint8_t)rect_flip_y;
        rc.tpx = (int16_t)tp_x; rc.tpy = (int16_t)tp_y; rc.st = cur_ds();
        rc.v[0].x = x0; rc.v[0].y = y0; rc.v[0].u = u0; rc.v[0].v = v0; rc.v[1].x = w; rc.v[1].y = h;
        int ua = rect_flip_x ? u0 + 2 - w : u0, va = rect_flip_y ? v0 + 1 - h : v0;
        tt = tc_draw(&rc, ua, ua + w - 1, va, va + h - 1);
    }
    if (g_timing_gpu) {   /* timing model: one texel per pixel, so w x h texels */
        int rows;
        int64_t px = tm_clip_rect(x0, y0, w, h, &rows);
        tm_cost += (uint64_t)rows * T_RECT_ROW;
        tm_pixels(px, textured, semi, textured ? tm_tex_rect(x0, y0, w, h, u0, v0, depth, rect_flip_x, rect_flip_y) : 0);
    }
    if (g_gpu_hw) {
        /* texel of pixel (x, y), as the software path below (integer planes) */
        float u0f = rect_flip_x ? (float)(u0 + 1) : (float)u0, u1f = rect_flip_x ? (float)(u0 + 1 - w) : (float)(u0 + w);
        float v0f = (float)v0, v1f = rect_flip_y ? (float)(v0 - h) : (float)(v0 + h);
        uint32_t tex = textured ? hw_tex(tp_x, tp_y, depth, clx, cly) : 0;
        uint32_t misc = hw_misc(textured, raw, 0, semi, semi_mode);
        HwPrim p = hw_prim(textured, semi, semi_mode, tp_x, tp_y, depth, clx, cly);
        if (raw && textured) r = g = b = 128;
        if (tt) { hw_tc_table(tt); misc |= HWM_TCACHE; }
        hw_quad((float)x0, (float)y0, (float)(x0 + w), (float)(y0 + h), r, g, b, u0f, v0f, u1f, v1f, tex, misc, &p);
        { int cx1 = x0 > da_x1 ? x0 : da_x1, cx2 = x0 + w - 1 < da_x2 ? x0 + w - 1 : da_x2;
          int cy1 = y0 > da_y1 ? y0 : da_y1, cy2 = y0 + h - 1 < da_y2 ? y0 + h - 1 : da_y2;
          if (cx2 >= cx1 && cy2 >= cy1) hw_clock((int64_t)(cx2 - cx1 + 1) * (cy2 - cy1 + 1), textured, semi); }
        return;
    }
    uint16_t flat = shade(r, g, b, 0, 0, 0);
    for (int y = 0; y < h; y++) {
        int py = y0 + y;
        if (py < da_y1 || py > da_y2) continue;
        for (int x = 0; x < w; x++) {
            int px = x0 + x;
            if (px < da_x1 || px > da_x2) continue;
            if (textured) {
                int u = rect_flip_x ? (u0 + 1 - x) : (u0 + x);
                int v = rect_flip_y ? (v0 - y) : (v0 + y);
                DS st = cur_ds();
                uint16_t t = texel(&st, u, v, tp_x, tp_y, depth, pal, tt, ((uint32_t)py << 10) | (uint32_t)px);
                gpu_clk_pending += 1;
                if (!t) continue;
                uint16_t c = raw ? t : modulate(t, r, g, b, px, py, 0);
                plot(px, py, c, semi && (t & 0x8000), semi_mode);
            } else {
                plot(px, py, flat, semi, semi_mode);
            }
        }
    }
}

/* ---------------------------------------------------------- VRAM ops */
static void cmd_fill(void) {
    uint32_t c = cmd[0];
    uint16_t col = (uint16_t)(((c >> 3) & 31) | (((c >> 11) & 31) << 5) | (((c >> 19) & 31) << 10));
    int x = cmd[1] & 0x3F0, y = (cmd[1] >> 16) & 0x1FF;
    int w = ((cmd[2] & 0x3FF) + 15) & ~15, h = (cmd[2] >> 16) & 0x1FF;
    /* texel cache: the fill does not empty it (psx-spx); the parts of the
     * rect inside VRAM, which it wraps */
    for (int py = y; py < y + h; py = (py | 511) + 1)
        for (int px = x; px < x + w; px = (px | 1023) + 1) {
            int rx = px & 1023, ry = py & 511;
            int ex = (x + w - 1) - (px - rx), ey = (y + h - 1) - (py - ry);
            tc_write(rx, ry, ex < 1023 ? ex : 1023, ey < 511 ? ey : 511);
        }
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) VRAM(x + i, y + j) = col;
    if (g_gpu_hw) hw_fill(x, y, w, h, col);
    if (hs > 1) {
        HOp *o = new_op(OP_FILL);
        o->u.fill.x = (int16_t)x; o->u.fill.y = (int16_t)y; o->u.fill.w = (int16_t)w; o->u.fill.h = (int16_t)h; o->u.fill.c = col;
    }
    gpu_clk_pending += (uint64_t)w * h / 2;
    if (g_timing_gpu) tm_cost += (uint64_t)h * ((uint64_t)w / 8 * TQ + T_FILL_ROW);   /* 8 pixels per clock */
}

static void cmd_copy(void) {
    int sx = cmd[1] & 0x3FF, sy = (cmd[1] >> 16) & 0x1FF;
    int dx = cmd[2] & 0x3FF, dy = (cmd[2] >> 16) & 0x1FF;
    int w = cmd[3] & 0x3FF, h = (cmd[3] >> 16) & 0x1FF;
    if (!w) w = 0x400;
    if (!h) h = 0x200;
    if (g_timing_gpu) tm_cost += (uint64_t)h * ((uint64_t)w * T_COPY_PX + T_COPY_ROW);   /* read and write each pixel */
    if (g_gpu_hw) { hw_copy(sx, sy, dx, dy, w, h, mask_set, mask_check); gpu_clk_pending += (uint64_t)w * h * 2; return; }
    static uint16_t line[1024];
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) line[i] = VRAM(sx + i, sy + j);
        for (int i = 0; i < w; i++) {
            uint16_t *p = &VRAM(dx + i, dy + j);
            if (mask_check && (*p & 0x8000)) continue;
            *p = line[i] | (mask_set ? 0x8000 : 0);
        }
    }
    if (hs > 1) {
        hv_flush();
        /* copy the high-resolution pixels too, so copied 3D stays sharp */
        int W = w * hs;
        uint16_t *tmp = malloc((size_t)W * 2);
        for (int j = 0; j < h * hs; j++) {
            int SY = sy * hs + j, DY = dy * hs + j;
            for (int i = 0; i < W; i++) tmp[i] = *HVP(sx * hs + i, SY);
            for (int i = 0; i < W; i++) {
                uint16_t *p = HVP(dx * hs + i, DY);
                if (mask_check && (*p & 0x8000)) continue;
                *p = tmp[i] | (mask_set ? 0x8000 : 0);
            }
        }
        free(tmp);
    }
}

int gpu_upload_active(void) { return xfer_active; }

static void xfer_pixel(uint16_t px) {
    uint16_t *p = &VRAM(xfer_x + xfer_cx, xfer_y + xfer_cy);
    if (g_gpu_hw) *p = px;   /* the upload applies mask set/check against GPU VRAM (g_vram may be stale) */
    else if (!(mask_check && (*p & 0x8000))) {
        *p = px | (mask_set ? 0x8000 : 0);
        if (hs > 1) hv_block_set(xfer_x + xfer_cx, xfer_y + xfer_cy, *p);
    }
    if (++xfer_cx >= xfer_w) {
        xfer_cx = 0;
        if (++xfer_cy >= xfer_h) {
            xfer_active = 0;
            /* timing model: written no sooner than the last word arrived */
            if (g_timing_gpu && tm_end < g_cpu.cyc) tm_end = g_cpu.cyc;
            if (g_gpu_hw) hw_upload(xfer_x, xfer_y, xfer_w, xfer_h, mask_set, mask_check);
        }
    }
}

/* ------------------------------------------------------------ GP0 */
static int cmd_words(uint32_t op) {
    if (op >= 0x20 && op < 0x40) {
        int shaded = (op >> 4) & 1, quad = (op >> 3) & 1, tex = (op >> 2) & 1;
        int nv = quad ? 4 : 3;
        return 1 + nv * (1 + tex) + (shaded ? nv - 1 : 0);
    }
    if (op >= 0x40 && op < 0x60) {
        if (op & 0x08) return -1;  /* polyline */
        return (op & 0x10) ? 4 : 3;
    }
    if (op >= 0x60 && op < 0x80) {
        int size = (op >> 3) & 3, tex = (op >> 2) & 1;
        return 2 + tex + (size == 0);
    }
    if (op >= 0x80 && op < 0xA0) return 4;
    if (op >= 0xA0 && op < 0xE0) return 3;
    if (op == 0x02) return 3;
    return 1;
}

static void exec_cmd(void) {
    uint32_t op = cmd[0] >> 24;
    if (op >= 0x20 && op < 0x40) { cmd_polygon(); return; }
    if (op >= 0x40 && op < 0x60) {
        line_shaded = (op >> 4) & 1; line_semi = (op >> 1) & 1;
        if (line_shaded) { line_vertex(cmd[0], cmd[1], 1); line_vertex(cmd[2], cmd[3], 0); }
        else { line_vertex(cmd[0], cmd[1], 1); line_vertex(cmd[0], cmd[2], 0); }
        return;
    }
    if (op >= 0x60 && op < 0x80) { cmd_rect(); return; }
    if (op >= 0x80 && op < 0xE0) tc_flush();   /* the VRAM copy commands empty the texel cache */
    if (op >= 0x80 && op < 0xA0) { cmd_copy(); return; }
    if (op >= 0xA0 && op < 0xC0) {
        xfer_x = cmd[1] & 0x3FF; xfer_y = (cmd[1] >> 16) & 0x1FF;
        xfer_w = ((cmd[2] & 0xFFFF) - 1) & 0x3FF; xfer_w++;
        xfer_h = (((cmd[2] >> 16) & 0xFFFF) - 1) & 0x1FF; xfer_h++;
        xfer_cx = xfer_cy = 0;
        xfer_active = 1;
        if (g_timing_gpu) tm_cost += (uint64_t)xfer_w * xfer_h * T_UPLOAD_PX;
        LOGN(3, "GPU upload %d,%d %dx%d", xfer_x, xfer_y, xfer_w, xfer_h);
        hv_flush();
        return;
    }
    if (op >= 0xC0 && op < 0xE0) {
        rd_x = cmd[1] & 0x3FF; rd_y = (cmd[1] >> 16) & 0x1FF;
        rd_w = ((cmd[2] & 0xFFFF) - 1) & 0x3FF; rd_w++;
        rd_h = (((cmd[2] >> 16) & 0xFFFF) - 1) & 0x1FF; rd_h++;
        rd_cx = rd_cy = 0;
        rd_active = 1;
        if (g_timing_gpu) tm_rd_cost = (uint64_t)rd_w * rd_h * T_DOWNLOAD_PX * 7 / (11 * TQ);
        if (g_gpu_hw) hw_readback(rd_x, rd_y, rd_w, rd_h);
        return;
    }
    switch (op) {
    case 0x01: clut_invalidate(); tc_flush(); break;   /* clear cache */
    case 0x02: cmd_fill(); break;
    case 0x1F: if (!g_timing_gpu) { irq_flag = 1; irq_raise(IRQ_GPU); } break;   /* timing model: when it runs */
    case 0xE1: {
        uint32_t v = cmd[0];
        e1_raw = v;
        tp_x = (v & 15) * 64; tp_y = ((v >> 4) & 1) * 256;
        semi_mode = (v >> 5) & 3; tex_depth = (v >> 7) & 3;
        dither = (v >> 9) & 1; draw_to_disp = (v >> 10) & 1; tex_y2 = vram2mb ? (v >> 11) & 1 : 0;
        rect_flip_x = (v >> 12) & 1; rect_flip_y = (v >> 13) & 1;
        tc_page(tp_x, tp_y, tex_depth);
        break;
    }
    case 0xE2: {
        uint32_t v = cmd[0];
        e2_raw = v & 0xFFFFF;
        tw_mask_x = v & 31; tw_mask_y = (v >> 5) & 31; tw_off_x = (v >> 10) & 31; tw_off_y = (v >> 15) & 31;
        break;
    }
    case 0xE3: e3_raw = cmd[0] & 0xFFFFF; da_x1 = cmd[0] & 0x3FF; da_y1 = (cmd[0] >> 10) & 0x1FF; break;
    case 0xE4: e4_raw = cmd[0] & 0xFFFFF; da_x2 = cmd[0] & 0x3FF; da_y2 = (cmd[0] >> 10) & 0x1FF; break;
    case 0xE5: e5_raw = cmd[0] & 0x3FFFFF; off_x = sext11(cmd[0]); off_y = sext11(cmd[0] >> 11); break;
    case 0xE6: mask_set = cmd[0] & 1; mask_check = (cmd[0] >> 1) & 1; break;
    default: break;
    }
}

void gpu_gp0(uint32_t v) {
    if (xfer_active) {
        xfer_pixel((uint16_t)v);
        if (xfer_active) xfer_pixel((uint16_t)(v >> 16));
        return;
    }
    if (poly_line_mode) {
        /* the terminator is recognised in the first word of a vertex (the
         * colour word of a shaded polyline); the first two vertices are
         * always taken as vertices */
        if ((v & 0xF000F000u) == 0x50005000u && cmd_len > 0 && !(line_shaded && line_have_color)) {
            poly_line_mode = 0; cmd_len = 0; return;
        }
        if (line_shaded) {
            if (!line_have_color) { line_color = v; line_have_color = 1; return; }
            line_vertex(line_color, v, 0);
            line_have_color = 0;
        } else {
            line_vertex(line_color, v, 0);
        }
        if (g_timing_gpu) tm_account(line_shaded ? 2 : 1);
        cmd_len++;
        return;
    }
    if (cmd_len == 0) {
        uint32_t op = v >> 24;
        cmd_need = cmd_words(op);
        if (cmd_need < 0) {
            /* polyline: first color + vertex, then stream */
            cmd[0] = v;
            cmd_len = 1;
            cmd_need = 2;
            line_shaded = (op >> 4) & 1; line_semi = (op >> 1) & 1;
            line_color = v;
            return;
        }
    }
    cmd[cmd_len++] = v;
    if (cmd_len >= cmd_need) {
        gpu_clk_pending += 16;
        uint32_t op = cmd[0] >> 24;
        if (op >= 0x48 && op < 0x60 && (op & 0x08)) {
            line_vertex(cmd[0], cmd[1], 1);
            poly_line_mode = 1;
            line_have_color = 0;
            if (g_timing_gpu) tm_account(2);
            cmd_len = 0;
            return;
        }
        exec_cmd();
        cmd_len = 0;
        if (gpu_clk_pending > 400000)   /* > ~7 ms of drawing in one command */
            LOGN(2, "GPU long command %08X %08X %08X %08X: %llu GPU clocks", cmd[0], cmd[1], cmd[2], cmd[3],
                 (unsigned long long)gpu_clk_pending);
        if (g_timing_gpu) {
            /* GP0(00h) and (E3h)-(E5h) take no FIFO space and no time */
            int nospace = op == 0x00 || (op >= 0xE3 && op <= 0xE5);
            gpu_clk_pending = 0;
            uint64_t start = tm_account(nospace ? 0 : cmd_need);
            if (op >= 0xC0 && op < 0xE0) tm_rd_ready = start;
            if (op >= 0xA0 && op < 0xC0) tm_xfer_start = start;
            if (op == 0x1F) {
                if (start > g_cpu.cyc) sched_set(EV_GPU, start, tm_irq_event);
                else tm_irq_event(start);
            }
        } else {
            gpu_account();
        }
    }
}

/* ------------------------------------------------------------ GP1 */
void gpu_gp1(uint32_t v) {
    uint32_t op = (v >> 24) & 0x3F;
    switch (op) {
    case 0x00:
        cmd_len = 0; xfer_active = 0; rd_active = 0; poly_line_mode = 0;
        clut_invalidate();   /* includes GP1(01h) (psx-spx) */
        tc_flush(); tc_px = -1;
        disp_disabled = 1; dma_dir = 0; irq_flag = 0;
        if (g_timing_gpu) { tm_reset(); sched_cancel(EV_GPU); }
        disp_x = disp_y = 0; disp_mode = 0;
        h_range1 = 0x200; h_range2 = 0xC00; v_range1 = 0x10; v_range2 = 0x100;
        /* GP0(E1h)-(E6h) = 0 */
        tp_x = tp_y = semi_mode = tex_depth = dither = draw_to_disp = tex_y2 = 0;
        rect_flip_x = rect_flip_y = 0; e1_raw = e2_raw = e3_raw = e4_raw = e5_raw = 0;
        tw_mask_x = tw_mask_y = tw_off_x = tw_off_y = 0;
        da_x1 = da_y1 = da_x2 = da_y2 = 0; off_x = off_y = 0; mask_set = mask_check = 0;
        break;
    case 0x01:   /* psx-spx: "Resets the command buffer and CLUT cache" */
        cmd_len = 0; xfer_active = 0; poly_line_mode = 0;
        clut_invalidate();
        if (g_timing_gpu) tm_reset();   /* the FIFO is emptied and drawing stops */
        break;
    case 0x02: irq_flag = 0; break;
    case 0x03: disp_disabled = v & 1; break;
    case 0x04: dma_dir = v & 3; break;
    case 0x05: { extern int g_flips; int nx = v & 0x3FE, ny = (v >> 10) & 0x1FF; if (nx != disp_x || ny != disp_y) g_flips++; disp_x = nx; disp_y = ny; break; }
    case 0x06: h_range1 = v & 0xFFF; h_range2 = (v >> 12) & 0xFFF; LOGN(3, "GPU h-range %X-%X", h_range1, h_range2); break;
    case 0x07: v_range1 = v & 0x3FF; v_range2 = (v >> 10) & 0x3FF; break;
    case 0x08: disp_mode = v & 0xFF; video_set_mode(v); break;   /* bit 3: PAL/NTSC timing */
    case 0x09: vram2mb = v & 1; break;   /* allow E1h bit 11; the stored bit stays */
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17:
    case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: case 0x1F:
        /* get GPU info (11h-1Fh mirror 10h). A v2 GPU decodes index bits 0-3;
         * 0, 1, 6 and 9-F leave the previous GPUREAD value unchanged */
        switch (v & 15) {
        case 2: gpuread_latch = e2_raw; break;
        case 3: gpuread_latch = e3_raw; break;
        case 4: gpuread_latch = e4_raw; break;
        case 5: gpuread_latch = e5_raw; break;
        case 7: gpuread_latch = 2; break;   /* GPU version 2 */
        case 8: gpuread_latch = 0; break;
        default: break;
        }
        break;
    }
}

uint32_t gpu_read(void) {
    if (rd_active) {
        uint32_t v = 0;
        for (int k = 0; k < 2; k++) {
            v |= (uint32_t)VRAM(rd_x + rd_cx, rd_y + rd_cy) << (16 * k);
            if (++rd_cx >= rd_w) {
                rd_cx = 0;
                if (++rd_cy >= rd_h) {
                    rd_active = 0;
                    /* timing model: the GPU reads VRAM while the data is taken
                     * (the time overlaps the DMA), from when GP0(C0h) started */
                    if (g_timing_gpu) {
                        uint64_t e = tm_rd_ready + tm_rd_cost;
                        if (e < g_cpu.cyc) e = g_cpu.cyc;
                        if (e > tm_end) tm_end = e;
                    }
                    break;
                }
            }
        }
        gpuread_latch = v;
    }
    return gpuread_latch;
}

/* DMA pacing (mem.c, [timing] dma and gpu both on): the cycle from which
 * the GPU asks for the next block of a CPU-to-GPU transfer (GPUSTAT bit 25,
 * see gpu_stat), or 0 if it asks now. Direction 2: once the GPU is ready
 * for a block (bit 28): idle, or running a CPU-to-VRAM copy that waits for
 * its data. Direction 1: once the FIFO is not full. */
uint64_t gpu_dma_request_at(void) {
    if (!g_timing_gpu) return 0;
    tm_prune();
    if (dma_dir == 2) {
        uint64_t t = xfer_active ? tm_xfer_start : tm_end;
        return t > g_cpu.cyc ? t : 0;
    }
    if (dma_dir == 1) {   /* the commands waiting leave room when they start */
        int w = tm_qwords;
        for (int j = 0; j < tm_qn && w >= T_FIFO_WORDS; j++) {
            int k = (tm_qh + j) % TM_QN;
            w -= tm_q[k].words;
            if (w < T_FIFO_WORDS) return tm_q[k].start;
        }
    }
    return 0;
}

uint32_t gpu_stat(void) {
    uint32_t s = 0;
    s |= (tp_x / 64) | ((tp_y / 256) << 4) | (semi_mode << 5) | (tex_depth << 7);
    s |= dither << 9 | draw_to_disp << 10 | mask_set << 11 | mask_check << 12;
    int interlace = (disp_mode >> 5) & 1;
    s |= (uint32_t)(interlace ? field : 1) << 13;   /* always 1 with interlace off */
    s |= (uint32_t)tex_y2 << 15;   /* texture page Y base 2 */
    s |= (uint32_t)((disp_mode >> 6) & 1) << 16;
    s |= (uint32_t)(disp_mode & 3) << 17;
    s |= (uint32_t)((disp_mode >> 2) & 1) << 19;
    s |= (uint32_t)((disp_mode >> 3) & 1) << 20;
    s |= (uint32_t)((disp_mode >> 4) & 1) << 21;
    s |= (uint32_t)interlace << 22;
    s |= (uint32_t)disp_disabled << 23;
    s |= (uint32_t)irq_flag << 24;
    extern int g_gpu_dma_looping;   /* an endless DMA list keeps the GPU busy */
    if (g_timing_gpu) {   /* see the timing model at the top */
        int idle = g_cpu.cyc >= tm_end && !g_gpu_dma_looping;
        int rd = rd_active && g_cpu.cyc >= tm_rd_ready;
        int ready = idle || xfer_active;   /* bit 28: also while A0h waits for data */
        tm_prune();
        s |= (uint32_t)(idle && !xfer_active) << 26;
        s |= (uint32_t)rd << 27;
        s |= (uint32_t)ready << 28;
        s |= (uint32_t)dma_dir << 29;
        switch (dma_dir) {
        case 1: if (tm_qwords < T_FIFO_WORDS) s |= 1u << 25; break;
        case 2: s |= (uint32_t)ready << 25; break;
        case 3: s |= (uint32_t)rd << 25; break;
        }
    } else {
        if (g_cpu.cyc >= g_gpu_busy_until && !g_gpu_dma_looping) s |= 1u << 26;
        s |= (uint32_t)(rd_active ? 1 : 0) << 27;
        s |= 1u << 28;
        s |= (uint32_t)dma_dir << 29;
        switch (dma_dir) {
        case 1: case 2: s |= 1u << 25; break;
        case 3: if (rd_active) s |= 1u << 25; break;
        }
    }
    int line = video_line();
    if (interlace) s |= (uint32_t)field << 31;
    else s |= (uint32_t)(line & 1) << 31;
    return s;
}

void gpu_vblank(void) {
    field ^= 1;
}

void gpu_get_display(GpuDisplay *d) {
    static const int hres[4] = { 256, 320, 512, 640 };
    int w = (disp_mode & 0x40) ? 368 : hres[disp_mode & 3];
    int interlace = (disp_mode >> 5) & 1, vres = (disp_mode >> 2) & 1;
    int h = v_range2 - v_range1;
    if (h <= 0 || h > 288) h = (disp_mode & 8) ? 256 : 240;
    if (vres && interlace) h *= 2;
    d->x = disp_x; d->y = disp_y; d->w = w; d->h = h;
    d->depth24 = (disp_mode >> 4) & 1;
    d->enabled = !disp_disabled;
    d->interlace = interlace;
}

void gpu_init(void) {
    if (g_timing_gpu) LOG("GPU timing model on ([timing] gpu = 1)");
    memset(g_vram, 0, sizeof g_vram);
    gpu_set_scale(g_gpu_scale);
    gpu_gp1(0);
}
