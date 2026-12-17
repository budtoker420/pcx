/* VU0 and VU1 micro mode: the vector units' registers, the upper (FMAC) and
 * lower (integer, load/store, divide, EFU) instruction sets, flag and result
 * delays, branches, E bit, XGKICK, control registers and timing.
 * Contract in ps2_hw.h. Written from ps2tek (public) and checked against
 * the ps2autotests expectations recorded on real hardware. */
#include <intrin.h>
#include <math.h>
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"
#include "vu.h"
#include "ps2_state.h"

/* the EE FPU's divide and square root are shared (round to nearest; ee_fpu.c) */
uint32_t ee_f_div(uint32_t a, uint32_t b);
uint32_t ee_f_sqrt(uint32_t b);
uint32_t ee_f_rsqrt_vu(uint32_t a, uint32_t b);

static uint8_t g_micro0[VU0_MEM_SIZE], g_data0[VU0_MEM_SIZE];
static uint8_t g_micro1[VU1_MEM_SIZE], g_data1[VU1_MEM_SIZE];
Vu g_vu[2];
/* VU0 alongside the EE (vu0_sync, below) */
static uint64_t g_v0_mark;   /* g_ee.cycles VU0 has been brought up to */
static int64_t g_v0_given;   /* EE cycles of the current sub-step VU0 has had */
static int g_v0_fresh = 1;   /* after a reset or a state load: the next sync only sets the mark */
static int g_v0_busy;        /* VU0 is running here (no sync from inside it) */

#define FMAX 0x7FFFFFFFu
#define ONE 0x3F800000u

/* ------------------------------------------------------------ floats */
/* No NaN, Inf or denormals: exponent 255 is an ordinary number, a result that
 * overflows becomes +-FMAX (flag O), one that underflows becomes +-0 (flag U).
 * Add, subtract and multiply truncate. */
static int g_ov, g_un;
static int sgn(uint32_t x) { return (int)(x >> 31); }
static int ex(uint32_t x) { return (int)((x >> 23) & 255); }
static uint64_t mant(uint32_t x) { return ex(x) ? (uint64_t)((x & 0x7FFFFF) | 0x800000) : 0; }
static int iszero(uint32_t x) { return ex(x) == 0; }

static inline uint32_t vpack(int s, uint64_t m, int e2) {   /* value = m * 2^e2, m > 0 truncated to 24 bits */
    if (!m) return (uint32_t)s << 31;
    unsigned long hb;
    _BitScanReverse64(&hb, m);   /* the position of the top set bit */
    int p = (int)hb;
    int ef = e2 + p + 127;
    if (p > 23) m >>= p - 23; else m <<= 23 - p;
    if (ef >= 256) { g_ov = 1; return ((uint32_t)s << 31) | FMAX; }
    if (ef <= 0) { g_un = 1; return (uint32_t)s << 31; }
    return ((uint32_t)s << 31) | ((uint32_t)ef << 23) | (uint32_t)(m & 0x7FFFFF);
}
static __forceinline uint32_t fadd_g(uint32_t a, uint32_t b, int g) {   /* the smaller addend keeps g guard bits */
    int sa = sgn(a), sb = sgn(b);
    if (iszero(a) && iszero(b)) return (uint32_t)(sa & sb) << 31;
    if (iszero(b)) return a;
    if (iszero(a)) return b;
    int ea = ex(a), eb = ex(b);
    uint64_t ma = mant(a), mb = mant(b);
    if (ea < eb || (ea == eb && ma < mb)) {
        uint64_t t = ma; ma = mb; mb = t;
        int u = ea; ea = eb; eb = u;
        u = sa; sa = sb; sb = u;
    }
    int d = ea - eb;
    uint64_t m1 = ma << g, m2 = mb << g;
    if (d >= 64) m2 = 0; else if (d) m2 >>= d;
    uint64_t m;
    if (sa == sb) m = m1 + m2;
    else { m = m1 - m2; if (!m) return 0; }
    return vpack(sa, m, ea - 150 - g);
}
static uint32_t fadd(uint32_t a, uint32_t b) { return fadd_g(a, b, 2); }   /* two guard bits: a smaller operand 5 or more steps down vanishes */
static uint32_t fsub(uint32_t a, uint32_t b) { return fadd(a, b ^ 0x80000000u); }
static uint32_t fmul(uint32_t a, uint32_t b) {
    int s = sgn(a) ^ sgn(b);
    if (iszero(a) || iszero(b)) return (uint32_t)s << 31;
    return vpack(s, mant(a) * mant(b), ex(a) + ex(b) - 300);
}
static int64_t fkey(uint32_t x) { int64_t m = x & 0x7FFFFFFF; return sgn(x) ? -m - 1 : m; }
static uint32_t itof(int32_t v, int n) {
    if (!v) return 0;
    int s = v < 0;
    uint64_t m = s ? (uint64_t)(-(int64_t)v) : (uint64_t)v;
    g_ov = g_un = 0;
    return vpack(s, m, -n);
}
static uint32_t ftoi(uint32_t x, int n) {
    if (iszero(x)) return 0;
    int sh = ex(x) - 150 + n;
    uint64_t m = mant(x);
    if (sh > 7) return sgn(x) ? 0x80000000u : 0x7FFFFFFFu;
    uint64_t v = sh >= 0 ? m << sh : (-sh < 64 ? m >> -sh : 0);
    if (v > (sgn(x) ? 0x80000000ull : 0x7FFFFFFFull)) return sgn(x) ? 0x80000000u : 0x7FFFFFFFu;
    return sgn(x) ? (uint32_t)(-(int64_t)v) : (uint32_t)v;
}

/* ------------------------------------------------------------ pipeline: flags, Q, P */
static void pend_add(Vu *u, int kind, uint32_t mac, int clip, uint64_t rdy) {
    if (u->pq_n == 16) {   /* never happens in practice (at most a few instructions in flight) */
        VuPend *h = &u->pq[u->pq_head];
        if (h->kind == 1) u->mac = h->mac; else u->clip = ((u->clip << 6) | h->clip) & 0xFFFFFF;
        u->pq_head = (u->pq_head + 1) & 15; u->pq_n--;
    }
    VuPend *p = &u->pq[(u->pq_head + u->pq_n++) & 15];
    p->rdy = rdy; p->kind = (uint8_t)kind; p->mac = (uint16_t)mac; p->clip = (uint8_t)clip;
}
static __forceinline void apply_mac(Vu *u, uint32_t mac) {
    u->mac = mac & 0xFFFF;
    uint32_t any = 0;   /* Z, S, U, O: any lane set */
    any |= (mac & 0x000F) ? 1u : 0; any |= (mac & 0x00F0) ? 2u : 0;
    any |= (mac & 0x0F00) ? 4u : 0; any |= (mac & 0xF000) ? 8u : 0;
    u->status = (u->status & 0xFF0) | any | (any << 6);   /* the sticky flags (6-9) keep what they had */
}
static __forceinline void pump_at(Vu *u, uint64_t cyc) {   /* land everything whose time has come by cycle cyc */
    while (u->pq_n && u->pq[u->pq_head].rdy <= cyc) {
        VuPend *p = &u->pq[u->pq_head];
        if (p->kind == 1) apply_mac(u, p->mac); else u->clip = ((u->clip << 6) | p->clip) & 0xFFFFFF;
        u->pq_head = (u->pq_head + 1) & 15; u->pq_n--;
    }
    if (u->q_busy && cyc >= u->q_rdy) {
        u->q = u->q_new; u->q_busy = 0;
        u->status = (u->status & ~0x30u) | u->q_flg | (u->q_flg << 6);
    }
    if (u->p_busy && cyc >= u->p_rdy) { u->p = u->p_new; u->p_busy = 0; }
}
static __forceinline int due(const Vu *u, uint64_t cyc) {   /* is anything to land by cycle cyc (most calls find nothing) */
    return (u->pq_n && u->pq[u->pq_head].rdy <= cyc) || (u->q_busy && cyc >= u->q_rdy) || (u->p_busy && cyc >= u->p_rdy);
}
static __forceinline void pump(Vu *u) { if (due(u, u->cyc)) pump_at(u, u->cyc); }
static void drain(Vu *u) { u->cyc += 32; pump(u); }

/* ------------------------------------------------------------ data memory */
static uint32_t vreg_rd(Vu *u, int n);
static void vreg_wr(Vu *u, int n, uint32_t v);

static uint32_t *dmem(int unit, uint32_t a) {
    return (uint32_t *)((unit ? g_data1 : g_data0) + ((a & (unit ? 0x3FFu : 0xFFu)) << 4));
}
static void vq_rd(int unit, uint32_t a, uint32_t o[4]) {
    a &= 0xFFFF;
    if (!unit && (a & 0x400)) {   /* VU0 sees VU1's registers at 0x4000 and up */
        int n = a & 0x3F;
        if (n < 32) memcpy(o, g_vu[1].vf[n], 16);
        else { o[0] = vreg_rd(&g_vu[1], n - 32); o[1] = o[2] = o[3] = 0; }
        return;
    }
    memcpy(o, dmem(unit, a), 16);
}
static void vq_wr(int unit, uint32_t a, int lm, const uint32_t v[4]) {
    a &= 0xFFFF;
    if (!unit && (a & 0x400)) {
        int n = a & 0x3F;
        if (n < 32) { if (n) for (int l = 0; l < 4; l++) if (lm >> l & 1) g_vu[1].vf[n][l] = v[l]; }
        else if (lm & 1) vreg_wr(&g_vu[1], n - 32, v[0]);
        return;
    }
    uint32_t *d = dmem(unit, a);
    for (int l = 0; l < 4; l++) if (lm >> l & 1) d[l] = v[l];
}
/* registers 0-15 are VI, 16 status, 17 MAC, 18 clip, 20 R, 21 I, 22 Q, 23 P (as seen through VU0's window) */
static uint32_t vreg_rd(Vu *u, int n) {
    switch (n) {
    case 16: return u->status; case 17: return u->mac; case 18: return u->clip;
    case 20: return u->r | ONE; case 21: return u->i; case 22: return u->q; case 23: return u->p;
    default: return n < 16 ? u->vi[n] : 0;
    }
}
static void vreg_wr(Vu *u, int n, uint32_t v) {
    if (n >= 1 && n < 16) u->vi[n] = (uint16_t)v;
    else if (n == 16) u->status = (u->status & 0x3F) | (v & 0xFC0);
    else if (n == 18) u->clip = v & 0xFFFFFF;
    else if (n == 20) u->r = v & 0x7FFFFF;
    else if (n == 21) u->i = v;
    else if (n == 22) u->q = v;
}
static int lmask(int dest) { return ((dest & 8) >> 3) | ((dest & 4) >> 1) | ((dest & 2) << 1) | ((dest & 1) << 3); }   /* dest field (x = 8) to lane bits (x = 1) */

/* ------------------------------------------------------------ upper instructions */
typedef VuUpRes UpRes;
enum { K_ADD = UK_ADD, K_SUB = UK_SUB, K_MUL = UK_MUL, K_MADD = UK_MADD, K_MSUB = UK_MSUB, K_MAX = UK_MAX, K_MINI = UK_MINI };
enum { S_I = 4, S_Q = 5, S_FT = 6 };

