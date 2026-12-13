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
 * games that read them; the table of tables at 100h points to them and to
 * the interrupt chains (ExCB). */
#define KRAM_EVCB 0x0000A000u     /* NEVENTS x 1Ch: class, status, spec, mode, func */
#define KRAM_TCB  0x0000A400u     /* NTHREADS x C0h: status, -, r0-r31, epc, hi, lo, sr, cause */
#define KRAM_PCB  0x0000AA00u     /* pointer to the current TCB */
#define KRAM_EXCB 0x0000AA20u     /* 4 x 8 bytes: the first element of each interrupt priority chain */
#define KSEG0(a) (0x80000000u | (a))

/* The exception vector at 80000080h: by default four opcodes that jump
 * straight to the BIOS handler, whose address is also in the C(06h) table
 * entry (as on the console, replacing that entry does not change where
 * exceptions go). A game that writes its own handler there gets it called on
 * interrupts (cpu.c:exception_irq). */
static const uint32_t exc_vector[4] = {
    0x3C1A8000u,   /* lui k0, 8000h */
    0x275A0E80u,   /* addiu k0, k0, 0E80h  (KRAM_EXC_COPY: C(06h) ExceptionHandler) */
    0x03400008u,   /* jr k0 */
    0x00000000u,
};
#define KRAM_EXC_COPY 0x00000E80u /* C(06h): handled by the HLE BIOS; holds a copy of the vector */

/* The A, B and C function tables in kernel RAM (psx-spx: 200h, 874h, 674h).
 * The code at A0h/B0h/C0h jumps through them, so a game that writes an entry
 * replaces that function. Each entry starts out pointing at an address of
 * its own in a stub area of kernel RAM; the CPU module hands a call or jump
 * to any of these addresses (bios_entry) to the HLE function. A game that
 * saves an entry and later calls it, after replacing it with its own
 * function, so reaches the HLE function again. The stub area holds no code.
 * C(06h), the exception handler, points at KRAM_EXC_COPY instead. */
#define KTAB_A  0x00000200u
#define KTAB_B  0x00000874u
#define KTAB_C  0x00000674u
#define NFN_A   0xC0u
#define NFN_B   0x80u
#define NFN_C   0x20u
#define KSTUB_A 0x00001000u       /* NFN_A words */
#define KSTUB_B 0x00001300u       /* NFN_B words */
#define KSTUB_C 0x00001500u       /* NFN_C words, up to 1580h */
/* Two kernel functions that have no table entry, at fixed offsets from
 * B(5Bh) ChangeClearPad, which games find through B(57h) GetB0Table (psx-spx,
 * BIOS Patches: patch_pad_error_handling_and_get_pad_enable_functions):
 * B(5Bh)+884h SetPadEnableFlag and B(5Bh)+894h ClearPadEnableFlag. A call
 * to these addresses runs them as B0h functions 100h and 101h. The same
 * patch clears words at B(5Bh)+594h, and others write delay code at
 * B(5Bh)+9C8h and near C(06h)+70h's address: kernel RAM that holds nothing
 * here, so those writes change nothing. */
#define KPAD_ENABLE_SET   (KSTUB_B + 0x5B * 4 + 0x884)
#define KPAD_ENABLE_CLEAR (KSTUB_B + 0x5B * 4 + 0x894)
#define FN_SET_PAD_ENABLE   0x100u
#define FN_CLEAR_PAD_ENABLE 0x101u
/* The device table (DCB) that 150h/154h point to, one 50h-byte entry per
 * device: name, flags, sector size, description, then 16 function pointers
 * (init, open, inout, close, ioctl, read, write, erase, undelete, firstfile,
 * nextfile, format, cd, rename, remove, testdevice). Some games look a
 * device up there and replace one of its functions (a memory card library
 * hooks "bu"'s firstfile), so firstfile calls through the table. The
 * pointers go to two stub addresses: firstfile, and one that does nothing. */
#define KRAM_DCB        0x0000B000u   /* 3 x 50h */
#define KRAM_DCB_FCB    0x0000B100u   /* the file control block passed to a device's firstfile */
#define KRAM_DCB_TEXT   0x0000B180u   /* names and descriptions */
#define KDEV_NOP        0x0000B200u
#define KDEV_FIRSTFILE  0x0000B208u
#define FN_DEV_NOP       0x102u
#define FN_DEV_FIRSTFILE 0x103u
#define NDEV 3
#define DEV_BU 2
static int stub_decode(uint32_t addr, uint32_t *vec, uint32_t *fn);
#define KRAM_EXIT_DEFAULT 0x00000E00u /* ResetEntryInt's exit structure (30h bytes) */
#define KRAM_VERSION      0x00000E40u /* GetSystemInfo(2)'s version string */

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
            if (sched_next() > c->cyc) c->cyc = sched_next();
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
/* The priority chains of SysEnqIntRP live in kernel RAM, in the ExCB array
 * that the table of tables at 100h points to (psx-spx "BIOS Memory Map"):
 * one 8-byte entry per priority whose first word is the chain's first
 * element. Some libraries add their handlers by linking them into a chain
 * there themselves instead of calling SysEnqIntRP (a Japanese 3D platformer's
 * memory card driver does), so the chains are read from it each time. */
#define int_head(prio) mem_r32(KRAM_EXCB + (uint32_t)(prio) * 8)
#define int_set_head(prio, e) mem_w32(KRAM_EXCB + (uint32_t)(prio) * 8, (e))
static uint32_t hook_addr;
static int clear_pad = 1, clear_rcnt[4] = { 1, 1, 1, 1 };
static jmp_buf irq_jb;
static int in_irq;

static void enq_int(uint32_t prio, uint32_t elem) {
    if (prio > 3) return;
    mem_w32(elem, int_head(prio));
    int_set_head(prio, elem);
    LOG("SysEnqIntRP(%d, %08X) handler=%08X verifier=%08X", prio, elem, mem_r32(elem + 4), mem_r32(elem + 8));
}
static void deq_int(uint32_t prio, uint32_t elem) {
    if (prio > 3) return;
    if (int_head(prio) == elem) { int_set_head(prio, mem_r32(elem)); return; }
    for (uint32_t cur = int_head(prio); cur; cur = mem_r32(cur))
        if (mem_r32(cur) == elem) { mem_w32(cur, mem_r32(elem)); return; }
}

/* DefInt (priority 3): the event class of each IRQ (psx-spx "Default IRQ
 * Handler Events"); IRQ5 and IRQ6 share F0000006h, as in the BIOS. */
static const uint8_t defint_class[11] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x06, 0x08, 0x0B, 0x09, 0x0A };
static uint8_t irq_autoack[11];          /* C(0Dh) SetIrqAutoAck: off for all by default */
static int cd_irq_pending(void);
static void cd_irq(CPU *c);
static int th_pending = -1;              /* ChangeTh inside an IRQ handler: switch when it ends */
static void switch_thread(CPU *c, int i);

