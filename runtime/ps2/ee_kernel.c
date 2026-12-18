/* Minimal EE kernel, high-level emulated: ELF loading, threads, semaphores
 * and the handful of other syscalls that test programs make. There is no BIOS.
 * Syscall numbers are the ones in the public ps2sdk headers/stubs. */
#include <stdlib.h>
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"
#include "gs_priv.h"
#include "ps2_state.h"

#define MAX_THREADS 256
#define MAX_SEMAS 256

enum { TS_RUN = 1, TS_READY = 2, TS_WAIT = 4, TS_SUSPEND = 8, TS_DORMANT = 0x10 };
enum { WT_NONE = 0, WT_SLEEP = 1, WT_SEMA = 2 };

typedef struct Thread {
    int used, status, wait_type, wait_id;
    uint32_t func, stack, stack_size, gp, attr, option;
    int init_prio, prio, wakeups;
    int64_t seq;
    /* saved context */
    Reg128 r[32], hi, lo;
    uint64_t sa;
    uint32_t pc, npc, fpr[32], acc, fcr31;
} Thread;
typedef struct Sema {
    int used, count, max_count, init_count, attr;
    uint32_t option;
    int waiters[MAX_THREADS], nwait;
} Sema;

static Thread g_th[MAX_THREADS];
static Sema g_sema[MAX_SEMAS];
static int g_cur;               /* index of the running thread */
static int64_t g_seq;
static int g_ended, g_exit_code;
static uint32_t g_heap_start, g_heap_end, g_stack_base;
static uint32_t g_root_stub;    /* address of the ExitThread stub (thread return address) */
static uint32_t g_main_gp;
static int g_dispatch_off;
#define MAX_ARGS 16
static char g_args[MAX_ARGS][256];   /* argv of the program (from the disc's SYSTEM.CNF, or ExecPS2/LoadExecPS2) */
static int g_argc;
static uint32_t g_usys[512];    /* SetSyscall: guest code that handles a syscall number (0: the kernel's own) */
/* OSD configuration word (ps2sdk osd_config.h ConfigParam): version 1 (bits 13-15); a Japanese console has language 0
 * (Japanese) and japLanguage (bit 4) 0, any other English (1, bits 16-20) with japLanguage 1 ("non-japanese");
 * everything else default (4:3, RGB, no time zone offset) */
static uint32_t osd_default(void) { return ps2_region() == 'J' ? 0x00002000u : 0x00012010u; }
static uint32_t g_osd = 0x00012010u;
static uint32_t g_vsync_f1, g_vsync_f2;   /* SetVSyncFlag: addresses of the flag and the field/time word */

#define STUB_ADDR 0x80001000u

void ee_kernel_set_args(const char *arg0) { snprintf(g_args[0], sizeof g_args[0], "%s", arg0); g_argc = 1; }
int ee_kernel_ended(void) { return g_ended; }
void ee_kernel_exit(int code) { g_ended = 1; g_exit_code = code; g_ee.halted = 1; }
int ee_kernel_tick(void) { return g_ended; }

