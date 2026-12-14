/* EE block cache. A basic block (the instructions from an address up to a branch and its delay slot) is decoded once
 * into a short list of operations, each with a direct pointer to the code that does it and its fields already
 * extracted, so running it needs no fetch, no field extraction and no opcode switch. Rare instructions are run
 * through the general interpreter (ee_exec_op). Everything the guest can observe stays what ee_cpu.c's
 * one-instruction-at-a-time loop gives: the same cycle and COP0 Count after every instruction, the same pc/npc when
 * an instruction calls out (memory-mapped I/O, the HLE kernel, an exception), the same delay-slot rules.
 *
 * A block runs only when the CPU is at a clean point (not between a branch and its delay slot), no compare result
 * is on its way to FCR31 and the performance counters are off, and when the slice has at least as many
 * instructions left as the block has; otherwise ee_cpu.c steps instructions the old way. An instruction that starts
 * a compare or changes the counters, a syscall, and every COP0 instruction end a block.
 *
 * Code that is overwritten is noticed through the code map (ee_priv.h: one byte per word of RAM that a block was
 * built from): a store, an I/O write or a DMA touching such a word drops the whole cache (it is rebuilt as the code
 * runs again) and stops the running block after the writing instruction. */
#include <stdlib.h>
#include <string.h>
#include "ee.h"
#include "ee_fpu.h"
#include "ps2_hw.h"
#include "vu.h"
#include "ee_priv.h"

uint8_t g_ee_code_map[(32u << 20) / 4];
uint8_t g_ee_code_pg[(32u << 20) / 4096];
static uint32_t g_smc_gen, g_run_gen;   /* g_smc_gen counts cache flushes; a running block stops when it changed since it started */
static int g_depth;                     /* blocks running (a nested run happens when an instruction calls a guest callback) */
static int g_reset_pending;

typedef struct DOp DOp;
typedef int (*DFn)(EE *e, const DOp *d);   /* returns 1 to stop the block after this instruction */
struct DOp {
    DFn fn;
    uint32_t pc, op;
    int32_t imm;               /* the sign-extended 16-bit immediate, or what the instruction needs ready (branch target, LUI value) */
    uint8_t rs, rt, rd, sa;
};
enum { BK_STEP, BK_FALL, BK_BR };   /* run one instruction the old way; falls through to the next address; ends in a branch and its slot */
typedef struct Block {
    uint32_t pc;
    int n;                     /* most instructions it executes */
    int nbody, kind;
    uint32_t end;              /* address after the last body instruction */
    DOp *ops;                  /* the body, then (BK_BR) the branch and the delay slot */
} Block;

#define MAXBODY 48
#define ARENA_OPS (1u << 20)
#define HASH_N 16384
static Block *g_hash[HASH_N];
static Block *g_blocks;
static DOp *g_arena;
static uint32_t g_n_blocks, g_n_ops;
#define MAX_BLOCKS 60000
static int g_enabled = -1;

static void mark(uint32_t pc, uint32_t words, uint8_t set, uint8_t clear) {   /* the code map for the words a block was built from */
    uint32_t w0 = (pc & 0x01FFFFFFu) >> 2, w1 = w0 + (words ? words : 1);
    if (w1 > (32u << 20) / 4) w1 = (32u << 20) / 4;
    for (uint32_t w = w0; w < w1; w++) g_ee_code_map[w] = (uint8_t)((g_ee_code_map[w] & ~clear) | set);
    if (set) for (uint32_t p = w0 >> 10; p <= (w1 - 1) >> 10; p++) g_ee_code_pg[p] |= set;
}
static uint32_t block_words(const struct Block *b);

