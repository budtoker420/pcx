/* PS2 save states (ps2_state.c): every module writes and reads its own state through one function that does
 * both, so the two directions cannot drift apart. ST(s, x) moves the bytes of x to the state (saving) or from
 * it (loading). Pointers are never stored raw: a module turns them into indexes or offsets (st_loading tells
 * it which way it is going). Caches (block caches, decoded tables) are not stored; they are dropped after a
 * load and rebuilt as the program runs. Never includes psx.h. */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct StIO {
    int load;                 /* 0 saving, 1 loading */
    uint8_t *buf;
    size_t len, cap;          /* saving: bytes written, room */
    size_t pos, end;          /* loading: read position, end of the section being read */
    int err;                  /* something did not fit or could not be stored: the state is refused */
} StIO;

void st_io(StIO *s, void *p, size_t n);
#define ST(s, x) st_io((s), &(x), sizeof(x))
static __inline int st_loading(const StIO *s) { return s->load; }
void st_fail(StIO *s, const char *why);         /* logs why and marks the state as unusable */

/* each module's state (one section each, in this order in the file) */
void ee_cpu_state(StIO *s);      /* ee_cpu.c: registers, loop-skip memory */
void ee_mem_state(StIO *s);      /* ee_mem.c: RAM, scratchpad, INTC, plain registers */
void ee_kernel_state(StIO *s);   /* ee_kernel.c: threads, semaphores, handlers, alarms */
void ee_dmac_state(StIO *s);
void ee_timer_state(StIO *s);
void ee_sif_state(StIO *s);
void gif_state(StIO *s);
void gs_priv_state(StIO *s);
void gs_mem_state(StIO *s);      /* gs_mem.c: local memory, the transfer in progress */
void gs_draw_state(StIO *s);     /* gs_draw.c: the general registers, vertex queue, CLUT */
void vu_state(StIO *s);
void vif_state(StIO *s);
void ipu_state(StIO *s);
void iop_state(StIO *s);         /* iop.c */
void iop_cpu_state(StIO *s);
void iop_mem_state(StIO *s);
void iop_sif_state(StIO *s);
void iop_hle_state(StIO *s);     /* iop_hle.c: traps, libraries, SYSMEM, modules, the module image */
void iop_hle_lib_state(StIO *s);
void iop_hle_sif_state(StIO *s);
void iop_thread_state(StIO *s);
void cdvd_state(StIO *s);
void sio2_state(StIO *s);        /* also the pads */
void mc_state(StIO *s);          /* the cards' protocol state only: their contents stay in the card files */
void spu2_state(StIO *s);

int ps2_state_save(const char *path);      /* ps2_state.c: the Core hooks */
int ps2_state_load(const char *path);
void ps2_core_state(StIO *s);             /* ps2_core.c: the host's state, the picture hash */
