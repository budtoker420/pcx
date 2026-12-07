/* The PlayStation 2 core. For now it runs a homebrew ELF on the EE
 * interpreter (pcx --ps2-elf file.elf) with the HLE kernel and prints the
 * program's text output; there is no GS yet, so the picture is black.
 * Booting discs comes in later rounds (docs/ps2-plan.md). This file and the
 * rest of runtime/ps2/ never include psx.h. */
#include <stdlib.h>
#include <string.h>
#include "host.h"
#include "recomp.h"      /* GameInfo, g_game */
#include "ee.h"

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

static int ps2_boot(const char *disc_path) {
    (void)disc_path;
    if (!g_elf) {
        host_fatal("PlayStation 2 games are not supported yet.");
        return 0;
    }
    ee_mem_init();
    ee_cpu_reset(0);
    ee_kernel_init();
    g_entry = ee_kernel_load_elf(g_elf);
    if (!g_entry) host_fatal("Could not load the ELF.");
    ee_set_pc(g_entry);
    g_ee.r[29].d[0] = 0x01FFFF00u;   /* provisional stack until SetupThread */
    ee_tty_open(host_tty_path());
    LOG("ee: entry %08X", g_entry);
    return 1;
}

static void ps2_run(void) {
    const int slice = 20000, per_frame = 4915200;   /* 294.912 MHz / 60 */
    for (;;) {
        for (int done = 0; done < per_frame && !g_ee.halted && !g_ee.idle && !ee_kernel_ended(); done += slice) ee_run_slice(slice);
        if (g_ee.halted || ee_kernel_ended()) {
            LOG("ee: program ended (%s) after %llu instructions", ee_kernel_ended() ? "exit" : "stopped", (unsigned long long)g_ee.cycles);
            ee_tty_flush();
            if (host_headless()) return;
        }
        ee_kernel_vblank();
        host_present();
        host_frame_pace();
        if (host_quit_requested()) return;
    }
}

static void ps2_present(HostFrame *f, int capture) {
    (void)capture;
    f->w = 640; f->h = 448; f->aspect = 4.0 / 3.0;
    memset(f->px, 0, (size_t)f->w * f->h * 4);
    snprintf(f->info, sizeof f->info, "no GS yet");
}

static void ps2_stats(char *out, int n) { snprintf(out, n, "ee pc=%08X", g_ee.pc); }
static uint32_t ps2_frame_cycles(void) { return 294912000u / 60; }
static void ps2_shutdown(void) { ee_tty_flush(); }

const Core ps2_core = {
    "PlayStation 2", 294912000u,
    ps2_open_file, ps2_option, NULL, ps2_boot, NULL, ps2_run,
    ps2_present, NULL, NULL, NULL, NULL, ps2_frame_cycles,
    ps2_stats, NULL, ps2_shutdown,
};