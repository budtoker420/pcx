/* Root counters (timers 0-2) and the video frame clock. Counters are
 * evaluated lazily from the cycle count; IRQs are scheduled as events.
 *
 * Video timing (public hardware documentation):
 *  - the GPU runs from the console's own video clock, 53.203425 MHz on PAL
 *    consoles and 53.693175 MHz on NTSC ones, whatever video mode is set;
 *  - a line is 3406 video clocks in PAL mode and 3413 in NTSC mode;
 *  - a field is 314 lines (PAL) or 263 (NTSC), 312.5 / 262.5 interlaced.
 * So a PAL console shows 49.76 fields per second in PAL mode (49.99
 * interlaced) and an NTSC console 59.83 (59.94 interlaced). */
#include "psx.h"

typedef struct Timer {
    uint32_t mode, target;
    int64_t base;         /* raw counter value at base_cyc (-1: the second 0 after a target reset) */
    uint64_t base_cyc;
    int irq_fired;        /* one-shot mode latch */
    int stopped;
    int free_run;         /* sync mode 3: the blank has come, counting freely */
} Timer;

static Timer tm[3];
static uint64_t frame_start;
static uint64_t frame_count;
int g_flips;

#define VCLK_PAL 53203425.0
#define VCLK_NTSC 53693175.0
#define DISPLAY_VCLK 2560      /* default horizontal display range, GP1(06h) 260h..C60h */

/* The console's region (video clock) comes from the disc at boot. The mode
 * (PAL/NTSC lines, interlace) follows GP1(08h) bits 3 and 5; the dot clock
 * divider (video clocks per pixel) its horizontal resolution: 10 (256 px),
 * 8 (320), 7 (368), 5 (512), 4 (640). */
static int vid_clk_pal = 1;      /* console region */
static int vid_pal = 1, vid_interlace;
static int vid_dot_div = 8;
static uint32_t vid_lines;       /* whole lines per field */
static uint64_t line16;          /* CPU cycles per line, 16.16 fixed point */
static uint64_t field16;         /* CPU cycles per field, 16.16 */
static uint64_t field_frac;      /* fraction carried from field to field */
static uint32_t field_cyc;       /* length of the current field in whole cycles */

int video_pal(void) { return vid_pal; }
uint32_t video_frame_cycles(void) { return field_cyc; }

static double cpu_per_vclk(void) { return (double)CPU_HZ / (vid_clk_pal ? VCLK_PAL : VCLK_NTSC); }
static uint32_t vclk_per_line(void) { return vid_pal ? 3406 : 3413; }

static void video_recalc(void) {
    uint32_t half_lines = vid_pal ? (vid_interlace ? 625 : 628) : (vid_interlace ? 525 : 526);
    vid_lines = half_lines / 2;
    line16 = (uint64_t)(vclk_per_line() * cpu_per_vclk() * 65536.0 + 0.5);
    field16 = line16 * half_lines / 2;
    field_cyc = (uint32_t)((field16 + field_frac) >> 16);
}

/* cycles per tick in 16.16 fixed point */
static uint64_t tick_div(int n) {
    uint32_t src = (tm[n].mode >> 8) & 3;
    switch (n) {
    case 0: return (src & 1) ? (uint64_t)(cpu_per_vclk() * vid_dot_div * 65536.0 + 0.5) : 65536;   /* dot clock */
    case 1: return (src & 1) ? line16 : 65536;                                                        /* hblank */
    default: return (src & 2) ? 8 * 65536 : 65536;
    }
}

/* Blanking windows for the sync modes, as [start, start + len) repeating
 * every period from frame_start (the start of VBlank), in 16.16 cycles.
 * VBlank lasts the lines outside the usual 240 (NTSC) / 288 (PAL) visible
 * ones; HBlank the part of each line outside the default display range
 * (2560 video clocks), starting with the line. */
