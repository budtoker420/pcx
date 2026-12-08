/* The PlayStation 2 core. It runs a homebrew ELF on the EE interpreter
 * (pcx --ps2-elf file.elf) or boots a disc image: SYSTEM.CNF names the
 * program (BOOT2 = cdrom0:\NAME;1), which is loaded from the disc into EE
 * RAM the way the HLE kernel loads an ELF file, with the video mode from
 * VMODE. There is no BIOS (docs/ps2-plan.md). This file and the rest of
 * runtime/ps2/ never include psx.h. */
#include <stdlib.h>
#include <string.h>
#include "host.h"
#include "recomp.h"      /* GameInfo, g_game */
#include "ee.h"
#include "ps2_hw.h"
#include "gs_priv.h"
#include "ipu.h"

static const char *g_elf;
static GameInfo g_elf_game;
static uint32_t g_entry;

const char *host_tty_path(void);   /* host.c: the --tty argument */

static int is_elf_file(const char *path) {
    FILE *f = fopen(path, "rb");
    unsigned char h[4] = { 0 };
    if (!f) return 0;
    size_t n = fread(h, 1, 4, f);
    fclose(f);
    return n == 4 && !memcmp(h, "\x7F" "ELF", 4);
}

static int ps2_option(int argc, char **argv, int *i) {
    if (!strcmp(argv[*i], "--ps2-elf") && *i + 1 < argc) { g_elf = argv[++*i]; return 1; }
    return 0;
}

static int ps2_open_file(const char *path) {
    if (!g_elf && path && *path && is_elf_file(path)) g_elf = path;
    if (!g_elf) return 0;
    memset(&g_elf_game, 0, sizeof g_elf_game);
    g_elf_game.platform = PLATFORM_PS2;
    snprintf(g_elf_game.serial, sizeof g_elf_game.serial, "PS2-ELF");
    const char *b = strrchr(g_elf, '\\'), *b2 = strrchr(g_elf, '/');
    if (b2 > b) b = b2;
    snprintf(g_elf_game.title, sizeof g_elf_game.title, "%s", b ? b + 1 : g_elf);
    snprintf(g_elf_game.release, sizeof g_elf_game.release, "ELF");
    g_game = &g_elf_game;
    return 1;
}

/* the value after "KEY =" in a SYSTEM.CNF line, trimmed (empty if there is none) */
static void cnf_value(const char *cnf, const char *key, char *out, int n) {
    const char *p = cnf;
    out[0] = 0;
    for (; (p = strstr(p, key)) != NULL; p += strlen(key)) {
        if (p != cnf && p[-1] != '\n' && p[-1] != '\r') continue;      /* the key starts a line */
        const char *q = p + strlen(key);
        while (*q == ' ' || *q == '\t') q++;
        if (*q != '=') continue;
        q++;
        while (*q == ' ' || *q == '\t') q++;
        int i = 0;
        while (q[i] && q[i] != '\r' && q[i] != '\n' && i < n - 1) { out[i] = q[i]; i++; }
        while (i > 0 && (out[i - 1] == ' ' || out[i - 1] == '\t')) i--;
        out[i] = 0;
        return;
    }
}

/* Boot the disc: SYSTEM.CNF, then the BOOT2 program into EE RAM. Returns its entry point, 0 after
 * reporting why not. */
static uint32_t boot_disc(int *pal) {
    uint32_t lsn, size;
    char boot[256] = "", ver[32] = "", vmode[32] = "";
    if (ps2_disc_find("SYSTEM.CNF", &lsn, &size) && size > 0 && size < 4096) {
        uint8_t *cnf = calloc(1, size + 2048);
        if (cnf && ps2_disc_read(lsn, (int)((size + 2047) / 2048), cnf)) {
            cnf[size] = 0;
            cnf_value((char *)cnf, "BOOT2", boot, sizeof boot);
            cnf_value((char *)cnf, "VER", ver, sizeof ver);
            cnf_value((char *)cnf, "VMODE", vmode, sizeof vmode);
        }
        free(cnf);
    }
    if (!boot[0]) { host_fatal("This disc has no SYSTEM.CNF with a BOOT2 line."); return 0; }
    *pal = !_stricmp(vmode, "PAL");
    LOG("boot: BOOT2 = %s, VER = %s, VMODE = %s", boot, ver, vmode);
    if (!ps2_disc_find(boot, &lsn, &size) || size < 52 || size > (32u << 20)) { host_fatal("The boot program was not found on the disc."); return 0; }
    uint8_t *elf = malloc((size + 2047) / 2048 * 2048);
    if (!elf || !ps2_disc_read(lsn, (int)((size + 2047) / 2048), elf)) { free(elf); host_fatal("The boot program could not be read from the disc."); return 0; }
    uint32_t entry = ee_kernel_load_elf_mem(elf, size);
    free(elf);
    if (!entry) host_fatal("The boot program is not a PlayStation 2 program.");
    /* argv[0] is the path as SYSTEM.CNF gives it */
    ee_kernel_set_args(boot);
    return entry;
}

