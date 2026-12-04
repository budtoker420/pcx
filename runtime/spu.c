/* SPU: 24-voice ADPCM sound processor with ADSR, reverb and CD audio mixing.
 * Output is 44.1 kHz stereo, generated in step with emulated time. */
#include "psx.h"

static uint8_t spuram[0x80000];
static uint16_t regs[0x200];       /* raw register file (0x1F801C00..0x1F801FFF) / 2 */

typedef struct Voice {
    uint32_t cur_addr, start_addr, repeat_addr;
    uint32_t counter;              /* 12-bit fraction pitch counter */
    int16_t buf[28];
    int16_t prev[4];               /* history for interpolation */
    int32_t h1, h2;                /* ADPCM decoder history */
    int buf_pos;                   /* next sample in buf */
    int adsr_phase;                /* 0 off, 1 attack, 2 decay, 3 sustain, 4 release */
    int32_t adsr_level;
    int32_t adsr_wait;
    int32_t out;                   /* last output (for pitch modulation) */
    int block_flags;
} Voice;

static Voice voice[24];
static uint32_t endx;
static uint32_t xfer_addr;
static uint16_t spucnt, spustat;
static uint32_t reverb_pos;
static uint64_t last_cyc;
static int32_t noise_level = 1, noise_count;
static int reverb_phase;
static int32_t rev_in_l, rev_in_r, rev_out_l, rev_out_r;

#define R16(off) regs[(off) >> 1]

/* -------------------------------------------------------------- ADPCM */
static const int fpos[5] = { 0, 60, 115, 98, 122 };
static const int fneg[5] = { 0, 0, -52, -55, -60 };

static void check_irq(uint32_t addr, uint32_t len) {
    if (!(spucnt & 0x40)) return;
    uint32_t ia = (uint32_t)R16(0x1A4) * 8;
    if (ia >= addr && ia < addr + len) {
        if (!(spustat & 0x40)) { spustat |= 0x40; irq_raise(IRQ_SPU); }
    }
}

static void decode_block(Voice *v) {
    uint32_t a = v->cur_addr & 0x7FFF0;
    check_irq(a, 16);
    uint8_t hdr = spuram[a], flags = spuram[a + 1];
    int shift = hdr & 15, filt = (hdr >> 4) & 7;
    if (shift > 12) shift = 9;
    if (filt > 4) filt = 4;
    if (flags & 4) v->repeat_addr = a;
    for (int i = 0; i < 28; i++) {
        uint8_t b = spuram[a + 2 + (i >> 1)];
        int32_t s = (int16_t)(((i & 1) ? (b >> 4) : (b & 15)) << 12);
        s >>= shift;
        s += (v->h1 * fpos[filt] + v->h2 * fneg[filt] + 32) >> 6;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        v->h2 = v->h1; v->h1 = s;
        v->buf[i] = (int16_t)s;
    }
    v->block_flags = flags;
    v->buf_pos = 0;
}

static void advance_block(Voice *v, int n) {
    int flags = v->block_flags;
    if (flags & 1) {
        endx |= 1u << n;
        v->cur_addr = v->repeat_addr;
        if (!(flags & 2)) { v->adsr_phase = 4; v->adsr_level = 0; }
    } else {
        v->cur_addr = (v->cur_addr + 16) & 0x7FFF0;
    }
    decode_block(v);
}