static void lane_flags(uint32_t r, int l, uint32_t *mac) {
    int b = 3 - l;
    if (!(r & 0x7FFFFFFFu)) { *mac |= 1u << b; if (g_un) *mac |= 1u << (8 + b); }
    if (r >> 31) *mac |= 1u << (4 + b);
    if (g_ov) *mac |= 1u << (12 + b);
}

static void upper_exec(Vu *u, uint32_t op, UpRes *o) {
    int f = op & 63, dest = (op >> 21) & 15, ft = (op >> 16) & 31, fs = (op >> 11) & 31, fd = (op >> 6) & 31;
    const uint32_t *S = u->vf[fs], *T = u->vf[ft];
    int lm = lmask(dest), kind = -1, src = S_FT, toacc = 0;
    memset(o, 0, sizeof *o);
    o->lm = lm;
    if (f < 0x1C) {
        static const uint8_t k[7] = { K_ADD, K_SUB, K_MADD, K_MSUB, K_MAX, K_MINI, K_MUL };
        kind = k[f >> 2]; src = f & 3;
    } else if (f < 0x30) {
        static const uint8_t tk[0x14] = { K_MUL, K_MAX, K_MUL, K_MINI, K_ADD, K_MADD, K_ADD, K_MADD, K_SUB, K_MSUB, K_SUB, K_MSUB,
                                           K_ADD, K_MADD, K_MUL, K_MAX, K_SUB, K_MSUB, 0, K_MINI };
        static const uint8_t ts[0x14] = { S_Q, S_I, S_I, S_I, S_Q, S_Q, S_I, S_I, S_Q, S_Q, S_I, S_I,
                                           S_FT, S_FT, S_FT, S_FT, S_FT, S_FT, 0, S_FT };
        if (f == 0x2E) {   /* OPMSUB: the cross product, subtracted from ACC */
            uint32_t a[3];
            o->fd = fd; o->lm = 7; o->mac_upd = 1;
            g_ov = g_un = 0;
            a[0] = fmul(S[1], T[2]); a[1] = fmul(S[2], T[0]); a[2] = fmul(S[0], T[1]);
            for (int l = 0; l < 3; l++) { g_ov = g_un = 0; o->v[l] = fsub(u->acc[l], a[l]); lane_flags(o->v[l], l, &o->mac); }
            return;
        }
        kind = tk[f - 0x1C]; src = ts[f - 0x1C];
    } else {
        int sh = (op >> 6) & 31, c = f & 3;
        toacc = 1;
        switch (sh) {
        case 0: kind = K_ADD; src = c; break;
        case 1: kind = K_SUB; src = c; break;
        case 2: kind = K_MADD; src = c; break;
        case 3: kind = K_MSUB; src = c; break;
        case 6: kind = K_MUL; src = c; break;
        case 7: if (c == 0) { kind = K_MUL; src = S_Q; } else if (c == 2) { kind = K_MUL; src = S_I; } break;
        case 8: kind = c & 1 ? K_MADD : K_ADD; src = c & 2 ? S_I : S_Q; break;
        case 9: kind = c & 1 ? K_MSUB : K_SUB; src = c & 2 ? S_I : S_Q; break;
        case 10: if (c < 3) kind = c == 0 ? K_ADD : c == 1 ? K_MADD : K_MUL; break;
        case 11: if (c < 2) kind = c == 0 ? K_SUB : K_MSUB; break;
        default: break;
        }
        if (kind < 0) {
            if (sh == 4 || sh == 5) {   /* ITOF0/4/12/15, FTOI0/4/12/15 */
                static const uint8_t n[4] = { 0, 4, 12, 15 };
                o->fd = ft;
                for (int l = 0; l < 4; l++) if (lm >> l & 1) o->v[l] = sh == 4 ? itof((int32_t)S[l], n[c]) : ftoi(S[l], n[c]);
            } else if (sh == 7 && c == 1) {   /* ABS */
                o->fd = ft;
                for (int l = 0; l < 4; l++) o->v[l] = S[l] & 0x7FFFFFFFu;
            } else if (sh == 7 && c == 3) {   /* CLIP: xyz of fs against |w| of ft */
                /* compared as sign-magnitude integers (exponent 0 is zero): the same order as the values, as
                 * there is no NaN or infinity */
                int32_t w = (int32_t)(T[3] & 0x7FFFFFFFu);
                if (w <= 0x7FFFFF) w = 0;
                int bits = 0;
                for (int l = 0; l < 3; l++) {
                    int32_t m = (int32_t)(S[l] & 0x7FFFFFFFu), k = m <= 0x7FFFFF ? 0 : sgn(S[l]) ? -m : m;
                    if (k > w) bits |= 1 << (2 * l);
                    if (k < -w) bits |= 2 << (2 * l);
                }
                o->clip_upd = 1; o->clip = bits;
            } else if (sh == 11 && c == 2) {   /* OPMULA */
                uint32_t a[3];
                a[0] = fmul(S[1], T[2]); a[1] = fmul(S[2], T[0]); a[2] = fmul(S[0], T[1]);
                o->acc = 1; o->lm = 7; o->mac_upd = 1;
                for (int l = 0; l < 3; l++) { g_ov = g_un = 0; o->v[l] = a[l]; lane_flags(a[l], l, &o->mac); }
            }
            return;   /* NOP and the unused codes do nothing */
        }
    }
    o->mac_upd = kind != K_MAX && kind != K_MINI;
    if (toacc) o->acc = 1; else o->fd = fd;
    uint32_t bq = src < 4 ? T[src] : src == S_I ? u->i : src == S_Q ? u->q : 0;
    /* one loop per operation (the same per-lane work as a switch inside a single loop, without the switch per lane) */
#define LANES(EXPR) for (int l = 0; l < 4; l++) { \
        if (!(lm >> l & 1)) continue; \
        uint32_t a = S[l], b = src == S_FT ? T[l] : bq, r; \
        g_ov = g_un = 0; \
        EXPR; \
        o->v[l] = r; \
        if (o->mac_upd) lane_flags(r, l, &o->mac); \
    }
    switch (kind) {
    case K_ADD: LANES(r = fadd(a, b)) break;
    case K_SUB: LANES(r = fsub(a, b)) break;
    case K_MUL: LANES(r = fmul(a, b)) break;
    case K_MADD: LANES(r = fmul(a, b); if (!g_ov) r = fadd(u->acc[l], r)) break;
    case K_MSUB: LANES(r = fmul(a, b); if (g_ov) r ^= 0x80000000u; else r = fsub(u->acc[l], r)) break;
    case K_MAX: LANES(r = fkey(a) > fkey(b) ? a : b) break;
    default: LANES(r = fkey(a) < fkey(b) ? a : b) break;
    }
#undef LANES
}

static void upper_commit(Vu *u, const UpRes *o, uint64_t rdy) {
    if (o->acc) { for (int l = 0; l < 4; l++) if (o->lm >> l & 1) u->acc[l] = o->v[l]; }
    else if (o->fd > 0) for (int l = 0; l < 4; l++) if (o->lm >> l & 1) { u->vf[o->fd][l] = o->v[l]; u->vf_rdy[o->fd][l] = rdy; }
    if (o->mac_upd) pend_add(u, 1, o->mac, 0, rdy);
    if (o->clip_upd) pend_add(u, 2, 0, o->clip, rdy);
}

/* ------------------------------------------------------------ lower instructions */
static uint32_t rnext(uint32_t r) { return ((r << 1) & 0x7FFFFF) | (((r >> 22) ^ (r >> 4)) & 1); }

static void efu_set(Vu *u, uint32_t v, int lat) { u->p_new = v; u->p_rdy = u->cyc + lat; u->p_busy = 1; }
static uint32_t f_abs(uint32_t x) { return x & 0x7FFFFFFFu; }

/* ---- the EFU's own arithmetic, as the recorded results show it (ps2autotests vu/lower/efu, and for ESIN the public
 * vuESIN samples). Its adder keeps ONE guard bit for the smaller addend. Its multiplier is a Booth multiplier that
 * leaves out the +1 of the negative digits of its second operand's low digits, the fault the EE's FPU shows in
 * 1.0 * 0x3FFFFFFF = 0x3FFFFFFE (cpu/ee_fpu/muldiv): the product comes out a few units low, which costs a unit of
 * the result when the exact product ends in zeros, as a coefficient times a power of two does. ESIN's rows need the
 * low four digits to be left out and allow up to nine: four is used (assumed). */
#define EFU_MUL_DIGITS 4
static uint32_t eadd(uint32_t a, uint32_t b) { return fadd_g(a, b, 1); }
/* Digit i is bits 2i+2, 2i+1, 2i of mb << 1; it is negative when its top bit is set and it is not 7 (-0), and each
 * negative one of the low digits leaves out 2^(2i). All of them at once: bit 2i of (t >> 2) & ~(t & t >> 1). */
static __forceinline uint64_t emul_m(uint64_t ma, uint64_t mb) {   /* the 48-bit product of two mantissas, as the EFU gets it */
    uint64_t t = mb << 1;
    return ma * mb - ((t >> 2) & ~(t & (t >> 1)) & (0x5555555555555555ull & ((1ull << (2 * EFU_MUL_DIGITS)) - 1)));
}
static uint32_t emul(uint32_t a, uint32_t b) {
    int s = sgn(a) ^ sgn(b);
    if (iszero(a) || iszero(b)) return (uint32_t)s << 31;
    return vpack(s, emul_m(mant(a), mant(b)), ex(a) + ex(b) - 300);
}

/* The divide and root unit behind the EFU. Its results are truncated, with one bit set below the operand: the
 * quotient is floor((a + 2^-24) / b) for mantissas in [1, 2), the root floor(sqrt(m + 2^-24)) for a radicand m in
 * [1, 4), and the reciprocal root floor((1 + 2^-26) / root). These rules are fitted to the recorded rows (the place
 * of the extra bit differs between the three uses of the divider, so it stands for something not understood): they give
 * every ESQRT, ERSQRT and ERCPR row (round to nearest misses sqrt(pi), 1/0xDEADBEEF and 1/(3pi/2)). The operand is
 * m * 2^e2, m of up to 26 bits (the sum of squares arrives wider than a register, below). */
static uint64_t eisqrt(uint64_t x) {
    uint64_t r = (uint64_t)sqrt((double)x);
    while (r * r > x) r--;
    while ((r + 1) * (r + 1) <= x) r++;
    return r;
}
static uint32_t e_rcp(int s, uint64_t m, int e2, int bit) {   /* (1 + 2^-bit) / (m * 2^e2) */
    return vpack(s, (((1ull << bit) + 1) << (62 - bit)) / m, -62 - e2);
}
static uint64_t e_root(uint64_t m, int *e2) {   /* the 24-bit root of m * 2^e2, as r * 2^(*e2) */
    unsigned long hb; _BitScanReverse64(&hb, m);
    int e = *e2 + (int)hb;   /* m * 2^e2 = M * 2^e, M in [1, 2) */
    uint64_t n = m << (46 - (int)hb);
    if (e & 1) { n <<= 1; e--; }
    *e2 = e / 2 - 23;
    return eisqrt(n + (1ull << 22));
}
static uint32_t e_sqrt(uint64_t m, int e2) { uint64_t r = e_root(m, &e2); return vpack(0, r, e2); }
static uint32_t e_rsqrt(uint64_t m, int e2) {
    uint64_t r = e_root(m, &e2);
    return e_rcp(0, r, e2, 26);
}
/* x^2 + y^2 + z^2 inside the EFU: m * 2^e2 with 26 bits, 0 for zero, or (overflow) FMAX's mantissa and exponent.
 * ELENG, ERLENG and ERSADD work on more bits than ESADD returns: the rows fit squares kept to 25 bits and their sum
 * to 26 (fitted on rows whose three lanes are equal; one ERLENG row, 3pi/2, is still a unit low). */
