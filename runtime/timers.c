/* Root counters (timers 0-2) and the video frame clock (PAL 50 Hz or NTSC
 * 60 Hz). Counters are evaluated lazily from the cycle count; IRQs are
 * scheduled as events. */
#include "psx.h"

typedef struct Timer {
    uint32_t mode, target;
    uint32_t base;        /* counter value at base_cyc */
    uint64_t base_cyc;    /* cycle (in fixed point ticks) of base */
    int irq_fired;        /* one-shot mode latch */
    int stopped;
    int free_run;         /* sync mode 3: the blank has come, counting freely */
} Timer;

static Timer tm[3];
static uint64_t frame_start;
static uint64_t frame_count;
int g_flips;

/* Video timing. The disc's region picks PAL or NTSC at boot; after that,
 * GP1(08h) bit 3 (GPUSTAT bit 20) decides, as on the console. The dot
 * clock divider (video clocks per pixel) follows the horizontal resolution
 * set with GP1(08h): 10 (256 px), 8 (320), 7 (368), 5 (512), 4 (640). */
static int vid_pal = 1;
static uint32_t vid_lines = PAL_LINES, vid_line_cyc = PAL_CYCLES_PER_LINE;
static int vid_dot_div = 8;

int video_pal(void) { return vid_pal; }
uint32_t video_frame_cycles(void) { return vid_lines * vid_line_cyc; }

/* cycles per tick in 16.16 fixed point */
static uint64_t tick_div(int n) {
    uint32_t src = (tm[n].mode >> 8) & 3;
    switch (n) {
    case 0: {                                                         /* dot clock */
        /* CPU cycles per video clock: PAL 5.09/8 (as before), NTSC 33.8688/53.693175 */
        double per_clk = vid_pal ? 5.09 / 8 : 33.8688 / 53.693175;
        return (src & 1) ? (uint64_t)(per_clk * vid_dot_div * 65536) : 65536;
    }
    case 1: return (src & 1) ? (uint64_t)vid_line_cyc * 65536 : 65536; /* hblank */
    default: return (src & 2) ? 8 * 65536 : 65536;
    }
}

/* Blanking windows for the sync modes, as [start, start + len) repeating
 * every period from frame_start (the start of VBlank). VBlank lasts the
 * lines outside the usual 240 (NTSC) / 288 (PAL) visible ones; HBlank about
 * a quarter of each line (853 of 3413 video clocks). */
