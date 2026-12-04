/* Geometry Transformation Engine (cop2), bit-accurate implementation.
 *
 * No command timing: the GTE takes 5 (SQR, AVSZ3, GPF, GPL) to 44 (NCDT)
 * cycles, and the CPU waits only when it reads a GTE register or starts a
 * new command before that. The CPU model (cpu.c) charges a flat average
 * cost per instruction (g_cpi) and counts no per-instruction cycles, so a
 * stall here would have nothing to be measured against. */
#include "psx.h"

static uint32_t D[32];   /* data registers  */
static uint32_t C[32];   /* control registers */

/* Widescreen support: horizontal scale applied to projected X (1.0 = off). */
int g_gte_widescreen = 0;   /* 0 = 4:3, 1 = 16:9 */

#define S16L(x) ((int32_t)(int16_t)((x) & 0xFFFF))
#define S16H(x) ((int32_t)(int16_t)((x) >> 16))

/* register views */
#define VX(n) S16L(D[(n) * 2])
#define VY(n) S16H(D[(n) * 2])
#define VZ(n) S16L(D[(n) * 2 + 1])
#define IR0 (*(int32_t *)&D[8])
#define IR1 (*(int32_t *)&D[9])
#define IR2 (*(int32_t *)&D[10])
#define IR3 (*(int32_t *)&D[11])
#define MAC0 (*(int32_t *)&D[24])
#define MAC1 (*(int32_t *)&D[25])
#define MAC2 (*(int32_t *)&D[26])
#define MAC3 (*(int32_t *)&D[27])
#define FLAG C[31]

static int32_t mat(int m, int r, int col) {
    /* m: 0 = RT (C0..4), 1 = LLM (C8..12), 2 = LCM (C16..20) */
    int base = m * 8, idx = r * 3 + col;
    uint32_t w = C[base + idx / 2];
    return (idx & 1) ? S16H(w) : S16L(w);
}

static int64_t mac_chk(int n, int64_t v) {
    if (v > 0x7FFFFFFFFFFLL) FLAG |= 1u << (31 - n);
    else if (v < -0x80000000000LL) FLAG |= 1u << (28 - n);
    return (v << 20) >> 20;   /* sign-extend 44 bits */
}

static int32_t sat_ir(int n, int64_t v, int lm) {
    int32_t lo = lm ? 0 : -0x8000;
    if (v < lo) { FLAG |= 1u << (25 - n); return lo; }
    if (v > 0x7FFF) { FLAG |= 1u << (25 - n); return 0x7FFF; }
    return (int32_t)v;
}

static void set_mac_ir(int sf, int lm, int64_t m1, int64_t m2, int64_t m3) {
    int sh = sf ? 12 : 0;
    MAC1 = (int32_t)(mac_chk(1, m1) >> sh);
    MAC2 = (int32_t)(mac_chk(2, m2) >> sh);
    MAC3 = (int32_t)(mac_chk(3, m3) >> sh);
    IR1 = sat_ir(1, MAC1, lm);
    IR2 = sat_ir(2, MAC2, lm);
    IR3 = sat_ir(3, MAC3, lm);
}

static void mac0_chk(int64_t v) {
    if (v > 0x7FFFFFFFLL) FLAG |= 1u << 16;
    else if (v < -0x80000000LL) FLAG |= 1u << 15;
}

static uint8_t sat_col(int n, int32_t v) {
    if (v < 0) { FLAG |= 1u << (21 - n); return 0; }
    if (v > 255) { FLAG |= 1u << (21 - n); return 255; }
    return (uint8_t)v;
}

static void push_color(void) {
    uint32_t code = D[6] & 0xFF000000u;
    D[20] = D[21];
    D[21] = D[22];
    D[22] = code | ((uint32_t)sat_col(2, MAC3 >> 4) << 16) | ((uint32_t)sat_col(1, MAC2 >> 4) << 8) | sat_col(0, MAC1 >> 4);
}

static void push_sz(int64_t v) {
    D[16] = D[17]; D[17] = D[18]; D[18] = D[19];
    if (v < 0) { FLAG |= 1u << 18; v = 0; }
    if (v > 0xFFFF) { FLAG |= 1u << 18; v = 0xFFFF; }
    D[19] = (uint32_t)v;
}

static int32_t sat_xy(int64_t v, int bit) {
    if (v < -0x400) { FLAG |= 1u << bit; return -0x400; }
    if (v > 0x3FF) { FLAG |= 1u << bit; return 0x3FF; }
    return (int32_t)v;
}

