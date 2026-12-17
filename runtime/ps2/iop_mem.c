/* IOP I/O window: INTC, the DMA controller (channels 0-13, DPCR/DICR and
 * DPCR2/DICR2), the six root counters, the SBUS/SIF registers, the CDVD
 * registers (forwarded to cdvd.c), and safe stand-ins for SPU2, SIO2 and
 * DEV9 (round R6). Sources: ps2tek ("IOP" sections: memory map, interrupts,
 * DMA, timers), the PS1 hardware documentation the IOP is derived from
 * (psx-spx). No emulator source was used.
 *
 * Approximations: DMA transfers finish within one device step (CDVD, SIF and
 * the others move what they can per step; the bus is not timed); timer
 * gating (mode bits 0-2) is ignored. The pixel clock is 13.5 MHz in every
 * video mode (ps2tek); the HBLANK source (timers 1 and 3) counts NTSC or PAL
 * scanlines as the video mode set with SetGsCrt says (ps2tek Timers). */
#include <intrin.h>
#include "iop.h"
#include "ps2_state.h"
#include "gs_priv.h"

static uint32_t g_istat, g_imask, g_ictrl;
static uint32_t g_dpcr, g_dicr, g_dpcr2, g_dicr2, g_dmaen;
typedef struct IDma { uint32_t madr, bcr, chcr, tadr; int active; uint32_t left; } IDma;
static IDma g_dma[14];
static uint32_t g_dma_on;   /* bit ch: g_dma[ch].active (not stored in save states: rebuilt from g_dma when one loads) */
static int g_dma_irq_prev;

typedef struct ITimer { uint32_t count, mode, target; uint64_t frac; int wide, fired; } ITimer;
static ITimer g_tm[6];
static uint32_t g_dev9[0x40], g_io[0x800];
static uint32_t g_warned_pa[64]; static int g_warned_n;

void iop_intc_raise(int bit) { g_istat |= 1u << bit; }
void iop_intc_ack(int bit) { g_istat &= ~(1u << bit); }
uint32_t iop_intc_stat(void) { return g_istat; }
int iop_irq_line(void) { return (g_istat & g_imask) != 0 && (g_ictrl & 1); }
void iop_vblank(int start) { iop_intc_raise(start ? 0 : 11); hle_vblank(start); }

void iop_dev_reset(void) {
    g_istat = g_imask = 0; g_ictrl = 1;
    g_dpcr = 0x07654321u; g_dpcr2 = 0x07654321u; g_dicr = g_dicr2 = 0; g_dmaen = 1; g_dma_irq_prev = 0;
    memset(g_dma, 0, sizeof g_dma); g_dma_on = 0;
    memset(g_tm, 0, sizeof g_tm);
    for (int i = 3; i < 6; i++) g_tm[i].wide = 1;
    for (int i = 0; i < 6; i++) g_tm[i].mode = 0x400;
    sio2_reset(); memset(g_dev9, 0, sizeof g_dev9); memset(g_io, 0, sizeof g_io);
    g_warned_n = 0;
}

static void warn_reg(const char *what, uint32_t pa, uint32_t v) {
    for (int i = 0; i < g_warned_n; i++) if (g_warned_pa[i] == pa) return;
    if (g_warned_n < 64) g_warned_pa[g_warned_n++] = pa;
    LOG("iop: %s of unknown register %08X (%08X) ignored", what, pa, v);
}

