/* EE CPU interpreter: MIPS R5900 integer set (MIPS III/IV plus Sony's MMI and
 * 128-bit loads/stores), COP0 and COP1 dispatch. Written from the public MIPS
 * III/IV manuals and ps2tek. */
#include <stdlib.h>
#include <string.h>
#include "ee.h"
#include "ee_fpu.h"
#include "ps2_hw.h"
#include "vu.h"
#include "ee_loop.h"
#include "ee_priv.h"
#include "ps2_state.h"

/* 64-byte aligned so the hot fields stay in one cache line and one page: the compiler merges the two
 * neighbouring flags branch_next and exc into one 8-byte store, which was slow when the pair straddled a 4 KB page */
__declspec(align(64)) EE g_ee;
uint32_t g_ee_ipc;          /* address of the instruction being executed */
#define g_ipc g_ee_ipc

#define R(n) (g_ee.r[n].d[0])
#define SR(n) (g_ee.r[n].sd[0])
#define SEXT32(x) ((int64_t)(int32_t)(x))

void ee_cpu_reset(uint32_t pc) {
    ee_code_dirty();
    memset(&g_ee, 0, sizeof g_ee);
    g_ee.pc = pc;
    g_ee.npc = pc + 4;
    g_ee.cop0[C0_STATUS] = 0x70000000u | (1u << 16) | 1u;   /* CU0-2, EIE, IE: as left by the loader */
    g_ee.cop0[C0_PRID] = 0x00002E20u;
    g_ee.cop0[C0_CONFIG] = 0x00000440u;
    g_ee.fcr31 = 0x01000001u;
}
void ee_set_pc(uint32_t pc) { g_ee.pc = pc; g_ee.npc = pc + 4; g_ee.branch_next = 0; }

void ee_exception(int code, uint32_t badva) {
    EE *e = &g_ee;
    uint32_t epc = e->in_delay ? g_ipc - 4 : g_ipc;
    if (code == 4 || code == 5 || code == 2 || code == 3) e->cop0[C0_BADVADDR] = badva;
    if (!(e->cop0[C0_STATUS] & 2)) {
        e->cop0[C0_EPC] = epc;
        e->cop0[C0_CAUSE] = (e->cop0[C0_CAUSE] & ~0x80000000u) | (e->in_delay ? 0x80000000u : 0);
    }
    e->cop0[C0_STATUS] |= 2;
    e->cop0[C0_CAUSE] = (e->cop0[C0_CAUSE] & ~0x7Cu) | ((uint32_t)code << 2);
    /* no BIOS: there is no exception handler to run, so an exception that the
     * HLE kernel does not deal with ends the program */
    LOG("ee: unhandled exception %d at %08X (badvaddr %08X)", code, epc, badva);
    e->halted = 1;
}

/* ---------------------------------------------------------- memory helpers (ee_priv.h) */
#define ram_ptr ee_ram_ptr
#define rd_ok ee_rd_ok
#define wr_ok ee_wr_ok

/* ------------------------------------------------------------------ MMI */
static int32_t sat32(int64_t v) { return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : (int32_t)v; }
static int16_t sat16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
static int8_t sat8(int32_t v) { return v > 127 ? 127 : v < -128 ? -128 : (int8_t)v; }
static uint32_t usat32(int64_t v) { return v > 0xFFFFFFFFll ? 0xFFFFFFFFu : v < 0 ? 0 : (uint32_t)v; }
static uint16_t usat16(int32_t v) { return v > 65535 ? 65535 : v < 0 ? 0 : (uint16_t)v; }
static uint8_t usat8(int32_t v) { return v > 255 ? 255 : v < 0 ? 0 : (uint8_t)v; }

static int add32ov(int32_t a, int32_t b, int32_t *s) { int64_t t = (int64_t)a + b; *s = (int32_t)t; return t != *s; }
static int sub32ov(int32_t a, int32_t b, int32_t *s) { int64_t t = (int64_t)a - b; *s = (int32_t)t; return t != *s; }
static int add64ov(int64_t a, int64_t b, int64_t *s) { *s = (int64_t)((uint64_t)a + (uint64_t)b); return ((a ^ *s) & (b ^ *s)) < 0; }
static int sub64ov(int64_t a, int64_t b, int64_t *s) { *s = (int64_t)((uint64_t)a - (uint64_t)b); return ((a ^ b) & (a ^ *s)) < 0; }
static void div32(int32_t a, int32_t b, int64_t *q, int64_t *r) {
    if (b == 0) { *q = a < 0 ? 1 : -1; *r = a; }
    else if (a == INT32_MIN && b == -1) { *q = INT32_MIN; *r = 0; }
    else { *q = a / b; *r = a % b; }
}
static void divu32(uint32_t a, uint32_t b, int64_t *q, int64_t *r) {
    if (b == 0) { *q = -1; *r = SEXT32(a); }
    else { *q = SEXT32(a / b); *r = SEXT32(a % b); }
}

static int lead_sign(int32_t x) {
    uint32_t v = (uint32_t)(x ^ (x >> 31));   /* leading bits equal to the sign become zeros */
    int n = 0;
    for (int i = 31; i >= 0 && !((v >> i) & 1); i--) n++;
    return n - 1;
}