static uint8_t unr_table[257];
static void init_unr(void) {
    for (int i = 0; i < 257; i++) {
        int v = (0x40000 / (i + 0x100) + 1) / 2 - 0x101;
        unr_table[i] = (uint8_t)(v > 0 ? v : 0);
    }
}

static uint32_t gte_divide(uint32_t h, uint32_t z) {
    if (h >= z * 2) { FLAG |= 1u << 17; return 0x1FFFF; }
    int shift = 0;
    while (shift < 16 && !(z & (0x8000u >> shift))) shift++;
    uint64_t n = (uint64_t)h << shift;
    uint32_t d = z << shift;
    uint32_t u = unr_table[(d - 0x7FC0) >> 7] + 0x101;
    d = (0x2000080 - d * u) >> 8;
    d = (0x0000080 + d * u) >> 8;
    uint64_t q = (n * d + 0x8000) >> 16;
    return q > 0x1FFFF ? 0x1FFFF : (uint32_t)q;
}

/* RTPS, and each of the three vectors of RTPT. The depth cue (MAC0 =
 * n*DQA + DQB, IR0) is done only for the last vector (dq_last): in RTPT the
 * first two vectors set no FLAG bit 12 and no MAC0 flag from it. */
static void rtp(int v, int sf, int lm, int dq_last) {
    int sh = sf ? 12 : 0;
    int64_t tx = (int64_t)(int32_t)C[5] << 12, ty = (int64_t)(int32_t)C[6] << 12, tz = (int64_t)(int32_t)C[7] << 12;
    int64_t m1 = mac_chk(1, mac_chk(1, mac_chk(1, tx + mat(0, 0, 0) * VX(v)) + mat(0, 0, 1) * VY(v)) + mat(0, 0, 2) * VZ(v));
    int64_t m2 = mac_chk(2, mac_chk(2, mac_chk(2, ty + mat(0, 1, 0) * VX(v)) + mat(0, 1, 1) * VY(v)) + mat(0, 1, 2) * VZ(v));
    int64_t m3 = mac_chk(3, mac_chk(3, mac_chk(3, tz + mat(0, 2, 0) * VX(v)) + mat(0, 2, 1) * VY(v)) + mat(0, 2, 2) * VZ(v));
    MAC1 = (int32_t)(m1 >> sh);
    MAC2 = (int32_t)(m2 >> sh);
    MAC3 = (int32_t)(m3 >> sh);
    IR1 = sat_ir(1, MAC1, lm);
    IR2 = sat_ir(2, MAC2, lm);
    /* IR3 quirk: flag is based on MAC3 >> 12 when sf = 0 */
    {
        int32_t lo = lm ? 0 : -0x8000;
        int64_t chk = m3 >> 12;
        if (chk < -0x8000 || chk > 0x7FFF) FLAG |= 1u << 22;
        int32_t val = MAC3;
        IR3 = val < lo ? lo : (val > 0x7FFF ? 0x7FFF : val);
    }
    push_sz(m3 >> 12);
    uint32_t h = C[26] & 0xFFFF;
    uint32_t n = gte_divide(h, D[19]);
    int64_t ir1 = IR1;
    if (g_gte_widescreen) ir1 = (ir1 * 3) / 4;
    int64_t sx = (int64_t)n * ir1 + (int32_t)C[24];
    int64_t sy = (int64_t)n * IR2 + (int32_t)C[25];
    mac0_chk(sx); mac0_chk(sy);
    D[12] = D[13]; D[13] = D[14];
    D[14] = ((uint32_t)sat_xy(sx >> 16, 14) & 0xFFFF) | ((uint32_t)sat_xy(sy >> 16, 13) << 16);
    if (!dq_last) return;
    int64_t dq = (int64_t)n * S16L(C[27]) + (int32_t)C[28];
    mac0_chk(dq);
    MAC0 = (int32_t)dq;
    int64_t ir0 = dq >> 12;
    if (ir0 < 0) { FLAG |= 1u << 12; ir0 = 0; }
    if (ir0 > 0x1000) { FLAG |= 1u << 12; ir0 = 0x1000; }
    IR0 = (int32_t)ir0;
}

/* Matrix * vector + translation, the core of MVMVA and lighting. */
static void mvmva_core(int sf, int lm, int m, int32_t vx, int32_t vy, int32_t vz, int64_t t1, int64_t t2, int64_t t3) {
    int64_t r[3];
    int64_t t[3] = { t1, t2, t3 };
    for (int i = 0; i < 3; i++) {
        int64_t a = mac_chk(i + 1, t[i] + (int64_t)mat(m, i, 0) * vx);
        a = mac_chk(i + 1, a + (int64_t)mat(m, i, 1) * vy);
        r[i] = mac_chk(i + 1, a + (int64_t)mat(m, i, 2) * vz);
    }
    set_mac_ir(sf, lm, r[0], r[1], r[2]);
}

