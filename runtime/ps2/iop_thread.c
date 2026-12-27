/* THREADMAN in C: threads with a priority scheduler, semaphores, event
 * flags, message boxes, fixed pools, delays and alarms. Library function
 * numbers, structure layouts and error codes are the public ps2sdk header
 * values (thbase.h, thsemap.h, thevent.h, thmsgbx.h, thfpool.h, kerr.h).
 *
 * A thread's context is kept in this file; the running one lives in g_iop.
 * A blocking call saves the caller as if it had returned (pc = ra) and loads
 * the next ready thread; the result of the call is stored into v0 when the
 * thread is released. Interrupt handlers and alarms run nested (see
 * iop_call_guest) and cannot block. Priorities: lower number runs first,
 * equal priorities run in the order they became ready; there is no time
 * slicing. Waits have no time-outs (the IOP kernel has none). */
#include "iop_hle.h"
#include "ps2_state.h"

#define MAXT 128
enum { TS_RUN = 1, TS_READY = 2, TS_WAIT = 4, TS_SUSPEND = 8, TS_WAITSUSP = 12, TS_DORMANT = 0x10 };
enum { TSW_SLEEP = 1, TSW_DELAY, TSW_SEMA, TSW_EVF, TSW_MBX, TSW_VPL, TSW_FPL, TSW_VBLANK = 100 };

typedef struct Thr {
    int used, state, wtype, wid, wakeups;
    uint32_t attr, option, entry, stack, ssize, iprio, prio, gp;
    uint32_t r[32], hi, lo, pc, npc, ie;
    uint64_t seq, wseq, wake_at;
    uint32_t wa, wb, wc;                  /* what a wait needs (event flag pattern, mode, result pointer; mailbox pointer) */
    void (*on_exit)(int, uint32_t, void *);
    void *ud;
} Thr;
static Thr g_t[MAXT];
static int g_cur;
static uint64_t g_seq;
static int g_disp_off;
int g_thr_want;   /* a reschedule is due (iop.h: hle_tick looks at it) */
static uint32_t g_exit_stub;

uint32_t thr_exit_stub(void) { return g_exit_stub; }
int thr_current(void) { return g_cur; }
int thr_state(int tid) { return tid > 0 && tid < MAXT && g_t[tid].used ? g_t[tid].state : 0; }
void thr_want_resched(void) { g_thr_want = 1; }

static void ctx_save(Thr *t) {
    if (g_iop.ld_reg) { g_iop.r[g_iop.ld_reg] = g_iop.ld_val; g_iop.ld_reg = 0; }   /* a load still in its delay slot completes before the thread is cut off */
    memcpy(t->r, g_iop.r, sizeof t->r);
    t->hi = g_iop.hi; t->lo = g_iop.lo; t->pc = g_iop.pc; t->npc = g_iop.npc; t->ie = g_iop.sr & 1;
}
static void ctx_load(Thr *t) {
    memcpy(g_iop.r, t->r, sizeof t->r);
    g_iop.hi = t->hi; g_iop.lo = t->lo; g_iop.pc = t->pc; g_iop.npc = t->npc;   /* a thread cut off in a delay slot goes on to the branch target */
    g_iop.ld_reg = 0; g_iop.sr = (g_iop.sr & ~1u) | t->ie; g_iop.idle = 0;
}
static int pick(void) {
    int best = 0;
    for (int i = 1; i < MAXT; i++) {
        Thr *t = &g_t[i];
        if (!t->used || t->state != TS_READY) continue;
        if (!best || t->prio < g_t[best].prio || (t->prio == g_t[best].prio && t->seq < g_t[best].seq)) best = i;
    }
    return best;
}
static void switch_to(int next) {
    if (g_cur && g_t[g_cur].used && g_t[g_cur].state != TS_DORMANT) {
        if (g_t[g_cur].state == TS_RUN) g_t[g_cur].state = TS_READY;
        ctx_save(&g_t[g_cur]);
    }
    g_cur = next;
    if (next) { g_t[next].state = TS_RUN; ctx_load(&g_t[next]); }
    else g_iop.idle = 1;
}
void thr_resched(void) {
    if (g_cur && !(g_iop.sr & 1)) return;   /* interrupts off: the dispatch waits until they are back on (CpuEnableIntr and CpuResumeIntr call this again) */
    g_thr_want = 0;
    if (g_disp_off) return;
    int best = pick();
    if (!best) return;
    if (g_cur && g_t[g_cur].used && g_t[g_cur].state == TS_RUN && g_t[best].prio >= g_t[g_cur].prio) return;
    switch_to(best);
}

void thr_reset(void) {
    memset(g_t, 0, sizeof g_t);
    g_cur = 0; g_seq = 0; g_disp_off = 0; g_thr_want = 0; g_iop.idle = 1;
}

