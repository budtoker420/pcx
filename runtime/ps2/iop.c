/* The I/O processor: the run loop that ties the CPU, the devices, SIF and
 * the HLE kernel together, and the reset paths (power-on and the EE's
 * SifIopReset). Contract in ps2_hw.h. Written from public documentation only
 * (see iop_cpu.c, iop_mem.c, iop_hle.c). */
#include "iop_hle.h"
#include "ee.h"
#include "ps2_state.h"

static int g_acc;
static int g_reset_pending;
static char g_reset_img[260];

void iop_reset(void) {
    iop_boot_begin("");
    g_acc = 0; g_reset_pending = 0;
}

/* the EE asked for a reboot with "rom0:UDNL <image path>" (the UDNL module reads the image from the disc) */
void iop_reset_request(const char *arg) {
    const char *sp = strchr(arg, ' ');
    g_reset_img[0] = 0;
    if (sp) {
        while (*sp == ' ') sp++;
        if (strncmp(sp, "rom0:", 5)) { strncpy(g_reset_img, sp, sizeof g_reset_img - 1); g_reset_img[sizeof g_reset_img - 1] = 0; }
    }
    g_reset_pending = 1;
}

void hle_exception(int code, uint32_t badva) {
    static int n;
    if (n++ < 20) LOG("iop: CPU exception %d at %08X (address %08X, ra %08X, sp %08X): the thread ends", code, g_iop.pc, badva, g_iop.r[31], g_iop.r[29]);
    thr_kill_current();
}

void iop_run(int ee_cycles) {
    g_acc += ee_cycles;
    int n = g_acc / 8;
    g_acc %= 8;
    ee_sif_tick();
    if (g_reset_pending) { g_reset_pending = 0; iop_boot_begin(g_reset_img); }
    while (n > 0) {
        int chunk = n < 32 ? n : 32;
        iop_dev_run(chunk);
        sif_hle_poll();
        hle_tick();
        if (iop_irq_line() && ((g_iop.sr & 1) || g_iop.idle) && (g_iop.idle || g_iop.npc == g_iop.pc + 4)) hle_irq();
        if (g_iop.idle) { g_iop.cycles += (uint64_t)chunk; n -= chunk; continue; }
        uint64_t c0 = g_iop.cycles;
        for (int i = 0; i < chunk && !g_iop.idle; i++) iop_step();
        for (int i = 0; i < 4 && !g_iop.idle && g_iop.npc != g_iop.pc + 4; i++) iop_step();   /* finish a branch's delay slot before anything else touches the context */
        if (g_iop.cycles - c0 < (uint64_t)chunk) g_iop.cycles = c0 + (uint64_t)chunk;
        n -= chunk;
    }
}

/* save states: the run loop's cycle remainder and a pending reboot */
void iop_state(StIO *s) {
    ST(s, g_acc); ST(s, g_reset_pending); ST(s, g_reset_img);
}
