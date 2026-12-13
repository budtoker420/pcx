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

/* the EE FPU's divide and square root are shared (round to nearest; ee_fpu.c) */
uint32_t ee_f_div(uint32_t a, uint32_t b);
uint32_t ee_f_sqrt(uint32_t b);
uint32_t ee_f_rsqrt(uint32_t a, uint32_t b);

static uint8_t g_micro0[VU0_MEM_SIZE], g_data0[VU0_MEM_SIZE];
static uint8_t g_micro1[VU1_MEM_SIZE], g_data1[VU1_MEM_SIZE];
Vu g_vu[2];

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
static uint32_t fadd(uint32_t a, uint32_t b) {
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
    uint64_t m1 = ma << 2, m2 = mb << 2;   /* two guard bits: a smaller operand 5 or more steps down vanishes */
    if (d >= 64) m2 = 0; else if (d) m2 >>= d;
    uint64_t m;
    if (sa == sb) m = m1 + m2;
    else { m = m1 - m2; if (!m) return 0; }
    return vpack(sa, m, ea - 150 - 2);
}
static uint32_t fsub(uint32_t a, uint32_t b) { return fadd(a, b ^ 0x80000000u); }
static uint32_t fmul(uint32_t a, uint32_t b) {
    int s = sgn(a) ^ sgn(b);
    if (iszero(a) || iszero(b)) return (uint32_t)s << 31;
    return vpack(s, mant(a) * mant(b), ex(a) + ex(b) - 300);
}
static int64_t fkey(uint32_t x) { int64_t m = x & 0x7FFFFFFF; return sgn(x) ? -m - 1 : m; }
static double fval(uint32_t x) {
    if (iszero(x)) return 0.0;
    double v = ldexp((double)mant(x), ex(x) - 150);
    return sgn(x) ? -v : v;
}
static uint32_t fromd(double d) {   /* a double as a VU float, truncated; used by the EFU's transcendental functions */
    if (d == 0 || d != d) return 0;
    int s = d < 0; if (s) d = -d;
    int e; double m = frexp(d, &e);   /* d = m * 2^e, m in [0.5, 1) */
    if (e + 126 >= 256) return ((uint32_t)s << 31) | FMAX;
    if (e + 126 <= 0) return (uint32_t)s << 31;
    return ((uint32_t)s << 31) | ((uint32_t)(e + 126) << 23) | ((uint32_t)(m * 16777216.0) & 0x7FFFFF);
}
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
static void apply_mac(Vu *u, uint32_t mac) {
    u->mac = mac & 0xFFFF;
    uint32_t any = 0;   /* Z, S, U, O: any lane set */
    any |= (mac & 0x000F) ? 1u : 0; any |= (mac & 0x00F0) ? 2u : 0;
    any |= (mac & 0x0F00) ? 4u : 0; any |= (mac & 0xF000) ? 8u : 0;
    u->status = (u->status & 0xFF0) | any | (any << 6);   /* the sticky flags (6-9) keep what they had */
}
static void pump_at(Vu *u, uint64_t cyc) {   /* land everything whose time has come by cycle cyc */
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
static void pump(Vu *u) { pump_at(u, u->cyc); }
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
enum { K_ADD, K_SUB, K_MUL, K_MADD, K_MSUB, K_MAX, K_MINI };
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
                uint32_t w = T[3] & 0x7FFFFFFFu, nw = w | 0x80000000u;
                int bits = 0;
                for (int l = 0; l < 3; l++) {
                    if (fval(S[l]) > fval(w)) bits |= 1 << (2 * l);
                    if (fval(S[l]) < fval(nw)) bits |= 2 << (2 * l);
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
static uint32_t f_sumsq(const uint32_t *v, int n) {
    uint32_t s = 0;
    for (int i = 0; i < n; i++) { g_ov = g_un = 0; s = i ? fadd(s, fmul(v[i], v[i])) : fmul(v[i], v[i]); }
    return s;
}
static uint32_t f_rcp(uint32_t x) { return iszero(x) ? ((uint32_t)sgn(x) << 31) | FMAX : ee_f_div(ONE, x); }
static uint32_t f_rsq(uint32_t x) { x = f_abs(x); return iszero(x) ? FMAX : ee_f_div(ONE, ee_f_sqrt(x)); }

/* EATAN and EEXP (ESIN is the plain sine): the hardware evaluates fitted polynomials whose last bits
 * differ from libm's; the edge cases seen on hardware are copied */
static uint32_t f_atan(uint32_t x) {
    if (iszero(x)) return 0x33E60000u;
    if (x == 0xBF800000u) return 0xFFC90FD7u;
    if (ex(x) >= 127 + 24) return 0x3FC90FD9u;
    return fromd(atan(fval(x)));
}
static uint32_t f_exp(uint32_t x) {
    double e = exp(-fval(x));
    return e >= 3.4028236692093846e38 ? 0 : fromd(e);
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
        case 14 << 2 | 0: {                                                                       /* DIV */
            uint32_t a = u->vf[fs][fsf], b = u->vf[ft][ftf], q, fl = 0;
            if (iszero(b)) { fl = iszero(a) ? 0x10 : 0x20; q = ((uint32_t)(sgn(a) ^ sgn(b)) << 31) | FMAX; }
            else q = iszero(a) ? (uint32_t)(sgn(a) ^ sgn(b)) << 31 : ee_f_div(a, b);
            fdiv_start(u, q, fl, 7); break; }
        case 14 << 2 | 1: {                                                                       /* SQRT */
            uint32_t b = u->vf[ft][ftf];
            fdiv_start(u, iszero(b) ? 0 : ee_f_sqrt(f_abs(b)), sgn(b) && !iszero(b) ? 0x10 : 0, 7); break; }
        case 14 << 2 | 2: {                                                                       /* RSQRT */
            uint32_t a = u->vf[fs][fsf], b = u->vf[ft][ftf], q, fl = 0;
            if (iszero(b)) { fl = iszero(a) ? 0x10 : 0x20; q = ((uint32_t)sgn(a) << 31) | FMAX; }
            else { if (sgn(b)) fl = 0x10; q = iszero(a) ? (uint32_t)sgn(a) << 31 : ee_f_rsqrt(a, f_abs(b)); }
            fdiv_start(u, q, fl, 13); break; }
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
        case 28 << 2 | 0: efu_set(u, f_sumsq(u->vf[fs], 3), 11); break;                           /* ESADD */
        case 28 << 2 | 1: efu_set(u, f_rcp(f_sumsq(u->vf[fs], 3)), 18); break;                    /* ERSADD */
        case 28 << 2 | 2: { uint32_t s = f_sumsq(u->vf[fs], 3); efu_set(u, iszero(s) ? 0 : ee_f_sqrt(s), 18); break; }   /* ELENG */
        case 28 << 2 | 3: efu_set(u, f_rsq(f_sumsq(u->vf[fs], 3)), 24); break;                    /* ERLENG */
        case 29 << 2 | 0: case 29 << 2 | 1: {                                                     /* EATANxy, EATANxz */
            uint32_t x = u->vf[fs][0], y = u->vf[fs][c ? 2 : 1];
            double n = fval(y) - fval(x), d = fval(y) + fval(x);
            efu_set(u, d == 0 ? ((uint32_t)sgn(y) << 31) | 0x7FC90FD7u : fromd(atan(n / d) + 0.78539816339744830962), 54); break; }
        case 29 << 2 | 2: {                                                                       /* ESUM */
            const uint32_t *w = u->vf[fs]; g_ov = g_un = 0;
            efu_set(u, fadd(fadd(fadd(w[0], w[1]), w[2]), w[3]), 12); break; }
        case 30 << 2 | 0: { uint32_t b = u->vf[fs][fsf]; efu_set(u, iszero(b) ? 0 : ee_f_sqrt(f_abs(b)), 12); break; }   /* ESQRT */
        case 30 << 2 | 1: efu_set(u, f_rsq(u->vf[fs][fsf]), 18); break;                           /* ERSQRT */
        case 30 << 2 | 2: efu_set(u, f_rcp(u->vf[fs][fsf]), 12); break;                           /* ERCPR */
        case 30 << 2 | 3: break;                                                                  /* WAITP */
        case 31 << 2 | 0: efu_set(u, fromd(sin(fval(u->vf[fs][fsf]))), 29); break;                /* ESIN */
        case 31 << 2 | 1: efu_set(u, f_atan(u->vf[fs][fsf]), 54); break;               /* EATAN */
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
void vu_jx_br(Vu *u, uint32_t lo, uint32_t pc) {
    uint32_t t = 0;
    u->pc = pc;   /* what the branch and link offsets count from */
    if (lower_exec(u, lo, &t)) { u->br_pending = 1; u->br_target = t; }
}

void vu_reset(void) {
    vu_jit_reset();
    memset(g_micro0, 0, sizeof g_micro0); memset(g_data0, 0, sizeof g_data0);
    memset(g_micro1, 0, sizeof g_micro1); memset(g_data1, 0, sizeof g_data1);
    memset(g_vu, 0, sizeof g_vu);
    for (int i = 0; i < 2; i++) { g_vu[i].unit = i; g_vu[i].vf[0][3] = ONE; }
}
uint8_t *vu_micro_mem(int unit) { vu_jit_dirty(unit); return unit ? g_micro1 : g_micro0; }   /* the caller writes it */
uint8_t *vu_data_mem(int unit) { return unit ? g_data1 : g_data0; }
const uint32_t *vu_micro_words(int unit) { return (const uint32_t *)(unit ? g_micro1 : g_micro0); }   /* read only */

uint8_t *vu_ee_ptr(uint32_t off, uint32_t len) {
    uint8_t *base; uint32_t size, o = off & 0x3FFF;
    switch ((off >> 14) & 3) {
    case 0: base = g_micro0; size = VU0_MEM_SIZE; o &= VU0_MEM_SIZE - 1; vu_jit_dirty(0); break;   /* VU0's memories repeat every 4 KB */
    case 1: base = g_data0; size = VU0_MEM_SIZE; o &= VU0_MEM_SIZE - 1; break;
    case 2: base = g_micro1; size = VU1_MEM_SIZE; vu_jit_dirty(1); break;   /* (a read marks the code as changed too) */
    default: base = g_data1; size = VU1_MEM_SIZE; break;
    }
    return o + len <= size ? base + o : NULL;
}

void vu_start(int unit, int addr) {
    Vu *u = &g_vu[unit & 1];
    drain(u);
    if (addr >= 0) u->pc = ((uint32_t)addr >> 3) & (unit ? 0x7FF : 0x1FF);
    u->running = 1; u->e_slots = 0; u->br_pending = 0; u->dbit = u->tbit = 0; u->bud = 0;
}
int vu_running(int unit) { return g_vu[unit & 1].running; }

void vu_run(int ee_cycles) {
    for (int i = 0; i < 2; i++) {
        Vu *u = &g_vu[i];
        if (!u->running) continue;
        u->bud += ee_cycles / 2;   /* a VU instruction pair takes two of the EE-side cycles counted here */
        while (u->running && u->bud > 0) {
            uint64_t c0 = u->cyc;
            /* a recompiled block runs from a clean pair boundary and stops where the budget runs out, as step() would */
            if (!g_vu_jit || u->br_pending || u->e_slots || !vu_jit_run(u, c0 + (uint64_t)u->bud, 0x7FFFFFFF)) step(u);
            u->bud -= (int64_t)(u->cyc - c0);
        }
    }
}

void vu0_wait(void) {
    Vu *u = &g_vu[0];
    for (int n = 0; u->running && n < (1 << 22); ) {
        int k = 0;
        if (g_vu_jit && !u->br_pending && !u->e_slots && n <= (1 << 22) - VU_JIT_MAXLEN) k = vu_jit_run(u, UINT64_MAX, (uint32_t)((1 << 22) - n));
        if (!k) { step(u); k = 1; }
        n += k;
    }
    if (u->running) { stop(u); LOG("vu: VU0 program did not end"); }
}

/* ------------------------------------------------------------ macro mode and control registers */
void vu_macro_upper(uint32_t op) {
    Vu *u = &g_vu[0];
    UpRes ur;
    pump(u);
    upper_exec(u, op & 0x01FFFFFFu, &ur);
    upper_commit(u, &ur, u->cyc);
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
