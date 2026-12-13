/* CPU core: dispatch between recompiled functions, the fallback interpreter,
 * BIOS HLE, the event scheduler and interrupt delivery. */
#include "psx.h"
#include "version.h"
#include "coptime.h"
#include <stdarg.h>
#include <setjmp.h>

void watch_init(void);
static uint32_t ld_reg, ld_val, nl_reg, nl_val;   /* load delay slot (see LDSET) */
static uint32_t g_wreg;                            /* register the current instruction wrote */
static int exec_one(CPU *c, uint32_t cur, uint32_t w, uint32_t *tgt);
static int exec_one_timed(CPU *c, uint32_t cur, uint32_t w, uint32_t *tgt);

CPU g_cpu;
uint32_t g_cpi = 256;   /* 1 cycle per instruction: the R3000A runs one instruction per cycle from
                            its instruction cache, with no extra cycles for branches, jumps or the
                            load delay slot (ps1-tests timers: a 4-instruction loop takes 4 cycles
                            a pass on the console). Memory wait states and cache misses are added
                            by memtime.c. It was 384 with a comment saying 1.5, but the interpreter
                            charges one instruction at a time and (1 * 384) >> 8 is 1, so the
                            interpreter has always charged 1 cycle; nothing runs translated code. */
/* log_msg and g_log_level live in host.c */
#define TR_N 64
static struct { char kind; uint32_t from, to, ra, sp; } g_tr[TR_N];
static unsigned g_tr_i;
void trace_xfer(char kind, uint32_t from, uint32_t to) {
    unsigned i = g_tr_i++ % TR_N;
    g_tr[i].kind = kind; g_tr[i].from = from; g_tr[i].to = to; g_tr[i].ra = g_cpu.r[31]; g_tr[i].sp = g_cpu.r[29];
}
static void trace_dump(void) {
    for (unsigned k = 0; k < TR_N; k++) {
        unsigned i = (g_tr_i + k) % TR_N;
        if (!g_tr[i].kind) continue;
        log_msg("  %c %08X -> %08X  ra=%08X sp=%08X", g_tr[i].kind, g_tr[i].from, g_tr[i].to, g_tr[i].ra, g_tr[i].sp);
    }
}
void cpu_crash_report(void) {
    char ov[160];
    overlay_stats(ov, sizeof ov);
    log_msg("%s", ov);
    log_msg("recent interpreter control transfers (oldest first):");
    trace_dump();
    log_msg("regs: v0=%08X a0=%08X a1=%08X s0=%08X ra=%08X sp=%08X",
            g_cpu.r[2], g_cpu.r[4], g_cpu.r[5], g_cpu.r[16], g_cpu.r[31], g_cpu.r[29]);
}

void fatal(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log_msg("FATAL: %s", buf);
    { FILE *rf = fopen(host_data_path("crash_ram.bin"), "wb"); if (rf) { fwrite(g_ram, 1, sizeof g_ram, rf); fwrite(g_scratch, 1, sizeof g_scratch, rf); fclose(rf); } }
    log_msg("recent control transfers (oldest first):");
    trace_dump();
    log_msg("regs: v0=%08X v1=%08X a0=%08X a1=%08X a2=%08X a3=%08X s0=%08X s1=%08X ra=%08X sp=%08X",
            g_cpu.r[2], g_cpu.r[3], g_cpu.r[4], g_cpu.r[5], g_cpu.r[6], g_cpu.r[7], g_cpu.r[16], g_cpu.r[17], g_cpu.r[31], g_cpu.r[29]);
    fprintf(stderr, "FATAL: %s\n", buf);
    exit(1);
}

/* -------------------------------------------------------------- scheduler */
static uint64_t ev_when[EV_COUNT];
static EventFn ev_fn[EV_COUNT];

static int g_bp_pc;   /* a COP0 program counter breakpoint is armed (see bp_update) */
static void sched_recalc(void) {
    uint64_t m = UINT64_MAX;
    for (int i = 0; i < EV_COUNT; i++) if (ev_when[i] < m) m = ev_when[i];
    g_cpu.evt = g_bp_pc ? 0 : m;   /* the interpreter checks the breakpoint where it checks events */
}
/* the cycle of the next scheduled event, even with a breakpoint armed (the
 * BIOS waits skip ahead to it: evt is 0 then) */
uint64_t sched_next(void) {
    uint64_t m = UINT64_MAX;
    for (int i = 0; i < EV_COUNT; i++) if (ev_when[i] < m) m = ev_when[i];
    return m;
}
void sched_init(void) {
    for (int i = 0; i < EV_COUNT; i++) ev_when[i] = UINT64_MAX;
    sched_recalc();
}
void sched_set(int id, uint64_t when, EventFn fn) {
    ev_when[id] = when;
    ev_fn[id] = fn;
    if (when < g_cpu.evt) g_cpu.evt = when;
}
void sched_cancel(int id) { ev_when[id] = UINT64_MAX; }

/* -------------------------------------------------------------- interrupts */
uint32_t g_istat, g_imask;
static int irq_poll;

void irq_raise(int n) { g_istat |= 1u << n; irq_poll = 1; g_cpu.evt = 0; }
void irq_check_soon(void) { irq_poll = 1; g_cpu.evt = 0; }
/* run_events() has work to do (with a breakpoint armed, evt is always 0) */
static int sched_due(const CPU *c) {
    if (irq_poll || (g_istat & g_imask)) return 1;
    for (int i = 0; i < EV_COUNT; i++) if (ev_when[i] <= c->cyc) return 1;
    return 0;
}

/* Debug sampling: which recompiled function polls for events most. */
#include <intrin.h>
static void *dbg_samples[256];
static int dbg_n;

static uint32_t guest_func_of(void *host_addr) {
    uintptr_t a = (uintptr_t)host_addr, best = 0;
    uint32_t g = 0;
    for (int i = 0; i < g_func_count; i++) {
        uintptr_t f = (uintptr_t)g_funcs[i].fn;
        if (f <= a && f > best) { best = f; g = g_funcs[i].addr; }
    }
    return g;
}

void dbg_report_hot(void) {
    if (g_log_level < 2 || !dbg_n) return;
    uint32_t addrs[256]; int cnt[256], nu = 0;
    for (int i = 0; i < dbg_n; i++) {
        uint32_t g = guest_func_of(dbg_samples[i]);
        int k = 0;
        for (; k < nu; k++) if (addrs[k] == g) break;
        if (k == nu) { addrs[nu] = g; cnt[nu++] = 0; }
        cnt[k]++;
    }
    char buf[512]; int o = 0;
    for (int k = 0; k < nu && o < 400; k++) o += snprintf(buf + o, sizeof buf - o, " %08X:%d", addrs[k], cnt[k]);
    LOG("hot:%s  pc-sr=%08X istat=%03X imask=%03X", buf, g_cpu.cop0[12], g_istat, g_imask);
    dbg_n = 0;
}

