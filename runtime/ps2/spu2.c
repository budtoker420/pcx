/* The SPU2 (round R6): two cores of 24 ADPCM voices, 2 MB sound RAM, ADSR,
 * volumes and sweeps, noise, pitch modulation, AutoDMA (ADMA) input, the
 * IRQ address, reverb, the core 0 to core 1 chain, and a 48 kHz output
 * resampled to 44.1 kHz for the host. Contract in ps2_hw.h; the register
 * map and behaviour are in docs/ps2-hardware.md. Written from public
 * documentation only (see docs/SOURCES.md). Never includes psx.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"
#include "host.h"
#include "spu2_gauss.h"

#define IRQ_SPU2 9
static uint16_t g_ram[0x100000];      /* 2 MB, addressed in halfwords (20 bits) */
static uint16_t g_reg[0x800];         /* raw register file: 0x1000 bytes */
#define RG(c, o) g_reg[((c) * 0x400 + (o)) >> 1]
#define RV(c, o) g_reg[(0x760 + 0x28 * (c) + (o)) >> 1]   /* volume and reverb registers: 0x28 bytes a core */
#define ATTR(c) RG(c, 0x19A)
#define IRQINFO g_reg[0x7C2 >> 1]

typedef struct Env { int exp, dec, neg, shift, step, never; } Env;
typedef struct SVoice {
    uint32_t nax;                     /* address of the block being played (halfwords) */
    uint32_t cnt;                     /* pitch counter, 12-bit fraction */
    int16_t buf[28], prev[3];
    int32_t h1, h2;                   /* ADPCM history */
    int pos, phase, flags;            /* phase: 0 off, 1 attack, 2 decay, 3 sustain, 4 release */
    int32_t lvl, ctr, out;            /* envelope level and step counter, last output */
    int32_t vol[2], vctr[2];          /* current left and right volume (sweeps) */
} SVoice;
typedef struct SCore {
    SVoice v[24];
    uint32_t endx, tsa, rv_cur;
    int32_t noise, noise_t;
    int32_t mv[2], mvc[2];            /* master volume and its sweep counters */
    int dma_busy;                     /* IOP cycles until the DMA FIFO reads ready again */
    int a_wb, a_rb, a_rpos;           /* ADMA: buffer being written, buffer being read, read position */
    uint8_t a_full[2];
    uint32_t a_wfill;                 /* halfwords written into the current block */
    int32_t rev_in[2], rev_out[2], rev_ph;
    int32_t out[2];
} SCore;
static SCore g_c[2];
static int g_acc;                     /* IOP cycles not yet turned into samples */

/* ---------------------------------------------------------------- IRQ */
static uint32_t irqa(int c) { return ((uint32_t)(RG(c, 0x19C) & 0xF) << 16) | RG(c, 0x19E); }
/* An access of n halfwords from a: a match with a core's IRQA raises the IOP
 * interrupt; the flag stays in IRQINFO until the driver clears ATTR bit 6. */
static void irq_chk(int c, uint32_t a, uint32_t n) {
    if (!(ATTR(c) & 0x40)) return;
    if (((irqa(c) - a) & 0xFFFFF) < n && !(IRQINFO & (4 << c))) { IRQINFO |= (uint16_t)(4 << c); iop_intc_raise(IRQ_SPU2); }
}

/* -------------------------------------------------------------- ADPCM */
static const int fpos[5] = { 0, 60, 115, 98, 122 };
static const int fneg[5] = { 0, 0, -52, -55, -60 };

