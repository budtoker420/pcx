/* SIO0: controller and memory card port, emulated at the byte-protocol level
 * (DualShock including config mode, and memory card sector read/write). */
#include "psx.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xinput.h>

extern uint8_t g_mc[2][0x20000];
void mc_load_slot(int slot);
void mc_save_slot(int slot);
int mc_present(int slot);

static uint16_t mode, ctrl, baud = 0x88;
static uint8_t rx_byte;
static int rx_full;
static uint64_t rx_ready_at;
static int irq_flag;
static int ack_level;

/* ------------------------------------------------------------ XInput */
/* Port 1's pad comes from the host (keyboard and XInput controller 1,
 * host.c:host_poll); port 2's pad is XInput controller 2, when connected.
 * DualShock rumble goes to the same controllers. */
typedef DWORD(WINAPI *XGetFn)(DWORD, XINPUT_STATE *);
typedef DWORD(WINAPI *XSetFn)(DWORD, XINPUT_VIBRATION *);
static XGetFn xget;
static XSetFn xset;
static void xinput_init(void) {
    static int done;
    if (done) return;
    done = 1;
    HMODULE m = LoadLibraryA("xinput1_4.dll");
    if (!m) m = LoadLibraryA("xinput9_1_0.dll");
    if (!m) return;
    xget = (XGetFn)GetProcAddress(m, "XInputGetState");
    xset = (XSetFn)GetProcAddress(m, "XInputSetState");
}

/* pad 2 (XInput user 1): 1 if connected. A missing controller is asked
 * again only every 50 polls (the query is slow for empty slots). */
int sio_pad2_poll(PadState *p) {
    static int retry;
    static const struct { WORD x; int bit; } map[] = {
        { XINPUT_GAMEPAD_BACK, 0 }, { XINPUT_GAMEPAD_LEFT_THUMB, 1 }, { XINPUT_GAMEPAD_RIGHT_THUMB, 2 },
        { XINPUT_GAMEPAD_START, 3 }, { XINPUT_GAMEPAD_DPAD_UP, 4 }, { XINPUT_GAMEPAD_DPAD_RIGHT, 5 },
        { XINPUT_GAMEPAD_DPAD_DOWN, 6 }, { XINPUT_GAMEPAD_DPAD_LEFT, 7 }, { XINPUT_GAMEPAD_LEFT_SHOULDER, 10 },
        { XINPUT_GAMEPAD_RIGHT_SHOULDER, 11 }, { XINPUT_GAMEPAD_Y, 12 }, { XINPUT_GAMEPAD_B, 13 },
        { XINPUT_GAMEPAD_A, 14 }, { XINPUT_GAMEPAD_X, 15 },
    };
    XINPUT_STATE st;
    if (host_headless()) return 0;   /* --fast test runs never read a real pad (see host_poll) */
    xinput_init();
    if (!xget || retry > 0) { if (retry > 0) retry--; return 0; }
    if (xget(1, &st) != ERROR_SUCCESS) { retry = 50; return 0; }
    uint16_t pressed = 0;
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) if (st.Gamepad.wButtons & map[i].x) pressed |= 1u << map[i].bit;
    if (st.Gamepad.bLeftTrigger > 64) pressed |= 1u << 8;
    if (st.Gamepad.bRightTrigger > 64) pressed |= 1u << 9;
    p->buttons = (uint16_t)~pressed;
    #define AX(v, inv) (uint8_t)((((v) / 256 + 128) ^ ((inv) ? 0xFF : 0)) & 0xFF)
    p->lx = AX(st.Gamepad.sThumbLX, 0); p->ly = AX(st.Gamepad.sThumbLY, 1);
    p->rx = AX(st.Gamepad.sThumbRX, 0); p->ry = AX(st.Gamepad.sThumbRY, 1);
    #undef AX
    p->analog = 1;
    return 1;
}

