/* High-level replacement for the PlayStation BIOS routines the game calls.
 * No Sony BIOS image is needed. */
#include "psx.h"
#include <setjmp.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define EXC_STACK 0x8000EF00u

static void card_events_raise(uint32_t spec);
static void card_queue(uint32_t spec);

/* Kernel RAM. The event and thread control blocks are kept on the host, and
 * copied to kernel RAM in the documented layout whenever they change, for
 * games that read them; the table of tables at 100h points to them. */
#define KRAM_EVCB 0x0000A000u     /* NEVENTS x 1Ch: class, status, spec, mode, func */
#define KRAM_TCB  0x0000A400u     /* NTHREADS x C0h: status, -, r0-r31, epc, hi, lo, sr, cause */
#define KRAM_PCB  0x0000AA00u     /* pointer to the current TCB */
#define KSEG0(a) (0x80000000u | (a))

/* The exception vector at 80000080h: by default four opcodes that enter the
 * BIOS handler (C(06h)). A game that writes its own handler there gets it
 * called on interrupts (cpu.c:exception_irq). */
static const uint32_t exc_vector[4] = {
    0x241A00C0u,   /* addiu k0, zero, 0C0h */
    0x03400008u,   /* jr k0 */
    0x24090006u,   /* addiu t1, zero, 6   (C(06h) ExceptionHandler) */
    0x00000000u,
};
#define KRAM_EXC_COPY 0x00000E80u /* the same opcodes, where C(06h) points */
#define KTABLE_BLANK  0x00000E00u /* where the A/B/C function table entries point */

/* ------------------------------------------------------------- events */
typedef struct Event { uint32_t cls, spec, mode, func, status; } Event;
#define NEVENTS 32
static Event ev[NEVENTS];
enum { EvStFREE = 0, EvStDISABLED = 0x1000, EvStACTIVE = 0x2000, EvStALREADY = 0x4000 };

static void ev_store(int i) {
    uint32_t a = KRAM_EVCB + (uint32_t)i * 0x1C;
    mem_w32(a + 0x00, ev[i].cls); mem_w32(a + 0x04, ev[i].status); mem_w32(a + 0x08, ev[i].spec);
    mem_w32(a + 0x0C, ev[i].mode); mem_w32(a + 0x10, ev[i].func);
}

static uint32_t open_event(uint32_t cls, uint32_t spec, uint32_t mode, uint32_t func) {
    for (int i = 0; i < NEVENTS; i++) {
        if (ev[i].status == EvStFREE) {
            ev[i] = (Event){ cls, spec, mode, func, EvStDISABLED };
            ev_store(i);
            LOG("OpenEvent(%08X,%04X,%04X,%08X) -> %d", cls, spec, mode, func, i);
            return 0xF1000000u | i;
        }
    }
    return 0xFFFFFFFFu;
}

static void deliver_event(CPU *c, uint32_t cls, uint32_t spec) {
    for (int i = 0; i < NEVENTS; i++) {
        Event *e = &ev[i];
        if (e->status != EvStACTIVE || e->cls != cls || e->spec != spec) continue;
        if (e->mode == 0x2000) { e->status = EvStALREADY; ev_store(i); }
        else if (e->mode == 0x1000 && e->func) {
            uint32_t save[32]; memcpy(save, c->r, sizeof save);
            cpu_call(c, e->func);
            memcpy(c->r, save, sizeof save);
        }
    }
}

/* WaitEvent B(0Ah): 0 if the event is disabled; otherwise waits until it is
 * ready, returns 1 and sets it busy again. While waiting, time skips to the
 * next hardware event (interrupts deliver the event). On the console a
 * callback event (mode 1000h) never becomes ready and WaitEvent hangs;
 * here it returns 0, as does a wait of over 10 seconds. */
static int wait_event(CPU *c, int i) {
    Event *e = &ev[i];
    if (e->status != EvStACTIVE && e->status != EvStALREADY) return 0;
    if (e->status != EvStALREADY) {
        static int logged;
        if (e->mode == 0x1000) {
            if (!logged++) LOG("WaitEvent(%d) on a callback event would hang the console; returns 0", i);
            return 0;
        }
        static int first = 1;
        if (first) { first = 0; LOG("WaitEvent(%d, class %08X spec %04X): blocking until delivered", i, e->cls, e->spec); }
        uint64_t limit = c->cyc + (uint64_t)CPU_HZ * 10;
        while (e->status == EvStACTIVE && c->cyc < limit) {
            if (c->evt > c->cyc) c->cyc = c->evt;
            run_events(c);
        }
        if (e->status != EvStALREADY) {
            if (!logged++) LOG("WaitEvent(%d, class %08X spec %04X): not delivered within 10 s; returns 0", i, e->cls, e->spec);
            return 0;
        }
    }
    e->status = EvStACTIVE;
    ev_store(i);
    return 1;
}

/* ------------------------------------------------------- interrupt chain */
static uint32_t int_queue[4];
static uint32_t hook_addr;
static int clear_pad = 1, clear_rcnt[4] = { 1, 1, 1, 1 };
static jmp_buf irq_jb;
static int in_irq;

static void enq_int(uint32_t prio, uint32_t elem) {
    if (prio > 3) return;
    mem_w32(elem, int_queue[prio]);
    int_queue[prio] = elem;
    LOG("SysEnqIntRP(%d, %08X) handler=%08X verifier=%08X", prio, elem, mem_r32(elem + 4), mem_r32(elem + 8));
}
static void deq_int(uint32_t prio, uint32_t elem) {
    if (prio > 3) return;
    if (int_queue[prio] == elem) { int_queue[prio] = mem_r32(elem); return; }
    for (uint32_t cur = int_queue[prio]; cur; cur = mem_r32(cur))
        if (mem_r32(cur) == elem) { mem_w32(cur, mem_r32(elem)); return; }
}

void bios_irq(CPU *c) {
    in_irq = 1;
    if (setjmp(irq_jb) == 0) {
        for (int prio = 0; prio < 4; prio++) {
            for (uint32_t e = int_queue[prio]; e; e = mem_r32(e)) {
                uint32_t handler = mem_r32(e + 4), verifier = mem_r32(e + 8);
                if (!verifier) continue;
                c->r[29] = EXC_STACK;
                cpu_call(c, verifier);
                uint32_t v = c->r[2];
                if (v && handler) {
                    c->r[4] = v;
                    c->r[29] = EXC_STACK;
                    cpu_call(c, handler);
                }
            }
        }
        uint32_t pend = g_istat & g_imask;
        if ((pend & 1) && clear_pad) g_istat &= ~1u;
        for (int n = 0; n < 4; n++) {
            uint32_t bit = (n == 3) ? 1u : (1u << (4 + n));
            if (pend & bit) {
                deliver_event(c, 0xF2000000u | n, 0x0002);
                if (clear_rcnt[n]) g_istat &= ~bit;
            }
        }
        if (hook_addr) {
            c->r[31] = mem_r32(hook_addr + 0);
            c->r[29] = mem_r32(hook_addr + 4);
            c->r[30] = mem_r32(hook_addr + 8);
            for (int i = 0; i < 8; i++) c->r[16 + i] = mem_r32(hook_addr + 12 + i * 4);
            c->r[28] = mem_r32(hook_addr + 44);
            c->r[2] = 1;
            uint32_t target = c->r[31];
            c->r[31] = MAGIC_RET;
            call_addr(c, target);
        }
    }
    in_irq = 0;
}

/* --------------------------------------------------------------- pads */
static uint32_t pad_buf[2], pad_siz[2], pad_old_dest, pad_old_value;
static int pad_started;

void bios_vblank_pads(void) {
    PadState ps;
    memset(&ps, 0, sizeof ps);
    ps.buttons = 0xFFFF;
    host_poll(&ps);
    PadState p2;
    int have2 = sio_pad2_poll(&p2);
    /* B0:15's button word holds the pad data with 0 = pressed, the two button
     * bytes swapped (first byte in bits 8-15: Start = bit 11, Up = bit 12,
     * Cross = bit 6, as in PsyQ's PAD* masks), pad 2 in the upper half (none
     * connected: all 1s). libapi's PadRead inverts it. */
    uint32_t sw = ((uint32_t)(ps.buttons & 0xFF) << 8) | (ps.buttons >> 8);
    uint32_t sw2 = have2 ? (((uint32_t)(p2.buttons & 0xFF) << 8) | (p2.buttons >> 8)) : 0xFFFF;
    pad_old_value = (~sw & 0xFFFF) | ((~sw2 & 0xFFFF) << 16);   /* 1 = pressed (B0:16's result) */
    if (pad_old_dest) mem_w32(pad_old_dest, sw | (sw2 << 16));
    if (!pad_started) return;
    for (int n = 0; n < 2; n++) {
        const PadState *q = n ? &p2 : &ps;
        uint32_t b = pad_buf[n];
        if (!b) continue;
        if (n && !have2) { mem_w8(b + 0, 0xFF); mem_w8(b + 1, 0x00); continue; }   /* no pad */
        mem_w8(b + 0, 0x00);
        if (q->analog && pad_siz[n] >= 8) {
            mem_w8(b + 1, 0x73);
            mem_w8(b + 2, q->buttons & 0xFF);
            mem_w8(b + 3, q->buttons >> 8);
            mem_w8(b + 4, q->rx); mem_w8(b + 5, q->ry);
            mem_w8(b + 6, q->lx); mem_w8(b + 7, q->ly);
        } else {
            mem_w8(b + 1, 0x41);
            mem_w8(b + 2, q->buttons & 0xFF);
            mem_w8(b + 3, q->buttons >> 8);
        }
    }
}