/* ---- DMA controller */
static void dma_update_irq(void) {
    int m1 = (g_dicr >> 15 & 1) || ((g_dicr >> 23 & 1) && ((g_dicr >> 16) & (g_dicr >> 24) & 0x7F));
    int m2 = (g_dicr2 >> 15 & 1) || ((g_dicr2 >> 16) & (g_dicr2 >> 24) & 0x7F);
    int now = m1 || m2;
    if (now && !g_dma_irq_prev) iop_intc_raise(3);
    g_dma_irq_prev = now;
}
/* DICR2 has a slot per channel above 6: channels 8-13 use bits 0-5 of each field, channel 7 the seventh (the enable bit the SIF1 channel's driver sets is bit 18) */
static int dicr2_idx(int ch) { return ch == 7 ? 6 : ch - 8; }
void iop_dma_irq(int ch);
static void dma_done(int ch) {
    IDma *d = &g_dma[ch];
    d->chcr &= ~((1u << 24) | (1u << 28));
    d->active = 0; g_dma_on &= ~(1u << ch);
    if (ch < 7) g_dicr |= 1u << (24 + ch); else g_dicr2 |= 1u << (24 + dicr2_idx(ch));
    dma_update_irq();
}
/* a tag interrupt (SIF tag with IRQ bit): sets the channel's flag without ending it */
void iop_dma_irq(int ch) {
    if (ch < 7) g_dicr |= 1u << (24 + ch); else g_dicr2 |= 1u << (24 + dicr2_idx(ch));
    dma_update_irq();
}

static void dma_start(int ch) {
    IDma *d = &g_dma[ch];
    d->active = 1; g_dma_on |= 1u << ch;
    d->left = (d->bcr & 0xFFFF) * (d->bcr >> 16 ? d->bcr >> 16 : 1) * 4;   /* bytes (slice mode: block size x count words) */
    if (ch == 6) {   /* OTC: a reverse-linked list ending at MADR */
        uint32_t n = d->bcr & 0xFFFF ? d->bcr & 0xFFFF : 0x10000, a = d->madr & 0x1FFFFC;
        for (uint32_t i = 0; i < n; i++, a -= 4) iop_wr(a, 4, i == n - 1 ? 0xFFFFFFu : (a - 4) & 0xFFFFFFu);
        dma_done(6);
    }
}

/* the active channels in order 0-13, as a scan of every channel's flag would find them: the mask is read again after
 * each channel, so a higher channel that one of them starts still runs in the same step */
static void dma_step(void) {
    int ch = 0;
    for (uint32_t m = g_dma_on; m; m = g_dma_on & (~1u << ch)) {
        unsigned long b;
        _BitScanForward(&b, m);
        ch = (int)b;
        IDma *d = &g_dma[ch];
        if (ch == 2 || ch == 9 || ch == 10) {
            uint32_t regs[4] = { d->madr, d->bcr, d->chcr, d->tadr };
            int fin = sif_dma_run(ch, regs);
            d->madr = regs[0]; d->bcr = regs[1]; d->tadr = regs[3];
            if (fin) dma_done(ch);
        } else if (ch == 3) {   /* CDVD to RAM */
            uint8_t *p = iop_ptr(d->madr, d->left);
            if (!p) { LOG("iop: CDVD DMA to %08X is not RAM", d->madr); dma_done(3); continue; }
            int n = cdvd_dma_read(p, d->left);
            if (n > 0) { d->madr += (uint32_t)n; d->left -= (uint32_t)n; }
            if (!d->left) dma_done(3);
        } else if (ch == 4 || ch == 7) {   /* SPU2 core 0 / core 1 */
            uint8_t *p = iop_ptr(d->madr, d->left);
            if (!p) { LOG("iop: SPU2 DMA at %08X is not RAM", d->madr); dma_done(ch); continue; }
            uint32_t hw = d->left / 2;
            int n = (d->chcr & 1) ? spu2_dma_write(ch == 7, (const uint16_t *)p, hw) : spu2_dma_read(ch == 7, (uint16_t *)p, hw);
            if (n > 0) { d->madr += (uint32_t)n * 2; d->left -= (uint32_t)n * 2; }
            if (d->left < 2) { d->left = 0; dma_done(ch); }
        } else if (ch == 11 || ch == 12) {   /* SIO2: RAM to the transmit FIFO, the receive FIFO to RAM */
            uint8_t *p = iop_ptr(d->madr, d->left);
            if (!p) { LOG("iop: SIO2 DMA at %08X is not RAM", d->madr); dma_done(ch); continue; }
            int n = ch == 11 ? sio2_dma_in(p, (int)d->left) : sio2_dma_out(p, (int)d->left);
            d->madr += (uint32_t)n; d->left -= (uint32_t)n;
            if (!d->left) dma_done(ch);
        } else dma_done(ch);   /* DEV9, MDEC, PIO: complete at once */
    }
}

