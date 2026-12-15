/* EE DMAC: the ten channels, D_CTRL/D_STAT/D_PCR/D_SQWC/D_RBSR/D_RBOR/D_STADR,
 * D_ENABLER/D_ENABLEW, normal, chain and interleave transfers, the scratchpad
 * channels with real data movement, GIF (channel 2) delivery, the IPU channels (3 and 4, ipu.c; an
 * 8-quadword FIFO each way, a full or empty FIFO stalls), and the DMAC
 * interrupt (INTC bit 1).
 *
 * Sources: ps2tek "DMAC" (registers, tag IDs, CPCOND, D_STAT semantics),
 * ps2sdk public headers (register addresses, kernel call numbers), and the
 * ps2autotests dma/ and kernel/ee/interrupt programs run on a real console
 * (SADR masking, MADR bit 31 on the scratchpad channels, interleave skip on the
 * memory side, TADR after END, CPCOND behaviour). No emulator code was used.
 *
 * Timing: one quadword per bus cycle (147.456 MHz = EE clock / 2), in bursts
 * of 8 quadwords per channel in turn; a tag read costs one cycle. The real
 * memory system is slower; this is a documented approximation.
 *
 * MFIFO: the ring wrap, the drain's stall on an empty ring and the MFIFO-empty
 * status (see mf_drain). Not implemented: stall control
 * (D_CTRL STS/STD, D_STADR stored only), cycle stealing/release period,
 * channel priority (D_PCR), and the DMAC's bus-error conditions other than an
 * unmapped address. */
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"
#include "ipu.h"
#include "ps2_state.h"
#include "ee_priv.h"     /* ee_code_range */

typedef struct DCh {
    uint32_t chcr, madr, qwc, tadr, asr[2], sadr;
    int active, tag_end, blk;
} DCh;

static DCh g_ch[10];
static uint32_t g_ctrl, g_stat, g_mask;   /* g_stat: bits 0-9, 13-15; g_mask: bits 16-25, 29, 30 in place */
static uint32_t g_pcr, g_sqwc, g_rbsr, g_rbor, g_stadr, g_enabler;
static int g_irq_prev, g_irq_pending, g_rr;
static uint32_t g_warned;

#define CHCR_DIR 1u
#define CHCR_TTE (1u << 6)
#define CHCR_TIE (1u << 7)
#define CHCR_STR (1u << 8)

static const char *const CH_NAME[10] = { "VIF0", "VIF1", "GIF", "IPU_FROM", "IPU_TO", "SIF0", "SIF1", "SIF2", "SPR_FROM", "SPR_TO" };

static int ch_of(uint32_t a) {
    switch ((a >> 8) & 0xFF) {
    case 0x80: return 0; case 0x90: return 1; case 0xA0: return 2; case 0xB0: return 3; case 0xB4: return 4;
    case 0xC0: return 5; case 0xC4: return 6; case 0xC8: return 7; case 0xD0: return 8; case 0xD4: return 9;
    }
    return -1;
}

void dmac_reset(void) {
    memset(g_ch, 0, sizeof g_ch);
    g_ctrl = 1;            /* DMAE on: the state a program finds after the boot code (no BIOS here) */
    g_stat = g_mask = 0;
    g_pcr = g_sqwc = g_rbsr = g_rbor = g_stadr = 0;
    g_enabler = 0x1201;    /* ps2tek: the value the BIOS expects at boot */
    g_irq_prev = g_irq_pending = g_rr = 0;
    g_warned = 0;
}

/* COP0 condition (BC0F/BC0T): every channel selected in D_PCR bits 0-9 has its D_STAT status bit set */
int dmac_cpcond(void) { return (((~g_pcr) | g_stat) & 0x3FF) == 0x3FF; }

static void update_irq(void) {
    int now = (g_stat & (g_mask >> 16) & 0xE3FF) != 0;
    if (now && !g_irq_prev) { ee_intc_raise(1u << 1); g_irq_pending = 1; }
    g_irq_prev = now;
}

