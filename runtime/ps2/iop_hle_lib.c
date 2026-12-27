/* The IOP kernel libraries in C (see iop_hle.c for how guest code reaches
 * them): SYSMEM, LOADCORE, INTRMAN with interrupt dispatch, EXCEPMAN,
 * SSBUSC, DMACMAN, SECRMAN, SYSCLIB, HEAPLIB, STDIO, VBLANK and TIMRMAN.
 * Function numbers and structures are the public ps2sdk header values. */
#include "iop_hle.h"
#include "ps2_state.h"

#define h_noop hle_noop

/* ---- SYSMEM */
static uint32_t h_AllocSysMemory(void) { return sys_alloc(ARG(1), (int)ARG(0), ARG(2)); }
static uint32_t h_FreeSysMemory(void) { return (uint32_t)sys_free(ARG(0)); }
static uint32_t h_QueryMemSize(void) { return IOP_RAM_SIZE; }
static uint32_t h_QueryMaxFree(void) { return sys_max_free(); }
static uint32_t h_QueryTotalFree(void) { return sys_total_free(); }
static uint32_t h_QueryBlockTop(void) { return sys_block_top(ARG(0)); }
static uint32_t h_QueryBlockSize(void) { return sys_block_size(ARG(0)); }
static uint32_t h_Kprintf(void) { char b[600]; fmt_guest(b, sizeof b, ARG(0), 1, 0); hle_console_put(b); return 0; }
HleExp g_sysmem[] = { { 4, h_AllocSysMemory }, { 5, h_FreeSysMemory }, { 6, h_QueryMemSize }, { 7, h_QueryMaxFree }, { 8, h_QueryTotalFree }, { 9, h_QueryBlockTop }, { 10, h_QueryBlockSize }, { 14, h_Kprintf }, { 15, h_noop }, { 0, NULL } };

/* ---- LOADCORE */
static uint32_t h_lc_register(void) { return (uint32_t)lib_register(ARG(0)); }
static uint32_t h_lc_release(void) { return (uint32_t)lib_release(ARG(0)); }
static uint32_t h_lc_link(void) { return (uint32_t)link_imports(ARG(0), ARG(1), "a module"); }
static uint32_t h_lc_failure(void) { return (uint32_t)KE_ERROR; }
/* AddRebootNotifyHandler(func, priority, *stat): called with (next, delayed) when the boot sequence has run */
static struct { uint32_t fn; int prio; } g_boot_cb[8];
static int g_boot_cb_n;
static uint32_t h_lc_addboot(void) { if (g_boot_cb_n < 8) { g_boot_cb[g_boot_cb_n].fn = ARG(0); g_boot_cb[g_boot_cb_n].prio = (int)ARG(1); g_boot_cb_n++; } return 0; }
void hle_boot_callbacks(void) {
    for (int p = 0; p < 256; p++) for (int i = 0; i < g_boot_cb_n; i++) if (g_boot_cb[i].prio == p) iop_call_guest(g_boot_cb[i].fn, 0, 0, 0, 0);
    g_boot_cb_n = 0;
}
static HleExp g_loadcore[] = { { 3, h_noop }, { 4, h_noop }, { 5, h_noop }, { 6, h_lc_register }, { 7, h_lc_release }, { 8, h_lc_link }, { 9, h_noop },
    { 10, h_lc_register }, { 11, h_noop }, { 12, h_noop }, { 13, h_noop }, { 14, h_noop }, { 15, h_noop }, { 16, h_noop }, { 17, h_noop },
    { 20, h_lc_addboot }, { 21, h_noop }, { 22, h_lc_failure }, { 23, h_lc_failure }, { 24, h_noop }, { 0, NULL } };
void init_loadcore(void) { hle_lib("loadcore", 0x101, g_loadcore); }
void init_sysmem(void) { hle_lib("sysmem", 0x101, g_sysmem); }