void run_events(CPU *c) {
    if (dbg_n < 256) dbg_samples[dbg_n++] = _ReturnAddress();
    for (;;) {
        int fired = 0;
        for (int i = 0; i < EV_COUNT; i++) {
            if (ev_when[i] <= c->cyc) {
                uint64_t w = ev_when[i];
                ev_when[i] = UINT64_MAX;
                ev_fn[i](w);
                fired = 1;
            }
        }
        if (!fired) break;
    }
    sched_recalc();
    if (irq_poll || (g_istat & g_imask)) {
        irq_poll = 0;
        uint32_t sr = c->cop0[12];
        if ((g_istat & g_imask) && (sr & 1) && (sr & 0x400))
            exception_irq(c);
    }
}

/* A game's own handler at 80000080h runs in the interpreter with EPC set to
 * the host-return address: its final "jr k0; rfe" ends the call. If it
 * passes the interrupt on to the BIOS (C(06h)), the BIOS chain runs and
 * cpu_exception_return() leaves the handler from there. */
static jmp_buf exc_jb;
static int exc_custom;
int cpu_in_custom_exception(void) { return exc_custom > 0; }
void cpu_exception_return(CPU *c) { (void)c; longjmp(exc_jb, 1); }

static void run_custom_vector(CPU *c) {
    static int logged;
    jmp_buf outer;
    if (!logged) { logged = 1; LOG("cpu: the game installed its own exception handler at 80000080h"); }
    memcpy(outer, exc_jb, sizeof outer);
    exc_custom++;
    c->cop0[14] = MAGIC_RET;
    if (setjmp(exc_jb) == 0) cpu_call(c, 0x80000080u);
    exc_custom--;
    memcpy(exc_jb, outer, sizeof outer);
    ld_reg = 0;                       /* a load pending in the handler is dropped */
}

/* Segments whose loads and stores need mem_fault() (bit n: the 512 MB
 * segment n, address >> 29): KUSEG above 512 MB and KSEG2 always, KSEG0/1 in
 * user mode (SR.KUc), all of them while a data breakpoint is armed. Kept in
 * step with SR wherever SR.KUc can change (sr_sync), so the test in MCHK
 * reads one global. */
static uint32_t g_segbad = 0xCEu, g_segbad_base = 0xCEu;
static void sr_sync(const CPU *c) { g_segbad = g_segbad_base | ((c->cop0[12] & 2u) ? 0x30u : 0); }

/* Guest registers are saved around the interrupt handler; the BIOS HLE may
 * longjmp back here from ReturnFromException. */
void exception_irq(CPU *c) {
    uint32_t r[32], hi = c->hi, lo = c->lo, sr = c->cop0[12];
    memcpy(r, c->r, sizeof r);
    c->cop0[12] = (sr & ~0x3Fu) | ((sr << 2) & 0x3Cu);
    sr_sync(c);
    c->cop0[13] = (c->cop0[13] & ~0x7Cu) | 0x400u;
    if (bios_vector_patched()) run_custom_vector(c);
    else bios_irq(c);
    memcpy(c->r, r, sizeof r);
    c->hi = hi; c->lo = lo;
    c->cop0[12] = sr;
    sr_sync(c);
    c->cop0[13] &= ~0x400u;
    irq_check_soon();
}

/* ----------------------------------------------------------------- cop0 */
static void bp_update(const CPU *c);
/* MFC0. Cause bit 10 (IP2) is the interrupt line itself: it reads 1 while an
 * unmasked-or-not I_STAT bit is set against I_MASK (psx-spx "COP0 - Exception
 * Handling": bits 10-15 are the hardware interrupt inputs, read only). */
static uint32_t cop0_read(const CPU *c, int reg) {
    uint32_t v = c->cop0[reg];
    if (reg == 13 && (g_istat & g_imask)) v |= 0x400u;
    return v;
}
void cop0_write(CPU *c, int reg, uint32_t v) {
    if (reg == 7) v &= 0xFF80F03Fu;   /* DCIC: bits 6-11 and 16-22 always read 0 */
    /* SR bits 6-7, 23-24 and 26-27 are always 0 (psx-spx "COP0 Register 12"). Cause: only the
     * software interrupt bits 8-9 are writable; the rest (code, IP2, CE, BT, BD) are read only. */
    if (reg == 12) v &= ~0x0D8000C0u;
    if (reg == 13) v = (c->cop0[13] & ~0x300u) | (v & 0x300u);
    c->cop0[reg] = v;
    if (reg == 7) bp_update(c);
    if (reg == 12) {
        if (g_cache_isolated && !(v & 0x10000)) mt_icache_flush();   /* see memtime.c */
        g_cache_isolated = (v >> 16) & 1;
        sr_sync(c);
        irq_check_soon();
    }
}
void op_rfe(CPU *c) {
    uint32_t sr = c->cop0[12];
    c->cop0[12] = (sr & ~0xFu) | ((sr >> 2) & 0xFu);
    sr_sync(c);
    irq_check_soon();
}
void do_syscall(CPU *c, uint32_t pc) {
    uint32_t sr = c->cop0[12];
    switch (c->r[4]) {
    /* The BIOS edits the pushed SR (IEp|IM2 = 0x404); after RFE that is
     * IEc|IM2 = 0x401 from the caller's point of view. */
    case 1: /* EnterCriticalSection */
        c->r[2] = ((sr & 0x401) == 0x401) ? 1 : 0;
        c->cop0[12] = sr & ~0x401u;
        break;
    case 2: /* ExitCriticalSection */
        c->cop0[12] = sr | 0x401u;
        irq_check_soon();
        break;
    case 3: /* ChangeThreadSubFunction(tcb) */
        bios_change_thread_tcb(c, c->r[5]);
        break;
    case 0: /* NoFunction */
        break;
    default: {  /* SYS(04h+): DeliverEvent(F0000010h, 4000h), then back to the program */
        static int n;
        if (n++ < 20) LOG("syscall(%u) at %08X (ra %08X): unknown, exception event 4000h", c->r[4], pc, c->r[31]);
        uint32_t save[32]; memcpy(save, c->r, sizeof save);
        bios_deliver_event(0xF0000010u, 0x4000);
        memcpy(c->r, save, sizeof save);
        break;
    }
    }
}
/* BREAK: the BIOS delivers DeliverEvent(F0000010h, 1000h) and then stops in
 * SystemErrorUnresolvedException; here the program continues after the
 * event (BRK 1C00h = division by zero, 1800h = division overflow). */
void do_break(CPU *c, uint32_t pc) {
    static int n;
    uint32_t code = (mem_r32(pc) >> 6) & 0xFFFFF;
    if (n++ < 20) LOG("break %X at %08X (ra %08X): exception event 1000h, continuing", code, pc, c->r[31]);
    uint32_t save[32]; memcpy(save, c->r, sizeof save);
    bios_deliver_event(0xF0000010u, 0x1000);
    memcpy(c->r, save, sizeof save);
}
void bad_insn(CPU *c, uint32_t pc, uint32_t insn) {
    fatal("illegal instruction %08X at %08X", insn, pc);
}