static uint64_t e_sumsq(const uint32_t *v, int *e2) {
    uint64_t q[3]; int e[3], top = -100000;
    for (int i = 0; i < 3; i++) {
        q[i] = 0; e[i] = 0;
        if (iszero(v[i])) continue;
        uint64_t p = emul_m(mant(v[i]), mant(v[i]));
        unsigned long hb; _BitScanReverse64(&hb, p);
        int ef = 2 * ex(v[i]) - 300 + (int)hb + 127;   /* the exponent field the square would have */
        if (ef >= 256) { *e2 = 255 - 150; return FMAX & 0xFFFFFF; }
        if (ef <= 0) continue;
        q[i] = p >> ((int)hb - 24); e[i] = 2 * ex(v[i]) - 300 + (int)hb - 24;
        if (e[i] > top) top = e[i];
    }
    uint64_t s = 0;
    for (int i = 0; i < 3; i++) if (q[i]) { int d = top - e[i]; s += d > 30 ? 0 : (q[i] << 30) >> d; }
    if (!s) return 0;
    unsigned long hb; _BitScanReverse64(&hb, s);
    int sh = (int)hb - 25;
    if (top - 30 + (int)hb + 127 >= 256) { *e2 = 255 - 150; return FMAX & 0xFFFFFF; }
    *e2 = top - 30 + sh;
    return s >> sh;
}
static uint32_t f_esadd(const uint32_t *v) { int e2; uint64_t m = e_sumsq(v, &e2); return m ? vpack(0, m, e2) : 0; }
static uint32_t f_ersadd(const uint32_t *v) { int e2; uint64_t m = e_sumsq(v, &e2); return m ? e_rcp(0, m, e2, 24) : FMAX; }
static uint32_t f_eleng(const uint32_t *v) { int e2; uint64_t m = e_sumsq(v, &e2); return m ? e_sqrt(m, e2) : 0; }
static uint32_t f_erleng(const uint32_t *v) { int e2; uint64_t m = e_sumsq(v, &e2); return m ? e_rsqrt(m, e2) : FMAX; }
static uint32_t f_esqrt(uint32_t x) { return iszero(x) ? 0 : e_sqrt(mant(x), ex(x) - 150); }
static uint32_t f_ersqrt(uint32_t x) { return iszero(x) ? FMAX : e_rsqrt(mant(x), ex(x) - 150); }
static uint32_t f_ercpr(uint32_t x) { return iszero(x) ? ((uint32_t)sgn(x) << 31) | FMAX : e_rcp(sgn(x), mant(x), ex(x) - 150, 24); }

/* ESIN is x + S2 x^3 + S3 x^5 + S4 x^7 + S5 x^9 with no range reduction, summed in that order, each power the one
 * before times x^2. The recorded rows show the form (3pi/2 gives -0.60; a huge x gives a finite result because the
 * powers clamp while the sum does not overflow). A search over single-precision coefficient sets, sum orders, guard-bit
 * counts and multiplication orders leaves these coefficients, with the last unit of S5 and the order of one power
 * product open (S5 = 0x362E9C13 with x^5 = x^4 * x fits the same rows). All 16 rows and the 19 public hardware
 * samples from -5 to 4.5 (the vuESIN test program) match. */
static uint32_t f_sin(uint32_t x) {
    static const uint32_t S[4] = {0xBE2AAAA4u, 0x3C08873Eu, 0xB94FB21Fu, 0x362E9C14u};
    uint32_t x2 = emul(x, x), p = emul(x2, x), r = eadd(x, emul(p, S[0]));
    for (int k = 1; k < 4; k++) { p = emul(p, x2); r = eadd(r, emul(p, S[k])); }
    return r;
}
/* EEXP is 1 / (1 + E1 x + ... + E6 x^6)^4, no range reduction (the recorded rows show the form: a huge input of
 * either sign gives 0), the polynomial summed in that order from the 1, each power the one before times x, then
 * squared twice and divided into 1 (here the unit's quotient fits as floor((1 + 2^-25) / b)). Each row fixes the
 * polynomial's value to the last bit, but seven points do not fix six coefficients: these are one of the many sets
 * that give all 16 rows (fitted; E1 and E2 are the same in almost every set, E5 and E6 are open to about 0.1%). */
static uint32_t f_exp(uint32_t x) {
    static const uint32_t E[6] = {0x3E7FFF8Eu, 0x3D000868u, 0x3B29D8C0u, 0x3933815Cu, 0x36B9FD11u, 0x35368EDFu};
    uint32_t p = x, r = eadd(ONE, emul(p, E[0]));
    for (int k = 1; k < 6; k++) { p = emul(p, x); r = eadd(r, emul(p, E[k])); }
    r = emul(r, r); r = emul(r, r);
    return iszero(r) ? FMAX : e_rcp(0, mant(r), ex(r) - 150, 25);
}

/* EATAN is pi/4 + T1 t + T2 t^3 + ... + T8 t^15 with t = (x - 1) / (x + 1); EATANxy and EATANxz use
 * t = (y - x) / (y + x). The recorded rows show the form: 0 gives 0x33E60000 (pi/4 minus the sum of the coefficients,
 * not 0), a huge x of either sign gives the sum at t = 1, and -1 (or 0/0) gives a huge result because t clamps at the
 * largest number and its powers with it, so no special cases are needed. The rows fit the terms added in order with
 * pi/4 put in before the last one (no coefficient set was found for pi/4 first, and pi/4 last cannot give 0's result).
 * The quotient is the unit's, floor((a + 2^-24) / b). The eight coefficients are fitted: ten values of t do not fix
 * them, so of the sets that give all 48 rows this is the one that stays closest to the true arc tangent over the
 * whole range (within 3.5e-7); other inputs may differ from the console in the last bits. */
static uint32_t e_div(uint32_t a, uint32_t b) {
    int s = sgn(a) ^ sgn(b);
    if (iszero(b)) return ((uint32_t)s << 31) | FMAX;
    if (iszero(a)) return (uint32_t)s << 31;
    return vpack(s, (((mant(a) << 1) + 1) << 38) / mant(b), ex(a) - ex(b) - 39);
}
static uint32_t f_atan(uint32_t n, uint32_t d) {   /* n / d is t */
    static const uint32_t T[8] = {0x3F7FFFF5u, 0xBEAAA62Du, 0x3E4C411Cu, 0xBE0E6D6Bu, 0x3DC57ADEu, 0xBD650517u, 0x3CB3179Au, 0xBB84DB67u};
    uint32_t t = e_div(n, d), t2 = emul(t, t), p = t, r = emul(p, T[0]);
    for (int k = 1; k < 8; k++) {
        p = emul(p, t2);
        if (k == 7) r = eadd(r, 0x3F490FDAu);   /* pi/4 */
        r = eadd(r, emul(p, T[k]));
    }
    return r;
}

/* the checker (vu_jit.c) records the kicks of a block; in its reference run they are not sent */
int g_vu_ref; uint32_t g_vu_kicks[VU_KICK_LOG]; int g_vu_nkicks;
static void xgkick(uint32_t addr) {
    if (g_vu_ref) { if (g_vu_nkicks < VU_KICK_LOG) g_vu_kicks[g_vu_nkicks] = addr; g_vu_nkicks++; if (g_vu_ref == 2) return; }
    gif_path1_kick(addr);
}

static void fdiv_start(Vu *u, uint32_t q, uint32_t flg, int lat) {
    u->q_new = q; u->q_flg = flg; u->q_rdy = u->cyc + lat; u->q_busy = 1;
}

/* The divider and the EFU's length and root instructions, each on its own: lower_exec's cases, and what the
 * recompiler calls for them (vu_jx_lo_fn) instead of going through lower_exec's decoding. */
static __forceinline void lo_div(Vu *u, uint32_t lo) {
    uint32_t a = u->vf[(lo >> 11) & 31][(lo >> 21) & 3], b = u->vf[(lo >> 16) & 31][(lo >> 23) & 3], q, fl = 0;
    if (iszero(b)) { fl = iszero(a) ? 0x10 : 0x20; q = ((uint32_t)(sgn(a) ^ sgn(b)) << 31) | FMAX; }
    else q = iszero(a) ? (uint32_t)(sgn(a) ^ sgn(b)) << 31 : ee_f_div(a, b);
    fdiv_start(u, q, fl, 7);
}
static __forceinline void lo_sqrt(Vu *u, uint32_t lo) {
    uint32_t b = u->vf[(lo >> 16) & 31][(lo >> 23) & 3];
    fdiv_start(u, iszero(b) ? 0 : ee_f_sqrt(f_abs(b)), sgn(b) && !iszero(b) ? 0x10 : 0, 7);
}
static __forceinline void lo_rsqrt(Vu *u, uint32_t lo) {
    uint32_t a = u->vf[(lo >> 11) & 31][(lo >> 21) & 3], b = u->vf[(lo >> 16) & 31][(lo >> 23) & 3], q, fl = 0;
    if (iszero(b)) { fl = iszero(a) ? 0x10 : 0x20; q = ((uint32_t)sgn(a) << 31) | FMAX; }
    else { if (sgn(b)) fl = 0x10; q = iszero(a) ? (uint32_t)sgn(a) << 31 : ee_f_rsqrt_vu(a, f_abs(b)); }
    fdiv_start(u, q, fl, 13);
}
#define LO_FS(lo) (u->vf[((lo) >> 11) & 31])
#define LO_FSF(lo) (u->vf[((lo) >> 11) & 31][((lo) >> 21) & 3])
static __forceinline void lo_esadd(Vu *u, uint32_t lo) { efu_set(u, f_esadd(LO_FS(lo)), 11); }
static __forceinline void lo_ersadd(Vu *u, uint32_t lo) { efu_set(u, f_ersadd(LO_FS(lo)), 18); }
static __forceinline void lo_eleng(Vu *u, uint32_t lo) { efu_set(u, f_eleng(LO_FS(lo)), 18); }
static __forceinline void lo_erleng(Vu *u, uint32_t lo) { efu_set(u, f_erleng(LO_FS(lo)), 24); }
static __forceinline void lo_esqrt(Vu *u, uint32_t lo) { efu_set(u, f_esqrt(f_abs(LO_FSF(lo))), 12); }
static __forceinline void lo_ersqrt(Vu *u, uint32_t lo) { efu_set(u, f_ersqrt(f_abs(LO_FSF(lo))), 18); }
static __forceinline void lo_ercpr(Vu *u, uint32_t lo) { efu_set(u, f_ercpr(LO_FSF(lo)), 12); }

