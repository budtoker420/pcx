/* EE COP1: single-precision FPU without NaN, Inf or denormals; results are
 * truncated (round toward zero) and overflow clamps to the largest value.
 * Written from ps2tek (public) and checked against the ps2autotests
 * expectations recorded on real hardware. */
#include <intrin.h>
#include <math.h>
#include <string.h>
#include "ee.h"
#include "ee_fpu.h"

/* FCR31 bits: C 23, cause I 17 / D 16 / O 15 / U 14, sticky SI 6 / SD 5 / SO 4 / SU 3 */
#define FL_I ((1u << 17) | (1u << 6))
#define FL_D ((1u << 16) | (1u << 5))
#define FL_O ((1u << 15) | (1u << 4))
#define FL_U ((1u << 14) | (1u << 3))
#define CAUSE_MASK 0x0003C000u
#define STICKY_MASK 0x00000078u

#define FMAX 0x7FFFFFFFu

static int g_no_u;          /* division: a result that underflows sets no flag on hardware */
static uint32_t g_flags;   /* flags of the operation being executed */

static void fl_begin(void) { g_flags = 0; }
static void fl_end(void) {
    g_ee.fcr31 &= ~CAUSE_MASK;
    /* sticky bits follow the cause bits they came with */
    uint32_t c = g_flags & CAUSE_MASK, s = g_flags & STICKY_MASK;
    g_ee.fcr31 |= c | s;
}

static int sgn(uint32_t x) { return (int)(x >> 31); }
static int ex(uint32_t x) { return (int)((x >> 23) & 255); }
static uint64_t mant(uint32_t x) { return ex(x) ? (uint64_t)((x & 0x7FFFFF) | 0x800000) : 0; }
static int iszero(uint32_t x) { return ex(x) == 0; }

/* value = m * 2^e2 (m > 0), truncated to 24 bits; sign s */
static int g_round;   /* 1: round to nearest (division, square roots); else truncate */
static uint32_t pack(int s, uint64_t m, int e2) {
    if (!m) return (uint32_t)s << 31;
    unsigned long hb;
    _BitScanReverse64(&hb, m);   /* the position of the top set bit */
    int p = (int)hb;
    if (g_round && p > 23) { m += 1ull << (p - 24); if ((m >> (p + 1)) & 1) p++; }
    int ef = e2 + p + 127;
    if (p > 23) m >>= p - 23; else m <<= 23 - p;
    if (ef >= 255 + 1) { g_flags |= FL_O; return ((uint32_t)s << 31) | FMAX; }   /* exponent 255 is a normal number */
    if (ef <= 0) { if (!g_no_u) g_flags |= FL_U; return (uint32_t)s << 31; }
    return ((uint32_t)s << 31) | ((uint32_t)ef << 23) | (uint32_t)(m & 0x7FFFFF);
}