/* --------------------------------------------------------------- ADSR */
static void adsr_tick(Voice *v, int n) {
    uint16_t lo = R16(n * 16 + 8), hi = R16(n * 16 + 10);
    int exp_mode, decrease, shift, step;
    int32_t target = -1;
    switch (v->adsr_phase) {
    case 1: exp_mode = lo >> 15; decrease = 0; shift = (lo >> 10) & 31; step = 7 - ((lo >> 8) & 3); break;
    case 2: exp_mode = 1; decrease = 1; shift = ((lo >> 4) & 15) * 4; step = -8; target = (((lo & 15) + 1) * 0x800); break;
    case 3: exp_mode = hi >> 15; decrease = (hi >> 14) & 1; shift = (hi >> 8) & 31;
            step = decrease ? -8 + ((hi >> 6) & 3) : 7 - ((hi >> 6) & 3); break;
    case 4: exp_mode = (hi >> 5) & 1; decrease = 1; shift = (hi & 31) * 4; step = -8; break;
    default: return;
    }
    if (v->adsr_wait > 0) { v->adsr_wait--; return; }
    int32_t cycles = 1 << (shift > 11 ? shift - 11 : 0);
    int32_t s = step << (shift < 11 ? 11 - shift : 0);
    if (exp_mode && !decrease && v->adsr_level > 0x6000) cycles *= 4;
    if (exp_mode && decrease) s = (s * v->adsr_level) >> 15;
    v->adsr_wait = cycles - 1;
    v->adsr_level += s;
    if (v->adsr_level > 0x7FFF) v->adsr_level = 0x7FFF;
    if (v->adsr_level < 0) v->adsr_level = 0;
    if (v->adsr_phase == 1 && v->adsr_level >= 0x7FFF) { v->adsr_phase = 2; v->adsr_wait = 0; }
    else if (v->adsr_phase == 2 && v->adsr_level <= target) { v->adsr_phase = 3; v->adsr_wait = 0; }
    else if (v->adsr_phase == 4 && v->adsr_level <= 0) { v->adsr_phase = 0; v->adsr_level = 0; }
}

static int32_t vol_of(uint16_t raw) {
    if (raw & 0x8000) return 0x3FFF;    /* sweep mode: approximate as half volume */
    return (int16_t)(raw << 1);
}

static void key_on(int n) {
    Voice *v = &voice[n];
    v->start_addr = (uint32_t)R16(n * 16 + 6) * 8;
    v->cur_addr = v->start_addr;
    v->repeat_addr = v->start_addr;
    v->counter = 0;
    v->h1 = v->h2 = 0;
    memset(v->prev, 0, sizeof v->prev);
    v->adsr_phase = 1;
    v->adsr_level = 0;
    v->adsr_wait = 0;
    endx &= ~(1u << n);
    decode_block(v);
}

static void key_off(int n) {
    if (voice[n].adsr_phase) { voice[n].adsr_phase = 4; voice[n].adsr_wait = 0; }
}

/* ------------------------------------------------------------- reverb */
static int16_t rv_get(uint32_t off) {
    uint32_t base = (uint32_t)R16(0x1A2) * 8;
    uint32_t a = reverb_pos + off;
    uint32_t size = 0x80000 - base;
    if (!size) return 0;
    a = base + ((a - base) % size);
    int16_t v; memcpy(&v, spuram + (a & 0x7FFFE), 2); return v;
}
static void rv_set(uint32_t off, int32_t val) {
    if (!(spucnt & 0x80)) return;
    uint32_t base = (uint32_t)R16(0x1A2) * 8;
    uint32_t a = reverb_pos + off;
    uint32_t size = 0x80000 - base;
    if (!size) return;
    a = base + ((a - base) % size);
    if (val > 32767) val = 32767;
    if (val < -32768) val = -32768;
    int16_t v = (int16_t)val; memcpy(spuram + (a & 0x7FFFE), &v, 2);
}
#define RR(o) ((int32_t)(int16_t)R16(o))
#define RA(o) ((uint32_t)R16(o) * 8)
static int32_t mul(int32_t a, int32_t b) { return (a * b) >> 15; }

