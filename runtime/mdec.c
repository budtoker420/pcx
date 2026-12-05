/* MDEC (motion decoder): decodes the run-length coded, quantised DCT blocks
 * that PlayStation videos and some images are stored in.
 *
 * Commands arrive on 1F801820 (normally by DMA channel 0): 1 = decode
 * macroblocks, 2 = set quantisation tables, 3 = set the IDCT scale table.
 * A decode command is executed as soon as all its data words have arrived;
 * the pixels go to an output buffer that DMA channel 1 (or CPU reads of
 * 1F801820) drains. Written from the documented behaviour of the hardware.
 */
#include "psx.h"

static uint8_t qt_y[64], qt_c[64];
static int16_t scale[64];

/* command / input */
static uint32_t cmd, cmd_words_left;
static uint32_t *in_buf;
static uint32_t in_n, in_cap;
static int busy;
static int last_word;              /* status bit 30: the last parameter word arrived */

/* output */
static uint32_t *out_buf;
static uint32_t out_n, out_pos, out_cap;
static int out_depth, out_signed, out_bit15;
static uint32_t stat_cmd;          /* status bits 23-26: bits 25-28 of the last command word */
static int no_cmd = 1;             /* no command since reset: status reads 80040000h */
static int dma_in_on, dma_out_on;

/* Decode speed: the MDEC needs about 448 cycles per 8x8 block, and stops
 * when its output FIFO is full, so data drained by DMA1 becomes available at
 * that rate. Games that double-buffer the output (decode one slice while
 * uploading the previous one) depend on this pacing. */
#define TICKS_PER_BLOCK 448
static uint64_t prod_t;            /* when the decoder can produce the next word */
static uint32_t ticks_per_word16;  /* production time per output word, x16 */

static const uint8_t zigzag[64] = {
    0, 1, 5, 6, 14, 15, 27, 28, 2, 4, 7, 13, 16, 26, 29, 42,
    3, 8, 12, 17, 25, 30, 41, 43, 9, 11, 18, 24, 31, 40, 44, 53,
    10, 19, 23, 32, 39, 45, 52, 54, 20, 22, 33, 38, 46, 51, 55, 60,
    21, 34, 37, 47, 50, 56, 59, 61, 35, 36, 48, 49, 57, 58, 62, 63 };
static uint8_t zagzig[64];   /* inverse of zigzag */

void dma_mdec_out_ready(void);   /* mem.c: starts a waiting channel 1 transfer */

static void out_push(uint32_t w) {
    if (out_n >= out_cap) {
        out_cap = out_cap ? out_cap * 2 : 4096;
        out_buf = realloc(out_buf, out_cap * 4);
    }
    out_buf[out_n++] = w;
}

static int sign10(int v) { return (v & 0x200) ? v - 0x400 : v; }

/* One 8x8 block: run-length decode and dequantise from halfwords at *p (up
 * to end), then inverse DCT into out (spatial samples). */
static int decode_block(const uint16_t **p, const uint16_t *end, const uint8_t *qt, int out[64]) {
    int blk[64];
    memset(blk, 0, sizeof blk);
    uint16_t n;
    do {                                     /* skip padding */
        if (*p >= end) return 0;
        n = *(*p)++;
    } while (n == 0xFE00);
    int q = (n >> 10) & 63, k = 0;
    int val = sign10(n & 0x3FF) * qt[0];
    for (;;) {
        if (q == 0) val = sign10(n & 0x3FF) * 2;
        if (val < -0x400) val = -0x400;
        if (val > 0x3FF) val = 0x3FF;
        blk[q > 0 ? zagzig[k] : k] = val;
        /* the block is complete once its last coefficient (63) is written:
         * no end code follows then (an FE00h that does is skipped as the
         * next block's padding). Otherwise a code that takes k past 63
         * ends it, normally FE00h. */
        if (k >= 63 || *p >= end) break;
        n = *(*p)++;
        k += ((n >> 10) & 63) + 1;
        if (k > 63) break;
        val = (sign10(n & 0x3FF) * qt[k] * q + 4) / 8;
    }
    /* separable IDCT with the uploaded scale table (basis[u][x] =
     * scale[u * 8 + x], 1.15 fixed point): rows, then columns */
    int64_t tmp[64];
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            int64_t s = 0;
            for (int u = 0; u < 8; u++) s += (int64_t)blk[y * 8 + u] * scale[u * 8 + x];
            tmp[y * 8 + x] = s;
        }
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            int64_t s = 0;
            for (int v = 0; v < 8; v++) s += tmp[v * 8 + x] * scale[v * 8 + y];
            s = (s + ((int64_t)1 << 31)) >> 32;   /* two 1.15 factors, /4 normalisation */
            out[y * 8 + x] = (int)s;
        }
    return 1;
}

static int clamp8(int v) { return v < -128 ? -128 : (v > 127 ? 127 : v); }

