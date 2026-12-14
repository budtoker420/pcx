/* EE memory map: 32 MB RAM, 16 KB scratchpad, the I/O register window with
 * log-once for unknown registers, kseg0/kseg1 and the uncached views.
 * Source: ps2tek memory map (public). */
#include <stdlib.h>
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"
#include "ipu.h"
#include "ee_priv.h"
#include "ps2_state.h"

uint8_t *g_ee_ram;
uint8_t g_ee_spr[16384];
static uint32_t g_intc_stat, g_intc_mask;
static uint32_t g_io[0x4000];          /* 0x10000000-0x1000FFFF registers that simply read back */

void ee_mem_init(void) {
    if (!g_ee_ram) g_ee_ram = calloc(1, 32u << 20);
    memset(g_ee_ram, 0, 32u << 20);
    ee_code_dirty();
    memset(g_ee_spr, 0, sizeof g_ee_spr);
    memset(g_io, 0, sizeof g_io);
    g_intc_stat = g_intc_mask = 0;
}

/* ---- log unknown registers once */
static uint32_t g_seen[256];
static int g_nseen;
static void log_once(const char *what, uint32_t a, int size, uint64_t v) {
    for (int i = 0; i < g_nseen; i++) if (g_seen[i] == (a ^ (uint32_t)(what[0] << 24))) return;
    if (g_nseen == 256) return;   /* a runaway copy through a bad pointer would otherwise log every access */
    g_seen[g_nseen++] = a ^ (uint32_t)(what[0] << 24);
    if (g_nseen == 256) { LOG("ee: 256 unhandled addresses logged; further ones are not"); return; }
    LOG("ee: unhandled %s %08X (%d bytes) %llX", what, a, size, (unsigned long long)v);
}

/* ---- console output: ps2 EE SIO TX and the kernel print calls */
static char g_tty_line[256];
static int g_tty_len;
static FILE *g_tty_file;
static uint32_t g_tty_bytes;
void ee_tty_open(const char *path) {
    if (g_tty_file) fclose(g_tty_file);
    g_tty_file = path ? fopen(path, "wb") : NULL;
    if (path && !g_tty_file) LOG("--tty: cannot write %s", path);
}
void ee_tty_flush(void) { if (g_tty_file) fflush(g_tty_file); }
void ee_tty_putc(int ch) {
    ch &= 0xFF;
    if (g_tty_file) {
        if (++g_tty_bytes <= (64u << 20)) { fputc(ch, g_tty_file); if (ch == '\n') fflush(g_tty_file); }
    }
    if (ch == '\n' || g_tty_len >= (int)sizeof g_tty_line - 1) {
        g_tty_line[g_tty_len] = 0;
        if (g_tty_len) LOG("console: %s", g_tty_line);
        g_tty_len = 0;
        if (ch == '\n') return;
    }
    if (ch == '\r') return;
    g_tty_line[g_tty_len++] = (char)(ch >= 32 || ch == '\t' ? ch : '?');
}

void ee_intc_raise(uint32_t bits) { g_intc_stat |= bits; }
uint64_t ipu_ee_clock(void) { return g_ee.cycles; }

/* ---- I/O registers */
uint32_t ee_io_rd(uint32_t pa, int size) {
    (void)size;
    uint32_t a = pa & 0xFFFF;
    switch (a) {
    case 0xF000: return g_intc_stat;
    case 0xF010: return g_intc_mask;
    case 0xF130: return 0;                  /* SIO: status (TX never full) */
    }
    if (a >= 0xF200 && a < 0xF300) return ee_sif_reg_rd((int)(a - 0xF200));
    if (a < 0x2000) return timer_io_rd(a);                                         /* timers */
    if (a >= 0x2000 && a < 0x2040) return ipu_io_rd(a);                           /* IPU */
    if (a >= 0x3000 && a < 0x3800) return gif_io_rd(a);                            /* GIF */
    if (a >= 0x3800 && a < 0x4000) return vif_io_rd(a);                            /* VIF0, VIF1 */
    if ((a >= 0x8000 && a < 0xF000) || a == 0xF520 || a == 0xF590) return dmac_io_rd(a);   /* DMAC */
    log_once("read", pa, size, 0);
    return 0;
}
void ee_io_wr(uint32_t pa, int size, uint32_t v) {
    uint32_t a = pa & 0xFFFF;
    switch (a) {
    case 0xF000: g_intc_stat &= ~v; return;
    case 0xF010: g_intc_mask ^= v & 0x7FFF; return;
    case 0xF180: ee_tty_putc((int)(v & 0xFF)); return;
    }
    if (a >= 0xF200 && a < 0xF300) { ee_sif_reg_wr((int)(a - 0xF200), v); return; }
    if (a < 0x2000) { timer_io_wr(a, v); return; }
    if (a >= 0x2000 && a < 0x2040) { ipu_io_wr(a, v); return; }
    if (a >= 0x3000 && a < 0x3800) { gif_io_wr(a, v); return; }
    if (a >= 0x3800 && a < 0x4000) { vif_io_wr(a, v); return; }
    if ((a >= 0x8000 && a < 0xF000) || a == 0xF520 || a == 0xF590) { dmac_io_wr(a, v); return; }
    log_once("write", pa, size, v);
}

