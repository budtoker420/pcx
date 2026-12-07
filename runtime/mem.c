/* Memory bus: RAM, scratchpad, I/O register dispatch and the DMA controller. */
#include "psx.h"

uint8_t g_ram[0x200000];
uint8_t g_scratch[0x400];
int g_cache_isolated;

static uint32_t memctrl[0x40 / 4];
static uint32_t ram_size_reg = 0x00000B88;
static uint32_t cache_ctrl;
static uint16_t sio1_mode;   /* SIO1 is not connected; its mode register reads back */

/* ------------------------------------------------------------------ DMA */
static uint32_t dma_madr[7], dma_bcr[7], dma_chcr[7];
static uint32_t dma_dpcr = 0x07654321, dma_dicr;
static uint64_t dma_done_at[7];

/* DICR bit 31 = bit 15 (force) OR (bit 23 master enable AND any flag in
 * bits 24-30); the per-channel enables (16-22) do not enter it. IRQ3 is
 * raised when bit 31 goes from 0 to 1. */
static void dicr_update_master(void) {
    uint32_t old = dma_dicr & 0x80000000u;
    int force = (dma_dicr >> 15) & 1;
    int en = (dma_dicr >> 23) & 1;
    uint32_t flags = (dma_dicr >> 24) & 0x7F;
    uint32_t m = (force || (en && flags)) ? 0x80000000u : 0;
    dma_dicr = (dma_dicr & 0x7FFFFFFFu) | m;
    if (m && !old) irq_raise(IRQ_DMA);
}

static void dma_complete(int ch) {
    LOGN(3, "DMA%d done (DICR %08X)", ch, dma_dicr);
    dma_chcr[ch] &= ~0x11000000u;
    /* the channel's flag is set only when both its enable (bit 16+n) and
     * the master enable (bit 23) are set */
    if ((dma_dicr & (1u << (16 + ch))) && (dma_dicr & 0x00800000u)) dma_dicr |= 1u << (24 + ch);
    dicr_update_master();
}

/* pcx.ini [timing] dma = 1 (or --timing-dma, PSX_TIMING_DMA=1): model the
 * time a transfer takes, move blocks, list nodes and chopped bursts over
 * time and stall the CPU while the DMA has the bus (see dma_timed_finish
 * and dg_start). 0 keeps the fixed 16 + 1 cycle per word, CPU running. */
int g_timing_dma;

/* While the GPU channel walks an endless linked list (timing on), the CPU
 * shares the bus with it: every DMA_LOOP_PERIOD cycles it loses
 * DMA_LOOP_STALL. On the console (ps1-tests dma/chain-looping) a work loop
 * takes 25632 ticks instead of 16040 then, 1.6 times as long: the CPU keeps
 * 5/8 of the bus. */
#define DMA_LOOP_PERIOD 256
#define DMA_LOOP_STALL 96
static uint64_t dma_loop_tick;

static int dg_any(void);
static void dg_pump(void);
static uint64_t dg_next(void);
static void dma_resched(void);

static void dma_event(uint64_t when) {
    uint64_t next = UINT64_MAX;
    for (int ch = 0; ch < 7; ch++) {
        if (!dma_done_at[ch]) continue;
        if (dma_done_at[ch] <= when) { dma_done_at[ch] = 0; dma_complete(ch); }
        else if (dma_done_at[ch] < next) next = dma_done_at[ch];
    }
    if (dma_loop_tick) {
        if (dma_loop_tick <= when) { g_cpu.cyc += DMA_LOOP_STALL; dma_loop_tick = when + DMA_LOOP_PERIOD; }
        if (dma_loop_tick < next) next = dma_loop_tick;
    }
    if (next != UINT64_MAX) sched_set(EV_DMA, next, dma_event);
    if (dg_any()) { dg_pump(); dma_resched(); }   /* transfers in progress move on */
}

/* Sets the DMA event to the earliest of everything pending. */
static void dma_resched(void) {
    uint64_t next = dg_next();
    for (int ch = 0; ch < 7; ch++) if (dma_done_at[ch] && dma_done_at[ch] < next) next = dma_done_at[ch];
    if (dma_loop_tick && dma_loop_tick < next) next = dma_loop_tick;
    if (next != UINT64_MAX) sched_set(EV_DMA, next, dma_event);
}

static void dma_schedule_done_at(int ch, uint64_t t) {
    dma_done_at[ch] = t;
    sched_set(EV_DMA, t, dma_event);
    /* make sure an earlier pending channel still fires */
    for (int i = 0; i < 7; i++)
        if (dma_done_at[i] && dma_done_at[i] < t) sched_set(EV_DMA, dma_done_at[i], dma_event);
    if (dma_loop_tick && dma_loop_tick < t) sched_set(EV_DMA, dma_loop_tick, dma_event);
    if (dg_any()) dma_resched();   /* a transfer in progress keeps its next step */
}
static void dma_schedule_done(int ch, uint32_t words) { dma_schedule_done_at(ch, g_cpu.cyc + 16 + words); }

/* ---- DMA time and CPU stalls (g_timing_dma)
 *
 * Bus time per word, in 1/16 cycle. RAM is read or written in page mode at
 * about 17 cycles per 16 words (psx-spx, DMA channels); that is the rate of
 * MDEC, GPU and OTC. The other devices are slower (psx-spx transfer-rate
 * table): CD-ROM 24 cycles per word with the BIOS's DEV5 delay setting and
 * 40 with the one most games write (1F801018h = 00020843h / 00020943h, told
 * apart by bit 8), SPU 4, PIO 20. */