static int ps2_boot(const char *disc_path) {
    if (!g_elf && !(disc_path && *disc_path)) {
        host_fatal("PlayStation 2 games are not supported yet.");
        return 0;
    }
    ee_mem_init();
    int pal = 0;
    if (g_elf) {   /* homebrew: no disc */
        dmac_reset(); timer_reset(); gif_reset(); gs_priv_reset(); gs_reset(); vu_reset(); vif_reset(); ipu_reset(); cdvd_reset(); spu2_reset(); iop_reset();
        ee_cpu_reset(0);
        ee_kernel_init();
        g_entry = ee_kernel_load_elf(g_elf);
        if (!g_entry) host_fatal("Could not load the ELF.");
    } else {
        /* the disc is opened first so the drive starts with it; the console's video mode is set before the program runs */
        if (!ps2_disc_open(disc_path)) { host_fatal("The disc image could not be opened."); return 0; }
        dmac_reset(); timer_reset(); gif_reset(); gs_priv_reset(); gs_reset(); vu_reset(); vif_reset(); ipu_reset(); cdvd_reset(); spu2_reset(); iop_reset();
        ee_cpu_reset(0);
        ee_kernel_init();
        g_entry = boot_disc(&pal);
        if (!g_entry) return 0;
        gs_set_crt(1, pal ? 3 : 2, 0);
    }
    ee_set_pc(g_entry);
    g_ee.r[29].d[0] = 0x01FFFF00u;   /* provisional stack until SetupThread */
    ee_tty_open(host_tty_path());
    LOG("ee: entry %08X", g_entry);
    return 1;
}

static void ps2_run(void) {
    const int slice = 20000;
    for (;;) {
        int per_frame = g_gs_vmode == 3 ? 5898240 : 4915200;   /* 294.912 MHz / 50 (PAL) or / 60 */
        /* VBLANK ends at the start of the frame and starts at its end (the blanking length is approximate) */
        gs_vblank(0); timer_vblank(0); iop_vblank(0);
        for (int done = 0; done < per_frame && !g_ee.halted && !ee_kernel_ended(); done += slice) {
            if (!g_ee.idle) ee_run_slice(slice);
            dmac_run(slice); timer_run(slice); vu_run(slice); vif_run(slice); ipu_run(slice); ee_kernel_run(slice); iop_run(slice);
        }
        if (g_ee.halted || ee_kernel_ended()) {
            LOG("ee: program ended (%s) after %llu instructions", ee_kernel_ended() ? "exit" : "stopped", (unsigned long long)g_ee.cycles);
            ee_tty_flush();
            if (host_headless()) return;
        }
        gs_vblank(1); timer_vblank(1); iop_vblank(1);
        ee_kernel_vblank();
        host_present();
        host_frame_pace();
        if (host_quit_requested()) return;
    }
}

static void ps2_present(HostFrame *f, int capture) {
    (void)capture;
    gs_present(f);
}

static void ps2_stats(char *out, int n) { snprintf(out, n, "ee pc=%08X", g_ee.pc); }
static uint32_t ps2_frame_cycles(void) { return 294912000u / (g_gs_vmode == 3 ? 50 : 60); }
static void ps2_shutdown(void) { ee_tty_flush(); }

const Core ps2_core = {
    "PlayStation 2", 294912000u,
    ps2_open_file, ps2_option, NULL, ps2_boot, NULL, ps2_run,
    ps2_present, NULL, NULL, NULL, NULL, ps2_frame_cycles,
    ps2_stats, NULL, ps2_shutdown,
};