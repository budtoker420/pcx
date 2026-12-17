/* VIF0 and VIF1: the vector interface units in front of VU0 and VU1.
 *
 * Source: ps2tek "VIF" (psi-rockin.github.io/ps2tek, public) for the
 * registers, the VIFcode list, UNPACK formats, write cycles, masks, modes and
 * double buffering; ps2sdk's vif_registers.h (AFL 2.0) for the register
 * numbers; the ps2autotests dma/vif programs run on a real console for what
 * the units do in the corner cases (see docs/ps2-hardware.md). No emulator
 * code was used. See docs/SOURCES.md.
 *
 * The VIF reads a stream of 32-bit words: DMA, the FIFO and DMAtag VIFcodes
 * (TTE) all feed one word queue per unit, so a VIFcode or its data may sit
 * anywhere in a quadword and carries on across quadwords and DMA packets.
 * The queue holds 4 (VIF0) or 8 (VIF1) quadwords for the DMA; when it is full
 * the DMA waits (vif_dma_write returns 0). A command that cannot go on (a VU
 * still running, the GIF busy, an i-bit stall) leaves the unit in a state the
 * next vif_run call continues. */
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"
#include "gs_priv.h"
#include "ps2_state.h"

enum { ST_CODE, ST_REGS, ST_WAIT, ST_MPG, ST_UNPACK, ST_DIRECT };      /* what the unit does with the next word */
enum { W_VU = 1, W_GIF12 = 2, W_GIFALL = 4 };                          /* ST_WAIT conditions */
enum { A_NONE, A_START, A_CONT };                                      /* what ST_WAIT does when it ends */
enum {
    S_MRK = 1 << 6, S_DBF = 1 << 7, S_VSS = 1 << 8, S_VFS = 1 << 9, S_VIS = 1 << 10, S_INT = 1 << 11,
    S_ER0 = 1 << 12, S_ER1 = 1 << 13, S_FDR = 1 << 23,
    S_STALL = S_VSS | S_VFS | S_VIS, S_CLEAR = S_STALL | S_INT | S_ER0 | S_ER1,
};
#define WORDS 4096u                  /* word queue (power of 2); the DMA only fills 16 or 32 words of it */

typedef struct Vif {
    uint32_t w[WORDS], head, n;      /* the word queue */
    uint32_t cycle, mode, num, mask, code, itops, base, ofst, tops, itop, top, mark, err, sflags;
    uint32_t r[4], c[4];
    int st, ibit, irq, dropped;
    uint32_t *dst; int left;         /* ST_REGS: where the next words go */
    int wk, act, addr;               /* ST_WAIT: conditions, what to do after, micro address */
    uint32_t cnt, pos; int hl;       /* ST_MPG (words left, byte address), ST_DIRECT (quadwords left, DIRECTHL waits for PATH3) */
    int ucmd, usn, uflg, umask; uint32_t ubase, widx, cpos;   /* ST_UNPACK */
    uint64_t acc; int accbits;       /* data bits read from the queue but not used yet */
} Vif;

static Vif g[2];
static int g_busy;                   /* run() is executing */

void vif_reset(void) { memset(g, 0, sizeof g); }

/* ---- word queue */
static __forceinline int popw(Vif *v, uint32_t *w) {
    if (!v->n) return 0;
    *w = v->w[v->head++ & (WORDS - 1)]; v->n--;
    return 1;
}
static void pushw(Vif *v, uint32_t w, int unit) {
    if (v->n >= WORDS) { if (!v->dropped) { v->dropped = 1; LOG("vif: VIF%d queue overflow: data dropped", unit); } return; }
    v->w[(v->head + v->n++) & (WORDS - 1)] = w;
}
static uint32_t cap_words(int u) { return u ? 32 : 16; }

/* ---- command end, i bit, interrupts */
static void raise_irq(Vif *v, int u) { ee_intc_raise(1u << (4 + u)); v->irq = 1; }

static void cmd_done(Vif *v, int u, int is_mark) {
    v->st = ST_CODE;
    if (!v->ibit) return;
    v->ibit = 0;
    v->sflags |= S_INT;
    raise_irq(v, u);
    if (!is_mark) v->sflags |= S_VIS;           /* the recorded console does not stall after a MARK with the i bit */
}

