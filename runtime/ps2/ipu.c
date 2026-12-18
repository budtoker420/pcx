/* IPU: registers, the two 8-quadword FIFOs, the bit reader and the commands
 * (BCLR, IDEC, BDEC, VDEC, FDEC, SETIQ, SETVQ, CSC, PACK, SETTH).
 *
 * Source: ps2tek "IPU" (psi-rockin.github.io/ps2tek, public) for the
 * registers, the command codes and their option bits, the DMA channels and the
 * FIFO sizes; the MPEG-2 standard (ISO/IEC 13818-2) for everything the
 * commands decode. Output formats and timing that ps2tek does not give are
 * marked "approximate" in docs/ps2-hardware.md. No emulator code was used.
 *
 * Model: a command runs in units (one macroblock for IDEC/BDEC/CSC/PACK, the
 * whole command for the others). A unit that runs out of input is undone and
 * retried when the DMA or the CPU delivers more, so a macroblock may be
 * larger than the 8-quadword FIFO. Output goes into the pending-output buffer
 * and from there into the 8-quadword output FIFO as room appears; the command
 * ends (BUSY clears, INTC bit 8) when everything is in the FIFO. */
#include <stdlib.h>
#include <string.h>
#include "host.h"
#include "ipu.h"
#include "ipu_dec.h"
#include "ps2_state.h"

void ee_intc_raise(uint32_t bits);
void ee_kernel_intc_irq(int cause);

#define STAGE_QW 256
enum { OP_BCLR, OP_IDEC, OP_BDEC, OP_VDEC, OP_FDEC, OP_SETIQ, OP_SETVQ, OP_CSC, OP_PACK, OP_SETTH };

static struct {
    uint8_t in[8][16], out[8][16];
    int in_head, in_cnt, out_head, out_cnt;
    uint8_t ob[64 * 16];                       /* output not yet in the FIFO */
    int ob_pos, ob_len;                        /* quadwords */
    uint8_t st[STAGE_QW * 16 + 16];            /* the bitstream: quadwords taken from the input FIFO */
    int st_nq, bit;                            /* quadwords held, read position in bits */
    uint32_t cbp, ecd, scd, idp, as, ivf, qst, mp1, pct;   /* IPU_CTRL fields */
    int th0, th1;
    uint8_t vq[16][2];
    int dcpred[3], qsc;
    int busy, done, op, fb, first, count;
    uint32_t cmd, result;
    int result_valid;
    int wait, irq_pending;
    int64_t credit;
    uint64_t last;
    int warned;
} g;
int g_ipu_starved, g_ipu_err;

/* ---- input: the bit reader */
static int pull(void) {
    if (!g.in_cnt || g.st_nq >= STAGE_QW) return 0;
    memcpy(g.st + g.st_nq * 16, g.in[g.in_head], 16);
    g.in_head = (g.in_head + 1) & 7; g.in_cnt--; g.st_nq++;
    return 1;
}
static int need(int n) {
    while (g.bit + n > g.st_nq * 128) if (!pull()) { g_ipu_starved = 1; return 0; }
    return 1;
}
uint32_t ipu_peek(int n) {
    if (!need(n)) return 0;
    int b = g.bit >> 3, sh = g.bit & 7;
    uint64_t v = ((uint64_t)g.st[b] << 32) | ((uint64_t)g.st[b + 1] << 24) | ((uint64_t)g.st[b + 2] << 16) | ((uint64_t)g.st[b + 3] << 8) | g.st[b + 4];
    v >>= 40 - sh - n;
    return n == 32 ? (uint32_t)v : (uint32_t)(v & ((1u << n) - 1));
}
void ipu_skip(int n) { if (need(n)) g.bit += n; }
static void commit(void) {                     /* forget the quadwords already read */
    int k = g.bit >> 7;
    if (k > g.st_nq) k = g.st_nq;
    if (k) { memmove(g.st, g.st + k * 16, (size_t)(g.st_nq - k) * 16); g.st_nq -= k; g.bit -= k * 128; }
}
static void topup(void) { while (g.st_nq < 2 && pull()) {} }