/* ------------------------------------------------------------- dispatch */
static RecompFn *g_ftab;   /* indexed by (addr & 0x1FFFFF) >> 2 */
static uint8_t *g_interp_seen;
uint64_t g_interp_insns;   /* instructions run by the interpreter */
uint32_t g_event_pc;       /* interpreter pc when hardware events last ran (debugging) */

/* ------------------------------------------------------------- overlays */
/* Overlay modules are installed into g_ftab while RAM holds exactly the code
 * they were compiled from. Writes into the installed code (or, with nothing
 * installed, anywhere overlays can live) set g_ov_dirty; the next lookup in
 * that range re-verifies by hash. Code that matches no module (not on the
 * disc in this form, e.g. transformed after loading) runs in the interpreter. */
uint32_t g_watch_lo, g_watch_len;
int g_ov_dirty;
static uint32_t ov_union_lo, ov_union_len;   /* RAM offsets */
static const Overlay *ov_active;
static uint64_t ov_last_sync;
static int ov_matches, ov_misses;

/* FNV-1a over 32-bit words; must match ov_hash() in tools/recompile.py. */
static uint64_t ov_hash(const Overlay *o) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (int s = 0; s < o->nspans; s++)
        for (uint32_t a = o->spans[s][0]; a < o->spans[s][1]; a += 4) {
            uint32_t w;
            memcpy(&w, g_ram + (a & 0x1FFFFC), 4);
            h = (h ^ w) * 0x100000001B3ull;
        }
    return h;
}

static int ov_resident(const Overlay *o) {
    for (int i = 0; i < 8; i++) {
        uint32_t w;
        memcpy(&w, g_ram + (o->probe_addr[i] & 0x1FFFFC), 4);
        if (w != o->probe_val[i]) return 0;
    }
    return ov_hash(o) == o->hash;
}

static void ov_set(const Overlay *o, int install) {
    /* PSX_OV_MASK=hex: debug aid, install only overlay functions whose index
     * bit is set (functions 64+ follow bit 63). */
    static int init; static unsigned long long mask = ~0ull;
    if (!init) { const char *e = getenv("PSX_OV_MASK"); if (e) mask = strtoull(e, NULL, 16); init = 1; }
    for (int i = 0; i < o->nfuncs; i++) {
        uint32_t k = (o->funcs[i].addr & 0x1FFFFF) >> 2;
        int on = install && ((mask >> (i < 63 ? i : 63)) & 1);
        g_ftab[k] = on ? o->funcs[i].fn : 0;
    }
}

static void ov_sync(void) {
    g_ov_dirty = 0;
    ov_last_sync = g_cpu.cyc;
    if (ov_active) {
        if (ov_resident(ov_active)) return;
        LOG("overlay: %s unloaded", ov_active->name);
        ov_set(ov_active, 0);
        ov_active = NULL;
        memset(g_interp_seen + (ov_union_lo >> 2), 0, ov_union_len >> 2);  /* new code may live here */
    }
    for (int i = 0; i < g_overlay_count; i++) {
        const Overlay *o = g_overlays[i];
        if (!ov_resident(o)) continue;
        ov_set(o, 1);
        ov_active = o;
        g_watch_lo = o->lo & 0x1FFFFF;
        g_watch_len = o->hi - o->lo;
        ov_matches++;
        LOG("overlay: %s installed (%08X-%08X, %d functions)", o->name, o->lo, o->hi, o->nfuncs);
        return;
    }
    g_watch_lo = ov_union_lo;
    g_watch_len = ov_union_len;
}

/* Called on FlushCache: PS1 programs flush the I-cache after loading code. */
void overlay_flush(void) { mt_icache_flush(); if (ov_union_len) g_ov_dirty = 1; }

/* A new executable was loaded over [addr, addr+len): functions compiled for
 * whatever was there before no longer apply; the interpreter runs the new code. */
void cpu_code_loaded(uint32_t addr, uint32_t len) {
    uint32_t lo = addr & 0x1FFFFC, hi = lo + len;
    if (hi > 0x200000) hi = 0x200000;
    for (uint32_t a = lo; a < hi; a += 4) { g_ftab[a >> 2] = 0; g_interp_seen[a >> 2] = 0; }
    overlay_flush();
}

void cpu_init(void) {
    g_ftab = calloc(0x200000 / 4, sizeof(RecompFn));
    g_interp_seen = calloc(0x200000 / 4, 1);
    watch_init();
    memset(&g_cpu, 0, sizeof g_cpu);
    g_cpu.cop0[12] = 0x40000000u;  /* CU2 enabled, interrupts off */
    g_cpu.cop0[15] = 0x00000002u;  /* PRId */
    /* Debug/test aids:
     *   PSX_INTERP_ONLY=1   run everything in the interpreter (reference run)
     *   PSX_FUNC_RANGE=a-b  install only executable functions with index a..b
     *                       (bisecting a difference against the reference) */
    const char *e = getenv("PSX_INTERP_ONLY");
    if (e && *e == '1') { LOG("cpu: interpreter only"); return; }
    int f_lo = 0, f_hi = g_func_count - 1;
    if ((e = getenv("PSX_FUNC_RANGE")) != NULL) { sscanf(e, "%d-%d", &f_lo, &f_hi); LOG("cpu: functions %d-%d only", f_lo, f_hi); }
    for (int i = 0; i < g_func_count; i++)
        if (i >= f_lo && i <= f_hi) g_ftab[(g_funcs[i].addr & 0x1FFFFF) >> 2] = g_funcs[i].fn;
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (int i = 0; i < g_overlay_count; i++) {
        const Overlay *o = g_overlays[i];
        if ((o->lo & 0x1FFFFF) < lo) lo = o->lo & 0x1FFFFF;
        if ((o->hi & 0x1FFFFF) > hi) hi = o->hi & 0x1FFFFF;
        for (int k = 0; k < o->nfuncs; k++)   /* never shadow executable code */
            if (g_ftab[(o->funcs[k].addr & 0x1FFFFF) >> 2]) fatal("overlay %s overlaps the executable", o->name);
    }
    if (g_overlay_count) {
        ov_union_lo = lo; ov_union_len = hi - lo;
        g_watch_lo = lo; g_watch_len = hi - lo;
        g_ov_dirty = 1;
    }
}

RecompFn func_lookup(uint32_t addr) {
    if ((addr & 0x1FFFFFFF) >= 0x200000) return 0;
    uint32_t q = addr & 0x1FFFFF;
    if (g_ov_dirty && q - ov_union_lo < ov_union_len) {
        /* With a module installed, re-verify at once (its entries could be
         * stale). Without one, writes here are usually just data: check at
         * most every ~1 ms; until then the interpreter runs the code. */
        if (ov_active || g_cpu.cyc - ov_last_sync > 33868) ov_sync();
    }
    return g_ftab[q >> 2];
}

/* Records an interpreted entry point so the next build recompiles it. */
static void note_discovered(uint32_t pc) {
    char line[64];
    if (!g_func_count) return;           /* nothing compiled: every entry is interpreted */
    if (pc >= g_exe_text_lo && pc < g_exe_text_hi) snprintf(line, sizeof line, "exe %08X\n", pc);
    else if (ov_active && pc >= ov_active->lo && pc < ov_active->hi) snprintf(line, sizeof line, "ov %s %08X\n", ov_active->name, pc);
    else { ov_misses++; return; }
    FILE *f = fopen(host_data_path("discovered.txt"), "a");
    if (f) { fputs(line, f); fclose(f); }
}