static void blank_window(int n, int64_t *period, int64_t *len) {
    if (n == 0) { *period = (int64_t)line16; *len = (int64_t)(line16 * (vclk_per_line() - DISPLAY_VCLK) / vclk_per_line()); }
    else { *period = (int64_t)field16; *len = (int64_t)(vid_lines - (vid_pal ? 288 : 240)) * (int64_t)line16; }
}
static int64_t floor_div(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
static int64_t rel16(uint64_t t) { return (int64_t)(t - frame_start) * 65536; }
static uint64_t abs_cyc(int64_t r16) { return frame_start + (uint64_t)floor_div(r16 + 65535, 65536); }   /* first cycle at or after */
/* cycles of blanking in [frame_start, t) (negative before frame_start) */
static int64_t blank_upto(int n, uint64_t t) {
    int64_t P, L, d = rel16(t), k;
    blank_window(n, &P, &L);
    k = floor_div(d, P);
    int64_t r = d - k * P;
    return floor_div(k * L + (r < L ? r : L), 65536);
}
static uint64_t last_blank_start(int n, uint64_t t) {   /* latest blank start <= t */
    int64_t P, L;
    blank_window(n, &P, &L);
    return abs_cyc(floor_div(rel16(t), P) * P);
}

/* Timers 0 and 1 with sync enabled (mode bit 0; bits 1-2 the sync mode):
 * 0 = pause during the blank, 1 = reset to 0 at the blank, 2 = count only
 * during the blank, from 0 (the counter reads 0 outside it, as measured on
 * the console), 3 = wait for the blank, then run freely.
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
        uint64_t s0 = last_blank_start(n, now), e0 = s0 + (uint64_t)(L >> 16);
        if (now >= e0) {                                   /* outside the blank */
            if (e0 > b) *from_zero = 1;                    /* a blank ended since base: back at 0 */
            return 0;
        }
        if (s0 > b) { *from_zero = 1; return now - s0; }
        return now - b;
    }
    default: {
        if (t->free_run) return now - b;
        uint64_t s0 = last_blank_start(n, b);
        if (s0 < b) s0 = abs_cyc(floor_div(rel16(b), P) * P + P);   /* the first blank start after base */
        if (now < s0) return 0;
        t->free_run = 1;
        return now - s0;
    }
    }
}

/* Ticks since base_cyc. Timer 1 counting HBlanks counts line starts, so the
 * count does not depend on when the counter was written. */
static uint64_t ticks_since(int n, uint64_t now, int *from_zero) {
    Timer *t = &tm[n];
    *from_zero = 0;
    if (n < 2 && (t->mode & 1)) return (sync_cycles(n, now, from_zero) << 16) / tick_div(n);
    if (n == 1 && (t->mode & 0x100))
        return (uint64_t)(floor_div(rel16(now), (int64_t)line16) - floor_div(rel16(t->base_cyc), (int64_t)line16));
    return ((now - t->base_cyc) << 16) / tick_div(n);
}

static int zret(int n) { return (tm[n].mode & 8) && tm[n].target; }

/* Raw counter value. With reset at target (mode bit 3) the counter counts
 * up to the target included, then reads 0 for two ticks: the raw value runs
 * -1, 0, 1 .. target. Past FFFFh it wraps to 0 (0 for one tick). Sets the
 * reached flags (mode bits 11/12). */
static int64_t timer_raw(int n, uint64_t now) {
    Timer *t = &tm[n];
    if (t->stopped) return t->base;
    int from_zero;
    uint64_t ticks = ticks_since(n, now, &from_zero);
    int64_t v = (from_zero ? 0 : t->base) + (int64_t)ticks;
    if (zret(n)) {
        int64_t T = t->target;
        if (v >= T) t->mode |= 0x800;
        if (v > T) v = (v - (T + 1)) % (T + 2) - 1;
    } else {
        if (v > 0xFFFF) { t->mode |= (t->mode & 8) ? 0x800 : 0x1000; v %= 0x10000; }
        if (v >= t->target && t->target) t->mode |= 0x800;
    }
    return v;
}

static uint32_t timer_value(int n, uint64_t now) {
    int64_t v = timer_raw(n, now);
    return v < 0 ? 0 : (uint32_t)v;
}

static void timer_rebase(int n, uint64_t now) {
    tm[n].base = timer_raw(n, now);
    tm[n].base_cyc = now;
}

/* Cycles until the counter has advanced by count ticks (at least 1). */
static uint64_t cycles_for(int n, uint64_t now, uint64_t count) {
    Timer *t = &tm[n];
    if (count == 0) return 1;
    if (n == 1 && (t->mode & 0x101) == 0x100) {          /* free-running HBlank count: line starts */
        int64_t k = floor_div(rel16(now), (int64_t)line16) + (int64_t)count;
        uint64_t at = abs_cyc(k * (int64_t)line16);
        return at > now ? at - now : 1;
    }
    uint64_t dt = (count * tick_div(n) + 0xFFFF) >> 16;
    return dt ? dt : 1;
}

static void timer_event(uint64_t when);
static const int ev_id[3] = { EV_TIMER0, EV_TIMER1, EV_TIMER2 };