/* the lower op in lo (bit 31 set: special format); returns 1 and sets *tgt when a branch is taken */
static int lower_exec(Vu *u, uint32_t lo, uint32_t *tgt) {
    int unit = u->unit, dest = (lo >> 21) & 15, lm = lmask(dest);
    int ft = (lo >> 16) & 31, fs = (lo >> 11) & 31, fd = (lo >> 6) & 31;
    int it = ft & 15, is = fs & 15, id = fd & 15;
    int32_t imm11 = ((int32_t)(lo << 21)) >> 21;
    uint32_t imm15 = (lo & 0x7FF) | (((lo >> 21) & 15) << 11), imm12 = (lo & 0x7FF) | (((lo >> 21) & 1) << 11);
    uint32_t pcmask = unit ? 0x7FF : 0x1FF;
    uint32_t t[4], v[4];
    int taken = 0;
#define VIW(n, val) do { if (n) u->vi[n] = (uint16_t)(val); } while (0)
#define VFW(n, lmk, val4) do { if (n) for (int l_ = 0; l_ < 4; l_++) if ((lmk) >> l_ & 1) { u->vf[n][l_] = (val4)[l_]; u->vf_rdy[n][l_] = u->cyc + 4; } } while (0)
#define BR(c) do { if (c) { *tgt = (u->pc + 1 + (uint32_t)imm11) & pcmask; taken = 1; } } while (0)
    if (!(lo & 0x80000000u)) {
        switch (lo >> 25) {
        case 0x00: vq_rd(unit, u->vi[is] + imm11, t); VFW(ft, lm, t); break;                      /* LQ */
        case 0x01: vq_wr(unit, u->vi[it] + imm11, lm, u->vf[fs]); break;                          /* SQ: fs = source, ft = base */
        case 0x04: { vq_rd(unit, u->vi[is] + imm11, t); int l = dest & 8 ? 0 : dest & 4 ? 1 : dest & 2 ? 2 : 3; VIW(it, t[l]); break; }   /* ILW */
        case 0x05: for (int l = 0; l < 4; l++) v[l] = u->vi[it]; vq_wr(unit, u->vi[is] + imm11, lm, v); break;   /* ISW */
        case 0x08: VIW(it, u->vi[is] + imm15); break;                                             /* IADDIU */
        case 0x09: VIW(it, u->vi[is] - imm15); break;                                             /* ISUBIU */
        case 0x10: VIW(1, u->clip == (lo & 0xFFFFFF)); break;                                     /* FCEQ */
        case 0x11: u->clip = lo & 0xFFFFFF; break;                                                /* FCSET */
        case 0x12: VIW(1, (u->clip & lo & 0xFFFFFF) != 0); break;                                 /* FCAND */
        case 0x13: VIW(1, ((u->clip | lo) & 0xFFFFFF) == 0xFFFFFF); break;                        /* FCOR */
        case 0x14: VIW(it, (u->status & 0xFFF) == imm12); break;                                  /* FSEQ */
        case 0x15: u->status = (u->status & 0x3F) | (imm12 & 0xFC0); break;                       /* FSSET */
        case 0x16: VIW(it, u->status & imm12); break;                                             /* FSAND */
        case 0x17: VIW(it, (u->status & 0xFFF) | imm12); break;                                   /* FSOR */
        case 0x18: VIW(it, u->mac == u->vi[is]); break;                                           /* FMEQ */
        case 0x1A: VIW(it, u->mac & u->vi[is]); break;                                            /* FMAND */
        case 0x1B: VIW(it, u->mac | u->vi[is]); break;                                            /* FMOR */
        case 0x1C: VIW(it, u->clip & 0xFFF); break;                                               /* FCGET */
        case 0x20: BR(1); break;                                                                  /* B */
        case 0x21: VIW(it, (u->pc + 2) & pcmask); BR(1); break;                                   /* BAL */
        case 0x24: *tgt = u->vi[is] & pcmask; taken = 1; break;                                   /* JR */
        case 0x25: *tgt = u->vi[is] & pcmask; VIW(it, (u->pc + 2) & pcmask); taken = 1; break;    /* JALR (the target is read before the link is written) */
        case 0x28: BR(u->vi[it] == u->vi[is]); break;
        case 0x29: BR(u->vi[it] != u->vi[is]); break;
        case 0x2C: BR((int16_t)u->vi[is] < 0); break;
        case 0x2D: BR((int16_t)u->vi[is] > 0); break;
        case 0x2E: BR((int16_t)u->vi[is] <= 0); break;
        case 0x2F: BR((int16_t)u->vi[is] >= 0); break;
        default: break;
        }
        return taken;
    }
    int sh = (lo >> 6) & 31, c = lo & 3, fsf = (lo >> 21) & 3, ftf = (lo >> 23) & 3;
    switch (lo & 63) {
    case 0x30: VIW(id, u->vi[is] + u->vi[it]); break;                                             /* IADD */
    case 0x31: VIW(id, u->vi[is] - u->vi[it]); break;                                             /* ISUB */
    case 0x32: VIW(it, u->vi[is] + (((int32_t)(lo << 21)) >> 27)); break;                         /* IADDI (imm5 is bits 10:6) */
    case 0x34: VIW(id, u->vi[is] & u->vi[it]); break;                                             /* IAND */
    case 0x35: VIW(id, u->vi[is] | u->vi[it]); break;                                             /* IOR */
    case 0x3C: case 0x3D: case 0x3E: case 0x3F:
        switch ((sh << 2) | c) {
        case 12 << 2 | 0: memcpy(t, u->vf[fs], 16); VFW(ft, lm, t); break;                        /* MOVE */
        case 12 << 2 | 1: for (int l = 0; l < 4; l++) t[l] = u->vf[fs][(l + 1) & 3]; VFW(ft, lm, t); break;   /* MR32 */
        case 13 << 2 | 0: vq_rd(unit, u->vi[is], t); VFW(ft, lm, t); if (is) u->vi[is]++; break;  /* LQI */
        case 13 << 2 | 1: vq_wr(unit, u->vi[it], lm, u->vf[fs]); if (it) u->vi[it]++; break;      /* SQI */
        case 13 << 2 | 2: if (is) u->vi[is]--; vq_rd(unit, u->vi[is], t); VFW(ft, lm, t); break;  /* LQD */
        case 13 << 2 | 3: if (it) u->vi[it]--; vq_wr(unit, u->vi[it], lm, u->vf[fs]); break;      /* SQD */
        case 14 << 2 | 0: lo_div(u, lo); break;                                                   /* DIV */
        case 14 << 2 | 1: lo_sqrt(u, lo); break;                                                  /* SQRT */
        case 14 << 2 | 2: lo_rsqrt(u, lo); break;                                                 /* RSQRT */
        case 14 << 2 | 3: break;                                                                  /* WAITQ (the stall is taken before the pair runs) */
        case 15 << 2 | 0: VIW(it, u->vf[fs][fsf]); break;                                         /* MTIR */
        case 15 << 2 | 1: for (int l = 0; l < 4; l++) t[l] = (uint32_t)(int32_t)(int16_t)u->vi[is]; VFW(ft, lm, t); break;   /* MFIR */
        case 15 << 2 | 2: { vq_rd(unit, u->vi[is], t); int l = dest & 8 ? 0 : dest & 4 ? 1 : dest & 2 ? 2 : 3; VIW(it, t[l]); break; }   /* ILWR */
        case 15 << 2 | 3: for (int l = 0; l < 4; l++) v[l] = u->vi[it]; vq_wr(unit, u->vi[is], lm, v); break;   /* ISWR */
        case 16 << 2 | 0: u->r = rnext(u->r); for (int l = 0; l < 4; l++) t[l] = ONE | u->r; VFW(ft, lm, t); break;   /* RNEXT */
        case 16 << 2 | 1: for (int l = 0; l < 4; l++) t[l] = ONE | u->r; VFW(ft, lm, t); break;    /* RGET */
        case 16 << 2 | 2: u->r = u->vf[fs][fsf] & 0x7FFFFF; break;                                /* RINIT */
        case 16 << 2 | 3: u->r ^= u->vf[fs][fsf] & 0x7FFFFF; break;                               /* RXOR */
        case 25 << 2 | 0: for (int l = 0; l < 4; l++) t[l] = u->p; VFW(ft, lm, t); break;         /* MFP */
        case 26 << 2 | 0: VIW(it, vif_top() & 0x3FF); break;                                      /* XTOP */
        case 26 << 2 | 1: VIW(it, vif_itop(unit) & (unit ? 0x3FF : 0xFF)); break;                 /* XITOP */
        case 27 << 2 | 0: if (unit) xgkick((uint32_t)u->vi[is] << 4); break;                      /* XGKICK */
        case 28 << 2 | 0: lo_esadd(u, lo); break;                                                 /* ESADD */
        case 28 << 2 | 1: lo_ersadd(u, lo); break;                                                /* ERSADD */
        case 28 << 2 | 2: lo_eleng(u, lo); break;                                                 /* ELENG */
        case 28 << 2 | 3: lo_erleng(u, lo); break;                                                /* ERLENG */
        case 29 << 2 | 0: case 29 << 2 | 1: {                                                     /* EATANxy, EATANxz */
            uint32_t x = u->vf[fs][0], y = u->vf[fs][c ? 2 : 1];
            efu_set(u, f_atan(eadd(y, x ^ 0x80000000u), eadd(y, x)), 54); break; }
        case 29 << 2 | 2: {                                                                       /* ESUM */
            const uint32_t *w = u->vf[fs]; g_ov = g_un = 0;
            efu_set(u, eadd(eadd(eadd(w[0], w[1]), w[2]), w[3]), 12); break; }
        case 30 << 2 | 0: lo_esqrt(u, lo); break;                                                 /* ESQRT */
        case 30 << 2 | 1: lo_ersqrt(u, lo); break;                                                /* ERSQRT */
        case 30 << 2 | 2: lo_ercpr(u, lo); break;                                                 /* ERCPR */
        case 30 << 2 | 3: break;                                                                  /* WAITP */
        case 31 << 2 | 0: efu_set(u, f_sin(u->vf[fs][fsf]), 29); break;                           /* ESIN */
        case 31 << 2 | 1: { uint32_t x = u->vf[fs][fsf]; efu_set(u, f_atan(eadd(x, ONE ^ 0x80000000u), eadd(x, ONE)), 54); break; }   /* EATAN */
        case 31 << 2 | 2: efu_set(u, f_exp(u->vf[fs][fsf]), 44); break;               /* EEXP */
        default: break;
        }
        break;
    default: break;
    }
    (void)ftf;
    return taken;
}

/* ------------------------------------------------------------ stalls */
/* What an instruction pair has to wait for: up to four (register, lanes) results and, for the divide and the
 * EFU, the Q or P result. It depends only on the two instruction words, so it is worked out once per
 * micro-memory address and reused while the words there stay the same (the cache entry keeps the words it
 * was made from, so a program upload needs no invalidation). */