/* ---- INTRMAN: one handler per interrupt number (0-0x19 INTC bits, 0x20-0x26 DMA channels 0-6, 0x28-0x2E channels 7-13) */
typedef struct IntrH { int used; uint32_t fn, arg; void (*cfn)(uint32_t); } IntrH;
static IntrH g_ih[64];
void intr_reset(void) { memset(g_ih, 0, sizeof g_ih); }
int intr_register(int irq, int mode, uint32_t fn, uint32_t arg, void (*cfn)(uint32_t)) {
    (void)mode;
    if (irq < 0 || irq > 0x3F) return -101;
    if (g_ih[irq].used) return KE_FOUND_HANDLER;
    g_ih[irq].used = 1; g_ih[irq].fn = fn; g_ih[irq].arg = arg; g_ih[irq].cfn = cfn;
    return 0;
}
int intr_release(int irq) {
    if (irq < 0 || irq > 0x3F || !g_ih[irq].used) return KE_NOTFOUND_HANDLER;
    g_ih[irq].used = 0;
    return 0;
}
static int dicr2_idx_of(int irq) { return irq == 0x28 ? 6 : irq - 0x29; }   /* see iop_mem.c */
int intr_enable(int irq) {
    if (irq < 0x20) { iop_io_wr(0x1F801074u, 4, iop_io_rd(0x1F801074u, 4) | (1u << irq)); return 0; }
    if (irq <= 0x26) { int ch = irq - 0x20; iop_io_wr(0x1F8010F4u, 4, (iop_io_rd(0x1F8010F4u, 4) & 0x00FFFFFFu) | (1u << (16 + ch)) | (1u << 23)); }
    else if (irq >= 0x28 && irq <= 0x2D) iop_io_wr(0x1F801574u, 4, (iop_io_rd(0x1F801574u, 4) & 0x00FFFFFFu) | (1u << (16 + dicr2_idx_of(irq))));
    else return -101;
    iop_io_wr(0x1F801074u, 4, iop_io_rd(0x1F801074u, 4) | 8);
    return 0;
}
void intr_disable(int irq) {
    if (irq < 0x20) { iop_io_wr(0x1F801074u, 4, iop_io_rd(0x1F801074u, 4) & ~(1u << irq)); return; }
    if (irq <= 0x26) iop_io_wr(0x1F8010F4u, 4, (iop_io_rd(0x1F8010F4u, 4) & 0x00FFFFFFu) & ~(1u << (16 + irq - 0x20)));
    else if (irq >= 0x28 && irq <= 0x2D) iop_io_wr(0x1F801574u, 4, (iop_io_rd(0x1F801574u, 4) & 0x00FFFFFFu) & ~(1u << (16 + dicr2_idx_of(irq))));
}
static void run_handler(int id) {
    IntrH *h = &g_ih[id];
    if (h->cfn) h->cfn(h->arg);
    else iop_call_guest(h->fn, h->arg, 0, 0, 0);
}
/* take the pending interrupts: each source is acknowledged first, then its handler runs (nested, interrupts off) */
void hle_irq(void) {
    static uint32_t warned;
    uint32_t pend = iop_intc_stat() & iop_io_rd(0x1F801074u, 4);
    for (int bit = 0; bit < 26; bit++) {
        if (!(pend & (1u << bit))) continue;
        iop_intc_ack(bit);
        if (bit == 3) {   /* DMA: per channel flags in DICR and DICR2 */
            for (int ch = 0; ch < 7; ch++) {
                uint32_t d1 = iop_io_rd(0x1F8010F4u, 4);
                if ((d1 >> (24 + ch)) & (d1 >> (16 + ch)) & 1) {
                    iop_io_wr(0x1F8010F4u, 4, (d1 & 0x00FFFFFFu) | (1u << (24 + ch)));
                    if (g_ih[0x20 + ch].used) run_handler(0x20 + ch);
                }
                uint32_t d2 = iop_io_rd(0x1F801574u, 4);
                if ((d2 >> (24 + ch)) & (d2 >> (16 + ch)) & 1) {
                    int id = ch == 6 ? 0x28 : 0x29 + ch;
                    iop_io_wr(0x1F801574u, 4, (d2 & 0x00FFFFFFu) | (1u << (24 + ch)));
                    if (g_ih[id].used) run_handler(id);
                }
            }
            continue;
        }
        if (g_ih[bit].used) run_handler(bit);
        else {
            if (!(warned & (1u << bit))) { warned |= 1u << bit; LOG("iop: interrupt %d has no handler: masked", bit); }
            iop_io_wr(0x1F801074u, 4, iop_io_rd(0x1F801074u, 4) & ~(1u << bit));
        }
    }
    thr_post();
}
static uint32_t h_RegisterIntr(void) { return (uint32_t)intr_register((int)ARG(0), (int)ARG(1), ARG(2), ARG(3), NULL); }
static uint32_t h_ReleaseIntr(void) { return (uint32_t)intr_release((int)ARG(0)); }
static uint32_t h_EnableIntr(void) { return (uint32_t)intr_enable((int)(ARG(0) & 0xFF)); }   /* the real SIF code passes 0x22B for the SIF1 channel: bits above the low byte are flags */
static uint32_t h_DisableIntr(void) { intr_disable((int)(ARG(0) & 0xFF)); if (ARG(1)) WR32(ARG(1), 0); return 0; }
static uint32_t h_CpuDisable(void) { uint32_t was = g_iop.sr & 1; g_iop.sr &= ~1u; return was ? 0u : (uint32_t)KE_CPUDI; }
static uint32_t h_CpuEnable(void) { uint32_t was = g_iop.sr & 1; g_iop.sr |= 1; return was ? 0u : (uint32_t)KE_CPUDI; }
static uint32_t h_CpuSuspend(void) {
    uint32_t was = g_iop.sr & 1;
    if (iop_in_nested()) { WR32(ARG(0), 0); return (uint32_t)KE_ILLEGAL_CONTEXT; }
    g_iop.sr &= ~1u;
    WR32(ARG(0), was);
    return was ? 0u : (uint32_t)KE_CPUDI;
}
static uint32_t h_CpuResume(void) { if (ARG(0)) g_iop.sr |= 1; return 0; }
static uint32_t h_QueryIntrContext(void) { return iop_in_nested() ? 1u : 0u; }
static uint32_t h_CpuInvokeInKmode(void) {   /* fn(a1, a2, a3) as a tail call: the callee returns to our caller */
    g_iop.pc = ARG(0); g_iop.npc = g_iop.pc + 4;
    g_iop.r[4] = g_iop.r[5]; g_iop.r[5] = g_iop.r[6]; g_iop.r[6] = g_iop.r[7];
    return HLE_NORET;
}
static HleExp g_intrman[] = { { 3, h_noop }, { 4, h_RegisterIntr }, { 5, h_ReleaseIntr }, { 6, h_EnableIntr }, { 7, h_DisableIntr }, { 8, h_CpuDisable }, { 9, h_CpuEnable },
    { 14, h_CpuInvokeInKmode }, { 15, h_noop }, { 16, h_noop }, { 17, h_CpuSuspend }, { 18, h_CpuResume }, { 23, h_QueryIntrContext }, { 24, h_noop }, { 25, h_noop },
    { 28, h_noop }, { 30, h_noop }, { 0, NULL } };