/* Drop every block. The operations of a block that is running stay where they are until it has ended. */
static void flush_all(void) {
    memset(g_hash, 0, sizeof g_hash);
    for (uint32_t i = 0; i < g_n_blocks; i++) mark(g_blocks[i].pc, block_words(&g_blocks[i]), 0, EE_CODE_BLOCK);
    for (uint32_t p = 0; p < (32u << 20) / 4096; p++) g_ee_code_pg[p] &= (uint8_t)~EE_CODE_BLOCK;
    if (g_depth) g_reset_pending = 1; else g_n_blocks = g_n_ops = 0;
}
void ee_code_dirty(void) { flush_all(); g_smc_gen++; ee_jit_flush(); }
void ee_code_hit(uint32_t off, uint32_t len) {
    uint8_t f = 0;
    for (uint32_t w = off >> 2; w <= (off + len - 1) >> 2 && w < (32u << 20) / 4; w++) f |= g_ee_code_map[w];
    if (f & EE_CODE_BLOCK) { flush_all(); g_smc_gen++; }
    if (f & ~EE_CODE_BLOCK) ee_jit_invalidate(off, len);
}
void ee_code_range(uint32_t off, uint32_t len) {
    if (!len || off >= (32u << 20)) return;
    if (len > (32u << 20) - off) len = (32u << 20) - off;
    for (uint32_t p = off >> 12; p <= (off + len - 1) >> 12; p++) {
        if (!g_ee_code_pg[p]) continue;
        uint32_t a = p << 12 > off ? p << 12 : off, b = ((p + 1) << 12) < off + len ? (p + 1) << 12 : off + len;
        for (uint32_t w = a >> 2; w <= (b - 1) >> 2; w++)
            if (g_ee_code_map[w]) { ee_code_hit(off, len); return; }
    }
}

int ee_block_enabled(void) {
    if (g_enabled < 0) {
        const char *s = getenv("PCX_NO_JIT");
        g_enabled = !(s && *s && *s != '0');
        if (g_enabled) {
            g_arena = malloc(sizeof(DOp) * ARENA_OPS);
            g_blocks = malloc(sizeof(Block) * MAX_BLOCKS);
            if (!g_arena || !g_blocks) g_enabled = 0;
        }
    }
    return g_enabled;
}

/* ------------------------------------------------------------ the operations */
#define RR(n) (e->r[n].d[0])
#define SRR(n) (e->r[n].sd[0])
#define SEXT32(x) ((int64_t)(int32_t)(x))
#define IPC (g_ee_ipc)
/* before anything that can look at pc/npc or raise an exception: what the one-at-a-time loop has set at that point */
#define SYNC(d) do { IPC = (d)->pc; if (!e->in_delay) { e->pc = (d)->pc + 4; e->npc = (d)->pc + 8; } } while (0)
#define STOP() (e->halted | e->idle | (g_smc_gen != g_run_gen))
/* a store to main RAM went to marked words: drop what was built from them; the block stops after the store */
static __forceinline int code_hit(uint32_t off, int size) {
    const uint8_t *m = g_ee_code_map + (off >> 2);
    uint32_t v = size <= 4 ? m[0] : size == 8 ? (uint32_t)(m[0] | m[1]) : (uint32_t)(m[0] | m[1] | m[2] | m[3]);
    if (!v) return 0;
    ee_code_hit(off, (uint32_t)size);
    return 1;
}

static int h_nop(EE *e, const DOp *d) { (void)e; (void)d; return 0; }
static int h_generic(EE *e, const DOp *d) {
    SYNC(d);
    ee_exec_op(d->op);
    e->r[0].d[0] = e->r[0].d[1] = 0;
    return STOP();
}
static int h_term(EE *e, const DOp *d) { h_generic(e, d); return 1; }
static int h_mmi(EE *e, const DOp *d) { SYNC(d); ee_mmi(d->op); e->r[0].d[0] = e->r[0].d[1] = 0; return STOP(); }