static void emit_bytes(const uint8_t *b, int n) {
    for (int i = 0; i + 3 < n; i += 4)
        out_push((uint32_t)b[i] | ((uint32_t)b[i + 1] << 8) | ((uint32_t)b[i + 2] << 16) | ((uint32_t)b[i + 3] << 24));
}

static void decode_macroblocks(const uint16_t *p, const uint16_t *end) {
    if (!zagzig[1]) for (int i = 0; i < 64; i++) zagzig[zigzag[i]] = (uint8_t)i;
    while (p < end) {
        if (out_depth >= 2) {                /* colour: Cr, Cb, Y1..Y4 -> 16x16 */
            int cr[64], cb[64], y[4][64];
            if (!decode_block(&p, end, qt_c, cr) || !decode_block(&p, end, qt_c, cb)) return;
            for (int i = 0; i < 4; i++) if (!decode_block(&p, end, qt_y, y[i])) return;
            uint8_t px[16 * 16 * 3];
            uint16_t px15[16 * 16];
            for (int yy = 0; yy < 16; yy++)
                for (int xx = 0; xx < 16; xx++) {
                    /* YCbCr to RGB in 8.8 fixed point: 1.402 Cr, -0.3437 Cb
                     * -0.7143 Cr, 1.772 Cb (the documented factors) */
                    int R = cr[(yy / 2) * 8 + xx / 2], B = cb[(yy / 2) * 8 + xx / 2];
                    int G = (-88 * B - 183 * R + 128) >> 8;
                    R = (359 * R + 128) >> 8; B = (454 * B + 128) >> 8;
                    int Y = y[(yy / 8) * 2 + xx / 8][(yy % 8) * 8 + xx % 8];
                    int r = clamp8(Y + R), g = clamp8(Y + G), b = clamp8(Y + B);
                    if (!out_signed) { r ^= 0x80; g ^= 0x80; b ^= 0x80; }
                    r &= 255; g &= 255; b &= 255;
                    px[(yy * 16 + xx) * 3] = (uint8_t)r;
                    px[(yy * 16 + xx) * 3 + 1] = (uint8_t)g;
                    px[(yy * 16 + xx) * 3 + 2] = (uint8_t)b;
                    /* 8 to 5 bits rounds to nearest (saturating at 31):
                     * measured against the console's 15-bit output, which is
                     * on average half a step brighter than truncation */
                    int r5 = (r + 4) >> 3, g5 = (g + 4) >> 3, b5 = (b + 4) >> 3;
                    if (r5 > 31) r5 = 31;
                    if (g5 > 31) g5 = 31;
                    if (b5 > 31) b5 = 31;
                    px15[yy * 16 + xx] = (uint16_t)(r5 | (g5 << 5) | (b5 << 10) | (out_bit15 ? 0x8000 : 0));
                }
            if (out_depth == 2) emit_bytes(px, sizeof px);
            else for (int i = 0; i < 256; i += 2) out_push(px15[i] | ((uint32_t)px15[i + 1] << 16));
        } else {                             /* monochrome: one 8x8 Y block */
            int yb[64];
            if (!decode_block(&p, end, qt_y, yb)) return;
            uint8_t b8[64];
            for (int i = 0; i < 64; i++) {
                int v = yb[i] & 0x1FF;           /* signed 9-bit, then saturated to 8 bits */
                v = clamp8(v >= 0x100 ? v - 0x200 : v);
                if (!out_signed) v ^= 0x80;
                b8[i] = (uint8_t)v;
            }
            if (out_depth == 1) emit_bytes(b8, 64);
            else {                           /* 4-bit: two pixels per byte, low nibble first */
                /* 8 to 4 bits rounds to nearest, saturating at 15 (as the
                 * console's 4-bit output shows) */
                uint8_t b4[32], n4[64];
                for (int i = 0; i < 64; i++) { int v = (b8[i] + 8) >> 4; n4[i] = (uint8_t)(v > 15 ? 15 : v); }
                for (int i = 0; i < 32; i++) b4[i] = (uint8_t)(n4[i * 2] | (n4[i * 2 + 1] << 4));
                emit_bytes(b4, 32);
            }
        }
    }
}

static void execute(void) {
    uint32_t op = cmd >> 29;
    if (op == 1) {
        out_depth = (cmd >> 27) & 3; out_signed = (cmd >> 26) & 1; out_bit15 = (cmd >> 25) & 1;
        if (out_pos >= out_n) out_n = out_pos = 0;
        uint32_t before = out_n;
        prod_t = g_cpu.cyc;
        /* words per decoded unit: colour macroblock (6 blocks) = 192 words at
         * 24-bit / 128 at 15-bit; mono block = 16 (8-bit) / 8 (4-bit) */
        static const uint32_t wpu[4] = { 8, 16, 192, 128 };
        uint32_t blocks = out_depth >= 2 ? 6 : 1;
        ticks_per_word16 = TICKS_PER_BLOCK * blocks * 16 / wpu[out_depth];
        decode_macroblocks((const uint16_t *)in_buf, (const uint16_t *)(in_buf + in_n));
        LOGN(3, "MDEC decode: %u words in, depth %d, %u words out (pending output %u)", in_n, out_depth,
             out_n - before, out_n - out_pos);
        if (out_n > out_pos) dma_mdec_out_ready();
    } else if (op == 2) {
        const uint8_t *b = (const uint8_t *)in_buf;
        memcpy(qt_y, b, 64);
        if (cmd & 1) memcpy(qt_c, b + 64, 64);
    } else if (op == 3) {
        memcpy(scale, in_buf, 128);
    }
    busy = 0;
    last_word = 1;
}

