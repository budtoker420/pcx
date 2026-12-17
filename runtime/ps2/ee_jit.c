/* EE recompiler: blocks of MIPS R5900 code become x64 code (Windows x64 calling convention).
 *
 * A block is what ee_block.c caches: the instructions from an address up to a branch and its delay slot (or up to
 * MAXBODY instructions, or up to an instruction that ends a block there: SYSCALL, BREAK, COP0, an FPU compare). The
 * integer ALU, the branches, the loads and stores to main RAM and the scratchpad, the common MMI ops and VU0 macro
 * mode while VU0 is idle are x64 code (or direct calls into vu.c); everything else calls the interpreter's own C
 * code (other MMI, FPU, I/O, exceptions, the HLE kernel), so every instruction is covered from the start. What the guest can observe is exactly what ee_cpu.c's one-instruction-at-a-time loop
 * gives (and so what ee_block.c gives):
 *  - one cycle and one COP0 Count tick per instruction; both are brought up to date before every call out (the
 *    called code may look at them) and when the generated code returns;
 *  - before a call out, g_ee_ipc, pc and npc (and in_delay in a delay slot) are what the loop has set at that point;
 *  - a block runs only when the slice has room for all of it (r12 holds what is left), as in ee_block.c, so a slice
 *    ends after exactly the same instruction; when the next block does not fit, its first instructions up to the
 *    slice end run as a short block (none of them a branch) and anything left is stepped;
 *  - after every taken backward branch the loop-skipping hit counter (ee_loop_hit) is counted inline, and called
 *    with the same state as ee_block.c calls it when it says a loop may be skipped;
 *  - an instruction that calls out and leaves the CPU halted or idle, or drops recompiled code, ends the run there.
 * Blocks chain to each other through g_jmap (per word of RAM: the code of the block starting there), so a run goes
 * on until the slice has no room for the next block, a block is missing, or a call out stops it.
 *
 * Overwritten code: every word a block was built from counts it in the code map (ee_priv.h); a store, DMA or loop
 * skip that writes such a word drops exactly the blocks built from it (ee_jit_invalidate), and a store from
 * generated code to such a word ends the run after the store. Code that is dropped stays in the buffer until it is
 * full, then everything is dropped and the buffer starts again.
 *
 * Switches: PCX_EE_INTERP=1 runs the interpreter (ee_block.c and ee_cpu.c) only. PCX_EE_CHECK=1 runs every block
 * on its own and then, if it only touched EE registers and memory, takes the state back and runs the same
 * instructions through the interpreter, comparing registers (all 128 bits), HI/LO, COP0, FPU, cycles, the loop
 * counter and every byte the block stored; the first differences are logged, and the interpreter's result is kept.
 * Source: the MIPS III/IV manuals and ps2tek for the instructions (as in ee_cpu.c); the x64 encodings from the
 * Intel SDM. */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "ee.h"
#include "ee_fpu.h"
#include "ps2_hw.h"
#include "vu.h"
#include "ee_priv.h"

#define RAM_SIZE (32u << 20)
#define CODE_SIZE (128u << 20)
#define BLOCK_ROOM (128u << 10)   /* more than one block can need */
#define MAX_JB (1u << 19)
#define MAXBODY 32

static int g_on = -1, g_check, g_spin;
static uint8_t *g_code;
static size_t g_used, g_base_used;          /* g_base_used: the end of the entry and exit code */
static uint32_t *g_jmap;                    /* per word of RAM: offset of the code of the block starting there, 0 none */
typedef struct JB {
    uint32_t pc, nwords, code;              /* where it starts, the words it was built from, its code */
    uint32_t link[2];                       /* next block (index + 1) in the list of its first and of its last page */
    uint32_t dead;
    uint32_t slot;                          /* a short block: its g_short entry + 1 (0: the block of g_jmap) */
} JB;
static JB *g_jb;
static uint32_t g_njb;
static uint32_t g_pg_head[RAM_SIZE / 4096];  /* per 4 KB page: the first block (index + 1) built from words in it */
static int g_depth, g_reset_pending;        /* runs in progress (a call out can run guest code); the buffer restarts later */
static uint32_t g_gen;                      /* counts dropped blocks: a run stops when it changed during a call out */
static int g_step_here;                     /* the block found is a "step this instruction" stub */
static uint64_t g_impure;                   /* call outs that can touch more than EE registers and RAM (PCX_EE_CHECK) */
static uint64_t g_n_compiled, g_n_dropped, g_n_flushes;
/* Short blocks: when a slice ends inside the next block, the instructions left are what ee_cpu.c would step one at a
 * time. Instead the first n instructions of the block (none of them a branch) run as a block of their own, made on
 * demand per (pc, n) and kept in a table; code 0 means there is nothing to run (pc is a branch). The table has 256K
 * entries in buckets of 4: with the 16K-entry direct-mapped table it had, gameplay on the test disc kept replacing
 * entries it still used (86% of short blocks made replaced a live one), made over 600 000 blocks in 1500 frames and
 * filled the 128 MB code buffer every 500 frames; now under 65 000 and no restart. Which blocks are kept changes
 * only what is compiled again, never what runs. */
#define SHORT_BITS 18
#define SHORT_N (1u << SHORT_BITS)
typedef struct { uint32_t pc, n, code, jb; } Short;
static Short g_short[SHORT_N];
static uint32_t short_bucket(uint32_t pc, int n) { return (((pc >> 2) * 0x9E3779B1u + (uint32_t)n * 0x85EBCA6Bu) >> (32 - SHORT_BITS)) & ~3u; }
static Short *short_find(uint32_t pc, int n) {
    Short *b = &g_short[short_bucket(pc, n)];
    for (int i = 0; i < 4; i++) if (b[i].pc == pc && b[i].n == (uint32_t)n) return &b[i];
    return NULL;
}
static uint32_t short_new_slot(uint32_t pc, int n) {   /* a free entry in the bucket, else each entry in turn */
    static uint32_t turn;
    uint32_t b = short_bucket(pc, n);
    for (uint32_t i = 0; i < 4; i++) if (g_short[b + i].pc == ~0u) return b + i;
    return b + (turn++ & 3);
}

typedef int (*EnterFn)(int n, const void *code);
static EnterFn g_enter;
static uint8_t *g_exit;

/* ------------------------------------------------------------ x64 emitter */
enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum { CC_B = 2, CC_AE = 3, CC_E = 4, CC_NE = 5, CC_BE = 6, CC_A = 7, CC_L = 12, CC_GE = 13, CC_LE = 14, CC_G = 15 };
enum { X_ADD = 0, X_OR = 1, X_AND = 4, X_SUB = 5, X_XOR = 6, X_CMP = 7 };   /* the /digit of 81 and 83 */
enum { S_SHL = 4, S_SHR = 5, S_SAR = 7 };                                    /* the /digit of C1 and D3 */
typedef struct { uint8_t *p; } Em;

