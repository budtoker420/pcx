/* MDEC (motion decoder): decodes the run-length coded, quantised DCT blocks
 * that PlayStation videos and some images are stored in.
 *
 * Commands arrive on 1F801820 (normally by DMA channel 0): 1 = decode
 * macroblocks, 2 = set quantisation tables, 3 = set the IDCT scale table.
 * Written from the documented behaviour of the hardware and from what the
 * console's status register shows while a program feeds it word by word.
 *
 * A decode command is decoded while its data arrives, as on the console:
 *
 *   input FIFO (32 words) -> run-length stage (one block of coefficients)
 *     -> IDCT -> block buffer (one block) -> output FIFO -> DMA1 / CPU
 *
 * - The input is taken in 32-word pieces: the decoder reads a piece once
 *   all 32 words of it have arrived (or the command's last word), and the
 *   FIFO is free again when the decoder asks for the word after it. Until
 *   then it counts as full (status bit 30).
 * - The run-length stage holds one finished block. It goes through the IDCT
 *   into the block buffer when that is empty; the next block is not started
 *   before.
 * - A luma (or monochrome) block moves from the block buffer to the output
 *   FIFO when there is room for all of it; the FIFO holds 49 words. A
 *   chroma block (Cr, Cb) leaves the block buffer when 8 words are free.
 * These sizes are what the console's status register shows while a 15-bit
 * decode is fed and read one word at a time (ps1-tests
 * mdec/step-by-step-log); the hardware's real structure may differ.
 *
 * DMA1 reads whole macroblocks as 16x16 pixels: when it asks for data, the
 * decoder runs without the output FIFO limit, so DMA transfers get the
 * output as soon as the input allows.
 */
#include "psx.h"

static uint8_t qt_y[64], qt_c[64];
static int16_t scale[64];

/* command / input */
static uint32_t cmd, cmd_words_left;
static uint32_t *in_buf;
static uint32_t in_cap;
static uint32_t in_total;          /* data words of the current command */
static uint32_t in_w;              /* words received */
static int busy;                   /* a table command is still receiving */
static int last_word;              /* status bit 30 after a table command */

/* decode state (command 1) */
static int dec_on;                 /* a decode command still has input to read */
static uint32_t in_rel;            /* first word still held by the input FIFO */
static uint32_t in_hw;             /* next halfword the decoder reads */
static int rle_blk[64], rle_k, rle_q, rle_started;
static int mb_pos;                 /* block in the macroblock: 0 Cr, 1 Cb, 2-5 Y1-Y4 */
static int coef_ready, coef_pos;   /* finished block waiting for the IDCT */
static int coef_blk[64];
static int cr_px[64], cb_px[64];   /* IDCT output of the macroblock's chroma */
static int bb_full, bb_pos;        /* block buffer: occupied, which block */
static uint32_t bb_words[48], bb_n;/* its output words (none for a chroma block) */

/* output */
static uint32_t *out_buf;
static uint32_t out_r, out_w, out_cap;   /* read / write positions (8x8 block order) */
static int out_depth, out_signed, out_bit15;
static uint32_t stat_cmd;          /* status bits 23-26: bits 25-28 of the last command word */
static int no_cmd = 1;             /* no command since reset: status reads 80040000h */
static int dma_in_on, dma_out_on;

#define OUT_FIFO 49                /* output FIFO size in words (see above) */
#define CHROMA_ROOM 8              /* free output words a chroma block waits for */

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

static uint32_t block_words(void);
static uint32_t per_mb(void);

static void out_push(uint32_t w) {
    if (out_w >= out_cap) {
        /* drop whole macroblocks that have been read before growing (the
         * DMA1 order is counted from macroblock starts) */
        uint32_t drop = out_r - out_r % per_mb();
        if (drop) {
            memmove(out_buf, out_buf + drop, (out_w - drop) * 4);
            out_w -= drop; out_r -= drop;
        }
        if (out_w >= out_cap) {
            out_cap = out_cap ? out_cap * 2 : 4096;
            out_buf = realloc(out_buf, out_cap * 4);
        }
    }
    out_buf[out_w++] = w;
}