/* ----------------------------------------------------------------- ELF */
uint32_t ee_kernel_load_elf(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { LOG("ee: cannot open %s", path); return 0; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 52 || size > (64 << 20)) { fclose(f); LOG("ee: bad ELF size"); return 0; }
    uint8_t *d = malloc((size_t)size);
    if (!d || fread(d, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(d); return 0; }
    fclose(f);
    uint32_t entry = ee_kernel_load_elf_mem(d, (uint32_t)size);
    free(d);
    return entry;
}

uint32_t ee_kernel_load_elf_mem(const uint8_t *d, uint32_t size) {
    uint32_t entry = 0;
    uint16_t machine, phnum, phentsize;
    if (size < 52) return 0;
    uint32_t phoff;
    memcpy(&machine, d + 18, 2); memcpy(&entry, d + 24, 4); memcpy(&phoff, d + 28, 4);
    memcpy(&phentsize, d + 42, 2); memcpy(&phnum, d + 44, 2);
    if (memcmp(d, "\x7F" "ELF", 4) || d[4] != 1 || d[5] != 1 || machine != 8) {
        LOG("ee: not a 32-bit little-endian MIPS ELF"); return 0;
    }
    g_heap_start = 0;
    for (int i = 0; i < phnum; i++) {
        const uint8_t *ph = d + phoff + (size_t)i * phentsize;
        if (phoff + (size_t)(i + 1) * phentsize > (size_t)size) break;
        uint32_t type, off, va, filesz, memsz;
        memcpy(&type, ph, 4); memcpy(&off, ph + 4, 4); memcpy(&va, ph + 8, 4);
        memcpy(&filesz, ph + 16, 4); memcpy(&memsz, ph + 20, 4);
        if (type != 1) continue;
        uint8_t *dst = ee_ptr(va, memsz);
        if (!dst || (uint64_t)off + filesz > (uint64_t)size) { LOG("ee: segment %08X+%X does not fit", va, memsz); continue; }
        memcpy(dst, d + off, filesz);
        memset(dst + filesz, 0, memsz - filesz);
        if (va + memsz > g_heap_start) g_heap_start = va + memsz;
        LOG("ee: segment %08X, %X bytes (%X in file)", va, memsz, filesz);
    }
    return entry;
}

/* ------------------------------------------------------------- threads */
static void ctx_save(Thread *t) {
    memcpy(t->r, g_ee.r, sizeof t->r); t->hi = g_ee.hi; t->lo = g_ee.lo; t->sa = g_ee.sa;
    t->pc = g_ee.pc; t->npc = g_ee.npc;
    memcpy(t->fpr, g_ee.fpr, sizeof t->fpr); t->acc = g_ee.acc; t->fcr31 = g_ee.fcr31;
}
static void ctx_load(Thread *t) {
    memcpy(g_ee.r, t->r, sizeof t->r); g_ee.hi = t->hi; g_ee.lo = t->lo; g_ee.sa = t->sa;
    g_ee.pc = t->pc; g_ee.npc = t->npc; g_ee.branch_next = 0;
    memcpy(g_ee.fpr, t->fpr, sizeof t->fpr); g_ee.acc = t->acc; g_ee.fcr31 = t->fcr31;
}
static Thread *thread_by_id(int id) {
    if (id == 0) return &g_th[g_cur];
    if (id < 0 || id >= MAX_THREADS || !g_th[id].used) return NULL;
    return &g_th[id];
}
static int is_ready(const Thread *t) { return t->used && t->status == TS_READY; }
static void make_ready(Thread *t) { t->status = TS_READY; t->seq = ++g_seq; }

/* ---- INTC handlers (VBLANK etc.): lists per cause, run by intc_dispatch */
#define MAX_HANDLERS 32
typedef struct IntcHandler { int id; uint32_t func, arg; int v2; } IntcHandler;
static IntcHandler g_ih[16][MAX_HANDLERS];
static int g_ih_n[16];
static uint32_t g_ih_enabled;     /* bit per cause (EnableIntc) */
static int g_ih_next_id;
static IntcHandler g_dh[16][MAX_HANDLERS];   /* DMAC handlers, per D_STAT bit (channel 0-9, 13-15) */
static int g_dh_n[16];
static int any_handler_enabled(void) {
    for (int c = 0; c < 16; c++) if (((g_ih_enabled >> c) & 1) && g_ih_n[c]) return 1;
    for (int c = 0; c < 16; c++) if (g_dh_n[c]) return 1;
    return 0;
}

static int g_in_cb;   /* running a guest callback on behalf of "hardware": no thread switch until it returns */

/* ---- interrupt masking. The CPU takes an interrupt only while COP0 Status has IE and EIE set (EI and DI set and clear
 * EIE) and EXL and ERL are clear (MIPS III manual, ps2tek "EE COP0"); a handler or SetSyscall routine that is running
 * stands for the kernel's own code, which runs with EXL set, so nothing nests into it. A masked interrupt waits: INTC
 * causes in g_irq_wait until ee_kernel_irq_poll (called every sub-step) finds them unmasked, the DMAC by its level
 * (dmac_run asks again). Both are levels (ps2tek INTC and DMAC: INT0 while I_STAT & I_MASK, INT1 while D_STAT status &
 * mask), so one that comes up while handlers run is taken as soon as the kernel returns to an unmasked thread, before it
 * runs another instruction (irq_return). With no thread to run the kernel idles with interrupts on (assumed: its idle
 * loop must take them), whatever the last thread's EIE was. g_irq_wait is in save states. */
static uint32_t g_irq_wait;
static void irq_return(void);
static int irq_masked(void) {
    uint32_t sr = g_ee.cop0[C0_STATUS];
    if (g_in_cb) return 1;
    if (g_ee.idle) return 0;
    return (sr & 0x10001u) != 0x10001u || (sr & 6u) != 0;
}

static void resched(void) {
    if (g_in_cb) return;
    if (g_dispatch_off && g_th[g_cur].used && g_th[g_cur].status == TS_RUN) return;
    int best = -1;
    for (int i = 1; i < MAX_THREADS; i++) {
        Thread *t = &g_th[i];
        if (!(is_ready(t) || (i == g_cur && t->used && t->status == TS_RUN))) continue;
        if (best < 0 || t->prio < g_th[best].prio || (t->prio == g_th[best].prio && t->seq < g_th[best].seq)) best = i;
    }
    if (best < 0) {
        /* nothing can run: wait for an interrupt handler to wake something (see vblank_irq) */
        if (!any_handler_enabled()) {
            if (!g_ended) LOG("ee: every thread is blocked and nothing can wake one: ending (current thread %d, status %d, wait type %d)", g_cur, g_th[g_cur].status, g_th[g_cur].wait_type);
            g_ended = 1;
            g_ee.halted = 1;
        }
        g_ee.idle = 1;
        return;
    }
    g_ee.idle = 0;
    if (best == g_cur) { g_th[g_cur].status = TS_RUN; return; }
    Thread *c = &g_th[g_cur];
    if (c->used) {
        ctx_save(c);
        if (c->status == TS_RUN) c->status = TS_READY;
    }
    g_cur = best;
    g_th[best].status = TS_RUN;
    ctx_load(&g_th[best]);
}

static void sema_remove_waiter(Sema *s, int tid) {
    for (int i = 0; i < s->nwait; i++)
        if (s->waiters[i] == tid) { memmove(s->waiters + i, s->waiters + i + 1, (size_t)(s->nwait - i - 1) * sizeof(int)); s->nwait--; return; }
}

static void thread_release_wait(Thread *t, int tid) {
    if (t->status & TS_WAIT) {
        if (t->wait_type == WT_SEMA && t->wait_id > 0 && t->wait_id < MAX_SEMAS) sema_remove_waiter(&g_sema[t->wait_id], tid);
        t->wait_type = WT_NONE; t->wait_id = 0;
        t->status &= ~TS_WAIT;
        if (t->status & TS_SUSPEND) return;   /* still suspended */
        make_ready(t);
    }
}

static void ret(uint64_t v) { g_ee.r[2].d[0] = (uint64_t)(int64_t)(int32_t)v; }
static void ret_to_thread(Thread *t, uint64_t v) { t->r[2].d[0] = (uint64_t)(int64_t)(int32_t)v; }

/* Run guest code at addr(a0) to completion, as an interrupt handler would. The handler gets a stack 16-byte aligned
 * whatever the interrupted code's sp was: the EE's ABI keeps sp 16-byte aligned and compiled handlers rely on it (LQ/SQ
 * drop the low four address bits). Which stack the console's kernel gives a handler is not documented; an aligned one
 * is assumed. The test disc's SIF command handler copies each packet
 * to its stack frame with LQ/SQ and reads the command id back with LW; on a stack 8 bytes off the id read 0, an RPC end
 * was taken for user command 0 and dropped, the RPC's packet stayed allocated, the EE's card library saw its card check as still running, so
 * the game stopped checking the cards and never sent the format.
 * The DMAC, the VUs and the VIFs go on while a handler runs (they are not the CPU: ps2tek DMAC, a transfer runs on its
 * own once started): every CB_SIDE_STEP EE cycles of handler time they get those cycles, as in a sub-step of the main
 * loop (ps2_core.c). A shorter handler sees no change. The PAL fighting game's VBLANK handler starts a GIF transfer of
 * a whole movie picture and then waits in the handler for CHCR.STR to clear before it starts the next; with the DMAC
 * standing still the wait never ended, the handler was cut off every field before it cleared the flag the main thread
 * waits for, and the ending movie stayed black. */
#define CB_SIDE_STEP 500
uint32_t ee_call_guest(uint32_t addr, uint32_t a0, uint32_t a1, uint32_t a2) {
    EE saved = g_ee;
    g_ee.idle = 0;
    g_ee.r[4].d[0] = a0; g_ee.r[5].d[0] = a1; g_ee.r[6].d[0] = a2;
    g_ee.r[29].d[0] = (uint64_t)(int64_t)(int32_t)(((uint32_t)g_ee.r[29].d[0] - 0x400u) & ~15u);
    g_ee.r[31].d[0] = (uint64_t)(int64_t)(int32_t)(STUB_ADDR + 8);
    ee_set_pc(addr);
    g_in_cb++;
    uint64_t side = g_ee.cycles;
    int i;
    for (i = 0; i < 1000000 && g_ee.pc != STUB_ADDR + 8 && !g_ee.halted && !g_ended; i++) {
        ee_run_slice(1);
        if (g_ee.cycles - side >= CB_SIDE_STEP) { int c = (int)(g_ee.cycles - side); side = g_ee.cycles; dmac_run(c); vu_run(c); vif_run(c); }
    }
    if (i == 1000000) {
        static int warned;
        if (!warned) { warned = 1; LOG("ee: handler %08X did not return after 1000000 instructions (pc %08X): cut off", addr, g_ee.pc); }
    }
    g_in_cb--;
    uint64_t cycles = g_ee.cycles;
    int halted = g_ee.halted;
    uint32_t result = (uint32_t)g_ee.r[2].d[0];
    g_ee = saved;
    g_ee.cycles = cycles;
    g_ee.halted = halted;
    return result;
}

/* Run guest code that stands in for a kernel routine (SetSyscall): like a function call, but what it does to COP0
 * stays, and only v0 comes back. */
static uint32_t kernel_call(uint32_t addr, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    EE saved = g_ee;
    g_ee.idle = 0;
    g_ee.r[4].d[0] = (uint64_t)(int64_t)(int32_t)a0; g_ee.r[5].d[0] = (uint64_t)(int64_t)(int32_t)a1;
    g_ee.r[6].d[0] = (uint64_t)(int64_t)(int32_t)a2; g_ee.r[7].d[0] = (uint64_t)(int64_t)(int32_t)a3;
    g_ee.r[29].d[0] = (uint64_t)(int64_t)(int32_t)(((uint32_t)g_ee.r[29].d[0] - 0x100u) & ~15u);   /* aligned, as for ee_call_guest */
    g_ee.r[31].d[0] = (uint64_t)(int64_t)(int32_t)(STUB_ADDR + 8);
    ee_set_pc(addr);
    g_in_cb++;
    for (int i = 0; i < 1000000 && g_ee.pc != STUB_ADDR + 8 && !g_ee.halted && !g_ended; i++) ee_run_slice(1);
    g_in_cb--;
    uint32_t result = (uint32_t)g_ee.r[2].d[0];
    uint32_t cop0[32];
    memcpy(cop0, g_ee.cop0, sizeof cop0);
    uint64_t cycles = g_ee.cycles;
    int halted = g_ee.halted;
    g_ee = saved;
    memcpy(g_ee.cop0, cop0, sizeof cop0);
    g_ee.cycles = cycles; g_ee.halted = halted;
    return result;
}

/* ---- alarms: SetAlarm(ticks, handler, common); a tick is one horizontal line: about 15.7 kHz in NTSC, 9436 bus
 * cycles = 18872 EE cycles in PAL (ps2tek Timers), as the video mode set with SetGsCrt says */
#define MAX_ALARMS 64
#define ALARM_TICK (g_gs_vmode == 3 ? 18872 : 18743)
typedef struct Alarm { int used; int64_t left; uint32_t func, common, ticks; } Alarm;
static Alarm g_alarm[MAX_ALARMS];

void ee_kernel_run(int cycles) {
    if (g_ended) return;
    for (int i = 1; i < MAX_ALARMS; i++) {
        Alarm *a = &g_alarm[i];
        if (!a->used) continue;
        a->left -= cycles;
        if (a->left > 0 || irq_masked()) continue;
        a->used = 0;
        ee_call_guest(a->func, (uint32_t)i, a->ticks, a->common);
        irq_return();
    }
}

/* ---- starting a new program in place (ExecPS2, LoadExecPS2): the kernel forgets threads, semaphores, handlers and alarms */
static void kernel_exec(uint32_t entry, uint32_t gp) {
    memset(g_th, 0, sizeof g_th);
    memset(g_sema, 0, sizeof g_sema);
    memset(g_ih, 0, sizeof g_ih); memset(g_ih_n, 0, sizeof g_ih_n); g_ih_enabled = 0;
    memset(g_dh, 0, sizeof g_dh); memset(g_dh_n, 0, sizeof g_dh_n);
    memset(g_alarm, 0, sizeof g_alarm); memset(g_usys, 0, sizeof g_usys);
    g_dispatch_off = 0; g_in_cb = 0; g_irq_wait = 0; g_cur = 1; g_seq = 0; g_vsync_f1 = g_vsync_f2 = 0;
    g_th[1].used = 1; g_th[1].status = TS_RUN; g_th[1].prio = g_th[1].init_prio = 0;
    g_heap_end = 0; g_stack_base = 0x01F00000u;
    memset(g_ee.r, 0, sizeof g_ee.r);
    g_ee.r[28].d[0] = (uint64_t)(int64_t)(int32_t)gp;
    g_ee.r[29].d[0] = 0x01FFFF00u;
    g_ee.r[4].d[0] = (uint64_t)g_argc;
    g_ee.idle = 0;
    ee_set_pc(entry);
    LOG("ee: starting the program at %08X (%d argument(s))", entry, g_argc);
}

/* the guest's argv (count in argc, pointer array at argv) into the kernel's copy, before the memory is overwritten */
static void take_args(uint32_t argc, uint32_t argv) {
    g_argc = 0;
    for (uint32_t i = 0; i < argc && i < MAX_ARGS && argv; i++) {
        uint32_t p = (uint32_t)ee_rd(argv + 4 * i, 4);
        int n = 0;
        while (p && n < 255) { int c = (int)ee_rd(p + n, 1); if (!c) break; g_args[g_argc][n++] = (char)c; }
        g_args[g_argc][n] = 0;
        g_argc++;
    }
}

static void intc_dispatch(int cause) {
    if (!((g_ih_enabled >> cause) & 1)) return;
    IntcHandler list[MAX_HANDLERS];
    int n = g_ih_n[cause];
    memcpy(list, g_ih[cause], (size_t)n * sizeof list[0]);
    for (int i = 0; i < n; i++) {
        int32_t r = (int32_t)ee_call_guest(list[i].func, (uint32_t)cause, list[i].arg, 0);
        if (r < 0) break;   /* a negative result ends the chain */
    }
}

/* VBLANK start (INTC 2) and VBLANK end (INTC 3), each at its own line of the field (ps2_run; ps2tek INTC: IRQ2 VBLANK
 * start, IRQ3 VBLANK end). SetVSyncFlag's words are written at VBLANK start, the VSYNC (ps2tek: the field bit as early as
 * possible). */
static void vblank_irq(int cause) {
    if (cause == 2) {
        if (g_vsync_f1) ee_wr(g_vsync_f1, 4, 1);
        if (g_vsync_f2) ee_wr(g_vsync_f2, 8, gs_priv_rd(0x12001000u) & 0x2000);
    }
    LOGN(3, "ee: VBLANK %s handlers at EE cycle %llu", cause == 2 ? "start" : "end", (unsigned long long)g_ee.cycles);
    intc_dispatch(cause);
    irq_return();
}
static void vblank_raise(int cause) {
    if (g_ended) return;
    ee_intc_raise(1u << cause);
    if (irq_masked()) { g_irq_wait |= 1u << cause; return; }
    vblank_irq(cause);
}
void ee_kernel_vblank_start(void) { vblank_raise(2); }
void ee_kernel_vblank_end(void) { vblank_raise(3); }

/* the DMAC interrupt: each channel with D_STAT status and mask set runs its handlers, then the status bit is cleared */
void ee_kernel_dmac_irq(void) {
    if (g_ended || !((ee_io_rd(0x1000F010, 4) >> 1) & 1) || irq_masked()) return;
    uint32_t v = ee_io_rd(0x1000E010, 4), pend = v & (v >> 16) & 0xE3FFu;
    int ran = 0;
    for (int c = 0; c < 16; c++) {
        if (!((pend >> c) & 1) || !g_dh_n[c]) continue;
        IntcHandler list[MAX_HANDLERS];
        int n = g_dh_n[c];
        memcpy(list, g_dh[c], (size_t)n * sizeof list[0]);
        for (int i = 0; i < n; i++) {
            int32_t r = (int32_t)ee_call_guest(list[i].func, (uint32_t)c, list[i].arg, 0);
            if (r < 0) break;
        }
        ee_io_wr(0x1000E010, 4, 1u << c);
        ran = 1;
    }
    if (ran) { v = ee_io_rd(0x1000E010, 4); if (!(v & (v >> 16) & 0xE3FFu)) ee_io_wr(0x1000F000, 4, 1u << 1); }
    irq_return();
}

int ee_kernel_dmac_handled(uint32_t pend) {
    for (int c = 0; c < 16; c++) if (((pend >> c) & 1) && g_dh_n[c]) return 1;
    return 0;
}

/* INTC 12 (timer 3) belongs to the kernel's alarms. A program can replace the kernel's handler for it with
 * SetSyscall(0x12C, handler): ps2sdk's InitAlarm does (ee/kernel/src/alarm.c, srcfile/src/alarm.c). The handler runs
 * like any interrupt handler; it calls each due alarm's callback in user mode by an ERET to a dispatcher that ends with
 * syscall -8, ResumeIntrDispatch, which the same patch installs and which jumps back into the handler (see ee_syscall). */
static int g_in_t3;   /* running the replaced timer 3 handler */
static void alarm_irq(void) {
    LOGN(2, "ee: timer 3 interrupt: alarm handler %08X", g_usys[0x12C]);
    g_in_t3++;
    ee_call_guest(g_usys[0x12C], 12, 0, 0);
    g_in_t3--;
    ee_io_wr(0x1000F000, 4, 1u << 12);
    irq_return();
}

/* an INTC source other than VBLANK (the timers) fired */
void ee_kernel_intc_irq(int cause) {
    if (g_ended || cause < 0 || cause > 15) return;
    int t3 = cause == 12 && g_usys[0x12C];
    if (!t3 && (!g_ih_n[cause] || !((g_ih_enabled >> cause) & 1))) return;
    if (irq_masked()) { g_irq_wait |= 1u << cause; return; }
    if (t3) { alarm_irq(); return; }
    intc_dispatch(cause);
    ee_io_wr(0x1000F000, 4, 1u << cause);
    irq_return();
}

/* the DMAC line is up for a channel that has a handler (INTC 1 unmasked, D_STAT status & mask) */
static int dmac_line(void) {
    uint32_t v = ee_io_rd(0x1000E010, 4);
    return ((ee_io_rd(0x1000F010, 4) >> 1) & 1) && ee_kernel_dmac_handled(v & (v >> 16) & 0xE3FFu);
}

/* interrupts that waited while masked, in cause order (assumed: the order the kernel serves them in is not documented);
 * with dmac, the DMAC line too, in its place as cause 1 */
static void deliver_waiting(int dmac) {
    uint32_t w = g_irq_wait;
    g_irq_wait = 0;
    for (int c = 0; c < 16; c++) {
        if (c == 1 && dmac && dmac_line()) { ee_kernel_dmac_irq(); continue; }
        if (!((w >> c) & 1)) continue;
        if (c == 2 || c == 3) vblank_irq(c);
        else ee_kernel_intc_irq(c);
    }
}
void ee_kernel_irq_poll(void) {
    if (!g_irq_wait || g_ended || irq_masked()) return;
    deliver_waiting(0);
}

/* The end of the kernel's interrupt code: back to the thread (an ERET). An interrupt that came up while the handlers ran
 * (EXL set), such as a DMA a handler started that is already over, keeps its line up and is taken at once if the thread
 * takes interrupts, before it runs another instruction. Waiting for the next sub-step instead let the PAL disc's thread
 * reach a DI section that clears the VIF1 and GIF D_STAT bits before it starts its next batch: the last VIF1 interrupt
 * of the batch was cleared unserved, the batch was never marked done and the attract demo stayed black. */
static int g_irq_ret;   /* irq_return is delivering: a return nested in it leaves the rest to it */
static void irq_return(void) {
    g_in_cb = 0;
    resched();
    if (g_irq_ret) return;
    g_irq_ret = 1;
    for (int pass = 0; pass < 16 && !g_ended && !irq_masked(); pass++) {
        gs_priv_irq();
        if (!g_irq_wait && !dmac_line()) break;
        deliver_waiting(1);
    }
    g_irq_ret = 0;
}

int ee_kernel_signal_sema(int id) {
    if (id <= 0 || id >= MAX_SEMAS || !g_sema[id].used) return -1;
    Sema *s = &g_sema[id];
    if (s->nwait) {
        int tid = s->waiters[0];
        memmove(s->waiters, s->waiters + 1, (size_t)(s->nwait - 1) * sizeof(int));
        s->nwait--;
        Thread *t = &g_th[tid];
        t->wait_type = WT_NONE; t->wait_id = 0; t->status &= ~TS_WAIT;
        ret_to_thread(t, id);
        if (!(t->status & TS_SUSPEND)) make_ready(t);
    } else if (s->count >= s->max_count) return -1;
    else s->count++;
    return id;
}

/* ---------------------------------------------------------- syscalls */
static int sema_new(void) { for (int i = 1; i < MAX_SEMAS; i++) if (!g_sema[i].used) return i; return -1; }

int ee_syscall(void) {
    int n = (int)(int32_t)g_ee.r[3].d[0];
    int neg = n < 0;
    if (neg) n = -n;
    uint32_t a0 = (uint32_t)g_ee.r[4].d[0], a1 = (uint32_t)g_ee.r[5].d[0], a2 = (uint32_t)g_ee.r[6].d[0], a3 = (uint32_t)g_ee.r[7].d[0];
    uint32_t t0 = (uint32_t)g_ee.r[8].d[0];
    (void)t0;
    Thread *cur = &g_th[g_cur];
    static uint8_t warned[256];
    /* a thread that suspended itself with nothing else to run carries on once the kernel next gets to reschedule */
    if (cur->status == TS_SUSPEND && n != 0x30 && n != 0x31 && n != 0x2F) cur->status = TS_RUN;
    LOGN(2, "ee: syscall %#x (%X %X %X) in thread %d, ra %08X", n, a0, a1, a2, g_cur, (uint32_t)g_ee.r[31].d[0]);

    /* ResumeIntrDispatch (syscall 8) from an alarm callback: the patch's routine restores the handler's ra and sp and
     * returns into it, so it is jumped to, not called */
    if (n == 8 && g_in_t3 && g_usys[8]) { ee_set_pc(g_usys[8]); return 1; }
    if (n < 512 && g_usys[n]) { ret(kernel_call(g_usys[n], a0, a1, a2, a3)); return 1; }

    switch (n) {
    case 0x06: case 0x07: {   /* LoadExecPS2(file, argc, argv) / ExecPS2(entry, gp, argc, argv) */
        if (n == 0x07) { take_args(a2, a3); kernel_exec(a0, a1); return 1; }
        char name[256];
        uint32_t lsn, size;
        int k = 0;
        while (k < 255) { int c = (int)ee_rd(a0 + k, 1); if (!c) break; name[k++] = (char)c; }
        name[k] = 0;
        take_args(a1, a2);
        if (!g_argc) { snprintf(g_args[0], sizeof g_args[0], "%s", name); g_argc = 1; }
        if (!ps2_disc_find(name, &lsn, &size) || size < 52 || size > (32u << 20)) { LOG("ee: LoadExecPS2 %s: not on the disc", name); ret(-1); return 1; }
        uint8_t *elf = malloc((size + 2047) / 2048 * 2048);
        uint32_t entry = 0;
        if (elf && ps2_disc_read(lsn, (int)((size + 2047) / 2048), elf)) entry = ee_kernel_load_elf_mem(elf, size);
        free(elf);
        if (!entry) { ret(-1); return 1; }
        LOG("ee: LoadExecPS2 %s", name);
        kernel_exec(entry, 0);
        return 1;
    }
    case 0x02: gs_set_crt((int)(a0 & 1), (int)a1, (int)(a2 & 1)); ret(0); return 1;   /* SetGsCrt(interlaced, mode, frame) */
    case 0x04: LOG("ee: Exit(%d)", (int)a0); ee_kernel_exit((int)a0); return 1;
    case 0x3C: {   /* SetupThread(gp, stack, stack_size, args, root) */
        g_main_gp = a0;
        if (!cur->used) {
            memset(cur, 0, sizeof *cur);
            g_cur = 1;
            cur = &g_th[1];
            cur->used = 1; cur->status = TS_RUN; cur->prio = cur->init_prio = 0;
            g_th[0].used = 0;
        }
        uint32_t stack = a1, size = a2;
        if (stack == 0xFFFFFFFFu) { stack = 0x02000000u - 0x20000u; size = 0x1F000u; }   /* default: top of RAM */
        g_stack_base = stack;
        /* the argument block the program's start-up code gave: argc, argv[16], then the strings (the kernel fills it in) */
        if (a3 && ee_ptr(a3, 0x144)) {
            uint32_t at = a3 + 0x44;
            ee_wr(a3, 4, (uint32_t)g_argc);
            for (int k = 0; k < g_argc; k++) {
                int len = (int)strlen(g_args[k]) + 1;
                if (at + len > a3 + 0x144) { ee_wr(a3, 4, (uint32_t)k); break; }
                ee_wr(a3 + 4 + 4 * k, 4, at);
                for (int i = 0; i < len; i++) ee_wr(at + i, 1, (uint8_t)g_args[k][i]);
                at += len;
            }
        }
        cur->gp = a0; cur->stack = stack; cur->stack_size = size;
        ret(stack + size - 0x10);
        return 1;
    }
    case 0x3D:     /* SetupHeap(heap_start, heap_size) */
        g_heap_start = a0 ? a0 : g_heap_start;
        g_heap_end = (a1 == 0xFFFFFFFFu) ? g_stack_base : a0 + a1;
        ret(g_heap_start);
        return 1;
    case 0x3E: ret(g_heap_end); return 1;   /* EndOfHeap */
    case 0x64: ret(0); return 1;            /* FlushCache */
    case 0x20: {   /* CreateThread(ee_thread_t *) */
        int id = -1;
        for (int i = 2; i < MAX_THREADS; i++) if (!g_th[i].used) { id = i; break; }
        if (id < 0) { ret(-1); return 1; }
        Thread *t = &g_th[id];
        memset(t, 0, sizeof *t);
        t->used = 1; t->status = TS_DORMANT;
        t->func = (uint32_t)ee_rd(a0 + 4, 4); t->stack = (uint32_t)ee_rd(a0 + 8, 4);
        t->stack_size = (uint32_t)ee_rd(a0 + 12, 4); t->gp = (uint32_t)ee_rd(a0 + 16, 4);
        t->init_prio = t->prio = (int)(int32_t)ee_rd(a0 + 20, 4);
        t->attr = (uint32_t)ee_rd(a0 + 28, 4); t->option = (uint32_t)ee_rd(a0 + 32, 4);
        LOG("ee: CreateThread -> %d (func %08X stack %08X+%X prio %d)", id, t->func, t->stack, t->stack_size, t->init_prio);
        ret(id);
        return 1;
    }
    case 0x21: {   /* DeleteThread */
        Thread *t = thread_by_id((int)a0);
        if (!t || t == cur || a0 == 0 || t->status != TS_DORMANT) { ret(-1); return 1; }
        t->used = 0;
        ret((int)a0);
        return 1;
    }
    case 0x22: {   /* StartThread(id, arg) */
        Thread *t = thread_by_id((int)a0);
        if (!t || a0 == 0 || t->status != TS_DORMANT) { ret(-1); return 1; }
        memset(t->r, 0, sizeof t->r);
        t->hi = t->lo = (Reg128){ 0 };
        t->r[4].d[0] = a1;
        t->r[29].d[0] = (uint64_t)(int64_t)(int32_t)(t->stack + t->stack_size - 0x10);
        t->r[28].d[0] = (uint64_t)(int64_t)(int32_t)(t->gp ? t->gp : g_main_gp);
        t->r[31].d[0] = (uint64_t)(int64_t)(int32_t)STUB_ADDR;
        t->pc = t->func; t->npc = t->func + 4;
        t->prio = t->init_prio; t->wakeups = 0;
        t->fcr31 = 0x01000001u;
        make_ready(t);
        ret((int)a0);
        resched();
        return 1;
    }
    case 0x23: case 0x24: {   /* ExitThread, ExitDeleteThread */
        cur->status = TS_DORMANT;
        cur->prio = cur->init_prio;
        if (n == 0x24) cur->used = 0;
        ret(0);
        if (!cur->used) { /* its context is gone; make resched not save it */ }
        {
            int old = g_cur;
            resched();
            if (g_cur == old && g_ended) return 1;
        }
        return 1;
    }
    case 0x25: case 0x26: {   /* TerminateThread */
        Thread *t = thread_by_id((int)a0);
        if (!t || a0 == 0 || t == cur || t->status == TS_DORMANT) { ret(-1); return 1; }
        thread_release_wait(t, (int)a0);
        t->status = TS_DORMANT; t->prio = t->init_prio; t->wakeups = 0;
        ret((int)a0);
        return 1;
    }
    case 0x27: g_dispatch_off = 1; ret(0); return 1;
    case 0x28: g_dispatch_off = 0; ret(0); resched(); return 1;
    case 0x29: case 0x2A: {   /* ChangeThreadPriority(id, prio) */
        Thread *t = thread_by_id((int)a0);
        if (!t || t->status == TS_DORMANT || (int32_t)a1 < 0 || (int32_t)a1 > 127) { ret(-1); return 1; }
        int old = t->prio;
        t->prio = (int)a1;
        if (t->status == TS_READY) t->seq = ++g_seq;
        ret(old);
        resched();
        return 1;
    }
    case 0x2B: case 0x2C: {   /* RotateThreadReadyQueue(prio) */
        for (int i = 1; i < MAX_THREADS; i++) {
            Thread *t = &g_th[i];
            if (t->used && t->prio == (int)a0 && (t->status == TS_READY || t->status == TS_RUN)) { t->seq = ++g_seq; }
        }
        ret((int)a0);
        resched();
        return 1;
    }
    case 0x2D: case 0x2E: {   /* ReleaseWaitThread */
        Thread *t = thread_by_id((int)a0);
        if (!t || a0 == 0 || t == cur || !(t->status & TS_WAIT)) { ret(-1); return 1; }
        thread_release_wait(t, (int)a0);
        ret_to_thread(t, -1);
        ret((int)a0);
        resched();
        return 1;
    }
    case 0x2F: ret(g_cur); return 1;   /* GetThreadId */
    case 0x30: case 0x31: {            /* ReferThreadStatus(id, ee_thread_status_t *) */
        Thread *t = thread_by_id((int)a0);
        if (!t) { ret(-1); return 1; }
        int st = t->status;
        if (a1) {
            ee_wr(a1 + 0, 4, (uint32_t)st); ee_wr(a1 + 4, 4, t->func); ee_wr(a1 + 8, 4, t->stack);
            ee_wr(a1 + 12, 4, t->stack_size); ee_wr(a1 + 16, 4, t->gp);
            ee_wr(a1 + 20, 4, (uint32_t)t->init_prio); ee_wr(a1 + 24, 4, (uint32_t)t->prio);
            ee_wr(a1 + 28, 4, t->attr); ee_wr(a1 + 32, 4, t->option);
            ee_wr(a1 + 36, 4, (uint32_t)t->wait_type); ee_wr(a1 + 40, 4, (uint32_t)t->wait_id);
            ee_wr(a1 + 44, 4, (uint32_t)t->wakeups);
        }
        ret(st);
        return 1;
    }
    case 0x32: {   /* SleepThread */
        if (cur->wakeups > 0) { cur->wakeups--; ret(g_cur); return 1; }
        cur->status = TS_WAIT; cur->wait_type = WT_SLEEP; cur->wait_id = 0;
        ret(g_cur);
        resched();
        return 1;
    }
    case 0x33: case 0x34: {   /* WakeupThread */
        Thread *t = thread_by_id((int)a0);
        if (!t || t == cur) { ret(-1); return 1; }
        if (t->status == TS_DORMANT) { ret(-1); return 1; }
        if ((t->status & TS_WAIT) && t->wait_type == WT_SLEEP) { thread_release_wait(t, (int)a0); ret_to_thread(t, (int)a0); }
        else t->wakeups++;
        ret((int)a0);
        resched();
        return 1;
    }
    case 0x35: case 0x36: {   /* CancelWakeupThread */
        Thread *t = thread_by_id((int)a0);
        if (!t) { ret(-1); return 1; }
        int w = t->wakeups; t->wakeups = 0;
        ret(w);
        return 1;
    }
    case 0x37: case 0x38: {   /* SuspendThread */
        Thread *t = thread_by_id((int)a0);
        if (!t || t->status == TS_DORMANT || (t->status & TS_SUSPEND)) { ret(-1); return 1; }
        t->status |= TS_SUSPEND;
        t->status &= ~(TS_READY | TS_RUN);
        ret((int)a0);
        if (t == cur) {   /* suspending itself: another thread runs; with none, it simply carries on, still marked suspended */
            int old = g_cur;
            resched();
            if (g_cur == old) g_ee.idle = 0;
        }
        return 1;
    }
    case 0x39: case 0x3A: {   /* ResumeThread */
        Thread *t = thread_by_id((int)a0);
        if (!t || t == cur || !(t->status & TS_SUSPEND)) { ret(-1); return 1; }
        t->status &= ~TS_SUSPEND;
        if (!(t->status & TS_WAIT)) make_ready(t);
        ret((int)a0);
        resched();
        return 1;
    }
    case 0x40: {   /* CreateSema(ee_sema_t *): count, max_count, init_count, wait_threads, attr, option */
        int id = sema_new();
        if (id < 0) { ret(-1); return 1; }
        Sema *s = &g_sema[id];
        memset(s, 0, sizeof *s);
        s->used = 1;
        s->max_count = (int)(int32_t)ee_rd(a0 + 4, 4);
        s->init_count = (int)(int32_t)ee_rd(a0 + 8, 4);
        s->attr = (int)ee_rd(a0 + 16, 4); s->option = (uint32_t)ee_rd(a0 + 20, 4);
        s->count = s->init_count;
        ret(id);
        return 1;
    }
    case 0x41: {   /* DeleteSema */
        if ((int)a0 <= 0 || (int)a0 >= MAX_SEMAS || !g_sema[a0].used) { ret(-1); return 1; }
        Sema *s = &g_sema[a0];
        for (int i = 0; i < s->nwait; i++) {
            Thread *t = &g_th[s->waiters[i]];
            t->wait_type = WT_NONE; t->status &= ~TS_WAIT;
            ret_to_thread(t, -1);
            if (!(t->status & TS_SUSPEND)) make_ready(t);
        }
        s->used = 0;
        ret((int)a0);
        resched();
        return 1;
    }
    case 0x42: case 0x43: {   /* SignalSema */
        int r = ee_kernel_signal_sema((int)a0);
        ret(r);
        if (r >= 0) resched();
        return 1;
    }
    case 0x44: {   /* WaitSema */
        if ((int)a0 <= 0 || (int)a0 >= MAX_SEMAS || !g_sema[a0].used) { ret(-1); return 1; }
        Sema *s = &g_sema[a0];
        if (s->count > 0) { s->count--; ret((int)a0); return 1; }
        cur->status = TS_WAIT; cur->wait_type = WT_SEMA; cur->wait_id = (int)a0;
        s->waiters[s->nwait++] = g_cur;
        ret((int)a0);
        resched();
        return 1;
    }
    case 0x45: case 0x46: {   /* PollSema */
        if ((int)a0 <= 0 || (int)a0 >= MAX_SEMAS || !g_sema[a0].used) { ret(-1); return 1; }
        Sema *s = &g_sema[a0];
        if (s->count > 0) { s->count--; ret((int)a0); } else ret(-1);
        return 1;
    }
    case 0x47: case 0x48: {   /* ReferSemaStatus */
        if ((int)a0 <= 0 || (int)a0 >= MAX_SEMAS || !g_sema[a0].used) { ret(-1); return 1; }
        Sema *s = &g_sema[a0];
        if (a1) {
            ee_wr(a1, 4, (uint32_t)s->count); ee_wr(a1 + 4, 4, (uint32_t)s->max_count);
            ee_wr(a1 + 8, 4, (uint32_t)s->init_count); ee_wr(a1 + 12, 4, (uint32_t)s->nwait);
            ee_wr(a1 + 16, 4, (uint32_t)s->attr); ee_wr(a1 + 20, 4, s->option);
        }
        ret((int)a0);
        return 1;
    }
    case 0x70: ret((uint32_t)gs_priv_rd(0x12001010u)); return 1;   /* GsGetIMR */
    case 0x71: { uint32_t old = (uint32_t)gs_priv_rd(0x12001010u); gs_priv_wr(0x12001010u, a0); ret(old); return 1; }   /* GsPutIMR */
    case 0x73: g_vsync_f1 = a0; g_vsync_f2 = a1; ret(0); return 1;   /* SetVSyncFlag(flag, field/time word) */
    case 0x74: {   /* SetSyscall(number, handler): guest code that answers that syscall from now on (0: back to the kernel's own) */
        uint32_t old = a0 < 512 ? g_usys[a0] : 0;
        if (a0 < 512) g_usys[a0] = a1;
        LOG("ee: SetSyscall(%#x, %08X)", a0, a1);
        ret((int)old);
        return 1;
    }
    case 0x4A: case 0x4B: {   /* SetOsdConfigParam(&param) / GetOsdConfigParam(&param) */
        if (!ee_ptr(a0, 4)) { ret(-1); return 1; }
        if (n == 0x4B) ee_wr(a0, 4, g_osd); else g_osd = (uint32_t)ee_rd(a0, 4);
        ret(0);
        return 1;
    }
    case 0x18: case 0x1E: {   /* SetAlarm / iSetAlarm(ticks, handler, common) */
        int id = -1;
        for (int i = 1; i < MAX_ALARMS; i++) if (!g_alarm[i].used) { id = i; break; }
        if (id < 0 || !a0 || !a1) { ret(-1); return 1; }
        g_alarm[id] = (Alarm){ 1, (int64_t)(a0 & 0xFFFF) * ALARM_TICK, a1, a2, a0 & 0xFFFF };
        ret(id);
        return 1;
    }
    case 0x19: case 0x1F: {   /* ReleaseAlarm / iReleaseAlarm(id) */
        if ((int)a0 <= 0 || (int)a0 >= MAX_ALARMS || !g_alarm[a0].used) { ret(-1); return 1; }
        g_alarm[a0].used = 0;
        ret((int)a0);
        return 1;
    }
    case 0x55: case 0x56: case 0x57: case 0x58:
        /* PutTLBEntry, SetTLBEntry, GetTLBEntry, ProbeTLBEntry (the i-forms are the negative numbers): the TLB is not
         * modelled, addresses map straight through */
        ret(0);
        return 1;
    case 0x60: case 0x61: case 0x62: ret(0); return 1;   /* KSeg0, EnableCache, DisableCache: no caches are modelled */
    case 0x63: case 0x67: ret(g_ee.cop0[a0 & 31]); return 1;   /* GetCop0 / iGetCop0(register number) */
    case 0x7B: LOG("ee: ExecOSD: the program asked for the console's browser; ending"); ee_kernel_exit(0); return 1;
    case 0x7C: {   /* Deci2Call(function, parameter): no DECI2 host; Open fails, KPuts (0x10) prints, the rest does nothing */
        if (a0 == 1) ret(-1);
        else if (a0 == 0x10) { for (uint32_t p = a1, i = 0; i < 4096; i++, p++) { int c = (int)ee_rd(p, 1); if (!c) break; ee_tty_putc(c); } ret(1); }
        else ret(0);
        return 1;
    }
    case 0x7D: ret(0); return 1;   /* PSMode */
    case 0x75: {   /* console output of a string (a0 = pointer) */
        for (uint32_t p = a0, i = 0; i < 4096; i++, p++) { int c = (int)ee_rd(p, 1); if (!c) break; ee_tty_putc(c); }
        ret(0);
        return 1;
    }
    case 0x76: ret(ee_sif_dma_stat((int)a0)); return 1;   /* SifDmaStat */
    case 0x77: { uint32_t r = ee_sif_set_dma(a0, (int)a1); ret((int)r); resched(); return 1; }
    case 0x78: ee_sif_set_dchain(); ret(0); return 1;   /* SifSetDChain */
    case 0x79: ee_sif_set_reg(a0, a1); ret(0); return 1;   /* SifSetReg */
    case 0x7A: ret((int)ee_sif_get_reg(a0)); return 1;     /* SifGetReg */
    case 0x7E: ret(0); return 1;   /* MachineType */
    case 0x7F: ret(32 << 20); return 1;   /* GetMemorySize */
    case 0x10: case 0x12: {   /* AddIntcHandler / AddDmacHandler(cause, handler, next); the negative number is the ...2 form with an argument */
        IntcHandler *tab = n == 0x10 ? g_ih[a0 & 15] : g_dh[a0 & 15];
        int *cnt = n == 0x10 ? &g_ih_n[a0 & 15] : &g_dh_n[a0 & 15], pos = *cnt;
        if (*cnt >= MAX_HANDLERS) { ret(-1); return 1; }
        if (a2 == 0) pos = 0;
        else if ((int32_t)a2 > 0) for (int i = 0; i < *cnt; i++) if (tab[i].id == (int)a2) { pos = i; break; }
        memmove(&tab[pos + 1], &tab[pos], (size_t)(*cnt - pos) * sizeof(IntcHandler));
        tab[pos].id = ++g_ih_next_id; tab[pos].func = a1; tab[pos].arg = a3; tab[pos].v2 = neg;
        (*cnt)++;
        ret(tab[pos].id);
        return 1;
    }
    case 0x11: case 0x13: {   /* RemoveIntcHandler / RemoveDmacHandler(cause, id) */
        IntcHandler *tab = n == 0x11 ? g_ih[a0 & 15] : g_dh[a0 & 15];
        int *cnt = n == 0x11 ? &g_ih_n[a0 & 15] : &g_dh_n[a0 & 15];
        for (int i = 0; i < *cnt; i++)
            if (tab[i].id == (int)a1) { memmove(&tab[i], &tab[i + 1], (size_t)(*cnt - i - 1) * sizeof(IntcHandler)); (*cnt)--; break; }
        ret(0);
        return 1;
    }
    case 0x16: case 0x1C:   /* EnableDmac / iEnableDmac(cause): unmask the D_STAT bit and the INTC DMAC line */
    case 0x17: case 0x1D: { /* DisableDmac / iDisableDmac */
        uint32_t bit = 1u << (16 + (a0 & 15)), cur = ee_io_rd(0x1000E010, 4);
        int en = n == 0x16 || n == 0x1C, change = en != !!(cur & bit);
        if (change) ee_io_wr(0x1000E010, 4, bit);
        if (en && !(ee_io_rd(0x1000F010, 4) & 2)) ee_io_wr(0x1000F010, 4, 2);
        ret(change ? 1 : 0);
        return 1;
    }
    case 0x14: case 0x1A: g_ih_enabled |= 1u << (a0 & 15); ret(1); return 1;    /* EnableIntc */
    case 0x15: case 0x1B: g_ih_enabled &= ~(1u << (a0 & 15)); ret(1); return 1; /* DisableIntc */
    case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: case 0x0F:
        if (!warned[n]) { warned[n] = 1; LOG("ee: syscall %#x (interrupt/exception handler setup) ignored", n); }
        ret(0);
        return 1;
    default:
        if (n < 256 && !warned[n]) { warned[n] = 1; LOG("ee: unimplemented syscall %d (%#x) at %08X", n, n, g_ee.pc - 4); }
        ret(0);
        return 1;
    }
}

void ee_kernel_osd_reset(void) { g_osd = osd_default(); }

void ee_kernel_init(void) {
    memset(g_th, 0, sizeof g_th);
    memset(g_sema, 0, sizeof g_sema);
    memset(g_dh, 0, sizeof g_dh); memset(g_dh_n, 0, sizeof g_dh_n);
    memset(g_alarm, 0, sizeof g_alarm); memset(g_usys, 0, sizeof g_usys);
    g_vsync_f1 = g_vsync_f2 = 0; g_argc = 0; g_osd = osd_default();
    g_cur = 0; g_seq = 0; g_ended = 0; g_dispatch_off = 0; g_irq_wait = 0;
    g_heap_end = 0; g_stack_base = 0x01F00000u;
    /* ExitThread stub that thread entry functions return into: li v1,35; syscall */
    ee_wr(STUB_ADDR, 4, 0x24030023u);
    ee_wr(STUB_ADDR + 4, 4, 0x0000000Cu);
    g_root_stub = STUB_ADDR;
    /* the program's own main thread exists from the start */
    Thread *m = &g_th[1];
    m->used = 1; m->status = TS_RUN; m->prio = m->init_prio = 0;
    g_cur = 1;
    ee_sif_init();
}

/* save states: threads, semaphores, INTC and DMAC handlers, alarms, syscall overrides, argv (all plain data) */
void ee_kernel_state(StIO *s) {
    ST(s, g_th); ST(s, g_sema); ST(s, g_cur); ST(s, g_seq); ST(s, g_ended); ST(s, g_exit_code);
    ST(s, g_heap_start); ST(s, g_heap_end); ST(s, g_stack_base); ST(s, g_root_stub); ST(s, g_main_gp); ST(s, g_dispatch_off);
    ST(s, g_args); ST(s, g_argc); ST(s, g_usys); ST(s, g_osd); ST(s, g_vsync_f1); ST(s, g_vsync_f2);
    ST(s, g_ih); ST(s, g_ih_n); ST(s, g_ih_enabled); ST(s, g_ih_next_id); ST(s, g_dh); ST(s, g_dh_n);
    ST(s, g_in_cb); ST(s, g_alarm);
    /* interrupts waiting for the thread to unmask them (a frame ends inside a DI section): last, so a state saved
     * before they were kept, which ends here, still loads, with none waiting */
    if (st_loading(s) && s->pos + sizeof g_irq_wait > s->end) g_irq_wait = 0;
    else ST(s, g_irq_wait);
}
