/* The CDVD drive as the IOP sees it: registers at IOP physical
 * 0x1F402000-0x1F4020FF, N commands (the drive: read, seek, stop, TOC),
 * S commands (the mechanics controller: version, clock, NVM, tray), a data
 * FIFO that IOP DMA channel 3 drains, and the interrupt reason register
 * (IOP INTC bit 2). Contract in ps2_hw.h. Written from public
 * documentation only (ps2tek, the public libcdvd register and command
 * numbers). Time is counted in IOP cycles (36.864 MHz).
 *
 * Registers (offset from 0x1F402000):
 *   04 N command (W) / last N command (R)   05 N parameter (W) / ready (R: 0x40 idle, 0x80 busy)
 *   06 error (R)      07 break (W)          08 interrupt reason (R) / acknowledge (W, 1 clears)
 *   0A drive status   0F disc type          16 S command (W)
 *   17 S parameter (W) / S status (R: 0x80 busy, 0x40 no result left)   18 S result (R) */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "ee.h"
#include "ps2_hw.h"
#include "iop.h"
#include "ps2_state.h"

#define MS 36864                         /* IOP cycles per millisecond */
#define FIFO_SZ (128 * 1024)

/* interrupt reasons (register 08) */
enum { IR_DONE = 1, IR_DATA = 2, IR_ACK = 4, IR_END = 8 };   /* CDVDMAN's handler: bit 0 = command complete (register 05 bit 0 tells if it failed), bit 1 = a sector is ready */
/* drive status (register 0A), as libcdvd's sceCdStatus reports it */
enum { ST_STOP = 0, ST_OPEN = 1, ST_SPIN = 2, ST_READ = 6, ST_PAUSE = 0x0A, ST_SEEK = 0x12, ST_ERR = 0x20 };
enum { PH_IDLE, PH_WORK, PH_READ };
/* pseudo commands that make a phase end in an error */
enum { X_NODISC = 0x100, X_RANGE, X_BADCMD };

static uint8_t g_ncmd, g_nparam[16], g_nparams;
static uint8_t g_sin[16], g_sins, g_sout[32], g_souts, g_sread;
static int g_intr, g_error, g_status, g_phase, g_cmd;
static int g_sbusy;                      /* IOP cycles until the S command is done (status bit 7) */
static uint64_t g_sbusy_t;               /* the IOP clock when g_sbusy was last counted down (not in states: set again on the first use) */
static int g_sbusy_t_ok;
static int g_pend;                       /* the complete interrupt waits for the data to reach the IOP (cycles left before it is raised anyway) */
static int g_wait;                       /* IOP cycles until the current phase step happens */
static uint32_t g_pos;                   /* LSN under the laser */
static uint32_t g_lsn, g_left;           /* next sector to read, sectors still to read */
static int g_ssize, g_dvd_read, g_spin;  /* bytes per sector delivered, 2064-byte DVD form, spindle control byte */
static uint8_t g_fifo[FIFO_SZ];
static int g_fh, g_ft, g_fn;             /* head, tail, bytes */
static uint8_t g_nvm[1024];
static uint8_t g_keystate, g_keyxor, g_dec;

/* S busy counts the IOP clock itself, so it also runs out while an interrupt handler polls it (CDVDMAN's handler sends
 * an S command and waits for bit 7 of register 17 in place; devices are not stepped inside a handler) */
static void sbusy_update(void) {
    uint64_t now = g_iop.cycles;
    if (g_sbusy > 0 && g_sbusy_t_ok) g_sbusy = now - g_sbusy_t >= (uint64_t)g_sbusy ? 0 : g_sbusy - (int)(now - g_sbusy_t);
    g_sbusy_t = now; g_sbusy_t_ok = 1;
}

static uint8_t bcd(int v) { return (uint8_t)((v / 10 << 4) | (v % 10)); }

void cdvd_reset(void) {
    g_ncmd = g_nparams = g_sins = g_souts = g_sread = 0;
    g_intr = g_error = g_pend = g_sbusy = g_wait = g_fh = g_ft = g_fn = 0;
    g_sbusy_t_ok = 0;
    g_phase = PH_IDLE; g_pos = g_lsn = g_left = 0;
    g_status = ps2_disc_is_open() ? ST_SPIN : ST_STOP;
    memset(g_nvm, 0, sizeof g_nvm);
}