/* ALU */
#define RRR(name, expr) static int name(EE *e, const DOp *d) { uint64_t s = RR(d->rs), t = RR(d->rt); (void)s; (void)t; RR(d->rd) = (expr); return 0; }
RRR(h_addu, SEXT32((uint32_t)s + (uint32_t)t))
RRR(h_subu, SEXT32((uint32_t)s - (uint32_t)t))
RRR(h_and, s & t)
RRR(h_or, s | t)
RRR(h_xor, s ^ t)
RRR(h_nor, ~(s | t))
RRR(h_slt, (int64_t)s < (int64_t)t)
RRR(h_sltu, s < t)
RRR(h_daddu, s + t)
RRR(h_dsubu, s - t)
RRR(h_sllv, SEXT32((uint32_t)t << (s & 31)))
RRR(h_srlv, SEXT32((uint32_t)t >> (s & 31)))
RRR(h_srav, SEXT32((int32_t)t >> (s & 31)))
RRR(h_dsllv, t << (s & 63))
RRR(h_dsrlv, t >> (s & 63))
RRR(h_dsrav, (uint64_t)((int64_t)t >> (s & 63)))
#define RRS(name, expr) static int name(EE *e, const DOp *d) { uint64_t t = RR(d->rt); int sa = d->sa; RR(d->rd) = (expr); return 0; }
RRS(h_sll, SEXT32((uint32_t)t << sa))
RRS(h_srl, SEXT32((uint32_t)t >> sa))
RRS(h_sra, SEXT32((int32_t)t >> sa))
RRS(h_dsll, t << sa)
RRS(h_dsrl, t >> sa)
RRS(h_dsra, (uint64_t)((int64_t)t >> sa))
RRS(h_dsll32, t << (sa + 32))
RRS(h_dsrl32, t >> (sa + 32))
RRS(h_dsra32, (uint64_t)((int64_t)t >> (sa + 32)))
static int h_movz(EE *e, const DOp *d) { if (!RR(d->rt)) RR(d->rd) = RR(d->rs); return 0; }
static int h_movn(EE *e, const DOp *d) { if (RR(d->rt)) RR(d->rd) = RR(d->rs); return 0; }
static int h_mfhi(EE *e, const DOp *d) { RR(d->rd) = e->hi.d[0]; return 0; }
static int h_mflo(EE *e, const DOp *d) { RR(d->rd) = e->lo.d[0]; return 0; }
static int h_mthi(EE *e, const DOp *d) { e->hi.d[0] = RR(d->rs); return 0; }
static int h_mtlo(EE *e, const DOp *d) { e->lo.d[0] = RR(d->rs); return 0; }
static int h_mfsa(EE *e, const DOp *d) { RR(d->rd) = e->sa; return 0; }
/* MULT/MULTU also write rd (the low word) when rd is not zero; the immediate field holds a flag for that */
static int h_mult(EE *e, const DOp *d) {
    int64_t p = (int64_t)SEXT32(RR(d->rs)) * SEXT32(RR(d->rt));
    e->lo.sd[0] = SEXT32(p); e->hi.sd[0] = SEXT32(p >> 32);
    if (d->rd) RR(d->rd) = e->lo.d[0];
    return 0;
}
static int h_multu(EE *e, const DOp *d) {
    int64_t p = (int64_t)((uint64_t)(uint32_t)RR(d->rs) * (uint32_t)RR(d->rt));
    e->lo.sd[0] = SEXT32(p); e->hi.sd[0] = SEXT32(p >> 32);
    if (d->rd) RR(d->rd) = e->lo.d[0];
    return 0;
}
static int h_div(EE *e, const DOp *d) {
    int32_t a = (int32_t)RR(d->rs), b = (int32_t)RR(d->rt);
    int64_t q, r;
    if (b == 0) { q = a < 0 ? 1 : -1; r = a; }
    else if (a == INT32_MIN && b == -1) { q = INT32_MIN; r = 0; }
    else { q = a / b; r = a % b; }
    e->lo.sd[0] = q; e->hi.sd[0] = r;
    return 0;
}
static int h_divu(EE *e, const DOp *d) {
    uint32_t a = (uint32_t)RR(d->rs), b = (uint32_t)RR(d->rt);
    int64_t q, r;
    if (b == 0) { q = -1; r = SEXT32(a); }
    else { q = SEXT32(a / b); r = SEXT32(a % b); }
    e->lo.sd[0] = q; e->hi.sd[0] = r;
    return 0;
}
#define RRI(name, expr) static int name(EE *e, const DOp *d) { uint64_t s = RR(d->rs); int32_t im = d->imm; (void)im; RR(d->rt) = (expr); return 0; }
RRI(h_addiu, SEXT32((uint32_t)s + (uint32_t)im))
RRI(h_daddiu, s + (uint64_t)(int64_t)im)
RRI(h_slti, (int64_t)s < (int64_t)im)
RRI(h_sltiu, s < (uint64_t)(int64_t)im)
RRI(h_andi, s & (uint32_t)im)
RRI(h_ori, s | (uint32_t)im)
RRI(h_xori, s ^ (uint32_t)im)
static int h_lui(EE *e, const DOp *d) { RR(d->rt) = (uint64_t)(int64_t)d->imm; return 0; }