static uint32_t dma_word_clk16(int ch) {
    switch (ch) {
    case 3: return (memctrl[0x18 >> 2] & 0x100) ? 40 * 16 : 24 * 16;
    case 4: return 4 * 16;
    case 5: return 20 * 16;
    default: return 17;
    }
}
/* Cycles between two sync-mode-1 blocks or two list nodes, while the
 * channel waits for the next request (the CPU has the bus then). In
 * ps1-tests dma/chopping (2048 words to the GPU) every halving of the block
 * size adds about 10 cycles per extra block on the console. */
#define DMA_BLOCK_GAP 10
/* Extra cycles per CPU window when chopping: the same test gives
 * C + 6 cycles per window of C cycles, for every window size. */
#define DMA_CHOP_GAP 6
/* SPU block transfers: after each block the SPU writes its FIFO to SPU RAM
 * before it asks for the next one. ps1-tests spu/memory-transfer expects
 * 256 words in 16-word blocks to take about 16 cycles per byte on the
 * console (it accepts 0.1 to 1.1 times that): 64 per word, of which the
 * bus takes 4. */
#define DMA_SPU_SIDE 60

/* Ends a burst (sync mode 0 without chopping, OTC) that has moved `words`
 * words: the burst keeps the bus until it is done, so the CPU's cycle count
 * jumps by its bus time. Blocks, list nodes and chopped bursts move over
 * time instead (dg_start). `device_done` is the time the device lets the
 * channel finish (MDEC output), 0 for none. A transfer that is over when
 * the stall ends completes here, so the CPU never sees it busy. */
static void dma_timed_finish(int ch, uint32_t words, uint64_t device_done) {
    uint64_t bus = ((uint64_t)words * dma_word_clk16(ch) + 15) >> 4;
    static int said;
    if (!said) { said = 1; LOG("DMA: transfer time and CPU stalls modelled ([timing] dma = 1)"); }
    g_cpu.cyc += bus;
    uint64_t end = g_cpu.cyc;
    if (device_done > end) end = device_done;
    if (end <= g_cpu.cyc) { dma_done_at[ch] = 0; dma_complete(ch); }
    else dma_schedule_done_at(ch, end);
}
uint64_t mdec_out_finish(uint32_t n);
uint32_t mdec_dma_read(void);
uint32_t mdec_out_avail(void);

static uint32_t ram_rd(uint32_t a) { uint32_t v; memcpy(&v, g_ram + (a & 0x1FFFFC), 4); return v; }
static void ram_wr(uint32_t a, uint32_t v) { memcpy(g_ram + (a & 0x1FFFFC), &v, 4); WATCH(a & 0x1FFFFC); }

static void dma_run(int ch);
static int mdec_out_pending;
static int spu_pending;          /* DMA4 waits for the SPU's DMA request (transfer mode) */
static int dma_looping;          /* channel 2 is walking an endless linked list */
int g_gpu_dma_looping;           /* gpu.c: the GPU is being fed without end */
uint32_t g_gpu_packet_addr;
int mdec_out_ready(void);

/* GPU linked lists: walk number that last visited each word, to find lists
 * whose links form a cycle */
static uint16_t dma_visit[0x80000];
static uint16_t dma_walk;

/* ---- Data that moves over time (g_timing_dma)
 *
 * psx-spx "DMA Channels": the CPU is stopped while a channel has the bus
 * and runs again "when DMA gets interrupted": after each sync-mode-1 block
 * (the next one moves when the device asks for it, its DREQ), after each
 * sync-mode-2 list node, and between the bursts of a chopped sync-mode-0
 * transfer. During a transfer MADR follows the data (mode 1: the next
 * block's address, mode 2: the next node, chopped mode 0: the next word),
 * BCR's block count (mode 1) or word count (chopped mode 0) counts down to
 * zero. A sync-mode-0 burst without chopping (and OTC) keeps the bus until
 * it is done, so its data still moves at once with the whole stall
 * (dma_timed_finish), as on the console.
 *
 * Here each such transfer moves one unit (block, node or burst) at a time:
 * the CPU's cycle count jumps by the unit's bus time, and the next unit
 * waits for the gap after it (DMA_BLOCK_GAP, the SPU's time to store its
 * FIFO, C + DMA_CHOP_GAP) and for the device: MDEC output is moved once the
 * MDEC has decoded it (mdec_out_finish), SPU blocks while the SPU is in the
 * matching transfer mode. A program reading MADR, BCR or CHCR, or the
 * target memory, in between sees the transfer part done.
 *
 * GPU blocks and list nodes wait for the GPU's DMA request when the GPU
 * timing model is on too ([timing] gpu): the GPU asks for data only while
 * its 16-word FIFO has room (psx-spx "GPUSTAT" bits 25 and 28), so a list
 * lasts about as long as its drawing. A list node moves once the FIFO has
 * taken the node before (g_gpu_busy_until); a sync-mode-1 block once
 * gpu_dma_request_at() says the GPU asks (idle, or running the CPU-to-VRAM
 * copy the data is for). Both renderers draw a GP0 command into VRAM the
 * moment it arrives, so the pixels land when the model says the GPU draws
 * them. That needs the drawing model to be close: a 3D fighting game draws its fights
 * into the displayed buffer (GP1(05h) start 0 every frame), starting about
 * a quarter of the frame after the vertical blank. With the earlier model
 * (texture cache lines estimated, about twice too many) the list ran past
 * the next blank and the last nodes (the front-most ordering-table entries:
 * the fighters' limbs) were drawn after the picture was taken, so nodes then
 * moved at the DMA's own pace. With the cache lines followed (gpu.c) the
 * list ends about 100000 cycles before the blank. The channel completes
 * when the GPU's FIFO takes the last word.
 *
 * DPCR priorities (psx-spx): each channel has a 3-bit priority, 0 the
 * highest; channels with the same priority are ranked by number, DMA6
 * highest. When several channels have a unit ready at the same time the
 * higher-priority one moves first; the others wait until the bus is free.
 * The enable bit gates only the start (dma_start): what clearing it during
 * a transfer does is not documented, and pausing the channel then made
 * ps1-tests dma/dpcr find SPUSTAT busy (its transfer, started late by the
 * restored enable bit, is over on the console before the next test clears
 * the bit again: the real BIOS's printf in between takes far longer than
 * the HLE one). */