static void bad_code(Vif *v, int u) {           /* an undefined VIFcode: ER1, and a stall unless ERR.ME1 masks it */
    v->sflags |= S_ER1; v->st = ST_CODE; v->ibit = 0;
    if (!(v->err & 4)) { v->sflags |= S_INT | S_VIS; raise_irq(v, u); }
}

/* ---- the micro program side */
static void start_vu(Vif *v, int u, int act, int addr) {
    v->itop = v->itops;
    if (u) {                                    /* double buffering: TOP takes the buffer UNPACK filled, then the buffers swap */
        v->top = v->tops;
        v->sflags ^= S_DBF;
        v->tops = (v->base + ((v->sflags & S_DBF) ? v->ofst : 0)) & 0x3FF;
    }
    vu_start(u, act == A_START ? addr : -1);
}

static int wait_ok(Vif *v, int u) {
    if ((v->wk & W_VU) && vu_running(u)) return 0;
    if (u && (v->wk & W_GIF12) && gif_paths_busy(3)) return 0;
    if (u && (v->wk & W_GIFALL) && gif_paths_busy(7)) return 0;
    return 1;
}

/* ---- UNPACK
 * The data words are read through a copy of the queue position and the bit accumulator in locals (Bits), written
 * back when unpack_run stops: kept in the Vif they were stored and reloaded for every component. */
typedef struct { const uint32_t *w; uint32_t head, n; uint64_t acc; int accbits; } Bits;
static __forceinline uint32_t get_bits(Bits *q, int nb) {     /* nb <= 32; the words are known to be in the queue */
    while (q->accbits < nb) { q->acc |= (uint64_t)q->w[q->head++ & (WORDS - 1)] << q->accbits; q->n--; q->accbits += 32; }
    uint32_t x = (uint32_t)(q->acc & (nb == 32 ? 0xFFFFFFFFu : (1u << nb) - 1));
    q->acc >>= nb; q->accbits -= nb;
    return x;
}

static int unpack_bits(int cmd) {               /* bits of data per vector */
    int vn = cmd >> 2 & 3, vl = cmd & 3;
    return vl == 3 ? 16 : (vn + 1) * (32 >> vl);        /* vl 3: 5-5-5-1 */
}

/* read one vector's data and spread it over four words */
static __forceinline void unpack_fetch(Bits *q, int ucmd, int usn, uint32_t d[4]) {
    int vn = ucmd >> 2 & 3, vl = ucmd & 3;
    if (vl == 3) {
        uint32_t x = get_bits(q, 16);
        d[0] = (x & 31) << 3; d[1] = (x >> 5 & 31) << 3; d[2] = (x >> 10 & 31) << 3; d[3] = (x >> 15 & 1) << 7;
        return;
    }
    int w = 32 >> vl, comps = vn + 1;
    d[0] = d[1] = d[2] = d[3] = 0;
    if (vl == 0 && !q->accbits) {   /* 32-bit components on a word boundary (the usual case): whole words, as get_bits gives them */
        for (int i = 0; i < comps; i++) { d[i] = q->w[q->head++ & (WORDS - 1)]; q->n--; }
    } else if (vl == 1 && !(comps & 1) && !q->accbits) {   /* V2-16, V4-16 on a word boundary: the halves of whole words, low first, as get_bits takes them */
        for (int i = 0; i < comps; i += 2) {
            uint32_t x = q->w[q->head++ & (WORDS - 1)];
            d[i] = usn ? x & 0xFFFF : (uint32_t)(int32_t)(int16_t)x;
            d[i + 1] = usn ? x >> 16 : (uint32_t)(int32_t)(int16_t)(x >> 16);
            q->n--;
        }
    } else if (vl == 2 && comps == 4 && !q->accbits) {      /* V4-8 on a word boundary: the four bytes of one word */
        uint32_t x = q->w[q->head++ & (WORDS - 1)];
        q->n--;
        for (int i = 0; i < 4; i++) d[i] = usn ? x >> (8 * i) & 0xFF : (uint32_t)(int32_t)(int8_t)(x >> (8 * i));
    } else
    for (int i = 0; i < comps; i++) {
        uint32_t x = get_bits(q, w);
        if (w < 32 && !usn && (x >> (w - 1) & 1)) x |= ~((1u << w) - 1);
        d[i] = x;
    }
    if (comps == 1) d[1] = d[2] = d[3] = d[0];                  /* S: x everywhere */
    else if (comps == 2) { d[2] = d[0]; d[3] = d[1]; }          /* V2: x y x y (recorded on the console) */
}