typedef VuNeed Need;
static Need g_need[2][2048];
static void need_decode(Need *nd, uint32_t hi, uint32_t lo) {
#define NEED(r, ln) do { if ((r) && (ln)) { nd->reg[nd->n] = (uint8_t)(r); nd->lanes[nd->n] = (uint8_t)(ln); nd->n++; } } while (0)
    int f = hi & 63, dest = (hi >> 21) & 15, lm = lmask(dest), ft = (hi >> 16) & 31, fs = (hi >> 11) & 31;
    int sh = (hi >> 6) & 31, c = f & 3;
    /* upper */
    if (f < 0x1C || f >= 0x3C) {
        if (f < 0x1C) { NEED(fs, lm); NEED(ft, 1 << c); }
        else if (sh == 4 || sh == 5 || (sh == 7 && c != 3) || sh == 8 || sh == 9) NEED(fs, lm);
        else if (sh == 7) { NEED(fs, 7); NEED(ft, 8); }
        else if (sh == 11 && c == 3) { }
        else if (sh == 11 && c == 2) { NEED(fs, 7); NEED(ft, 7); }
        else { NEED(fs, lm); NEED(ft, (sh < 4 || sh == 6) ? 1 << c : lm); }
    } else if (f == 0x2E) { NEED(fs, 7); NEED(ft, 7); }
    else { NEED(fs, lm); if (f >= 0x28) NEED(ft, lm); }
    /* lower */
    if (hi & 0x80000000u) return;   /* the lower word is an immediate */
    int lft = (lo >> 16) & 31, lfs = (lo >> 11) & 31, llm = lmask((lo >> 21) & 15);
    int fsf = (lo >> 21) & 3, ftf = (lo >> 23) & 3;
    if (!(lo & 0x80000000u)) {
        if ((lo >> 25) == 1) NEED(lfs, llm);
        return;
    }
    if ((lo & 0x3C) != 0x3C) return;
    int lsh = (lo >> 6) & 31, lc = lo & 3;
#define QW (nd->qw = 1)
#define PW (nd->pw = 1)
    switch ((lsh << 2) | lc) {
    case 12 << 2 | 0: case 13 << 2 | 1: case 13 << 2 | 3: NEED(lfs, llm); break;
    case 12 << 2 | 1: NEED(lfs, ((llm >> 1) | (llm << 3)) & 15); break;
    case 14 << 2 | 0: case 14 << 2 | 2: NEED(lfs, 1 << fsf); NEED(lft, 1 << ftf); QW; break;
    case 14 << 2 | 1: NEED(lft, 1 << ftf); QW; break;
    case 14 << 2 | 3: QW; break;
    case 15 << 2 | 0: case 16 << 2 | 2: case 16 << 2 | 3: NEED(lfs, 1 << fsf); break;
    case 28 << 2 | 0: case 28 << 2 | 1: case 28 << 2 | 2: case 28 << 2 | 3: case 29 << 2 | 0: case 29 << 2 | 1: NEED(lfs, 7); PW; break;
    case 29 << 2 | 2: NEED(lfs, 15); PW; break;
    case 30 << 2 | 0: case 30 << 2 | 1: case 30 << 2 | 2: case 31 << 2 | 0: case 31 << 2 | 1: case 31 << 2 | 2: NEED(lfs, 1 << fsf); PW; break;
    case 30 << 2 | 3: PW; break;
    default: break;
    }
}
/* the cycle at which the pair's operands are all ready */
static uint64_t pair_need(const Vu *u, const Need *nd) {
    uint64_t t = 0;
    for (int i = 0; i < nd->n; i++)
        for (int l = 0; l < 4; l++) if ((nd->lanes[i] >> l & 1) && u->vf_rdy[nd->reg[i]][l] > t) t = u->vf_rdy[nd->reg[i]][l];
    if (nd->qw && u->q_busy && u->q_rdy > t) t = u->q_rdy;
    if (nd->pw && u->p_busy && u->p_rdy > t) t = u->p_rdy;
    return t;
}

/* ------------------------------------------------------------ running */
static void stop(Vu *u) {
    u->running = 0; u->e_slots = 0; u->br_pending = 0;
    drain(u);
}

static void break_irq(int unit) {
    if (g_vu_ref == 2) return;   /* the checker's reference run */
    ee_intc_raise(1u << (6 + unit)); ee_kernel_intc_irq(6 + unit);
}
static int dt_break(Vu *u, uint32_t hi) {   /* the D and T bits stop the unit when FBRST enables them */
    if ((hi & 0x10000000u) && u->fb_de) { u->dbit = 1; stop(u); break_irq(u->unit); return 1; }
    if ((hi & 0x08000000u) && u->fb_te) { u->tbit = 1; stop(u); break_irq(u->unit); return 1; }
    return 0;
}

static void step(Vu *u) {
    int unit = u->unit;
    uint32_t pcmask = unit ? 0x7FF : 0x1FF;
    const uint32_t *mem = (const uint32_t *)(unit ? g_micro1 : g_micro0);
    uint32_t pc = u->pc & pcmask, lo = mem[pc * 2], hi = mem[pc * 2 + 1];
    Need *nd = &g_need[unit][pc];
    if (!nd->valid || nd->hi != hi || nd->lo != lo) { memset(nd, 0, sizeof *nd); nd->valid = 1; nd->hi = hi; nd->lo = lo; need_decode(nd, hi, lo); }
    uint64_t t = pair_need(u, nd);
    if (t > u->cyc) u->cyc = t;
    pump(u);
    UpRes ur;
    upper_exec(u, hi, &ur);
    uint32_t tgt = 0;
    int taken = (hi & 0x80000000u) ? 0 : lower_exec(u, lo, &tgt);
    upper_commit(u, &ur, u->cyc + 4);
    if (hi & 0x80000000u) u->i = lo;   /* the new I is seen from the next instruction on */
    uint32_t next = (pc + 1) & pcmask;
    if (u->br_pending) { next = u->br_target; u->br_pending = 0; }
    if (taken) { u->br_pending = 1; u->br_target = tgt; }
    u->pc = next;
    u->cyc++;
    if (u->e_slots && --u->e_slots == 0) { stop(u); return; }
    if (hi & 0x40000000u) u->e_slots = 1;
    if (hi & 0x18000000u) dt_break(u, hi);
}

/* ------------------------------------------------------------ for the recompiler (vu_jit.c): its generated code calls these */
void vu_step(Vu *u) { step(u); }
void vu_need_decode(VuNeed *nd, uint32_t hi, uint32_t lo) { memset(nd, 0, sizeof *nd); need_decode(nd, hi, lo); }
void vu_jx_pump(Vu *u, uint64_t cyc) { pump_at(u, cyc); }
void vu_jx_stop(Vu *u) { stop(u); }
int vu_jx_dt(Vu *u, uint32_t hi) { return dt_break(u, hi); }
void vu_jx_up(Vu *u, uint32_t hi) { UpRes r; upper_exec(u, hi, &r); upper_commit(u, &r, u->cyc + 4); }
static UpRes g_jx_tmp;   /* an upper result held back while the lower instruction of its pair reads or writes the same register */
void vu_jx_up_tmp(Vu *u, uint32_t hi) { upper_exec(u, hi, &g_jx_tmp); }
void vu_jx_up_commit(Vu *u) { upper_commit(u, &g_jx_tmp, u->cyc + 4); }
void vu_jx_lo(Vu *u, uint32_t lo) { uint32_t t; lower_exec(u, lo, &t); }
#define JL(name) static void jl_##name(Vu *u, uint32_t lo) { lo_##name(u, lo); }
JL(div) JL(sqrt) JL(rsqrt) JL(esadd) JL(ersadd) JL(eleng) JL(erleng) JL(esqrt) JL(ersqrt) JL(ercpr)
/* a routine (Vu *, uint32_t lo) that does what vu_jx_lo does for this lower instruction, or NULL */
const void *vu_jx_lo_fn(uint32_t lo) {
    if (!(lo & 0x80000000u) || (lo & 0x3C) != 0x3C) return NULL;
    switch ((((lo >> 6) & 31) << 2) | (lo & 3)) {
    case 14 << 2 | 0: return (const void *)jl_div;
    case 14 << 2 | 1: return (const void *)jl_sqrt;
    case 14 << 2 | 2: return (const void *)jl_rsqrt;
    case 28 << 2 | 0: return (const void *)jl_esadd;
    case 28 << 2 | 1: return (const void *)jl_ersadd;
    case 28 << 2 | 2: return (const void *)jl_eleng;
    case 28 << 2 | 3: return (const void *)jl_erleng;
    case 30 << 2 | 0: return (const void *)jl_esqrt;
    case 30 << 2 | 1: return (const void *)jl_ersqrt;
    case 30 << 2 | 2: return (const void *)jl_ercpr;
    default: return NULL;
    }
}
void vu_jx_br(Vu *u, uint32_t lo, uint32_t pc) {
    uint32_t t = 0;
    u->pc = pc;   /* what the branch and link offsets count from */
    if (lower_exec(u, lo, &t)) { u->br_pending = 1; u->br_target = t; }
}

/* ------------------------------------------------------------ FMAC operations on four lanes at once (recompiler)
 * The same results and flags as fadd/fmul/vpack/itof/ftoi above, computed exactly in doubles: a VU float becomes
 * the double of the same value (exponent 255 is an ordinary number, exponent 0 is zero); a product of two 24-bit
 * significands and a sum of two operands at most 27 bits apart (the smaller one first cut to the two guard bits)
 * are exact in a double; the double is cut back to 24 bits by dropping fraction bits (truncation) and its exponent
 * checked against 1..255 for overflow and underflow. No rounding happens anywhere, so the host's rounding mode does
 * not matter. vu_jx_selftest() compares them with the scalar routines. */
#define V4(x) _mm_set1_epi32((int)(x))
static __m128i sel4(__m128i m, __m128i a, __m128i b) { return _mm_or_si128(_mm_and_si128(m, a), _mm_andnot_si128(m, b)); }
static __m128d d_of(__m128i m64) {   /* 64-bit lanes holding a VU magnitude (sign clear) in their low half */
    return _mm_castsi128_pd(_mm_add_epi64(_mm_slli_epi64(m64, 29), _mm_set1_epi64x(896ll << 52)));
}
static __m128d d_lo(__m128i m) { return d_of(_mm_unpacklo_epi32(m, _mm_setzero_si128())); }
static __m128d d_hi(__m128i m) { return d_of(_mm_unpackhi_epi32(m, _mm_setzero_si128())); }
/* positive doubles back to (VU exponent << 23 | 23 fraction bits) as a signed 32-bit value, VU exponent = E - 896 - bias
 * (out of range exponents wrap; the callers tell them apart) */
static __m128i from_d(__m128d lo, __m128d hi, long long bias) {
    __m128i c = _mm_set1_epi64x((896ll + bias) << 52);
    __m128i a = _mm_srli_epi64(_mm_sub_epi64(_mm_castpd_si128(lo), c), 29);
    __m128i b = _mm_srli_epi64(_mm_sub_epi64(_mm_castpd_si128(hi), c), 29);
    return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), _MM_SHUFFLE(2, 0, 2, 0)));
}