/* ------------------------------------------------------- pad devices */
enum { DEV_NONE, DEV_PAD, DEV_CARD, DEV_DONE };
static int dev, step, port;
typedef struct Pad {
    int config, analog, analog_locked;
    uint8_t vib_map[6];              /* 4Dh: 00h = small motor (bit 0), 01h = large motor, FFh = none */
    uint8_t small, large;            /* motor values from the last poll */
    int rumble_on;                   /* last values sent to the host */
} Pad;
static Pad pads[2] = { { 0, 1, 0, { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF } }, { 0, 1, 0, { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF } } };
static Pad *pp = &pads[0];
static uint8_t pad_cmd, pad_resp[20];
static int pad_len;
static uint8_t mc_flag[2] = { 0x08, 0x08 };
static uint8_t mc_cmd, mc_msb, mc_lsb, mc_chk, mc_buf[128];

static void rumble_update(int n) {
    Pad *q = &pads[n];
    int want = q->small || q->large;
    if (!want && !q->rumble_on) return;
    xinput_init();
    if (!xset) return;
    XINPUT_VIBRATION v;
    v.wLeftMotorSpeed = (WORD)(q->large * 257);      /* low-frequency (large) motor */
    v.wRightMotorSpeed = q->small ? 0xFFFF : 0;      /* high-frequency (small) motor */
    xset((DWORD)n, &v);
    q->rumble_on = want;
}
static void rumble_stop(void) { for (int n = 0; n < 2; n++) { pads[n].small = pads[n].large = 0; rumble_update(n); } }

static void build_poll(const PadState *ps) {
    int analog = pp->analog && ps->analog;
    pad_resp[0] = 0xFF;
    pad_resp[1] = pp->config ? 0xF3 : (analog ? 0x73 : 0x41);
    pad_resp[2] = 0x5A;
    pad_resp[3] = ps->buttons & 0xFF;
    pad_resp[4] = ps->buttons >> 8;
    pad_resp[5] = ps->rx; pad_resp[6] = ps->ry; pad_resp[7] = ps->lx; pad_resp[8] = ps->ly;
    pad_len = (analog || pp->config) ? 9 : 5;
}

/* pad on the selected port: 0 if none is connected */
static int pad_poll(PadState *ps) {
    memset(ps, 0, sizeof *ps);
    ps->buttons = 0xFFFF;
    if (port == 0) { host_poll(ps); return 1; }
    return sio_pad2_poll(ps);
}