/* what the next vector does: 0 write data, 1 fill (a filling write: no data), 2 skip (skipping write); p = position in the write cycle */
static __forceinline int slot_kind(uint32_t cycle, int p) {
    int cl = cycle & 0xFF, wl = cycle >> 8 & 0xFF;
    if (!wl) return 0;                                          /* WL 0: never wraps, never skips */
    if (!cl || cl >= wl) return p >= wl ? 2 : 0;                /* CL 0 acts as CL = WL */
    return p >= cl ? 1 : 0;
}
static __forceinline uint32_t slot_next(uint32_t cycle, uint32_t p) {
    int cl = cycle & 0xFF, wl = cycle >> 8 & 0xFF;
    int lim = !wl ? 0 : (!cl || cl >= wl) ? (cl ? cl : wl) : wl;
    p++;
    if (lim && (int)p >= lim) p = 0;
    else if (!lim && p > 255) p = 255;
    return p;
}
static __forceinline int unpack_slot(const Vif *v, int *j) { *j = (int)v->cpos; return slot_kind(v->cycle, (int)v->cpos); }
static __forceinline void unpack_advance(Vif *v) { v->cpos = slot_next(v->cycle, v->cpos); }

/* the queue words the current UNPACK still reads (counted only as far as `enough`): its data vectors' bits, less those
 * already in the bit accumulator. A vector reads data when it is written (not a fill) and its mask row (with the mask
 * on) leaves at least one field to the data. */
static uint32_t unpack_words_left(const Vif *v, uint32_t enough) {
    uint32_t vbits = (uint32_t)unpack_bits(v->ucmd), cl = v->cycle & 0xFF, wl = v->cycle >> 8 & 0xFF, bits = 0;
    if (!v->umask && (!wl || !cl || cl >= wl)) bits = v->num * vbits;   /* no fills, no mask: every vector left reads data */
    else {
        uint32_t p = v->cpos, num = v->num, lim = enough * 32 + (uint32_t)v->accbits;
        while (num && bits < lim) {
            int kind = slot_kind(v->cycle, (int)p), jj = p > 3 ? 3 : (int)p;
            if (kind != 2) {
                uint32_t row = v->mask >> (8 * jj) & 0xFF;
                int need = kind == 0 && (!v->umask || (row & 3) == 0 || (row >> 2 & 3) == 0 || (row >> 4 & 3) == 0 || (row >> 6 & 3) == 0);
                if (need) bits += vbits;
                num--;
            }
            p = slot_next(v->cycle, p);
        }
    }
    return bits > (uint32_t)v->accbits ? (bits - (uint32_t)v->accbits + 31) / 32 : 0;
}