static void light_llm(int sf, int lm, int v) { mvmva_core(sf, lm, 1, VX(v), VY(v), VZ(v), 0, 0, 0); }
static void light_lcm(int sf, int lm) {
    mvmva_core(sf, lm, 2, IR1, IR2, IR3,
               (int64_t)(int32_t)C[13] << 12, (int64_t)(int32_t)C[14] << 12, (int64_t)(int32_t)C[15] << 12);
}

static void color_mul(int sf, int lm) {
    int32_t r = D[6] & 0xFF, g = (D[6] >> 8) & 0xFF, b = (D[6] >> 16) & 0xFF;
    set_mac_ir(sf, lm, (int64_t)(r * IR1) << 4, (int64_t)(g * IR2) << 4, (int64_t)(b * IR3) << 4);
}

/* Depth cue: interpolate MAC toward far color by IR0. MAC1..3 already hold
 * the (unshifted) input color in 12-bit fixed point. */
static void depth_cue(int sf, int lm, int64_t m1, int64_t m2, int64_t m3) {
    int sh = sf ? 12 : 0;
    int64_t in[3] = { m1, m2, m3 };
    int64_t fc[3] = { (int64_t)(int32_t)C[21] << 12, (int64_t)(int32_t)C[22] << 12, (int64_t)(int32_t)C[23] << 12 };
    int32_t ir[3];
    /* The difference lands in a 32-bit MAC register before IR saturates
     * (with sf=0 a value past 31 bits wraps), as for every MAC/IR pair. */
    for (int i = 0; i < 3; i++) ir[i] = sat_ir(i + 1, (int32_t)(mac_chk(i + 1, fc[i] - in[i]) >> sh), 0);
    set_mac_ir(sf, lm, (int64_t)ir[0] * IR0 + in[0], (int64_t)ir[1] * IR0 + in[1], (int64_t)ir[2] * IR0 + in[2]);
}

static void ncd(int sf, int lm, int v) {
    light_llm(sf, lm, v);
    light_lcm(sf, lm);
    int32_t r = D[6] & 0xFF, g = (D[6] >> 8) & 0xFF, b = (D[6] >> 16) & 0xFF;
    depth_cue(sf, lm, (int64_t)(r * IR1) << 4, (int64_t)(g * IR2) << 4, (int64_t)(b * IR3) << 4);
    push_color();
}
static void ncc(int sf, int lm, int v) {
    light_llm(sf, lm, v);
    light_lcm(sf, lm);
    color_mul(sf, lm);
    push_color();
}
static void nc(int sf, int lm, int v) {
    light_llm(sf, lm, v);
    light_lcm(sf, lm);
    push_color();
}

/* PSX_GTE_STATS=1: count command variants, written to gte_stats.txt at exit */
static uint32_t *g_gte_stats;
static void gte_stats_write(void) {
    FILE *f = fopen(host_data_path("gte_stats.txt"), "w");
    if (!f) return;
    for (int k = 0; k < (1 << 14); k++)
        if (g_gte_stats[k])
            fprintf(f, "op %02X sf %d lm %d mx %d v %d cv %d : %u\n", k & 63, (k >> 6) & 1, (k >> 7) & 1,
                    (k >> 8) & 3, (k >> 10) & 3, (k >> 12) & 3, g_gte_stats[k]);
    fclose(f);
}