static int sign10(int v) { return (v & 0x200) ? v - 0x400 : v; }
static int colour(void) { return out_depth >= 2; }
/* output words of one 8x8 block: 4-bit 8, 8-bit 16, 24-bit 48, 15-bit 32 */
static uint32_t block_words(void) { static const uint32_t n[4] = { 8, 16, 48, 32 }; return n[out_depth]; }
static uint32_t per_mb(void) { return colour() ? block_words() * 4 : block_words(); }

/* Dequantisation and IDCT arithmetic. psx-spx gives the structure (two
 * passes of 8-point matrix products with the uploaded scale table, used to
 * 13 bits) but marks its roundings as a guess. The arithmetic below was
 * fitted to the console's output in ps1-tests mdec/frame (24-bit, 320x240):
 * with the colour conversion in block_to_buffer that image gives the
 * console's IDCT output (whole numbers) for every 2x2 pixel group, and this
 * arithmetic reproduces 99.9% of those values (the rest are one off, all
 * within 1/256 of a rounding step). mdec/4bit and mdec/8bit match too,
 * except one 8-bit byte (another value 1/256 short of a rounding step).
 *
 * - Coefficients are kept in halves: AC = (level * q * qscale) >> 2, DC =
 *   level * q * 2 (the same with qscale 8). A nonzero even result is then
 *   moved one half toward zero, so every coefficient is odd (as MPEG-1's
 *   "oddification"), and saturated to -800h..7FFh. Averaged over the frame
 *   the console's coefficients come out exactly at these odd halves.
 * - The scale table is used as entry >> 3 (13 bits, rounded down).
 * - First pass: each product >> 7, the sum >> 4 (3 fraction bits left).
 *   Second pass: each product >> 8, the sum rounded (+80h) >> 8. All cuts
 *   round down (two's complement).
 * - The result is saturated to -128..127 before the colour conversion: the
 *   frame has luma values the console clipped there.
 * No other pass order, product or sum rounding, table precision or
 * coefficient rounding that was tried does better. */
#define IDCT_KSH 3                 /* scale table entries >> 3 */
static int32_t scale_k[64];        /* scale[] cut to 13 bits */

/* One pass: dst[x + y*8] = sum over z of src[y + z*8] * k[z][x] (the
 * result comes out transposed, so two passes give rows and columns).
 * Products are cut by psh bits, the sum by ssh bits (after adding rnd). */
static void idct_pass(const int *src, int *dst, int psh, int ssh, int rnd) {
    for (int y = 0; y < 8; y++) {
        int32_t s[8] = {0};
        for (int z = 0; z < 8; z++) {
            int32_t a = src[y + z * 8];
            if (!a) continue;      /* most coefficients are zero */
            const int32_t *k = scale_k + z * 8;
            /* |a| <= 8000h (first pass 800h), |k| <= 1000h: fits */
            for (int x = 0; x < 8; x++) s[x] += (a * k[x]) >> psh;
        }
        for (int x = 0; x < 8; x++) dst[x + y * 8] = (s[x] + rnd) >> ssh;
    }
}

static void idct(const int blk[64], int out[64]) {
    int tmp[64];
    idct_pass(blk, tmp, 7, 4, 0);
    idct_pass(tmp, out, 8, 8, 0x80);
}

static int clamp8(int v) { return v < -128 ? -128 : (v > 127 ? 127 : v); }

static void bb_bytes(const uint8_t *b, int n) {
    for (int i = 0; i + 3 < n; i += 4)
        bb_words[bb_n++] = (uint32_t)b[i] | ((uint32_t)b[i + 1] << 8) | ((uint32_t)b[i + 2] << 16) | ((uint32_t)b[i + 3] << 24);
}

/* IDCT of the finished block into the block buffer. Chroma blocks are kept
 * for the macroblock's luma blocks; luma and monochrome blocks become output
 * words (one 8x8 block, row by row). */