/* returns 1 when the command is complete, 0 when it waits for data */
static int unpack_run(Vif *v, int u) {
    uint8_t *mem = vu_data_mem(u);
    uint32_t qmask = u ? 0x3FF : 0xFF;
    int vbits = unpack_bits(v->ucmd), ucmd = v->ucmd, usn = v->usn, mode = (int)(v->mode & 3), done = 1;
    Bits q = { v->w, v->head, v->n, v->acc, v->accbits };
    /* per write-cycle row (j, capped at 3): 0 data, 1 row, 2 column, 3 write protect. Kept for the last MASK value seen, in
     * a static rather than in the unit: the Vif is stored whole in save states, and this is only a cache of v->mask. */
    static const uint8_t mt_none[4][4];
    static uint8_t mt_cache[4][4]; static uint32_t mt_mask; static int mt_ok;
    if (v->umask && (!mt_ok || mt_mask != v->mask)) {
        for (int r = 0; r < 4; r++)
            for (int f = 0; f < 4; f++) mt_cache[r][f] = (uint8_t)(v->mask >> (2 * (4 * r + f)) & 3);
        mt_mask = v->mask; mt_ok = 1;
    }
    const uint8_t (*mt)[4] = v->umask ? mt_cache : mt_none;
    while (v->num) {
        int j, kind = unpack_slot(v, &j), jj = j > 3 ? 3 : j;
        uint8_t *dest = mem + ((v->ubase + v->widx) & qmask) * 16;
        if (kind == 2) { v->widx++; unpack_advance(v); continue; }
        if (kind == 0 && !v->umask) {   /* no mask: every field from the data (the general path below gives the same) */
            uint32_t d[4];
            if (q.accbits + 32 * (int)q.n < vbits) { done = 0; break; }
            unpack_fetch(&q, ucmd, usn, d);
            switch (mode) {             /* normal, offset, difference; mode 3 (recorded): the data, and the row takes it */
            case 1: for (int f = 0; f < 4; f++) d[f] += v->r[f]; break;
            case 2: for (int f = 0; f < 4; f++) { v->r[f] += d[f]; d[f] = v->r[f]; } break;
            case 3: for (int f = 0; f < 4; f++) v->r[f] = d[f]; break;
            }
            for (int f = 0; f < 4; f++) memcpy(dest + f * 4, &d[f], 4);   /* word stores: one 16-byte load of d just after its word stores stalled on store forwarding */
            v->widx++; v->num--;
            unpack_advance(v);
            continue;
        }
        const uint8_t *m = mt[jj];
        int need = kind == 0 && (!m[0] || !m[1] || !m[2] || !m[3]);   /* a vector that is all masked reads no data */
        uint32_t d[4] = { 0, 0, 0, 0 };
        if (need) {
            if (q.accbits + 32 * (int)q.n < vbits) { done = 0; break; }
            unpack_fetch(&q, ucmd, usn, d);
        }
        for (int f = 0; f < 4; f++) {
            uint32_t out;
            switch (m[f]) {
            case 1: out = v->r[f]; break;
            case 2: out = v->c[jj]; break;
            case 3: continue;
            default:
                switch (mode) {                           /* normal, offset, difference; mode 3 (recorded): the data, and the row takes it */
                case 1: out = d[f] + v->r[f]; break;
                case 2: v->r[f] += d[f]; out = v->r[f]; break;
                case 3: v->r[f] = d[f]; out = d[f]; break;
                default: out = d[f]; break;
                }
            }
            memcpy(dest + f * 4, &out, 4);
        }
        v->widx++; v->num--;
        unpack_advance(v);
    }
    v->head = q.head; v->n = q.n;
    if (!done) { v->acc = q.acc; v->accbits = q.accbits; return 0; }
    v->acc = 0; v->accbits = 0;                 /* the rest of the last word is padding */
    return 1;
}