/* ------------------------------------------------------------ threads */
/* BIOS threads (B0:0E-10): each guest thread runs on its own host fiber, so
 * the nested host calls of the code that switched away stay intact until
 * the thread is switched back to. ChangeThread saves the guest registers in
 * the current thread's slot and loads the target's; a thread that is
 * switched back to resumes inside its own ChangeThread call, which returns 1. */
#define NTHREADS 8
typedef struct { int used, fresh; uint32_t r[32], hi, lo, pc, sr; void *fiber; } GThread;
static GThread th[NTHREADS];
static int th_cur;

/* TCB in kernel RAM: 00h status (1000h free, 4000h used), 04h 1000h,
 * 08h r0-r31, 88h epc, 8Ch hi, 90h lo, 94h sr */
static void tcb_store(int i) {
    uint32_t a = KRAM_TCB + (uint32_t)i * 0xC0;
    mem_w32(a, th[i].used || i == 0 ? 0x4000 : 0x1000);
    mem_w32(a + 4, 0x1000);
    for (int k = 0; k < 32; k++) mem_w32(a + 8 + k * 4, th[i].r[k]);
    mem_w32(a + 0x88, th[i].pc); mem_w32(a + 0x8C, th[i].hi); mem_w32(a + 0x90, th[i].lo); mem_w32(a + 0x94, th[i].sr);
}
static void pcb_store(void) { mem_w32(KRAM_PCB, KSEG0(KRAM_TCB + (uint32_t)th_cur * 0xC0)); }
static void CALLBACK thread_entry(void *arg) {
    int i = (int)(intptr_t)arg;
    cpu_call(&g_cpu, th[i].pc);
    fatal("BIOS thread %d (entry %08X) returned", i, th[i].pc);
}
static uint32_t open_thread(uint32_t pc, uint32_t sp, uint32_t gp) {
    for (int i = 1; i < NTHREADS; i++) {
        if (th[i].used || i == th_cur) continue;   /* the running thread's fiber is still in use */
        memset(th[i].r, 0, sizeof th[i].r);
        th[i].used = 1; th[i].fresh = 1; th[i].pc = pc; th[i].hi = th[i].lo = 0;
        th[i].r[29] = th[i].r[30] = sp; th[i].r[28] = gp;
        if (th[i].fiber) { DeleteFiber(th[i].fiber); th[i].fiber = NULL; }
        tcb_store(i);
        LOGN(2, "OpenThread(%08X, sp %08X, gp %08X) -> %d", pc, sp, gp, i);
        return 0xFF000000u | (uint32_t)i;
    }
    LOG("OpenThread(%08X, sp %08X): no free thread", pc, sp);
    return 0xFFFFFFFFu;
}
static void change_thread(CPU *c, uint32_t h) {
    int i = (int)(h & 0xFFFF);
    c->r[2] = 1;
    if ((h >> 24) != 0xFF || i >= NTHREADS || (i && !th[i].used) || i == th_cur) return;
    if (in_irq) fatal("ChangeThread inside an interrupt handler is not supported (ra=%08X)", c->r[31]);
    if (!th[0].fiber) { th[0].fiber = ConvertThreadToFiber(NULL); th[0].used = 1; }
    GThread *from = &th[th_cur], *to = &th[i];
    /* each thread has its own status register (interrupt enable); a new
     * thread starts with interrupts enabled, as the BIOS sets up its TCB */
    memcpy(from->r, c->r, sizeof c->r); from->hi = c->hi; from->lo = c->lo; from->sr = c->cop0[12];
    from->pc = c->r[31];                     /* resumes where its ChangeThread returns */
    tcb_store(th_cur);
    if (to->fresh) { to->sr = (c->cop0[12] & ~0x3Fu) | 0x401u; to->fresh = 0; }
    memcpy(c->r, to->r, sizeof c->r); c->hi = to->hi; c->lo = to->lo;
    cop0_write(c, 12, to->sr);
    if (!to->fiber) to->fiber = CreateFiberEx(64 * 1024, 16 * 1024 * 1024, 0, thread_entry, (void *)(intptr_t)i);
    { extern int g_frame_no;
      LOGN(2, "ChangeThread %d -> %d (sr %08X -> %08X, imask %03X, istat %03X, ra %08X, frame %d)", th_cur, i,
           from->sr, to->sr, g_imask, g_istat, from->r[31], g_frame_no); }
    th_cur = i;
    pcb_store();
    SwitchToFiber(to->fiber);
    /* switched back: our registers (with v0 = 1) were restored by the switcher */
}

/* --------------------------------------------------------- memory card */
#define MC_SIZE 0x20000
/* Two card slots: bu00: / port 00h is slot 1 (saves\<serial>\memcard1.mcd),
 * bu10: / port 10h slot 2 (memcard2.mcd). Slot 2 holds a card unless
 * pcx.ini says [memcard] slot2 = 0. A card file is written only when the
 * game writes to the card. */
uint8_t g_mc[2][MC_SIZE];
static int mc_slot;                       /* the card the current call works on */
#define mc g_mc[mc_slot]
static int mc_loaded[2];

int mc_present(int slot) {
    static int slot2 = -1;
    if (slot2 < 0) slot2 = GetPrivateProfileIntA("memcard", "slot2", 1, host_ini_path()) != 0;
    return slot == 0 || (slot == 1 && slot2);
}
static const char *mc_file(int slot) { return slot ? "memcard2.mcd" : "memcard1.mcd"; }

static void mc_checksum(uint8_t *f) { uint8_t x = 0; for (int i = 0; i < 127; i++) x ^= f[i]; f[127] = x; }

static void mc_format(void) {
    memset(mc, 0, MC_SIZE);
    mc[0] = 'M'; mc[1] = 'C'; mc_checksum(mc);
    for (int i = 1; i < 16; i++) {
        uint8_t *f = mc + i * 128;
        f[0] = 0xA0; f[8] = 0xFF; f[9] = 0xFF; mc_checksum(f);
    }
    for (int i = 16; i < 36; i++) {
        uint8_t *f = mc + i * 128;
        memset(f, 0, 128); f[0] = f[1] = f[2] = f[3] = 0xFF; f[8] = f[9] = 0xFF; mc_checksum(f);
    }
    memcpy(mc + 63 * 128, mc, 128);
}
void mc_load_slot(int slot) {
    if (mc_loaded[slot]) return;
    mc_loaded[slot] = 1;
    int keep = mc_slot;
    mc_slot = slot;
    FILE *f = fopen(host_save_path(mc_file(slot)), "rb");
    if (f && fread(mc, 1, MC_SIZE, f) == MC_SIZE && mc[0] == 'M' && mc[1] == 'C') fclose(f);
    else { if (f) fclose(f); mc_format(); }
    mc_slot = keep;
}
void mc_save_slot(int slot) {
    FILE *f = fopen(host_save_path(mc_file(slot)), "wb");
    if (f) { fwrite(g_mc[slot], 1, MC_SIZE, f); fclose(f); }
}
static void mc_load(void) { mc_load_slot(mc_slot); }
static void mc_save(void) { mc_save_slot(mc_slot); }

/* "bu00:" -> slot 0, "bu10:" -> slot 1 (selected for the following calls);
 * -1 for other devices or an empty slot */
static int mc_select(const char *path) {
    int slot = !strncmp(path, "bu00:", 5) ? 0 : !strncmp(path, "bu10:", 5) ? 1 : -1;
    if (slot < 0 || !mc_present(slot)) return -1;
    mc_slot = slot;
    mc_load();
    return slot;
}
static uint8_t *mc_dir(int blk) { return mc + (blk + 1) * 128; }   /* blk 0..14 */