/* loads and stores: main RAM inline, everything else (I/O, scratchpad, exceptions) through the general path */
#define ADDR() ((uint32_t)(RR(d->rs) + (uint32_t)d->imm))
#define LOADH(name, size, ctype, conv) \
    static int name(EE *e, const DOp *d) { \
        uint32_t a = ADDR(); uint8_t *p; uint64_t v; \
        if (!(a & (size - 1)) && (p = ee_ram_ptr(a, size)) != NULL) { ctype t; memcpy(&t, p, size); RR(d->rt) = (conv); return 0; } \
        SYNC(d); \
        if (!ee_rd_ok(a, size, &v)) return 1; \
        { ctype t = (ctype)v; RR(d->rt) = (conv); } \
        return STOP(); \
    }
LOADH(h_lb, 1, int8_t, (uint64_t)(int64_t)t)
LOADH(h_lbu, 1, uint8_t, (uint64_t)t)
LOADH(h_lh, 2, int16_t, (uint64_t)(int64_t)t)
LOADH(h_lhu, 2, uint16_t, (uint64_t)t)
LOADH(h_lw, 4, int32_t, (uint64_t)(int64_t)t)
LOADH(h_lwu, 4, uint32_t, (uint64_t)t)
LOADH(h_ld, 8, uint64_t, t)
#define STOREH(name, size, ctype, val) \
    static int name(EE *e, const DOp *d) { \
        uint32_t a = ADDR(); uint8_t *p; \
        if (!(a & (size - 1)) && (p = ee_ram_ptr(a, size)) != NULL) { \
            ctype t = (ctype)(val); memcpy(p, &t, size); \
            if (code_hit((uint32_t)(p - g_ee_ram), size)) { SYNC(d); return 1; } \
            return 0; \
        } \
        SYNC(d); \
        ee_wr_ok(a, size, (val)); \
        return STOP(); \
    }
STOREH(h_sb, 1, uint8_t, RR(d->rt))
STOREH(h_sh, 2, uint16_t, RR(d->rt))
STOREH(h_sw, 4, uint32_t, RR(d->rt))
STOREH(h_sd, 8, uint64_t, RR(d->rt))
STOREH(h_swc1, 4, uint32_t, e->fpr[d->rt])
static int h_lwc1(EE *e, const DOp *d) {
    uint32_t a = ADDR(); uint8_t *p; uint64_t v;
    if (!(a & 3) && (p = ee_ram_ptr(a, 4)) != NULL) { uint32_t t; memcpy(&t, p, 4); e->fpr[d->rt] = t; return 0; }
    SYNC(d);
    if (ee_rd_ok(a, 4, &v)) e->fpr[d->rt] = (uint32_t)v;
    return STOP();
}
static int h_lq(EE *e, const DOp *d) {
    uint32_t a = ADDR() & ~15u; uint8_t *p = ee_ram_ptr(a, 16);
    if (p) { memcpy(&e->r[d->rt], p, 16); return 0; }
    SYNC(d);
    ee_rd128(a, &e->r[d->rt]);
    return STOP();
}
static int h_sq(EE *e, const DOp *d) {
    uint32_t a = ADDR() & ~15u; uint8_t *p = ee_ram_ptr(a, 16);
    if (p) {
        uint32_t o = (uint32_t)(p - g_ee_ram);
        memcpy(p, &e->r[d->rt], 16);
        if (code_hit(o, 16)) { SYNC(d); return 1; }
        return 0;
    }
    SYNC(d);
    ee_wr128(a, &e->r[d->rt]);
    return STOP();
}
static int h_lqc2(EE *e, const DOp *d) { SYNC(d); vu0_lqc2(d->op); return STOP(); }
static int h_sqc2(EE *e, const DOp *d) { SYNC(d); vu0_sqc2(d->op); return STOP(); }
static int h_cop2(EE *e, const DOp *d) { SYNC(d); vu0_cop2(d->op); return STOP(); }
static int h_fpu_s(EE *e, const DOp *d) { (void)e; ee_fpu_s(d->op); return 0; }
static int h_fpu_w(EE *e, const DOp *d) { (void)e; ee_fpu_w(d->op); return 0; }
static int h_mfc1(EE *e, const DOp *d) { RR(d->rt) = SEXT32(e->fpr[d->rd]); return 0; }
static int h_mtc1(EE *e, const DOp *d) { e->fpr[d->rd] = (uint32_t)RR(d->rt); return 0; }