static int step(int ch, int max);

/* ---- register access */
uint32_t dmac_io_rd(uint32_t a) {
    a &= 0xFFFF;
    if (a == 0xF520) return g_enabler;
    int ch = ch_of(a);
    if (ch >= 0 && a < 0xE000) {
        DCh *c = &g_ch[ch];
        switch (a & 0xFF) {
        case 0x00: return c->chcr;
        case 0x10: return c->madr;
        case 0x20: return c->qwc;
        case 0x30: return c->tadr;
        case 0x40: return c->asr[0];
        case 0x50: return c->asr[1];
        case 0x80: return ch >= 8 ? c->sadr : 0;
        }
        return 0;
    }
    switch (a) {
    case 0xE000: return g_ctrl;
    case 0xE010: return g_stat | g_mask;
    case 0xE020: return g_pcr;
    case 0xE030: return g_sqwc;
    case 0xE040: return g_rbsr;
    case 0xE050: return g_rbor;
    case 0xE060: return g_stadr;
    }
    return 0;
}

void dmac_io_wr(uint32_t a, uint32_t v) {
    a &= 0xFFFF;
    if (a == 0xF590) { g_enabler = v; return; }
    int ch = ch_of(a);
    if (ch >= 0 && a < 0xE000) {
        DCh *c = &g_ch[ch];
        switch (a & 0xFF) {
        case 0x00: {
            uint32_t old = c->chcr;
            c->chcr = v & 0xFFFF01FDu;
            if ((v & CHCR_STR) && !(old & CHCR_STR)) {   /* start */
                c->active = 1; c->blk = 0;
                int id = (int)((c->chcr >> 28) & 7);
                c->tag_end = ((c->chcr >> 2) & 3) == 1 && c->qwc && (id == 0 || id == 7);   /* QWC pending: the tag in CHCR was the last read */
            } else if (!(v & CHCR_STR)) c->active = 0;   /* clearing STR stops the transfer */
            /* the VIF/GIF channels start moving at once: code that starts an upload and calls the VU a few cycles later (without polling) relies on it.
             * So does IPU_TO (up to the IPU's 8-quadword FIFO): the PAL fighting game starts it and stops it a few instructions later to save
             * MADR/QWC/TADR and the FIFO count, and restarts it only if that saved state holds data; with nothing moved yet its movie never got any */
            if ((v & CHCR_STR) && !(old & CHCR_STR) && (ch <= 2 || ch == 4) && (g_ctrl & 1) && !(g_enabler & 0x10000)) step(ch, 128);
            break;
        }
        case 0x10: c->madr = v & ((ch == 8 || ch == 9) ? 0x7FFFFFF0u : 0xFFFFFFF0u); break;   /* the scratchpad channels drop bit 31 (hardware tests) */
        case 0x20: c->qwc = v & 0xFFFF; break;
        case 0x30: c->tadr = v & 0xFFFFFFF0u; break;
        case 0x40: c->asr[0] = v & 0xFFFFFFF0u; break;
        case 0x50: c->asr[1] = v & 0xFFFFFFF0u; break;
        case 0x80: if (ch >= 8) c->sadr = v & 0x3FF0; break;
        }
        return;
    }
    switch (a) {
    case 0xE000: g_ctrl = v & 0x7FF; break;
    case 0xE010:
        g_stat &= ~(v & 0xE3FFu);          /* status bits: write 1 to clear */
        g_mask ^= v & 0x63FF0000u;         /* mask bits: write 1 to toggle */
        update_irq();
        break;
    case 0xE020: g_pcr = v & 0x83FF03FFu; break;
    case 0xE030: g_sqwc = v & 0x00FF00FFu; break;
    case 0xE040: g_rbsr = v & 0x7FFFFFF0u; break;
    case 0xE050: g_rbor = v & 0x7FFFFFF0u; break;
    case 0xE060: g_stadr = v & 0xFFFFFFF0u; break;
    }
}