void bios_irq(CPU *c) {
    in_irq = 1;
    if (setjmp(irq_jb) == 0) {
        for (int prio = 0; prio < 4; prio++) {
            /* the BIOS's own CD handler sits in the priority 0 chain behind
             * the handlers the program added */
            if (prio == 1 && cd_irq_pending()) cd_irq(c);
            for (uint32_t e = int_head(prio); e; e = mem_r32(e)) {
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
        /* DefInt: F0000001h-F000000Bh, spec 1000h, for each enabled IRQ that
         * is still pending; acknowledged here only where SetIrqAutoAck asks */
        uint32_t left = g_istat & g_imask;
        for (int n = 0; n < 11; n++) {
            if (!(left & (1u << n))) continue;
            deliver_event(c, 0xF0000000u | defint_class[n], 0x1000);
            if (irq_autoack[n]) g_istat &= ~(1u << n);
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
    if (th_pending >= 0) {
        /* ChangeTh was called inside the handler: the BIOS returns from the
         * exception into the new current thread. The interrupted thread
         * resumes here when it is switched back to, and the exception code
         * restores its registers. */
        int i = th_pending;
        th_pending = -1;
        switch_thread(c, i);
    }
}

/* --------------------------------------------------------------- pads */
static uint32_t pad_buf[2], pad_siz[2], pad_old_dest, pad_old_value;
static int pad_started;
/* psx-spx: while the "pad_enable_flag" is set, the pad/card IRQ handler
 * reads both pads on VBlank. B(12h) InitPAD sets it, B(4Ah)
 * InitCARD(pad_enable) sets or clears it, and so do the two functions at
 * KPAD_ENABLE_SET / KPAD_ENABLE_CLEAR. */
static int pad_enable = 1;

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
    if (!pad_started || !pad_enable) return;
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
static void switch_thread(CPU *c, int i) {
    if (i >= NTHREADS || (i && !th[i].used) || i == th_cur) return;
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
static void change_thread(CPU *c, uint32_t h) {
    int i = (int)(h & 0xFFFF);
    c->r[2] = 1;
    if ((h >> 24) != 0xFF || i >= NTHREADS || (i && !th[i].used) || i == th_cur) return;
    if (in_irq) {
        /* inside an interrupt handler the switch takes effect when the
         * handler returns (bios_irq); a program's own exception vector
         * cannot be left on another thread here */
        if (cpu_in_custom_exception())
            fatal("ChangeThread inside the program's own exception handler is not supported (ra=%08X)", c->r[31]);
        LOGN(2, "ChangeThread %d -> %d inside an IRQ handler: switching when it returns", th_cur, i);
        th_pending = i;
        return;
    }
    switch_thread(c, i);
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

/* File names on the card have up to 20 characters. "?" matches any one
 * character; "*" (firstfile2/nextfile only) matches all that follow. */
static int name_match(const char *pat, const char *s, int star) {
    for (int i = 0; i < 20; i++) {
        if (star && pat[i] == '*') return 1;
        if (pat[i] == '?' && s[i]) continue;
        if (pat[i] != s[i]) return 0;
        if (!pat[i]) return 1;
    }
    return 1;
}
/* first directory block with this status (51h a file, A1h a deleted file)
 * whose name matches */
static int mc_find(const char *name, uint8_t status) {
    for (int b = 0; b < 15; b++) {
        uint8_t *d = mc_dir(b);
        char nm[21]; memcpy(nm, d + 10, 20); nm[20] = 0;
        if (d[0] == status && name_match(name, nm, 0)) return b;
    }
    return -1;
}
static int mc_next_block(int b) { uint16_t n; memcpy(&n, mc_dir(b) + 8, 2); return n == 0xFFFF ? -1 : n; }

/* cd: a disc file; lba: its first sector; err: the handle's error number;
 * tty: the console ("tty:", "tty00:", "tty01:") */
typedef struct FileH { int used, first_blk, pos, size, mode, slot, cd; uint32_t lba, err; int tty; } FileH;
static FileH fh[16];

/* Memory card I/O that completes later: each request waits its turn in a
 * queue and finishes after its own delay, one at a time, like the real card
 * interrupt. The data moves when the request completes, and the completion
 * events are delivered then. _card_status reports the slot busy until then. */
enum { CARDOP_EVENT, CARDOP_SECTOR, CARDOP_FILE };
typedef struct CardOp {
    int kind, slot, write, fd, len;
    uint32_t spec, sec, buf;     /* spec: the event to deliver (CARDOP_EVENT) */
    uint32_t st;                 /* CARDOP_EVENT: _card_status once done */
    uint32_t delay;              /* cycles from the start of this request */
} CardOp;

/* _card_status values (psx-spx): 01h ready, 02h busy/read, 04h busy/write,
 * 08h busy/info, 11h failed/timeout (no card), 21h failed/general error */
static uint32_t card_st[2] = { 1, 1 };
static int card_busy(int slot) { return card_st[slot] == 0x02 || card_st[slot] == 0x04 || card_st[slot] == 0x08; }

static void card_events_raise(uint32_t spec) {
    LOGN(2, "card event %04X", spec);
    deliver_event(&g_cpu, 0xF0000011u, spec);
    deliver_event(&g_cpu, 0xF4000001u, spec);
}

/* A single card command (_card_info, _card_read, _card_write) takes a few
 * hundred microseconds. The file functions in asynchronous mode go at the
 * BIOS's own pace instead: it moves one sector per frame and serves slot 1
 * only on every second frame (psx-spx "Poor Memcard Performance"), so two
 * frames per 80h-byte sector. */
#define CARD_DELAY 20000
#define CARD_FILE_SECTOR (CPU_HZ / 30)
static CardOp card_q[32];
static int card_qn;
static void card_op_done(const CardOp *op);

static void card_event_fire(uint64_t when) {
    if (!card_qn) return;
    CardOp op = card_q[0];
    memmove(card_q, card_q + 1, sizeof(CardOp) * (card_qn - 1));
    card_qn--;
    if (card_qn) sched_set(EV_CARD, when + card_q[0].delay, card_event_fire);
    card_op_done(&op);
}

static int bu_cb_port;                   /* slot of the latest card request, for B(58h) */
static void card_push(const CardOp *op) {
    if (op->slot >= 0) bu_cb_port = op->slot;
    if (card_qn >= 32) return;
    card_q[card_qn++] = *op;
    if (card_qn == 1) sched_set(EV_CARD, g_cpu.cyc + op->delay, card_event_fire);
}

/* a request that only ends with an event (and the slot's status) */
static void card_queue_st(int slot, uint32_t busy_st, uint32_t spec, uint32_t done_st) {
    CardOp op = { CARDOP_EVENT, slot, 0, 0, 0, spec, 0, 0, done_st, CARD_DELAY };
    card_st[slot] = busy_st;
    card_push(&op);
}
static void card_queue(uint32_t spec) {
    CardOp op = { CARDOP_EVENT, -1, 0, 0, 0, spec, 0, 0, 0, CARD_DELAY };
    card_push(&op);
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

/* File functions (B(32h)-B(36h), psx-spx "BIOS File Functions"). Handles
 * 2-15 are files on a memory card ("bu00:", "bu10:") or on the disc
 * ("cdrom:", read only, synchronous). Card files are read and written in
 * whole 80h-byte sectors at 80h-aligned positions, as the BIOS requires.
 * Failing calls set the error number that _get_errno (B(54h)) and, for a
 * handle, _get_error (B(55h)) return. */
enum { FE_NOENT = 0x02, FE_PORT = 0x06, FE_BADF = 0x09, FE_IO = 0x10, FE_EXIST = 0x11, FE_XDEV = 0x12,
       FE_NODEV = 0x13, FE_INVAL = 0x16, FE_MFILE = 0x18, FE_NOSPC = 0x1C };
static uint32_t file_errno;
static int tty_mounted = 1;              /* C(1Bh) KernelRedirect: the TTY device is installed */
static uint32_t conf[3] = { 16, 4, 0x801FFF00u };   /* SetConf/GetConf: EvCBs, TCBs, stack top */
static char cd_dir[128];                 /* B(40h) cd: current directory on the disc */
static int disc_find(const char *path, uint32_t *lba, uint32_t *size);
static int disc_user(uint32_t lba, uint8_t *out);

static int is_cdrom(const char *path) { return !_strnicmp(path, "cdrom", 5) && strchr(path, ':'); }

static int file_open(CPU *c, const char *path, uint32_t mode) {
    (void)c;
    if (is_cdrom(path)) {
        uint32_t lba, size;
        if (!disc_find(path, &lba, &size)) { file_errno = FE_NOENT; return -1; }
        for (int i = 2; i < 16; i++) {
            if (fh[i].used) continue;
            fh[i] = (FileH){ 1, 0, 0, (int)size, (int)mode, 0, 1, lba, 0, 0 };
            return i;
        }
        file_errno = FE_MFILE;
        return -1;
    }
    if (!strncmp(path, "tty", 3) && strchr(path, ':')) {
        if (!tty_mounted) { file_errno = FE_NODEV; return -1; }
        /* the console: the BIOS's dummy TTY (no DUART), output goes to the
         * log; ports 2 and up do not exist (error 06h) */
        uint32_t port = (uint32_t)strtoul(path + 3, NULL, 16);
        if (port >= 2) { file_errno = FE_PORT; return -1; }
        for (int i = 2; i < 16; i++) {
            if (fh[i].used) continue;
            fh[i] = (FileH){ 1, 0, 0, 0, (int)mode, 0, 0, 0, 0, 1 };
            return i;
        }
        file_errno = FE_MFILE;
        return -1;
    }
    if (strncmp(path, "bu", 2) != 0) { LOG("open: unsupported device: %s", path); file_errno = FE_NODEV; return -1; }
    if (mc_select(path) < 0) { LOG("open: no card: %s", path); file_errno = FE_IO; return -1; }
    const char *name = strip_dev(path);
    int b = mc_find(name, 0x51);
    if (mode & 0x200) {
        if (b >= 0) { file_errno = FE_EXIST; return -1; }
        int nblk = (mode >> 16) & 0xFFFF; if (!nblk) nblk = 1;
        int blocks[15], got = 0;
        for (int i = 0; i < 15 && got < nblk; i++) if ((mc_dir(i)[0] & 0xF0) == 0xA0) blocks[got++] = i;
        if (got < nblk) { file_errno = FE_NOSPC; return -1; }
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
    if (b < 0) { file_errno = FE_NOENT; return -1; }
    for (int i = 2; i < 16; i++) {
        if (!fh[i].used) {
            uint32_t sz; memcpy(&sz, mc_dir(b) + 4, 4);
            fh[i] = (FileH){ 1, b, 0, (int)sz, (int)mode, mc_slot, 0, 0, 0, 0 };
            return i;
        }
    }
    file_errno = FE_MFILE;
    return -1;
}

static FileH *file_handle(int fd) {
    if (fd < 2 || fd >= 16 || !fh[fd].used) { file_errno = FE_BADF; return NULL; }
    return &fh[fd];
}
static int file_fail(FileH *h, uint32_t err) { file_errno = err; h->err = err; return -1; }

/* Moves whole sectors between a card file and RAM at the handle's position;
 * returns the bytes moved. */
static int card_file_xfer(FileH *h, uint32_t buf, int len, int write) {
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
    return done;
}

static void tty_putc(int ch);
static int file_rw(CPU *c, int fd, uint32_t buf, int len, int write) {
    FileH *h = file_handle(fd);
    if (!h) return -1;
    if (h->tty) {                                  /* console: output to the log, no input */
        if (len < 0) return file_fail(h, FE_INVAL);
        if (write) { for (int i = 0; i < len; i++) tty_putc((int)mem_r8(buf + i)); return len; }
        return 0;
    }
    if (h->cd) {                                   /* disc file: read only */
        if (write) return 0;
        if (len < 0 || h->pos >= h->size) return file_fail(h, FE_INVAL);
        int done = 0;
        uint8_t s[2048];
        while (done < len && h->pos < h->size) {
            if (!disc_user(h->lba + h->pos / 2048, s)) return file_fail(h, FE_IO);
            int o = h->pos % 2048, n = 2048 - o;
            if (n > len - done) n = len - done;
            if (n > h->size - h->pos) n = h->size - h->pos;
            for (int i = 0; i < n; i++) mem_w8(buf + done + i, s[o + i]);
            done += n; h->pos += n;
        }
        LOG("read(fd %d, cdrom, buf %08X, len %d) -> %d", fd, buf, len, done);
        return done;
    }
    if (len <= 0 || (len & 0x7F) || (h->pos & 0x7F) || h->pos >= h->size) {
        LOG("%s(fd %d, len %d) at %d: not whole sectors inside the file", write ? "write" : "read", fd, len, h->pos);
        return file_fail(h, FE_INVAL);
    }
    if (h->mode & 0x8000) {
        /* Asynchronous mode: returns 0 at once; the transfer is done at the
         * BIOS's pace and its end is signalled by the events (class fd,
         * F4000001h and F0000011h, spec 4) */
        int n = len < h->size - h->pos ? len : h->size - h->pos;
        CardOp op = { CARDOP_FILE, h->slot, write, fd, len, 0x0004, 0, buf, 0, (uint32_t)((n + 127) / 128) * CARD_FILE_SECTOR };
        card_st[h->slot] = write ? 0x04 : 0x02;
        card_push(&op);
        LOG("%s(fd %d, buf %08X, len %d) async at %d ra=%08X", write ? "write" : "read", fd, buf, len, h->pos, c->r[31]);
        return 0;
    }
    int done = card_file_xfer(h, buf, len, write);
    { CardOp op = { CARDOP_EVENT, -1, 0, fd, 0, 0x0004, 0, 0, 0, CARD_DELAY }; card_push(&op); }
    LOG("%s(fd %d, buf %08X, len %d) -> %d (pos now %d) ra=%08X", write ? "write" : "read", fd, buf, len, done, h->pos, c->r[31]);
    return done;
}

/* A queued card request has completed: move its data, set the slot's
 * status and deliver its events. */
static void card_op_done(const CardOp *op) {
    switch (op->kind) {
    case CARDOP_EVENT:
        if (op->slot >= 0) card_st[op->slot] = op->st;
        if (op->fd >= 2) deliver_event(&g_cpu, (uint32_t)op->fd, op->spec);
        card_events_raise(op->spec);
        break;
    case CARDOP_SECTOR: {                          /* _card_read / _card_write */
        mc_slot = op->slot; mc_load();
        uint8_t *p = mc + op->sec * 128;
        for (int i = 0; i < 128; i++) {
            if (op->write) p[i] = (uint8_t)mem_r8(op->buf + i);
            else mem_w8(op->buf + i, p[i]);
        }
        if (op->write) mc_save();
        card_st[op->slot] = 0x01;
        LOGN(2, "_card_%s(slot %d, sector %u) done", op->write ? "write" : "read", op->slot, op->sec);
        card_events_raise(0x0004);
        break;
    }
    case CARDOP_FILE: {                            /* asynchronous read / write of a file */
        FileH *h = &fh[op->fd];
        card_st[op->slot] = 0x01;
        if (!h->used || h->cd || h->tty) { card_events_raise(0x8000); break; }
        int done = card_file_xfer(h, op->buf, op->len, op->write);
        LOG("async %s(fd %d) done: %d bytes (pos now %d)", op->write ? "write" : "read", op->fd, done, h->pos);
        deliver_event(&g_cpu, (uint32_t)op->fd, 0x0004);
        card_events_raise(0x0004);
        break;
    }
    }
}

/* lseek(fd, offset, type): 0 from the start, 1 from the current position.
 * Type 2 (from the end) is bugged in the BIOS and leaves the position as it
 * is here; others fail. A position past the end is not checked. */
static int file_seek(int fd, int off, uint32_t type) {
    FileH *h = file_handle(fd);
    if (!h) return -1;
    if (type == 0) h->pos = off;
    else if (type == 1) h->pos += off;
    else if (type != 2) return file_fail(h, FE_INVAL);
    LOG("lseek(fd %d, %d, %u) -> %d", fd, off, type, h->pos);
    return h->pos;
}

/* rename(old, new) on one card: 1, or 0 with the error number set */
static int file_rename(const char *from, const char *to) {
    if (strncmp(from, to, 5) != 0 || !strchr(to, ':')) { file_errno = FE_XDEV; return 0; }
    if (mc_select(from) < 0) { file_errno = is_cdrom(from) ? FE_INVAL : FE_NODEV; return 0; }
    int b = mc_find(strip_dev(from), 0x51);
    if (b < 0) { file_errno = FE_NOENT; return 0; }
    if (mc_find(strip_dev(to), 0x51) >= 0) { file_errno = FE_EXIST; return 0; }
    uint8_t *d = mc_dir(b);
    memset(d + 10, 0, 21);
    strncpy((char *)d + 10, strip_dev(to), 20);
    mc_checksum(d);
    mc_save();
    return 1;
}

/* erase(name): frees the file's blocks (status A1h/A2h/A3h: the links and
 * the name stay, so undelete can bring it back) */
static int file_erase(const char *path) {
    if (mc_select(path) < 0) { file_errno = FE_NODEV; return 0; }
    int b = mc_find(strip_dev(path), 0x51);
    if (b < 0) { file_errno = FE_NOENT; return 0; }
    for (int n = 0; b >= 0 && n < 15; n++) {
        uint8_t *d = mc_dir(b); int nx = mc_next_block(b);
        d[0] = 0xA0 | (d[0] & 0x0F); mc_checksum(d); b = nx;
    }
    mc_save();
    return 1;
}

/* undelete(name): a deleted file whose blocks are all still free */
static int file_undelete(const char *path) {
    if (mc_select(path) < 0) { file_errno = FE_NODEV; return 0; }
    const char *name = strip_dev(path);
    int b = mc_find(name, 0xA1);
    if (b < 0) { file_errno = FE_NOENT; return 0; }
    uint8_t nm[21]; memcpy(nm, mc_dir(b) + 10, 20); nm[20] = 0;
    if (mc_find((char *)nm, 0x51) >= 0) { file_errno = FE_EXIST; return 0; }
    int chain[15], n = 0;
    for (int k = b; k >= 0; k = mc_next_block(k)) {
        uint8_t st = mc_dir(k)[0];
        if (n == 15 || k > 14 || (st != (n ? 0xA2 : 0xA1) && st != 0xA3)) { file_errno = FE_IO; return 0; }
        chain[n++] = k;
        if (st == 0xA3) break;
    }
    for (int i = 0; i < n; i++) { uint8_t *d = mc_dir(chain[i]); d[0] = 0x50 | (d[0] & 0x0F); mc_checksum(d); }
    mc_save();
    return 1;
}

static uint32_t dir_iter_blk;
static char dir_pattern[64];
static uint32_t dir_entry_out;
static int dir_slot;
static uint32_t card_find_mode;          /* C(1Ah): 1 = firstfile2/nextfile find deleted files */

static uint32_t dir_next(void);
static void card_events_raise(uint32_t spec);
/* firstfile on a memory card: the BIOS reads the card's directory, and its
 * card driver delivers the "done" card event as it does ("timeout" with no card) (a memory card
 * library waits for it after a firstfile); dev_path is the full path */
static char dev_path[128];
static uint32_t dev_firstfile(uint32_t direntry) {
    if ((dir_slot = mc_select(dev_path)) < 0) { dir_slot = 0; card_events_raise(0x0100); return 0; }   /* no card: timeout */
    strncpy(dir_pattern, strip_dev(dev_path), sizeof dir_pattern - 1);
    if (!dir_pattern[0]) strcpy(dir_pattern, "*");
    dir_iter_blk = 0; dir_entry_out = direntry;
    uint32_t r = dir_next();
    card_events_raise(0x0004);
    return r;
}
static uint32_t dir_next(void) {
    mc_slot = dir_slot;
    for (; dir_iter_blk < 15; dir_iter_blk++) {
        uint8_t *d = mc_dir(dir_iter_blk);
        if (d[0] != (card_find_mode == 1 ? 0xA1 : 0x51)) continue;
        char nm[21]; memcpy(nm, d + 10, 20); nm[20] = 0;
        if (!name_match(dir_pattern, nm, 1)) continue;
        uint32_t o = dir_entry_out, sz;
        memcpy(&sz, d + 4, 4);
        for (int i = 0; i < 20; i++) mem_w8(o + i, (uint8_t)nm[i]);
        mem_w32(o + 20, d[0] & 0xF0);   /* attr: 50h, or A0h for a deleted file */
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

/* "cdrom:\DIR\NAME.EXE;1" -> LBA and size of the file; 0 if not found.
 * A path without a leading "\" is in the directory set by cd (B(40h)). */
static int disc_find(const char *path, uint32_t *lba, uint32_t *size) {
    uint8_t s[2048];
    char full[256];
    const char *col = strchr(path, ':');
    if (col) {
        if (_strnicmp(path, "cdrom", 5) != 0) return 0;    /* cdrom: or cdrom0: only */
        path = col + 1;
        if (*path != '\\' && *path != '/' && cd_dir[0]) {
            snprintf(full, sizeof full, "%s\\%s", cd_dir, path);
            path = full;
        }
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
#define LOADEXEC_HDR 0x0000C200u      /* header buffer in unused kernel RAM */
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
/* BIOS malloc/free over the InitHeap area, kept in guest RAM in the BIOS's
 * own layout, because some games walk the heap themselves (a learning title
 * sums its free memory that way): each block starts with a header word, the
 * block's size in bytes (a multiple of 4, header not counted) with bit 0 set
 * while the block is free; FFFFFFFEh ends the heap. malloc is first-fit and
 * joins free neighbours as it scans; free only sets bit 0 again. (The BIOS
 * starts its search near the latest block, psx-spx "Middle Fit"; the layout
 * is the same, which block malloc picks may differ.) There are two heaps:
 * the program's (InitHeap, A(33h)-A(38h)) and the kernel's (SysInitMemory,
 * B(00h)/B(01h)). */
#define HEAP_END 0xFFFFFFFEu
typedef struct Heap { uint32_t base, size; int ready; } Heap;
static Heap uheap, kheap;
#define KHEAP_ADDR 0xA000D000u        /* kernel memory (the BIOS's is at A000E000h+2000h, but here the exception stack (EXC_STACK) grows down from EF00h): unused kernel RAM */
#define KHEAP_SIZE 0x1000u
static uint32_t heap_start(const Heap *h) { return (h->base + 3) & ~3u; }
static uint32_t heap_end(const Heap *h) { return (h->base + h->size) & ~3u; }

static void heap_init(Heap *h) {
    uint32_t a = heap_start(h), e = heap_end(h);
    h->ready = 0;
    if (!h->size || e < a + 12) return;
    mem_w32(a, (e - a - 8) | 1);
    mem_w32(e - 4, HEAP_END);
    h->ready = 1;
}

static uint32_t heap_alloc(Heap *h, uint32_t n) {
    n = (n + 3) & ~3u;
    if (!n) n = 4;
    if (!h->ready) heap_init(h);
    if (!h->ready) return 0;
    uint32_t end = heap_end(h);
    for (uint32_t p = heap_start(h); p + 4 <= end;) {
        uint32_t hd = mem_r32(p);
        if (hd == HEAP_END) break;
        uint32_t s = hd & ~3u;
        if (p + 4 + s > end) break;                            /* overwritten by the program */
        if (hd & 1) {
            for (;;) {                                         /* join the free blocks that follow */
                uint32_t q = p + 4 + s, hq = q + 4 <= end ? mem_r32(q) : HEAP_END;
                if (hq == HEAP_END || !(hq & 1) || q + 4 + (hq & ~3u) > end) break;
                s += 4 + (hq & ~3u);
            }
            if (s >= n) {
                if (s - n >= 8) { mem_w32(p + 4 + n, (s - n - 4) | 1); mem_w32(p, n); }
                else mem_w32(p, s);
                return p + 4;
            }
            mem_w32(p, s | 1);
        }
        p += 4 + s;
    }
    return 0;
}

/* the size of a block malloc handed out, 0 if a is not one */
static uint32_t heap_block_size(const Heap *h, uint32_t a) {
    if (!h->ready || a < heap_start(h) + 4 || a > heap_end(h)) return 0;
    uint32_t hd = mem_r32(a - 4);
    return (hd == HEAP_END || (hd & 1)) ? 0 : hd & ~3u;
}

static void heap_free(Heap *h, uint32_t a) {
    if (heap_block_size(h, a)) mem_w32(a - 4, mem_r32(a - 4) | 1);
}
/* ------------------------------------------------------------ dispatch */
#define A0 c->r[4]
#define A1 c->r[5]
#define A2 c->r[6]
#define A3 c->r[7]
#define RET(v) (c->r[2] = (uint32_t)(v))

/* --------------------------------------------------------- CD driver */
/* The BIOS CD functions (psx-spx "BIOS CDROM Functions"): A(78h)
 * CdAsyncSeekL, A(7Ch) CdAsyncGetStatus, A(7Eh) CdAsyncReadSector, A(81h)
 * CdAsyncSetMode, and A(A5h) CdReadSector / A(A6h) CdGetStatus, which wait
 * for them. They send their commands to the CD-ROM controller through its
 * registers and go on from its interrupts (INT1-INT5), as the BIOS's own CD
 * interrupt handler does; sector data is taken from the controller's data
 * FIFO. Completion is signalled by events of class F0000003h: 20h when the
 * command sequence has completed, 10h (as well) when all sectors of a read
 * have been transferred, 80h when a read reaches the end of the disc (INT4)
 * and 8000h on an error (INT5). After the last sector the drive is paused.
 * The handler takes the CD interrupt only while one of these functions has
 * a command running, so programs that drive the controller themselves see
 * it as before. */
enum { CD_IDLE, CD_RUN, CD_PAUSING };
typedef struct CdReq {
    int ncmd;
    uint8_t cmd[3], npar[3], par[3][3];
    uint32_t stat_dst;          /* Getstat: byte that receives the status */
    uint32_t dst;               /* read: destination, sectors left, bytes per sector */
    int left, size;
} CdReq;
static CdReq cd_req, cd_next;
static int cd_state, cd_step, cd_have_next;
static int cd_result;           /* the latest request: 0 running, 1 done, -1 failed */
static uint8_t cd_int5[2];      /* CdromGetInt5errCode: the latest INT5's status and error code */

static int cd_irq_pending(void) { return cd_state != CD_IDLE && (g_istat & g_imask & (1u << IRQ_CDROM)); }

/* Write a command and its parameters to the controller. The index register
 * is put back as it was. */
static void cd_send(uint8_t cmd, const uint8_t *par, int n) {
    uint8_t idx = cdrom_read(0) & 3;
    cdrom_write(0, 1); cdrom_write(3, 0x40);          /* clear the parameter FIFO */
    cdrom_write(0, 0);
    for (int i = 0; i < n; i++) cdrom_write(2, par[i]);
    cdrom_write(1, cmd);
    cdrom_write(0, idx);
    LOGN(2, "BIOS CD: command %02X (%d parameters)", cmd, n);
}
static void cd_send_step(void) { cd_send(cd_req.cmd[cd_step], cd_req.par[cd_step], cd_req.npar[cd_step]); }

static void cd_begin(const CdReq *r) {
    cd_req = *r;
    cd_step = 0;
    cd_state = CD_RUN;
    cd_result = 0;
    /* the handler works from the CD interrupt: enable it in the controller
     * and in I_MASK, as the BIOS's CD initialisation leaves them */
    uint8_t idx = cdrom_read(0) & 3;
    cdrom_write(0, 1); cdrom_write(2, 0x1F);
    cdrom_write(0, idx);
    g_imask |= 1u << IRQ_CDROM;
    irq_check_soon();
    cd_send_step();
}

/* Start a request: 1, or 0 while another one is running. A request made
 * while the drive is being paused after a read starts when the pause is
 * done. */
static int cd_start(const CdReq *r) {
    if (cd_state == CD_RUN || (cd_state == CD_PAUSING && cd_have_next)) return 0;
    if (cd_state == CD_PAUSING) { cd_next = *r; cd_have_next = 1; cd_result = 0; return 1; }
    cd_begin(r);
    return 1;
}

static void cd_done(CPU *c, int ok, uint32_t spec) {
    cd_state = CD_IDLE;
    cd_result = ok ? 1 : -1;
    deliver_event(c, 0xF0000003u, spec);
}

/* One CD interrupt with its response bytes */
static void cd_int(CPU *c, int irq, const uint8_t *r, int n) {
    if (cd_state == CD_PAUSING) {
        if (irq == 2 || irq == 5) {                     /* pause done (or failed) */
            cd_state = CD_IDLE;
            if (cd_have_next) { cd_have_next = 0; cd_begin(&cd_next); }
        }
        return;                                         /* INT3, or a sector read before the pause */
    }
    if (cd_state != CD_RUN) return;
    uint8_t cmd = cd_req.cmd[cd_step];
    if (irq == 5) {
        cd_int5[0] = n > 0 ? r[0] : 0; cd_int5[1] = n > 1 ? r[1] : 0;
        LOGN(1, "BIOS CD: command %02X failed (INT5 %02X %02X)", cmd, cd_int5[0], cd_int5[1]);
        cd_done(c, 0, 0x8000);
        return;
    }
    if (irq == 4) {                                     /* end of the disc while reading */
        if (cmd == 0x06 || cmd == 0x1B) cd_done(c, 0, 0x0080);
        return;
    }
    if (irq == 3) {
        if (cmd == 0x01 && cd_req.stat_dst) mem_w8(cd_req.stat_dst, n > 0 ? r[0] : 0);
        if (cmd == 0x15 || cmd == 0x06 || cmd == 0x1B) return;   /* acknowledged; the rest follows */
        if (++cd_step < cd_req.ncmd) { cd_send_step(); return; }
        cd_done(c, 1, 0x0020);
        return;
    }
    if (irq == 2 && cmd == 0x15) { cd_done(c, 1, 0x0020); return; }   /* SeekL complete */
    if (irq == 1 && (cmd == 0x06 || cmd == 0x1B)) {
        if (cd_req.left <= 0) return;
        cdrom_write(0, 0); cdrom_write(3, 0x80);       /* data wanted: sector to the data FIFO */
        for (int i = 0; i < cd_req.size; i += 4) mem_w32(cd_req.dst + i, cdrom_dma_read());
        cdrom_write(3, 0x00);
        cd_req.dst += (uint32_t)cd_req.size;
        if (--cd_req.left == 0) {
            cd_send(0x09, NULL, 0);                     /* Pause */
            cd_state = CD_PAUSING;
            cd_result = 1;
            deliver_event(c, 0xF0000003u, 0x0010);
            deliver_event(c, 0xF0000003u, 0x0020);
        }
    }
}

/* The BIOS CD interrupt handler: read the response, take the sector,
 * acknowledge, act on it. */
static void cd_irq(CPU *c) {
    uint8_t idx = cdrom_read(0) & 3;
    for (int k = 0; k < 8 && cd_state != CD_IDLE; k++) {
        cdrom_write(0, 1);
        int irq = cdrom_read(3) & 7;
        if (!irq) break;
        uint8_t r[16]; int n = 0;
        while ((cdrom_read(0) & 0x20) && n < 16) r[n++] = cdrom_read(1);
        int state = cd_state;
        if (irq == 1 && state == CD_RUN) cd_int(c, irq, r, n);    /* takes the sector before the acknowledge */
        g_istat &= ~(1u << IRQ_CDROM);
        cdrom_write(0, 0); cdrom_write(3, 0x00);       /* no data wanted (drops an unread sector) */
        cdrom_write(0, 1); cdrom_write(3, 0x1F);       /* acknowledge; a queued response follows */
        if (!(irq == 1 && state == CD_RUN)) cd_int(c, irq, r, n);
    }
    cdrom_write(0, idx);
}

/* Wait (letting time pass) until the latest request is done; with
 * interrupts off the handler is called from here. */
static int cd_wait(CPU *c, int until_idle) {
    uint64_t limit = c->cyc + (uint64_t)CPU_HZ * 10;
    while ((until_idle ? cd_state == CD_RUN : cd_result == 0) && c->cyc < limit) {
        if (sched_next() > c->cyc) c->cyc = sched_next();
        run_events(c);
        if (g_istat & (1u << IRQ_CDROM)) cd_irq(c);
    }
    return until_idle ? cd_state != CD_RUN : cd_result;
}

static uint8_t i2bcd_u(int i) { return (uint8_t)(((i / 10) << 4) | (i % 10)); }
static void cd_lba_msf(uint32_t lba, uint8_t *p) {
    lba += 150;
    p[0] = i2bcd_u((int)(lba / 4500)); p[1] = i2bcd_u((int)(lba / 75 % 60)); p[2] = i2bcd_u((int)(lba % 75));
}

/* CdAsyncReadSector(count, dst, mode): Setmode, then ReadN (mode bit 8 = 0)
 * or ReadS; sector size 918h with mode bit 4, else 924h with bit 5, else
 * 800h */
static void cd_read_req(CdReq *r, int count, uint32_t dst, uint32_t mode) {
    memset(r, 0, sizeof *r);
    r->ncmd = 2;
    r->cmd[0] = 0x0E; r->npar[0] = 1; r->par[0][0] = (uint8_t)mode;
    r->cmd[1] = (mode & 0x100) ? 0x1B : 0x06;
    r->dst = dst; r->left = count;
    r->size = (mode & 0x10) ? 0x918 : (mode & 0x20) ? 0x924 : 0x800;
}

static void cd_reset(void) {                              /* _96_init, CdInitSubFunc */
    cd_state = CD_IDLE; cd_have_next = 0; cd_result = 0;
}

/* The CD functions of the A table; 1 if fn is one of them */
static int bios_cd(CPU *c, uint32_t fn) {
    CdReq r;
    memset(&r, 0, sizeof r);
    switch (fn) {
    case 0x54: case 0x71: case 0x95: cd_reset(); RET(0); return 1;   /* _96_init, CdInitSubFunc */
    case 0x78:                                                  /* CdAsyncSeekL(src): Setloc + SeekL */
        r.ncmd = 2;
        r.cmd[0] = 0x02; r.npar[0] = 3;
        for (int i = 0; i < 3; i++) r.par[0][i] = (uint8_t)mem_r8(A0 + i);
        r.cmd[1] = 0x15;
        RET(cd_start(&r)); return 1;
    case 0x7C:                                                  /* CdAsyncGetStatus(dst): Getstat */
        r.ncmd = 1; r.cmd[0] = 0x01; r.stat_dst = A0;
        RET(cd_start(&r)); return 1;
    case 0x7E:                                                  /* CdAsyncReadSector(count, dst, mode) */
        cd_read_req(&r, (int)A0, A1, A2);
        RET((int)A0 > 0 ? cd_start(&r) : 0); return 1;
    case 0x81:                                                  /* CdAsyncSetMode(mode): Setmode */
        r.ncmd = 1; r.cmd[0] = 0x0E; r.npar[0] = 1; r.par[0][0] = (uint8_t)A0;
        RET(cd_start(&r)); return 1;
    case 0x94:                                                  /* CdromGetInt5errCode(dst1, dst2) */
        if (A0) mem_w8(A0, cd_int5[0]);
        if (A1) mem_w8(A1, cd_int5[1]);
        RET(1); return 1;
    case 0xA4: {                                                /* CdGetLbn(filename) */
        char path[128];
        uint32_t lba, size;
        read_guest_str(A0, path, sizeof path);
        int ok = disc_find(path, &lba, &size);
        LOG("CdGetLbn(%s) -> %d", path, ok ? (int)lba : -1);
        RET(ok ? lba : 0xFFFFFFFFu); return 1;
    }
    case 0xA5: {                                                /* CdReadSector(count, sector, buf), mode 80h */
        int count = (int)A0;
        uint32_t sector = A1, buf = A2;
        if (count <= 0 || !cd_wait(c, 1)) { RET(-1); return 1; }
        cd_read_req(&r, count, buf, 0x80);
        r.ncmd = 3;                                             /* Setmode, Setloc, ReadN */
        r.cmd[2] = r.cmd[1];
        r.cmd[1] = 0x02; r.npar[1] = 3; cd_lba_msf(sector, r.par[1]);
        if (!cd_start(&r)) { RET(-1); return 1; }
        int res = cd_wait(c, 0);
        LOG("CdReadSector(%d, %u, %08X) -> %d", count, sector, buf, res == 1 ? count : -1);
        RET(res == 1 ? count : -1); return 1;
    }
    case 0xA6: {                                                /* CdGetStatus() */
        static const uint32_t KRAM_CDSTAT = 0x0000C300u;        /* unused kernel RAM */
        if (!cd_wait(c, 1)) { RET(-1); return 1; }
        r.ncmd = 1; r.cmd[0] = 0x01; r.stat_dst = KRAM_CDSTAT;
        if (!cd_start(&r) || cd_wait(c, 0) != 1) { RET(-1); return 1; }
        RET(mem_r8(KRAM_CDSTAT)); return 1;
    }
    }
    return 0;
}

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
static void tty_puts_str(const char *s) { while (*s) tty_putc((unsigned char)*s++); }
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

/* The BIOS C library (A-functions), written from their documented behaviour
 * (psx-spx "BIOS String Functions", "BIOS Memory Fill/Copy/Compare", "BIOS
 * Number/String/Character Conversion"), bugs and edge cases included: most
 * refuse a null pointer, the mem* functions refuse a length above 7FFFFFFFh,
 * and the functions' return values are the BIOS's. Returns 1 if fn was handled. */
#define KRAM_STRTOK 0x0000C000u        /* strtok's copy of the string (100h bytes) */
#define KRAM_TMPBUF 0x0000C100u        /* a few bytes of scratch: getc/putc */
static uint32_t g_rand = 1;
static uint32_t strtok_next;
static int in_set(uint32_t ch, uint32_t set) { for (uint32_t k; (k = mem_r8(set)) != 0; set++) if (k == ch) return 1; return 0; }
static int sbyte(uint32_t a) { return (int)(int8_t)mem_r8(a); }

/* strtol and its relatives (psx-spx): blanks (09h-0Dh, 20h) skipped, "-" if
 * signed (a "+" ends the number), base 2-36 else 10, the prefixes "0b", "0x"
 * and "o" override the base whatever it is (so base 12 and up cannot read
 * "0b..." as digits), and for atoi/atol a leading "0" means octal. No
 * overflow check. Returns the value; *end is the address after the last
 * character used (left alone for a null src). */
static uint32_t bios_strtol(uint32_t src, uint32_t *end, uint32_t base, int is_signed, int zero_octal) {
    if (!src) return 0;
    uint32_t p = src, ch, v = 0;
    int neg = 0;
    while ((ch = mem_r8(p)) == ' ' || (ch >= 9 && ch <= 13)) p++;
    if (is_signed && mem_r8(p) == '-') { neg = 1; p++; }
    if (base < 2 || base > 36) base = 10;
    uint32_t c0 = mem_r8(p), c1 = mem_r8(p + 1) | 0x20;
    if (c0 == '0' && c1 == 'b') { base = 2; p += 2; }
    else if (c0 == '0' && c1 == 'x') { base = 16; p += 2; }
    else if ((c0 | 0x20) == 'o') { base = 8; p++; }
    else if (zero_octal && c0 == '0') { base = 8; p++; }
    for (;; p++) {
        ch = mem_r8(p);
        uint32_t d = ch >= '0' && ch <= '9' ? ch - '0' : (ch | 0x20) >= 'a' && (ch | 0x20) <= 'z' ? (ch | 0x20) - 'a' + 10 : 99;
        if (d >= base) break;
        v = v * base + d;
    }
    if (end) *end = p;
    return neg ? 0u - v : v;
}

static int bios_libc(CPU *c, uint32_t fn) {
    uint32_t a = A0, b = A1, n = A2;
    switch (fn) {
    case 0x0E: case 0x0F: RET((int32_t)a < 0 ? (uint32_t)-(int32_t)a : a); return 1;   /* abs / labs */
    case 0x0C: case 0x0D: {                                     /* strtoul / strtol(src, src_end, base) */
        uint32_t end = 0, v = bios_strtol(a, &end, n, fn == 0x0D, 0);
        if (a && b) mem_w32(b, end);
        RET(v); return 1; }
    case 0x10: case 0x11: RET(bios_strtol(a, NULL, 10, 1, 1)); return 1;   /* atoi / atol: a leading "0" starts an octal number */
    case 0x12: {                                                /* atob(src, num_dst): strtol(src, &end, 10), the value to [num_dst], the end address returned */
        uint32_t end = a, v = bios_strtol(a, &end, 10, 1, 0);
        mem_w32(b, v);
        RET(end); return 1; }
    case 0x15: {                                                /* strcat */
        if (!a || !b) { RET(0); return 1; }
        uint32_t d = a; while (mem_r8(d)) d++;
        do { mem_w8(d++, (uint8_t)mem_r8(b)); } while (mem_r8(b++));
        RET(a); return 1; }
    case 0x16: {                                                /* strncat */
        if (!a || !b) { RET(0); return 1; }
        uint32_t d = a; while (mem_r8(d)) d++;
        while (n-- && mem_r8(b)) mem_w8(d++, (uint8_t)mem_r8(b++));
        mem_w8(d, 0); RET(a); return 1; }
    case 0x17: case 0x18: {                                     /* strcmp / strncmp: the bytes sign-expanded; a null pointer sorts first */
        if (!a || !b) { RET(a == b ? 0 : !a ? -1 : 1); return 1; }
        uint32_t lim = fn == 0x18 ? n : 0xFFFFFFFFu; int r = 0;
        for (uint32_t i = 0; i < lim; i++) {
            int x = sbyte(a + i), y = sbyte(b + i);
            if (x != y) { r = x - y; break; }
            if (!x) break;
        }
        RET(r); return 1; }
    case 0x19: {                                                /* strcpy */
        if (!a || !b) { RET(0); return 1; }
        uint32_t i = 0; do { mem_w8(a + i, (uint8_t)mem_r8(b + i)); } while (mem_r8(b + i++)); RET(a); return 1; }
    case 0x1A: {                                                /* strncpy: no 00h appended when src is not shorter */
        if (!a || !b) { RET(0); return 1; }
        uint32_t i = 0;
        for (; i < n && mem_r8(b + i); i++) mem_w8(a + i, (uint8_t)mem_r8(b + i));
        for (; i < n; i++) mem_w8(a + i, 0);
        RET(a); return 1; }
    case 0x1B: { uint32_t i = 0; if (a) while (mem_r8(a + i)) i++; RET(i); return 1; }  /* strlen */
    case 0x1C: case 0x1E: {                                     /* index / strchr (the char may be 00h: the end of the string) */
        if (!a) { RET(0); return 1; }
        for (uint32_t p = a;; p++) { uint32_t ch = mem_r8(p); if (ch == (b & 0xFF)) { RET(p); return 1; } if (!ch) break; }
        RET(0); return 1; }
    case 0x1D: case 0x1F: {                                     /* rindex / strrchr */
        uint32_t last = 0;
        if (!a) { RET(0); return 1; }
        for (uint32_t p = a;; p++) { uint32_t ch = mem_r8(p); if (ch == (b & 0xFF)) last = p; if (!ch) break; }
        RET(last); return 1; }
    case 0x23: {                                                /* strtok(src, list) */
        /* the first call copies the string (up to FFh characters) into a BIOS
         * buffer and the fragments are in that copy. A fragment ends at its
         * first separator, which becomes 00h; the separators that follow are
         * skipped, but only when the list holds one kind of character (a
         * BIOS bug, psx-spx), and the first call can return "" for a leading
         * separator */
        if (a) {
            uint32_t i = 0;
            for (; i < 0xFF && mem_r8(a + i); i++) mem_w8(KRAM_STRTOK + i, (uint8_t)mem_r8(a + i));
            mem_w8(KRAM_STRTOK + i, 0);
            strtok_next = KRAM_STRTOK;
        }
        uint32_t p = strtok_next;
        if (!p || !mem_r8(p)) { strtok_next = 0; RET(0); return 1; }
        uint32_t start = p;
        while (mem_r8(p) && !in_set(mem_r8(p), b)) p++;
        if (mem_r8(p)) {
            int same = 1;
            for (uint32_t k = 1; mem_r8(b + k); k++) if (mem_r8(b + k) != mem_r8(b)) same = 0;
            mem_w8(p++, 0);
            if (same) while (mem_r8(b) && mem_r8(p) == mem_r8(b)) p++;
            strtok_next = p;
        } else strtok_next = 0;
        RET(start); return 1; }
    case 0x25: a &= 0xFF; RET(a >= 'a' && a <= 'z' ? a - 32 : a); return 1;    /* toupper */
    case 0x26: a &= 0xFF; RET(a >= 'A' && a <= 'Z' ? a + 32 : a); return 1;    /* tolower */
    case 0x27:                                                  /* bcopy(src, dst, n): memcpy with the arguments the other way round; returns src */
        if (a && n <= 0x7FFFFFFFu) for (uint32_t i = 0; i < n; i++) mem_w8(b + i, (uint8_t)mem_r8(a + i));
        RET(a); return 1;
    case 0x28:                                                  /* bzero(p, n): memset 0; returns p, or 0 for an empty or refused fill */
        if (a && b && b <= 0x7FFFFFFFu) { for (uint32_t i = 0; i < b; i++) mem_w8(a + i, 0); RET(a); } else RET(0);
        return 1;
    case 0x29: case 0x2D: {                                     /* bcmp / memcmp: returns the difference of the bytes AFTER the first mismatch (BIOS bug); null: 0 */
        int r = 0;
        if (!a || !b) { RET(0); return 1; }
        for (uint32_t i = 0; i < n; i++)
            if (mem_r8(a + i) != mem_r8(b + i)) { r = (int)mem_r8(a + i + 1) - (int)mem_r8(b + i + 1); break; }
        RET(r); return 1; }
    case 0x2A:                                                  /* memcpy: nothing for dst 0 or n > 7FFFFFFFh; returns dst */
        if (a && n <= 0x7FFFFFFFu) for (uint32_t i = 0; i < n; i++) mem_w8(a + i, (uint8_t)mem_r8(b + i));
        RET(a); return 1;
    case 0x2B:                                                  /* memset: returns dst, or 0 when n is 0 or the fill is refused */
        if (a && n && n <= 0x7FFFFFFFu) { for (uint32_t i = 0; i < n; i++) mem_w8(a + i, (uint8_t)b); RET(a); } else RET(0);
        return 1;
    case 0x2C:                                                  /* memmove (bugged, psx-spx) */
        /* backwards only when src < dst and the blocks do not overlap (dst >=
         * src + n), where it copies n+1 bytes, [src+n..src] to [dst+n..dst];
         * an overlapping block with src < dst < src + n is copied forwards, which
         * smears it, as on the console */
        if (a && n <= 0x7FFFFFFFu) {
            if (b < a && a >= b + n) { for (uint32_t i = n + 1; i-- > 0;) mem_w8(a + i, (uint8_t)mem_r8(b + i)); }
            else for (uint32_t i = 0; i < n; i++) mem_w8(a + i, (uint8_t)mem_r8(b + i));
        }
        RET(a); return 1;
    case 0x2E:                                                  /* memchr */
        if (a && n <= 0x7FFFFFFFu) for (uint32_t i = 0; i < n; i++) if (mem_r8(a + i) == (b & 0xFF)) { RET(a + i); return 1; }
        RET(0); return 1;
    case 0x2F: g_rand = g_rand * 0x41C64E6Du + 0x3039; RET((g_rand >> 16) & 0x7FFF); return 1;  /* rand */
    case 0x30: g_rand = a; RET(0); return 1;                                                    /* srand */
    case 0x33: RET(heap_alloc(&uheap, a)); return 1;                                            /* malloc */
    case 0x34: heap_free(&uheap, a); RET(0); return 1;                                          /* free */
    case 0x37: {                                                /* calloc */
        uint32_t p = heap_alloc(&uheap, a * b);
        for (uint32_t i = 0; p && i < a * b; i++) mem_w8(p + i, 0);
        RET(p); return 1; }
    case 0x38: {                                                /* realloc(old, size) */
        if (!a) { RET(heap_alloc(&uheap, b)); return 1; }
        if (!b) { heap_free(&uheap, a); RET(0); return 1; }
        uint32_t old = heap_block_size(&uheap, a), p = heap_alloc(&uheap, b);
        for (uint32_t i = 0; p && i < old && i < b; i++) mem_w8(p + i, (uint8_t)mem_r8(a + i));
        heap_free(&uheap, a);
        RET(p); return 1; }
    case 0x3F: tty_printf(c); RET(0); return 1;                 /* printf */
    }
    return 0;
}

/* Less common BIOS functions (A/B/C tables), written from their documented
 * behaviour. Called when the main switches did not handle fn. */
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
        case 0x3A: fatal("game called exit (BIOS %02X:%02X)", vec, fn); return 1;
        case 0x0A: {                                                 /* todigit */
            int ch = (int)(a & 0xFF);
            RET(ch >= '0' && ch <= '9' ? ch - '0' : (ch >= 'a' && ch <= 'z' ? ch - 'a' + 10 : (ch >= 'A' && ch <= 'Z' ? ch - 'A' + 10 : 9999999)));
            return 1;
        }
        case 0x20:                                                   /* strpbrk */
            for (uint32_t p = a; mem_r8(p); p++) if (in_set(mem_r8(p), b)) { RET(p); return 1; }
            RET(mem_r8(a) ? a : 0); return 1;                       /* no match: src unless empty (a BIOS bug, psx-spx) */
        case 0x21: case 0x22: {                                      /* strspn / strcspn */
            uint32_t k = 0;
            while (mem_r8(a + k) && (in_set(mem_r8(a + k), b) == (fn == 0x21))) k++;
            RET(k); return 1;
        }
        case 0x24: {                                                 /* strstr */
            /* as the BIOS does it (psx-spx): after a partial match fails, the
             * search goes on from the current character, not from the start
             * of the partial match plus 1, so it misses "aab" in "aaab" (a
             * game's level reader relies on this) */
            if (!mem_r8(b)) { RET(a); return 1; }
            uint32_t k = 0;
            for (uint32_t p = a; mem_r8(p); p++) {
                if (mem_r8(p) == mem_r8(b + k)) { if (!mem_r8(b + ++k)) { RET(p + 1 - k); return 1; } }
                else k = 0;
            }
            RET(0); return 1;
        }
        case 0x31: {                                                 /* qsort(base, n, size, cmp): insertion sort */
            uint32_t base = a, cnt = b, sz = n, cmp = A3;
            uint8_t *tmp = malloc(sz ? sz : 1);
            if (!tmp) { RET(0); return 1; }
            for (uint32_t i = 1; i < cnt; i++)
                for (uint32_t j = i; j > 0; j--) {
                    uint32_t x = base + (j - 1) * sz, y = base + j * sz;
                    if (guest_cmp(c, cmp, x, y) <= 0) break;
                    for (uint32_t k = 0; k < sz; k++) tmp[k] = (uint8_t)mem_r8(x + k);
                    for (uint32_t k = 0; k < sz; k++) mem_w8(x + k, (uint8_t)mem_r8(y + k));
                    for (uint32_t k = 0; k < sz; k++) mem_w8(y + k, tmp[k]);
                }
            free(tmp);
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
            /* the BIOS leaves the last halfword of an odd-sized rectangle unsent; here it is sent
             * (the GPU would otherwise wait for it). GPU_dw returns src + N*4, gpu_send_dma 1F801810h */
            RET(fn == 0x46 ? src + (n * A3 / 2) * 4 : 0x1F801810u); return 1;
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
        case 0x4C:                                                   /* gpu_abort_dma: stop GPU DMA, GP1(04h), GP1(02h), GP1(01h); returns 1F801814h */
            io_write(0x1F8010A8, 0x401, 4); gpu_gp1(0x04000000); gpu_gp1(0x02000000); gpu_gp1(0x01000000);
            RET(0x1F801814u); return 1;
        case 0x4E: RET(0); return 1;                                 /* gpu_sync */
        case 0x45: {                                                 /* init_a0_b0_c0_vectors: the four-opcode vectors at A0h, B0h, C0h */
            static const uint32_t tbl[3] = { KTAB_A, KTAB_B, KTAB_C };
            for (int v = 0; v < 3; v++) {
                uint32_t o = 0xA0 + (uint32_t)v * 0x10;
                mem_w32(o, 0x240A0000u | tbl[v]); mem_w32(o + 4, 0x08000140u); mem_w32(o + 8, 0); mem_w32(o + 12, 0);   /* li t2,table; j 500h; nop; nop */
            }
            LOGN(1, "init_a0_b0_c0_vectors"); RET(0); return 1;      /* (calls to A0h/B0h/C0h are taken by address, whatever the words hold) */
        }
        case 0x5C: case 0x5E: RET(0); return 1;                      /* dev_tty_open / dev_tty_ioctl: the dummy TTY accepts and does nothing */
        case 0x5D:                                                   /* dev_tty_in_out(fcb, cmd): 1 read (nothing), 2 write ([fcb+8], length [fcb+0Ch]) to the log */
            if (a && b == 2) { uint32_t p = mem_r32(a + 8), l = mem_r32(a + 12); for (uint32_t i = 0; i < l; i++) tty_putc((int)mem_r8(p + i)); RET(l); }
            else RET(0);
            return 1;
        case 0x5F: {                                                 /* dev_cd_open(fcb, path, mode): file size to [fcb+20h], first sector to [fcb+24h] */
            char path[128]; uint32_t lba, size;
            read_guest_str(b, path, sizeof path);
            if (a && disc_find(path, &lba, &size)) { mem_w32(a, n); mem_w32(a + 0x10, 0); mem_w32(a + 0x18, 0); mem_w32(a + 0x20, size); mem_w32(a + 0x24, lba); RET(1); }
            else { if (a) mem_w32(a + 0x18, FE_NOENT); RET(0); }
            return 1;
        }
        case 0x60: {                                                 /* dev_cd_read(fcb, dst, len): from the file position [fcb+10h]; returns the bytes read */
            uint32_t pos = mem_r32(a + 0x10), size = mem_r32(a + 0x20), lba = mem_r32(a + 0x24), done = 0;
            uint8_t sec[2048];
            while (done < n && pos < size && disc_user(lba + pos / 2048, sec)) {
                uint32_t o = pos % 2048, k = 2048 - o;
                if (k > n - done) k = n - done;
                if (k > size - pos) k = size - pos;
                for (uint32_t i = 0; i < k; i++) mem_w8(b + done + i, sec[o + i]);
                done += k; pos += k;
            }
            mem_w32(a + 0x10, pos); RET(done); return 1;
        }
        case 0x61: RET(1); return 1;                                 /* dev_cd_close */
        case 0x64: {                                                 /* dev_cd_chdir(fcb, path) */
            char d[128]; read_guest_str(b, d, sizeof d);
            strncpy(cd_dir, strip_dev(d), sizeof cd_dir - 1); RET(1); return 1;
        }
        case 0x6F: if (a) mem_w32(a + 0x18, 0); RET(0); return 1;    /* dev_card_clear_error(fcb): [fcb+18h] = 0 */
        case 0x96: case 0x97: case 0x98: case 0x99: RET(0); return 1;   /* AddCDROMDevice, AddMemCardDevice, AddDuartTtyDevice, AddDummyTtyDevice: the devices are always installed */
        case 0x90: case 0x91: case 0x92: case 0x93: RET(0); return 1;   /* CdromIoIrqFunc1, CdromDmaIrqFunc1, CdromIoIrqFunc2, CdromDmaIrqFunc2: no BIOS CD interrupt handler */
        case 0x9E: LOGN(1, "SetCdromIrqAutoAbort(%u, %u)", a, b); RET(0); return 1;
        case 0xA0: {                                                 /* WarmBoot: run the boot executable again */
            char boot[128]; snprintf(boot, sizeof boot, "cdrom:\\%s", g_game->boot);
            LOG("WarmBoot()"); load_exec(c, boot, 0x801FFF00u, 0); return 1;
        }
        case 0xA7: case 0xA8: case 0xA9: case 0xAA: case 0xAE: {     /* bu_callback_okay / err_write / err_busy / err_eject / err_prev_write: the memory card event */
            static const uint16_t spec[5] = { 0x0004, 0x8000, 0x0100, 0x2000, 0x8000 };
            deliver_event(c, 0xF4000001u, spec[fn == 0xAE ? 4 : fn - 0xA7]); RET(0); return 1;
        }
        case 0xB2: fatal("ioabort_raw(%u): the game aborted an I/O operation (BIOS A0:B2, ra=%08X)", a, c->r[31]); return 1;
        case 0x4D: RET(gpu_stat()); return 1;                        /* GetGPUStatus */
        case 0x52: RET(0x801FFFF0u); return 1;                       /* GetSysSp */
        case 0x54: case 0x55: case 0x56: case 0x57: case 0x58: case 0x59: case 0x5A: case 0x5B:
            RET(0); return 1;                                        /* _96_init/_bu_init/_96_remove/dummies */
        case 0x9C: conf[0] = a; conf[1] = b; conf[2] = n; RET(0); return 1;   /* SetConf: values only */
        case 0x9D: mem_w32(a, conf[0]); mem_w32(b, conf[1]); mem_w32(n, conf[2]); RET(0); return 1;   /* GetConf */
        case 0x9F: mem_w32(0x60, a); RET(0); return 1;               /* SetMemSize(MB): the size is kept at [60h] (the RAM mirroring is not changed) */
        case 0xA2: case 0xA3: RET(0); return 1;                      /* (De)EnqueueCdIntr */
        case 0xB4: {                                                 /* GetSystemInfo(index) */
            static const uint16_t half[9] = { 0, 0x400, 0, 0x200, 0, 0, 1, 1, 1 };   /* indices 6-0Eh */
            RET(a == 0 ? 0x19951204u : a == 1 ? 3 : a == 2 ? KSEG0(KRAM_VERSION) : a == 5 ? mem_r32(0x60) << 10 :
                a >= 6 && a <= 0x0E ? half[a - 6] : 0);
            return 1;
        }
        case 0x35: {                                                 /* lsearch(key, base, n, size, cmp) */
            uint32_t key = a, base = b, cnt = n, sz = A3, cmp = mem_r32(c->r[29] + 16);
            for (uint32_t i = 0; i < cnt; i++)
                if (!guest_cmp(c, cmp, key, base + i * sz)) { RET(base + i * sz); return 1; }
            RET(0); return 1;
        }
        case 0xAF: {                                                 /* card_write_test(port) */
            uint32_t r = card_info(a);
            card_queue_st((a >> 4) & 1, 0x04, r, r == 0x0004 ? 0x01 : 0x11);
            RET(1); return 1;
        }
        }
    } else if (vec == 0xB0) {
        switch (fn) {
        case 0x00: RET(heap_alloc(&kheap, a)); return 1;             /* alloc_kernel_memory: the kernel memory, not the program's heap */
        case 0x01: heap_free(&kheap, a); RET(0); return 1;           /* free_kernel_memory */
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
        case 0x3A: {                                                 /* getc(fd): FileRead(fd, buf, 1); the byte sign-expanded, -1 for an error */
            if (a < 2) { RET(0xFFFFFFFFu); return 1; }
            int r = file_rw(c, (int)a, KRAM_TMPBUF, 1, 0);
            RET(r == 1 ? (uint32_t)(int32_t)(int8_t)mem_r8(KRAM_TMPBUF) : 0xFFFFFFFFu); return 1;
        }
        case 0x3B:                                                   /* putc(char, fd): FileWrite(fd, buf, 1) */
            if (b == 1) { tty_putc((int)a); RET(1); return 1; }
            mem_w8(KRAM_TMPBUF, (uint8_t)a);
            RET(b >= 2 ? (uint32_t)file_rw(c, (int)b, KRAM_TMPBUF, 1, 1) : 0xFFFFFFFFu); return 1;
        case 0x59: {                                                 /* testdevice(name): the device name, lower case, then a hex port number */
            char d[32]; int k = 0;
            read_guest_str(a, d, sizeof d);
            while (d[k] && d[k] != ':') k++;
            while (k > 0 && isxdigit((unsigned char)d[k - 1])) k--;
            d[k] = 0;
            int ok = (!strcmp(d, "tty") && tty_mounted) || !strcmp(d, "cdrom") || !strcmp(d, "bu");
            if (!ok) file_errno = FE_NODEV;
            RET(ok); return 1;
        }
        case 0x58: RET(bu_cb_port); return 1;                        /* get_bu_callback_port: the slot of the latest card request */
        case 0x40: {                                                 /* cd(path): the disc's current directory */
            char d[128];
            read_guest_str(a, d, sizeof d);
            if (is_cdrom(d)) { strncpy(cd_dir, strip_dev(d), sizeof cd_dir - 1); LOG("cd(%s)", d); }
            RET(1); return 1;
        }
        case 0x47: case 0x48: case 0x49: RET(0); return 1;           /* AddDrv / DelDrv / PrintInstalledDevices */
        case 0x51: case 0x53: RET(0xFFFFFFFFu); return 1;            /* Krom2RawAdd / Krom2Offset: -1, not available.
                                                                      * PCX does not ship the BIOS ROM font (docs/LEGAL.md) */
        case 0x54: RET(file_errno); return 1;                        /* _get_errno */
        case 0x55: RET(a < 2 ? 0 : a < 16 && fh[a].used ? fh[a].err : 0xFFFFFFFFu); return 1;   /* _get_error(fd) */
        case 0x39: RET(0); return 1;                                 /* isatty: no DUART TTY, no device sets the flag */
        }
    } else if (vec == 0xC0) {
        switch (fn) {
        case 0x00: case 0x01: case 0x09: case 0x0C: case 0x12: case 0x13: case 0x1C:
            RET(0); return 1;          /* kernel setup calls: the replacement BIOS is already set up (SysInitKernelVariables does nothing on the console either: the boot overwrites its first opcode) */
        case 0x07:                                                   /* InstallExceptionHandlers: the default vector at 80000080h and 80000000h */
            for (int i = 0; i < 4; i++) { mem_w32(0x80 + i * 4, exc_vector[i]); mem_w32(i * 4, exc_vector[i]); }
            RET(0); return 1;
        case 0x15: case 0x16: case 0x17: case 0x18: RET(0); return 1;   /* tty_cdevinput, tty_cdevscan, tty_circgetc, tty_circputc: the TTY's circular buffers; there is no DUART, so nothing to do */
        case 0x19: {                                                 /* ioabort(txt1, txt2): both strings to the console, then ioabort_raw(1) */
            if (a) tty_puts(a);
            if (b) tty_puts(b);
            fatal("ioabort: the game aborted an I/O operation (BIOS C0:19, ra=%08X)", c->r[31]); return 1;
        }
        case 0x1B:                                                   /* KernelRedirect(ttyflag): 1 mounts the DUART (hangs without one), 0 the dummy TTY, else removes the device */
            if (a == 1) { fatal("KernelRedirect(1): the DUART TTY is not present; the BIOS hangs here (BIOS C0:1B, ra=%08X)", c->r[31]); return 1; }
            tty_mounted = a == 0; RET(0); return 1;
        case 0x0D: if (a <= 10) irq_autoack[a] = b != 0; RET(0); return 1;   /* SetIrqAutoAck(irq, flag) */
        case 0x08: kheap.base = a; kheap.size = b; heap_init(&kheap); RET(0); return 1;   /* SysInitMemory: the kernel memory */
        case 0x04: {                                                 /* get_free_EvCB_slot */
            int i = 0; while (i < NEVENTS && ev[i].status != EvStFREE) i++;
            RET(i < NEVENTS ? (uint32_t)i : 0xFFFFFFFFu); return 1;
        }
        case 0x05: {                                                 /* get_free_TCB_slot */
            int i = 1; while (i < NTHREADS && (th[i].used || i == th_cur)) i++;
            RET(i < NTHREADS ? (uint32_t)i : 0xFFFFFFFFu); return 1;
        }
        case 0x1A: card_find_mode = a; RET(0); return 1;             /* set_card_find_mode */
        case 0x1D: RET(card_find_mode); return 1;                    /* get_card_find_mode */
        }
    }
    return bios_dummy(c, vec, fn);
}

static uint32_t stub_addr(uint32_t vec, uint32_t fn);
static int bios_hle(CPU *c, uint32_t vec, uint32_t fn) {
    char path[128];
    /* A(00h)-A(09h) and A(3Bh)-A(3Eh) are the B(32h)-B(3Bh) and
     * B(3Ch)-B(3Fh) functions (psx-spx, C(1Ch) AdjustA0Table) */
    if (vec == 0xC0 && fn >= 0x80) fn -= 0x80, vec = 0xB0;      /* C(80h...) mirrors B(00h...) */
    if (vec == 0xA0 && fn <= 0x09) { vec = 0xB0; fn += 0x32; }
    else if (vec == 0xA0 && fn >= 0x3B && fn <= 0x3E) { vec = 0xB0; fn += 1; }
    if (vec == 0xA0) {
        if (bios_cd(c, fn)) return 1;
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
        case 0x39: uheap.base = A0; uheap.size = A1; heap_init(&uheap); RET(0); return 1;
        case 0x44: overlay_flush(); RET(0); return 1;        /* FlushCache */
        case 0x49: gpu_gp1(0x04000000); gpu_gp0(A0); RET(0); return 1; /* GPU_cw */
        case 0x41: read_guest_str(A0, path, sizeof path); RET(exe_load(path, A1, 0) ? mem_r32(A1) : 0); return 1;  /* LoadTest */
        case 0x42: read_guest_str(A0, path, sizeof path); RET(exe_load(path, A1, 1)); return 1;     /* Load */
        case 0x43: exe_exec(c, A0, A1, A2); return 1;                                             /* Exec */
        case 0x51: read_guest_str(A0, path, sizeof path); load_exec(c, path, A1, A2); return 1;   /* LoadExec */
        case 0x70: case 0x71: case 0x72: RET(0); return 1;   /* _bu_init/_96_init/_96_remove */
        case 0xAB: case 0xAC: {                               /* _card_info / _card_load */
            uint32_t r = card_info(A0);
            card_queue_st((A0 >> 4) & 1, fn == 0xAB ? 0x08 : 0x02, r, r == 0x0004 ? 0x01 : 0x11);
            RET(1); return 1;
        }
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
                   pad_buf[0] = A0; pad_siz[0] = A1; pad_buf[1] = A2; pad_siz[1] = A3; pad_enable = 1; RET(2); return 1;
        case 0x13: pad_started = 1; RET(1); return 1;
        case 0x14: pad_started = 0; RET(1); return 1;
        case 0x15: LOG("BIOS OutdatedPadInitAndStart(%u, %08X)", A0, A1); pad_old_dest = A1; RET(2); return 1;
        case 0x17: /* ReturnFromException */
            if (in_irq) longjmp(irq_jb, 1);
            return 1;
        case 0x18:                                             /* ResetEntryInt: the default exit */
            hook_addr = 0;                                     /* (same as no hook: ReturnFromException) */
            mem_w32(KRAM_EXIT_DEFAULT, stub_addr(0xB0, 0x17));
            mem_w32(KRAM_EXIT_DEFAULT + 4, EXC_STACK - 4);
            for (int i = 8; i < 0x30; i += 4) mem_w32(KRAM_EXIT_DEFAULT + i, 0);
            RET(KSEG0(KRAM_EXIT_DEFAULT)); return 1;
        case 0x19: hook_addr = A0; LOG("SetCustomExitFromException(%08X) ra=%08X", A0, mem_r32(A0)); return 1;
        case 0x32: read_guest_str(A0, path, sizeof path); RET(file_open(c, path, A1)); LOG("open(%s,%X) -> %d", path, A1, (int)c->r[2]); return 1;
        case 0x33: RET(file_seek((int)A0, (int)A1, A2)); return 1;
        case 0x34: RET(file_rw(c, (int)A0, A1, (int)A2, 0)); return 1;
        case 0x35:                                             /* write(fd, buf, len); fd 1 is the console */
            if (A0 == 1) { for (uint32_t i = 0; i < A2; i++) tty_putc((int)mem_r8(A1 + i)); RET(A2); return 1; }
            RET(file_rw(c, (int)A0, A1, (int)A2, 1)); return 1;
        case 0x36: if (file_handle((int)A0)) { fh[A0].used = 0; RET(A0); } else RET(-1); return 1;   /* close */
        case 0x42: {                                             /* firstfile(path, direntry) */
            read_guest_str(A0, path, sizeof path);
            /* a memory card path goes to the "bu" device whether or not a
             * card is in that slot, as on the console (a game's hook on the
             * device must run every time: it puts the original back), and so\r
             * does a multitap slot (bu01: to bu03:), which has no card here */
            if (strncmp(path, "bu", 2)) { dir_slot = 0; RET(0); return 1; }
            strncpy(dev_path, path, sizeof dev_path - 1);
            uint32_t f = mem_r32(KRAM_DCB + DEV_BU * 0x50 + 0x34), v, n;
            if (stub_decode(f, &v, &n) && n == FN_DEV_FIRSTFILE) { RET(dev_firstfile(A1)); return 1; }
            /* the game replaced the device's firstfile: call it as the BIOS
             * does, with a file control block, the path and the entry */
            static int logged;
            if (!logged++) LOG("firstfile: calling the game's memory card firstfile at %08X", f);
            uint32_t save[32]; memcpy(save, c->r, sizeof save);
            for (int i = 0; i < 0x2C; i += 4) mem_w32(KRAM_DCB_FCB + i, 0);
            c->r[4] = KSEG0(KRAM_DCB_FCB); c->r[5] = save[4]; c->r[6] = save[5];
            cpu_call(c, f);
            uint32_t r = c->r[2];
            memcpy(c->r, save, sizeof save);
            RET(r); return 1;
        }
        case FN_DEV_FIRSTFILE: RET(dev_firstfile(A2)); return 1;   /* a device's firstfile(fcb, path, direntry) */
        case FN_DEV_NOP: RET(0); return 1;
        case 0x43: dir_entry_out = A0; RET(dir_next()); return 1;
        case 0x45: read_guest_str(A0, path, sizeof path); RET(file_erase(path)); return 1;      /* erase */
        case 0x46: read_guest_str(A0, path, sizeof path); RET(file_undelete(path)); return 1;   /* undelete */
        case 0x44: {                                             /* rename(old, new) */
            char to[128];
            read_guest_str(A0, path, sizeof path); read_guest_str(A1, to, sizeof to);
            RET(file_rename(path, to)); LOG("rename(%s, %s) -> %u", path, to, c->r[2]); return 1;
        }
        case 0x5B: LOGN(1, "ChangeClearPad(%u)", A0); clear_pad = A0 != 0; return 1;
        case 0x3C: RET(0xFFFFFFFFu); return 1;                     /* std_in_getchar: no console input */
        case 0x3D: tty_putc((int)A0); RET(A0); return 1;           /* std_out_putchar */
        case 0x3E: if (A0) mem_w8(A0, 0); RET(A0); return 1;       /* std_in_gets: empty line */
        case 0x3F: if (A0) tty_puts(A0); else tty_puts_str("<NULL>"); RET(A0); return 1;   /* std_out_puts: "<NULL>" for a null pointer */
        case 0x4A: LOGN(1, "InitCARD(%u)", A0); pad_enable = A0 != 0; RET(1); return 1;
        case 0x4B: case 0x4C: RET(1); return 1;                  /* StartCARD/StopCARD */
        case FN_SET_PAD_ENABLE: LOGN(1, "SetPadEnableFlag()"); pad_enable = 1; RET(1); return 1;
        case FN_CLEAR_PAD_ENABLE: LOGN(1, "ClearPadEnableFlag()"); pad_enable = 0; RET(1); return 1;
        case 0x4D: {                                             /* _card_info(port) */
            uint32_t r = card_info(A0);
            card_queue_st((A0 >> 4) & 1, 0x08, r, r == 0x0004 ? 0x01 : 0x11);
            RET(1); return 1;
        }
        case 0x4E: case 0x4F: {                                  /* _card_write / _card_read */
            /* the sector moves when the request completes, with the event */
            uint32_t port = A0, sec = A1, buf = A2;
            int slot = (port >> 4) & 1;
            if (!mc_present(slot)) { card_queue_st(slot, fn == 0x4E ? 0x04 : 0x02, 0x0100, 0x11); RET(0); return 1; }   /* no card: timeout */
            if (sec >= 1024) { card_queue(0x8000); RET(0); return 1; }
            CardOp op = { CARDOP_SECTOR, slot, fn == 0x4E, 0, 0, 0x0004, sec, buf, 0, CARD_DELAY };
            card_st[slot] = fn == 0x4E ? 0x04 : 0x02;
            card_push(&op);
            LOGN(2, "_card_%s(port %X, sector %u)", fn == 0x4E ? "write" : "read", port, sec);
            RET(1); return 1;
        }
        case 0x50: RET(1); return 1;                             /* _new_card */
        case 0x5C: RET(card_st[A0 & 1]); return 1;               /* _card_status(slot) */
        case 0x5D: {                                             /* _card_wait(slot): until not busy */
            uint64_t limit = c->cyc + (uint64_t)CPU_HZ * 10;
            while (card_busy(A0 & 1) && c->cyc < limit) {
                if (sched_next() > c->cyc) c->cyc = sched_next();
                run_events(c);
            }
            RET(card_st[A0 & 1]); return 1;
        }
        case 0x41:                                               /* format(dev) */
            read_guest_str(A0, path, sizeof path);
            if (mc_select(path) < 0) { file_errno = FE_NODEV; RET(0); return 1; }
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

/* The HLE function an address stands for: a stub address that a table
 * entry starts out with, or C(06h)'s KRAM_EXC_COPY. 0 for other addresses. */
static int stub_decode(uint32_t addr, uint32_t *vec, uint32_t *fn) {
    uint32_t p = addr & 0x1FFFFFFFu;
    if (p == KRAM_EXC_COPY) { *vec = 0xC0; *fn = 0x06; return 1; }
    if (p == KDEV_NOP || p == KDEV_FIRSTFILE) { *vec = 0xB0; *fn = p == KDEV_NOP ? FN_DEV_NOP : FN_DEV_FIRSTFILE; return 1; }
    if (p == KPAD_ENABLE_SET || p == KPAD_ENABLE_CLEAR) {
        *vec = 0xB0; *fn = p == KPAD_ENABLE_SET ? FN_SET_PAD_ENABLE : FN_CLEAR_PAD_ENABLE; return 1;
    }
    if (p < KSTUB_A || p >= KSTUB_C + NFN_C * 4 || (p & 3)) return 0;
    if (p < KSTUB_B) { *vec = 0xA0; *fn = (p - KSTUB_A) / 4; }
    else if (p < KSTUB_C) { *vec = 0xB0; *fn = (p - KSTUB_B) / 4; }
    else { *vec = 0xC0; *fn = (p - KSTUB_C) / 4; }
    return 1;
}
static uint32_t stub_addr(uint32_t vec, uint32_t fn) {
    return (vec == 0xA0 ? KSTUB_A : vec == 0xB0 ? KSTUB_B : KSTUB_C) + fn * 4;
}

/* 1 if a call or jump to this address enters the BIOS: the A0h/B0h/C0h
 * vectors, or the address of a BIOS function (cpu.c) */
int bios_entry(uint32_t addr) {
    uint32_t p = addr & 0x1FFFFFFFu, v, f;
    return p == 0xA0 || p == 0xB0 || p == 0xC0 || stub_decode(p, &v, &f);
}

/* A call or jump to a bios_entry() address. Through A0h/B0h/C0h the
 * function number in r9 selects the table entry in kernel RAM, as on the
 * console: an entry the game has replaced runs the game's function (in place
 * of the HLE one, with the caller's registers and return address); an entry
 * pointing at a BIOS function's address runs that function. Function numbers
 * past the end of a table go to the HLE function of that number. */
int bios_call(CPU *c, uint32_t addr) {
    uint32_t p = addr & 0x1FFFFFFFu, vec, fn;
    if (p == 0xA0 || p == 0xB0 || p == 0xC0) {
        vec = p; fn = c->r[9] & 0xFF;
        uint32_t base = vec == 0xA0 ? KTAB_A : vec == 0xB0 ? KTAB_B : KTAB_C;
        uint32_t n = vec == 0xA0 ? NFN_A : vec == 0xB0 ? NFN_B : NFN_C;
        if (fn < n) {
            uint32_t e = mem_r32(base + fn * 4);
            if (!stub_decode(e, &vec, &fn)) {
                static uint8_t logged[3][256];
                uint8_t *l = &logged[(p >> 4) - 0xA][c->r[9] & 0xFF];
                if (!*l) { *l = 1; LOG("BIOS %02X:%02X: the game replaced this function; calling %08X (ra=%08X)", p, c->r[9] & 0xFF, e, c->r[31]); }
                call_addr(c, e);
                return 1;
            }
        }
    } else if (!stub_decode(p, &vec, &fn)) {
        fatal("bios_call: %08X is not a BIOS entry", addr);
        return 0;
    }
    return bios_hle(c, vec, fn);
}

void bios_init(void) {
    /* With memory timing on ([timing] memory = 1): memory control, DRAM
     * control and cache control as the BIOS leaves them (psx-spx):
     * expansion base addresses, the delay/size of each device on the
     * expansion bus, COM_DELAY, and the instruction cache and scratchpad on.
     * memtime.c takes the access times from them. With it off they stay 0
     * (as before), since programs can read them back. */
    if (g_timing_mem) {
        static const uint32_t memctrl_boot[9] = { 0x1F000000, 0x1F802000, 0x0013243F, 0x00003022, 0x0013243F,
                                                  0x200931E1, 0x00020843, 0x00070777, 0x00031125 };
        for (int i = 0; i < 9; i++) io_write(0x1F801000 + i * 4, memctrl_boot[i], 4);
        io_write(0x1F801060, 0x00000B88, 4);
        io_write(0x1FFE0130, 0x0001E988, 4);
    }
    memset(ev, 0, sizeof ev);
    memset(&uheap, 0, sizeof uheap);
    kheap.base = KHEAP_ADDR; kheap.size = KHEAP_SIZE; heap_init(&kheap);
    mem_w32(0x60, 2);                                         /* SetMemSize: the BIOS leaves 2 (MB) here */
    for (int i = 0; i < 4; i++) { int_set_head(i, 0); mem_w32(KRAM_EXCB + i * 8 + 4, 0); }
    hook_addr = 0;
    /* Function tables in kernel RAM: each entry holds its function's stub
     * address (see KTAB_A); A(00h)-A(09h) and A(3Bh)-A(3Eh) hold those of
     * B(32h)-B(3Bh) and B(3Ch)-B(3Fh), as after AdjustA0Table. */
    for (uint32_t i = 0; i < NFN_A; i++) mem_w32(KTAB_A + i * 4, stub_addr(0xA0, i));
    for (uint32_t i = 0; i <= 0x09; i++) mem_w32(KTAB_A + i * 4, stub_addr(0xB0, 0x32 + i));
    for (uint32_t i = 0x3B; i <= 0x3E; i++) mem_w32(KTAB_A + i * 4, stub_addr(0xB0, i + 1));
    for (uint32_t i = 0; i < NFN_B; i++) mem_w32(KTAB_B + i * 4, stub_addr(0xB0, i));
    for (uint32_t i = 0; i < NFN_C; i++) mem_w32(KTAB_C + i * 4, stub_addr(0xC0, i));
    /* exception vector, and C(06h) pointing at the handler it jumps to, so a
     * game's own handler can pass interrupts on to the BIOS */
    for (int i = 0; i < 4; i++) { mem_w32(0x80 + i * 4, exc_vector[i]); mem_w32(KRAM_EXC_COPY + i * 4, exc_vector[i]); }
    mem_w32(KTAB_C + 6 * 4, KSEG0(KRAM_EXC_COPY));
    { static const char ver[] = "PCX HLE BIOS";               /* GetSystemInfo(2) */
      for (int i = 0; i < (int)sizeof ver; i++) mem_w8(KRAM_VERSION + i, (uint8_t)ver[i]); }
    /* table of tables: (address, size) of the ExCB, PCB, TCB and EvCB arrays */
    mem_w32(0x100, KSEG0(KRAM_EXCB)); mem_w32(0x104, 4 * 8);
    mem_w32(0x108, KSEG0(KRAM_PCB)); mem_w32(0x10C, 4);
    mem_w32(0x110, KSEG0(KRAM_TCB)); mem_w32(0x114, NTHREADS * 0xC0);
    mem_w32(0x120, KSEG0(KRAM_EVCB)); mem_w32(0x124, NEVENTS * 0x1C);
    {   /* device table: tty, cdrom, bu (as AddDummyTtyDevice, AddCdromDevice, AddMemCardDevice) */
        static const struct { const char *name, *desc; uint32_t flags, ssize; } dv[NDEV] = {
            { "tty", "CONSOLE", 0x01, 1 }, { "cdrom", "CD-ROM", 0x14, 0x800 }, { "bu", "MEMORY CARD", 0x14, 0x80 } };
        uint32_t s = KRAM_DCB_TEXT;
        for (int d = 0; d < NDEV; d++) {
            uint32_t e = KRAM_DCB + (uint32_t)d * 0x50, nm = s;
            for (const char *p = dv[d].name; ; p++) { mem_w8(s++, (uint8_t)*p); if (!*p) break; }
            uint32_t ds = s;
            for (const char *p = dv[d].desc; ; p++) { mem_w8(s++, (uint8_t)*p); if (!*p) break; }
            mem_w32(e, KSEG0(nm)); mem_w32(e + 4, dv[d].flags); mem_w32(e + 8, dv[d].ssize); mem_w32(e + 12, KSEG0(ds));
            for (int k = 0; k < 16; k++) mem_w32(e + 0x10 + k * 4, KSEG0(k == 9 ? KDEV_FIRSTFILE : KDEV_NOP));
        }
        mem_w32(KDEV_NOP, 0x03E00008u); mem_w32(KDEV_NOP + 4, 0);          /* jr ra; nop (never run) */
        mem_w32(KDEV_FIRSTFILE, 0x03E00008u); mem_w32(KDEV_FIRSTFILE + 4, 0);
        mem_w32(0x150, KSEG0(KRAM_DCB)); mem_w32(0x154, NDEV * 0x50);
    }
    for (int i = 0; i < NEVENTS; i++) ev_store(i);
    th[0].used = 1;
    for (int i = 0; i < NTHREADS; i++) tcb_store(i);
    pcb_store();
}

/* The game's replacement for A(40h) SystemErrorUnresolvedException: the
 * entry at 300h in the A-function table, which the kernel calls for an
 * exception nobody handles. 0 while the entry still points at the BIOS's own
 * function, which hangs. */
uint32_t bios_unresolved_hook(void) {
    uint32_t a = mem_r32(KTAB_A + 0x40 * 4), v, f;
    return stub_decode(a, &v, &f) && v == 0xA0 && f == 0x40 ? 0 : a;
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