/* ---- decode one VIFcode */
static void decode(Vif *v, int u, uint32_t w) {
    uint32_t cmd = w >> 24 & 0x7F, imm = w & 0xFFFF, num = w >> 16 & 0xFF;
    v->code = w;
    v->ibit = (w >> 31) && !(v->err & 1);                       /* ERR.MII masks the i bit */
    if (cmd >= 0x60) {
        if ((cmd & 3) == 3 && (cmd >> 2 & 3) != 3) { bad_code(v, u); return; }
        v->ucmd = (int)(cmd & 15); v->umask = (int)(cmd >> 4 & 1);
        v->usn = (int)(imm >> 14 & 1); v->uflg = (int)(imm >> 15 & 1);
        v->ubase = ((imm & 0x3FF) + ((u && v->uflg) ? v->tops : 0)) & 0x3FF;
        v->widx = 0; v->cpos = 0; v->acc = 0; v->accbits = 0;
        v->num = num ? num : 256;
        v->st = ST_UNPACK;
        return;
    }
    switch (cmd) {
    case 0x00: cmd_done(v, u, 0); break;
    case 0x01: v->cycle = imm; cmd_done(v, u, 0); break;
    case 0x02: if (u) { v->ofst = imm & 0x3FF; v->sflags &= ~(uint32_t)S_DBF; v->tops = v->base; } cmd_done(v, u, 0); break;
    case 0x03: if (u) v->base = imm & 0x3FF; cmd_done(v, u, 0); break;
    case 0x04: v->itops = imm & 0x3FF; cmd_done(v, u, 0); break;
    case 0x05: v->mode = imm & 3; cmd_done(v, u, 0); break;
    case 0x06: if (u) gif_set_vif_path3_mask((int)(imm >> 15 & 1)); cmd_done(v, u, 0); break;
    case 0x07: v->mark = imm; v->sflags |= S_MRK; cmd_done(v, u, 1); break;
    case 0x10: v->wk = W_VU; v->act = A_NONE; v->st = ST_WAIT; break;                                           /* FLUSHE */
    case 0x11: v->wk = W_VU | W_GIF12; v->act = A_NONE; v->st = ST_WAIT; break;                                /* FLUSH */
    case 0x13: v->wk = W_VU | W_GIFALL; v->act = A_NONE; v->st = ST_WAIT; break;                               /* FLUSHA */
    case 0x14: v->wk = W_VU; v->act = A_START; v->addr = (int)(imm * 8); v->st = ST_WAIT; break;                /* MSCAL */
    case 0x15: v->wk = W_VU | W_GIF12; v->act = A_START; v->addr = (int)(imm * 8); v->st = ST_WAIT; break;     /* MSCALF */
    case 0x17: v->wk = W_VU; v->act = A_CONT; v->st = ST_WAIT; break;                                           /* MSCNT */
    case 0x20: v->dst = &v->mask; v->left = 1; v->st = ST_REGS; break;                                          /* STMASK */
    case 0x30: v->dst = v->r; v->left = 4; v->st = ST_REGS; break;                                              /* STROW */
    case 0x31: v->dst = v->c; v->left = 4; v->st = ST_REGS; break;                                              /* STCOL */
    case 0x4A:                                                                                                  /* MPG */
        v->num = num ? num : 256; v->cnt = v->num * 2;
        v->pos = (imm * 8) & (u ? VU1_MEM_SIZE - 1 : VU0_MEM_SIZE - 1);
        v->st = ST_MPG;
        break;
    case 0x50: case 0x51:                                                                                       /* DIRECT, DIRECTHL */
        if (!u) { bad_code(v, u); break; }
        v->cnt = imm ? imm : 65536; v->hl = cmd == 0x51; v->st = ST_DIRECT;
        break;
    default: bad_code(v, u); break;
    }
}

/* ---- run the unit as far as it goes */
static void run(int u) {
    Vif *v = &g[u];
    uint32_t w;
    if (g_busy) return;
    g_busy = 1;
    for (;;) {
        switch (v->st) {
        case ST_CODE:
            if (v->sflags & S_STALL) goto done;                                /* stalled: i bit, STOP, force break */
            if (!popw(v, &w)) goto done;
            decode(v, u, w);
            break;
        case ST_REGS:
            if (!popw(v, &w)) goto done;
            *v->dst++ = w;
            if (--v->left == 0) cmd_done(v, u, 0);
            break;
        case ST_WAIT:
            if (!wait_ok(v, u)) goto done;
            if (v->act != A_NONE) start_vu(v, u, v->act, v->addr);
            cmd_done(v, u, 0);
            break;
        case ST_MPG: {
            uint32_t size = u ? VU1_MEM_SIZE : VU0_MEM_SIZE;
            if (vu_running(u)) goto done;                                      /* the micro memory is busy while a program runs */
            if (!v->cnt || !v->n) { if (v->cnt) goto done; cmd_done(v, u, 0); break; }   /* nothing to write now */
            uint8_t *mem = vu_micro_mem(u);                                    /* (marks the recompiler's blocks for a recheck) */
            while (v->cnt && popw(v, &w)) {
                memcpy(mem + (v->pos & (size - 1)), &w, 4);
                v->pos += 4; v->cnt--;
                if (!(v->cnt & 1)) v->num--;
            }
            if (v->cnt) goto done;
            cmd_done(v, u, 0);
            break;
        }
        case ST_UNPACK:
            if (!unpack_run(v, u)) goto done;
            cmd_done(v, u, 0);
            break;
        case ST_DIRECT: {
            uint64_t q[2 * 16];
            if (v->hl) { if (gif_paths_busy(4)) goto done; v->hl = 0; }       /* DIRECTHL waits for PATH3 to be idle */
            while (v->cnt && v->n >= 4) {
                uint32_t k = 0, a, b, c, d;
                if (!gif_path2_ready()) goto done;
                while (k < 16 && k < v->cnt && v->n >= 4) {
                    popw(v, &a); popw(v, &b); popw(v, &c); popw(v, &d);
                    q[k * 2] = a | (uint64_t)b << 32; q[k * 2 + 1] = c | (uint64_t)d << 32;
                    k++;
                }
                gif_path2_write(q, (int)k);
                v->cnt -= k;
            }
            if (v->cnt) goto done;
            cmd_done(v, u, 0);
            break;
        }
        }
    }
done:
    g_busy = 0;
}

