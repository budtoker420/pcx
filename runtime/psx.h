/* Internal runtime interfaces between the hardware replacement modules. */
#pragma once
#include "recomp.h"
#include <stdio.h>
#include <stdlib.h>

#define CPU_HZ 33868800u
/* Video timing (timers.c): PAL 314 lines of 3406 video clocks (53.203425 MHz),
 * about 49.76 frames per second; NTSC 263 lines of 3413 video clocks
 * (53.693175 MHz), about 59.8 frames per second. */
#define NTSC_LINES 263
#define NTSC_CYCLES_PER_LINE 2153

#define MAGIC_RET 0xBFC0FFF0u              /* return address for host->guest calls */

/* logging */
extern int g_log_level;
void log_msg(const char *fmt, ...);
void fatal(const char *fmt, ...);
#define LOG(...) do { if (g_log_level) log_msg(__VA_ARGS__); } while (0)
#define LOGN(n, ...) do { if (g_log_level >= (n)) log_msg(__VA_ARGS__); } while (0)

/* scheduler */
enum { EV_VBLANK, EV_TIMER0, EV_TIMER1, EV_TIMER2, EV_CDROM, EV_CDREAD, EV_DMA, EV_SPU, EV_SIO, EV_CARD, EV_GPU, EV_COUNT };
typedef void (*EventFn)(uint64_t when);
void sched_init(void);
void sched_set(int id, uint64_t when, EventFn fn);
void sched_cancel(int id);

/* interrupts */
enum { IRQ_VBLANK = 0, IRQ_GPU = 1, IRQ_CDROM = 2, IRQ_DMA = 3, IRQ_TMR0 = 4, IRQ_TMR1 = 5,
       IRQ_TMR2 = 6, IRQ_PAD = 7, IRQ_SIO = 8, IRQ_SPU = 9, IRQ_PIO = 10 };
extern uint32_t g_istat, g_imask;
void irq_raise(int n);
void irq_check_soon(void);

/* cpu.c */
void cpu_init(void);
void cpu_call(CPU *c, uint32_t addr);     /* host calls guest function */
RecompFn func_lookup(uint32_t addr);
void cpu_code_loaded(uint32_t addr, uint32_t len);   /* new code in RAM (Load/LoadExec) */
void exception_irq(CPU *c);

/* bios.c */
void bios_init(void);
int bios_entry(uint32_t addr);            /* a call/jump here enters the BIOS */
int bios_call(CPU *c, uint32_t addr);     /* addr: A0h/B0h/C0h or a BIOS function's address */
void bios_irq(CPU *c);                    /* runs chain + hooks; may longjmp */
void bios_vblank_pads(void);
int bios_vector_patched(void);            /* game installed its own 80000080h handler */
uint32_t bios_unresolved_hook(void);      /* game's A(40h) table entry at 300h, else 0 */
void bios_change_thread_tcb(CPU *c, uint32_t tcb);
void bios_deliver_event(uint32_t cls, uint32_t spec);
int cpu_in_custom_exception(void);
void cpu_exception_return(CPU *c);        /* leave the game's handler (longjmp) */

/* dma.c / mem.c */
void dma_write(uint32_t reg, uint32_t v);
uint32_t dma_read(uint32_t reg);
int dma_busy(int ch);                     /* channel started and moving data (not waiting) */
void dma_spu_request(void);               /* SPU transfer mode changed: a waiting DMA4 may run */

/* timers.c */
void timers_init(void);
uint32_t timers_read(uint32_t reg);
void timers_write(uint32_t reg, uint32_t v);
int video_line(void);
uint64_t video_frame(void);
int video_pal(void);                      /* 1 = PAL timing (~49.76 Hz), 0 = NTSC (~59.8 Hz) */
uint32_t video_frame_cycles(void);        /* CPU cycles per video frame */
void video_set_mode(uint32_t gp1_08);     /* GP1(08h) written: PAL/NTSC, dot clock */