/* ---- transfers */
static uint32_t add_addr(uint32_t a, uint32_t bytes) {   /* scratchpad addresses wrap inside 16 KB */
    if (a & 0x80000000u) return (a & ~0x3FFFu) | ((a + bytes) & 0x3FFFu);
    return a + bytes;
}

/* MFIFO (ps2tek "DMAC"): with D_CTRL MFD 2 (VIF1) or 3 (GIF), SPR_FROM fills the ring D_RBOR/D_RBSR and that channel
 * drains it as a source chain. Addresses in the ring wrap to D_RBOR | (address & D_RBSR); a drain tag read at
 * SPR_FROM's MADR stalls the drain and sets D_STAT bit 14 (MFIFO empty). Assumed: the bit is set again on every
 * stalled attempt, and data that follows a tag in the ring also stops at SPR_FROM's MADR. */
static int mf_drain(void) { uint32_t m = (g_ctrl >> 2) & 3; return m == 2 ? 1 : m == 3 ? 2 : -1; }
static uint32_t mf_wrap(uint32_t a) { return g_rbor | (a & g_rbsr); }
static int mf_ring_data(int ch, const DCh *c) {   /* the drain's current data lies in the ring (not REFE/REF/REFS) */
    uint32_t id = (c->chcr >> 28) & 7;
    return ch == mf_drain() && ((c->chcr >> 2) & 3) == 1 && id != 0 && id != 3 && id != 4;
}
static void mf_empty(void) { g_stat |= 1u << 14; update_irq(); }

/* the memory side of a transfer; wr: the DMA writes it (code built from it is dropped). Main RAM is the first test
 * of ee_ptr's translation (physical addresses below 32 MB); a read leaves the code map alone: nothing changes there,
 * and checking it for every quadword sent to the VIF or GIF was a measurable part of the run. */
static uint8_t *mptr(uint32_t a, int ch, uint32_t len, int wr) {
    if ((a & 0x80000000u) && ch != 8 && ch != 9) return g_ee_spr + (a & 0x3FF0u);
    a &= 0x1FFFFFF0u;
    if (a < (32u << 20) && len <= (32u << 20) - a) {
        if (wr) ee_code_range(a, len);
        return g_ee_ram + a;
    }
    return ee_ptr(a, len);
}

static int from_mem(int ch, uint32_t chcr) {
    switch (ch) {
    case 0: case 2: case 4: case 6: case 9: return 1;
    case 1: case 7: return (int)(chcr & CHCR_DIR);
    }
    return 0;
}

static void warn_no_target(int ch) {
    if (g_warned & (1u << ch)) return;
    g_warned |= 1u << ch;
    LOG("dmac: channel %d (%s) has no device behind it yet: data is dropped", ch, CH_NAME[ch]);
}

static void finish(int ch, int buserr) {
    DCh *c = &g_ch[ch];
    c->chcr &= ~CHCR_STR;
    c->active = 0;
    if (buserr) g_stat |= 1u << 15;
    g_stat |= 1u << ch;
    update_irq();
}

