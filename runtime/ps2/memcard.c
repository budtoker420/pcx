/* PS2 memory cards behind SIO2 (R6). One 8 MB card per port: port 1 is the
 * title's card, port 2 a second one. Both start as a fresh, unformatted card
 * (all FFh); the game's own MCMAN formats it. The image is the usual raw
 * format: 16384 pages of 512 data bytes + 16 ECC bytes = 8,650,752 bytes, in
 * saves\<serial>\Mcd001.ps2 and Mcd002.ps2. A file is created on the first
 * write only; changes reach the disk shortly after (see mc_tick).
 *
 * Protocol (public: ps2tek, ps2sdk MCMAN): a packet is 81h, the command, then
 * the rest; the answer is FFh FFh and then the bytes listed below, so a
 * command with N reply bytes is N + 2 bytes long. The card keeps a
 * "terminator" byte (55h after reset) at the end of most answers.
 * Page addresses are 4 bytes, low byte first, followed by their XOR.
 * See docs/ps2-hardware.md, "Memory cards". */
#include "iop.h"
#include <stdio.h>
#include <stdlib.h>
#include "recomp.h"
#include "ps2_state.h"

#define MC_PAGE 512
#define MC_RAW (MC_PAGE + 16)
#define MC_PAGES 16384
#define MC_BLOCK 16
#define MC_SIZE ((uint32_t)MC_RAW * MC_PAGES)

typedef struct {
    uint8_t *img;            /* the whole card, allocated on first use */
    int dirty;               /* bytes lo..hi changed and not on disk yet */
    uint32_t lo, hi;
    int idle;                /* IOP cycles since the last change */
    uint8_t term;
    uint32_t addr;           /* page set by 21h/22h/23h */
    uint32_t pos;            /* byte inside the raw page for the next 42h/43h */
    int on_disk;
} Card;
static Card g_card[2];

/* ---- ECC: 3 bytes for each 128 data bytes (the SmartMedia-style Hamming
 * code the PS2 card uses, as described in the public memory card tools and
 * ps2sdk MCMAN): column parity over bits, line parity over byte positions. */
void mc_ecc(const uint8_t *d, uint8_t *e) {
    uint8_t col = 0, lp = 0, lpp = 0;
    for (int i = 0; i < 128; i++) {
        uint8_t b = d[i], m = 0;
        int par = 0;
        for (int k = 0; k < 8; k++) if (b >> k & 1) {
            par ^= 1;
            m ^= (uint8_t)((k & 1) | (k & 2) | (k & 4) | ((~k & 1) << 4) | ((~k & 2) << 4) | ((~k & 4) << 4));
        }
        col ^= m;
        if (par) { lp ^= (uint8_t)i; lpp ^= (uint8_t)(i ^ 0x7F); }
    }
    e[0] = col ^ 0x77; e[1] = lpp; e[2] = lp;
}
/* the 16 ECC bytes for a 512-byte page (the last 4 are unused, 0) */
void mc_page_ecc(const uint8_t *page, uint8_t *e16) {
    memset(e16, 0, 16);
    for (int i = 0; i < 4; i++) mc_ecc(page + i * 128, e16 + i * 3);
}

static const char *card_name(int p) { return p ? "Mcd002.ps2" : "Mcd001.ps2"; }
static const char *card_path(int p) { return g_game ? host_save_path(card_name(p)) : host_data_path(card_name(p)); }

static Card *card_get(int p) {
    Card *c = &g_card[p];
    if (c->img) return c;
    c->img = (uint8_t *)malloc(MC_SIZE);
    if (!c->img) return NULL;
    memset(c->img, 0xFF, MC_SIZE);
    FILE *f = fopen(card_path(p), "rb");
    if (f) {
        size_t n = fread(c->img, 1, MC_SIZE, f);
        fclose(f);
        c->on_disk = 1;
        LOG("memcard: port %d loaded %u bytes from %s", p + 1, (unsigned)n, card_name(p));
    }
    return c;
}

static void card_flush(Card *c, int p) {
    if (!c->dirty || !c->img) return;
    FILE *f = fopen(card_path(p), c->on_disk ? "r+b" : "wb");
    if (!f) return;
    if (!c->on_disk) { fwrite(c->img, 1, MC_SIZE, f); c->on_disk = 1; }
    else { fseek(f, (long)c->lo, SEEK_SET); fwrite(c->img + c->lo, 1, c->hi - c->lo + 1, f); }
    fclose(f);
    c->dirty = 0;
}
static void card_touch(Card *c, uint32_t a, uint32_t n) {
    if (!c->dirty) { c->lo = a; c->hi = a + n - 1; c->dirty = 1; }
    else { if (a < c->lo) c->lo = a; if (a + n - 1 > c->hi) c->hi = a + n - 1; }
    c->idle = 0;
}
/* about 1/60 s of quiet after a change, or at the latest ~0.5 s of changes (the IOP clock is 36.864 MHz) */
void mc_tick(int cycles) {
    for (int p = 0; p < 2; p++) {
        Card *c = &g_card[p];
        if (!c->dirty) continue;
        c->idle += cycles;
        if (c->idle > 614400 || (c->hi - c->lo) > (1u << 20)) card_flush(c, p);
    }
}
void mc_flush(void) { for (int p = 0; p < 2; p++) card_flush(&g_card[p], p); }

void mc_reset(void) {
    mc_flush();
    for (int p = 0; p < 2; p++) { g_card[p].term = 0x55; g_card[p].addr = g_card[p].pos = 0; }
}