static void reverb_step(int32_t inl, int32_t inr) {
    int32_t vIIR = RR(0x1C4), vWALL = RR(0x1CE), vAPF1 = RR(0x1D0), vAPF2 = RR(0x1D2);
    int32_t vC1 = RR(0x1C6), vC2 = RR(0x1C8), vC3 = RR(0x1CA), vC4 = RR(0x1CC);
    uint32_t dAPF1 = RA(0x1C0), dAPF2 = RA(0x1C2);
    uint32_t mLSAME = RA(0x1D4), mRSAME = RA(0x1D6), mLCOMB1 = RA(0x1D8), mRCOMB1 = RA(0x1DA);
    uint32_t mLCOMB2 = RA(0x1DC), mRCOMB2 = RA(0x1DE), dLSAME = RA(0x1E0), dRSAME = RA(0x1E2);
    uint32_t mLDIFF = RA(0x1E4), mRDIFF = RA(0x1E6), mLCOMB3 = RA(0x1E8), mRCOMB3 = RA(0x1EA);
    uint32_t mLCOMB4 = RA(0x1EC), mRCOMB4 = RA(0x1EE), dLDIFF = RA(0x1F0), dRDIFF = RA(0x1F2);
    uint32_t mLAPF1 = RA(0x1F4), mRAPF1 = RA(0x1F6), mLAPF2 = RA(0x1F8), mRAPF2 = RA(0x1FA);
    int32_t lin = mul(inl, RR(0x1FC)), rin = mul(inr, RR(0x1FE));

    rv_set(mLSAME, mul(lin + mul(rv_get(dLSAME), vWALL) - rv_get(mLSAME - 2), vIIR) + rv_get(mLSAME - 2));
    rv_set(mRSAME, mul(rin + mul(rv_get(dRSAME), vWALL) - rv_get(mRSAME - 2), vIIR) + rv_get(mRSAME - 2));
    rv_set(mLDIFF, mul(lin + mul(rv_get(dRDIFF), vWALL) - rv_get(mLDIFF - 2), vIIR) + rv_get(mLDIFF - 2));
    rv_set(mRDIFF, mul(rin + mul(rv_get(dLDIFF), vWALL) - rv_get(mRDIFF - 2), vIIR) + rv_get(mRDIFF - 2));

    int32_t l = mul(vC1, rv_get(mLCOMB1)) + mul(vC2, rv_get(mLCOMB2)) + mul(vC3, rv_get(mLCOMB3)) + mul(vC4, rv_get(mLCOMB4));
    int32_t r = mul(vC1, rv_get(mRCOMB1)) + mul(vC2, rv_get(mRCOMB2)) + mul(vC3, rv_get(mRCOMB3)) + mul(vC4, rv_get(mRCOMB4));

    l = l - mul(vAPF1, rv_get(mLAPF1 - dAPF1)); rv_set(mLAPF1, l); l = mul(l, vAPF1) + rv_get(mLAPF1 - dAPF1);
    r = r - mul(vAPF1, rv_get(mRAPF1 - dAPF1)); rv_set(mRAPF1, r); r = mul(r, vAPF1) + rv_get(mRAPF1 - dAPF1);
    l = l - mul(vAPF2, rv_get(mLAPF2 - dAPF2)); rv_set(mLAPF2, l); l = mul(l, vAPF2) + rv_get(mLAPF2 - dAPF2);
    r = r - mul(vAPF2, rv_get(mRAPF2 - dAPF2)); rv_set(mRAPF2, r); r = mul(r, vAPF2) + rv_get(mRAPF2 - dAPF2);

    rev_out_l = mul(l, RR(0x184));
    rev_out_r = mul(r, RR(0x186));

    uint32_t base = (uint32_t)R16(0x1A2) * 8;
    reverb_pos = (reverb_pos + 2) & 0x7FFFE;
    if (reverb_pos < base) reverb_pos = base;
}

/* -------------------------------------------------------------- mixer */
static int16_t clamp16(int32_t v) { return (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v)); }

