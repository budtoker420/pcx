/* The PlayStation 2 core. It runs a homebrew ELF on the EE interpreter
 * (pcx --ps2-elf file.elf) or boots a disc image: SYSTEM.CNF names the
 * program (BOOT2 = cdrom0:\NAME;1), which is loaded from the disc into EE
 * RAM the way the HLE kernel loads an ELF file, with the video mode from
 * VMODE. There is no BIOS (docs/ps2-plan.md). This file and the rest of
 * runtime/ps2/ never include psx.h. */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "host.h"
#include "recomp.h"      /* GameInfo, g_game */
#include "ee.h"
#include "ps2_hw.h"
#include "gs_priv.h"
#include "ipu.h"
#include "gs_draw.h"
#include "ps2_state.h"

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
    /* The console reports the region of the disc (only what the console itself says: ROMVER, the OSD
     * configuration; nothing in the game is changed). The serial in the boot file's name says it: SCES/SLES
     * Europe, SCUS/SLUS North America, SCPS/SLPS/SLPM Japan (the third letter); any other prefix goes by VMODE,
     * PAL Europe and otherwise North America (assumed). */
    {
        const char *f = boot, *q;
        for (q = boot; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') f = q + 1;
        char r = *pal ? 'E' : 'A';
        if (strlen(f) >= 4) switch (toupper((unsigned char)f[2])) { case 'E': r = 'E'; break; case 'U': r = 'A'; break; case 'P': r = 'J'; break; }
        ps2_set_region(r);
        ee_kernel_osd_reset();
        LOG("boot: BOOT2 = %s, VER = %s, VMODE = %s, console region %c", boot, ver, vmode, r);
    }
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

/* Honest speed numbers. A "VBlank" is one pass of the frame loop below (1/60 or 1/50 s of
 * emulated time). A "picture" is a VBlank whose displayed image differs from the one before:
 * what the game really shows, so a game that draws at 15 pictures/s on a 60 Hz display
 * reads 15 however fast the loop turns. The times are host milliseconds per VBlank. */
static LARGE_INTEGER g_qpf;
static double g_ms_run, g_ms_present, g_ms_wait;   /* since the last status line */
static int g_vblanks;
static volatile LONG g_pictures;                    /* counted by the thread that shows them */
static uint64_t g_pic_hash;
static char g_stats_text[256];
#define FIELD_MS_N 256
static double g_field_ms[FIELD_MS_N];               /* run + present of each VBlank since the last status line, for the spread */

static uint64_t hash_picture(void) {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    const uint32_t *px;
    int n;
    for (int y = 0; (px = gs_picture_row(y, &n)) != NULL; y++) for (int i = 0; i + 1 < n; i += 2) h = (h ^ (*(const uint64_t *)(px + i))) * 0xFF51AFD7ED558CCDull, h ^= h >> 29;
    return h;
}

static double qpc_ms(LARGE_INTEGER a, LARGE_INTEGER b) { return (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)g_qpf.QuadPart; }

static int cmp_ms(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

static void ps2_title_info(char *out, int n) {
    if (g_vblanks <= 0) { out[0] = 0; return; }
    double v = g_vblanks, gb, gw, pw = host_picture_wait_ms();
    int pics = (int)InterlockedExchange(&g_pictures, 0);
    gs_thread_times(&gb, &gw);
    snprintf(out, n, "%d pictures/s", pics);         /* the counters cover about one second */
    int k = g_vblanks < FIELD_MS_N ? g_vblanks : FIELD_MS_N;
    qsort(g_field_ms, (size_t)k, sizeof g_field_ms[0], cmp_ms);
    snprintf(g_stats_text, sizeof g_stats_text, "frame %d: pictures %d / vblanks %d | per vblank (ms): run %.1f, present %.1f, wait %.1f, p95 %.1f, p99 %.1f | gs worker busy %.1f, main waited for it %.1f, for the last picture %.1f",
             g_frame_no, pics, g_vblanks, g_ms_run / v, g_ms_present / v, g_ms_wait / v,
             g_field_ms[(k - 1) * 95 / 100], g_field_ms[(k - 1) * 99 / 100], gb / v, gw / v, pw / v);
    g_vblanks = 0; g_ms_run = g_ms_present = g_ms_wait = 0;
}

static int g_substeps = 40;   /* PCX_SUBSTEPS overrides (1 = the old one pass per slice) */
#define SLICE 20000

/* n EE cycles (at most one slice) of the EE and the units beside it.
 * DMA, VU and VIF hand data to each other: a VIF1 packet waits for the VU1 program before it, a DMA chain waits
 * for room in the VIF FIFO (eight quadwords). One pass per slice let a short VU1 program cost a whole slice
 * (68 us, 10000 VU cycles) however few cycles it needed, which capped a game that starts a program per
 * mesh at one mesh per slice. The three run in sub-steps of the slice instead, each after the EE's own share:
 * with the EE running the whole slice first, a DMA it started could land up to 20000 cycles late, on top of
 * data the program had written after starting it (on the console a short copy is over in a few hundred).
 * A slice cut short (at a VBLANK edge) has the same sub-steps, the last one shorter. */
static void run_slice(int n) {
    const int sub = SLICE / g_substeps;
    for (int done = 0; done < n; done += sub) {
        int c = n - done < sub ? n - done : sub;
        ee_kernel_irq_poll(); gs_priv_irq();
        if (!g_ee.idle && !g_ee.halted) ee_run_slice(c);
        dmac_run(c); vu_run(c); vif_run(c);
    }
    timer_run(n);
    ipu_run(n); ee_kernel_run(n); iop_run(n);
}

/* run from *pos to end (EE cycles into the field) in slices, the last one cut at end */
static void run_to(int *pos, int end) {
    while (*pos < end && !g_ee.halted && !ee_kernel_ended()) {
        int n = end - *pos < SLICE ? end - *pos : SLICE;
        run_slice(n);
        *pos += n;
    }
}

/* One pass of ps2_run is one video field (ps2tek Timers, Vertical Timings): NTSC 262 lines, 240 shown (VBOFF) and 22 of
 * VBLANK (VBON); PAL 312, 286 and 26; a line is 9370 / 9436 bus cycles = 18740 / 18872 EE cycles. The field starts at
 * the line where VBLANK ends and active display begins, VBLANK starts at line 240 (286) and lasts to the field's end.
 * Interlaced (SMODE2.INT), a frame is 525 (625) lines as in the broadcast standards, so the fields alternate 263 and 262
 * (313 and 312) lines (assumed: the field that starts with CSR.FIELD = 1 is the long one, its extra line is blanking). */
static int g_field_cycles = 262 * 18740;   /* the last field's length (frame pacing) */
static int field_lines(int pal) {
    int interlaced = (int)(gs_priv_rd(0x12000020u) & 1), odd = (int)((gs_priv_rd(0x12001000u) >> 13) & 1);
    return (pal ? 312 : 262) + (interlaced && odd);
}

static void ps2_run(void) {
    { const char *e = getenv("PCX_SUBSTEPS"); if (e && atoi(e) > 0 && SLICE % atoi(e) == 0) g_substeps = atoi(e); }
    QueryPerformanceFrequency(&g_qpf);
    LARGE_INTEGER t0, t1, t2, t3;
    QueryPerformanceCounter(&t3);
    for (;;) {
        t0 = t3;
        int pal = g_gs_vmode == 3, per_line = pal ? 18872 : 18740, lines = field_lines(pal);
        int vb_start = (pal ? 286 : 240) * per_line, per_field = lines * per_line, pos = 0;
        g_field_cycles = per_field;
        /* line 0: VBLANK ends, active display begins (INTC 3, IOP INTC 11, the timers' VBLANK gate falls) */
        LOGN(3, "ps2: field of %d lines: VBLANK end at line 0, EE cycle %llu", lines, (unsigned long long)g_ee.cycles);
        gs_vblank(0); timer_vblank(0); iop_vblank(0);
        ee_kernel_vblank_end();
        run_to(&pos, vb_start);
        /* line 240 (PAL 286): VBLANK starts (INTC 2, GS VSINT and FIELD, IOP INTC 0, the gate rises) */
        LOGN(3, "ps2: VBLANK start at line %d, EE cycle %llu", pos / per_line, (unsigned long long)g_ee.cycles);
        gs_vblank(1); timer_vblank(1); iop_vblank(1);
        ee_kernel_vblank_start();
        run_to(&pos, per_field);
        if (g_ee.halted || ee_kernel_ended()) {
            LOG("ee: program ended (%s) after %llu instructions", ee_kernel_ended() ? "exit" : "stopped", (unsigned long long)g_ee.cycles);
            ee_tty_flush();
            if (host_headless()) return;
        }
        /* the end of the field's blanking: the picture of the next field is read out (pcrtc.c) */
        QueryPerformanceCounter(&t1);
        host_present();
        QueryPerformanceCounter(&t2);
        host_frame_pace();
        QueryPerformanceCounter(&t3);
        g_ms_run += qpc_ms(t0, t1); g_ms_present += qpc_ms(t1, t2); g_ms_wait += qpc_ms(t2, t3);
        g_field_ms[g_vblanks % FIELD_MS_N] = qpc_ms(t0, t2);
        g_vblanks++;
        if (host_quit_requested()) return;
    }
}

/* f's rows are read: puts the picture together. 1 when it differs from the one before */
static int picture_new(const HostFrame *f) {
    uint64_t h = hash_picture();
    int fresh = h != g_pic_hash;
    gs_present_finish(f, fresh);
    if (!fresh) return 0;
    g_pic_hash = h; InterlockedIncrement(&g_pictures);
    return 1;
}
static int picture_finish(const HostFrame *f) { gs_present_wait(); return picture_new(f); }

/* The EE goes on with the next field while the GS threads finish this one's drawing and read it out in queue order, and
 * the host's picture thread hashes and shows it. Everything that reads the result (host_state_get before g_pic_hash is
 * saved, the held presses, the next present) waits for that thread first, so it sees what it saw when all this
 * was done here (PCX_GS_THREAD=0 and the GDI output still do it here). */
static void ps2_present(HostFrame *f, int capture) {
    (void)capture;
    if (f->may_defer && gs_present_start(f)) { f->finish = picture_finish; return; }
    gs_present(f);
    if (picture_new(f)) host_picture_shown();
}

/* save states: the host's frame counter and held presses, and the hash that decides when a new picture was shown */
void ps2_core_state(StIO *s) {
    HostState h;
    if (!st_loading(s)) host_state_get(&h);
    ST(s, h); ST(s, g_pic_hash); ST(s, g_entry);
    if (st_loading(s) && !s->err) host_state_set(&h);
}

static void ps2_stats(char *out, int n) { snprintf(out, n, "%s | ee pc=%08X", g_stats_text, g_ee.pc); }
static uint32_t ps2_frame_cycles(void) { return (uint32_t)g_field_cycles; }
static void ps2_shutdown(void) { ee_tty_flush(); }

const Core ps2_core = {
    "PlayStation 2", 294912000u,
    ps2_open_file, ps2_option, NULL, ps2_boot, NULL, ps2_run,
    ps2_present, NULL, NULL, NULL, NULL, ps2_frame_cycles,
    ps2_stats, NULL, ps2_shutdown, ps2_title_info, ps2_state_save, ps2_state_load,
};