static struct {
    uint8_t on;          /* moving data in units */
    uint8_t wait;        /* waiting for the device's request (MDEC out, SPU) */
    uint8_t dev;         /* MDEC out: the decode time of the next block is counted */
    uint32_t addr;       /* next RAM address (mode 2: next node) */
    uint32_t left, bs;   /* words left, words per unit */
    uint32_t frac;       /* bus time not yet charged, 1/16 cycle */
    uint32_t nodes, sent;/* mode 2: nodes walked, GP0 words sent */
    uint64_t next;       /* cycle the next unit may start */
} dg[7];
static int dg_pumping;
extern int g_timing_gpu;

static int dg_any(void) {
    for (int ch = 0; ch < 7; ch++) if (dg[ch].on) return 1;
    return 0;
}
static int dg_ready(int ch) { return dg[ch].on && !dg[ch].wait; }
static uint64_t dg_next(void) {
    uint64_t next = UINT64_MAX;
    for (int ch = 0; ch < 7; ch++) if (dg_ready(ch) && dg[ch].next < next) next = dg[ch].next;
    return next;
}
/* The CPU waits while the channel has the bus. Returns the cycle the unit
 * that was due at dg[ch].next ends: the CPU only sees events between its
 * instructions, so a unit may be moved a few cycles after it was due; the
 * transfer keeps its own time and catches up. */
static uint64_t dg_bus(int ch, uint32_t words) {
    uint64_t t = (uint64_t)words * dma_word_clk16(ch) + dg[ch].frac;
    g_cpu.cyc += t >> 4;
    dg[ch].frac = (uint32_t)(t & 15);
    return dg[ch].next + (t >> 4);
}
/* the last unit has moved (ending at `t`): complete `wait` cycles later, or
 * at `device` */
static void dg_finish(int ch, uint64_t t, uint64_t wait, uint64_t device) {
    dg[ch].on = 0;
    uint64_t end = t + wait;
    if (device > end) end = device;
    if (end <= g_cpu.cyc) { dma_done_at[ch] = 0; dma_complete(ch); }
    else dma_schedule_done_at(ch, end);
}

/* Nodes of a GPU linked list. A list whose links form a cycle keeps the
 * channel busy, walking the loop, until the CPU stops it (see dma_run).
 * A run of empty nodes (no GP0 words: the unused entries of an ordering
 * table) is walked in one go, up to DMA_NODE_RUN of them: the CPU loses
 * only their bus time and gets their gaps afterwards in one piece, so a
 * table of thousands of entries does not cost thousands of events. MADR
 * then runs ahead of the console by at most a few hundred cycles. */
#define DMA_NODE_RUN 32
static void dg_node(int ch) {
    extern uint64_t g_gpu_busy_until;
    for (int run = 0;; run++) {
        uint32_t addr = dg[ch].addr;
        if (dma_visit[addr >> 2] == dma_walk) {
            dg[ch].on = 0;
            dma_madr[ch] = addr;
            dma_looping = 1;
            g_gpu_dma_looping = 1;
            dma_done_at[ch] = 0;
            dma_loop_tick = g_cpu.cyc + DMA_LOOP_PERIOD;
            LOGN(1, "GPU DMA: linked list loops at %06X; channel stays busy until stopped", addr);
            return;
        }
        dma_visit[addr >> 2] = dma_walk;
        uint32_t hdr = ram_rd(addr);
        uint32_t cnt = hdr >> 24;
        g_gpu_packet_addr = addr;
        for (uint32_t i = 0; i < cnt; i++) gpu_gp0(ram_rd(addr + 4 + i * 4));
        dg[ch].sent += cnt;
        uint64_t t = dg_bus(ch, cnt + 1);
        if ((hdr & 0x800000) || ++dg[ch].nodes > 0x100000) {
            dma_madr[ch] = 0x00FFFFFF;
            /* a list that carries no GP0 words does not wait for the GPU */
            dg_finish(ch, t, DMA_BLOCK_GAP, dg[ch].sent ? g_gpu_busy_until : 0);
            return;
        }
        dg[ch].addr = hdr & 0x1FFFFC;
        dma_madr[ch] = hdr & 0xFFFFFF;
        dg[ch].next = t + DMA_BLOCK_GAP;
        /* the next node moves once the GPU's FIFO has taken this one (see above) */
        if (cnt) { if (g_timing_gpu && g_gpu_busy_until > dg[ch].next) dg[ch].next = g_gpu_busy_until; return; }
        if (run + 1 >= DMA_NODE_RUN || (ram_rd(dg[ch].addr) >> 24)) return;
    }
}