int thr_wait_cur(int wtype, int wid) {
    if (iop_in_nested() || !g_cur) return KE_CAN_NOT_WAIT;
    Thr *c = &g_t[g_cur];
    c->state = TS_WAIT; c->wtype = wtype; c->wid = wid; c->wseq = ++g_seq;
    g_iop.pc = g_iop.r[31]; g_iop.npc = g_iop.pc + 4;
    switch_to(pick());
    return (int)HLE_NORET;
}
void thr_release(int tid, uint32_t result) {
    Thr *t = &g_t[tid];
    if (!t->used || !(t->state & TS_WAIT)) return;
    if (tid == g_cur) g_iop.r[2] = result; else t->r[2] = result;
    t->wtype = 0;
    if (t->state == TS_WAITSUSP) t->state = TS_SUSPEND;
    else { t->state = TS_READY; t->seq = ++g_seq; }
    g_thr_want = 1;
}

int thr_create(uint32_t entry, int prio, uint32_t ssize, uint32_t attr, const char *name) {
    (void)name;
    if (prio < 1 || prio > 126) return KE_ILLEGAL_PRIORITY;
    if (ssize < 0x200) return KE_ILLEGAL_STACK_SIZE;
    int id = 0;
    for (int i = 1; i < MAXT; i++) if (!g_t[i].used) { id = i; break; }
    if (!id) return KE_NO_MEMORY;
    uint32_t stack = sys_alloc((ssize + 0xFF) & ~0xFFu, 0, 0);
    if (!stack) return KE_NO_MEMORY;
    Thr *t = &g_t[id];
    memset(t, 0, sizeof *t);
    t->used = 1; t->state = TS_DORMANT; t->attr = attr; t->entry = entry; t->stack = stack; t->ssize = (ssize + 0xFF) & ~0xFFu;
    t->iprio = t->prio = (uint32_t)prio;
    return id;
}
void thr_set_exit_hook(int tid, void (*fn)(int, uint32_t, void *), void *ud) { g_t[tid].on_exit = fn; g_t[tid].ud = ud; }

int thr_start(int tid, uint32_t a0, uint32_t a1) {
    if (tid <= 0 || tid >= MAXT || !g_t[tid].used) return KE_UNKNOWN_THID;
    Thr *t = &g_t[tid];
    if (t->state != TS_DORMANT) return KE_NOT_DORMANT;
    memset(t->r, 0, sizeof t->r);
    t->r[4] = a0; t->r[5] = a1;
    t->r[29] = t->stack + t->ssize - 0x10; t->r[31] = g_exit_stub; t->r[28] = t->gp;
    t->r[25] = t->r[9] = t->entry;
    t->pc = t->entry; t->npc = t->entry + 4; t->ie = 1; t->prio = t->iprio; t->wakeups = 0;
    t->state = TS_READY; t->seq = ++g_seq;
    g_thr_want = 1;
    return 0;
}

static void thread_done(int tid, uint32_t ret) {
    Thr *t = &g_t[tid];
    t->state = TS_DORMANT; t->wtype = 0;
    if (t->on_exit) { void (*f)(int, uint32_t, void *) = t->on_exit; void *ud = t->ud; t->on_exit = NULL; f(tid, ret, ud); }
}

#define VALID(t) ((t) > 0 && (t) < MAXT && g_t[t].used)
#define TID(a) ((a) == 0 ? g_cur : (int)(a))

