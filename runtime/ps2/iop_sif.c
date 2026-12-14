/* SIF: the link between the EE and the IOP. The SBUS registers (MSCOM,
 * SMCOM, MSFLG, SMFLG, CTRL, BD6; IOP 0x1D000000, EE 0x1000F200), the FIFOs
 * the EE DMAC channels 5 (SIF0), 6 (SIF1), 7 (SIF2) and the IOP DMA channels
 * 9, 10 and 2 move quadwords through, and the IOP side of those transfers.
 *
 * Sources: ps2tek ("SIF"), the public ps2sdk headers (register names, tag
 * fields). The tag formats are what both sides' libraries produce:
 *  - IOP DMA channel 9 (SIF0, chain): each tag in IOP RAM is four words:
 *    address | bit 30 IRQ | bit 31 end, word count, then the 64-bit EE DMAtag
 *    that goes to the FIFO ahead of the data.
 *  - EE DMA channel 6 (SIF1, chain with TTE): the tag's upper 64 bits go to
 *    the FIFO as the IOP's tag: IOP address | bit 30 IRQ | bit 31 end, then a
 *    word count. The IOP channel 10 reads those tags itself.
 * The FIFOs hold 32 quadwords each (a transfer stalls when full). Writes to
 * MSFLG/SMFLG set bits from the owning side and clear them from the other. */
#include "iop.h"
#include "ee.h"
#include "ps2_state.h"

#define FIFO_WORDS 128
typedef struct Fifo { uint32_t w[FIFO_WORDS]; int rd, wr, n; } Fifo;
static Fifo g_fifo[4];   /* 0 SIF0 (IOP to EE), 1 SIF1 (EE to IOP), 2 SIF2 IOP to EE, 3 SIF2 EE to IOP */
static uint32_t g_mscom, g_smcom, g_msflg, g_smflg, g_ctrl, g_bd6;

typedef struct S0 { uint32_t left, src, flags; int have, last; } S0;
static S0 g_s0, g_s1;
static uint32_t g_s2left;

void sif_reset(void) {
    memset(g_fifo, 0, sizeof g_fifo);
    g_mscom = g_smcom = g_msflg = g_smflg = g_bd6 = 0;
    g_ctrl = 0x100;
    memset(&g_s0, 0, sizeof g_s0); memset(&g_s1, 0, sizeof g_s1); g_s2left = 0;
}

static int fifo_push(Fifo *f, const uint32_t *q) {
    if (f->n + 4 > FIFO_WORDS) return 0;
    for (int i = 0; i < 4; i++) { f->w[f->wr] = q[i]; f->wr = (f->wr + 1) % FIFO_WORDS; }
    f->n += 4;
    return 1;
}
static int fifo_pop(Fifo *f, uint32_t *q) {
    if (f->n < 4) return 0;
    for (int i = 0; i < 4; i++) { q[i] = f->w[f->rd]; f->rd = (f->rd + 1) % FIFO_WORDS; }
    f->n -= 4;
    return 1;
}
/* the EE side */
int sif_ee_fifo_push(int fifo, const uint32_t *q) { return fifo_push(&g_fifo[fifo], q); }
int sif_ee_fifo_pop(int fifo, uint32_t *q) { return fifo_pop(&g_fifo[fifo], q); }

/* ---- registers: side 0 = the EE, 1 = the IOP; off is the offset from the block's base */
uint32_t sif_reg_rd(int iop_side, uint32_t off) {
    (void)iop_side;
    switch (off & 0xF0) {
    case 0x00: return g_mscom;
    case 0x10: return g_smcom;
    case 0x20: return g_msflg;
    case 0x30: return g_smflg;
    case 0x40: return g_ctrl;
    case 0x60: return g_bd6;
    }
    return 0;
}
void sif_reg_wr(int iop_side, uint32_t off, uint32_t v) {
    switch (off & 0xF0) {
    case 0x00: g_mscom = v; break;
    case 0x10: g_smcom = v; break;
    case 0x20: if (iop_side) g_msflg &= ~v; else g_msflg |= v; break;
    case 0x30: if (iop_side) g_smflg |= v; else g_smflg &= ~v; break;
    case 0x40:   /* CTRL: the IOP side's bit 0x20 and 0x40 (reset/enable) are stored; the EE side clears bits written as 1 in 0x100 */
        if (iop_side) g_ctrl = (g_ctrl & ~0xF0u) | (v & 0xF0u);
        else g_ctrl = (g_ctrl & ~0x100u) | (v & 0x100u) ? (g_ctrl | (v & 0x100)) : g_ctrl & ~(v & 0x100u);
        break;
    case 0x60: g_bd6 = v; break;
    }
}

