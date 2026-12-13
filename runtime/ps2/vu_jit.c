/* VU0 and VU1 micro mode: the recompiler. A block is the run of instruction
 * pairs from a start address up to the delay slot of the first branch, the
 * pair after an E bit, or VU_JIT_MAXLEN pairs. It becomes x64 code (Windows
 * x64 calling convention) that does for each pair what vu.c's step() does, in
 * the same order and with the same cycle count; what step() works out at run
 * time is worked out once per block where it can be proven to give the same
 * answer (analyse()). Blocks are cached by start address and checked against
 * the micro memory words they were made from after anything wrote there.
 * PCX_VU_INTERP=1 runs the interpreter only; PCX_VU_CHECK=1 runs every block
 * in both and logs the first difference (registers, flags, pipeline, data
 * memory, XGKICKs, cycles). */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "ee.h"
#include "ps2_hw.h"
#include "vu.h"

int g_vu_jit;
static int g_check;

/* ------------------------------------------------------------ the code buffer and the block cache */
#define CODE_SIZE (64u << 20)
#define BLOCK_ROOM (64u << 10)   /* the most code one block can need */
#define MAX_VERSIONS 8           /* blocks kept per start address (programs uploaded in turn to the same place) */

typedef struct JBlock {
    struct JBlock *next;         /* other code that was at this address */
    uint32_t epoch, len;
    int (*fn)(Vu *u, uint64_t limit);
    uint32_t words[2 * VU_JIT_MAXLEN];   /* lo, hi of each pair as compiled */
} JBlock;

static uint8_t *g_code;
static size_t g_code_used;
static JBlock *g_tab[2][2048];
static uint32_t g_epoch[2] = { 1, 1 };
static uint64_t g_compiled;

static void flush_all(void) {
    for (int u = 0; u < 2; u++)
        for (int i = 0; i < 2048; i++) {
            JBlock *b = g_tab[u][i];
            while (b) { JBlock *n = b->next; free(b); b = n; }
            g_tab[u][i] = NULL;
        }
    g_code_used = 0;
}

void vu_jit_dirty(int unit) { g_epoch[unit & 1]++; }