static void gen_sample(int16_t *out, int16_t cd_l, int16_t cd_r) {
    int32_t sum_l = 0, sum_r = 0, rl = 0, rr = 0;
    uint32_t pmon = R16(0x190) | ((uint32_t)R16(0x192) << 16);
    uint32_t non = R16(0x194) | ((uint32_t)R16(0x196) << 16);
    uint32_t eon = R16(0x198) | ((uint32_t)R16(0x19A) << 16);

    /* noise generator */
    {
        int nshift = (spucnt >> 10) & 15, nstep = ((spucnt >> 8) & 3) + 4;
        noise_count += nstep << 16 >> (nshift > 15 ? 15 : nshift);
        while (noise_count >= 0x10000) {
            noise_count -= 0x10000;
            int parity = ((noise_level >> 15) ^ (noise_level >> 12) ^ (noise_level >> 11) ^ (noise_level >> 10) ^ 1) & 1;
            noise_level = (noise_level << 1) | parity;
        }
    }

    for (int n = 0; n < 24; n++) {
        Voice *v = &voice[n];
        if (!v->adsr_phase) { v->out = 0; continue; }
        uint32_t step = R16(n * 16 + 4);
        if ((pmon >> n) & 1 && n > 0) {
            int32_t f = voice[n - 1].out + 0x8000;
            step = (uint32_t)(((int32_t)(int16_t)step * f) >> 15) & 0xFFFF;
        }
        if (step > 0x3FFF) step = 0x4000;
        /* linear interpolation between the last consumed and next sample */
        int32_t s;
        if ((non >> n) & 1) {
            s = (int16_t)noise_level;
        } else {
            int32_t t = (int32_t)(v->counter & 0xFFF);
            s = (v->prev[2] * (4096 - t) + v->buf[v->buf_pos] * t) >> 12;
        }
        v->counter += step;
        while (v->counter >= 0x1000) {
            v->counter -= 0x1000;
            v->prev[0] = v->prev[1];
            v->prev[1] = v->prev[2];
            v->prev[2] = v->buf[v->buf_pos];
            if (++v->buf_pos >= 28) advance_block(v, n);
        }
        adsr_tick(v, n);
        int32_t o = (s * v->adsr_level) >> 15;
        v->out = o;
        R16(n * 16 + 12) = (uint16_t)v->adsr_level;
        int32_t l = (o * vol_of(R16(n * 16 + 0))) >> 15;
        int32_t r = (o * vol_of(R16(n * 16 + 2))) >> 15;
        sum_l += l; sum_r += r;
        if ((eon >> n) & 1) { rl += l; rr += r; }
    }
    if (spucnt & 1) {
        int32_t cl = ((int32_t)cd_l * (int16_t)R16(0x1B0)) >> 15;
        int32_t cr = ((int32_t)cd_r * (int16_t)R16(0x1B2)) >> 15;
        sum_l += cl; sum_r += cr;
        if (spucnt & 4) { rl += cl; rr += cr; }
    }
    /* reverb runs at 22.05 kHz */
    rev_in_l += rl; rev_in_r += rr;
    if (++reverb_phase >= 2) {
        reverb_phase = 0;
        reverb_step(clamp16(rev_in_l / 2), clamp16(rev_in_r / 2));
        rev_in_l = rev_in_r = 0;
    }
    sum_l += rev_out_l; sum_r += rev_out_r;
    sum_l = (clamp16(sum_l) * vol_of(R16(0x180))) >> 15;
    sum_r = (clamp16(sum_r) * vol_of(R16(0x182))) >> 15;
    if (!(spucnt & 0x4000) || !(spucnt & 0x8000)) sum_l = sum_r = 0;
    out[0] = clamp16(sum_l);
    out[1] = clamp16(sum_r);
}