/* One block (sync mode 1) or chopping burst (sync mode 0). */
static void dg_step(int ch) {
    uint32_t chcr = dma_chcr[ch];
    int sync = (chcr >> 9) & 3, from_ram = chcr & 1;
    int step = (chcr & 2) ? -4 : 4;
    if (sync == 2) { dg_node(ch); return; }
    uint32_t n = dg[ch].left < dg[ch].bs ? dg[ch].left : dg[ch].bs;
    if (ch == 1) {
        /* MDEC out: what the MDEC has decoded, at its decode speed. Less
         * than a block moves as it is (then the channel waits for more
         * output), as the transfer that moves at once does. */
        uint32_t avail = mdec_out_avail();
        if (!avail) { dg[ch].wait = 1; mdec_out_pending = 1; return; }
        if (avail < n) n = avail;
        if (!dg[ch].dev) {
            dg[ch].dev = 1;
            uint64_t t = mdec_out_finish(n);
            if (t > g_cpu.cyc) { dg[ch].next = t; return; }
        }
        dg[ch].dev = 0;
    }
    if (ch == 2 && sync == 1 && from_ram && g_timing_gpu) {   /* the GPU's DMA request (see above) */
        uint64_t r = gpu_dma_request_at();
        if (r > g_cpu.cyc) { dg[ch].next = r; return; }
    }
    if (ch == 4 && sync == 1 && !spu_dma_request(from_ram)) {   /* the SPU left the DMA mode */
        dg[ch].wait = 1; spu_pending = 1;
        LOGN(2, "DMA4 waits for the SPU transfer mode (%u words left)", dg[ch].left);
        return;
    }
    uint32_t addr = dg[ch].addr;
    for (uint32_t i = 0; i < n; i++) {
        switch (ch) {
        case 0: mdec_write(0x820, ram_rd(addr)); break;
        case 1: ram_wr(addr, mdec_dma_read()); break;
        case 2: if (from_ram) gpu_gp0(ram_rd(addr)); else ram_wr(addr, gpu_read()); break;
        case 3: ram_wr(addr, cdrom_dma_read()); break;
        case 4: if (from_ram) spu_dma_write(ram_rd(addr)); else ram_wr(addr, spu_dma_read()); break;
        default: break;
        }
        addr = (addr + step) & 0x1FFFFC;
    }
    uint32_t left = dg[ch].left -= n;
    dg[ch].addr = addr;
    dma_madr[ch] = addr;
    uint64_t gap;
    if (sync == 1) {
        dma_bcr[ch] = (dma_bcr[ch] & 0xFFFF) | (((left + dg[ch].bs - 1) / dg[ch].bs) & 0xFFFF) << 16;
        gap = DMA_BLOCK_GAP + (ch == 4 ? (uint64_t)n * DMA_SPU_SIDE : 0);
    } else {
        dma_bcr[ch] = (dma_bcr[ch] & 0xFFFF0000u) | (left & 0xFFFF);
        gap = (1u << ((chcr >> 20) & 7)) + DMA_CHOP_GAP;
    }
    uint64_t t = dg_bus(ch, n);
    if (!left) { dg_finish(ch, t, sync == 1 ? gap : 0, 0); return; }   /* no CPU window after the last burst */
    dg[ch].next = t + gap;
}

/* Moves every unit that is due, highest DPCR priority first. */
static void dg_pump(void) {
    if (dg_pumping) return;   /* called from a device during a unit: the loop below goes on */
    dg_pumping = 1;
    for (;;) {
        int best = -1, bp = 8;
        for (int ch = 6; ch >= 0; ch--) {   /* same priority: the higher channel number wins */
            if (!dg_ready(ch) || dg[ch].next > g_cpu.cyc) continue;
            int p = (dma_dpcr >> (ch * 4)) & 7;
            if (p < bp) { bp = p; best = ch; }
        }
        if (best < 0) break;
        dg_step(best);
    }
    dg_pumping = 0;
}

/* Starts a transfer that moves in units of `bs` words (mode 2: nodes). */
static void dg_start(int ch, uint32_t words, uint32_t bs) {
    static int said;
    if (!said) { said = 1; LOG("DMA: blocks, list nodes and chopped bursts move over time ([timing] dma = 1)"); }
    memset(&dg[ch], 0, sizeof dg[ch]);
    dg[ch].on = 1;
    dg[ch].addr = dma_madr[ch] & 0x1FFFFC;
    dg[ch].left = words;
    dg[ch].bs = bs ? bs : 1;
    dg[ch].next = g_cpu.cyc;
    if (((dma_chcr[ch] >> 9) & 3) == 2 && ++dma_walk == 0) { memset(dma_visit, 0, sizeof dma_visit); dma_walk = 1; }
    dg_pump();
    dma_resched();
}
/* The device asks for data again. */
static void dg_wake(int ch) {
    dg[ch].wait = 0;
    dg[ch].next = g_cpu.cyc;
    dg_pump();
    dma_resched();
}

/* Called by the MDEC when decoded data is available. */
int dma_busy(int ch) { return (dma_chcr[ch] & 0x01000000u) && !(ch == 4 && spu_pending); }   /* moving data */

