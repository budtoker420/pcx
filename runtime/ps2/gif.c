/* GIF: the three data paths (PATH1 from VU1 XGKICK, PATH2 from VIF1 DIRECT,
 * PATH3 from DMA channel 2 and the GIF FIFO), GIFtag parsing and the PACKED /
 * REGLIST / IMAGE formats, the GIF registers at 0x10003000-0x100037FF. The
 * decoded register writes go to the GS drawing side (gs_put, gs_queue.h;
 * gs_write_reg for SIGNAL, FINISH and LABEL).
 *
 * Source: ps2tek "GIF" (psi-rockin.github.io/ps2tek, public) for the register
 * map, GIFtag, the PACKED layouts and the path priorities; ps2sdk's
 * gif_registers.h / gs_gp.h (AFL 2.0) for the register numbers. See
 * docs/SOURCES.md.
 *
 * Modelled: every path has a queue (PATH3: the 16-quadword FIFO plus whatever
 * the DMAC has delivered); the decoder serves one path per GIF packet. At a
 * packet boundary it takes PATH1 first, then PATH2, then PATH3 (lowest
 * priority); a path keeps the GIF until its packet's EOP. PATH3 is only taken
 * when it is not masked (GIF_MODE.M3R or VIF1's MSKPATH3); a mask only takes
 * effect between packets, except that intermittent mode (IMT) lets a PATH3
 * IMAGE transfer pause at a quadword boundary: it pauses for the mask, and
 * for PATH1/PATH2 data, which run in between and then hand the GIF back. The
 * queues are drained unless GIF_CTRL has stopped the GIF or the GS is stalled
 * by a second SIGNAL. PATH1 is copied from VU1 memory when XGKICK runs (the
 * real transfer is gradual); the VIF stalls PATH2 when its queue is full. */
#include <stdlib.h>
#include <string.h>
#include "ps2_hw.h"
#include "gs_priv.h"
#include "gs_queue.h"
#include "ps2_state.h"

enum { FLG_PACKED = 0, FLG_REGLIST = 1, FLG_IMAGE = 2 };

typedef struct Q { uint64_t *d; size_t head, n, cap; } Q;   /* quadwords, 2 x u64 each; head and n in quadwords, cap in u64 */
static Q g_qs[3];               /* PATH1, PATH2, PATH3 */
static int g_cur;               /* the path (1-3) whose packet is being decoded, 0 = none yet */
static uint32_t g_mode;         /* GIF_MODE: bit 0 M3R, bit 2 IMT */
static int g_vif_mask;          /* VIF1 MSKPATH3 */
static int g_tstop;             /* GIF_CTRL.PSE */
static int g_busdir;            /* transfer direction (BUSDIR) */

/* the packet being decoded */
typedef struct Pk {
    int act;                    /* inside a tag's data */
    int at_eop;                 /* the last tag ended its packet (or none yet) */
    int flg, nreg, eop;
    uint64_t tag_hi;            /* register descriptors */
    uint32_t loops;             /* PACKED/IMAGE: loops (quadwords for IMAGE) left */
    uint32_t dwleft;            /* REGLIST: doublewords left */
    int idx;                    /* register descriptor in progress */
    int have_hi; uint64_t hi;   /* REGLIST: the second half of a quadword, held back by a stall */
} Pk;
static Pk P = { .at_eop = 1 };
static Pk g_p3save;             /* the PATH3 IMAGE packet paused for PATH1/PATH2 (IMT) */
static int g_p3saved;
static uint32_t g_tag_w[4];     /* GIF_TAG0-3 */
static uint32_t g_q_bits = 0x3F800000u;   /* the GS Q register: the Q of the last PACKED ST (1.0f after a tag), for the next RGBA */
static uint64_t g_rgbaq;        /* the last RGBAQ value sent to the GS */
static int g_in_proc;

static void packet_reset(void) {
    for (int i = 0; i < 3; i++) g_qs[i].head = g_qs[i].n = 0;
    memset(&P, 0, sizeof P); P.at_eop = 1;
    g_cur = 0; g_p3saved = 0;
    g_q_bits = 0x3F800000u;
    memset(g_tag_w, 0, sizeof g_tag_w);
}

void gif_reset(void) {
    for (int i = 0; i < 3; i++) { free(g_qs[i].d); memset(&g_qs[i], 0, sizeof g_qs[i]); }
    g_mode = 0; g_vif_mask = 0; g_tstop = 0; g_busdir = 0;
    g_rgbaq = 0; g_in_proc = 0;
    packet_reset();
}

static int path3_masked(void) { return (g_mode & 1) || g_vif_mask; }
static int blocked(void) { return g_tstop || gs_priv_stalled(); }