static void mmi0(uint32_t op) {
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, sa = (op >> 6) & 31;
    Reg128 s = g_ee.r[rs], t = g_ee.r[rt], d;
    memset(&d, 0, sizeof d);
    switch (sa) {
    case 0: for (int i = 0; i < 4; i++) d.w[i] = s.w[i] + t.w[i]; break;
    case 1: for (int i = 0; i < 4; i++) d.w[i] = s.w[i] - t.w[i]; break;
    case 2: for (int i = 0; i < 4; i++) d.w[i] = s.sw[i] > t.sw[i] ? ~0u : 0; break;
    case 3: for (int i = 0; i < 4; i++) d.sw[i] = s.sw[i] > t.sw[i] ? s.sw[i] : t.sw[i]; break;
    case 4: for (int i = 0; i < 8; i++) d.h[i] = s.h[i] + t.h[i]; break;
    case 5: for (int i = 0; i < 8; i++) d.h[i] = s.h[i] - t.h[i]; break;
    case 6: for (int i = 0; i < 8; i++) d.h[i] = s.sh[i] > t.sh[i] ? 0xFFFF : 0; break;
    case 7: for (int i = 0; i < 8; i++) d.sh[i] = s.sh[i] > t.sh[i] ? s.sh[i] : t.sh[i]; break;
    case 8: for (int i = 0; i < 16; i++) d.b[i] = s.b[i] + t.b[i]; break;
    case 9: for (int i = 0; i < 16; i++) d.b[i] = s.b[i] - t.b[i]; break;
    case 10: for (int i = 0; i < 16; i++) d.b[i] = s.sb[i] > t.sb[i] ? 0xFF : 0; break;
    case 16: for (int i = 0; i < 4; i++) d.sw[i] = sat32((int64_t)s.sw[i] + t.sw[i]); break;
    case 17: for (int i = 0; i < 4; i++) d.sw[i] = sat32((int64_t)s.sw[i] - t.sw[i]); break;
    case 18: d.w[0] = t.w[0]; d.w[1] = s.w[0]; d.w[2] = t.w[1]; d.w[3] = s.w[1]; break;      /* PEXTLW */
    case 19: d.w[0] = t.w[0]; d.w[1] = t.w[2]; d.w[2] = s.w[0]; d.w[3] = s.w[2]; break;      /* PPACW */
    case 20: for (int i = 0; i < 8; i++) d.sh[i] = sat16((int32_t)s.sh[i] + t.sh[i]); break;
    case 21: for (int i = 0; i < 8; i++) d.sh[i] = sat16((int32_t)s.sh[i] - t.sh[i]); break;
    case 22: for (int i = 0; i < 4; i++) { d.h[2 * i] = t.h[i]; d.h[2 * i + 1] = s.h[i]; } break;   /* PEXTLH */
    case 23: for (int i = 0; i < 4; i++) { d.h[i] = t.h[2 * i]; d.h[4 + i] = s.h[2 * i]; } break;   /* PPACH */
    case 24: for (int i = 0; i < 16; i++) d.sb[i] = sat8((int32_t)s.sb[i] + t.sb[i]); break;
    case 25: for (int i = 0; i < 16; i++) d.sb[i] = sat8((int32_t)s.sb[i] - t.sb[i]); break;
    case 26: for (int i = 0; i < 8; i++) { d.b[2 * i] = t.b[i]; d.b[2 * i + 1] = s.b[i]; } break;   /* PEXTLB */
    case 27: for (int i = 0; i < 8; i++) { d.b[i] = t.b[2 * i]; d.b[8 + i] = s.b[2 * i]; } break;   /* PPACB */
    case 30:   /* PEXT5 */
        for (int i = 0; i < 4; i++) {
            uint32_t v = t.w[i];
            d.w[i] = ((v & 0x1F) << 3) | (((v >> 5) & 0x1F) << 11) | (((v >> 10) & 0x1F) << 19) | (((v >> 15) & 1) << 31);
        }
        break;
    case 31:   /* PPAC5 */
        for (int i = 0; i < 4; i++) {
            uint32_t v = t.w[i];
            d.w[i] = ((v >> 3) & 0x1F) | (((v >> 11) & 0x1F) << 5) | (((v >> 19) & 0x1F) << 10) | (((v >> 31) & 1) << 15);
        }
        break;
    default: LOG("ee: unimplemented MMI0 %d at %08X", sa, g_ipc); return;
    }
    if (rd) g_ee.r[rd] = d;
}

static void mmi1(uint32_t op) {
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, sa = (op >> 6) & 31;
    Reg128 s = g_ee.r[rs], t = g_ee.r[rt], d;
    memset(&d, 0, sizeof d);
    switch (sa) {
    case 1: for (int i = 0; i < 4; i++) d.sw[i] = t.sw[i] == INT32_MIN ? INT32_MAX : t.sw[i] < 0 ? -t.sw[i] : t.sw[i]; break;
    case 2: for (int i = 0; i < 4; i++) d.w[i] = s.w[i] == t.w[i] ? ~0u : 0; break;
    case 3: for (int i = 0; i < 4; i++) d.sw[i] = s.sw[i] < t.sw[i] ? s.sw[i] : t.sw[i]; break;
    case 4: for (int i = 0; i < 4; i++) { d.h[i] = s.h[i] - t.h[i]; d.h[4 + i] = s.h[4 + i] + t.h[4 + i]; } break;   /* PADSBH */
    case 5: for (int i = 0; i < 8; i++) d.sh[i] = t.sh[i] == INT16_MIN ? INT16_MAX : t.sh[i] < 0 ? -t.sh[i] : t.sh[i]; break;
    case 6: for (int i = 0; i < 8; i++) d.h[i] = s.h[i] == t.h[i] ? 0xFFFF : 0; break;
    case 7: for (int i = 0; i < 8; i++) d.sh[i] = s.sh[i] < t.sh[i] ? s.sh[i] : t.sh[i]; break;
    case 10: for (int i = 0; i < 16; i++) d.b[i] = s.b[i] == t.b[i] ? 0xFF : 0; break;
    case 16: for (int i = 0; i < 4; i++) d.w[i] = usat32((int64_t)s.w[i] + t.w[i]); break;
    case 17: for (int i = 0; i < 4; i++) d.w[i] = usat32((int64_t)s.w[i] - t.w[i]); break;
    case 18: d.w[0] = t.w[2]; d.w[1] = s.w[2]; d.w[2] = t.w[3]; d.w[3] = s.w[3]; break;      /* PEXTUW */
    case 20: for (int i = 0; i < 8; i++) d.h[i] = usat16((int32_t)s.h[i] + t.h[i]); break;
    case 21: for (int i = 0; i < 8; i++) d.h[i] = usat16((int32_t)s.h[i] - t.h[i]); break;
    case 22: for (int i = 0; i < 4; i++) { d.h[2 * i] = t.h[4 + i]; d.h[2 * i + 1] = s.h[4 + i]; } break;   /* PEXTUH */
    case 24: for (int i = 0; i < 16; i++) d.b[i] = usat8((int32_t)s.b[i] + t.b[i]); break;
    case 25: for (int i = 0; i < 16; i++) d.b[i] = usat8((int32_t)s.b[i] - t.b[i]); break;
    case 26: for (int i = 0; i < 8; i++) { d.b[2 * i] = t.b[8 + i]; d.b[2 * i + 1] = s.b[8 + i]; } break;   /* PEXTUB */
    case 27: {   /* QFSRV: funnel shift right by SA bits */
        int sh = (int)(g_ee.sa & 0xF) * 8;   /* SA counts bytes */
        if (sh == 0) d = t;
        else if (sh < 64) { d.d[0] = (t.d[0] >> sh) | (t.d[1] << (64 - sh)); d.d[1] = (t.d[1] >> sh) | (s.d[0] << (64 - sh)); }
        else if (sh == 64) { d.d[0] = t.d[1]; d.d[1] = s.d[0]; }
        else { int k = sh - 64; d.d[0] = (t.d[1] >> k) | (s.d[0] << (64 - k)); d.d[1] = (s.d[0] >> k) | (s.d[1] << (64 - k)); }
        break;
    }
    default: LOG("ee: unimplemented MMI1 %d at %08X", sa, g_ipc); return;
    }
    if (rd) g_ee.r[rd] = d;
}