/* the stream without taking anything from the FIFO (register reads): next 32 bits, 1 if all of them exist */
static int peek_ro(uint32_t *out) {
    uint64_t v = 0;
    int have = 1, nb = 5, b0 = g.bit >> 3;
    for (int i = 0; i < nb; i++) {
        int k = b0 + i, ok = 1;
        uint8_t byte = 0;
        if (k < g.st_nq * 16) byte = g.st[k];
        else { int q = (k >> 4) - g.st_nq; if (q < g.in_cnt) byte = g.in[(g.in_head + q) & 7][k & 15]; else ok = 0; }
        if (!ok && i < 4 + (g.bit & 7 ? 1 : 0)) have = 0;
        v = (v << 8) | byte;
    }
    *out = (uint32_t)(v >> (8 - (g.bit & 7)));
    return have;
}

static int get_byte(void) { int v = (int)ipu_peek(8); ipu_skip(8); return v; }

/* ---- output */
static void drain_ob(void) {
    while (g.ob_pos < g.ob_len && g.out_cnt < 8) {
        memcpy(g.out[(g.out_head + g.out_cnt) & 7], g.ob + g.ob_pos * 16, 16);
        g.out_cnt++; g.ob_pos++;
    }
    if (g.ob_pos >= g.ob_len) g.ob_pos = g.ob_len = 0;
}
static void emit(const void *data, int qw) { memcpy(g.ob, data, (size_t)qw * 16); g.ob_pos = 0; g.ob_len = qw; drain_ob(); }

/* ---- commands */
static const uint8_t k_nonlinear[32] = { 0,1,2,3,4,5,6,7,8,10,12,14,16,18,20,22,24,28,32,36,40,44,48,52,56,64,72,80,88,96,104,112 };
static int qscale_of(int qsc) { return g.mp1 ? qsc : g.qst ? k_nonlinear[qsc & 31] : qsc * 2; }
static int clip255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* the four 8x8 luma blocks of a macroblock into a 16x16 raster; field DCT blocks hold alternate lines */
static void place_y(int16_t blk[4][64], int dt, int16_t *y) {
    for (int b = 0; b < 4; b++) for (int r = 0; r < 8; r++) for (int c = 0; c < 8; c++) {
        int row = dt ? 2 * r + (b >> 1) : (b >> 1) * 8 + r;
        y[row * 16 + (b & 1) * 8 + c] = blk[b][r * 8 + c];
    }
}

static void start_dc(void) { g.dcpred[0] = g.dcpred[1] = g.dcpred[2] = 1 << (7 + g.idp); }

