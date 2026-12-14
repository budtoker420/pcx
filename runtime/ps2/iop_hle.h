/* Internal declarations of the IOP's HLE kernel (iop_hle*.c, iop_thread.c).
 * Numbers (library function ids, error codes, structure layouts) are the
 * public ps2sdk header values. */
#pragma once
#include "iop.h"

#define KE_OK 0
#define KE_ERROR (-1)
#define KE_ILLEGAL_CONTEXT (-100)
#define KE_CPUDI (-102)
#define KE_FOUND_HANDLER (-104)
#define KE_NOTFOUND_HANDLER (-105)
#define KE_NO_TIMER (-150)
#define KE_ILLEGAL_TIMERID (-151)
#define KE_LINKERR (-200)
#define KE_ILLEGAL_OBJECT (-201)
#define KE_UNKNOWN_MODULE (-202)
#define KE_NOFILE (-203)
#define KE_FILEERR (-204)
#define KE_ALREADY_STARTED (-206)
#define KE_NOT_STARTED (-207)
#define KE_LIBRARY_FOUND (-212)
#define KE_LIBRARY_NOTFOUND (-213)
#define KE_NO_MEMORY (-400)
#define KE_ILLEGAL_ATTR (-401)
#define KE_ILLEGAL_ENTRY (-402)
#define KE_ILLEGAL_PRIORITY (-403)
#define KE_ILLEGAL_STACK_SIZE (-404)
#define KE_ILLEGAL_THID (-406)
#define KE_UNKNOWN_THID (-407)
#define KE_UNKNOWN_SEMID (-408)
#define KE_UNKNOWN_EVFID (-409)
#define KE_UNKNOWN_MBXID (-410)
#define KE_UNKNOWN_FPLID (-412)
#define KE_DORMANT (-413)
#define KE_NOT_DORMANT (-414)
#define KE_NOT_SUSPEND (-415)
#define KE_NOT_WAIT (-416)
#define KE_CAN_NOT_WAIT (-417)
#define KE_RELEASE_WAIT (-418)
#define KE_SEMA_ZERO (-419)
#define KE_SEMA_OVF (-420)
#define KE_EVF_COND (-421)
#define KE_EVF_MULTI (-422)
#define KE_MBOX_NOMSG (-424)
#define KE_WAIT_DELETE (-425)

/* guest argument helpers: a0-a3 in registers, the rest on the stack above the 16-byte home area */
static inline uint32_t hle_arg(int i) { return i < 4 ? g_iop.r[4 + i] : iop_rd(g_iop.r[29] + 16 + 4u * (uint32_t)(i - 4), 4); }
#define ARG(i) hle_arg(i)
#define RD32(a) iop_rd((a), 4)
#define WR32(a, v) iop_wr((a), 4, (v))
#define USEC_TICKS 36.864

/* iop_hle.c */
typedef struct HleExp { int id; HleFn fn; } HleExp;
uint32_t hle_lib(const char *name, int version, const HleExp *e);   /* a library of trap stubs with a real export table; returns its guest address */
uint32_t hle_new_trap(HleFn fn);                                    /* a one-word stub that runs fn; returns its guest address */
uint32_t lib_fn(const char *lib, int id);                           /* guest address of an exported function, 0 if none */
uint32_t sys_alloc(uint32_t size, int mode, uint32_t addr);         /* modes: 0 first fit, 1 from the top, 2 at addr; 0 = failed */
int sys_free(uint32_t addr);
uint32_t sys_block_size(uint32_t addr);
uint32_t sys_total_free(void);
uint32_t sys_max_free(void);
uint32_t sys_kzalloc(uint32_t size);                                /* zeroed, 16-byte aligned, from the kernel area (never freed) */
int fmt_guest(char *out, int max, uint32_t fmt, int first_arg, uint32_t va_ptr);   /* printf: variadic arguments from register/stack slots first_arg.. or from a va_list pointer when va_ptr != 0 */
void hle_console_put(const char *s);                                /* the IOP's console (Kprintf, stdio) goes to the log */

