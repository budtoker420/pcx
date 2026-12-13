/* EE loop skipping. Guest code is full of busy-wait and delay loops (poll a DMA channel until it stops, count a
 * counter to 1000, wait for the vertical blank). Interpreting them one instruction at a time dominated the time
 * of the test disc. While a slice runs nothing but the EE can change RAM or the plain registers it polls (the
 * DMAC, timers, IOP and kernel run between slices), so such a loop is fully determined by its own state, and
 * when that state moves by a constant amount per iteration the iterations can be applied in one step.
 *
 * ee_cpu.c notices a loop (the same backward branch taken eight times in a row), runs one more iteration
 * while recording the instructions it executes (the path), and calls ee_loop_skip(). This file symbolically
 * executes the path with every register and memory word as an affine function c0 + c1 * j of the iteration
 * number j and proves, instruction by instruction, that
 *  - the path only uses instructions whose effect it can express: add/subtract, compares, loads and stores of
 *    words and doublewords at fixed addresses, branches, and logic/shifts/LUI on constants;
 *  - after one iteration every register and every memory word that is read before it is written holds exactly
 *    what the next iteration starts with (so the induction closes);
 *  - for the first H iterations every branch goes the same way, every compare gives the same answer, and no
 *    32-bit result wraps (H is computed from the slopes);
 *  - every load that is not from main RAM reads a plain register that cannot change during a slice (INTC and DMAC
 *    registers, scratchpad), and no store goes outside main RAM or into the loop's own code.
 * Then k iterations (k at most H and at most what the slice has left) are applied: registers become c0 + c1 * k,
 * the words the loop stores get the value of iteration k - 1. It is exactly what interpreting them would give.
 * Anything not understood makes it give up (0 iterations) and the interpreter just carries on.
 * Source: the MIPS III instruction definitions. PCX_NO_SPIN_SKIP=1 turns the whole thing off. */
#include <string.h>
#include "ee_loop.h"
#include "ee_priv.h"

typedef struct { int64_t c0, c1; } Aff;                 /* the value in iteration j is c0 + c1 * j */
typedef struct { uint32_t addr; int size, stored, ldinit; Aff st; int64_t y1, dy; } Cell;   /* one memory word the loop touches */

enum { I32MIN_ = -2147483647 - 1, I32MAX_ = 2147483647 };
#define BIG (1ll << 61)      /* values beyond this are not tracked (so no int64 arithmetic below can overflow) */
#define MAXCELLS 8

static int64_t g_h;          /* how many iterations (j = 0, 1, ...) every assumption made so far holds for */
static void limit(int64_t h) { if (h < g_h) g_h = h; }
static Aff aff(int64_t c0, int64_t c1) { Aff a; a.c0 = c0; a.c1 = c1; return a; }
static Aff add(Aff a, Aff b) { return aff(a.c0 + b.c0, a.c1 + b.c1); }
static Aff sub(Aff a, Aff b) { return aff(a.c0 - b.c0, a.c1 - b.c1); }
static Aff neg(Aff a) { return aff(-a.c0, -a.c1); }
static int isc(Aff a) { return a.c1 == 0; }
static int64_t sext32(int64_t v) { return (int32_t)v; }
static int tame(Aff a) { return a.c0 >= -BIG && a.c0 <= BIG && a.c1 >= -BIG && a.c1 <= BIG; }

/* the value must stay in [lo, hi] for every iteration kept */
static void need_range(Aff f, int64_t lo, int64_t hi) {
    if (!tame(f) || f.c0 < lo || f.c0 > hi) { g_h = 0; return; }
    if (f.c1 > 0) limit((hi - f.c0) / f.c1 + 1);
    else if (f.c1 < 0) limit((f.c0 - lo) / -f.c1 + 1);
}
/* x < 0 as it is in iteration 0, and keep that answer for every iteration kept */
static int keep_lt0(Aff x) {
    if (!tame(x)) { g_h = 0; return 0; }
    if (x.c0 < 0) { if (x.c1 > 0) limit((-x.c0 - 1) / x.c1 + 1); return 1; }
    if (x.c1 < 0) limit(x.c0 / -x.c1 + 1);
    return 0;
}
static int keep_eq0(Aff x) {     /* x == 0 */
    if (!tame(x)) { g_h = 0; return 0; }
    if (x.c1 == 0) return x.c0 == 0;
    if (x.c0 == 0) { limit(1); return 1; }
    if ((x.c0 > 0) != (x.c1 > 0) && x.c0 % x.c1 == 0) limit(-x.c0 / x.c1);   /* equal at j = -c0 / c1 */
    return 0;
}
static int keep_lt(Aff a, Aff b) { return keep_lt0(sub(a, b)); }
static int keep_ltu(Aff a, Aff b) {   /* unsigned a < b */
    if (isc(a) && isc(b)) return (uint64_t)a.c0 < (uint64_t)b.c0;
    if (!isc(a)) need_range(a, 0, BIG);
    if (!isc(b)) need_range(b, 0, BIG);
    if (isc(b) && b.c0 < 0) return 1;     /* b is huge as unsigned, a is in [0, BIG] */
    if (isc(a) && a.c0 < 0) return 0;
    return keep_lt(a, b);
}

