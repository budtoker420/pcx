/* SIO2: the IOP's serial port for controllers and memory cards, and the
 * DualShock 2 behind it. The disc's SIO2MAN, PADMAN and MCMAN drive it:
 * they fill SEND3 (one word per command: port, transmit and receive byte
 * counts), the port settings, push the transmit bytes (by FIFO_OUT writes or
 * DMA channel 11), set CTRL bit 0 and wait for the interrupt; the answers
 * come back through FIFO_IN (reads or DMA channel 12) with RECV1-3 as the
 * status. The first transmitted byte names the device: 01h a controller,
 * 81h a memory card (memcard.c).
 *
 * Sources: ps2tek (SIO2 registers and the pad protocol, public), the public
 * ps2sdk headers and library sources for the pad command numbers and the
 * pad id bytes. No emulator source was used.
 *
 * Approximations: a transfer takes time in proportion to the bytes sent
 * (about 33 us each); RECV1 accumulates the failed commands of a batch; the multitap
 * is not modelled (ports 0 and 1 only). The controller in port 1 is the
 * host's keyboard and XInput pad 1, port 2 is XInput pad 2 when connected.
 * Without a gamepad the arrow keys also move the left stick, so a game that
 * needs the analog stick can be played from the keyboard. */
#include <windows.h>
#include <xinput.h>
#include "iop.h"
#include "ps2_state.h"

void iop_intc_raise(int bit);
int sio_pad2_poll(PadState *p);   /* sio.c: XInput user 2, 1 if connected */

#define IRQ_SIO2 17
#define FIFO_SIZE 0x4000

static uint32_t g_send3[16], g_port1[4], g_port2[4], g_ctrl, g_recv1, g_recv2, g_recv3, g_stat78;
static uint8_t g_tx[FIFO_SIZE], g_rx[FIFO_SIZE];
static int g_txn, g_txr, g_rxn, g_rxr;
static int g_txblk, g_rxblk;   /* DMA 11/12 in blocks (one block per command): the block size in bytes, 0 = plain bytes */
static int g_txblkn, g_rxblkn; /* and how many blocks the transfer has */
static int g_busy, g_cmd;
static int64_t g_wait, g_cost;   /* g_cost: IOP cycles the last command took */

/* ---- the host's controllers */
typedef DWORD(WINAPI *XGetFn)(DWORD, XINPUT_STATE *);
typedef DWORD(WINAPI *XSetFn)(DWORD, XINPUT_VIBRATION *);
static XSetFn g_xset;
static void xinput_load(void) {
    static int done;
    if (done) return;
    done = 1;
    HMODULE m = LoadLibraryA("xinput1_4.dll");
    if (!m) m = LoadLibraryA("xinput9_1_0.dll");
    if (m) g_xset = (XSetFn)GetProcAddress(m, "XInputSetState");
}

typedef struct Pad {
    int config, analog, locked;       /* config mode (2 = entering, -1 = leaving), analog mode, mode locked by the game */
    uint32_t native;                  /* 4Fh: which of the 18 analog values the game asked for */
    uint8_t attr[12];                 /* 40h: the button attributes, default 02h */
    uint8_t vib[6];                   /* 4Dh: motor mapping, 00h small, 01h large, FFh none */
    uint8_t motor_s, motor_l;
    int rumbling;
} Pad;
static Pad g_pad[2];

static void rumble(int n) {
    Pad *p = &g_pad[n];
    int want = p->motor_s || p->motor_l;
    if (!want && !p->rumbling) return;
    xinput_load();
    if (!g_xset) return;
    XINPUT_VIBRATION v;
    v.wLeftMotorSpeed = (WORD)(p->motor_l * 257);
    v.wRightMotorSpeed = p->motor_s ? 0xFFFF : 0;
    g_xset((DWORD)n, &v);
    p->rumbling = want;
}

static void pad_reset(void) {
    memset(g_pad, 0, sizeof g_pad);
    for (int i = 0; i < 2; i++) { memset(g_pad[i].vib, 0xFF, 6); memset(g_pad[i].attr, 2, 12); }
}