static void irq(int reason) { g_intr |= reason; iop_intc_raise(2); }
static void fifo_clear(void) { g_fh = g_ft = g_fn = g_pend = 0; }
static void fifo_put(const uint8_t *p, int n) {
    for (int i = 0; i < n; i++) { g_fifo[g_ft] = p[i]; g_ft = (g_ft + 1) % FIFO_SZ; }
    g_fn += n;
}

/* the disc type register: libcdvd's sceCdGetDiskType values */
/* The disc is already recognised: the console's boot code did that before the game ran. Reporting "detecting" (0x01) for a while after every IOP reboot left the test disc's streaming module asleep in its wait-for-detection loop. */
static int disc_type(void) {
    if (!ps2_disc_is_open()) return 0x00;                   /* no disc */
    return ps2_disc_is_dvd() ? 0x14 : 0x12;                  /* PS2 DVD, PS2 CD */
}

/* ------------------------------------------------------------ timing */
static int sector_cycles(void) {
    /* sectors per second: CD 75 per 1x, DVD 676 per 1x; the drive tops out near 16x CD and 3x DVD */
    int dvd = ps2_disc_is_dvd(), top = dvd ? 2028 : 1200;
    static const int mul[8] = { 0, 0, 1, 2, 4, 12, 12, 12 };      /* spindle byte: 0 max, 1 nominal, 2..5 = 1x 2x 4x 12x */
    int m = mul[g_spin & 7], rate = m ? m * (dvd ? 676 : 75) : top;
    if (rate > top) rate = top;
    return 36864000 / rate;
}
static int seek_cycles(uint32_t lsn) {
    uint32_t total = ps2_disc_sectors() ? ps2_disc_sectors() : 1, d = lsn > g_pos ? lsn - g_pos : g_pos - lsn;
    int ms;
    if (g_phase == PH_IDLE && d == 0) return 2 * MS / 10;                      /* already there */
    ms = ps2_disc_is_dvd() ? 6 + (int)(80ull * d / total) : 10 + (int)(110ull * d / total);
    uint32_t l1 = ps2_disc_layer1_start();
    if (l1 && ((lsn >= l1) != (g_pos >= l1))) ms += 30;                         /* refocus on the other layer */
    if (g_status == ST_STOP) ms += 500;                                         /* spin up */
    return ms * MS;
}

/* ------------------------------------------------------------ N commands */
static void finish(int err) {
    g_phase = PH_IDLE;
    if (err) { g_error = err; g_status = ST_ERR; irq(IR_DONE); return; }
    g_error = 0;
    if (g_fn > 0) g_pend = 100 * MS;                       /* the data goes first: the driver checks it when the interrupt comes */
    else irq(IR_DONE);
}

static void toc_data(void) {
    uint8_t t[2064];
    memset(t, 0, sizeof t);
    uint32_t n = ps2_disc_sectors(), l1 = ps2_disc_layer1_start();
    if (ps2_disc_is_dvd()) {
        /* DVD: a descriptor of 2064 bytes: layer count and type, then the last sector of each layer as a 24-bit PSN (LSN + 0x30000) */
        uint32_t l0 = (l1 ? l1 : n) - 1 + 0x30000, l1e = n - 1 + 0x30000;
        t[0] = l1 ? 0x24 : 0x04; t[1] = 0x02; t[2] = 0xF2; t[4] = 0x86; t[5] = 0x72;
        t[17] = 0x03;                                         /* first PSN 0x030000 */
        t[21] = (uint8_t)(l0 >> 16); t[22] = (uint8_t)(l0 >> 8); t[23] = (uint8_t)l0;
        if (l1) { t[25] = (uint8_t)(l1e >> 16); t[26] = (uint8_t)(l1e >> 8); t[27] = (uint8_t)l1e; }
        fifo_put(t, 2064);
    } else {
        /* CD: one data track; points A0 (first track), A1 (last track), A2 (lead-out) and track 1, 10 bytes each */
        uint32_t f = n + 150, m = f / 4500, s = (f / 75) % 60, fr = f % 75;
        uint8_t *p = t;
        static const uint8_t pts[3] = { 0xA0, 0xA1, 0xA2 };
        for (int i = 0; i < 3; i++, p += 10) {
            p[0] = 0x41; p[2] = pts[i];
            if (i < 2) p[7] = 0x01; else { p[7] = bcd((int)m); p[8] = bcd((int)s); p[9] = bcd((int)fr); }
        }
        p[0] = 0x41; p[2] = 0x01; p[8] = 0x02;                   /* track 1 starts at 00:02:00 */
        fifo_put(t, 1024);
    }
}

