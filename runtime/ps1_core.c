/* The PlayStation 1 core: what the host (host.c) asks of a console. Boots a
 * PS-X EXE (from the disc named in SYSTEM.CNF, or given on the command line),
 * runs it on the recompiler/interpreter, and turns VRAM into the picture. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "psx.h"
#include "gpu_hw.h"

extern int g_gte_widescreen;
extern int g_gpu_scale;
extern int g_dbg_frame;
extern int g_timing_dma, g_timing_gpu, g_timing_cop;
void io_trace_frame(int);
void cdrom_debug_frame(int);

/* disc swap (F7, --disc2): cdrom.c opens and closes the shell, library.c
 * finds the other discs of the game */
int library_open_exe(const char *path, uint8_t **out, uint32_t *size);   /* library.c: bare PS-X EXE */
void bios_set_tty(const char *path);                                      /* bios.c: --tty */
void cdrom_open_shell(void);
int cdrom_close_shell(const char *path);
int cdrom_shell_is_open(void);
int library_pick_disc(const char *current, const char *extra, int show, char *out, int n);

static const char *g_disc2_arg;      /* --disc2 */
static const char *g_tty_arg;        /* --tty */
static const char *g_cd_arg;         /* --cd: a disc in the drive for a bare PS-X EXE */
static char g_disc_path[MAX_PATH];   /* image in the drive */
static int g_swap_request;           /* F7 pressed: handled between frames */
static char g_swap_to[MAX_PATH];     /* image to insert when the shell closes */
static int g_swap_close_at;          /* frame at which the shell closes again */

static uint8_t *g_exe;               /* a bare PS-X EXE from the command line */
static uint32_t g_exe_size;
static int g_want_scale;             /* [video] scale, before the hardware renderer decides */
static uint32_t g_pc, g_gp, g_taddr, g_tsize, g_saddr, g_ssize;

/* ------------------------------------------------------------- settings */
static void ps1_settings(void) {
    g_gpu_scale = host_ini_int("video", "scale", 4);
    {   /* [timing] dma: DMA transfer time and CPU stalls (mem.c); PSX_TIMING_DMA overrides */
        const char *e = getenv("PSX_TIMING_DMA");
        g_timing_dma = e && *e ? atoi(e) != 0 : host_ini_int("timing", "dma", 1) != 0;
    }
    {   /* GPU drawing-time model: [timing] gpu = 1, or PSX_TIMING_GPU=1 (gpu.c) */
        const char *e = getenv("PSX_TIMING_GPU");
        g_timing_gpu = host_ini_int("timing", "gpu", 1) != 0;
        if (e && *e) g_timing_gpu = atoi(e) != 0;
    }
    /* memory wait states (memtime.c): [timing] memory = 1, PSX_TIMING_MEMORY=1 or --timing-memory */
    g_timing_mem = host_ini_int("timing", "memory", 1) != 0;
    { const char *e = getenv("PSX_TIMING_MEMORY"); if (e && *e) g_timing_mem = *e == '1'; }
    {   /* GTE and multiply/divide timing (coptime.c): [timing] cop, PSX_TIMING_COP overrides */
        const char *e = getenv("PSX_TIMING_COP");
        g_timing_cop = e && *e ? atoi(e) != 0 : host_ini_int("timing", "cop", 1) != 0;
    }
    /* instruction cache (memtime.c): [timing] cpu, PSX_TIMING_CPU or --timing-cpu */
    g_timing_cpu = host_ini_int("timing", "cpu", 1) != 0;
    { const char *e = getenv("PSX_TIMING_CPU"); if (e && *e) g_timing_cpu = *e == '1'; }
}

static int ps1_option(int argc, char **argv, int *i) {
    const char *a = argv[*i];
    int more = *i + 1 < argc;
    if (!strcmp(a, "--timing-memory")) g_timing_mem = 1;
    else if (!strcmp(a, "--timing-cpu")) g_timing_cpu = 1;
    else if (!strcmp(a, "--scale") && more) g_gpu_scale = atoi(argv[++*i]);
    else if (!strcmp(a, "--cpi") && more) g_cpi = (uint32_t)(atof(argv[++*i]) * 256);
    else if (!strcmp(a, "--disc2") && more) g_disc2_arg = argv[++*i];
    else if (!strcmp(a, "--tty") && more) g_tty_arg = argv[++*i];
    else if (!strcmp(a, "--cd") && more) g_cd_arg = argv[++*i];
    else if (!strcmp(a, "--timing-dma")) g_timing_dma = 1;
    else if (!strcmp(a, "--timing-gpu")) g_timing_gpu = 1;
    else return 0;
    return 1;
}