static void mmi2(uint32_t op) {
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, sa = (op >> 6) & 31;
    Reg128 s = g_ee.r[rs], t = g_ee.r[rt], d;
    memset(&d, 0, sizeof d);
    EE *e = &g_ee;
    switch (sa) {
    case 0: case 4: case 12:   /* PMADDW, PMSUBW, PMULTW */
        for (int i = 0; i < 2; i++) {
            int64_t p = (int64_t)s.sw[2 * i] * t.sw[2 * i];
            int64_t acc = (int64_t)(((uint64_t)e->hi.w[2 * i] << 32) | e->lo.w[2 * i]);
            if (sa == 0) p = acc + p; else if (sa == 4) p = acc - p;
            e->lo.sd[i] = SEXT32(p); e->hi.sd[i] = SEXT32(p >> 32);
            d.sd[i] = p;
        }
        break;
    case 2: for (int i = 0; i < 2; i++) d.sd[i] = SEXT32(t.w[2 * i] << (s.w[2 * i] & 31)); break;   /* PSLLVW */
    case 3: for (int i = 0; i < 2; i++) d.sd[i] = SEXT32(t.w[2 * i] >> (s.w[2 * i] & 31)); break;   /* PSRLVW */
    case 8: d = e->hi; break;   /* PMFHI */
    case 9: d = e->lo; break;   /* PMFLO */
    case 10: d.h[0] = t.h[0]; d.h[1] = s.h[4]; d.h[2] = t.h[1]; d.h[3] = s.h[5];
             d.h[4] = t.h[2]; d.h[5] = s.h[6]; d.h[6] = t.h[3]; d.h[7] = s.h[7]; break;           /* PINTH */
    case 13:   /* PDIVW */
        for (int i = 0; i < 2; i++) { int64_t q, r; div32(s.sw[2 * i], t.sw[2 * i], &q, &r); e->lo.sd[i] = q; e->hi.sd[i] = r; }
        return;
    case 14: d.d[0] = t.d[0]; d.d[1] = s.d[0]; break;   /* PCPYLD */
    case 16: case 20: case 28: {   /* PMADDH, PMSUBH, PMULTH: product i lands in LO.w0, LO.w1, HI.w0, HI.w1, LO.w2, LO.w3, HI.w2, HI.w3 */
        uint32_t *acc[8] = { &e->lo.w[0], &e->lo.w[1], &e->hi.w[0], &e->hi.w[1], &e->lo.w[2], &e->lo.w[3], &e->hi.w[2], &e->hi.w[3] };
        for (int i = 0; i < 8; i++) {
            int32_t p = (int32_t)s.sh[i] * t.sh[i];
            if (sa == 16) *acc[i] += (uint32_t)p; else if (sa == 20) *acc[i] -= (uint32_t)p; else *acc[i] = (uint32_t)p;
        }
        d.w[0] = e->lo.w[0]; d.w[1] = e->hi.w[0]; d.w[2] = e->lo.w[2]; d.w[3] = e->hi.w[2];
        break;
    }
    case 17: case 21:   /* PHMADH, PHMSBH: pair sums S_i to rd and LO.w0, HI.w0, LO.w2, HI.w2; the odd products (inverted for PHMSBH) to LO.w1, HI.w1, LO.w3, HI.w3 */
        for (int i = 0; i < 4; i++) {
            int32_t p0 = (int32_t)s.sh[2 * i] * t.sh[2 * i], p1 = (int32_t)s.sh[2 * i + 1] * t.sh[2 * i + 1];
            uint32_t sum = (uint32_t)(sa == 17 ? p0 + p1 : p1 - p0), odd = sa == 17 ? (uint32_t)p1 : ~(uint32_t)p1;
            d.w[i] = sum;
            uint32_t *main_ = (i & 1) ? &e->hi.w[i - 1] : &e->lo.w[i], *side = (i & 1) ? &e->hi.w[i] : &e->lo.w[i + 1];
            *main_ = sum;
            *side = odd;
        }
        break;
    case 18: d.d[0] = s.d[0] & t.d[0]; d.d[1] = s.d[1] & t.d[1]; break;   /* PAND */
    case 19: d.d[0] = s.d[0] ^ t.d[0]; d.d[1] = s.d[1] ^ t.d[1]; break;   /* PXOR */
    case 26: d.h[0] = t.h[2]; d.h[1] = t.h[1]; d.h[2] = t.h[0]; d.h[3] = t.h[3];
             d.h[4] = t.h[6]; d.h[5] = t.h[5]; d.h[6] = t.h[4]; d.h[7] = t.h[7]; break;           /* PEXEH */
    case 27: for (int i = 0; i < 4; i++) { d.h[i] = t.h[3 - i]; d.h[4 + i] = t.h[7 - i]; } break; /* PREVH */
    case 29:   /* PDIVBW */
        for (int i = 0; i < 4; i++) { int64_t q, r; div32(s.sw[i], t.sh[0], &q, &r); e->lo.sw[i] = (int32_t)q; e->hi.sw[i] = (int32_t)r; }
        return;
    case 30: d.w[0] = t.w[2]; d.w[1] = t.w[1]; d.w[2] = t.w[0]; d.w[3] = t.w[3]; break;   /* PEXEW */
    case 31: d.w[0] = t.w[1]; d.w[1] = t.w[2]; d.w[2] = t.w[0]; d.w[3] = t.w[3]; break;   /* PROT3W */
    default: LOG("ee: unimplemented MMI2 %d at %08X", sa, g_ipc); return;
    }
    if (rd) g_ee.r[rd] = d;
}

static void mmi3(uint32_t op) {
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, sa = (op >> 6) & 31;
    Reg128 s = g_ee.r[rs], t = g_ee.r[rt], d;
    memset(&d, 0, sizeof d);
    EE *e = &g_ee;
    switch (sa) {
    case 0: case 12:   /* PMADDUW, PMULTUW */
        for (int i = 0; i < 2; i++) {
            uint64_t p = (uint64_t)s.w[2 * i] * t.w[2 * i];
            if (sa == 0) p += ((uint64_t)e->hi.w[2 * i] << 32) | e->lo.w[2 * i];
            e->lo.sd[i] = SEXT32(p); e->hi.sd[i] = SEXT32(p >> 32);
            d.d[i] = p;
        }
        break;
    case 3: for (int i = 0; i < 2; i++) d.sd[i] = SEXT32(t.sw[2 * i] >> (s.w[2 * i] & 31)); break;   /* PSRAVW */
    case 8: e->hi = s; return;   /* PMTHI */
    case 9: e->lo = s; return;   /* PMTLO */
    case 10: d.h[0] = t.h[0]; d.h[1] = s.h[0]; d.h[2] = t.h[2]; d.h[3] = s.h[2];
             d.h[4] = t.h[4]; d.h[5] = s.h[4]; d.h[6] = t.h[6]; d.h[7] = s.h[6]; break;           /* PINTEH */
    case 13:   /* PDIVUW */
        for (int i = 0; i < 2; i++) { int64_t q, r; divu32(s.w[2 * i], t.w[2 * i], &q, &r); e->lo.sd[i] = q; e->hi.sd[i] = r; }
        return;
    case 14: d.d[0] = s.d[1]; d.d[1] = t.d[1]; break;   /* PCPYUD */
    case 18: d.d[0] = s.d[0] | t.d[0]; d.d[1] = s.d[1] | t.d[1]; break;   /* POR */
    case 19: d.d[0] = ~(s.d[0] | t.d[0]); d.d[1] = ~(s.d[1] | t.d[1]); break;   /* PNOR */
    case 26: d.h[0] = t.h[0]; d.h[1] = t.h[2]; d.h[2] = t.h[1]; d.h[3] = t.h[3];
             d.h[4] = t.h[4]; d.h[5] = t.h[6]; d.h[6] = t.h[5]; d.h[7] = t.h[7]; break;           /* PEXCH */
    case 27: for (int i = 0; i < 4; i++) { d.h[i] = t.h[0]; d.h[4 + i] = t.h[4]; } break;           /* PCPYH */
    case 30: d.w[0] = t.w[0]; d.w[1] = t.w[2]; d.w[2] = t.w[1]; d.w[3] = t.w[3]; break;           /* PEXCW */
    default: LOG("ee: unimplemented MMI3 %d at %08X", sa, g_ipc); return;
    }
    if (rd) g_ee.r[rd] = d;
}