/* gpu.c */
void gpu_init(void);
void gpu_gp0(uint32_t v);
void gpu_gp1(uint32_t v);
uint32_t gpu_read(void);
uint32_t gpu_stat(void);
uint64_t gpu_dma_request_at(void);       /* DMA pacing: when the GPU asks for the next block (0: now) */
void gpu_vblank(void);
extern uint16_t g_vram[512 * 1024];
typedef struct GpuDisplay { int x, y, w, h, depth24, enabled, interlace; } GpuDisplay;
void gpu_get_display(GpuDisplay *d);
void gpu_set_scale(int s);
const uint16_t *gpu_display_buffer(int *scale, int *stride);

/* cdrom.c */
int cdrom_open(const char *cue_or_bin);
void cdrom_init(void);
uint8_t cdrom_read(uint32_t reg);
void cdrom_write(uint32_t reg, uint8_t v);
uint32_t cdrom_dma_read(void);
int cdrom_read_raw_sector(uint32_t lba, uint8_t *out2352);
void cdrom_mix_audio(int16_t *out, int frames);  /* XA/CDDA output, called by SPU */
extern uint32_t g_cd_audio_mix_l, g_cd_audio_mix_r;

/* spu.c */
void spu_init(void);
uint16_t spu_read(uint32_t reg);
void spu_write(uint32_t reg, uint16_t v);
void spu_dma_write(uint32_t v);
uint32_t spu_dma_read(void);
int spu_dma_request(int to_spu);          /* the SPU requests DMA4 data in this direction */
void spu_run(uint64_t now);               /* generate samples up to now */

/* sio.c */
uint32_t sio_read(uint32_t reg, int size);
void sio_write(uint32_t reg, uint32_t v, int size);

/* gte.c */
void gte_init(void);

/* memtime.c: memory access timing, pcx.ini [timing] memory (on by default) */
extern int g_timing_mem;                  /* 1: loads and stores take their wait states */
extern int g_mt_uncached;                 /* instruction cache off (cache control bit 11) */
void mt_load(CPU *c, uint32_t addr, int bytes);   /* bytes 1-4 */
void mt_store(CPU *c, uint32_t addr, int bytes);
void mt_fetch(CPU *c, uint32_t pc);       /* uncached instruction fetch */
void mt_ctrl_changed(const uint32_t *memctrl);
void mt_cache_ctrl(uint32_t v);
/* instruction cache, pcx.ini [timing] cpu (on by default) */
extern int g_timing_cpu;                  /* 1: instruction cache misses take their time */
uint32_t mt_ifetch(CPU *c, uint32_t pc);  /* cached fetch: charges a miss, returns where to check next */
extern uint32_t g_ic_tag[256];            /* line tags: physical address bits 12-31 */
extern uint8_t g_ic_valid[256];           /* valid bit per word of each line */
void mt_icache_flush(void);

/* mdec.c */
uint32_t mdec_read(uint32_t reg);
void mdec_write(uint32_t reg, uint32_t v);

/* host platform (main.c) */
typedef struct PadState { uint16_t buttons; uint8_t lx, ly, rx, ry; int analog; } PadState;
int sio_pad2_poll(PadState *p);           /* controller port 2 (XInput controller 2): 1 if connected */
void host_poll(PadState *p0);
void host_present(void);
void host_audio_push(const int16_t *stereo, int frames);
void host_frame_pace(void);
int host_quit_requested(void);
const char *host_data_path(const char *name);
const char *host_data_file(const char *ext);   /* <exe dir>\<game id>\<game id><ext> */
const char *host_save_path(const char *name);  /* <exe dir>\saves\<game id>\name */
const char *host_ini_path(void);               /* <exe dir>\pcx.ini */
const char *host_exe_dir(void);

/* library.c: find the user's discs, identify them, let the user pick one */
int library_choose(const char *disc_arg, const char *game_arg, char *disc_out, int n);
int library_read_boot(const char *image, uint8_t **out, uint32_t *size);   /* g_game's boot exe */

/* game profiles compiled into the exe (generated from games\<id>\profile.ini) */
typedef struct EmbeddedProfile { const char *id, *title, *release, *sha1; int need_sbi; } EmbeddedProfile;
extern const EmbeddedProfile g_embedded_profiles[];
extern const int g_embedded_profile_count;
void overlay_flush(void);
void cpu_crash_report(void);
void overlay_stats(char *out, int n);