static void block_to_buffer(void) {
    int px[64];
    idct(coef_blk, px);
    bb_full = 1; bb_pos = coef_pos; bb_n = 0;
    coef_ready = 0;
    if (colour()) for (int i = 0; i < 64; i++) px[i] = clamp8(px[i]);   /* see idct */
    if (colour() && coef_pos < 2) {
        memcpy(coef_pos ? cb_px : cr_px, px, sizeof px);
        return;
    }
    if (colour()) {
        int bx = ((coef_pos - 2) & 1) * 8, by = ((coef_pos - 2) >> 1) * 8;
        uint8_t b24[64 * 3];
        uint16_t p15[64];
        /* YCbCr to RGB with the documented factors in 8.8 fixed point
         * (1.402 Cr, -0.3437 Cb - 0.7143 Cr, 1.772 Cb). Each product keeps
         * 3 fraction bits (rounded down) and is added to Y; 24-bit output
         * rounds that sum to 8 bits, 15-bit output straight to 5 bits.
         * Fitted to the console's output (ps1-tests mdec/frame and
         * mdec/step-by-step-log): with this every one of the 19200 2x2
         * pixel groups of the 24-bit frame is explained by whole-number Y,
         * Cr and Cb. Rounding
         * the green sum once leaves about 7% of green values one too high;
         * 15-bit made from the rounded 8 bits differs in 2.5 times as many
         * pixels. */
        for (int yy = 0; yy < 8; yy++)
            for (int xx = 0; xx < 8; xx++) {
                int ci = ((by + yy) / 2) * 8 + (bx + xx) / 2;
                int cr = cr_px[ci], cb = cb_px[ci], Y8 = px[yy * 8 + xx] * 8;
                int s[3] = { Y8 + ((359 * cr) >> 5),
                             Y8 + ((-88 * cb) >> 5) + ((-183 * cr) >> 5),
                             Y8 + ((454 * cb) >> 5) };
                int i = yy * 8 + xx;
                uint16_t w = out_bit15 ? 0x8000 : 0;
                for (int c = 0; c < 3; c++) {
                    int v8 = clamp8((s[c] + 4) >> 3);
                    int u = s[c] + 0x400;              /* unsigned 8.3 */
                    u = u < 0 ? 0 : (u > 0x7FF ? 0x7FF : u);
                    int v5 = (u + 32) >> 6;            /* to 5 bits, nearest */
                    if (v5 > 31) v5 = 31;
                    if (out_signed) v5 ^= 0x10; else v8 ^= 0x80;
                    b24[i * 3 + c] = (uint8_t)v8;
                    w |= (uint16_t)(v5 << (5 * c));
                }
                p15[i] = w;
            }
        if (out_depth == 2) bb_bytes(b24, sizeof b24);
        else for (int i = 0; i < 64; i += 2) bb_words[bb_n++] = p15[i] | ((uint32_t)p15[i + 1] << 16);
        return;
    }
    uint8_t b8[64];
    for (int i = 0; i < 64; i++) {
        int v = px[i] & 0x1FF;               /* signed 9-bit, then saturated to 8 bits */
        v = clamp8(v >= 0x100 ? v - 0x200 : v);
        if (!out_signed) v ^= 0x80;
        b8[i] = (uint8_t)v;
    }
    if (out_depth == 1) bb_bytes(b8, 64);
    else {                                   /* 4-bit: two pixels per byte, low nibble first */
        /* 8 to 4 bits rounds to nearest, saturating at 15 (as the
         * console's 4-bit output shows) */
        uint8_t b4[32], n4[64];
        for (int i = 0; i < 64; i++) { int v = (b8[i] + 8) >> 4; n4[i] = (uint8_t)(v > 15 ? 15 : v); }
        for (int i = 0; i < 32; i++) b4[i] = (uint8_t)(n4[i * 2] | (n4[i * 2 + 1] << 4));
        bb_bytes(b4, 32);
    }
}

/* The run-length stage has a finished block: hand it on. */
static void block_done(void) {
    memcpy(coef_blk, rle_blk, sizeof rle_blk);
    coef_ready = 1; coef_pos = mb_pos;
    rle_started = 0;
    if (colour()) mb_pos = (mb_pos + 1) % 6;
}

/* One halfword for the run-length stage. A block ends once its last
 * coefficient (63) is written (no end code follows then; an FE00h that does
 * is skipped as the next block's padding), or with a code that takes it past
 * 63, normally FE00h. */