/* one IDEC macroblock: 1 = a unit ran (g.done set at the end of the slice) */
static int idec_unit(int *cost) {
    if (g.first) { ipu_skip(g.fb); }
    else {
        uint32_t v = ipu_peek(23);
        if (g_ipu_starved) return 0;
        if (!v) { g.scd = 1; g.done = 1; return 1; }       /* a start code follows: the slice is over */
        /* Assumed from the PAL fighting game's intra movies: each picture ends in one more address increment ("1") and zeros
         * up to a byte-aligned start code, not in zero stuffing alone. The game's IPU interrupt handler then sends FDEC with a
         * 32-bit skip to step over that start code, so the slice must end with the bit pointer on it. A start code cannot appear
         * inside macroblock data, so this only ever ends a slice that would otherwise have ended in an error. */
        int k = (8 - (g.bit & 7)) & 7;
        if (k && (ipu_peek(k + 24) & 0xFFFFFF) == 1) { ipu_skip(k); g.scd = 1; g.done = 1; return 1; }
        if (g_ipu_starved) return 0;
    }
    int inc, t;
    /* The first macroblock has no address increment: the stream starts at its macroblock type, the later ones at their
     * increment (the PAL fighting game's intra movies; read with an increment first, their pictures misparse in the first
     * macroblock, which only sometimes falls back into step) */
    if (!g.first) {
        while ((inc = ipu_vlc_mbai()) >= 34) {}
        if (g_ipu_starved) return 0;
        if (!inc) { g_ipu_err = 1; return 1; }
    }
    t = ipu_vlc_mbtype(1);
    if (g_ipu_starved) return 0;
    if (t < 0 || !(t & MBT_INTRA)) { g_ipu_err = 1; return 1; }
    int dt = 0;
    if (g.cmd >> 24 & 1) { dt = (int)ipu_peek(1); ipu_skip(1); }
    if (t & MBT_QUANT) { g.qsc = (int)ipu_peek(5); ipu_skip(5); }
    int16_t blk[6][64], y16[256];
    int qs = qscale_of(g.qsc);
    for (int i = 0; i < 6; i++) {
        if (!ipu_block(blk[i], i, 1, g.dcpred, (int)g.idp, (int)g.ivf, (int)g.as, (int)g.mp1, qs, 1)) return g_ipu_starved ? 0 : 1;
    }
    if (g_ipu_starved) return 0;
    place_y(blk, dt, y16);
    uint8_t y[256], cb[64], cr[64], o[1024];
    for (int i = 0; i < 256; i++) y[i] = (uint8_t)clip255(y16[i]);
    for (int i = 0; i < 64; i++) { cb[i] = (uint8_t)clip255(blk[4][i]); cr[i] = (uint8_t)clip255(blk[5][i]); }
    int rgb16 = g.cmd >> 27 & 1;
    ipu_csc(y, cb, cr, o, rgb16, g.cmd >> 26 & 1, g.cmd >> 25 & 1, g.th0, g.th1);
    emit(o, rgb16 ? 32 : 64);
    g.cbp = 0x3F; g.first = 0; *cost = 900;
    return 1;
}

static int bdec_unit(int *cost) {
    ipu_skip(g.fb);
    int mbi = g.cmd >> 27 & 1, cbp = 63;
    if (g.cmd >> 26 & 1) start_dc();
    if (!mbi) { cbp = ipu_vlc_cbp(); if (cbp < 0) return g_ipu_starved ? 0 : 1; }
    int16_t blk[6][64], y16[256];
    int qs = qscale_of(g.cmd >> 16 & 31);
    for (int i = 0; i < 6; i++)
        if (!ipu_block(blk[i], i, mbi, g.dcpred, (int)g.idp, (int)g.ivf, (int)g.as, (int)g.mp1, qs, mbi || (cbp >> (5 - i) & 1))) return g_ipu_starved ? 0 : 1;
    if (g_ipu_starved) return 0;
    /* RAW16 out: luma as a 16x16 raster (256 samples, field DCT lines back in frame order), then Cb and Cr 8x8. Assumed
     * (ps2tek gives no layout) from the PAL fighting game's ending movie: its MPEG library adds its motion-compensated
     * prediction to this output and sends the sum to CSC. With the luma raster every P and B picture matches an
     * independent MPEG-2 decoder within IDCT rounding; with the luma as four 8x8 blocks they drifted in every moving
     * macroblock and the CSC input was scrambled */
    place_y(blk, g.cmd >> 25 & 1, y16);
    int16_t o[384];
    memcpy(o, y16, 512);
    memcpy(o + 256, blk[4], 128); memcpy(o + 320, blk[5], 128);
    if (mbi) for (int i = 0; i < 384; i++) o[i] = (int16_t)clip255(o[i]);
    emit(o, 48);
    g.cbp = (uint32_t)cbp; *cost = 600; g.done = 1;
    return 1;
}

static int read_bytes(uint8_t *d, int n) {      /* n bytes of the stream (CSC, PACK, SETIQ) */
    if (!need(n * 8)) return 0;
    if (!(g.bit & 7)) { memcpy(d, g.st + (g.bit >> 3), (size_t)n); g.bit += n * 8; }
    else for (int i = 0; i < n; i++) d[i] = (uint8_t)get_byte();
    return 1;
}