static int mc_find(const char *name) {
    for (int b = 0; b < 15; b++) {
        uint8_t *d = mc_dir(b);
        if (d[0] == 0x51 && strncmp((char *)d + 10, name, 20) == 0) return b;
    }
    return -1;
}
static int mc_next_block(int b) { uint16_t n; memcpy(&n, mc_dir(b) + 8, 2); return n == 0xFFFF ? -1 : n; }
static int wildcard_match(const char *pat, const char *s) {
    for (; *pat; pat++, s++) {
        if (*pat == '*') return 1;
        if (*pat == '?') { if (!*s) return 0; continue; }
        if (*pat != *s) return 0;
    }
    return *s == 0;
}

typedef struct FileH { int used, first_blk, pos, size, mode, slot; } FileH;
static FileH fh[16];

/* Card completion events are delivered on the next vblank, like the real
 * card IRQ, so the game has always armed its event checks by then. */

static void card_events(CPU *c, int ok) {
    (void)c;
    card_queue(ok ? 0x0004 : 0x8000);
}

static void card_events_raise(uint32_t spec) {
    LOGN(2, "card event %04X", spec);
    deliver_event(&g_cpu, 0xF0000011u, spec);
    deliver_event(&g_cpu, 0xF4000001u, spec);
}

/* Completion events arrive a short time after the request, like the real
 * card interrupt (a few hundred microseconds per sector), one at a time. */
#define CARD_DELAY 20000
static uint32_t card_q[32];
static int card_qn;

static void card_event_fire(uint64_t when) {
    if (!card_qn) return;
    uint32_t spec = card_q[0];
    memmove(card_q, card_q + 1, sizeof(uint32_t) * (card_qn - 1));
    card_qn--;
    if (card_qn) sched_set(EV_CARD, when + CARD_DELAY, card_event_fire);
    card_events_raise(spec);
}

static void card_queue(uint32_t spec) {
    if (card_qn >= 32) return;
    card_q[card_qn++] = spec;
    if (card_qn == 1) sched_set(EV_CARD, g_cpu.cyc + CARD_DELAY, card_event_fire);
}

/* _card_info(port): 0004h = card ready, 0100h = no card (timeout) */
static uint32_t card_info(uint32_t port) {
    int slot = (port >> 4) & 1;
    if (!mc_present(slot)) return 0x0100;
    mc_load_slot(slot);
    return 0x0004;
}

static void read_guest_str(uint32_t a, char *out, int n) {
    int i = 0;
    for (; i < n - 1; i++) { out[i] = (char)mem_r8(a + i); if (!out[i]) break; }
    out[i] = 0;
}

static const char *strip_dev(const char *p) {
    const char *col = strchr(p, ':');
    return col ? col + 1 : p;
}

static int file_open(CPU *c, const char *path, uint32_t mode) {
    if (mc_select(path) < 0) { LOG("open: unsupported device or no card: %s", path); return -1; }
    const char *name = strip_dev(path);
    int b = mc_find(name);
    if (mode & 0x200) {
        if (b >= 0) return -1;
        int nblk = (mode >> 16) & 0xFFFF; if (!nblk) nblk = 1;
        int blocks[15], got = 0;
        for (int i = 0; i < 15 && got < nblk; i++) if ((mc_dir(i)[0] & 0xF0) == 0xA0) blocks[got++] = i;
        if (got < nblk) return -1;
        for (int i = 0; i < nblk; i++) {
            uint8_t *d = mc_dir(blocks[i]);
            memset(d, 0, 128);
            d[0] = (i == 0) ? 0x51 : (i == nblk - 1 ? 0x53 : 0x52);
            if (i == 0) { uint32_t sz = nblk * 8192; memcpy(d + 4, &sz, 4); strncpy((char *)d + 10, name, 20); }
            uint16_t nx = (i == nblk - 1) ? 0xFFFF : (uint16_t)blocks[i + 1];
            memcpy(d + 8, &nx, 2);
            mc_checksum(d);
            memset(mc + (blocks[i] + 1) * 8192, 0, 8192);
        }
        mc_save();
        b = blocks[0];
        LOG("open: created %s (%d blocks)", name, nblk);
    }
    if (b < 0) return -1;
    for (int i = 2; i < 16; i++) {
        if (!fh[i].used) {
            uint32_t sz; memcpy(&sz, mc_dir(b) + 4, 4);
            fh[i] = (FileH){ 1, b, 0, (int)sz, (int)mode, mc_slot };
            return i;
        }
    }
    return -1;
}

static int file_rw(CPU *c, int fd, uint32_t buf, int len, int write) {
    if (fd < 2 || fd >= 16 || !fh[fd].used) return -1;
    FileH *h = &fh[fd];
    int done = 0;
    mc_slot = h->slot;
    while (done < len && h->pos < h->size) {
        int blk = h->first_blk;
        for (int k = h->pos / 8192; k > 0 && blk >= 0; k--) blk = mc_next_block(blk);
        if (blk < 0) break;
        uint8_t *p = mc + (blk + 1) * 8192 + (h->pos % 8192);
        int n = 8192 - (h->pos % 8192);
        if (n > len - done) n = len - done;
        for (int i = 0; i < n; i++) {
            if (write) p[i] = (uint8_t)mem_r8(buf + done + i);
            else mem_w8(buf + done + i, p[i]);
        }
        done += n;
        h->pos += n;
    }
    if (write) mc_save();
    card_events(c, 1);
    LOG("%s(fd %d, buf %08X, len %d) -> %d (pos now %d) ra=%08X", write ? "write" : "read", fd, buf, len, done, h->pos, c->r[31]);
    /* Async (mode 0x8000) card I/O returns 0 once the request is accepted;
     * completion is signalled by the card events. */
    if (h->mode & 0x8000) return 0;
    return done;
}

static uint32_t dir_iter_blk;
static char dir_pattern[64];
static uint32_t dir_entry_out;
static int dir_slot;

static uint32_t dir_next(void) {
    mc_slot = dir_slot;
    for (; dir_iter_blk < 15; dir_iter_blk++) {
        uint8_t *d = mc_dir(dir_iter_blk);
        if (d[0] != 0x51) continue;
        char nm[21]; memcpy(nm, d + 10, 20); nm[20] = 0;
        if (!wildcard_match(dir_pattern, nm)) continue;
        uint32_t o = dir_entry_out, sz;
        memcpy(&sz, d + 4, 4);
        for (int i = 0; i < 20; i++) mem_w8(o + i, (uint8_t)nm[i]);
        mem_w32(o + 20, 0x50);          /* attr */
        mem_w32(o + 24, sz);
        mem_w32(o + 28, 0);
        mem_w32(o + 32, dir_iter_blk + 1);
        mem_w32(o + 36, 0);
        dir_iter_blk++;
        return o;
    }
    return 0;
}

/* ------------------------------------------------- executables on the disc */
/* A(41h)/A(42h)/A(43h)/A(51h): PS-X EXE files are read from the disc's
 * ISO 9660 file system. The header buffer holds bytes 10h-4Bh of the exe
 * header: 00h pc0, 04h gp0, 08h t_addr, 0Ch t_size, 10h d_addr, 14h d_size,
 * 18h b_addr, 1Ch b_size (memfill), 20h s_addr, 24h s_size (stack base and
 * offset), 28h-3Bh registers saved by Exec (sp, fp, gp, ra, s0). */
static int disc_user(uint32_t lba, uint8_t *out) {
    uint8_t raw[2352];
    if (!cdrom_read_raw_sector(lba, raw)) return 0;
    memcpy(out, raw + 24, 2048);                       /* mode 2 form 1 user data */
    return 1;
}

/* "cdrom:\DIR\NAME.EXE;1" -> LBA and size of the file; 0 if not found */
static int disc_find(const char *path, uint32_t *lba, uint32_t *size) {
    uint8_t s[2048];
    const char *col = strchr(path, ':');
    if (col) {
        if (_strnicmp(path, "cdrom", 5) != 0) return 0;    /* cdrom: or cdrom0: only */
        path = col + 1;
    }
    if (!disc_user(16, s) || memcmp(s + 1, "CD001", 5)) return 0;
    uint32_t dl, ds;
    memcpy(&dl, s + 158, 4); memcpy(&ds, s + 166, 4);
    while (*path == '\\' || *path == '/') path++;
    while (*path && *path != ';') {
        char part[64];
        int n = 0;
        while (*path && *path != '\\' && *path != '/' && *path != ';' && n < 63) part[n++] = *path++;
        part[n] = 0;
        while (*path == '\\' || *path == '/') path++;
        int found = 0;
        for (uint32_t k = 0; k < (ds + 2047) / 2048 && !found; k++) {
            if (!disc_user(dl + k, s)) return 0;
            for (int i = 0; i < 2048 && s[i];) {
                int len = s[i], nl = s[i + 32];
                char nm[64];
                memcpy(nm, s + i + 33, nl < 63 ? nl : 63); nm[nl < 63 ? nl : 63] = 0;
                char *semi = strchr(nm, ';'); if (semi) *semi = 0;
                if (!_stricmp(nm, part)) { memcpy(&dl, s + i + 2, 4); memcpy(&ds, s + i + 10, 4); found = 1; break; }
                i += len;
            }
        }
        if (!found) return 0;
    }
    *lba = dl; *size = ds;
    return 1;
}