void vif_run(int ee_cycles) {
    (void)ee_cycles;
    for (int u = 0; u < 2; u++) {
        Vif *v = &g[u];
        if (v->n || v->st != ST_CODE) run(u);
        if (v->irq) { v->irq = 0; ee_kernel_intc_irq(4 + u); }
    }
}

/* ---- data in */
void vif_fifo_write(int unit, const uint64_t *qw) {
    int u = unit & 1;
    for (int i = 0; i < 4; i++) pushw(&g[u], (uint32_t)(qw[i >> 1] >> (32 * (i & 1))), u);
    run(u);
}

/* The unit runs after every quadword, as the console's FIFO feeds it. Inside an UNPACK the quadwords it reads whole go
 * in together and the unit runs once after them: run after each of them, it would only have unpacked the vectors they
 * complete and waited for more (fewer than 4 words left over, so the FIFO's room never stopped the DMA in between), and
 * the last one (which may end the UNPACK and start the next command) is still followed by a run. */
int vif_dma_write(int unit, const uint64_t *qw, int n) {
    int u = unit & 1, took = 0;
    Vif *v = &g[u];
    while (took < n && v->n + 4 <= cap_words(u)) {
        int k = 1;
        if (v->st == ST_UNPACK && !g_busy && n - took > 1) {
            uint32_t need = unpack_words_left(v, v->n + 4u * (uint32_t)(n - took));
            if (need > v->n + 4) { k = (int)((need - v->n + 3) / 4); if (k > n - took) k = n - took; }
        }
        if (v->n + 4u * (uint32_t)k <= WORDS) {   /* the words straight into the ring (pushw's overflow check cannot fire) */
            const uint32_t *src = (const uint32_t *)(qw + took * 2);
            for (int i = 0; i < 4 * k; i++) v->w[(v->head + v->n + (uint32_t)i) & (WORDS - 1)] = src[i];
            v->n += 4u * (uint32_t)k; took += k;
        } else
            for (int e = 0; e < k; e++, took++)
                for (int i = 0; i < 4; i++) pushw(v, (uint32_t)(qw[took * 2 + (i >> 1)] >> (32 * (i & 1))), u);
        run(u);
    }
    return took;
}

int vif_dma_tag(int unit, uint64_t hi) {
    int u = unit & 1;
    Vif *v = &g[u];
    if (v->n + 2 > cap_words(u)) return 0;
    pushw(v, (uint32_t)hi, u); pushw(v, (uint32_t)(hi >> 32), u);
    run(u);
    return 1;
}

/* VIF1 local-to-host: the GS hands out the transfer a doubleword at a time */
int vif_dma_read(uint64_t *qw, int n) {
    int got = 0;
    while (got < n) {
        uint64_t a, b = 0;
        if (!gs_read_hwreg(&a)) break;
        gs_read_hwreg(&b);
        qw[got * 2] = a; qw[got * 2 + 1] = b;
        got++;
    }
    return got;
}

void vif_fifo_read(int unit, uint64_t *qw) {
    qw[0] = qw[1] = 0;
    if (unit & 1) vif_dma_read(qw, 1);
}

uint32_t vif_itop(int unit) { return g[unit & 1].itop; }
uint32_t vif_top(void) { return g[1].top; }

