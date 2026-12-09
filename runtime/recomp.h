/* PS1 static recompilation - runtime interface shared by generated code. */
#pragma once
#include <stdint.h>
#include <string.h>

#ifdef _MSC_VER
#pragma warning(disable : 4102 4100 4189 4244 4146)
#define FORCEINLINE __forceinline
#else
#define FORCEINLINE inline __attribute__((always_inline))
#endif

typedef struct CPU {
    uint32_t r[32];
    uint32_t hi, lo;
    uint32_t cop0[32];
    uint64_t cyc;   /* elapsed CPU cycles (33.8688 MHz) */
    uint64_t evt;   /* cycle of next scheduled hardware event */
} CPU;

typedef void (*RecompFn)(CPU *c);
typedef struct FuncEntry { uint32_t addr; RecompFn fn; } FuncEntry;

extern CPU g_cpu;
extern uint8_t g_ram[0x200000];
extern uint8_t g_scratch[0x400];
extern int g_cache_isolated;


/* Overlay module: code the game loads from disc, recompiled ahead of time.
 * Installed only while RAM holds exactly the instructions it was compiled
 * from (the words in `spans`, all inside [lo, hi)). */
typedef struct Overlay {
    const char *name;
    uint32_t lo, hi;          /* bounds of the spans */
    uint64_t hash;            /* ov_hash() of the words in the spans */
    uint32_t probe_addr[8], probe_val[8];  /* cheap pre-check */
    int nfuncs;
    const FuncEntry *funcs;
    int nspans;
    const uint32_t (*spans)[2];   /* [start, end) guest addresses */
} Overlay;
/* The running game, identified from the disc (library.c). Nothing about a
 * game is built into the exe: the boot executable is read from the disc and
 * runs in the interpreter. An optional profile (profiles\*.ini, matched by the
 * boot executable's SHA-1) adds a title and hints. The function and overlay
 * tables are for translated code (empty until the built-in translator). */
enum { PLATFORM_PS1 = 1, PLATFORM_PS2 = 2 };
typedef struct GameInfo {
    int platform;
    char serial[24];                   /* e.g. SLES-12345: saves, logs, --game */
    char title[128], release[128];
    char profile_id[64];               /* matching profile, or empty */
    char boot[96];                     /* boot executable path on the disc */
    char sha1[41];                     /* of the boot executable */
    uint32_t stack;                    /* SYSTEM.CNF STACK, or 0 */
    int need_sbi;                      /* profile: LibCrypt data required */
    uint32_t entry, gp, text_lo, text_hi;   /* from the PS-X EXE header */
    int func_count;
    const FuncEntry *funcs;
    int overlay_count;
    const Overlay *const *overlays;
} GameInfo;
extern GameInfo *g_game;

#define g_funcs        (g_game->funcs)
#define g_func_count   (g_game->func_count)
#define g_exe_entry    (g_game->entry)
#define g_exe_gp       (g_game->gp)
#define g_exe_text_lo  (g_game->text_lo)
#define g_exe_text_hi  (g_game->text_hi)
#define g_overlays     (g_game->overlays)
#define g_overlay_count (g_game->overlay_count)
#define g_game_id      (g_game->serial)
#define g_game_title   (g_game->title)
#define g_game_exe     (g_game->boot)
#define g_game_need_sbi (g_game->need_sbi)

/* Write watch over the RAM holding installed overlay code (RAM offsets).
 * A write there marks the overlays for re-verification. */
extern uint32_t g_watch_lo, g_watch_len;
extern int g_ov_dirty;
#define WATCH(q) do { if ((uint32_t)((q) - g_watch_lo) < g_watch_len) g_ov_dirty = 1; } while (0)

/* Memory-mapped I/O (slow path) */
uint32_t io_read(uint32_t paddr, int size);
void io_write(uint32_t paddr, uint32_t v, int size);

/* Average CPU cost per instruction in 1/256 cycles (R3000A + RAM stalls). */
extern uint32_t g_cpi;
#define ADD_CYC(c, n) ((c)->cyc += ((uint64_t)(n) * g_cpi) >> 8)
#define CHECK_EVENTS(c) do { if ((c)->cyc >= (c)->evt) run_events(c); } while (0)
void run_events(CPU *c);
uint64_t sched_next(void);   /* cycle of the next scheduled event */