static void blank_window(int n, int64_t *period, int64_t *len) {
    if (n == 0) { *period = vid_line_cyc; *len = (int64_t)vid_line_cyc * 853 / 3413; }
    else { *period = (int64_t)vid_lines * vid_line_cyc; *len = (int64_t)(vid_lines - (vid_pal ? 288 : 240)) * vid_line_cyc; }
}
static int64_t floor_div(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
/* cycles of blanking in [frame_start, t) (negative before frame_start) */
static int64_t blank_upto(int n, uint64_t t) {
    int64_t P, L, d = (int64_t)(t - frame_start), k;
    blank_window(n, &P, &L);
    k = floor_div(d, P);
    int64_t r = d - k * P;
    return k * L + (r < L ? r : L);
}
static uint64_t last_blank_start(int n, uint64_t t) {   /* latest blank start <= t */
    int64_t P, L;
    blank_window(n, &P, &L);
    return frame_start + (uint64_t)(floor_div((int64_t)(t - frame_start), P) * P);
}

/* Timers 0 and 1 with sync enabled (mode bit 0; bits 1-2 the sync mode):
 * 0 = pause during the blank, 1 = reset to 0 at the blank, 2 = reset at the
 * blank and count only during it, 3 = wait for the blank, then run freely.
 * Returns the cycles counted since base_cyc; *from_zero if the counter was
 * reset since then. */
static uint64_t sync_cycles(int n, uint64_t now, int *from_zero) {
    Timer *t = &tm[n];
    uint64_t b = t->base_cyc;
    int64_t P, L;
    blank_window(n, &P, &L);
    *from_zero = 0;
    switch ((t->mode >> 1) & 3) {
    case 0: return (now - b) - (uint64_t)(blank_upto(n, now) - blank_upto(n, b));
    case 1: {
        uint64_t s0 = last_blank_start(n, now);
        if (s0 > b) { *from_zero = 1; return now - s0; }
        return now - b;
    }
    case 2: {
        uint64_t s0 = last_blank_start(n, now);
        if (s0 > b) { *from_zero = 1; return (int64_t)(now - s0) < L ? now - s0 : (uint64_t)L; }
        return (uint64_t)(blank_upto(n, now) - blank_upto(n, b));
    }
    default: {
        if (t->free_run) return now - b;
        uint64_t s0 = last_blank_start(n, b);
        if (s0 < b) s0 += (uint64_t)P;                     /* the first blank start at or after base */
        if (now < s0) return 0;
        t->free_run = 1;
        return now - s0;
    }
    }
}

static uint32_t wrap_point(int n) {
    return (tm[n].mode & 8) ? (tm[n].target ? tm[n].target : 0xFFFF) : 0xFFFF;
}

static uint32_t timer_value(int n, uint64_t now) {
    Timer *t = &tm[n];
    if (t->stopped) return t->base;
    uint64_t v;
    if (n < 2 && (t->mode & 1)) {
        int from_zero;
        uint64_t cyc = sync_cycles(n, now, &from_zero);
        v = (from_zero ? 0 : t->base) + ((cyc << 16) / tick_div(n));
    } else {
        uint64_t ticks = ((now - t->base_cyc) << 16) / tick_div(n);
        v = t->base + ticks;
    }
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
        tm[n].free_run = 0;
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
    return (int)((g_cpu.cyc - frame_start) / vid_line_cyc) % vid_lines;
}
uint64_t video_frame(void) { return frame_count; }

static void vblank_event(uint64_t when) {
    frame_start = when;
    frame_count++;
    sched_set(EV_VBLANK, when + video_frame_cycles(), vblank_event);
    irq_raise(IRQ_VBLANK);
    { extern int g_flips; if (frame_count % 250 == 0) { extern int g_xa_sectors, g_xa_skipped, g_xa_peak_in, g_xa_peak_out; LOG("frame %llu: game fps = %.1f  xa decoded %d skipped %d peak in %d out %d", (unsigned long long)frame_count, g_flips * (vid_pal ? 50 : 60) / 250.0, g_xa_sectors, g_xa_skipped, g_xa_peak_in, g_xa_peak_out); g_xa_sectors = g_xa_skipped = g_xa_peak_in = g_xa_peak_out = 0; g_flips = 0; } }
    if (frame_count % 50 == 0) { extern void dbg_report_hot(void); dbg_report_hot(); }
    gpu_vblank();
    spu_run(when);
    bios_vblank_pads();
    host_present();
    host_frame_pace();
    if (host_quit_requested()) exit(0);
}

static void video_set_pal(int pal) {
    vid_pal = pal;
    vid_lines = pal ? PAL_LINES : NTSC_LINES;
    vid_line_cyc = pal ? PAL_CYCLES_PER_LINE : NTSC_CYCLES_PER_LINE;
}

/* GP1(08h): bit 3 selects PAL/NTSC timing, bits 0-1 and 6 the dot clock.
 * Timers that count a changed clock (or sync to a changed blank) are
 * rebased first, so what they counted keeps the old rate. */
void video_set_mode(uint32_t m) {
    static const int divs[4] = { 10, 8, 5, 4 };
    uint64_t now = g_cpu.cyc;
    int pal = (m >> 3) & 1, div = (m & 0x40) ? 7 : divs[m & 3];
    if (pal == vid_pal && div == vid_dot_div) return;
    int t0 = ((tm[0].mode & 0x100) && div != vid_dot_div) || (pal != vid_pal && (tm[0].mode & 0x101));
    int t1 = pal != vid_pal && (tm[1].mode & 0x101);
    if (t0) timer_rebase(0, now);
    if (t1) timer_rebase(1, now);
    vid_dot_div = div;
    if (pal != vid_pal) {
        video_set_pal(pal);
        LOG("video: GP1(08h) selects %s timing (%u lines, %.2f Hz)", pal ? "PAL" : "NTSC", vid_lines,
            (double)CPU_HZ / video_frame_cycles());
        uint64_t next = frame_start + video_frame_cycles();
        sched_set(EV_VBLANK, next > now ? next : now + 1, vblank_event);
    }
    if (t0) timer_schedule(0, now);
    if (t1) timer_schedule(1, now);
}

/* Region from the serial's prefix: Sony's European codes are PAL; the
 * US, Japanese and Asian ones are NTSC. Unknown serials keep PAL. */
static int serial_is_ntsc(const char *s) {
    static const char *const ntsc[] = { "SLUS", "SCUS", "SLPS", "SCPS", "SLPM", "SCPM", "SIPS", "SLKA",
                                        "SCKA", "PAPX", "PCPX", "SCAJ", "SLAJ", "PBPX", "SLPH", "SCZS" };
    for (size_t i = 0; i < sizeof ntsc / sizeof ntsc[0]; i++)
        if (!_strnicmp(s, ntsc[i], 4)) return 1;
    return 0;
}

void timers_init(void) {
    memset(tm, 0, sizeof tm);
    for (int i = 0; i < 3; i++) tm[i].mode = 0x400;
    frame_start = 0;
    video_set_pal(!(g_game && serial_is_ntsc(g_game->serial)));
    vid_dot_div = 8;
    LOG("video: %s timing from the disc region (%u lines, %.2f Hz)", vid_pal ? "PAL" : "NTSC", vid_lines,
        (double)CPU_HZ / video_frame_cycles());
    sched_set(EV_VBLANK, video_frame_cycles(), vblank_event);
}