/* ---- thbase */
static uint32_t h_CreateThread(void) {
    uint32_t p = ARG(0);
    int r = thr_create(RD32(p + 8), (int)RD32(p + 0x10), RD32(p + 0xC), RD32(p), NULL);
    if (r > 0) g_t[r].option = RD32(p + 4);
    return (uint32_t)r;
}
static uint32_t h_DeleteThread(void) {
    int t = (int)ARG(0);
    if (!VALID(t)) return (uint32_t)KE_UNKNOWN_THID;
    if (g_t[t].state != TS_DORMANT) return (uint32_t)KE_NOT_DORMANT;
    sys_free(g_t[t].stack); g_t[t].used = 0;
    return 0;
}
static uint32_t h_StartThread(void) { int r = thr_start((int)ARG(0), ARG(1), 0); if (r == 0) { g_thr_want = 1; } return (uint32_t)r; }
static uint32_t h_StartThreadArgs(void) { int r = thr_start((int)ARG(0), ARG(1), ARG(2)); return (uint32_t)r; }
static uint32_t h_ExitThread(void) {
    int tid = g_cur;
    if (!tid) return 0;
    g_cur = 0;                       /* the hook may start another thread in this slot: nothing of this context is saved */
    thread_done(tid, g_iop.r[2]);
    switch_to(pick());
    return HLE_NORET;
}
static uint32_t h_ExitDeleteThread(void) {
    int tid = g_cur;
    if (!tid) return 0;
    g_cur = 0;
    thread_done(tid, g_iop.r[2]);
    if (g_t[tid].used && g_t[tid].state == TS_DORMANT) { sys_free(g_t[tid].stack); g_t[tid].used = 0; }
    switch_to(pick());
    return HLE_NORET;
}
static uint32_t h_TerminateThread(void) {
    int t = (int)ARG(0);
    if (!VALID(t) || t == g_cur) return (uint32_t)(VALID(t) ? KE_ILLEGAL_THID : KE_UNKNOWN_THID);
    if (g_t[t].state == TS_DORMANT) return (uint32_t)KE_DORMANT;
    thread_done(t, 0);
    return 0;
}
static uint32_t h_DisableDispatch(void) { g_disp_off = 1; return 0; }
static uint32_t h_EnableDispatch(void) { g_disp_off = 0; g_thr_want = 1; return 0; }
static uint32_t h_ChangePrio(void) {
    int t = TID(ARG(0)); int p = (int)ARG(1);
    if (!VALID(t)) return (uint32_t)KE_UNKNOWN_THID;
    if (p < 1 || p > 126) return (uint32_t)KE_ILLEGAL_PRIORITY;
    if (g_t[t].state == TS_DORMANT) return (uint32_t)KE_DORMANT;
    g_t[t].prio = (uint32_t)p; g_thr_want = 1;
    return 0;
}
static uint32_t h_RotateReadyQueue(void) {
    uint32_t p = ARG(0); if (!p) p = g_t[g_cur].prio;
    int first = 0;
    for (int i = 1; i < MAXT; i++) if (g_t[i].used && (g_t[i].state == TS_READY || i == g_cur) && g_t[i].prio == p && (!first || g_t[i].seq < g_t[first].seq)) first = i;
    if (first) { g_t[first].seq = ++g_seq; g_thr_want = 1; }
    return 0;
}
static uint32_t h_ReleaseWait(void) {
    int t = (int)ARG(0);
    if (!VALID(t)) return (uint32_t)KE_UNKNOWN_THID;
    if (!(g_t[t].state & TS_WAIT)) return (uint32_t)KE_NOT_WAIT;
    thr_release(t, (uint32_t)KE_RELEASE_WAIT);
    return 0;
}
static uint32_t h_GetThreadId(void) { return (uint32_t)g_cur; }
static uint32_t h_CheckStack(void) { return 0; }
static uint32_t h_ReferThreadStatus(void) {
    int t = TID(ARG(0)); uint32_t o = ARG(1);
    if (!VALID(t)) return (uint32_t)KE_UNKNOWN_THID;
    Thr *x = &g_t[t];
    WR32(o, x->attr); WR32(o + 4, x->option); WR32(o + 8, (uint32_t)x->state); WR32(o + 12, x->entry);
    WR32(o + 16, x->stack); WR32(o + 20, x->ssize); WR32(o + 24, x->gp); WR32(o + 28, x->iprio);
    WR32(o + 32, x->prio); WR32(o + 36, (uint32_t)x->wtype); WR32(o + 40, (uint32_t)x->wid); WR32(o + 44, (uint32_t)x->wakeups);
    return 0;
}
static uint32_t h_SleepThread(void) {
    Thr *c = &g_t[g_cur];
    if (!g_cur) return (uint32_t)KE_CAN_NOT_WAIT;
    if (c->wakeups > 0) { c->wakeups--; return 0; }
    return (uint32_t)thr_wait_cur(TSW_SLEEP, 0);
}
static uint32_t h_WakeupThread(void) {
    int t = (int)ARG(0);
    if (!VALID(t)) return (uint32_t)KE_UNKNOWN_THID;
    if (t == g_cur && !iop_in_nested()) return (uint32_t)KE_ILLEGAL_THID;   /* iWakeupThread from a handler may name the thread it interrupted: that thread is running, so the wakeup is counted */
    if (g_t[t].state == TS_DORMANT) return (uint32_t)KE_DORMANT;
    if ((g_t[t].state & TS_WAIT) && g_t[t].wtype == TSW_SLEEP) thr_release(t, 0);
    else g_t[t].wakeups++;
    return 0;
}
static uint32_t h_CancelWakeup(void) {
    int t = TID(ARG(0));
    if (!VALID(t)) return (uint32_t)KE_UNKNOWN_THID;
    int n = g_t[t].wakeups; g_t[t].wakeups = 0;
    return (uint32_t)n;
}
static uint32_t h_SuspendThread(void) {
    int t = (int)ARG(0);
    if (!VALID(t)) return (uint32_t)KE_UNKNOWN_THID;
    if (g_t[t].state == TS_DORMANT) return (uint32_t)KE_DORMANT;
    if (t == g_cur) return (uint32_t)KE_ILLEGAL_THID;
    if (g_t[t].state == TS_READY) g_t[t].state = TS_SUSPEND;
    else if (g_t[t].state == TS_WAIT) g_t[t].state = TS_WAITSUSP;
    return 0;
}
static uint32_t h_ResumeThread(void) {
    int t = (int)ARG(0);
    if (!VALID(t)) return (uint32_t)KE_UNKNOWN_THID;
    if (!(g_t[t].state & TS_SUSPEND)) return (uint32_t)KE_NOT_SUSPEND;
    if (g_t[t].state == TS_SUSPEND) { g_t[t].state = TS_READY; g_t[t].seq = ++g_seq; g_thr_want = 1; }
    else g_t[t].state = TS_WAIT;
    return 0;
}
uint64_t g_thr_next_due;   /* see hle_tick_scan */
static uint32_t h_DelayThread(void) {
    if (!g_cur) return (uint32_t)KE_CAN_NOT_WAIT;
    g_t[g_cur].wake_at = g_iop.cycles + (uint64_t)((double)ARG(0) * USEC_TICKS);
    g_thr_next_due = 0;
    return (uint32_t)thr_wait_cur(TSW_DELAY, 0);
}
static uint32_t h_GetSystemTime(void) { uint32_t o = ARG(0); WR32(o, (uint32_t)g_iop.cycles); WR32(o + 4, (uint32_t)(g_iop.cycles >> 32)); return 0; }
static uint32_t h_USec2SysClock(void) { uint64_t c = (uint64_t)((double)ARG(0) * USEC_TICKS); uint32_t o = ARG(1); WR32(o, (uint32_t)c); WR32(o + 4, (uint32_t)(c >> 32)); return 0; }
static uint32_t h_SysClock2USec(void) {
    uint32_t o = ARG(0); uint64_t c = RD32(o) | ((uint64_t)RD32(o + 4) << 32);
    uint64_t us = (uint64_t)((double)c / USEC_TICKS);
    if (ARG(1)) WR32(ARG(1), (uint32_t)(us / 1000000)); if (ARG(2)) WR32(ARG(2), (uint32_t)(us % 1000000));
    return 0;
}
static uint32_t h_GetSystemStatusFlag(void) { return (uint32_t)((g_cur && !iop_in_nested() ? 1 : 0) | (g_disp_off ? 2 : 0)); }