static uint32_t dma_rd(uint32_t a) {
    if (a == 0x10F0) return g_dpcr;
    if (a == 0x10F4) { uint32_t m = (g_dicr >> 15 & 1) || ((g_dicr >> 23 & 1) && ((g_dicr >> 16) & (g_dicr >> 24) & 0x7F)); return (g_dicr & 0x7FFFFFFFu) | (m ? 0x80000000u : 0); }
    if (a == 0x1570) return g_dpcr2;
    if (a == 0x1574) { uint32_t m = (g_dicr2 >> 15 & 1) || ((g_dicr2 >> 16) & (g_dicr2 >> 24) & 0x7F); return (g_dicr2 & 0x7FFFFFFFu) | (m ? 0x80000000u : 0); }
    if (a == 0x1578) return g_dmaen;
    int ch = -1, reg = 0;
    if (a >= 0x1080 && a < 0x10F0) { ch = (int)((a - 0x1080) >> 4); reg = (int)((a >> 2) & 3); }
    else if (a >= 0x1500 && a < 0x1570) { ch = 7 + (int)((a - 0x1500) >> 4); reg = (int)((a >> 2) & 3); }
    if (ch < 0 || ch > 13) return 0;
    IDma *d = &g_dma[ch];
    return reg == 0 ? d->madr : reg == 1 ? d->bcr : reg == 2 ? d->chcr : d->tadr;
}
static void dma_wr(uint32_t a, uint32_t v) {
    if (a == 0x10F0) { g_dpcr = v; return; }
    if (a == 0x10F4) { g_dicr = (v & 0x00FFFFFFu) | (g_dicr & 0x7F000000u & ~v); dma_update_irq(); return; }   /* flags: write 1 to clear */
    if (a == 0x1570) { g_dpcr2 = v; return; }
    if (a == 0x1574) { g_dicr2 = (v & 0x00FFFFFFu) | (g_dicr2 & 0x7F000000u & ~v); dma_update_irq(); return; }
    if (a == 0x1578) { g_dmaen = v; return; }
    int ch = -1, reg = 0;
    if (a >= 0x1080 && a < 0x10F0) { ch = (int)((a - 0x1080) >> 4); reg = (int)((a >> 2) & 3); }
    else if (a >= 0x1500 && a < 0x1570) { ch = 7 + (int)((a - 0x1500) >> 4); reg = (int)((a >> 2) & 3); }
    if (ch < 0 || ch > 13) return;
    IDma *d = &g_dma[ch];
    switch (reg) {
    case 0: d->madr = v & 0xFFFFFFu; break;
    case 1: d->bcr = v; break;
    case 2:
        d->chcr = v;
        if ((ch == 11 || ch == 12) && (v & (1u << 24))) sio2_dma_setup(ch, d->bcr);
        if (v & (1u << 24)) dma_start(ch); else { d->active = 0; g_dma_on &= ~(1u << ch); }
        break;
    case 3: d->tadr = v & 0xFFFFFFu; break;
    }
}

/* ---- root counters */
static int tm_index(uint32_t a) {
    if (a >= 0x1100 && a < 0x1130) return (int)((a - 0x1100) >> 4);
    if (a >= 0x1480 && a < 0x14B0) return 3 + (int)((a - 0x1480) >> 4);
    return -1;
}
static void tm_advance(int i, uint64_t ticks) {
    ITimer *t = &g_tm[i];
    uint64_t limit = t->wide ? 0x100000000ull : 0x10000ull;
    int irq_bit = i < 3 ? 4 + i : 14 + (i - 3);
    uint64_t cnt = t->count;
    while (ticks) {
        uint64_t step = limit - cnt;
        if (cnt < t->target && t->target - cnt < step) step = t->target - cnt;
        if (step > ticks) step = ticks;
        cnt += step; ticks -= step;
        if (cnt == t->target && step) {
            t->mode |= 0x800;
            if ((t->mode & 0x10) && (!t->fired || (t->mode & 0x40))) { iop_intc_raise(irq_bit); t->fired = 1; t->mode &= ~0x400u; }
            if (t->mode & 8) cnt = 0;
        }
        if (cnt >= limit) {
            cnt = 0; t->mode |= 0x1000;
            if ((t->mode & 0x20) && (!t->fired || (t->mode & 0x40))) { iop_intc_raise(irq_bit); t->fired = 1; t->mode &= ~0x400u; }
        }
    }
    t->count = (uint32_t)cnt;
}
/* the clock sources: ticks = (frac + cycles x mul) / div, the remainder kept in frac. The two odd rates divide (the
 * HBLANK line length follows the video mode); the others (the IOP clock divided by 1, 8, 16 or 256) shift. Run every
 * 32 IOP cycles, so no 64-bit divide. */