static int ps1_open_file(const char *path) {
    return library_open_exe(path, &g_exe, &g_exe_size);
}

/* Older builds kept the memory card next to a per-game exe
 * (build\<id>\memcard1.mcd). Copy it to saves\<id>\ once; the old file stays. */
static void migrate_saves(void) {
    /* earlier layouts used the profile id: saves\<id>\ and build\<id>\ */
    if (!g_game->profile_id[0]) return;
    const char *dst = host_save_path("memcard1.mcd");
    if (GetFileAttributesA(dst) != INVALID_FILE_ATTRIBUTES) return;
    char old[2][MAX_PATH];
    snprintf(old[0], MAX_PATH, "%s\\saves\\%s\\memcard1.mcd", host_exe_dir(), g_game->profile_id);
    snprintf(old[1], MAX_PATH, "%s\\%s\\memcard1.mcd", host_exe_dir(), g_game->profile_id);
    for (int i = 0; i < 2; i++)
        if (GetFileAttributesA(old[i]) != INVALID_FILE_ATTRIBUTES && CopyFileA(old[i], dst, TRUE)) {
            LOG("saves: copied %s to %s", old[i], dst);
            return;
        }
}

static int ps1_boot(const char *disc_path) {
    g_want_scale = g_gpu_scale;
    if (host_want_hw()) g_gpu_scale = 1;   /* no software high-res buffer unless needed */
    if (g_exe) {
        LOG("game: %s (%s), %s", g_game_title, g_game->release, g_cd_arg ? g_cd_arg : "no disc");
        /* --cd <image>: a disc in the drive for the program to read */
        if (g_cd_arg && !cdrom_open(g_cd_arg)) host_fatal("Could not open the disc image.");
    } else {
        migrate_saves();
        LOG("game: %s (%s), disc %s", g_game_title, g_game->release, disc_path);
        if (!cdrom_open(disc_path)) host_fatal("Could not open the disc image.");
        snprintf(g_disc_path, sizeof g_disc_path, "%s", disc_path);
    }
    if (g_tty_arg) bios_set_tty(g_tty_arg);
    if (g_timing_mem) LOG("timing: memory wait states on");
    if (g_timing_cpu) LOG("timing: instruction cache on");

    cpu_init();
    sched_init();
    gte_init();
    gpu_init();
    spu_init();
    cdrom_init();
    timers_init();
    bios_init();

    /* boot executable named in SYSTEM.CNF (PS-X EXE: 2 KB header + text) */
    uint8_t *exe = g_exe;
    uint32_t size = g_exe_size;
    if (!exe && (!library_read_boot(disc_path, &exe, &size) || size < 0x800 || memcmp(exe, "PS-X EXE", 8)))
        host_fatal("The disc's boot executable could not be read.");
    uint32_t baddr, bsize;
    memcpy(&g_pc, exe + 0x10, 4);
    memcpy(&g_gp, exe + 0x14, 4);
    memcpy(&g_taddr, exe + 0x18, 4);
    memcpy(&g_tsize, exe + 0x1C, 4);
    memcpy(&baddr, exe + 0x28, 4);
    memcpy(&bsize, exe + 0x2C, 4);
    memcpy(&g_saddr, exe + 0x30, 4);
    memcpy(&g_ssize, exe + 0x34, 4);
    if (g_tsize > size - 0x800) g_tsize = size - 0x800;
    if ((g_taddr & 0x1FFFFF) + g_tsize > 0x200000) g_tsize = 0x200000 - (g_taddr & 0x1FFFFF);
    memcpy(g_ram + (g_taddr & 0x1FFFFF), exe + 0x800, g_tsize);
    /* memfill (b_addr, b_size): zeroed before the program starts */
    if (bsize && (baddr & 0x1FFFFF) + bsize <= 0x200000) memset(g_ram + (baddr & 0x1FFFFF), 0, bsize);
    free(exe);
    g_exe = NULL;
    g_game->entry = g_pc; g_game->gp = g_gp;
    g_game->text_lo = g_taddr; g_game->text_hi = g_taddr + g_tsize;
    return 1;
}