/* alarms */
typedef struct Alarm { int on; uint64_t when; uint32_t fn, arg; } Alarm;
static Alarm g_al[32];
static uint32_t h_SetAlarm(void) {
    uint32_t c = ARG(0);
    for (int i = 0; i < 32; i++) if (!g_al[i].on) {
        g_thr_next_due = 0; g_al[i].on = 1; g_al[i].when = g_iop.cycles + RD32(c); g_al[i].fn = ARG(1); g_al[i].arg = ARG(2);
        return 0;
    }
    return (uint32_t)KE_NO_MEMORY;
}
static uint32_t h_CancelAlarm(void) {
    for (int i = 0; i < 32; i++) if (g_al[i].on && g_al[i].fn == ARG(0) && g_al[i].arg == ARG(1)) { g_al[i].on = 0; return 0; }
    return (uint32_t)-1;
}
static uint32_t h_GetThreadmanData(void) { return 0; }

HleExp g_thbase[] = {
    { 3, h_GetThreadmanData }, { 4, h_CreateThread }, { 5, h_DeleteThread }, { 6, h_StartThread }, { 7, h_StartThreadArgs },
    { 8, h_ExitThread }, { 9, h_ExitDeleteThread }, { 10, h_TerminateThread }, { 11, h_TerminateThread },
    { 12, h_DisableDispatch }, { 13, h_EnableDispatch }, { 14, h_ChangePrio }, { 15, h_ChangePrio },
    { 16, h_RotateReadyQueue }, { 17, h_RotateReadyQueue }, { 18, h_ReleaseWait }, { 19, h_ReleaseWait },
    { 20, h_GetThreadId }, { 21, h_CheckStack }, { 22, h_ReferThreadStatus }, { 23, h_ReferThreadStatus },
    { 24, h_SleepThread }, { 25, h_WakeupThread }, { 26, h_WakeupThread }, { 27, h_CancelWakeup }, { 28, h_CancelWakeup },
    { 29, h_SuspendThread }, { 30, h_SuspendThread }, { 31, h_ResumeThread }, { 32, h_ResumeThread },
    { 33, h_DelayThread }, { 34, h_GetSystemTime }, { 35, h_SetAlarm }, { 36, h_SetAlarm }, { 37, h_CancelAlarm }, { 38, h_CancelAlarm },
    { 39, h_USec2SysClock }, { 40, h_SysClock2USec }, { 41, h_GetSystemStatusFlag }, { 0, NULL }
};