void overlay_stats(char *out, int n) {
    snprintf(out, n, "overlay %s, %d installs, interp %llu insns, %d entries outside known code",
             ov_active ? ov_active->name : "none", ov_matches, (unsigned long long)g_interp_insns, ov_misses);
}

static void interp_call(CPU *c, uint32_t pc);

void call_addr(CPU *c, uint32_t addr) {
    if (bios_entry(addr)) {
        bios_call(c, addr);
        return;
    }
    RecompFn fn = func_lookup(addr);
    if (fn) { fn(c); return; }
    interp_call(c, addr);
}

/* A jump (not a call) to code the generated function could not follow, e.g.
 * a switch whose table is unknown at build time. The target is a label inside
 * the current function, so the interpreter continues that function until it
 * returns to the function's own return address (entry_ra), and the target is
 * never recorded as a function entry point. */
static int g_entry_is_jump;
static void interp_run(CPU *c, uint32_t pc, uint32_t ret);
void jump_addr(CPU *c, uint32_t addr, uint32_t entry_ra) {
    if (bios_entry(addr)) {                       /* BIOS stubs: li t2, vec; jr t2 */
        bios_call(c, addr);
        return;
    }
    RecompFn fn = func_lookup(addr);
    if (fn) { fn(c); return; }                    /* tail call to a function */
    g_entry_is_jump = 1;
    interp_run(c, addr, entry_ra);
}

void cpu_call(CPU *c, uint32_t addr) {
    uint32_t ra = c->r[31];
    c->r[31] = MAGIC_RET;
    call_addr(c, addr);
    c->r[31] = ra;
}

/* ---------------------------------------------------------- interpreter */
/* One instruction with the load delay: commit the previous instruction's
 * load after this one ran (unless this one overwrote the register). */
static FORCEINLINE int step(CPU *c, uint32_t pc, uint32_t w, uint32_t *tgt) {
    uint32_t pr = ld_reg, pv = ld_val;
    nl_reg = 0; g_wreg = 0;
    int k = g_timing_mem ? exec_one_timed(c, pc, w, tgt) : exec_one(c, pc, w, tgt);
    /* a write to the same register in the delay slot cancels the load */
    if (pr && g_wreg != pr) c->r[pr] = pv;
    ld_reg = nl_reg; ld_val = nl_val;
    return k;
}

/* Runs guest code from RAM until it returns to the caller's return address.
 * Used for code the static recompiler did not see (overlays loaded from the
 * disc, computed jumps). Calls into recompiled code are made natively. */

#define RS ((w >> 21) & 31)
#define RT ((w >> 16) & 31)
#define RD ((w >> 11) & 31)
#define SA ((w >> 6) & 31)
#define IMM (w & 0xFFFF)
#define SIMM ((uint32_t)(int32_t)(int16_t)(w & 0xFFFF))
#define SET(n, v) do { uint32_t _v = (v); if (n) { c->r[n] = _v; g_wreg = (n); } } while (0)

/* Load delay slot: a value loaded from memory or moved from a coprocessor is
 * not visible to the next instruction, which still sees the register's old
 * value (games written in assembly rely on this). Loads go to a pending slot
 * that step() commits after the next instruction, unless that instruction
 * wrote the register itself. lwl/lwr merge with a pending value, as on the
 * hardware, so lwl/lwr pairs work. */
static uint32_t ld_reg, ld_val;   /* pending from the previous instruction */
static uint32_t nl_reg, nl_val;   /* set by the current instruction */
#define LDSET(n, v) do { uint32_t _v = (v); if (n) { nl_reg = (n); nl_val = _v; } } while (0)
#define LDBASE(n) (ld_reg == (n) ? ld_val : c->r[n])
static void ld_flush(CPU *c) { if (ld_reg) { c->r[ld_reg] = ld_val; ld_reg = 0; } }
#define BR(cond) do { if (cond) { *tgt = cur + 4 + (SIMM << 2); return K_JUMP; } } while (0)

/* K_NT: a conditional branch not taken (runs its delay slot, then goes on
 * at pc + 8 like K_JUMP; kept apart for Cause.BT) */
enum { K_NONE, K_JR, K_JUMP, K_CALL, K_EXC, K_NT };

/* ------------------------------------------------------- CPU exceptions */
/* Exceptions raised by the interpreter (cause codes as in COP0 Cause bits
 * 2-6, psx-spx "COP0 - Exception Handling"): address error on load or
 * instruction fetch (AdEL, 4) and on store (AdES, 5), bus error on
 * instruction fetch (IBE, 6) and on data (DBE, 7), reserved instruction (RI,
 * 10), coprocessor unusable (CpU, 11) and arithmetic overflow (Ov, 12).
 * EPC and Cause are set (BD when the instruction is in a branch delay slot;
 * EPC then names the branch, BT says whether it was taken and TAR (cop0r6)
 * holds its target); BadVaddr only for address errors. Then:
 *  - a game's own handler at 80000080h runs in the interpreter and returns
 *    with its own "jr k0; rfe";
 *  - otherwise the kernel saves registers, EPC and Cause in the current
 *    thread's TCB, calls the game's replacement for A(40h)
 *    SystemErrorUnresolvedException (its A-function table entry at 300h), if
 *    any, and resumes at the TCB's EPC, which the hook may have changed.
 *    Without one the console hangs in the BIOS's own A(40h): PCX delivers
 *    event F0000010h/1000h and stops with an error. An entry still pointing
 *    at the BIOS's own A(40h) is not a hook. A coprocessor-unusable
 *    exception with nothing to handle it is logged and the instruction runs,
 *    as before.
 * COP0 hardware breakpoints (EXC_DBG) set Cause code 9 (as BREAK) but go to
 * the debug vector at 80000040h, whatever is there; the BIOS is not involved. */
enum { EXC_ADEL = 4, EXC_ADES = 5, EXC_IBE = 6, EXC_DBE = 7, EXC_BP = 9, EXC_RI = 10, EXC_CPU = 11,
       EXC_OV = 12, EXC_DBG = 0x29 };
static int g_in_delay;          /* the interpreter is running a branch delay slot */
static int g_delay_taken;       /* ... of a taken branch or a jump */
static uint32_t g_delay_tgt;    /* ... whose target is this */

static const char *exc_name(int code) {
    switch (code) {
    case EXC_ADEL: return "address error on load or fetch";
    case EXC_ADES: return "address error on store";
    case EXC_IBE: return "bus error on instruction fetch";
    case EXC_DBE: return "bus error on data access";
    case EXC_RI: return "reserved instruction";
    case EXC_OV: return "arithmetic overflow";
    default: return "exception";
    }
}