/* branches. pc/npc were set (pc = delay slot, npc = the one after it) before the handler runs, as in the loop at
 * ee_cpu.c; the handler leaves npc = the target and branch_next = 1 when taken, exactly as exec() does. */
#define BRA(c) do { if (c) e->npc = (uint32_t)d->imm; e->branch_next = 1; } while (0)
#define BRL(c) do { if (c) { e->npc = (uint32_t)d->imm; e->branch_next = 1; } else { e->pc = e->npc; e->npc += 4; } } while (0)
static int h_beq(EE *e, const DOp *d) { BRA(RR(d->rs) == RR(d->rt)); return 0; }
static int h_bne(EE *e, const DOp *d) { BRA(RR(d->rs) != RR(d->rt)); return 0; }
static int h_blez(EE *e, const DOp *d) { BRA(SRR(d->rs) <= 0); return 0; }
static int h_bgtz(EE *e, const DOp *d) { BRA(SRR(d->rs) > 0); return 0; }
static int h_bltz(EE *e, const DOp *d) { BRA(SRR(d->rs) < 0); return 0; }
static int h_bgez(EE *e, const DOp *d) { BRA(SRR(d->rs) >= 0); return 0; }
static int h_beql(EE *e, const DOp *d) { BRL(RR(d->rs) == RR(d->rt)); return 0; }
static int h_bnel(EE *e, const DOp *d) { BRL(RR(d->rs) != RR(d->rt)); return 0; }
static int h_blezl(EE *e, const DOp *d) { BRL(SRR(d->rs) <= 0); return 0; }
static int h_bgtzl(EE *e, const DOp *d) { BRL(SRR(d->rs) > 0); return 0; }
static int h_bltzl(EE *e, const DOp *d) { BRL(SRR(d->rs) < 0); return 0; }
static int h_bgezl(EE *e, const DOp *d) { BRL(SRR(d->rs) >= 0); return 0; }
static int h_j(EE *e, const DOp *d) { e->npc = (uint32_t)d->imm; e->branch_next = 1; return 0; }
static int h_jal(EE *e, const DOp *d) { RR(31) = (uint64_t)d->pc + 8; e->npc = (uint32_t)d->imm; e->branch_next = 1; return 0; }
static int h_jr(EE *e, const DOp *d) { e->npc = (uint32_t)RR(d->rs); e->branch_next = 1; return 0; }
static int h_jalr(EE *e, const DOp *d) { uint32_t t = (uint32_t)RR(d->rs); if (d->rd) RR(d->rd) = (uint64_t)d->pc + 8; e->npc = t; e->branch_next = 1; return 0; }
static int h_branch_generic(EE *e, const DOp *d) { IPC = d->pc; ee_exec_op(d->op); e->r[0].d[0] = e->r[0].d[1] = 0; return 0; }

/* ------------------------------------------------------------------ decode */
enum { C_PLAIN, C_BRANCH, C_TERM };
#define OPS(f) do { d->fn = (f); return C_PLAIN; } while (0)
#define NOP_IF(c) do { if (c) { d->fn = h_nop; return C_PLAIN; } } while (0)