static void mmi(uint32_t op);
void ee_mmi(uint32_t op) { mmi(op); }
static void mmi(uint32_t op) {
    EE *e = &g_ee;
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, sa = (op >> 6) & 31;
    switch (op & 63) {
    case 0: case 1: case 32: case 33: {   /* MADD, MADDU, MADD1, MADDU1 */
        int p = (op & 32) ? 1 : 0;
        int64_t prod = (op & 1) ? (int64_t)((uint64_t)(uint32_t)R(rs) * (uint32_t)R(rt))
                                : (int64_t)SEXT32(R(rs)) * SEXT32(R(rt));
        int64_t acc = (int64_t)((e->hi.d[p] << 32) | (e->lo.d[p] & 0xFFFFFFFFu));
        acc += prod;
        e->lo.sd[p] = SEXT32(acc); e->hi.sd[p] = SEXT32(acc >> 32);
        if (rd) R(rd) = e->lo.d[p];
        break;
    }
    case 4:   /* PLZCW */
        if (rd) { R(rd) = (uint32_t)lead_sign((int32_t)R(rs)) | ((uint64_t)(uint32_t)lead_sign((int32_t)(R(rs) >> 32)) << 32); }
        break;
    case 8: mmi0(op); break;
    case 9: mmi2(op); break;
    case 16: if (rd) R(rd) = e->hi.d[1]; break;
    case 17: e->hi.d[1] = R(rs); break;
    case 18: if (rd) R(rd) = e->lo.d[1]; break;
    case 19: e->lo.d[1] = R(rs); break;
    case 24: case 25: {   /* MULT1, MULTU1 */
        int64_t prod = (op & 1) ? (int64_t)((uint64_t)(uint32_t)R(rs) * (uint32_t)R(rt))
                                : (int64_t)SEXT32(R(rs)) * SEXT32(R(rt));
        e->lo.sd[1] = SEXT32(prod); e->hi.sd[1] = SEXT32(prod >> 32);
        if (rd) R(rd) = e->lo.d[1];
        break;
    }
    case 26: { int64_t q, r; div32((int32_t)R(rs), (int32_t)R(rt), &q, &r); e->lo.sd[1] = q; e->hi.sd[1] = r; break; }
    case 27: { int64_t q, r; divu32((uint32_t)R(rs), (uint32_t)R(rt), &q, &r); e->lo.sd[1] = q; e->hi.sd[1] = r; break; }
    case 40: mmi1(op); break;
    case 41: mmi3(op); break;
    case 48: {   /* PMFHL */
        Reg128 d; memset(&d, 0, sizeof d);
        switch (sa) {
        case 0: for (int i = 0; i < 2; i++) { d.w[2 * i] = e->lo.w[2 * i]; d.w[2 * i + 1] = e->hi.w[2 * i]; } break;       /* LW */
        case 1: for (int i = 0; i < 2; i++) { d.w[2 * i] = e->lo.w[2 * i + 1]; d.w[2 * i + 1] = e->hi.w[2 * i + 1]; } break;   /* UW */
        case 2: for (int i = 0; i < 2; i++) d.sd[i] = sat32((int64_t)(((uint64_t)e->hi.w[2 * i] << 32) | e->lo.w[2 * i])); break;   /* SLW */
        case 3: for (int i = 0; i < 2; i++) {                                                                             /* LH */
                    d.h[4 * i + 0] = e->lo.h[4 * i]; d.h[4 * i + 1] = e->lo.h[4 * i + 2];
                    d.h[4 * i + 2] = e->hi.h[4 * i]; d.h[4 * i + 3] = e->hi.h[4 * i + 2]; } break;
        case 4: for (int i = 0; i < 2; i++) {                                                                             /* SH */
                    d.h[4 * i + 0] = (uint16_t)sat16(e->lo.sw[2 * i]); d.h[4 * i + 1] = (uint16_t)sat16(e->lo.sw[2 * i + 1]);
                    d.h[4 * i + 2] = (uint16_t)sat16(e->hi.sw[2 * i]); d.h[4 * i + 3] = (uint16_t)sat16(e->hi.sw[2 * i + 1]); } break;
        default: LOG("ee: unimplemented PMFHL %d", sa); return;
        }
        if (rd) e->r[rd] = d;
        break;
    }
    case 49:   /* PMTHL.LW */
        for (int i = 0; i < 2; i++) { e->lo.w[2 * i] = g_ee.r[rs].w[2 * i]; e->hi.w[2 * i] = g_ee.r[rs].w[2 * i + 1]; }
        break;
    case 52: if (rd) { Reg128 d = e->r[rt]; for (int i = 0; i < 8; i++) d.h[i] = (uint16_t)(d.h[i] << (sa & 15)); e->r[rd] = d; } break;
    case 54: if (rd) { Reg128 d = e->r[rt]; for (int i = 0; i < 8; i++) d.h[i] = (uint16_t)(d.h[i] >> (sa & 15)); e->r[rd] = d; } break;
    case 55: if (rd) { Reg128 d = e->r[rt]; for (int i = 0; i < 8; i++) d.sh[i] = (int16_t)(d.sh[i] >> (sa & 15)); e->r[rd] = d; } break;
    case 60: if (rd) { Reg128 d = e->r[rt]; for (int i = 0; i < 4; i++) d.w[i] <<= sa; e->r[rd] = d; } break;
    case 62: if (rd) { Reg128 d = e->r[rt]; for (int i = 0; i < 4; i++) d.w[i] >>= sa; e->r[rd] = d; } break;
    case 63: if (rd) { Reg128 d = e->r[rt]; for (int i = 0; i < 4; i++) d.sw[i] >>= sa; e->r[rd] = d; } break;
    default: LOG("ee: unimplemented MMI function %d at %08X", (int)(op & 63), g_ipc); break;
    }
}