/* ---- commands */
/* the answer starts at index 2 (after the echo of 81h and the command) */
static int mc_cmd(Card *c, const uint8_t *tx, int txn, uint8_t *rx, int rxn) {
    uint8_t cmd = tx[1], t = c->term;
    int n = rxn;
    rx[0] = rx[1] = 0xFF;
    switch (cmd) {
    case 0x11: case 0x12:                     /* probe, and its twin */
        if (n >= 4) { rx[2] = 0x2B; rx[3] = t; }
        return 1;
    case 0x21: case 0x22: case 0x23:          /* set the page for erase, write, read */
        if (n >= 9 && txn >= 7) {
            c->addr = tx[2] | tx[3] << 8 | tx[4] << 16 | (uint32_t)tx[5] << 24;
            c->pos = 0;
            rx[7] = 0x2B; rx[8] = t;
        }
        return 1;
    case 0x26:                                /* specs */
        if (n >= 13) {
            static const uint8_t sp[8] = { MC_PAGE & 255, MC_PAGE >> 8, MC_BLOCK, 0, MC_PAGES & 255, MC_PAGES >> 8, 0, 0 };
            uint8_t x = 0;
            rx[2] = 0x2B; memcpy(rx + 3, sp, 8);
            for (int i = 0; i < 8; i++) x ^= sp[i];
            rx[11] = x; rx[12] = t;
        }
        return 1;
    case 0x27:                                /* set terminator: the answer ends with the new one */
        if (n >= 5 && txn >= 3) { c->term = tx[2]; rx[2] = 0xFF; rx[3] = 0x2B; rx[4] = c->term; }   /* MCMAN checks that the answer carries the terminator it just set (5Ah) */
        return 1;
    case 0x28:
        if (n >= 5) { rx[2] = 0x2B; rx[3] = t; rx[4] = 0x55; }
        return 1;
    case 0x42:                                /* write up to 128 bytes at the current place in the page */
        /* the packet is size + 6 bytes: 81h 42h size data XOR, then 2 pads. MCMAN sends 128-byte data chunks (134 bytes)
         * and the page's 16 ECC bytes as a 16-byte chunk (22 bytes); it checks the last answer byte for the terminator */
        if (txn >= 4 && n >= 6) {
            uint32_t len = tx[2] > 128 ? 128 : tx[2], a = c->addr * MC_RAW + c->pos;
            if ((int)len + 6 > txn || (int)len + 6 > n) return 1;
            uint8_t x = 0;
            for (uint32_t i = 0; i < len; i++) x ^= tx[3 + i];
            memset(rx + 2, 0xFF, len + 4);
            rx[2] = 0x2B; rx[3] = t; rx[5 + len] = t;
            if (x == tx[3 + len] && c->addr < MC_PAGES && c->pos + len <= MC_RAW) {
                memcpy(c->img + a, tx + 3, len);
                card_touch(c, a, len ? len : 1);
                c->pos += len;
            }
        }
        return 1;
    case 0x43:                                /* read up to 128 bytes: the answer is size + 6 bytes, data from byte 4 */
        if (txn >= 3 && n >= 6) {
            uint32_t len = tx[2] > 128 ? 128 : tx[2], a = c->addr * MC_RAW + c->pos;
            if ((int)len + 6 > n) return 1;
            uint8_t x = 0;
            memset(rx + 2, 0xFF, len + 4);
            rx[2] = 0x2B; rx[3] = t;
            if (c->addr < MC_PAGES && c->pos + len <= MC_RAW) {
                memcpy(rx + 4, c->img + a, len);
                for (uint32_t i = 0; i < len; i++) x ^= c->img[a + i];
                c->pos += len;
            }
            rx[4 + len] = x; rx[5 + len] = t;
        }
        return 1;
    case 0x81:                                /* end of a read or write */
        if (n >= 4) { rx[2] = 0x2B; rx[3] = t; }
        return 1;
    case 0x82:                                /* erase the block of the page set by 21h */
        if (n >= 4) { rx[2] = 0x2B; rx[3] = t; }
        if (c->addr < MC_PAGES) {
            uint32_t a = (c->addr & ~(uint32_t)(MC_BLOCK - 1)) * MC_RAW;
            memset(c->img + a, 0xFF, (size_t)MC_BLOCK * MC_RAW);
            card_touch(c, a, (uint32_t)MC_BLOCK * MC_RAW);
        }
        return 1;
    case 0xBF:
        if (n >= 5) { rx[2] = 0xFF; rx[3] = 0x2B; rx[4] = t; }
        return 1;
    case 0xF0: case 0xF1: case 0xF2: case 0xF3: case 0xF7:   /* MagicGate: see docs */
        /* SECRMAN is replaced by HLE (iop_hle_lib.c) and never sends these. If a
         * title's own code does, the card gives a fixed, key-free "accepted":
         * one pad byte, 2Bh, zeros, the terminator. */
        if (n >= 5) { memset(rx + 2, 0, (size_t)n - 2); rx[2] = 0xFF; rx[3] = 0x2B; rx[n - 1] = t; }
        return 1;
    }
    return 0;                                 /* PS1-style or unknown command: not answered */
}

int mc_xfer(int port, const uint8_t *tx, int txn, uint8_t *rx, int rxn) {
    Card *c = port >= 0 && port < 2 ? card_get(port) : NULL;
    if (!c || txn < 2 || rxn < 2) return 0;
    return mc_cmd(c, tx, txn, rx, rxn);
}

/* save states: only the cards' protocol state (terminator, page, position). Their contents stay in the card files:
 * pending changes are written out before saving and before loading, and a loaded state reads whatever the files
 * hold then. */
void mc_state(StIO *s) {
    mc_flush();
    for (int p = 0; p < 2; p++) { ST(s, g_card[p].term); ST(s, g_card[p].addr); ST(s, g_card[p].pos); }
}
