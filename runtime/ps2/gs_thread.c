/* The GS drawing thread. The EE side (GIF paths, VU1's XGKICK, DMA) writes GS registers through gs_write_reg and
 * gs_write_hwreg; those only queue the write. A worker thread takes the writes in order and applies them
 * (gs_exec_reg in gs_draw.c: state changes, vertex kicks that draw, host-to-local image data), so the
 * rasteriser runs beside the CPU emulation instead of inside it. Nothing the guest or the screen can see changes:
 * the worker applies exactly the writes the old code applied inline, in the same order, and the main thread
 * calls gs_sync (wait until the queue is empty) before it reads anything the worker writes: local memory
 * (local-to-host transfers) and the transfer state. The PCRTC read-out goes through the queue itself
 * (gs_queue_readout): the worker reaches it after the field's drawing and before anything written later.
 *
 * The SIGNAL, FINISH and LABEL writes (registers 0x60-0x62) only touch the privileged-register state, which the
 * main thread owns, so they are handled at once (in the same place relative to the other writes as before: the
 * drawing never depended on them).
 *
 * PCX_GS_THREAD=0 turns the thread off: every write is then applied at once, as before.
 *
 * The drawing itself can go further, to several band threads (gs_draw.c, PCX_GS_THREADS): this thread then only sets
 * up each primitive and hands it over. gs_sync also waits for the band threads, and this thread hands over what it
 * has set up (gs_bands_flush) before it says how far it has got.
 *
 * The queue holds one producer (the main thread) and one consumer (the worker). The producer publishes its write
 * position every 64 entries and at every sync; the worker publishes how far it has got every 256 entries and when
 * it runs dry. x64 keeps stores in order, and /volatile:ms (the MSVC default) gives volatile accesses acquire and
 * release meaning, so volatile positions are enough; the one place that needs a full barrier is the sleep
 * hand-shake below (a LOCK-prefixed exchange: the same barrier as MFENCE, and cheaper). */
#include <stdlib.h>
#include <windows.h>
#include <intrin.h>
#include "ps2_hw.h"
#include "gs_draw.h"
#include "gs_queue.h"

#define QSIZE GS_QSIZE
typedef GsQEnt Ent;
GsQEnt g_gsq[GS_QSIZE];                           /* the queue (gs_queue.h: gs_put writes it directly) */
int g_gsq_on;
#define g_q g_gsq
/* each position on a cache line of its own (a 64-byte struct): the side that writes one does not take the other
 * side's line away */
typedef struct { __declspec(align(64)) volatile uint64_t v; } Line;
static Line g_head_l, g_tail_l;
#define g_head g_head_l.v                         /* published by the producer */
#define g_tail g_tail_l.v                         /* published by the worker: entries before this are applied */
GsQProd g_gsq_prod;
#define g_pend g_gsq_prod.pend                    /* the producer's own write position (>= g_head) */
#define g_tail_seen g_gsq_prod.tail_seen          /* the producer's last look at g_tail (<= g_tail): the room check reads it */
static volatile LONG g_asleep;                    /* the worker is waiting on g_wake */
static HANDLE g_wake;
static volatile LONG g_mwait;                     /* the main thread is waiting on g_done for g_tail to reach g_mwant */
static volatile uint64_t g_mwant;
static HANDLE g_done;
static volatile LONGLONG g_busy_q;                /* QPC ticks the worker spent applying writes (stats only) */
static LONGLONG g_wait_q;                         /* QPC ticks the main thread spent in wait_for (stats only) */
static int g_mode;                                /* 0 not started, 1 threaded, 2 off (inline) */

/* the worker says how far it has got, and wakes the main thread if it is waiting for that */
static void tail_out(uint64_t t) {
    InterlockedExchange64((volatile LONG64 *)&g_tail, (LONG64)t);   /* a full barrier: g_tail is out before we look at g_mwait (see wait_for) */
    if (g_mwait && t >= g_mwant && InterlockedExchange(&g_mwait, 0)) SetEvent(g_done);
}

static DWORD WINAPI worker(LPVOID arg) {
    uint64_t t = 0;
    (void)arg;
    for (;;) {
        uint64_t h = g_head;
        if (t == h) {                             /* nothing to do: say how far we are, then wait for more */
            int spins;
            gs_bands_flush();                     /* the drawing it queued goes to the band threads first (gs_draw.c) */
            tail_out(t);
            for (spins = 0; spins < 20000 && g_head == t; spins++) _mm_pause();
            if (g_head == t) {
                InterlockedExchange(&g_asleep, 1);    /* a full barrier: the producer sees g_asleep or we see its g_head */
                if (g_head == t) WaitForSingleObject(g_wake, 2);
                InterlockedExchange(&g_asleep, 0);
            }
            continue;
        }
        LARGE_INTEGER b0, b1;
        QueryPerformanceCounter(&b0);
        while (t != h) {
            const Ent *e = &g_q[t & (QSIZE - 1)];
            gs_exec_reg((int)e->reg, e->v);
            t++;
            if (!(t & 255)) { gs_bands_flush(); tail_out(t); }
        }
        QueryPerformanceCounter(&b1);
        g_busy_q += b1.QuadPart - b0.QuadPart;
    }
    return 0;
}

