/* Memory access timing (wait states). On by default: pcx.ini [timing]
 * memory = 0 or PSX_TIMING_MEMORY=0 turn it off. The instruction cache
 * ([timing] cpu) is at the end of this file.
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
 * periods. Fetches from uncached code (KSEG1, or with the instruction cache
 * off) cost a 32-bit load from the region. Cached fetches are the
 * instruction cache's ([timing] cpu, below).
 *
 * Write queue rules from psx-spx (Memory Map, write queue): a load from an
 * address that still has a store in the queue waits until the queue is
 * empty, and any KSEG1 access waits for it too (a KSEG1 store does not go
 * through the queue). After such a wait a RAM load takes 3 cycles more
 * than its 5: fitted to ps1-tests dma/chain-looping, whose work loop
 * (lw, nop, addu, addiu, sw, bne, nop on one RAM word) takes 16 cycles a
 * pass on the console. Not documented; DRAM_CTRL bit 7 (an idle cycle
 * between RAM accesses) and the DRAM precharge after a write fit it. */
#include "psx.h"

int g_timing_mem;
int g_timing_cpu;
int g_mt_uncached;               /* instruction cache disabled (cache control bit 11 clear) */

enum { D_EXP1, D_EXP3, D_BIOS, D_SPU, D_CD, D_EXP2, D_COUNT };
/* total cycles of a load of 1-4 bytes (instruction included) and the bus
 * time of a queued store, per device on the expansion bus */
static uint8_t dev_rd[D_COUNT][5], dev_wr[D_COUNT][5], dev_rec[D_COUNT];
#define RAM_LOAD 5
#define IO_LOAD 3                /* internal I/O ports */

#define RAW_RECOVERY 3            /* see above: fitted to dma/chain-looping */

static uint64_t wq_end[4];       /* when each write-queue entry has left for the bus */
static uint32_t wq_addr[4];      /* its physical word address */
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

static int ic_two_words;         /* cache control IBLKSZ = 0: a miss at word 0 fills two words */

/* mem.c: cache control FFFE0130h written */
void mt_cache_ctrl(uint32_t v) { g_mt_uncached = !(v & 0x800); ic_two_words = !(v & 0x300); }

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

/* A load that has to wait for the write queue to empty (see above): its
 * first cycle is the one after the last queued store. 1 if it waited. */
static int wait_queue(CPU *c, uint32_t a) {
    uint64_t start = c->cyc - 1;
    if (wq_last <= start) return 0;                     /* the queue is empty */
    if ((a >> 29) != 5) {                               /* not KSEG1: only for its own address */
        uint32_t w = a & 0x1FFFFFFC;
        int i = 0;
        for (; i < 4; i++) if (wq_end[i] > start && wq_addr[i] == w) break;
        if (i == 4) return 0;
    }
    c->cyc = wq_last + 1;
    return 1;
}

void mt_load(CPU *c, uint32_t a, int bytes) {
    uint32_t p = a & 0x1FFFFFFF;
    int waited = wait_queue(c, a);
    if (p < 0x800000) { c->cyc += RAM_LOAD - 1 + (waited ? RAW_RECOVERY : 0); return; }
    load(c, p, bytes);
}

void mt_fetch(CPU *c, uint32_t pc) {
    if ((pc >> 29) == 5 && wq_last > c->cyc) c->cyc = wq_last;   /* KSEG1 */
    load(c, pc & 0x1FFFFFFF, 4);
}

void mt_store(CPU *c, uint32_t a, int bytes) {
    uint32_t p = a & 0x1FFFFFFF;
    int d = region(p);
    if (d == -3 || d == -4 || (d == -1 && g_cache_isolated)) return;   /* no bus access */
    unsigned t = d >= 0 ? dev_wr[d][bytes] : d == -1 ? RAM_LOAD - 1 : IO_LOAD - 1;
    uint64_t now = c->cyc;
    if ((a >> 29) == 5) {                               /* KSEG1: past the queue, the CPU waits */
        uint64_t start = wq_last > now ? wq_last : now;
        if (d >= 0 && ext_free > start) start = ext_free;
        c->cyc = wq_last = start + t;
        if (d >= 0) ext_free = wq_last + dev_rec[d];
        return;
    }
    unsigned i = wq_i++ & 3;
    uint64_t *slot = &wq_end[i];
    if (*slot > now) c->cyc = now = *slot;              /* queue full: wait for the oldest store */
    uint64_t start = wq_last > now ? wq_last : now;
    if (d >= 0 && ext_free > start) start = ext_free;
    wq_last = *slot = start + t;
    wq_addr[i] = p & ~3u;
    if (d >= 0) ext_free = wq_last + dev_rec[d];
}