static void decode_block(int c, int n) {
    SVoice *v = &g_c[c].v[n];
    uint32_t a = v->nax & 0xFFFF8;
    irq_chk(c, a, 8);
    const uint8_t *b = (const uint8_t *)&g_ram[a];
    int shift = b[0] & 15, filt = (b[0] >> 4) & 7, flags = b[1];
    if (shift > 12) shift = 9;
    if (filt > 4) filt = 4;
    if (flags & 4) { RG(c, 0x1C4 + 12 * n) = (uint16_t)(a >> 16); RG(c, 0x1C6 + 12 * n) = (uint16_t)a; }   /* loop start: LSAX */
    for (int i = 0; i < 28; i++) {
        int32_t s = (int16_t)((((i & 1) ? (b[2 + (i >> 1)] >> 4) : (b[2 + (i >> 1)] & 15))) << 12);
        s >>= shift;
        s += (v->h1 * fpos[filt] + v->h2 * fneg[filt] + 32) >> 6;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        v->h2 = v->h1; v->h1 = s;
        v->buf[i] = (int16_t)s;
    }
    v->flags = flags;
    v->pos = 0;
}
static void set_nax(int c, int n) {
    uint32_t a = g_c[c].v[n].nax;
    RG(c, 0x1C8 + 12 * n) = (uint16_t)(a >> 16); RG(c, 0x1CA + 12 * n) = (uint16_t)a;
}
static void advance_block(int c, int n) {
    SVoice *v = &g_c[c].v[n];
    if (v->flags & 1) {                /* loop end: flag the voice, go to the loop start */
        g_c[c].endx |= 1u << n;
        v->nax = ((((uint32_t)RG(c, 0x1C4 + 12 * n) & 0xF) << 16) | RG(c, 0x1C6 + 12 * n)) & 0xFFFF8;
        if (!(v->flags & 2)) { v->phase = 0; v->lvl = 0; }   /* no repeat flag: the voice ends */
    } else v->nax = (v->nax + 8) & 0xFFFFF;
    set_nax(c, n);
    decode_block(c, n);
}

/* ---------------------------------------------------------- envelopes */
/* One envelope generator for the ADSR phases and volume sweeps (the same as
 * the PS1 SPU's: a 7-bit rate, a counter that steps at bit 15, exponential
 * modes, saturation). Called once per 48 kHz sample. */
static void env_tick(const Env *e, int32_t *level, int32_t *counter) {
    if (e->never) return;
    int32_t step = 7 - e->step;
    if (e->dec ^ e->neg) step = ~step;
    step <<= (e->shift < 11 ? 11 - e->shift : 0);
    int32_t inc = 0x8000 >> (e->shift > 11 ? e->shift - 11 : 0);
    if (e->exp && !e->dec && *level > 0x6000) {
        if (e->shift < 10) step >>= 2;
        else if (e->shift >= 11) inc >>= 2;
        else { step >>= 1; inc >>= 1; }
    } else if (e->exp && e->dec) step = step * *level / 0x8000;
    if (inc < 1) inc = 1;
    *counter += inc;
    if (!(*counter & 0x8000)) return;
    *counter &= 0x7FFF;
    int32_t l = *level + step;
    if (!e->dec) l = l > 0x7FFF ? 0x7FFF : (l < -0x8000 ? -0x8000 : l);
    else if (e->neg) l = l < -0x8000 ? -0x8000 : (l > 0 ? 0 : l);
    else l = l < 0 ? 0 : l;
    *level = l;
}
/* ADSR1 (register +6): bit 15 exponential attack, 14-10 attack shift, 9-8
 * step, 7-4 decay shift, 3-0 sustain level. ADSR2 (+8): 15 exp, 14 decrease,
 * 12-8 shift, 7-6 step, 5 release exp, 4-0 release shift. */
static void adsr_tick(int c, int n) {
    SVoice *v = &g_c[c].v[n];
    uint16_t lo = RG(c, n * 16 + 6), hi = RG(c, n * 16 + 8);
    Env e = { 0 };
    int32_t target = -1;
    switch (v->phase) {
    case 1: e.exp = lo >> 15; e.shift = (lo >> 10) & 31; e.step = (lo >> 8) & 3; e.never = e.shift == 31 && e.step == 3; break;
    case 2: e.exp = 1; e.dec = 1; e.shift = (lo >> 4) & 15; target = ((lo & 15) + 1) * 0x800; break;
    case 3: e.exp = hi >> 15; e.dec = (hi >> 14) & 1; e.shift = (hi >> 8) & 31; e.step = (hi >> 6) & 3; e.never = e.shift == 31 && e.step == 3; break;
    case 4: e.exp = (hi >> 5) & 1; e.dec = 1; e.shift = hi & 31; e.never = e.shift == 31; break;
    default: return;
    }
    env_tick(&e, &v->lvl, &v->ctr);
    if (v->phase == 1 && v->lvl >= 0x7FFF) { v->phase = 2; v->ctr = 0; }
    else if (v->phase == 2 && v->lvl <= target) { v->phase = 3; v->ctr = 0; }
    else if (v->phase == 4 && v->lvl <= 0) { v->phase = 0; v->lvl = 0; }
}
/* SVoice and master volume: bit 15 clear = fixed (value * 2, bit 14 is the
 * sign), set = sweep from the current volume. */