static int pack_nearest(int r, int gg, int b) {  /* the VQ colour nearest to this RGB (squared distance on 8-bit channels) */
    int best = 0, bd = 1 << 30;
    for (int i = 0; i < 16; i++) {
        int p = g.vq[i][0] | g.vq[i][1] << 8;
        int dr = ((p & 31) << 3) - r, dg = ((p >> 5 & 31) << 3) - gg, db = ((p >> 10 & 31) << 3) - b, d = dr * dr + dg * dg + db * db;
        if (d < bd) { bd = d; best = i; }
    }
    return best;
}

static int do_unit(int *cost) {
    switch (g.op) {
    case OP_BCLR: g.in_cnt = 0; g.st_nq = 0; g.bit = (int)(g.cmd & 0x7F); g.done = 1; return 1;
    case OP_IDEC: return idec_unit(cost);
    case OP_BDEC: return bdec_unit(cost);
    case OP_VDEC: {
        ipu_skip(g.fb);
        int tbl = g.cmd >> 26 & 3, v = 0, b0 = g.bit;
        if (tbl == 0) v = ipu_vlc_mbai();
        else if (tbl == 1) v = ipu_vlc_mbtype((int)g.pct);
        else if (tbl == 2) { v = ipu_vlc_motion(); if (v == 99) { g_ipu_err = 1; v = 0; } }
        else v = ipu_vlc_dmv();
        if (g_ipu_starved) return 0;
        /* the decoded value in bits 0-15 (signed), the code length in bits 16-31; an invalid code reads no bits and
         * gives 0. Assumed: ps2tek gives only "bits 0-31: result". The PAL fighting game's MPEG library takes the
         * value from bits 0-15 and treats a result of 0 as a decode error, so a valid code (motion code 0 included)
         * must leave bits 16-31 non-zero; with this its P and B pictures match an independent decoder */
        { int len = g.bit - b0; g.result = len > 0 ? ((uint32_t)v & 0xFFFFu) | (uint32_t)len << 16 : 0; }
        g.result_valid = 1; g.done = 1;
        return 1;
    }
    case OP_FDEC:
        ipu_skip(g.fb);
        g.result = ipu_peek(32);
        if (g_ipu_starved) return 0;
        g.result_valid = 1; g.done = 1;
        return 1;
    case OP_SETIQ: {
        uint8_t m[64];
        ipu_skip(g.fb);
        if (!read_bytes(m, 64)) return 0;
        for (int i = 0; i < 64; i++) g_ipu_iq[g.cmd >> 27 & 1][ipu_zigzag[i]] = m[i];   /* the matrices are sent in zigzag order */
        g.done = 1; *cost = 100;
        return 1;
    }
    case OP_SETVQ: {
        uint8_t m[32];
        if (!read_bytes(m, 32)) return 0;
        memcpy(g.vq, m, 32);
        g.done = 1; *cost = 50;
        return 1;
    }
    case OP_SETTH: g.th0 = (int)(g.cmd & 0x1FF); g.th1 = (int)(g.cmd >> 16 & 0x1FF); g.done = 1; return 1;
    case OP_CSC: {
        if (g.count <= 0) { g.done = 1; return 1; }
        uint8_t in[384], o[1024];
        if (!read_bytes(in, 384)) return 0;
        int rgb16 = g.cmd >> 27 & 1;
        ipu_csc(in, in + 256, in + 320, o, rgb16, g.cmd >> 26 & 1, 0, g.th0, g.th1);
        emit(o, rgb16 ? 32 : 64);
        if (--g.count <= 0) g.done = 1;
        *cost = 350;
        return 1;
    }
    case OP_PACK: {
        if (g.count <= 0) { g.done = 1; return 1; }
        uint8_t in[1024], o[512];
        if (!read_bytes(in, 1024)) return 0;
        int rgb16 = g.cmd >> 27 & 1, dither = g.cmd >> 26 & 1, n = 0;
        static const int8_t dm[4][4] = { {-4, 0,-3, 1}, { 2,-2, 3,-1}, {-3, 1,-4, 0}, { 3,-1, 2,-2} };
        for (int i = 0; i < 256; i++) {
            int r = in[i * 4], gg = in[i * 4 + 1], b = in[i * 4 + 2], a = in[i * 4 + 3];
            if (rgb16) {
                if (dither) { int d = dm[(i >> 4) & 3][i & 3]; r = clip255(r + d); gg = clip255(gg + d); b = clip255(b + d); }
                uint16_t p = (uint16_t)((r >> 3) | (gg >> 3) << 5 | (b >> 3) << 10 | ((a >> 6) & 1) << 15);
                memcpy(o + i * 2, &p, 2);
            } else {
                int k = pack_nearest(r, gg, b);
                if (i & 1) o[n++] |= (uint8_t)(k << 4); else o[n] = (uint8_t)k;   /* low nibble first */
            }
        }
        emit(o, rgb16 ? 32 : 8);
        if (--g.count <= 0) g.done = 1;
        *cost = 350;
        return 1;
    }
    }
    g.done = 1;
    return 1;
}