/* Main RAM through kuseg/kseg0/kseg1 (the same test as ee_cpu.c's ram_ptr), or the scratchpad: both are plain memory
 * that only the EE changes while a slice runs (the scratchpad DMA channels run between slices). */
static uint8_t *ram_at(uint32_t va, int size) {
    if ((va & 0x5E000000u) == 0 && (va & 0x01FFFFFFu) <= 0x02000000u - (uint32_t)size) return g_ee_ram + (va & 0x01FFFFFFu);
    if ((va & 0xFFFFC000u) == 0x70000000u && (va & 0x3FFFu) <= 0x4000u - (uint32_t)size) return g_ee_spr + (va & 0x3FFFu);
    return NULL;
}

static Cell *cell_get(Cell *cells, int *n, uint32_t addr, int size, int need_ram) {
    for (int k = 0; k < *n; k++) {
        Cell *c = &cells[k];
        if (addr < c->addr + (uint32_t)c->size && c->addr < addr + (uint32_t)size) return (c->addr == addr && c->size == size) ? c : NULL;   /* a partial overlap is not understood */
    }
    if (*n == MAXCELLS) return NULL;
    Cell *c = &cells[(*n)++];
    uint8_t *m = ram_at(addr, size);
    uint64_t v = 0;
    memset(c, 0, sizeof *c);
    c->addr = addr; c->size = size;
    if (m) memcpy(&v, m, size);
    else if (!need_ram && ee_read_is_pure(addr)) v = ee_rd(addr, size);
    else { (*n)--; return NULL; }
    c->y1 = size == 4 ? sext32((int64_t)v) : (int64_t)v;
    return c;
}

/* Execute the path symbolically from the start-of-iteration state s1 (slopes d). Fills f[] with the registers at
 * the end of the iteration. Returns 0 if something is not understood. */
