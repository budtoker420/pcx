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
    int32_t adsr_counter;          /* envelope step counter (bit 15 = step) */
    int32_t out;                   /* last output (for pitch modulation) */
    int block_flags;
} Voice;

static Voice voice[24];
static uint32_t endx;
static uint32_t xfer_addr;
static uint16_t spucnt, spustat;
static uint32_t reverb_pos;
static uint64_t last_cyc;
static int32_t noise_level = 1, noise_timer;
static int reverb_phase;
static int32_t rev_in_l, rev_in_r, rev_out_l, rev_out_r;

#define R16(off) regs[(off) >> 1]

/* -------------------------------------------------------------- ADPCM */
static const int fpos[5] = { 0, 60, 115, 98, 122 };
static const int fneg[5] = { 0, 0, -52, -55, -60 };

/* 4-point Gaussian interpolation table (values from the public hardware
 * documentation; each set of four entries sums to about 7F80h). */
static const int16_t gauss[512] = {
    -0x0001, -0x0001, -0x0001, -0x0001, -0x0001, -0x0001, -0x0001, -0x0001,
    -0x0001, -0x0001, -0x0001, -0x0001, -0x0001, -0x0001, -0x0001, -0x0001,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0001,
    0x0001, 0x0001, 0x0001, 0x0002, 0x0002, 0x0002, 0x0003, 0x0003,
    0x0003, 0x0004, 0x0004, 0x0005, 0x0005, 0x0006, 0x0007, 0x0007,
    0x0008, 0x0009, 0x0009, 0x000A, 0x000B, 0x000C, 0x000D, 0x000E,
    0x000F, 0x0010, 0x0011, 0x0012, 0x0013, 0x0015, 0x0016, 0x0018,
    0x0019, 0x001B, 0x001C, 0x001E, 0x0020, 0x0021, 0x0023, 0x0025,
    0x0027, 0x0029, 0x002C, 0x002E, 0x0030, 0x0033, 0x0035, 0x0038,
    0x003A, 0x003D, 0x0040, 0x0043, 0x0046, 0x0049, 0x004D, 0x0050,
    0x0054, 0x0057, 0x005B, 0x005F, 0x0063, 0x0067, 0x006B, 0x006F,
    0x0074, 0x0078, 0x007D, 0x0082, 0x0087, 0x008C, 0x0091, 0x0096,
    0x009C, 0x00A1, 0x00A7, 0x00AD, 0x00B3, 0x00BA, 0x00C0, 0x00C7,
    0x00CD, 0x00D4, 0x00DB, 0x00E3, 0x00EA, 0x00F2, 0x00FA, 0x0101,
    0x010A, 0x0112, 0x011B, 0x0123, 0x012C, 0x0135, 0x013F, 0x0148,
    0x0152, 0x015C, 0x0166, 0x0171, 0x017B, 0x0186, 0x0191, 0x019C,
    0x01A8, 0x01B4, 0x01C0, 0x01CC, 0x01D9, 0x01E5, 0x01F2, 0x0200,
    0x020D, 0x021B, 0x0229, 0x0237, 0x0246, 0x0255, 0x0264, 0x0273,
    0x0283, 0x0293, 0x02A3, 0x02B4, 0x02C4, 0x02D6, 0x02E7, 0x02F9,
    0x030B, 0x031D, 0x0330, 0x0343, 0x0356, 0x036A, 0x037E, 0x0392,
    0x03A7, 0x03BC, 0x03D1, 0x03E7, 0x03FC, 0x0413, 0x042A, 0x0441,
    0x0458, 0x0470, 0x0488, 0x04A0, 0x04B9, 0x04D2, 0x04EC, 0x0506,
    0x0520, 0x053B, 0x0556, 0x0572, 0x058E, 0x05AA, 0x05C7, 0x05E4,
    0x0601, 0x061F, 0x063E, 0x065C, 0x067C, 0x069B, 0x06BB, 0x06DC,
    0x06FD, 0x071E, 0x0740, 0x0762, 0x0784, 0x07A7, 0x07CB, 0x07EF,
    0x0813, 0x0838, 0x085D, 0x0883, 0x08A9, 0x08D0, 0x08F7, 0x091E,
    0x0946, 0x096F, 0x0998, 0x09C1, 0x09EB, 0x0A16, 0x0A40, 0x0A6C,
    0x0A98, 0x0AC4, 0x0AF1, 0x0B1E, 0x0B4C, 0x0B7A, 0x0BA9, 0x0BD8,
    0x0C07, 0x0C38, 0x0C68, 0x0C99, 0x0CCB, 0x0CFD, 0x0D30, 0x0D63,
    0x0D97, 0x0DCB, 0x0E00, 0x0E35, 0x0E6B, 0x0EA1, 0x0ED7, 0x0F0F,
    0x0F46, 0x0F7F, 0x0FB7, 0x0FF1, 0x102A, 0x1065, 0x109F, 0x10DB,
    0x1116, 0x1153, 0x118F, 0x11CD, 0x120B, 0x1249, 0x1288, 0x12C7,
    0x1307, 0x1347, 0x1388, 0x13C9, 0x140B, 0x144D, 0x1490, 0x14D4,
    0x1517, 0x155C, 0x15A0, 0x15E6, 0x162C, 0x1672, 0x16B9, 0x1700,
    0x1747, 0x1790, 0x17D8, 0x1821, 0x186B, 0x18B5, 0x1900, 0x194B,
    0x1996, 0x19E2, 0x1A2E, 0x1A7B, 0x1AC8, 0x1B16, 0x1B64, 0x1BB3,
    0x1C02, 0x1C51, 0x1CA1, 0x1CF1, 0x1D42, 0x1D93, 0x1DE5, 0x1E37,
    0x1E89, 0x1EDC, 0x1F2F, 0x1F82, 0x1FD6, 0x202A, 0x207F, 0x20D4,
    0x2129, 0x217F, 0x21D5, 0x222C, 0x2282, 0x22DA, 0x2331, 0x2389,
    0x23E1, 0x2439, 0x2492, 0x24EB, 0x2545, 0x259E, 0x25F8, 0x2653,
    0x26AD, 0x2708, 0x2763, 0x27BE, 0x281A, 0x2876, 0x28D2, 0x292E,
    0x298B, 0x29E7, 0x2A44, 0x2AA1, 0x2AFF, 0x2B5C, 0x2BBA, 0x2C18,
    0x2C76, 0x2CD4, 0x2D33, 0x2D91, 0x2DF0, 0x2E4F, 0x2EAE, 0x2F0D,
    0x2F6C, 0x2FCC, 0x302B, 0x308B, 0x30EA, 0x314A, 0x31AA, 0x3209,
    0x3269, 0x32C9, 0x3329, 0x3389, 0x33E9, 0x3449, 0x34A9, 0x3509,
    0x3569, 0x35C9, 0x3629, 0x3689, 0x36E8, 0x3748, 0x37A8, 0x3807,
    0x3867, 0x38C6, 0x3926, 0x3985, 0x39E4, 0x3A43, 0x3AA2, 0x3B00,
    0x3B5F, 0x3BBD, 0x3C1B, 0x3C79, 0x3CD7, 0x3D35, 0x3D92, 0x3DEF,
    0x3E4C, 0x3EA9, 0x3F05, 0x3F62, 0x3FBD, 0x4019, 0x4074, 0x40D0,
    0x412A, 0x4185, 0x41DF, 0x4239, 0x4292, 0x42EB, 0x4344, 0x439C,
    0x43F4, 0x444C, 0x44A3, 0x44FA, 0x4550, 0x45A6, 0x45FC, 0x4651,
    0x46A6, 0x46FA, 0x474E, 0x47A1, 0x47F4, 0x4846, 0x4898, 0x48E9,
    0x493A, 0x498A, 0x49D9, 0x4A29, 0x4A77, 0x4AC5, 0x4B13, 0x4B5F,
    0x4BAC, 0x4BF7, 0x4C42, 0x4C8D, 0x4CD7, 0x4D20, 0x4D68, 0x4DB0,
    0x4DF7, 0x4E3E, 0x4E84, 0x4EC9, 0x4F0E, 0x4F52, 0x4F95, 0x4FD7,
    0x5019, 0x505A, 0x509A, 0x50DA, 0x5118, 0x5156, 0x5194, 0x51D0,
    0x520C, 0x5247, 0x5281, 0x52BA, 0x52F3, 0x532A, 0x5361, 0x5397,
    0x53CC, 0x5401, 0x5434, 0x5467, 0x5499, 0x54CA, 0x54FA, 0x5529,
    0x5558, 0x5585, 0x55B2, 0x55DE, 0x5609, 0x5632, 0x565B, 0x5684,
    0x56AB, 0x56D1, 0x56F6, 0x571B, 0x573E, 0x5761, 0x5782, 0x57A3,
    0x57C3, 0x57E2, 0x57FF, 0x581C, 0x5838, 0x5853, 0x586D, 0x5886,
    0x589E, 0x58B5, 0x58CB, 0x58E0, 0x58F4, 0x5907, 0x5919, 0x592A,
    0x593A, 0x5949, 0x5958, 0x5965, 0x5971, 0x597C, 0x5986, 0x598F,
    0x5997, 0x599E, 0x59A4, 0x59A9, 0x59AD, 0x59B0, 0x59B2, 0x59B3,
};