/* ---- semaphores */
typedef struct Sema { int used; uint32_t attr, option; int count, init, max; } Sema;
static Sema g_sem[128];
static int waiter(int wtype, int id, int by_prio) {   /* the thread that should wake first */
    int best = 0;
    for (int i = 1; i < MAXT; i++) {
        Thr *t = &g_t[i];
        if (!t->used || !(t->state & TS_WAIT) || t->wtype != wtype || t->wid != id) continue;
        if (!best || (by_prio && t->prio < g_t[best].prio) || (by_prio == 0 && t->wseq < g_t[best].wseq) || (by_prio && t->prio == g_t[best].prio && t->wseq < g_t[best].wseq)) best = i;
    }
    return best;
}
static int nwait(int wtype, int id) { int n = 0; for (int i = 1; i < MAXT; i++) if (g_t[i].used && (g_t[i].state & TS_WAIT) && g_t[i].wtype == wtype && g_t[i].wid == id) n++; return n; }
static void drop_waiters(int wtype, int id) { for (int i = 1; i < MAXT; i++) if (g_t[i].used && (g_t[i].state & TS_WAIT) && g_t[i].wtype == wtype && g_t[i].wid == id) thr_release(i, (uint32_t)KE_WAIT_DELETE); }
#define SEMOK(s) ((s) > 0 && (s) < 128 && g_sem[s].used)
static uint32_t h_CreateSema(void) {
    uint32_t p = ARG(0);
    for (int i = 1; i < 128; i++) if (!g_sem[i].used) {
        Sema *s = &g_sem[i];
        s->used = 1; s->attr = RD32(p); s->option = RD32(p + 4); s->init = s->count = (int)RD32(p + 8); s->max = (int)RD32(p + 12);
        return (uint32_t)i;
    }
    return (uint32_t)KE_NO_MEMORY;
}
static uint32_t h_DeleteSema(void) { int s = (int)ARG(0); if (!SEMOK(s)) return (uint32_t)KE_UNKNOWN_SEMID; drop_waiters(TSW_SEMA, s); g_sem[s].used = 0; return 0; }
static uint32_t h_SignalSema(void) {
    int s = (int)ARG(0);
    if (!SEMOK(s)) return (uint32_t)KE_UNKNOWN_SEMID;
    int w = waiter(TSW_SEMA, s, g_sem[s].attr & 1);
    if (w) { thr_release(w, 0); return 0; }
    if (g_sem[s].count >= g_sem[s].max) return (uint32_t)KE_SEMA_OVF;
    g_sem[s].count++;
    return 0;
}
static uint32_t h_WaitSema(void) {
    int s = (int)ARG(0);
    if (!SEMOK(s)) return (uint32_t)KE_UNKNOWN_SEMID;
    if (g_sem[s].count > 0) { g_sem[s].count--; return 0; }
    return (uint32_t)thr_wait_cur(TSW_SEMA, s);
}
static uint32_t h_PollSema(void) {
    int s = (int)ARG(0);
    if (!SEMOK(s)) return (uint32_t)KE_UNKNOWN_SEMID;
    if (g_sem[s].count > 0) { g_sem[s].count--; return 0; }
    return (uint32_t)KE_SEMA_ZERO;
}
static uint32_t h_ReferSema(void) {
    int s = (int)ARG(0); uint32_t o = ARG(1);
    if (!SEMOK(s)) return (uint32_t)KE_UNKNOWN_SEMID;
    Sema *x = &g_sem[s];
    WR32(o, x->attr); WR32(o + 4, x->option); WR32(o + 8, (uint32_t)x->init); WR32(o + 12, (uint32_t)x->max);
    WR32(o + 16, (uint32_t)x->count); WR32(o + 20, (uint32_t)nwait(TSW_SEMA, s));
    return 0;
}
HleExp g_thsema[] = { { 4, h_CreateSema }, { 5, h_DeleteSema }, { 6, h_SignalSema }, { 7, h_SignalSema }, { 8, h_WaitSema }, { 9, h_PollSema }, { 10, h_PollSema }, { 11, h_ReferSema }, { 12, h_ReferSema }, { 0, NULL } };

/* ---- event flags: attr bit 1 (EA_MULTI) allows several waiters; waits WEF_AND 0, WEF_OR 1, WEF_CLEAR 0x10 */
typedef struct Evf { int used; uint32_t attr, option, init, bits; } Evf;
static Evf g_evf[128];
#define EVOK(e) ((e) > 0 && (e) < 128 && g_evf[e].used)
static int evf_met(const Evf *e, uint32_t bits, uint32_t mode) { return (mode & 1) ? (e->bits & bits) != 0 : (e->bits & bits) == bits; }
static uint32_t h_CreateEvf(void) {
    uint32_t p = ARG(0);
    for (int i = 1; i < 128; i++) if (!g_evf[i].used) {
        Evf *e = &g_evf[i]; e->used = 1; e->attr = RD32(p); e->option = RD32(p + 4); e->init = e->bits = RD32(p + 8);
        return (uint32_t)i;
    }
    return (uint32_t)KE_NO_MEMORY;
}
static uint32_t h_DeleteEvf(void) { int e = (int)ARG(0); if (!EVOK(e)) return (uint32_t)KE_UNKNOWN_EVFID; drop_waiters(TSW_EVF, e); g_evf[e].used = 0; return 0; }
static uint32_t h_SetEvf(void) {
    int e = (int)ARG(0);
    if (!EVOK(e)) return (uint32_t)KE_UNKNOWN_EVFID;
    Evf *f = &g_evf[e];
    f->bits |= ARG(1);
    for (int i = 1; i < MAXT; i++) {
        Thr *t = &g_t[i];
        if (!t->used || !(t->state & TS_WAIT) || t->wtype != TSW_EVF || t->wid != e) continue;
        if (!evf_met(f, t->wa, t->wb)) continue;
        if (t->wc) WR32(t->wc, f->bits);
        if (t->wb & 0x10) f->bits = 0;
        thr_release(i, 0);
    }
    return 0;
}
static uint32_t h_ClearEvf(void) { int e = (int)ARG(0); if (!EVOK(e)) return (uint32_t)KE_UNKNOWN_EVFID; g_evf[e].bits &= ARG(1); return 0; }
static uint32_t evf_wait(int block) {
    int e = (int)ARG(0); uint32_t bits = ARG(1), mode = ARG(2), res = ARG(3);
    if (!EVOK(e)) return (uint32_t)KE_UNKNOWN_EVFID;
    Evf *f = &g_evf[e];
    if (!bits) return (uint32_t)-421;
    if (evf_met(f, bits, mode)) {
        if (res) WR32(res, f->bits);
        if (mode & 0x10) f->bits = 0;
        return 0;
    }
    if (!block) { if (res) WR32(res, f->bits); return (uint32_t)KE_EVF_COND; }
    if (!(f->attr & 2) && nwait(TSW_EVF, e)) return (uint32_t)KE_EVF_MULTI;
    if (!g_cur || iop_in_nested()) return (uint32_t)KE_CAN_NOT_WAIT;
    g_t[g_cur].wa = bits; g_t[g_cur].wb = mode; g_t[g_cur].wc = res;
    return (uint32_t)thr_wait_cur(TSW_EVF, e);
}
static uint32_t h_WaitEvf(void) { return evf_wait(1); }
static uint32_t h_PollEvf(void) { return evf_wait(0); }
static uint32_t h_ReferEvf(void) {
    int e = (int)ARG(0); uint32_t o = ARG(1);
    if (!EVOK(e)) return (uint32_t)KE_UNKNOWN_EVFID;
    Evf *f = &g_evf[e];
    WR32(o, f->attr); WR32(o + 4, f->option); WR32(o + 8, f->init); WR32(o + 12, f->bits); WR32(o + 16, (uint32_t)nwait(TSW_EVF, e));
    return 0;
}
HleExp g_thevent[] = { { 4, h_CreateEvf }, { 5, h_DeleteEvf }, { 6, h_SetEvf }, { 7, h_SetEvf }, { 8, h_ClearEvf }, { 9, h_ClearEvf }, { 10, h_WaitEvf }, { 11, h_PollEvf }, { 12, h_PollEvf }, { 13, h_ReferEvf }, { 14, h_ReferEvf }, { 0, NULL } };

