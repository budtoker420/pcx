/* The host: what is the same whichever console runs (window, fullscreen,
 * D3D11/GDI presentation, keyboard and XInput, audio output, frame pacing,
 * --shot screenshots, profiler, crash filter, ini and data paths, logging),
 * and the Core interface through which a console plugs into it.
 *
 * A core never touches the window or the devices. The host asks it for the
 * picture (present), tells it when a frame is done, and the core calls back
 * the host_* functions below (audio, pad, pacing, paths). Console code may
 * include this header without any other runtime header. */
#pragma once
#include <stdint.h>
#include <stdio.h>

/* logging (host.c): <exe dir>\logs\<serial>\<serial>.log */
extern int g_log_level;
void log_msg(const char *fmt, ...);
#define LOG(...) do { if (g_log_level) log_msg(__VA_ARGS__); } while (0)
#define LOGN(n, ...) do { if (g_log_level >= (n)) log_msg(__VA_ARGS__); } while (0)

/* pad: bit set = released, PS1 button order (host.c maps keyboard and XInput) */
typedef struct PadState { uint16_t buttons; uint8_t lx, ly, rx, ry; int analog; } PadState;

/* ---- services the host gives a core */
void host_poll(PadState *p0);
void host_picture_shown(void);                 /* the displayed image changed: a short key press is held until the game has drawn 2 */
double host_picture_wait_ms(void);             /* stats: how long the main thread waited for a deferred picture since the last call */
void host_present(void);                       /* the core's frame is ready: present it */
void host_audio_push(const int16_t *stereo, int frames);   /* 44.1 kHz */
void host_frame_pace(void);                    /* once per emulated video frame */
int host_quit_requested(void);
const char *host_data_path(const char *name);  /* <exe dir>\logs\<game id>\name */
const char *host_data_file(const char *ext);   /* <exe dir>\logs\<game id>\<game id><ext> */
const char *host_save_path(const char *name);  /* <exe dir>\saves\<game id>\name */
const char *host_ini_path(void);               /* <exe dir>\pcx.ini */
const char *host_exe_dir(void);
int host_ini_int(const char *section, const char *key, int def);
void host_ini_str(const char *section, const char *key, const char *def, char *out, int n);
void host_ini_set_int(const char *section, const char *key, int v);
int host_want_hw(void);                        /* [video] renderer = hardware (not --renderer software) */
int host_headless(void);                       /* --fast: no window shown, no pacing, no dialogs */
void host_fatal(const char *msg);              /* log, show it (not when headless), exit(1) */
void host_write_bmp(const char *path, const uint32_t *px, int w, int h);   /* 0x00RRGGBB */
void host_leave_fullscreen(void);
void host_clear_keys(void);
void host_message_box(const char *msg);        /* warning dialog (not when headless) */
void host_prof_code(const void *base, size_t len);   /* PSX_PROFILE: count samples in generated code separately */
void host_prof_code_named(const void *base, size_t len, const char *name);   /* the same, reported under its own name */
extern int g_frame_no;                         /* frames presented (debug logs use it) */

/* save states: the host's part of what a game sees (the frame counter, held key presses); a core stores it in
 * its state file. --input scripts count absolute frames, so they carry on after a loaded state. */
typedef struct HostState {
    int32_t frame_no;
    uint32_t pic_count; int32_t pic_reported;
    uint16_t hold_prev, hold_held; uint32_t hold_pic_at[16]; int32_t hold_frame_at[16];
} HostState;
void host_state_get(HostState *s);
void host_state_set(const HostState *s);

/* What a core hands back from present(). */
typedef struct HostFrame {
    uint32_t *px;        /* host-owned buffer, room for 4096 x 2048 pixels, 0x00RRGGBB */
    int w, h;            /* size of the picture */
    double aspect;       /* display aspect ratio */
    int presented;       /* the core showed the picture itself (e.g. a GPU path): skip the blit */
    char info[96];       /* shown in the --shot log line */
    int may_defer;       /* set by the host: it can show the picture later, from a thread of its own */
    int (*finish)(const struct HostFrame *f);   /* set by a core that then returns before px is complete (w, h, aspect and
                            info are final): called once on that thread, returns when px is, 1 when the picture is a new
                            one (the host then does host_picture_shown's part itself). present is not called again before. */
} HostFrame;

/* ---- a console. Every hook but name and boot may be NULL. */
typedef struct Core {
    const char *name;
    uint32_t clock_hz;                         /* frame_cycles() counts in this clock */
    int  (*open_file)(const char *path);       /* command-line file that is not a disc (PS-X EXE): 1 if taken */
    int  (*option)(int argc, char **argv, int *i);   /* command-line option at argv[*i]: 1 if consumed (advance *i past values) */
    void (*settings)(void);                    /* read pcx.ini, before the command line */
    int  (*boot)(const char *disc_path);       /* machine up, program loaded; 0 after reporting an error */
    void (*video_start)(int d3d_ok);           /* the window and D3D11 exist: start the renderer */
    void (*run)(void);                         /* run the program; returns when it ends */
    void (*present)(HostFrame *f, int capture);   /* produce the frame; capture: a --shot frame is due */
    void (*post_present)(int frame);           /* after the window was serviced, before the count moves on */
    void (*frame_done)(int frame);             /* after the frame counter moved on and shots were taken */
    void (*shot)(int frame);                   /* extra --shot files (host_data_path) */
    int  (*hotkey)(int vk, int repeat);        /* key pressed: 1 if handled */
    uint32_t (*frame_cycles)(void);            /* clocks in one video frame (pacing) */
    void (*stats)(char *out, int n);           /* one line for the status log */
    void (*crash_report)(void);                /* native crash: log the core's state */
    void (*shutdown)(void);
    void (*title_info)(char *out, int n);      /* short text for the title bar (may be NULL), called once a second before stats */
    int  (*state_save)(const char *path);      /* save state at a frame boundary (inside host_present): 1 = written */
    int  (*state_load)(const char *path);      /* load one (after boot, or inside host_present): 1 = loaded; on 0 the machine is as before */
} Core;

extern const Core ps1_core;   /* runtime/ps1_core.c */
extern const Core ps2_core;   /* runtime/ps2/ps2_core.c: not implemented yet */
