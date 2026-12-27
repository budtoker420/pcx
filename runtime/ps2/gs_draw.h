/* Internal interface between gs_mem.c (local memory, swizzling, transfers) and
 * gs_draw.c (registers and the software rasteriser). Not part of the contract
 * in ps2_hw.h. Never include psx.h. */
#pragma once
#include <stdint.h>

/* pixel storage formats (PSM field values) */
enum {
    GS_PSMCT32 = 0x00, GS_PSMCT24 = 0x01, GS_PSMCT16 = 0x02, GS_PSMCT16S = 0x0A,
    GS_PSMT8 = 0x13, GS_PSMT4 = 0x14, GS_PSMT8H = 0x1B, GS_PSMT4HL = 0x24, GS_PSMT4HH = 0x2C,
    GS_PSMZ32 = 0x30, GS_PSMZ24 = 0x31, GS_PSMZ16 = 0x32, GS_PSMZ16S = 0x3A
};

extern uint8_t *g_gs_mem;                   /* 4 MB local memory (ps2_hw.h) */

int gs_psm_valid(int psm);
/* A surface in local memory: the base block and page geometry of one pixel format, with the table that gives
 * the block and the place inside it for a pixel of a page (built in gs_mem.c from the layouts there). The
 * drawing code makes one per frame buffer, depth buffer and texture level once per primitive and then reads
 * and writes pixels with no per-pixel format decisions beyond the access width. x and y must not be negative. */
typedef struct { const uint16_t *loc; uint32_t bp; int pw_sh, ph_sh, ppr; } Surf;
void gs_surf(Surf *s, int psm, uint32_t bp, int bw);    /* loc is NULL when psm is not a pixel format */
#define SURF_NIB (1u << 23)                             /* in an offset: the pixel is the high nibble of its byte (PSMT4) */
/* with the page shape given (pw_sh, ph_sh: the surface's own, as constants where the format is known) */
static __forceinline uint32_t surf_off_sh(const Surf *s, int x, int y, int pw_sh, int ph_sh) {
    uint32_t e = s->loc[((y & ((1 << ph_sh) - 1)) << pw_sh) | (x & ((1 << pw_sh) - 1))];
    uint32_t page = (uint32_t)((y >> ph_sh) * s->ppr + (x >> pw_sh));
    return ((((s->bp + page * 32 + (e >> 9)) & 0x3FFF) << 8) + (e & 255)) | ((e & 256) << 15);
}
static __forceinline uint32_t surf_off(const Surf *s, int x, int y) { return surf_off_sh(s, x, y, s->pw_sh, s->ph_sh); }
/* the same value gs_mem_rd gives for the pixel at offset o (surf_off; any value when s->loc is NULL), from local
 * memory or from a copy of it (mem) */
static __forceinline uint32_t surf_rd_at(const uint8_t *mem, const Surf *s, int psm, uint32_t o) {
    uint32_t v;
    if (!s->loc) return 0;
    switch (psm) {
    case GS_PSMCT32: case GS_PSMZ32: return *(const uint32_t *)(mem + o);
    case GS_PSMCT24: case GS_PSMZ24: return *(const uint32_t *)(mem + o) & 0xFFFFFF;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S: return *(const uint16_t *)(mem + o);
    case GS_PSMT8: return mem[o];
    case GS_PSMT4: return (mem[o & (SURF_NIB - 1)] >> ((o >> 23) * 4)) & 15;
    case GS_PSMT8H: return *(const uint32_t *)(mem + o) >> 24;
    case GS_PSMT4HL: return (*(const uint32_t *)(mem + o) >> 24) & 15;
    case GS_PSMT4HH: return *(const uint32_t *)(mem + o) >> 28;
    default: v = *(const uint32_t *)(mem + o); return v;
    }
}
/* the offset of a pixel, or 0 when the surface has no layout (then surf_rd_at and surf_wr_at do not use it) */
static __forceinline uint32_t surf_off0(const Surf *s, int x, int y) { return s->loc ? surf_off(s, x, y) : 0; }
/* the same value gs_mem_rd gives for the pixel, from local memory or from a copy of it (mem) */
static __forceinline uint32_t surf_rd_in(const uint8_t *mem, const Surf *s, int psm, int x, int y) {
    return surf_rd_at(mem, s, psm, surf_off0(s, x, y));
}
static __forceinline uint32_t surf_rd(const Surf *s, int psm, int x, int y) { return surf_rd_in(g_gs_mem, s, psm, x, y); }
/* the same effect as gs_mem_wr, for the pixel at offset o (surf_off) */
static __forceinline void surf_wr_at(const Surf *s, int psm, uint32_t o, uint32_t v) {
    uint32_t *p;
    if (!s->loc) return;
    p = (uint32_t *)(g_gs_mem + o);
    switch (psm) {
    case GS_PSMCT32: case GS_PSMZ32: *p = v; break;
    case GS_PSMCT24: case GS_PSMZ24: *p = (*p & 0xFF000000u) | (v & 0xFFFFFF); break;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S: *(uint16_t *)(g_gs_mem + o) = (uint16_t)v; break;
    case GS_PSMT8: g_gs_mem[o] = (uint8_t)v; break;
    case GS_PSMT4: {
        uint8_t *b = g_gs_mem + (o & (SURF_NIB - 1));
        if (o & SURF_NIB) *b = (uint8_t)((*b & 0x0F) | ((v & 15) << 4)); else *b = (uint8_t)((*b & 0xF0) | (v & 15));
        break;
    }
    case GS_PSMT8H: *p = (*p & 0x00FFFFFFu) | (v << 24); break;
    case GS_PSMT4HL: *p = (*p & 0xF0FFFFFFu) | ((v & 15) << 24); break;
    case GS_PSMT4HH: *p = (*p & 0x0FFFFFFFu) | ((v & 15) << 28); break;
    default: *p = v; break;
    }
}
static __forceinline void surf_wr(const Surf *s, int psm, int x, int y, uint32_t v) { surf_wr_at(s, psm, surf_off0(s, x, y), v); }