/* the host pad, button bit set = pressed (PS1 order: select l3 r3 start up right down left l2 r2 l1 r1 tri circle cross square) */
static int pad_state(int n, uint16_t *pressed, uint8_t *lx, uint8_t *ly, uint8_t *rx, uint8_t *ry) {
    PadState ps;
    memset(&ps, 0, sizeof ps);
    ps.buttons = 0xFFFF;
    if (n == 0) host_poll(&ps);
    else if (!sio_pad2_poll(&ps)) return 0;
    *pressed = (uint16_t)~ps.buttons;
    *lx = ps.lx; *ly = ps.ly; *rx = ps.rx; *ry = ps.ry;
    if (!ps.analog) {   /* no gamepad: the stick follows the arrow keys */
        *lx = *ly = *rx = *ry = 0x80;
        if (*pressed & (1u << 7)) *lx = 0x00;
        if (*pressed & (1u << 5)) *lx = 0xFF;
        if (*pressed & (1u << 4)) *ly = 0x00;
        if (*pressed & (1u << 6)) *ly = 0xFF;
    }
    return 1;
}

/* the poll answer: id byte, 5Ah, then the buttons, sticks and (DualShock 2) pressures. Returns its length */
static int pad_poll(int n, int config, uint8_t *r) {
    uint16_t pr; uint8_t lx, ly, rx, ry;
    pad_state(n, &pr, &lx, &ly, &rx, &ry);
    Pad *p = &g_pad[n];
    int pressure = (p->native & 0xFC0) != 0;
    int analog = p->analog || p->native;
    r[0] = 0xFF; r[2] = 0x5A;
    r[3] = (uint8_t)~pr; r[4] = (uint8_t)(~pr >> 8);
    r[1] = config ? 0xF3 : (analog ? (pressure ? 0x79 : 0x73) : 0x41);
    int len = (analog || config) ? 9 : 5;   /* 5 digital, 9 analog or config, 21 with the DualShock 2 pressures */
    r[5] = rx; r[6] = ry; r[7] = lx; r[8] = ly;
    if (analog && pressure && !config) {   /* config mode answers are always 9 bytes (psx-spx) */
        static const int bit[12] = { 5, 7, 4, 6, 12, 13, 14, 15, 10, 11, 8, 9 };   /* right left up down triangle circle cross square l1 r1 l2 r2 */
        for (int i = 0; i < 12; i++) r[9 + i] = (pr >> bit[i]) & 1 ? 0xFF : 0;
        len = 21;
    }
    return len;
}