static void timer_schedule(int n, uint64_t now) {
    Timer *t = &tm[n];
    sched_cancel(ev_id[n]);
    int on_target = (t->mode >> 4) & 1, on_ffff = (t->mode >> 5) & 1;
    if (t->stopped || !(on_target || on_ffff)) return;
    if (t->irq_fired && !(t->mode & 0x40)) return;
    int64_t cur = timer_raw(n, now), T = t->target;
    int64_t count;
    if (on_target && T > cur) count = T - cur;
    else if (on_ffff && !zret(n)) count = 0xFFFF - cur;
    else if (on_target) count = T - cur + (zret(n) ? T + 2 : 0x10000);
    else return;
    sched_set(ev_id[n], now + cycles_for(n, now, (uint64_t)count), timer_event);
}

static void timer_event(uint64_t when) {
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
                /* Mode bit 7: toggle mode flips the IRQ line (bit 10) at every event and
                 * the interrupt comes when it falls (1 -> 0), so every second event.
                 * Pulse mode pulses it low for a few cycles: the IRQ comes at every event
                 * and bit 10 reads 1 (psx-spx "Timer Counter Mode"). */
                if (t->mode & 0x80) {
                    t->mode ^= 0x400;
                    if (!(t->mode & 0x400)) irq_raise(IRQ_TMR0 + n);
                } else irq_raise(IRQ_TMR0 + n);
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
    return (int)((((uint64_t)(g_cpu.cyc - frame_start) << 16) / line16) % vid_lines);
}
uint64_t video_frame(void) { return frame_count; }

static void vblank_event(uint64_t when) {
    frame_start = when;
    frame_count++;
    field_frac = (field16 + field_frac) & 0xFFFF;
    field_cyc = (uint32_t)((field16 + field_frac) >> 16);
    sched_set(EV_VBLANK, when + field_cyc, vblank_event);
    irq_raise(IRQ_VBLANK);
    { extern int g_flips; if (frame_count % 250 == 0) { extern int g_xa_sectors, g_xa_skipped, g_xa_peak_in, g_xa_peak_out; LOG("frame %llu: game fps = %.1f  xa decoded %d skipped %d peak in %d out %d", (unsigned long long)frame_count, g_flips * ((double)CPU_HZ * 65536.0 / field16) / 250.0, g_xa_sectors, g_xa_skipped, g_xa_peak_in, g_xa_peak_out); g_xa_sectors = g_xa_skipped = g_xa_peak_in = g_xa_peak_out = 0; g_flips = 0; } }
    if (frame_count % 50 == 0) { extern void dbg_report_hot(void); dbg_report_hot(); }
    gpu_vblank();
    spu_run(when);
    bios_vblank_pads();
    host_present();
    host_frame_pace();
    if (host_quit_requested()) exit(0);
}

static void log_timing(const char *why) {
    LOG("video: %s: %s console, %s%s timing (%u%s lines, %.3f Hz)", why, vid_clk_pal ? "PAL" : "NTSC",
        vid_pal ? "PAL" : "NTSC", vid_interlace ? " interlaced" : "", vid_lines, vid_interlace ? ".5" : "",
        (double)CPU_HZ * 65536.0 / field16);
}

/* GP1(08h): bit 3 selects PAL/NTSC lines, bit 5 interlace, bits 0-1 and 6
 * the dot clock. Timers that count a changed clock (or sync to a changed
 * blank) are rebased first, so what they counted keeps the old rate. */
void video_set_mode(uint32_t m) {
    static const int divs[4] = { 10, 8, 5, 4 };
    uint64_t now = g_cpu.cyc;
    int pal = (m >> 3) & 1, il = (m >> 5) & 1, div = (m & 0x40) ? 7 : divs[m & 3];
    int lines_change = pal != vid_pal || il != vid_interlace;
    if (!lines_change && div == vid_dot_div) return;
    int t0 = ((tm[0].mode & 0x100) && div != vid_dot_div) || (lines_change && (tm[0].mode & 0x101));
    int t1 = lines_change && (tm[1].mode & 0x101);
    if (t0) timer_rebase(0, now);
    if (t1) timer_rebase(1, now);
    vid_dot_div = div;
    if (lines_change) {
        int was_pal = vid_pal;
        vid_pal = pal; vid_interlace = il;
        video_recalc();
        if (pal != was_pal) log_timing("GP1(08h)");
        uint64_t next = frame_start + field_cyc;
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
    field_frac = 0;
    vid_clk_pal = vid_pal = !(g_game && serial_is_ntsc(g_game->serial));
    vid_interlace = 0;
    vid_dot_div = 8;
    video_recalc();
    log_timing("from the disc region");
    sched_set(EV_VBLANK, field_cyc, vblank_event);
}