/* LoadTest (body = 0) / Load (body = 1): header to hdr, text to t_addr */
static int exe_load(const char *path, uint32_t hdr, int body) {
    uint32_t lba, size;
    uint8_t s[2048];
    if (!disc_find(path, &lba, &size) || size < 0x800 || !disc_user(lba, s) || memcmp(s, "PS-X EXE", 8)) {
        LOG("Load(%s): not found or not a PS-X EXE", path);
        return 0;
    }
    for (int i = 0; i < 0x3C; i += 4) { uint32_t w; memcpy(&w, s + 0x10 + i, 4); mem_w32(hdr + i, w); }
    if (!body) return 1;
    uint32_t taddr = mem_r32(hdr + 8), tsize = mem_r32(hdr + 12);
    if (tsize > size - 0x800) tsize = size - 0x800;
    for (uint32_t o = 0; o < tsize; o += 2048) {
        if (!disc_user(lba + 1 + o / 2048, s)) return 0;
        uint32_t n = tsize - o < 2048 ? tsize - o : 2048;
        for (uint32_t i = 0; i < n; i++) mem_w8(taddr + o + i, s[i]);
    }
    cpu_code_loaded(taddr, tsize);                         /* Load ends with FlushCache */
    LOG("Load(%s): pc %08X gp %08X text %08X+%X", path, mem_r32(hdr), mem_r32(hdr + 4), taddr, tsize);
    return 1;
}

/* Exec(hdr, a0, a1): memfill, stack, gp, then call pc0; returns 1 if the
 * program returns, with the caller's registers restored. */
static void exe_exec(CPU *c, uint32_t hdr, uint32_t p1, uint32_t p2) {
    uint32_t baddr = mem_r32(hdr + 0x18), bsize = mem_r32(hdr + 0x1C);
    uint32_t saddr = mem_r32(hdr + 0x20), ssize = mem_r32(hdr + 0x24);
    for (uint32_t i = 0; i + 4 <= bsize; i += 4) mem_w32(baddr + i, 0);
    uint32_t sv_sp = c->r[29], sv_fp = c->r[30], sv_gp = c->r[28], sv_ra = c->r[31], sv_s0 = c->r[16];
    mem_w32(hdr + 0x28, sv_sp); mem_w32(hdr + 0x2C, sv_fp); mem_w32(hdr + 0x30, sv_gp);
    mem_w32(hdr + 0x34, sv_ra); mem_w32(hdr + 0x38, sv_s0);
    if (saddr) c->r[29] = c->r[30] = saddr + ssize;
    c->r[28] = mem_r32(hdr + 4);
    c->r[4] = p1; c->r[5] = p2;
    LOG("Exec(pc %08X, sp %08X, gp %08X)", mem_r32(hdr), c->r[29], c->r[28]);
    cpu_call(c, mem_r32(hdr));
    c->r[29] = sv_sp; c->r[30] = sv_fp; c->r[28] = sv_gp; c->r[31] = sv_ra; c->r[16] = sv_s0;
    c->r[2] = 1;
}

/* LoadExec(file, stackbase, stackoffset). If the file cannot be loaded, or
 * the program returns, the BIOS runs the boot executable again. */
#define LOADEXEC_HDR 0x0000F000u      /* header buffer in unused kernel RAM */
static void load_exec(CPU *c, const char *path, uint32_t sbase, uint32_t soff) {
    char boot[128];
    snprintf(boot, sizeof boot, "cdrom:\\%s", g_game->boot);
    for (int tries = 0; tries < 8; tries++) {
        LOG("LoadExec(%s, %08X, %X)", path, sbase, soff);
        if (exe_load(path, LOADEXEC_HDR, 1)) {
            mem_w32(LOADEXEC_HDR + 0x20, sbase);
            mem_w32(LOADEXEC_HDR + 0x24, soff);
            exe_exec(c, LOADEXEC_HDR, 1, 0);
            LOG("LoadExec: %s returned; running the boot executable again", path);
        }
        path = boot;
        sbase = 0x801FFF00u; soff = 0;
    }
    fatal("LoadExec: no executable could be run (last %s)", path);
}

/* ------------------------------------------------------------- heap */
static uint32_t heap_base, heap_size;

/* BIOS malloc/free over the InitHeap area: first-fit over a block list kept
 * on the host side (the guest only sees the returned addresses). */
#define MAX_BLOCKS 4096
static struct { uint32_t addr, size; int used; } blk[MAX_BLOCKS];
static int nblk, heap_ready;

static uint32_t heap_alloc(uint32_t n) {
    n = (n + 7) & ~7u;
    if (!n) n = 8;
    if (!heap_ready) {
        if (!heap_size) return 0;
        blk[0].addr = (heap_base + 7) & ~7u; blk[0].size = heap_size & ~7u; blk[0].used = 0;
        nblk = 1; heap_ready = 1;
    }
    for (int i = 0; i < nblk; i++) {
        if (blk[i].used || blk[i].size < n) continue;
        if (blk[i].size > n && nblk < MAX_BLOCKS) {      /* split */
            memmove(&blk[i + 2], &blk[i + 1], sizeof blk[0] * (nblk - i - 1));
            blk[i + 1].addr = blk[i].addr + n; blk[i + 1].size = blk[i].size - n; blk[i + 1].used = 0;
            blk[i].size = n; nblk++;
        }
        blk[i].used = 1;
        return blk[i].addr;
    }
    return 0;
}

static void heap_free(uint32_t a) {
    for (int i = 0; i < nblk; i++) {
        if (blk[i].addr != a || !blk[i].used) continue;
        blk[i].used = 0;
        if (i + 1 < nblk && !blk[i + 1].used) {            /* merge with next */
            blk[i].size += blk[i + 1].size;
            memmove(&blk[i + 1], &blk[i + 2], sizeof blk[0] * (nblk - i - 2)); nblk--;
        }
        if (i > 0 && !blk[i - 1].used) {                    /* and previous */
            blk[i - 1].size += blk[i].size;
            memmove(&blk[i], &blk[i + 1], sizeof blk[0] * (nblk - i - 1)); nblk--;
        }
        return;
    }
}

/* ------------------------------------------------------------ dispatch */
#define A0 c->r[4]
#define A1 c->r[5]
#define A2 c->r[6]
#define A3 c->r[7]
#define RET(v) (c->r[2] = (uint32_t)(v))

/* BIOS console (TTY): games print debug text through putchar/puts/printf.
 * Output is collected per line and written to the game's log, and with
 * --tty also to a file, unchanged. */
static char tty_line[256];
static int tty_len;
static FILE *tty_file;
static uint32_t tty_bytes, tty_lines;   /* a runaway program stops at 64 MB / 20000 log lines */
void bios_set_tty(const char *path) {
    if (tty_file) fclose(tty_file);
    tty_file = path ? fopen(path, "wb") : NULL;
    if (path && !tty_file) LOG("--tty: cannot write %s", path);
}
static void tty_putc(int ch) {
    ch &= 0xFF;
    if (tty_file) {
        if (++tty_bytes <= (64u << 20)) { fputc(ch, tty_file); if (ch == '\n') fflush(tty_file); }
        else { fputs("\n[--tty: output stopped at 64 MB]\n", tty_file); fclose(tty_file); tty_file = NULL; }
    }
    if (ch == '\n' || tty_len >= (int)sizeof tty_line - 1) {
        tty_line[tty_len] = 0;
        if (tty_len && ++tty_lines <= 20000) LOG("console: %s", tty_line);
        else if (tty_len && tty_lines == 20001) LOG("console: further output is not logged");
        tty_len = 0;
        if (ch == '\n') return;
    }
    if (ch == '\r') return;
    tty_line[tty_len++] = (char)(ch >= 32 || ch == '\t' ? ch : '?');
}
static void tty_puts(uint32_t a) { for (uint32_t ch; (ch = mem_r8(a)) != 0; a++) tty_putc((int)ch); }