static void read_sector(void) {
    uint8_t d[2048], out[2352];
    if (!ps2_disc_read(g_lsn, 1, d)) { finish(0x30); return; }
    if (g_dvd_read) {
        /* 2064 bytes: ID (layer/flags + 24-bit PSN), ID error check, copyright info, data, EDC */
        uint32_t psn = g_lsn + 0x30000;
        uint8_t o[2064];
        memset(o, 0, sizeof o);
        o[0] = ps2_disc_layer1_start() && g_lsn >= ps2_disc_layer1_start() ? 1 : 0;
        o[1] = (uint8_t)(psn >> 16); o[2] = (uint8_t)(psn >> 8); o[3] = (uint8_t)psn;
        memcpy(o + 12, d, 2048);
        fifo_put(o, 2064);
    } else if (g_ssize == 2048) fifo_put(d, 2048);
    else {
        /* CD form 1 with the extras asked for: 2340 = header 4 + subheader 8 + data + EDC/ECC 280, 2328 = the part after the headers */
        int n = 0;
        memset(out, 0, sizeof out);
        if (g_ssize == 2340) {
            uint32_t f = g_lsn + 150;
            out[0] = bcd((int)(f / 4500)); out[1] = bcd((int)(f / 75 % 60)); out[2] = bcd((int)(f % 75)); out[3] = 2;
            out[6] = out[10] = 0x08;
            n = 12;
        }
        memcpy(out + n, d, 2048);
        fifo_put(out, g_ssize);
    }
    g_lsn++; g_pos = g_lsn; g_left--;
    if (!g_left) { g_status = ST_SPIN; finish(0); }
}

static void work_done(void) {
    switch (g_cmd) {
    case 0x01: g_status = ST_SPIN; finish(0); break;                             /* standby */
    case 0x02: g_status = ST_STOP; finish(0); break;                             /* stop */
    case 0x03: g_status = ST_PAUSE; finish(0); break;                            /* pause */
    case 0x04: g_pos = g_lsn; g_status = ST_PAUSE; finish(0); break;             /* seek */
    case 0x09: toc_data(); finish(0); break;
    case 0x06: case 0x08:
        g_pos = g_lsn;
        if (!g_left) { g_status = ST_SPIN; finish(0); break; }
        g_phase = PH_READ; g_status = ST_READ; g_wait = sector_cycles();
        break;
    default: g_status = ST_SPIN; finish(0); break;                               /* nop, read key, CD audio reads (no data here) */
    }
}

static void start_work(int delay) { g_phase = PH_WORK; g_wait = delay; g_error = 0; }
static void start_fail(int pseudo, int delay) { g_phase = PH_WORK; g_wait = delay; g_cmd = pseudo; }

