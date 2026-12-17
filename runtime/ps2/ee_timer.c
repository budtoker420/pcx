/* EE timers 0-3: COUNT, MODE, COMP, HOLD (timers 0 and 1), the four clock
 * selects, gate (HBLANK/VBLANK, four gate modes), zero-return, compare and
 * overflow flags (write 1 to clear) and their edge-triggered interrupts
 * (INTC bits 9-12).
 *
 * Sources: ps2tek "Timers" (register layout, clock selects, gate bits, flags,
 * edge-triggered interrupts, scanline lengths: NTSC 9370 and PAL 9436 bus
 * cycles, 262 and 312 scanlines per frame) and ps2sdk public headers
 * (interrupt cause numbers).
 *
 * Timing: the bus clock is 147.456 MHz = EE clock / 2; clock select 1 divides
 * that by 16 and 2 by 256; HBLANK is one pulse per scanline. The scanline
 * follows the video mode the program set with SetGsCrt (g_gs_vmode): PAL
 * (mode 3) 9436 bus cycles = 18872 EE cycles, anything else the NTSC 9370 =
 * 18740 (the VESA and DTV modes are not modelled). The line counter restarts
 * at the start of every video field (timer_vblank(0), the VBLANK end).
 * The counters follow the EE's executed cycles between calls to timer_run, so
 * a program polling COUNT sees it move smoothly.
 *
 * Approximations: the HBLANK gate is treated as a pulse per line (modes 1-3
 * reset the counter on every line; mode 0 counts all the time); the VBLANK
 * gate level follows timer_vblank, which the core calls at the VBLANK start
 * (line 240, PAL 286) and end (line 0) of each field (ps2tek Timers, VBOFF and
 * VBON); HOLD is never written (there is no SBUS interrupt yet); a timer
 * interrupt from the middle of a slice reaches the kernel at its end. */
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"
#include "ps2_state.h"
#include "gs_priv.h"

/* EE cycles per scanline: NTSC 9370 bus cycles, PAL 9436 (ps2tek Timers) */
static int ee_per_line(void) { return g_gs_vmode == 3 ? 18872 : 18740; }

typedef struct Tm { uint32_t count, mode, comp, hold, acc; } Tm;
static Tm g_tm[4];
static uint64_t g_mark;       /* g_ee.cycles at the last sync */
static int g_credited;        /* EE cycles of the current slice already given to the timers */
static int g_line_acc, g_vblank;
static uint32_t g_pend;       /* timers whose interrupt is waiting for the kernel */

void timer_reset(void) {
    memset(g_tm, 0, sizeof g_tm);
    g_mark = g_ee.cycles; g_credited = 0; g_line_acc = 0; g_vblank = 0; g_pend = 0;
}

static void flag(int n, uint32_t flagbit, uint32_t enbit) {
    Tm *t = &g_tm[n];
    if (!(t->mode & flagbit)) {
        t->mode |= flagbit;
        if (t->mode & enbit) { ee_intc_raise(1u << (9 + n)); g_pend |= 1u << n; }
    }
}

static void count_ticks(int n, uint32_t k) {
    Tm *t = &g_tm[n];
    while (k) {
        uint32_t to_cmp = (t->comp - t->count) & 0xFFFF, to_ovf = 0x10000 - t->count;
        if (!to_cmp) to_cmp = 0x10000;
        uint32_t step = to_cmp < to_ovf ? to_cmp : to_ovf;
        if (step > k) { t->count += k; return; }
        k -= step;
        t->count += step;
        if (step == to_cmp) {
            flag(n, 0x400, 0x100);
            if (t->mode & 0x40) t->count = 0;          /* ZRET */
        }
        if (t->count == 0x10000) { t->count = 0; flag(n, 0x800, 0x200); }
    }
}

static void advance(int ee) {
    int per_line = ee_per_line();
    g_line_acc += ee;
    int lines = g_line_acc / per_line;
    g_line_acc %= per_line;
    if (lines) gs_priv_hsync();                        /* the GS's HSINT: one per line, so several lines in one call are one event */
    for (int n = 0; n < 4; n++) {
        Tm *t = &g_tm[n];
        if (!(t->mode & 0x80)) continue;               /* CUE: count enable */
        if (t->mode & 4) {                             /* gate */
            int vb = (t->mode >> 3) & 1, gm = (t->mode >> 4) & 3;
            if (vb && gm == 0 && g_vblank) continue;   /* mode 0: count only while the gate is low */
            if (!vb && gm && lines) t->count = 0;
        }
        uint32_t ticks;
        switch (t->mode & 3) {
        case 0: t->acc += (uint32_t)ee; ticks = t->acc / 2; t->acc %= 2; break;
        case 1: t->acc += (uint32_t)ee; ticks = t->acc / 32; t->acc %= 32; break;
        case 2: t->acc += (uint32_t)ee; ticks = t->acc / 512; t->acc %= 512; break;
        default: ticks = (uint32_t)lines; break;
        }
        if (ticks) count_ticks(n, ticks);
    }
}

static void sync(void) {
    int64_t d = (int64_t)(g_ee.cycles - g_mark);
    g_mark = g_ee.cycles;
    if (d > 0 && d <= 100000) { advance((int)d); g_credited += (int)d; }
}

uint32_t timer_io_rd(uint32_t a) {
    int n = (int)((a >> 11) & 3);
    sync();
    switch (a & 0x7F0) {
    case 0x00: return g_tm[n].count & 0xFFFF;
    case 0x10: return g_tm[n].mode;
    case 0x20: return g_tm[n].comp;
    case 0x30: return n < 2 ? g_tm[n].hold : 0;
    }
    return 0;
}

void timer_io_wr(uint32_t a, uint32_t v) {
    int n = (int)((a >> 11) & 3);
    Tm *t = &g_tm[n];
    sync();
    switch (a & 0x7F0) {
    case 0x00: t->count = v & 0xFFFF; break;
    case 0x10: t->mode = (v & 0x3FF) | (t->mode & 0xC00 & ~v); break;   /* flags: write 1 to clear */
    case 0x20: t->comp = v & 0xFFFF; break;
    case 0x30: if (n < 2) t->hold = v & 0xFFFF; break;
    }
}

void timer_run(int ee_cycles) {
    sync();
    int rem = ee_cycles - g_credited;
    g_credited = 0;
    if (rem > 0) advance(rem);
    g_mark = g_ee.cycles;
    if (g_pend) {
        uint32_t p = g_pend;
        g_pend = 0;
        for (int n = 0; n < 4; n++) if ((p >> n) & 1) ee_kernel_intc_irq(9 + n);
    }
}

void timer_vblank(int start) {
    sync();
    g_vblank = start;
    if (!start) g_line_acc = 0;
    for (int n = 0; n < 4; n++) {
        Tm *t = &g_tm[n];
        if (!(t->mode & 0x80) || !(t->mode & 4) || !((t->mode >> 3) & 1)) continue;
        int gm = (t->mode >> 4) & 3;
        if ((start && (gm == 1 || gm == 3)) || (!start && (gm == 2 || gm == 3))) t->count = 0;
    }
}

/* save states */
void ee_timer_state(StIO *s) {
    ST(s, g_tm); ST(s, g_mark); ST(s, g_credited); ST(s, g_line_acc); ST(s, g_vblank); ST(s, g_pend);
}