static void check_irq(uint32_t addr, uint32_t len) {
    if ((spucnt & 0xC0) != 0xC0) return;     /* IRQ enable needs the SPU enabled */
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

/* ----------------------------------------------------------- envelopes */
/* One envelope generator, used for the ADSR phases and for volume sweeps,
 * as documented: a 7-bit rate (shift 0-31, step +7..+4 / -8..-5), a counter
 * that steps when bit 15 is reached, an exponential mode (slower linear
 * increase above 6000h, decrease proportional to the level), and saturation.
 * Called once per 44.1 kHz sample. */
typedef struct Env { int exp, dec, neg, shift, step, never; } Env;

static void env_tick(const Env *e, int32_t *level, int32_t *counter) {
    if (e->never) return;                    /* all rate bits set: never steps */
    int32_t step = 7 - e->step;
    if (e->dec ^ e->neg) step = ~step;       /* +7,+6,+5,+4 -> -8,-7,-6,-5 */
    step <<= (e->shift < 11 ? 11 - e->shift : 0);
    int32_t inc = 0x8000 >> (e->shift > 11 ? e->shift - 11 : 0);
    if (e->exp && !e->dec && *level > 0x6000) {
        if (e->shift < 10) step >>= 2;
        else if (e->shift >= 11) inc >>= 2;
        else { step >>= 1; inc >>= 1; }
    } else if (e->exp && e->dec) {
        step = step * *level / 0x8000;
    }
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

static void adsr_tick(Voice *v, int n) {
    uint16_t lo = R16(n * 16 + 8), hi = R16(n * 16 + 10);
    Env e = { 0 };
    int32_t target = -1;
    switch (v->adsr_phase) {
    case 1: e.exp = lo >> 15; e.shift = (lo >> 10) & 31; e.step = (lo >> 8) & 3;
            e.never = e.shift == 31 && e.step == 3; break;
    case 2: e.exp = 1; e.dec = 1; e.shift = (lo >> 4) & 15; e.step = 0;
            target = ((lo & 15) + 1) * 0x800; break;
    case 3: e.exp = hi >> 15; e.dec = (hi >> 14) & 1; e.shift = (hi >> 8) & 31; e.step = (hi >> 6) & 3;
            e.never = e.shift == 31 && e.step == 3; break;
    case 4: e.exp = (hi >> 5) & 1; e.dec = 1; e.shift = hi & 31; e.step = 0;
            e.never = e.shift == 31; break;
    default: return;
    }
    env_tick(&e, &v->adsr_level, &v->adsr_counter);
    if (v->adsr_phase == 1 && v->adsr_level >= 0x7FFF) { v->adsr_phase = 2; v->adsr_counter = 0; }
    else if (v->adsr_phase == 2 && v->adsr_level <= target) { v->adsr_phase = 3; v->adsr_counter = 0; }
    else if (v->adsr_phase == 4 && v->adsr_level <= 0) { v->adsr_phase = 0; v->adsr_level = 0; }
}

/* Voice and main volumes: bit 15 clear = fixed volume (value * 2), set =
 * sweep from the current volume with the envelope generator. The current
 * volumes are readable at 1F801E00h+N*4 and 1F801DB8h. */
typedef struct Vol { int32_t cur, counter; } Vol;
static Vol vvol[24][2], mvol[2];

static void vol_tick(Vol *v, uint16_t raw) {
    if (!(raw & 0x8000)) { v->cur = (int16_t)(raw << 1); v->counter = 0; return; }
    Env e;
    e.exp = (raw >> 14) & 1; e.dec = (raw >> 13) & 1; e.neg = (raw >> 12) & 1;
    e.shift = (raw >> 2) & 31; e.step = raw & 3;
    e.never = (raw & 0x7F) == 0x7F;
    env_tick(&e, &v->cur, &v->counter);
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
    v->adsr_counter = 0;
    endx &= ~(1u << n);
    decode_block(v);
}

static void key_off(int n) {
    if (voice[n].adsr_phase) { voice[n].adsr_phase = 4; voice[n].adsr_counter = 0; }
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
    check_irq(a & 0x7FFFE, 2);                /* reverb writes trigger the IRQ too */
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

/* Capture buffers in the first 4 KB of sound RAM: CD left (0), CD right
 * (400h), voice 1 (800h), voice 3 (C00h), 16-bit samples at 44.1 kHz;
 * writes can trigger the SPU IRQ (only with RAM_CTRL 1F801DACh bits 2-3). */
static uint32_t cap_pos;

static void capture(uint32_t base, int32_t v) {
    int16_t x = clamp16(v);
    uint32_t a = base + cap_pos;
    memcpy(spuram + a, &x, 2);
    if (R16(0x1AC) & 0x0C) check_irq(a, 2);
}

static void gen_sample(int16_t *out, int16_t cd_l, int16_t cd_r) {
    int32_t sum_l = 0, sum_r = 0, rl = 0, rr = 0;
    uint32_t pmon = R16(0x190) | ((uint32_t)R16(0x192) << 16);
    uint32_t non = R16(0x194) | ((uint32_t)R16(0x196) << 16);
    uint32_t eon = R16(0x198) | ((uint32_t)R16(0x19A) << 16);

    /* noise generator (documented timer: step 4-7, reload 20000h >> shift) */
    {
        int nshift = (spucnt >> 10) & 15, nstep = ((spucnt >> 8) & 3) + 4;
        noise_timer -= nstep;
        int parity = ((noise_level >> 15) ^ (noise_level >> 12) ^ (noise_level >> 11) ^ (noise_level >> 10) ^ 1) & 1;
        if (noise_timer < 0) {
            noise_level = ((noise_level << 1) | parity) & 0xFFFF;
            noise_timer += 0x20000 >> nshift;
            if (noise_timer < 0) noise_timer += 0x20000 >> nshift;
        }
    }

    for (int n = 0; n < 24; n++) {
        vol_tick(&vvol[n][0], R16(n * 16 + 0));
        vol_tick(&vvol[n][1], R16(n * 16 + 2));
    }
    vol_tick(&mvol[0], R16(0x180));
    vol_tick(&mvol[1], R16(0x182));
    cap_pos = (cap_pos + 2) & 0x3FE;          /* capture buffers: 200h samples each */

    for (int n = 0; n < 24; n++) {
        Voice *v = &voice[n];
        if (!v->adsr_phase) { v->out = 0; if (n == 1 || n == 3) capture(n == 1 ? 0x800 : 0xC00, 0); continue; }
        uint32_t step = R16(n * 16 + 4);
        if ((pmon >> n) & 1 && n > 0) {
            int32_t f = voice[n - 1].out + 0x8000;
            step = (uint32_t)(((int32_t)(int16_t)step * f) >> 15) & 0xFFFF;
        }
        if (step > 0x3FFF) step = 0x4000;
        /* 4-point Gaussian interpolation over the three previous samples and
         * the next one, indexed by bits 4-11 of the pitch counter */
        int32_t s;
        if ((non >> n) & 1) {
            s = (int16_t)noise_level;
        } else {
            int i = (v->counter >> 4) & 0xFF;
            s = (gauss[0x0FF - i] * v->prev[0]) >> 15;
            s += (gauss[0x1FF - i] * v->prev[1]) >> 15;
            s += (gauss[0x100 + i] * v->prev[2]) >> 15;
            s += (gauss[0x000 + i] * v->buf[v->buf_pos]) >> 15;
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
        if (n == 1 || n == 3) capture(n == 1 ? 0x800 : 0xC00, o);
        int32_t l = (o * vvol[n][0].cur) >> 15;
        int32_t r = (o * vvol[n][1].cur) >> 15;
        sum_l += l; sum_r += r;
        if ((eon >> n) & 1) { rl += l; rr += r; }
    }
    /* CD audio is captured whether or not it is mixed in */
    capture(0x000, cd_l);
    capture(0x400, cd_r);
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
    sum_l = (clamp16(sum_l) * mvol[0].cur) >> 15;
    sum_r = (clamp16(sum_r) * mvol[1].cur) >> 15;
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
static uint16_t fifo[32];
static int fifo_n;

static void fifo_flush(void) {
    for (int i = 0; i < fifo_n; i++) {
        check_irq(xfer_addr, 2);
        memcpy(spuram + (xfer_addr & 0x7FFFE), &fifo[i], 2);
        xfer_addr = (xfer_addr + 2) & 0x7FFFF;
    }
    fifo_n = 0;
}

uint16_t spu_read(uint32_t r) {
    uint32_t off = r - 0xC00;
    if (off >= 0x400) return 0;
    spu_run(g_cpu.cyc);
    switch (off) {
    case 0x19C: return (uint16_t)endx;
    case 0x19E: return (uint16_t)(endx >> 16);
    case 0x1AA: return spucnt;
    case 0x1AE: {
        /* STATX: 0-5 mode (ATTR bits 0-5), 6 IRQ, 7 DMA request (ATTR bit
         * 5), 8/9 DMA write/read request, 10 busy (transfers complete at
         * once here), 11 capture buffer half */
        uint16_t st = (spustat & 0x40) | (spucnt & 0x3F);
        int xm = (spucnt >> 4) & 3;
        if (spucnt & 0x20) st |= 0x80;
        if (xm == 2) st |= 0x100;
        if (xm == 3) st |= 0x200;
        if (xm >= 2 && dma_busy(4)) st |= 0x400;   /* busy while DMA4 moves data */
        if ((R16(0x1AC) & 0x0C) && cap_pos >= 0x200) st |= 0x800;
        return st;
    }
    case 0x1B8: return (uint16_t)mvol[0].cur;
    case 0x1BA: return (uint16_t)mvol[1].cur;
    case 0x1A6: return (uint16_t)(xfer_addr / 8);
    }
    if (off < 0x180 && (off & 15) == 12) return (uint16_t)voice[off >> 4].adsr_level;
    if (off >= 0x200 && off < 0x260) return (uint16_t)vvol[(off - 0x200) >> 2][(off >> 1) & 1].cur;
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
        /* the data FIFO holds 32 halfwords; they are written to sound RAM
         * when the transfer mode is (or becomes) manual write */
        if (fifo_n < 32) fifo[fifo_n++] = v;
        if (((spucnt >> 4) & 3) == 1) fifo_flush();
        break;
    case 0x1AA:
        spucnt = v;
        if (!(v & 0x40)) spustat &= ~0x40;
        if (((v >> 4) & 3) == 1) fifo_flush();
        if (((v >> 4) & 3) >= 2) dma_spu_request();
        break;
    }
    if (off < 0x180 && (off & 15) == 14) voice[off >> 4].repeat_addr = (uint32_t)v * 8;
}

int spu_dma_request(int to_spu) { return ((spucnt >> 4) & 3) == (to_spu ? 2 : 3); }

/* DMA4 data is taken only in DMA-write mode and given only in DMA-read
 * mode. Block transfers (sync mode 1) wait for the mode (mem.c); a manual
 * (sync mode 0) transfer in another mode is ignored by the SPU: writes are
 * dropped and reads return 0. */
void spu_dma_write(uint32_t w) {
    if (((spucnt >> 4) & 3) != 2) {
        static int warned;
        if (!warned) { warned = 1; LOG("SPU: DMA write in transfer mode %d ignored", (spucnt >> 4) & 3); }
        return;
    }
    check_irq(xfer_addr, 4);
    memcpy(spuram + (xfer_addr & 0x7FFFC), &w, 4);
    xfer_addr = (xfer_addr + 4) & 0x7FFFF;
}

uint32_t spu_dma_read(void) {
    uint32_t w;
    if (((spucnt >> 4) & 3) != 3) {
        static int warned;
        if (!warned) { warned = 1; LOG("SPU: DMA read in transfer mode %d returns 0", (spucnt >> 4) & 3); }
        return 0;
    }
    memcpy(&w, spuram + (xfer_addr & 0x7FFFC), 4);
    xfer_addr = (xfer_addr + 4) & 0x7FFFF;
    return w;
}

void spu_init(void) {
    memset(spuram, 0, sizeof spuram);
    memset(regs, 0, sizeof regs);
    memset(voice, 0, sizeof voice);
    memset(vvol, 0, sizeof vvol);
    memset(mvol, 0, sizeof mvol);
    fifo_n = 0; cap_pos = 0; noise_timer = 0;
    R16(0x1AC) = 0x0004;                       /* RAM_CTRL as the BIOS leaves it (512 KB) */
    last_cyc = 0;
}
