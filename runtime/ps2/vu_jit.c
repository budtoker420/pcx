/* VU0 and VU1 micro mode: the recompiler. A block is the run of instruction
 * pairs from a start address up to the delay slot of the first branch, the
 * pair after an E bit, or VU_JIT_MAXLEN pairs. It becomes x64 code (Windows
 * x64 calling convention) that does for each pair what vu.c's step() does, in
 * the same order and with the same cycle count; what step() works out at run
 * time is worked out once per block where it can be proven to give the same
 * answer (analyse()). Blocks are cached by start address and checked against
 * the micro memory words they were made from after anything wrote there.
 * PCX_VU_INTERP=1 runs the interpreter only; PCX_VU_CHECK=1 runs every call
 * in both and logs the first difference (registers, flags, pipeline, data
 * memory, XGKICKs, cycles). */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <intrin.h>
#include "ee.h"
#include "ps2_hw.h"
#include "vu.h"

int g_vu_jit;
int g_vu_check;
static int g_sse41;   /* SSE4.1 (blendps): the upper instructions emitted as x64 need it */
static int g_avx;     /* AVX, enabled by the system: a register copy and the operation on it are emitted as one */

/* ------------------------------------------------------------ the code buffer and the block cache */
#define CODE_SIZE (64u << 20)
#define BLOCK_ROOM (128u << 10)  /* more than the most code one block can need */
#define MAX_VERSIONS 8           /* blocks kept per start address (programs uploaded in turn to the same place) */

typedef struct JBlock {
    uint32_t epoch, len;         /* epoch: g_epoch[unit] when last found to match micro memory */
    const void *body;            /* the code (the generated code reads epoch and body) */
    struct JBlock *next;         /* other code that was at this address */
    uint32_t words[2 * VU_JIT_MAXLEN];   /* lo, hi of each pair as compiled */
} JBlock;

static uint8_t *g_code;
static size_t g_code_used;
static JBlock *g_tab[2][2048];
static uint32_t g_epoch[2] = { 1, 1 };
static uint64_t g_compiled;
static size_t g_max_block;   /* the largest block so far, in bytes (check mode logs it) */

static void emit_common(void);
static void jit_selftest(void);
static void flush_all(void) {
    for (int u = 0; u < 2; u++)
        for (int i = 0; i < 2048; i++) {
            JBlock *b = g_tab[u][i];
            while (b) { JBlock *n = b->next; free(b); b = n; }
            g_tab[u][i] = NULL;
        }
    g_code_used = 0;
    emit_common();
}

void vu_jit_dirty(int unit) { g_epoch[unit & 1]++; }