/* move up to nmax quadwords of the current packet; returns the number moved, 0 if blocked, -1 on a bus error */
static int xfer(int ch, DCh *c, int nmax) {
    int moved = 0, from = from_mem(ch, c->chcr), il = ((c->chcr >> 2) & 3) == 2;
    uint32_t tq = (g_sqwc >> 16) & 0xFF, sk = g_sqwc & 0xFF;
    int mf = mf_ring_data(ch, c), mf_fill = ch == 8 && mf_drain() >= 0;   /* MFIFO: the drain reads the ring, SPR_FROM fills it */
    if (il && !tq) {   /* hardware: nothing is skipped so it runs as a plain transfer; with a skip it never ends (the tests leave that out) */
        if (sk) { LOG("dmac: interleave with a zero transfer count and a skip on channel %d: stopped", ch); c->qwc = 0; return 0; }
        il = 0;
    }
    while (moved < nmax && c->qwc) {
        int k = 1;
        if (ch == 2 && from && !il) {
            if (!gif_path3_ready()) break;
            k = nmax - moved < 8 ? nmax - moved : 8;
            if ((uint32_t)k > c->qwc) k = (int)c->qwc;
            if (c->madr & 0x80000000u) { int room = (int)((0x4000 - (c->madr & 0x3FFF)) >> 4); if (k > room) k = room; }
        } else if (ch <= 1 && from && !il) {     /* VIF0/VIF1 take up to their FIFO's room in one call (vif_dma_write pushes and
                                                  * runs the unit one quadword at a time, as one call per quadword did) */
            k = nmax - moved < 8 ? nmax - moved : 8;
            if ((uint32_t)k > c->qwc) k = (int)c->qwc;
            if (c->madr & 0x80000000u) { int room = (int)((0x4000 - (c->madr & 0x3FFF)) >> 4); if (k > room) k = room; }
        }
        if (mf) {   /* MFIFO drain: up to the ring's end and SPR_FROM's MADR */
            c->madr = mf_wrap(c->madr);
            int room = (int)((g_rbsr + 16 - (c->madr & g_rbsr)) >> 4), filled = (int)(((mf_wrap(g_ch[8].madr) - c->madr) & g_rbsr) >> 4);
            if (!filled) { mf_empty(); break; }
            if (k > room) k = room;
            if (k > filled) k = filled;
        }
        uint8_t *p = mptr(c->madr, ch, (uint32_t)k * 16, !from);
        if (!p && k > 1) { k = 1; p = mptr(c->madr, ch, 16, !from); }
        if (!p) return -1;
        if (ch >= 5 && ch <= 7) {                /* SIF0/1/2: one quadword through the FIFO; a full or empty FIFO stalls */
            if (from ? !sif_ee_fifo_push(ch == 6 ? 1 : 3, (const uint32_t *)p) : !sif_ee_fifo_pop(ch == 5 ? 0 : 2, (uint32_t *)p)) break;
        } else if (ch <= 1 && (from || ch == 1)) {      /* VIF0/VIF1 (R4): the VIF may stall */
            int took = from ? vif_dma_write(ch, (const uint64_t *)p, k) : vif_dma_read((uint64_t *)p, 1);
            if (!took) break;
            k = took;
        } else if (ch == 4) {                    /* IPU_TO: the IPU's input FIFO (8 quadwords); a full FIFO stalls */
            if (!ipu_fifo_write(p)) break;
        } else if (ch == 3) {                    /* IPU_FROM: the output FIFO; an empty one stalls */
            if (!ipu_fifo_read(p)) break;
        } else if (from) {
            if (ch == 2) gif_path3_write((const uint64_t *)p, k);
            else if (ch == 9) for (int i = 0; i < k; i++) memcpy(g_ee_spr + ((c->sadr + (uint32_t)i * 16) & 0x3FFF), p + i * 16, 16);
            else warn_no_target(ch);
        } else {
            if (ch == 8) memcpy(p, g_ee_spr + (c->sadr & 0x3FFF), 16);
            else warn_no_target(ch);
        }
        for (int i = 0; i < k; i++) {
            c->madr = add_addr(c->madr, 16);
            if (mf || mf_fill) c->madr = mf_wrap(c->madr);
            if (ch >= 8) c->sadr = (c->sadr + 16) & 0x3FFF;
            c->qwc--;
            if (il && ++c->blk == (int)tq) { c->blk = 0; c->madr = add_addr(c->madr, sk * 16); }
        }
        moved += k;
    }
    return moved;
}