/* Called by the SPU when its transfer mode changes. */
void dma_spu_request(void) {
    if (dg[4].on && dg[4].wait) {
        if (spu_dma_request(dma_chcr[4] & 1)) { spu_pending = 0; dg_wake(4); }
        return;
    }
    if (spu_pending && (dma_chcr[4] & 0x01000000u) && spu_dma_request(dma_chcr[4] & 1)) { spu_pending = 0; dma_run(4); }
}

void dma_mdec_out_ready(void) {
    if (dg[1].on && dg[1].wait) { mdec_out_pending = 0; dg_wake(1); return; }
    if (mdec_out_pending && (dma_chcr[1] & 0x01000000u)) { mdec_out_pending = 0; dma_run(1); }
}

static uint32_t ch1_left;   /* words still to move in a waiting MDEC-out transfer (0 = new) */

static void dma_run(int ch) {
    uint32_t chcr = dma_chcr[ch];
    int sync = (chcr >> 9) & 3;
    int from_ram = chcr & 1;
    int step = (chcr & 2) ? -4 : 4;
    uint32_t addr = dma_madr[ch] & 0x1FFFFC;
    uint32_t words;

    if (sync == 2) {
        /* Linked list (GPU). A list whose links form a cycle is not an error
         * on the console: the channel stays busy, walking the loop, until the
         * CPU stops it by writing CHCR with the start bit clear (no DMA error,
         * no completion interrupt). Some games build such lists (a 3D fighting game when
         * the winner's pose takes over); the walk is done once here and the
         * channel is left busy. With the timing model the list is walked
         * node by node over time instead (dg_node). */
        if (g_timing_dma) { dg_start(ch, 0, 1); return; }   /* node by node */
        if (++dma_walk == 0) { memset(dma_visit, 0, sizeof dma_visit); dma_walk = 1; }
        uint32_t n = 0, guard = 0, sent = 0;
        for (;;) {
            if (dma_visit[addr >> 2] == dma_walk) {          /* back at a visited node: endless list */
                dma_madr[ch] = addr;
                dma_looping = 1;
                g_gpu_dma_looping = 1;
                dma_done_at[ch] = 0;
                LOGN(1, "GPU DMA: linked list loops at %06X; channel stays busy until stopped", addr);
                return;
            }
            dma_visit[addr >> 2] = dma_walk;
            uint32_t hdr = ram_rd(addr);
            uint32_t cnt = hdr >> 24;
            g_gpu_packet_addr = addr;   /* for debugging: where the current packet lives */
            for (uint32_t i = 0; i < cnt; i++) gpu_gp0(ram_rd(addr + 4 + i * 4));
            n += cnt + 1;
            sent += cnt;
            if ((hdr & 0x800000) || ++guard > 0x100000) break;
            addr = hdr & 0x1FFFFC;
        }
        dma_madr[ch] = 0x00FFFFFF;
        {
            extern uint64_t g_gpu_busy_until;
            uint64_t now = g_cpu.cyc;
            /* a list that carries no GP0 words does not wait for the GPU */
            uint32_t wait = sent && g_gpu_busy_until > now + n ? (uint32_t)(g_gpu_busy_until - now) : n;
            dma_schedule_done(ch, wait);
        }
        return;
    }
    if (ch == 4 && (sync == 1 || !(chcr & 0x10000000u)) && !spu_dma_request(from_ram)) {
        /* SPU block transfers move only on the SPU's request, which it gives
         * in the matching transfer mode (SPUCNT bits 4-5: 2 = DMA write,
         * 3 = DMA read): until then the channel stays busy and waits */
        spu_pending = 1;
        LOGN(2, "DMA4 %s waits for the SPU transfer mode", from_ram ? "write" : "read");
        return;
    }
    uint64_t chop_extra = 0;
    if (sync == 0) {
        words = dma_bcr[ch] & 0xFFFF;
        if (!words) words = 0x10000;
        if (chcr & 0x100) {
            /* Chopping: bursts of 1 << CHCR[16-18] words alternate with
             * 1 << CHCR[20-22] CPU cycles. With the timing model the bursts
             * move over time (dg_step); without it the data moves at once
             * and the windows only lengthen the time until it is done. */
            uint32_t dwin = 1u << ((chcr >> 16) & 7), cwin = 1u << ((chcr >> 20) & 7);
            if (g_timing_dma && ch != 6) { dg_start(ch, words, dwin); return; }   /* burst by burst */
            chop_extra = (uint64_t)((words + dwin - 1) / dwin - 1) * cwin;
        }
    } else {
        if (chcr & 0x100) {   /* chopping in slice mode hangs the channel on the console */
            static int warned;
            if (!warned) { warned = 1; LOG("DMA%d: chopping in sync mode %d (hangs on the console); ignored", ch, sync); }
        }
        /* a block size or count of 0 means 10000h */
        uint32_t bs = dma_bcr[ch] & 0xFFFF, bc = dma_bcr[ch] >> 16;
        if (!bs) bs = 0x10000;
        if (!bc) bc = 0x10000;
        words = bs * bc;
        if (words > 0x80000) {   /* more than all of RAM: only a program error asks for it */
            static int warned;
            if (!warned) { warned = 1; LOG("DMA%d: %u x %u words in sync mode 1; limited to 80000h", ch, bs, bc); }
            words = 0x80000;
        }
        if (g_timing_dma) { dg_start(ch, words, bs); return; }   /* block by block */
        if (ch == 1 && ch1_left) { words = ch1_left; ch1_left = 0; }
        if (ch == 1) {
            /* MDEC out moves a block whenever the MDEC has data for it: a
             * transfer longer than the decoded output takes what there is
             * and then waits for more (the channel stays busy) */
            uint32_t avail = mdec_out_avail();
            if (avail < words) {
                uint32_t n = avail;
                for (uint32_t i = 0; i < n; i++) { ram_wr(addr, mdec_dma_read()); addr = (addr + step) & 0x1FFFFC; }
                uint32_t left = words - n;
                dma_madr[ch] = addr;
                dma_bcr[ch] = (dma_bcr[ch] & 0xFFFF) | (((left + bs - 1) / bs) & 0xFFFF) << 16;
                ch1_left = left;
                mdec_out_pending = 1;
                LOGN(2, "DMA1: %u of %u words available; waits for more MDEC output", n, words);
                return;
            }
        }
    }
    if (ch == 6) {
        /* OTC: reverse-clear ordering table. */
        for (uint32_t i = 0; i < words; i++) {
            ram_wr(addr, (i == words - 1) ? 0x00FFFFFF : ((addr - 4) & 0x1FFFFF));
            addr -= 4;
        }
        /* On the console the CPU waits while the DMA owns the bus, so it
         * never sees the channel busy. With the timing model on, that is
         * what happens (dma_timed_finish). Without it, completion stays
         * scheduled 16 + 1 cycle per word later: completing at once with a
         * CPU stall for OTC alone shifted two test games' audio by a few
         * samples. */
        if (g_timing_dma) { dma_timed_finish(ch, words, 0); return; }
        dma_schedule_done(ch, words);
        return;
    }
    for (uint32_t i = 0; i < words; i++) {
        switch (ch) {
        case 0: mdec_write(0x820, ram_rd(addr)); break;
        case 1: ram_wr(addr, mdec_dma_read()); break;
        case 2: if (from_ram) gpu_gp0(ram_rd(addr)); else ram_wr(addr, gpu_read()); break;
        case 3: ram_wr(addr, cdrom_dma_read()); break;
        case 4: if (from_ram) spu_dma_write(ram_rd(addr)); else ram_wr(addr, spu_dma_read()); break;
        default: break;
        }
        addr = (addr + step) & 0x1FFFFC;
    }
    if (sync == 1) {
        dma_madr[ch] = addr;
        dma_bcr[ch] &= 0xFFFF;
    } else if (chcr & 0x100) {   /* a chopped burst leaves MADR at the end and the count at 0 */
        dma_madr[ch] = addr;
        dma_bcr[ch] &= 0xFFFF0000u;
    }
    if (g_timing_dma) { dma_timed_finish(ch, words, ch == 1 ? mdec_out_finish(words) : 0); return; }
    if (ch == 1) {   /* paced by the MDEC's decode speed */
        uint64_t t = mdec_out_finish(words), m = g_cpu.cyc + 16 + words;
        dma_schedule_done_at(ch, (t > m ? t : m) + chop_extra);
        return;
    }
    dma_schedule_done_at(ch, g_cpu.cyc + 16 + words + chop_extra);
}

