/* GIF: the PATH3 data path (DMA channel 2 and the GIF FIFO), GIFtag parsing
 * and the PACKED / REGLIST / IMAGE formats, the GIF registers at
 * 0x10003000-0x100037FF. The decoded register writes go to the GS drawing
 * side (gs_write_reg / gs_write_hwreg). PATH1 and PATH2 belong to the VIF
 * (round R4).
 *
 * Source: ps2tek "GIF" (psi-rockin.github.io/ps2tek, public) for the register
 * map, GIFtag and the PACKED layouts; ps2sdk's gif_registers.h / gs_gp.h
 * (AFL 2.0) for the register numbers. See docs/SOURCES.md.
 *
 * Modelled: PATH3 data waits in a queue (the 16-quadword FIFO plus whatever the
 * DMAC has delivered); the queue is drained when PATH3 is not masked
 * (GIF_MODE.M3R or VIF1's MSKPATH3), GIF_CTRL has not stopped the GIF and the
 * GS is not stalled by a second SIGNAL. A mask only takes effect between
 * packets (after a tag with EOP), except that intermittent mode (IMT) lets an
 * IMAGE transfer pause at a quadword boundary. */
#include <stdlib.h>
#include <string.h>
#include "ps2_hw.h"
#include "gs_priv.h"

enum { FLG_PACKED = 0, FLG_REGLIST = 1, FLG_IMAGE = 2 };

static uint64_t *g_q;           /* queued quadwords, 2 x u64 each */
static size_t g_qhead, g_qn, g_qcap;   /* head and count in quadwords, capacity in u64 */
static uint32_t g_mode;         /* GIF_MODE: bit 0 M3R, bit 2 IMT */
static int g_vif_mask;          /* VIF1 MSKPATH3 */
static int g_tstop;             /* GIF_CTRL.PSE */
static int g_busdir;            /* transfer direction (BUSDIR) */

/* the packet being decoded */
static int g_act;               /* inside a tag's data */
static int g_at_eop = 1;        /* the last tag ended its packet (or none yet) */
static int g_flg, g_nreg, g_eop;
static uint64_t g_tag_hi;       /* register descriptors */
static uint32_t g_loops;        /* PACKED/IMAGE: loops (quadwords for IMAGE) left */
static uint32_t g_dwleft;       /* REGLIST: doublewords left */
static int g_idx;               /* register descriptor in progress */
static int g_have_hi; static uint64_t g_hi;   /* REGLIST: the second half of a quadword, held back by a stall */
static uint32_t g_tag_w[4];     /* GIF_TAG0-3 */
static uint32_t g_q_bits = 0x3F800000u;   /* the Q of the last ST (1.0f after a tag) */
static uint64_t g_rgbaq;        /* the last RGBAQ value sent to the GS */
static int g_in_proc;

static void packet_reset(void) {
    g_qhead = g_qn = 0;
    g_act = 0; g_at_eop = 1; g_have_hi = 0; g_idx = 0; g_loops = g_dwleft = 0;
    g_q_bits = 0x3F800000u;
    memset(g_tag_w, 0, sizeof g_tag_w);
}

void gif_reset(void) {
    free(g_q); g_q = NULL; g_qcap = 0;
    g_mode = 0; g_vif_mask = 0; g_tstop = 0; g_busdir = 0;
    g_rgbaq = 0; g_in_proc = 0;
    packet_reset();
}

static int path3_masked(void) { return (g_mode & 1) || g_vif_mask; }
static int blocked(void) { return g_tstop || gs_priv_stalled(); }

/* one doubleword to a general register */
static void reg_write(int reg, uint64_t v) {
    if (reg == 1) g_rgbaq = v;
    gs_write_reg(reg, v);
}