/* ----------------------------------------------------------------- COP0 */
static void cop0(uint32_t op) {
    EE *e = &g_ee;
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31;
    switch (rs) {
    case 0:   /* MFC0 (register 25: MFPS when bit 0 of the encoding is clear, else MFPC) */
        if (rd == C0_PERF) { if (rt) R(rt) = SEXT32((op & 1) ? e->pcr[(op >> 1) & 1] : e->pccr); break; }
        if (rt) R(rt) = SEXT32(e->cop0[rd]);
        break;
    case 4:   /* MTC0 */
        if (rd == C0_PERF) {
            if (op & 1) e->pcr[(op >> 1) & 1] = (uint32_t)R(rt);
            else if (((op >> 1) & 31) == 0) {   /* MTPS: only specifier 0 writes */
                e->pccr = (uint32_t)R(rt) & 0x800FFBFEu;
                int on0 = (e->pccr & 0x1E) && ((e->pccr >> 5) & 31) == 1, on1 = (e->pccr & 0x7800) && ((e->pccr >> 15) & 31) == 1;
                e->perf_en = (e->pccr >> 31) ? (on0 | (on1 << 1)) : 0;
            }
            break;
        }
        switch (rd) {
        case C0_CAUSE: e->cop0[rd] = (e->cop0[rd] & ~0x300u) | ((uint32_t)R(rt) & 0x300u); break;
        case C0_PRID: break;
        case C0_COUNT: e->cop0[rd] = (uint32_t)R(rt); break;
        default: e->cop0[rd] = (uint32_t)R(rt); break;
        }
        break;
    case 8: {   /* BC0F/BC0T/BC0FL/BC0TL: the condition is the DMAC's CPCOND */
        int c = dmac_cpcond();
        int cond = (rt & 1) ? c : !c;
        uint32_t tgt = g_ipc + 4 + ((uint32_t)(int32_t)(int16_t)op << 2);
        if (cond) { e->npc = tgt; e->branch_next = 1; }
        else if (rt & 2) { e->pc = e->npc; e->npc += 4; }
        else e->branch_next = 1;
        break;
    }
    case 16:
        switch (op & 63) {
        case 1: case 2: case 6: case 8: break;   /* TLBR/TLBWI/TLBWR/TLBP: the TLB is not modelled */
        case 24:   /* ERET */
            if (e->cop0[C0_STATUS] & 4) { e->pc = e->cop0[C0_ERROREPC]; e->cop0[C0_STATUS] &= ~4u; }
            else { e->pc = e->cop0[C0_EPC]; e->cop0[C0_STATUS] &= ~2u; }
            e->npc = e->pc + 4;
            break;
        case 56: e->cop0[C0_STATUS] |= 1u << 16; break;    /* EI */
        case 57: e->cop0[C0_STATUS] &= ~(1u << 16); break; /* DI */
        default: LOG("ee: unimplemented COP0 function %d at %08X", (int)(op & 63), g_ipc); break;
        }
        break;
    default: LOG("ee: unimplemented COP0 rs=%d at %08X", rs, g_ipc); break;
    }
}

/* ----------------------------------------------------------------- COP1 */
static void cop1(uint32_t op) {
    EE *e = &g_ee;
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, fs = (op >> 11) & 31;
    switch (rs) {
    case 0: if (rt) R(rt) = SEXT32(e->fpr[fs]); break;
    case 2: if (rt) R(rt) = SEXT32(ee_fcr_read(fs)); break;
    case 4: e->fpr[fs] = (uint32_t)R(rt); break;
    case 6: ee_fcr_write(fs, (uint32_t)R(rt)); break;
    case 8: {   /* BC1F, BC1T, BC1FL, BC1TL */
        int c = (e->fcr31 >> 23) & 1;
        /* a compare is not yet visible to a BC1x whose delay slot is itself a branch (hardware quirk the ps2autotests
         * show for BC1T); every other BC1x behind a compare sees the fresh result, as compilers rely on. The likely
         * forms too: hand-written collision code in the test disc does c.lt.s, one more instruction, then bc1tl, and
         * with the old condition bit there the player sank through the ground */
        if (e->fcc_wait) {
            uint32_t ds = ee_fetch(g_ipc + 4), o = ds >> 26;
            if (!(o == 1 || (o >= 2 && o <= 7) || (o >= 20 && o <= 23) || (o == 17 && ((ds >> 21) & 31) == 8) || (o == 0 && ((ds & 63) == 8 || (ds & 63) == 9)))) c = e->fcc_val;
        }
        int cond = (rt & 1) ? c : !c;
        uint32_t tgt = g_ipc + 4 + ((uint32_t)(int32_t)(int16_t)op << 2);
        if (cond) { e->npc = tgt; e->branch_next = 1; }
        else if (rt & 2) { e->pc = e->npc; e->npc += 4; }
        else e->branch_next = 1;
        break;
    }
    case 16: ee_fpu_s(op); break;
    case 20: ee_fpu_w(op); break;
    default: LOG("ee: unimplemented COP1 rs=%d at %08X", rs, g_ipc); break;
    }
}

