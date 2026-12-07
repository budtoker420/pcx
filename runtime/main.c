/* Windows host: window, presentation, input, audio, pacing and boot. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <xinput.h>
#include "psx.h"
#include "version.h"
#include "gpu_hw.h"

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

/* On hybrid-GPU laptops, ask the driver for the discrete GPU (NVIDIA Optimus,
 * AMD PowerXpress); otherwise the default adapter can be the integrated one. */
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;

extern int g_gte_widescreen;
static int g_d3d;                 /* D3D11 window output active (else GDI) */
static int g_want_hw = 1;         /* [video] renderer = hardware | software */
static char g_adapter[128] = "auto";   /* [video] adapter = auto | warp | <index> | <name part> */

static HWND g_hwnd;
static int g_quit;
static char g_exe_dir[MAX_PATH];
static uint32_t *g_frame;   /* 1024x512 max */
static int g_fw = 320, g_fh = 240;
static int g_fullscreen;
static WINDOWPLACEMENT g_wp = { sizeof g_wp };
static int g_fast_forward, g_turbo;
static int g_keys[256];

/* disc swap (F7, --disc2): cdrom.c opens and closes the shell, library.c
 * finds the other discs of the game */
int library_open_exe(const char *path, uint8_t **out, uint32_t *size);   /* library.c: bare PS-X EXE */
void bios_set_tty(const char *path);                                      /* bios.c: --tty */
void cdrom_open_shell(void);
int cdrom_close_shell(const char *path);
int cdrom_shell_is_open(void);
int library_pick_disc(const char *current, const char *extra, int show, char *out, int n);
static char g_disc_path[MAX_PATH];   /* image in the drive */
static const char *g_disc2_arg;      /* --disc2 */
static int g_swap_request;           /* F7 pressed: handled between frames */
static char g_swap_to[MAX_PATH];     /* image to insert when the shell closes */
static int g_swap_close_at;          /* frame at which the shell closes again */
static void disc_swap_frame(void);
static void toggle_fullscreen(void);

const char *host_data_path(const char *name) {
    static char buf[4][MAX_PATH];
    static int idx;
    char *b = buf[idx++ & 3];
    /* per-title working files (log, screenshots, debug output) go to
     * <exe dir>\logs\<serial>\ */
    if (g_game) {
        char dir[MAX_PATH];
        snprintf(dir, MAX_PATH, "%s\\logs", g_exe_dir);
        CreateDirectoryA(dir, NULL);
        snprintf(dir, MAX_PATH, "%s\\logs\\%s", g_exe_dir, g_game_id);
        CreateDirectoryA(dir, NULL);
        snprintf(b, MAX_PATH, "%s\\%s", dir, name);
    } else {
        snprintf(b, MAX_PATH, "%s\\%s", g_exe_dir, name);
    }
    return b;
}
const char *host_data_file(const char *ext) {
    char name[96];
    snprintf(name, sizeof name, "%s%s", g_game ? g_game_id : "pcx", ext);
    return host_data_path(name);
}
/* <exe dir>\saves\<game id>\name: memory cards, one set per title */
const char *host_save_path(const char *name) {
    static char b[MAX_PATH];
    char dir[MAX_PATH];
    snprintf(dir, MAX_PATH, "%s\\saves", g_exe_dir);
    CreateDirectoryA(dir, NULL);
    snprintf(dir, MAX_PATH, "%s\\saves\\%s", g_exe_dir, g_game_id);
    CreateDirectoryA(dir, NULL);
    snprintf(b, MAX_PATH, "%s\\%s", dir, name);
    return b;
}
/* the global settings file, <exe dir>\pcx.ini */
const char *host_ini_path(void) {
    static char b[MAX_PATH];
    static int checked;
    snprintf(b, MAX_PATH, "%s\\pcx.ini", g_exe_dir);
    if (!checked) {   /* the project was called PS1 Recomp: keep its settings */
        char old[MAX_PATH];
        snprintf(old, MAX_PATH, "%s\\ps1recomp.ini", g_exe_dir);
        checked = 1;
        if (GetFileAttributesA(b) == INVALID_FILE_ATTRIBUTES && GetFileAttributesA(old) != INVALID_FILE_ATTRIBUTES)
            MoveFileA(old, b);
    }
    return b;
}
const char *host_exe_dir(void) { return g_exe_dir; }

int host_quit_requested(void) { return g_quit; }