/* ---- registers */
static uint32_t stat(int u) {
    Vif *v = &g[u];
    uint32_t s = v->sflags & (S_MRK | S_STALL | S_INT | S_ER0 | S_ER1), fqc = (v->n + 3) / 4;
    if (u) s |= v->sflags & (S_DBF | S_FDR);
    switch (v->st) {                                    /* VPS: 0 idle, 1 waiting for data, 2 decoding (stalled), 3 transferring */
    case ST_CODE: s |= v->n ? 2 : 0; break;
    case ST_WAIT:
        s |= 2;
        if (!wait_ok(v, u)) s |= ((v->wk & W_VU) && vu_running(u)) ? 4 : (u ? 8 : 0);   /* VEW, VGW */
        break;
    case ST_DIRECT: s |= v->n >= 4 ? 3 | (u ? 8 : 0) : 1; break;
    case ST_MPG: s |= vu_running(u) ? 2 | 4 : 1; break;
    default: s |= 1; break;
    }
    if (!(v->sflags & S_VIS)) s |= (fqc > 31 ? 31 : fqc) << 24;   /* FQC; the recorded console reads 0 behind an i-bit stall */
    return s;
}

uint32_t vif_io_rd(uint32_t a) {
    int u = (a >> 10) & 1, r = (a >> 4) & 63;
    Vif *v = &g[u];
    switch (r) {
    case 0x00: return stat(u);
    case 0x02: return v->err;
    case 0x03: return v->mark & 0xFFFF;
    case 0x04: return v->cycle & 0xFFFF;
    case 0x05: return v->mode & 3;
    case 0x06: return v->num & (u ? 0x1FF : 0xFF);
    case 0x07: return v->mask;
    case 0x08: return v->code;
    case 0x09: return v->itops;
    case 0x0A: return u ? v->base : 0;
    case 0x0B: return u ? v->ofst : 0;
    case 0x0C: return u ? v->tops : 0;
    case 0x0D: return v->itop;
    case 0x0E: return u ? v->top : 0;
    case 0x10: case 0x11: case 0x12: case 0x13: return v->r[r & 3];
    case 0x14: case 0x15: case 0x16: case 0x17: return v->c[r & 3];
    }
    return 0;
}

static void fbrst(Vif *v, int u, uint32_t x) {
    if (x & 1) {                                                 /* RST: forget the stream, the stalls and the errors */
        v->n = 0; v->st = ST_CODE; v->ibit = 0; v->irq = 0; v->acc = 0; v->accbits = 0;
        v->sflags &= ~(uint32_t)(S_MRK | S_CLEAR);
        v->num = 0; v->code = 0;
    }
    if (x & 2) v->sflags |= S_VFS;                               /* FBK: force break */
    if (x & 4) v->sflags |= S_VSS;                               /* STP: stop */
    if (x & 8) v->sflags &= ~(uint32_t)S_CLEAR;                  /* STC: cancel the stalls */
    run(u);
}

void vif_io_wr(uint32_t a, uint32_t x) {
    int u = (a >> 10) & 1, r = (a >> 4) & 63;
    Vif *v = &g[u];
    switch (r) {
    case 0x00: if (u) v->sflags = (v->sflags & ~(uint32_t)S_FDR) | (x & S_FDR); break;
    case 0x01: fbrst(v, u, x); break;
    case 0x02: v->err = x & 7; break;
    case 0x03: v->mark = x & 0xFFFF; v->sflags &= ~(uint32_t)S_MRK; break;
    case 0x04: v->cycle = x & 0xFFFF; break;
    case 0x05: v->mode = x & 3; break;
    case 0x07: v->mask = x; break;
    case 0x10: case 0x11: case 0x12: case 0x13: v->r[r & 3] = x; break;
    case 0x14: case 0x15: case 0x16: case 0x17: v->c[r & 3] = x; break;
    }
}

/* save states: both units with their word queues; ST_REGS's destination pointer is stored as its offset in the unit */
void vif_state(StIO *s) {
    for (int u = 0; u < 2; u++) {
        Vif *v = &g[u];
        int32_t off = v->dst ? (int32_t)((uint8_t *)v->dst - (uint8_t *)v) : -1;
        uint32_t *keep = v->dst;
        ST(s, off);
        v->dst = NULL;
        ST(s, *v);
        if (!st_loading(s)) v->dst = keep;
        else v->dst = off >= 0 && off + 4 <= (int32_t)sizeof *v ? (uint32_t *)((uint8_t *)v + off) : NULL;
    }
    ST(s, g_busy);
}
