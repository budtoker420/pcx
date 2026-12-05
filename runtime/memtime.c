/* Memory access timing (wait states). Off by default: pcx.ini [timing]
 * memory = 1, --timing-memory or PSX_TIMING_MEMORY=1 turn it on.
 *
 * Without it every load and store costs the one cycle of its instruction.
 * With it a load stalls the CPU for the access time of the region it reads,
 * and a store goes through the 4-entry write queue: it costs one cycle
 * unless the queue is full, and then waits for the oldest entry.
 *
 * Sources: psx-spx (Memory Control 1F801000h-1F801020h, DRAM_CTRL
 * 1F801060h, cache control FFFE0130h) and the access times a real console
 * measured in ps1-tests cpu/access-time (load instruction included):
 *
 *   RAM 5, scratchpad 1, I/O ports 3 (any width), cache control 1,
 *   BIOS ROM and expansion 1: 7 / 13 / 25 (8 / 16 / 32 bits),
 *   expansion 2: 11 / 26 / 56, expansion 3: 6 / 6 / 10,
 *   CD-ROM: 8 / 14 / 26, SPU: 18 / 18 / 39.
 *
 * The devices on the expansion bus (expansion 1-3, BIOS ROM, SPU, CD-ROM)
 * take their times from the delay/size registers the program set, with the
 * psx-spx formula for the first and the following bus cycles of an access.
 * A 32-bit access to an 8-bit device is four bus cycles, to a 16-bit
 * device two; LWL/LWR/SWL/SWR move only the bytes they need. Two changes
 * fit the console's results: the recovery period (COM0) follows each bus
 * cycle, so it counts in full inside one access but the next access waits
 * only for what is left of it, and the strobe delay (COM3) adds to the
 * first bus cycle. With the boot values PCX prints all of the figures above
 * in that test except expansion 2 (12 / 27 / 57) and the SPU's "32-bit"
 * load, an unaligned LWL/LWR pair (40): the test's loop leaves 4 cycles
 * between loads, one too few to hide the 5-cycle recovery period, which
 * the console seems to hide.
 *
 * Not documented, so estimated: a queued store keeps the bus for as long as
 * a load from the same region stalls the CPU. Loads do not wait for the
 * write queue (cache control RDPRI, read priority), except on the
 * expansion bus, where reads and writes take turns with their recovery
 * periods. Instruction fetches from the cache cost nothing extra; fetches
 * from uncached code (KSEG1, or with the instruction cache off) cost a
 * 32-bit load from the region. Cache misses are not modelled. */
#include "psx.h"

int g_timing_mem;
int g_mt_uncached;               /* instruction cache disabled (cache control bit 11 clear) */

enum { D_EXP1, D_EXP3, D_BIOS, D_SPU, D_CD, D_EXP2, D_COUNT };
/* total cycles of a load of 1-4 bytes (instruction included) and the bus
 * time of a queued store, per device on the expansion bus */
static uint8_t dev_rd[D_COUNT][5], dev_wr[D_COUNT][5], dev_rec[D_COUNT];
#define RAM_LOAD 5
#define IO_LOAD 3                /* internal I/O ports */

static uint64_t wq_end[4];       /* when each write-queue entry has left for the bus */
static unsigned wq_i;
static uint64_t wq_last;         /* when the bus finishes the newest queued store */
static uint64_t ext_free;        /* expansion bus: end of the last recovery period */

/* Total cycles of one access of `bytes` to a device with delay/size value
 * `cfg` and COM_DELAY `com` (psx-spx, see above). */
static unsigned access_time(uint32_t cfg, uint32_t com, int write, int bytes) {
    unsigned delay = write ? (cfg & 15) : ((cfg >> 4) & 15);
    unsigned com0 = com & 15, com2 = (com >> 8) & 15, com3 = (com >> 12) & 15, min = 0;
    unsigned first = 0, seq = 0;
    if (cfg & 0x100) seq += com0;                       /* recovery: between bus cycles */
    if (cfg & 0x400) { first += com2; seq += com2; }    /* floating */
    if (cfg & 0x800) { first += com3; min = com3; }     /* pre-strobe */
    if (first < 6) first++;
    first += delay + 2;
    seq += delay + 2;
    if (first < min + 6) first = min + 6;
    if (seq < min + 2) seq = min + 2;
    int width = (cfg & 0x1000) ? 2 : 1;                 /* data bus 8 or 16 bits */
    int n = (bytes + width - 1) / width;
    return first + (unsigned)(n - 1) * seq;
}