/* ------------------------------------------------------------ main step */
void ee_exec_op(uint32_t op);
static void exec(uint32_t op) {
    EE *e = &g_ee;
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, sa = (op >> 6) & 31;
    int32_t simm = (int16_t)op;
    uint32_t uimm = op & 0xFFFF;
    uint32_t tgt_b = g_ipc + 4 + ((uint32_t)simm << 2);
    uint64_t v;

#define BRA(c) do { if (c) e->npc = tgt_b; e->branch_next = 1; } while (0)
#define BRL(c) do { if (c) { e->npc = tgt_b; e->branch_next = 1; } else { e->pc = e->npc; e->npc += 4; } } while (0)
#define LINK(n) do { R(n) = (uint64_t)g_ipc + 8; } while (0)
#define ADDR() ((uint32_t)(R(rs) + (uint32_t)simm))
#define LD(sz, conv) do { uint32_t a_ = ADDR(); if (rd_ok(a_, sz, &v) && rt) R(rt) = conv; } while (0)
#define OVF(r) do { ee_exception(12, 0); e->exc = 1; (void)(r); return; } while (0)

    switch (op >> 26) {
    case 0:
        switch (op & 63) {
        case 0: if (rd) R(rd) = SEXT32((uint32_t)R(rt) << sa); break;
        case 2: if (rd) R(rd) = SEXT32((uint32_t)R(rt) >> sa); break;
        case 3: if (rd) R(rd) = SEXT32((int32_t)R(rt) >> sa); break;
        case 4: if (rd) R(rd) = SEXT32((uint32_t)R(rt) << (R(rs) & 31)); break;
        case 6: if (rd) R(rd) = SEXT32((uint32_t)R(rt) >> (R(rs) & 31)); break;
        case 7: if (rd) R(rd) = SEXT32((int32_t)R(rt) >> (R(rs) & 31)); break;
        case 8: e->npc = (uint32_t)R(rs); e->branch_next = 1; break;
        case 9: { uint32_t t = (uint32_t)R(rs); if (rd) LINK(rd); e->npc = t; e->branch_next = 1; break; }
        case 10: if (!R(rt) && rd) R(rd) = R(rs); break;
        case 11: if (R(rt) && rd) R(rd) = R(rs); break;
        case 12: if (!ee_syscall()) { ee_exception(8, 0); e->exc = 1; } break;
        case 13: ee_exception(9, 0); e->exc = 1; break;
        case 15: break;
        case 16: if (rd) R(rd) = e->hi.d[0]; break;
        case 17: e->hi.d[0] = R(rs); break;
        case 18: if (rd) R(rd) = e->lo.d[0]; break;
        case 19: e->lo.d[0] = R(rs); break;
        case 20: if (rd) R(rd) = R(rt) << (R(rs) & 63); break;
        case 22: if (rd) R(rd) = R(rt) >> (R(rs) & 63); break;
        case 23: if (rd) R(rd) = (uint64_t)((int64_t)R(rt) >> (R(rs) & 63)); break;
        case 24: case 25: {
            int64_t p = (op & 1) ? (int64_t)((uint64_t)(uint32_t)R(rs) * (uint32_t)R(rt))
                                 : (int64_t)SEXT32(R(rs)) * SEXT32(R(rt));
            e->lo.sd[0] = SEXT32(p); e->hi.sd[0] = SEXT32(p >> 32);
            if (rd) R(rd) = e->lo.d[0];
            break;
        }
        case 26: { int64_t q, r; div32((int32_t)R(rs), (int32_t)R(rt), &q, &r); e->lo.sd[0] = q; e->hi.sd[0] = r; break; }
        case 27: { int64_t q, r; divu32((uint32_t)R(rs), (uint32_t)R(rt), &q, &r); e->lo.sd[0] = q; e->hi.sd[0] = r; break; }
        case 32: { int32_t a = (int32_t)R(rs), b = (int32_t)R(rt), s; if (add32ov(a, b, &s)) OVF(0); if (rd) R(rd) = SEXT32(s); break; }
        case 33: if (rd) R(rd) = SEXT32((uint32_t)R(rs) + (uint32_t)R(rt)); break;
        case 34: { int32_t a = (int32_t)R(rs), b = (int32_t)R(rt), s; if (sub32ov(a, b, &s)) OVF(0); if (rd) R(rd) = SEXT32(s); break; }
        case 35: if (rd) R(rd) = SEXT32((uint32_t)R(rs) - (uint32_t)R(rt)); break;
        case 36: if (rd) R(rd) = R(rs) & R(rt); break;
        case 37: if (rd) R(rd) = R(rs) | R(rt); break;
        case 38: if (rd) R(rd) = R(rs) ^ R(rt); break;
        case 39: if (rd) R(rd) = ~(R(rs) | R(rt)); break;
        case 40: if (rd) R(rd) = e->sa; break;
        case 41: e->sa = R(rs) & 0xF; break;   /* MTSA */
        case 42: if (rd) R(rd) = (int64_t)R(rs) < (int64_t)R(rt); break;
        case 43: if (rd) R(rd) = R(rs) < R(rt); break;
        case 44: { int64_t s; if (add64ov((int64_t)R(rs), (int64_t)R(rt), &s)) OVF(0); if (rd) R(rd) = (uint64_t)s; break; }
        case 45: if (rd) R(rd) = R(rs) + R(rt); break;
        case 46: { int64_t s; if (sub64ov((int64_t)R(rs), (int64_t)R(rt), &s)) OVF(0); if (rd) R(rd) = (uint64_t)s; break; }
        case 47: if (rd) R(rd) = R(rs) - R(rt); break;
        case 48: if ((int64_t)R(rs) >= (int64_t)R(rt)) { ee_exception(13, 0); e->exc = 1; } break;
        case 49: if (R(rs) >= R(rt)) { ee_exception(13, 0); e->exc = 1; } break;
        case 50: if ((int64_t)R(rs) < (int64_t)R(rt)) { ee_exception(13, 0); e->exc = 1; } break;
        case 51: if (R(rs) < R(rt)) { ee_exception(13, 0); e->exc = 1; } break;
        case 52: if (R(rs) == R(rt)) { ee_exception(13, 0); e->exc = 1; } break;
        case 54: if (R(rs) != R(rt)) { ee_exception(13, 0); e->exc = 1; } break;
        case 56: if (rd) R(rd) = R(rt) << sa; break;
        case 58: if (rd) R(rd) = R(rt) >> sa; break;
        case 59: if (rd) R(rd) = (uint64_t)((int64_t)R(rt) >> sa); break;
        case 60: if (rd) R(rd) = R(rt) << (sa + 32); break;
        case 62: if (rd) R(rd) = R(rt) >> (sa + 32); break;
        case 63: if (rd) R(rd) = (uint64_t)((int64_t)R(rt) >> (sa + 32)); break;
        default: ee_exception(10, 0); e->exc = 1; break;
        }
        break;
    case 1:
        switch (rt) {
        case 0: BRA((int64_t)R(rs) < 0); break;
        case 1: BRA((int64_t)R(rs) >= 0); break;
        case 2: BRL((int64_t)R(rs) < 0); break;
        case 3: BRL((int64_t)R(rs) >= 0); break;
        case 8: if ((int64_t)R(rs) >= simm) { ee_exception(13, 0); e->exc = 1; } break;
        case 9: if (R(rs) >= (uint64_t)(int64_t)simm) { ee_exception(13, 0); e->exc = 1; } break;
        case 10: if ((int64_t)R(rs) < simm) { ee_exception(13, 0); e->exc = 1; } break;
        case 11: if (R(rs) < (uint64_t)(int64_t)simm) { ee_exception(13, 0); e->exc = 1; } break;
        case 12: if ((int64_t)R(rs) == simm) { ee_exception(13, 0); e->exc = 1; } break;
        case 14: if ((int64_t)R(rs) != simm) { ee_exception(13, 0); e->exc = 1; } break;
        case 16: { int c = (int64_t)R(rs) < 0; LINK(31); BRA(c); break; }
        case 17: { int c = (int64_t)R(rs) >= 0; LINK(31); BRA(c); break; }
        case 18: { int c = (int64_t)R(rs) < 0; LINK(31); BRL(c); break; }
        case 19: { int c = (int64_t)R(rs) >= 0; LINK(31); BRL(c); break; }
        case 24: e->sa = (R(rs) ^ (uint64_t)(op & 0xFFFF)) & 15; break;   /* MTSAB */
        case 25: e->sa = ((R(rs) ^ (uint64_t)(op & 0xFFFF)) & 7) << 1; break;                                                           /* MTSAH */
        default: ee_exception(10, 0); e->exc = 1; break;
        }
        break;
    case 2: e->npc = ((g_ipc + 4) & 0xF0000000u) | ((op & 0x3FFFFFF) << 2); e->branch_next = 1; break;
    case 3: LINK(31); e->npc = ((g_ipc + 4) & 0xF0000000u) | ((op & 0x3FFFFFF) << 2); e->branch_next = 1; break;
    case 4: BRA(R(rs) == R(rt)); break;
    case 5: BRA(R(rs) != R(rt)); break;
    case 6: BRA((int64_t)R(rs) <= 0); break;
    case 7: BRA((int64_t)R(rs) > 0); break;
    case 8: { int32_t s; if (add32ov((int32_t)R(rs), simm, &s)) OVF(0); if (rt) R(rt) = SEXT32(s); break; }
    case 9: if (rt) R(rt) = SEXT32((uint32_t)R(rs) + (uint32_t)simm); break;
    case 10: if (rt) R(rt) = (int64_t)R(rs) < (int64_t)simm; break;
    case 11: if (rt) R(rt) = R(rs) < (uint64_t)(int64_t)simm; break;
    case 12: if (rt) R(rt) = R(rs) & uimm; break;
    case 13: if (rt) R(rt) = R(rs) | uimm; break;
    case 14: if (rt) R(rt) = R(rs) ^ uimm; break;
    case 15: if (rt) R(rt) = SEXT32(uimm << 16); break;
    case 16: cop0(op); break;
    case 17: cop1(op); break;
    case 18:
        if (rs == 8) {   /* BC2F, BC2T, BC2FL, BC2TL: the condition is "VU0 is running" */
            int c = vu_running(0), cond = (rt & 1) ? c : !c;
            uint32_t tgt = g_ipc + 4 + ((uint32_t)(int32_t)(int16_t)op << 2);
            if (cond) { e->npc = tgt; e->branch_next = 1; }
            else if (rt & 2) { e->pc = e->npc; e->npc += 4; }
            else e->branch_next = 1;
        } else vu0_cop2(op);
        break;
    case 20: BRL(R(rs) == R(rt)); break;
    case 21: BRL(R(rs) != R(rt)); break;
    case 22: BRL((int64_t)R(rs) <= 0); break;
    case 23: BRL((int64_t)R(rs) > 0); break;
    case 24: { int64_t s; if (add64ov((int64_t)R(rs), (int64_t)simm, &s)) OVF(0); if (rt) R(rt) = (uint64_t)s; break; }
    case 25: if (rt) R(rt) = R(rs) + (uint64_t)(int64_t)simm; break;
    case 26: {   /* LDL */
        uint32_t a = ADDR(); int n = a & 7; uint64_t w = ee_rd(a & ~7u, 8);
        if (rt) R(rt) = (R(rt) & (0x00FFFFFFFFFFFFFFull >> (n * 8))) | (w << (56 - n * 8));
        break;
    }
    case 27: {   /* LDR */
        uint32_t a = ADDR(); int n = a & 7; uint64_t w = ee_rd(a & ~7u, 8);
        if (rt) R(rt) = (R(rt) & (0xFFFFFFFFFFFFFF00ull << (56 - n * 8))) | (w >> (n * 8));
        break;
    }
    case 28: mmi(op); break;
    case 30: {   /* LQ */
        uint32_t a = ADDR() & ~15u; uint8_t *p = ram_ptr(a, 16);
        if (p) { if (rt) memcpy(&e->r[rt], p, 16); } else if (rt) ee_rd128(a, &e->r[rt]);
        break;
    }
    case 31: {   /* SQ */
        uint32_t a = ADDR() & ~15u; uint8_t *p = ram_ptr(a, 16);
        if (p) { memcpy(p, &e->r[rt], 16); ee_code_wr((uint32_t)(p - g_ee_ram), 16); } else ee_wr128(a, &e->r[rt]);
        break;
    }
    case 32: LD(1, (uint64_t)(int64_t)(int8_t)v); break;
    case 33: LD(2, (uint64_t)(int64_t)(int16_t)v); break;
    case 34: {   /* LWL */
        uint32_t a = ADDR(); int n = a & 3; uint32_t w = (uint32_t)ee_rd(a & ~3u, 4);
        uint32_t cur = (uint32_t)R(rt);
        if (rt) R(rt) = SEXT32((cur & (0x00FFFFFFu >> (n * 8))) | (w << (24 - n * 8)));
        break;
    }
    case 35: LD(4, (uint64_t)SEXT32(v)); break;
    case 36: LD(1, v); break;
    case 37: LD(2, v); break;
    case 38: {   /* LWR */
        uint32_t a = ADDR(); int n = a & 3; uint32_t w = (uint32_t)ee_rd(a & ~3u, 4);
        uint32_t cur = (uint32_t)R(rt);
        uint32_t m = (cur & (0xFFFFFF00u << (24 - n * 8))) | (w >> (n * 8));
        if (rt) R(rt) = n == 0 ? (uint64_t)SEXT32(m) : ((R(rt) & 0xFFFFFFFF00000000ull) | m);
        break;
    }
    case 39: LD(4, v); break;
    case 40: wr_ok(ADDR(), 1, R(rt)); break;
    case 41: wr_ok(ADDR(), 2, R(rt)); break;
    case 42: {   /* SWL */
        uint32_t a = ADDR(); int n = a & 3; uint32_t w = (uint32_t)ee_rd(a & ~3u, 4);
        ee_wr(a & ~3u, 4, (w & (0xFFFFFF00u << (n * 8))) | ((uint32_t)R(rt) >> (24 - n * 8)));
        break;
    }
    case 43: wr_ok(ADDR(), 4, R(rt)); break;
    case 44: {   /* SDL */
        uint32_t a = ADDR(); int n = a & 7; uint64_t w = ee_rd(a & ~7u, 8);
        ee_wr(a & ~7u, 8, (w & (0xFFFFFFFFFFFFFF00ull << (n * 8))) | (R(rt) >> (56 - n * 8)));
        break;
    }
    case 45: {   /* SDR */
        uint32_t a = ADDR(); int n = a & 7; uint64_t w = ee_rd(a & ~7u, 8);
        ee_wr(a & ~7u, 8, (w & (0x00FFFFFFFFFFFFFFull >> (56 - n * 8))) | (R(rt) << (n * 8)));
        break;
    }
    case 46: {   /* SWR */
        uint32_t a = ADDR(); int n = a & 3; uint32_t w = (uint32_t)ee_rd(a & ~3u, 4);
        ee_wr(a & ~3u, 4, (w & (0x00FFFFFFu >> (24 - n * 8))) | ((uint32_t)R(rt) << (n * 8)));
        break;
    }
    case 47: break;   /* CACHE */
    case 49: { uint32_t a = ADDR(); if (rd_ok(a, 4, &v)) e->fpr[rt] = (uint32_t)v; break; }
    case 51: break;   /* PREF */
    case 54: vu0_lqc2(op); break;
    case 62: vu0_sqc2(op); break;
    case 55: LD(8, v); break;
    case 57: wr_ok(ADDR(), 4, e->fpr[rt]); break;
    case 63: wr_ok(ADDR(), 8, R(rt)); break;
    default: ee_exception(10, 0); e->exc = 1; break;
    }
}

