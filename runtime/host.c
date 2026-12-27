/* Windows host: window, presentation, input, audio, pacing, screenshots,
 * profiler, crash filter and the entry point. Nothing here knows a console;
 * the Core (host.h) of the running game's platform does that. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <xinput.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "recomp.h"      /* g_game: the identified game (GameInfo) */
#include "host.h"
#include "version.h"
#include "gpu_hw.h"      /* d3d_*: window output through D3D11 */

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

static int g_d3d;                 /* D3D11 window output active (else GDI) */
static int g_want_hw = 1;         /* [video] renderer = hardware | software */
static char g_adapter[128] = "auto";   /* [video] adapter = auto | warp | <index> | <name part> */

static HWND g_hwnd;
static int g_quit;
static char g_exe_dir[MAX_PATH];
static uint32_t *g_frame;   /* 1024x512 max */
static int g_fw = 320, g_fh = 240;
static double g_aspect = 4.0 / 3.0;   /* of the last frame the core presented */
static const Core *g_core;            /* the running game's console */
static int g_fullscreen;
static WINDOWPLACEMENT g_wp = { sizeof g_wp };
static int g_fast_forward, g_turbo;
static int g_keys[256];
static volatile LONG g_show_busy; /* the picture thread is at work (it alone uses the D3D device then) */
static int g_resize_due;          /* the window changed size meanwhile */
static int g_state_req;           /* save-state hotkey: 1 save (F5), 2 load (F7), served at the end of host_present */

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
int host_want_hw(void) { return g_want_hw; }
int host_headless(void) { return g_turbo; }
void host_clear_keys(void) { memset(g_keys, 0, sizeof g_keys); }
void host_message_box(const char *msg) {
    if (!g_turbo) MessageBoxA(g_hwnd, msg, g_game_title, MB_ICONWARNING);
}
void host_fatal(const char *msg) {
    LOG("FATAL: %s", msg);
    if (!g_turbo) MessageBoxA(NULL, msg, g_game ? g_game_title : "PCX", MB_ICONERROR);
    else fprintf(stderr, "%s\n", msg);
    exit(1);
}

/* ------------------------------------------------------------ logging */
int g_log_level = 1;
static FILE *g_logf;
void log_msg(const char *fmt, ...) {
    va_list ap;
    if (!g_logf) {
        g_logf = fopen(host_data_file(".log"), "w");
        if (g_logf) fprintf(g_logf, "PCX v" PCX_VERSION "\n");
    }
    if (!g_logf) return;
    va_start(ap, fmt);
    vfprintf(g_logf, fmt, ap);
    va_end(ap);
    fputc('\n', g_logf);
    fflush(g_logf);
}

/* ---------------------------------------------------------------- ini */
int host_ini_int(const char *section, const char *key, int def) {
    return (int)GetPrivateProfileIntA(section, key, def, host_ini_path());
}
void host_ini_str(const char *section, const char *key, const char *def, char *out, int n) {
    GetPrivateProfileStringA(section, key, def, out, n, host_ini_path());
}
void host_ini_set_int(const char *section, const char *key, int v) {
    char b[16];
    snprintf(b, sizeof b, "%d", v);
    WritePrivateProfileStringA(section, key, b, host_ini_path());
}

/* ------------------------------------------------------------- window */
void host_leave_fullscreen(void) { if (g_fullscreen) toggle_fullscreen(); }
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
    double aspect = g_aspect;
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

/* [video] renderer and adapter; the consoles read their own settings */
static void load_settings(void) {
    char r[32];
    host_ini_str("video", "renderer", "hardware", r, sizeof r);
    g_want_hw = _stricmp(r, "software") != 0;
    host_ini_str("video", "adapter", "auto", g_adapter, sizeof g_adapter);
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_CLOSE: g_quit = 1; return 0;
    case WM_DESTROY: g_quit = 1; PostQuitMessage(0); return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (wp == VK_F11 || (wp == VK_RETURN && (lp & (1 << 29)))) { toggle_fullscreen(); return 0; }
        if (wp == VK_ESCAPE && g_fullscreen) { toggle_fullscreen(); return 0; }
        if ((wp == VK_F5 || wp == VK_F7) && g_core && g_core->state_save) { if (!(lp & (1 << 30))) g_state_req = wp == VK_F5 ? 1 : 2; return 0; }
        if (g_core && g_core->hotkey && g_core->hotkey((int)wp, (lp & (1 << 30)) != 0)) return 0;
        if (wp < 256) g_keys[wp] = 1;
        if (m == WM_SYSKEYDOWN && wp == VK_F4) break;
        return 0;
    case WM_KEYUP: case WM_SYSKEYUP:
        if (wp < 256) g_keys[wp] = 0;
        return 0;
    case WM_KILLFOCUS: memset(g_keys, 0, sizeof g_keys); g_fast_forward = 0; return 0;
    case WM_SIZE:
        if (g_show_busy) g_resize_due = 1;   /* the picture thread has the device: picture_collect does it */
        else if (g_d3d && d3d_active()) d3d_resize();
        return 0;
    case WM_PAINT:
        if (g_d3d && d3d_active()) { ValidateRect(h, NULL); return 0; }   /* next frame repaints */
        { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); paint(dc); EndPaint(h, &ps); return 0; }
    case WM_ERASEBKGND: return 1;
    }
    return DefWindowProc(h, m, wp, lp);
}

/* The large icon (taskbar, Alt+Tab) is icon 1, the logo as in Explorer; the
 * small one (title bar) is icon 2, the dark-lettered version that stays
 * readable on a light title bar. Both come from pcx.rc. */