static void complete(void) {
    g.busy = g.done = 0;
    topup();
    ee_intc_raise(1u << 8);
    g.irq_pending = 1;
}

/* try the next unit: 1 = progress, 0 = waiting for input or output room */
static int step(void) {
    if (!g.busy) return 0;
    drain_ob();
    if (g.ob_pos < g.ob_len) return 0;
    if (g.done) { complete(); return 1; }
    int sbit = g.bit, sdc[3] = { g.dcpred[0], g.dcpred[1], g.dcpred[2] }, sq = g.qsc, cost = 0;
    g_ipu_starved = g_ipu_err = 0;
    int r = do_unit(&cost);
    if (g_ipu_starved) { g.bit = sbit; memcpy(g.dcpred, sdc, sizeof sdc); g.qsc = sq; return 0; }
    if (g_ipu_err) { g.ecd = 1; g.done = 1; r = 1; }
    if (!r) return 0;
    commit();
    g.wait += cost;
    if (g.op == OP_IDEC) g.first = 0;
    return 1;
}

/* run the IPU for the EE time that has passed (and the DMA that feeds it) */
static void advance(uint64_t add) {
    if (!g.busy) { g.credit = 0; return; }
    g.credit += (int64_t)add;
    if (g.credit > 400000) g.credit = 400000;
    for (;;) {
        if (g.wait) { int64_t t = g.wait < g.credit ? g.wait : g.credit; g.wait -= (int)t; g.credit -= t; if (g.wait) break; }
        int r = step();
        int n = dmac_ipu_pump();
        g.credit -= 2 * n;
        if (!r && !n) break;
        if (!g.busy) break;
    }
    if (!g.busy) g.credit = 0;
}
static void sync_clock(void) {
    uint64_t now = ipu_ee_clock();
    uint64_t d = now - g.last;
    g.last = now;
    advance(d);
}

void ipu_run(int ee_cycles) {
    uint64_t now = ipu_ee_clock(), d = now - g.last;
    g.last = now;
    advance(d ? d : (uint64_t)ee_cycles);
    if (g.irq_pending) { g.irq_pending = 0; ee_kernel_intc_irq(8); }
}

/* ---- FIFOs */
int ipu_fifo_write(const uint8_t *qw) {
    if (g.in_cnt >= 8) return 0;
    memcpy(g.in[(g.in_head + g.in_cnt) & 7], qw, 16);
    g.in_cnt++;
    if (!g.busy) topup();
    return 1;
}
int ipu_fifo_read(uint8_t *qw) {
    drain_ob();
    if (!g.out_cnt) return 0;
    memcpy(qw, g.out[g.out_head], 16);
    g.out_head = (g.out_head + 1) & 7; g.out_cnt--;
    drain_ob();
    return 1;
}
static int step_now(void) { g.wait = 0; return step() || dmac_ipu_pump() > 0; }
void ipu_cpu_write(const uint8_t *qw) {
    while (g.in_cnt >= 8 && step_now()) {}
    if (!ipu_fifo_write(qw) && !g.warned) { g.warned = 1; LOG("ipu: input FIFO overflow (write while full)"); }
}
void ipu_cpu_read(uint8_t *qw) {
    while (!g.out_cnt && !(g.ob_pos < g.ob_len) && g.busy && step_now()) {}
    if (!ipu_fifo_read(qw)) memset(qw, 0, 16);
}