static int decode(DOp *d, uint32_t pc, uint32_t op) {
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, sa = (op >> 6) & 31;
    int32_t simm = (int16_t)op;
    d->pc = pc; d->op = op; d->rs = (uint8_t)rs; d->rt = (uint8_t)rt; d->rd = (uint8_t)rd; d->sa = (uint8_t)sa; d->imm = simm;
    d->fn = h_generic;
    switch (op >> 26) {
    case 0:
        switch (op & 63) {
        case 0: NOP_IF(!rd); OPS(h_sll);
        case 2: NOP_IF(!rd); OPS(h_srl);
        case 3: NOP_IF(!rd); OPS(h_sra);
        case 4: NOP_IF(!rd); OPS(h_sllv);
        case 6: NOP_IF(!rd); OPS(h_srlv);
        case 7: NOP_IF(!rd); OPS(h_srav);
        case 8: d->fn = h_jr; return C_BRANCH;
        case 9: d->fn = h_jalr; return C_BRANCH;
        case 10: NOP_IF(!rd); OPS(h_movz);
        case 11: NOP_IF(!rd); OPS(h_movn);
        case 12: case 13: d->fn = h_term; return C_TERM;
        case 15: OPS(h_nop);
        case 16: NOP_IF(!rd); OPS(h_mfhi);
        case 17: OPS(h_mthi);
        case 18: NOP_IF(!rd); OPS(h_mflo);
        case 19: OPS(h_mtlo);
        case 20: NOP_IF(!rd); OPS(h_dsllv);
        case 22: NOP_IF(!rd); OPS(h_dsrlv);
        case 23: NOP_IF(!rd); OPS(h_dsrav);
        case 24: OPS(h_mult);
        case 25: OPS(h_multu);
        case 26: OPS(h_div);
        case 27: OPS(h_divu);
        case 33: NOP_IF(!rd); OPS(h_addu);
        case 35: NOP_IF(!rd); OPS(h_subu);
        case 36: NOP_IF(!rd); OPS(h_and);
        case 37: NOP_IF(!rd); OPS(h_or);
        case 38: NOP_IF(!rd); OPS(h_xor);
        case 39: NOP_IF(!rd); OPS(h_nor);
        case 40: NOP_IF(!rd); OPS(h_mfsa);
        case 42: NOP_IF(!rd); OPS(h_slt);
        case 43: NOP_IF(!rd); OPS(h_sltu);
        case 45: NOP_IF(!rd); OPS(h_daddu);
        case 47: NOP_IF(!rd); OPS(h_dsubu);
        case 56: NOP_IF(!rd); OPS(h_dsll);
        case 58: NOP_IF(!rd); OPS(h_dsrl);
        case 59: NOP_IF(!rd); OPS(h_dsra);
        case 60: NOP_IF(!rd); OPS(h_dsll32);
        case 62: NOP_IF(!rd); OPS(h_dsrl32);
        case 63: NOP_IF(!rd); OPS(h_dsra32);
        default: return C_PLAIN;   /* h_generic */
        }
    case 1:
        d->imm = (int32_t)(pc + 4 + ((uint32_t)simm << 2));
        switch (rt) {
        case 0: d->fn = h_bltz; return C_BRANCH;
        case 1: d->fn = h_bgez; return C_BRANCH;
        case 2: d->fn = h_bltzl; return C_BRANCH;
        case 3: d->fn = h_bgezl; return C_BRANCH;
        case 16: case 17: case 18: case 19: d->fn = h_branch_generic; return C_BRANCH;
        default: d->imm = simm; return C_PLAIN;
        }
    case 2: d->imm = (int32_t)(((pc + 4) & 0xF0000000u) | ((op & 0x3FFFFFF) << 2)); d->fn = h_j; return C_BRANCH;
    case 3: d->imm = (int32_t)(((pc + 4) & 0xF0000000u) | ((op & 0x3FFFFFF) << 2)); d->fn = h_jal; return C_BRANCH;
    case 4: d->imm = (int32_t)(pc + 4 + ((uint32_t)simm << 2)); d->fn = h_beq; return C_BRANCH;
    case 5: d->imm = (int32_t)(pc + 4 + ((uint32_t)simm << 2)); d->fn = h_bne; return C_BRANCH;
    case 6: d->imm = (int32_t)(pc + 4 + ((uint32_t)simm << 2)); d->fn = h_blez; return C_BRANCH;
    case 7: d->imm = (int32_t)(pc + 4 + ((uint32_t)simm << 2)); d->fn = h_bgtz; return C_BRANCH;
    case 20: d->imm = (int32_t)(pc + 4 + ((uint32_t)simm << 2)); d->fn = h_beql; return C_BRANCH;
    case 21: d->imm = (int32_t)(pc + 4 + ((uint32_t)simm << 2)); d->fn = h_bnel; return C_BRANCH;
    case 22: d->imm = (int32_t)(pc + 4 + ((uint32_t)simm << 2)); d->fn = h_blezl; return C_BRANCH;
    case 23: d->imm = (int32_t)(pc + 4 + ((uint32_t)simm << 2)); d->fn = h_bgtzl; return C_BRANCH;
    case 9: NOP_IF(!rt); OPS(h_addiu);
    case 10: NOP_IF(!rt); OPS(h_slti);
    case 11: NOP_IF(!rt); OPS(h_sltiu);
    case 12: NOP_IF(!rt); d->imm = (int32_t)(op & 0xFFFF); OPS(h_andi);
    case 13: NOP_IF(!rt); d->imm = (int32_t)(op & 0xFFFF); OPS(h_ori);
    case 14: NOP_IF(!rt); d->imm = (int32_t)(op & 0xFFFF); OPS(h_xori);
    case 15: NOP_IF(!rt); d->imm = (int32_t)((uint32_t)(op & 0xFFFF) << 16); OPS(h_lui);
    case 25: NOP_IF(!rt); OPS(h_daddiu);
    case 16: d->fn = h_term; return C_TERM;   /* COP0: counters, status, ERET */
    case 17:
        if (rs == 8) { d->fn = h_branch_generic; return C_BRANCH; }
        if (rs == 16) {
            if ((op & 63) >= 48) { d->fn = h_term; return C_TERM; }   /* a compare: FCR31 changes three instructions later */
            OPS(h_fpu_s);
        }
        if (rs == 20) OPS(h_fpu_w);
        if (rs == 0) { NOP_IF(!rt); OPS(h_mfc1); }
        if (rs == 4) OPS(h_mtc1);
        return C_PLAIN;
    case 18:
        if (rs == 8) { d->fn = h_branch_generic; return C_BRANCH; }
        OPS(h_cop2);
    case 28: OPS(h_mmi);
    case 30: NOP_IF(!rt); OPS(h_lq);
    case 31: OPS(h_sq);
    case 32: NOP_IF(!rt); OPS(h_lb);
    case 33: NOP_IF(!rt); OPS(h_lh);
    case 35: NOP_IF(!rt); OPS(h_lw);
    case 36: NOP_IF(!rt); OPS(h_lbu);
    case 37: NOP_IF(!rt); OPS(h_lhu);
    case 39: NOP_IF(!rt); OPS(h_lwu);
    case 55: NOP_IF(!rt); OPS(h_ld);
    case 40: OPS(h_sb);
    case 41: OPS(h_sh);
    case 43: OPS(h_sw);
    case 63: OPS(h_sd);
    case 47: case 51: OPS(h_nop);
    case 49: OPS(h_lwc1);
    case 57: OPS(h_swc1);
    case 54: OPS(h_lqc2);
    case 62: OPS(h_sqc2);
    default: return C_PLAIN;
    }
}