void init_intrman(void) { hle_lib("intrman", 0x102, g_intrman); }

/* ---- EXCEPMAN, SSBUSC, DMACMAN, SECRMAN */
static HleExp g_excepman[] = { { 3, h_noop }, { 4, h_noop }, { 5, h_noop }, { 6, h_noop }, { 7, h_noop }, { 8, h_noop }, { 0, NULL } };
void init_excepman(void) { hle_lib("excepman", 0x102, g_excepman); }
static uint32_t g_ssbus[32];
static uint32_t h_SetDelay(void) { uint32_t d = ARG(0) & 31; uint32_t o = g_ssbus[d]; g_ssbus[d] = ARG(1); return o; }
static uint32_t h_GetDelay(void) { return g_ssbus[ARG(0) & 31]; }
static HleExp g_ssbusc[] = { { 4, h_SetDelay }, { 5, h_GetDelay }, { 6, h_SetDelay }, { 7, h_GetDelay }, { 8, h_noop }, { 9, h_noop }, { 10, h_noop }, { 11, h_noop }, { 12, h_noop }, { 13, h_noop }, { 14, h_noop }, { 15, h_noop }, { 16, h_noop }, { 17, h_noop }, { 0, NULL } };
void init_ssbusc(void) { hle_lib("ssbusc", 0x101, g_ssbusc); memset(g_ssbus, 0, sizeof g_ssbus); }
static uint32_t dma_reg(uint32_t ch, uint32_t off) { return (ch < 7 ? 0x1F801080u + ch * 0x10 : 0x1F801500u + (ch - 7) * 0x10) + off; }
static uint32_t h_dm_set_madr(void) { iop_io_wr(dma_reg(ARG(0), 0), 4, ARG(1)); return 0; }
static uint32_t h_dm_get_madr(void) { return iop_io_rd(dma_reg(ARG(0), 0), 4); }
static uint32_t h_dm_set_bcr(void) { iop_io_wr(dma_reg(ARG(0), 4), 4, ARG(1)); return 0; }
static uint32_t h_dm_get_bcr(void) { return iop_io_rd(dma_reg(ARG(0), 4), 4); }
static uint32_t h_dm_set_chcr(void) { iop_io_wr(dma_reg(ARG(0), 8), 4, ARG(1)); return 0; }
static uint32_t h_dm_get_chcr(void) { return iop_io_rd(dma_reg(ARG(0), 8), 4); }
static uint32_t h_dm_set_tadr(void) { iop_io_wr(dma_reg(ARG(0), 12), 4, ARG(1)); return 0; }
static uint32_t h_dm_get_tadr(void) { return iop_io_rd(dma_reg(ARG(0), 12), 4); }
static uint32_t h_dm_set_dpcr(void) { iop_io_wr(0x1F8010F0u, 4, ARG(0)); return 0; }
static uint32_t h_dm_get_dpcr(void) { return iop_io_rd(0x1F8010F0u, 4); }
static uint32_t h_dm_set_dpcr2(void) { iop_io_wr(0x1F801570u, 4, ARG(0)); return 0; }
static uint32_t h_dm_get_dpcr2(void) { return iop_io_rd(0x1F801570u, 4); }
static uint32_t h_dm_set_dicr(void) { iop_io_wr(0x1F8010F4u, 4, ARG(0)); return 0; }
static uint32_t h_dm_get_dicr(void) { return iop_io_rd(0x1F8010F4u, 4); }
static uint32_t h_dm_set_dicr2(void) { iop_io_wr(0x1F801574u, 4, ARG(0)); return 0; }
static uint32_t h_dm_get_dicr2(void) { return iop_io_rd(0x1F801574u, 4); }
static uint32_t h_dm_set_slice(void) {   /* sceSetSliceDMA(ch, addr, size, count, dir): MADR, BCR = count << 16 | size words; sceStartDMA starts it */
    uint32_t ch = ARG(0);
    iop_io_wr(dma_reg(ch, 0), 4, ARG(1)); iop_io_wr(dma_reg(ch, 4), 4, ((ARG(3) & 0xFFFF) << 16) | (ARG(2) & 0xFFFF));
    iop_io_wr(dma_reg(ch, 8), 4, ARG(4) ? 1u : 0u);
    return 1;
}
static uint32_t h_dm_start(void) { uint32_t ch = ARG(0), r = iop_io_rd(dma_reg(ch, 8), 4); iop_io_wr(dma_reg(ch, 8), 4, r | 0x01000200u); return 0; }
static uint32_t h_dm_enable(void) { uint32_t ch = ARG(0); if (ch < 7) iop_io_wr(0x1F8010F0u, 4, iop_io_rd(0x1F8010F0u, 4) | (8u << (ch * 4))); else iop_io_wr(0x1F801570u, 4, iop_io_rd(0x1F801570u, 4) | (8u << ((ch - 7) * 4))); return 0; }
static uint32_t h_dm_disable(void) { uint32_t ch = ARG(0); if (ch < 7) iop_io_wr(0x1F8010F0u, 4, iop_io_rd(0x1F8010F0u, 4) & ~(8u << (ch * 4))); else iop_io_wr(0x1F801570u, 4, iop_io_rd(0x1F801570u, 4) & ~(8u << ((ch - 7) * 4))); return 0; }
static HleExp g_dmacman[] = { { 4, h_dm_set_madr }, { 5, h_dm_get_madr }, { 6, h_dm_set_bcr }, { 7, h_dm_get_bcr }, { 8, h_dm_set_chcr }, { 9, h_dm_get_chcr }, { 10, h_dm_set_tadr }, { 11, h_dm_get_tadr },
    { 14, h_dm_set_dpcr }, { 15, h_dm_get_dpcr }, { 16, h_dm_set_dpcr2 }, { 17, h_dm_get_dpcr2 }, { 20, h_dm_set_dicr }, { 21, h_dm_get_dicr }, { 22, h_dm_set_dicr2 }, { 23, h_dm_get_dicr2 },
    { 28, h_dm_set_slice }, { 32, h_dm_start }, { 33, h_noop }, { 34, h_dm_enable }, { 35, h_dm_disable }, { 0, NULL } };