static void tm_run(int cycles) {
    static const uint8_t pre_shift[4] = { 0, 3, 4, 8 };
    for (int i = 0; i < 6; i++) {
        ITimer *t = &g_tm[i];
        uint64_t ticks;
        if (i == 0 && (t->mode & 0x100)) {                                     /* pixel clock, about 13.5 MHz */
            uint64_t total = t->frac + (uint64_t)cycles * 3662;
            t->frac = total % 10000; ticks = total / 10000;
        } else if ((i == 1 || i == 3) && (t->mode & 0x100)) {                  /* horizontal blank (timers 1 and 3) */
            /* a scanline is 9370 bus cycles in NTSC, 9436 in PAL (ps2tek Timers) and the IOP clock is bus / 4: count
             * in quarter IOP cycles, so NTSC's 2342.5 IOP cycles a line stays exact */
            uint32_t line = g_gs_vmode == 3 ? 9436u : 9370u;
            uint32_t total = (uint32_t)t->frac + (uint32_t)cycles * 4u;
            t->frac = total % line; ticks = total / line;
        } else {
            int sh = i < 2 ? 0 : i == 2 ? ((t->mode & 0x200) ? 3 : 0) : pre_shift[(t->mode >> 13) & 3];
            uint64_t total = t->frac + (uint64_t)cycles;
            t->frac = total & ((1ull << sh) - 1); ticks = total >> sh;
        }
        if (ticks) tm_advance(i, ticks);
    }
}