/* read the next DMAtag; returns 0 on success, 1 when the VIF cannot take the tag's VIFcodes yet (nothing changed), -1 on a bus error */
static int chain_tag(int ch, DCh *c) {
    int dest = !from_mem(ch, c->chcr);
    uint64_t t[2];
    if (dest) {                                   /* destination chain: the tag comes from the device */
        if (ch == 5) { uint32_t q[4]; if (!sif_ee_fifo_pop(0, q)) return 1; memcpy(t, q, 16); }   /* SIF0: the IOP sends the tag ahead of its data; empty = wait */
        else if (ch != 8) { warn_no_target(ch); c->tag_end = 1; c->qwc = 0; return 0; }
        else { memcpy(t, g_ee_spr + (c->sadr & 0x3FFF), 16); c->sadr = (c->sadr + 16) & 0x3FFF; }
    } else {
        if (ch == mf_drain()) {   /* MFIFO: the tag is read from the ring; an empty ring stalls the drain */
            c->tadr = mf_wrap(c->tadr);
            if (c->tadr == mf_wrap(g_ch[8].madr)) { mf_empty(); return 1; }
        }
        uint8_t *p = mptr(c->tadr, ch, 16, 0);
        if (!p) return -1;
        memcpy(t, p, 16);
    }
    uint32_t qwc = (uint32_t)(t[0] & 0xFFFF), id = (uint32_t)((t[0] >> 28) & 7), irq = (uint32_t)((t[0] >> 31) & 1);
    uint32_t addr = (uint32_t)(t[0] >> 32) & 0xFFFFFFF0u;
    if (!dest && (c->chcr & CHCR_TTE) && ch <= 1 && !vif_dma_tag(ch, t[1])) return 1;   /* the VIF is full: read the tag again later */
    if (!dest && (c->chcr & CHCR_TTE) && ch == 9) { memcpy(g_ee_spr + (c->sadr & 0x3FF0), t, 16); c->sadr = (c->sadr + 16) & 0x3FFF; }   /* SPR_TO: the tag itself goes into the scratchpad ahead of its data */
    if (!dest && (c->chcr & CHCR_TTE) && ch == 6) { uint32_t q[4] = { (uint32_t)t[1], (uint32_t)(t[1] >> 32), 0, 0 }; if (!sif_ee_fifo_push(1, q)) return 1; }   /* SIF1: the tag's upper half is the IOP's tag */
    c->chcr = (c->chcr & 0xFFFFu) | (uint32_t)(t[0] & 0xFFFF0000u);
    c->qwc = qwc;
    if (dest) {
        c->madr = addr;
        c->tag_end = id != 0 && id != 1;          /* cnt, cnts continue; end (and anything else) stops */
    } else {
        uint32_t ta = c->tadr, asp = (c->chcr >> 4) & 3;
        c->tag_end = 0;
        switch (id) {
        case 0: c->madr = addr; c->tadr = add_addr(ta, 16); c->tag_end = 1; break;                       /* refe */
        case 1: c->madr = add_addr(ta, 16); c->tadr = add_addr(c->madr, qwc * 16); break;               /* cnt */
        case 2: c->madr = add_addr(ta, 16); c->tadr = addr; break;                                       /* next */
        case 3: case 4: c->madr = addr; c->tadr = add_addr(ta, 16); break;                               /* ref, refs (no stall control) */
        case 5:                                                                                          /* call */
            c->madr = add_addr(ta, 16);
            if (asp < 2) c->asr[asp] = add_addr(c->madr, qwc * 16);
            asp++;
            c->tadr = addr;
            break;
        case 6:                                                                                          /* ret */
            c->madr = add_addr(ta, 16);
            if (asp == 0) { c->tag_end = 1; c->tadr = add_addr(c->madr, qwc * 16); }
            else { asp--; c->tadr = c->asr[asp < 2 ? asp : 1]; }
            break;
        default: c->madr = add_addr(ta, 16); c->tag_end = 1; break;                                      /* end */
        }
        c->chcr = (c->chcr & ~(3u << 4)) | ((asp & 3) << 4);
        if (ch == mf_drain()) {   /* ps2tek: TADR wraps, MADR too for data in the ring; REFE/REF/REFS data is elsewhere: no stall, but the empty interrupt */
            int ref = id == 0 || id == 3 || id == 4;
            c->tadr = mf_wrap(c->tadr);
            if (qwc && !ref) c->madr = mf_wrap(c->madr);
            if (qwc && ref && c->tadr == mf_wrap(g_ch[8].madr)) mf_empty();
        }
    }
    if (irq && (c->chcr & CHCR_TIE)) c->tag_end = 1;
    return 0;
}