static void ps1_video_start(int d3d_ok) {
    if (d3d_ok && host_want_hw() && hw_start(g_want_scale)) {
        g_gpu_scale = hw_scale();
    } else {
        if (host_want_hw()) LOG("gpu: hardware renderer unavailable, using the software renderer");
        gpu_set_scale(g_want_scale);
    }
}

static void ps1_run(void) {
    LOG("boot: entry=%08X gp=%08X text=%08X+%X", g_pc, g_gp, g_taddr, g_tsize);
    CPU *c = &g_cpu;
    /* initial stack: the exe header's, else SYSTEM.CNF STACK, else the default */
    uint32_t sp = g_saddr ? g_saddr + g_ssize : (g_game->stack ? g_game->stack : 0x801FFFF0u);
    c->r[29] = sp;
    c->r[30] = sp;
    c->r[28] = g_gp;
    c->r[31] = MAGIC_RET;
    call_addr(c, g_pc);
    LOG("game returned from main");
}

/* ------------------------------------------------------------- picture */
static void ps1_present(HostFrame *f, int capture) {
    GpuDisplay d;
    gpu_get_display(&d);
    if (d.w > 1024) d.w = 1024;
    if (d.h > 512) d.h = 512;
    f->w = d.w; f->h = d.h;
    f->aspect = g_gte_widescreen ? 16.0 / 9.0 : 4.0 / 3.0;
    snprintf(f->info, sizeof f->info, "display %dx%d at (%d,%d) %s%s", d.w, d.h, d.x, d.y, d.enabled ? "on" : "off", d.depth24 ? " 24bit" : "");
    uint32_t *g_frame = f->px;
    if (g_gpu_hw) {
        hw_present(d.x, d.y, d.w, d.h, d.depth24, d.enabled, f->aspect);
        if (capture) hw_capture(g_frame, &f->w, &f->h);
        f->presented = 1;
        return;
    }
    if (!d.enabled) {
        memset(g_frame, 0, (size_t)d.w * d.h * 4);
    } else if (d.depth24) {
        for (int y = 0; y < d.h; y++) {
            const uint8_t *row = (const uint8_t *)&g_vram[((d.y + y) & 511) * 1024];
            for (int x = 0; x < d.w; x++) {
                int bx = (d.x * 2 + x * 3) & 2047;
                uint8_t r = row[bx], g = row[(bx + 1) & 2047], b = row[(bx + 2) & 2047];
                g_frame[y * d.w + x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            }
        }
    } else {
        /* 15-bit display: read the high-resolution buffer when upscaling */
        int sc, stride;
        const uint16_t *src = gpu_display_buffer(&sc, &stride);
        int W = d.w * sc, H = d.h * sc, X0 = d.x * sc, Y0 = d.y * sc;
        int wn = 1024 * sc, hn = 512 * sc;   /* not powers of two at 3x, 5x, 6x, 7x */
        /* the frame buffer holds 4096 x 2048: a bigger picture (640 x 480 at 8x) is
         * kept at half size, every other pixel, as hw_capture does */
        int step = W > 4096 || H > 2048 ? 2 : 1;
        W /= step; H /= step;
        f->w = W; f->h = H;
        for (int y = 0; y < H; y++) {
            const uint16_t *row = &src[(size_t)((Y0 + y * step) % hn) * stride];
            uint32_t *out = &g_frame[(size_t)y * W];
            for (int x = 0; x < W; x++) {
                uint16_t p = row[(X0 + x * step) % wn];
                uint32_t r = (p & 31) << 3, g = ((p >> 5) & 31) << 3, b = ((p >> 10) & 31) << 3;
                out[x] = (r << 16) | (g << 8) | b | (r >> 5 << 16) | (g >> 5 << 8) | (b >> 5);
            }
        }
    }
}

static void ps1_shot(int frame) {   /* the whole 1024 x 512 VRAM next to the screenshot */
    char p[64];
    static uint32_t vr[1024 * 512];
    for (int i = 0; i < 1024 * 512; i++) {
        uint16_t c = g_vram[i];
        vr[i] = ((c & 31) << 19) | (((c >> 5) & 31) << 11) | (((c >> 10) & 31) << 3);
    }
    snprintf(p, sizeof p, "vram_%05d.bmp", frame);
    host_write_bmp(host_data_path(p), vr, 1024, 512);
}

/* ----------------------------------------------------------- disc swap */
/* F7 offers the other discs of the game. The shell then stays open for
 * about a second of game time (games wait for stat bit 4) and closes with
 * the chosen disc. PSX_SWAP_TEST=frame does the same without a window
 * (testing): it inserts the --disc2 disc, or the first other disc found. */
static void disc_swap_frame(int frame) {
    static int test_at = -1;
    if (test_at < 0) { const char *e = getenv("PSX_SWAP_TEST"); test_at = e ? atoi(e) : 0; }
    int automatic = test_at && frame == test_at;
    if ((g_swap_request || automatic) && !cdrom_shell_is_open()) {
        char next[MAX_PATH];
        if (!automatic) host_leave_fullscreen();
        host_clear_keys();
        if (library_pick_disc(g_disc_path, g_disc2_arg, !automatic, next, sizeof next)) {
            snprintf(g_swap_to, sizeof g_swap_to, "%s", next);
            cdrom_open_shell();
            g_swap_close_at = frame + 60;
            LOG("disc swap: shell open, inserting %s", g_swap_to);
        } else LOG("disc swap: no other disc chosen");
    }
    g_swap_request = 0;
    if (g_swap_close_at && frame >= g_swap_close_at) {
        g_swap_close_at = 0;
        if (cdrom_close_shell(g_swap_to)) snprintf(g_disc_path, sizeof g_disc_path, "%s", g_swap_to);
        else if (cdrom_close_shell(g_disc_path)) {
            char msg[MAX_PATH + 64];
            snprintf(msg, sizeof msg, "Could not open the disc image\n%s\n\nThe previous disc was put back.", g_swap_to);
            host_message_box(msg);
        }
    }
}

static void ps1_post_present(int frame) { io_trace_frame(frame); }

static void ps1_frame_done(int frame) {
    g_dbg_frame = frame;
    cdrom_debug_frame(frame);
    disc_swap_frame(frame);
    {   /* PSX_DUMP_RAM=N: write main RAM to ram_N.bin at frame N (debugging) */
        static int dump_at = -1;
        if (dump_at < 0) { const char *e = getenv("PSX_DUMP_RAM"); dump_at = e ? atoi(e) : 0; }
        if (dump_at && frame == dump_at) {
            char p[64]; snprintf(p, sizeof p, "ram_%05d.bin", frame);
            FILE *f = fopen(host_data_path(p), "wb");
            if (f) { fwrite(g_ram, 1, sizeof g_ram, f); fclose(f); }
        }
    }
}

static int ps1_hotkey(int vk, int repeat) {
    if (vk == VK_F9) { g_gte_widescreen ^= 1; return 1; }
    if (vk == VK_F7) { if (!repeat) g_swap_request = 1; return 1; }
    if (vk == VK_F8) {
        int top = g_gpu_hw ? 8 : 4;   /* 1x, 2x, 4x (, 8x) */
        int ns = g_gpu_scale >= top ? 1 : g_gpu_scale * 2;
        gpu_set_scale(ns);
        host_ini_set_int("video", "scale", g_gpu_scale);
        return 1;
    }
    return 0;
}

static uint32_t ps1_frame_cycles(void) { return video_frame_cycles(); }

const Core ps1_core = {
    "PlayStation", CPU_HZ,
    ps1_open_file, ps1_option, ps1_settings, ps1_boot, ps1_video_start, ps1_run,
    ps1_present, ps1_post_present, ps1_frame_done, ps1_shot, ps1_hotkey, ps1_frame_cycles,
    overlay_stats, cpu_crash_report, NULL,
};