static int raise_exc(CPU *c, uint32_t cur, int code, int cop, uint32_t w, uint32_t badv, uint32_t *tgt) {
    static int n;
    int dbg = code == EXC_DBG;
    if (dbg) code = EXC_BP;
    uint32_t epc = g_in_delay ? cur - 4 : cur;
    uint32_t cause = (c->cop0[13] & 0x0000FF00u) | ((uint32_t)code << 2) | ((uint32_t)cop << 28) |
                     (g_in_delay ? 0x80000000u | (g_delay_taken ? 0x40000000u : 0) : 0);
    int patched = !dbg && bios_vector_patched();
    uint32_t hook = patched || dbg ? 0 : bios_unresolved_hook();
    if (!dbg && !patched && !hook && code == EXC_CPU) {
        if (n++ < 20) LOG("coprocessor %d unusable at %08X (insn %08X): no handler, running it", cop, epc, w);
        return K_NONE;
    }
    if (n++ < 20) LOG("exception %d at %08X (insn %08X, ra %08X, address %08X)%s", code, epc, w, c->r[31], badv,
                      dbg ? ": COP0 breakpoint" : "");
    c->cop0[13] = cause;
    c->cop0[14] = epc;
    if (g_in_delay && g_delay_taken) c->cop0[6] = g_delay_tgt;   /* TAR */
    if (code == EXC_ADEL || code == EXC_ADES) c->cop0[8] = badv;  /* BadVaddr */
    if (patched || dbg) {
        uint32_t sr = c->cop0[12];
        c->cop0[12] = (sr & ~0x3Fu) | ((sr << 2) & 0x3Cu);
        sr_sync(c);
        *tgt = dbg ? 0x80000040u : 0x80000080u;
        return K_EXC;
    }
    uint32_t tcb = mem_r32(mem_r32(0x108));
    ld_flush(c);
    uint32_t r[32], hi = c->hi, lo = c->lo, sr = c->cop0[12];
    memcpy(r, c->r, sizeof r);
    for (int k = 0; k < 32; k++) mem_w32(tcb + 8 + k * 4, r[k]);
    mem_w32(tcb + 0x88, epc); mem_w32(tcb + 0x8C, hi); mem_w32(tcb + 0x90, lo);
    mem_w32(tcb + 0x94, sr); mem_w32(tcb + 0x98, cause);
    if (!hook) {
        bios_deliver_event(0xF0000010u, 0x1000);
        fatal("unresolved CPU exception at %08X: %s, instruction %08X, address %08X", epc, exc_name(code), w, badv);
    }
    int in_delay = g_in_delay;
    g_in_delay = 0;
    cpu_call(c, hook);
    g_in_delay = in_delay;
    memcpy(c->r, r, sizeof r);
    c->hi = hi; c->lo = lo; c->cop0[12] = sr;
    sr_sync(c);
    ld_reg = nl_reg = 0; g_wreg = 0;
    *tgt = mem_r32(tcb + 0x88);
    return K_EXC;
}
#define EXC(code, cop) return raise_exc(c, cur, (code), (cop), w, 0, tgt)
#define COP_CHECK(z) do { if (!cop_usable(c, (z)) && raise_exc(c, cur, EXC_CPU, (z), w, 0, tgt) == K_EXC) return K_EXC; } while (0)

/* ------------------------------------------------ COP0 hardware breakpoints */
/* DCIC (cop0r7), psx-spx: bit 23 DE enables bits 24-31; 24 PCE: break when
 * ((pc XOR BPC) AND BPCM) = 0; 25 DAE with 26 DR / 27 DW: break on a data
 * read / write where ((addr XOR BDA) AND BDAM) = 0; 29 KD / 30 UD: in kernel
 * / user mode; 31 TR: jump to the debug vector (else only the status bits
 * 0-5 are set). Bits 6-11 and 16-22 read 0. Not modelled: trace (bit 28, TE)
 * and jump redirection (12-13). The checks cost nothing until DCIC arms a
 * breakpoint: an armed program counter breakpoint holds the event time at 0,
 * so the interpreter checks it where it checks for events (and once per
 * branch, for the delay slot), and data breakpoints send every load and
 * store through the slow path below (g_segbad). */

static void bp_update(const CPU *c) {
    uint32_t d = c->cop0[7];
    int on = (d >> 23) & 1 && (d & 0x60000000u);
    g_bp_pc = on && (d & 0x01000000u);
    sched_recalc();
    g_segbad_base = on && (d & 0x02000000u) && (d & 0x0C000000u) ? 0xFFu : 0xCEu;
    sr_sync(c);
}
/* bit 29 KD (kernel) or 30 UD (user) for the current mode, SR.KUc */
static int bp_mode(const CPU *c) { return (c->cop0[7] >> (29 + ((c->cop0[12] >> 1) & 1))) & 1; }

/* 1 if the program counter breakpoint stops the instruction at pc */
static int bp_pc_trap(CPU *c, uint32_t pc) {
    if (((pc ^ c->cop0[3]) & c->cop0[11]) || !bp_mode(c)) return 0;
    c->cop0[7] |= 0x03u;                 /* DB, PC */
    return c->cop0[7] >> 31;
}

/* Data accesses (psx-spx memory map and COP0): a misaligned halfword or
 * word, or (in user mode, SR.KUc = 1) an address in KSEG0-2, is an address
 * error and sets BadVaddr; the 1.5 GB of KUSEG above 512 MB
 * (20000000h-7FFFFFFFh) and KSEG2 apart from the cache control registers at
 * FFFE0000h-FFFE01FFh are bus errors (DBE). Unused regions inside the first
 * 512 MB are not checked: what each of them does depends on the memory
 * control registers, and PCX reads them as before. Returns 0 or the
 * exception; the instruction leaves its target register and memory
 * unchanged. The fast test in MCHK is one shift and mask per access. */
static int mem_fault(CPU *c, uint32_t a, uint32_t m, int store) {
    if (a & m) return store ? EXC_ADES : EXC_ADEL;
    if ((a >> 31) && (c->cop0[12] & 2)) return store ? EXC_ADES : EXC_ADEL;
    if ((0xCEu >> (a >> 29)) & 1 && (a & 0xFFFFFE00u) != 0xFFFE0000u) return EXC_DBE;
    if (g_segbad_base == 0xFF && ((a ^ c->cop0[5]) & c->cop0[9]) == 0 && (c->cop0[7] >> (store ? 27 : 26)) & 1 && bp_mode(c)) {
        c->cop0[7] |= store ? 0x15u : 0x0Du;   /* DB, DA, W or R */
        if (c->cop0[7] >> 31) return EXC_DBG;
    }
    return 0;
}
#define MCHK(a, m, st) do {                                                                        \
        if (((a) & (m)) | ((g_segbad >> ((a) >> 29)) & 1)) {                                       \
            int _e = mem_fault(c, (a), (m), (st));                                                 \
            if (_e) return raise_exc(c, cur, _e, 0, w, (a), tgt);                                  \
        } } while (0)

/* Coprocessor z is usable: COP0 always in kernel mode (SR.KUc = 0), else SR.CUz */
static inline int cop_usable(const CPU *c, int z) {
    uint32_t sr = c->cop0[12];
    return ((sr >> (28 + z)) & 1) || (z == 0 && !(sr & 2));
}