/* one controller command: tx = the bytes sent (tx[0] = 01h, tx[1] = the command), rx = the answer */
static int pad_xfer(int port, const uint8_t *tx, int txn, uint8_t *rx, int rxn) {
    uint8_t r[24];
    memset(r, 0, sizeof r);
    int n = port & 1, cmd = txn > 1 ? tx[1] : 0x42, len = 9, finish = 0;
    Pad *p = &g_pad[n];
    uint16_t pr; uint8_t a, b, c, d;
    if (!pad_state(n, &pr, &a, &b, &c, &d)) { memset(rx, 0xFF, (size_t)rxn); return 0; }
    if (p->config) {
        r[0] = 0xFF; r[1] = 0xF3; r[2] = 0x5A;
        switch (cmd) {
        case 0x42: len = pad_poll(n, 1, r); break;
        case 0x41: {   /* the last byte is 5Ah: the disc's PADMAN stops its setup when it is 00h (psx-spx lists 00h) */
             static const uint8_t d6[6] = { 0xFF, 0xFF, 0x03, 0x00, 0x00, 0x5A }; memcpy(r + 3, d6, 6); break; }
        case 0x43: if (txn > 3) finish = tx[3] ? 2 : 3; break;
        case 0x44: if (txn > 3 && !p->locked) p->analog = tx[3] & 1; if (txn > 4) p->locked = tx[4] == 3; break;
        case 0x45: { uint8_t d6[6] = { 0x03, 0x02, (uint8_t)p->analog, 0x02, 0x01, 0x00 }; memcpy(r + 3, d6, 6); break; }
        case 0x46: { uint8_t d6[6] = { 0, 0, 1, 2, 0, 0x0A }; if (txn > 3 && tx[3] == 1) { d6[3] = 1; d6[4] = 1; d6[5] = 0x14; } memcpy(r + 3, d6, 6); break; }
        case 0x47: { static const uint8_t d6[6] = { 0, 0, 2, 0, 1, 0 }; memcpy(r + 3, d6, 6); break; }
        case 0x48: r[7] = (txn > 3 && tx[3] <= 1) ? 1 : 0; break;
        case 0x40: if (txn > 4) { uint8_t i = tx[3]; if (i > 0x0B) r[5] = 0xFF; else { r[5] = p->attr[i]; if (tx[4] <= 3) p->attr[i] = tx[4]; } } break;   /* the reply carries the old value */
        case 0x4C: { uint8_t d6[6] = { 0, 0, 0, 0, 0, 0 }; if (txn > 3) d6[3] = tx[3] == 0 ? 4 : tx[3] == 1 ? 7 : 0; memcpy(r + 3, d6, 6); break; }
        case 0x4D: memcpy(r + 3, p->vib, 6); for (int i = 0; i < 6 && 3 + i < txn; i++) p->vib[i] = tx[3 + i]; break;
        case 0x4F:   /* a 48-bit enable mask; it is ignored when bits 18-39 are set */
            if (txn > 8 && !(tx[5] & 0xFC) && !tx[6] && !tx[7] && !tx[8]) p->native = tx[3] | (uint32_t)tx[4] << 8 | (uint32_t)tx[5] << 16;
            break;
        }
        if (cmd == 0x43 && finish == 3) p->config = -1;
    } else {
        len = pad_poll(n, 0, r);
        if (cmd == 0x43) { if (txn > 3 && tx[3]) p->config = 2; }
        else if (cmd != 0x42) { r[1] = 0xF3; memset(r + 3, 0, 6); len = 9; }
        if (cmd == 0x42 || cmd == 0x43) {
            if (cmd == 0x42) {
                int ms = 0, ml = 0;
                for (int i = 0; i < 6 && 3 + i < txn; i++) {
                    if (p->vib[i] == 0x00) ms = tx[3 + i] & 1;
                    else if (p->vib[i] == 0x01) ml = tx[3 + i];
                }
                p->motor_s = (uint8_t)ms; p->motor_l = (uint8_t)ml;
                rumble(n);
            }
        }
    }
    if (p->config == 2) p->config = 1;
    else if (p->config == -1) p->config = 0;
    for (int i = 0; i < rxn; i++) rx[i] = i < len && i < 24 ? r[i] : 0xFF;
    return 1;
}

/* ---- the engine */
void sio2_reset(void) {
    memset(g_send3, 0, sizeof g_send3); memset(g_port1, 0, sizeof g_port1); memset(g_port2, 0, sizeof g_port2);
    g_ctrl = 0; g_recv1 = 0x1100; g_recv2 = 0xF; g_recv3 = 0; g_stat78 = 0;
    g_txn = g_txr = g_rxn = g_rxr = 0; g_busy = 0; g_cmd = 0; g_wait = 0;
    pad_reset();
    mc_reset();
}

static int tx_avail(void) { return g_txn - g_txr; }
static void rx_push(const uint8_t *p, int n) {
    if (g_rxr == g_rxn) g_rxr = g_rxn = 0;
    for (int i = 0; i < n && g_rxn < FIFO_SIZE; i++) g_rx[g_rxn++] = p[i];
}

/* how long a command takes, in IOP cycles (36.864 MHz). The port's bit clock is 48 MHz divided by its baud divider
 * (public ps2sdk: mx4sio_bd gives 2 = 24 MHz and 78h = 400 kHz; C0h is the controllers' 250 kHz of psx-spx):
 * PCTRL0 bits 16-23, or bits 24-31 when SEND3 bit 30 picks the second divider (sio2regs.h). MCMAN sets divider 2 on
 * the card ports. A byte is 8 clocks plus the inter-byte period of PCTRL1 bits 16-23
 * (assumed to count the same clocks). The link is full duplex, every clock moves a bit each way, so a command lasts as
 * long as its longer direction. The card's ACK delay and its flash busy time are not modelled (assumed small).
 * The pad ports keep their earlier cost for now (both directions counted, C0h = 1200 cycles a byte): the formula
 * below makes PADMAN's polls about a third shorter, which moves the test disc's intro animation by a few frames, so
 * that change is left for its own round */
