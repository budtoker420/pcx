/* EE side of the SIF: the kernel calls SifSetDma, SifDmaStat, SifSetDChain,
 * SifSetReg and SifGetReg, and the register window at 0x1000F200. The
 * transfers are real: SifSetDma builds a DMA tag chain in EE RAM and runs the
 * EE DMAC's channel 6 over it (the IOP receives it through its channel 10);
 * the IOP's answers arrive through channel 5 (see iop_sif.c). Numbers: the
 * public ps2sdk headers (sifdma.h, sifrpc.h). Replaces the IOP-less stand-in
 * of the earlier rounds. */
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"
#include "iop.h"
#include "ps2_state.h"

#define TAG_RING 0x00004000u        /* kernel scratch in the BIOS area of EE RAM: tag chains */
#define TAG_RING_SIZE 0x2000u
#define MAX_Q 32
#define COPY_RING 0x00008000u        /* small packets are copied here when SifSetDma is called (the real DMA starts at once; ours waits for the next slice) */
#define COPY_RING_SIZE 0x8000u
#define COPY_MAX 0x400u

static uint32_t g_sreg[32];
typedef struct Batch { uint32_t tags; int id; } Batch;
static Batch g_q[MAX_Q];
static int g_qn, g_next_id, g_done_id, g_cur_id, g_running;
static uint32_t g_ring_pos, g_copy_pos;

void ee_sif_init(void) {
    memset(g_sreg, 0, sizeof g_sreg);
    g_qn = 0; g_next_id = 0; g_done_id = 0; g_cur_id = 0; g_running = 0; g_ring_pos = 0; g_copy_pos = 0;
}

static void start_batch(void) {
    Batch b = g_q[0];
    memmove(&g_q[0], &g_q[1], (size_t)(--g_qn) * sizeof g_q[0]);
    dmac_io_wr(0xC430, b.tags);        /* D6_TADR */
    dmac_io_wr(0xC420, 0);             /* D6_QWC */
    dmac_io_wr(0xC400, 0x145);         /* D6_CHCR: STR, chain, TTE */
    g_cur_id = b.id; g_running = 1;
}

/* called between slices: a finished chain frees channel 6 for the next one */
void ee_sif_tick(void) {
    if (g_running && !(dmac_io_rd(0xC400) & 0x100)) { g_done_id = g_cur_id; g_running = 0; }
    if (!g_running && g_qn) start_batch();
}

uint32_t ee_sif_set_dma(uint32_t list, int count) {
    if (count <= 0 || count > 64 || g_qn >= MAX_Q) return 0;
    uint32_t bytes = (uint32_t)count * 16;
    if (g_ring_pos + bytes > TAG_RING_SIZE) g_ring_pos = 0;
    uint32_t tags = TAG_RING + g_ring_pos;
    g_ring_pos += bytes;
    for (int i = 0; i < count; i++) {
        uint32_t src = (uint32_t)ee_rd(list + 16 * (uint32_t)i, 4), dst = (uint32_t)ee_rd(list + 16 * (uint32_t)i + 4, 4);
        uint32_t size = (uint32_t)ee_rd(list + 16 * (uint32_t)i + 8, 4), attr = (uint32_t)ee_rd(list + 16 * (uint32_t)i + 12, 4);
        uint32_t qwc = (size + 15) / 16;
        if (size && size <= COPY_MAX && !(attr & 8)) {   /* the program may reuse a small packet buffer (or the IOP's answer may land in it) before the DMA reads it: keep a copy as it is now */
            uint32_t n = qwc * 16;
            uint8_t *sp = ee_ptr(src, size);
            if (g_copy_pos + n > COPY_RING_SIZE) g_copy_pos = 0;
            if (sp) { uint8_t *dp = ee_ptr(COPY_RING + g_copy_pos, n); if (dp) { memcpy(dp, sp, size); src = COPY_RING + g_copy_pos; g_copy_pos += n; } }
        }
        uint64_t lo = qwc | ((uint64_t)(i == count - 1 ? 0 : 3) << 28) | ((uint64_t)((attr & 2) ? 1 : 0) << 31) | ((uint64_t)(src | ((attr & 8) ? 0x80000000u : 0)) << 32);
        uint64_t hi = (uint64_t)((dst & 0xFFFFFFu) | ((attr & 4) ? 1u << 30 : 0) | ((attr & 0x40) ? 1u << 31 : 0)) | ((uint64_t)((size + 3) / 4) << 32);
        ee_wr(tags + 16 * (uint32_t)i, 8, lo);
        ee_wr(tags + 16 * (uint32_t)i + 8, 8, hi);
    }
    g_q[g_qn].tags = tags; g_q[g_qn].id = ++g_next_id; g_qn++;
    if (!g_running) ee_sif_tick();
    return (uint32_t)g_next_id;
}
/* SifDmaStat: -1 when the transfer is complete (or unknown), 0 while it waits or runs */
int ee_sif_dma_stat(int id) { return id > 0 && id <= g_next_id && id > g_done_id ? 0 : -1; }
void ee_sif_set_dchain(void) {
    dmac_io_wr(0xC020, 0);             /* D5_QWC */
    dmac_io_wr(0xC000, 0x184);         /* D5_CHCR: STR, TIE, chain: the IOP's data arrives through tags from the FIFO */
}

/* SifGetReg/SifSetReg: 1-4 are MSCOM, SMCOM, MSFLG, SMFLG; 0x80000000 | n are software registers */
uint32_t ee_sif_get_reg(uint32_t n) {
    if (n & 0x80000000u) return g_sreg[n & 31];
    if (n >= 1 && n <= 4) return sif_reg_rd(0, (n - 1) * 0x10);
    return 0;
}
void ee_sif_set_reg(uint32_t n, uint32_t v) {
    if (n & 0x80000000u) { g_sreg[n & 31] = v; if ((n & 31) == 1) sif_reg_wr(0, 0x00, v); return; }   /* the main address is also what the IOP reads from MSCOM */
    if (n >= 1 && n <= 4) sif_reg_wr(0, (n - 1) * 0x10, v);
}
/* the memory-mapped registers, offset from 0x1000F200 */
uint32_t ee_sif_reg_rd(int off) {
     return sif_reg_rd(0, (uint32_t)off); }
void ee_sif_reg_wr(int off, uint32_t v) { sif_reg_wr(0, (uint32_t)off, v); }

/* save states */
void ee_sif_state(StIO *s) {
    ST(s, g_sreg); ST(s, g_q); ST(s, g_qn); ST(s, g_next_id); ST(s, g_done_id); ST(s, g_cur_id); ST(s, g_running);
    ST(s, g_ring_pos); ST(s, g_copy_pos);
}