/* printf with the guest's arguments (a1..a3, then the stack from sp+16) */
static void tty_printf(CPU *c) {
    uint32_t fmt = c->r[4], sp = c->r[29];
    int argn = 1;
#define NEXT_ARG() (argn < 4 ? c->r[4 + argn++] : mem_r32(sp + 4 * argn++))
    for (uint32_t ch; (ch = mem_r8(fmt)) != 0; fmt++) {
        if (ch != '%') { tty_putc((int)ch); continue; }
        /* flags may also follow the width ("%2-d" is left-justified width 2):
         * collect flags and width/precision apart, then rebuild the spec */
        char spec[24], flags[8], width[12]; int n = 0, nf = 0, nw = 0;
        fmt++;
        while ((ch = mem_r8(fmt)) != 0 && strchr("-+ #0123456789.lh", (int)ch)) {
            if (strchr("-+ #", (int)ch) || (ch == '0' && !nw)) { if (nf < 7 && !memchr(flags, (int)ch, nf)) flags[nf++] = (char)ch; }
            else if (ch != 'l' && ch != 'h' && nw < 11) width[nw++] = (char)ch;
            fmt++;
        }
        if (!ch) break;
        spec[n++] = '%';
        memcpy(spec + n, flags, nf); n += nf;
        memcpy(spec + n, width, nw); n += nw;
        char out[256];
        if (ch == '%') { tty_putc('%'); continue; }
        if (ch == 's') { char s[200]; read_guest_str(NEXT_ARG(), s, sizeof s); spec[n++] = 's'; spec[n] = 0; snprintf(out, sizeof out, spec, s); }
        else if (strchr("dicuxXop", (int)ch)) { spec[n++] = (char)(ch == 'p' ? 'x' : ch); spec[n] = 0; snprintf(out, sizeof out, spec, NEXT_ARG()); }
        else { out[0] = (char)ch; out[1] = 0; }
        for (char *o = out; *o; o++) tty_putc(*o);
    }
#undef NEXT_ARG
}

/* The BIOS C library (A-functions), written from their documented behaviour.
 * Returns 1 if fn was handled. */
static uint32_t g_rand = 1;
static int bios_libc(CPU *c, uint32_t fn) {
    uint32_t a = A0, b = A1, n = A2;
    switch (fn) {
    case 0x0E: case 0x0F: RET((int32_t)a < 0 ? (uint32_t)-(int32_t)a : a); return 1;   /* abs / labs */
    case 0x10: case 0x11: {                                     /* atoi / atol */
        char s[32]; read_guest_str(a, s, sizeof s); RET((uint32_t)atoi(s)); return 1; }
    case 0x15: {                                                /* strcat */
        uint32_t d = a; while (mem_r8(d)) d++;
        do { mem_w8(d++, (uint8_t)mem_r8(b)); } while (mem_r8(b++));
        RET(a); return 1; }
    case 0x16: {                                                /* strncat */
        uint32_t d = a; while (mem_r8(d)) d++;
        while (n-- && mem_r8(b)) mem_w8(d++, (uint8_t)mem_r8(b++));
        mem_w8(d, 0); RET(a); return 1; }
    case 0x17: case 0x18: {                                     /* strcmp / strncmp */
        uint32_t lim = fn == 0x18 ? n : 0xFFFFFFFFu; int r = 0;
        for (uint32_t i = 0; i < lim; i++) {
            int x = (int)mem_r8(a + i), y = (int)mem_r8(b + i);
            if (x != y) { r = x - y; break; }
            if (!x) break;
        }
        RET(r); return 1; }
    case 0x19: { uint32_t i = 0; do { mem_w8(a + i, (uint8_t)mem_r8(b + i)); } while (mem_r8(b + i++)); RET(a); return 1; }
    case 0x1A: {                                                /* strncpy */
        uint32_t i = 0;
        for (; i < n && mem_r8(b + i); i++) mem_w8(a + i, (uint8_t)mem_r8(b + i));
        for (; i < n; i++) mem_w8(a + i, 0);
        RET(a); return 1; }
    case 0x1B: { uint32_t i = 0; while (mem_r8(a + i)) i++; RET(i); return 1; }  /* strlen */
    case 0x1C: case 0x1E: {                                     /* index / strchr */
        for (uint32_t p = a;; p++) { uint32_t ch = mem_r8(p); if (ch == (b & 0xFF)) { RET(p); return 1; } if (!ch) break; }
        RET(0); return 1; }
    case 0x1D: case 0x1F: {                                     /* rindex / strrchr */
        uint32_t last = 0;
        for (uint32_t p = a;; p++) { uint32_t ch = mem_r8(p); if (ch == (b & 0xFF)) last = p; if (!ch) break; }
        RET(last); return 1; }
    case 0x25: RET(a >= 'a' && a <= 'z' ? a - 32 : a); return 1;               /* toupper */
    case 0x26: RET(a >= 'A' && a <= 'Z' ? a + 32 : a); return 1;               /* tolower */
    case 0x27: for (uint32_t i = 0; i < n; i++) mem_w8(b + i, (uint8_t)mem_r8(a + i)); RET(b); return 1;  /* bcopy(src, dst, n) */
    case 0x28: for (uint32_t i = 0; i < b; i++) mem_w8(a + i, 0); RET(a); return 1;                       /* bzero(p, n) */
    case 0x29: case 0x2D: {                                     /* bcmp / memcmp */
        int r = 0;
        for (uint32_t i = 0; i < n; i++) { int x = (int)mem_r8(a + i), y = (int)mem_r8(b + i); if (x != y) { r = x - y; break; } }
        RET(r); return 1; }
    case 0x2A: for (uint32_t i = 0; i < n; i++) mem_w8(a + i, (uint8_t)mem_r8(b + i)); RET(a); return 1;  /* memcpy */
    case 0x2B: for (uint32_t i = 0; i < n; i++) mem_w8(a + i, (uint8_t)b); RET(a); return 1;              /* memset */
    case 0x2C:                                                  /* memmove */
        if (a > b && a < b + n) { for (uint32_t i = n; i-- > 0;) mem_w8(a + i, (uint8_t)mem_r8(b + i)); }
        else for (uint32_t i = 0; i < n; i++) mem_w8(a + i, (uint8_t)mem_r8(b + i));
        RET(a); return 1;
    case 0x2E:                                                  /* memchr */
        for (uint32_t i = 0; i < n; i++) if (mem_r8(a + i) == (b & 0xFF)) { RET(a + i); return 1; }
        RET(0); return 1;
    case 0x2F: g_rand = g_rand * 0x41C64E6Du + 0x3039; RET((g_rand >> 16) & 0x7FFF); return 1;  /* rand */
    case 0x30: g_rand = a; RET(0); return 1;                                                    /* srand */
    case 0x33: RET(heap_alloc(a)); return 1;                                                    /* malloc */
    case 0x34: heap_free(a); RET(0); return 1;                                                  /* free */
    case 0x37: {                                                /* calloc */
        uint32_t p = heap_alloc(a * b);
        for (uint32_t i = 0; p && i < a * b; i++) mem_w8(p + i, 0);
        RET(p); return 1; }
    case 0x38: {                                                /* realloc */
        uint32_t p = heap_alloc(b), old = 0;
        for (int i = 0; i < nblk; i++) if (blk[i].addr == a) old = blk[i].size;
        for (uint32_t i = 0; p && a && i < old && i < b; i++) mem_w8(p + i, (uint8_t)mem_r8(a + i));
        if (a) heap_free(a);
        RET(p); return 1; }
    case 0x3B: RET(0xFFFFFFFFu); return 1;                      /* std_in_getchar: no console input */
    case 0x3C: tty_putc((int)a); RET(a); return 1;              /* std_out_putchar */
    case 0x3D: if (a) mem_w8(a, 0); RET(a); return 1;           /* std_in_gets: empty line */
    case 0x3E: tty_puts(a); RET(a); return 1;                   /* std_out_puts */
    case 0x3F: tty_printf(c); RET(0); return 1;                 /* printf */
    }
    return 0;
}

/* Less common BIOS functions (A/B/C tables), written from their documented
 * behaviour. Called when the main switches did not handle fn. */
static uint32_t strtok_next;
static int guest_cmp(CPU *c, uint32_t fn, uint32_t x, uint32_t y) {   /* call a guest comparator */
    uint32_t save[32], hi = c->hi, lo = c->lo;
    memcpy(save, c->r, sizeof save);
    c->r[4] = x; c->r[5] = y;
    c->r[29] -= 0x40;
    cpu_call(c, fn);
    int r = (int)c->r[2];
    memcpy(c->r, save, sizeof save); c->hi = hi; c->lo = lo;
    return r;
}
static int in_set(uint32_t ch, uint32_t set) { for (uint32_t k; (k = mem_r8(set)) != 0; set++) if (k == ch) return 1; return 0; }