void init_dmacman(void) { hle_lib("dmacman", 0x101, g_dmacman); }
/* SECRMAN: on a console it runs the MagicGate handshake with the card, which needs Sony keys. Here the
 * card is not a MagicGate card at all: SecrAuthCard (6) and SecrResetAuthCard (7) just report success, so
 * MCMAN accepts the card without any key or crypto; the handlers MCMAN registers (4, 5) are never called. */
static uint32_t h_secr_ok(void) { return 1; }
static HleExp g_secrman[] = { { 4, h_noop }, { 5, h_noop }, { 6, h_secr_ok }, { 7, h_secr_ok }, { 0, NULL } };
void init_secrman(void) { hle_lib("secrman", 0x104, g_secrman); }

/* ---- SYSCLIB: the C library over guest memory */
static uint32_t h_memcpy(void) { uint32_t d = ARG(0), s = ARG(1), n = ARG(2); uint8_t *dp = iop_ptr(d, n), *sp = iop_ptr(s, n); if (dp && sp) memmove(dp, sp, n); else for (uint32_t i = 0; i < n; i++) iop_wr(d + i, 1, iop_rd(s + i, 1)); return d; }
static uint32_t h_memset(void) { uint32_t d = ARG(0), n = ARG(2); uint8_t *dp = iop_ptr(d, n); if (dp) memset(dp, (int)ARG(1), n); else for (uint32_t i = 0; i < n; i++) iop_wr(d + i, 1, ARG(1)); return d; }
static uint32_t h_bzero(void) { uint32_t d = ARG(0), n = ARG(1); uint8_t *dp = iop_ptr(d, n); if (dp) memset(dp, 0, n); else for (uint32_t i = 0; i < n; i++) iop_wr(d + i, 1, 0); return 0; }
static uint32_t h_bcopy(void) { uint32_t s = ARG(0), d = ARG(1), n = ARG(2); uint8_t *dp = iop_ptr(d, n), *sp = iop_ptr(s, n); if (dp && sp) memmove(dp, sp, n); return 0; }
static uint32_t h_memcmp(void) { for (uint32_t i = 0; i < ARG(2); i++) { int a = (int)iop_rd(ARG(0) + i, 1), b = (int)iop_rd(ARG(1) + i, 1); if (a != b) return (uint32_t)(a - b); } return 0; }
static uint32_t h_memchr(void) { for (uint32_t i = 0; i < ARG(2); i++) if ((int)iop_rd(ARG(0) + i, 1) == (int)(ARG(1) & 0xFF)) return ARG(0) + i; return 0; }
static uint32_t slen(uint32_t s) { uint32_t n = 0; while (iop_rd(s + n, 1)) n++; return n; }
static uint32_t h_strlen(void) { return slen(ARG(0)); }
static uint32_t h_strcpy(void) { uint32_t d = ARG(0), s = ARG(1); for (uint32_t i = 0;; i++) { uint32_t c = iop_rd(s + i, 1); iop_wr(d + i, 1, c); if (!c) break; } return d; }
static uint32_t h_strncpy(void) { uint32_t d = ARG(0), s = ARG(1), n = ARG(2); int end = 0; for (uint32_t i = 0; i < n; i++) { uint32_t c = end ? 0 : iop_rd(s + i, 1); if (!c) end = 1; iop_wr(d + i, 1, c); } return d; }
static uint32_t h_strcat(void) { uint32_t d = ARG(0), s = ARG(1), e = d + slen(d); for (uint32_t i = 0;; i++) { uint32_t c = iop_rd(s + i, 1); iop_wr(e + i, 1, c); if (!c) break; } return d; }
static uint32_t h_strncat(void) { uint32_t d = ARG(0), s = ARG(1), n = ARG(2), e = d + slen(d), i = 0; for (; i < n; i++) { uint32_t c = iop_rd(s + i, 1); if (!c) break; iop_wr(e + i, 1, c); } iop_wr(e + i, 1, 0); return d; }
static uint32_t h_strcmp(void) { for (uint32_t i = 0;; i++) { int a = (int)iop_rd(ARG(0) + i, 1), b = (int)iop_rd(ARG(1) + i, 1); if (a != b) return (uint32_t)(a - b); if (!a) return 0; } }
static uint32_t h_strncmp(void) { for (uint32_t i = 0; i < ARG(2); i++) { int a = (int)iop_rd(ARG(0) + i, 1), b = (int)iop_rd(ARG(1) + i, 1); if (a != b) return (uint32_t)(a - b); if (!a) return 0; } return 0; }
static uint32_t h_strchr(void) { for (uint32_t i = 0;; i++) { int c = (int)iop_rd(ARG(0) + i, 1); if (c == (int)(ARG(1) & 0xFF)) return ARG(0) + i; if (!c) return 0; } }
static uint32_t h_strrchr(void) { uint32_t r = 0; for (uint32_t i = 0;; i++) { int c = (int)iop_rd(ARG(0) + i, 1); if (c == (int)(ARG(1) & 0xFF)) r = ARG(0) + i; if (!c) return r; } }
static uint32_t h_strstr(void) {
    uint32_t h = ARG(0), n = ARG(1), nl = slen(n);
    if (!nl) return h;
    for (uint32_t i = 0; iop_rd(h + i, 1); i++) { uint32_t k = 0; while (k < nl && iop_rd(h + i + k, 1) == iop_rd(n + k, 1)) k++; if (k == nl) return h + i; }
    return 0;
}
static uint32_t span(int accept) {
    uint32_t i = 0;
    for (;; i++) {
        int c = (int)iop_rd(ARG(0) + i, 1); if (!c) break;
        int in = 0; for (uint32_t k = 0; iop_rd(ARG(1) + k, 1); k++) if ((int)iop_rd(ARG(1) + k, 1) == c) in = 1;
        if (in != accept) break;
    }
    return i;
}
static uint32_t h_strspn(void) { return span(1); }
static uint32_t h_strcspn(void) { return span(0); }
static uint32_t h_strtol(void) {
    uint32_t s = ARG(0), i = 0; int base = (int)ARG(2), neg = 0;
    while (iop_rd(s + i, 1) == ' ' || iop_rd(s + i, 1) == '\t') i++;
    if (iop_rd(s + i, 1) == '-') { neg = 1; i++; } else if (iop_rd(s + i, 1) == '+') i++;
    if ((base == 0 || base == 16) && iop_rd(s + i, 1) == '0' && (iop_rd(s + i + 1, 1) | 0x20) == 'x') { i += 2; base = 16; }
    else if (base == 0) base = iop_rd(s + i, 1) == '0' ? 8 : 10;
    uint32_t v = 0;
    for (;; i++) {
        int c = (int)iop_rd(s + i, 1), d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'z' ? (c | 0x20) - 'a' + 10 : 99;
        if (d >= base) break;
        v = v * (uint32_t)base + (uint32_t)d;
    }
    if (ARG(1)) WR32(ARG(1), s + i);
    return neg ? (uint32_t)-(int32_t)v : v;
}
static uint32_t h_toupper(void) { uint32_t c = ARG(0); return c >= 'a' && c <= 'z' ? c - 32 : c; }
static uint32_t h_tolower(void) { uint32_t c = ARG(0); return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static void put_str(uint32_t d, const char *b, int n) { for (int i = 0; i <= n && i < 1024; i++) iop_wr(d + (uint32_t)i, 1, (uint32_t)(uint8_t)b[i]); }
static uint32_t h_sprintf(void) { char b[1024]; int n = fmt_guest(b, sizeof b, ARG(1), 2, 0); put_str(ARG(0), b, n); return (uint32_t)n; }
static uint32_t h_vsprintf(void) { char b[1024]; int n = fmt_guest(b, sizeof b, ARG(1), 0, ARG(2)); put_str(ARG(0), b, n); return (uint32_t)n; }
static uint32_t h_prnt(void) {   /* prnt(callback, context, format, va_list): the callback gets (context, character) */
    char b[1024]; int n = fmt_guest(b, sizeof b, ARG(2), 0, ARG(3));
    uint32_t cb = ARG(0), ctx = ARG(1);
    for (int i = 0; i < n && i < 1023; i++) iop_call_guest(cb, ctx, (uint32_t)(uint8_t)b[i], 0, 0);
    return (uint32_t)n;
}
static uint32_t h_setjmp(void) {   /* jmp_buf: ra, sp, gp, s0-s7, fp */
    uint32_t b = ARG(0), k = 0;
    WR32(b + k, g_iop.r[31]); k += 4; WR32(b + k, g_iop.r[29]); k += 4; WR32(b + k, g_iop.r[28]); k += 4;
    for (int i = 16; i < 24; i++) { WR32(b + k, g_iop.r[i]); k += 4; }
    WR32(b + k, g_iop.r[30]);
    return 0;
}
static uint32_t h_longjmp(void) {
    uint32_t b = ARG(0), v = ARG(1), k = 0;
    g_iop.r[31] = RD32(b + k); k += 4; g_iop.r[29] = RD32(b + k); k += 4; g_iop.r[28] = RD32(b + k); k += 4;
    for (int i = 16; i < 24; i++) { g_iop.r[i] = RD32(b + k); k += 4; }
    g_iop.r[30] = RD32(b + k);
    return v ? v : 1;
}
static uint32_t g_ctype;
static uint32_t h_ctype_table(void) {
    if (!g_ctype) {
        g_ctype = sys_kzalloc(0x120);
        for (int c = 0; c < 128; c++) {
            uint32_t f = 0;
            if (c >= 'A' && c <= 'Z') f |= 1;
            if (c >= 'a' && c <= 'z') f |= 2;
            if (c >= '0' && c <= '9') f |= 4;
            if (c == ' ' || (c >= 9 && c <= 13)) f |= 8;
            if (c < 32 || c == 127) f |= 0x20;
            if ((c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'f')) f |= 0x40;
            if (c > 32 && c < 127 && !(f & 7)) f |= 0x10;
            iop_wr(g_ctype + 1 + (uint32_t)c, 1, f);
        }
    }
    return g_ctype;
}
static uint32_t h_look_ctype(void) { uint32_t t = h_ctype_table(); return iop_rd(t + 1 + (ARG(0) & 0x7F), 1); }
static HleExp g_sysclib[] = { { 4, h_setjmp }, { 5, h_longjmp }, { 6, h_toupper }, { 7, h_tolower }, { 8, h_look_ctype }, { 9, h_ctype_table }, { 10, h_memchr }, { 11, h_memcmp }, { 12, h_memcpy }, { 13, h_memcpy },
    { 14, h_memset }, { 15, h_memcmp }, { 16, h_bcopy }, { 17, h_bzero }, { 18, h_prnt }, { 19, h_sprintf }, { 20, h_strcat }, { 21, h_strchr }, { 22, h_strcmp }, { 23, h_strcpy }, { 24, h_strcspn },
    { 25, h_strchr }, { 26, h_strrchr }, { 27, h_strlen }, { 28, h_strncat }, { 29, h_strncmp }, { 30, h_strncpy }, { 32, h_strrchr }, { 33, h_strspn }, { 34, h_strstr }, { 36, h_strtol }, { 38, h_strtol },
    { 42, h_vsprintf }, { 0, NULL } };
void init_sysclib(void) { hle_lib("sysclib", 0x101, g_sysclib); g_ctype = 0; }

/* ---- HEAPLIB: a heap is a set of sysmem blocks handed out one allocation at a time */
typedef struct Heap { uint32_t blocks[256]; int n; } Heap;
static Heap g_heap[16]; static int g_heap_used[16];
static uint32_t h_CreateHeap(void) { for (int i = 0; i < 16; i++) if (!g_heap_used[i]) { g_heap_used[i] = 1; g_heap[i].n = 0; return 0x100u + (uint32_t)i; } return 0; }
static uint32_t h_DeleteHeap(void) { uint32_t h = ARG(0) - 0x100u; if (h < 16 && g_heap_used[h]) { for (int i = 0; i < g_heap[h].n; i++) sys_free(g_heap[h].blocks[i]); g_heap_used[h] = 0; } return 0; }
static uint32_t h_AllocHeap(void) { uint32_t h = ARG(0) - 0x100u; if (h >= 16 || !g_heap_used[h] || g_heap[h].n >= 256) return 0; uint32_t a = sys_alloc(ARG(1), 0, 0); if (a) g_heap[h].blocks[g_heap[h].n++] = a; return a; }
static uint32_t h_FreeHeap(void) { uint32_t h = ARG(0) - 0x100u; if (h >= 16 || !g_heap_used[h]) return (uint32_t)-1; for (int i = 0; i < g_heap[h].n; i++) if (g_heap[h].blocks[i] == ARG(1)) { sys_free(ARG(1)); g_heap[h].blocks[i] = g_heap[h].blocks[--g_heap[h].n]; return 0; } return (uint32_t)-1; }
static uint32_t h_HeapFree(void) { return sys_total_free(); }
static HleExp g_heaplib[] = { { 4, h_CreateHeap }, { 5, h_DeleteHeap }, { 6, h_AllocHeap }, { 7, h_FreeHeap }, { 8, h_HeapFree }, { 0, NULL } };
void init_heaplib(void) { hle_lib("heaplib", 0x101, g_heaplib); memset(g_heap_used, 0, sizeof g_heap_used); }

/* ---- STDIO: the IOP console goes to the log */
static uint32_t h_printf(void) { char b[600]; int n = fmt_guest(b, sizeof b, ARG(0), 1, 0); hle_console_put(b); return (uint32_t)n; }
static uint32_t h_putchar(void) { char s[2] = { (char)ARG(0), 0 }; hle_console_put(s); return ARG(0); }
static uint32_t h_puts(void) { char b[600]; iop_cstr(ARG(0), b, sizeof b); hle_console_put(b); return 0; }
static uint32_t h_fdprintf(void) { char b[600]; int n = fmt_guest(b, sizeof b, ARG(1), 2, 0); hle_console_put(b); return (uint32_t)n; }
static uint32_t h_vfdprintf(void) { char b[600]; int n = fmt_guest(b, sizeof b, ARG(1), 0, ARG(2)); hle_console_put(b); return (uint32_t)n; }
static HleExp g_stdio[] = { { 4, h_printf }, { 5, h_noop }, { 6, h_putchar }, { 7, h_puts }, { 8, h_noop }, { 9, h_fdprintf }, { 10, h_noop }, { 11, h_putchar }, { 12, h_puts }, { 13, h_noop }, { 14, h_vfdprintf }, { 0, NULL } };
void init_stdio(void) { hle_lib("stdio", 0x101, g_stdio); }

/* ---- VBLANK */
typedef struct VbH { int used, startend, prio; uint32_t fn, arg; } VbH;
static VbH g_vbh[16];
static uint32_t h_WaitVblankStart(void) { return (uint32_t)thr_vblank_wait(1); }
static uint32_t h_WaitVblankEnd(void) { return (uint32_t)thr_vblank_wait(0); }
static uint32_t h_WaitVblank(void) { return thr_vblank_state() ? 0u : (uint32_t)thr_vblank_wait(1); }
static uint32_t h_WaitNonVblank(void) { return thr_vblank_state() ? (uint32_t)thr_vblank_wait(0) : 0u; }
static uint32_t h_RegisterVblank(void) {
    for (int i = 0; i < 16; i++) if (!g_vbh[i].used) { g_vbh[i] = (VbH){ 1, (int)ARG(0), (int)ARG(1), ARG(2), ARG(3) }; return 0; }
    return (uint32_t)KE_NO_MEMORY;
}
static uint32_t h_ReleaseVblank(void) { for (int i = 0; i < 16; i++) if (g_vbh[i].used && g_vbh[i].startend == (int)ARG(0) && g_vbh[i].fn == ARG(1)) { g_vbh[i].used = 0; return 0; } return (uint32_t)KE_NOTFOUND_HANDLER; }
static HleExp g_vblank[] = { { 3, h_noop }, { 4, h_WaitVblankStart }, { 5, h_WaitVblankEnd }, { 6, h_WaitVblank }, { 7, h_WaitNonVblank }, { 8, h_RegisterVblank }, { 9, h_ReleaseVblank }, { 0, NULL } };
void init_vblank(void) { hle_lib("vblank", 0x101, g_vblank); memset(g_vbh, 0, sizeof g_vbh); }
/* VBLANK is an interrupt like the others: with the CPU's interrupts off (SR bit 0, CpuSuspendIntr) it waits. Run in the
 * middle of such a section, the test disc's sound driver called sceSifSetDma from its VBLANK handler while a thread was
 * inside the same routine: the thread's transfer, an RPC's answer, was lost and the game waited for it forever.
 * g_vb_wait is not in save states: a state is taken at the end of a field, 22 lines (1.4 ms) after the last edge, and
 * nothing keeps the interrupts off that long (assumed). */
int g_vb_wait;
void hle_vblank(int start) {
    if (!iop_takes_irq()) { g_vb_wait |= start ? 2 : 1; return; }
    thr_vblank_wake(start);
    for (int i = 0; i < 16; i++) if (g_vbh[i].used && g_vbh[i].startend == (start ? 1 : 0)) iop_call_guest(g_vbh[i].fn, g_vbh[i].arg, 0, 0, 0);
    thr_post();
}
void hle_vblank_late(void) {
    int w = g_vb_wait;
    g_vb_wait = 0;
    if (w & 2) hle_vblank(1);
    if (w & 1) hle_vblank(0);
}

/* ---- TIMRMAN: allocates the hardware counters; modes and counts go straight to the registers */
static int g_tm_used[6];
static uint32_t tm_base(int i) { return i < 3 ? 0x1F801100u + (uint32_t)i * 0x10 : 0x1F801480u + (uint32_t)(i - 3) * 0x10; }
#define TMID(v) ((int)(v) - 1)
static uint32_t h_AllocHardTimer(void) {
    int wide = ARG(1) == 32;
    for (int i = 0; i < 6; i++) if (!g_tm_used[i] && wide == (i >= 3)) { g_tm_used[i] = 1; return (uint32_t)(i + 1); }
    return (uint32_t)KE_NO_TIMER;
}
static uint32_t h_FreeHardTimer(void) { int i = TMID(ARG(0)); if (i < 0 || i > 5 || !g_tm_used[i]) return (uint32_t)KE_ILLEGAL_TIMERID; g_tm_used[i] = 0; return 0; }
static uint32_t tm_reg(int off, int write) {
    int i = TMID(ARG(0));
    if (i < 0 || i > 5) return (uint32_t)KE_ILLEGAL_TIMERID;
    if (write) { iop_io_wr(tm_base(i) + (uint32_t)off, 4, ARG(1)); return 0; }
    return iop_io_rd(tm_base(i) + (uint32_t)off, 4);
}
static uint32_t h_SetTimerMode(void) { return tm_reg(4, 1); }
static uint32_t h_GetTimerMode(void) { return tm_reg(4, 0); }
static uint32_t h_SetTimerCounter(void) { return tm_reg(0, 1); }
static uint32_t h_GetTimerCounter(void) { return tm_reg(0, 0); }
static uint32_t h_SetTimerCompare(void) { return tm_reg(8, 1); }
static uint32_t h_GetTimerCompare(void) { return tm_reg(8, 0); }
static uint32_t h_GetIntrCode(void) { int i = TMID(ARG(0)); if (i < 0 || i > 5) return (uint32_t)KE_ILLEGAL_TIMERID; return i < 3 ? 4u + (uint32_t)i : 14u + (uint32_t)(i - 3); }
static HleExp g_timrman[] = { { 3, h_noop }, { 4, h_AllocHardTimer }, { 5, h_lc_failure }, { 6, h_FreeHardTimer }, { 7, h_SetTimerMode }, { 8, h_GetTimerMode }, { 9, h_SetTimerCounter }, { 10, h_GetTimerCounter },
    { 11, h_SetTimerCompare }, { 12, h_GetTimerCompare }, { 13, h_noop }, { 14, h_noop }, { 15, h_noop }, { 16, h_GetIntrCode }, { 17, h_GetTimerMode }, { 18, h_noop }, { 0, NULL } };
void init_timeman(void) { hle_lib("timrman", 0x101, g_timrman); memset(g_tm_used, 0, sizeof g_tm_used); }

void hle_libs_reset(void) { g_vb_wait = 0; memset(g_vbh, 0, sizeof g_vbh); memset(g_heap_used, 0, sizeof g_heap_used); memset(g_tm_used, 0, sizeof g_tm_used); }

/* save states: boot callbacks, interrupt handlers (the one C handler, SIFMAN's, stored as a flag), SSBUS delays,
 * the ctype table address, heaps, VBLANK handlers, hardware timers in use */
void iop_hle_lib_state(StIO *s) {
    if (st_loading(s)) g_vb_wait = 0;
    ST(s, g_boot_cb); ST(s, g_boot_cb_n);
    for (int i = 0; i < 64; i++) {
        IntrH *h = &g_ih[i];
        int32_t c = 0;
        if (!st_loading(s) && h->cfn) {
            if (h->cfn != sif_sif1_irq_fn()) { st_fail(s, "an IOP interrupt handler in C cannot be stored"); return; }
            c = 1;
        }
        ST(s, h->used); ST(s, h->fn); ST(s, h->arg); ST(s, c);
        if (st_loading(s)) h->cfn = c == 1 ? sif_sif1_irq_fn() : NULL;
    }
    ST(s, g_ssbus); ST(s, g_ctype); ST(s, g_heap); ST(s, g_heap_used); ST(s, g_vbh); ST(s, g_tm_used);
}