uint32_t dma_read(uint32_t r) {
    if (r == 0xF0) return dma_dpcr;
    if (r == 0xF4) return dma_dicr;
    int ch = (r - 0x80) >> 4;
    switch (r & 0xC) {
    case 0x0: return dma_madr[ch];
    case 0x4: return dma_bcr[ch];
    case 0x8: return dma_chcr[ch];
    }
    return 0;
}

/* Channels started (CHCR bit 24) while their DPCR enable bit was clear:
 * they stay busy and begin when the enable bit is set. */
static uint32_t dma_wait_enable;
/* The real BIOS leaves DPCR at its reset value and the program's libraries
 * enable the channels they use. The HLE BIOS may not do everything the real
 * one does before a program starts, so channels count as enabled until the
 * program writes DPCR for the first time. */
static int dma_dpcr_written;

static void dma_start(int ch) {
    uint32_t v = dma_chcr[ch];
    int sync = (v >> 9) & 3;
    if (dma_dpcr_written && !((dma_dpcr >> (ch * 4 + 3)) & 1)) {
        dma_wait_enable |= 1u << ch;
        LOGN(1, "DMA%d started with its DPCR enable clear (DPCR %08X): waits", ch, dma_dpcr);
        return;
    }
    dma_wait_enable &= ~(1u << ch);
    /* MDEC out waits for decoded data, as the hardware does */
    if (ch == 1) LOGN(3, "MDEC out DMA start: %u words, output %s", (dma_bcr[1] & 0xFFFF) * (dma_bcr[1] >> 16),
                      mdec_out_ready() ? "ready" : "not ready (waits)");
    if (ch == 1 && !mdec_out_ready()) { mdec_out_pending = 1; return; }
    /* sync mode 0 starts on the trigger bit (28); the SPU also starts it
     * with its DMA request. The other modes start on the device's request. */
    /* With the timing model on, a GPU transfer in sync mode 0 also starts
     * on the GPU's DMA request (GPUSTAT bit 25), as ps1-tests dma/chopping
     * shows on the console. */
    if (sync != 0 || (v & 0x10000000u) || ch == 4 || (g_timing_dma && ch == 2 && (gpu_stat() >> 25 & 1))) dma_run(ch);
    else if (ch == 6) LOGN(1, "OTC started without the trigger bit (CHCR %08X): waits", v);
}