/* Table entries the BIOS fills with dummies (psx-spx): "return 0" functions,
 * and SystemError entries, which only report an error. Neither ends the
 * game here: both return 0, and each is logged once. */
static int bios_dummy(CPU *c, uint32_t vec, uint32_t fn) {
    static uint8_t logged[3][256];
    int sys_err = 0, ret0 = 0;
    if (vec == 0xA0) {
        ret0 = (fn >= 0x57 && fn <= 0x5A) || (fn >= 0x73 && fn <= 0x77) || (fn >= 0x79 && fn <= 0x7B) || fn == 0x7D ||
               fn == 0x7F || fn == 0x80 || (fn >= 0x82 && fn <= 0x8F) || fn == 0xB0 || fn == 0xB1 || fn == 0xB3;
        sys_err = fn == 0x4F || fn == 0x50 || fn == 0x53 || fn == 0x9A || fn == 0x9B || fn == 0xA1;
    } else if (vec == 0xB0) {
        sys_err = (fn >= 0x1A && fn <= 0x1F) || (fn >= 0x21 && fn <= 0x23) || fn == 0x2A || fn == 0x2B || fn == 0x52 || fn == 0x5A;
    } else if (vec == 0xC0) {
        ret0 = (fn >= 0x0E && fn <= 0x11) || fn == 0x14;
        sys_err = fn == 0x0B;
    }
    if (!ret0 && !sys_err) return 0;
    uint8_t *l = &logged[(vec >> 4) - 0xA][fn & 0xFF];
    if (!*l) {
        *l = 1;
        if (sys_err) LOG("BIOS %02X:%02X: SystemError (a0=%08X a1=%08X, ra=%08X); continuing", vec, fn, A0, A1, c->r[31]);
        else LOG("BIOS %02X:%02X: dummy function, returns 0 (ra=%08X)", vec, fn, c->r[31]);
    }
    RET(0);
    return 1;
}

static int bios_more(CPU *c, uint32_t vec, uint32_t fn) {
    uint32_t a = A0, b = A1, n = A2;
    if (vec == 0xA0) {
        switch (fn) {
        case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: {   /* open/lseek/read/write/close: same as B32-B36 */
            c->r[9] = 0x32 + fn;
            return bios_call(c, 0xB0);
        }
        case 0x05: RET(0); return 1;                                 /* ioctl */
        case 0x06: case 0x3A: fatal("game called exit (BIOS %02X:%02X)", vec, fn); return 1;
        case 0x08: RET(0xFFFFFFFFu); return 1;                       /* getc(fd): no input */
        case 0x09: if (b == 1) tty_putc((int)a); RET(a); return 1;   /* putc(char, fd) */
        case 0x0A: {                                                 /* todigit */
            int ch = (int)(a & 0xFF);
            RET(ch >= '0' && ch <= '9' ? ch - '0' : (ch >= 'a' && ch <= 'z' ? ch - 'a' + 10 : (ch >= 'A' && ch <= 'Z' ? ch - 'A' + 10 : 9999999)));
            return 1;
        }
        case 0x0C: case 0x0D: {                                      /* strtoul / strtol(src, endp, base) */
            char s[64], *end;
            read_guest_str(a, s, sizeof s);
            unsigned long v = fn == 0x0C ? strtoul(s, &end, (int)n) : (unsigned long)strtol(s, &end, (int)n);
            if (b) mem_w32(b, a + (uint32_t)(end - s));
            RET(v); return 1;
        }
        case 0x12: {                                                 /* atob(src, num_dst) */
            char s[64], *end;
            read_guest_str(a, s, sizeof s);
            long v = strtol(s, &end, 0);
            mem_w32(b, (uint32_t)v);
            RET(a + (uint32_t)(end - s)); return 1;
        }
        case 0x20:                                                   /* strpbrk */
            for (uint32_t p = a; mem_r8(p); p++) if (in_set(mem_r8(p), b)) { RET(p); return 1; }
            RET(0); return 1;
        case 0x21: case 0x22: {                                      /* strspn / strcspn */
            uint32_t k = 0;
            while (mem_r8(a + k) && (in_set(mem_r8(a + k), b) == (fn == 0x21))) k++;
            RET(k); return 1;
        }
        case 0x23: {                                                 /* strtok(src, seps) */
            uint32_t p = a ? a : strtok_next;
            if (!p) { RET(0); return 1; }
            while (mem_r8(p) && in_set(mem_r8(p), b)) p++;
            if (!mem_r8(p)) { strtok_next = 0; RET(0); return 1; }
            uint32_t start = p;
            while (mem_r8(p) && !in_set(mem_r8(p), b)) p++;
            if (mem_r8(p)) { mem_w8(p, 0); strtok_next = p + 1; } else strtok_next = 0;
            RET(start); return 1;
        }
        case 0x24: {                                                 /* strstr */
            for (uint32_t p = a; mem_r8(p); p++) {
                uint32_t k = 0;
                while (mem_r8(b + k) && mem_r8(p + k) == mem_r8(b + k)) k++;
                if (!mem_r8(b + k)) { RET(p); return 1; }
            }
            RET(mem_r8(b) ? 0 : a); return 1;
        }
        case 0x31: {                                                 /* qsort(base, n, size, cmp): insertion sort */
            uint32_t base = a, cnt = b, sz = n, cmp = A3;
            uint8_t tmp[256];
            if (sz > sizeof tmp) { RET(0); return 1; }
            for (uint32_t i = 1; i < cnt; i++)
                for (uint32_t j = i; j > 0; j--) {
                    uint32_t x = base + (j - 1) * sz, y = base + j * sz;
                    if (guest_cmp(c, cmp, x, y) <= 0) break;
                    for (uint32_t k = 0; k < sz; k++) tmp[k] = (uint8_t)mem_r8(x + k);
                    for (uint32_t k = 0; k < sz; k++) mem_w8(x + k, (uint8_t)mem_r8(y + k));
                    for (uint32_t k = 0; k < sz; k++) mem_w8(y + k, tmp[k]);
                }
            RET(0); return 1;
        }
        case 0x36: {                                                 /* bsearch(key, base, n, size, cmp) */
            uint32_t key = a, base = b, cnt = n, sz = A3, cmp = mem_r32(c->r[29] + 16);
            uint32_t lo = 0, hi = cnt;
            while (lo < hi) {
                uint32_t mid = (lo + hi) / 2;
                int r = guest_cmp(c, cmp, key, base + mid * sz);
                if (!r) { RET(base + mid * sz); return 1; }
                if (r < 0) hi = mid; else lo = mid + 1;
            }
            RET(0); return 1;
        }
        case 0x40:                                                   /* SystemErrorUnresolvedException: the BIOS hangs */
            fatal("game reported an unresolved exception (BIOS A0:40, ra=%08X)", c->r[31]); return 1;
        case 0x46: case 0x47: {                                      /* GPU_dw / gpu_send_dma(x, y, w, h, src) */
            uint32_t src = mem_r32(c->r[29] + 16), words = (n * A3 + 1) / 2;
            gpu_gp0(0xA0000000u); gpu_gp0((b << 16) | (a & 0xFFFF)); gpu_gp0((A3 << 16) | (n & 0xFFFF));
            for (uint32_t i = 0; i < words; i++) gpu_gp0(mem_r32(src + i * 4));
            RET(0); return 1;
        }
        case 0x48: gpu_gp1(a); RET(0); return 1;                     /* SendGP1Command */
        case 0x4A: for (uint32_t i = 0; i < b; i++) gpu_gp0(mem_r32(a + i * 4)); RET(0); return 1;   /* GPU_cwp */
        case 0x4B: {                                                 /* send_gpu_linked_list */
            for (uint32_t p = a & 0x1FFFFC, guard = 0; guard < 0x100000; guard++) {
                uint32_t hdr = mem_r32(p | 0x80000000u), cnt = hdr >> 24;
                for (uint32_t i = 0; i < cnt; i++) gpu_gp0(mem_r32((p | 0x80000000u) + 4 + i * 4));
                if (hdr & 0x800000) break;
                p = hdr & 0x1FFFFC;
            }
            RET(0); return 1;
        }
        case 0x4C: case 0x4E: RET(0); return 1;                      /* gpu_abort_dma / gpu_sync */
        case 0x4D: RET(gpu_stat()); return 1;                        /* GetGPUStatus */
        case 0x52: RET(0x801FFFF0u); return 1;                       /* GetSysSp */
        case 0x54: case 0x55: case 0x56: case 0x57: case 0x58: case 0x59: case 0x5A: case 0x5B:
            RET(0); return 1;                                        /* _96_init/_bu_init/_96_remove/dummies */
        case 0x9C: RET(0); return 1;                                 /* SetConf */
        case 0x9D: mem_w32(a, 16); mem_w32(b, 4); mem_w32(n, 0x801FFF00u); RET(0); return 1;   /* GetConf */
        case 0x9F: case 0xA2: case 0xA3: RET(0); return 1;           /* SetMemSize / (De)EnqueueCdIntr */
        case 0xB4: RET(0); return 1;                                 /* GetSystemInfo */
        }
    } else if (vec == 0xB0) {
        switch (fn) {
        case 0x00: RET(heap_alloc(a)); return 1;                     /* alloc_kernel_memory */
        case 0x01: heap_free(a); RET(0); return 1;                   /* free_kernel_memory */
        case 0x02: {                                                 /* init_timer(t, reload, flags) */
            if (a > 2) { RET(0); return 1; }
            uint32_t mode = 0x0008 | ((n & 0x10) ? 0x0050 : 0) | ((n & 0x1000) ? 0x0200 : 0);
            timers_write(0x108 + a * 16, b);
            timers_write(0x104 + a * 16, mode);
            RET(1); return 1;
        }
        case 0x03: RET(a <= 2 ? timers_read(0x100 + a * 16) : 0); return 1;   /* get_timer */
        case 0x04: if (a <= 2) g_imask |= 1u << (4 + a); RET(1); return 1;  /* enable_timer_irq */
        case 0x05: if (a <= 2) g_imask &= ~(1u << (4 + a)); RET(1); return 1;  /* disable_timer_irq */
        case 0x06: if (a <= 2) timers_write(0x100 + a * 16, 0); RET(1); return 1;  /* restart_timer */
        case 0x0E: RET(open_thread(A0, A1, A2)); return 1;          /* OpenThread(pc, sp, gp) */
        case 0x0F: LOGN(2, "CloseThread(%08X) current %d", A0, th_cur);
                   /* a thread may close itself (it keeps running until it switches
                    * away); its slot is free for the next OpenThread from another thread */
                   if ((A0 & 0xFFFF) && (A0 & 0xFFFF) < NTHREADS) { th[A0 & 0xFFFF].used = 0; tcb_store(A0 & 0xFFFF); }
                   RET(1); return 1;                                 /* CloseThread */
        case 0x10: change_thread(c, A0); return 1;                   /* ChangeThread */
        case 0x16: RET(pad_old_value); return 1;                     /* OutdatedPadGetButtons */
        case 0x20:                                                   /* UnDeliverEvent(class, spec) */
            for (int i = 0; i < NEVENTS; i++)
                if (ev[i].status == EvStALREADY && ev[i].cls == a && ev[i].spec == b && ev[i].mode == 0x2000) { ev[i].status = EvStACTIVE; ev_store(i); }
            RET(0); return 1;
        case 0x37: RET(0); return 1;                                 /* ioctl */
        case 0x38: fatal("game called exit (BIOS %02X:%02X)", vec, fn); return 1;
        case 0x3A: RET(0xFFFFFFFFu); return 1;                       /* getc(fd) */
        case 0x3B: if (b == 1) tty_putc((int)a); RET(a); return 1;   /* putc(char, fd) */
        case 0x40: RET(1); return 1;                                 /* cd */
        case 0x44: case 0x46: RET(0); return 1;                      /* rename / undelete: not supported, report failure */
        case 0x47: case 0x48: case 0x49: RET(0); return 1;           /* AddDrv / DelDrv / PrintInstalledDevices */
        case 0x51: case 0x53: RET(0xFFFFFFFFu); return 1;            /* Krom2RawAdd / Krom2Offset: -1, not available.
                                                                      * PCX does not ship the BIOS ROM font (docs/LEGAL.md) */
        case 0x54: case 0x55: RET(0); return 1;                      /* GetLastError / GetLastFileError */
        case 0x58: RET(0); return 1;                                 /* get_bu_callback_port */
        }
    } else if (vec == 0xC0) {
        switch (fn) {
        case 0x00: case 0x01: case 0x07: case 0x09: case 0x0C: case 0x0D: case 0x12: case 0x13: case 0x1C:
            RET(0); return 1;          /* kernel setup calls: the replacement BIOS is already set up */
        case 0x08: heap_base = a; heap_size = b; heap_ready = 0; RET(0); return 1;   /* SysInitMemory */
        }
    }
    return bios_dummy(c, vec, fn);
}