/* ---- message boxes: messages are guest structures starting with a next pointer and a priority byte */
typedef struct Mbx { int used; uint32_t attr, option, head, n; } Mbx;
static Mbx g_mbx[64];
#define MBOK(m) ((m) > 0 && (m) < 64 && g_mbx[m].used)
static uint32_t h_CreateMbx(void) {
    uint32_t p = ARG(0);
    for (int i = 1; i < 64; i++) if (!g_mbx[i].used) { memset(&g_mbx[i], 0, sizeof g_mbx[i]); g_mbx[i].used = 1; g_mbx[i].attr = RD32(p); g_mbx[i].option = RD32(p + 4); return (uint32_t)i; }
    return (uint32_t)KE_NO_MEMORY;
}
static uint32_t h_DeleteMbx(void) { int m = (int)ARG(0); if (!MBOK(m)) return (uint32_t)KE_UNKNOWN_MBXID; drop_waiters(TSW_MBX, m); g_mbx[m].used = 0; return 0; }
static uint32_t h_SendMbx(void) {
    int m = (int)ARG(0); uint32_t msg = ARG(1);
    if (!MBOK(m)) return (uint32_t)KE_UNKNOWN_MBXID;
    Mbx *b = &g_mbx[m];
    int w = waiter(TSW_MBX, m, b->attr & 1);
    if (w) { WR32(g_t[w].wa, msg); thr_release(w, 0); return 0; }
    WR32(msg, 0);
    if (!b->head) b->head = msg;
    else {
        uint32_t *link = &b->head; uint32_t p = b->head, prev = 0;
        int prio = (b->attr & 2) ? (int)iop_rd(msg + 4, 1) : 0x7FFFFFFF;
        (void)link;
        while (p && (!(b->attr & 2) || (int)iop_rd(p + 4, 1) <= prio)) { prev = p; p = RD32(p); }
        if (!prev) { WR32(msg, b->head); b->head = msg; } else { WR32(msg, RD32(prev)); WR32(prev, msg); }
    }
    b->n++;
    return 0;
}
static uint32_t mbx_recv(int block) {
    uint32_t pp = ARG(0); int m = (int)ARG(1);
    if (!MBOK(m)) return (uint32_t)KE_UNKNOWN_MBXID;
    Mbx *b = &g_mbx[m];
    if (b->head) { uint32_t msg = b->head; b->head = RD32(msg); b->n--; WR32(pp, msg); return 0; }
    if (!block) return (uint32_t)KE_MBOX_NOMSG;
    if (!g_cur || iop_in_nested()) return (uint32_t)KE_CAN_NOT_WAIT;
    g_t[g_cur].wa = pp;
    return (uint32_t)thr_wait_cur(TSW_MBX, m);
}
static uint32_t h_ReceiveMbx(void) { return mbx_recv(1); }
static uint32_t h_PollMbx(void) { return mbx_recv(0); }
static uint32_t h_ReferMbx(void) {
    int m = (int)ARG(0); uint32_t o = ARG(1);
    if (!MBOK(m)) return (uint32_t)KE_UNKNOWN_MBXID;
    WR32(o, g_mbx[m].attr); WR32(o + 4, g_mbx[m].option); WR32(o + 8, (uint32_t)nwait(TSW_MBX, m)); WR32(o + 12, g_mbx[m].n); WR32(o + 16, g_mbx[m].head);
    return 0;
}
HleExp g_thmbx[] = { { 4, h_CreateMbx }, { 5, h_DeleteMbx }, { 6, h_SendMbx }, { 7, h_SendMbx }, { 8, h_ReceiveMbx }, { 9, h_PollMbx }, { 10, h_PollMbx }, { 11, h_ReferMbx }, { 12, h_ReferMbx }, { 0, NULL } };