/* PACKED: one quadword for register descriptor d */
static void packed_qw(int d, uint64_t lo, uint64_t hi) {
    switch (d) {
    case 0x0: reg_write(0x00, lo & 0x7FF); break;                                          /* PRIM */
    case 0x1:                                                                              /* RGBAQ, Q from the last ST */
        reg_write(0x01, (lo & 0xFF) | ((lo >> 32 & 0xFF) << 8) | ((hi & 0xFF) << 16) | ((hi >> 32 & 0xFF) << 24) | ((uint64_t)g_q_bits << 32));
        break;
    case 0x2:                                                                              /* ST + Q */
        g_q_bits = (uint32_t)hi;
        reg_write(0x02, lo);
        reg_write(0x01, (g_rgbaq & 0xFFFFFFFFull) | ((uint64_t)g_q_bits << 32));          /* the Q lands in the GS's RGBAQ */
        break;
    case 0x3: reg_write(0x03, (lo & 0x3FFF) | ((lo >> 32 & 0x3FFF) << 16)); break;        /* UV */
    case 0x4: case 0xC: {                                                                  /* XYZF2 / XYZF3 (ADC = bit 111) */
        uint64_t v = (lo & 0xFFFF) | ((lo >> 32 & 0xFFFF) << 16) | ((hi >> 4 & 0xFFFFFF) << 32) | ((hi >> 36 & 0xFF) << 56);
        reg_write((d == 0xC || (hi >> 47 & 1)) ? 0x0C : 0x04, v);
        break;
    }
    case 0x5: case 0xD: {                                                                  /* XYZ2 / XYZ3 */
        uint64_t v = (lo & 0xFFFF) | ((lo >> 32 & 0xFFFF) << 16) | ((hi & 0xFFFFFFFFull) << 32);
        reg_write((d == 0xD || (hi >> 47 & 1)) ? 0x0D : 0x05, v);
        break;
    }
    case 0xA: reg_write(0x0A, (hi >> 36 & 0xFF) << 56); break;                             /* FOG */
    case 0xE: reg_write((int)(hi & 0xFF), lo); break;                                      /* A+D */
    case 0xB: case 0xF: break;                                                             /* reserved, NOP */
    default: reg_write(d, lo); break;                                                      /* TEX0_1/2, CLAMP_1/2: the low 64 bits */
    }
}

/* REGLIST: one doubleword; the end of the data ends the packet */
static void reglist_dw(uint64_t v) {
    int d = (int)(g_tag_hi >> (4 * g_idx) & 0xF);
    if (d != 0xE && d != 0xF && d != 0xB) reg_write(d, v);
    if (++g_idx >= g_nreg) g_idx = 0;
    if (--g_dwleft == 0) { g_act = 0; g_at_eop = g_eop; }
}

static void start_tag(uint64_t lo, uint64_t hi) {
    uint32_t nloop = (uint32_t)(lo & 0x7FFF);
    g_eop = (int)(lo >> 15 & 1);
    g_flg = (int)(lo >> 58 & 3);
    if (g_flg == 3) g_flg = FLG_IMAGE;
    g_nreg = (int)(lo >> 60 & 0xF); if (!g_nreg) g_nreg = 16;
    g_tag_hi = hi;
    g_tag_w[0] = (uint32_t)lo; g_tag_w[1] = (uint32_t)(lo >> 32); g_tag_w[2] = (uint32_t)hi; g_tag_w[3] = (uint32_t)(hi >> 32);
    g_q_bits = 0x3F800000u;                                   /* Q is 1.0 after a tag is read */
    g_idx = 0;
    if (!nloop) { g_at_eop = g_eop; return; }                 /* only EOP means anything */
    if ((lo >> 46 & 1) && g_flg == FLG_PACKED) reg_write(0x00, lo >> 47 & 0x7FF);   /* PRE: PRIM */
    g_loops = nloop; g_dwleft = nloop * (uint32_t)g_nreg;
    g_act = 1;
}

static void process(void) {
    if (g_in_proc) return;
    g_in_proc = 1;
    for (;;) {
        if (blocked()) break;
        if (g_have_hi) { g_have_hi = 0; reglist_dw(g_hi); continue; }
        if (!g_qn) break;
        const uint64_t *qw = g_q + g_qhead * 2;
        if (!g_act) {
            if (g_at_eop && path3_masked()) break;
            uint64_t lo = qw[0], hi = qw[1];
            g_qhead++; g_qn--;
            start_tag(lo, hi);
            continue;
        }
        if (g_flg == FLG_IMAGE && (g_mode & 4) && path3_masked()) break;
        uint64_t lo = qw[0], hi = qw[1];
        g_qhead++; g_qn--;
        if (g_flg == FLG_PACKED) {
            packed_qw((int)(g_tag_hi >> (4 * g_idx) & 0xF), lo, hi);
            if (++g_idx >= g_nreg) {
                g_idx = 0;
                if (--g_loops == 0) { g_act = 0; g_at_eop = g_eop; }
            }
        } else if (g_flg == FLG_IMAGE) {
            gs_write_hwreg(lo); gs_write_hwreg(hi);
            if (--g_loops == 0) { g_act = 0; g_at_eop = g_eop; }
        } else {
            reglist_dw(lo);
            if (g_act) {                                       /* else the odd doubleword out is dropped */
                if (blocked()) { g_have_hi = 1; g_hi = hi; }
                else reglist_dw(hi);
            }
        }
    }
    if (!g_qn) g_qhead = 0;
    g_in_proc = 0;
}