static __m128i fmul4(__m128i a, __m128i b, __m128i *ov, __m128i *un) {
    const __m128i ABS = V4(0x7FFFFFFF), EXP = V4(0x7F800000), z0 = _mm_setzero_si128();
    __m128i s = _mm_and_si128(_mm_xor_si128(a, b), V4(0x80000000u));
    __m128i z = _mm_or_si128(_mm_cmpeq_epi32(_mm_and_si128(a, EXP), z0), _mm_cmpeq_epi32(_mm_and_si128(b, EXP), z0));
    __m128i ma = _mm_and_si128(a, ABS), mb = _mm_and_si128(b, ABS);
    __m128i r = from_d(_mm_mul_pd(d_lo(ma), d_lo(mb)), _mm_mul_pd(d_hi(ma), d_hi(mb)), 0);
    /* exponents -125..384: 256 and up wrap to below -126 << 23, 0 and below lie in [-125 << 23, 1 << 23) */
    __m128i o = _mm_cmplt_epi32(r, V4(-126 * (1 << 23)));
    __m128i u = _mm_andnot_si128(o, _mm_cmplt_epi32(r, V4(1 << 23)));
    o = _mm_andnot_si128(z, o); u = _mm_andnot_si128(z, u);
    *ov = o; *un = u;
    return _mm_or_si128(s, _mm_or_si128(_mm_and_si128(o, ABS), _mm_andnot_si128(_mm_or_si128(_mm_or_si128(o, u), z), r)));
}

static __m128i fadd4(__m128i a, __m128i b, __m128i *ov, __m128i *un) {
    const __m128i ABS = V4(0x7FFFFFFF), EXP = V4(0x7F800000), SIGN = V4(0x80000000u), z0 = _mm_setzero_si128();
    __m128i za = _mm_cmpeq_epi32(_mm_and_si128(a, EXP), z0), zb = _mm_cmpeq_epi32(_mm_and_si128(b, EXP), z0);
    __m128i ma = _mm_and_si128(a, ABS), mb = _mm_and_si128(b, ABS);
    __m128i sw = _mm_cmplt_epi32(ma, mb);   /* the larger magnitude goes first */
    __m128i big = sel4(sw, b, a), sml = sel4(sw, a, b), mbig = sel4(sw, mb, ma), msml = sel4(sw, ma, mb);
    /* the smaller operand keeps two bits below the larger one's last: drop its k = exponent difference - 2 lowest bits */
    __m128i k = _mm_sub_epi32(_mm_sub_epi32(_mm_srli_epi32(mbig, 23), _mm_srli_epi32(msml, 23)), V4(2));
    __m128i kill = _mm_cmpgt_epi32(k, V4(23));
    __m128i kc = _mm_andnot_si128(_mm_or_si128(_mm_cmplt_epi32(k, z0), kill), k);
    __m128i p2 = _mm_cvttps_epi32(_mm_castsi128_ps(_mm_slli_epi32(_mm_add_epi32(kc, V4(127)), 23)));   /* 2^kc */
    msml = _mm_and_si128(msml, _mm_andnot_si128(kill, _mm_sub_epi32(z0, p2)));
    __m128i zs = _mm_cmpeq_epi32(_mm_and_si128(msml, EXP), z0);
    __m128i neg = _mm_and_si128(_mm_xor_si128(big, sml), SIGN);   /* opposite signs: subtract */
    __m128d slo = _mm_castsi128_pd(_mm_xor_si128(_mm_andnot_si128(_mm_unpacklo_epi32(zs, zs), _mm_castpd_si128(d_lo(msml))), _mm_unpacklo_epi32(z0, neg)));
    __m128d shi = _mm_castsi128_pd(_mm_xor_si128(_mm_andnot_si128(_mm_unpackhi_epi32(zs, zs), _mm_castpd_si128(d_hi(msml))), _mm_unpackhi_epi32(z0, neg)));
    __m128d dlo = _mm_add_pd(d_lo(mbig), slo), dhi = _mm_add_pd(d_hi(mbig), shi);
    __m128i dz = _mm_castps_si128(_mm_shuffle_ps(_mm_castpd_ps(_mm_cmpeq_pd(dlo, _mm_setzero_pd())), _mm_castpd_ps(_mm_cmpeq_pd(dhi, _mm_setzero_pd())), _MM_SHUFFLE(2, 0, 2, 0)));
    __m128i r = from_d(dlo, dhi, 0);
    /* exponents -24..256: 256 wraps to below -(1 << 30), 0 and below lie in [-24 << 23, 1 << 23) */
    __m128i o = _mm_cmplt_epi32(r, V4(-(1 << 30)));
    __m128i u = _mm_andnot_si128(o, _mm_cmplt_epi32(r, V4(1 << 23)));
    __m128i res = _mm_or_si128(_mm_and_si128(big, SIGN), _mm_or_si128(_mm_and_si128(o, ABS), _mm_andnot_si128(_mm_or_si128(o, u), r)));
    res = _mm_andnot_si128(dz, res);   /* an exact zero is +0 */
    res = sel4(za, b, res);
    res = sel4(zb, a, res);
    res = sel4(_mm_and_si128(za, zb), _mm_and_si128(_mm_and_si128(a, b), SIGN), res);
    __m128i plain = _mm_or_si128(_mm_or_si128(za, zb), dz);
    *ov = _mm_andnot_si128(plain, o); *un = _mm_andnot_si128(plain, u);
    return res;
}

static __m128i itof4(__m128i v, int n) {
    const __m128i z0 = _mm_setzero_si128();
    const __m128d ABSD = _mm_castsi128_pd(_mm_set1_epi64x(0x7FFFFFFFFFFFFFFFll));
    __m128d lo = _mm_and_pd(_mm_cvtepi32_pd(v), ABSD), hi = _mm_and_pd(_mm_cvtepi32_pd(_mm_shuffle_epi32(v, _MM_SHUFFLE(3, 2, 3, 2))), ABSD);
    __m128i r = _mm_or_si128(_mm_and_si128(v, V4(0x80000000u)), from_d(lo, hi, n));
    return _mm_andnot_si128(_mm_cmpeq_epi32(v, z0), r);
}
static __m128i ftoi4(__m128i x, int n) {
    const __m128i z0 = _mm_setzero_si128();
    __m128i m = _mm_and_si128(x, V4(0x7FFFFFFF)), sg = _mm_and_si128(x, V4(0x80000000u));
    __m128d sc = _mm_set1_pd(n == 0 ? 1.0 : n == 4 ? 16.0 : n == 12 ? 4096.0 : 32768.0);   /* 2^n, n = 0, 4, 12, 15 */
    __m128d lo = _mm_xor_pd(_mm_mul_pd(d_lo(m), sc), _mm_castsi128_pd(_mm_unpacklo_epi32(z0, sg)));
    __m128d hi = _mm_xor_pd(_mm_mul_pd(d_hi(m), sc), _mm_castsi128_pd(_mm_unpackhi_epi32(z0, sg)));
    __m128i r = _mm_unpacklo_epi64(_mm_cvttpd_epi32(lo), _mm_cvttpd_epi32(hi));   /* out of range gives 0x80000000 */
    r = sel4(_mm_andnot_si128(_mm_cmplt_epi32(x, z0), _mm_cmpeq_epi32(r, V4(0x80000000u))), V4(0x7FFFFFFF), r);
    return _mm_andnot_si128(_mm_cmpeq_epi32(_mm_and_si128(x, V4(0x7F800000)), z0), r);
}

static const uint8_t g_rev4[16] = { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 };   /* lane l (x = 0) to MAC bit 3 - l */
static uint32_t mac4(__m128i r, __m128i ov, __m128i un, int lm) {
    __m128i z = _mm_cmpeq_epi32(_mm_and_si128(r, V4(0x7FFFFFFF)), _mm_setzero_si128());
    int Z = _mm_movemask_ps(_mm_castsi128_ps(z)) & lm, S = _mm_movemask_ps(_mm_castsi128_ps(r)) & lm;
    int U = _mm_movemask_ps(_mm_castsi128_ps(_mm_and_si128(un, z))) & lm, O = _mm_movemask_ps(_mm_castsi128_ps(ov)) & lm;
    return g_rev4[Z] | (uint32_t)g_rev4[S] << 4 | (uint32_t)g_rev4[U] << 8 | (uint32_t)g_rev4[O] << 12;
}
static void commit4(Vu *u, __m128i r, int lm, int fd, int toacc) {   /* upper_commit's register part */
    static const int32_t lmv[16][4] = { {0,0,0,0}, {-1,0,0,0}, {0,-1,0,0}, {-1,-1,0,0}, {0,0,-1,0}, {-1,0,-1,0}, {0,-1,-1,0}, {-1,-1,-1,0},
        {0,0,0,-1}, {-1,0,0,-1}, {0,-1,0,-1}, {-1,-1,0,-1}, {0,0,-1,-1}, {-1,0,-1,-1}, {0,-1,-1,-1}, {-1,-1,-1,-1} };
    uint32_t *d = toacc ? u->acc : fd ? u->vf[fd] : NULL;
    if (!d) return;
    __m128i m = _mm_loadu_si128((const __m128i *)lmv[lm]);
    _mm_storeu_si128((__m128i *)d, sel4(m, r, _mm_loadu_si128((const __m128i *)d)));
    if (!toacc) { uint64_t rdy = u->cyc + 4; for (int l = 0; l < 4; l++) if (lm >> l & 1) u->vf_rdy[fd][l] = rdy; }
}

enum { SRC_BC = US_BC, SRC_I = US_I, SRC_Q = US_Q, SRC_FT = US_FT };
static __forceinline void fmac4(Vu *u, uint32_t hi, int kind, int toacc, int src) {
    const __m128i SIGN = V4(0x80000000u);
    int lm = lmask((hi >> 21) & 15), ft = (hi >> 16) & 31, fs = (hi >> 11) & 31, fd = (hi >> 6) & 31;
    __m128i a = _mm_loadu_si128((const __m128i *)u->vf[fs]);
    __m128i b = src == SRC_FT ? _mm_loadu_si128((const __m128i *)u->vf[ft]) : V4(src == SRC_BC ? u->vf[ft][hi & 3] : src == SRC_I ? u->i : u->q);
    __m128i r, ov, un;
    if (kind == K_MAX || kind == K_MINI) {
        __m128i ka = _mm_xor_si128(a, _mm_srli_epi32(_mm_srai_epi32(a, 31), 1)), kb = _mm_xor_si128(b, _mm_srli_epi32(_mm_srai_epi32(b, 31), 1));
        commit4(u, sel4(kind == K_MAX ? _mm_cmpgt_epi32(ka, kb) : _mm_cmplt_epi32(ka, kb), a, b), lm, fd, toacc);
        return;
    }
    if (kind == K_ADD) r = fadd4(a, b, &ov, &un);
    else if (kind == K_SUB) r = fadd4(a, _mm_xor_si128(b, SIGN), &ov, &un);
    else if (kind == K_MUL) r = fmul4(a, b, &ov, &un);
    else {   /* MADD, MSUB: the add is skipped in a lane whose product overflowed (MSUB then flips its sign) */
        __m128i o2, u2, m = fmul4(a, b, &ov, &un);
        if (kind == K_MSUB) m = _mm_xor_si128(m, SIGN);
        __m128i s = fadd4(_mm_loadu_si128((const __m128i *)u->acc), m, &o2, &u2);
        r = sel4(ov, m, s);
        un = _mm_or_si128(un, _mm_andnot_si128(ov, u2));
        ov = _mm_or_si128(ov, o2);
    }
    uint32_t mac = mac4(r, ov, un, lm);
    commit4(u, r, lm, fd, toacc);
    pend_add(u, 1, mac, 0, u->cyc + 4);
}
#define FM1(K, A, S) static void fm_##K##_##A##_##S(Vu *u, uint32_t hi) { fmac4(u, hi, K, A, S); }
#define FM4(K, A) FM1(K, A, SRC_BC) FM1(K, A, SRC_I) FM1(K, A, SRC_Q) FM1(K, A, SRC_FT)
#define FM8(K) FM4(K, 0) FM4(K, 1)
FM8(K_ADD) FM8(K_SUB) FM8(K_MUL) FM8(K_MADD) FM8(K_MSUB) FM8(K_MAX) FM8(K_MINI)
#define FMP4(K, A) { fm_##K##_##A##_SRC_BC, fm_##K##_##A##_SRC_I, fm_##K##_##A##_SRC_Q, fm_##K##_##A##_SRC_FT }
#define FMP8(K) { FMP4(K, 0), FMP4(K, 1) }
typedef void (*UpFn)(Vu *u, uint32_t hi);
static const UpFn g_fm[7][2][4] = { FMP8(K_ADD), FMP8(K_SUB), FMP8(K_MUL), FMP8(K_MADD), FMP8(K_MSUB), FMP8(K_MAX), FMP8(K_MINI) };