void spu_run(uint64_t now) {
    if (now <= last_cyc) return;
    uint64_t n = (now - last_cyc) / 768;
    if (!n) return;
    last_cyc += n * 768;
    static int16_t buf[2048 * 2];
    static int16_t cd[2048 * 2];
    while (n > 0) {
        int chunk = n > 2048 ? 2048 : (int)n;
        cdrom_mix_audio(cd, chunk);
        for (int i = 0; i < chunk; i++) gen_sample(buf + i * 2, cd[i * 2], cd[i * 2 + 1]);
        {   /* PSX_SPU_RAW=1: record the final mixed output, 44.1 kHz stereo s16 (testing) */
            static int on = -1; static FILE *f;
            if (on < 0) { const char *e = getenv("PSX_SPU_RAW"); on = e && *e == '1'; }
            if (on) {
                if (!f) f = fopen(host_data_path("spu_out.raw"), "wb");
                if (f) fwrite(buf, 4, (size_t)chunk, f);
            }
        }
        host_audio_push(buf, chunk);
        n -= chunk;
    }
}

/* ---------------------------------------------------------- registers */
uint16_t spu_read(uint32_t r) {
    uint32_t off = r - 0xC00;
    if (off >= 0x400) return 0;
    spu_run(g_cpu.cyc);
    switch (off) {
    case 0x19C: return (uint16_t)endx;
    case 0x19E: return (uint16_t)(endx >> 16);
    case 0x1AA: return spucnt;
    case 0x1AE: return (spustat & 0xFFC0) | (spucnt & 0x3F);
    case 0x1A6: return (uint16_t)(xfer_addr / 8);
    }
    if (off < 0x180 && (off & 15) == 12) return (uint16_t)voice[off >> 4].adsr_level;
    return R16(off);
}

void spu_write(uint32_t r, uint16_t v) {
    uint32_t off = r - 0xC00;
    if (off >= 0x400) return;
    spu_run(g_cpu.cyc);
    if (off == 0x1AA || off == 0x1B0 || off == 0x1B2 || off == 0x180 || off == 0x182) LOGN(2, "SPU reg %03X = %04X  ra=%08X a0=%08X", off, v, g_cpu.r[31], g_cpu.r[4]);
    R16(off) = v;
    switch (off) {
    case 0x188: for (int i = 0; i < 16; i++) if (v & (1 << i)) key_on(i); break;
    case 0x18A: for (int i = 0; i < 8; i++) if (v & (1 << i)) key_on(16 + i); break;
    case 0x18C: for (int i = 0; i < 16; i++) if (v & (1 << i)) key_off(i); break;
    case 0x18E: for (int i = 0; i < 8; i++) if (v & (1 << i)) key_off(16 + i); break;
    case 0x19C: case 0x19E: break;
    case 0x1A2: reverb_pos = (uint32_t)v * 8; break;
    case 0x1A6: xfer_addr = (uint32_t)v * 8; break;
    case 0x1A8:
        check_irq(xfer_addr, 2);
        memcpy(spuram + (xfer_addr & 0x7FFFE), &v, 2);
        xfer_addr = (xfer_addr + 2) & 0x7FFFF;
        break;
    case 0x1AA:
        spucnt = v;
        if (!(v & 0x40)) spustat &= ~0x40;
        break;
    }
    if (off < 0x180 && (off & 15) == 14) voice[off >> 4].repeat_addr = (uint32_t)v * 8;
}

void spu_dma_write(uint32_t w) {
    check_irq(xfer_addr, 4);
    memcpy(spuram + (xfer_addr & 0x7FFFC), &w, 4);
    xfer_addr = (xfer_addr + 4) & 0x7FFFF;
}

uint32_t spu_dma_read(void) {
    uint32_t w;
    memcpy(&w, spuram + (xfer_addr & 0x7FFFC), 4);
    xfer_addr = (xfer_addr + 4) & 0x7FFFF;
    return w;
}

void spu_init(void) {
    memset(spuram, 0, sizeof spuram);
    memset(regs, 0, sizeof regs);
    memset(voice, 0, sizeof voice);
    last_cyc = 0;
}