static void publish(void) {
    InterlockedExchange64((volatile LONG64 *)&g_head, (LONG64)g_pend);   /* a full barrier: the position is out before we look at g_asleep (see the worker) */
    if (g_asleep && InterlockedExchange(&g_asleep, 0)) SetEvent(g_wake);   /* once per sleep, not at every publish */
}

static void start(void) {
    const char *e = getenv("PCX_GS_THREAD");
    g_mode = 2;
    if (e && *e == '0') return;
    g_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_done = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!g_wake || !g_done) return;
    if (!CreateThread(NULL, 0, worker, NULL, 0, NULL)) return;
    g_mode = 1;
    g_gsq_on = 1;
}

/* Wait for the worker to get through everything published: spin a little, then sleep until the worker says it has
 * got there (tail_out), so the main thread wakes as soon as it is done instead of at the next scheduler tick (a Sleep(1)
 * here overslept by up to a millisecond each time). The 2 ms timeout only guards against a lost wake-up. */
static void wait_for(uint64_t target_tail_at_least) {
    unsigned spins = 0;
    LARGE_INTEGER w0, w1;
    if (g_tail >= target_tail_at_least) return;
    QueryPerformanceCounter(&w0);
    while (g_tail < target_tail_at_least) {
        if (++spins < 4000) { _mm_pause(); continue; }
        g_mwant = target_tail_at_least;
        InterlockedExchange(&g_mwait, 1);         /* a full barrier: the worker sees g_mwait or we see its g_tail */
        if (g_tail < target_tail_at_least) WaitForSingleObject(g_done, 2);
        InterlockedExchange(&g_mwait, 0);
    }
    QueryPerformanceCounter(&w1);
    g_wait_q += w1.QuadPart - w0.QuadPart;
}

/* milliseconds since the last call: the worker's busy time and the time the main thread waited for it */
void gs_thread_times(double *busy_ms, double *wait_ms) {
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    *busy_ms = (double)g_busy_q * 1000.0 / (double)f.QuadPart; g_busy_q = 0;
    *wait_ms = (double)g_wait_q * 1000.0 / (double)f.QuadPart; g_wait_q = 0;
    {   /* PCX_GS_STATS=1: the band threads' figures in the log, with each status line */
        static int stats = -1;
        int n; double bb, bd, bw; long long cmds, waits, deps, serial, snap, moved;
        if (stats < 0) { const char *e = getenv("PCX_GS_STATS"); stats = e && *e == '1'; }
        gs_bands_stats(&n, &bb, &bd, &bw, &cmds, &waits, &deps, &serial, &snap, &moved);
        if (stats) LOG("gs: %d drawing threads, busy %.1f ms in all (%.1f of it waiting for each other), GS thread waited %.1f ms for them, %lld commands, %lld waits, %lld carried, %lld drawn alone, %lld from a copy, %lld strips moved (since the last line)", n, bb, bd, bw, cmds, waits, deps, serial, snap, moved);
    }
}

static void push(int reg, uint64_t v) {
    Ent *e;
    if (g_pend - g_tail_seen >= QSIZE && g_pend - (g_tail_seen = g_tail) >= QSIZE) {   /* full: let the worker catch up */
        publish();
        wait_for(g_pend - QSIZE + 1);
        g_tail_seen = g_tail;
    }
    e = &g_q[g_pend & (QSIZE - 1)];
    e->v = v; e->reg = (uint32_t)reg;
    g_pend++;
    if (!(g_pend & 63)) publish();
}

void gs_write_reg(int reg, uint64_t v) {
    if (reg >= 0x60 && reg <= 0x62) { gs_priv_event(reg, v); return; }   /* SIGNAL, FINISH, LABEL: main-thread state only */
    if (!g_mode) start();
    if (g_mode == 2) { gs_exec_reg(reg, v); return; }
    push(reg, v);
}

int gs_queue_on(void) { return g_gsq_on; }
void gs_queue_readout(void) { push(GS_REG_READOUT, 0); publish(); }

void gs_write_hwreg(uint64_t v) { gs_write_reg(0x54, v); }

void gs_sync(void) {
    if (g_mode == 1) {
        if (g_head != g_pend) publish();
        wait_for(g_pend);
    } else gs_bands_flush();                     /* here the main thread is the dispatching thread */
    g_wait_q += gs_bands_sync();                  /* and the band threads' drawing (gs_draw.c) */
}
