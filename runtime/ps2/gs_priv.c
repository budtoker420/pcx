/* GS privileged registers (0x12000000-0x12001FFF): PMODE, SMODE1/2, DISPFB,
 * DISPLAY, BGCOLOR, CSR, IMR, BUSDIR, SIGLBLID and the others; the SIGNAL /
 * FINISH / LABEL events the drawing side reports; the VSINT flag and the GS
 * interrupt. The PCRTC read-out is in pcrtc.c.
 *
 * Sources: ps2tek (psi-rockin.github.io/ps2tek) for the register map and
 * SetGsCrt; ps2sdk gs_privileged.h / gs_registers.h (AFL 2.0) for the bit
 * layouts; the ps2autotests gs/signal and gs/label programs for what the
 * real console does with SIGNAL and LABEL. See docs/SOURCES.md.
 *
 * The GS interrupt sets INTC bit 0 at once and its handlers run at the start
 * of the next sub-step of the EE loop (gs_priv_irq): SIGNAL and FINISH when
 * the GIF hands the register over (drawing takes no emulated time, so FINISH's
 * drawing is complete then), HSINT once per scanline as the EE timers count
 * them (gs_priv_hsync), VSINT at the VBLANK start (gs_vblank). EDWINT is
 * never raised. */
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"
#include "gs_priv.h"
#include "ps2_state.h"

#define R_CSR 0x1000
#define R_IMR 0x1010
#define R_BUSDIR 0x1040
#define R_SIGLBLID 0x1080

static uint64_t g_priv[0x2000 >> 3];    /* 0x12000000-0x12001FFF */
static uint32_t g_csr;                  /* bits 0-4: SIGNAL FINISH HSINT VSINT EDWINT (write 1 to clear) */
static uint32_t g_imr = 0x7F00;
static int g_field;                     /* CSR.FIELD */
static int g_irq_pending;               /* the GS interrupt is raised in INTC; its handlers have not run yet */
static int g_sig_stall;                 /* a SIGNAL arrived while CSR.SIGNAL was set */
static uint64_t g_sig_val;
int g_gs_vmode = 2;                     /* SetGsCrt mode: 2 NTSC, 3 PAL, ... (pcrtc.c reads it) */

void gs_priv_reset(void) {
    memset(g_priv, 0, sizeof g_priv);
    g_csr = 0; g_imr = 0x7F00; g_field = 0; g_irq_pending = 0; g_sig_stall = 0; g_sig_val = 0;
    g_gs_vmode = 2;
    g_priv[0] = 0;
}

int gs_priv_stalled(void) { return g_sig_stall; }

static void set_flag(int bit) {
    g_csr |= 1u << bit;
    if (!(g_imr >> (8 + bit) & 1)) { ee_intc_raise(1u); g_irq_pending = 1; }
}

static void deliver_irq(void) {
    if (!g_irq_pending) return;
    g_irq_pending = 0;
    ee_kernel_intc_irq(0);
}
void gs_priv_irq(void) { deliver_irq(); }
void gs_priv_hsync(void) { set_flag(2); }

static void signal_apply(uint64_t v) {
    uint32_t id = (uint32_t)v, msk = (uint32_t)(v >> 32);
    uint64_t *s = &g_priv[R_SIGLBLID >> 3];
    *s = (*s & 0xFFFFFFFF00000000ull) | ((id & msk) | ((uint32_t)*s & ~msk));
    set_flag(0);
}

void gs_priv_event(int reg, uint64_t v) {
    uint64_t *s = &g_priv[R_SIGLBLID >> 3];
    switch (reg) {
    case 0x60:                                   /* SIGNAL: SIGID under IDMSK; a second one waits until CSR.SIGNAL is cleared */
        if (g_csr & 1) { g_sig_stall = 1; g_sig_val = v; }
        else signal_apply(v);
        break;
    case 0x61: set_flag(1); break;               /* FINISH */
    case 0x62: {                                 /* LABEL: LBLID under IDMSK */
        uint32_t id = (uint32_t)v, msk = (uint32_t)(v >> 32), old = (uint32_t)(*s >> 32);
        *s = (*s & 0xFFFFFFFFull) | ((uint64_t)((id & msk) | (old & ~msk)) << 32);
        break;
    }
    }
}

uint64_t gs_priv_rd(uint32_t pa) {
    uint32_t o = pa & 0x1FF8;
    switch (o) {
    case R_CSR: return (uint64_t)((g_csr & 0x1F) | ((uint32_t)g_field << 13) | (1u << 14) | (0x1Bu << 16) | (0x55u << 24));
    case R_IMR: return g_imr;
    }
    return g_priv[o >> 3];
}

void gs_priv_wr(uint32_t pa, uint64_t v) {
    uint32_t o = pa & 0x1FF8;
    switch (o) {
    case R_CSR:
        if (v & 0x200) {                         /* RESET: the GS and its flags */
            g_csr = 0; g_imr = 0x7F00; g_sig_stall = 0; g_irq_pending = 0;
            gif_resume();
            return;
        }
        g_csr &= ~((uint32_t)v & 0x1F);
        if (g_sig_stall && !(g_csr & 1)) {       /* the waiting SIGNAL goes through and the GIF carries on */
            g_sig_stall = 0;
            signal_apply(g_sig_val);
            gif_resume();
        }
        return;
    case R_IMR: {
        uint32_t old = g_imr;
        g_imr = (uint32_t)v & 0x7F00;
        for (int b = 0; b < 5; b++)              /* a flag already set and now unmasked raises the interrupt */
            if ((old >> (8 + b) & 1) && !(g_imr >> (8 + b) & 1) && (g_csr >> b & 1)) { ee_intc_raise(1u); g_irq_pending = 1; }
        return;
    }
    case R_BUSDIR: gs_priv_busdir((int)(v & 1)); break;
    }
    g_priv[o >> 3] = v;
}

void gs_vblank(int start) {
    if (start) {
        g_field ^= 1;
        set_flag(3);                             /* VSINT */
    }
    deliver_irq();
}

/* SetGsCrt(interlaced, mode, frame): the PCRTC's video mode and interlace setup */
void gs_set_crt(int interlaced, int mode, int frame) {
    uint64_t *smode2 = &g_priv[0x20 >> 3], *pmode = &g_priv[0];
    *smode2 = (*smode2 & ~3ull) | (interlaced ? 1u : 0u) | (frame ? 2u : 0u);
    *pmode = (*pmode & ~(7ull << 2)) | (1ull << 2);   /* CRTMD = 1 */
    g_gs_vmode = mode ? mode : 2;
}

/* save states */
void gs_priv_state(StIO *s) {
    ST(s, g_priv); ST(s, g_csr); ST(s, g_imr); ST(s, g_field); ST(s, g_irq_pending); ST(s, g_sig_stall); ST(s, g_sig_val);
    ST(s, g_gs_vmode);
}
