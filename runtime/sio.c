/* SIO0: controller and memory card port, emulated at the byte-protocol level
 * (DualShock including config mode, and memory card sector read/write). */
#include "psx.h"

extern uint8_t g_mc[0x20000];
void mc_load(void);
void mc_save(void);

static uint16_t mode, ctrl, baud = 0x88;
static uint8_t rx_byte;
static int rx_full;
static uint64_t rx_ready_at;
static int irq_flag;
static int ack_level;

/* device state */
enum { DEV_NONE, DEV_PAD, DEV_CARD, DEV_DONE };
static int dev, step;
static int pad_config, pad_analog = 1, pad_analog_locked;
static uint8_t pad_cmd, pad_resp[20];
static int pad_len;
static uint8_t mc_flag = 0x08;
static uint8_t mc_cmd, mc_msb, mc_lsb, mc_chk, mc_buf[128];
static uint8_t vib_map[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

static void build_poll(const PadState *ps) {
    int analog = pad_analog && ps->analog;
    pad_resp[0] = 0xFF;
    pad_resp[1] = pad_config ? 0xF3 : (analog ? 0x73 : 0x41);
    pad_resp[2] = 0x5A;
    pad_resp[3] = ps->buttons & 0xFF;
    pad_resp[4] = ps->buttons >> 8;
    pad_resp[5] = ps->rx; pad_resp[6] = ps->ry; pad_resp[7] = ps->lx; pad_resp[8] = ps->ly;
    pad_len = (analog || pad_config) ? 9 : 5;
}

/* returns response byte; *ack = device acknowledges (more bytes follow) */
static uint8_t pad_xfer(uint8_t tx, int *ack) {
    static PadState ps;
    uint8_t r = 0xFF;
    if (step == 0) {
        memset(&ps, 0, sizeof ps);
        ps.buttons = 0xFFFF;
        host_poll(&ps);
        if (!ps.analog) { ps.lx = ps.ly = ps.rx = ps.ry = 0x80; }
        build_poll(&ps);
        r = 0xFF;
    } else if (step == 1) {
        pad_cmd = tx;
        if (pad_config) {
            static const uint8_t cfg[8] = { 0xFF, 0xF3, 0x5A, 0, 0, 0, 0, 0 };
            memcpy(pad_resp, cfg, 8);
            pad_len = 9;
            switch (tx) {
            case 0x42: build_poll(&ps); pad_resp[1] = 0xF3; pad_len = 9; break;
            case 0x45: { uint8_t d[6] = { 0x03, 0x02, (uint8_t)(pad_analog ? 1 : 0), 0x02, 0x01, 0x00 }; memcpy(pad_resp + 3, d, 6); break; }
            case 0x47: { uint8_t d[6] = { 0x00, 0x00, 0x02, 0x00, 0x01, 0x00 }; memcpy(pad_resp + 3, d, 6); break; }
            case 0x4D: memcpy(pad_resp + 3, vib_map, 6); break;
            }
        } else if (tx != 0x42 && tx != 0x43) {
            *ack = 0;
            return pad_resp[1];
        }
        r = pad_resp[1];
    } else {
        if (step == 3 && pad_cmd == 0x43) {
            /* enter/exit config mode takes effect after the transaction */
        }
        if (pad_config || pad_cmd == 0x43) {
            switch (pad_cmd) {
            case 0x43: if (step == 3) pad_config = tx == 1 ? 2 : (pad_config ? -1 : 0); break;
            case 0x44: if (step == 3 && !pad_analog_locked) pad_analog = tx & 1; if (step == 4) pad_analog_locked = (tx == 3); break;
            case 0x46: if (step == 3) { uint8_t d[6] = { 0, 0, 1, 2, 0, 0x0A }; if (tx == 1) { d[3] = 1; d[4] = 1; d[5] = 0x14; } memcpy(pad_resp + 3, d, 6); } break;
            case 0x4C: if (step == 3) { uint8_t d[6] = { 0, 0, 0, (uint8_t)(tx ? 7 : 4), 0, 0 }; memcpy(pad_resp + 3, d, 6); } break;
            case 0x4D: if (step >= 3 && step <= 8) vib_map[step - 3] = tx; break;
            }
        }
        r = step < pad_len ? pad_resp[step] : 0xFF;
    }
    step++;
    *ack = step < pad_len;
    if (!*ack) {
        if (pad_config == 2) pad_config = 1;
        else if (pad_config == -1) pad_config = 0;
    }
    return r;
}

static uint8_t card_xfer(uint8_t tx, int *ack) {
    uint8_t r = 0xFF;
    *ack = 1;
    if (step == 0) { mc_load(); r = 0xFF; }
    else if (step == 1) { mc_cmd = tx; r = mc_flag; if (tx != 0x52 && tx != 0x57 && tx != 0x53) *ack = 0; }
    else if (mc_cmd == 0x52) {                     /* read sector */
        switch (step) {
        case 2: r = 0x5A; break;
        case 3: r = 0x5D; break;
        case 4: mc_msb = tx; r = 0x00; break;
        case 5: mc_lsb = tx; r = mc_msb; break;
        case 6: r = 0x5C; break;
        case 7: r = 0x5D; break;
        case 8: r = mc_msb; break;
        case 9: {
            r = mc_lsb;
            uint32_t sec = ((uint32_t)mc_msb << 8) | mc_lsb;
            if (sec < 1024) memcpy(mc_buf, g_mc + sec * 128, 128); else memset(mc_buf, 0xFF, 128);
            mc_chk = mc_msb ^ mc_lsb;
            for (int i = 0; i < 128; i++) mc_chk ^= mc_buf[i];
            break;
        }
        default:
            if (step < 10 + 128) r = mc_buf[step - 10];
            else if (step == 10 + 128) r = mc_chk;
            else { r = 0x47; *ack = 0; }
        }
    } else if (mc_cmd == 0x57) {                   /* write sector */
        static uint8_t prev;
        switch (step) {
        case 2: r = 0x5A; break;
        case 3: r = 0x5D; break;
        case 4: mc_msb = tx; r = 0x00; mc_chk = tx; break;
        case 5: mc_lsb = tx; r = mc_msb; mc_chk ^= tx; prev = tx; break;
        default:
            if (step < 6 + 128) { mc_buf[step - 6] = tx; mc_chk ^= tx; r = prev; prev = tx; }
            else if (step == 6 + 128) { r = prev; if (tx != mc_chk) mc_chk = 0xFF; else mc_chk = 0; }
            else if (step == 7 + 128) r = 0x5C;
            else if (step == 8 + 128) r = 0x5D;
            else {
                uint32_t sec = ((uint32_t)mc_msb << 8) | mc_lsb;
                if (sec >= 1024) r = 0xFF;
                else if (mc_chk) r = 0x4E;
                else { memcpy(g_mc + sec * 128, mc_buf, 128); mc_save(); mc_flag &= ~0x08; r = 0x47; }
                *ack = 0;
            }
        }
    } else {                                       /* 0x53 get ID */
        static const uint8_t id[10] = { 0, 0, 0x5A, 0x5D, 0x5C, 0x5D, 0x04, 0x00, 0x00, 0x80 };
        r = step < 10 ? id[step] : 0xFF;
        *ack = step < 9;
    }
    step++;
    return r;
}

/* /ACK is a short low pulse from the device (a few microseconds), not a level:
 * some drivers (e.g. the multitap driver in Frogger) wait for it to end
 * before sending the next byte. */
#define ACK_PULSE 100   /* CPU cycles */
static uint64_t ack_until;

static void sio_ack_event(uint64_t when) {
    ack_level = 1;   /* /ACK asserted (reads as 1 = low) */
    ack_until = when + ACK_PULSE;
    if (ctrl & 0x1000) {
        irq_flag = 1;
        irq_raise(IRQ_PAD);
    }
}

static void transfer(uint8_t tx) {
    int ack = 0;
    uint8_t r = 0xFF;
    int port = (ctrl >> 13) & 1;
    if (ctrl & 2) {
        if (dev == DEV_NONE) {
            step = 0;
            if (port == 0 && tx == 0x01) dev = DEV_PAD;
            else if (port == 0 && tx == 0x81) dev = DEV_CARD;
            else dev = DEV_DONE;
        }
        if (dev == DEV_PAD) r = pad_xfer(tx, &ack);
        else if (dev == DEV_CARD) r = card_xfer(tx, &ack);
        if (!ack) dev = DEV_DONE;
    }
    LOGN(3, "SIO tx %02X -> rx %02X ack %d (ctrl %04X dev %d step %d) t2=%u", tx, r, ack, ctrl, dev, step, timers_read(0x120));
    /* A byte takes 8 bit periods; one bit lasts reload x multiplier CPU
     * cycles (mode bits 0-1: 1 = x1, 2 = x16, 3 = x64), i.e. ~1088 cycles at
     * the usual 0x88. The device acknowledges shortly after the byte. Drivers
     * that clear the interrupt flag right after writing the byte rely on the
     * acknowledge coming later. */
    static const int mul[4] = { 1, 1, 16, 64 };
    uint64_t t = (uint64_t)(baud ? baud : 0x88) * mul[mode & 3] * 8;
    rx_byte = r;
    rx_full = 1;
    rx_ready_at = g_cpu.cyc + t;
    ack_level = 0;
    if (ack) {
        sched_set(EV_SIO, g_cpu.cyc + t + 64, sio_ack_event);
    }
}
uint32_t sio_read_(uint32_t r, int size);
uint32_t sio_read(uint32_t r, int size) {
    uint32_t v = sio_read_(r, size);
    LOGN(4, "  SIO rd %02X = %04X  cyc=%llu", r, v, (unsigned long long)g_cpu.cyc);
    return v;
}
uint32_t sio_read_(uint32_t r, int size) {
    switch (r) {
    case 0x40: {
        if (!rx_full || g_cpu.cyc < rx_ready_at) return 0xFF;
        rx_full = 0;
        return rx_byte;
    }
    case 0x44: {
        uint32_t s = 0x1 | 0x4;
        if (rx_full && g_cpu.cyc >= rx_ready_at) s |= 0x2;
        if (ack_level && g_cpu.cyc >= ack_until) ack_level = 0;   /* pulse over */
        if (ack_level) s |= 0x80;
        if (irq_flag) s |= 0x200;
        return s;
    }
    case 0x48: return mode;
    case 0x4A: return ctrl;
    case 0x4E: return baud;
    }
    return 0;
}

void sio_write(uint32_t r, uint32_t v, int size) {
    LOGN(4, "  SIO wr %02X = %04X  cyc=%llu", r, v, (unsigned long long)g_cpu.cyc);
    switch (r) {
    case 0x40: transfer((uint8_t)v); break;
    case 0x48: mode = (uint16_t)v; break;
    case 0x4A: {
        uint16_t old = ctrl;
        ctrl = (uint16_t)v;
        if (v & 0x10) irq_flag = 0;
        if (v & 0x40) { ctrl = 0; mode = 0; rx_full = 0; irq_flag = 0; dev = DEV_NONE; step = 0; }
        if (!(ctrl & 2) || ((old ^ ctrl) & 0x2000)) { dev = DEV_NONE; step = 0; if (pad_config == 2) pad_config = 1; }
        break;
    }
    case 0x4E: baud = (uint16_t)v; break;
    }
}
