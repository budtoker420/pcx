/* IOP CPU: the MIPS R3000A interpreter (the PS2's I/O processor). A copy of
 * the PS1 core's idea (cpu.c) adapted for this machine and kept separate from
 * it: no GTE, PRId 0x1F, the IOP's memory map and interrupt line, and the
 * hooks the HLE kernel needs. Written from public documentation (ps2tek, the
 * MIPS I instruction set); no emulator source was used.
 *
 * Exceptions other than interrupts go to the HLE kernel (a program fault
 * ends the faulting thread: there is no ROM exception code). Interrupts are
 * taken between instructions when SR.IEc and SR.IM2 are set and the INTC
 * line is up. There is no instruction cache or write buffer; every
 * instruction takes one cycle. */
#include "iop.h"
#include "ps2_state.h"

IopCpu g_iop;
static uint8_t g_ram[IOP_RAM_SIZE];
static uint8_t g_spr[1024];
static int g_nested, g_ctx_changed;
void iop_ctx_changed(void) { g_ctx_changed = 1; }
static uint32_t g_ret_stub;                     /* where a guest call returns to */
#define RET_BREAK (IOP_BREAK_HLE + 0xFFFF)

uint8_t *iop_ram(void) { return g_ram; }
int iop_in_nested(void) { return g_nested; }

void iop_cpu_reset(void) {
    memset(&g_iop, 0, sizeof g_iop);
    g_iop.prid = 0x1F;
    g_iop.r[29] = 0x001FFF00u;
    g_iop.sr = 0x00000401;                       /* IEc and IM2 on: the state after the ROM boot */
    memset(g_ram, 0, sizeof g_ram);
    memset(g_spr, 0, sizeof g_spr);
    g_nested = 0;
    g_ret_stub = 0x00000FF0u;
    memcpy(g_ram + g_ret_stub, (uint32_t[]){ (RET_BREAK << 6) | 0x0D, 0 }, 8);
}

/* ---- memory */
static inline uint32_t phys(uint32_t va) { return va & 0x1FFFFFFFu; }
uint8_t *iop_ptr(uint32_t va, uint32_t len) {
    uint32_t pa = phys(va);
    if (pa < 0x800000u) { uint32_t o = pa & (IOP_RAM_SIZE - 1); return o + len <= IOP_RAM_SIZE ? g_ram + o : NULL; }
    if (pa >= 0x1F800000u && pa < 0x1F800400u) return pa - 0x1F800000u + len <= 1024 ? g_spr + (pa - 0x1F800000u) : NULL;
    return NULL;
}
uint32_t iop_fetch(uint32_t va) {
    uint32_t pa = phys(va), v = 0;
    if (pa < 0x800000u) { memcpy(&v, g_ram + (pa & (IOP_RAM_SIZE - 1)), 4); return v; }
    if (pa >= 0x1F800000u && pa < 0x1F800400u) { memcpy(&v, g_spr + (pa - 0x1F800000u), 4); return v; }
    return 0;
}
uint32_t iop_rd(uint32_t va, int size) {
    uint32_t pa = phys(va), v = 0;
    if (pa < 0x800000u) { memcpy(&v, g_ram + (pa & (IOP_RAM_SIZE - 1)), size); return v; }
    if (pa >= 0x1F800000u && pa < 0x1F800400u) { memcpy(&v, g_spr + (pa - 0x1F800000u), size); return v; }
    if (va == 0xFFFE0130u) return 0;             /* cache control */
    return iop_io_rd(pa, size);
}
void iop_wr(uint32_t va, int size, uint32_t v) {
    uint32_t pa = phys(va);
    if (g_iop.sr & 0x10000u) return;             /* isolated cache: stores go to the cache only */
    if (pa < 0x800000u) { memcpy(g_ram + (pa & (IOP_RAM_SIZE - 1)), &v, size); return; }
    if (pa >= 0x1F800000u && pa < 0x1F800400u) { memcpy(g_spr + (pa - 0x1F800000u), &v, size); return; }
    if (va == 0xFFFE0130u) return;
    iop_io_wr(pa, size, v);
}
int iop_cstr(uint32_t va, char *out, int max) {
    int i = 0;
    for (; i < max - 1; i++) { char c = (char)iop_rd(va + (uint32_t)i, 1); out[i] = c; if (!c) return i; }
    out[i] = 0;
    return i;
}

/* ---- exceptions */
static void take_exception(int code, uint32_t badva) {
    /* the HLE kernel owns exceptions: nothing in IOP RAM handles them */
    hle_exception(code, badva);
}