/* mem.c: the memory control registers 1F801000h-1F80103Fh changed */
void mt_ctrl_changed(const uint32_t *memctrl) {
    static const int reg[D_COUNT] = { 2, 3, 4, 5, 6, 7 };   /* 1F801008h ... 1F80101Ch */
    uint32_t com = memctrl[8];                              /* 1F801020h */
    for (int d = 0; d < D_COUNT; d++) {
        uint32_t cfg = memctrl[reg[d]];
        for (int b = 1; b <= 4; b++) {
            dev_rd[d][b] = (uint8_t)access_time(cfg, com, 0, b);
            dev_wr[d][b] = (uint8_t)(access_time(cfg, com, 1, b) - 1);
        }
        dev_rec[d] = (uint8_t)((cfg & 0x100) ? (com & 15) : 0);
    }
}

/* mem.c: cache control FFFE0130h written */
void mt_cache_ctrl(uint32_t v) { g_mt_uncached = !(v & 0x800); }

/* Which device on the expansion bus physical address p belongs to: 0-5,
 * -1 for RAM, -2 for the internal I/O ports, -3 for the on-chip scratchpad
 * and cache control (no bus), -4 for unmapped addresses. */
static int region(uint32_t p) {
    if (p < 0x800000) return -1;
    if ((p & 0xFFFFFC00) == 0x1F800000 || p == 0x1FFE0130) return -3;
    if (p >= 0x1F801000 && p < 0x1F802000) {
        if (p >= 0x1F801C00) return D_SPU;
        if (p >= 0x1F801800 && p < 0x1F801810) return D_CD;
        return -2;
    }
    if (p >= 0x1F000000 && p < 0x1F800000) return D_EXP1;
    if (p >= 0x1F802000 && p < 0x1F804000) return D_EXP2;
    if (p >= 0x1FA00000 && p < 0x1FC00000) return D_EXP3;
    if (p >= 0x1FC00000 && p < 0x1FC80000) return D_BIOS;
    return -4;
}

/* A load of `bytes` from physical address p: the CPU waits until the data
 * is there. Its own cycle is already counted (it starts the access). */
static void load(CPU *c, uint32_t p, int bytes) {
    int d = region(p);
    if (d >= 0) {
        uint64_t start = c->cyc - 1;
        if (ext_free > start) start = ext_free;
        c->cyc = start + dev_rd[d][bytes];
        ext_free = c->cyc + dev_rec[d];
    } else if (d == -1) c->cyc += RAM_LOAD - 1;
    else if (d == -2) c->cyc += IO_LOAD - 1;
}

void mt_load(CPU *c, uint32_t a, int bytes) {
    uint32_t p = a & 0x1FFFFFFF;
    if (p < 0x800000) { c->cyc += RAM_LOAD - 1; return; }
    load(c, p, bytes);
}

void mt_fetch(CPU *c, uint32_t pc) { load(c, pc & 0x1FFFFFFF, 4); }

void mt_store(CPU *c, uint32_t a, int bytes) {
    uint32_t p = a & 0x1FFFFFFF;
    int d = region(p);
    if (d == -3 || d == -4 || (d == -1 && g_cache_isolated)) return;   /* no bus access */
    unsigned t = d >= 0 ? dev_wr[d][bytes] : d == -1 ? RAM_LOAD - 1 : IO_LOAD - 1;
    uint64_t now = c->cyc, *slot = &wq_end[wq_i++ & 3];
    if (*slot > now) c->cyc = now = *slot;              /* queue full: wait for the oldest store */
    uint64_t start = wq_last > now ? wq_last : now;
    if (d >= 0 && ext_free > start) start = ext_free;
    wq_last = *slot = start + t;
    if (d >= 0) ext_free = wq_last + dev_rec[d];
}