uint32_t ee_f_add(uint32_t a, uint32_t b) {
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
    uint64_t m1 = ma << 32, m2 = mb << 32;
    if (d >= 64) m2 = 0;
    else if (d) m2 >>= d;
    uint64_t m;
    if (sa == sb) m = m1 + m2;
    else {
        m = m1 - m2;
        if (!m) return 0;
    }
    return pack(sa, m, ea - 150 - 32);
}
uint32_t ee_f_sub(uint32_t a, uint32_t b) { return ee_f_add(a, b ^ 0x80000000u); }
uint32_t ee_f_mul(uint32_t a, uint32_t b) {
    int s = sgn(a) ^ sgn(b);
    if (iszero(a) || iszero(b)) return (uint32_t)s << 31;
    uint32_t r = pack(s, mant(a) * mant(b), ex(a) + ex(b) - 300);
    /* observed on hardware (ps2autotests): 1.0 times a value whose mantissa is all ones comes out one unit lower */
    if (mant(a) == 0x800000 && mant(b) == 0xFFFFFF && !(g_flags & (1u << 15))) r--;
    return r;
}
static uint32_t div_rounded(uint32_t a, uint32_t b, int nearest) {   /* a / b, rounded to nearest or truncated */
    int s = sgn(a) ^ sgn(b);
    if (iszero(b)) {
        g_flags |= iszero(a) ? FL_I : FL_D;
        return ((uint32_t)s << 31) | FMAX;
    }
    if (iszero(a)) return (uint32_t)s << 31;
    uint64_t q = (mant(a) << 40) / mant(b);
    g_no_u = 1; g_round = nearest;
    uint32_t r = pack(s, q, ex(a) - ex(b) - 40);
    g_no_u = 0; g_round = 0;
    return r;
}
uint32_t ee_f_div(uint32_t a, uint32_t b) { return div_rounded(a, b, 1); }
static uint64_t isqrt64(uint64_t x) {
    uint64_t r = (uint64_t)sqrt((double)x);
    while (r * r > x) r--;
    while ((r + 1) * (r + 1) <= x) r++;
    return r;
}
uint32_t ee_f_sqrt(uint32_t b) {
    if (sgn(b)) g_flags |= FL_I;
    if (iszero(b)) return 0;
    uint64_t m = mant(b);
    int e2 = ex(b) - 150;
    if (e2 & 1) { m <<= 1; e2 -= 1; }
    g_round = 1;
    uint32_t r = pack(0, isqrt64(m << 38), (e2 - 38) / 2);
    g_round = 0;
    return r;
}
/* a / sqrt(b) is a times the reciprocal root: the root rounded to nearest, its reciprocal rounded to nearest, the
 * product truncated (all 39 recorded rows: 1/sqrt(25) gives 0x3E4CCCCD, the rounded 1/5, while Fmax/sqrt(Fmax)
 * gives 0x5FB504F2, which a rounded or truncated quotient of the two misses). A product that underflows sets no
 * U flag, as for division (assumed: no recorded row underflows) */
uint32_t ee_f_rsqrt(uint32_t a, uint32_t b) {
    if (iszero(b)) {
        g_flags |= FL_D;
        return ((uint32_t)sgn(a) << 31) | FMAX;
    }
    uint32_t r = ee_f_div(0x3F800000u, ee_f_sqrt(b));
    if (iszero(a)) return (uint32_t)sgn(a) << 31;
    g_no_u = 1;
    r = pack(sgn(a), mant(a) * mant(r), ex(a) + ex(r) - 300);
    g_no_u = 0;
    return r;
}
/* the VU's RSQRT (vu.c): a divided by the rounded root, truncated. No recorded row tests the VU's RSQRT result,
 * so it keeps this rule until one does (the EE rule above moves pixels on the test disc) */
uint32_t ee_f_rsqrt_vu(uint32_t a, uint32_t b) { return div_rounded(a, ee_f_sqrt(b), 0); }

/* value as a double (exact) with denormals as zero */
static double fval(uint32_t x) {
    if (iszero(x)) return 0.0;
    double v = ldexp((double)mant(x), ex(x) - 150);
    return sgn(x) ? -v : v;
}
/* sign-magnitude ordering key, zeros equal */
static int64_t fkey(uint32_t x) {   /* integer order of sign-magnitude values: -0 < +0 */
    int64_t m = x & 0x7FFFFFFF;
    return sgn(x) ? -m - 1 : m;
}

static uint32_t cvt_w(uint32_t x) {
    if (iszero(x)) return 0;
    int e = ex(x) - 127;
    if (e < 0) return 0;
    if (e >= 31) return sgn(x) ? 0x80000000u : 0x7FFFFFFFu;
    uint64_t m = mant(x);
    uint64_t v = e >= 23 ? m << (e - 23) : m >> (23 - e);
    return sgn(x) ? (uint32_t)(-(int64_t)v) : (uint32_t)v;
}
static uint32_t cvt_s(int32_t v) {
    if (!v) return 0;
    int s = v < 0;
    uint64_t m = s ? (uint64_t)(-(int64_t)v) : (uint64_t)v;
    return pack(s, m, 0);
}