static int64_t cmd_cycles(uint32_t s, int port, int txn, int rxn) {
    if (port < 2) { int d = (int)(g_port1[port] >> 16 & 0xFF), per = d ? d * 1200 / 0xC0 : 1200; if (per < 300) per = 300; return (int64_t)(txn + rxn) * per; }
    uint32_t div = (s >> 30 & 1) ? g_port1[port] >> 24 : g_port1[port] >> 16 & 0xFF, gap = g_port2[port] >> 16 & 0xFF;
    if (!div) div = 0xC0;   /* a port nobody set up: the controllers' rate (assumed) */
    int64_t n = txn > rxn ? txn : rxn;
    return (n * (8 + gap) * div * 96 + 124) / 125;   /* 36.864 / 48 = 96 / 125 */
}

/* run the next command in SEND3 if all its bytes are here; returns its length in bytes, 0 if it has to wait, -1 when none is left */
static int run_command(void) {
    if (g_cmd >= 16 || !g_send3[g_cmd]) return -1;
    uint32_t s = g_send3[g_cmd];
    int port = (int)(s & 3), txn = (int)((s >> 8) & 0x1FF), rxn = (int)((s >> 18) & 0x1FF);
    if (tx_avail() < txn) return 0;
    uint8_t tx[0x200], rx[0x200];
    memcpy(tx, g_tx + g_txr, (size_t)txn);
    int ncmd = 0;
    while (ncmd < 16 && g_send3[ncmd]) ncmd++;
    int txblk = g_txblkn >= ncmd ? g_txblk : 0, rxblk = g_rxblkn >= ncmd ? g_rxblk : 0;   /* blocks only when there is one per command */
    g_txr = txblk && txblk >= txn ? g_txr + txblk : g_txr + txn;   /* a DMA block holds one command: its unused tail is skipped */
    if (g_txr > g_txn) g_txr = g_txn;
    if (g_txr == g_txn) g_txr = g_txn = 0;
    memset(rx, 0xFF, sizeof rx);
    int ok = 0;
    if (txn > 0 && tx[0] == 0x01 && port < 2) ok = pad_xfer(port, tx, txn, rx, rxn);
    else if (txn > 0 && tx[0] == 0x81 && port >= 2) ok = mc_xfer(port - 2, tx, txn, rx, rxn);   /* the memory cards are SIO2 ports 2 and 3 */
    {   /* each kind of command is logged once (debugging aid) */
        static uint32_t seen[64]; static int n;
        uint32_t key = (uint32_t)(tx[0] << 24 | (txn > 1 ? tx[1] : 0) << 16 | txn << 4 | port);
        int i = 0;
        while (i < n && seen[i] != key) i++;
        if (i == n && n < 64) { seen[n++] = key; LOG("sio2: port %d device %02X command %02X, %d bytes out, %d in%s", port, tx[0], txn > 1 ? tx[1] : 0, txn, rxn, ok ? "" : " (nothing connected)"); }
    }
    /* RECV1 is the status of the whole batch (ps2tek: 1100h for a connected device, 1D100h for a disconnected one). PADMAN
     * fails a command when bit 13 or bit 16 + its index is set, MCMAN when bits 12-15 are not 1, so a missing device
     * sets bits 14-15 (D000h) and its own bit 16 + index, and the other commands of the batch stay untouched */
    if (!ok) g_recv1 |= 0xD000u | 1u << (16 + (g_cmd & 15));
    rx_push(rx, rxn);
    if (rxblk > rxn) { uint8_t z[0x200]; memset(z, 0, sizeof z); rx_push(z, rxblk - rxn); }   /* and the receive block is as big as the transmit block */
    g_cmd++;
    g_cost = cmd_cycles(s, port, txn, rxn);
    return txn + rxn;
}