void host_window_icons(HINSTANCE inst, HICON *big, HICON *sm) {
    *big = (HICON)LoadImageA(inst, MAKEINTRESOURCEA(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    *sm = (HICON)LoadImageA(inst, MAKEINTRESOURCEA(2), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
}

static int test_run(void);

static void create_window(void) {
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    host_window_icons(wc.hInstance, &wc.hIcon, &wc.hIconSm);
    wc.lpszClassName = "PCX";
    RegisterClassExA(&wc);
    RECT r = { 0, 0, 960, 720 };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    char caption[300];
    snprintf(caption, sizeof caption, "v" PCX_VERSION " - %s", g_game_title);
    g_hwnd = CreateWindowA("PCX", caption, WS_OVERLAPPEDWINDOW | (g_turbo || test_run() ? 0 : WS_VISIBLE),
                           CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (test_run() && !g_turbo) ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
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

/* Save states (cores with state_save/state_load). --save-state <file> --save-at <frame> saves when that frame has
 * been presented (frame numbers are absolute) and then exits, unless --frames asks for more; --save-state alone
 * saves at the --frames frame. --load-state <file> starts from a state: --frames then counts on from its frame,
 * --shot and --input keep counting absolute frames. F5 saves to saves\<serial>\quick.pcxs, F7 loads it. A state
 * is saved and loaded only here, at the end of host_present: a frame boundary for every core. */
static const char *g_state_save_path, *g_state_load_path;
static int g_state_save_at = -1, g_frames_given;

static void picture_collect(void);
static void state_point(void) {
    int req = g_state_req;
    g_state_req = 0;
    if (!g_core->state_save) return;
    if (g_state_save_path && g_frame_no == g_state_save_at) {
        if (!g_core->state_save(g_state_save_path)) { fprintf(stderr, "save state failed (see the log)\n"); LOG("state: saving %s failed", g_state_save_path); }
        if (!g_frames_given) {
            if (g_core->shutdown) g_core->shutdown();
            exit(0);
        }
    }
    if (req == 1) g_core->state_save(host_save_path("quick.pcxs"));
    else if (req == 2) { picture_collect(); g_core->state_load(host_save_path("quick.pcxs")); }   /* (a picture still out would count into the loaded state) */
}

void host_write_bmp(const char *path, const uint32_t *px, int w, int h) {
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
    host_write_bmp(host_data_path(p), g_frame, g_fw, g_fh);
    if (g_core->shot) g_core->shot(g_frame_no);
}

/* Press to picture: the time from the poll that first saw a button go down to the end of the present of the next picture
 * that differs (cores that report pictures only). For the status line; nothing depends on it. */
static LARGE_INTEGER g_press_t;
static unsigned g_press_pic;
static double g_press_sum;          /* seconds, since the last status line */
static int g_press_n;
static unsigned pic_count(void);

static void press_shown(LARGE_INTEGER now) {
    LARGE_INTEGER f;
    if (!g_press_t.QuadPart || pic_count() == g_press_pic) return;
    QueryPerformanceFrequency(&f);
    g_press_sum += (double)(now.QuadPart - g_press_t.QuadPart) / (double)f.QuadPart; g_press_n++;
    g_press_t.QuadPart = 0;
}

/* Deferred pictures (HostFrame.finish): a thread waits for the picture, shows it as soon as it is complete and says
 * whether it was a new one, while the main thread runs the next field. At most one is out: the next host_present waits
 * for it first (picture_collect), and so does everything else that needs its outcome: the picture count (held
 * presses, save states), g_frame (a --shot), the device (a resize, recreating a lost one) and the process's exit. The
 * count is therefore exact whenever it is read, however late the picture was.
 *
 * The thread owns the D3D device from show_start until it clears g_show_busy, the main thread the rest of the time.
 * DXGI can send messages to the window (owned by the main thread) and wait for the answer, so picture_collect answers
 * sent messages while it waits; the window procedure never waits for the thread. */
static HANDLE g_show_go, g_show_done;
static int g_show_out;            /* a picture is out, its outcome not taken yet (main thread) */
static HostFrame g_show;
static int g_show_new;
static LARGE_INTEGER g_show_t;    /* when its present returned */
static LONGLONG g_show_wait_q;    /* QPC ticks picture_collect waited (stats only) */

static void show_picture(void) {
    g_show_new = g_show.finish(&g_show);
    d3d_present_soft(g_show.px, g_show.w, g_show.h, g_show.aspect);
    QueryPerformanceCounter(&g_show_t);
}

static DWORD WINAPI show_main(LPVOID unused) {
    (void)unused;
    for (;;) {
        WaitForSingleObject(g_show_go, INFINITE);
        show_picture();
        InterlockedExchange(&g_show_busy, 0);
        SetEvent(g_show_done);
    }
}

/* wait for the picture that is out, if any, and take its outcome (main thread) */
static void picture_collect(void) {
    if (!g_show_out) return;
    if (g_show_busy) {
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        while (g_show_busy)
            if (MsgWaitForMultipleObjectsEx(1, &g_show_done, INFINITE, QS_SENDMESSAGE, MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1) {
                MSG m;
                PeekMessage(&m, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
            }
        QueryPerformanceCounter(&b);
        g_show_wait_q += b.QuadPart - a.QuadPart;
    }
    g_show_out = 0;
    if (g_resize_due) { g_resize_due = 0; d3d_resize(); }
    if (g_show_new) host_picture_shown();
    press_shown(g_show_t);
}

static void show_start(const HostFrame *f) {
    static int tried;
    static HANDLE thread;
    if (!tried) {
        tried = 1;
        g_show_go = CreateEventA(NULL, FALSE, FALSE, NULL);
        g_show_done = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (g_show_go && g_show_done) thread = CreateThread(NULL, 0, show_main, NULL, 0, NULL);
        atexit(picture_collect);        /* the process never ends inside a present */
    }
    g_show = *f;
    g_show_out = 1;
    if (!thread) { show_picture(); return; }
    g_show_busy = 1;
    SetEvent(g_show_go);
}

double host_picture_wait_ms(void) {
    LARGE_INTEGER f;
    double ms;
    QueryPerformanceFrequency(&f);
    ms = (double)g_show_wait_q * 1000.0 / (double)f.QuadPart;
    g_show_wait_q = 0;
    return ms;
}

void host_present(void) {
    HostFrame f;
    picture_collect();
    f.px = g_frame; f.w = g_fw; f.h = g_fh; f.aspect = g_aspect; f.presented = 0; f.info[0] = 0;
    f.may_defer = g_d3d && d3d_ready(); f.finish = NULL;
    int shot_due = g_shot_every && (g_frame_no + 1) % g_shot_every == 0;
    g_core->present(&f, shot_due);
    g_fw = f.w; g_fh = f.h; g_aspect = f.aspect;
    if (f.finish) {
        show_start(&f);
        if (shot_due) picture_collect();
    } else if (!f.presented) {
        if (!g_d3d || !d3d_present_soft(g_frame, g_fw, g_fh, g_aspect)) { HDC dc = GetDC(g_hwnd); paint(dc); ReleaseDC(g_hwnd, dc); }
    }
    if (!f.finish) { LARGE_INTEGER now; QueryPerformanceCounter(&now); press_shown(now); }
    pump_messages();
    if (g_core->post_present) g_core->post_present(g_frame_no);
    g_frame_no++;
    if (g_shot_every && g_frame_no % g_shot_every == 0) {
        dump_shots();
        LOG("frame %d: %s", g_frame_no, f.info);
    }
    if (g_core->frame_done) g_core->frame_done(g_frame_no);
    state_point();
    if (g_exit_after && g_frame_no >= g_exit_after) {
        if (g_core->shutdown) g_core->shutdown();
        exit(0);
    }
}

/* -------------------------------------------------------------- pacing */
static LARGE_INTEGER qpf, next_frame;

static int g_audio_ok, g_audio_peak, g_audio_drops, g_audio_stretched;   /* stretched: audio repeated to cover a gap (below real speed); drops: skipped forward (ahead of real time) */
static volatile LONG g_audio_under;   /* underruns: the device had played everything, or took 5% less than real time over a second */
static int g_audio_lag;               /* frames between the newest pushed sample and the speaker (the device's own buffer not counted) */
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
        double secs = (double)(now.QuadPart - g_title_t.QuadPart) / qpf.QuadPart;
        char t[320];
        char ov[320], ti[96], press[64];
        ti[0] = 0;
        if (g_core->title_info) g_core->title_info(ti, sizeof ti);
        /* "VBlank/s" counts emulated video frames (one per pass of the frame loop), not the pictures the game shows */
        snprintf(t, sizeof t, "v" PCX_VERSION " - %s - %.0f VBlank/s%s%s%s - audio: %s, peak %d%s", g_game_title, g_real_frames / secs,
                 ti[0] ? ", " : "", ti,
                 (g_fast_forward || g_turbo) ? " [FAST-FORWARD]" : "",
                 g_audio_ok ? "on" : "NO DEVICE", g_audio_peak, g_audio_drops ? " (drops)" : g_audio_stretched ? " (stretched)" : "");
        SetWindowTextA(g_hwnd, t);
        ov[0] = 0;
        if (g_core->stats) g_core->stats(ov, sizeof ov);
        press[0] = 0;
        if (g_press_n) snprintf(press, sizeof press, " | press to picture %.1f ms (%d)", g_press_sum * 1000.0 / g_press_n, g_press_n);
        LOG("status: %s | %s%s | sound delay %d ms, underruns %ld", t, ov, press, g_audio_lag * 10 / 441, g_audio_under);
        g_press_sum = 0; g_press_n = 0;
        g_real_frames = 0; g_audio_peak = 0; g_audio_drops = 0; g_audio_stretched = 0;
        g_title_t = now;
    }
    QueryPerformanceCounter(&now);
    /* one video frame: 50 Hz (PAL) or about 59.8 Hz (NTSC) */
    LONGLONG period = qpf.QuadPart * g_core->frame_cycles() / g_core->clock_hz;   /* PS1: PAL ~49.76 Hz, NTSC ~59.8 Hz */
    if (g_fast_forward || g_turbo) { next_frame = now; return; }
    if (next_frame.QuadPart == 0) next_frame = now;
    next_frame.QuadPart += period;
    /* Behind schedule: a short lag is made up (a slow frame then fast ones keep the average); a long one is dropped,
     * and the next frame starts at once. The old code reset to "now" and then added a whole period, so a machine
     * that was too slow still slept up to 16 ms every few frames. */
    if (now.QuadPart - next_frame.QuadPart > period * 2) next_frame = now;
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

/* scripted input for automated testing, comma-separated items:
 *   frame:button[+hold]                  one press (hold in frames, default 3)
 *   first..last:button[+hold] every N    a press at first, first+N, ... up to last
 *   first..last:button                   held from first to last */
static struct { int frame, last, every, button, hold; } g_script[256];
static int g_script_n;
/* a run started with --frames, --shot or --input is a test: it plays silence (the sound device and its timing stay), its
 * window does not take the focus, and only the --input script presses buttons */
static int test_run(void) { return g_exit_after || g_shot_every || g_script_n; }

static void parse_script(const char *s) {
    static const char *names[16] = { "select", "l3", "r3", "start", "up", "right", "down", "left",
                                     "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square" };
    while (*s && g_script_n < 256) {
        while (*s == ' ') s++;
        int f = atoi(s), last = -1, every = 0, hold = 3, has_hold = 0;
        const char *c = strchr(s, ':');
        if (!c) break;
        const char *dots = strstr(s, "..");
        if (dots && dots < c) last = atoi(dots + 2);
        c++;
        const char *comma = strchr(c, ',');
        const char *ev = strstr(c, "every");
        if (ev && (!comma || ev < comma)) every = atoi(ev + 5);
        for (int i = 0; i < 16; i++) {
            size_t n = strlen(names[i]);
            if (!strncmp(c, names[i], n)) {
                const char *h = c + n;
                if (*h == '+') { hold = atoi(h + 1); has_hold = 1; }
                if (last >= f && !every && !has_hold) hold = last - f + 1;   /* a range without "every": held throughout */
                g_script[g_script_n].frame = f;
                g_script[g_script_n].last = last >= f ? last : f;
                g_script[g_script_n].every = every > 0 && last >= f ? every : 0;
                g_script[g_script_n].button = i;
                g_script[g_script_n].hold = hold;
                g_script_n++;
                break;
            }
        }
        if (!comma) break;
        s = comma + 1;
    }
}

static int script_active(int i) {
    int d = (int)g_frame_no - g_script[i].frame;
    if (d < 0) return 0;
    if (!g_script[i].every) return d < g_script[i].hold;
    int k = d / g_script[i].every;                     /* the latest repeat that has started */
    if (g_script[i].frame + k * g_script[i].every > g_script[i].last) k = (g_script[i].last - g_script[i].frame) / g_script[i].every;
    return d - k * g_script[i].every < g_script[i].hold;
}

/* Held key presses. A game reads the pad once per picture it draws; below real speed
 * that can be once every 15 VBlanks, so a quick tap (a keyboard press is ~100 ms) would
 * start and end between two reads and never be seen. Once a button goes down it stays
 * reported until it is released and the game has shown 2 new pictures since, so at
 * least one read saw it. The wait is capped at HOLD_MAX VBlanks of emulated time (a
 * game that redraws nothing must not see a long press, which menus auto-repeat). A
 * core that never reports pictures (PS1, which runs at real speed) gets no wait. */
#define HOLD_PICTURES 2
#define HOLD_MAX 45
static unsigned g_pic_count;
static int g_pic_reported;
static uint16_t g_hold_prev, g_hold_held;          /* hold_presses: the buttons down last time, and the ones held */
static unsigned g_hold_pic_at[16];
static int g_hold_frame_at[16];
void host_picture_shown(void) { g_pic_count++; g_pic_reported = 1; }
static unsigned pic_count(void) { return g_pic_count; }

/* save states: what decides the presses a game sees */
void host_state_get(HostState *s) {
    picture_collect();
    memset(s, 0, sizeof *s);
    s->frame_no = g_frame_no; s->pic_count = g_pic_count; s->pic_reported = g_pic_reported;
    s->hold_prev = g_hold_prev; s->hold_held = g_hold_held;
    for (int b = 0; b < 16; b++) { s->hold_pic_at[b] = g_hold_pic_at[b]; s->hold_frame_at[b] = g_hold_frame_at[b]; }
}
void host_state_set(const HostState *s) {
    g_frame_no = s->frame_no; g_pic_count = s->pic_count; g_pic_reported = s->pic_reported;
    g_hold_prev = s->hold_prev; g_hold_held = s->hold_held;
    for (int b = 0; b < 16; b++) { g_hold_pic_at[b] = s->hold_pic_at[b]; g_hold_frame_at[b] = s->hold_frame_at[b]; }
}

static uint16_t hold_presses(uint16_t live) {
    LARGE_INTEGER t = { 0 };
    /* a button going down records the picture count, one let go is held on by it: the only two readers */
    if ((live & ~g_hold_prev) | (g_hold_held & ~live)) { QueryPerformanceCounter(&t); picture_collect(); }
    for (int b = 0; b < 16; b++) {
        uint16_t m = (uint16_t)(1u << b);
        if ((live & m) && !(g_hold_prev & m)) { g_hold_held |= m; g_hold_pic_at[b] = g_pic_count; g_hold_frame_at[b] = g_frame_no; if (!g_press_t.QuadPart) { g_press_t = t; g_press_pic = g_pic_count; } }
        else if ((g_hold_held & m) && !(live & m)
                 && (!g_pic_reported || g_pic_count - g_hold_pic_at[b] >= HOLD_PICTURES || g_frame_no - g_hold_frame_at[b] >= HOLD_MAX))
            g_hold_held &= (uint16_t)~m;
    }
    g_hold_prev = live;
    return live | g_hold_held;
}

void host_poll(PadState *p) {
    uint16_t pressed = 0;
    for (int i = 0; i < g_script_n; i++)
        if (script_active(i))
            pressed |= 1u << g_script[i].button;
    /* --fast runs are tests: only the --input script presses buttons, never a real keyboard or pad on
     * the PC running them, so a run gives the same result on every machine and every time */
    int real = !host_headless() && !test_run();
    int fg = real && GetForegroundWindow() == g_hwnd;
    if (fg) {
        struct { int vk, b; } km[] = {
            { VK_UP, B_UP }, { VK_DOWN, B_DOWN }, { VK_LEFT, B_LEFT }, { VK_RIGHT, B_RIGHT },
            { 'X', B_CROSS }, { VK_SPACE, B_CROSS }, { 'C', B_CIRCLE }, { 'Z', B_SQUARE }, { 'S', B_TRI },
            { 'Q', B_L1 }, { 'E', B_R1 }, { '1', B_L2 }, { '3', B_R2 },
            { VK_RETURN, B_START }, { VK_BACK, B_SELECT }, { VK_RSHIFT, B_SELECT },
        };
        for (size_t i = 0; i < sizeof km / sizeof km[0]; i++)
            /* the key state now, not as of the last message pump (once per emulated frame, which at 15 frames/s is up to 66 ms old) */
            if (GetAsyncKeyState(km[i].vk) & 0x8000) pressed |= 1u << km[i].b;
    }
    p->lx = p->ly = p->rx = p->ry = 128;
    p->analog = 0;
    if (real && pXInputGetState) {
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
    p->buttons = (uint16_t)~hold_presses(pressed);
}

/* -------------------------------------------------------------- audio */
/* The emulator pushes 44.1 kHz stereo into a timeline ring; a feeder thread
 * keeps the device queue full by reading the timeline at the device's own
 * rate. Whenever the emulator has not delivered enough (it runs below real
 * speed), the player does not fall silent: it jumps back AUD_LOOP frames and
 * plays that stretch again, the last AUD_XFADE frames before the jump
 * crossfaded into the frames it will continue with, so a repeat has no click
 * and the pitch is kept (the tempo follows the game). When the emulator is
 * ahead by more than AUD_MAXLAG frames, the player skips forward the same
 * way. After a second without new samples it fades out. */
#define AUD_BLOCK 512         /* frames per device buffer */
#define AUD_NBUF 6            /* device buffers, at most */
#define AUD_TL 32768          /* timeline ring, frames (a power of two) */
#define AUD_XFADE 256         /* crossfade length at a jump */
#define AUD_LOOP 1536         /* how far a repeat jumps back */
#define AUD_PREBUF 1024       /* frames to have before playing */
#define AUD_MAXLAG 6144       /* skip forward beyond this lead ... */
#define AUD_TARGET 2048       /* ... to this */
#define AUD_DRY 44100         /* frames of repeating before fading out */
static HWAVEOUT g_wo;
static HANDLE g_aev;                        /* the device sets it when a buffer is done */
static WAVEHDR g_hdr[AUD_NBUF];
static int16_t g_abuf[AUD_NBUF][AUD_BLOCK * 2];
static int16_t g_tl[AUD_TL * 2];
static int64_t g_wr, g_pos;                 /* frames written / played, absolute */
static int g_fade, g_fade_off, g_started, g_looping, g_gain;   /* g_gain: 0..AUD_XFADE, a fade-in after silence */
static int64_t g_dry_wr, g_dry;
static CRITICAL_SECTION g_acs;
static volatile LONG g_aq = 4;              /* device buffers kept queued (4: 46 ms), one more after each underrun. With 3
                                            * Windows took only 30500 frames a second and left gaps, with never all three done */

static void audio_gen(int16_t *out, int frames) {   /* with g_acs held */
    for (int n = 0; n < frames; n++, out += 2) {
        int64_t ahead = g_wr - g_pos;
        int l, r;
        if (!g_started) {
            if (ahead < AUD_PREBUF) { out[0] = out[1] = 0; continue; }
            g_started = 1; g_gain = 0; g_fade = 0; g_looping = 0; g_dry = 0; g_dry_wr = g_wr;
        }
        if (!g_fade) {
            if (ahead <= AUD_XFADE) {               /* about to run out: jump back and repeat */
                int64_t back = g_pos < AUD_LOOP ? g_pos : AUD_LOOP;
                if (back >= AUD_XFADE) { g_fade = 1; g_fade_off = (int)-back; g_looping = 1; g_audio_stretched++; }
            } else if (ahead > AUD_MAXLAG) {        /* far ahead: skip forward */
                g_fade = 1; g_fade_off = (int)(ahead - AUD_TARGET); g_audio_drops++;
            }
        }
        {
            const int16_t *a = g_tl + (g_pos & (AUD_TL - 1)) * 2;
            if (g_fade) {
                const int16_t *b = g_tl + ((g_pos + g_fade_off) & (AUD_TL - 1)) * 2;
                int w = g_fade;                     /* 1 .. AUD_XFADE */
                l = (a[0] * (AUD_XFADE - w) + b[0] * w) / AUD_XFADE;
                r = (a[1] * (AUD_XFADE - w) + b[1] * w) / AUD_XFADE;
                if (++g_fade > AUD_XFADE) { g_pos += g_fade_off; g_fade = 0; }
            } else { l = a[0]; r = a[1]; }
        }
        g_pos++;
        if (g_wr != g_dry_wr) { g_dry_wr = g_wr; g_dry = 0; g_looping = 0; }
        else if (g_looping) g_dry++;
        if (g_dry > AUD_DRY - AUD_XFADE * 8) {      /* nothing new for a long time: fade out, then wait for data */
            int64_t k = AUD_DRY - g_dry;
            if (k <= 0) { g_started = 0; out[0] = out[1] = 0; continue; }
            l = (int)(l * k / (AUD_XFADE * 8)); r = (int)(r * k / (AUD_XFADE * 8));
        }
        if (g_gain < AUD_XFADE) { l = l * g_gain / AUD_XFADE; r = r * g_gain / AUD_XFADE; g_gain++; }
        out[0] = (int16_t)l; out[1] = (int16_t)r;
    }
}

static DWORD WINAPI audio_main(LPVOID unused) {
    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    DWORD t0 = GetTickCount();
    int64_t taken = 0;                      /* frames the device has taken since t0 */
    for (int first = 1;; first = 0) {
        int fed = 0, done = 0, under;
        DWORD dt = GetTickCount() - t0;
        for (int i = 0; i < g_aq; i++) done += (g_hdr[i].dwFlags & WHDR_DONE) != 0;
        under = done == g_aq && !first;
        if (dt >= 1000) { under |= taken * 1000 < (int64_t)dt * 44100 * 95 / 100; t0 += dt; taken = 0; }
        if (under) { g_audio_under++; if (g_aq < AUD_NBUF) g_aq++; }
        for (int i = 0; i < g_aq; i++) {
            WAVEHDR *h = &g_hdr[i];
            if (!(h->dwFlags & WHDR_DONE)) continue;
            EnterCriticalSection(&g_acs);
            audio_gen(g_abuf[i], AUD_BLOCK);
            LeaveCriticalSection(&g_acs);
            if (test_run()) memset(g_abuf[i], 0, sizeof g_abuf[i]);
            if (h->dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(g_wo, h, sizeof *h);
            h->dwFlags = 0;
            waveOutPrepareHeader(g_wo, h, sizeof *h);
            waveOutWrite(g_wo, h, sizeof *h);
            fed = 1; taken += AUD_BLOCK;
        }
        if (!fed) WaitForSingleObject(g_aev, 20);
    }
    return 0;
}

static void audio_init(void) {
    WAVEFORMATEX wf;
    memset(&wf, 0, sizeof wf);
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 2;
    wf.nSamplesPerSec = 44100;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = 4;
    wf.nAvgBytesPerSec = 44100 * 4;
    g_aev = CreateEventA(NULL, FALSE, FALSE, NULL);
    MMRESULT mr = waveOutOpen(&g_wo, WAVE_MAPPER, &wf, (DWORD_PTR)g_aev, 0, CALLBACK_EVENT);
    if (mr != MMSYSERR_NOERROR) { LOG("audio: waveOutOpen failed (%u)", mr); g_wo = 0; return; }
    g_audio_ok = 1;
    LOG("audio: device opened (44100 Hz stereo)%s", test_run() ? ", silent: test run" : "");
    InitializeCriticalSection(&g_acs);
    for (int i = 0; i < AUD_NBUF; i++) {
        g_hdr[i].lpData = (LPSTR)g_abuf[i];
        g_hdr[i].dwBufferLength = AUD_BLOCK * 4;
        g_hdr[i].dwFlags = WHDR_DONE;
    }
    CreateThread(NULL, 0, audio_main, NULL, 0, NULL);
}

void host_audio_push(const int16_t *s, int frames) {
    for (int i = 0; i < frames * 2; i++) { int a = s[i] < 0 ? -s[i] : s[i]; if (a > g_audio_peak) g_audio_peak = a; }
    if (!g_wo || g_fast_forward || g_turbo) return;
    EnterCriticalSection(&g_acs);
    if (g_wr - g_pos > AUD_TL / 2) { g_pos = g_wr - AUD_TARGET; g_fade = 0; }   /* the player was starved of CPU: catch up */
    for (int i = 0; i < frames; i++, g_wr++) {
        g_tl[(g_wr & (AUD_TL - 1)) * 2] = s[i * 2];
        g_tl[(g_wr & (AUD_TL - 1)) * 2 + 1] = s[i * 2 + 1];
    }
    g_audio_lag = (int)(g_wr - g_pos) + g_aq * AUD_BLOCK;
    LeaveCriticalSection(&g_acs);
}

/* Native crashes (e.g. stack overflow in generated code): log where, then
 * exit. Offsets are relative to the exe; resolve them with the .map file the
 * build writes next to it. */
/* the exe's link stamp (PE TimeDateStamp: with /Brepro a hash of the image); the .map of the same link says it on its
 * "Timestamp is" line, so a map from another build can be told apart */
static uint32_t exe_stamp(void) {
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    return ((IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew))->FileHeader.TimeDateStamp;
}
/* PSX_PROFILE=1: sampling profiler. A thread samples the main thread's
 * instruction pointer every millisecond; at exit the histogram goes to
 * profile.txt ("exe-offset count" per 16-byte bucket, "code count" or "code:name count" for generated code), resolved by
 * tools/profile.py against the build's .map file. */
static uint32_t *g_prof;
static size_t g_prof_n;
static HANDLE g_prof_thread_main;
static volatile LONG g_prof_on;
static struct { uintptr_t base; size_t len; uint32_t n; const char *name; } g_prof_code[4];   /* generated code areas */
static int g_prof_ncode;
void host_prof_code_named(const void *base, size_t len, const char *name) {
    if (g_prof_ncode < 4) { g_prof_code[g_prof_ncode].base = (uintptr_t)base; g_prof_code[g_prof_ncode].len = len; g_prof_code[g_prof_ncode].name = name; g_prof_ncode++; }
}
void host_prof_code(const void *base, size_t len) { host_prof_code_named(base, len, NULL); }
/* samples outside the exe: which module they were in, and the exe code that
 * called into it (found by scanning the stack) */
#define PROF_MODS 32
static struct { uintptr_t lo, hi; uint32_t n; } g_prof_mod[PROF_MODS];
static int g_prof_nmod;
static uint32_t *g_prof_via;    /* per 16-byte exe bucket: outside samples called from here */
static uint32_t g_prof_via_code, g_prof_via_none;
static uintptr_t g_prof_stack_hi;   /* the top of the main thread's stack */
static void prof_outside(CONTEXT *ctx, uintptr_t base) {
    int m = 0;
    while (m < g_prof_nmod && (ctx->Rip < g_prof_mod[m].lo || ctx->Rip >= g_prof_mod[m].hi)) m++;
    if (m == g_prof_nmod && m < PROF_MODS) {   /* VirtualQuery only: no loader lock while the main thread is stopped */
        MEMORY_BASIC_INFORMATION mi;
        if (VirtualQuery((void *)ctx->Rip, &mi, sizeof mi) && mi.Type == MEM_IMAGE) {
            IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((char *)mi.AllocationBase + ((IMAGE_DOS_HEADER *)mi.AllocationBase)->e_lfanew);
            g_prof_mod[m].lo = (uintptr_t)mi.AllocationBase;
            g_prof_mod[m].hi = g_prof_mod[m].lo + nt->OptionalHeader.SizeOfImage;
        } else {
            g_prof_mod[m].lo = ctx->Rip & ~(uintptr_t)0xFFF;   /* not an image: one page */
            g_prof_mod[m].hi = g_prof_mod[m].lo + 0x1000;
        }
        g_prof_nmod++;
    }
    if (m < g_prof_nmod) g_prof_mod[m].n++;
    /* the caller: the first word on the stack that is a return address into the exe (just after a CALL) or the
     * generated code. A stack scan, not an unwind: the unwinder takes the loader's lock, which a stopped main
     * thread may hold. */
    for (uintptr_t sp = ctx->Rsp & ~(uintptr_t)7; sp + 8 <= g_prof_stack_hi && sp < ctx->Rsp + 16384; sp += 8) {
        uintptr_t ra = *(const uintptr_t *)sp, o = (ra - base) >> 4;
        const uint8_t *q = (const uint8_t *)ra;
        if (o && o < g_prof_n && ra - base >= 0x1000 + 6) {
            if (q[-5] == 0xE8 || (q[-6] == 0xFF && (q[-5] & 0x38) == 0x10) || (q[-2] == 0xFF && (q[-1] & 0x38) == 0x10)
                || (q[-3] == 0xFF && (q[-2] & 0x38) == 0x10)) { g_prof_via[o]++; return; }
        }
        for (int c = 0; c < g_prof_ncode; c++)
            if (ra - g_prof_code[c].base < g_prof_code[c].len) { g_prof_via_code++; return; }
    }
    g_prof_via_none++;
}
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
            int c = 0;
            while (c < g_prof_ncode && ctx.Rip - g_prof_code[c].base >= g_prof_code[c].len) c++;
            if (c < g_prof_ncode) g_prof_code[c].n++;
            else if (o < g_prof_n) g_prof[o]++;
            else { g_prof[0]++; prof_outside(&ctx, base); }   /* outside the exe (system DLLs, drivers) */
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
    fprintf(f, "exe %08x\n", exe_stamp());   /* tools/profile.py checks it against the map's */
    for (size_t i = 0; i < g_prof_n; i++)
        if (g_prof[i]) fprintf(f, "%llX %u\n", (unsigned long long)(i << 4), g_prof[i]);
    for (int c = 0; c < g_prof_ncode; c++)   /* generated code (host_prof_code): "code n", or "code:name n" */
        if (g_prof_code[c].n) fprintf(f, g_prof_code[c].name ? "code:%s %u\n" : "code%s %u\n", g_prof_code[c].name ? g_prof_code[c].name : "", g_prof_code[c].n);
    /* samples outside the exe: "mod:<dll> n" per module, "via <exe offset> n" for the exe code that called out */
    for (int m = 0; m < g_prof_nmod; m++)
        if (g_prof_mod[m].n) {
            char path[MAX_PATH], *nm = path;
            if (GetModuleFileNameA((HMODULE)g_prof_mod[m].lo, path, sizeof path)) { char *sl = strrchr(path, '\\'); if (sl) nm = sl + 1; }
            else snprintf(path, sizeof path, "(not a module)");
            fprintf(f, "mod:%s %u\n", nm, g_prof_mod[m].n);
        }
    for (size_t i = 0; i < g_prof_n; i++)
        if (g_prof_via[i]) fprintf(f, "via %llX %u\n", (unsigned long long)(i << 4), g_prof_via[i]);
    if (g_prof_via_code) fprintf(f, "via code %u\n", g_prof_via_code);
    if (g_prof_via_none) fprintf(f, "via none %u\n", g_prof_via_none);
    fclose(f);
}
static void prof_start(void) {
    const char *e = getenv("PSX_PROFILE");
    if (!e || *e != '1') return;
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    g_prof_n = nt->OptionalHeader.SizeOfImage >> 4;
    g_prof = calloc(g_prof_n, sizeof *g_prof);
    g_prof_via = calloc(g_prof_n, sizeof *g_prof_via);
    { ULONG_PTR lo, hi; GetCurrentThreadStackLimits(&lo, &hi); g_prof_stack_hi = hi; }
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
    log_msg("NATIVE CRASH: code %08lX at exe+%llX (exe stamp %08x: the .map with \"Timestamp is %08x\")", ep->ExceptionRecord->ExceptionCode,
            (unsigned long long)(at - base), exe_stamp(), exe_stamp());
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
    if (g_core && g_core->crash_report) g_core->crash_report();
    return EXCEPTION_EXECUTE_HANDLER;
}

static const char *g_tty_arg;   /* --tty <file>: text output of the program */
/* the console that runs a platform's games (GameInfo.platform) */
int library_choose(const char *disc_arg, const char *game_arg, char *disc_out, int n);   /* library.c */

const char *host_tty_path(void) { return g_tty_arg; }
static const Core *core_for_platform(int platform) {
    switch (platform) {
    case PLATFORM_PS1: return &ps1_core;
    case PLATFORM_PS2: return &ps2_core;
    }
    return NULL;
}
static const Core *const g_cores[] = { &ps1_core, &ps2_core };
#define N_CORES ((int)(sizeof g_cores / sizeof g_cores[0]))

int main(int argc, char **argv) {
    ULONG guarantee = 64 * 1024;
    SetThreadStackGuarantee(&guarantee);
    SetUnhandledExceptionFilter(crash_filter);
    GetModuleFileNameA(NULL, g_exe_dir, MAX_PATH);
    char *sl = strrchr(g_exe_dir, '\\');
    if (sl) *sl = 0;
    QueryPerformanceFrequency(&qpf);
    timeBeginPeriod(1);

    const char *disc_arg = NULL, *game_arg = NULL;
    load_settings();
    for (int c = 0; c < N_CORES; c++) if (g_cores[c]->settings) g_cores[c]->settings();
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--tty") && i + 1 < argc) g_tty_arg = argv[i + 1];   /* a core still consumes it */
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) { g_exit_after = atoi(argv[++i]); g_frames_given = 1; }
        else if (!strcmp(argv[i], "--save-state") && i + 1 < argc) g_state_save_path = argv[++i];
        else if (!strcmp(argv[i], "--save-at") && i + 1 < argc) g_state_save_at = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--load-state") && i + 1 < argc) g_state_load_path = argv[++i];
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) g_shot_every = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) g_log_level = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--fast")) g_turbo = 1;
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) parse_script(argv[++i]);
        else if (!strcmp(argv[i], "--renderer") && i + 1 < argc) g_want_hw = _stricmp(argv[++i], "software") != 0;
        else if (!strcmp(argv[i], "--adapter") && i + 1 < argc) snprintf(g_adapter, sizeof g_adapter, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) game_arg = argv[++i];
        else {
            int taken = 0;
            for (int c = 0; c < N_CORES && !taken; c++)
                if (g_cores[c]->option) taken = g_cores[c]->option(argc, argv, &i);
            if (!taken) disc_arg = argv[i];
        }
    }

    /* which game: a program file or a disc on the command line, --game <id>,
     * or the picker. A bare PS-X EXE runs with an empty drive. */
    char disc_path[MAX_PATH];
    disc_path[0] = 0;
    for (int c = 0; c < N_CORES && !g_core; c++)   /* "" when there is no file: only options such as --ps2-elf can take it */
        if (g_cores[c]->open_file && g_cores[c]->open_file(disc_arg ? disc_arg : "")) g_core = g_cores[c];
    if (!g_core) {
        if (!library_choose(disc_arg, game_arg, disc_path, sizeof disc_path)) return 0;
        g_core = core_for_platform(g_game->platform);
        if (!g_core) host_fatal("This kind of game is not supported.");
    }
    g_frame = calloc((size_t)4096 * 2048, 4);
    prof_start();
    if (!g_core->boot(disc_path)) return 1;   /* the core has reported why */

    HMODULE xi = LoadLibraryA("xinput1_4.dll");
    if (!xi) xi = LoadLibraryA("xinput9_1_0.dll");
    if (xi) pXInputGetState = (XInputGetStateFn)GetProcAddress(xi, "XInputGetState");
    create_window();
    d3d_set_adapter(g_adapter);
    g_d3d = d3d_init(g_hwnd);
    if (g_core->video_start) g_core->video_start(g_d3d);
    audio_init();

    if (g_state_load_path) {
        if (!g_core->state_load) host_fatal("This console has no save states.");
        if (!g_core->state_load(g_state_load_path)) host_fatal("The save state could not be loaded (the log says why).");
        if (g_exit_after) g_exit_after += g_frame_no;   /* --frames counts on from the state's frame */
    }
    if (g_state_save_path && g_state_save_at < 0) {   /* --save-state alone: at the last frame */
        if (g_exit_after) g_state_save_at = g_exit_after;
        else LOG("state: --save-state needs --save-at or --frames: nothing will be saved");
    }
    if (g_state_save_path && g_state_save_at >= 0 && g_state_save_at <= g_frame_no) LOG("state: --save-at %d is not after the start frame %d: nothing will be saved", g_state_save_at, g_frame_no);
    if (!g_turbo) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);   /* paced play: background work does not hold it up */
    g_core->run();
    if (g_core->shutdown) g_core->shutdown();
    return 0;
}

int WINAPI WinMain(HINSTANCE a, HINSTANCE b, LPSTR cmd, int show) {
    return main(__argc, __argv);
}