/* ------------------------------------------------------------- the run loop
 * Loop skipping (ee_loop.c): when the same backward branch has been taken eight times in a row, one more
 * iteration is run while its instructions are recorded, and ee_loop_skip() may then apply many further
 * iterations at once, exactly; a loop it has proven before is taken up again without either (ee_loop_again).
 * A loop that cannot be skipped is remembered (g_nope) so it is not analysed again and again. A slice that
 * starts inside the loop the last one skipped counts that loop as hit seven times already, so it is taken up at
 * its first branch instead of after eight more iterations. When skipping happens never changes the result
 * (what is skipped is exactly what interpreting gives), only how fast it comes.
 * PCX_NO_SPIN_SKIP=1 turns this off; a PCX_EE_TRACE run never skips, so traces stay complete. */
EELoopHits g_ee_loop_hits;   /* the recompiler (ee_jit.c) counts the hits inline */
#define g_loop g_ee_loop_hits
#define NOPE_N 1024          /* direct-mapped; with 32 entries the loops of a frame kept evicting each other */
static struct { uint32_t t, b; int fails; } g_nope[NOPE_N];
static struct { uint32_t t, b; } g_carry;   /* the loop skipped last in this slice (b 0: none) */
static uint32_t nope_slot(uint32_t b, uint32_t t) { uint32_t h = (b >> 2) * 0x9E3779B1u ^ (t >> 2); return (h ^ (h >> 15)) & (NOPE_N - 1); }

static void loop_skipped(EE *e, uint32_t b, uint32_t t, uint64_t d) {   /* d instructions were skipped */
    e->cycles += d;
    e->cop0[C0_COUNT] += (uint32_t)d;
    if (e->perf_en) { e->pcr[0] += (uint32_t)((e->perf_en & 1) * d); e->pcr[1] += (uint32_t)(((e->perf_en >> 1) & 1) * d); }
    g_carry.b = b; g_carry.t = t;
}