/* ---- the register window */
uint32_t iop_io_rd(uint32_t pa, int size) {
    uint32_t v = 0, a = pa & 0xFFFF;
    if (pa >= 0x1D000000u && pa < 0x1D010000u) return sif_reg_rd(1, pa & 0xFFFF);
    if (pa >= 0x1F402000u && pa < 0x1F402100u) {
        for (int i = 0; i < size; i++) v |= (uint32_t)cdvd_io_rd(pa - 0x1F402000u + (uint32_t)i) << (8 * i);
        return v;
    }
    if (pa >= 0x1F900000u && pa < 0x1F901000u) {
        v = spu2_io_rd(pa & 0xFFF);
        if (size == 4) v |= (uint32_t)spu2_io_rd((pa + 2) & 0xFFF) << 16;
        return v;
    }
    if (pa >= 0x1F808200u && pa < 0x1F808300u) return sio2_rd(pa - 0x1F808200u);
    if (pa >= 0x1F802000u && pa < 0x1F802100u) return g_dev9[(pa - 0x1F802000u) >> 2];
    if (pa >= 0x1F801000u && pa < 0x1F802000u) {
        switch (a & 0xFFFF) {
        case 0x1070: return g_istat;
        case 0x1074: return g_imask;
        case 0x1078: v = g_ictrl; g_ictrl = 0; return v;
        }
        int ti = tm_index(a & ~0xFu);
        if (ti >= 0) {
            ITimer *t = &g_tm[ti];
            switch (a & 0xC) {
            case 0: return t->count;
            case 4: v = t->mode; t->mode &= ~0x1800u; return v;
            case 8: return t->target;
            }
            return 0;
        }
        if ((a >= 0x1080 && a < 0x1100) || (a >= 0x1500 && a < 0x1580)) return dma_rd(a & ~3u) >> (8 * (a & 3));   /* any width reads its bytes of the word */
        warn_reg("read", pa, 0);
        return g_io[(a & 0xFFF) >> 2];
    }
    if (pa >= 0x1F800400u && pa < 0x1F801000u) return 0;
    warn_reg("read", pa, 0);
    return 0;
}
void iop_io_wr(uint32_t pa, int size, uint32_t v) {
    uint32_t a = pa & 0xFFFF;
    if (pa >= 0x1D000000u && pa < 0x1D010000u) { sif_reg_wr(1, pa & 0xFFFF, v); return; }
    if (pa >= 0x1F402000u && pa < 0x1F402100u) { for (int i = 0; i < size; i++) cdvd_io_wr(pa - 0x1F402000u + (uint32_t)i, (uint8_t)(v >> (8 * i))); return; }
    if (pa >= 0x1F900000u && pa < 0x1F901000u) {
        spu2_io_wr(pa & 0xFFF, (uint16_t)v);
        if (size == 4) spu2_io_wr((pa + 2) & 0xFFF, (uint16_t)(v >> 16));
        return;
    }
    if (pa >= 0x1F808200u && pa < 0x1F808300u) { sio2_wr(pa - 0x1F808200u, size, v); return; }
    if (pa >= 0x1F802000u && pa < 0x1F802100u) { g_dev9[(pa - 0x1F802000u) >> 2] = v; return; }
    if (pa >= 0x1F801000u && pa < 0x1F802000u) {
        switch (a) {
        case 0x1070: g_istat &= v; return;
        case 0x1074: g_imask = v; return;
        case 0x1078: g_ictrl = v & 1; return;
        }
        int i = tm_index(a & ~0xFu);
        if (i >= 0) {
            ITimer *t = &g_tm[i];
            switch (a & 0xC) {
            case 0: t->count = v & (t->wide ? 0xFFFFFFFFu : 0xFFFFu); break;
            case 4: t->mode = (v & 0x3FFF) | 0x400; t->count = 0; t->fired = 0; t->frac = 0; break;   /* writing the mode restarts the counter */
            case 8: t->target = v & (t->wide ? 0xFFFFFFFFu : 0xFFFFu); break;
            }
            return;
        }
        if ((a >= 0x1080 && a < 0x1100) || (a >= 0x1500 && a < 0x1580)) {
            /* psx-spx (I/O access widths): an 8- or 16-bit write to a channel's BCR changes only its own bytes (the sound
             * library writes the block size and the block count as two halfwords); the other DMA registers take it as a
             * 32-bit write of the value shifted to the address */
            uint32_t w = a & ~3u, sh = 8 * (a & 3);
            if (size < 4 && (w & 0xC) == 4 && ((w >= 0x1080 && w < 0x10F0) || (w >= 0x1500 && w < 0x1570))) {
                uint32_t m = (size == 1 ? 0xFFu : 0xFFFFu) << sh;
                v = (dma_rd(w) & ~m) | ((v << sh) & m);
            } else v <<= sh;
            dma_wr(w, v);
            return;
        }
        warn_reg("write", pa, v);
        g_io[(a & 0xFFF) >> 2] = v;
        return;
    }
    warn_reg("write", pa, v);
}

void iop_dev_run(int cycles) {
    tm_run(cycles);
    dma_step();
    cdvd_run(cycles);
    sio2_run(cycles);
    spu2_run(cycles);
}

/* save states: INTC, DMA, timers and the plain register windows (SIO2 and the cards have sections of their own) */
void iop_mem_state(StIO *s) {
    ST(s, g_istat); ST(s, g_imask); ST(s, g_ictrl); ST(s, g_dpcr); ST(s, g_dicr); ST(s, g_dpcr2); ST(s, g_dicr2); ST(s, g_dmaen);
    ST(s, g_dma); ST(s, g_dma_irq_prev); ST(s, g_tm); ST(s, g_dev9); ST(s, g_io); ST(s, g_warned_pa); ST(s, g_warned_n);
    if (st_loading(s)) { g_dma_on = 0; for (int ch = 0; ch < 14; ch++) if (g_dma[ch].active) g_dma_on |= 1u << ch; }
}