void gte_command(uint32_t op) {
    static int stats_init;
    if (!stats_init) {
        const char *e = getenv("PSX_GTE_STATS");
        if (e && *e == '1') { g_gte_stats = calloc(1 << 14, 4); atexit(gte_stats_write); }
        stats_init = 1;
    }
    if (g_gte_stats)
        g_gte_stats[(op & 63) | (((op >> 19) & 1) << 6) | (((op >> 10) & 1) << 7) | (((op >> 17) & 3) << 8) |
                    (((op >> 15) & 3) << 10) | (((op >> 13) & 3) << 12)]++;
    int sf = (op >> 19) & 1;
    int lm = (op >> 10) & 1;
    int sh = sf ? 12 : 0;
    FLAG = 0;
    switch (op & 0x3F) {
    case 0x01: rtp(0, sf, lm, 1); break;
    case 0x30: rtp(0, sf, lm, 0); rtp(1, sf, lm, 0); rtp(2, sf, lm, 1); break;
    case 0x06: {
        int32_t x0 = S16L(D[12]), y0 = S16H(D[12]), x1 = S16L(D[13]), y1 = S16H(D[13]), x2 = S16L(D[14]), y2 = S16H(D[14]);
        int64_t v = (int64_t)x0 * y1 + (int64_t)x1 * y2 + (int64_t)x2 * y0 - (int64_t)x0 * y2 - (int64_t)x1 * y0 - (int64_t)x2 * y1;
        mac0_chk(v);
        MAC0 = (int32_t)v;
        break;
    }
    case 0x0C: {
        int32_t d1 = S16L(C[0]), d2 = S16L(C[2]), d3 = S16L(C[4]);
        set_mac_ir(sf, lm, (int64_t)d2 * IR3 - (int64_t)d3 * IR2, (int64_t)d3 * IR1 - (int64_t)d1 * IR3, (int64_t)d1 * IR2 - (int64_t)d2 * IR1);
        break;
    }
    case 0x10: {
        int32_t r = D[6] & 0xFF, g = (D[6] >> 8) & 0xFF, b = (D[6] >> 16) & 0xFF;
        depth_cue(sf, lm, (int64_t)r << 16, (int64_t)g << 16, (int64_t)b << 16);
        push_color();
        break;
    }
    case 0x2A:
        for (int i = 0; i < 3; i++) {
            uint32_t c0 = D[20];
            depth_cue(sf, lm, (int64_t)(c0 & 0xFF) << 16, (int64_t)((c0 >> 8) & 0xFF) << 16, (int64_t)((c0 >> 16) & 0xFF) << 16);
            push_color();
        }
        break;
    case 0x11:
        depth_cue(sf, lm, (int64_t)IR1 << 12, (int64_t)IR2 << 12, (int64_t)IR3 << 12);
        push_color();
        break;
    case 0x12: {
        int mx = (op >> 17) & 3, vsel = (op >> 15) & 3, cv = (op >> 13) & 3;
        int32_t vx, vy, vz;
        if (vsel == 3) { vx = IR1; vy = IR2; vz = IR3; } else { vx = VX(vsel); vy = VY(vsel); vz = VZ(vsel); }
        int64_t t[3] = { 0, 0, 0 };
        if (cv == 0) for (int i = 0; i < 3; i++) t[i] = (int64_t)(int32_t)C[5 + i] << 12;
        if (cv == 1) for (int i = 0; i < 3; i++) t[i] = (int64_t)(int32_t)C[13 + i] << 12;
        if (cv == 2) for (int i = 0; i < 3; i++) t[i] = (int64_t)(int32_t)C[21 + i] << 12;
        /* mx=3 selects a garbage matrix: -R*16, R*16, IR0 / RT13 x3 / RT22 x3 */
        int32_t m[3][3];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) m[i][j] = mx == 3 ? 0 : mat(mx, i, j);
        if (mx == 3) {
            int32_t r = (D[6] & 0xFF) << 4;
            m[0][0] = -r; m[0][1] = r; m[0][2] = IR0;
            for (int j = 0; j < 3; j++) { m[1][j] = S16L(C[1]); m[2][j] = S16L(C[2]); }
        }
        int64_t res[3];
        for (int i = 0; i < 3; i++) {
            int64_t a;
            if (cv == 2) {
                /* hardware bug: the far-colour term and the first column
                 * only set flags (MAC and IR, with lm=0); the result is the
                 * other two columns alone. */
                sat_ir(i + 1, (int32_t)(mac_chk(i + 1, t[i] + (int64_t)m[i][0] * vx) >> sh), 0);
                a = 0;
            } else {
                a = mac_chk(i + 1, t[i] + (int64_t)m[i][0] * vx);
            }
            a = mac_chk(i + 1, a + (int64_t)m[i][1] * vy);
            res[i] = mac_chk(i + 1, a + (int64_t)m[i][2] * vz);
        }
        set_mac_ir(sf, lm, res[0], res[1], res[2]);
        break;
    }
    case 0x13: ncd(sf, lm, 0); break;
    case 0x16: ncd(sf, lm, 0); ncd(sf, lm, 1); ncd(sf, lm, 2); break;
    case 0x14: {
        light_lcm(sf, lm);
        int32_t r = D[6] & 0xFF, g = (D[6] >> 8) & 0xFF, b = (D[6] >> 16) & 0xFF;
        depth_cue(sf, lm, (int64_t)(r * IR1) << 4, (int64_t)(g * IR2) << 4, (int64_t)(b * IR3) << 4);
        push_color();
        break;
    }
    case 0x1B: ncc(sf, lm, 0); break;
    case 0x3F: ncc(sf, lm, 0); ncc(sf, lm, 1); ncc(sf, lm, 2); break;
    case 0x1C: light_lcm(sf, lm); color_mul(sf, lm); push_color(); break;
    case 0x1E: nc(sf, lm, 0); break;
    case 0x20: nc(sf, lm, 0); nc(sf, lm, 1); nc(sf, lm, 2); break;
    case 0x28: set_mac_ir(sf, lm, (int64_t)IR1 * IR1, (int64_t)IR2 * IR2, (int64_t)IR3 * IR3); break;
    case 0x29: {
        int32_t r = D[6] & 0xFF, g = (D[6] >> 8) & 0xFF, b = (D[6] >> 16) & 0xFF;
        depth_cue(sf, lm, (int64_t)(r * IR1) << 4, (int64_t)(g * IR2) << 4, (int64_t)(b * IR3) << 4);
        push_color();
        break;
    }
    case 0x2D: {
        int64_t v = (int64_t)S16L(C[29]) * ((int64_t)D[17] + D[18] + D[19]);
        mac0_chk(v);
        MAC0 = (int32_t)v;
        int64_t o = v >> 12;
        if (o < 0) { FLAG |= 1u << 18; o = 0; } else if (o > 0xFFFF) { FLAG |= 1u << 18; o = 0xFFFF; }
        D[7] = (uint32_t)o;
        break;
    }
    case 0x2E: {
        int64_t v = (int64_t)S16L(C[30]) * ((int64_t)D[16] + D[17] + D[18] + D[19]);
        mac0_chk(v);
        MAC0 = (int32_t)v;
        int64_t o = v >> 12;
        if (o < 0) { FLAG |= 1u << 18; o = 0; } else if (o > 0xFFFF) { FLAG |= 1u << 18; o = 0xFFFF; }
        D[7] = (uint32_t)o;
        break;
    }
    case 0x3D:
        set_mac_ir(sf, lm, (int64_t)IR0 * IR1, (int64_t)IR0 * IR2, (int64_t)IR0 * IR3);
        push_color();
        break;
    case 0x3E:
        set_mac_ir(sf, lm, ((int64_t)MAC1 << sh) + (int64_t)IR0 * IR1, ((int64_t)MAC2 << sh) + (int64_t)IR0 * IR2,
                   ((int64_t)MAC3 << sh) + (int64_t)IR0 * IR3);
        push_color();
        break;
    default:
        LOG("GTE: unknown command %08X", op);
        break;
    }
    if (FLAG & 0x7F87E000u) FLAG |= 0x80000000u;
}