/* returns response byte; *ack = device acknowledges (more bytes follow) */
static uint8_t pad_xfer(uint8_t tx, int *ack) {
    static PadState ps;
    uint8_t r = 0xFF;
    if (step == 0) {
        pad_poll(&ps);
        if (!ps.analog) { ps.lx = ps.ly = ps.rx = ps.ry = 0x80; }
        build_poll(&ps);
        r = 0xFF;
    } else if (step == 1) {
        pad_cmd = tx;
        if (pp->config) {
            static const uint8_t cfg[8] = { 0xFF, 0xF3, 0x5A, 0, 0, 0, 0, 0 };
            memcpy(pad_resp, cfg, 8);
            pad_len = 9;
            /* 40h, 41h, 4Fh (DualShock 2 only) and 49h-4Bh, 4Eh are unused on
             * the DualShock: they answer with zeros */
            switch (tx) {
            case 0x42: build_poll(&ps); pad_resp[1] = 0xF3; pad_len = 9; break;
            case 0x45: { uint8_t d[6] = { 0x03, 0x02, (uint8_t)(pp->analog ? 1 : 0), 0x02, 0x01, 0x00 }; memcpy(pad_resp + 3, d, 6); break; }
            case 0x47: { uint8_t d[6] = { 0x00, 0x00, 0x02, 0x00, 0x01, 0x00 }; memcpy(pad_resp + 3, d, 6); break; }
            case 0x4D: memcpy(pad_resp + 3, pp->vib_map, 6); break;
            }
        } else if (tx != 0x42 && tx != 0x43) {
            *ack = 0;
            return pad_resp[1];
        }
        r = pad_resp[1];
    } else {
        if (pp->config || pad_cmd == 0x43) {
            switch (pad_cmd) {
            case 0x43: if (step == 3) pp->config = tx == 1 ? 2 : (pp->config ? -1 : 0); break;
            case 0x44: if (step == 3 && !pp->analog_locked) pp->analog = tx & 1; if (step == 4) pp->analog_locked = (tx == 3); break;
            case 0x46: if (step == 3) { uint8_t d[6] = { 0, 0, 1, 2, 0, 0x0A }; if (tx == 1) { d[3] = 1; d[4] = 1; d[5] = 0x14; } memcpy(pad_resp + 3, d, 6); } break;
            case 0x48: if (step == 3) pad_resp[7] = tx <= 1 ? 0x01 : 0x00; break;
            case 0x4C: if (step == 3) { uint8_t d[6] = { 0, 0, 0, (uint8_t)(tx ? 7 : 4), 0, 0 }; memcpy(pad_resp + 3, d, 6); } break;
            case 0x4D: if (step >= 3 && step <= 8) pp->vib_map[step - 3] = tx; break;
            }
        }
        if (pad_cmd == 0x42 && step >= 3 && step <= 8) {   /* motor bytes, as mapped by 4Dh */
            if (step == 3) pp->small = pp->large = 0;
            uint8_t m = pp->vib_map[step - 3];
            if (m == 0x00) pp->small = tx & 1;
            else if (m == 0x01) pp->large = tx;
        }
        r = step < pad_len ? pad_resp[step] : 0xFF;
    }
    step++;
    *ack = step < pad_len;
    if (!*ack) {
        if (pp->config == 2) pp->config = 1;
        else if (pp->config == -1) pp->config = 0;
        if (pad_cmd == 0x42) rumble_update(port);
    }
    return r;
}

static uint8_t card_xfer(uint8_t tx, int *ack) {
    uint8_t r = 0xFF;
    *ack = 1;
    uint8_t *card = g_mc[port];
    if (step == 0) { mc_load_slot(port); r = 0xFF; }
    else if (step == 1) { mc_cmd = tx; r = mc_flag[port]; if (tx != 0x52 && tx != 0x57 && tx != 0x53) *ack = 0; }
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
            if (sec < 1024) memcpy(mc_buf, card + sec * 128, 128); else memset(mc_buf, 0xFF, 128);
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
                else { memcpy(card + sec * 128, mc_buf, 128); mc_save_slot(port); mc_flag[port] &= ~0x08; r = 0x47; }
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
 * some drivers (e.g. the multitap driver in an arcade-style action game) wait for it to end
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
    if (ctrl & 2) {
        if (dev == DEV_NONE) {
            PadState probe;
            step = 0;
            port = (ctrl >> 13) & 1;
            pp = &pads[port];
            if (tx == 0x01 && (port == 0 || pad_poll(&probe))) dev = DEV_PAD;
            else if (tx == 0x81 && mc_present(port)) dev = DEV_CARD;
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
    { static int once; if (!once) { once = 1; atexit(rumble_stop); } }
    LOGN(4, "  SIO wr %02X = %04X  cyc=%llu", r, v, (unsigned long long)g_cpu.cyc);
    switch (r) {
    case 0x40: transfer((uint8_t)v); break;
    case 0x48: mode = (uint16_t)(v & 0x13F); break;   /* bits 6-7 and 9-15 read 0 */
    case 0x4A: {
        uint16_t old = ctrl;
        ctrl = (uint16_t)v;
        if (v & 0x10) irq_flag = 0;
        if (v & 0x40) { ctrl = 0; mode = 0; rx_full = 0; irq_flag = 0; dev = DEV_NONE; step = 0; }
        if (!(ctrl & 2) || ((old ^ ctrl) & 0x2000)) { dev = DEV_NONE; step = 0; if (pp->config == 2) pp->config = 1; }
        break;
    }
    case 0x4E: baud = (uint16_t)v; break;
    }
}