/* ------------------------------------------------------ instruction cache
 * [timing] cpu = 1 (the default), PSX_TIMING_CPU or --timing-cpu.
 *
 * The R3000A's instruction cache (psx-spx, Memory Map, i-Cache): 4 KB,
 * direct-mapped, 256 lines of 4 words, line index from address bits 4-11,
 * a tag of the physical address bits 12-31 and a valid bit per word. It
 * serves cached code (KUSEG and KSEG0) while cache control bit 11 is set;
 * KSEG1 bypasses it. A miss fills the line from the missed word to its
 * end, no wrapping (with IBLKSZ = 0 a miss at word 0 fills words 0-1); a
 * miss on a line whose tag matches but whose word is not valid fills all
 * four words. A hit costs nothing beyond the instruction's cycle.
 *
 * The cost of a refill is not documented. The first word stalls the CPU
 * as long as a RAM load (4 cycles), and each further word 3 cycles, so a
 * whole line costs 13. Fitted to ps1-tests dma/chain-looping: its first
 * measurement runs three lines of code for the first time inside the
 * measured window, and the console prints 16040 ticks (PCX 16008 without
 * the misses; any 12-14 cycles per line gives 16040). The split between
 * the first and the further words is assumed. The console's later
 * measurements (16032) also pay for misses, after code run between them
 * (printf) evicted lines; in PCX the BIOS runs no code of its own, so
 * those lines stay in the cache (16008).
 *
 * Only the timing is modelled. The interpreter always runs the code that is
 * in RAM, so a program that rewrites code and forgets to flush the cache
 * runs the new code, where the console might still run the old one.
 * Leaving cache isolation (SR bit 16) and the BIOS FlushCache invalidate
 * the whole cache; on the console the program's isolated stores pick the
 * lines, but programs isolate the cache only to flush it. */
#define IC_FIRST (RAM_LOAD - 1)   /* stall for the first word of a refill, as a RAM load */
#define IC_NEXT 3                 /* each further word: fitted, see above */

uint32_t g_ic_tag[256];           /* physical address bits 12-31 */
uint8_t g_ic_valid[256];          /* bit n: word n of the line holds code */

void mt_icache_flush(void) { memset(g_ic_valid, 0, sizeof g_ic_valid); }

/* A fetch from cached code at pc (cpu.c checks for a whole valid line
 * first). Charges a miss and returns the address
 * where the next check is due: the first word after pc that is not in the
 * cache, at most the start of the next line. */
uint32_t mt_ifetch(CPU *c, uint32_t pc) {
    uint32_t p = pc & 0x1FFFFFFF;
    if (p >= 0x800000) return 1;                        /* code in I/O: not modelled, no more checks */
    unsigned line = (p >> 4) & 255, w = (p >> 2) & 3;
    uint32_t tag = p >> 12;
    unsigned v = g_ic_valid[line];
    if (g_ic_tag[line] != tag || !((v >> w) & 1)) {
        unsigned fill;
        if (g_ic_tag[line] == tag) fill = 15;                       /* tag hit, word not valid */
        else fill = (w == 0 && ic_two_words) ? 3 : (15u << w) & 15;
        g_ic_tag[line] = tag;
        g_ic_valid[line] = (uint8_t)(v = fill);
        unsigned n = 0;
        for (unsigned b = fill; b; b >>= 1) n += b & 1;
        c->cyc += IC_FIRST + (n - 1) * IC_NEXT;
    }
    while (w < 4 && ((v >> w) & 1)) w++;
    return (pc & ~15u) + w * 4;
}