/* the case NOP_IF/OPS above for loads with rt = 0 is wrong for the load itself: an access to I/O has side effects
 * and an unaligned or unmapped one raises an exception; those go to the general interpreter instead */
static int fix_zero_dest_loads(DOp *d) {
    uint32_t o = d->op >> 26;
    if (!d->rt && (o == 32 || o == 33 || o == 35 || o == 36 || o == 37 || o == 39 || o == 55)) { d->fn = h_generic; return 1; }
    return 0;
}

static const Block *compile(uint32_t pc) {
    uint8_t *p = ee_ram_ptr(pc, 4);
    if (!p || (pc & 3)) return NULL;
    if (g_n_blocks >= MAX_BLOCKS || g_n_ops + MAXBODY + 2 > ARENA_OPS) {   /* arena full: start over */
        if (g_depth) return NULL;
        flush_all();
    }
    Block *b = &g_blocks[g_n_blocks++];
    DOp *ops = &g_arena[g_n_ops];
    int nb = 0, kind = BK_FALL;
    uint32_t a = pc;
    b->pc = pc; b->ops = ops;
    for (;;) {
        uint8_t *q = ee_ram_ptr(a, 4);
        uint32_t op;
        int c;
        if (!q || nb >= MAXBODY) break;
        memcpy(&op, q, 4);
        c = decode(&ops[nb], a, op);
        if (c == C_PLAIN) fix_zero_dest_loads(&ops[nb]);
        if (c == C_BRANCH) {
            uint8_t *sq = ee_ram_ptr(a + 4, 4);
            uint32_t sop;
            if (sq) {
                memcpy(&sop, sq, 4);
                if (decode(&ops[nb + 1], a + 4, sop) == C_PLAIN) { fix_zero_dest_loads(&ops[nb + 1]); kind = BK_BR; break; }
            }
            break;   /* the slot is not plain: leave the branch to the one-at-a-time loop */
        }
        nb++; a += 4;
        if (c == C_TERM) break;
    }
    b->nbody = nb;
    b->end = pc + 4u * (uint32_t)nb;
    b->kind = kind;
    if (kind == BK_BR) b->n = nb + 2;
    else b->n = nb;
    if (b->n == 0) { b->kind = BK_STEP; b->n = 1; }
    mark(pc, block_words(b), EE_CODE_BLOCK, 0);
    g_n_ops += (uint32_t)nb + (kind == BK_BR ? 2u : 0u);
    return b;
}