void vu_jit_reset(void) {
    static int inited;
    if (!inited) {
        inited = 1;
        const char *e = getenv("PCX_VU_INTERP");
        g_vu_jit = !(e && atoi(e));
        e = getenv("PCX_VU_CHECK");
        g_check = e && atoi(e);
        if (g_vu_jit) {
            g_code = VirtualAlloc(NULL, CODE_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (!g_code) { g_vu_jit = 0; LOG("vu: no memory for the recompiler, interpreting"); }
        }
        if (g_vu_jit && g_check) LOG("vu: PCX_VU_CHECK=1, every recompiled block is compared with the interpreter");
    }
    if (g_code) flush_all();
    g_epoch[0]++; g_epoch[1]++;
}

/* ------------------------------------------------------------ x64 emitter */
enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum { CC_B = 2, CC_AE = 3, CC_E = 4, CC_NE = 5, CC_BE = 6, CC_A = 7 };
typedef struct { uint8_t *p; } Em;

static void e1(Em *e, unsigned b) { *e->p++ = (uint8_t)b; }
static void e4(Em *e, uint32_t v) { memcpy(e->p, &v, 4); e->p += 4; }
static void e8(Em *e, uint64_t v) { memcpy(e->p, &v, 8); e->p += 8; }
static void rex(Em *e, int w, int r, int b) {
    int x = (w ? 8 : 0) | ((r & 8) ? 4 : 0) | ((b & 8) ? 1 : 0);
    if (x) e1(e, 0x40 | x);
}
static void opc(Em *e, unsigned op) { if (op > 0xFF) e1(e, op >> 8); e1(e, op & 0xFF); }
static void mem_op(Em *e, int w, unsigned op, int reg, int32_t d) {   /* op reg, [rbx + d] */
    rex(e, w, reg, 0); opc(e, op);
    e1(e, 0x80 | ((reg & 7) << 3) | RBX); e4(e, (uint32_t)d);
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

#define OFF(f) ((int32_t)offsetof(Vu, f))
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
/* does the lower instruction read or write MAC, status, clip, Q or P (step() lands due results before every pair;
 * the block lands them only before such a pair and when it exits) */
static int lo_obs(uint32_t lo) {
    if (!(lo & 0x80000000u)) { uint32_t op = lo >> 25; return op >= 0x10 && op <= 0x1C; }   /* FC*, FS*, FM*, FCGET */
    if ((lo & 0x3C) != 0x3C) return 0;
    switch (lkey(lo)) {
    case 48: case 49: case 52: case 53: case 54: case 55: case 59: case 60: case 61: case 62: case 63:
    case 64: case 65: case 66: case 67: case 104: case 105: case 108: case 123: return 0;
    default: return 1;   /* DIV SQRT RSQRT MFP, the EFU, anything unknown */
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
        in->obs = up_reads_q(in->hi) || (!in->lo_nop && lo_obs(in->lo));
        for (int l = 0; l < 4; l++) {
            if (ur && (ul >> l & 1)) lastw[ur][l] = (int8_t)j;
            if (lr && (ll >> l & 1)) lastw[lr][l] = (int8_t)j;
        }
    }
    return len;
}

/* ------------------------------------------------------------ code generation */
/* rbx = the Vu, r12 = the cycle limit, r13 = u->cyc (written back before every call), r14d = pairs run at exit */
typedef struct {
    Em e;
    JIns *ins;
    int len, synced;
    uint32_t mask;
    uint8_t *exit_at[VU_JIT_MAXLEN];      /* jump to the exit stub after pair j */
    uint8_t *epi_at[2 * VU_JIT_MAXLEN];   /* jumps to the epilogue (the unit stopped) */
    int nepi;
} Gen;

static void sync_cyc(Gen *g) { if (!g->synced) { st64(&g->e, R13, OFF(cyc)); g->synced = 1; } }
static void call_u(Gen *g, const void *fn) { sync_cyc(g); mov64(&g->e, RCX, RBX); call(&g->e, fn); }
static void call_u_imm(Gen *g, const void *fn, uint32_t a) { sync_cyc(g); mov64(&g->e, RCX, RBX); movi32(&g->e, RDX, a); call(&g->e, fn); }

static void emit_pair(Gen *g, int j) {
    JIns *in = &g->ins[j];
    Em *e = &g->e;
    uint32_t next = (in->pc + 1) & g->mask;
    g->synced = 0;
    /* stalls */
    for (int k = 0; k < in->nchk; k++) { ld64(e, RAX, OFF_RDY(in->chk_reg[k], in->chk_lane[k])); cmp64(e, RAX, R13); cmova64(e, R13, RAX); }
    if (in->nd.qw) { cmp32i8(e, OFF(q_busy), 0); uint8_t *p = jcc(e, CC_E); ld64(e, RAX, OFF(q_rdy)); cmp64(e, RAX, R13); cmova64(e, R13, RAX); patch(p, e->p); }
    if (in->nd.pw) { cmp32i8(e, OFF(p_busy), 0); uint8_t *p = jcc(e, CC_E); ld64(e, RAX, OFF(p_rdy)); cmp64(e, RAX, R13); cmova64(e, R13, RAX); patch(p, e->p); }
    if (in->obs) { sync_cyc(g); mov64(e, RCX, RBX); mov64(e, RDX, R13); call(e, (const void *)vu_jx_pump); }
    /* the pair */
    if (!in->up_nop) call_u_imm(g, in->tmp ? (const void *)vu_jx_up_tmp : (const void *)vu_jx_up, in->hi);
    if (!in->lo_nop) {
        if (in->br) { sync_cyc(g); mov64(e, RCX, RBX); movi32(e, RDX, in->lo); movi32(e, R8, in->pc); call(e, (const void *)vu_jx_br); }
        else call_u_imm(g, (const void *)vu_jx_lo, in->lo);
    }
    if (in->tmp) call_u(g, (const void *)vu_jx_up_commit);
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
        movi32(e, R14, (uint32_t)j + 1);
        g->epi_at[g->nepi++] = jmp(e);
        return;
    }
    if (in->dt) {
        if (!in->dslot) st32i(e, OFF(pc), next);
        if (in->ebit) st32i(e, OFF(e_slots), 1);
        call_u_imm(g, (const void *)vu_jx_dt, in->hi);
        test32(e, RAX, RAX);
        uint8_t *p = jcc(e, CC_E);
        movi32(e, R14, (uint32_t)j + 1);
        g->epi_at[g->nepi++] = jmp(e);
        patch(p, e->p);
    }
    if (j == g->len - 1) g->exit_at[j] = jmp(e);
    else { cmp64(e, R13, R12); g->exit_at[j] = jcc(e, CC_AE); }
}

static int (*generate(int unit, uint32_t start, JIns *ins, int len, uint8_t *buf))(Vu *, uint64_t) {
    Gen g;
    memset(&g, 0, sizeof g);
    g.e.p = buf; g.ins = ins; g.len = len; g.mask = unit ? 0x7FF : 0x1FF;
    Em *e = &g.e;
    (void)start;
    /* prologue: seven pushes and 32 bytes of shadow space keep rsp 16-byte aligned at the calls */
    e1(e, 0x53); e1(e, 0x56); e1(e, 0x57); e1(e, 0x41); e1(e, 0x54); e1(e, 0x41); e1(e, 0x55); e1(e, 0x41); e1(e, 0x56); e1(e, 0x41); e1(e, 0x57);
    e1(e, 0x48); e1(e, 0x83); e1(e, 0xEC); e1(e, 0x20);
    mov64(e, RBX, RCX); mov64(e, R12, RDX); ld64(e, R13, OFF(cyc));
    for (int j = 0; j < len; j++) emit_pair(&g, j);
    /* exit stubs: the state step() would leave after pair j */
    uint8_t *common[VU_JIT_MAXLEN];
    int nc = 0;
    for (int j = 0; j < len; j++) {
        if (!g.exit_at[j]) continue;
        patch(g.exit_at[j], e->p);
        if (!ins[j].dslot) st32i(e, OFF(pc), (ins[j].pc + 1) & g.mask);
        if (ins[j].ebit) st32i(e, OFF(e_slots), 1);
        movi32(e, R14, (uint32_t)j + 1);
        common[nc++] = jmp(e);
    }
    for (int i = 0; i < nc; i++) patch(common[i], e->p);
    /* land the results step() would have landed by the last pair's cycle */
    st64(e, R13, OFF(cyc));
    mov64(e, RCX, RBX);
    e1(e, 0x49); e1(e, 0x8D); e1(e, 0x55); e1(e, 0xFF);   /* lea rdx, [r13 - 1] */
    call(e, (const void *)vu_jx_pump);
    for (int i = 0; i < g.nepi; i++) patch(g.epi_at[i], e->p);
    mov32(e, RAX, R14);
    e1(e, 0x48); e1(e, 0x83); e1(e, 0xC4); e1(e, 0x20);
    e1(e, 0x41); e1(e, 0x5F); e1(e, 0x41); e1(e, 0x5E); e1(e, 0x41); e1(e, 0x5D); e1(e, 0x41); e1(e, 0x5C); e1(e, 0x5F); e1(e, 0x5E); e1(e, 0x5B);
    e1(e, 0xC3);
    g_code_used += (size_t)(e->p - buf);
    g_code_used = (g_code_used + 15) & ~(size_t)15;
    return (int (*)(Vu *, uint64_t))(void *)buf;
}

static JBlock *compile(int unit, uint32_t pc) {
    static JIns ins[VU_JIT_MAXLEN];
    int len = analyse(unit, pc, ins);
    JBlock *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->len = (uint32_t)len;
    for (int j = 0; j < len; j++) { b->words[2 * j] = ins[j].lo; b->words[2 * j + 1] = ins[j].hi; }
    uint8_t *buf = g_code + g_code_used;
    b->fn = generate(unit, pc, ins, len, buf);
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

static int check_block(Vu *u, JBlock *b, uint64_t limit) {
    static Vu s_vu[2], r_vu[2];
    static uint8_t s_mem[VU1_MEM_SIZE], r_mem[VU1_MEM_SIZE];
    static uint32_t r_kicks[VU_KICK_LOG];
    int unit = u->unit;
    uint8_t *dm = vu_data_mem(unit);
    size_t dsz = unit ? VU1_MEM_SIZE : VU0_MEM_SIZE;
    uint32_t pc0 = u->pc;
    memcpy(s_vu, g_vu, sizeof g_vu); memcpy(s_mem, dm, dsz);
    /* the reference: the interpreter, stopping where the block stops */
    g_vu_ref = 2; g_vu_nkicks = 0;
    int n = 0;
    do { vu_step(u); n++; } while (u->running && n < (int)b->len && u->cyc < limit);
    int rk = g_vu_nkicks;
    memcpy(r_kicks, g_vu_kicks, sizeof r_kicks);
    memcpy(r_vu, g_vu, sizeof g_vu); memcpy(r_mem, dm, dsz);
    memcpy(g_vu, s_vu, sizeof g_vu); memcpy(dm, s_mem, dsz);
    /* the block, for real */
    g_vu_ref = 1; g_vu_nkicks = 0;
    int k = b->fn(u, limit);
    g_vu_ref = 0;
    char msg[160];
    msg[0] = 0;
    if (k != n) snprintf(msg, sizeof msg, "pairs run jit %d ref %d", k, n);
    else if (diff_vu(&g_vu[unit], &r_vu[unit], msg, sizeof msg)) {}
    else if (!unit && diff_vu(&g_vu[1], &r_vu[1], msg + 4, sizeof msg - 4)) memcpy(msg, "VU1 ", 4);
    else if (memcmp(dm, r_mem, dsz)) {
        size_t o = 0;
        while (o < dsz && dm[o] == r_mem[o]) o++;
        snprintf(msg, sizeof msg, "data memory at %zX", o);
    } else if (g_vu_nkicks != rk || memcmp(g_vu_kicks, r_kicks, sizeof(uint32_t) * (size_t)(rk < VU_KICK_LOG ? rk : VU_KICK_LOG)))
        snprintf(msg, sizeof msg, "XGKICKs jit %d ref %d", g_vu_nkicks, rk);
    g_checked++;
    if (msg[0]) {
        g_differ++;
        if (g_differ <= 100) LOG("vu check: VU%d block at %03X (%u pairs, start cycle %llu, limit %llu): %s",
                                 unit, pc0, b->len, (unsigned long long)s_vu[unit].cyc, (unsigned long long)limit, msg);
    }
    if (!(g_checked & (g_checked - 1)) || !(g_checked & ((1u << 20) - 1))) LOG("vu check: %llu blocks compared, %llu differed, %llu compiled",
                                             (unsigned long long)g_checked, (unsigned long long)g_differ, (unsigned long long)g_compiled);
    return k;
}

/* ------------------------------------------------------------ running */
int vu_jit_run(Vu *u, uint64_t limit) {
    int unit = u->unit;
    uint32_t pc = u->pc & (unit ? 0x7FF : 0x1FF);
    JBlock *b = g_tab[unit][pc];
    if (!b || b->epoch != g_epoch[unit]) {
        b = find(unit, pc);
        if (!b) return 0;
    }
    if (g_check) return check_block(u, b, limit);
    return b->fn(u, limit);
}