void dma_write(uint32_t r, uint32_t v) {
    if (r == 0xF0) {
        dma_dpcr = v;
        dma_dpcr_written = 1;
        for (int ch = 0; ch < 7; ch++)
            if ((dma_wait_enable >> ch & 1) && ((v >> (ch * 4 + 3)) & 1) && (dma_chcr[ch] & 0x01000000u)) dma_start(ch);
        if (dg_any()) { dg_pump(); dma_resched(); }   /* priorities may change */
        return;
    }
    if (r == 0xF4) {
        uint32_t ack = v & 0x7F000000u;
        dma_dicr = (dma_dicr & 0x7F000000u & ~ack) | (v & 0x00FF803Fu);
        dicr_update_master();
        LOGN(3, "DICR write %08X -> %08X (ra %08X)", v, dma_dicr, g_cpu.r[31]);
        return;
    }
    int ch = (r - 0x80) >> 4;
    switch (r & 0xC) {
    case 0x0: dma_madr[ch] = v & 0xFFFFFF; break;
    case 0x4: dma_bcr[ch] = v; break;
    case 0x8:
        if (ch == 6) v = (v & 0x51000000u) | 2;
        if (dg[ch].on) {
            /* a transfer in progress: clearing bit 24 stops it where it is
             * (no completion interrupt); a write that keeps it set leaves it
             * running */
            if (v & 0x01000000u) { LOGN(2, "DMA%d: CHCR write %08X during a transfer ignored", ch, v); break; }
            dg[ch].on = 0;
            LOGN(1, "DMA%d stopped by the CPU with %u words left (MADR %06X)", ch, dg[ch].left, dma_madr[ch]);
        }
        dma_chcr[ch] = v;
        if (ch == 4) spu_pending = 0;
        if (ch == 2 && dma_looping) {            /* CPU stops (or restarts) the endless walk */
            dma_looping = 0;
            g_gpu_dma_looping = 0;
            dma_loop_tick = 0;
            LOGN(1, "GPU DMA: endless linked list stopped by CHCR write %08X", v);
        }
        dma_wait_enable &= ~(1u << ch);
        if (ch == 1) { ch1_left = 0; mdec_out_pending = 0; }
        if (v & 0x01000000u) dma_start(ch);
        break;
    }
}

/* ------------------------------------------------------------ I/O bus */


/* PSX_IO_TRACE=from-to: per-frame counts of I/O register reads (with the
 * last value and the reader's return address) in that frame range, to find what a game waits on. */
static int iot_on = -1, iot_from, iot_to;
int iot_from_ = 1 << 30, iot_to_ = -1;   /* copies for other debug logs */
static struct { uint32_t addr, n, val, pc; } iot[64];
static int iot_n;
static uint32_t io_read_(uint32_t p, int size);
uint32_t io_read(uint32_t p, int size) {
    uint32_t v = io_read_(p, size);
    if (iot_on) {
        extern int g_frame_no;
        if (iot_on < 0) {
            const char *e = getenv("PSX_IO_TRACE");
            iot_on = e && sscanf(e, "%d-%d", &iot_from, &iot_to) == 2;
            if (iot_on) { iot_from_ = iot_from; iot_to_ = iot_to; }
            if (!iot_on) return v;
        }
        if (g_frame_no >= iot_from && g_frame_no <= iot_to && !(p >= 0x1F801C00 && p < 0x1F802000)) {   /* not SPU */
            int i;
            for (i = 0; i < iot_n && iot[i].addr != p; i++) {}
            if (i == iot_n && iot_n < 64) { iot[iot_n].addr = p; iot[iot_n].n = 0; iot_n++; }
            if (i < iot_n) { iot[i].n++; iot[i].val = v; iot[i].pc = g_cpu.r[31]; }
        }
    }
    return v;
}
void io_trace_frame(int frame) {
    if (iot_on <= 0 || !iot_n) return;
    char line[2048]; int o = 0;
    for (int i = 0; i < iot_n && o < 1900; i++)
        o += snprintf(line + o, sizeof line - o, " %X:%u=%X@%X", iot[i].addr & 0xFFFF, iot[i].n, iot[i].val, iot[i].pc);
    extern uint64_t g_gpu_busy_until;
    void gpu_trace_frame(char *out, int n);
    char ops[512]; ops[0] = 0; gpu_trace_frame(ops, sizeof ops);
    extern uint32_t g_event_pc;
    {   uint32_t sp = g_cpu.r[29] & 0x1FFFFC; char st[400]; int o = 0;
        for (int i = 0; i < 64 && o < 380; i++) {
            uint32_t w = ram_rd(sp + i * 4);
            if ((w >> 24) == 0x80 && w < 0x800A0000 && w >= 0x80010000) o += snprintf(st + o, sizeof st - o, " %X=%08X", i * 4, w);
        }
        LOG("io f%d: stack %08X:%s", frame, g_cpu.r[29], st); }
    { void cdrom_state(char *, int); char cs[200]; cdrom_state(cs, sizeof cs); LOG("io f%d: %s", frame, cs); }
    LOG("io f%d: pc %08X ra %08X; gpu backlog %lld cycles, time by op:%s;%s", frame, g_event_pc, g_cpu.r[31],
        (long long)(g_gpu_busy_until - g_cpu.cyc), ops, line);
    iot_n = 0;
}
static uint32_t io_read_(uint32_t p, int size) {
    if (p >= 0x1F801000 && p < 0x1F803000) {
        uint32_t r = p - 0x1F801000;
        uint32_t sh = (p & 3) * 8;
        if (r < 0x40) return memctrl[r >> 2] >> sh;
        if (r >= 0x40 && r < 0x50) return sio_read(r, size);
        if (r >= 0x50 && r < 0x60) {
            if ((r & ~1u) == 0x58) return sio1_mode >> ((r & 1) * 8);
            return (r == 0x54) ? 0x5 : 0;
        }
        if (r == 0x60) return ram_size_reg;
        if ((r & ~3u) == 0x70) {
            extern int g_frame_no;
            if (g_frame_no >= iot_from_ && g_frame_no <= iot_to_)
                LOG("I_STAT read %03X (ra %08X, imask %03X)", g_istat, g_cpu.r[31], g_imask);
            return g_istat >> sh;
        }
        if ((r & ~3u) == 0x74) return g_imask >> sh;
        if (r >= 0x80 && r < 0x100) return dma_read(r & ~3u) >> sh;
        if (r >= 0x100 && r < 0x130) return timers_read(r & ~3u) >> sh;
        if (r >= 0x800 && r < 0x804) {
            uint32_t v = cdrom_read(r & 3);
            if (size >= 2) v |= (uint32_t)cdrom_read(r & 3) << 8;
            if (size == 4) { v |= (uint32_t)cdrom_read(r & 3) << 16; v |= (uint32_t)cdrom_read(r & 3) << 24; }
            return v;
        }
        if (r == 0x810) return gpu_read();
        if (r == 0x814) return gpu_stat();
        if (r == 0x820 || r == 0x824) return mdec_read(r);
        if (r >= 0xC00 && r < 0x1000) {
            uint32_t v = spu_read(r & ~1u);
            if (size == 4) v |= (uint32_t)spu_read((r & ~1u) + 2) << 16;
            return v;
        }
        if (r >= 0x1000) return 0xFFFFFFFFu;   /* expansion 2: nothing connected, the bus reads FFh */
        return 0;
    }
    if (p >= 0x1FC00000 && p < 0x1FC80000) return 0;       /* BIOS ROM not present */
    if (p >= 0x1F000000 && p < 0x1F800000) return 0xFFFFFFFFu; /* expansion 1 */
    if (p == 0x1FFE0130) return cache_ctrl;
    return 0;
}