static void ncommand(int cmd) {
    uint8_t *p = g_nparam;
    g_ncmd = (uint8_t)cmd;
    g_cmd = cmd;
    fifo_clear();
    if (g_status == ST_ERR) g_status = ST_SPIN;
    LOGN(2, "cdvd: N command %02X (%d params)", cmd, g_nparams);
    if (!ps2_disc_is_open()) { start_fail(X_NODISC, 5 * MS); g_nparams = 0; return; }
    switch (cmd) {
    case 0x00: case 0x0C: start_work(MS / 5); break;                             /* nop, read key */
    case 0x01: start_work(g_status == ST_STOP ? 500 * MS : MS / 2); break;       /* standby */
    case 0x02: start_work(20 * MS); break;                                       /* stop */
    case 0x03: start_work(2 * MS); break;                                        /* pause */
    case 0x04: case 0x05: case 0x06: case 0x07: case 0x08: case 0x0E:           /* seek, reads */
        g_lsn = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
        g_left = p[4] | p[5] << 8 | p[6] << 16 | (uint32_t)p[7] << 24;
        g_spin = g_nparams > 9 ? p[9] : 0;
        g_dvd_read = cmd == 0x08;
        g_ssize = g_dvd_read ? 2064 : (g_nparams > 10 && p[10] == 1) ? 2328 : (g_nparams > 10 && p[10] == 2) ? 2340 : 2048;
        LOGN(1, "cdvd: %s lsn %u count %u spin %d", cmd == 4 ? "seek" : g_dvd_read ? "read DVD" : "read CD", g_lsn, g_left, g_spin);
        if (cmd == 0x04) g_left = 0;
        if (g_lsn >= ps2_disc_sectors() || g_left > ps2_disc_sectors() - g_lsn) { start_fail(X_RANGE, 5 * MS); break; }
        g_status = ST_SEEK;
        start_work(seek_cycles(g_lsn));
        break;
    case 0x09: start_work(60 * MS); break;                                       /* get TOC */
    default:
        LOG("cdvd: unknown N command %02X", cmd);
        start_fail(X_BADCMD, MS);
        break;
    }
    g_nparams = 0;
}

void cdvd_run(int cyc) {
    sbusy_update();
    if (g_pend > 0 && (g_pend -= cyc) <= 0) { g_pend = 0; irq(IR_DONE); }    /* nobody took the data: finish anyway */
    while (g_phase != PH_IDLE) {
        if (cyc < g_wait) { g_wait -= cyc; return; }
        cyc -= g_wait; g_wait = 0;
        if (g_phase == PH_WORK) {
            if (g_cmd >= X_NODISC) finish(g_cmd == X_NODISC ? 0x12 : g_cmd == X_RANGE ? 0x30 : 0x10);   /* no disc, past the end, bad command */
            else work_done();
        } else {                                      /* PH_READ: one sector per sector time, held up by a full FIFO */
            if (FIFO_SZ - g_fn < 2064) return;
            g_wait = sector_cycles();
            read_sector();
        }
    }
}

/* ------------------------------------------------------------ S commands */
static void scommand(int cmd) {
    uint8_t r[32];
    int n = 1;
    memset(r, 0, sizeof r);
    switch (cmd) {
    case 0x03: r[0] = 3; r[1] = 6; r[2] = 2; n = 4; break;               /* mechacon version 3.6.2, then status 0 */
    case 0x06: n = 2; break;                                             /* tray request (open/close/detect): no change */
    case 0x08: {                                                         /* read the clock: status, s, m, h, pad, day, month, year (BCD) */
        time_t t = time(NULL);
        struct tm *tm = localtime(&t);
        if (tm) { r[1] = bcd(tm->tm_sec); r[2] = bcd(tm->tm_min); r[3] = bcd(tm->tm_hour); r[5] = bcd(tm->tm_mday); r[6] = bcd(tm->tm_mon + 1); r[7] = bcd(tm->tm_year % 100); }
        n = 8;
        break;
    }
    case 0x09: break;                                                    /* write the clock: ignored */
    case 0x0A: {                                                         /* read NVM word (address in two parameters, 16-bit result) */
        int a = (g_sin[0] << 8 | g_sin[1]) & 0x1FF;
        r[1] = g_nvm[a * 2]; r[2] = g_nvm[a * 2 + 1]; n = 3;
        break;
    }
    case 0x0B: { int a = (g_sin[0] << 8 | g_sin[1]) & 0x1FF; g_nvm[a * 2] = g_sin[2]; g_nvm[a * 2 + 1] = g_sin[3]; break; }
    case 0x0C: case 0x0F: case 0x13: case 0x15: case 0x1B: break;        /* media mode, power off, write i.Link ID, forbid DVD player, cancel power-off: status 0 */
    case 0x12: { static const uint8_t id[9] = { 0, 0x00, 0x08, 0x1F, 0x00, 0x00, 0x12, 0x34, 0x56 }; memcpy(r, id, 9); n = 9; break; }   /* i.Link ID */
    case 0x17: memcpy(r + 1, "SCPH-700", 8); n = 9; break;              /* model name */
    case 0x40: case 0x42: case 0x43: break;                              /* open, write, close the config block */
    case 0x41: n = 16; break;                                            /* read the config block: zeros (defaults) */
    case 0x80: break;                                                    /* subcommand family (card/security): status 0 */
    default: { static uint8_t warned[256]; if (!warned[cmd]) { warned[cmd] = 1; LOG("cdvd: unknown S command %02X (%d params)", cmd, g_sins); } break; }
    }
    memcpy(g_sout, r, n); g_souts = (uint8_t)n; g_sread = 0;
    g_sins = 0;
    g_sbusy = 300; g_sbusy_t = g_iop.cycles; g_sbusy_t_ok = 1;
}