/* Execute one instruction. Control transfers return their kind and target;
 * the caller runs the delay slot before transferring. */
/* PSX_WATCH=addr[,from_frame]: log interpreter stores to one word (debugging;
 * use with PSX_INTERP_ONLY=1 so every store passes through here). */
void watch_init(void);
static uint32_t g_watch_addr = 0xFFFFFFFFu;
static int g_watch_from, g_watch_n;
int g_dbg_frame;
static void watch_store(CPU *c, uint32_t cur, uint32_t a, uint32_t v) {
    if (((a ^ g_watch_addr) & 0x1FFFFFFC) || g_dbg_frame < g_watch_from || g_watch_n >= 300) return;
    g_watch_n++;
    LOG("watch: frame %d cyc %llu pc %08X stores %08X to %08X (ra %08X a0 %08X a1 %08X s0 %08X s1 %08X t0 %08X t1 %08X t2 %08X t6 %08X t7 %08X)",
        g_dbg_frame, (unsigned long long)c->cyc, cur, v, a, c->r[31], c->r[4], c->r[5], c->r[16], c->r[17], c->r[8], c->r[9], c->r[10], c->r[14], c->r[15]);
    {   uint32_t sp = c->r[29] & 0x1FFFFC; char st[400]; int o = 0;
        for (int i = 0; i < 40 && o < 380; i++) {
            uint32_t w; memcpy(&w, g_ram + ((sp + i * 4) & 0x1FFFFC), 4);
            if ((w >> 24) == 0x80 && w < 0x800A0000) o += snprintf(st + o, sizeof st - o, " sp+%X=%08X", i * 4, w);
        }
        LOG("watch:   stack (code addresses):%s", st); }
}
#define WSTORE(a, v) do { if (g_watch_addr != 0xFFFFFFFFu) watch_store(c, cur, (a), (v)); } while (0)
void watch_init(void) {
    const char *e = getenv("PSX_WATCH");
    if (e) { g_watch_addr = (uint32_t)strtoul(e, NULL, 16); const char *k = strchr(e, ','); if (k) g_watch_from = atoi(k + 1); }
}

/* Memory wait states (memtime.c), only with [timing] memory = 1. The
 * instruction body is compiled twice, with and without them, so the default
 * path runs the same code as without the setting. The base register is read
 * again: the access left it unchanged, and a load writes its target only
 * after the next instruction. */
#define MT_LD(n) do { if (timed) mt_load(c, c->r[RS] + SIMM, (n)); } while (0)
#define MT_ST(n) do { if (timed) mt_store(c, c->r[RS] + SIMM, (n)); } while (0)