/* ---- fixed-size pools */
typedef struct Fpl { int used; uint32_t attr, option, bsize, nblocks, mem; uint8_t busy[256]; } Fpl;
static Fpl g_fpl[32];
#define FPOK(f) ((f) > 0 && (f) < 32 && g_fpl[f].used)
static uint32_t h_CreateFpl(void) {
    uint32_t p = ARG(0), bs = (RD32(p + 8) + 7) & ~7u, n = RD32(p + 12);
    if (!bs || !n || n > 256) return (uint32_t)-432;
    for (int i = 1; i < 32; i++) if (!g_fpl[i].used) {
        uint32_t mem = sys_alloc(bs * n, 0, 0);
        if (!mem) return (uint32_t)KE_NO_MEMORY;
        memset(&g_fpl[i], 0, sizeof g_fpl[i]);
        g_fpl[i].used = 1; g_fpl[i].attr = RD32(p); g_fpl[i].option = RD32(p + 4); g_fpl[i].bsize = bs; g_fpl[i].nblocks = n; g_fpl[i].mem = mem;
        return (uint32_t)i;
    }
    return (uint32_t)KE_NO_MEMORY;
}
static uint32_t h_DeleteFpl(void) { int f = (int)ARG(0); if (!FPOK(f)) return (uint32_t)KE_UNKNOWN_FPLID; drop_waiters(TSW_FPL, f); sys_free(g_fpl[f].mem); g_fpl[f].used = 0; return 0; }
static uint32_t fpl_alloc(int f) {
    for (uint32_t i = 0; i < g_fpl[f].nblocks; i++) if (!g_fpl[f].busy[i]) { g_fpl[f].busy[i] = 1; return g_fpl[f].mem + i * g_fpl[f].bsize; }
    return 0;
}
static uint32_t h_AllocateFpl(void) {
    int f = (int)ARG(0);
    if (!FPOK(f)) return 0;
    uint32_t p = fpl_alloc(f);
    if (p) return p;
    return (uint32_t)thr_wait_cur(TSW_FPL, f);   /* released with the block address by FreeFpl */
}
static uint32_t h_pAllocateFpl(void) { int f = (int)ARG(0); return FPOK(f) ? fpl_alloc(f) : 0; }
static uint32_t h_FreeFpl(void) {
    int f = (int)ARG(0); uint32_t p = ARG(1);
    if (!FPOK(f)) return (uint32_t)KE_UNKNOWN_FPLID;
    Fpl *x = &g_fpl[f];
    if (p < x->mem || (p - x->mem) % x->bsize || (p - x->mem) / x->bsize >= x->nblocks) return (uint32_t)-1;
    int w = waiter(TSW_FPL, f, x->attr & 1);
    if (w) { thr_release(w, p); return 0; }
    x->busy[(p - x->mem) / x->bsize] = 0;
    return 0;
}
static uint32_t h_ReferFpl(void) {
    int f = (int)ARG(0); uint32_t o = ARG(1);
    if (!FPOK(f)) return (uint32_t)KE_UNKNOWN_FPLID;
    Fpl *x = &g_fpl[f]; uint32_t freeb = 0;
    for (uint32_t i = 0; i < x->nblocks; i++) if (!x->busy[i]) freeb++;
    WR32(o, x->attr); WR32(o + 4, x->option); WR32(o + 8, x->bsize); WR32(o + 12, x->nblocks); WR32(o + 16, freeb); WR32(o + 20, (uint32_t)nwait(TSW_FPL, f));
    return 0;
}
HleExp g_thfpl[] = { { 4, h_CreateFpl }, { 5, h_DeleteFpl }, { 6, h_AllocateFpl }, { 7, h_pAllocateFpl }, { 8, h_pAllocateFpl }, { 9, h_FreeFpl }, { 11, h_ReferFpl }, { 12, h_ReferFpl }, { 0, NULL } };

/* ---- vblank waits (VBLANK module) */
static int g_vb_phase;   /* 1 inside the blanking interval */
int thr_vblank_state(void) { return g_vb_phase; }
void thr_vblank_wake(int start) {
    g_vb_phase = start;
    for (int i = 1; i < MAXT; i++)
        if (g_t[i].used && (g_t[i].state & TS_WAIT) && g_t[i].wtype == TSW_VBLANK && (g_t[i].wid == (start ? 1 : 0))) thr_release(i, 0);
}
int thr_vblank_wait(int want_start) { return thr_wait_cur(TSW_VBLANK, want_start); }