int bios_call(CPU *c, uint32_t vec) {
    uint32_t fn = c->r[9] & 0xFF;
    char path[128];
    if (vec == 0xA0) {
        switch (fn) {
        case 0x13: {                                          /* setjmp(buf) */
            static const int regs[12] = { 31, 29, 30, 16, 17, 18, 19, 20, 21, 22, 23, 28 };
            for (int i = 0; i < 12; i++) mem_w32(A0 + i * 4, c->r[regs[i]]);
            RET(0); return 1;
        }
        case 0x14: {                                          /* longjmp(buf, val) */
            /* restores ra, sp, fp, s0-s7, gp and "returns" from setjmp with
             * val (not changed to 1 when 0, as in the BIOS). The interpreter
             * continues at the restored ra. */
            static const int regs[12] = { 31, 29, 30, 16, 17, 18, 19, 20, 21, 22, 23, 28 };
            uint32_t buf = A0, val = A1;
            for (int i = 0; i < 12; i++) c->r[regs[i]] = mem_r32(buf + i * 4);
            LOGN(2, "longjmp(%08X, %u) -> ra %08X sp %08X", buf, val, c->r[31], c->r[29]);
            RET(val); return 1;
        }
        case 0x39: heap_base = A0; heap_size = A1; heap_ready = 0; RET(0); return 1;
        case 0x44: overlay_flush(); RET(0); return 1;        /* FlushCache */
        case 0x49: gpu_gp1(0x04000000); gpu_gp0(A0); RET(0); return 1; /* GPU_cw */
        case 0x41: read_guest_str(A0, path, sizeof path); RET(exe_load(path, A1, 0) ? mem_r32(A1) : 0); return 1;  /* LoadTest */
        case 0x42: read_guest_str(A0, path, sizeof path); RET(exe_load(path, A1, 1)); return 1;     /* Load */
        case 0x43: exe_exec(c, A0, A1, A2); return 1;                                             /* Exec */
        case 0x51: read_guest_str(A0, path, sizeof path); load_exec(c, path, A1, A2); return 1;   /* LoadExec */
        case 0x70: case 0x71: case 0x72: RET(0); return 1;   /* _bu_init/_96_init/_96_remove */
        case 0xAB: case 0xAC:                                 /* _card_info / _card_async_load_directory */
            card_queue(card_info(A0));
            RET(1); return 1;
        case 0xAD: RET(0); return 1;                         /* set_card_auto_format */
        }
    } else if (vec == 0xB0) {
        switch (fn) {
        case 0x07: LOGN(3, "DeliverEvent(%08X, %04X)", A0, A1); deliver_event(c, A0, A1); RET(0); return 1;
        case 0x08: RET(open_event(A0, A1, A2, A3)); return 1;
        case 0x09: if ((A0 & 0xFFFF) < NEVENTS) { ev[A0 & 0xFFFF].status = EvStFREE; ev_store(A0 & 0xFFFF); } RET(1); return 1;
        case 0x0A: RET(wait_event(c, A0 & 0xFFFF & (NEVENTS - 1))); return 1;
        case 0x0B: { int i = A0 & 0xFFFF & (NEVENTS - 1); Event *e = &ev[i]; if (e->status == EvStALREADY) { e->status = EvStACTIVE; ev_store(i); RET(1); } else RET(0); return 1; }
        case 0x0C: { int i = A0 & 0xFFFF & (NEVENTS - 1); Event *e = &ev[i]; if (e->status != EvStFREE) { e->status = EvStACTIVE; ev_store(i); } RET(1); return 1; }
        case 0x0D: { int i = A0 & 0xFFFF & (NEVENTS - 1); Event *e = &ev[i]; if (e->status != EvStFREE) { e->status = EvStDISABLED; ev_store(i); } RET(1); return 1; }
        case 0x12: LOG("BIOS InitPad(%08X, %u, %08X, %u)", A0, A1, A2, A3);
                   pad_buf[0] = A0; pad_siz[0] = A1; pad_buf[1] = A2; pad_siz[1] = A3; RET(2); return 1;
        case 0x13: pad_started = 1; RET(1); return 1;
        case 0x14: pad_started = 0; RET(1); return 1;
        case 0x15: LOG("BIOS OutdatedPadInitAndStart(%u, %08X)", A0, A1); pad_old_dest = A1; RET(2); return 1;
        case 0x17: /* ReturnFromException */
            if (in_irq) longjmp(irq_jb, 1);
            return 1;
        case 0x18: hook_addr = 0; return 1;
        case 0x19: hook_addr = A0; LOG("SetCustomExitFromException(%08X) ra=%08X", A0, mem_r32(A0)); return 1;
        case 0x32: read_guest_str(A0, path, sizeof path); RET(file_open(c, path, A1)); LOG("open(%s,%X) -> %d", path, A1, (int)c->r[2]); return 1;
        case 0x33: {
            int fd = (int)A0;
            if (fd < 2 || fd >= 16 || !fh[fd].used) { RET(-1); return 1; }
            if (A2 == 0) fh[fd].pos = (int)A1; else if (A2 == 1) fh[fd].pos += (int)A1;
            LOG("lseek(fd %d, %d, %d) -> %d", fd, (int)A1, (int)A2, fh[fd].pos);
            RET(fh[fd].pos); return 1;
        }
        case 0x34: RET(file_rw(c, (int)A0, A1, (int)A2, 0)); return 1;
        case 0x35:                                             /* write(fd, buf, len); fd 1 is the console */
            if (A0 == 1) { for (uint32_t i = 0; i < A2; i++) tty_putc((int)mem_r8(A1 + i)); RET(A2); return 1; }
            RET(file_rw(c, (int)A0, A1, (int)A2, 1)); return 1;
        case 0x36: if ((int)A0 >= 2 && (int)A0 < 16) fh[A0].used = 0; RET(A0); return 1;
        case 0x42:
            read_guest_str(A0, path, sizeof path);
            if ((dir_slot = mc_select(path)) < 0) { dir_slot = 0; RET(0); return 1; }
            strncpy(dir_pattern, strip_dev(path), sizeof dir_pattern - 1);
            if (!dir_pattern[0]) strcpy(dir_pattern, "*");
            dir_iter_blk = 0; dir_entry_out = A1;
            RET(dir_next());
            return 1;
        case 0x43: dir_entry_out = A0; RET(dir_next()); return 1;
        case 0x45: {
            read_guest_str(A0, path, sizeof path);
            if (mc_select(path) < 0) { RET(0); return 1; }
            int b = mc_find(strip_dev(path));
            if (b < 0) { RET(0); return 1; }
            while (b >= 0) { uint8_t *d = mc_dir(b); int nx = mc_next_block(b); d[0] = 0xA0 | (d[0] & 0x0F); mc_checksum(d); b = nx; }
            mc_save(); RET(1); return 1;
        }
        case 0x5B: LOGN(1, "ChangeClearPad(%u)", A0); clear_pad = A0 != 0; return 1;
        case 0x3C: RET(0xFFFFFFFFu); return 1;                     /* std_in_getchar: no console input */
        case 0x3D: tty_putc((int)A0); RET(A0); return 1;           /* std_out_putchar */
        case 0x3E: if (A0) mem_w8(A0, 0); RET(A0); return 1;       /* std_in_gets: empty line */
        case 0x3F: tty_puts(A0); RET(A0); return 1;                /* std_out_puts */
        case 0x4A: case 0x4B: case 0x4C: RET(1); return 1;      /* InitCARD/StartCARD/StopCARD */
        case 0x4D:                                               /* _card_info(port) */
            card_queue(card_info(A0));
            RET(1); return 1;
        case 0x4E: case 0x4F: {                                  /* _card_write / _card_read */
            uint32_t port = A0, sec = A1, buf = A2;
            int slot = (port >> 4) & 1;
            if (!mc_present(slot)) { card_queue(0x0100); RET(0); return 1; }   /* no card: timeout */
            mc_slot = slot; mc_load();
            if (sec >= 1024) { card_queue(0x8000); RET(0); return 1; }
            uint8_t *p = mc + sec * 128;
            for (int i = 0; i < 128; i++) {
                if (fn == 0x4E) p[i] = (uint8_t)mem_r8(buf + i);
                else mem_w8(buf + i, p[i]);
            }
            if (fn == 0x4E) mc_save();
            card_queue(0x0004);
            LOGN(2, "_card_%s(port %X, sector %u)", fn == 0x4E ? "write" : "read", port, sec);
            RET(1); return 1;
        }
        case 0x50: RET(1); return 1;                             /* _new_card */
        case 0x5C: RET(1); return 1;                             /* _card_status */
        case 0x5D: RET(1); return 1;                             /* _card_wait */
        case 0x41:                                               /* format(dev) */
            read_guest_str(A0, path, sizeof path);
            if (mc_select(path) < 0) { RET(0); return 1; }
            mc_format(); mc_save(); RET(1); return 1;
        case 0x56: RET(0x00000674); return 1;   /* GetC0Table */
        case 0x57: RET(0x00000874); return 1;   /* GetB0Table */
        }
    } else if (vec == 0xC0) {
        switch (fn) {
        case 0x02: enq_int(A0, A1); RET(0); return 1;
        case 0x06:                                            /* ExceptionHandler: the default handler, */
            if (cpu_in_custom_exception()) {                  /* entered from a game's own 80000080h handler */
                bios_irq(c);
                cpu_exception_return(c);                      /* does not return */
            }
            RET(0); return 1;
        case 0x03: deq_int(A0, A1); RET(0); return 1;
        case 0x0A: { int n = A0 & 3; LOGN(1, "ChangeClearRCnt(%u, %u)", A0, A1); RET(clear_rcnt[n]); clear_rcnt[n] = A1 != 0; return 1; }
        }
    }
    if (vec == 0xA0 && bios_libc(c, fn)) return 1;
    if (bios_more(c, vec, fn)) return 1;
    fatal("unimplemented BIOS call %02X:%02X (ra=%08X)", vec, fn, c->r[31]);
    return 0;
}