/* one doubleword to a general register */
static __forceinline void reg_write(int reg, uint64_t v) {
    if (reg == 1) g_rgbaq = v;
    if ((unsigned)(reg - 0x60) < 3u) gs_write_reg(reg, v);   /* SIGNAL, FINISH, LABEL: handled at once */
    else gs_put(reg, v);
}

/* PACKED: one quadword for register descriptor d */
static __forceinline void packed_qw(int d, uint64_t lo, uint64_t hi) {
    switch (d) {
    case 0x0: reg_write(0x00, lo & 0x7FF); break;                                          /* PRIM */
    case 0x1:                                                                              /* RGBAQ, Q from the last ST */
        reg_write(0x01, (lo & 0xFF) | ((lo >> 32 & 0xFF) << 8) | ((hi & 0xFF) << 16) | ((hi >> 32 & 0xFF) << 24) | ((uint64_t)g_q_bits << 32));
        break;
    case 0x2:                                                                              /* ST + Q */
        /* The Q goes to the GS Q register (ps2tek: set to 1.0f when a GIFtag is read) and reaches RGBAQ with the
         * next PACKED RGBA write, not at once: a vertex kicked between the ST and that write keeps the Q RGBAQ
         * already holds. Assumed from the test disc's shadow, which sends RGBA, ST, XYZF2, ST, XYZF2, ST, XYZF2
         * with Q bits 0x0000000E (a GIF tag word its micro program left in the register) in the first ST; taken at
         * once, that Q of about 0 throws the first vertex's texture coordinates out (docs/ps2-hardware.md, GIF) */
        g_q_bits = (uint32_t)hi;
        reg_write(0x02, lo);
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
static __forceinline void reglist_dw(uint64_t v) {
    int d = (int)(P.tag_hi >> (4 * P.idx) & 0xF);
    if (d != 0xE && d != 0xF && d != 0xB) reg_write(d, v);
    if (++P.idx >= P.nreg) P.idx = 0;
    if (--P.dwleft == 0) { P.act = 0; P.at_eop = P.eop; }
}

static void start_tag(uint64_t lo, uint64_t hi) {
    uint32_t nloop = (uint32_t)(lo & 0x7FFF);
    P.eop = (int)(lo >> 15 & 1);
    P.flg = (int)(lo >> 58 & 3);
    if (P.flg == 3) P.flg = FLG_IMAGE;
    P.nreg = (int)(lo >> 60 & 0xF); if (!P.nreg) P.nreg = 16;
    P.tag_hi = hi;
    g_tag_w[0] = (uint32_t)lo; g_tag_w[1] = (uint32_t)(lo >> 32); g_tag_w[2] = (uint32_t)hi; g_tag_w[3] = (uint32_t)(hi >> 32);
    g_q_bits = 0x3F800000u;                                   /* Q is 1.0 after a tag is read */
    P.idx = 0;
    if (!nloop) { P.at_eop = P.eop; return; }                 /* only EOP means anything */
    if ((lo >> 46 & 1) && P.flg == FLG_PACKED) reg_write(0x00, lo >> 47 & 0x7FF);   /* PRE: PRIM */
    P.loops = nloop; P.dwleft = nloop * (uint32_t)P.nreg;
    P.act = 1;
}

/* the path to serve at a packet boundary: PATH1, PATH2, then PATH3 (a paused image, or a new packet when not masked); 0 = none */
static int pick(void) {
    if (g_qs[0].n) return 1;
    if (g_qs[1].n) return 2;
    if (g_p3saved) return 3;
    if (g_qs[2].n && !path3_masked()) return 3;
    return 0;
}

/* The tag's data in queue q, as far as it goes, with the tag's state in locals: one call for a run of quadwords
 * instead of a pass of process()'s loop each. Same writes in the same order: between two quadwords of a tag's data,
 * process() only looks at what these writes cannot change (the masks, the other queues, GIF_CTRL), except blocked(),
 * which only a write to SIGNAL (A+D to 0x60, see gs_priv_event) can turn on. PACKED therefore hands back after an A+D
 * write to 0x60-0x6F and process() looks again; IMAGE (HWREG) and REGLIST (registers 0x00-0x0F) never write there. */
static void packed_run(Q *q) {
    const uint64_t *qw = q->d + q->head * 2;
    uint64_t th = P.tag_hi;
    uint32_t nreg = (uint32_t)P.nreg, idx = (uint32_t)P.idx, loops = P.loops;
    size_t left = (size_t)(loops - 1) * nreg + (nreg - idx), n = q->n < left ? q->n : left, i = 0;
    while (i < n) {
        uint64_t lo = qw[0], hi = qw[1];
        int d = (int)(th >> (4 * idx) & 0xF);
        qw += 2; i++;
        if (++idx >= nreg) { idx = 0; loops--; }
        packed_qw(d, lo, hi);
        if (d == 0xE && (hi & 0xF0) == 0x60) break;            /* SIGNAL may have stalled the GS */
    }
    q->head += i; q->n -= i;
    P.idx = (int)idx; P.loops = loops;
    if (!loops) { P.act = 0; P.at_eop = P.eop; }
}

static void image_run(Q *q) {
    const uint64_t *qw = q->d + q->head * 2;
    size_t n = q->n < P.loops ? q->n : P.loops;
    for (size_t i = 0; i < n; i++, qw += 2) { gs_put(0x54, qw[0]); gs_put(0x54, qw[1]); }   /* HWREG (gs_write_hwreg) */
    q->head += n; q->n -= n;
    if ((P.loops -= (uint32_t)n) == 0) { P.act = 0; P.at_eop = P.eop; }
}

static void reglist_run(Q *q) {
    while (q->n && P.act) {
        const uint64_t *qw = q->d + q->head * 2;
        q->head++; q->n--;
        reglist_dw(qw[0]);
        if (P.act) reglist_dw(qw[1]);                           /* else the odd doubleword out is dropped */
    }
}

static void process(void) {
    if (g_in_proc) return;
    g_in_proc = 1;
    for (;;) {
        if (blocked()) break;
        if (P.have_hi) { P.have_hi = 0; reglist_dw(P.hi); continue; }
        if (!P.act && P.at_eop) {                              /* between packets: choose the next path */
            int c = pick();
            if (!c) break;
            if (c == 3 && g_p3saved) { P = g_p3save; g_p3saved = 0; }
            g_cur = c;
        } else if (g_cur == 3 && P.act && P.flg == FLG_IMAGE && (g_mode & 4) && (g_qs[0].n || g_qs[1].n)) {
            g_p3save = P; g_p3saved = 1;                       /* IMT: PATH1/PATH2 go in between the quadwords of an image */
            P.act = 0; P.at_eop = 1;
            continue;
        }
        Q *q = &g_qs[g_cur - 1];
        if (!q->n) break;
        if (P.act && g_cur == 3 && P.flg == FLG_IMAGE && (g_mode & 4) && path3_masked()) break;
        if (!P.act) {
            const uint64_t *qw = q->d + q->head * 2;
            q->head++; q->n--;
            start_tag(qw[0], qw[1]);
            continue;
        }
        if (P.flg == FLG_PACKED) packed_run(q);
        else if (P.flg == FLG_IMAGE) image_run(q);
        else reglist_run(q);
    }
    for (int i = 0; i < 3; i++) if (!g_qs[i].n) g_qs[i].head = 0;
    g_in_proc = 0;
}

void gif_resume(void) { process(); }
void gif_set_vif_path3_mask(int masked) { g_vif_mask = masked != 0; if (!masked) process(); }

static void qpush(Q *q, const uint64_t *qw, int n) {
    if (n <= 0) return;
    if (q->head && q->head * 2 >= q->cap / 2) {                /* compact */
        memmove(q->d, q->d + q->head * 2, q->n * 16);
        q->head = 0;
    }
    size_t need = (q->head + q->n + (size_t)n) * 2;
    if (need > q->cap) {
        size_t cap = q->cap ? q->cap : 512;
        while (cap < need) cap *= 2;
        uint64_t *p = realloc(q->d, cap * sizeof *p);
        if (!p) return;
        q->d = p; q->cap = cap;
    }
    memcpy(q->d + (q->head + q->n) * 2, qw, (size_t)n * 16);
    q->n += (size_t)n;
}

int gif_path3_ready(void) {
    if (blocked()) return 0;
    if (!P.act && P.at_eop && path3_masked()) return 0;
    return g_qs[2].n < 4096;
}

/* n quadwords arrive for queue q, then the decoder runs. When nothing is queued there, they are decoded where they
 * are (only the GS writes happen meanwhile, which do not touch the source) and only what the decoder leaves is
 * copied in: the same queue contents and the same writes as copying them all in first. */
static void feed(Q *q, const uint64_t *qw, size_t n) {
    if (!n) return;
    if (q->n || g_in_proc) { qpush(q, qw, (int)n); process(); return; }
    Q keep = *q;
    q->d = (uint64_t *)qw; q->head = 0; q->n = n; q->cap = 0;
    process();
    size_t at = q->head, left = q->n;
    *q = keep; q->head = q->n = 0;
    qpush(q, qw + at * 2, (int)left);
}

void gif_path3_write(const uint64_t *qw, int n) {
    if (n <= 0) return;
    feed(&g_qs[2], qw, (size_t)n);
}

/* ---- PATH2 (VIF1 DIRECT/DIRECTHL): the VIF holds its data back while the queue is full */
int gif_path2_ready(void) { return g_qs[1].n < 64; }
void gif_path2_write(const uint64_t *qw, int n) {
    if (n <= 0) { process(); return; }
    feed(&g_qs[1], qw, (size_t)n);
}

/* ---- PATH1 (VU1 XGKICK): the packets from VU1 data memory at addr (wrapping at 16 KB), up to and including the one with EOP */
void gif_path1_kick(uint32_t addr) {
    const uint8_t *mem = vu_data_mem(1);
    uint32_t q0 = (addr >> 4) & 0x3FF, qi = q0, total = 0;
    int more = 1;
    while (more && total < 0x800) {                            /* a kick without an EOP is cut off after two memory sizes */
        uint64_t tag; memcpy(&tag, mem + qi * 16, 8);
        uint32_t nloop = (uint32_t)(tag & 0x7FFF), nreg = (uint32_t)(tag >> 60 & 0xF), flg = (uint32_t)(tag >> 58 & 3);
        if (!nreg) nreg = 16;
        uint32_t n = 1 + (flg == FLG_PACKED ? nloop * nreg : flg == FLG_REGLIST ? (nloop * nreg + 1) / 2 : nloop);
        if (tag >> 15 & 1) more = 0;
        total += n < 0x800 - total ? n : 0x800 - total;
        qi = (qi + n) & 0x3FF;
    }
    if (q0 + total <= 0x400) { feed(&g_qs[0], (const uint64_t *)(mem + q0 * 16), total); return; }
    for (uint32_t at = q0, left = total; left; ) {              /* the packets wrap round the end of the memory */
        uint32_t k = 0x400 - at < left ? 0x400 - at : left;
        qpush(&g_qs[0], (const uint64_t *)(mem + at * 16), (int)k);
        at = (at + k) & 0x3FF; left -= k;
    }
    process();
}

/* a path still has data in flight (mask bits: 1 PATH1, 2 PATH2, 4 PATH3); PATH3 data held back by a mask does not count */
int gif_paths_busy(int mask) {
    int owned = g_cur && (P.act || !P.at_eop);
    if ((mask & 1) && (g_qs[0].n || (owned && g_cur == 1))) return 1;
    if ((mask & 2) && (g_qs[1].n || (owned && g_cur == 2))) return 1;
    if ((mask & 4) && (g_p3saved || (owned && g_cur == 3))) return 1;
    return 0;
}

/* ---- registers */
static uint32_t stat(void) {
    uint32_t s = 0;
    int owned = P.act || !P.at_eop;
    if (g_mode & 1) s |= 1u << 0;
    if (g_vif_mask) s |= 1u << 1;
    if (g_mode & 4) s |= 1u << 2;
    if (g_tstop) s |= 1u << 3;
    if (g_qs[2].n && !(P.act && g_cur == 3) && ((!owned && path3_masked()) || (owned && g_cur != 3))) s |= 1u << 6;   /* P3Q: PATH3 queued behind the mask or another path */
    if (g_qs[1].n && !(P.act && g_cur == 2)) s |= 1u << 7;                /* P2Q */
    if (g_qs[0].n && !(P.act && g_cur == 1)) s |= 1u << 8;                /* P1Q */
    if (P.act) s |= (1u << 9) | ((uint32_t)g_cur << 10);                  /* output busy, the active path */
    if (g_busdir) s |= 1u << 12;
    s |= (uint32_t)(g_qs[2].n > 16 ? 16 : g_qs[2].n) << 24;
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
        uint32_t left = P.act ? (P.flg == FLG_REGLIST ? (P.nreg ? P.dwleft / (uint32_t)P.nreg : 0) : P.loops) : 0;
        return (left & 0x7FFF) | ((uint32_t)P.idx << 16);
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

/* save states: the three path queues (their quadwords, not the buffers), the packet being decoded, the paused
 * PATH3 image packet and the registers */
void gif_state(StIO *s) {
    for (int i = 0; i < 3; i++) {
        Q *q = &g_qs[i];
        uint32_t n = (uint32_t)q->n;
        ST(s, n);
        if (st_loading(s)) {
            if (s->err) return;
            q->head = q->n = 0;
            if ((size_t)n * 2 > q->cap) {
                uint64_t *p = realloc(q->d, (size_t)n * 16);
                if (!p) { st_fail(s, "out of memory"); return; }
                q->d = p; q->cap = (size_t)n * 2;
            }
            if (n) st_io(s, q->d, (size_t)n * 16);
            q->n = n;
        } else if (n) st_io(s, q->d + q->head * 2, (size_t)n * 16);
    }
    ST(s, g_cur); ST(s, g_mode); ST(s, g_vif_mask); ST(s, g_tstop); ST(s, g_busdir);
    ST(s, P); ST(s, g_p3save); ST(s, g_p3saved); ST(s, g_tag_w); ST(s, g_q_bits); ST(s, g_rgbaq); ST(s, g_in_proc);
}