static void vol_tick(int32_t *cur, int32_t *ctr, uint16_t raw) {
    if (!(raw & 0x8000)) { *cur = (int16_t)(raw << 1); *ctr = 0; return; }
    Env e = { 0 };
    e.exp = (raw >> 14) & 1; e.dec = (raw >> 13) & 1; e.neg = (raw >> 12) & 1;
    e.shift = (raw >> 2) & 31; e.step = raw & 3; e.never = (raw & 0x7F) == 0x7F;
    env_tick(&e, cur, ctr);
}

static int g_kon_logged[2];
static void key_on(int c, int n) {
    SVoice *v = &g_c[c].v[n];
    v->nax = ((((uint32_t)RG(c, 0x1C0 + 12 * n) & 0xF) << 16) | RG(c, 0x1C2 + 12 * n)) & 0xFFFF8;
    RG(c, 0x1C4 + 12 * n) = (uint16_t)(v->nax >> 16); RG(c, 0x1C6 + 12 * n) = (uint16_t)v->nax;   /* LSAX starts at the start address */
    v->cnt = 0; v->h1 = v->h2 = 0; memset(v->prev, 0, sizeof v->prev);
    v->phase = 1; v->lvl = 0; v->ctr = 0;
    g_c[c].endx &= ~(1u << n);
    set_nax(c, n);
    decode_block(c, n);
    if (g_kon_logged[c] < 8) { g_kon_logged[c]++; LOG("spu2: core %d voice %d key on, addr %05X pitch %04X adsr %04X/%04X vol %04X/%04X", c, n, v->nax * 2, RG(c, n * 16 + 4), RG(c, n * 16 + 6), RG(c, n * 16 + 8), RG(c, n * 16), RG(c, n * 16 + 2)); }
}
static void key_off(int c, int n) {
    SVoice *v = &g_c[c].v[n];
    if (v->phase) { v->phase = 4; v->ctr = 0; }
}

/* ------------------------------------------------------------- reverb */
/* The reverb is the PS1 SPU's network (same-side and different-side
 * reflections, four comb taps, two all-pass filters) with the SPU2's
 * register names: IIR_ALPHA=vIIR, ACC_COEF_A-D=vCOMB1-4, IIR_COEF=vWALL,
 * FB_ALPHA=vAPF1, FB_X=vAPF2; FB_SRC_A/B=dAPF1/2; the 20 address registers
 * at 2EC-338 in the same order as the PS1's mLSAME..mRAPF2. Addresses are
 * offsets from ESA inside the ESA..EEA area. It runs at 24 kHz. */