static FORCEINLINE int exec_body(CPU *c, uint32_t cur, uint32_t w, uint32_t *tgt, const int timed) {
    ADD_CYC(c, 1);
    switch (w >> 26) {
    case 0x00:
        switch (w & 63) {
        case 0x00: SET(RD, c->r[RT] << SA); break;
        case 0x02: SET(RD, c->r[RT] >> SA); break;
        case 0x03: SET(RD, (uint32_t)((int32_t)c->r[RT] >> SA)); break;
        case 0x04: SET(RD, c->r[RT] << (c->r[RS] & 31)); break;
        case 0x06: SET(RD, c->r[RT] >> (c->r[RS] & 31)); break;
        case 0x07: SET(RD, (uint32_t)((int32_t)c->r[RT] >> (c->r[RS] & 31))); break;
        case 0x08: *tgt = c->r[RS]; return K_JR;
        case 0x09: *tgt = c->r[RS]; SET(RD, cur + 8); return K_CALL;
        case 0x0C: do_syscall(c, cur); break;
        case 0x0D: do_break(c, cur); break;
        case 0x10: if (g_timing_cop) ct_md_read(c); SET(RD, c->hi); break;
        case 0x11: c->hi = c->r[RS]; break;
        case 0x12: if (g_timing_cop) ct_md_read(c); SET(RD, c->lo); break;
        case 0x13: c->lo = c->r[RS]; break;
        case 0x18: if (g_timing_cop) ct_mult(c, c->r[RS], 1); { int64_t m = (int64_t)(int32_t)c->r[RS] * (int32_t)c->r[RT]; c->lo = (uint32_t)m; c->hi = (uint32_t)(m >> 32); } break;
        case 0x19: if (g_timing_cop) ct_mult(c, c->r[RS], 0); { uint64_t m = (uint64_t)c->r[RS] * c->r[RT]; c->lo = (uint32_t)m; c->hi = (uint32_t)(m >> 32); } break;
        case 0x1A: if (g_timing_cop) ct_div(c); op_div(c, c->r[RS], c->r[RT]); break;
        case 0x1B: if (g_timing_cop) ct_div(c); op_divu(c, c->r[RS], c->r[RT]); break;
        case 0x20: { uint32_t a = c->r[RS], b = c->r[RT], r = a + b;   /* ADD: overflow trap, rd unchanged */
                     if ((~(a ^ b) & (a ^ r)) >> 31) EXC(EXC_OV, 0);
                     SET(RD, r); } break;
        case 0x21: SET(RD, c->r[RS] + c->r[RT]); break;
        case 0x22: { uint32_t a = c->r[RS], b = c->r[RT], r = a - b;   /* SUB */
                     if (((a ^ b) & (a ^ r)) >> 31) EXC(EXC_OV, 0);
                     SET(RD, r); } break;
        case 0x23: SET(RD, c->r[RS] - c->r[RT]); break;
        case 0x24: SET(RD, c->r[RS] & c->r[RT]); break;
        case 0x25: SET(RD, c->r[RS] | c->r[RT]); break;
        case 0x26: SET(RD, c->r[RS] ^ c->r[RT]); break;
        case 0x27: SET(RD, ~(c->r[RS] | c->r[RT])); break;
        case 0x2A: SET(RD, (int32_t)c->r[RS] < (int32_t)c->r[RT]); break;
        case 0x2B: SET(RD, c->r[RS] < c->r[RT]); break;
        default: EXC(EXC_RI, 0);
        }
        return K_NONE;
    case 0x01: {
        int taken = (w & 0x10000) ? ((int32_t)c->r[RS] >= 0) : ((int32_t)c->r[RS] < 0);
        if ((RT & 0x1E) == 0x10) {
            c->r[31] = cur + 8; g_wreg = 31;
            if (taken) { *tgt = cur + 4 + (SIMM << 2); return K_CALL; }
            *tgt = cur + 8; return K_NT;
        }
        BR(taken);
        *tgt = cur + 8; return K_NT;
    }
    case 0x02: *tgt = ((cur + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2); return K_JUMP;
    case 0x03: c->r[31] = cur + 8; g_wreg = 31; *tgt = ((cur + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2); return K_CALL;
    case 0x04: BR(c->r[RS] == c->r[RT]); *tgt = cur + 8; return K_NT;
    case 0x05: BR(c->r[RS] != c->r[RT]); *tgt = cur + 8; return K_NT;
    case 0x06: BR((int32_t)c->r[RS] <= 0); *tgt = cur + 8; return K_NT;
    case 0x07: BR((int32_t)c->r[RS] > 0); *tgt = cur + 8; return K_NT;
    case 0x08: { uint32_t a = c->r[RS], r = a + SIMM;   /* ADDI: overflow trap, rt unchanged */
                 if ((~(a ^ SIMM) & (a ^ r)) >> 31) EXC(EXC_OV, 0);
                 SET(RT, r); } return K_NONE;
    case 0x09: SET(RT, c->r[RS] + SIMM); return K_NONE;
    case 0x0A: SET(RT, (int32_t)c->r[RS] < (int32_t)SIMM); return K_NONE;
    case 0x0B: SET(RT, c->r[RS] < SIMM); return K_NONE;
    case 0x0C: SET(RT, c->r[RS] & IMM); return K_NONE;
    case 0x0D: SET(RT, c->r[RS] | IMM); return K_NONE;
    case 0x0E: SET(RT, c->r[RS] ^ IMM); return K_NONE;
    case 0x0F: SET(RT, IMM << 16); return K_NONE;
    case 0x10:
        COP_CHECK(0);
        if (RS == 0) LDSET(RT, cop0_read(c, RD));
        else if (RS == 4) cop0_write(c, RD, c->r[RT]);
        else if (RS == 0x10 && (w & 63) == 0x10) op_rfe(c);
        else if (!(RS & 0x10)) EXC(EXC_RI, 0);
        /* other COP0 commands (e.g. 43E00000h) do nothing on the console:
         * no exception (ps1-tests cpu/cop) */
        /* entering user mode: the next fetch is checked (code in KSEG0/1
         * cannot run there); in a delay slot the jump checks it anyway */
        if ((c->cop0[12] & 2) && !g_in_delay && (RS == 4 || RS == 0x10)) { *tgt = cur + 4; return K_EXC; }
        return K_NONE;
    case 0x11: case 0x13:   /* COP1/COP3: no coprocessor is connected */
        COP_CHECK((w >> 26) & 3);
        return K_NONE;
    case 0x12:
        COP_CHECK(2);
        if (g_timing_cop) {   /* MFC2, CFC2 and commands wait for the GTE (coptime.h) */
            if (RS & 0x10) ct_gte_cmd(c, w); else if (RS == 0 || RS == 2) ct_gte_read(c);
        }
        if (RS == 0) LDSET(RT, gte_read_data(RD));
        else if (RS == 2) LDSET(RT, gte_read_ctrl(RD));
        else if (RS == 4) gte_write_data(RD, c->r[RT]);
        else if (RS == 6) gte_write_ctrl(RD, c->r[RT]);
        else if (RS & 0x10) gte_command(w & 0x1FFFFFF);
        else EXC(EXC_RI, 0);
        return K_NONE;
    case 0x20: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 0, 0); uint32_t v = (uint32_t)(int8_t)mem_r8(a); MT_LD(1); LDSET(RT, v); } return K_NONE;
    case 0x21: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 1, 0); uint32_t v = (uint32_t)(int16_t)mem_r16(a); MT_LD(2); LDSET(RT, v); } return K_NONE;
    case 0x22: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 0, 0); LDSET(RT, op_lwl(LDBASE(RT), a)); MT_LD((a & 3) + 1); } return K_NONE;
    case 0x23: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 3, 0); uint32_t v = mem_r32(a); MT_LD(4); LDSET(RT, v); } return K_NONE;
    case 0x24: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 0, 0); uint32_t v = mem_r8(a); MT_LD(1); LDSET(RT, v); } return K_NONE;
    case 0x25: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 1, 0); uint32_t v = mem_r16(a); MT_LD(2); LDSET(RT, v); } return K_NONE;
    case 0x26: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 0, 0); LDSET(RT, op_lwr(LDBASE(RT), a)); MT_LD(4 - (a & 3)); } return K_NONE;
    case 0x28: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 0, 1); WSTORE(a, c->r[RT] & 0xFF); mem_w8(a, c->r[RT]); MT_ST(1); } return K_NONE;
    case 0x29: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 1, 1); WSTORE(a, c->r[RT] & 0xFFFF); mem_w16(a, c->r[RT]); MT_ST(2); } return K_NONE;
    case 0x2A: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 0, 1); WSTORE(a, c->r[RT]); op_swl(c->r[RT], a); MT_ST((a & 3) + 1); } return K_NONE;
    case 0x2B: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 3, 1); WSTORE(a, c->r[RT]); mem_w32(a, c->r[RT]); MT_ST(4); } return K_NONE;
    case 0x2E: { uint32_t a = c->r[RS] + SIMM; MCHK(a, 0, 1); WSTORE(a, c->r[RT]); op_swr(c->r[RT], a); MT_ST(4 - (a & 3)); } return K_NONE;
    case 0x30: case 0x31: case 0x33: case 0x38: case 0x39: case 0x3B:   /* LWC/SWC 0, 1, 3: no effect */
        /* LWC0/SWC0 need SR.CU0 even in kernel mode (ps1-tests cpu/cop) */
        if (!((c->cop0[12] >> (28 + ((w >> 26) & 3))) & 1) && raise_exc(c, cur, EXC_CPU, (w >> 26) & 3, w, 0, tgt) == K_EXC)
            return K_EXC;
        return K_NONE;
    case 0x32: { COP_CHECK(2); uint32_t a = c->r[RS] + SIMM; MCHK(a, 3, 0); gte_write_data(RT, mem_r32(a)); MT_LD(4); } return K_NONE;
    case 0x3A: { COP_CHECK(2); uint32_t a = c->r[RS] + SIMM; MCHK(a, 3, 1); if (g_timing_cop) ct_gte_read(c); WSTORE(a, gte_read_data(RT)); mem_w32(a, gte_read_data(RT)); MT_ST(4); } return K_NONE;
    default: EXC(EXC_RI, 0);
    }
    return K_NONE;
}
static int exec_one(CPU *c, uint32_t cur, uint32_t w, uint32_t *tgt) { return exec_body(c, cur, w, tgt, 0); }
static int exec_one_timed(CPU *c, uint32_t cur, uint32_t w, uint32_t *tgt) { return exec_body(c, cur, w, tgt, 1); }

/* Runs guest code from RAM until it returns to the caller's return address.
 * Used for code the static recompiler did not see (overlays loaded from the
 * disc, computed jumps). Calls into recompiled code are made natively. */
static void interp_call(CPU *c, uint32_t pc) { interp_run(c, pc, c->r[31]); }

/* Instruction fetch from the scratchpad (a data cache) or the I/O ports is a
 * bus error (IBE). The ps1-tests results recorded on a console (cpu/code-in-io)
 * show two exceptions: code in the DMA registers (1F801080h-1F8010FFh) and
 * in the SPU registers (1F801C00h-1F801FFFh) runs. Checked when the
 * interpreter jumps (see interp_run). */