static FORCEINLINE uint32_t mem_r32(uint32_t a) {
    uint32_t p = a & 0x1FFFFFFF, v;
    if (p < 0x800000) { memcpy(&v, g_ram + (p & 0x1FFFFC), 4); return v; }
    if ((p & 0xFFFFFC00) == 0x1F800000) { memcpy(&v, g_scratch + (p & 0x3FC), 4); return v; }
    return io_read(p, 4);
}
static FORCEINLINE uint32_t mem_r16(uint32_t a) {
    uint32_t p = a & 0x1FFFFFFF; uint16_t v;
    if (p < 0x800000) { memcpy(&v, g_ram + (p & 0x1FFFFE), 2); return v; }
    if ((p & 0xFFFFFC00) == 0x1F800000) { memcpy(&v, g_scratch + (p & 0x3FE), 2); return v; }
    return io_read(p, 2) & 0xFFFF;
}
static FORCEINLINE uint32_t mem_r8(uint32_t a) {
    uint32_t p = a & 0x1FFFFFFF;
    if (p < 0x800000) return g_ram[p & 0x1FFFFF];
    if ((p & 0xFFFFFC00) == 0x1F800000) return g_scratch[p & 0x3FF];
    return io_read(p, 1) & 0xFF;
}
static FORCEINLINE void mem_w32(uint32_t a, uint32_t v) {
    uint32_t p = a & 0x1FFFFFFF;
    if (p < 0x800000) { if (!g_cache_isolated) { memcpy(g_ram + (p & 0x1FFFFC), &v, 4); WATCH(p & 0x1FFFFC); } return; }
    if ((p & 0xFFFFFC00) == 0x1F800000) { memcpy(g_scratch + (p & 0x3FC), &v, 4); return; }
    io_write(p, v, 4);
}
/* SH/SB take the CPU's whole 32-bit register. RAM and the scratchpad keep
 * the low 16/8 bits. io_write gets the whole value: on the console the CPU
 * puts the full register on the bus, so a 32-bit I/O register can store all
 * of it. Each device decides what a narrow store keeps. */
static FORCEINLINE void mem_w16(uint32_t a, uint32_t v) {
    uint32_t p = a & 0x1FFFFFFF;
    uint16_t h = (uint16_t)v;
    if (p < 0x800000) { if (!g_cache_isolated) { memcpy(g_ram + (p & 0x1FFFFE), &h, 2); WATCH(p & 0x1FFFFC); } return; }
    if ((p & 0xFFFFFC00) == 0x1F800000) { memcpy(g_scratch + (p & 0x3FE), &h, 2); return; }
    io_write(p, v, 2);
}
static FORCEINLINE void mem_w8(uint32_t a, uint32_t v) {
    uint32_t p = a & 0x1FFFFFFF;
    if (p < 0x800000) { if (!g_cache_isolated) { g_ram[p & 0x1FFFFF] = (uint8_t)v; WATCH(p & 0x1FFFFC); } return; }
    if ((p & 0xFFFFFC00) == 0x1F800000) { g_scratch[p & 0x3FF] = (uint8_t)v; return; }
    io_write(p, v, 1);
}

static FORCEINLINE uint32_t op_lwl(uint32_t rt, uint32_t addr) {
    uint32_t w = mem_r32(addr & ~3u), s = (addr & 3) * 8;
    return (rt & (0x00FFFFFFu >> s)) | (w << (24 - s));
}
static FORCEINLINE uint32_t op_lwr(uint32_t rt, uint32_t addr) {
    uint32_t w = mem_r32(addr & ~3u), s = (addr & 3) * 8;
    return (s == 0) ? w : ((rt & (0xFFFFFF00u << (24 - s))) | (w >> s));
}
static FORCEINLINE void op_swl(uint32_t rt, uint32_t addr) {
    uint32_t w = mem_r32(addr & ~3u), s = (addr & 3) * 8;
    w = (s == 24) ? rt : ((w & (0xFFFFFF00u << s)) | (rt >> (24 - s)));
    mem_w32(addr & ~3u, w);
}
static FORCEINLINE void op_swr(uint32_t rt, uint32_t addr) {
    uint32_t w = mem_r32(addr & ~3u), s = (addr & 3) * 8;
    w = (s == 0) ? rt : ((w & (0x00FFFFFFu >> (24 - s))) | (rt << s));
    mem_w32(addr & ~3u, w);
}

static FORCEINLINE void op_div(CPU *c, uint32_t a, uint32_t b) {
    int32_t n = (int32_t)a, d = (int32_t)b;
    if (d == 0) { c->hi = a; c->lo = (n >= 0) ? 0xFFFFFFFFu : 1u; }
    else if (a == 0x80000000u && d == -1) { c->hi = 0; c->lo = 0x80000000u; }
    else { c->lo = (uint32_t)(n / d); c->hi = (uint32_t)(n % d); }
}
static FORCEINLINE void op_divu(CPU *c, uint32_t a, uint32_t b) {
    if (b == 0) { c->hi = a; c->lo = 0xFFFFFFFFu; }
    else { c->lo = a / b; c->hi = a % b; }
}

void op_rfe(CPU *c);
void cop0_write(CPU *c, int reg, uint32_t v);
void do_syscall(CPU *c, uint32_t pc);
void do_break(CPU *c, uint32_t pc);
void bad_insn(CPU *c, uint32_t pc, uint32_t insn);
void call_addr(CPU *c, uint32_t addr);
void jump_addr(CPU *c, uint32_t addr, uint32_t entry_ra);

/* GTE (cop2) */
uint32_t gte_read_data(int r);
uint32_t gte_read_ctrl(int r);
void gte_write_data(int r, uint32_t v);
void gte_write_ctrl(int r, uint32_t v);
void gte_command(uint32_t op);