/* ---- instruction execution */
#define R g_iop.r
#define SIGN16(x) ((int32_t)(int16_t)(x))

static void do_cop0(uint32_t w) {
    uint32_t rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31;
    if (rs == 0) {         /* MFC0 */
        uint32_t v;
        switch (rd) {
        case 12: v = g_iop.sr; break; case 13: v = g_iop.cause; break; case 14: v = g_iop.epc; break;
        case 8: v = g_iop.badv; break; case 15: v = g_iop.prid; break;
        default: v = g_iop.cop0[rd]; break;
        }
        g_iop.ld_reg = rt; g_iop.ld_val = v;
    } else if (rs == 4) {  /* MTC0 */
        uint32_t v = R[rt];
        switch (rd) {
        case 12: g_iop.sr = v & 0xF247FF3Fu; break;
        case 13: g_iop.cause = (g_iop.cause & ~0x300u) | (v & 0x300u); break;
        case 14: g_iop.epc = v; break;
        default: g_iop.cop0[rd] = v; break;
        }
    } else if ((w & 0x3F) == 0x10) {   /* RFE */
        g_iop.sr = (g_iop.sr & ~0xFu) | ((g_iop.sr >> 2) & 0xFu);
    } else take_exception(10, 0);
}

static __forceinline void step(void) {
    uint32_t cur = g_iop.pc, w = iop_fetch(cur);
    uint32_t lr = g_iop.ld_reg, lv = g_iop.ld_val;
    g_iop.ld_reg = 0;
    g_iop.pc = g_iop.npc; g_iop.npc += 4;
    g_iop.cycles++;
    if (cur & 3) { g_iop.epc = cur; take_exception(4, cur); return; }
    uint32_t op = w >> 26, rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31, sa = (w >> 6) & 31;
    uint32_t imm = w & 0xFFFF, a;
    int32_t simm = SIGN16(imm);
#define SET(i, v) do { uint32_t _i = (i); R[_i] = (v); if (_i == lr) lr = 0; } while (0)
#define BRANCH(c) do { if (c) g_iop.npc = cur + 4 + ((uint32_t)simm << 2); } while (0)
#define LOAD(i, v) do { g_iop.ld_reg = (i); g_iop.ld_val = (v); } while (0)
    switch (op) {
    case 0:
        switch (w & 0x3F) {
        case 0x00: SET(rd, R[rt] << sa); break;
        case 0x02: SET(rd, R[rt] >> sa); break;
        case 0x03: SET(rd, (uint32_t)((int32_t)R[rt] >> sa)); break;
        case 0x04: SET(rd, R[rt] << (R[rs] & 31)); break;
        case 0x06: SET(rd, R[rt] >> (R[rs] & 31)); break;
        case 0x07: SET(rd, (uint32_t)((int32_t)R[rt] >> (R[rs] & 31))); break;
        case 0x08: g_iop.npc = R[rs]; break;
        case 0x09: { uint32_t t = R[rs]; SET(rd, cur + 8); g_iop.npc = t; break; }
        case 0x0C: g_iop.epc = cur; take_exception(8, 0); break;
        case 0x0D: {
            uint32_t code = (w >> 6) & 0xFFFFF;
            if (code >= IOP_BREAK_HLE) {
                if (code == RET_BREAK) { g_iop.stop = 1; g_iop.pc = cur; g_iop.npc = cur + 4; break; }
                g_iop.pc = cur; g_iop.npc = cur + 4;       /* the trap sees pc at its own BREAK */
                if (lr) { R[lr] = lv; lr = 0; }
                hle_trap(code);
                break;
            }
            g_iop.epc = cur; take_exception(9, 0);
            break;
        }
        case 0x10: SET(rd, g_iop.hi); break;
        case 0x11: g_iop.hi = R[rs]; break;
        case 0x12: SET(rd, g_iop.lo); break;
        case 0x13: g_iop.lo = R[rs]; break;
        case 0x18: { int64_t p = (int64_t)(int32_t)R[rs] * (int32_t)R[rt]; g_iop.lo = (uint32_t)p; g_iop.hi = (uint32_t)(p >> 32); break; }
        case 0x19: { uint64_t p = (uint64_t)R[rs] * R[rt]; g_iop.lo = (uint32_t)p; g_iop.hi = (uint32_t)(p >> 32); break; }
        case 0x1A: {
            int32_t n = (int32_t)R[rs], d = (int32_t)R[rt];
            if (d == 0) { g_iop.lo = n < 0 ? 1 : 0xFFFFFFFFu; g_iop.hi = (uint32_t)n; }
            else if (n == (int32_t)0x80000000 && d == -1) { g_iop.lo = 0x80000000u; g_iop.hi = 0; }
            else { g_iop.lo = (uint32_t)(n / d); g_iop.hi = (uint32_t)(n % d); }
            break;
        }
        case 0x1B: {
            uint32_t n = R[rs], d = R[rt];
            if (d == 0) { g_iop.lo = 0xFFFFFFFFu; g_iop.hi = n; } else { g_iop.lo = n / d; g_iop.hi = n % d; }
            break;
        }
        case 0x20: { int32_t s = (int32_t)(R[rs] + R[rt]); if (((R[rs] ^ s) & (R[rt] ^ s)) >> 31) { g_iop.epc = cur; take_exception(12, 0); break; } SET(rd, (uint32_t)s); break; }
        case 0x21: SET(rd, R[rs] + R[rt]); break;
        case 0x22: { uint32_t s = R[rs] - R[rt]; if (((R[rs] ^ R[rt]) & (R[rs] ^ s)) >> 31) { g_iop.epc = cur; take_exception(12, 0); break; } SET(rd, s); break; }
        case 0x23: SET(rd, R[rs] - R[rt]); break;
        case 0x24: SET(rd, R[rs] & R[rt]); break;
        case 0x25: SET(rd, R[rs] | R[rt]); break;
        case 0x26: SET(rd, R[rs] ^ R[rt]); break;
        case 0x27: SET(rd, ~(R[rs] | R[rt])); break;
        case 0x2A: SET(rd, (int32_t)R[rs] < (int32_t)R[rt]); break;
        case 0x2B: SET(rd, R[rs] < R[rt]); break;
        default: g_iop.epc = cur; take_exception(10, 0); break;
        }
        break;
    case 1: {
        int32_t v = (int32_t)R[rs];
        int link = (rt & 0x1E) == 0x10, ge = rt & 1;
        if (link) R[31] = cur + 8;
        if (ge ? v >= 0 : v < 0) g_iop.npc = cur + 4 + ((uint32_t)simm << 2);
        break;
    }
    case 2: g_iop.npc = (cur & 0xF0000000u) | ((w & 0x3FFFFFF) << 2); break;
    case 3: R[31] = cur + 8; if (lr == 31) lr = 0; g_iop.npc = (cur & 0xF0000000u) | ((w & 0x3FFFFFF) << 2); break;
    case 4: BRANCH(R[rs] == R[rt]); break;
    case 5: BRANCH(R[rs] != R[rt]); break;
    case 6: BRANCH((int32_t)R[rs] <= 0); break;
    case 7: BRANCH((int32_t)R[rs] > 0); break;
    case 8: { int32_t s = (int32_t)(R[rs] + (uint32_t)simm); if (((R[rs] ^ s) & ((uint32_t)simm ^ s)) >> 31) { g_iop.epc = cur; take_exception(12, 0); break; } SET(rt, (uint32_t)s); break; }
    case 9: SET(rt, R[rs] + (uint32_t)simm); break;
    case 10: SET(rt, (int32_t)R[rs] < simm); break;
    case 11: SET(rt, R[rs] < (uint32_t)simm); break;
    case 12: SET(rt, R[rs] & imm); break;
    case 13: SET(rt, R[rs] | imm); break;
    case 14: SET(rt, R[rs] ^ imm); break;
    case 15: SET(rt, imm << 16); break;
    case 16: do_cop0(w); break;
    case 0x20: a = R[rs] + (uint32_t)simm; LOAD(rt, (uint32_t)(int32_t)(int8_t)iop_rd(a, 1)); break;
    case 0x21: a = R[rs] + (uint32_t)simm; if (a & 1) { g_iop.badv = a; take_exception(4, a); break; } LOAD(rt, (uint32_t)(int32_t)(int16_t)iop_rd(a, 2)); break;
    case 0x22: {   /* LWL */
        a = R[rs] + (uint32_t)simm;
        uint32_t m = iop_rd(a & ~3u, 4), cv = (rt == lr) ? lv : R[rt], sh = (a & 3) * 8;
        LOAD(rt, (cv & (0x00FFFFFFu >> sh)) | (m << (24 - sh)));
        break;
    }
    case 0x23: a = R[rs] + (uint32_t)simm; if (a & 3) { g_iop.badv = a; take_exception(4, a); break; } LOAD(rt, iop_rd(a, 4)); break;
    case 0x24: a = R[rs] + (uint32_t)simm; LOAD(rt, iop_rd(a, 1)); break;
    case 0x25: a = R[rs] + (uint32_t)simm; if (a & 1) { g_iop.badv = a; take_exception(4, a); break; } LOAD(rt, iop_rd(a, 2)); break;
    case 0x26: {   /* LWR */
        a = R[rs] + (uint32_t)simm;
        uint32_t m = iop_rd(a & ~3u, 4), cv = (rt == lr) ? lv : R[rt], sh = (a & 3) * 8;
        LOAD(rt, (cv & ~(0xFFFFFFFFu >> sh)) | (m >> sh));
        break;
    }
    case 0x28: a = R[rs] + (uint32_t)simm; iop_wr(a, 1, R[rt] & 0xFF); break;
    case 0x29: a = R[rs] + (uint32_t)simm; if (a & 1) { g_iop.badv = a; take_exception(5, a); break; } iop_wr(a, 2, R[rt] & 0xFFFF); break;
    case 0x2A: {   /* SWL */
        a = R[rs] + (uint32_t)simm;
        uint32_t m = iop_rd(a & ~3u, 4), sh = (a & 3) * 8;
        iop_wr(a & ~3u, 4, (m & ~(0xFFFFFFFFu >> (24 - sh))) | (R[rt] >> (24 - sh)));
        break;
    }
    case 0x2B: a = R[rs] + (uint32_t)simm; if (a & 3) { g_iop.badv = a; take_exception(5, a); break; } iop_wr(a, 4, R[rt]); break;
    case 0x2E: {   /* SWR */
        a = R[rs] + (uint32_t)simm;
        uint32_t m = iop_rd(a & ~3u, 4), sh = (a & 3) * 8;
        iop_wr(a & ~3u, 4, (m & ~(0xFFFFFFFFu << sh)) | (R[rt] << sh));
        break;
    }
    default: g_iop.epc = cur; take_exception(op >= 0x30 ? 11 : 10, 0); break;   /* COP1-3, LWCz/SWCz: no such coprocessor */
    }
    if (lr && !g_ctx_changed) R[lr] = lv;
    g_ctx_changed = 0;
    R[0] = 0;
}
void iop_step(void) { step(); }