#define FETCH_IBE(pc) ((((pc) & 0x1FFFFFFFu) - 0x1F800000u) < 0x4000u && fetch_faults(pc))
static int fetch_faults(uint32_t pc) {
    uint32_t p = pc & 0x1FFFFFFFu;
    return !((p - 0x1F801080u) < 0x80u || (p - 0x1F801C00u) < 0x400u);
}
/* The exception a fetch from pc raises, or 0: a jump to a misaligned
 * address, or (in user mode) into KSEG0-2, completes with its delay slot and
 * the fetch at the target is an address error (AdEL, EPC = BadVaddr = the
 * target; psx-spx "CPU Jump Opcodes"); a fetch from KUSEG above 512 MB, from
 * KSEG2 or from the scratchpad and most I/O ports is a bus error (IBE). */
static int fetch_fault(const CPU *c, uint32_t pc) {
    if ((pc & 3) || ((pc >> 31) && (c->cop0[12] & 2))) return EXC_ADEL;
    if (((0xCEu >> (pc >> 29)) & 1) || FETCH_IBE(pc)) return EXC_IBE;
    return 0;
}
static int fetch_error(CPU *c, uint32_t pc, int code, uint32_t *tgt) {
    ADD_CYC(c, 1);
    ld_flush(c);
    return raise_exc(c, pc, code, 0, 0, pc, tgt);
}

/* With a program counter breakpoint armed the interpreter comes here before
 * every instruction: hardware events when due, then the breakpoint. Returns
 * where to go on (the debug vector) when it stops the instruction at pc, else 0. */
static __declspec(noinline) uint32_t bp_event(CPU *c, uint32_t pc) {
    uint32_t t = 0;
    if (sched_due(c)) { g_event_pc = pc; ld_flush(c); run_events(c); }
    if (!g_bp_pc || !bp_pc_trap(c, pc)) return 0;
    ld_flush(c);
    raise_exc(c, pc, EXC_DBG, 0, 0, 0, &t);
    return t;
}

/* [timing] cpu: a fetch from cached code; a line with all four words in
 * the cache needs no call. Returns where the next check is due. */
static FORCEINLINE uint32_t ic_fetch(CPU *c, uint32_t pc) {
    uint32_t p = pc & 0x1FFFFFFF, line = (p >> 4) & 255;
    if (g_ic_valid[line] == 15 && g_ic_tag[line] == (p >> 12)) return (pc | 15) + 1;
    return mt_ifetch(c, pc);
}

/* Runs guest code from pc until a jump to `ret` with the stack at or above
 * where it was (the end of the function being run). */
static void interp_run(CPU *c, uint32_t pc, uint32_t ret) {
    const uint32_t sp0 = c->r[29];
    int uncached = 0;   /* [timing] memory: code fetched past the instruction cache (KSEG1 or cache off) */
    uint32_t ic_next = 1;   /* [timing] cpu: next fetch address to check in the instruction cache
                               (1: none; straight-line code needs a check only where the
                               cached run of words ends) */
    uint32_t p = pc & 0x1FFFFFFF;
    if (p < 0x200000 && !g_interp_seen[p >> 2]) {
        g_interp_seen[p >> 2] = 1;
        LOG("interp: enter %08X (ra=%08X)%s", pc, ret, g_entry_is_jump ? " by jump" : "");
        if (!g_entry_is_jump) note_discovered(pc);
    }
    g_entry_is_jump = 0;
    goto fetch_check;
    for (;;) {
        if (c->cyc >= c->evt) {
            if (!g_bp_pc) { g_event_pc = pc; ld_flush(c); run_events(c); }
            else {   /* an armed program counter breakpoint holds evt at 0 (sched_recalc) */
                uint32_t bt = bp_event(c, pc);
                if (bt) {
                    pc = bt;
                    if (pc == ret && c->r[29] >= sp0) { ld_flush(c); return; }
                    goto fetch_check;
                }
            }
            if (ic_next != 1) ic_next = pc;   /* an interrupt handler may have run */
        }
        g_interp_insns++;
        uint32_t tgt = 0, t2 = 0;
        if (uncached) mt_fetch(c, pc);
        else if (pc == ic_next) ic_next = ic_fetch(c, pc);
        int k = step(c, pc, mem_r32(pc), &tgt);
        if (k == K_NONE) { pc += 4; continue; }
        if (k != K_EXC) {
            g_in_delay = 1;   /* delay slot */
            g_delay_taken = k != K_NT; g_delay_tgt = tgt;
            if (k == K_NT) k = K_JUMP;
            if (uncached) mt_fetch(c, pc + 4);
            else if (pc + 4 == ic_next) ic_next = ic_fetch(c, pc + 4);
            if (g_bp_pc && bp_pc_trap(c, pc + 4)) { ld_flush(c); raise_exc(c, pc + 4, EXC_DBG, 0, 0, 0, &t2); k = K_EXC; tgt = t2; }
            else if (step(c, pc + 4, mem_r32(pc + 4), &t2) == K_EXC) { k = K_EXC; tgt = t2; }
            g_in_delay = 0;
        }
        if (k == K_EXC) {   /* continue where the exception handler returned to */
            pc = tgt;
            if (pc == ret && c->r[29] >= sp0) { ld_flush(c); return; }
            goto fetch_check;
        }
        trace_xfer(k == K_CALL ? 'c' : (k == K_JR ? 'r' : 'j'), pc, tgt);
        uint32_t tp = tgt & 0x1FFFFFFF;
        int bios = bios_entry(tp);
        if (k == K_CALL) {
            uint32_t link = pc + 8;
            ld_flush(c);
            if (bios) {
                /* longjmp (A(14h)) changes ra: continue where it points */
                uint32_t ra0 = c->r[31];
                bios_call(c, tp);
                pc = c->r[31] != ra0 ? c->r[31] : link;
            } else { RecompFn fn = func_lookup(tgt); if (fn) fn(c); else interp_call(c, tgt); pc = link; }
        } else if (k == K_JR) {
            if (tgt == ret && c->r[29] >= sp0) { ld_flush(c); return; }
            RecompFn fn = func_lookup(tgt);
            if (bios || fn) {
                ld_flush(c);
                if (bios) bios_call(c, tp); else fn(c);
                pc = c->r[31];
                if (pc == ret && c->r[29] >= sp0) return;
            }
            else pc = tgt;   /* a load in the delay slot stays pending for the target */
        } else if (bios) {                 /* a plain jump into the BIOS: as jr */
            ld_flush(c);
            bios_call(c, tp);
            pc = c->r[31];
            if (pc == ret && c->r[29] >= sp0) return;
        } else {
            pc = tgt;
        }
    fetch_check:
        /* only where pc jumps: straight-line code cannot run from RAM into
         * the scratchpad or I/O, so the sequential path has no check */
        for (int fe; (fe = fetch_fault(c, pc)) != 0; ) {
            uint32_t et;
            fetch_error(c, pc, fe, &et);
            pc = et;
            if (pc == ret && c->r[29] >= sp0) { ld_flush(c); return; }
        }
        /* likewise, straight-line code stays in one segment */
        uncached = g_timing_mem && (g_mt_uncached || (pc >> 29) == 5);
        ic_next = g_timing_cpu && !g_mt_uncached && (pc >> 29) != 5 ? pc : 1;
    }
}