void sio2_run(int cycles) {
    mc_tick(cycles);
    if (!g_busy) return;
    g_wait -= cycles;
    while (g_wait <= 0) {
        int n = run_command();
        if (n == 0) { g_wait = 0; return; }   /* the DMA has not delivered the rest of the bytes yet */
        if (n < 0) {
            g_busy = 0; g_ctrl &= ~1u;
            g_txblk = g_rxblk = g_txblkn = g_rxblkn = 0;   /* the DMA block layout belongs to this batch: PADMAN's next one moves plain bytes */
            g_txn = g_txr = 0;   /* transmit bytes the commands did not use are gone: the driver's DMA block is bigger than the commands (0x24 words for a 4-byte command), and the next transaction must not start in the middle of it */
            iop_intc_raise(IRQ_SIO2);
            return;
        }
        g_wait += g_cost;
    }
}

uint32_t sio2_rd(uint32_t off) {
    off &= 0xFF;
    if (off < 0x40) return g_send3[off >> 2 & 15];
    if (off < 0x60) return (off & 4) ? g_port2[(off - 0x40) >> 3] : g_port1[(off - 0x40) >> 3];
    switch (off) {
    case 0x64: g_rxblk = 0; if (g_rxr < g_rxn) return g_rx[g_rxr++]; return 0;
    case 0x68: return g_ctrl;
    case 0x6C: return g_recv1;
    case 0x70: return g_recv2;
    case 0x74: return g_recv3;
    case 0x78: return g_stat78;
    }
    return 0;
}
void sio2_wr(uint32_t off, int size, uint32_t v) {
    off &= 0xFF;
    if (off < 0x40) { g_send3[off >> 2 & 15] = v; return; }
    if (off < 0x60) { if (off & 4) g_port2[(off - 0x40) >> 3] = v; else g_port1[(off - 0x40) >> 3] = v; return; }
    switch (off) {
    case 0x60: g_txblk = 0; if (g_txn < FIFO_SIZE) g_tx[g_txn++] = (uint8_t)v; (void)size; return;
    case 0x68:
        g_ctrl = v;
        if (v & 1) { g_busy = 1; g_cmd = 0; g_recv1 = 0x1100; g_wait = 0; g_rxn = g_rxr = 0; }
        return;
    case 0x78: g_stat78 = v; return;
    }
}

/* DMA channel 11 (RAM to the transmit FIFO) and 12 (the receive FIFO to RAM): bytes moved */
int sio2_dma_in(const uint8_t *p, int n) {
    for (int i = 0; i < n && g_txn < FIFO_SIZE; i++) g_tx[g_txn++] = p[i];
    return n;
}
int sio2_dma_out(uint8_t *p, int n) {
    int k = 0;
    while (k < n && g_rxr < g_rxn) p[k++] = g_rx[g_rxr++];
    return k;
}
int sio2_busy(void) { return g_busy; }

/* a DMA channel 11 or 12 transfer starts: bcr = words per block | block count << 16. When there is a block for every
 * command of the batch, each command takes its own block: its bytes from the start of the transmit block, and its answer
 * padded to a whole receive block. That holds for a single block too: MCMAN sends one probe in one 0x24-word block (BCR
 * 0x10024), and an answer left 140 bytes short kept channel 12 waiting, so it swallowed PADMAN's next poll answers and
 * PADMAN dropped the pad and set it up again (the game ignored buttons for seconds after every card check) */
void sio2_dma_setup(int ch, uint32_t bcr) {
    int blk = (int)(bcr & 0xFFFF) * 4, n = (int)(bcr >> 16);
    if (ch == 11) { g_txblk = blk; g_txblkn = n; } else { g_rxblk = blk; g_rxblkn = n; }
}

/* save states: registers, FIFOs, the command in progress and both pads' modes */
void sio2_state(StIO *s) {
    ST(s, g_send3); ST(s, g_port1); ST(s, g_port2); ST(s, g_ctrl); ST(s, g_recv1); ST(s, g_recv2); ST(s, g_recv3); ST(s, g_stat78);
    ST(s, g_tx); ST(s, g_rx); ST(s, g_txn); ST(s, g_txr); ST(s, g_rxn); ST(s, g_rxr);
    ST(s, g_txblk); ST(s, g_rxblk); ST(s, g_txblkn); ST(s, g_rxblkn); ST(s, g_busy); ST(s, g_cmd); ST(s, g_wait); ST(s, g_cost);
    ST(s, g_pad);
}