void gif_resume(void) { process(); }
void gif_set_vif_path3_mask(int masked) { g_vif_mask = masked != 0; if (!masked) process(); }

int gif_path3_ready(void) {
    if (blocked()) return 0;
    if (!g_act && g_at_eop && path3_masked()) return 0;
    return g_qn < 4096;
}

void gif_path3_write(const uint64_t *qw, int n) {
    if (n <= 0) return;
    if (g_qhead && g_qhead * 2 >= g_qcap / 2) {                /* compact */
        memmove(g_q, g_q + g_qhead * 2, g_qn * 16);
        g_qhead = 0;
    }
    size_t need = (g_qhead + g_qn + (size_t)n) * 2;
    if (need > g_qcap) {
        size_t cap = g_qcap ? g_qcap : 512;
        while (cap < need) cap *= 2;
        uint64_t *p = realloc(g_q, cap * sizeof *p);
        if (!p) return;
        g_q = p; g_qcap = cap;
    }
    memcpy(g_q + (g_qhead + g_qn) * 2, qw, (size_t)n * 16);
    g_qn += (size_t)n;
    process();
}

/* ---- registers */
static uint32_t stat(void) {
    uint32_t s = 0;
    if (g_mode & 1) s |= 1u << 0;
    if (g_vif_mask) s |= 1u << 1;
    if (g_mode & 4) s |= 1u << 2;
    if (g_tstop) s |= 1u << 3;
    if (g_qn && !g_act && g_at_eop && path3_masked()) s |= 1u << 6;     /* PATH3 queued behind the mask */
    if (g_act) s |= (1u << 9) | (3u << 10);                             /* output busy, PATH3 active */
    if (g_busdir) s |= 1u << 12;
    s |= (uint32_t)(g_qn > 16 ? 16 : g_qn) << 24;
    return s;
}

void gs_priv_busdir(int v) { g_busdir = v & 1; }

uint32_t gif_io_rd(uint32_t a) {
    switch (a & 0x7F0) {
    case 0x000: return 0;                                   /* GIF_CTRL is write-only */
    case 0x010: return g_mode & 5;
    case 0x020: return stat();
    case 0x040: return g_tag_w[0];
    case 0x050: return g_tag_w[1];
    case 0x060: return g_tag_w[2];
    case 0x070: return g_tag_w[3];
    case 0x080: {                                           /* GIF_CNT: loops left, descriptor in progress */
        uint32_t left = g_act ? (g_flg == FLG_REGLIST ? (g_nreg ? g_dwleft / (uint32_t)g_nreg : 0) : g_loops) : 0;
        return (left & 0x7FFF) | ((uint32_t)g_idx << 16);
    }
    default: return 0;                                      /* P3CNT, P3TAG: PATH3 is never interrupted mid-packet here */
    }
}

void gif_io_wr(uint32_t a, uint32_t v) {
    switch (a & 0x7F0) {
    case 0x000:
        if (v & 1) packet_reset();
        g_tstop = (int)(v >> 3 & 1);
        process();
        break;
    case 0x010: g_mode = v & 5; process(); break;
    default: break;
    }
}

/* ---- PATH1 (VU1 XGKICK) and PATH2 (VIF1 DIRECT): R4 stubs, the VIF agent owns them */
void gif_path1_kick(uint32_t addr) {
    static int once;
    if (!once) { once = 1; LOG("gif: PATH1 (XGKICK at %X) is not implemented", addr); }
}
int gif_path2_ready(void) { return 1; }
void gif_path2_write(const uint64_t *qw, int n) {
    static int once;
    (void)qw; (void)n;
    if (!once) { once = 1; LOG("gif: PATH2 is not implemented"); }
}