void iop_dma_irq(int ch);
/* ---- IOP DMA channels. regs = { madr, bcr, chcr, tadr }; returns 1 when the channel is done */
int sif_dma_run(int ch, uint32_t *regs) {
    uint8_t *ram = iop_ram();
    if (ch == 9) {                                     /* SIF0: IOP RAM to the EE */
        Fifo *f = &g_fifo[0];
        if (!((regs[2] >> 10) & 1)) {                  /* not a chain: MADR and BCR give a plain block of words, no EE tag */
            uint32_t words = (regs[1] & 0xFFFF) * ((regs[1] >> 16) ? regs[1] >> 16 : 1);
            while (words) {
                uint32_t q[4] = { 0 }, n = words < 4 ? words : 4;
                memcpy(q, ram + (regs[0] & 0x1FFFFF), n * 4);
                if (!fifo_push(f, q)) return 0;
                regs[0] += n * 4; words -= n; regs[1] = words;
            }
            return 1;
        }
        for (int guard = 0; guard < 4096; guard++) {
            S0 *s = &g_s0;
            if (!s->have) {
                if (f->n + 4 > FIFO_WORDS) return 0;
                uint32_t t[4];
                memcpy(t, ram + (regs[3] & 0x1FFFFC), 16);
                regs[3] += 16;
                uint32_t q[4] = { t[2], t[3], 0, 0 };
                fifo_push(f, q);
                s->src = t[0] & 0xFFFFFF; s->left = t[1] & 0xFFFFFF; s->flags = t[0] >> 30;
                s->have = 1;
            }
            while (s->left) {
                uint32_t q[4] = { 0 }, n = s->left < 4 ? s->left : 4;
                memcpy(q, ram + (s->src & 0x1FFFFF), n * 4);
                if (!fifo_push(f, q)) return 0;
                s->src += n * 4; s->left -= n;
            }
            s->have = 0;
            if (s->flags & 1) iop_dma_irq(9);
            if (s->flags & 2) return 1;
        }
        return 0;
    }
    if (ch == 10) {                                    /* SIF1: the EE's data to IOP RAM, tags from the FIFO */
        Fifo *f = &g_fifo[1];
        for (int guard = 0; guard < 4096; guard++) {
            S0 *s = &g_s1;
            if (!s->have) {
                uint32_t q[4];
                if (!fifo_pop(f, q)) return 0;
                s->src = q[0] & 0xFFFFFF; s->left = q[1] & 0xFFFFFF; s->flags = q[0] >> 30;
                s->have = 1;
            }
            while (s->left) {
                uint32_t q[4], n = s->left < 4 ? s->left : 4;
                if (!fifo_pop(f, q)) return 0;
                memcpy(ram + (s->src & 0x1FFFFF), q, n * 4);
                s->src += n * 4; s->left -= n;
            }
            s->have = 0;
            if (s->flags & 1) iop_dma_irq(10);
            if (s->flags & 2) return 1;
        }
        return 0;
    }
    if (ch == 2) {                                     /* SIF2: a plain block either way */
        int to_ee = regs[2] & 1;
        Fifo *f = &g_fifo[to_ee ? 2 : 3];
        if (!g_s2left) g_s2left = (regs[1] & 0xFFFF) * ((regs[1] >> 16) ? regs[1] >> 16 : 1);
        while (g_s2left) {
            uint32_t q[4] = { 0 }, n = g_s2left < 4 ? g_s2left : 4;
            if (to_ee) { memcpy(q, ram + (regs[0] & 0x1FFFFF), n * 4); if (!fifo_push(f, q)) return 0; }
            else { if (!fifo_pop(f, q)) return 0; memcpy(ram + (regs[0] & 0x1FFFFF), q, n * 4); }
            regs[0] += n * 4; g_s2left -= n;
        }
        return 1;
    }
    return 1;
}

/* save states: the FIFOs, the SBUS registers and the transfers in progress */
void iop_sif_state(StIO *s) {
    ST(s, g_fifo); ST(s, g_mscom); ST(s, g_smcom); ST(s, g_msflg); ST(s, g_smflg); ST(s, g_ctrl); ST(s, g_bd6);
    ST(s, g_s0); ST(s, g_s1); ST(s, g_s2left);
}