static uint32_t rv_esa(int c) { return ((uint32_t)(RG(c, 0x2E0) & 0xF) << 16) | RG(c, 0x2E2); }
static uint32_t rv_size(int c) {
    uint32_t eea = ((uint32_t)(RG(c, 0x33C) & 0xF) << 16) | 0xFFFF, esa = rv_esa(c);
    return eea >= esa ? eea - esa + 1 : 0;
}
static uint32_t rv_adr(int c, int32_t off) {
    uint32_t size = rv_size(c);
    if (!size) return 0;
    int64_t r = ((int64_t)g_c[c].rv_cur + off) % (int64_t)size;
    if (r < 0) r += size;
    return (rv_esa(c) + (uint32_t)r) & 0xFFFFF;
}
static int32_t rv_get(int c, int32_t off) { return (int16_t)g_ram[rv_adr(c, off)]; }
static void rv_set(int c, int32_t off, int32_t v) {
    uint32_t a = rv_adr(c, off);
    g_ram[a] = (uint16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
    irq_chk(c, a, 1);
}
static int32_t rmul(int32_t a, int32_t b) { return (a * b) >> 15; }
static int32_t clamp16(int32_t v) { return v > 32767 ? 32767 : (v < -32768 ? -32768 : v); }
#define AD(o) ((int32_t)(((((uint32_t)RG(c, o)) << 16) | RG(c, (o) + 2)) & 0xFFFFF))   /* a 20-bit address register pair */

static void reverb_step(int c, int32_t inl, int32_t inr) {
    SCore *k = &g_c[c];
    int32_t vIIR = (int16_t)RV(c, 0x14), vC1 = (int16_t)RV(c, 0x16), vC2 = (int16_t)RV(c, 0x18), vC3 = (int16_t)RV(c, 0x1A), vC4 = (int16_t)RV(c, 0x1C);
    int32_t vWALL = (int16_t)RV(c, 0x1E), vAPF1 = (int16_t)RV(c, 0x20), vAPF2 = (int16_t)RV(c, 0x22);
    int32_t dAPF1 = AD(0x2E4), dAPF2 = AD(0x2E8);
    int32_t mLSAME = AD(0x2EC), mRSAME = AD(0x2F0), mLCOMB1 = AD(0x2F4), mRCOMB1 = AD(0x2F8), mLCOMB2 = AD(0x2FC), mRCOMB2 = AD(0x300);
    int32_t dLSAME = AD(0x304), dRSAME = AD(0x308), mLDIFF = AD(0x30C), mRDIFF = AD(0x310), mLCOMB3 = AD(0x314), mRCOMB3 = AD(0x318);
    int32_t mLCOMB4 = AD(0x31C), mRCOMB4 = AD(0x320), dLDIFF = AD(0x324), dRDIFF = AD(0x328);
    int32_t mLAPF1 = AD(0x32C), mRAPF1 = AD(0x330), mLAPF2 = AD(0x334), mRAPF2 = AD(0x338);
    int32_t lin = rmul(inl, (int16_t)RV(c, 0x24)), rin = rmul(inr, (int16_t)RV(c, 0x26));
    rv_set(c, mLSAME, rmul(lin + rmul(rv_get(c, dLSAME), vWALL) - rv_get(c, mLSAME - 1), vIIR) + rv_get(c, mLSAME - 1));
    rv_set(c, mRSAME, rmul(rin + rmul(rv_get(c, dRSAME), vWALL) - rv_get(c, mRSAME - 1), vIIR) + rv_get(c, mRSAME - 1));
    rv_set(c, mLDIFF, rmul(lin + rmul(rv_get(c, dRDIFF), vWALL) - rv_get(c, mLDIFF - 1), vIIR) + rv_get(c, mLDIFF - 1));
    rv_set(c, mRDIFF, rmul(rin + rmul(rv_get(c, dLDIFF), vWALL) - rv_get(c, mRDIFF - 1), vIIR) + rv_get(c, mRDIFF - 1));
    int32_t l = rmul(vC1, rv_get(c, mLCOMB1)) + rmul(vC2, rv_get(c, mLCOMB2)) + rmul(vC3, rv_get(c, mLCOMB3)) + rmul(vC4, rv_get(c, mLCOMB4));
    int32_t r = rmul(vC1, rv_get(c, mRCOMB1)) + rmul(vC2, rv_get(c, mRCOMB2)) + rmul(vC3, rv_get(c, mRCOMB3)) + rmul(vC4, rv_get(c, mRCOMB4));
    l = l - rmul(vAPF1, rv_get(c, mLAPF1 - dAPF1)); rv_set(c, mLAPF1, l); l = rmul(l, vAPF1) + rv_get(c, mLAPF1 - dAPF1);
    r = r - rmul(vAPF1, rv_get(c, mRAPF1 - dAPF1)); rv_set(c, mRAPF1, r); r = rmul(r, vAPF1) + rv_get(c, mRAPF1 - dAPF1);
    l = l - rmul(vAPF2, rv_get(c, mLAPF2 - dAPF2)); rv_set(c, mLAPF2, l); l = rmul(l, vAPF2) + rv_get(c, mLAPF2 - dAPF2);
    r = r - rmul(vAPF2, rv_get(c, mRAPF2 - dAPF2)); rv_set(c, mRAPF2, r); r = rmul(r, vAPF2) + rv_get(c, mRAPF2 - dAPF2);
    k->rev_out[0] = clamp16(l); k->rev_out[1] = clamp16(r);
    uint32_t size = rv_size(c);
    if (size && ++k->rv_cur >= size) k->rv_cur = 0;
}

/* -------------------------------------------------------------- mixer */
/* ADMA input (MEMIN): 256-sample blocks the DMA fills, left then right, into
 * sound RAM at 2000h (core 0) or 2400h (core 1) in halfwords, two buffers
 * each. A buffer is read once the whole block has arrived. */
static uint32_t memin_base(int c, int buf) { return 0x2000 + 0x400 * c + 0x100 * buf; }
static void memin_read(int c, int32_t *l, int32_t *r) {
    SCore *k = &g_c[c];
    *l = *r = 0;
    if (!(RG(c, 0x1B0) & (1 << c)) || !k->a_full[k->a_rb]) return;   /* off, or the driver has not delivered the next block: silence */
    *l = (int16_t)g_ram[memin_base(c, k->a_rb) + k->a_rpos];
    *r = (int16_t)g_ram[memin_base(c, k->a_rb) + 0x200 + k->a_rpos];
    if (++k->a_rpos >= 256) { k->a_rpos = 0; k->a_full[k->a_rb] = 0; k->a_rb ^= 1; }
}

/* MMIX gates: 11/10 voice dry L/R, 9/8 voice wet L/R, 7/6 ADMA dry L/R, 5/4
 * ADMA wet L/R, 3/2 external input dry L/R, 1/0 external input wet L/R (the
 * defaults the driver writes fit this: 0xFF0 on core 0, 0xFFC on core 1,
 * whose external input is core 0's output). */
static void core_mix(int c, int32_t ext_l, int32_t ext_r) {
    SCore *k = &g_c[c];
    uint32_t attr = ATTR(c), mmix = RG(c, 0x198);
    uint32_t pmon = RG(c, 0x180) | ((uint32_t)RG(c, 0x182) << 16), non = RG(c, 0x184) | ((uint32_t)RG(c, 0x186) << 16);
    uint32_t vdl = RG(c, 0x188) | ((uint32_t)RG(c, 0x18A) << 16), vwl = RG(c, 0x18C) | ((uint32_t)RG(c, 0x18E) << 16);
    uint32_t vdr = RG(c, 0x190) | ((uint32_t)RG(c, 0x192) << 16), vwr = RG(c, 0x194) | ((uint32_t)RG(c, 0x196) << 16);
    int32_t dl = 0, dr = 0, wl = 0, wr = 0;

    {   /* noise generator: clock shift and step from ATTR bits 8-13 */
        int nshift = (attr >> 10) & 15, nstep = ((attr >> 8) & 3) + 4;
        k->noise_t -= nstep;
        if (k->noise_t < 0) {
            int parity = ((k->noise >> 15) ^ (k->noise >> 12) ^ (k->noise >> 11) ^ (k->noise >> 10) ^ 1) & 1;
            k->noise = ((k->noise << 1) | parity) & 0xFFFF;
            k->noise_t += 0x20000 >> nshift;
            if (k->noise_t < 0) k->noise_t += 0x20000 >> nshift;
        }
    }
    vol_tick(&k->mv[0], &k->mvc[0], RV(c, 0)); vol_tick(&k->mv[1], &k->mvc[1], RV(c, 2));
    for (int n = 0; n < 24; n++) {
        SVoice *v = &k->v[n];
        if (!v->phase) { v->out = 0; continue; }
        int32_t step = RG(c, n * 16 + 4);
        if ((pmon >> n) & 1 && n > 0) step = (((int16_t)step * (k->v[n - 1].out + 0x8000)) >> 15) & 0xFFFF;
        if (step > 0x3FFF) step = 0x4000;
        int32_t s;
        if ((non >> n) & 1) s = (int16_t)k->noise;
        else {   /* 4-point Gaussian over the three previous samples and the next */
            int i = (v->cnt >> 4) & 0xFF;
            s = (g_gauss[0x0FF - i] * v->prev[0]) >> 15;
            s += (g_gauss[0x1FF - i] * v->prev[1]) >> 15;
            s += (g_gauss[0x100 + i] * v->prev[2]) >> 15;
            s += (g_gauss[0x000 + i] * v->buf[v->pos]) >> 15;
        }
        v->cnt += (uint32_t)step;
        while (v->cnt >= 0x1000) {
            v->cnt -= 0x1000;
            v->prev[0] = v->prev[1]; v->prev[1] = v->prev[2]; v->prev[2] = v->buf[v->pos];
            if (++v->pos >= 28) { advance_block(c, n); if (!v->phase) break; }
        }
        adsr_tick(c, n);
        int32_t o = (s * v->lvl) >> 15;
        v->out = o;
        vol_tick(&v->vol[0], &v->vctr[0], RG(c, n * 16)); vol_tick(&v->vol[1], &v->vctr[1], RG(c, n * 16 + 2));
        int32_t l = (o * v->vol[0]) >> 15, r = (o * v->vol[1]) >> 15;
        if ((vdl >> n) & 1 && (mmix & 0x800)) dl += l;
        if ((vdr >> n) & 1 && (mmix & 0x400)) dr += r;
        if ((vwl >> n) & 1 && (mmix & 0x200)) wl += l;
        if ((vwr >> n) & 1 && (mmix & 0x100)) wr += r;
    }
    {   /* ADMA input (BVOL) and the external input (AVOL; core 0's output on core 1) */
        int32_t ml, mr;
        memin_read(c, &ml, &mr);
        ml = (ml * (int16_t)RV(c, 0xC)) >> 15; mr = (mr * (int16_t)RV(c, 0xE)) >> 15;
        if (mmix & 0x80) dl += ml;
        if (mmix & 0x40) dr += mr;
        if (mmix & 0x20) wl += ml;
        if (mmix & 0x10) wr += mr;
        ext_l = (ext_l * (int16_t)RV(c, 8)) >> 15; ext_r = (ext_r * (int16_t)RV(c, 0xA)) >> 15;
        if (mmix & 8) dl += ext_l;
        if (mmix & 4) dr += ext_r;
        if (mmix & 2) wl += ext_l;
        if (mmix & 1) wr += ext_r;
    }
    int32_t el = 0, er = 0;
    if (attr & 0x80) {   /* effects on: the reverb runs at half rate, fed the average of two samples */
        k->rev_in[0] += wl; k->rev_in[1] += wr;
        if (++k->rev_ph >= 2) {
            k->rev_ph = 0;
            reverb_step(c, clamp16(k->rev_in[0] / 2), clamp16(k->rev_in[1] / 2));
            k->rev_in[0] = k->rev_in[1] = 0;
        }
        el = (k->rev_out[0] * (int16_t)RV(c, 4)) >> 15; er = (k->rev_out[1] * (int16_t)RV(c, 6)) >> 15;
    }
    dl = (clamp16(dl + el) * k->mv[0]) >> 15;
    dr = (clamp16(dr + er) * k->mv[1]) >> 15;
    if (!(attr & 0x8000)) dl = dr = 0;   /* the core is switched off */
    k->out[0] = clamp16(dl); k->out[1] = clamp16(dr);
}

/* ------------------------------------------------------------- output */
/* 48 kHz to 44.1 kHz by linear interpolation, pushed in 512-frame chunks.
 * PCX_SPU2_WAV=<path> also records the 48 kHz stereo output to a WAV file
 * (testing; the header is kept valid as the file grows). */
static FILE *g_wav;
static int g_wav_state;               /* 0 not looked at yet, 1 on, -1 off */
static uint32_t g_wav_frames;
static int g_nonsilent;
static void wav_header(void) {
    uint32_t d = g_wav_frames * 4, h[11] = { 0x46464952, 36 + d, 0x45564157, 0x20746D66, 16, 0x00020001, 48000, 48000 * 4, 0x00100004, 0x61746164, d };
    fseek(g_wav, 0, SEEK_SET); fwrite(h, 4, 11, g_wav); fseek(g_wav, 0, SEEK_END);
}
static void wav_put(const int16_t *s) {
    if (!g_wav_state) {
        const char *p = getenv("PCX_SPU2_WAV");
        g_wav_state = (p && *p && (g_wav = fopen(p, "wb")) != NULL) ? 1 : -1;
        if (g_wav_state > 0) wav_header();
    }
    if (g_wav_state < 0) return;
    fwrite(s, 4, 1, g_wav);
    if (!(++g_wav_frames & 0x3FFF)) { wav_header(); fflush(g_wav); }
}
static int16_t g_prev[2], g_obuf[512 * 2];
static int g_on;
static double g_phase;
static void out_sample(int16_t l, int16_t r) {
    int16_t s[2] = { l, r };
    wav_put(s);
    if (!g_nonsilent && (l > 64 || l < -64 || r > 64 || r < -64)) { g_nonsilent = 1; LOG("spu2: first audible output sample (%d, %d) after %u frames", l, r, g_wav_frames); }
    while (g_phase <= 1.0) {
        g_obuf[g_on * 2] = (int16_t)(g_prev[0] + (l - g_prev[0]) * g_phase);
        g_obuf[g_on * 2 + 1] = (int16_t)(g_prev[1] + (r - g_prev[1]) * g_phase);
        g_phase += 48000.0 / 44100.0;
        if (++g_on == 512) { host_audio_push(g_obuf, 512); g_on = 0; }
    }
    g_phase -= 1.0;
    g_prev[0] = l; g_prev[1] = r;
}

void spu2_run(int iop_cycles) {
    for (int c = 0; c < 2; c++) if (g_c[c].dma_busy > 0) g_c[c].dma_busy -= iop_cycles;
    g_acc += iop_cycles;
    if (g_acc > 768 * 4096) g_acc = 768 * 4096;
    while (g_acc >= 768) {
        g_acc -= 768;
        core_mix(0, 0, 0);
        core_mix(1, g_c[0].out[0], g_c[0].out[1]);
        out_sample((int16_t)g_c[1].out[0], (int16_t)g_c[1].out[1]);
    }
}

/* ---------------------------------------------------------- registers */
void spu2_reset(void) {
    memset(g_ram, 0, sizeof g_ram); memset(g_reg, 0, sizeof g_reg); memset(g_c, 0, sizeof g_c);
    for (int c = 0; c < 2; c++) g_c[c].noise = 1;
    g_acc = 0; g_on = 0; g_phase = 0; g_prev[0] = g_prev[1] = 0;
}

uint16_t spu2_io_rd(uint32_t a) {
    a &= 0xFFE;
    if (a < 0x800) {
        int c = a >= 0x400;
        uint32_t o = a - c * 0x400;
        SCore *k = &g_c[c];
        if (o < 0x180) {
            int n = o >> 4;
            switch (o & 15) {
            case 0xA: return (uint16_t)k->v[n].lvl;             /* ENVX */
            case 0xC: return (uint16_t)k->v[n].vol[0];          /* VOLXL, VOLXR */
            case 0xE: return (uint16_t)k->v[n].vol[1];
            }
        } else switch (o) {
        case 0x1A8: return (uint16_t)(k->tsa >> 16);
        case 0x1AA: return (uint16_t)k->tsa;
        case 0x1AC: { irq_chk(c, k->tsa, 1); uint16_t v = g_ram[k->tsa]; k->tsa = (k->tsa + 1) & 0xFFFFF; return v; }   /* manual read */
        case 0x340: return (uint16_t)k->endx;
        case 0x342: return (uint16_t)(k->endx >> 16) & 0xFF;
        case 0x344: {   /* STATX as on the PS1 SPU: ATTR bits 0-5, bit 7 DMA request (ATTR bit 5), 8/9 DMA write/read, 10 busy while a transfer moves data */
            uint16_t at = ATTR(c), st = at & 0x3F, m = (at >> 4) & 3;
            if (at & 0x20) st |= 0x80;
            if (m == 2) st |= 0x100;
            if (m == 3) st |= 0x200;
            if (k->dma_busy > 0) st |= 0x400;
            return st;
        }
        }
    }
    if (a >= 0x770 && a < 0x7B0 && ((a - 0x760) % 0x28 == 0x10 || (a - 0x760) % 0x28 == 0x12))   /* MVOLXL/R: the current master volume */
        return (uint16_t)g_c[(a - 0x760) / 0x28].mv[((a - 0x760) % 0x28) >> 1 & 1];
    return g_reg[a >> 1];
}

void spu2_io_wr(uint32_t a, uint16_t v) {
    a &= 0xFFE;
    g_reg[a >> 1] = v;
    if (a >= 0x800) return;
    int c = a >= 0x400;
    uint32_t o = a - c * 0x400;
    SCore *k = &g_c[c];
    switch (o) {
    case 0x19A: if (!(v & 0x40)) IRQINFO &= (uint16_t)~(4 << c); break;      /* ATTR: clearing the IRQ enable acknowledges the interrupt */
    case 0x1A0: for (int n = 0; n < 16; n++) if (v >> n & 1) key_on(c, n); break;
    case 0x1A2: for (int n = 0; n < 8; n++) if (v >> n & 1) key_on(c, 16 + n); break;
    case 0x1A4: for (int n = 0; n < 16; n++) if (v >> n & 1) key_off(c, n); break;
    case 0x1A6: for (int n = 0; n < 8; n++) if (v >> n & 1) key_off(c, 16 + n); break;
    case 0x1A8: case 0x1AA: k->tsa = ((uint32_t)(RG(c, 0x1A8) & 0xF) << 16) | RG(c, 0x1AA); break;
    case 0x1AC: irq_chk(c, k->tsa, 1); g_ram[k->tsa] = v; k->tsa = (k->tsa + 1) & 0xFFFFF; break;   /* manual write */
    case 0x1B0:   /* ADMAS: a core's bit starts AutoDMA, clearing it stops it */
        if (!(v & (1 << c))) { k->a_wb = k->a_rb = k->a_rpos = 0; k->a_wfill = 0; k->a_full[0] = k->a_full[1] = 0; }
        break;
    case 0x340: case 0x342: break;
    }
}

/* DMA: sound RAM from IOP RAM at the transfer start address, or, while
 * ADMAS has this core's bit set, AutoDMA blocks (512 halfwords: 256 left then
 * 256 right) that wait for a free buffer. Normal transfers are taken at
 * once; STATX shows busy (bit 10) for a short while after each. */
int spu2_dma_write(int core, const uint16_t *data, uint32_t hw) {
    SCore *k = &g_c[core];
    if (!hw) return 0;
    if (RG(core, 0x1B0) & (1 << core)) {
        { static int n; if (!n++) LOG("spu2: core %d AutoDMA stream started", core); }
        if (k->a_full[k->a_wb]) return 0;
        uint32_t room = 512 - k->a_wfill, n = hw < room ? hw : room;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t f = k->a_wfill + i;
            g_ram[memin_base(core, k->a_wb) + (f < 256 ? f : 0x200 + f - 256)] = data[i];
        }
        k->a_wfill += n;
        if (k->a_wfill >= 512) { k->a_wfill = 0; k->a_full[k->a_wb] = 1; k->a_wb ^= 1; }
        return (int)n;
    }
    irq_chk(core, k->tsa, hw);
    { static int n; if (n++ < 12) LOG("spu2: core %d DMA write %u halfwords to %05X", core, hw, k->tsa * 2); }
    for (uint32_t i = 0; i < hw; i++) { g_ram[k->tsa] = data[i]; k->tsa = (k->tsa + 1) & 0xFFFFF; }
    RG(core, 0x1A8) = (uint16_t)(k->tsa >> 16); RG(core, 0x1AA) = (uint16_t)k->tsa;
    k->dma_busy = (int)(hw > 1024 ? 4096 : hw * 4);
    return (int)hw;
}
int spu2_dma_read(int core, uint16_t *out, uint32_t hw) {
    SCore *k = &g_c[core];
    irq_chk(core, k->tsa, hw);
    for (uint32_t i = 0; i < hw; i++) { out[i] = g_ram[k->tsa]; k->tsa = (k->tsa + 1) & 0xFFFFF; }
    RG(core, 0x1A8) = (uint16_t)(k->tsa >> 16); RG(core, 0x1AA) = (uint16_t)k->tsa;
    k->dma_busy = (int)(hw > 1024 ? 4096 : hw * 4);
    return (int)hw;
}