const Block *ee_block_find(uint32_t pc) {
    if (g_reset_pending && !g_depth) { g_reset_pending = 0; flush_all(); }   /* blocks made since the flush go too */
    uint32_t h = ((pc >> 2) ^ (pc >> 16)) & (HASH_N - 1);
    Block *b = g_hash[h];
    if (b && b->pc == pc) return b;
    b = (Block *)compile(pc);
    if (b) g_hash[((pc >> 2) ^ (pc >> 16)) & (HASH_N - 1)] = b;   /* compile may have flushed the table */
    return b;
}
static uint32_t block_words(const Block *b) { return (uint32_t)b->nbody + (b->kind == BK_BR ? 2u : 0u); }
int ee_block_size(const Block *b) { return b->n; }
int ee_block_steps(const Block *b) { return b->kind == BK_STEP; }

static int run_inner(const Block *b, int n, int spin);
int ee_block_run(const Block *b, int n, int spin) {
    uint32_t saved = g_run_gen;
    g_run_gen = g_smc_gen;
    g_depth++;
    n = run_inner(b, n, spin);
    g_depth--;
    g_run_gen = saved;
    return n;
}
static int run_inner(const Block *b, int n, int spin) {
    EE *e = &g_ee;
    const DOp *d = b->ops, *end = d + b->nbody;
    e->in_delay = 0;
    for (; d != end; d++) {
        e->cycles++;
        e->cop0[C0_COUNT]++;
        if (d->fn(e, d)) return n - (int)(d - b->ops + 1);   /* stopped: the instruction set pc/npc itself */
    }
    n -= b->nbody;
    if (b->kind != BK_BR) { e->pc = b->end; e->npc = b->end + 4; return n; }
    /* the branch */
    e->cycles++;
    e->cop0[C0_COUNT]++;
    e->pc = d->pc + 4; e->npc = d->pc + 8; IPC = d->pc;
    d->fn(e, d);
    n--;
    if (e->branch_next) {
        if (e->npc < d->pc && spin) {   /* the one-at-a-time loop does this after every backward branch */
            int n2 = ee_loop_hit(e, d->pc, e->npc, n);
            if (n2 != n) return n2;     /* it ran instructions: pc is the delay slot, branch_next is set again */
        }
        if (e->npc == d->pc) { LOG("ee: infinite loop at %08X: stopping", d->pc); e->halted = 1; return n; }
        /* the delay slot */
        e->pc = e->npc; e->npc += 4;
        e->branch_next = 0;
        e->in_delay = 1;
        e->cycles++;
        e->cop0[C0_COUNT]++;
        d++;
        d->fn(e, d);
        e->in_delay = 0;
        n--;
    }
    return n;
}