static void rle_halfword(uint16_t n) {
    const uint8_t *qt = colour() && mb_pos < 2 ? qt_c : qt_y;
    int val;
    if (!rle_started) {
        if (n == 0xFE00) return;             /* padding */
        rle_started = 1;
        memset(rle_blk, 0, sizeof rle_blk);
        rle_q = (n >> 10) & 63; rle_k = 0;
        val = sign10(n & 0x3FF) * qt[0] * 2;
    } else {
        rle_k += ((n >> 10) & 63) + 1;
        if (rle_k > 63) { block_done(); return; }
        val = (sign10(n & 0x3FF) * qt[rle_k] * rle_q) >> 2;   /* /8, down to halves */
    }
    /* coefficients in halves, made odd (see idct) */
    if (!(val & 1) && val) val += val > 0 ? -1 : 1;
    if (rle_q == 0) val = sign10(n & 0x3FF) * 4;
    if (val < -0x800) val = -0x800;
    if (val > 0x7FF) val = 0x7FF;
    rle_blk[rle_q > 0 ? zagzig[rle_k] : rle_k] = val;
    if (rle_k >= 63) block_done();
}

/* Run the decoder until it has to wait: for input, or (limited) for room in
 * the output FIFO. */
static void run(int limited) {
    for (;;) {
        if (bb_full && (!limited || out_w - out_r + (bb_n ? bb_n : CHROMA_ROOM) <= OUT_FIFO)) {
            for (uint32_t i = 0; i < bb_n; i++) out_push(bb_words[i]);
            bb_full = 0;
        }
        if (coef_ready) {
            if (bb_full) break;              /* both stages full: wait for room */
            block_to_buffer();
            continue;
        }
        if (!dec_on) break;
        uint32_t wi = in_hw >> 1;
        if (wi >= in_total) {                /* all input read: the command's data ends */
            dec_on = 0;
            in_rel = in_total;
            if (rle_started) block_done();   /* a block cut short by the end of the data */
            continue;
        }
        if (wi >= in_rel + 32) in_rel += 32; /* on to the next 32-word piece */
        uint32_t piece_end = in_rel + 32 < in_total ? in_rel + 32 : in_total;
        if (in_w < piece_end) break;         /* the piece has not all arrived */
        uint32_t w = in_buf[wi];
        rle_halfword((uint16_t)((in_hw & 1) ? w >> 16 : w));
        in_hw++;
    }
}

/* Run a decode command as far as its input allows, without the output
 * FIFO limit. */
static void run_all(void) { if (dec_on || coef_ready || bb_full) run(0); }

static void start_decode(void) {
    if (!zagzig[1]) for (int i = 0; i < 64; i++) zagzig[zigzag[i]] = (uint8_t)i;
    out_depth = (cmd >> 27) & 3; out_signed = (cmd >> 26) & 1; out_bit15 = (cmd >> 25) & 1;
    if (out_r >= out_w) out_r = out_w = 0;
    prod_t = g_cpu.cyc;
    /* production time per output word: a colour macroblock (6 blocks) is
     * 192 words at 24-bit / 128 at 15-bit; a mono block 16 (8-bit) / 8 (4-bit) */
    static const uint32_t wpu[4] = { 8, 16, 192, 128 };
    uint32_t blocks = out_depth >= 2 ? 6 : 1;
    ticks_per_word16 = TICKS_PER_BLOCK * blocks * 16 / wpu[out_depth];
    dec_on = 1;
    in_rel = 0; in_hw = 0;
    rle_started = 0; mb_pos = 0;
    coef_ready = 0; bb_full = 0;
    LOGN(3, "MDEC decode: %u words in, depth %d", in_total, out_depth);
}

static void execute_table(void) {
    uint32_t op = cmd >> 29;
    if (op == 2) {
        const uint8_t *b = (const uint8_t *)in_buf;
        memcpy(qt_y, b, 64);
        if (cmd & 1) memcpy(qt_c, b + 64, 64);
    } else if (op == 3) {
        memcpy(scale, in_buf, 128);
        for (int i = 0; i < 64; i++)   /* 13 bits, rounded down */
            scale_k[i] = scale[i] >> IDCT_KSH;
    }
    busy = 0;
    last_word = 1;
}

static void reset(void) {
    stat_cmd = 0; no_cmd = 1;
    cmd = 0; cmd_words_left = 0; in_w = in_total = 0; busy = 0; last_word = 0;
    dec_on = 0; coef_ready = 0; bb_full = 0; rle_started = 0; mb_pos = 0;
    in_rel = in_hw = 0;
    out_r = out_w = 0;
}

/* Output word for DMA channel 1: colour macroblocks come out as 16x16
 * pixels, row by row (the DMA puts the four 8x8 luma blocks in place). */