/* ------------------------------------------------------------ registers */
uint8_t cdvd_io_rd(uint32_t a) {
    switch (a & 0xFF) {
    case 0x04: return g_ncmd;
    case 0x05: return (uint8_t)((g_phase == PH_IDLE ? 0x40 : 0x80) | (g_error ? 1 : 0));   /* bit 0: the last command failed */
    case 0x06: return (uint8_t)g_error;
    case 0x07: return g_phase == PH_IDLE ? 0 : 1;
    case 0x08: return (uint8_t)g_intr;
    case 0x0A: return (uint8_t)(ps2_disc_is_open() ? g_status : ST_OPEN);
    case 0x0F: return (uint8_t)disc_type();
    case 0x17: sbusy_update(); return (uint8_t)((g_sbusy > 0 ? 0x80 : 0) | (g_sread >= g_souts ? 0x40 : 0));
    case 0x18: return g_sread < g_souts ? g_sout[g_sread++] : 0;
    case 0x38: return g_keystate;
    case 0x39: return g_keyxor;
    case 0x3A: return g_dec;
    }
    return 0;
}

void cdvd_io_wr(uint32_t a, uint8_t v) {
    switch (a & 0xFF) {
    case 0x04: ncommand(v); break;
    case 0x05: if (g_nparams < sizeof g_nparam) g_nparam[g_nparams++] = v; break;
    case 0x07:                                                         /* break: stop what the drive is doing */
        if (g_phase != PH_IDLE) { g_phase = PH_IDLE; g_left = 0; fifo_clear(); g_status = ST_PAUSE; irq(IR_DONE); }
        break;
    case 0x08: g_intr &= ~v; break;
    case 0x16: scommand(v); break;
    case 0x17: if (g_sins < sizeof g_sin) g_sin[g_sins++] = v; break;
    case 0x38: g_keystate = v; break;
    case 0x39: g_keyxor = v; break;
    case 0x3A: g_dec = v; break;
    }
}

int cdvd_dma_read(uint8_t *out, uint32_t bytes) {
    int n = g_fn < (int)bytes ? g_fn : (int)bytes;
    for (int i = 0; i < n; i++) { out[i] = g_fifo[g_fh]; g_fh = (g_fh + 1) % FIFO_SZ; }
    g_fn -= n;
    if (g_pend > 0 && !g_fn) { g_pend = 0; irq(IR_DONE); }
    return n;
}

/* save states: the command state, the laser position, the read in progress and its FIFO, NVM (the disc data
 * itself is not part of a state) */
void cdvd_state(StIO *s) {
    ST(s, g_ncmd); ST(s, g_nparam); ST(s, g_nparams); ST(s, g_sin); ST(s, g_sins); ST(s, g_sout); ST(s, g_souts); ST(s, g_sread);
    ST(s, g_intr); ST(s, g_error); ST(s, g_status); ST(s, g_phase); ST(s, g_cmd); ST(s, g_sbusy); ST(s, g_pend); ST(s, g_wait);
    ST(s, g_pos); ST(s, g_lsn); ST(s, g_left); ST(s, g_ssize); ST(s, g_dvd_read); ST(s, g_spin);
    ST(s, g_fifo); ST(s, g_fh); ST(s, g_ft); ST(s, g_fn); ST(s, g_nvm); ST(s, g_keystate); ST(s, g_keyxor); ST(s, g_dec);
    if (st_loading(s)) g_sbusy_t_ok = 0;
}