/* One pixel in its stored form (CT32 word, CT24 low 24 bits, 16-bit halfword,
 * index byte/nibble, ...). bp is in 64-word blocks, bw in 64-pixel units. */
uint32_t gs_mem_rd(int psm, uint32_t bp, int bw, int x, int y);
void gs_mem_wr(int psm, uint32_t bp, int bw, int x, int y, uint32_t v);
/* what gs_read_pixel (ps2_hw.h) gives, for a caller that knows the drawing it must see is done; n pixels of a row */
uint32_t gs_pixel(int psm, uint32_t bp, int bw, int x, int y);
void gs_read_row(int psm, uint32_t bp, int bw, int x, int y, int n, uint32_t *out);

/* The drawing thread (gs_thread.c). gs_write_reg and gs_write_hwreg (ps2_hw.h) queue their work for it; these two
 * apply one write, in the thread. gs_sync waits until everything queued has been applied: call it before reading
 * local memory or the transfer state from anywhere else. */
void gs_exec_reg(int reg, uint64_t v);
void gs_exec_hwreg(uint64_t v);
void gs_sync(void);
void gs_thread_times(double *busy_ms, double *wait_ms);   /* stats: since the last call */

/* the PCRTC read-out by the GS threads: queued behind the writes so far as a pseudo register write (the GIF's register
 * numbers have eight bits), carried out by gs_readout (gs_draw.c); pcrtc.c has the picture */
#define GS_REG_READOUT 0x100
int gs_queue_on(void);                      /* the GS thread runs */
void gs_queue_readout(void);
void gs_readout(void);
int pcrtc_height(void);
int pcrtc_area(int n, Surf *s, int *x0, int *y0, int *x1, int *y1);
void pcrtc_row(int y);
void pcrtc_rows_done(int n);

/* transfer registers (BITBLTBUF 0x50, TRXPOS 0x51, TRXREG 0x52, TRXDIR 0x53) */
void gs_trx_reg(int reg, uint64_t v);
void gs_trx_reset(void);

/* the drawing side (gs_draw.c) */
void gs_draw_reset(void);

/* the band threads that draw in parallel (gs_draw.c, PCX_GS_THREADS); all are no-ops with one drawing thread.
 * TRXDIR and each IMAGE word of a host-to-local transfer first wait for the drawing they overlap; gs_sync waits for
 * all of it (after the queue is empty). */
void gs_bands_trx_begin(int dir, int psm, uint32_t bp, int bw, int x0, int y0, int x1, int y1);
void gs_bands_trx_write(void);
void gs_bands_flush(void);                                 /* the dispatching thread: hand over what is written */
long long gs_bands_sync(void);                           /* returns the QPC ticks it waited */
void gs_bands_stats(int *threads, double *busy_ms, double *dep_ms, double *wait_ms, long long *cmds, long long *waits, long long *deps, long long *serial, long long *snap, long long *moved);