static void reset(void) {
    stat_cmd = 0; no_cmd = 1;
    cmd = 0; cmd_words_left = 0; in_n = 0; busy = 0; last_word = 0;
    out_n = out_pos = 0;
}

/* Output word for DMA channel 1: colour macroblocks come out as 16x16
 * pixels, row by row (the DMA puts the four 8x8 luma blocks in place). */
uint32_t mdec_dma_read(void) { return out_pos < out_n ? out_buf[out_pos++] : 0; }

/* Output word for a CPU read of 1F801820h: colour macroblocks come out as
 * four 8x8 blocks (Y1 top left, Y2 top right, Y3, Y4), each row by row;
 * the program puts them in place itself. Monochrome output is the same
 * for both. */
static uint32_t pio_read(void) {
    if (out_pos >= out_n) return 0;
    uint32_t i = out_pos++;
    if (out_depth < 2) return out_buf[i];
    uint32_t per_mb = out_depth == 2 ? 192 : 128;   /* words per macroblock */
    uint32_t row8 = out_depth == 2 ? 6 : 4;          /* words per 8-pixel row */
    uint32_t mb = i / per_mb, j = i % per_mb;
    uint32_t blk = j / (per_mb / 4), k = j % (per_mb / 4);
    uint32_t r = k / row8, c = k % row8;
    uint32_t src = mb * per_mb + ((blk >> 1) * 8 + r) * row8 * 2 + (blk & 1) * row8 + c;
    return src < out_n ? out_buf[src] : 0;
}

uint32_t mdec_read(uint32_t reg) {
    if (reg == 0x820) return pio_read();
    /* status */
    int out_empty = out_pos >= out_n;
    uint32_t s = 0;
    if (out_empty) s |= 1u << 31;
    if (last_word) s |= 1u << 30;
    if (busy || !out_empty) s |= 1u << 29;
    if (dma_in_on && cmd_words_left) s |= 1u << 28;
    if (dma_out_on && !out_empty) s |= 1u << 27;
    s |= stat_cmd;
    /* 18-16: block being output (Y1-Y4 = 0-3 by position in the 16x16
     * macroblock; mono: 4), or with an empty output the next input block
     * (colour starts with Cr = 4; mono Y = 4) */
    uint32_t blk = 4;
    if (!out_empty && out_depth >= 2) {
        uint32_t per_mb = out_depth == 2 ? 192 : 128;
        blk = (out_pos % per_mb) * 4 / per_mb;
    }
    s |= blk << 16;
    if (!no_cmd) s |= cmd_words_left ? ((cmd_words_left - 1) & 0xFFFF) : 0xFFFF;
    return s;
}

int mdec_out_ready(void) { return out_pos < out_n; }
uint32_t mdec_out_avail(void) { return out_n - out_pos; }

/* Cycle at which a DMA1 transfer of n words starting now is complete. */
uint64_t mdec_out_finish(uint32_t n) {
    uint64_t now = g_cpu.cyc;
    if (prod_t < now) prod_t = now;
    prod_t += (uint64_t)n * ticks_per_word16 / 16;
    return prod_t;
}

void mdec_write(uint32_t reg, uint32_t v) {
    if (reg == 0x824) {                      /* control */
        if (v & 0x80000000u) reset();
        dma_in_on = (v >> 30) & 1;
        dma_out_on = (v >> 29) & 1;
        return;
    }
    if (!cmd_words_left) {                   /* new command */
        cmd = v;
        stat_cmd = (v >> 2) & 0x07800000u;   /* shown in the status at once */
        no_cmd = 0;
        uint32_t op = v >> 29;
        in_n = 0;
        if (op == 1) cmd_words_left = v & 0xFFFF;
        else if (op == 2) cmd_words_left = (v & 1) ? 32 : 16;
        else if (op == 3) cmd_words_left = 32;
        else cmd_words_left = 0;
        busy = cmd_words_left != 0;
        last_word = 0;
        if (in_cap < cmd_words_left) { in_cap = cmd_words_left; in_buf = realloc(in_buf, in_cap * 4); }
        return;
    }
    in_buf[in_n++] = v;
    if (--cmd_words_left == 0) execute();
}