static uint32_t lzc(uint32_t v) {
    uint32_t x = (v & 0x80000000u) ? ~v : v;
    uint32_t n = 0;
    while (n < 32 && !(x & (0x80000000u >> n))) n++;
    return n;
}

uint32_t gte_read_data(int r) {
    switch (r) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11:
        return (uint32_t)S16L(D[r]);
    case 7: case 16: case 17: case 18: case 19:
        return D[r] & 0xFFFF;
    case 15: return D[14];
    case 28: case 29: {
        int32_t c[3] = { IR1 >> 7, IR2 >> 7, IR3 >> 7 };
        for (int i = 0; i < 3; i++) c[i] = c[i] < 0 ? 0 : (c[i] > 0x1F ? 0x1F : c[i]);
        return (uint32_t)(c[0] | (c[1] << 5) | (c[2] << 10));
    }
    case 31: return lzc(D[30]);
    }
    return D[r];
}

void gte_write_data(int r, uint32_t v) {
    switch (r) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11:
        D[r] = (uint32_t)S16L(v); return;
    case 7: case 16: case 17: case 18: case 19:
        D[r] = v & 0xFFFF; return;
    case 15:
        D[12] = D[13]; D[13] = D[14]; D[14] = v; return;
    case 28:
        D[28] = v & 0x7FFF;
        IR1 = (v & 0x1F) << 7;
        IR2 = ((v >> 5) & 0x1F) << 7;
        IR3 = ((v >> 10) & 0x1F) << 7;
        return;
    case 29: case 31: return;
    }
    D[r] = v;
}

uint32_t gte_read_ctrl(int r) {
    switch (r) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30:
        return (uint32_t)S16L(C[r]);
    }
    return C[r];
}

void gte_write_ctrl(int r, uint32_t v) {
    switch (r) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30:
        C[r] = (uint32_t)S16L(v); return;
    case 31:
        C[31] = v & 0x7FFFF000u;
        if (C[31] & 0x7F87E000u) C[31] |= 0x80000000u;
        return;
    }
    C[r] = v;
}

void gte_init(void) {
    memset(D, 0, sizeof D);
    memset(C, 0, sizeof C);
    init_unr();
}