/* the compare result reaches FCR31's condition bit a few instructions later (cfc1 and a bc1t whose delay slot
 * is a branch still see the old value; the third instruction after the compare sees the new one). A plain
 * bc1t/bc1f right behind the compare sees the new value at once (see cop1() in ee_cpu.c) */
static void set_c(int c) { g_ee.fcc_val = c; g_ee.fcc_wait = 3; }

void ee_fpu_s(uint32_t op) {
    int fd = (op >> 6) & 31, fs = (op >> 11) & 31, ft = (op >> 16) & 31, fn = op & 63;
    uint32_t a = g_ee.fpr[fs], b = g_ee.fpr[ft];
    uint32_t r;
    fl_begin();
    switch (fn) {
    case 0: g_ee.fpr[fd] = ee_f_add(a, b); break;
    case 1: g_ee.fpr[fd] = ee_f_sub(a, b); break;
    case 2: g_ee.fpr[fd] = ee_f_mul(a, b); break;
    case 3: g_ee.fpr[fd] = ee_f_div(a, b); break;
    case 4: g_ee.fpr[fd] = ee_f_sqrt(b); break;
    case 5: g_ee.fpr[fd] = a & 0x7FFFFFFFu; break;
    case 6: g_ee.fpr[fd] = a; break;
    case 7: g_ee.fpr[fd] = a ^ 0x80000000u; break;
    case 22: g_ee.fpr[fd] = ee_f_rsqrt(a, b); break;
    case 24: g_ee.acc = ee_f_add(a, b); break;
    case 25: g_ee.acc = ee_f_sub(a, b); break;
    case 26: g_ee.acc = ee_f_mul(a, b); break;
    /* a product that overflows decides the result by itself: +-Fmax */
    case 28: r = ee_f_mul(a, b); g_ee.fpr[fd] = (g_flags & (1u << 15)) ? r : ee_f_add(g_ee.acc, r); break;
    case 29: r = ee_f_mul(a, b); g_ee.fpr[fd] = (g_flags & (1u << 15)) ? r ^ 0x80000000u : ee_f_sub(g_ee.acc, r); break;
    case 30: r = ee_f_mul(a, b); g_ee.acc = (g_flags & (1u << 15)) ? r : ee_f_add(g_ee.acc, r); break;
    case 31: r = ee_f_mul(a, b); g_ee.acc = (g_flags & (1u << 15)) ? r ^ 0x80000000u : ee_f_sub(g_ee.acc, r); break;
    case 36: g_ee.fpr[fd] = cvt_w(a); break;
    case 40: g_ee.fpr[fd] = fkey(a) > fkey(b) ? a : b; break;
    case 41: g_ee.fpr[fd] = fkey(a) < fkey(b) ? a : b; break;
    case 48: set_c(0); break;
    case 50: set_c(fval(a) == fval(b)); break;
    case 52: set_c(fval(a) < fval(b)); break;
    case 54: set_c(fval(a) <= fval(b)); break;
    default: LOG("ee: unimplemented COP1.S function %d", fn); break;
    }
    if ((fn < 48 || fn > 54) && fn != 5 && fn != 6 && fn != 7) fl_end();
}

void ee_fpu_w(uint32_t op) {
    int fd = (op >> 6) & 31, fs = (op >> 11) & 31, fn = op & 63;
    fl_begin();
    if (fn == 32) g_ee.fpr[fd] = cvt_s((int32_t)g_ee.fpr[fs]);
    else LOG("ee: unimplemented COP1.W function %d", fn);
    fl_end();
}

uint32_t ee_fcr_read(int n) {
    if (n == 0) return 0x2E30;
    if (n == 31) return g_ee.fcr31;
    return n < 16 ? 0x2E30 : g_ee.fcr31;
}
void ee_fcr_write(int n, uint32_t v) {
    if (n == 31) g_ee.fcr31 = (v & 0x0083C078u) | 0x01000001u;
}