static inline uint32_t begin_instr(EE *e) {   /* fetch the next instruction and advance pc/npc */
    uint8_t *ip;
    uint32_t op;
    g_ipc = e->pc;
    ip = ram_ptr(g_ipc, 4);
    if (ip) memcpy(&op, ip, 4); else op = ee_fetch(g_ipc);
    e->in_delay = e->branch_next;
    e->branch_next = 0;
    e->pc = e->npc;
    e->npc += 4;
    e->exc = 0;
    return op;
}
static inline void run_instr(EE *e, uint32_t op) {   /* the cycle bookkeeping and the instruction itself */
    e->cycles++;
    e->cop0[C0_COUNT]++;
    if (e->perf_en) { e->pcr[0] += e->perf_en & 1; e->pcr[1] += (e->perf_en >> 1) & 1; }
    if (e->fcc_wait && --e->fcc_wait == 0) e->fcr31 = (e->fcr31 & ~0x00800000u) | (e->fcc_val ? 0x00800000u : 0);
    exec(op);
    e->r[0].d[0] = e->r[0].d[1] = 0;
}

/* The backward branch from b to t has just been executed (its delay slot is next); n instructions are left in
 * the slice. Returns the new n. */
int ee_loop_hit(EE *e, uint32_t b, uint32_t t, int n) {
    static EELoopPath path;
    Reg128 s0[32];
    int used = 0, k = (int)nope_slot(b, t);
    if (g_loop.t != t || g_loop.b != b) { g_loop.t = t; g_loop.b = b; g_loop.hits = 1; return n; }
    if (++g_loop.hits != 8) return n;
    if (g_nope[k].t == t && g_nope[k].b == b && g_nope[k].fails >= 3) return n;
    if (e->fcc_wait || n < 64) return n;
    {   /* proven before and still in the same run: no recording, no analysis */
        int len, iters = ee_loop_again(b, t, n, &len);
        if (iters > 0) {
            uint64_t d = (uint64_t)iters * (uint64_t)len;
            loop_skipped(e, b, t, d);
            g_loop.hits = 0;
            return n - (int)d;
        }
    }
    memcpy(s0, e->r, sizeof s0);
    path.len = 0;
    for (;;) {   /* one more iteration, recorded; it ends when the same branch is taken again */
        uint32_t op;
        if (n <= used || e->halted || e->idle || path.len == EE_LOOP_MAXPATH) { path.len = 0; break; }
        op = begin_instr(e);
        path.pc[path.len] = g_ipc; path.op[path.len++] = op;
        run_instr(e, op);
        used++;
        if (e->branch_next && !e->in_delay) {
            if (e->npc == g_ipc) { LOG("ee: infinite loop at %08X: stopping", g_ipc); e->halted = 1; path.len = 0; break; }
            if (e->npc < g_ipc) { if (g_ipc != b || e->npc != t) path.len = 0; break; }
        }
    }
    n -= used;
    g_loop.hits = 0;   /* count afresh: the next time this loop is entered (back to back with this one, no other backward branch between) it is looked at again */
    if (path.len < 3 || n / path.len < 2) return n;   /* the loop ended during the recorded iteration, or the slice is nearly over: nothing learnt */
    {
        int iters = ee_loop_skip(&path, s0, n / path.len);
        if (iters > 0) {
            uint64_t d = (uint64_t)iters * (uint64_t)path.len;
            loop_skipped(e, b, t, d);
            n -= (int)d;
            return n;
        }
        if (iters < 0) return n;   /* understood, just about to leave the loop: not a reason to give up on it */
    }
    if (g_nope[k].t != t || g_nope[k].b != b) { g_nope[k].t = t; g_nope[k].b = b; g_nope[k].fails = 0; }
    g_nope[k].fails++;
    return n;
}

void ee_exec_op(uint32_t op) { exec(op); }

void ee_run_slice(int n) {
    EE *e = &g_ee;
    static long trace = -1;
    static uint64_t trace_skip;
    static int spin_on = 1, blocks_on, jit_on;
    int blocks;
    if (trace < 0) {
        const char *s = getenv("PCX_EE_TRACE"), *k = getenv("PCX_EE_TRACE_SKIP"), *ns = getenv("PCX_NO_SPIN_SKIP");
        trace = s ? atol(s) : 0; trace_skip = k ? (uint64_t)atoll(k) : 0;
        spin_on = !(ns && *ns == '1') && !s;
        blocks_on = !s && ee_block_enabled();
        jit_on = blocks_on && ee_jit_enabled(spin_on);
    }
    if (g_carry.b) { g_loop.t = g_carry.t; g_loop.b = g_carry.b; g_loop.hits = 7; }   /* see g_carry */
    else { g_loop.t = g_loop.b = 0; g_loop.hits = 0; }   /* a slice starts counting afresh */
    g_carry.b = 0;
    blocks = blocks_on;
    while (n > 0 && !e->halted && !e->idle) {
        uint32_t op;
        /* a recompiled or cached block runs whole when the CPU is at a clean point and the slice has room for all of it */
        if (blocks && !e->branch_next && !e->fcc_wait && !e->perf_en) {
            int r = jit_on ? ee_jit_run(&n) : 0;
            if (r > 0) continue;
            if (r < 0) blocks = 0;   /* the slice ends inside the next recompiled block: step the rest of it */
            else {
                const struct Block *b = ee_block_find(e->pc);
                if (b && !ee_block_steps(b) && n >= ee_block_size(b)) { n = ee_block_run(b, n, spin_on); continue; }
            }
        }
        n--;
        op = begin_instr(e);
        if (trace > 0 && e->cycles >= trace_skip) { trace--; LOG("ee: %08X: %08X  v0=%llX a0=%llX ra=%llX", g_ipc, op, (unsigned long long)R(2), (unsigned long long)R(4), (unsigned long long)R(31)); }
        run_instr(e, op);
        if (e->branch_next && !e->in_delay && e->npc < g_ipc && spin_on) n = ee_loop_hit(e, g_ipc, e->npc, n);
        if (e->branch_next && e->npc == g_ipc && !e->in_delay) {   /* ".": nothing can ever change it (no interrupts yet) */
            LOG("ee: infinite loop at %08X: stopping", g_ipc);
            e->halted = 1;
        }
    }
}

/* PCX_EE_CHECK (ee_jit.c): the reference, the instruction steps of ee_run_slice above for k instructions */
int ee_ref_steps(int k, int n, int spin) {
    EE *e = &g_ee;
    for (int i = 0; i < k && n > 0 && !e->halted && !e->idle; i++) {
        uint32_t op;
        n--;
        op = begin_instr(e);
        run_instr(e, op);
        if (e->branch_next && !e->in_delay && e->npc < g_ipc && spin) n = ee_loop_hit(e, g_ipc, e->npc, n);
        if (e->branch_next && e->npc == g_ipc && !e->in_delay) { LOG("ee: infinite loop at %08X: stopping", g_ipc); e->halted = 1; }
    }
    return n;
}

/* save states: the registers (the whole EE structure is plain data) and the loop-skip memory. The block cache
 * (ee_block.c) is dropped after a load. The format keeps 32 entries of g_nope (its size before it grew; the
 * table only decides which loops are analysed, never a result): the rest starts empty after a load. */
void ee_cpu_state(StIO *s) {
    ST(s, g_ee); ST(s, g_ee_ipc); ST(s, g_loop);
    st_io(s, g_nope, 32 * sizeof g_nope[0]);
    if (st_loading(s)) { memset(g_nope + 32, 0, sizeof g_nope - 32 * sizeof g_nope[0]); g_carry.b = 0; ee_code_dirty(); }
}
