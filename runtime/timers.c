/* Root counters (timers 0-2) and the PAL video frame clock. Counters are
 * evaluated lazily from the cycle count; IRQs are scheduled as events. */
#include "psx.h"

typedef struct Timer {
    uint32_t mode, target;
    uint32_t base;        /* counter value at base_cyc */
    uint64_t base_cyc;    /* cycle (in fixed point ticks) of base */
    int irq_fired;        /* one-shot mode latch */
    int stopped;
} Timer;

static Timer tm[3];
static uint64_t frame_start;
static uint64_t frame_count;
int g_flips;

/* cycles per tick in 16.16 fixed point */
static uint64_t tick_div(int n) {
    uint32_t src = (tm[n].mode >> 8) & 3;
    switch (n) {
    case 0: return (src & 1) ? (uint64_t)(5.09 * 65536) : 65536;      /* dotclock (320 px) */
    case 1: return (src & 1) ? (uint64_t)PAL_CYCLES_PER_LINE * 65536 : 65536; /* hblank */
    default: return (src & 2) ? 8 * 65536 : 65536;
    }
}

static uint32_t wrap_point(int n) {
    return (tm[n].mode & 8) ? (tm[n].target ? tm[n].target : 0xFFFF) : 0xFFFF;
}

static uint32_t timer_value(int n, uint64_t now) {
    Timer *t = &tm[n];
    if (t->stopped) return t->base;
    uint64_t ticks = ((now - t->base_cyc) << 16) / tick_div(n);
    uint64_t v = t->base + ticks;
    uint32_t wp = wrap_point(n);
    if (v > wp) {
        /* past the reset point: record flags and wrap */
        if (t->mode & 8) t->mode |= 0x800; else t->mode |= 0x1000;
        v = v % ((uint64_t)wp + 1);
    }
    if (v >= t->target && t->target) t->mode |= 0x800;
    return (uint32_t)v;
}

static void timer_rebase(int n, uint64_t now) {
    tm[n].base = timer_value(n, now);
    tm[n].base_cyc = now;
}

static void timer_event(uint64_t when);
static const int ev_id[3] = { EV_TIMER0, EV_TIMER1, EV_TIMER2 };

static void timer_schedule(int n, uint64_t now) {
    Timer *t = &tm[n];
    sched_cancel(ev_id[n]);
    int on_target = (t->mode >> 4) & 1, on_ffff = (t->mode >> 5) & 1;
    if (t->stopped || !(on_target || on_ffff)) return;
    if (t->irq_fired && !(t->mode & 0x40)) return;
    uint32_t cur = timer_value(n, now);
    uint32_t goal;
    if (on_target && t->target > cur) goal = t->target;
    else if (on_ffff && !(t->mode & 8)) goal = 0xFFFF;
    else if (on_target) goal = t->target + ((t->mode & 8) ? (wrap_point(n) + 1) : 0x10000);
    else return;
    uint64_t dt = (((uint64_t)(goal - cur)) * tick_div(n) + 0xFFFF) >> 16;
    if (dt == 0) dt = 1;
    sched_set(ev_id[n], now + dt, timer_event);
}

static void timer_event(uint64_t when) {
    for (int n = 0; n < 3; n++) {
        (void)when;
    }
    uint64_t now = g_cpu.cyc > when ? g_cpu.cyc : when;
    for (int n = 0; n < 3; n++) {
        Timer *t = &tm[n];
        int on_target = (t->mode >> 4) & 1, on_ffff = (t->mode >> 5) & 1;
        if (t->stopped || !(on_target || on_ffff)) continue;
        uint32_t v = timer_value(n, now);
        if ((on_target && (t->mode & 0x800)) || (on_ffff && (t->mode & 0x1000)) ||
            (on_target && v >= t->target)) {
            if (!t->irq_fired || (t->mode & 0x40)) {
                t->irq_fired = 1;
                irq_raise(IRQ_TMR0 + n);
            }
        }
        timer_rebase(n, now);
        timer_schedule(n, now);
    }
}

uint32_t timers_read(uint32_t r) {
    int n = (r >> 4) & 3;
    if (n > 2) return 0;
    uint64_t now = g_cpu.cyc;
    switch (r & 0xC) {
    case 0: return timer_value(n, now) & 0xFFFF;
    case 4: {
        timer_value(n, now);
        uint32_t m = tm[n].mode;
        tm[n].mode &= ~0x1800u;
        return m;
    }
    case 8: return tm[n].target;
    }
    return 0;
}

void timers_write(uint32_t r, uint32_t v) {
    int n = (r >> 4) & 3;
    LOGN(3, "timer%d reg %X = %04X", n, r & 0xC, v);
    if (n > 2) return;
    uint64_t now = g_cpu.cyc;
    switch (r & 0xC) {
    case 0:
        tm[n].base = v & 0xFFFF;
        tm[n].base_cyc = now;
        break;
    case 4:
        tm[n].mode = (v & 0x3FF) | 0x400;
        tm[n].base = 0;
        tm[n].base_cyc = now;
        tm[n].irq_fired = 0;
        tm[n].stopped = (n == 2 && (v & 1) && (((v >> 1) & 3) == 0 || ((v >> 1) & 3) == 3));
        break;
    case 8:
        timer_rebase(n, now);
        tm[n].target = v & 0xFFFF;
        break;
    }
    timer_schedule(n, now);
}

/* --------------------------------------------------------------- video */
int video_line(void) {
    return (int)((g_cpu.cyc - frame_start) / PAL_CYCLES_PER_LINE) % PAL_LINES;
}
uint64_t video_frame(void) { return frame_count; }

static void vblank_event(uint64_t when) {
    frame_start = when;
    frame_count++;
    sched_set(EV_VBLANK, when + PAL_CYCLES_PER_FRAME, vblank_event);
    irq_raise(IRQ_VBLANK);
    { extern int g_flips; if (frame_count % 250 == 0) { extern int g_xa_sectors, g_xa_skipped, g_xa_peak_in, g_xa_peak_out; LOG("frame %llu: game fps = %.1f  xa decoded %d skipped %d peak in %d out %d", (unsigned long long)frame_count, g_flips / 5.0, g_xa_sectors, g_xa_skipped, g_xa_peak_in, g_xa_peak_out); g_xa_sectors = g_xa_skipped = g_xa_peak_in = g_xa_peak_out = 0; g_flips = 0; } }
    if (frame_count % 50 == 0) { extern void dbg_report_hot(void); dbg_report_hot(); }
    gpu_vblank();
    spu_run(when);
    bios_vblank_pads();
    host_present();
    host_frame_pace();
    if (host_quit_requested()) exit(0);
}

void timers_init(void) {
    memset(tm, 0, sizeof tm);
    for (int i = 0; i < 3; i++) tm[i].mode = 0x400;
    frame_start = 0;
    sched_set(EV_VBLANK, PAL_CYCLES_PER_FRAME, vblank_event);
}