uint32_t mdec_dma_read(void) {
    run_all();
    if (out_r >= out_w) return 0;
    if (!colour()) return out_buf[out_r++];
    uint32_t n = per_mb(), row8 = block_words() / 8;   /* words per 8-pixel row */
    uint32_t j = out_r % n, base = out_r - j;
    uint32_t r = j / (row8 * 2), c = j % (row8 * 2);    /* row, word in the 16-pixel row */
    uint32_t src = base + ((r / 8) * 2 + c / row8) * block_words() + (r % 8) * row8 + c % row8;
    out_r++;
    return src < out_w ? out_buf[src] : 0;
}

/* Output word for a CPU read of 1F801820h: the output FIFO in order, so
 * colour macroblocks come out as four 8x8 blocks (Y1 top left, Y2 top
 * right, Y3, Y4), each row by row; the program puts them in place itself. */
static uint32_t pio_read(void) {
    if (out_r >= out_w) return 0;
    uint32_t v = out_buf[out_r++];
    run(1);
    return v;
}

uint32_t mdec_read(uint32_t reg) {
    if (reg == 0x820) return pio_read();
    /* status */
    uint32_t count = out_w - out_r;          /* words in the output FIFO */
    uint32_t in_count = in_w - in_rel;       /* words in the input FIFO */
    int decode = !no_cmd && (cmd >> 29) == 1;
    uint32_t s = 0;
    if (!count) s |= 1u << 31;
    if (decode ? in_count >= 32 || (!cmd_words_left && in_count) : last_word) s |= 1u << 30;
    if (busy || cmd_words_left || dec_on || coef_ready || bb_full || count) s |= 1u << 29;
    if (dma_in_on && cmd_words_left && !(decode && in_count >= 32)) s |= 1u << 28;
    /* data-out request: until the FIFO is down to its last word; while the
     * decoder waits for more input with nothing in the block buffer, until it
     * is down to 25 words */
    if (dma_out_on && count > (cmd_words_left && !bb_full ? 25u : 1u)) s |= 1u << 27;
    s |= stat_cmd;
    /* 18-16: the block in the block buffer, else the block being decoded
     * (Y1-Y4 = 0-3, Cr = 4, Cb = 5; monochrome: always 4) */
    uint32_t blk = 4;
    if (colour()) {
        int pos = bb_full ? bb_pos : coef_ready ? coef_pos : mb_pos;
        blk = (uint32_t)(pos < 2 ? 4 + pos : pos - 2);
    }
    s |= blk << 16;
    if (!no_cmd) s |= cmd_words_left ? ((cmd_words_left - 1) & 0xFFFF) : 0xFFFF;
    return s;
}

/* DMA1: words it can take now (whole macroblocks for colour output). */
uint32_t mdec_out_avail(void) {
    run_all();
    if (!colour()) return out_w - out_r;
    uint32_t end = out_w - out_w % per_mb();
    return end > out_r ? end - out_r : 0;
}
int mdec_out_ready(void) { return mdec_out_avail() != 0; }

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
        run_all();                           /* the previous decode's output stays queued */
        cmd = v;
        stat_cmd = (v >> 2) & 0x07800000u;   /* shown in the status at once */
        no_cmd = 0;
        uint32_t op = v >> 29;
        in_w = 0;
        if (op == 1) cmd_words_left = v & 0xFFFF;
        else if (op == 2) cmd_words_left = (v & 1) ? 32 : 16;
        else if (op == 3) cmd_words_left = 32;
        else cmd_words_left = 0;
        in_total = cmd_words_left;
        busy = op != 1 && cmd_words_left != 0;
        last_word = 0;
        if (in_cap < cmd_words_left) { in_cap = cmd_words_left; in_buf = realloc(in_buf, in_cap * 4); }
        if (op == 1) { start_decode(); run(1); }
        return;
    }
    in_buf[in_w++] = v;
    --cmd_words_left;
    if ((cmd >> 29) == 1) {
        run(1);
        if (!cmd_words_left) prod_t = g_cpu.cyc;   /* decode speed counts from the last word */
        /* a DMA1 transfer that waits for output gets it once the command's
         * last word is in (DMA0 delivers all of it at once anyway); its
         * completion time follows the decode speed (mdec_out_finish) */
        if (!cmd_words_left) dma_mdec_out_ready();
    } else if (!cmd_words_left) execute_table();
}