void io_write(uint32_t p, uint32_t v, int size) {
    if (p >= 0x1F801000 && p < 0x1F803000) {
        uint32_t r = p - 0x1F801000;
        if (r < 0x40) { memctrl[r >> 2] = v; mt_ctrl_changed(memctrl); return; }
        if (r >= 0x40 && r < 0x50) { sio_write(r, v, size); return; }
        if (r >= 0x50 && r < 0x60) {
            if (r == 0x58) sio1_mode = (uint16_t)(v & 0xFF);   /* bits 0-7 hold the mode */
            return;
        }
        if (r == 0x60) { ram_size_reg = v; return; }
        if ((r & ~3u) == 0x70) { LOGN(4, "  I_STAT &= %03X", v & 0x7FF); g_istat &= v | ~0x7FFu; return; }
        if ((r & ~3u) == 0x74) { LOGN(2, "I_MASK = %03X", v & 0x7FF); g_imask = v & 0x7FF; irq_check_soon(); return; }
        if (r >= 0x80 && r < 0x100) {
            if (size < 4 && (r & 3)) {
                /* An 8- or 16-bit store to the register's own address writes
                 * the whole register: the CPU puts its full 32-bit register
                 * on the bus (mem_w8/mem_w16 pass it here). One to a higher
                 * byte is merged into the register. For DICR, the old flag bits (write 1 to
                 * acknowledge) must not be written back. */
                uint32_t sh = (r & 3) * 8, m = (size == 1 ? 0xFFu : 0xFFFFu) << sh;
                uint32_t cur = dma_read(r & ~3u);
                if ((r & ~3u) == 0xF4) cur &= ~0xFF000000u;
                v = (cur & ~m) | ((v << sh) & m);
            }
            LOGN(3, "DMA w %03X = %08X", r & ~3u, v);
            dma_write(r & ~3u, v);
            return;
        }
        if (r >= 0x100 && r < 0x130) { timers_write(r & ~3u, v); return; }
        if (r >= 0x800 && r < 0x804) {
            /* the CD-ROM controller has an 8-bit bus: a wider store becomes
             * byte writes to the same port, low byte first */
            for (int i = 0; i < size; i++) cdrom_write(r & 3, (uint8_t)(v >> (i * 8)));
            return;
        }
        if (r == 0x810) { gpu_gp0(v); return; }
        if (r == 0x814) { gpu_gp1(v); return; }
        if (r == 0x820 || r == 0x824) { mdec_write(r, v); return; }
        if (r >= 0xC00 && r < 0x1000) {
            spu_write(r & ~1u, (uint16_t)v);
            if (size == 4) spu_write((r & ~1u) + 2, (uint16_t)(v >> 16));
            return;
        }
        return;
    }
    if (p == 0x1FFE0130) { cache_ctrl = v; mt_cache_ctrl(v); return; }
}