/* ---- address translation: kseg0/kseg1, uncached views, scratchpad */
typedef enum { M_RAM, M_SPR, M_IO, M_VU, M_IOPRAM, M_ZERO, M_GS, M_BAD } MemKind;
static MemKind xlate(uint32_t va, uint32_t *off) {
    uint32_t pa;
    switch (va >> 28) {
    case 0: case 1: pa = va; break;
    case 2: pa = va - 0x20000000u; break;
    case 3: pa = va - 0x30000000u; break;
    case 7:
        if ((va & 0xFFFFC000u) == 0x70000000u) { *off = va & 0x3FFF; return M_SPR; }
        return M_BAD;
    case 8: case 9: case 10: case 11: pa = va & 0x1FFFFFFFu; break;
    default: return M_BAD;
    }
    if (pa < 0x02000000u) { *off = pa; return M_RAM; }
    if (pa >= 0x10000000u && pa < 0x10010000u) { *off = pa; return M_IO; }
    if (pa >= 0x11000000u && pa < 0x11010000u) { *off = pa - 0x11000000u; return M_VU; }
    if (pa >= 0x12000000u && pa < 0x12002000u) { *off = pa; return M_GS; }
    if (pa >= 0x1C000000u && pa < 0x1C200000u) { *off = pa - 0x1C000000u; return M_IOPRAM; }
    if (pa >= 0x1FC00000u && pa < 0x20000000u) { *off = pa; return M_ZERO; }
    *off = pa;
    return M_BAD;
}

int ee_read_is_pure(uint32_t va) {
    uint32_t o;
    switch (xlate(va, &o)) {
    case M_RAM: case M_SPR: return 1;
    case M_IO: {   /* INTC_STAT/MASK and the DMAC registers: plain state that only changes when the DMAC, a timer or an event runs, i.e. between slices */
        uint32_t a = o & 0xFFFF;
        return a == 0xF000 || a == 0xF010 || (a >= 0x8000 && a < 0xF000) || a == 0xF520 || a == 0xF590;
    }
    default: return 0;
    }
}

uint8_t *ee_ptr(uint32_t va, uint32_t len) {
    uint32_t o;
    switch (xlate(va, &o)) {
    case M_RAM:   /* the caller may write through the pointer: code built from this range is dropped */
        if (o + len > (32u << 20)) return NULL;
        ee_code_range(o, len);
        return g_ee_ram + o;
    case M_SPR: return (o + len <= 16384) ? g_ee_spr + o : NULL;
    case M_IOPRAM: return (o + len <= (2u << 20)) ? iop_ram() + o : NULL;
    default: return NULL;
    }
}

static uint8_t *backing(MemKind k, uint32_t o, int size) {
    switch (k) {
    case M_RAM: return o + size <= (32u << 20) ? g_ee_ram + o : NULL;
    case M_SPR: return g_ee_spr + (o & 0x3FFF);
    case M_VU: return vu_ee_ptr(o & 0xFFFF, (uint32_t)size);
    case M_IOPRAM: return o + size <= (2u << 20) ? iop_ram() + o : NULL;
    default: return NULL;
    }
}