/* modules */
typedef struct ModStart { int modid; int ret; } ModStart;
int mod_load_image(const uint8_t *img, uint32_t size, const char *path);     /* link a module; returns its id or a KE_ code */
int mod_start(int modid, uint32_t argc, uint32_t argv, void (*done)(int modid, int ret, void *ud), void *ud);   /* run its entry in a thread */
int mod_stop_unload(int modid);
int mod_find(const char *name);
int mod_find_by_addr(uint32_t addr);
const char *mod_name(int modid);
int mod_load_file_start(const char *path, uint32_t arglen, const char *args, void (*done)(int modid, int ret, void *ud), void *ud);   /* LoadModule + start from rom0:, host:, cdrom0: */
int file_load_whole(const char *path, uint8_t **data, uint32_t *size);       /* a whole file from rom0:, host: or cdrom0: (malloc'd) */
void iop_boot_begin(const char *img_path);                                   /* UDNL: (re)boot with the disc's IOPRP image ("" = none) */

/* intrman */
int intr_register(int irq, int mode, uint32_t fn, uint32_t arg, void (*cfn)(uint32_t arg));
int intr_release(int irq);
int intr_enable(int irq);
void intr_disable(int irq);
void intr_reset(void);

/* threads (iop_thread.c) */
void thr_reset(void);
int thr_create(uint32_t entry, int prio, uint32_t stacksize, uint32_t attr, const char *name);
int thr_start(int tid, uint32_t a0, uint32_t a1);
void thr_set_exit_hook(int tid, void (*fn)(int tid, uint32_t ret, void *ud), void *ud);
int thr_current(void);
int thr_wait_cur(int wtype, int wid);           /* block the running thread; returns HLE_NORET (or an error when it cannot wait) */
void thr_release(int tid, uint32_t result);     /* wake a waiting thread with this result */
void thr_resched(void);
void thr_want_resched(void);
int thr_state(int tid);
uint32_t thr_exit_stub(void);
extern HleExp g_thbase[], g_thsema[], g_thevent[], g_thmbx[], g_thfpl[];
void thr_register_libs(void);
void thr_init_stub(void);
void thr_vblank_wake(int start);
int thr_vblank_wait(int want_start);
int thr_vblank_state(void);
void thr_delete(int tid);
void thr_set_gp(int tid, uint32_t gp);
int thr_wait_cur_retry(int wtype, int wid);
void thr_wake_wait(int wtype, int wid);
void thr_kill_current(void);
uint32_t hle_noop(void);
void hle_libs_reset(void);
int lib_register(uint32_t table);
int lib_release(uint32_t table);
int link_imports(uint32_t base, uint32_t size, const char *who);
uint32_t sys_block_top(uint32_t a);
extern HleExp g_sysmem[];
void init_sysmem(void), init_loadcore(void), init_excepman(void), init_intrman(void), init_ssbusc(void), init_dmacman(void), init_timeman(void);
void init_sysclib(void), init_heaplib(void), init_vblank(void), init_stdio(void), init_secrman(void);
void sif_init_sifman(void), sif_init_sifcmd(void), sif_init_ioman(void), sif_init_fileio(void), sif_init_modload(void), sif_init_loadfile(void), sif_init_romdrv(void);
void sif_hle_poll(void);
void sif_init_cdvdstub(void);
void hle_boot_callbacks(void);
void sif_init_ttydrv(void);
const uint8_t *rom_file_lookup(const char *name, uint32_t *size);
void iop_ctx_changed(void);
uint32_t iop_call_guest_n(uint32_t fn, int n, const uint32_t *args);
void thr_post(void);                            /* after a trap or an interrupt: switch threads if one with a better priority became ready */
void iop_dma_irq(int ch);

/* save states: C functions held in the HLE state are stored as (table name, entry id), never as addresses.
 * hle_lib registers each library's table; the files register their other trap functions (hle_*_fn_tables). */
void hle_fn_table(const char *name, const HleExp *e);
void thr_fn_tables(void);
void sif_hle_fn_tables(void);
int hle_exit_hook_enc(void (*fn)(int, uint32_t, void *), void *ud, int32_t out[4]);           /* 0: cannot be stored */
void hle_exit_hook_dec(const int32_t in[4], void (**fn)(int, uint32_t, void *), void **ud);
void hle_exit_hook_free(void (*fn)(int, uint32_t, void *), void *ud);
void (*sif_lf_done_fn(void))(int, int, void *);   /* LOADFILE's module-started callback */
void (*sif_sif1_irq_fn(void))(uint32_t);           /* SIFMAN's C interrupt handler */