/* the run loop's slice: up to n instructions while the CPU is not idle, then up to 4 more while a branch's delay slot
 * is pending (so nothing else touches the context between a branch and its slot). One loop with the step inlined:
 * the run loop called iop_step once per instruction. */
void iop_steps(int n) {
    for (int i = 0, extra = 0; !g_iop.idle; ) {
        if (i < n) i++;
        else if (extra < 4 && g_iop.npc != g_iop.pc + 4) extra++;
        else break;
        step();
    }
}

/* run guest code to its return; interrupts stay off meanwhile (handlers cannot block) */
uint32_t iop_call_guest(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    IopCpu save = g_iop;
    g_iop.r[4] = a0; g_iop.r[5] = a1; g_iop.r[6] = a2; g_iop.r[7] = a3;
    g_iop.r[31] = g_ret_stub;
    g_iop.pc = fn; g_iop.npc = fn + 4; g_iop.ld_reg = 0;
    g_iop.sr &= ~1u;
    g_iop.stop = 0;
    g_nested++;
    for (int n = 0; n < 20000000 && !g_iop.stop; n++) iop_step();
    if (!g_iop.stop) LOG("iop: guest call to %08X did not return (pc %08X, ra %08X)", fn, g_iop.pc, g_iop.r[31]);
    g_nested--;
    uint32_t v0 = g_iop.r[2];
    uint64_t cyc = g_iop.cycles;
    int lost_thread = g_iop.idle;
    g_iop = save;
    g_iop.cycles = cyc;
    g_iop.idle = lost_thread;
    g_iop.stop = 0;
    return v0;
}

/* the same with any number of arguments: those past the fourth go on the stack */
uint32_t iop_call_guest_n(uint32_t fn, int n, const uint32_t *a) {
    uint32_t sp = g_iop.r[29];
    if (n > 4) {
        g_iop.r[29] = sp - 0x40;
        for (int i = 4; i < n && i < 12; i++) iop_wr(g_iop.r[29] + 16 + 4u * (uint32_t)(i - 4), 4, a[i]);
    }
    uint32_t v = iop_call_guest(fn, n > 0 ? a[0] : 0, n > 1 ? a[1] : 0, n > 2 ? a[2] : 0, n > 3 ? a[3] : 0);
    g_iop.r[29] = sp;
    return v;
}

/* save states: registers, RAM, scratchpad (a state is taken outside any nested guest call) */
void iop_cpu_state(StIO *s) {
    ST(s, g_iop); ST(s, g_ram); ST(s, g_spr); ST(s, g_nested); ST(s, g_ctx_changed); ST(s, g_ret_stub);
}