void bios_init(void) {
    memset(ev, 0, sizeof ev);
    memset(int_queue, 0, sizeof int_queue);
    hook_addr = 0;
    /* Function tables in kernel RAM: games only peek at them (e.g. the Psy-Q
     * exception-handler patch), so point every entry at a blank area. */
    for (int i = 0; i < 0xC0; i++) mem_w32(0x00000200 + i * 4, KTABLE_BLANK);
    for (int i = 0; i < 0x80; i++) mem_w32(0x00000874 + i * 4, KTABLE_BLANK);
    for (int i = 0; i < 0x20; i++) mem_w32(0x00000674 + i * 4, KTABLE_BLANK);
    /* exception vector, and C(06h) pointing at a copy of it, so a game's own
     * handler can pass interrupts on to the BIOS */
    for (int i = 0; i < 4; i++) { mem_w32(0x80 + i * 4, exc_vector[i]); mem_w32(KRAM_EXC_COPY + i * 4, exc_vector[i]); }
    mem_w32(0x00000674 + 6 * 4, KSEG0(KRAM_EXC_COPY));
    /* table of tables: (address, size) of the PCB, TCB and EvCB arrays */
    mem_w32(0x108, KSEG0(KRAM_PCB)); mem_w32(0x10C, 4);
    mem_w32(0x110, KSEG0(KRAM_TCB)); mem_w32(0x114, NTHREADS * 0xC0);
    mem_w32(0x120, KSEG0(KRAM_EVCB)); mem_w32(0x124, NEVENTS * 0x1C);
    for (int i = 0; i < NEVENTS; i++) ev_store(i);
    th[0].used = 1;
    for (int i = 0; i < NTHREADS; i++) tcb_store(i);
    pcb_store();
}

/* The game's replacement for A(40h) SystemErrorUnresolvedException: the
 * entry at 300h in the A-function table, which the kernel calls for an
 * exception nobody handles. 0 while the entry still points at the blank
 * area (the BIOS's own function, which hangs). */
uint32_t bios_unresolved_hook(void) {
    uint32_t a = mem_r32(0x00000200 + 0x40 * 4);
    return a == KTABLE_BLANK ? 0 : a;
}

/* 1 if the game replaced the exception vector at 80000080h */
int bios_vector_patched(void) {
    for (int i = 0; i < 4; i++) if (mem_r32(0x80 + i * 4) != exc_vector[i]) return 1;
    return 0;
}

/* SYS(03h) ChangeThreadSubFunction(tcb): switch to the thread whose TCB
 * is at that address */
void bios_change_thread_tcb(CPU *c, uint32_t tcb) {
    uint32_t o = (tcb & 0x1FFFFF) - KRAM_TCB;
    if (o >= NTHREADS * 0xC0 || o % 0xC0) { LOG("ChangeThreadSubFunction(%08X): not a TCB", tcb); return; }
    change_thread(c, 0xFF000000u | (o / 0xC0));
}

/* DeliverEvent for the CPU exception class (cpu.c: SYS(04h+), BREAK) */
void bios_deliver_event(uint32_t cls, uint32_t spec) { deliver_event(&g_cpu, cls, spec); }