static void e1(Em *e, unsigned b) { *e->p++ = (uint8_t)b; }
static void e4(Em *e, uint32_t v) { memcpy(e->p, &v, 4); e->p += 4; }
static void e8(Em *e, uint64_t v) { memcpy(e->p, &v, 8); e->p += 8; }
static void opc(Em *e, unsigned op) { if (op > 0xFF) e1(e, op >> 8); e1(e, op & 0xFF); }
/* op with the reg field `reg` and the memory operand [base + index + disp] (index -1: none) */
static void mem(Em *e, int w, unsigned op, int reg, int base, int index, int32_t disp) {
    int x = (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | (index >= 0 && (index & 8) ? 2 : 0) | ((base & 8) ? 1 : 0);
    int mod = disp == 0 && (base & 7) != RBP ? 0 : disp >= -128 && disp <= 127 ? 1 : 2;
    if (x) e1(e, 0x40 | (unsigned)x);
    opc(e, op);
    if (index >= 0 || (base & 7) == RSP) {
        e1(e, (unsigned)(mod << 6) | (unsigned)((reg & 7) << 3) | 4);
        e1(e, (unsigned)(((index >= 0 ? index : RSP) & 7) << 3) | (unsigned)(base & 7));
    } else e1(e, (unsigned)(mod << 6) | (unsigned)((reg & 7) << 3) | (unsigned)(base & 7));
    if (mod == 1) e1(e, (unsigned)disp & 0xFF); else if (mod == 2) e4(e, (uint32_t)disp);
}
static void rr(Em *e, int w, unsigned op, int reg, int rm) {   /* op with modrm reg, rm (both registers) */
    int x = (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((rm & 8) ? 1 : 0);
    if (x) e1(e, 0x40 | (unsigned)x);
    opc(e, op);
    e1(e, 0xC0 | (unsigned)((reg & 7) << 3) | (unsigned)(rm & 7));
}

#define OFF(f) ((int32_t)offsetof(EE, f))
#define GPR(n) ((int32_t)offsetof(EE, r) + (int32_t)(n) * 16)
#define FPR(n) ((int32_t)offsetof(EE, fpr) + (int32_t)(n) * 4)
#define COUNT ((int32_t)offsetof(EE, cop0) + C0_COUNT * 4)
static int32_t glob(const void *p) { return (int32_t)((const char *)p - (const char *)&g_ee); }   /* a global, from rbx (&g_ee) */

static void ld64(Em *e, int r, int32_t off) { mem(e, 1, 0x8B, r, RBX, -1, off); }
static void st64(Em *e, int32_t off, int r) { mem(e, 1, 0x89, r, RBX, -1, off); }
static void ld32(Em *e, int r, int32_t off) { mem(e, 0, 0x8B, r, RBX, -1, off); }
static void st32(Em *e, int32_t off, int r) { mem(e, 0, 0x89, r, RBX, -1, off); }
static void st32i(Em *e, int32_t off, uint32_t v) { mem(e, 0, 0xC7, 0, RBX, -1, off); e4(e, v); }
static void st64i(Em *e, int32_t off, int32_t v) { mem(e, 1, 0xC7, 0, RBX, -1, off); e4(e, (uint32_t)v); }   /* sign-extended */
static void alu_ri(Em *e, int w, int x, int r, int32_t v) {
    if (v >= -128 && v <= 127) { rr(e, w, 0x83, x, r); e1(e, (unsigned)v & 0xFF); }
    else if (r == RAX) { if (w) e1(e, 0x48); e1(e, 0x05 + 8 * (unsigned)x); e4(e, (uint32_t)v); }
    else { rr(e, w, 0x81, x, r); e4(e, (uint32_t)v); }
}
static void alu_mi(Em *e, int w, int x, int32_t off, int32_t v) {   /* op [rbx + off], imm */
    if (v >= -128 && v <= 127) { mem(e, w, 0x83, x, RBX, -1, off); e1(e, (unsigned)v & 0xFF); }
    else { mem(e, w, 0x81, x, RBX, -1, off); e4(e, (uint32_t)v); }
}
static void mov_rr(Em *e, int w, int d, int s) { rr(e, w, 0x89, s, d); }
static void sh_ri(Em *e, int w, int x, int r, int n) { if (n == 0) return; rr(e, w, 0xC1, x, r); e1(e, (unsigned)n); }
static void movi32(Em *e, int r, uint32_t v) { if (r & 8) e1(e, 0x41); e1(e, 0xB8 + (unsigned)(r & 7)); e4(e, v); }
static void movi64(Em *e, int r, uint64_t v) { e1(e, 0x48 | ((r & 8) ? 1u : 0u)); e1(e, 0xB8 + (unsigned)(r & 7)); e8(e, v); }
static void test_r(Em *e, int w, int r) { rr(e, w, 0x85, r, r); }
static uint8_t *jcc(Em *e, int cc) { e1(e, 0x0F); e1(e, 0x80 | (unsigned)cc); e4(e, 0); return e->p; }
static uint8_t *jmp(Em *e) { e1(e, 0xE9); e4(e, 0); return e->p; }
static void patch(uint8_t *at, const uint8_t *to) { int32_t d = (int32_t)(to - at); memcpy(at - 4, &d, 4); }
static void jcc_to(Em *e, int cc, const uint8_t *t) { patch(jcc(e, cc), t); }
static void jmp_to(Em *e, const uint8_t *t) { patch(jmp(e), t); }
static void call(Em *e, const void *fn) {
    int64_t d = (const uint8_t *)fn - (e->p + 5);
    if (d == (int32_t)d) { e1(e, 0xE8); e4(e, (uint32_t)(int32_t)d); }
    else { movi64(e, RAX, (uint64_t)(uintptr_t)fn); e1(e, 0xFF); e1(e, 0xD0); }
}
static void push(Em *e, int r) { if (r & 8) e1(e, 0x41); e1(e, 0x50 + (unsigned)(r & 7)); }
static void pop(Em *e, int r) { if (r & 8) e1(e, 0x41); e1(e, 0x58 + (unsigned)(r & 7)); }

/* ------------------------------------------------------------ the C side of call outs */
static int stop_now(uint32_t gen) { return g_ee.halted | g_ee.idle | (g_gen != gen); }
static int jx_exec(uint32_t op) {   /* any instruction, through the interpreter */
    uint32_t gen = g_gen;
    g_impure++;
    ee_exec_op(op);
    g_ee.r[0].d[0] = g_ee.r[0].d[1] = 0;
    return stop_now(gen);
}
static int jx_cop2(uint32_t op) { uint32_t gen = g_gen; g_impure++; vu0_cop2(op); g_ee.r[0].d[0] = g_ee.r[0].d[1] = 0; return stop_now(gen); }
static int jx_lqc2(uint32_t op) { uint32_t gen = g_gen; g_impure++; vu0_lqc2(op); return stop_now(gen); }
static int jx_sqc2(uint32_t op) { uint32_t gen = g_gen; g_impure++; vu0_sqc2(op); return stop_now(gen); }
static int jx_branch(uint32_t op) {   /* BC1x, BC2x, BLTZAL and the like: 0 when a likely branch is not taken (its slot is skipped) */
    g_impure++;
    ee_exec_op(op);
    g_ee.r[0].d[0] = g_ee.r[0].d[1] = 0;
    return g_ee.branch_next;
}
static void jx_code_hit(uint32_t off, uint32_t size) { g_impure++; ee_code_hit(off, size); }
static void jx_selfloop(uint32_t pc) { g_impure++; LOG("ee: infinite loop at %08X: stopping", pc); g_ee.halted = 1; }
static int jx_loop(EE *e, uint32_t b, uint32_t t, int n) { g_impure++; return ee_loop_hit(e, b, t, n); }
static void jx_div(uint32_t op) {   /* DIV, DIVU (as ee_cpu.c) */
    EE *e = &g_ee;
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31;
    int64_t q, r;
    if ((op & 63) == 26) {
        int32_t a = (int32_t)e->r[rs].d[0], b = (int32_t)e->r[rt].d[0];
        if (b == 0) { q = a < 0 ? 1 : -1; r = a; }
        else if (a == INT32_MIN && b == -1) { q = INT32_MIN; r = 0; }
        else { q = a / b; r = a % b; }
    } else {
        uint32_t a = (uint32_t)e->r[rs].d[0], b = (uint32_t)e->r[rt].d[0];
        if (b == 0) { q = -1; r = (int32_t)a; }
        else { q = (int32_t)(a / b); r = (int32_t)(a % b); }
    }
    e->lo.sd[0] = q; e->hi.sd[0] = r;
}
/* a load that missed RAM and the scratchpad: when it reads a plain register (INTC, DMAC) or RAM through another
 * segment (ee_read_is_pure), nothing it reads can depend on the cycle count, so it needs no state brought up to
 * date; the access is aligned (checked before). 1 if done, 0 for the interpreter. */
static int jx_ld_io(uint32_t op, uint32_t va) {
    int rt = (op >> 16) & 31;
    if (!ee_read_is_pure(va)) return 0;
    switch (op >> 26) {
    case 32: g_ee.r[rt].d[0] = (uint64_t)(int64_t)(int8_t)ee_rd(va, 1); break;     /* LB */
    case 33: g_ee.r[rt].d[0] = (uint64_t)(int64_t)(int16_t)ee_rd(va, 2); break;    /* LH */
    case 35: g_ee.r[rt].d[0] = (uint64_t)(int64_t)(int32_t)ee_rd(va, 4); break;    /* LW */
    case 36: g_ee.r[rt].d[0] = (uint8_t)ee_rd(va, 1); break;                       /* LBU */
    case 37: g_ee.r[rt].d[0] = (uint16_t)ee_rd(va, 2); break;                      /* LHU */
    case 39: g_ee.r[rt].d[0] = (uint32_t)ee_rd(va, 4); break;                      /* LWU */
    case 55: g_ee.r[rt].d[0] = ee_rd(va, 8); break;                                /* LD */
    case 49: g_ee.fpr[rt] = (uint32_t)ee_rd(va, 4); break;                         /* LWC1 */
    default: return 0;
    }
    return 1;
}
static void jx_vu_lower(uint32_t op) { g_impure++; vu_macro_lower(op); }   /* PCX_EE_CHECK: VU0 data memory is not compared */

/* PCX_EE_CHECK: what a block stores is noted first, so it can be taken back */
typedef struct { uint8_t *p; int size; uint8_t old[16]; } LogEnt;
#define MAXLOG 4096
static LogEnt g_log[MAXLOG];
static int g_nlog;
static void jx_log(uint8_t *p, int size) {
    if (g_nlog < MAXLOG) { g_log[g_nlog].p = p; g_log[g_nlog].size = size; memcpy(g_log[g_nlog].old, p, (size_t)size); }
    g_nlog++;
}

/* ------------------------------------------------------------ code generation
 * Registers in generated code: rbx = &g_ee (other globals are reached from it too), r12 = instructions left in the
 * slice, rsi = r12 when cycles and Count were last brought up to date, r13 = g_ee_ram, r15 = g_jmap, rbp = g_code,
 * r14d = the next pc when a branch target is only known at run time, rdi = scratch kept across calls.
 * Within a block r12 is brought down at the end of each path; g->k counts the instructions run since it was
 * exact (the current one included). */
typedef struct { uint32_t pc, op; int cls; } Ins;
enum { K_PLAIN, K_BRANCH, K_TERM };

typedef struct { int slot, dyn; uint32_t next; } Ctx;   /* a delay slot, and where its branch goes: r14d or next */
enum { CK_MEM, CK_HIT, CK_LOOP, CK_SELF, CK_MISS, CK_DMISS, CK_CALL };
enum { M_LB, M_LBU, M_LH, M_LHU, M_LW, M_LWU, M_LD, M_LQ, M_LWC1, M_LQC2, M_SB, M_SH, M_SW, M_SD, M_SQ, M_SWC1, M_SQC2 };
static const int g_msize[] = { 1, 1, 2, 2, 4, 4, 8, 16, 4, 16, 1, 2, 4, 8, 16, 4, 16 };
#define M_STORE(m) ((m) >= M_SB)
#define M_Q(m) ((m) == M_LQ || (m) == M_SQ || (m) == M_LQC2 || (m) == M_SQC2)   /* 128 bits, the address rounded down */
typedef struct {
    int kind;
    uint8_t *from, *back;      /* the jump to patch to the cold code; where to go on (NULL: the run ends) */
    uint32_t pc, op, t;        /* the instruction; CK_LOOP/CK_SELF: the target (unless tdyn), CK_MISS: the next pc */
    int k, mk, tdyn;           /* mk: the access (CK_MEM, CK_HIT) or the call out (CK_CALL) */
    Ctx ctx;
} Cold;
#define MAXCOLD 400
typedef struct {
    Em e;
    uint32_t pc;
    int k;
    Ctx ctx;
    int ncold;
    Cold cold[MAXCOLD];
} Gen;

static Cold *cold(Gen *g, int kind, uint8_t *from) {
    Cold *c = &g->cold[g->ncold < MAXCOLD - 1 ? g->ncold++ : g->ncold];
    memset(c, 0, sizeof *c);
    c->kind = kind; c->from = from; c->pc = g->pc; c->k = g->k; c->ctx = g->ctx;
    return c;
}

static void sync_cycles(Em *e) {   /* cycles and Count catch up with r12 */
    mov_rr(e, 1, RAX, RSI);
    rr(e, 1, 0x29, R12, RAX);                       /* sub rax, r12 */
    mem(e, 1, 0x01, RAX, RBX, -1, OFF(cycles));     /* add [cycles], rax */
    mem(e, 0, 0x01, RAX, RBX, -1, COUNT);           /* add [count], eax */
    mov_rr(e, 1, RSI, R12);
}
/* before a call out from the instruction at pc: the state ee_cpu.c's loop has at this point; r12 made exact */
static void sync_state(Em *e, const Ctx *c, uint32_t pc, int k) {
    st32i(e, glob(&g_ee_ipc), pc);
    if (!c->slot) { st32i(e, OFF(pc), pc + 4); st32i(e, OFF(npc), pc + 8); }
    else {
        if (c->dyn) { st32(e, OFF(pc), R14); mem(e, 0, 0x8D, RAX, R14, -1, 4); st32(e, OFF(npc), RAX); }
        else { st32i(e, OFF(pc), c->next); st32i(e, OFF(npc), c->next + 4); }
        st32i(e, OFF(in_delay), 1);
    }
    if (k) alu_ri(e, 1, X_SUB, R12, k);
    sync_cycles(e);
}

/* Call outs go through shared stubs (made by emit_common), which keeps the blocks small. A stub is called with
 * ecx = the instruction (TF_HIT: the RAM offset, r10d the size), edx = its pc, r8d = g->k, r9d = the branch target of a
 * delay slot (TC_SLOT); it sets the state as sync_state() does, calls the C routine and then goes on (TK_CONT: r12
 * stays exact; TK_RESUME: r12 goes back up by k, for cold code that returns to the main path) or ends the run. */
enum { TF_EXEC, TF_COP2, TF_LQC2, TF_SQC2, TF_HIT, TF_N };
enum { TC_PLAIN, TC_SLOT, TC_DYN };
enum { TK_CONT, TK_RESUME, TK_EXIT };
static uint8_t *g_thunk[TF_N][3][3], *g_miss;
static void thunk_call(Em *e, int fn, const Ctx *c, int kind, uint32_t op, uint32_t pc, int k, int size) {
    int ck = !c->slot ? TC_PLAIN : c->dyn ? TC_DYN : TC_SLOT;
    if (fn == TF_HIT) { mov_rr(e, 0, RCX, RAX); movi32(e, R10, (uint32_t)size); } else movi32(e, RCX, op);
    movi32(e, RDX, pc);
    movi32(e, R8, (uint32_t)k);
    if (ck == TC_SLOT) movi32(e, R9, c->next);
    call(e, g_thunk[fn][ck][kind]);
}
/* a call out on the main path that may stop the run */
static void call_sync(Gen *g, int fn, uint32_t op) {
    thunk_call(&g->e, fn, &g->ctx, TK_CONT, op, g->pc, g->k, 0);
    g->k = 0;
}

#define VF(n) glob(g_vu[0].vf[n])
/* COP2 transfers and operations while a VU0 micro program runs: the cold path calls the interpreter's routine (fn)
 * with the state brought up to date (it runs VU0 up to this cycle, then waits if it must); c->back is set by the caller */
static Cold *vu0_idle(Gen *g, int fn, uint32_t op) {
    alu_mi(&g->e, 0, X_CMP, glob(&g_vu[0].running), 0);
    Cold *c = cold(g, CK_CALL, jcc(&g->e, CC_NE));
    c->op = op; c->mk = fn;
    return c;
}

/* the load or store mk with the address [base + index + disp] */
static void access(Gen *g, int mk, int rt, int base, int index, int32_t disp) {
    Em *e = &g->e;
    if (g_check && M_STORE(mk)) {   /* note what is there before */
        mov_rr(e, 0, RDI, RAX);
        mem(e, 1, 0x8D, RCX, base, index, disp);
        movi32(e, RDX, (uint32_t)g_msize[mk]);
        call(e, (const void *)jx_log);
        mov_rr(e, 0, RAX, RDI);
    }
    switch (mk) {
    case M_LB: mem(e, 1, 0x0FBE, RCX, base, index, disp); st64(e, GPR(rt), RCX); break;
    case M_LBU: mem(e, 0, 0x0FB6, RCX, base, index, disp); st64(e, GPR(rt), RCX); break;
    case M_LH: mem(e, 1, 0x0FBF, RCX, base, index, disp); st64(e, GPR(rt), RCX); break;
    case M_LHU: mem(e, 0, 0x0FB7, RCX, base, index, disp); st64(e, GPR(rt), RCX); break;
    case M_LW: mem(e, 1, 0x63, RCX, base, index, disp); st64(e, GPR(rt), RCX); break;
    case M_LWU: mem(e, 0, 0x8B, RCX, base, index, disp); st64(e, GPR(rt), RCX); break;
    case M_LD: mem(e, 1, 0x8B, RCX, base, index, disp); st64(e, GPR(rt), RCX); break;
    case M_LQ: mem(e, 0, 0x0F10, 0, base, index, disp); mem(e, 0, 0x0F11, 0, RBX, -1, GPR(rt)); break;
    case M_LWC1: mem(e, 0, 0x8B, RCX, base, index, disp); st32(e, FPR(rt), RCX); break;
    case M_LQC2: mem(e, 0, 0x0F10, 0, base, index, disp); mem(e, 0, 0x0F11, 0, RBX, -1, VF(rt)); break;
    case M_SQC2: mem(e, 0, 0x0F10, 0, RBX, -1, VF(rt)); mem(e, 0, 0x0F11, 0, base, index, disp); break;
    case M_SB: ld32(e, RCX, GPR(rt)); mem(e, 0, 0x88, RCX, base, index, disp); break;
    case M_SH: ld32(e, RCX, GPR(rt)); e1(e, 0x66); mem(e, 0, 0x89, RCX, base, index, disp); break;
    case M_SW: ld32(e, RCX, GPR(rt)); mem(e, 0, 0x89, RCX, base, index, disp); break;
    case M_SD: ld64(e, RCX, GPR(rt)); mem(e, 1, 0x89, RCX, base, index, disp); break;
    case M_SQ: mem(e, 0, 0x0F10, 0, RBX, -1, GPR(rt)); mem(e, 0, 0x0F11, 0, base, index, disp); break;
    case M_SWC1: ld32(e, RCX, FPR(rt)); mem(e, 0, 0x89, RCX, base, index, disp); break;
    }
}

/* Loads and stores: main RAM (kuseg, kseg0, kseg1, aligned: the test of ee_ram_ptr) inline; the scratchpad in the
 * cold code; anything else (I/O, an unaligned address, an exception) through the interpreter. A store to a word
 * that code was built from drops that code and ends the run after the store. */
static void gen_mem(Gen *g, int mk, uint32_t op) {
    Em *e = &g->e;
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, size = g_msize[mk], q = M_Q(mk);
    int32_t imm = (int16_t)op;
    Cold *w = mk == M_LQC2 || mk == M_SQC2 ? vu0_idle(g, mk == M_LQC2 ? TF_LQC2 : TF_SQC2, op) : NULL;
    if (rs) { ld32(e, RAX, GPR(rs)); if (imm) alu_ri(e, 0, X_ADD, RAX, imm); }
    else movi32(e, RAX, (uint32_t)imm);
    e1(e, 0xA9); e4(e, 0x5E000000u | (q ? 0u : (uint32_t)(size - 1)));   /* test eax, imm32 */
    Cold *c = cold(g, CK_MEM, jcc(e, CC_NE));
    c->op = op; c->mk = mk;
    alu_ri(e, 0, X_AND, RAX, q ? 0x01FFFFF0 : 0x01FFFFFF);
    access(g, mk, rt, R13, RAX, 0);
    if (M_STORE(mk)) {   /* the code map: one byte per word */
        mov_rr(e, 0, RCX, RAX);
        sh_ri(e, 0, S_SHR, RCX, 2);
        if (size <= 4) { mem(e, 0, 0x80, X_CMP, RBX, RCX, glob(g_ee_code_map)); e1(e, 0); }
        else if (size == 8) { e1(e, 0x66); mem(e, 0, 0x83, X_CMP, RBX, RCX, glob(g_ee_code_map)); e1(e, 0); }
        else { mem(e, 0, 0x83, X_CMP, RBX, RCX, glob(g_ee_code_map)); e1(e, 0); }
        Cold *h = cold(g, CK_HIT, jcc(e, CC_NE));
        h->op = op; h->mk = mk;
    }
    c->back = e->p;
    if (w) w->back = e->p;
}

static void gen_cold_mem(Gen *g, Cold *c) {
    Em *e = &g->e;
    int size = g_msize[c->mk], q = M_Q(c->mk), rt = (c->op >> 16) & 31;
    uint8_t *gen1 = NULL, *gen2;
    if (!q && size > 1) { e1(e, 0xA9); e4(e, (uint32_t)(size - 1)); gen1 = jcc(e, CC_NE); }   /* unaligned: an exception */
    mov_rr(e, 0, RCX, RAX);
    alu_ri(e, 0, X_AND, RCX, (int32_t)0xFFFFC000u);
    alu_ri(e, 0, X_CMP, RCX, 0x70000000);
    gen2 = jcc(e, CC_NE);
    alu_ri(e, 0, X_AND, RAX, q ? 0x3FF0 : 0x3FFF);                /* the scratchpad */
    access(g, c->mk, rt, RBX, RAX, glob(g_ee_spr));
    jmp_to(e, c->back);
    patch(gen2, e->p);
    if (!q && !M_STORE(c->mk)) {   /* a plain register: eax is still the address */
        movi32(e, RCX, c->op);
        mov_rr(e, 0, RDX, RAX);
        call(e, (const void *)jx_ld_io);
        test_r(e, 0, RAX);
        jcc_to(e, CC_NE, c->back);
    }
    if (gen1) patch(gen1, e->p);
    thunk_call(e, TF_EXEC, &c->ctx, TK_RESUME, c->op, c->pc, c->k, 0);
    jmp_to(e, c->back);
}

/* the end of a path: r12 down by what it ran, then on to the block at next */
static void end_static(Gen *g, uint32_t next) {
    Em *e = &g->e;
    if (g->k) alu_ri(e, 1, X_SUB, R12, g->k);
    g->k = 0;
    if (g_check || (next & 0xFE000003u)) {
        st32i(e, OFF(pc), next); st32i(e, OFF(npc), next + 4);
        jmp_to(e, g_exit);
        return;
    }
    mem(e, 0, 0x8B, RAX, R15, -1, (int32_t)next);   /* mov eax, [r15 + next]: g_jmap[next >> 2] */
    test_r(e, 0, RAX);
    Cold *c = cold(g, CK_MISS, jcc(e, CC_E));
    c->t = next;
    rr(e, 1, 0x01, RBP, RAX);                       /* add rax, rbp */
    e1(e, 0xFF); e1(e, 0xE0);                       /* jmp rax */
}
static void end_dynamic(Gen *g) {   /* the next pc is in r14d */
    Em *e = &g->e;
    if (g->k) alu_ri(e, 1, X_SUB, R12, g->k);
    g->k = 0;
    if (g_check) { cold(g, CK_DMISS, jmp(e)); return; }
    rr(e, 0, 0xF7, 0, R14); e4(e, 0xFE000003u);    /* test r14d, imm32 */
    cold(g, CK_DMISS, jcc(e, CC_NE));
    mov_rr(e, 0, RAX, R14);
    mem(e, 0, 0x8B, RAX, R15, RAX, 0);
    test_r(e, 0, RAX);
    cold(g, CK_DMISS, jcc(e, CC_E));
    rr(e, 1, 0x01, RBP, RAX);
    e1(e, 0xFF); e1(e, 0xE0);
}

/* A taken backward branch (target t, or r14d): ee_loop_hit's counting inline; when it would say "eighth time",
 * the call with the state ee_block.c has there. */
static void loop_check(Gen *g, uint32_t b, uint32_t t, int tdyn) {
    Em *e = &g->e;
    int32_t lt = glob(&g_ee_loop_hits.t), lb = glob(&g_ee_loop_hits.b), lh = glob(&g_ee_loop_hits.hits);
    uint8_t *r1, *r2, *done;
    if (tdyn) mem(e, 0, 0x39, R14, RBX, -1, lt);    /* cmp [t], r14d */
    else alu_mi(e, 0, X_CMP, lt, (int32_t)t);
    r1 = jcc(e, CC_NE);
    alu_mi(e, 0, X_CMP, lb, (int32_t)b);
    r2 = jcc(e, CC_NE);
    ld32(e, RAX, lh);
    alu_ri(e, 0, X_CMP, RAX, 7);
    Cold *c = cold(g, CK_LOOP, jcc(e, CC_E));
    c->t = t; c->tdyn = tdyn;
    rr(e, 0, 0xFF, 0, RAX);                         /* inc eax */
    st32(e, lh, RAX);
    done = jmp(e);
    patch(r1, e->p); patch(r2, e->p);
    if (tdyn) st32(e, lt, R14); else st32i(e, lt, t);
    st32i(e, lb, b);
    st32i(e, lh, 1);
    patch(done, e->p);
    c->back = e->p;
}

static void gen_plain(Gen *g, uint32_t op);

static void gen_slot(Gen *g, const Ins *s, int dyn, uint32_t next) {
    Ctx keep = g->ctx;
    g->ctx.slot = 1; g->ctx.dyn = dyn; g->ctx.next = next;
    g->pc = s->pc; g->k++;
    gen_plain(g, s->op);
    g->ctx = keep;
}

/* the taken path of a branch at b to a fixed target t */
static void taken_static(Gen *g, uint32_t b, uint32_t t, const Ins *s) {
    if (g_spin && t < b) loop_check(g, b, t, 0);
    if (t == b) { Cold *c = cold(g, CK_SELF, jmp(&g->e)); c->t = t; return; }
    gen_slot(g, s, 0, t);
    end_static(g, t);
}
/* the taken path when the target is in r14d */
static void taken_dynamic(Gen *g, uint32_t b, const Ins *s) {
    Em *e = &g->e;
    if (g_spin) {
        alu_ri(e, 0, X_CMP, R14, (int32_t)b);
        uint8_t *fwd = jcc(e, CC_AE);
        loop_check(g, b, 0, 1);
        patch(fwd, e->p);
    }
    alu_ri(e, 0, X_CMP, R14, (int32_t)b);
    Cold *c = cold(g, CK_SELF, jcc(e, CC_E));
    c->tdyn = 1;
    gen_slot(g, s, 1, 0);
    end_dynamic(g);
}

/* a branch through the interpreter; it leaves npc and branch_next as a taken or not taken branch does */
static void branch_interp(Gen *g, uint32_t op, uint32_t b, const Ins *s) {
    Em *e = &g->e;
    sync_state(e, &g->ctx, b, g->k);
    g->k = 0;
    movi32(e, RCX, op);
    call(e, (const void *)jx_branch);
    test_r(e, 0, RAX);
    uint8_t *lnt = jcc(e, CC_E);
    ld32(e, R14, OFF(npc));
    st32i(e, OFF(branch_next), 0);
    taken_dynamic(g, b, s);
    patch(lnt, e->p);
    end_static(g, b + 8);
}

static void gen_branch(Gen *g, const Ins *bi, const Ins *s) {
    Em *e = &g->e;
    uint32_t op = bi->op, b = bi->pc, o = op >> 26;
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, likely = 0, cc = -1;
    uint32_t t = b + 4 + ((uint32_t)(int32_t)(int16_t)op << 2);
    g->pc = b; g->k++;
    switch (o) {
    case 0:   /* JR, JALR: the target is read before the link is written */
        ld32(e, R14, GPR(rs));
        if ((op & 63) == 9 && rd) st64i(e, GPR(rd), (int32_t)(b + 8));
        taken_dynamic(g, b, s);
        return;
    case 2: case 3:
        if (o == 3) st64i(e, GPR(31), (int32_t)(b + 8));
        taken_static(g, b, ((b + 4) & 0xF0000000u) | ((op & 0x3FFFFFFu) << 2), s);
        return;
    case 4: case 5: case 20: case 21:   /* BEQ, BNE (likely) */
        if (rs == rt) { cc = -2; break; }
        if (!rs || !rt) { mem(e, 1, 0x83, X_CMP, RBX, -1, GPR(rs ? rs : rt)); e1(e, 0); }
        else { ld64(e, RAX, GPR(rs)); mem(e, 1, 0x3B, RAX, RBX, -1, GPR(rt)); }
        cc = (o & 1) ? CC_E : CC_NE;   /* the jump to the not-taken path */
        likely = o >= 20;
        break;
    case 6: case 7: case 22: case 23:   /* BLEZ, BGTZ (likely) */
        mem(e, 1, 0x83, X_CMP, RBX, -1, GPR(rs)); e1(e, 0);
        cc = (o & 1) ? CC_LE : CC_G;
        likely = o >= 22;
        break;
    case 17: case 18:   /* BC1F, BC1T, BC1FL, BC1TL: the FPU condition bit (a compare ends a run, so a block never
                         * starts with one pending: ee_cpu.c's fcc_wait is 0 here); BC2x: VU0 running */
        if (rs != 8 || rt > 3) goto generic;
        if (o == 17) { mem(e, 0, 0xF7, 0, RBX, -1, OFF(fcr31)); e4(e, 0x00800000u); }   /* test dword [fcr31], imm32 */
        else {   /* while VU0 runs, the interpreter decides (it runs VU0 up to this cycle first); idle, it stays idle */
            alu_mi(e, 0, X_CMP, glob(&g_vu[0].running), 0);
            uint8_t *idle = jcc(e, CC_E);
            int k0 = g->k;
            branch_interp(g, op, b, s);
            patch(idle, e->p);
            g->k = k0;
            alu_mi(e, 0, X_CMP, glob(&g_vu[0].running), 0);
        }
        cc = (rt & 1) ? CC_E : CC_NE;
        likely = rt >= 2;
        break;
    case 1:   /* BLTZ, BGEZ (likely) */
        if (rt <= 3) {
            mem(e, 1, 0x83, X_CMP, RBX, -1, GPR(rs)); e1(e, 0);
            cc = (rt & 1) ? CC_L : CC_GE;
            likely = rt >= 2;
            break;
        }
        /* fall through: BLTZAL and the like */
    default: generic:
        branch_interp(g, op, b, s);
        return;
    }
    if (cc == -2) {   /* BEQ r, r is always taken, BNE r, r never */
        if (o == 4 || o == 20) taken_static(g, b, t, s);
        else if (o == 21) end_static(g, b + 8);
        else { gen_slot(g, s, 0, b + 8); end_static(g, b + 8); }
        return;
    }
    uint8_t *nt = jcc(e, cc);
    int k0 = g->k;
    taken_static(g, b, t, s);
    patch(nt, e->p);
    g->k = k0;
    if (!likely) gen_slot(g, s, 0, b + 8);
    end_static(g, b + 8);
}

/* rd = 32-bit result in eax, sign-extended */
static void put32(Em *e, int rd) { rr(e, 1, 0x63, RAX, RAX); st64(e, GPR(rd), RAX); }
static void get32(Em *e, int r, int n) { if (n) ld32(e, r, GPR(n)); else rr(e, 0, 0x31, r, r); }
static void get64(Em *e, int r, int n) { if (n) ld64(e, r, GPR(n)); else rr(e, 0, 0x31, r, r); }

static void gen_special(Gen *g, uint32_t op) {
    Em *e = &g->e;
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, sa = (op >> 6) & 31, f = op & 63;
    switch (f) {
    case 0: case 2: case 3:   /* SLL, SRL, SRA */
        if (!rd) return;
        get32(e, RAX, rt); sh_ri(e, 0, f == 0 ? S_SHL : f == 2 ? S_SHR : S_SAR, RAX, sa); put32(e, rd); return;
    case 4: case 6: case 7:   /* SLLV, SRLV, SRAV */
        if (!rd) return;
        get32(e, RCX, rs); get32(e, RAX, rt); rr(e, 0, 0xD3, f == 4 ? S_SHL : f == 6 ? S_SHR : S_SAR, RAX); put32(e, rd); return;
    case 20: case 22: case 23:   /* DSLLV, DSRLV, DSRAV */
        if (!rd) return;
        get32(e, RCX, rs); get64(e, RAX, rt); rr(e, 1, 0xD3, f == 20 ? S_SHL : f == 22 ? S_SHR : S_SAR, RAX); st64(e, GPR(rd), RAX); return;
    case 56: case 58: case 59: case 60: case 62: case 63:   /* DSLL, DSRL, DSRA, and the +32 forms */
        if (!rd) return;
        get64(e, RAX, rt);
        sh_ri(e, 1, (f & 3) == 0 ? S_SHL : (f & 3) == 2 ? S_SHR : S_SAR, RAX, sa + (f >= 60 ? 32 : 0));
        st64(e, GPR(rd), RAX); return;
    case 10: case 11: {   /* MOVZ, MOVN */
        if (!rd) return;
        if (!rt) { if (f == 10) { get64(e, RAX, rs); st64(e, GPR(rd), RAX); } return; }
        mem(e, 1, 0x83, X_CMP, RBX, -1, GPR(rt)); e1(e, 0);
        uint8_t *skip = jcc(e, f == 10 ? CC_NE : CC_E);
        get64(e, RAX, rs); st64(e, GPR(rd), RAX);
        patch(skip, e->p);
        return;
    }
    case 15: return;   /* SYNC */
    case 16: if (rd) { ld64(e, RAX, OFF(hi)); st64(e, GPR(rd), RAX); } return;
    case 18: if (rd) { ld64(e, RAX, OFF(lo)); st64(e, GPR(rd), RAX); } return;
    case 17: get64(e, RAX, rs); st64(e, OFF(hi), RAX); return;
    case 19: get64(e, RAX, rs); st64(e, OFF(lo), RAX); return;
    case 40: if (rd) { ld64(e, RAX, OFF(sa)); st64(e, GPR(rd), RAX); } return;   /* MFSA */
    case 41: get64(e, RAX, rs); alu_ri(e, 0, X_AND, RAX, 15); st64(e, OFF(sa), RAX); return;   /* MTSA */
    case 24: case 25:   /* MULT, MULTU: the 64-bit product's halves to LO and HI, sign-extended; rd too */
        if (f == 24) { if (rs) mem(e, 1, 0x63, RAX, RBX, -1, GPR(rs)); else rr(e, 0, 0x31, RAX, RAX);
                       if (rt) mem(e, 1, 0x63, RCX, RBX, -1, GPR(rt)); else rr(e, 0, 0x31, RCX, RCX); }
        else { get32(e, RAX, rs); get32(e, RCX, rt); }
        rr(e, 1, 0x0FAF, RAX, RCX);                 /* imul rax, rcx */
        rr(e, 1, 0x63, RCX, RAX);                   /* movsxd rcx, eax */
        st64(e, OFF(lo), RCX);
        sh_ri(e, 1, S_SAR, RAX, 32);
        if (f == 25) rr(e, 1, 0x63, RAX, RAX);
        st64(e, OFF(hi), RAX);
        if (rd) st64(e, GPR(rd), RCX);
        return;
    case 26: case 27: movi32(e, RCX, op); call(e, (const void *)jx_div); return;
    case 33: case 35:   /* ADDU, SUBU */
        if (!rd) return;
        get32(e, RAX, rs);
        if (rt) mem(e, 0, f == 33 ? 0x03 : 0x2B, RAX, RBX, -1, GPR(rt));
        put32(e, rd); return;
    case 36: case 37: case 38: case 39: case 45: case 47:   /* AND, OR, XOR, NOR, DADDU, DSUBU */
        if (!rd) return;
        if (!rt && f == 36) { rr(e, 0, 0x31, RAX, RAX); st64(e, GPR(rd), RAX); return; }   /* AND with r0 */
        get64(e, RAX, rs);
        if (rt) { static const uint8_t o2[] = { 0x23, 0x0B, 0x33, 0x0B }; mem(e, 1, f >= 45 ? (f == 45 ? 0x03u : 0x2Bu) : o2[f - 36], RAX, RBX, -1, GPR(rt)); }
        if (f == 39) rr(e, 1, 0xF7, 2, RAX);        /* not rax */
        st64(e, GPR(rd), RAX); return;
    case 42: case 43:   /* SLT, SLTU */
        if (!rd) return;
        get64(e, RCX, rs);
        rr(e, 0, 0x31, RAX, RAX);
        if (rt) mem(e, 1, 0x3B, RCX, RBX, -1, GPR(rt)); else test_r(e, 1, RCX);
        rr(e, 0, 0x0F90 | (f == 42 ? CC_L : CC_B), 0, RAX);   /* setcc al */
        st64(e, GPR(rd), RAX); return;
    default: call_sync(g, TF_EXEC, op); return;   /* ADD, SUB, DADD, DSUB (overflow), traps, the rest */
    }
}

/* MMI: the moves, the logic, the compares, the shifts by a constant, the word and halfword minimum and maximum, the
 * packing, unpacking and reordering ops, PMFHL's LW, UW and LH forms and the halfword multiplies PMULTH and PMADDH
 * as SSE2 (both operands loaded first: legacy SSE memory operands would need 16-byte alignment); the rest calls
 * ee_mmi(). 0 if not done here. */
static void xop(Em *e, unsigned op, int d, int s) { e1(e, 0x66); rr(e, 0, 0x0F00 | op, d, s); }                      /* 66 0F op */
static void xsh(Em *e, unsigned op, int ext, int x, int n) { e1(e, 0x66); rr(e, 0, 0x0F00 | op, ext, x); e1(e, (unsigned)n); }   /* shift by n */
static int gen_mmi(Gen *g, uint32_t op) {
    Em *e = &g->e;
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, sa = (op >> 6) & 31, f = op & 63;
    unsigned x = 0;   /* 66 0F x xmm0, xmm1 */
    int sw = 0, sp = 0;   /* sw: xmm0 = rt, xmm1 = rs (else the other way); sp: one of the special cases below */
    switch (f) {
    case 16: if (rd) { ld64(e, RAX, OFF(hi) + 8); st64(e, GPR(rd), RAX); } return 1;   /* MFHI1 */
    case 18: if (rd) { ld64(e, RAX, OFF(lo) + 8); st64(e, GPR(rd), RAX); } return 1;   /* MFLO1 */
    case 17: get64(e, RAX, rs); st64(e, OFF(hi) + 8, RAX); return 1;                    /* MTHI1 */
    case 19: get64(e, RAX, rs); st64(e, OFF(lo) + 8, RAX); return 1;                    /* MTLO1 */
    case 52: case 54: case 55: case 60: case 62: case 63: {   /* PSLLH, PSRLH, PSRAH, PSLLW, PSRLW, PSRAW: rt shifted by sa */
        int word = f >= 60, ext = (f & 3) == 0 ? 6 : (f & 3) == 2 ? 2 : 4;   /* psll, psrl, psra */
        if (!rd) return 1;
        mem(e, 0, 0x0F10, 0, RBX, -1, GPR(rt));
        xsh(e, word ? 0x72 : 0x71, ext, 0, word ? sa : sa & 15);
        mem(e, 0, 0x0F11, 0, RBX, -1, GPR(rd));
        return 1;
    }
    case 48:   /* PMFHL: LW (the low word of each half of LO and HI), UW (the high word), LH (the even halfwords) */
        if (sa != 0 && sa != 1 && sa != 3) return 0;
        if (!rd) return 1;
        mem(e, 0, 0x0F10, 0, RBX, -1, OFF(lo)); mem(e, 0, 0x0F10, 1, RBX, -1, OFF(hi));
        if (sa == 3) {   /* each word's low half sign-extended and packed (never saturates): LO's four, then HI's; then by halves */
            xsh(e, 0x72, 6, 0, 16); xsh(e, 0x72, 4, 0, 16); xsh(e, 0x72, 6, 1, 16); xsh(e, 0x72, 4, 1, 16); xop(e, 0x6B, 0, 1);
            xop(e, 0x70, 0, 0); e1(e, 0xD8);
        } else {
            xop(e, 0x70, 0, 0); e1(e, sa ? 0xDD : 0x88); xop(e, 0x70, 1, 1); e1(e, sa ? 0xDD : 0x88);
            xop(e, 0x62, 0, 1);   /* punpckldq: lo, hi, lo, hi */
        }
        mem(e, 0, 0x0F11, 0, RBX, -1, GPR(rd));
        return 1;
    case 8:   /* MMI0 */
        switch (sa) {
        case 0: x = 0xFE; break;   /* PADDW */
        case 1: x = 0xFA; break;   /* PSUBW */
        case 2: x = 0x66; break;   /* PCGTW: pcmpgtd rs, rt */
        case 3: sp = 300; break;   /* PMAXW */
        case 4: x = 0xFD; break;   /* PADDH */
        case 5: x = 0xF9; break;   /* PSUBH */
        case 6: x = 0x65; break;   /* PCGTH */
        case 7: x = 0xEE; break;   /* PMAXH: pmaxsw */
        case 8: x = 0xFC; break;   /* PADDB */
        case 9: x = 0xF8; break;   /* PSUBB */
        case 10: x = 0x64; break;  /* PCGTB */
        case 18: x = 0x62; sw = 1; break;   /* PEXTLW: punpckldq rt, rs */
        case 22: x = 0x61; sw = 1; break;   /* PEXTLH */
        case 26: x = 0x60; sw = 1; break;   /* PEXTLB */
        case 19: case 23: case 27: sw = 1; sp = sa; break;   /* PPACW, PPACH, PPACB */
        default: return 0;
        }
        break;
    case 40:   /* MMI1 */
        switch (sa) {
        case 2: x = 0x76; break;   /* PCEQW */
        case 3: sp = 301; break;   /* PMINW */
        case 6: x = 0x75; break;   /* PCEQH */
        case 7: x = 0xEA; break;   /* PMINH: pminsw */
        case 10: x = 0x74; break;  /* PCEQB */
        case 18: x = 0x6A; sw = 1; break;   /* PEXTUW: punpckhdq rt, rs */
        case 22: x = 0x69; sw = 1; break;   /* PEXTUH */
        case 26: x = 0x68; sw = 1; break;   /* PEXTUB */
        default: return 0;
        }
        break;
    case 9:   /* MMI2 */
        switch (sa) {
        case 8: case 9: sp = 100 + sa; break;   /* PMFHI, PMFLO */
        case 14: x = 0x6C; sw = 1; break;   /* PCPYLD: punpcklqdq rt, rs */
        case 16: case 28: sp = 310 + (sa == 28); break;   /* PMADDH, PMULTH */
        case 18: x = 0xDB; break;   /* PAND */
        case 19: x = 0xEF; break;   /* PXOR */
        case 30: sw = 1; sp = 303; break;   /* PEXEW */
        case 31: sw = 1; sp = 302; break;   /* PROT3W */
        default: return 0;
        }
        break;
    case 41:   /* MMI3 */
        switch (sa) {
        case 10: sw = 1; sp = 304; break;   /* PINTEH */
        case 14: x = 0x6D; break;   /* PCPYUD: punpckhqdq rs, rt */
        case 18: x = 0xEB; break;   /* POR */
        case 19: sp = 200; break;   /* PNOR */
        case 27: sp = 201; break;   /* PCPYH */
        default: return 0;
        }
        break;
    default: return 0;
    }
    if (sp == 310 || sp == 311) {   /* PMADDH, PMULTH: the eight signed halfword products as words, 0-3 in xmm1 and 4-7 in xmm2;
                                     * products 0, 1, 4, 5 go to (PMADDH: are added to) LO's words, 2, 3, 6, 7 to HI's; rd gets
                                     * the low word of each half of the new LO and HI, as PMFHL.LW gives them */
        mem(e, 0, 0x0F10, 0, RBX, -1, GPR(rs)); mem(e, 0, 0x0F10, 1, RBX, -1, GPR(rt));
        xop(e, 0x6F, 2, 0); xop(e, 0xD5, 2, 1); xop(e, 0xE5, 0, 1);   /* pmullw, pmulhw: the products' low and high halves */
        xop(e, 0x6F, 1, 2); xop(e, 0x61, 1, 0); xop(e, 0x69, 2, 0);   /* punpcklwd, punpckhwd */
        xop(e, 0x6F, 0, 1); xop(e, 0x6C, 0, 2); xop(e, 0x6D, 1, 2);   /* punpcklqdq: 0, 1, 4, 5; punpckhqdq: 2, 3, 6, 7 */
        if (sp == 310) {
            mem(e, 0, 0x0F10, 2, RBX, -1, OFF(lo)); xop(e, 0xFE, 0, 2);
            mem(e, 0, 0x0F10, 2, RBX, -1, OFF(hi)); xop(e, 0xFE, 1, 2);
        }
        mem(e, 0, 0x0F11, 0, RBX, -1, OFF(lo)); mem(e, 0, 0x0F11, 1, RBX, -1, OFF(hi));
        if (rd) {
            xop(e, 0x70, 0, 0); e1(e, 0x88); xop(e, 0x70, 1, 1); e1(e, 0x88); xop(e, 0x62, 0, 1);
            mem(e, 0, 0x0F11, 0, RBX, -1, GPR(rd));
        }
        return 1;
    }
    if (!rd) return 1;   /* these only write rd */
    if (sp == 108 || sp == 109) { mem(e, 0, 0x0F10, 0, RBX, -1, sp == 108 ? OFF(hi) : OFF(lo)); mem(e, 0, 0x0F11, 0, RBX, -1, GPR(rd)); return 1; }
    mem(e, 0, 0x0F10, 0, RBX, -1, GPR(sw ? rt : rs));
    if (sp != 201 && sp != 302 && sp != 303) mem(e, 0, 0x0F10, 1, RBX, -1, GPR(sw ? rs : rt));
    switch (sp) {
    case 0: xop(e, x, 0, 1); break;
    case 300: case 301:   /* PMAXW, PMINW: (rs & m) | (rt & ~m), m = rs > rt or rt > rs */
        if (sp == 300) { xop(e, 0x6F, 2, 0); xop(e, 0x66, 2, 1); } else { xop(e, 0x6F, 2, 1); xop(e, 0x66, 2, 0); }
        xop(e, 0xDB, 0, 2); xop(e, 0xDF, 2, 1); xop(e, 0xEB, 0, 2); break;
    case 302: xop(e, 0x70, 0, 0); e1(e, 0xC9); break;   /* PROT3W: rt's words 1, 2, 0, 3 */
    case 303: xop(e, 0x70, 0, 0); e1(e, 0xC6); break;   /* PEXEW: rt's words 2, 1, 0, 3 */
    case 304: xsh(e, 0x72, 6, 0, 16); xsh(e, 0x72, 2, 0, 16); xsh(e, 0x72, 6, 1, 16); xop(e, 0xEB, 0, 1); break;   /* PINTEH: rt's even halfwords below rs's */
    case 19: rr(e, 0, 0x0FC6, 0, 1); e1(e, 0x88); break;   /* PPACW: shufps xmm0, xmm1, 0x88: rt.w0, rt.w2, rs.w0, rs.w2 */
    case 23:   /* PPACH: the even halfwords, sign-extended to words, packed (never saturates) */
        xsh(e, 0x72, 6, 0, 16); xsh(e, 0x72, 4, 0, 16); xsh(e, 0x72, 6, 1, 16); xsh(e, 0x72, 4, 1, 16); xop(e, 0x6B, 0, 1); break;
    case 27:   /* PPACB: the even bytes the same way */
        xsh(e, 0x71, 6, 0, 8); xsh(e, 0x71, 4, 0, 8); xsh(e, 0x71, 6, 1, 8); xsh(e, 0x71, 4, 1, 8); xop(e, 0x63, 0, 1); break;
    case 200: xop(e, 0xEB, 0, 1); xop(e, 0x76, 1, 1); xop(e, 0xEF, 0, 1); break;   /* por, pcmpeqd (all ones), pxor */
    case 201:   /* PCPYH: halfword 0 and 4 of rt across each half (pshuflw, pshufhw) */
        mem(e, 0, 0x0F10, 0, RBX, -1, GPR(rt));
        e1(e, 0xF2); rr(e, 0, 0x0F70, 0, 0); e1(e, 0); e1(e, 0xF3); rr(e, 0, 0x0F70, 0, 0); e1(e, 0); break;
    }
    mem(e, 0, 0x0F11, 0, RBX, -1, GPR(rd));
    return 1;
}

/* COP2 (VU0 macro mode): transfers and operations go to the interpreter while VU0 runs (vu0_idle: it runs VU0 up to
 * the EE's cycle and does the interlock), otherwise QMFC2/QMTC2 are copies and
 * the rest calls vu.c directly (none of it looks at the EE state); VCALLMS(R), and CTC2 to FBRST or CMSAR1 (they
 * start or stop micro programs) go through the interpreter */
static void gen_cop2(Gen *g, uint32_t op) {
    Em *e = &g->e;
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, f = op & 63, sh = (op >> 6) & 31;
    Cold *c = NULL;
    if (rs >= 16) {
        if (f == 0x38 || f == 0x39) { call_sync(g, TF_COP2, op); return; }
        c = vu0_idle(g, TF_COP2, op);
        int upper = f < 0x30 || (f >= 0x3C && sh < 12);
        const void *fn = upper ? vu_macro_fn(op & 0x01FFFFFFu) : NULL;   /* an FMAC operation: its own routine */
        movi32(e, RCX, fn ? op & 0x01FFFFFFu : op);
        if (fn) call(e, fn);
        else if (upper) call(e, (const void *)vu_macro_upper);
        else call(e, g_check ? (const void *)jx_vu_lower : (const void *)vu_macro_lower);
    } else if (rs == 1 || rs == 2 || rs == 5 || (rs == 6 && rd != 28 && rd != 31)) {
        c = vu0_idle(g, TF_COP2, op);   /* with or without the I bit: a running VU0 is first brought up to now */
        switch (rs) {
        case 1: if (rt) { mem(e, 0, 0x0F10, 0, RBX, -1, VF(rd)); mem(e, 0, 0x0F11, 0, RBX, -1, GPR(rt)); } break;   /* QMFC2 */
        case 5: if (rd) { mem(e, 0, 0x0F10, 0, RBX, -1, GPR(rt)); mem(e, 0, 0x0F11, 0, RBX, -1, VF(rd)); } break;   /* QMTC2 */
        case 2: if (rt) { movi32(e, RCX, (uint32_t)rd); call(e, (const void *)vu0_cfc); put32(e, rt); } break;     /* CFC2 */
        case 6: movi32(e, RCX, (uint32_t)rd); get32(e, RDX, rt); call(e, (const void *)vu0_ctc); break;            /* CTC2 */
        }
    } else { call_sync(g, TF_COP2, op); return; }
    if (c) c->back = e->p;
}

static void gen_plain(Gen *g, uint32_t op) {
    Em *e = &g->e;
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, o = op >> 26;
    int32_t simm = (int16_t)op;
    uint32_t uimm = op & 0xFFFF;
    switch (o) {
    case 0: gen_special(g, op); return;
    case 9: if (rt) { get32(e, RAX, rs); if (simm) alu_ri(e, 0, X_ADD, RAX, simm); put32(e, rt); } return;   /* ADDIU */
    case 25: if (rt) { get64(e, RAX, rs); if (simm) alu_ri(e, 1, X_ADD, RAX, simm); st64(e, GPR(rt), RAX); } return;   /* DADDIU */
    case 10: case 11:   /* SLTI, SLTIU: the immediate is sign-extended (then unsigned for SLTIU) */
        if (!rt) return;
        get64(e, RCX, rs); rr(e, 0, 0x31, RAX, RAX); alu_ri(e, 1, X_CMP, RCX, simm);
        rr(e, 0, 0x0F90 | (o == 10 ? CC_L : CC_B), 0, RAX);
        st64(e, GPR(rt), RAX); return;
    case 12: if (rt) { get32(e, RAX, rs); alu_ri(e, 0, X_AND, RAX, (int32_t)uimm); st64(e, GPR(rt), RAX); } return;   /* ANDI */
    case 13: case 14: if (rt) { get64(e, RAX, rs); if (uimm) alu_ri(e, 1, o == 13 ? X_OR : X_XOR, RAX, (int32_t)uimm); st64(e, GPR(rt), RAX); } return;
    case 15: if (rt) st64i(e, GPR(rt), (int32_t)(uimm << 16)); return;   /* LUI */
    case 17:   /* COP1 */
        if (rs == 0) { if (rt) { mem(e, 1, 0x63, RAX, RBX, -1, FPR(rd)); st64(e, GPR(rt), RAX); } return; }   /* MFC1 */
        if (rs == 4) { get32(e, RAX, rt); st32(e, FPR(rd), RAX); return; }                                    /* MTC1 */
        if (rs == 16) { movi32(e, RCX, op); call(e, (const void *)ee_fpu_s); return; }   /* not a compare: those end a block */
        if (rs == 20) { movi32(e, RCX, op); call(e, (const void *)ee_fpu_w); return; }
        call_sync(g, TF_EXEC, op); return;
    case 18: gen_cop2(g, op); return;
    case 28: if (gen_mmi(g, op)) return; st32i(e, glob(&g_ee_ipc), g->pc); movi32(e, RCX, op); call(e, (const void *)ee_mmi); return;
    case 30: if (rt) gen_mem(g, M_LQ, op); return;   /* LQ to r0 does nothing at all */
    case 31: gen_mem(g, M_SQ, op); return;
    case 32: case 33: case 35: case 36: case 37: case 39: case 55: {
        static const int8_t mk[] = { M_LB, M_LH, -1, M_LW, M_LBU, M_LHU, -1, M_LWU };
        if (!rt) break;   /* still an access (I/O, exceptions): through the interpreter */
        gen_mem(g, o == 55 ? M_LD : mk[o - 32], op);
        return;
    }
    case 40: gen_mem(g, M_SB, op); return;
    case 41: gen_mem(g, M_SH, op); return;
    case 43: gen_mem(g, M_SW, op); return;
    case 63: gen_mem(g, M_SD, op); return;
    case 49: gen_mem(g, M_LWC1, op); return;
    case 57: gen_mem(g, M_SWC1, op); return;
    case 47: case 51: return;   /* CACHE, PREF */
    case 54: if (rt) gen_mem(g, M_LQC2, op); else call_sync(g, TF_LQC2, op); return;
    case 62: gen_mem(g, M_SQC2, op); return;
    default: break;
    }
    call_sync(g, TF_EXEC, op);
}

static void gen_cold(Gen *g, Cold *c) {
    Em *e = &g->e;
    patch(c->from, e->p);
    switch (c->kind) {
    case CK_MEM: gen_cold_mem(g, c); return;
    case CK_HIT:   /* eax: the RAM offset stored to */
        thunk_call(e, TF_HIT, &c->ctx, TK_EXIT, 0, c->pc, c->k, g_msize[c->mk]);
        return;
    case CK_LOOP: {   /* what ee_block.c has set when it calls ee_loop_hit */
        st32i(e, glob(&g_ee_ipc), c->pc);
        st32i(e, OFF(pc), c->pc + 4);
        if (c->tdyn) st32(e, OFF(npc), R14); else st32i(e, OFF(npc), c->t);
        st32i(e, OFF(branch_next), 1);
        if (c->k) alu_ri(e, 1, X_SUB, R12, c->k);
        sync_cycles(e);
        mov_rr(e, 1, RCX, RBX);
        movi32(e, RDX, c->pc);
        if (c->tdyn) mov_rr(e, 0, R8, R14); else movi32(e, R8, c->t);
        mov_rr(e, 0, R9, R12);
        call(e, (const void *)jx_loop);
        rr(e, 1, 0x63, RAX, RAX);                   /* movsxd rax, eax */
        rr(e, 1, 0x39, R12, RAX);                   /* cmp rax, r12 */
        uint8_t *same = jcc(e, CC_E);
        mov_rr(e, 1, R12, RAX); mov_rr(e, 1, RSI, RAX);   /* it ran instructions (and counted their cycles) */
        jmp_to(e, g_exit);
        patch(same, e->p);
        st32i(e, OFF(branch_next), 0);
        if (c->k) alu_ri(e, 1, X_ADD, R12, c->k);
        jmp_to(e, c->back);
        return;
    }
    case CK_SELF:   /* a taken branch to itself: ee_block.c stops the CPU */
        st32i(e, glob(&g_ee_ipc), c->pc);
        st32i(e, OFF(pc), c->pc + 4);
        st32i(e, OFF(npc), c->pc);
        st32i(e, OFF(branch_next), 1);
        if (c->k) alu_ri(e, 1, X_SUB, R12, c->k);
        sync_cycles(e);
        movi32(e, RCX, c->pc);
        call(e, (const void *)jx_selfloop);
        jmp_to(e, g_exit);
        return;
    case CK_MISS: movi32(e, RCX, c->t); jmp_to(e, g_miss); return;
    case CK_CALL: thunk_call(e, c->mk, &c->ctx, TK_RESUME, c->op, c->pc, c->k, 0); jmp_to(e, c->back); return;
    case CK_DMISS: st32(e, OFF(pc), R14); mem(e, 0, 0x8D, RAX, R14, -1, 4); st32(e, OFF(npc), RAX); jmp_to(e, g_exit); return;
    }
}

/* the entry and the exit, at the start of the buffer */
static void emit_common(void) {
    Em em = { g_code }, *e = &em;
    static const int saved[] = { RBX, RBP, RSI, RDI, R12, R13, R14, R15 };
    g_enter = (EnterFn)(void *)e->p;   /* int enter(int n [ecx], const void *code [rdx]) */
    for (int i = 0; i < 8; i++) push(e, saved[i]);
    alu_ri(e, 1, X_SUB, RSP, 40);   /* eight pushes and 40 bytes keep rsp 16-byte aligned at calls */
    movi64(e, RBX, (uint64_t)(uintptr_t)&g_ee);
    rr(e, 1, 0x63, R12, RCX);       /* movsxd r12, ecx */
    mov_rr(e, 1, RSI, R12);
    ld64(e, R13, glob(&g_ee_ram));
    movi64(e, R15, (uint64_t)(uintptr_t)g_jmap);
    movi64(e, RBP, (uint64_t)(uintptr_t)g_code);
    st32i(e, OFF(in_delay), 0);
    e1(e, 0xFF); e1(e, 0xE2);       /* jmp rdx */
    while ((uintptr_t)e->p & 15) e1(e, 0xCC);
    g_exit = e->p;
    sync_cycles(e);
    mov_rr(e, 0, RAX, R12);
    alu_ri(e, 1, X_ADD, RSP, 40);
    for (int i = 7; i >= 0; i--) pop(e, saved[i]);
    e1(e, 0xC3);
    while ((uintptr_t)e->p & 15) e1(e, 0xCC);
    g_miss = e->p;   /* ecx: where the CPU goes on */
    st32(e, OFF(pc), RCX); mem(e, 0, 0x8D, RAX, RCX, -1, 4); st32(e, OFF(npc), RAX);
    jmp_to(e, g_exit);
    static const void *const fns[TF_N] = { (const void *)jx_exec, (const void *)jx_cop2, (const void *)jx_lqc2, (const void *)jx_sqc2, (const void *)jx_code_hit };
    for (int fn = 0; fn < TF_N; fn++)
        for (int ck = 0; ck < 3; ck++)
            for (int kind = 0; kind < 3; kind++) {
                while ((uintptr_t)e->p & 15) e1(e, 0xCC);
                g_thunk[fn][ck][kind] = e->p;
                st32(e, glob(&g_ee_ipc), RDX);
                if (ck == TC_PLAIN) { mem(e, 0, 0x8D, RAX, RDX, -1, 4); st32(e, OFF(pc), RAX); mem(e, 0, 0x8D, RAX, RDX, -1, 8); st32(e, OFF(npc), RAX); }
                else {
                    int r = ck == TC_SLOT ? R9 : R14;
                    st32(e, OFF(pc), r); mem(e, 0, 0x8D, RAX, r, -1, 4); st32(e, OFF(npc), RAX);
                    st32i(e, OFF(in_delay), 1);
                }
                rr(e, 1, 0x29, R8, R12);           /* sub r12, r8 */
                mov_rr(e, 1, RDI, R8);
                sync_cycles(e);
                alu_ri(e, 1, X_SUB, RSP, 40);      /* the return address and 40 bytes: aligned at the call */
                if (fn == TF_HIT) mov_rr(e, 0, RDX, R10);
                call(e, fns[fn]);
                alu_ri(e, 1, X_ADD, RSP, 40);
                if (ck != TC_PLAIN) st32i(e, OFF(in_delay), 0);
                if (kind == TK_EXIT) { alu_ri(e, 1, X_ADD, RSP, 8); jmp_to(e, g_exit); continue; }
                test_r(e, 0, RAX);
                uint8_t *stop = jcc(e, CC_NE);
                if (kind == TK_RESUME) rr(e, 1, 0x01, RDI, R12);   /* add r12, rdi */
                e1(e, 0xC3);
                patch(stop, e->p);
                alu_ri(e, 1, X_ADD, RSP, 8);
                jmp_to(e, g_exit);
            }
    while ((uintptr_t)e->p & 15) e1(e, 0xCC);
    g_base_used = g_used = (size_t)(e->p - g_code);
}

/* ------------------------------------------------------------ blocks */
static int classify(uint32_t op) {   /* as ee_block.c's decode() sorts instructions */
    uint32_t o = op >> 26, rs = (op >> 21) & 31, rt = (op >> 16) & 31;
    switch (o) {
    case 0: return (op & 63) == 8 || (op & 63) == 9 ? K_BRANCH : (op & 63) == 12 || (op & 63) == 13 ? K_TERM : K_PLAIN;
    case 1: return rt <= 3 || (rt >= 16 && rt <= 19) ? K_BRANCH : K_PLAIN;
    case 2: case 3: case 4: case 5: case 6: case 7: case 20: case 21: case 22: case 23: return K_BRANCH;
    case 16: return K_TERM;
    case 17: return rs == 8 ? K_BRANCH : rs == 16 && (op & 63) >= 48 ? K_TERM : K_PLAIN;
    case 18: return rs == 8 ? K_BRANCH : K_PLAIN;
    default: return K_PLAIN;
    }
}

static void kill(JB *j) {
    j->dead = 1;
    if (!j->slot) g_jmap[j->pc >> 2] = 0;
    else if (g_short[j->slot - 1].jb == (uint32_t)(j - g_jb) + 1) g_short[j->slot - 1].pc = ~0u;
    for (uint32_t w = j->pc >> 2; w < (j->pc >> 2) + j->nwords; w++) g_ee_code_map[w] -= EE_CODE_JIT;
    g_gen++;
    g_n_dropped++;
}

static void reset_all(void) {
    for (uint32_t i = 0; i < g_njb; i++) if (!g_jb[i].dead) { kill(&g_jb[i]); g_n_dropped--; }
    memset(g_pg_head, 0, sizeof g_pg_head);
    memset(g_short, 0xFF, sizeof g_short);
    for (uint32_t p = 0; p < RAM_SIZE / 4096; p++) g_ee_code_pg[p] &= (uint8_t)~EE_CODE_JIT;
    g_njb = 0;
    g_gen++;
    g_n_flushes++;
    if (g_depth) g_reset_pending = 1; else g_used = g_base_used;
}

void ee_jit_flush(void) { if (g_on > 0) reset_all(); }

void ee_jit_invalidate(uint32_t off, uint32_t len) {
    if (g_on <= 0 || !len || off >= RAM_SIZE) return;
    uint32_t a = off & ~3u, b = off + len > RAM_SIZE ? RAM_SIZE : off + len;
    for (uint32_t p = a >> 12; p <= (b - 1) >> 12; p++) {
        uint32_t *link = &g_pg_head[p];
        while (*link) {
            JB *j = &g_jb[*link - 1];
            int w = (j->pc >> 12) == p ? 0 : 1;
            if (!j->dead && j->pc < b && a < j->pc + 4 * j->nwords) kill(j);
            if (j->dead) *link = j->link[w]; else link = &j->link[w];
        }
    }
}

/* the block at pc; limit > 0: the short block of at most limit instructions, NULL-like 0 if it would be empty */
static uint32_t compile(uint32_t pc, int limit) {
    static Gen gen;
    Ins ins[MAXBODY + 2];
    int nb = 0, br = 0, maxb = limit > 0 && limit < MAXBODY ? limit : MAXBODY;
    if (g_used + BLOCK_ROOM > CODE_SIZE || g_njb >= MAX_JB) {
        if (g_depth) return 0;
        LOG("ee jit: code buffer full (%u blocks, %zu KB), starting again", g_njb, g_used >> 10);
        reset_all();
    }
    for (uint32_t a = pc; nb < maxb && a + 4 <= RAM_SIZE; a += 4) {
        uint32_t op, sop;
        memcpy(&op, g_ee_ram + a, 4);
        int c = classify(op);
        if (c == K_BRANCH && limit) break;   /* a short block stops before a branch */
        if (c == K_BRANCH) {   /* with its delay slot, if that is a plain instruction; else the branch is stepped */
            if (a + 8 <= RAM_SIZE) {
                memcpy(&sop, g_ee_ram + a + 4, 4);
                if (classify(sop) == K_PLAIN) { ins[nb].pc = a; ins[nb].op = op; ins[nb + 1].pc = a + 4; ins[nb + 1].op = sop; br = 1; }
            }
            break;
        }
        ins[nb].pc = a; ins[nb].op = op; ins[nb].cls = c;
        nb++;
        if (c == K_TERM) break;
    }
    if (limit && !nb) return 0;
    Gen *g = &gen;
    uint8_t *start = g_code + g_used;
    uint32_t words = (uint32_t)nb + (br ? 2u : 0u);
    g->e.p = start; g->ncold = 0; g->k = 0; memset(&g->ctx, 0, sizeof g->ctx);
    Em *e = &g->e;
    if (!words) {   /* a branch whose delay slot is itself a branch (or ends a block): stepped by ee_cpu.c */
        st32i(e, glob(&g_step_here), 1);
        st32i(e, OFF(pc), pc); st32i(e, OFF(npc), pc + 4);
        jmp_to(e, g_exit);
        words = 1;
    } else {
        g->pc = pc;
        alu_ri(e, 1, X_CMP, R12, (int32_t)words);   /* room for the whole block in the slice? */
        Cold *c = cold(g, CK_MISS, jcc(e, CC_L));
        c->t = pc;
        int ended = 0;
        for (int i = 0; i < nb; i++) {
            g->pc = ins[i].pc; g->k++;
            if (ins[i].cls == K_TERM) {   /* the call out decides where the CPU goes on: back to ee_cpu.c */
                thunk_call(e, TF_EXEC, &g->ctx, TK_EXIT, ins[i].op, g->pc, g->k, 0);
                g->k = 0;
                ended = 1;
                break;
            }
            gen_plain(g, ins[i].op);
        }
        if (!ended) {
            if (br) gen_branch(g, &ins[nb], &ins[nb + 1]);
            else end_static(g, pc + 4 * (uint32_t)nb);
        }
        for (int i = 0; i < g->ncold; i++) gen_cold(g, &g->cold[i]);
        if (g->ncold >= MAXCOLD - 1) LOG("ee jit: too many cold paths at %08X", pc);
    }
    while ((uintptr_t)e->p & 15) e1(e, 0xCC);
    g_used = (size_t)(e->p - g_code);
    FlushInstructionCache(GetCurrentProcess(), start, (SIZE_T)(e->p - start));
    /* the block's record, its pages and its words */
    JB *j = &g_jb[g_njb];
    uint32_t idx = ++g_njb, p0 = pc >> 12, p1 = (pc + 4 * words - 1) >> 12;
    j->pc = pc; j->nwords = words; j->code = (uint32_t)(start - g_code); j->dead = 0; j->slot = 0;
    j->link[0] = g_pg_head[p0]; g_pg_head[p0] = idx;
    j->link[1] = 0;
    if (p1 != p0) { j->link[1] = g_pg_head[p1]; g_pg_head[p1] = idx; }
    for (uint32_t w = pc >> 2; w < (pc >> 2) + words; w++) g_ee_code_map[w] += EE_CODE_JIT;
    g_ee_code_pg[p0] |= EE_CODE_JIT; g_ee_code_pg[p1] |= EE_CODE_JIT;
    if (limit) {
        uint32_t sl = short_new_slot(pc, limit);
        g_short[sl].pc = pc; g_short[sl].n = (uint32_t)limit; g_short[sl].code = j->code; g_short[sl].jb = idx;
        j->slot = sl + 1;
    } else g_jmap[pc >> 2] = j->code;
    g_n_compiled++;
    if (!(g_n_compiled & (g_n_compiled - 1)) && g_n_compiled >= 1024)
        LOG("ee jit: %llu blocks compiled, %llu dropped, %llu flushes, %zu KB of code", (unsigned long long)g_n_compiled,
            (unsigned long long)g_n_dropped, (unsigned long long)g_n_flushes, g_used >> 10);
    return j->code;
}

/* ------------------------------------------------------------ the checker */
typedef struct { const char *name; int off, size, elem; } Field;
#define FLD(f, el) { #f, (int)offsetof(EE, f), (int)sizeof(((EE *)0)->f), el }
static const Field g_fields[] = {   /* in_delay and exc are not compared: the next instruction sets them before anything reads them */
    FLD(r, 8), FLD(hi, 8), FLD(lo, 8), FLD(sa, 8), FLD(pc, 4), FLD(npc, 4), FLD(cop0, 4), FLD(fpr, 4), FLD(acc, 4),
    FLD(fcr31, 4), FLD(branch_next, 4), FLD(cycles, 8), FLD(halted, 4), FLD(idle, 4), FLD(pccr, 4), FLD(pcr, 4),
    FLD(perf_en, 4), FLD(fcc_wait, 4), FLD(fcc_val, 4),
};
static uint64_t g_checked, g_unchecked, g_differ;

static int check_run(int n, uint32_t off, uint32_t pc) {
    static EE s_ee, j_ee;
    static Vu s_vu, j_vu;
    static uint8_t newv[MAXLOG][16];
    EELoopHits lh_saved = g_ee_loop_hits, lh_jit;
    uint64_t imp = g_impure;
    s_ee = g_ee; s_vu = g_vu[0];
    g_nlog = 0;
    int n2 = g_enter(n, g_code + off);
    if (n2 == n) return n2;
    if (g_impure != imp || g_nlog > MAXLOG) { g_unchecked++; return n2; }
    j_ee = g_ee; lh_jit = g_ee_loop_hits; j_vu = g_vu[0];
    for (int i = 0; i < g_nlog; i++) memcpy(newv[i], g_log[i].p, (size_t)g_log[i].size);
    for (int i = g_nlog - 1; i >= 0; i--) memcpy(g_log[i].p, g_log[i].old, (size_t)g_log[i].size);
    g_ee = s_ee; g_ee_loop_hits = lh_saved; g_vu[0] = s_vu;
    int r = ee_ref_steps(n - n2, n, g_spin);
    char msg[200];
    msg[0] = 0;
    if (r != n2) snprintf(msg, sizeof msg, "instructions run: jit %d, interpreter %d", n - n2, n - r);
    for (size_t f = 0; !msg[0] && f < sizeof g_fields / sizeof g_fields[0]; f++) {
        const Field *d = &g_fields[f];
        const uint8_t *pa = (const uint8_t *)&j_ee + d->off, *pb = (const uint8_t *)&g_ee + d->off;
        for (int o = 0; o < d->size; o += d->elem)
            if (memcmp(pa + o, pb + o, (size_t)d->elem)) {
                uint64_t va = 0, vb = 0;
                memcpy(&va, pa + o, (size_t)d->elem); memcpy(&vb, pb + o, (size_t)d->elem);
                snprintf(msg, sizeof msg, "%s[%d]: jit %llX, interpreter %llX", d->name, o / d->elem, (unsigned long long)va, (unsigned long long)vb);
                break;
            }
    }
    for (int i = 0; !msg[0] && i < g_nlog; i++)
        if (memcmp(newv[i], g_log[i].p, (size_t)g_log[i].size))
            snprintf(msg, sizeof msg, "memory at %p (%d bytes)", (void *)g_log[i].p, g_log[i].size);
    if (!msg[0] && memcmp(&lh_jit, &g_ee_loop_hits, sizeof lh_jit)) snprintf(msg, sizeof msg, "loop counter");
    if (!msg[0] && memcmp(&j_vu, &g_vu[0], sizeof j_vu)) {
        const uint8_t *pa = (const uint8_t *)&j_vu, *pb = (const uint8_t *)&g_vu[0];
        size_t o = 0;
        while (pa[o] == pb[o]) o++;
        snprintf(msg, sizeof msg, "VU0 state at byte %zu", o);
    }
    g_checked++;
    if (msg[0]) {
        g_differ++;
        if (g_differ <= 50) LOG("ee check: block at %08X (start cycle %llu): %s", pc, (unsigned long long)s_ee.cycles, msg);
    }
    if (!(g_checked & (g_checked - 1)) || !(g_checked & ((1u << 22) - 1)))
        LOG("ee check: %llu blocks compared, %llu differed, %llu not comparable (they called out)", (unsigned long long)g_checked,
            (unsigned long long)g_differ, (unsigned long long)g_unchecked);
    return r;
}

/* ------------------------------------------------------------ running */
static uint8_t *alloc_near(size_t size) {   /* within reach of rel32 calls into the program, if possible */
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    for (uintptr_t d = 0x10000000u; d <= 0x60000000u; d += 0x10000000u) {
        void *p = VirtualAlloc((void *)((base + d) & ~(uintptr_t)0xFFFF), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (p) return p;
        if (base > d) { p = VirtualAlloc((void *)((base - d) & ~(uintptr_t)0xFFFF), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE); if (p) return p; }
    }
    return VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
}

int ee_jit_enabled(int spin) {
    if (g_on < 0) {
        const char *s = getenv("PCX_EE_INTERP");
        g_on = !(s && atoi(s));
        s = getenv("PCX_EE_CHECK");
        g_check = s && atoi(s);
        g_spin = spin;
        if (g_on) {
            int64_t far1 = (const char *)g_ee_code_map - (const char *)&g_ee, far2 = (const char *)&g_step_here - (const char *)&g_ee;
            g_code = alloc_near(CODE_SIZE);
            g_jmap = VirtualAlloc(NULL, RAM_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            g_jb = malloc(sizeof(JB) * MAX_JB);
            memset(g_short, 0xFF, sizeof g_short);
            if (!g_code || !g_jmap || !g_jb || far1 < -0x7F000000ll || far1 > 0x7F000000ll || far2 < -0x7F000000ll || far2 > 0x7F000000ll) {
                g_on = 0;
                LOG("ee jit: cannot set up the recompiler, interpreting");
            } else {
                host_prof_code_named(g_code, CODE_SIZE, "ee");
                emit_common();
                LOG("ee jit: on%s", g_check ? " (PCX_EE_CHECK=1: every block is compared with the interpreter)" : "");
            }
        } else LOG("ee jit: off (PCX_EE_INTERP=1)");
    }
    return g_on;
}

int ee_jit_run(int *pn) {
    uint32_t pc = g_ee.pc, off;
    int n = *pn, n2;
    if (g_reset_pending && !g_depth) { g_reset_pending = 0; reset_all(); }   /* blocks made since go too: the buffer starts again */
    if (pc & 0xFE000003u) return 0;   /* only kuseg addresses in RAM (the same code at a kseg0 address is left to ee_block.c) */
    off = g_jmap[pc >> 2];
    if (!off && !(off = compile(pc, 0))) return 0;
    g_step_here = 0;
    g_depth++;
    n2 = g_check ? check_run(n, off, pc) : g_enter(n, g_code + off);
    g_depth--;
    *pn = n2;
    if (n2 != n) return 1;
    if (g_step_here) return 0;
    {   /* no room for the block: its first n instructions as a short block */
        Short *sh = short_find(pc, n);
        if (!sh) {
            if (g_depth && (g_used + BLOCK_ROOM > CODE_SIZE || g_njb >= MAX_JB)) return -1;
            off = compile(pc, n);
            if (!off) { sh = &g_short[short_new_slot(pc, n)]; sh->pc = pc; sh->n = (uint32_t)n; sh->code = 0; sh->jb = 0; }
        } else off = sh->code;
        if (!off) return -1;
        g_depth++;
        n2 = g_check ? check_run(n, off, pc) : g_enter(n, g_code + off);
        g_depth--;
        *pn = n2;
        return n2 != n ? 1 : -1;
    }
}