/* ------------------------------------------------------------- window */
static void toggle_fullscreen(void) {
    DWORD style = GetWindowLong(g_hwnd, GWL_STYLE);
    if (!g_fullscreen) {
        MONITORINFO mi = { sizeof mi };
        if (GetWindowPlacement(g_hwnd, &g_wp) && GetMonitorInfo(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLong(g_hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(g_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        }
        g_fullscreen = 1;
    } else {
        SetWindowLong(g_hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g_hwnd, &g_wp);
        SetWindowPos(g_hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_fullscreen = 0;
    }
}

static void paint(HDC dc) {
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
    double aspect = g_gte_widescreen ? 16.0 / 9.0 : 4.0 / 3.0;
    int w = cw, h = (int)(cw / aspect);
    if (h > ch) { h = ch; w = (int)(ch * aspect); }
    int x = (cw - w) / 2, y = (ch - h) / 2;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = g_fw;
    bi.bmiHeader.biHeight = -g_fh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RECT bars[4] = { { 0, 0, cw, y }, { 0, y + h, cw, ch }, { 0, y, x, y + h }, { x + w, y, cw, y + h } };
    for (int i = 0; i < 4; i++) FillRect(dc, &bars[i], black);
    if (g_fw > w || g_fh > h) { SetStretchBltMode(dc, HALFTONE); SetBrushOrgEx(dc, 0, 0, NULL); }
    else SetStretchBltMode(dc, COLORONCOLOR);
    StretchDIBits(dc, x, y, w, h, 0, 0, g_fw, g_fh, g_frame, &bi, DIB_RGB_COLORS, SRCCOPY);
}

/* settings persisted in <game id>.ini next to the executable */
static void save_settings(void) {
    extern int g_gpu_scale;
    char v[16];
    snprintf(v, sizeof v, "%d", g_gpu_scale);
    WritePrivateProfileStringA("video", "scale", v, host_ini_path());
}
static void load_settings(void) {
    extern int g_gpu_scale;
    char r[32];
    g_gpu_scale = GetPrivateProfileIntA("video", "scale", 4, host_ini_path());
    GetPrivateProfileStringA("video", "renderer", "hardware", r, sizeof r, host_ini_path());
    g_want_hw = _stricmp(r, "software") != 0;
    GetPrivateProfileStringA("video", "adapter", "auto", g_adapter, sizeof g_adapter, host_ini_path());
    {   /* [timing] dma: DMA transfer time and CPU stalls (mem.c); PSX_TIMING_DMA overrides */
        extern int g_timing_dma;
        const char *e = getenv("PSX_TIMING_DMA");
        g_timing_dma = e && *e ? atoi(e) != 0 : GetPrivateProfileIntA("timing", "dma", 1, host_ini_path()) != 0;
    }
    {   /* GPU drawing-time model: [timing] gpu = 1, or PSX_TIMING_GPU=1 (gpu.c) */
        extern int g_timing_gpu;
        const char *e = getenv("PSX_TIMING_GPU");
        g_timing_gpu = GetPrivateProfileIntA("timing", "gpu", 1, host_ini_path()) != 0;
        if (e && *e) g_timing_gpu = atoi(e) != 0;
    }
    /* memory wait states (memtime.c): [timing] memory = 1, PSX_TIMING_MEMORY=1 or --timing-memory */
    g_timing_mem = GetPrivateProfileIntA("timing", "memory", 1, host_ini_path()) != 0;
    { const char *e = getenv("PSX_TIMING_MEMORY"); if (e && *e) g_timing_mem = *e == '1'; }
    {   /* GTE and multiply/divide timing (coptime.c): [timing] cop, PSX_TIMING_COP overrides */
        extern int g_timing_cop;
        const char *e = getenv("PSX_TIMING_COP");
        g_timing_cop = e && *e ? atoi(e) != 0 : GetPrivateProfileIntA("timing", "cop", 1, host_ini_path()) != 0;
    }
    /* instruction cache (memtime.c): [timing] cpu, PSX_TIMING_CPU or --timing-cpu */
    g_timing_cpu = GetPrivateProfileIntA("timing", "cpu", 1, host_ini_path()) != 0;
    { const char *e = getenv("PSX_TIMING_CPU"); if (e && *e) g_timing_cpu = *e == '1'; }
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_CLOSE: g_quit = 1; return 0;
    case WM_DESTROY: g_quit = 1; PostQuitMessage(0); return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (wp == VK_F11 || (wp == VK_RETURN && (lp & (1 << 29)))) { toggle_fullscreen(); return 0; }
        if (wp == VK_ESCAPE && g_fullscreen) { toggle_fullscreen(); return 0; }
        if (wp == VK_F9) { g_gte_widescreen ^= 1; return 0; }
        if (wp == VK_F7 && !(lp & (1 << 30))) { g_swap_request = 1; return 0; }
        if (wp == VK_F8) {
            extern int g_gpu_scale;
            int top = g_gpu_hw ? 8 : 4;   /* 1x, 2x, 4x (, 8x) */
            int ns = g_gpu_scale >= top ? 1 : g_gpu_scale * 2;
            gpu_set_scale(ns);
            save_settings();
            return 0;
        }
        if (wp < 256) g_keys[wp] = 1;
        if (m == WM_SYSKEYDOWN && wp == VK_F4) break;
        return 0;
    case WM_KEYUP: case WM_SYSKEYUP:
        if (wp < 256) g_keys[wp] = 0;
        return 0;
    case WM_KILLFOCUS: memset(g_keys, 0, sizeof g_keys); g_fast_forward = 0; return 0;
    case WM_SIZE: if (g_d3d && d3d_active()) d3d_resize(); return 0;
    case WM_PAINT:
        if (g_d3d && d3d_active()) { ValidateRect(h, NULL); return 0; }   /* next frame repaints */
        { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); paint(dc); EndPaint(h, &ps); return 0; }
    case WM_ERASEBKGND: return 1;
    }
    return DefWindowProc(h, m, wp, lp);
}

static void create_window(void) {
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    wc.lpszClassName = "PCX";
    RegisterClassA(&wc);
    RECT r = { 0, 0, 960, 720 };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    char caption[300];
    snprintf(caption, sizeof caption, "PCX v" PCX_VERSION " - %s", g_game_title);
    g_hwnd = CreateWindowA("PCX", caption, WS_OVERLAPPEDWINDOW | (g_turbo ? 0 : WS_VISIBLE),
                           CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
}

static void pump_messages(void) {
    MSG msg;
    while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
}

/* test harness: --frames N exits after N frames, --shot K saves every K frames */
static int g_exit_after, g_shot_every;
int g_frame_no;   /* frames presented (debug logs use it) */

static void write_bmp(const char *path, const uint32_t *px, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t sz = 54 + w * h * 4;
    uint8_t hdr[54] = { 'B', 'M' };
    memcpy(hdr + 2, &sz, 4);
    uint32_t off = 54, ih = 40, planes_bpp = 1 | (32 << 16);
    int32_t nh = -h;
    memcpy(hdr + 10, &off, 4); memcpy(hdr + 14, &ih, 4);
    memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &nh, 4); memcpy(hdr + 26, &planes_bpp, 4);
    fwrite(hdr, 1, 54, f);
    fwrite(px, 4, (size_t)w * h, f);
    fclose(f);
}

static void dump_shots(void) {
    char p[64];
    snprintf(p, sizeof p, "shot_%05d.bmp", g_frame_no);
    write_bmp(host_data_path(p), g_frame, g_fw, g_fh);
    static uint32_t vr[1024 * 512];
    for (int i = 0; i < 1024 * 512; i++) {
        uint16_t c = g_vram[i];
        vr[i] = ((c & 31) << 19) | (((c >> 5) & 31) << 11) | (((c >> 10) & 31) << 3);
    }
    snprintf(p, sizeof p, "vram_%05d.bmp", g_frame_no);
    write_bmp(host_data_path(p), vr, 1024, 512);
}

void host_present(void) {
    GpuDisplay d;
    gpu_get_display(&d);
    if (d.w > 1024) d.w = 1024;
    if (d.h > 512) d.h = 512;
    g_fw = d.w; g_fh = d.h;
    double aspect = g_gte_widescreen ? 16.0 / 9.0 : 4.0 / 3.0;
    int shot_due = g_shot_every && (g_frame_no + 1) % g_shot_every == 0;
    if (g_gpu_hw) {
        hw_present(d.x, d.y, d.w, d.h, d.depth24, d.enabled, aspect);
        if (shot_due) hw_capture(g_frame, &g_fw, &g_fh);
        goto presented;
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
        /* g_frame holds 4096 x 2048: a bigger picture (640 x 480 at 8x) is
         * kept at half size, every other pixel, as hw_capture does */
        int step = W > 4096 || H > 2048 ? 2 : 1;
        W /= step; H /= step;
        g_fw = W; g_fh = H;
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
    if (!g_d3d || !d3d_present_soft(g_frame, g_fw, g_fh, aspect)) { HDC dc = GetDC(g_hwnd); paint(dc); ReleaseDC(g_hwnd, dc); }
presented:
    pump_messages();
    { void io_trace_frame(int); io_trace_frame(g_frame_no); }
    g_frame_no++;
    if (g_shot_every && g_frame_no % g_shot_every == 0) {
        dump_shots();
        LOG("frame %d: display %dx%d at (%d,%d) %s%s", g_frame_no, d.w, d.h, d.x, d.y, d.enabled ? "on" : "off", d.depth24 ? " 24bit" : "");
    }
    { extern int g_dbg_frame; g_dbg_frame = g_frame_no; }
    { void cdrom_debug_frame(int); cdrom_debug_frame(g_frame_no); }
    disc_swap_frame();
    {   /* PSX_DUMP_RAM=N: write main RAM to ram_N.bin at frame N (debugging) */
        static int dump_at = -1;
        if (dump_at < 0) { const char *e = getenv("PSX_DUMP_RAM"); dump_at = e ? atoi(e) : 0; }
        if (dump_at && g_frame_no == dump_at) {
            char p[64]; snprintf(p, sizeof p, "ram_%05d.bin", g_frame_no);
            FILE *f = fopen(host_data_path(p), "wb");
            if (f) { fwrite(g_ram, 1, sizeof g_ram, f); fclose(f); }
        }
    }
    if (g_exit_after && g_frame_no >= g_exit_after) exit(0);
}

/* ----------------------------------------------------------- disc swap */
/* F7 offers the other discs of the game. The shell then stays open for
 * about a second of game time (games wait for stat bit 4) and closes with
 * the chosen disc. PSX_SWAP_TEST=frame does the same without a window
 * (testing): it inserts the --disc2 disc, or the first other disc found. */
static void disc_swap_frame(void) {
    static int test_at = -1;
    if (test_at < 0) { const char *e = getenv("PSX_SWAP_TEST"); test_at = e ? atoi(e) : 0; }
    int automatic = test_at && g_frame_no == test_at;
    if ((g_swap_request || automatic) && !cdrom_shell_is_open()) {
        char next[MAX_PATH];
        if (g_fullscreen && !automatic) toggle_fullscreen();
        memset(g_keys, 0, sizeof g_keys);
        if (library_pick_disc(g_disc_path, g_disc2_arg, !automatic, next, sizeof next)) {
            snprintf(g_swap_to, sizeof g_swap_to, "%s", next);
            cdrom_open_shell();
            g_swap_close_at = g_frame_no + 60;
            LOG("disc swap: shell open, inserting %s", g_swap_to);
        } else LOG("disc swap: no other disc chosen");
    }
    g_swap_request = 0;
    if (g_swap_close_at && g_frame_no >= g_swap_close_at) {
        g_swap_close_at = 0;
        if (cdrom_close_shell(g_swap_to)) snprintf(g_disc_path, sizeof g_disc_path, "%s", g_swap_to);
        else if (cdrom_close_shell(g_disc_path)) {
            char msg[MAX_PATH + 64];
            snprintf(msg, sizeof msg, "Could not open the disc image\n%s\n\nThe previous disc was put back.", g_swap_to);
            if (!g_turbo) MessageBoxA(g_hwnd, msg, g_game_title, MB_ICONWARNING);
        }
    }
}

/* -------------------------------------------------------------- pacing */
static LARGE_INTEGER qpf, next_frame;

static int g_audio_ok, g_audio_peak, g_audio_drops;
static int g_real_frames;
static LARGE_INTEGER g_title_t;

void host_frame_pace(void) {
    LARGE_INTEGER now;
    g_fast_forward = 0;   /* no fast-forward hotkey in normal play (use --fast for testing) */
    /* title-bar status once per second */
    g_real_frames++;
    QueryPerformanceCounter(&now);
    if (g_title_t.QuadPart == 0) g_title_t = now;
    if (now.QuadPart - g_title_t.QuadPart >= qpf.QuadPart) {
        extern int g_flips;
        double secs = (double)(now.QuadPart - g_title_t.QuadPart) / qpf.QuadPart;
        char t[256];
        char ov[160];
        snprintf(t, sizeof t, "PCX v" PCX_VERSION " - %s - %.0f Hz%s - audio: %s, peak %d%s", g_game_title, g_real_frames / secs,
                 (g_fast_forward || g_turbo) ? " [FAST-FORWARD]" : "",
                 g_audio_ok ? "on" : "NO DEVICE", g_audio_peak, g_audio_drops ? " (drops)" : "");
        SetWindowTextA(g_hwnd, t);
        overlay_stats(ov, sizeof ov);
        LOG("status: %s | %s", t, ov);
        g_real_frames = 0; g_audio_peak = 0; g_audio_drops = 0;
        g_title_t = now;
    }
    QueryPerformanceCounter(&now);
    /* one video frame: 50 Hz (PAL) or about 59.8 Hz (NTSC) */
    LONGLONG period = qpf.QuadPart * video_frame_cycles() / CPU_HZ;   /* PAL ~49.76 Hz, NTSC ~59.8 Hz */
    if (g_fast_forward || g_turbo) { next_frame = now; return; }
    if (next_frame.QuadPart == 0 || now.QuadPart - next_frame.QuadPart > period * 5) next_frame = now;
    next_frame.QuadPart += period;
    for (;;) {
        QueryPerformanceCounter(&now);
        LONGLONG left = next_frame.QuadPart - now.QuadPart;
        if (left <= 0) break;
        DWORD ms = (DWORD)(left * 1000 / qpf.QuadPart);
        if (ms > 1) Sleep(ms - 1); else YieldProcessor();
    }
}

/* -------------------------------------------------------------- input */
typedef DWORD(WINAPI *XInputGetStateFn)(DWORD, XINPUT_STATE *);
static XInputGetStateFn pXInputGetState;

enum { B_SELECT = 0, B_L3, B_R3, B_START, B_UP, B_RIGHT, B_DOWN, B_LEFT, B_L2, B_R2, B_L1, B_R1, B_TRI, B_CIRCLE, B_CROSS, B_SQUARE };

static uint8_t axis(SHORT v, int invert) {
    int x = v / 256 + 128;
    if (invert) x = 255 - x;
    return (uint8_t)(x < 0 ? 0 : (x > 255 ? 255 : x));
}

/* scripted input for automated testing: "frame:button[+hold],..." */
static struct { int frame, button, hold; } g_script[256];
static int g_script_n;

static void parse_script(const char *s) {
    static const char *names[16] = { "select", "l3", "r3", "start", "up", "right", "down", "left",
                                     "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square" };
    while (*s && g_script_n < 256) {
        int f = atoi(s);
        const char *c = strchr(s, ':');
        if (!c) break;
        c++;
        int hold = 3;
        for (int i = 0; i < 16; i++) {
            size_t n = strlen(names[i]);
            if (!strncmp(c, names[i], n)) {
                const char *h = c + n;
                if (*h == '+') hold = atoi(h + 1);
                g_script[g_script_n].frame = f;
                g_script[g_script_n].button = i;
                g_script[g_script_n].hold = hold;
                g_script_n++;
                break;
            }
        }
        const char *comma = strchr(c, ',');
        if (!comma) break;
        s = comma + 1;
    }
}

void host_poll(PadState *p) {
    uint16_t pressed = 0;
    for (int i = 0; i < g_script_n; i++)
        if (g_frame_no >= g_script[i].frame && g_frame_no < g_script[i].frame + g_script[i].hold)
            pressed |= 1u << g_script[i].button;
    int fg = GetForegroundWindow() == g_hwnd;
    if (fg) {
        struct { int vk, b; } km[] = {
            { VK_UP, B_UP }, { VK_DOWN, B_DOWN }, { VK_LEFT, B_LEFT }, { VK_RIGHT, B_RIGHT },
            { 'X', B_CROSS }, { VK_SPACE, B_CROSS }, { 'C', B_CIRCLE }, { 'Z', B_SQUARE }, { 'S', B_TRI },
            { 'Q', B_L1 }, { 'E', B_R1 }, { '1', B_L2 }, { '3', B_R2 },
            { VK_RETURN, B_START }, { VK_BACK, B_SELECT }, { VK_RSHIFT, B_SELECT },
        };
        for (size_t i = 0; i < sizeof km / sizeof km[0]; i++)
            if (g_keys[km[i].vk]) pressed |= 1u << km[i].b;
    }
    p->lx = p->ly = p->rx = p->ry = 128;
    p->analog = 0;
    if (pXInputGetState) {
        XINPUT_STATE st;
        if (pXInputGetState(0, &st) == ERROR_SUCCESS) {
            WORD b = st.Gamepad.wButtons;
            if (b & XINPUT_GAMEPAD_DPAD_UP) pressed |= 1u << B_UP;
            if (b & XINPUT_GAMEPAD_DPAD_DOWN) pressed |= 1u << B_DOWN;
            if (b & XINPUT_GAMEPAD_DPAD_LEFT) pressed |= 1u << B_LEFT;
            if (b & XINPUT_GAMEPAD_DPAD_RIGHT) pressed |= 1u << B_RIGHT;
            if (b & XINPUT_GAMEPAD_A) pressed |= 1u << B_CROSS;
            if (b & XINPUT_GAMEPAD_B) pressed |= 1u << B_CIRCLE;
            if (b & XINPUT_GAMEPAD_X) pressed |= 1u << B_SQUARE;
            if (b & XINPUT_GAMEPAD_Y) pressed |= 1u << B_TRI;
            if (b & XINPUT_GAMEPAD_LEFT_SHOULDER) pressed |= 1u << B_L1;
            if (b & XINPUT_GAMEPAD_RIGHT_SHOULDER) pressed |= 1u << B_R1;
            if (b & XINPUT_GAMEPAD_START) pressed |= 1u << B_START;
            if (b & XINPUT_GAMEPAD_BACK) pressed |= 1u << B_SELECT;
            if (b & XINPUT_GAMEPAD_LEFT_THUMB) pressed |= 1u << B_L3;
            if (b & XINPUT_GAMEPAD_RIGHT_THUMB) pressed |= 1u << B_R3;
            if (st.Gamepad.bLeftTrigger > 64) pressed |= 1u << B_L2;
            if (st.Gamepad.bRightTrigger > 64) pressed |= 1u << B_R2;
            p->lx = axis(st.Gamepad.sThumbLX, 0);
            p->ly = axis(st.Gamepad.sThumbLY, 1);
            p->rx = axis(st.Gamepad.sThumbRX, 0);
            p->ry = axis(st.Gamepad.sThumbRY, 1);
            p->analog = 1;
        }
    }
    p->buttons = (uint16_t)~pressed;
}

/* -------------------------------------------------------------- audio */
#define AUD_BUFS 12
#define AUD_FRAMES 1024
static HWAVEOUT g_wo;
static WAVEHDR g_hdr[AUD_BUFS];
static int16_t g_abuf[AUD_BUFS][AUD_FRAMES * 2];
static int g_acur, g_afill;

static void audio_init(void) {
    WAVEFORMATEX wf;
    memset(&wf, 0, sizeof wf);
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 2;
    wf.nSamplesPerSec = 44100;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = 4;
    wf.nAvgBytesPerSec = 44100 * 4;
    MMRESULT mr = waveOutOpen(&g_wo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL);
    if (mr != MMSYSERR_NOERROR) { LOG("audio: waveOutOpen failed (%u)", mr); g_wo = 0; return; }
    g_audio_ok = 1;
    LOG("audio: device opened (44100 Hz stereo)");
    for (int i = 0; i < AUD_BUFS; i++) {
        g_hdr[i].lpData = (LPSTR)g_abuf[i];
        g_hdr[i].dwBufferLength = AUD_FRAMES * 4;
        g_hdr[i].dwFlags = WHDR_DONE;
    }
}

void host_audio_push(const int16_t *s, int frames) {
    for (int i = 0; i < frames * 2; i++) { int a = s[i] < 0 ? -s[i] : s[i]; if (a > g_audio_peak) g_audio_peak = a; }
    if (!g_wo || g_fast_forward || g_turbo) return;
    while (frames > 0) {
        WAVEHDR *h = &g_hdr[g_acur];
        if (!(h->dwFlags & WHDR_DONE)) { g_audio_drops++; return; }   /* device is behind: drop */
        int n = AUD_FRAMES - g_afill;
        if (n > frames) n = frames;
        memcpy(g_abuf[g_acur] + g_afill * 2, s, (size_t)n * 4);
        g_afill += n; s += n * 2; frames -= n;
        if (g_afill == AUD_FRAMES) {
            if (h->dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(g_wo, h, sizeof *h);
            h->dwFlags = 0;
            waveOutPrepareHeader(g_wo, h, sizeof *h);
            waveOutWrite(g_wo, h, sizeof *h);
            g_acur = (g_acur + 1) % AUD_BUFS;
            g_afill = 0;
        }
    }
}

/* --------------------------------------------------------------- disc */
static int iso_find(const char *name, uint32_t *lba, uint32_t *size) {
    uint8_t s[2352];
    if (!cdrom_read_raw_sector(16, s)) return 0;
    const uint8_t *pvd = s + 24;
    if (memcmp(pvd + 1, "CD001", 5) != 0) return 0;
    uint32_t rl, rs;
    memcpy(&rl, pvd + 156 + 2, 4);
    memcpy(&rs, pvd + 156 + 10, 4);
    for (uint32_t sec = 0; sec * 2048 < rs; sec++) {
        if (!cdrom_read_raw_sector(rl + sec, s)) return 0;
        const uint8_t *d = s + 24;
        for (int i = 0; i < 2048;) {
            int len = d[i];
            if (!len) break;
            int nl = d[i + 32];
            if (nl >= (int)strlen(name) && _strnicmp((const char *)d + i + 33, name, strlen(name)) == 0) {
                memcpy(lba, d + i + 2, 4);
                memcpy(size, d + i + 10, 4);
                return 1;
            }
            i += len;
        }
    }
    return 0;
}

static void msgbox_fatal(const char *msg) {
    MessageBoxA(NULL, msg, g_game ? g_game_title : "PCX", MB_ICONERROR);
    exit(1);
}

/* Older builds kept the memory card next to a per-game exe
 * (build\<id>\memcard1.mcd). Copy it to saves\<id>\ once; the old file stays. */
static void migrate_saves(void) {
    /* earlier layouts used the profile id: saves\<id>\ and build\<id>\ */
    if (!g_game->profile_id[0]) return;
    const char *dst = host_save_path("memcard1.mcd");
    if (GetFileAttributesA(dst) != INVALID_FILE_ATTRIBUTES) return;
    char old[2][MAX_PATH];
    snprintf(old[0], MAX_PATH, "%s\\saves\\%s\\memcard1.mcd", g_exe_dir, g_game->profile_id);
    snprintf(old[1], MAX_PATH, "%s\\%s\\memcard1.mcd", g_exe_dir, g_game->profile_id);
    for (int i = 0; i < 2; i++)
        if (GetFileAttributesA(old[i]) != INVALID_FILE_ATTRIBUTES && CopyFileA(old[i], dst, TRUE)) {
            LOG("saves: copied %s to %s", old[i], dst);
            return;
        }
}

/* Native crashes (e.g. stack overflow in generated code): log where, then
 * exit. Offsets are relative to the exe; resolve them with the .map file the
 * build writes next to it. */
/* PSX_PROFILE=1: sampling profiler. A thread samples the main thread's
 * instruction pointer every millisecond; at exit the histogram goes to
 * profile.txt ("exe-offset count" per 16-byte bucket), resolved by
 * tools/profile.py against the build's .map file. */
static uint32_t *g_prof;
static size_t g_prof_n;
static HANDLE g_prof_thread_main;
static volatile LONG g_prof_on;
static DWORD WINAPI prof_main(LPVOID arg) {
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    (void)arg;
    timeBeginPeriod(1);
    while (g_prof_on) {
        Sleep(1);
        if (SuspendThread(g_prof_thread_main) == (DWORD)-1) continue;
        CONTEXT ctx; ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(g_prof_thread_main, &ctx)) {
            uintptr_t o = (ctx.Rip - base) >> 4;
            if (o < g_prof_n) g_prof[o]++;
            else g_prof[0]++;   /* outside the exe (system DLLs, drivers) */
        }
        ResumeThread(g_prof_thread_main);
    }
    return 0;
}
static void prof_write(void) {
    if (!g_prof) return;
    InterlockedExchange(&g_prof_on, 0);
    Sleep(5);
    FILE *f = fopen(host_data_path("profile.txt"), "w");
    if (!f) return;
    for (size_t i = 0; i < g_prof_n; i++)
        if (g_prof[i]) fprintf(f, "%llX %u\n", (unsigned long long)(i << 4), g_prof[i]);
    fclose(f);
}
static void prof_start(void) {
    const char *e = getenv("PSX_PROFILE");
    if (!e || *e != '1') return;
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    g_prof_n = nt->OptionalHeader.SizeOfImage >> 4;
    g_prof = calloc(g_prof_n, sizeof *g_prof);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_prof_thread_main,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0);
    g_prof_on = 1;
    CreateThread(NULL, 0, prof_main, NULL, 0, NULL);
    atexit(prof_write);
    LOG("profile: sampling main thread every 1 ms");
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep) {
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    uintptr_t at = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    log_msg("NATIVE CRASH: code %08lX at exe+%llX", ep->ExceptionRecord->ExceptionCode,
            (unsigned long long)(at - base));
    {   /* call chain (unwound frames), innermost first */
        ULONG_PTR lo, hi;
        GetCurrentThreadStackLimits(&lo, &hi);
        log_msg("stack in use: %llu KB", (unsigned long long)((hi - (uintptr_t)ep->ContextRecord->Rsp) / 1024));
        void *fr[62];
        for (ULONG skip = 0; skip < 4000; skip += 62) {
            USHORT n = RtlCaptureStackBackTrace(skip, 62, fr, NULL);
            for (USHORT i = 0; i < n; i++)
                log_msg("  stack: exe+%llX", (unsigned long long)((uintptr_t)fr[i] - base));
            if (n < 62) break;
        }
    }
    cpu_crash_report();
    return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char **argv) {
    ULONG guarantee = 64 * 1024;
    SetThreadStackGuarantee(&guarantee);
    SetUnhandledExceptionFilter(crash_filter);
    GetModuleFileNameA(NULL, g_exe_dir, MAX_PATH);
    char *sl = strrchr(g_exe_dir, '\\');
    if (sl) *sl = 0;
    QueryPerformanceFrequency(&qpf);
    timeBeginPeriod(1);

    const char *disc_arg = NULL, *game_arg = NULL, *tty_arg = NULL, *cd_arg = NULL;
    load_settings();
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) g_exit_after = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) g_shot_every = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) g_log_level = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--fast")) g_turbo = 1;
        else if (!strcmp(argv[i], "--timing-memory")) g_timing_mem = 1;
        else if (!strcmp(argv[i], "--timing-cpu")) g_timing_cpu = 1;
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) { extern int g_gpu_scale; g_gpu_scale = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--cpi") && i + 1 < argc) g_cpi = (uint32_t)(atof(argv[++i]) * 256);
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) parse_script(argv[++i]);
        else if (!strcmp(argv[i], "--renderer") && i + 1 < argc) g_want_hw = _stricmp(argv[++i], "software") != 0;
        else if (!strcmp(argv[i], "--adapter") && i + 1 < argc) snprintf(g_adapter, sizeof g_adapter, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) game_arg = argv[++i];
        else if (!strcmp(argv[i], "--disc2") && i + 1 < argc) g_disc2_arg = argv[++i];
        else if (!strcmp(argv[i], "--tty") && i + 1 < argc) tty_arg = argv[++i];
        else if (!strcmp(argv[i], "--cd") && i + 1 < argc) cd_arg = argv[++i];
        else if (!strcmp(argv[i], "--timing-dma")) { extern int g_timing_dma; g_timing_dma = 1; }
        else if (!strcmp(argv[i], "--timing-gpu")) { extern int g_timing_gpu; g_timing_gpu = 1; }
        else disc_arg = argv[i];
    }
    extern int g_gpu_scale;
    int want_scale = g_gpu_scale;
    if (g_want_hw) g_gpu_scale = 1;   /* no software high-res buffer unless needed */

    /* which game: a PS-X EXE or a disc on the command line, --game <id>, or
     * the picker. A bare PS-X EXE runs with an empty drive. */
    char disc_path[MAX_PATH];
    uint8_t *exe = NULL;
    uint32_t size = 0;
    if (disc_arg && library_open_exe(disc_arg, &exe, &size)) {
        prof_start();
        LOG("game: %s (%s), %s", g_game_title, g_game->release, cd_arg ? cd_arg : "no disc");
        /* --cd <image>: a disc in the drive for the program to read */
        if (cd_arg && !cdrom_open(cd_arg)) msgbox_fatal("Could not open the disc image.");
    } else {
        if (!library_choose(disc_arg, game_arg, disc_path, sizeof disc_path)) return 0;
        prof_start();
        migrate_saves();
        LOG("game: %s (%s), disc %s", g_game_title, g_game->release, disc_path);
        if (!cdrom_open(disc_path)) msgbox_fatal("Could not open the disc image.");
        snprintf(g_disc_path, sizeof g_disc_path, "%s", disc_path);
    }
    if (tty_arg) bios_set_tty(tty_arg);
    if (g_timing_mem) LOG("timing: memory wait states on");
    if (g_timing_cpu) LOG("timing: instruction cache on");

    g_frame = calloc((size_t)4096 * 2048, 4);
    cpu_init();
    sched_init();
    gte_init();
    gpu_init();
    spu_init();
    cdrom_init();
    timers_init();
    bios_init();

    /* boot executable named in SYSTEM.CNF (PS-X EXE: 2 KB header + text) */
    if (!exe && (!library_read_boot(disc_path, &exe, &size) || size < 0x800 || memcmp(exe, "PS-X EXE", 8)))
        msgbox_fatal("The disc's boot executable could not be read.");
    uint32_t pc, gp, taddr, tsize, baddr, bsize, saddr, ssize;
    memcpy(&pc, exe + 0x10, 4);
    memcpy(&gp, exe + 0x14, 4);
    memcpy(&taddr, exe + 0x18, 4);
    memcpy(&tsize, exe + 0x1C, 4);
    memcpy(&baddr, exe + 0x28, 4);
    memcpy(&bsize, exe + 0x2C, 4);
    memcpy(&saddr, exe + 0x30, 4);
    memcpy(&ssize, exe + 0x34, 4);
    if (tsize > size - 0x800) tsize = size - 0x800;
    if ((taddr & 0x1FFFFF) + tsize > 0x200000) tsize = 0x200000 - (taddr & 0x1FFFFF);
    memcpy(g_ram + (taddr & 0x1FFFFF), exe + 0x800, tsize);
    /* memfill (b_addr, b_size): zeroed before the program starts */
    if (bsize && (baddr & 0x1FFFFF) + bsize <= 0x200000) memset(g_ram + (baddr & 0x1FFFFF), 0, bsize);
    free(exe);
    g_game->entry = pc; g_game->gp = gp;
    g_game->text_lo = taddr; g_game->text_hi = taddr + tsize;

    HMODULE xi = LoadLibraryA("xinput1_4.dll");
    if (!xi) xi = LoadLibraryA("xinput9_1_0.dll");
    if (xi) pXInputGetState = (XInputGetStateFn)GetProcAddress(xi, "XInputGetState");
    create_window();
    d3d_set_adapter(g_adapter);
    g_d3d = d3d_init(g_hwnd);
    if (g_d3d && g_want_hw && hw_start(want_scale)) {
        g_gpu_scale = hw_scale();
    } else {
        if (g_want_hw) LOG("gpu: hardware renderer unavailable, using the software renderer");
        gpu_set_scale(want_scale);
    }
    audio_init();

    LOG("boot: entry=%08X gp=%08X text=%08X+%X", pc, gp, taddr, tsize);
    CPU *c = &g_cpu;
    /* initial stack: the exe header's, else SYSTEM.CNF STACK, else the default */
    uint32_t sp = saddr ? saddr + ssize : (g_game->stack ? g_game->stack : 0x801FFFF0u);
    c->r[29] = sp;
    c->r[30] = sp;
    c->r[28] = gp;
    c->r[31] = MAGIC_RET;
    call_addr(c, pc);
    LOG("game returned from main");
    return 0;
}

int WINAPI WinMain(HINSTANCE a, HINSTANCE b, LPSTR cmd, int show) {
    return main(__argc, __argv);
}