static int sym_path(const EELoopPath *p, const int64_t *s1, const int64_t *d, Cell *cells, int *nc, Aff *f) {
    uint32_t lo = p->pc[0], hi = p->pc[0];
    for (int i = 0; i < 32; i++) f[i] = aff(s1[i], d[i]);
    f[0] = aff(0, 0);
    for (int k = 0; k < *nc; k++) cells[k].stored = cells[k].ldinit = 0;
    for (int i = 0; i < p->len; i++) { if (p->pc[i] < lo) lo = p->pc[i]; if (p->pc[i] > hi) hi = p->pc[i]; }
    int prev_branch = 1;     /* path[0] is the delay slot of the closing branch; a branch may not sit in a delay slot */
    for (int i = 0; i < p->len; i++) {
        uint32_t op = p->op[i], pc = p->pc[i];
        int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, sa = (op >> 6) & 31;
        int64_t simm = (int16_t)op, uimm = op & 0xFFFF;
        Aff a = f[rs], b = f[rt], r = aff(0, 0);
        int dst = -1, taken, cond;
        switch (op >> 26) {
        case 0:
            switch (op & 63) {
            case 33: case 35: {   /* ADDU, SUBU: 32-bit, sign-extended result */
                if (isc(a) && isc(b)) { uint32_t x = (uint32_t)a.c0, y = (uint32_t)b.c0; r = aff(sext32((op & 63) == 33 ? x + y : x - y), 0); }
                else { need_range(a, I32MIN_, I32MAX_); need_range(b, I32MIN_, I32MAX_); r = (op & 63) == 33 ? add(a, b) : sub(a, b); need_range(r, I32MIN_, I32MAX_); }
                dst = rd; break;
            }
            case 45: case 47:     /* DADDU, DSUBU */
                if (isc(a) && isc(b)) r = aff((int64_t)((op & 63) == 45 ? (uint64_t)a.c0 + (uint64_t)b.c0 : (uint64_t)a.c0 - (uint64_t)b.c0), 0);
                else { r = (op & 63) == 45 ? add(a, b) : sub(a, b); need_range(a, -BIG, BIG); need_range(b, -BIG, BIG); need_range(r, -BIG, BIG); }
                dst = rd; break;
            case 42: r = aff(keep_lt(a, b), 0); dst = rd; break;      /* SLT */
            case 43: r = aff(keep_ltu(a, b), 0); dst = rd; break;     /* SLTU */
            case 37:              /* OR: a move keeps the whole form */
                if (rt == 0) r = a; else if (rs == 0) r = b;
                else { if (!isc(a) || !isc(b)) return 0; r = aff(a.c0 | b.c0, 0); }
                dst = rd; break;
            case 10: case 11:     /* MOVZ, MOVN: the condition must be constant */
                if (!isc(b)) return 0;
                if ((b.c0 == 0) == ((op & 63) == 10)) { r = a; dst = rd; }
                break;
            default: {            /* shifts and logic: constants only */
                if (!isc(a) || !isc(b)) return 0;
                int f6 = op & 63; uint64_t x = (uint64_t)a.c0, y = (uint64_t)b.c0;
                switch (f6) {
                case 0: r = aff(sext32((uint32_t)y << sa), 0); break;
                case 2: r = aff(sext32((uint32_t)y >> sa), 0); break;
                case 3: r = aff(sext32((int32_t)y >> sa), 0); break;
                case 4: r = aff(sext32((uint32_t)y << (x & 31)), 0); break;
                case 6: r = aff(sext32((uint32_t)y >> (x & 31)), 0); break;
                case 7: r = aff(sext32((int32_t)y >> (x & 31)), 0); break;
                case 20: r = aff((int64_t)(y << (x & 63)), 0); break;
                case 22: r = aff((int64_t)(y >> (x & 63)), 0); break;
                case 23: r = aff((int64_t)y >> (x & 63), 0); break;
                case 36: r = aff((int64_t)(x & y), 0); break;
                case 38: r = aff((int64_t)(x ^ y), 0); break;
                case 39: r = aff((int64_t)~(x | y), 0); break;
                case 56: r = aff((int64_t)(y << sa), 0); break;
                case 58: r = aff((int64_t)(y >> sa), 0); break;
                case 59: r = aff((int64_t)y >> sa, 0); break;
                case 60: r = aff((int64_t)(y << (sa + 32)), 0); break;
                case 62: r = aff((int64_t)(y >> (sa + 32)), 0); break;
                case 63: r = aff((int64_t)y >> (sa + 32), 0); break;
                default: return 0;
                }
                dst = rd; break;
            }
            }
            break;
        case 9:    /* ADDIU */
            if (isc(a)) r = aff(sext32((int64_t)((uint32_t)a.c0 + (uint32_t)simm)), 0);
            else { need_range(a, I32MIN_, I32MAX_); r = aff(a.c0 + simm, a.c1); need_range(r, I32MIN_, I32MAX_); }
            dst = rt; break;
        case 25:   /* DADDIU */
            if (isc(a)) r = aff((int64_t)((uint64_t)a.c0 + (uint64_t)simm), 0);
            else { r = aff(a.c0 + simm, a.c1); need_range(a, -BIG, BIG); need_range(r, -BIG, BIG); }
            dst = rt; break;
        case 10: r = aff(keep_lt(a, aff(simm, 0)), 0); dst = rt; break;                       /* SLTI */
        case 11: r = aff(keep_ltu(a, aff(simm, 0)), 0); dst = rt; break;                      /* SLTIU: the immediate is sign-extended, then unsigned */
        case 12: if (!isc(a)) return 0; r = aff((int64_t)((uint64_t)a.c0 & (uint64_t)uimm), 0); dst = rt; break;
        case 13: if (!isc(a)) return 0; r = aff((int64_t)((uint64_t)a.c0 | (uint64_t)uimm), 0); dst = rt; break;
        case 14: if (!isc(a)) return 0; r = aff((int64_t)((uint64_t)a.c0 ^ (uint64_t)uimm), 0); dst = rt; break;
        case 15: r = aff(sext32((int64_t)((uint32_t)uimm << 16)), 0); dst = rt; break;       /* LUI */
        case 35: case 55: case 43: case 63: {   /* LW, LD, SW, SD at a fixed address */
            int size = ((op >> 26) == 35 || (op >> 26) == 43) ? 4 : 8, store = (op >> 26) >= 43 && (op >> 26) != 55;
            uint32_t addr;
            Cell *c;
            if (!isc(a)) return 0;
            addr = (uint32_t)a.c0 + (uint32_t)simm;
            if (addr & (uint32_t)(size - 1)) return 0;
            c = cell_get(cells, nc, addr, size, store);
            if (!c) return 0;
            if (store) {
                if (!ram_at(addr, size)) return 0;
                if (addr + (uint32_t)size > lo && addr < hi + 4) return 0;    /* into the loop's own code */
                c->stored = 1; c->st = b;
            } else {
                if (c->stored) { r = c->st; if (size == 4) need_range(r, I32MIN_, I32MAX_); }   /* what the loop stored a moment ago */
                else { c->ldinit = 1; r = aff(c->y1, c->dy); }                                    /* what the word held when the iteration began */
                dst = rt;
            }
            break;
        }
        case 1: case 2: case 4: case 5: case 6: case 7: {   /* the branches and J */
            uint32_t tgt = pc + 4 + (uint32_t)(simm * 4);
            if (prev_branch) return 0;
            if ((op >> 26) == 2) { cond = 1; tgt = ((pc + 4) & 0xF0000000u) | ((op & 0x3FFFFFFu) << 2); }
            else switch (op >> 26) {
            case 1: if (rt > 1) return 0; cond = rt == 0 ? keep_lt0(a) : !keep_lt0(a); break;      /* BLTZ, BGEZ */
            case 4: cond = keep_eq0(sub(a, b)); break;
            case 5: cond = !keep_eq0(sub(a, b)); break;
            case 6: cond = keep_lt0(sub(a, aff(1, 0))); break;                                     /* BLEZ: a < 1 */
            default: cond = keep_lt0(neg(a)); break;                                               /* BGTZ: -a < 0 */
            }
            if (i == p->len - 1) taken = 1;                       /* the closing branch is taken (that is why it is the closing branch) */
            else if (i + 2 < p->len) taken = p->pc[i + 2] != pc + 8;
            else return 0;
            if (taken && i < p->len - 1 && p->pc[i + 2] != tgt) return 0;
            if (i == p->len - 1 && p->pc[1] != tgt) return 0;
            if (cond != taken) return 0;
            prev_branch = 2;
            break;
        }
        default: return 0;
        }
        prev_branch = prev_branch == 2;
        if (dst > 0) f[dst] = r;
    }
    return 1;
}