static const int g_itof_n[4] = { 0, 4, 12, 15 };
static void fm_itof(Vu *u, uint32_t hi) {   /* ITOF/FTOI write ft and leave the flags alone */
    int lm = lmask((hi >> 21) & 15), ft = (hi >> 16) & 31, fs = (hi >> 11) & 31;
    commit4(u, itof4(_mm_loadu_si128((const __m128i *)u->vf[fs]), g_itof_n[hi & 3]), lm, ft, 0);
}
static void fm_ftoi(Vu *u, uint32_t hi) {
    int lm = lmask((hi >> 21) & 15), ft = (hi >> 16) & 31, fs = (hi >> 11) & 31;
    commit4(u, ftoi4(_mm_loadu_si128((const __m128i *)u->vf[fs]), g_itof_n[hi & 3]), lm, ft, 0);
}

/* an upper instruction as a four-lane operation (decoded as upper_exec does): UK_* (vu.h, the same numbers as K_*),
 * with *toacc and *src (SRC_*; for ITOF/FTOI the index of n); -1 for the rest (OPMULA, OPMSUB, ABS, CLIP, NOP, unused codes) */
int vu_jx_up_decode(uint32_t hi, int *toacc, int *src) {
    static const uint8_t k[7] = { K_ADD, K_SUB, K_MADD, K_MSUB, K_MAX, K_MINI, K_MUL };
    static const uint8_t tk[0x14] = { K_MUL, K_MAX, K_MUL, K_MINI, K_ADD, K_MADD, K_ADD, K_MADD, K_SUB, K_MSUB, K_SUB, K_MSUB,
                                       K_ADD, K_MADD, K_MUL, K_MAX, K_SUB, K_MSUB, 0, K_MINI };
    static const uint8_t ts[0x14] = { SRC_Q, SRC_I, SRC_I, SRC_I, SRC_Q, SRC_Q, SRC_I, SRC_I, SRC_Q, SRC_Q, SRC_I, SRC_I,
                                       SRC_FT, SRC_FT, SRC_FT, SRC_FT, SRC_FT, SRC_FT, 0, SRC_FT };
    int f = hi & 63, sh = (hi >> 6) & 31, c = f & 3;
    *toacc = 0; *src = SRC_BC;
    if (f < 0x1C) return k[f >> 2];
    if (f < 0x30) { if (f == 0x2E) return -1; *src = ts[f - 0x1C]; return tk[f - 0x1C]; }
    *toacc = 1;
    switch (sh) {
    case 0: return K_ADD;
    case 1: return K_SUB;
    case 2: return K_MADD;
    case 3: return K_MSUB;
    case 4: case 5: *toacc = 0; *src = c; return sh == 4 ? UK_ITOF : UK_FTOI;
    case 6: return K_MUL;
    case 7: if (c == 1 || c == 3) return -1; *src = c == 0 ? SRC_Q : SRC_I; return K_MUL;
    case 8: *src = c & 2 ? SRC_I : SRC_Q; return c & 1 ? K_MADD : K_ADD;
    case 9: *src = c & 2 ? SRC_I : SRC_Q; return c & 1 ? K_MSUB : K_SUB;
    case 10: *src = SRC_FT; return c < 3 ? (c == 0 ? K_ADD : c == 1 ? K_MADD : K_MUL) : -1;
    case 11: *src = SRC_FT; return c < 2 ? (c == 0 ? K_SUB : K_MSUB) : -1;
    default: return -1;
    }
}
/* the four-lane routine (Vu *, uint32_t hi) for an upper instruction, or NULL */
const void *vu_jx_up_fn(uint32_t hi) {
    int toacc, src, kind = vu_jx_up_decode(hi, &toacc, &src);
    if (kind < 0) return NULL;
    if (kind == UK_ITOF) return (const void *)fm_itof;
    if (kind == UK_FTOI) return (const void *)fm_ftoi;
    return (const void *)g_fm[kind][toacc][src];
}
/* Macro mode: vu_macro_upper's steps around each of those routines (the due results landed, the operation with the
 * cycle count 4 lower, everything landed), one routine per form, so that the EE recompiler calls the form itself:
 * no decoding per call, and each call site has one target. */
#define MM_RUN(CALL) Vu *u = &g_vu[0]; pump(u); u->cyc -= 4; CALL; u->cyc += 4; drain(u);
#define MM1(K, A, S) static void mm_##K##_##A##_##S(uint32_t op) { MM_RUN(fmac4(u, op, K, A, S)) }
#define MM4(K, A) MM1(K, A, SRC_BC) MM1(K, A, SRC_I) MM1(K, A, SRC_Q) MM1(K, A, SRC_FT)
#define MM8(K) MM4(K, 0) MM4(K, 1)
MM8(K_ADD) MM8(K_SUB) MM8(K_MUL) MM8(K_MADD) MM8(K_MSUB) MM8(K_MAX) MM8(K_MINI)
static void mm_itof(uint32_t op) { MM_RUN(fm_itof(u, op)) }
static void mm_ftoi(uint32_t op) { MM_RUN(fm_ftoi(u, op)) }
#define MMP4(K, A) { mm_##K##_##A##_SRC_BC, mm_##K##_##A##_SRC_I, mm_##K##_##A##_SRC_Q, mm_##K##_##A##_SRC_FT }
#define MMP8(K) { MMP4(K, 0), MMP4(K, 1) }
typedef void (*MacroFn)(uint32_t op);
static const MacroFn g_mm[7][2][4] = { MMP8(K_ADD), MMP8(K_SUB), MMP8(K_MUL), MMP8(K_MADD), MMP8(K_MSUB), MMP8(K_MAX), MMP8(K_MINI) };
/* a routine (uint32_t op) that does what vu_macro_upper(op) does for this COP2 operation (op masked to its low 25
 * bits), or NULL: the rest, the interpreter's FMAC routines (PCX_VU_INTERP) and the checker go through vu_macro_upper */
const void *vu_macro_fn(uint32_t op) {
    int toacc, src, kind = vu_jx_up_decode(op, &toacc, &src);
    if (!g_vu_jit || g_vu_check || kind < 0) return NULL;
    if (kind == UK_ITOF) return (const void *)mm_itof;
    if (kind == UK_FTOI) return (const void *)mm_ftoi;
    return (const void *)g_mm[kind][toacc][src];
}
/* an upper instruction whose result is held back (recompiler): the flags go on their way now, the four lanes to out */
void vu_jx_up_stash(Vu *u, uint32_t hi, uint32_t *out) {
    UpRes r;
    upper_exec(u, hi, &r);
    if (r.mac_upd) pend_add(u, 1, r.mac, 0, u->cyc + 4);
    if (r.clip_upd) pend_add(u, 2, 0, r.clip, u->cyc + 4);
    memcpy(out, r.v, 16);
}

/* PCX_VU_CHECK=1: the four-lane routines against the scalar ones on random and edge-case operands */
static uint32_t st_rand(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return (uint32_t)(*s >> 16); }
static uint32_t st_float(uint64_t *s) {
    static const int ex[] = { 0, 1, 2, 3, 24, 25, 26, 100, 126, 127, 128, 129, 150, 230, 252, 253, 254, 255 };
    uint32_t r = st_rand(s), e = (r & 3) ? (uint32_t)ex[st_rand(s) % (sizeof ex / sizeof ex[0])] : (st_rand(s) & 255);
    uint32_t m = st_rand(s) & 0x7FFFFF;
    switch (st_rand(s) & 7) { case 0: m = 0; break; case 1: m = 0x7FFFFF; break; case 2: m &= 0x7FFF00; break; default: break; }
    return (r & 0x80000000u) | (e << 23) | m;
}
void vu_jx_selftest(void) {
    uint64_t s = 0x9E3779B97F4A7C15ull;
    long bad = 0, n = 0;
    for (int it = 0; it < 4000000; it++) {
        uint32_t a[4], b[4], r[4], ov[4], un[4];
        for (int l = 0; l < 4; l++) {
            a[l] = st_float(&s); b[l] = st_float(&s);
            if (st_rand(&s) & 1) b[l] = (b[l] & 0x807FFFFFu) | ((uint32_t)((int)((a[l] >> 23) & 255) - (int)(st_rand(&s) % 32) + 3) & 255) << 23;   /* close exponents */
        }
        __m128i A = _mm_loadu_si128((const __m128i *)a), B = _mm_loadu_si128((const __m128i *)b), O, U;
        for (int op = 0; op < 4; op++) {
            int nn = g_itof_n[it & 3];
            __m128i R = op == 0 ? fadd4(A, B, &O, &U) : op == 1 ? fmul4(A, B, &O, &U) : op == 2 ? itof4(A, nn) : ftoi4(A, nn);
            if (op >= 2) O = U = _mm_setzero_si128();
            _mm_storeu_si128((__m128i *)r, R); _mm_storeu_si128((__m128i *)ov, O); _mm_storeu_si128((__m128i *)un, U);
            for (int l = 0; l < 4; l++) {
                g_ov = g_un = 0;
                uint32_t want = op == 0 ? fadd(a[l], b[l]) : op == 1 ? fmul(a[l], b[l]) : op == 2 ? itof((int32_t)a[l], nn) : ftoi(a[l], nn);
                if (op >= 2) g_ov = g_un = 0;
                n++;
                if (r[l] != want || (ov[l] != 0) != (g_ov != 0) || (un[l] != 0) != (g_un != 0)) {
                    if (++bad <= 20) LOG("vu selftest: op %d a %08X b %08X n %d: got %08X o%d u%d, want %08X o%d u%d",
                                         op, a[l], b[l], nn, r[l], ov[l] != 0, un[l] != 0, want, g_ov, g_un);
                }
            }
        }
    }
    LOG("vu selftest: %ld of %ld four-lane results differ from the scalar routines", bad, n);
}