/* ---- the exit stub, libraries, run-time ticks */
static uint32_t h_exit_stub(void) { return h_ExitThread(); }
void thr_init_stub(void) { g_exit_stub = hle_new_trap(h_exit_stub); }   /* needed by the first module that starts, before THREADMAN's libraries exist */
void thr_register_libs(void) {
    hle_lib("thbase", 0x101, g_thbase);
    hle_lib("thsemap", 0x101, g_thsema);
    hle_lib("thevent", 0x101, g_thevent);
    hle_lib("thmsgbx", 0x101, g_thmbx);
    hle_lib("thfpool", 0x101, g_thfpl);
    memset(g_sem, 0, sizeof g_sem); memset(g_evf, 0, sizeof g_evf); memset(g_mbx, 0, sizeof g_mbx); memset(g_fpl, 0, sizeof g_fpl); memset(g_al, 0, sizeof g_al); g_thr_next_due = 0;
}

void thr_set_gp(int tid, uint32_t gp) { if (VALID(tid)) g_t[tid].gp = gp; }
/* block the running thread so that the trap runs again (with the same arguments) when it is released */
int thr_wait_cur_retry(int wtype, int wid) {
    if (iop_in_nested() || !g_cur) return KE_CAN_NOT_WAIT;
    Thr *c = &g_t[g_cur];
    c->state = TS_WAIT; c->wtype = wtype; c->wid = wid; c->wseq = ++g_seq;
    g_iop.npc = g_iop.pc + 4;
    switch_to(pick());               /* g_iop.pc is still the trap's own address */
    return (int)HLE_NORET;
}
void thr_wake_wait(int wtype, int wid) {
    for (int i = 1; i < MAXT; i++) if (g_t[i].used && (g_t[i].state & TS_WAIT) && g_t[i].wtype == wtype && g_t[i].wid == wid) thr_release(i, 0);
}
/* a thread that made a CPU exception ends */
void thr_kill_current(void) {
    if (iop_in_nested() || !g_cur) { g_iop.stop = 1; return; }
    int tid = g_cur;
    g_cur = 0;
    thread_done(tid, (uint32_t)-1);
    switch_to(pick());
    iop_ctx_changed();
}
void thr_delete(int tid) { if (VALID(tid)) { sys_free(g_t[tid].stack); g_t[tid].used = 0; } }
void thr_post(void) { if (g_thr_want && !iop_in_nested()) thr_resched(); }
int hle_runnable(void) { return g_cur != 0 || pick() != 0; }

/* the earliest cycle at which a delayed thread or an alarm is due (0: not known). Anything that starts a delay or an alarm
 * clears it; the tick only scans when the clock has reached it, so a tick before then does exactly what the scan would
 * have done: nothing. */
static uint64_t earliest_due(void) {
    uint64_t n = ~0ull;
    for (int i = 1; i < MAXT; i++) if (g_t[i].used && (g_t[i].state & TS_WAIT) && g_t[i].wtype == TSW_DELAY && g_t[i].wake_at < n) n = g_t[i].wake_at;
    for (int i = 0; i < 32; i++) if (g_al[i].on && g_al[i].when < n) n = g_al[i].when;
    return n;
}
void hle_tick_scan(void) {
    for (int i = 1; i < MAXT; i++)
        if (g_t[i].used && (g_t[i].state & TS_WAIT) && g_t[i].wtype == TSW_DELAY && g_t[i].wake_at <= g_iop.cycles) thr_release(i, 0);
    for (int i = 0; i < 32 && iop_takes_irq(); i++)   /* alarms run from the timer interrupt: they wait while interrupts are off */
        if (g_al[i].on && g_al[i].when <= g_iop.cycles) {
            uint32_t next = iop_call_guest(g_al[i].fn, g_al[i].arg, 0, 0, 0);
            if (next) g_al[i].when += next; else g_al[i].on = 0;
            g_thr_want = 1;
        }
    if (g_thr_want) thr_resched();
    g_thr_next_due = earliest_due();
}

/* save states: THREADMAN. A thread's exit hook (a module's start thread) is stored through hle_exit_hook_enc. */
static const HleExp k_thr_fns[] = { { 1, h_exit_stub }, { 0, NULL } };
void thr_fn_tables(void) { hle_fn_table("thrstub", k_thr_fns); }
void iop_thread_state(StIO *s) {
    for (int i = 0; i < MAXT; i++) {
        Thr *t = &g_t[i];
        int32_t hook[4];
        void (*fn)(int, uint32_t, void *) = t->on_exit;
        void *ud = t->ud;
        if (!st_loading(s) && !hle_exit_hook_enc(fn, ud, hook)) { LOG("state: IOP thread %d has an exit hook that cannot be stored", i); st_fail(s, "an IOP thread cannot be stored"); return; }
        if (st_loading(s)) hle_exit_hook_free(t->on_exit, t->ud);
        t->on_exit = NULL; t->ud = NULL;
        ST(s, *t); ST(s, hook);
        if (st_loading(s)) hle_exit_hook_dec(hook, &t->on_exit, &t->ud);
        else { t->on_exit = fn; t->ud = ud; }
    }
    ST(s, g_cur); ST(s, g_seq); ST(s, g_disp_off); ST(s, g_thr_want); ST(s, g_exit_stub); ST(s, g_thr_next_due);
    ST(s, g_al); ST(s, g_sem); ST(s, g_evf); ST(s, g_mbx); ST(s, g_fpl); ST(s, g_vb_phase);
}