/* ---- registers */
void ipu_reset(void) {
    ipu_vlc_init();
    ipu_dct_init();
    memset(&g, 0, sizeof g);
    g.last = ipu_ee_clock();
}

static void soft_reset(void) {
    int was = g.busy;
    g.in_cnt = g.out_cnt = g.in_head = g.out_head = g.ob_pos = g.ob_len = g.st_nq = g.bit = 0;
    g.busy = g.done = g.wait = 0;
    g.result_valid = 0;
    g.cbp = g.ecd = g.scd = 0;
    if (was) { ee_intc_raise(1u << 8); g.irq_pending = 1; }
}

static int ifc(void) { int fp = g.st_nq < 2 ? g.st_nq : 2; int v = g.in_cnt + g.st_nq - fp; return v > 15 ? 15 : v; }

uint32_t ipu_io_rd(uint32_t a) {
    if (g.busy) sync_clock();
    switch (a & 0xFFFF) {
    case 0x2000: {
        uint32_t v;
        if (!g.result_valid && !g.busy) { peek_ro(&v); return v; }   /* data in the FIFO and no command sent yet: the first 32 bits */
        return g.result;
    }
    case 0x2004: return (uint32_t)g.busy << 31;
    case 0x2010:
        return (uint32_t)ifc() | (uint32_t)(g.out_cnt > 8 ? 8 : g.out_cnt) << 4 | g.cbp << 8 | g.ecd << 14 | g.scd << 15 | g.idp << 16 |
               g.as << 20 | g.ivf << 21 | g.qst << 22 | g.mp1 << 23 | g.pct << 24 | (uint32_t)g.busy << 31;
    case 0x2020: { int fp = g.st_nq < 2 ? g.st_nq : 2; return (uint32_t)(g.bit & 127) | (uint32_t)ifc() << 8 | (uint32_t)fp << 16; }
    case 0x2030: { uint32_t v; peek_ro(&v); return v; }
    case 0x2034: { uint32_t v; return (uint32_t)(g.busy || !peek_ro(&v)) << 31; }   /* busy, or fewer than 32 bits available */
    }
    return 0;
}

void ipu_io_wr(uint32_t a, uint32_t v) {
    switch (a & 0xFFFF) {
    case 0x2000: {
        if (g.busy) { sync_clock(); if (g.busy) { if (!g.warned) { g.warned = 1; LOG("ipu: command %08X sent while busy: ignored", v); } return; } }
        int op = (int)(v >> 28);
        if (op > OP_SETTH) { LOG("ipu: unknown command %08X", v); return; }
        g.cmd = v; g.op = op; g.fb = (int)(v & 0x3F); g.busy = 1; g.done = 0; g.ecd = g.scd = 0;
        g.first = 1; g.qsc = (int)(v >> 16 & 31); g.count = (int)(v & 0x7FF);
        if (op == OP_IDEC) start_dc();
        if (op == OP_VDEC || op == OP_FDEC) g.result_valid = 0;
        g.last = ipu_ee_clock();
        advance(0);                                 /* short commands finish at once when their data is there (the interrupt goes out in ipu_run) */
        break;
    }
    case 0x2010:
        if (v & (1u << 30)) { soft_reset(); break; }
        g.idp = v >> 16 & 3; g.as = v >> 20 & 1; g.ivf = v >> 21 & 1; g.qst = v >> 22 & 1; g.mp1 = v >> 23 & 1; g.pct = v >> 24 & 7;
        break;
    }
}

/* save states: registers, FIFOs, the bitstream held, the command in progress, the quantiser matrices (the VLC
 * and IDCT tables are built from constants and not stored) */
void ipu_state(StIO *s) {
    ST(s, g); ST(s, g_ipu_iq); ST(s, g_ipu_starved); ST(s, g_ipu_err);
}