void vu_reset(void) {
    vu_jit_reset();
    memset(g_micro0, 0, sizeof g_micro0); memset(g_data0, 0, sizeof g_data0);
    memset(g_micro1, 0, sizeof g_micro1); memset(g_data1, 0, sizeof g_data1);
    memset(g_vu, 0, sizeof g_vu);
    for (int i = 0; i < 2; i++) { g_vu[i].unit = i; g_vu[i].vf[0][3] = ONE; }
    g_v0_fresh = 1; g_v0_given = 0;
}
uint8_t *vu_micro_mem(int unit) { vu_jit_dirty(unit); return unit ? g_micro1 : g_micro0; }   /* the caller writes it */
uint8_t *vu_data_mem(int unit) { return unit ? g_data1 : g_data0; }
const uint32_t *vu_micro_words(int unit) { return (const uint32_t *)(unit ? g_micro1 : g_micro0); }   /* read only */

uint8_t *vu_ee_ptr(uint32_t off, uint32_t len) {
    uint8_t *base; uint32_t size, o = off & 0x3FFF;
    switch ((off >> 14) & 3) {
    case 0: vu0_sync(); base = g_micro0; size = VU0_MEM_SIZE; o &= VU0_MEM_SIZE - 1; vu_jit_dirty(0); break;   /* VU0's memories repeat every 4 KB */
    case 1: vu0_sync(); base = g_data0; size = VU0_MEM_SIZE; o &= VU0_MEM_SIZE - 1; break;   /* (VU0 runs up to now first) */
    case 2: base = g_micro1; size = VU1_MEM_SIZE; vu_jit_dirty(1); break;   /* (a read marks the code as changed too) */
    default: base = g_data1; size = VU1_MEM_SIZE; break;
    }
    return o + len <= size ? base + o : NULL;
}

void vu_start(int unit, int addr) {
    Vu *u = &g_vu[unit & 1];
    if (!(unit & 1)) vu0_sync();   /* the program gets no credit for EE time before it started */
    drain(u);
    if (addr >= 0) u->pc = ((uint32_t)addr >> 3) & (unit ? 0x7FF : 0x1FF);
    u->running = 1; u->e_slots = 0; u->br_pending = 0; u->dbit = u->tbit = 0; u->bud = 0;
}
/* VU0 runs alongside the EE, at the EE clock (ps2tek: both at 294.912 MHz), one VU cycle per EE cycle. On the
 * console a program started by VCALLMS runs while the EE goes on, and the EE may read its results with a transfer
 * that does not interlock (no I bit), or poll it with BC2x or VPU-STAT. Here the EE runs a sub-step of the frame loop
 * at a time, so every EE look at VU0 (COP2, LQC2/SQC2, BC2x, VPU-STAT, the VU0 memory window) first runs VU0 for the
 * EE cycles since the last look (vu0_sync); vu_run at the end of the sub-step gives it whatever of the sub-step it
 * has not had yet (all of it when the EE was idle). When the EE waits for VU0 (the interlock) VU0 runs ahead of
 * it and the EE's clock does not move (assumed: the stall costs the EE no time); the cycles run ahead are repaid
 * from VU0's later budget. */
static void vu0_give(int64_t ee_cycles) {
    Vu *u = &g_vu[0];
    if (!u->running || g_v0_busy) return;
    g_v0_busy = 1;
    u->bud += ee_cycles;
    while (u->running && u->bud > 0) {
        uint64_t c0 = u->cyc;
        /* a recompiled block runs from a clean pair boundary and stops where the budget runs out, as step() would */
        if (!g_vu_jit || u->br_pending || u->e_slots || !vu_jit_run(u, c0 + (uint64_t)u->bud, 0x7FFFFFFF)) step(u);
        u->bud -= (int64_t)(u->cyc - c0);
    }
    g_v0_busy = 0;
}
void vu0_sync(void) {
    if (g_v0_busy) return;
    if (g_v0_fresh) { g_v0_fresh = 0; g_v0_mark = g_ee.cycles; return; }
    if (g_ee.cycles <= g_v0_mark) { g_v0_mark = g_ee.cycles; return; }
    int64_t d = (int64_t)(g_ee.cycles - g_v0_mark);
    g_v0_mark = g_ee.cycles;
    g_v0_given += d;
    vu0_give(d);
}
int vu_running(int unit) {
    if (!(unit & 1)) vu0_sync();
    return g_vu[unit & 1].running;
}

void vu_run(int ee_cycles) {
    vu0_sync();
    if (g_v0_given < ee_cycles) vu0_give(ee_cycles - g_v0_given);
    g_v0_given = 0;
    Vu *u = &g_vu[1];
    if (!u->running) return;
    u->bud += ee_cycles / 2;   /* a VU1 instruction pair takes two of the EE-side cycles counted here */
    while (u->running && u->bud > 0) {
        uint64_t c0 = u->cyc;
        if (!g_vu_jit || u->br_pending || u->e_slots || !vu_jit_run(u, c0 + (uint64_t)u->bud, 0x7FFFFFFF)) step(u);
        u->bud -= (int64_t)(u->cyc - c0);
    }
}

/* the interlock: the EE waits until VU0's program has ended (m = 0), or has run a pair with the M bit (m = 1:
 * QMTC2.I and CTC2.I, ps2tek: the M bit "ends interlock on a single QMTC2.I/CTC2.I instruction"); VU0 has been
 * brought up to the EE's cycle first (vu0_sync) */
static void vu0_wait_for(int m) {
    Vu *u = &g_vu[0];
    const uint32_t *mem = (const uint32_t *)g_micro0;
    uint64_t c0 = u->cyc;
    g_v0_busy = 1;
    for (int n = 0; u->running && n < (1 << 22); ) {
        int k = 0;
        if (m) {   /* pair by pair, to see the M bit */
            uint32_t hi = mem[(u->pc & 0x1FF) * 2 + 1];
            step(u);
            if (hi & 0x20000000u) break;
            n++;
            continue;
        }
        if (g_vu_jit && !u->br_pending && !u->e_slots && n <= (1 << 22) - VU_JIT_MAXLEN) k = vu_jit_run(u, UINT64_MAX, (uint32_t)((1 << 22) - n));
        if (!k) { step(u); k = 1; }
        n += k;
    }
    g_v0_busy = 0;
    if (u->running && !m) { stop(u); LOG("vu: VU0 program did not end"); }
    else if (u->running) u->bud -= (int64_t)(u->cyc - c0);   /* ran ahead of the EE */
}
void vu0_wait(void) { vu0_wait_for(0); }
void vu0_wait_m(void) { vu0_wait_for(1); }

/* ------------------------------------------------------------ macro mode and control registers */
/* With the recompiler on, the FMAC operations use its four-lane routines (the same results, vu_jx_selftest), which
 * date their results cycle + 4 as in micro mode: run with the cycle count 4 lower, so they land at the cycle itself
 * (exact in unsigned arithmetic). PCX_VU_CHECK=1 compares every one with upper_exec. */
static void macro_check(Vu *u, uint32_t op, void (*fn)(Vu *, uint32_t)) {
    static Vu ref;
    static long bad;
    UpRes ur;
    ref = *u;
    upper_exec(&ref, op, &ur);
    upper_commit(&ref, &ur, ref.cyc);
    u->cyc -= 4; fn(u, op); u->cyc += 4;
    if (memcmp(&ref, u, sizeof ref) && ++bad <= 20) LOG("vu check: macro op %08X differs from upper_exec", op);
}
void vu_macro_upper(uint32_t op) {
    Vu *u = &g_vu[0];
    pump(u);
    op &= 0x01FFFFFFu;
    void (*fn)(Vu *, uint32_t) = g_vu_jit ? (void (*)(Vu *, uint32_t))vu_jx_up_fn(op) : NULL;
    if (fn && g_vu_check) macro_check(u, op, fn);
    else if (fn) { u->cyc -= 4; fn(u, op); u->cyc += 4; }
    else { UpRes ur; upper_exec(u, op, &ur); upper_commit(u, &ur, u->cyc); }
    drain(u);
}
void vu_macro_lower(uint32_t op) {
    Vu *u = &g_vu[0];
    uint32_t tgt;
    pump(u);
    lower_exec(u, (op & 0x01FFFFFFu) | 0x80000000u, &tgt);
    drain(u);
}

static uint32_t vpu_stat(void) {
    uint32_t s = 0;
    for (int i = 0; i < 2; i++) s |= ((g_vu[i].running ? 1u : 0) | (g_vu[i].dbit ? 2u : 0) | (g_vu[i].tbit ? 4u : 0)) << (8 * i);
    return s;
}
uint32_t vu0_cfc(int n) {
    Vu *u = &g_vu[0];
    pump(u);
    switch (n & 31) {
    case 16: return u->status; case 17: return u->mac; case 18: return u->clip;
    case 19: return 0x2E30; case 20: return u->r; case 21: return u->i; case 22: return u->q;
    case 24: return 0xC0C;
    case 26: return u->pc; case 27: return u->cmsar;
    case 29: return vpu_stat(); case 31: return g_vu[1].cmsar;
    default: return n > 0 && n < 16 ? u->vi[n] : 0;
    }
}
void vu0_ctc(int n, uint32_t v) {
    Vu *u = &g_vu[0];
    switch (n & 31) {
    case 16: u->status = (u->status & 0x3F) | (v & 0xFC0); break;
    case 18: u->clip = v & 0xFFFFFF; break;
    case 20: u->r = v & 0x7FFFFF; break;
    case 21: u->i = v; break;
    case 22: u->q = v; break;
    case 27: u->cmsar = v & 0xFFFF; break;
    case 28:   /* FBRST: force break and reset of each unit, debug and trap break enables */
        for (int i = 0; i < 2; i++) {
            Vu *w = &g_vu[i];
            uint32_t b = v >> (8 * i);
            w->fb_de = (b >> 2) & 1; w->fb_te = (b >> 3) & 1;
            if (b & 3) { w->running = 0; w->e_slots = 0; w->br_pending = 0; if (b & 2) { w->pq_n = 0; w->q_busy = w->p_busy = 0; } }
        }
        break;
    case 31: g_vu[1].cmsar = v & 0xFFFF; vu_start(1, (int)((v & 0xFFFF) << 3)); break;
    default: if (n > 0 && n < 16) u->vi[n] = (uint16_t)v; break;
    }
}

/* save states: micro and data memory, both units' registers and pipelines (Vu is plain data). The recompiler's
 * blocks are dropped after a load (vu_jit_reset); the stall table keeps the words it was made from, so it needs
 * nothing. */
void vu_state(StIO *s) {
    ST(s, g_micro0); ST(s, g_data0); ST(s, g_micro1); ST(s, g_data1);
    ST(s, g_vu); ST(s, g_jx_tmp);
    if (st_loading(s)) { vu_jit_reset(); g_v0_fresh = 1; g_v0_given = 0; }
}