static int step(int ch, int max) {
    DCh *c = &g_ch[ch];
    int cost = 0, mode = (int)((c->chcr >> 2) & 3);
    while (cost < max && c->active) {
        if (c->qwc == 0) {
            if (mode != 1 || c->tag_end) { finish(ch, 0); return cost + 1; }
            int tr = chain_tag(ch, c);
            if (tr < 0) { LOG("dmac: channel %d: tag at %08X is not in memory", ch, c->tadr); finish(ch, 1); return cost + 1; }
            if (tr > 0) break;
            cost++;
            continue;
        }
        int n = xfer(ch, c, max - cost);
        if (n < 0) { LOG("dmac: channel %d: address %08X is not in memory", ch, c->madr); finish(ch, 1); return cost + 1; }
        if (n == 0) break;
        cost += n;
    }
    return cost;
}

/* the IPU asks for its two channels to run now (its FIFOs are only 8 quadwords): bus cycles used */
int dmac_ipu_pump(void) {
    int n = 0;
    if (!(g_ctrl & 1) || (g_enabler & 0x10000)) return 0;
    for (int ch = 4; ch >= 3; ch--) if (g_ch[ch].active) n += step(ch, 8);
    return n;
}

void dmac_run(int ee_cycles) {
    int budget = ee_cycles / 2;                   /* bus cycles */
    if ((g_ctrl & 1) && !(g_enabler & 0x10000)) {
        int progress = 1;
        while (budget > 0 && progress) {   /* (g_rr + i) % 10 without the divisions: g_rr is always 0-9 */
            progress = 0;
            for (int i = 0, ch = g_rr; i < 10 && budget > 0; i++, ch = ch == 9 ? 0 : ch + 1) {
                if (!g_ch[ch].active) continue;
                int n = step(ch, budget < 8 ? budget : 8);
                if (n > 0) { progress = 1; budget -= n; }
            }
            g_rr = g_rr >= 9 ? 0 : g_rr + 1;
        }
    }
    /* ps2tek: "INT1 is asserted when (status & mask) != 0", a level, not an edge. A channel that finishes while the
     * line is already up (a handler that starts a transfer which ends at once) is still served on the next pass: the
     * PAL fighting game's VIF1 handler starts a GIF transfer that ended inside it, the GIF bit stayed pending with the
     * line never dropping, and every later SIF0 completion (the RPC ends the EE waits for) was lost. */
    if (g_irq_pending) { g_irq_pending = 0; ee_kernel_dmac_irq(); }
    else if (g_irq_prev && ee_kernel_dmac_handled(g_stat & (g_mask >> 16) & 0xE3FFu)) ee_kernel_dmac_irq();
}

/* save states */
void ee_dmac_state(StIO *s) {
    ST(s, g_ch); ST(s, g_ctrl); ST(s, g_stat); ST(s, g_mask);
    ST(s, g_pcr); ST(s, g_sqwc); ST(s, g_rbsr); ST(s, g_rbor); ST(s, g_stadr); ST(s, g_enabler);
    ST(s, g_irq_prev); ST(s, g_irq_pending); ST(s, g_rr); ST(s, g_warned);
}