void vu_jit_reset(void) {
    static int inited;
    if (!inited) {
        inited = 1;
        const char *e = getenv("PCX_VU_INTERP");
        g_vu_jit = !(e && atoi(e));
        e = getenv("PCX_VU_CHECK");
        g_vu_check = e && atoi(e);
        int r[4];
        __cpuid(r, 1);
        g_sse41 = (r[2] >> 19) & 1;
        e = getenv("PCX_VU_NOAVX");
        g_avx = !(e && atoi(e)) && (r[2] >> 27 & 1) && (r[2] >> 28 & 1) && (_xgetbv(0) & 6) == 6;   /* OSXSAVE, AVX, XMM and YMM state saved */
        if (g_vu_jit) {
            g_code = VirtualAlloc(NULL, CODE_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (!g_code) { g_vu_jit = 0; LOG("vu: no memory for the recompiler, interpreting"); }
            else host_prof_code(g_code, CODE_SIZE);
        }
        if (g_vu_jit && g_vu_check) {
            LOG("vu: PCX_VU_CHECK=1, every recompiled run is compared with the interpreter");
            vu_jx_selftest();
            if (g_sse41) jit_selftest();
        }
    }
    if (g_code) flush_all();
    g_epoch[0]++; g_epoch[1]++;
}

/* ------------------------------------------------------------ x64 emitter */
enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum { CC_B = 2, CC_AE = 3, CC_E = 4, CC_NE = 5, CC_BE = 6, CC_A = 7, CC_L = 12, CC_GE = 13, CC_LE = 14, CC_G = 15 };
typedef struct { uint8_t *p; int pend; } Em;   /* pend: a register copy not emitted yet (xmov): (to + 1) | (from + 1) << 8 */

static void mflush(Em *e) {   /* the copy as movdqa to, from */
    if (!e->pend) return;
    int d = (e->pend & 0xFF) - 1, s = (e->pend >> 8) - 1;
    e->pend = 0;
    *e->p++ = 0x66; *e->p++ = 0x0F; *e->p++ = 0x6F; *e->p++ = (uint8_t)(0xC0 | (d << 3) | s);
}
static void e1(Em *e, unsigned b) { if (e->pend) mflush(e); *e->p++ = (uint8_t)b; }
static void e4(Em *e, uint32_t v) { memcpy(e->p, &v, 4); e->p += 4; }
static void e8(Em *e, uint64_t v) { memcpy(e->p, &v, 8); e->p += 8; }
static void rex(Em *e, int w, int r, int b) {
    int x = (w ? 8 : 0) | ((r & 8) ? 4 : 0) | ((b & 8) ? 1 : 0);
    if (x) e1(e, 0x40 | x);
}
static void opc(Em *e, unsigned op) { if (op > 0xFF) e1(e, op >> 8); e1(e, op & 0xFF); }
/* a displacement takes one byte when it fits, and the code is fetched and decoded by the byte: the Vu is addressed
 * from VU_BIAS into it (rbx) and the constants from 128 into them (rdi) so that the busiest ones do fit */
static void disp(Em *e, int regbase, int32_t d) {   /* the modrm byte (its reg and rm fields in regbase) and [base + d] */
    if (d >= -128 && d <= 127) { e1(e, 0x40 | regbase); e1(e, (unsigned)d & 0xFF); }
    else { e1(e, 0x80 | regbase); e4(e, (uint32_t)d); }
}
static void mem_op(Em *e, int w, unsigned op, int reg, int32_t d) {   /* op reg, [rbx + d] */
    rex(e, w, reg, 0); opc(e, op);
    disp(e, ((reg & 7) << 3) | RBX, d);
}
static void rr(Em *e, int w, unsigned op, int reg, int rm) {           /* op with modrm reg, rm (registers) */
    rex(e, w, reg, rm); opc(e, op);
    e1(e, 0xC0 | ((reg & 7) << 3) | (rm & 7));
}
static void ld64(Em *e, int r, int32_t d) { mem_op(e, 1, 0x8B, r, d); }
static void st64(Em *e, int r, int32_t d) { mem_op(e, 1, 0x89, r, d); }
static void ld32(Em *e, int r, int32_t d) { mem_op(e, 0, 0x8B, r, d); }
static void st32(Em *e, int r, int32_t d) { mem_op(e, 0, 0x89, r, d); }
static void st32i(Em *e, int32_t d, uint32_t v) { mem_op(e, 0, 0xC7, 0, d); e4(e, v); }
static void cmp32i8(Em *e, int32_t d, int v) { mem_op(e, 0, 0x83, 7, d); e1(e, (unsigned)v & 0xFF); }
static void mov64(Em *e, int dst, int src) { rr(e, 1, 0x89, src, dst); }
static void mov32(Em *e, int dst, int src) { rr(e, 0, 0x89, src, dst); }
static void cmp64(Em *e, int a, int b) { rr(e, 1, 0x39, b, a); }        /* flags of a - b */
static void cmova64(Em *e, int dst, int src) { rr(e, 1, 0x0F47, dst, src); }
static void test32(Em *e, int a, int b) { rr(e, 0, 0x85, b, a); }
static void inc64(Em *e, int r) { rex(e, 1, 0, r); e1(e, 0xFF); e1(e, 0xC0 | (r & 7)); }
static void movi32(Em *e, int r, uint32_t v) { if (r & 8) e1(e, 0x41); e1(e, 0xB8 + (r & 7)); e4(e, v); }
static void movi64(Em *e, int r, uint64_t v) { e1(e, 0x48 | ((r & 8) ? 1 : 0)); e1(e, 0xB8 + (r & 7)); e8(e, v); }
static void call(Em *e, const void *fn) { movi64(e, RAX, (uint64_t)(uintptr_t)fn); e1(e, 0xFF); e1(e, 0xD0); }
static uint8_t *jcc(Em *e, int cc) { e1(e, 0x0F); e1(e, 0x80 | cc); e4(e, 0); return e->p; }   /* forward; patch() later */
static uint8_t *jmp(Em *e) { e1(e, 0xE9); e4(e, 0); return e->p; }
static void patch(uint8_t *at, const uint8_t *target) { int32_t d = (int32_t)(target - at); memcpy(at - 4, &d, 4); }
static void setcc(Em *e, int cc, int r) { e1(e, 0x0F); e1(e, 0x90 | cc); e1(e, 0xC0 | (r & 7)); }   /* al, cl, dl */

/* SSE: pfx 0x66, 0xF3, 0xF2 or 0; op the opcode bytes from 0F on (0F xx, 0F 38 xx, 0F 3A xx); xmm0-xmm7 only */
static void sse_op(Em *e, unsigned pfx, uint32_t op, int reg, int rm) {
    if (pfx) e1(e, pfx);
    rex(e, 0, reg, rm);
    if (op > 0xFFFF) e1(e, op >> 16);
    e1(e, (op >> 8) & 0xFF); e1(e, op & 0xFF);
}
/* With AVX a copy and the operation that follows on the copy (movdqa t, a; pand t, b) are one instruction (vpand t, a,
 * b): xmov only notes the copy, and the next instruction emitted either takes it up in its VEX form, if it is one of
 * the two-operand operations below with the copy as its destination, or the copy is emitted first as it was (e1).
 * The 128-bit VEX forms compute the same lanes; they also clear the upper halves of the ymm registers, which
 * nothing here uses, so no state is left for the SSE code around to trip over. xmm0-xmm7 only. */
static int vex_two(unsigned pfx, uint32_t op);
static void vex(Em *e, unsigned pfx, uint32_t op, int v) {   /* the VEX prefix (v: the second register operand) and the opcode byte */
    unsigned pp = pfx == 0x66 ? 1 : pfx == 0xF3 ? 2 : pfx == 0xF2 ? 3 : 0, nv = (unsigned)(~v & 15) << 3;
    e->pend = 0;
    if (op <= 0xFFFF) { e1(e, 0xC5); e1(e, 0x80 | nv | pp); }
    else { e1(e, 0xC4); e1(e, 0xE0 | ((op >> 8) == 0x0F38 ? 2 : 3)); e1(e, nv | pp); }
    e1(e, op & 0xFF);
}
static int pend_to(const Em *e, int x) { return e->pend && (e->pend & 0xFF) - 1 == x; }
static void xrr(Em *e, unsigned pfx, uint32_t op, int x, int y) {
    if (pend_to(e, x) && vex_two(pfx, op)) {   /* x = from op y (y the copy itself: from op from) */
        int s = (e->pend >> 8) - 1;
        vex(e, pfx, op, s); e1(e, 0xC0 | ((x & 7) << 3) | ((y == x ? s : y) & 7));
        return;
    }
    sse_op(e, pfx, op, x, y); e1(e, 0xC0 | ((x & 7) << 3) | (y & 7));
}
static void xrri(Em *e, unsigned pfx, uint32_t op, int x, int y, int imm) { xrr(e, pfx, op, x, y); e1(e, (unsigned)imm); }
static void xrm(Em *e, unsigned pfx, uint32_t op, int x, int base, int32_t d) {   /* base: rbx, rsi or rdi */
    if (pend_to(e, x) && vex_two(pfx, op)) { vex(e, pfx, op, (e->pend >> 8) - 1); disp(e, ((x & 7) << 3) | (base & 7), d); return; }
    sse_op(e, pfx, op, x, base); disp(e, ((x & 7) << 3) | (base & 7), d);
}
static void xsh(Em *e, uint32_t op, int ext, int x, int n) {   /* a shift by n */
    if (pend_to(e, x)) {   /* x = from shifted: the destination goes in the prefix, the source in modrm */
        int s = (e->pend >> 8) - 1;
        vex(e, 0x66, op, x); e1(e, 0xC0 | (ext << 3) | (s & 7)); e1(e, (unsigned)n);
        return;
    }
    sse_op(e, 0x66, op, 0, x); e1(e, 0xC0 | (ext << 3) | (x & 7)); e1(e, (unsigned)n);
}
enum {   /* with the 66 prefix unless noted */
    MOVDQU = 0x0F6F /* F3: load */, MOVDQU_ST = 0x0F7F /* F3 */, MOVDQA = 0x0F6F, MOVD = 0x0F6E, PAND = 0x0FDB, PANDN = 0x0FDF,
    POR = 0x0FEB, PXOR = 0x0FEF, PADDD = 0x0FFE, PSUBD = 0x0FFA, PCMPEQD = 0x0F76, PCMPGTD = 0x0F66, PSHUFD = 0x0F70,
    PUNPCKLDQ = 0x0F62, PUNPCKHDQ = 0x0F6A, PACKSSDW = 0x0F6B, PACKSSWB = 0x0F63, PMOVMSKB = 0x0FD7, PMAXUD = 0x0F383F,
    PTEST = 0x0F3817, BLENDPS = 0x0F3A0C, PSHIFT = 0x0F72 /* ext 2 srl, 4 sra, 6 sll */, PMINUD = 0x0F383B,
    PMAXSD = 0x0F383D, PABSD = 0x0F381E, PSHUFB = 0x0F3800,
    MOVMSKPS = 0x0F50 /* no prefix */, MULPS = 0x0F59 /* no prefix */, ADDPS = 0x0F58 /* no prefix */,
    CVTDQ2PS = 0x0F5B /* no prefix */, CVTTPS2DQ = 0x0F5B /* F3 */,
};
static void x66(Em *e, uint32_t op, int x, int y) { xrr(e, 0x66, op, x, y); }
static int vex_two(unsigned pfx, uint32_t op) {   /* dest = dest op source, with a VEX form dest = first op source */
    if (pfx == 0) return op == MULPS || op == ADDPS;
    if (pfx != 0x66) return 0;
    switch (op) {
    case PAND: case PANDN: case POR: case PXOR: case PADDD: case PSUBD: case PCMPEQD: case PCMPGTD: case PUNPCKLDQ:
    case PUNPCKHDQ: case PACKSSDW: case PACKSSWB: case PMAXUD: case PMINUD: case PMAXSD: case PSHUFB: case BLENDPS: return 1;
    default: return 0;
    }
}
static void xmov(Em *e, int d, int s) {   /* d = s */
    if (g_avx) { mflush(e); e->pend = (d + 1) | (s + 1) << 8; } else x66(e, MOVDQA, d, s);
}
/* constants for the SSE code, 16 bytes each, at the start of the code buffer (rdi points there in generated code) */
enum { K_ABS, K_MANT, K_SIGN, K_FMAXM, K_MIN, K_EXP, K_E2, K_E25, K_E125S, K_E158S, K_REV, K_MXCSR, K_ITOF, K_FTOI = K_ITOF + 3,
       K_LM = K_FTOI + 3, K_COUNT = K_LM + 16 };
#define KOFF(k) ((int32_t)(k) * 16)
#define MXCSR_VU 0xFFC0u   /* all exceptions masked, denormal inputs are zero (DAZ), round toward zero, flush to zero */
static void konst(uint32_t *k) {
    /* (K_E2, K_E25: 2 and 25 as exponent fields; K_E125S, K_E158S: 125 and 158 with the sign bit, see fm_add) */
    static const uint32_t v[] = { 0x7FFFFFFFu, 0x007FFFFFu, 0x80000000u, 0x7F7FFFFEu, 0x00800000u, 0x7F800000u, 2u << 23, 25u << 23,
                                  125u << 23 | 0x80000000u, 158u << 23 | 0x80000000u };
    for (int i = 0; i < K_REV; i++) for (int l = 0; l < 4; l++) k[i * 4 + l] = v[i];
    k[K_REV * 4 + 0] = 0x00010203u; k[K_REV * 4 + 1] = 0x04050607u; k[K_REV * 4 + 2] = 0x08090A0Bu; k[K_REV * 4 + 3] = 0x80808080u;
    k[K_MXCSR * 4] = MXCSR_VU; k[K_MXCSR * 4 + 1] = k[K_MXCSR * 4 + 2] = k[K_MXCSR * 4 + 3] = 0;
    static const uint32_t sc[6] = { 0x3D800000u, 0x39800000u, 0x38000000u, 0x41800000u, 0x45800000u, 0x47000000u };   /* 2^-4, -12, -15, 4, 12, 15 */
    for (int i = 0; i < 6; i++) for (int l = 0; l < 4; l++) k[(K_ITOF + i) * 4 + l] = sc[i];
    for (int m = 0; m < 16; m++) for (int l = 0; l < 4; l++) k[(K_LM + m) * 4 + l] = (m >> l & 1) ? 0xFFFFFFFFu : 0;
}
static void xk(Em *e, unsigned pfx, uint32_t op, int x, int k) { xrm(e, pfx, op, x, RDI, KOFF(k) - 128); }

#define VU_BIAS 512
#define OFF(f) ((int32_t)offsetof(Vu, f) - VU_BIAS)
#define OFF_RDY(r, l) (OFF(vf_rdy) + ((r) * 4 + (l)) * 8)

/* ------------------------------------------------------------ analysis */
typedef struct {
    uint32_t lo, hi, pc;
    uint8_t ibit, br, ebit, dt, dslot, eslot, obs, tmp, up_nop, lo_nop, nchk;
    uint8_t chk_reg[16], chk_lane[16];   /* operand lanes that may still be in flight: the stall is checked at run time */
    VuNeed nd;
} JIns;

static int lmask(int dest) { return ((dest & 8) >> 3) | ((dest & 4) >> 1) | ((dest & 2) << 1) | ((dest & 1) << 3); }
static int lkey(uint32_t lo) { return (int)((((lo >> 6) & 31) << 2) | (lo & 3)); }   /* the special lower ops (lo & 0x3C == 0x3C) */
static int is_branch(uint32_t lo) {
    if (lo & 0x80000000u) return 0;
    switch (lo >> 25) {
    case 0x20: case 0x21: case 0x24: case 0x25: case 0x28: case 0x29: case 0x2C: case 0x2D: case 0x2E: case 0x2F: return 1;
    default: return 0;
    }
}
/* the VF register and lanes an upper instruction may write (0: none, or ACC) */
static int up_dest(uint32_t hi, int *lanes) {
    int f = hi & 63, lm = lmask((hi >> 21) & 15), ft = (hi >> 16) & 31, fd = (hi >> 6) & 31, c = f & 3;
    if (f < 0x30) { *lanes = f == 0x2E ? 7 : lm; return fd; }          /* OPMSUB writes xyz whatever the dest field says */
    if (fd == 4 || fd == 5 || (fd == 7 && c == 1)) { *lanes = lm; return ft; }   /* ITOF, FTOI, ABS */
    *lanes = 0; return 0;
}
static int up_reads_q(uint32_t hi) {
    int f = hi & 63, sh = (hi >> 6) & 31, c = f & 3;
    if (f < 0x1C) return 0;
    if (f < 0x30) return f == 0x1C || f == 0x20 || f == 0x21 || f == 0x24 || f == 0x25;
    return (sh == 7 && c == 0) || ((sh == 8 || sh == 9) && !(c & 2));
}
/* the VF register and lanes a lower instruction may write */
static int lo_dest(uint32_t lo, int *lanes) {
    int lm = lmask((lo >> 21) & 15), ft = (lo >> 16) & 31;
    *lanes = lm;
    if (!(lo & 0x80000000u)) return (lo >> 25) == 0 ? ft : 0;              /* LQ */
    if ((lo & 0x3C) != 0x3C) return 0;
    switch (lkey(lo)) {
    case 48: case 49: case 52: case 54: case 61: case 64: case 65: case 100: return ft;   /* MOVE MR32 LQI LQD MFIR RNEXT RGET MFP */
    default: return 0;
    }
}
/* does the lower instruction read or write VF registers (its fs/ft fields) at all */
static int lo_touches_vf(uint32_t lo) {
    if (!(lo & 0x80000000u)) return (lo >> 25) <= 1;                      /* LQ, SQ */
    if ((lo & 0x3C) != 0x3C) return 0;                                     /* IADD ISUB IADDI IAND IOR */
    switch (lkey(lo)) {
    case 59: case 62: case 63: case 104: case 105: case 108: case 123: return 0;   /* WAITQ ILWR ISWR XTOP XITOP XGKICK WAITP */
    default: return 1;
    }
}
/* does the lower instruction's C routine leave the VU (XGKICK): it runs with the host's MXCSR. The EFU's sine, arc
 * tangents and exponential are listed from when they used libm; they are integer code now, and listing them is harmless */
static int lo_hostfp(uint32_t lo) {
    if (!(lo & 0x80000000u) || (lo & 0x3C) != 0x3C) return 0;
    switch (lkey(lo)) {
    case 108: case 116: case 117: case 124: case 125: case 126: return 1;   /* XGKICK EATANxy EATANxz ESIN EATAN EEXP */
    default: return 0;
    }
}
/* What the lower instruction reads or writes of MAC, status, clip (OBS_FLAGS), Q and P. step() lands the due results
 * before every pair; the block lands them only before a pair that needs them and when it exits (landing is in order
 * and the Q and P results commute with the flag queue, so landing only Q or only P early gives the same state). */
enum { OBS_FLAGS = 1, OBS_Q = 2, OBS_P = 4, OBS_ALL = 7 };
static int lo_obs(uint32_t lo) {
    if (!(lo & 0x80000000u)) {
        uint32_t op = lo >> 25;
        if (op >= 0x14 && op <= 0x17) return OBS_FLAGS | OBS_Q;                    /* FS*: status has the divider's bits */
        return op >= 0x10 && op <= 0x1C ? OBS_FLAGS : 0;                            /* FC*, FM*, FCGET */
    }
    if ((lo & 0x3C) != 0x3C) return 0;
    switch (lkey(lo)) {
    case 48: case 49: case 52: case 53: case 54: case 55: case 59: case 60: case 61: case 62: case 63:
    case 64: case 65: case 66: case 67: case 104: case 105: case 108: case 123: return 0;
    case 56: case 57: case 58: return OBS_Q;                                         /* DIV SQRT RSQRT */
    case 100: case 112: case 113: case 114: case 115: case 116: case 117: case 118:
    case 120: case 121: case 122: case 124: case 125: case 126: return OBS_P;         /* MFP, the EFU */
    default: return OBS_ALL;                                                         /* anything unknown */
    }
}

/* Stalls. step() waits until every operand lane is ready (vf_rdy, set to the writer's cycle + 4). Inside a block a
 * lane last written k pairs earlier (k >= 4) is ready: the cycle count has grown by at least k since. A lane not
 * written in the block was written at the latest by the pair before the block (cycle c - 1 at block entry c, ready
 * at c + 3), so from the block's fourth pair on it is ready too. Only the remaining lanes are checked at run time. */
static int analyse(int unit, uint32_t start, JIns *ins) {
    uint32_t mask = unit ? 0x7FF : 0x1FF;
    const uint32_t *w = vu_micro_words(unit);
    int len = VU_JIT_MAXLEN;
    for (int j = 0; j < VU_JIT_MAXLEN; j++) {
        JIns *in = &ins[j];
        memset(in, 0, sizeof *in);
        in->pc = (start + (uint32_t)j) & mask;
        in->lo = w[in->pc * 2]; in->hi = w[in->pc * 2 + 1];
        in->ibit = (uint8_t)(in->hi >> 31);
        in->br = !in->ibit && is_branch(in->lo);
        in->ebit = (in->hi >> 30) & 1;
        in->dt = (in->hi & 0x18000000u) != 0;
        if (j > 0 && ins[j - 1].br && in->br) { len = j; break; }   /* a branch in a delay slot: left to the interpreter */
        in->dslot = j > 0 && ins[j - 1].br;
        in->eslot = j > 0 && ins[j - 1].ebit;
        if (in->dslot || in->eslot) { len = j + 1; break; }
    }
    int8_t lastw[32][4];
    memset(lastw, -1, sizeof lastw);
    for (int j = 0; j < len; j++) {
        JIns *in = &ins[j];
        vu_need_decode(&in->nd, in->hi, in->lo);
        for (int i = 0; i < in->nd.n; i++)
            for (int l = 0; l < 4; l++) {
                int r = in->nd.reg[i];
                if (!(in->nd.lanes[i] >> l & 1)) continue;
                int k = lastw[r][l];
                if (k < 0 ? j >= 3 : j - k >= 4) continue;
                int dup = 0;
                for (int m = 0; m < in->nchk; m++) dup |= in->chk_reg[m] == r && in->chk_lane[m] == l;
                if (!dup) { in->chk_reg[in->nchk] = (uint8_t)r; in->chk_lane[in->nchk] = (uint8_t)l; in->nchk++; }
            }
        in->up_nop = (in->hi & 0x7FF) == 0x2FF;
        in->lo_nop = in->ibit || ((in->lo & 0x800007FFu) == 0x8000033Cu && ((in->lo >> 16) & 31) == 0);   /* NOP: MOVE to VF0 */
        int ul, ll, ur = up_dest(in->hi, &ul), lr = in->ibit ? 0 : lo_dest(in->lo, &ll);
        /* the lower instruction reads the upper's source values and its own writes are overwritten by the upper's:
         * when both touch one register the upper result is held back until the lower one is done */
        in->tmp = !in->up_nop && !in->lo_nop && ur && lo_touches_vf(in->lo) && (ur == (int)((in->lo >> 11) & 31) || ur == (int)((in->lo >> 16) & 31));
        in->obs = (uint8_t)((up_reads_q(in->hi) ? OBS_Q : 0) | (in->lo_nop ? 0 : lo_obs(in->lo)));
        for (int l = 0; l < 4; l++) {
            if (ur && (ul >> l & 1)) lastw[ur][l] = (int8_t)j;
            if (lr && (ll >> l & 1)) lastw[lr][l] = (int8_t)j;
        }
    }
    return len;
}

/* ------------------------------------------------------------ code generation */
/* Registers in generated code: rbx = the Vu, rsi = its data memory, r12 = the cycle limit, r13 = u->cyc (written
 * back before every call), r14d = pairs run so far in this call, r15 = the most pairs this call may run, ebp = 16
 * times the flag queue's next slot ((pq_head + pq_n) & 15; see "The flag queue" below). A block
 * that ends normally goes straight on to the block at the next address when that one is compiled and current
 * (micro memory cannot change during a call), the cycle budget is not spent and r14 + VU_JIT_MAXLEN <= r15;
 * otherwise it returns through g_exit_pump, which lands the results step() would have landed by then. */
typedef int (*EnterFn)(Vu *u, uint64_t limit, uint64_t maxpairs, const void *body);
static EnterFn g_enter[2];
static uint8_t *g_exit_pump, *g_exit_stop;

#define OFF_VI(n) (OFF(vi) + (n) * 2)
#define OFF_VF(r, l) (OFF(vf) + ((r) * 4 + (l)) * 4)
static void ld16z(Em *e, int r, int32_t d) { mem_op(e, 0, 0x0FB7, r, d); }
static void ld16s(Em *e, int r, int32_t d) { mem_op(e, 0, 0x0FBF, r, d); }
static void st16(Em *e, int r, int32_t d) { e1(e, 0x66); mem_op(e, 0, 0x89, r, d); }
static void addw_i8(Em *e, int32_t d, int v) { e1(e, 0x66); mem_op(e, 0, 0x83, 0, d); e1(e, (unsigned)v & 0xFF); }
static void alu_ri(Em *e, int ext, int r, uint32_t v) {   /* add 0, or 1, and 4, sub 5, cmp 7 */
    if ((int32_t)v >= -128 && (int32_t)v <= 127) { rr(e, 0, 0x83, ext, r); e1(e, v & 0xFF); }   /* (the byte is sign-extended) */
    else { rr(e, 0, 0x81, ext, r); e4(e, v); }
}
static void alu_rr(Em *e, unsigned op, int dst, int src) { rr(e, 0, op, src, dst); }        /* add 01, or 09, and 21, sub 29, cmp 39 */
static void shl_ri(Em *e, int r, int n) { rr(e, 0, 0xC1, 4, r); e1(e, (unsigned)n); }
static void mem_sa(Em *e, int w, unsigned op, int reg, int32_t d) {   /* op reg, [rsi + rax + d] */
    rex(e, w, reg, 0); opc(e, op);
    if (d >= -128 && d <= 127) { e1(e, 0x44 | ((reg & 7) << 3)); e1(e, 0x06); e1(e, (unsigned)d & 0xFF); }
    else { e1(e, 0x84 | ((reg & 7) << 3)); e1(e, 0x06); e4(e, (uint32_t)d); }
}
static void jcc_to(Em *e, int cc, const uint8_t *t) { patch(jcc(e, cc), t); }
static void jmp_to(Em *e, const uint8_t *t) { patch(jmp(e), t); }
static void add_r14(Em *e, int n) { e1(e, 0x41); e1(e, 0x83); e1(e, 0xC6); e1(e, (unsigned)n); }
static void push_all(Em *e) { e1(e, 0x53); e1(e, 0x55); e1(e, 0x56); e1(e, 0x57); e1(e, 0x41); e1(e, 0x54); e1(e, 0x41); e1(e, 0x55); e1(e, 0x41); e1(e, 0x56); e1(e, 0x41); e1(e, 0x57); }
static void pop_all(Em *e) { e1(e, 0x41); e1(e, 0x5F); e1(e, 0x41); e1(e, 0x5E); e1(e, 0x41); e1(e, 0x5D); e1(e, 0x41); e1(e, 0x5C); e1(e, 0x5F); e1(e, 0x5E); e1(e, 0x5D); e1(e, 0x5B); }

static void mem_bi(Em *e, int w, unsigned op, int reg, int idx, int32_t d) {   /* op reg, [rbx + idx + d] */
    int x = (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((idx & 8) ? 2 : 0);
    if (x) e1(e, 0x40 | x);
    opc(e, op);
    if (d >= -128 && d <= 127) { e1(e, 0x44 | ((reg & 7) << 3)); e1(e, ((idx & 7) << 3) | RBX); e1(e, (unsigned)d & 0xFF); }
    else { e1(e, 0x84 | ((reg & 7) << 3)); e1(e, ((idx & 7) << 3) | RBX); e4(e, (uint32_t)d); }
}
/* The flag queue. step() lands the results that are due before every pair, one at a time. Generated code lands them
 * only where something can see the difference (before a pair that reads the flags, and when it returns), so the
 * queue fills up in between, and it is emptied in batches:
 * - g_land (called with rdx = the cycle; changes rax, rcx, r8, r10 and r11) walks the due entries with the head and
 *   the count in registers and works the status out once. Landing MAC values m1..mk one after another leaves
 *   mac = mk and status = (status & 0xFF0) | any(mk) | (any(m1) | ... | any(mk)) << 6, any() being the four "some
 *   lane has it" bits: each landing replaces bits 0-3 and only adds to the sticky bits 6-9. And any(m1) | ... |
 *   any(mk) = any(m1 | ... | mk), so the loop only ORs the values together. CLIP results (rare) go to the clip
 *   flags one by one, in order; they and the MAC results do not touch the same state.
 * - A push writes its slot through ebp and counts it; it does not look at the count. That is safe because the count
 *   is bounded where the code is made (Gen.qb): at most QB_ENTRY entries when a block starts (vu_jit_run and the
 *   end of every block see to that), one more per instruction that pushes, and when the bound reaches 16 the due
 *   entries are landed first (q_room). After a landing at cycle c the queue holds only results made in the cycles
 *   c - 3 to c - 1, at most one each (every one is ready 4 cycles after its pair, and pairs take a cycle each), so
 *   at most 3; the landing a block makes before going on to the next is at the last pair's cycle and leaves at
 *   most 4. So the queue is never full at a push and pend_add's overflow case, which the interpreter never reaches
 *   either, does not arise. */
#define QB_ENTRY 8
static uint8_t *g_land;
static void emit_tail(Em *e) {   /* ebp = 16 * ((pq_head + pq_n) & 15) */
    ld32(e, RBP, OFF(pq_head)); mem_op(e, 0, 0x03, RBP, OFF(pq_n)); alu_ri(e, 4, RBP, 15); shl_ri(e, RBP, 4);
}
static void emit_land_q(Em *e, int c) {   /* Q, when due by cycle c */
    cmp32i8(e, OFF(q_busy), 0); uint8_t *a = jcc(e, CC_E);
    mem_op(e, 1, 0x39, c, OFF(q_rdy)); uint8_t *b = jcc(e, CC_A);              /* q_rdy > c: not yet */
    ld32(e, RAX, OFF(q_new)); st32(e, RAX, OFF(q)); st32i(e, OFF(q_busy), 0);
    ld32(e, RAX, OFF(q_flg)); mov32(e, RCX, RAX); shl_ri(e, RCX, 6); alu_rr(e, 0x09, RAX, RCX);
    ld32(e, RCX, OFF(status)); alu_ri(e, 4, RCX, ~0x30u); alu_rr(e, 0x09, RCX, RAX); st32(e, RCX, OFF(status));
    patch(a, e->p); patch(b, e->p);
}
static void emit_land_p(Em *e, int c) {   /* P, when due by cycle c */
    cmp32i8(e, OFF(p_busy), 0); uint8_t *a = jcc(e, CC_E);
    mem_op(e, 1, 0x39, c, OFF(p_rdy)); uint8_t *b = jcc(e, CC_A);
    ld32(e, RAX, OFF(p_new)); st32(e, RAX, OFF(p)); st32i(e, OFF(p_busy), 0);
    patch(a, e->p); patch(b, e->p);
}
static void emit_land(Em *e) {
    g_land = e->p;
    ld32(e, RCX, OFF(pq_n)); test32(e, RCX, RCX); uint8_t *empty = jcc(e, CC_E);
    ld32(e, R8, OFF(pq_head)); shl_ri(e, R8, 4);
    mem_bi(e, 1, 0x39, RDX, R8, OFF(pq)); uint8_t *later = jcc(e, CC_A);   /* pq[head].rdy > cycle: nothing is due */
    /* ecx = count, r8 = 16 * head, r10d = the MAC entries landed ORed together, r11d = the last (-1: none); an entry's
     * word is mac | kind << 16 | clip << 24, so of both only the low half counts */
    alu_rr(e, 0x31, R10, R10); movi32(e, R11, 0xFFFFFFFFu);
    uint8_t *loop = e->p;                                                     /* the entry at r8 is due */
    mem_bi(e, 0, 0x80, 7, R8, OFF(pq) + 10); e1(e, 1);                      /* cmp byte [kind], 1 */
    uint8_t *clip = jcc(e, CC_NE);
    mem_bi(e, 0, 0x8B, R11, R8, OFF(pq) + 8);                               /* mov r11d, [mac, kind, clip] */
    alu_rr(e, 0x09, R10, R11);
    uint8_t *next = e->p;
    alu_ri(e, 0, R8, 16); alu_ri(e, 4, R8, 0xF0);
    alu_ri(e, 5, RCX, 1); uint8_t *done = jcc(e, CC_E);
    mem_bi(e, 1, 0x39, RDX, R8, OFF(pq)); jcc_to(e, CC_BE, loop);
    patch(done, e->p);
    rr(e, 0, 0xC1, 5, R8); e1(e, 4);                                         /* shr r8d, 4 */
    st32(e, R8, OFF(pq_head)); st32(e, RCX, OFF(pq_n));
    test32(e, R11, R11); uint8_t *nomac = jcc(e, 8);                        /* js: no MAC result among them */
    alu_ri(e, 4, R11, 0xFFFF);
    st32(e, R11, OFF(mac));
    /* any() of both at once: the last value in bits 0-15, the OR in bits 16-31. x |= x >> 2, x |= x >> 1 leaves in
     * bit 4k the OR of nibble k (bits from the upper half only reach bits 14 and 15 of the lower, never a bit 4k);
     * times 0x1248 gathers bits 0, 4, 8, 12 at 12-15 and bits 16, 20, 24, 28 at 28-31 (no two partial products
     * meet, so no carries) */
    shl_ri(e, R10, 16); alu_rr(e, 0x09, R10, R11);
    mov32(e, RCX, R10); rr(e, 0, 0xC1, 5, RCX); e1(e, 2); alu_rr(e, 0x09, R10, RCX);    /* shr ecx, 2 */
    mov32(e, RCX, R10); rr(e, 0, 0xC1, 5, RCX); e1(e, 1); alu_rr(e, 0x09, R10, RCX);    /* shr ecx, 1 */
    alu_ri(e, 4, R10, 0x11111111u);
    rr(e, 0, 0x69, R10, R10); e4(e, 0x1248);                                             /* imul r10d, r10d, 0x1248 */
    mov32(e, RAX, R10); rr(e, 0, 0xC1, 5, RAX); e1(e, 12); alu_ri(e, 4, RAX, 15);       /* any(last) */
    rr(e, 0, 0xC1, 5, R10); e1(e, 28); shl_ri(e, R10, 6);                                /* any(all) << 6 */
    ld32(e, RCX, OFF(status)); alu_ri(e, 4, RCX, 0xFF0); alu_rr(e, 0x09, RCX, RAX); alu_rr(e, 0x09, RCX, R10);
    st32(e, RCX, OFF(status));
    uint8_t *qp = jmp(e);
    patch(clip, e->p);                                                        /* clip = (clip << 6 | c) & 0xFFFFFF */
    mem_bi(e, 0, 0x0FB6, RAX, R8, OFF(pq) + 11);                             /* movzx eax, byte [clip] */
    mem_op(e, 0, 0xC1, 4, OFF(clip)); e1(e, 6);                              /* shl dword [clip], 6 */
    mem_op(e, 0, 0x09, RAX, OFF(clip));                                      /* or [clip], eax */
    mem_op(e, 0, 0x81, 4, OFF(clip)); e4(e, 0xFFFFFF);                       /* and dword [clip], 0xFFFFFF */
    jmp_to(e, next);
    patch(empty, e->p); patch(later, e->p); patch(nomac, e->p); patch(qp, e->p);
    emit_land_q(e, RDX);
    emit_land_p(e, RDX);
    e1(e, 0xC3);
    while ((uintptr_t)e->p & 15) e1(e, 0xCC);
}
static void call_land(Em *e, int c) {   /* everything due by cycle c (r13 or rdx) */
    if (c != RDX) mov64(e, RDX, c);
    e1(e, 0xE8); e4(e, 0); patch(e->p, g_land);
}
static void emit_pump(Em *e, int c, int obs) {
    if ((obs & OBS_FLAGS) || (obs & (OBS_Q | OBS_P)) == (OBS_Q | OBS_P)) call_land(e, c);
    else if (obs & OBS_Q) emit_land_q(e, c);
    else if (obs & OBS_P) emit_land_p(e, c);
}

/* The stack frame of generated code: 32 bytes of shadow space for the calls, the host's MXCSR, a held-back upper
 * result, and xmm6 and xmm7 (the Windows x64 convention has the callee keep them) */
enum { FR_MX = 0x20, FR_STASH = 0x30, FR_X6 = 0x40, FR_X7 = 0x50, FR_SIZE = 0x68 };
static void xrsp(Em *e, unsigned pfx, uint32_t op, int x, int32_t d) {   /* op xmm, [rsp + d] */
    sse_op(e, pfx, op, x, RSP); e1(e, 0x84 | ((x & 7) << 3)); e1(e, 0x24); e4(e, (uint32_t)d);
}
static void mxcsr_host(Em *e) { e1(e, 0x0F); e1(e, 0xAE); e1(e, 0x94); e1(e, 0x24); e4(e, FR_MX); }          /* ldmxcsr [rsp + FR_MX] */
static void mxcsr_vu(Em *e) { e1(e, 0x0F); e1(e, 0xAE); disp(e, (2 << 3) | RDI, KOFF(K_MXCSR) - 128); }      /* ldmxcsr [rdi + K_MXCSR] */
static void prologue(Em *e) {   /* eight pushes and the frame keep rsp 16-byte aligned at the calls */
    push_all(e);
    e1(e, 0x48); e1(e, 0x83); e1(e, 0xEC); e1(e, FR_SIZE);
    xrsp(e, 0xF3, MOVDQU_ST, 6, FR_X6); xrsp(e, 0xF3, MOVDQU_ST, 7, FR_X7);
    e1(e, 0x0F); e1(e, 0xAE); e1(e, 0x9C); e1(e, 0x24); e4(e, FR_MX);                                     /* stmxcsr [rsp + FR_MX] */
    e1(e, 0x48); e1(e, 0x8D); e1(e, 0x99); e4(e, VU_BIAS);        /* lea rbx, [rcx + VU_BIAS] */
    movi64(e, RDI, (uint64_t)(uintptr_t)g_code + 128);
    mxcsr_vu(e);
}
static void epilogue(Em *e) {
    mxcsr_host(e);
    xrsp(e, 0xF3, MOVDQU, 6, FR_X6); xrsp(e, 0xF3, MOVDQU, 7, FR_X7);
    e1(e, 0x48); e1(e, 0x83); e1(e, 0xC4); e1(e, FR_SIZE);
    pop_all(e);
    e1(e, 0xC3);
}

static void emit_common(void) {
    Em em = { g_code }, *e = &em;
    konst((uint32_t *)e->p); e->p += KOFF(K_COUNT);
    for (int unit = 0; unit < 2; unit++) {
        g_enter[unit] = (EnterFn)(void *)e->p;
        prologue(e);
        mov64(e, R12, RDX); mov64(e, R15, R8); ld64(e, R13, OFF(cyc));
        emit_tail(e);
        e1(e, 0x45); e1(e, 0x31); e1(e, 0xF6);                   /* xor r14d, r14d */
        movi64(e, RSI, (uint64_t)(uintptr_t)vu_data_mem(unit));
        e1(e, 0x41); e1(e, 0xFF); e1(e, 0xE1);                   /* jmp r9 */
        while ((uintptr_t)e->p & 15) e1(e, 0xCC);
    }
    emit_land(e);
    g_exit_pump = e->p;
    st64(e, R13, OFF(cyc));
    e1(e, 0x49); e1(e, 0x8D); e1(e, 0x55); e1(e, 0xFF);           /* lea rdx, [r13 - 1]: the last pair's cycle */
    call_land(e, RDX);
    g_exit_stop = e->p;                                          /* the unit stopped: u->cyc is already right */
    mov32(e, RAX, R14);
    epilogue(e);
    while ((uintptr_t)e->p & 15) e1(e, 0xCC);
    g_code_used = (size_t)(e->p - g_code);
}

typedef struct {
    Em e;
    JIns *ins;
    int len, synced, unit;
    int qb;                               /* the most entries the flag queue can hold at this point */
    uint32_t mask;
    uint8_t *exit_at[VU_JIT_MAXLEN];      /* jump to the exit stub after pair j */
    uint8_t *win;                         /* VU0: the jump taken when an address falls in the VU1 register window */
    int nslow;
    struct { uint8_t *from, *back; uint32_t hi; int tmp; } slow[VU_JIT_MAXLEN];   /* FMAC operands the SSE code does not take */
} Gen;

static void sync_cyc(Gen *g) { if (!g->synced) { st64(&g->e, R13, OFF(cyc)); g->synced = 1; } }
static void vu_arg(Em *e) { e1(e, 0x48); e1(e, 0x8D); e1(e, 0x8B); e4(e, (uint32_t)-VU_BIAS); }   /* lea rcx, [rbx - VU_BIAS]: the Vu */
static void call_u(Gen *g, const void *fn) { sync_cyc(g); vu_arg(&g->e); call(&g->e, fn); }
static void call_u_imm(Gen *g, const void *fn, uint32_t a) { sync_cyc(g); vu_arg(&g->e); movi32(&g->e, RDX, a); call(&g->e, fn); }
/* before an instruction that pushes a flag result (r13 = its cycle): with no room for certain, land what is due */
static void q_room(Gen *g) {
    if (g->qb >= 16) { call_land(&g->e, R13); g->qb = 3; }
    g->qb++;
}

static void set_rdy(Em *e, int r, int lm) {   /* the lanes written by a lower instruction are ready four cycles on */
    e1(e, 0x49); e1(e, 0x8D); e1(e, 0x55); e1(e, 0x04);           /* lea rdx, [r13 + 4] */
    for (int l = 0; l < 4; l++) if (lm >> l & 1) st64(e, RDX, OFF_RDY(r, l));
}
static void vaddr(Em *e, int reg, int32_t imm) {   /* eax = VU1 data memory offset of vi[reg] + imm */
    if (!reg) { movi32(e, RAX, ((uint32_t)imm & 0x3FF) << 4); return; }
    ld16z(e, RAX, OFF_VI(reg));
    if (imm) alu_ri(e, 0, RAX, (uint32_t)imm);
    alu_ri(e, 4, RAX, 0x3FF);
    shl_ri(e, RAX, 4);
}
/* eax = data memory offset of vi[reg] + imm; on VU0 an address with bit 0x400 set (VU1's registers) jumps to g->win,
 * where the C routine does the whole instruction */
static void vaddr_g(Gen *g, int reg, int32_t imm) {
    Em *e = &g->e;
    if (g->unit) { vaddr(e, reg, imm); return; }
    if (!reg) {
        if (imm & 0x400) g->win = jmp(e);
        movi32(e, RAX, ((uint32_t)imm & 0xFF) << 4);
        return;
    }
    ld16z(e, RAX, OFF_VI(reg));
    if (imm) alu_ri(e, 0, RAX, (uint32_t)imm);
    e1(e, 0xA9); e4(e, 0x400);                                   /* test eax, 0x400 */
    g->win = jcc(e, CC_NE);
    alu_ri(e, 4, RAX, 0xFF);
    shl_ri(e, RAX, 4);
}
static void vf_from_mem(Em *e, int ft, int lm) {
    if (lm == 15) { mem_sa(e, 0, 0x0F10, 0, 0); mem_op(e, 0, 0x0F11, 0, OFF_VF(ft, 0)); }   /* movups via xmm0 */
    else for (int l = 0; l < 4; l++) if (lm >> l & 1) { mem_sa(e, 0, 0x8B, RDX, 4 * l); st32(e, RDX, OFF_VF(ft, l)); }
    set_rdy(e, ft, lm);
}
static void mem_from_vf(Em *e, int fs, int lm) {
    if (lm == 15) { mem_op(e, 0, 0x0F10, 0, OFF_VF(fs, 0)); mem_sa(e, 0, 0x0F11, 0, 0); }
    else for (int l = 0; l < 4; l++) if (lm >> l & 1) { ld32(e, RDX, OFF_VF(fs, l)); mem_sa(e, 0, 0x89, RDX, 4 * l); }
}

static void emit_branch(Gen *g, const JIns *in) {
    Em *e = &g->e;
    uint32_t lo = in->lo;
    int it = (lo >> 16) & 15, is = (lo >> 11) & 15;
    uint32_t tgt = (in->pc + 1 + (uint32_t)(((int32_t)(lo << 21)) >> 21)) & g->mask, link = (in->pc + 2) & g->mask;
    uint8_t *skip = NULL;
    switch (lo >> 25) {
    case 0x20: break;                                                                       /* B */
    case 0x21: if (it) { movi32(e, RAX, link); st16(e, RAX, OFF_VI(it)); } break;          /* BAL */
    case 0x24: case 0x25:                                                                   /* JR, JALR (target read before the link is written) */
        ld16z(e, RAX, OFF_VI(is)); alu_ri(e, 4, RAX, g->mask); st32(e, RAX, OFF(br_target)); st32i(e, OFF(br_pending), 1);
        if ((lo >> 25) == 0x25 && it) { movi32(e, RAX, link); st16(e, RAX, OFF_VI(it)); }
        return;
    case 0x28: case 0x29:                                                                   /* IBEQ, IBNE */
        ld16z(e, RAX, OFF_VI(is)); ld16z(e, RCX, OFF_VI(it)); alu_rr(e, 0x39, RAX, RCX);
        skip = jcc(e, (lo >> 25) == 0x28 ? CC_NE : CC_E); break;
    default:                                                                                /* IBLTZ, IBGTZ, IBLEZ, IBGEZ */
        ld16s(e, RAX, OFF_VI(is)); test32(e, RAX, RAX);
        skip = jcc(e, (lo >> 25) == 0x2C ? CC_GE : (lo >> 25) == 0x2D ? CC_LE : (lo >> 25) == 0x2E ? CC_G : CC_L); break;
    }
    st32i(e, OFF(br_target), tgt); st32i(e, OFF(br_pending), 1);
    if (skip) patch(skip, e->p);
}

/* the lower instruction as x64; 0 when it is left to vu_jx_lo (VU0's memory window, flags, DIV, EFU, XGKICK...) */
static int emit_lower_x(Gen *g, const JIns *in) {
    Em *e = &g->e;
    uint32_t lo = in->lo;
    int dest = (lo >> 21) & 15, lm = lmask(dest), ft = (lo >> 16) & 31, fs = (lo >> 11) & 31, fd = (lo >> 6) & 31;
    int it = ft & 15, is = fs & 15, id = fd & 15, vu1 = g->unit, fsf = (lo >> 21) & 3;
    int one = dest & 8 ? 0 : dest & 4 ? 1 : dest & 2 ? 2 : 3;   /* the lane ILW and ILWR read */
    int32_t imm11 = ((int32_t)(lo << 21)) >> 21;
    uint32_t imm15 = (lo & 0x7FF) | (((lo >> 21) & 15) << 11), imm12 = (lo & 0x7FF) | (((lo >> 21) & 1) << 11);
    if (in->br) { emit_branch(g, in); return 1; }
    if (!(lo & 0x80000000u)) {
        switch (lo >> 25) {
        case 0x00: if (ft) { vaddr_g(g, is, imm11); vf_from_mem(e, ft, lm); } return 1;                                   /* LQ */
        case 0x01: vaddr_g(g, it, imm11); mem_from_vf(e, fs, lm); return 1;                                               /* SQ */
        case 0x04: if (it) { vaddr_g(g, is, imm11); mem_sa(e, 0, 0x0FB7, RDX, 4 * one); st16(e, RDX, OFF_VI(it)); } return 1;   /* ILW */
        case 0x05: vaddr_g(g, is, imm11); ld16z(e, RDX, OFF_VI(it));                                    /* ISW */
            for (int l = 0; l < 4; l++) if (lm >> l & 1) mem_sa(e, 0, 0x89, RDX, 4 * l);
            return 1;
        case 0x08: case 0x09:                                                                                              /* IADDIU, ISUBIU */
            if (it) { ld16z(e, RAX, OFF_VI(is)); alu_ri(e, (lo >> 25) == 0x08 ? 0 : 5, RAX, imm15); st16(e, RAX, OFF_VI(it)); }
            return 1;
        /* the flag instructions (the due results were landed before the pair) */
        case 0x10: case 0x12:                                                                                              /* FCEQ, FCAND */
            alu_rr(e, 0x31, RAX, RAX);
            if ((lo >> 25) == 0x10) mem_op(e, 0, 0x81, 7, OFF(clip)); else mem_op(e, 0, 0xF7, 0, OFF(clip));         /* cmp / test [clip], imm */
            e4(e, lo & 0xFFFFFF);
            setcc(e, (lo >> 25) == 0x10 ? CC_E : CC_NE, RAX); st16(e, RAX, OFF_VI(1));
            return 1;
        case 0x11: st32i(e, OFF(clip), lo & 0xFFFFFF); return 1;                                                           /* FCSET */
        case 0x13:                                                                                                         /* FCOR */
            alu_rr(e, 0x31, RAX, RAX); ld32(e, RCX, OFF(clip)); alu_ri(e, 1, RCX, lo & 0xFFFFFF); alu_ri(e, 4, RCX, 0xFFFFFF);
            alu_ri(e, 7, RCX, 0xFFFFFF); setcc(e, CC_E, RAX); st16(e, RAX, OFF_VI(1));
            return 1;
        case 0x14:                                                                                                         /* FSEQ */
            if (it) { alu_rr(e, 0x31, RAX, RAX); ld32(e, RCX, OFF(status)); alu_ri(e, 4, RCX, 0xFFF); alu_ri(e, 7, RCX, imm12); setcc(e, CC_E, RAX); st16(e, RAX, OFF_VI(it)); }
            return 1;
        case 0x15: ld32(e, RAX, OFF(status)); alu_ri(e, 4, RAX, 0x3F); alu_ri(e, 1, RAX, imm12 & 0xFC0); st32(e, RAX, OFF(status)); return 1;   /* FSSET */
        case 0x16: if (it) { ld32(e, RAX, OFF(status)); alu_ri(e, 4, RAX, imm12); st16(e, RAX, OFF_VI(it)); } return 1;  /* FSAND */
        case 0x17: if (it) { ld32(e, RAX, OFF(status)); alu_ri(e, 4, RAX, 0xFFF); alu_ri(e, 1, RAX, imm12); st16(e, RAX, OFF_VI(it)); } return 1;   /* FSOR */
        case 0x18:                                                                                                         /* FMEQ */
            if (it) { alu_rr(e, 0x31, RAX, RAX); ld16z(e, RCX, OFF_VI(is)); mem_op(e, 0, 0x39, RCX, OFF(mac)); setcc(e, CC_E, RAX); st16(e, RAX, OFF_VI(it)); }
            return 1;
        case 0x1A: case 0x1B:                                                                                              /* FMAND, FMOR */
            if (it) { ld32(e, RAX, OFF(mac)); ld16z(e, RCX, OFF_VI(is)); alu_rr(e, (lo >> 25) == 0x1A ? 0x21 : 0x09, RAX, RCX); st16(e, RAX, OFF_VI(it)); }
            return 1;
        case 0x1C: if (it) { ld32(e, RAX, OFF(clip)); alu_ri(e, 4, RAX, 0xFFF); st16(e, RAX, OFF_VI(it)); } return 1;    /* FCGET */
        default: return 0;
        }
    }
    switch (lo & 63) {
    case 0x30: case 0x31: case 0x34: case 0x35:                                                                            /* IADD ISUB IAND IOR */
        if (id) {
            static const uint8_t op[6] = { 0x01, 0x29, 0, 0, 0x21, 0x09 };
            ld16z(e, RAX, OFF_VI(is)); ld16z(e, RCX, OFF_VI(it)); alu_rr(e, op[(lo & 63) - 0x30], RAX, RCX); st16(e, RAX, OFF_VI(id));
        }
        return 1;
    case 0x32:                                                                                                             /* IADDI */
        if (it) { ld16z(e, RAX, OFF_VI(is)); alu_ri(e, 0, RAX, (uint32_t)(((int32_t)(lo << 21)) >> 27)); st16(e, RAX, OFF_VI(it)); }
        return 1;
    case 0x3C: case 0x3D: case 0x3E: case 0x3F:
        switch (lkey(lo)) {
        case 48:                                                                                                           /* MOVE */
            if (ft) { for (int l = 0; l < 4; l++) if (lm >> l & 1) { ld32(e, RAX, OFF_VF(fs, l)); st32(e, RAX, OFF_VF(ft, l)); } set_rdy(e, ft, lm); }
            return 1;
        case 49:                                                                                                           /* MR32 */
            if (ft) {
                static const int rg[4] = { RAX, RCX, RDX, R8 };
                for (int l = 0; l < 4; l++) if (lm >> l & 1) ld32(e, rg[l], OFF_VF(fs, (l + 1) & 3));
                for (int l = 0; l < 4; l++) if (lm >> l & 1) st32(e, rg[l], OFF_VF(ft, l));
                set_rdy(e, ft, lm);
            }
            return 1;
        case 52: vaddr_g(g, is, 0); if (ft) vf_from_mem(e, ft, lm); if (is) addw_i8(e, OFF_VI(is), 1); return 1;   /* LQI */
        case 53: vaddr_g(g, it, 0); mem_from_vf(e, fs, lm); if (it) addw_i8(e, OFF_VI(it), 1); return 1;         /* SQI */
        case 54: if (!vu1) return 0; if (is) addw_i8(e, OFF_VI(is), -1); vaddr(e, is, 0); if (ft) vf_from_mem(e, ft, lm); return 1; /* LQD */
        case 55: if (!vu1) return 0; if (it) addw_i8(e, OFF_VI(it), -1); vaddr(e, it, 0); mem_from_vf(e, fs, lm); return 1;        /* SQD */
        case 59: case 123: return 1;                                                                                       /* WAITQ, WAITP: the stall came first */
        case 60: if (it) { ld16z(e, RAX, OFF_VF(fs, fsf)); st16(e, RAX, OFF_VI(it)); } return 1;                           /* MTIR */
        case 61:                                                                                                           /* MFIR */
            if (ft) { ld16s(e, RAX, OFF_VI(is)); for (int l = 0; l < 4; l++) if (lm >> l & 1) st32(e, RAX, OFF_VF(ft, l)); set_rdy(e, ft, lm); }
            return 1;
        case 100:                                                                                                          /* MFP */
            if (ft) { ld32(e, RAX, OFF(p)); for (int l = 0; l < 4; l++) if (lm >> l & 1) st32(e, RAX, OFF_VF(ft, l)); set_rdy(e, ft, lm); }
            return 1;
        case 62: if (it) { vaddr_g(g, is, 0); mem_sa(e, 0, 0x0FB7, RDX, 4 * one); st16(e, RDX, OFF_VI(it)); } return 1;   /* ILWR */
        case 63: vaddr_g(g, is, 0); ld16z(e, RDX, OFF_VI(it));                                          /* ISWR */
            for (int l = 0; l < 4; l++) if (lm >> l & 1) mem_sa(e, 0, 0x89, RDX, 4 * l);
            return 1;
        default: return 0;
        }
    default: return 0;
    }
}

static int emit_lower(Gen *g, const JIns *in) {
    Em *e = &g->e;
    g->win = NULL;
    if (!emit_lower_x(g, in)) return 0;
    if (g->win) {   /* VU0 reaching into VU1's registers */
        uint8_t *done = jmp(e);
        patch(g->win, e->p);
        st64(e, R13, OFF(cyc)); vu_arg(e); movi32(e, RDX, in->lo);
        call(e, (const void *)vu_jx_lo);
        patch(done, e->p);
    }
    return 1;
}

/* xmm x = the word at [rbx + d] in all four lanes */
static void xbcast(Em *e, int x, int32_t d) {
    if (g_avx) { e1(e, 0xC4); e1(e, 0xE2); e1(e, 0x79); e1(e, 0x18); disp(e, ((x & 7) << 3) | RBX, d); }   /* vbroadcastss */
    else { xrm(e, 0x66, MOVD, x, RBX, d); xrri(e, 0x66, PSHUFD, x, x, 0); }
}
/* pend_add(u, kind, mac, clip, cycle + 4) with eax = mac | kind << 16 | clip << 24: there is room (q_room) */
static void emit_pend(Em *e, int rdx_set) {   /* rdx_set: rdx already holds the cycle + 4 (set_rdy just ran) */
    if (!rdx_set) { e1(e, 0x49); e1(e, 0x8D); e1(e, 0x55); e1(e, 0x04); }       /* lea rdx, [r13 + 4] */
    mem_bi(e, 1, 0x89, RDX, RBP, OFF(pq));
    mem_bi(e, 0, 0x89, RAX, RBP, OFF(pq) + 8);
    alu_ri(e, 0, RBP, 16); alu_ri(e, 4, RBP, 0xF0);
    mem_op(e, 0, 0xFF, 0, OFF(pq_n));                                           /* inc dword [pq_n] */
}
/* xmm r to vf[fd] (the lanes in lm; fd > 0), ready four cycles on */
static void emit_vf_store(Em *e, int r, int fd, int lm, int tmp) {
    if (lm != 15) { xrm(e, 0xF3, MOVDQU, tmp, RBX, OFF_VF(fd, 0)); xrri(e, 0x66, BLENDPS, tmp, r, lm); r = tmp; }
    xrm(e, 0xF3, MOVDQU_ST, r, RBX, OFF_VF(fd, 0));
    set_rdy(e, fd, lm);
}
/* CLIP: x, y, z of fs against +|w| and -|w| of ft, compared as sign-magnitude integers (exponent 0 is zero) */
static void emit_clip(Gen *g, uint32_t hi) {
    Em *e = &g->e;
    int ft = (hi >> 16) & 31, fs = (hi >> 11) & 31;
    q_room(g);
    xrm(e, 0xF3, MOVDQU, 0, RBX, OFF_VF(fs, 0));
    xbcast(e, 1, OFF_VF(ft, 3));
    xmov(e, 2, 0); xk(e, 0x66, PAND, 2, K_ABS);
    xmov(e, 3, 2); xk(e, 0x66, PCMPGTD, 3, K_MANT); x66(e, PAND, 2, 3);       /* |S|, 0 when the exponent is 0 */
    xsh(e, PSHIFT, 4, 0, 31); x66(e, PXOR, 2, 0); x66(e, PSUBD, 2, 0);              /* signed */
    xk(e, 0x66, PAND, 1, K_ABS); xmov(e, 3, 1); xk(e, 0x66, PCMPGTD, 3, K_MANT); x66(e, PAND, 1, 3);   /* |w| */
    x66(e, PXOR, 4, 4); x66(e, PSUBD, 4, 1);                                         /* -|w| */
    xmov(e, 5, 2); x66(e, PCMPGTD, 5, 1);                                     /* S > |w| */
    x66(e, PCMPGTD, 4, 2);                                                           /* S < -|w| */
    xmov(e, 0, 5); x66(e, PUNPCKLDQ, 0, 4); x66(e, PUNPCKHDQ, 5, 4);
    xrr(e, 0, MOVMSKPS, RAX, 0); xrr(e, 0, MOVMSKPS, RCX, 5);
    alu_ri(e, 4, RCX, 3); shl_ri(e, RCX, 4); alu_rr(e, 0x09, RAX, RCX);
    shl_ri(e, RAX, 24); alu_ri(e, 1, RAX, 2u << 16);
    emit_pend(e, 0);
}
/* ------------------------------------------------------------ FMAC operations as SSE
 * The generated code runs with MXCSR = MXCSR_VU, so a float multiply or add gives the exactly computed result cut
 * toward zero to 24 bits, as the VU does, with operands whose exponent is 0 read as zero (DAZ) and results under
 * 2^-126 coming out as signed zeros (FTZ; exponent-0 results are also zeroed here). What the host floats cannot
 * hold goes to the C routine (vu.c, exact double arithmetic): a lane in the dest mask whose product or sum comes
 * out as 0x7F7FFFFF or more. That is where round toward zero stops (an overflow gives 0x7F7FFFFF), and it is also
 * what an operand of exponent 255 gives: to the host that is an infinity or a NaN, a product or sum of one is one
 * again (exponent 255), and the cut below never touches it (it is never the smaller operand). So the test looks at
 * the results only. For an add the smaller operand first loses the bits more than two places below the larger
 * one's last (the VU's two guard bits), as in fadd. */
static void kmov(Em *e, int x, int k) { xk(e, 0x66, MOVDQA, x, k); }
static void kop(Em *e, uint32_t op, int x, int k) { xk(e, 0x66, op, x, k); }
static void xsrc(Em *e, int x, uint32_t hi, int src) {   /* x = the second operand */
    int ft = (hi >> 16) & 31;
    if (src == US_FT) { xrm(e, 0xF3, MOVDQU, x, RBX, OFF_VF(ft, 0)); return; }
    xbcast(e, x, src == US_BC ? OFF_VF(ft, hi & 3) : src == US_I ? OFF(i) : OFF(q));
}
/* x6 = a * b (a in x0, b in x1), x4 = |a * b| as the host gave it, x5 = underflow lanes, x7 = zero lanes; x0-x3 are free after */
static void fm_mul(Em *e) {
    xmov(e, 3, 0); xrr(e, 0, MULPS, 3, 1);
    xmov(e, 5, 0); kop(e, PAND, 5, K_ABS);
    xmov(e, 6, 1); kop(e, PAND, 6, K_ABS);
    x66(e, PMINUD, 5, 6);
    xmov(e, 6, 3); kop(e, PAND, 6, K_ABS); xmov(e, 4, 6);
    kmov(e, 7, K_MIN); x66(e, PCMPGTD, 7, 6);                    /* zero result */
    kop(e, PCMPGTD, 5, K_MANT); x66(e, PAND, 5, 7);              /* both operands nonzero, result zero: underflow */
    xmov(e, 6, 7); kop(e, PAND, 6, K_ABS); x66(e, PANDN, 6, 3);   /* the zero lanes keep their sign only */
}
/* a += b: x4 (the largest |result| so far, as the host gave it) and x5 (underflow lanes) are updated (set when first),
 * x7 = zero lanes; t0-t3 are free registers */
static void fm_add(Em *e, int a, int b, int first, int t0, int t1, int t2, int t3) {
    xmov(e, t0, a); kop(e, PAND, t0, K_ABS);
    xmov(e, t1, b); kop(e, PAND, t1, K_ABS);
    /* The exponent difference d = ea - eb stays in the exponent field (d << 23). The bits to drop are n = |d| - 2,
     * none below 0 and all of them from 24 on, and the mask is -2^n, made as the float -2^n and converted: its
     * exponent field is max(|d|, 2) + 125, the sign bit comes with the 125 (K_E125S), and a difference past 25 is
     * turned into all ones first, which the unsigned minimum with -2^31's bits (K_E158S) brings to -2^31, the
     * mask that keeps the sign only. (For those the sum wrapped before; it is replaced, so that does not matter.) */
    xmov(e, t2, t0); kop(e, PAND, t2, K_EXP); xmov(e, t3, t1); kop(e, PAND, t3, K_EXP); x66(e, PSUBD, t2, t3);   /* d << 23 */
    x66(e, PMINUD, t0, t1); kop(e, PCMPGTD, t0, K_MANT);        /* t0: both nonzero */
    x66(e, PXOR, t1, t1); x66(e, PCMPGTD, t1, t2);               /* t1: a is the smaller */
    x66(e, PABSD, t2, t2); kop(e, PMAXSD, t2, K_E2);
    xmov(e, t3, t2); kop(e, PCMPGTD, t3, K_E25);
    kop(e, PADDD, t2, K_E125S); x66(e, POR, t2, t3); kop(e, PMINUD, t2, K_E158S);
    xrr(e, 0xF3, CVTTPS2DQ, t2, t2);                             /* t2: the mask -2^n */
    xmov(e, t3, t1); x66(e, POR, t3, t2); x66(e, PAND, b, t3);
    x66(e, PCMPEQD, t3, t3); x66(e, PXOR, t1, t3); x66(e, POR, t1, t2); x66(e, PAND, a, t1);
    xmov(e, t1, a); x66(e, PXOR, t1, b); kop(e, PCMPEQD, t1, K_SIGN); x66(e, PANDN, t1, t0);   /* t1: nonzero, not x - x */
    xrr(e, 0, ADDPS, a, b);
    xmov(e, t0, a); kop(e, PAND, t0, K_ABS);
    if (first) xmov(e, 4, t0); else x66(e, PMAXUD, 4, t0);
    kmov(e, 7, K_MIN); x66(e, PCMPGTD, 7, t0);                   /* zero result */
    xmov(e, t2, 7); kop(e, PAND, t2, K_ABS); x66(e, PANDN, t2, a); xmov(e, a, t2);
    x66(e, PAND, t1, 7);                                         /* a zero from two nonzero operands that do not cancel: underflow */
    if (first) xmov(e, 5, t1); else { x66(e, PAND, 5, 7); x66(e, POR, 5, t1); }
}
/* the result in x r to where it goes: vf[dst] (dst > 0), ACC (dst < 0) or the frame (tmp) */
static void fm_store(Em *e, int r, int dst, int lm, int tmp, int t) {
    if (tmp) { xrsp(e, 0xF3, MOVDQU_ST, r, FR_STASH); return; }
    if (dst > 0) { emit_vf_store(e, r, dst, lm, t); return; }
    if (dst < 0) {
        if (lm != 15) { xrm(e, 0xF3, MOVDQU, t, RBX, OFF(acc)); xrri(e, 0x66, BLENDPS, t, r, lm); r = t; }
        xrm(e, 0xF3, MOVDQU_ST, r, RBX, OFF(acc));
    }
}
static uint64_t g_slow_runs;   /* times the C routine took an operation the SSE code did not (check mode logs it) */
/* the upper instruction as SSE; 0 when it is not an FMAC operation */
static int emit_fmac(Gen *g, const JIns *in) {
    Em *e = &g->e;
    uint32_t hi = in->hi;
    int toacc, src, kind = vu_jx_up_decode(hi, &toacc, &src);
    if (kind < 0) return 0;
    int lm = lmask((hi >> 21) & 15), ft = (hi >> 16) & 31, fs = (hi >> 11) & 31, fd = (hi >> 6) & 31, tmp = in->tmp;
    int dst = toacc ? -1 : kind >= UK_ITOF ? ft : fd;
    xrm(e, 0xF3, MOVDQU, 0, RBX, OFF_VF(fs, 0));
    if (kind == UK_ITOF) {                                       /* the conversion truncates; 2^-n is exact */
        xrr(e, 0, CVTDQ2PS, 0, 0);
        if (src) xk(e, 0, MULPS, 0, K_ITOF + src - 1);
        fm_store(e, 0, dst, lm, tmp, 1);
        return 1;
    }
    if (kind == UK_FTOI) {                                       /* out of range (and exponent 255) gives 0x80000000 */
        xmov(e, 1, 0);
        if (src) xk(e, 0, MULPS, 1, K_FTOI + src - 1);
        xrr(e, 0xF3, CVTTPS2DQ, 1, 1);
        kmov(e, 2, K_SIGN); x66(e, PCMPEQD, 2, 1); xsh(e, PSHIFT, 4, 0, 31); x66(e, PANDN, 0, 2); x66(e, PXOR, 1, 0);   /* 0x7FFFFFFF if positive */
        fm_store(e, 1, dst, lm, tmp, 2);
        return 1;
    }
    xsrc(e, 1, hi, src);
    if (kind == UK_MAX || kind == UK_MINI) {                     /* compared as sign-magnitude integers */
        xmov(e, 2, 0); xsh(e, PSHIFT, 4, 2, 31); xsh(e, PSHIFT, 2, 2, 1); x66(e, PXOR, 2, 0);
        xmov(e, 3, 1); xsh(e, PSHIFT, 4, 3, 31); xsh(e, PSHIFT, 2, 3, 1); x66(e, PXOR, 3, 1);
        if (kind == UK_MAX) x66(e, PCMPGTD, 2, 3); else { x66(e, PCMPGTD, 3, 2); xmov(e, 2, 3); }
        x66(e, PXOR, 0, 1); x66(e, PAND, 0, 2); x66(e, PXOR, 0, 1);
        fm_store(e, 0, dst, lm, tmp, 1);
        return 1;
    }
    int r;
    q_room(g);   /* changes no xmm register */
    if (kind == UK_ADD || kind == UK_SUB) {
        if (kind == UK_SUB) kop(e, PXOR, 1, K_SIGN);
        fm_add(e, 0, 1, 1, 2, 3, 6, 7);
        r = 0;
    } else {
        fm_mul(e);
        r = 6;
        if (kind != UK_MUL) {                                    /* MADD, MSUB: ACC plus or minus the product */
            if (kind == UK_MSUB) kop(e, PXOR, 6, K_SIGN);
            xrm(e, 0xF3, MOVDQU, 2, RBX, OFF(acc));
            fm_add(e, 2, 6, 0, 0, 1, 3, 7);
            r = 2;
        }
    }
    /* out of the host's range in a lane that counts: the C routine does it all */
    kop(e, PCMPGTD, 4, K_FMAXM); xk(e, 0x66, PTEST, 4, K_LM + lm);
    int n = g->nslow++;
    g->slow[n].from = jcc(e, CC_NE); g->slow[n].hi = hi; g->slow[n].tmp = tmp;
    /* MAC: zero, sign and underflow of each lane (x = bit 3), no overflow */
    int t = r == 0 ? 1 : 0;
    xmov(e, t, 7); x66(e, PACKSSDW, t, r); x66(e, PACKSSDW, 5, 5); x66(e, PACKSSWB, t, 5);
    kop(e, PSHUFB, t, K_REV); xrr(e, 0x66, PMOVMSKB, RAX, t);
    int rl = ((lm & 1) << 3) | ((lm & 2) << 1) | ((lm & 4) >> 1) | ((lm & 8) >> 3);
    if (rl != 15) alu_ri(e, 4, RAX, (uint32_t)rl * 0x111u);   /* (K_REV left the top four bytes clear) */
    alu_ri(e, 1, RAX, 1u << 16);
    fm_store(e, r, dst, lm, tmp, t);
    emit_pend(e, !tmp && dst > 0);   /* a register store ended with set_rdy */
    g->slow[n].back = e->p;
    return 1;
}
/* the slow paths of the block's FMAC operations, after its code */
static void emit_slow(Gen *g) {
    Em *e = &g->e;
    for (int i = 0; i < g->nslow; i++) {
        patch(g->slow[i].from, e->p);
        movi64(e, RAX, (uint64_t)(uintptr_t)&g_slow_runs); e1(e, 0x48); e1(e, 0xFF); e1(e, 0x00);   /* inc qword [rax] */
        st64(e, R13, OFF(cyc));
        vu_arg(e); movi32(e, RDX, g->slow[i].hi);
        if (g->slow[i].tmp) {
            e1(e, 0x4C); e1(e, 0x8D); e1(e, 0x84); e1(e, 0x24); e4(e, FR_STASH);                     /* lea r8, [rsp + FR_STASH] */
            call(e, (const void *)vu_jx_up_stash);
        } else call(e, vu_jx_up_fn(g->slow[i].hi));
        emit_tail(e);   /* the routine pushed its flags itself */
        jmp_to(e, g->slow[i].back);
    }
}
/* a held-back result (tmp) from the frame to its register, after the lower instruction */
static void emit_unstash(Em *e, uint32_t hi) {
    int toacc, src, kind = vu_jx_up_decode(hi, &toacc, &src), lm = lmask((hi >> 21) & 15);
    int dst = kind >= UK_ITOF ? (int)((hi >> 16) & 31) : (int)((hi >> 6) & 31);
    xrsp(e, 0xF3, MOVDQU, 0, FR_STASH);
    if (dst > 0) emit_vf_store(e, 0, dst, lm, 1);
}

/* the upper instruction as x64; 0 when it is left to a C routine */
static int emit_upper(Gen *g, const JIns *in) {
    Em *e = &g->e;
    uint32_t hi = in->hi;
    int f = hi & 63, sh = (hi >> 6) & 31, c = f & 3, lm = lmask((hi >> 21) & 15), ft = (hi >> 16) & 31, fs = (hi >> 11) & 31;
    if (!g_sse41) return 0;
    if (emit_fmac(g, in)) return 1;
    if (in->tmp || f < 0x3C) return 0;
    if (sh == 7 && c == 3) { emit_clip(g, hi); return 1; }
    if (sh == 7 && c == 1) {                                                         /* ABS */
        if (ft) { xrm(e, 0xF3, MOVDQU, 0, RBX, OFF_VF(fs, 0)); xk(e, 0x66, PAND, 0, K_ABS); emit_vf_store(e, 0, ft, lm, 1); }
        return 1;
    }
    return 0;
}

/* the end of a block that ran to its last pair: on to the next block if possible */
static void emit_chain(Gen *g, const JIns *in, uint32_t next) {
    Em *e = &g->e;
    if (!in->dslot) st32i(e, OFF(pc), next);
    add_r14(e, g->len);
    cmp64(e, R13, R12); jcc_to(e, CC_AE, g_exit_pump);
    e1(e, 0x41); e1(e, 0x8D); e1(e, 0x46); e1(e, VU_JIT_MAXLEN);    /* lea eax, [r14 + VU_JIT_MAXLEN] */
    cmp64(e, RAX, R15); jcc_to(e, CC_A, g_exit_pump);
    if (g->qb > QB_ENTRY) {   /* the next block starts with at most QB_ENTRY results in the queue */
        cmp32i8(e, OFF(pq_n), QB_ENTRY); uint8_t *ok = jcc(e, CC_BE);
        e1(e, 0x49); e1(e, 0x8D); e1(e, 0x55); e1(e, 0xFF);       /* lea rdx, [r13 - 1]: the last pair's cycle */
        call_land(e, RDX);
        patch(ok, e->p);
    }
    if (in->dslot) {
        ld32(e, RAX, OFF(pc));
        movi64(e, RCX, (uint64_t)(uintptr_t)g_tab[g->unit]);
        e1(e, 0x48); e1(e, 0x8B); e1(e, 0x0C); e1(e, 0xC1);       /* mov rcx, [rcx + rax * 8] */
    } else {
        movi64(e, RCX, (uint64_t)(uintptr_t)&g_tab[g->unit][next]);
        e1(e, 0x48); e1(e, 0x8B); e1(e, 0x09);                     /* mov rcx, [rcx] */
    }
    e1(e, 0x48); e1(e, 0x85); e1(e, 0xC9); jcc_to(e, CC_E, g_exit_pump);   /* test rcx, rcx */
    e1(e, 0x8B); e1(e, 0x41); e1(e, (unsigned)offsetof(JBlock, epoch));    /* mov eax, [rcx + epoch] */
    movi64(e, RDX, (uint64_t)(uintptr_t)&g_epoch[g->unit]);
    e1(e, 0x3B); e1(e, 0x02); jcc_to(e, CC_NE, g_exit_pump);              /* cmp eax, [rdx] */
    e1(e, 0xFF); e1(e, 0x61); e1(e, (unsigned)offsetof(JBlock, body));    /* jmp [rcx + body] */
}

static void emit_pair(Gen *g, int j) {
    JIns *in = &g->ins[j];
    Em *e = &g->e;
    uint32_t next = (in->pc + 1) & g->mask;
    mflush(e);
    g->synced = 0;
    /* stalls */
    for (int k = 0; k < in->nchk; k++) { ld64(e, RAX, OFF_RDY(in->chk_reg[k], in->chk_lane[k])); cmp64(e, RAX, R13); cmova64(e, R13, RAX); }
    if (in->nd.qw) { cmp32i8(e, OFF(q_busy), 0); uint8_t *p = jcc(e, CC_E); ld64(e, RAX, OFF(q_rdy)); cmp64(e, RAX, R13); cmova64(e, R13, RAX); patch(p, e->p); }
    if (in->nd.pw) { cmp32i8(e, OFF(p_busy), 0); uint8_t *p = jcc(e, CC_E); ld64(e, RAX, OFF(p_rdy)); cmp64(e, RAX, R13); cmova64(e, R13, RAX); patch(p, e->p); }
    if (in->obs) {
        emit_pump(e, R13, in->obs);
        if (((in->obs & OBS_FLAGS) || (in->obs & (OBS_Q | OBS_P)) == (OBS_Q | OBS_P)) && g->qb > 3) g->qb = 3;   /* the flags were landed */
    }
    /* the pair */
    int stashed = 0;
    if (!in->up_nop) {
        if (emit_upper(g, in)) stashed = in->tmp;
        else {   /* a C routine: it pushes its flag result, if it has one, itself (held back: vu_jx_up_commit does) */
            const void *fn = in->tmp ? NULL : vu_jx_up_fn(in->hi);
            q_room(g);
            call_u_imm(g, fn ? fn : in->tmp ? (const void *)vu_jx_up_tmp : (const void *)vu_jx_up, in->hi);
            if (!in->tmp) emit_tail(e);
        }
    }
    if (!in->lo_nop && !emit_lower(g, in)) {
        int host = lo_hostfp(in->lo);
        const void *lf = host ? NULL : vu_jx_lo_fn(in->lo);   /* the divider and the EFU's roots: their own routines */
        if (host) mxcsr_host(e);
        call_u_imm(g, lf ? lf : (const void *)vu_jx_lo, in->lo);
        if (host) mxcsr_vu(e);
    }
    if (in->tmp) { if (stashed) emit_unstash(e, in->hi); else { call_u(g, (const void *)vu_jx_up_commit); emit_tail(e); } }
    if (in->ibit) st32i(e, OFF(i), in->lo);
    if (in->dslot) {   /* the branch before decided where to go */
        movi32(e, RAX, next);
        cmp32i8(e, OFF(br_pending), 0);
        uint8_t *p = jcc(e, CC_E);
        ld32(e, RAX, OFF(br_target));
        st32i(e, OFF(br_pending), 0);
        patch(p, e->p);
        st32(e, RAX, OFF(pc));
    }
    inc64(e, R13);
    g->synced = 0;
    if (in->eslot) {   /* the pair after the E bit: the program ends */
        if (!in->dslot) st32i(e, OFF(pc), next);
        call_u(g, (const void *)vu_jx_stop);
        add_r14(e, j + 1);
        jmp_to(e, g_exit_stop);
        return;
    }
    if (in->dt) {
        if (!in->dslot) st32i(e, OFF(pc), next);
        if (in->ebit) st32i(e, OFF(e_slots), 1);
        mxcsr_host(e);
        call_u_imm(g, (const void *)vu_jx_dt, in->hi);
        mxcsr_vu(e);
        test32(e, RAX, RAX);
        uint8_t *p = jcc(e, CC_E);
        add_r14(e, j + 1);
        jmp_to(e, g_exit_stop);
        patch(p, e->p);
    }
    if (j < g->len - 1) { cmp64(e, R13, R12); g->exit_at[j] = jcc(e, CC_AE); }
    else if (!in->br && !in->ebit) emit_chain(g, in, next);
    else g->exit_at[j] = jmp(e);   /* a branch or E bit still pending: back to vu_run */
}

static const void *generate(int unit, JIns *ins, int len, uint8_t *buf) {
    Gen g;
    memset(&g, 0, sizeof g);
    g.e.p = buf; g.ins = ins; g.len = len; g.unit = unit; g.mask = unit ? 0x7FF : 0x1FF;
    g.qb = QB_ENTRY;
    Em *e = &g.e;
    for (int j = 0; j < len; j++) emit_pair(&g, j);
    /* exit stubs: the state step() would leave after pair j */
    for (int j = 0; j < len; j++) {
        if (!g.exit_at[j]) continue;
        patch(g.exit_at[j], e->p);
        if (!ins[j].dslot) st32i(e, OFF(pc), (ins[j].pc + 1) & g.mask);
        if (ins[j].ebit) st32i(e, OFF(e_slots), 1);
        add_r14(e, j + 1);
        jmp_to(e, g_exit_pump);
    }
    emit_slow(&g);
    while ((uintptr_t)e->p & 15) e1(e, 0xCC);
    if ((size_t)(e->p - buf) > g_max_block) g_max_block = (size_t)(e->p - buf);
    g_code_used += (size_t)(e->p - buf);
    return buf;
}

static JBlock *compile(int unit, uint32_t pc) {
    static JIns ins[VU_JIT_MAXLEN];
    int len = analyse(unit, pc, ins);
    JBlock *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->len = (uint32_t)len;
    for (int j = 0; j < len; j++) { b->words[2 * j] = ins[j].lo; b->words[2 * j + 1] = ins[j].hi; }
    uint8_t *buf = g_code + g_code_used;
    b->body = generate(unit, ins, len, buf);
    FlushInstructionCache(GetCurrentProcess(), buf, (SIZE_T)(g_code + g_code_used - buf));
    g_compiled++;
    return b;
}

static int same_words(const JBlock *b, int unit, uint32_t pc) {
    uint32_t mask = unit ? 0x7FF : 0x1FF;
    const uint32_t *w = vu_micro_words(unit);
    for (uint32_t j = 0; j < b->len; j++) {
        uint32_t a = (pc + j) & mask;
        if (w[a * 2] != b->words[2 * j] || w[a * 2 + 1] != b->words[2 * j + 1]) return 0;
    }
    return 1;
}

static JBlock *find(int unit, uint32_t pc) {
    JBlock **head = &g_tab[unit][pc];
    int n = 0;
    for (JBlock **link = head, *b = *head; b; link = &b->next, b = b->next, n++)
        if (same_words(b, unit, pc)) {
            b->epoch = g_epoch[unit];
            *link = b->next; b->next = *head; *head = b;   /* most recent first */
            return b;
        }
    if (g_code_used + BLOCK_ROOM > CODE_SIZE) { flush_all(); LOG("vu: recompiler code buffer full, starting again"); n = 0; }
    JBlock *b = compile(unit, pc);
    if (!b) return NULL;
    b->epoch = g_epoch[unit];
    b->next = *head; *head = b;
    if (n + 1 > MAX_VERSIONS) {   /* drop the oldest (its code stays until the next flush) */
        JBlock *p = b;
        for (int i = 1; i < MAX_VERSIONS; i++) p = p->next;
        JBlock *d = p->next; p->next = NULL;
        while (d) { JBlock *x = d->next; free(d); d = x; }
    }
    return b;
}

/* ------------------------------------------------------------ PCX_VU_CHECK=1: the SSE forms against the interpreter's
 * Every FMAC form (with four dest masks, written at once and held back) is emitted into a small routine and run on
 * random and edge-case operands next to vu_jx_up; registers, ACC, ready cycles, flags and the flag queue must match. */
static uint32_t st_rnd(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return (uint32_t)(*s >> 16); }
static uint32_t st_flt(uint64_t *s, int near_e) {
    uint32_t r = st_rnd(s), e;
    if (near_e >= 0 && (r & 1)) e = (uint32_t)(near_e + (int)(st_rnd(s) % 61) - 30) & 255;
    else switch ((r >> 1) & 15) {
        case 0: e = 0; break;
        case 1: e = 255; break;
        case 2: e = 254 - st_rnd(s) % 3; break;
        case 3: e = 1 + st_rnd(s) % 40; break;
        case 4: e = 200 + st_rnd(s) % 55; break;
        default: e = 90 + st_rnd(s) % 76; break;
    }
    uint32_t m = st_rnd(s) & 0x7FFFFF;
    switch ((r >> 5) & 7) { case 0: m = 0; break; case 1: m = 0x7FFFFF; break; case 2: m &= 0x7FFF00; break; default: break; }
    return (r & 0x80000000u) | (e << 23) | m;
}
static int st_same(const Vu *a, const Vu *b) {
    return !memcmp(a->vf[2], b->vf[2], 32) && !memcmp(a->acc, b->acc, 16) && !memcmp(a->vf_rdy[2], b->vf_rdy[2], 64) &&
           a->mac == b->mac && a->status == b->status && a->pq_n == b->pq_n && a->pq_head == b->pq_head && !memcmp(a->pq, b->pq, sizeof a->pq);
}
static void jit_selftest(void) {
    static Vu va, vb;
    uint64_t s = 0x2545F4914F6CDD1Dull;
    long forms = 0, n = 0, bad = 0;
    uint64_t slow0 = g_slow_runs;
    flush_all();
    for (uint32_t f = 0; f < 0x40; f++)
        for (uint32_t sh = 0; sh < (f >= 0x3C ? 12u : 1u); sh++)
            for (int dv = 0; dv < 4; dv++)
                for (int tmp = 0; tmp < 2; tmp++) {
                    static const uint32_t dests[4] = { 15, 8, 6, 5 };
                    uint32_t hi = dests[dv] << 21 | 2u << 16 | 1u << 11 | (f >= 0x3C ? sh : 3u) << 6 | f;
                    int toacc, src, kind = vu_jx_up_decode(hi, &toacc, &src);
                    if (kind < 0 || (tmp && toacc)) continue;
                    Gen g;
                    memset(&g, 0, sizeof g);
                    g.e.p = g_code + g_code_used; g.unit = 1; g.mask = 0x7FF;
                    g.qb = 16;   /* the queue may be full: every entry is due and is landed first */
                    Em *e = &g.e;
                    uint8_t *fn = e->p;
                    prologue(e); ld64(e, R13, OFF(cyc)); emit_tail(e);
                    JIns in;
                    memset(&in, 0, sizeof in);
                    in.hi = hi; in.tmp = (uint8_t)tmp;
                    emit_fmac(&g, &in);
                    if (tmp) emit_unstash(e, hi);
                    epilogue(e);
                    emit_slow(&g);
                    g_code_used = (size_t)(e->p - g_code);
                    FlushInstructionCache(GetCurrentProcess(), fn, (SIZE_T)(e->p - fn));
                    forms++;
                    for (int it = 0; it < 3000; it++) {
                        Vu *u = &va;
                        memset(u->vf[1], 0, 48); memset(u->vf_rdy[1], 0, 96);
                        for (int l = 0; l < 4; l++) {
                            uint32_t a = kind == UK_ITOF ? st_rnd(&s) : st_flt(&s, -1);
                            uint32_t b = st_flt(&s, (int)((a >> 23) & 255));
                            uint32_t c = st_flt(&s, (int)((a >> 23) & 255) + (int)((b >> 23) & 255) - 127);
                            switch (st_rnd(&s) & 15) {
                            case 0: b = a ^ 0x80000000u; break;                 /* x - x */
                            case 1: b = 0x3F800000u; c = a ^ 0x80000000u; break;   /* ACC - x * 1 */
                            case 2: c = a; b = 0x3F800000u; break;
                            default: break;
                            }
                            u->vf[1][l] = a; u->vf[2][l] = b; u->acc[l] = c; u->vf[3][l] = st_rnd(&s);
                        }
                        u->i = st_flt(&s, -1); u->q = st_flt(&s, -1);
                        u->cyc = st_rnd(&s) + 100u; u->mac = st_rnd(&s) & 0xFFFF; u->status = st_rnd(&s) & 0xFFF;
                        u->pq_head = (int)(st_rnd(&s) & 15); u->pq_n = (st_rnd(&s) & 7) == 0 ? 16 : (int)(st_rnd(&s) & 3);
                        for (int q = 0; q < 16; q++) { u->pq[q].rdy = u->cyc - (st_rnd(&s) & 7); u->pq[q].mac = (uint16_t)st_rnd(&s); u->pq[q].kind = (uint8_t)(1 + (q & 1)); u->pq[q].clip = 0; }
                        uint32_t opa[4], opb[4], opc[4];
                        memcpy(opa, u->vf[1], 16); memcpy(opb, u->vf[2], 16); memcpy(opc, u->acc, 16);
                        vb = va;
                        ((void (*)(Vu *))(void *)fn)(&va);
                        vu_jx_up(&vb, hi);
                        vu_jx_pump(&va, va.cyc); vu_jx_pump(&vb, vb.cyc);   /* a full queue lands differently, to the same end */
                        n++;
                        if (!st_same(&va, &vb) && ++bad <= 20) {
                            LOG("vu selftest: SSE form %08X%s: a %08X %08X %08X %08X b %08X %08X %08X %08X acc %08X %08X %08X %08X", hi, tmp ? " (held)" : "",
                                opa[0], opa[1], opa[2], opa[3], opb[0], opb[1], opb[2], opb[3], opc[0], opc[1], opc[2], opc[3]);
                            LOG("  got %08X %08X %08X %08X acc %08X %08X %08X %08X mac %04X, want %08X %08X %08X %08X acc %08X %08X %08X %08X mac %04X",
                                va.vf[3][0], va.vf[3][1], va.vf[3][2], va.vf[3][3], va.acc[0], va.acc[1], va.acc[2], va.acc[3], va.pq[(va.pq_head + va.pq_n - 1) & 15].mac,
                                vb.vf[3][0], vb.vf[3][1], vb.vf[3][2], vb.vf[3][3], vb.acc[0], vb.acc[1], vb.acc[2], vb.acc[3], vb.pq[(vb.pq_head + vb.pq_n - 1) & 15].mac);
                        }
                    }
                }
    LOG("vu selftest: %ld of %ld SSE results differ from the interpreter's (%ld forms; %llu went to the C routine)",
        bad, n, forms, (unsigned long long)(g_slow_runs - slow0));
    flush_all();
}

/* ------------------------------------------------------------ the checker */
typedef struct { const char *name; int off, size, elem; } Field;
#define FLD(f, el) { #f, (int)offsetof(Vu, f), (int)sizeof(((Vu *)0)->f), el }
static const Field g_fields[] = {
    FLD(vf, 4), FLD(acc, 4), FLD(i, 4), FLD(q, 4), FLD(p, 4), FLD(r, 4), FLD(mac, 4), FLD(status, 4), FLD(clip, 4),
    FLD(vi, 2), FLD(cmsar, 4), FLD(pc, 4), FLD(unit, 4), FLD(running, 4), FLD(e_slots, 4), FLD(br_pending, 4),
    FLD(br_target, 4), FLD(dbit, 4), FLD(tbit, 4), FLD(fb_de, 4), FLD(fb_te, 4), FLD(cyc, 8), FLD(bud, 8),
    FLD(vf_rdy, 8), FLD(q_busy, 4), FLD(p_busy, 4), FLD(q_rdy, 8), FLD(p_rdy, 8), FLD(q_new, 4), FLD(p_new, 4),
    FLD(q_flg, 4), FLD(pq, 8), FLD(pq_head, 4), FLD(pq_n, 4),
};
static uint64_t rd_elem(const uint8_t *p, int n) { uint64_t v = 0; memcpy(&v, p, (size_t)n); return v; }

static int diff_vu(const Vu *a, const Vu *b, char *out, size_t n) {
    for (size_t f = 0; f < sizeof g_fields / sizeof g_fields[0]; f++) {
        const Field *d = &g_fields[f];
        const uint8_t *pa = (const uint8_t *)a + d->off, *pb = (const uint8_t *)b + d->off;
        for (int o = 0; o < d->size; o += d->elem)
            if (memcmp(pa + o, pb + o, (size_t)d->elem)) {
                snprintf(out, n, "%s[%d] jit %llX ref %llX", d->name, o / d->elem,
                         (unsigned long long)rd_elem(pa + o, d->elem), (unsigned long long)rd_elem(pb + o, d->elem));
                return 1;
            }
    }
    return 0;
}

static uint64_t g_checked, g_differ;

/* The recompiled code runs first, on the live state but with its XGKICKs and D/T interrupts held back (g_vu_ref 2),
 * chaining as usual; then the state goes back and the interpreter runs the same pairs for real (stopping earlier if
 * the unit stops or the budget runs out), so in this mode the interpreter drives the machine. */
static int check_block(Vu *u, JBlock *b, uint64_t limit, uint32_t maxpairs) {
    static Vu s_vu[2], j_vu[2];
    static uint8_t s_mem[VU1_MEM_SIZE], j_mem[VU1_MEM_SIZE];
    static uint32_t j_kicks[VU_KICK_LOG];
    int unit = u->unit;
    uint8_t *dm = vu_data_mem(unit);
    size_t dsz = unit ? VU1_MEM_SIZE : VU0_MEM_SIZE;
    uint32_t pc0 = u->pc;
    memcpy(s_vu, g_vu, sizeof g_vu); memcpy(s_mem, dm, dsz);
    g_vu_ref = 2; g_vu_nkicks = 0;
    int k = g_enter[unit](u, limit, maxpairs, b->body);
    int jk = g_vu_nkicks;
    memcpy(j_kicks, g_vu_kicks, sizeof j_kicks);
    memcpy(j_vu, g_vu, sizeof g_vu); memcpy(j_mem, dm, dsz);
    memcpy(g_vu, s_vu, sizeof g_vu); memcpy(dm, s_mem, dsz);
    g_vu_ref = 1; g_vu_nkicks = 0;
    int n = 0;
    do { vu_step(u); n++; } while (u->running && n < k && u->cyc < limit);
    g_vu_ref = 0;
    char msg[160];
    msg[0] = 0;
    if (k != n) snprintf(msg, sizeof msg, "pairs run jit %d ref %d", k, n);
    else if (diff_vu(&j_vu[unit], &g_vu[unit], msg, sizeof msg)) {}
    else if (!unit && diff_vu(&j_vu[1], &g_vu[1], msg + 4, sizeof msg - 4)) memcpy(msg, "VU1 ", 4);
    else if (memcmp(dm, j_mem, dsz)) {
        size_t o = 0;
        while (o < dsz && dm[o] == j_mem[o]) o++;
        snprintf(msg, sizeof msg, "data memory at %zX", o);
    } else if (g_vu_nkicks != jk || memcmp(g_vu_kicks, j_kicks, sizeof(uint32_t) * (size_t)(jk < VU_KICK_LOG ? jk : VU_KICK_LOG)))
        snprintf(msg, sizeof msg, "XGKICKs jit %d ref %d", jk, g_vu_nkicks);
    g_checked++;
    if (msg[0]) {
        g_differ++;
        if (g_differ <= 100) LOG("vu check: VU%d from %03X (block of %u pairs, start cycle %llu, limit %llu): %s",
                                 unit, pc0, b->len, (unsigned long long)s_vu[unit].cyc, (unsigned long long)limit, msg);
    }
    if (!(g_checked & (g_checked - 1)) || !(g_checked & ((1u << 20) - 1))) LOG("vu check: %llu runs compared, %llu differed, %llu blocks compiled, %llu FMAC operations left to C, largest block %zu bytes",
                                             (unsigned long long)g_checked, (unsigned long long)g_differ, (unsigned long long)g_compiled, (unsigned long long)g_slow_runs, g_max_block);
    return n;
}

/* ------------------------------------------------------------ running */
int vu_jit_run(Vu *u, uint64_t limit, uint32_t maxpairs) {
    int unit = u->unit;
    uint32_t pc = u->pc & (unit ? 0x7FF : 0x1FF);
    /* generated code counts on at most QB_ENTRY flag results in the queue; every way here leaves at most 4 (a pair
     * and a block's exit land what is due by the pair's cycle, a start and a macro operation land everything), so
     * this only guards a state from elsewhere: landing what the last pair would have, or the interpreter */
    if (u->pq_n > QB_ENTRY) { vu_jx_pump(u, u->cyc - 1); if (u->pq_n > QB_ENTRY) return 0; }
    JBlock *b = g_tab[unit][pc];
    if (!b || b->epoch != g_epoch[unit]) {
        b = find(unit, pc);
        if (!b) return 0;
    }
    if (g_vu_check) return check_block(u, b, limit, maxpairs);
    return g_enter[unit](u, limit, maxpairs, b->body);
}