int ee_loop_skip(const EELoopPath *p, const Reg128 *s0, int max_iters) {
    int64_t s1[32], d[32];
    Cell cells[MAXCELLS];
    Aff f[32];
    int nc = 0, pass, ok = 0;
    if (p->len < 3 || max_iters < 2) return 0;
    for (int r = 0; r < 32; r++) { s1[r] = (int64_t)g_ee.r[r].d[0]; d[r] = (int64_t)((uint64_t)s1[r] - s0[r].d[0]); }
    for (pass = 0; pass < 4 && !ok; pass++) {   /* the slope of a word the loop reads and writes is found by iterating */
        int changed = 0;
        g_h = max_iters;
        if (!sym_path(p, s1, d, cells, &nc, f)) return 0;
        for (int k = 0; k < nc; k++)
            if (cells[k].stored && cells[k].ldinit) {
                if (cells[k].st.c1 != cells[k].dy) { cells[k].dy = cells[k].st.c1; changed = 1; }
                else if (cells[k].st.c0 != cells[k].y1 + cells[k].dy) { cells[k].dy = cells[k].st.c0 - cells[k].y1; changed = 1; }   /* a counter: the word grows by what the loop adds */
            }
        ok = !changed;
    }
    if (!ok) return 0;
    for (int r = 0; r < 32; r++) {      /* the induction closes: the end of an iteration is the start of the next */
        if (f[r].c0 != (int64_t)((uint64_t)s1[r] + (uint64_t)d[r]) || f[r].c1 != d[r]) return 0;
    }
    for (int k = 0; k < nc; k++) {
        Cell *c = &cells[k];
        if (!c->stored) continue;
        if (c->ldinit && (c->st.c0 != c->y1 + c->dy || c->st.c1 != c->dy)) return 0;
        if (c->ldinit && c->size == 4) need_range(c->st, I32MIN_, I32MAX_);
    }
    if (g_h < 1) return 0;       /* an assumption fails already in the first iteration */
    if (g_h < 2) return -1;      /* understood, but the loop is about to change direction */
    {
        int64_t m = g_h;      /* iterations to apply */
        for (int k = 0; k < nc; k++) {
            Cell *c = &cells[k];
            if (!c->stored) continue;
            uint64_t v = (uint64_t)c->st.c0 + (uint64_t)c->st.c1 * (uint64_t)(m - 1);
            memcpy(ram_at(c->addr, c->size), &v, (size_t)c->size);
            if ((c->addr & 0xFFFFC000u) != 0x70000000u) ee_code_range(c->addr & 0x01FFFFFFu, (uint32_t)c->size);   /* not the scratchpad */
        }
        for (int r = 1; r < 32; r++) g_ee.r[r].d[0] = (uint64_t)s1[r] + (uint64_t)m * (uint64_t)d[r];
        return (int)m;
    }
}