uint64_t ee_rd(uint32_t va, int size) {
    uint32_t o;
    MemKind k = xlate(va, &o);
    uint64_t v = 0;
    if (k == M_GS) {
        v = gs_priv_rd(o & ~7u) >> ((o & 7) * 8);
        return size == 8 ? v : v & ((1ull << (size * 8)) - 1);
    }
    if (k == M_IO) {
        if (size == 8) return (uint64_t)ee_io_rd(o, 4) | ((uint64_t)ee_io_rd(o + 4, 4) << 32);
        v = ee_io_rd(o, size);
        if (size < 4) v >>= (o & 3) * 8;
        return size == 1 ? v & 0xFF : size == 2 ? v & 0xFFFF : v;
    }
    uint8_t *p = backing(k, o, size);
    if (!p) {
        if (k != M_ZERO) log_once("read", va, size, 0);
        return 0;
    }
    memcpy(&v, p, size);
    return v;
}
void ee_wr(uint32_t va, int size, uint64_t v) {
    uint32_t o;
    MemKind k = xlate(va, &o);
    if (k == M_GS) {
        if (size == 8) gs_priv_wr(o, v);
        else {   /* a narrower write merges into the 64-bit register */
            uint64_t m = ((1ull << (size * 8)) - 1) << ((o & 7) * 8);
            gs_priv_wr(o & ~7u, (gs_priv_rd(o & ~7u) & ~m) | ((v << ((o & 7) * 8)) & m));
        }
        return;
    }
    if (k == M_IO) {
        if (size == 8) { ee_io_wr(o, 4, (uint32_t)v); ee_io_wr(o + 4, 4, (uint32_t)(v >> 32)); }
        else ee_io_wr(o, size, (uint32_t)(size == 4 ? v : v << ((o & 3) * 8)));
        return;
    }
    uint8_t *p = backing(k, o, size);
    if (!p) { log_once("write", va, size, v); return; }
    memcpy(p, &v, size);
    if (k == M_RAM) ee_code_wr(o, size);
}
void ee_rd128(uint32_t va, Reg128 *out) {
    uint32_t o;
    MemKind k = xlate(va, &o);
    if (k == M_IO && (o & 0xFFF0) == 0x7000) { ipu_cpu_read(out->b); return; }   /* IPU output FIFO */
    if (k == M_IO && ((o & 0xF000) == 0x4000 || (o & 0xF000) == 0x5000)) { vif_fifo_read((o >> 12) & 1, out->d); return; }   /* VIF FIFOs */
    if (k == M_IO) { for (int i = 0; i < 4; i++) out->w[i] = ee_io_rd(o + 4 * i, 4); return; }
    uint8_t *p = backing(k, o, 16);
    if (!p) { memset(out, 0, 16); if (k != M_ZERO) log_once("read", va, 16, 0); return; }
    memcpy(out, p, 16);
}
void ee_wr128(uint32_t va, const Reg128 *v) {
    uint32_t o;
    MemKind k = xlate(va, &o);
    if (k == M_IO && (o & 0xFFF0) == 0x7010) { ipu_cpu_write(v->b); return; }   /* IPU input FIFO */
    if (k == M_IO && (o & 0xF000) == 0x6000) { gif_path3_write(v->d, 1); return; }   /* GIF FIFO */
    if (k == M_IO && ((o & 0xF000) == 0x4000 || (o & 0xF000) == 0x5000)) { vif_fifo_write((o >> 12) & 1, v->d); return; }   /* VIF FIFOs */
    if (k == M_IO) { for (int i = 0; i < 4; i++) ee_io_wr(o + 4 * i, 4, v->w[i]); return; }
    if (k == M_GS) { gs_priv_wr(o & ~15u, v->d[0]); gs_priv_wr((o & ~15u) + 8, v->d[1]); return; }
    uint8_t *p = backing(k, o, 16);
    if (!p) { log_once("write", va, 16, v->d[0]); return; }
    memcpy(p, v, 16);
    if (k == M_RAM) ee_code_wr(o, 16);
}
uint32_t ee_fetch(uint32_t va) {
    uint32_t o;
    MemKind k = xlate(va, &o);
    if (k == M_RAM || k == M_SPR) { uint32_t v; memcpy(&v, backing(k, o, 4), 4); return v; }
    return (uint32_t)ee_rd(va, 4);
}

/* save states: RAM, scratchpad, INTC, the plain registers, the log-once list and the console line being built */
void ee_mem_state(StIO *s) {
    st_io(s, g_ee_ram, 32u << 20);
    ST(s, g_ee_spr); ST(s, g_intc_stat); ST(s, g_intc_mask); ST(s, g_io);
    ST(s, g_seen); ST(s, g_nseen); ST(s, g_tty_line); ST(s, g_tty_len); ST(s, g_tty_bytes);
    if (st_loading(s)) ee_code_dirty();
}
