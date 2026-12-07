/* EE side of the SIF. No IOP exists yet; this answers the little that
 * programs do at start-up and plays the part of the IOP's RPC servers that
 * test programs need (see below). */
#include <string.h>
#include "ee.h"

static uint32_t g_sreg[32];
static uint8_t g_iop[2 << 20];   /* data the EE DMAs to IOP RAM (RPC request buffers) */
#define IOP_CMDBUF 0x00010000u   /* the IOP's command buffer address, as reported through SIF register 2 */

void ee_sif_init(void) { memset(g_sreg, 0, sizeof g_sreg); g_sreg[2] = IOP_CMDBUF; }

static void dump(const char *tag, uint32_t a, int n) {
    char b[256]; int p = 0;
    for (int i = 0; i < n && p < 240; i += 4) p += snprintf(b + p, sizeof b - p, " %08X", (uint32_t)ee_rd(a + i, 4));
    LOG("ee: %s %08X:%s", tag, a, b);
}

/* the client's request packet goes back to the EE's packet pool (bit 0 of its word at +0x10 marks it in use) */
static void rpc_free(uint32_t client) {
    uint32_t pa = (uint32_t)ee_rd(client, 4);
    if (pa) ee_wr(pa + 0x10, 4, ee_rd(pa + 0x10, 4) & ~1u);
    ee_wr(client, 4, 0);
}

static void rpc_bind(uint32_t src) {
    uint32_t sid = (uint32_t)ee_rd(src + 0x20, 4), client = (uint32_t)ee_rd(src + 0x1C, 4);
    LOG("ee: SIF RPC bind to server %08X (client %08X)", sid, client);
    ee_wr(client + 0x24, 4, 0x00020000u + (sid & 0xFF) * 0x100);   /* server data: any non-zero IOP address */
    ee_wr(client + 0x14, 4, 0x00030000u);
    ee_wr(client + 0x18, 4, 0x00031000u);
    rpc_free(client);
    ee_kernel_signal_sema((int)(int32_t)ee_rd(client + 8, 4));
}

/* The IOP's FILEIO server (RPC 0x80000001): only writes to stdout/stderr do anything, which is how a
 * program's printf reaches the console. */
static void rpc_call(uint32_t src) {
    uint32_t client = (uint32_t)ee_rd(src + 0x1C, 4), num = (uint32_t)ee_rd(src + 0x20, 4);
    uint32_t ssize = (uint32_t)ee_rd(src + 0x24, 4), recv = (uint32_t)ee_rd(src + 0x28, 4), rsize = (uint32_t)ee_rd(src + 0x2C, 4);
    uint32_t server = (uint32_t)ee_rd(src + 0x34, 4);
    int32_t result = 0;
    (void)ssize; (void)server;
    if (num == 3) {   /* write(fd, ptr, size) */
        uint32_t fd, ptr, n;
        memcpy(&fd, g_iop + 0x30000, 4); memcpy(&ptr, g_iop + 0x30004, 4); memcpy(&n, g_iop + 0x30008, 4);
        if (fd == 1 || fd == 2) for (uint32_t i = 0; i < n; i++) ee_tty_putc((int)ee_rd(ptr + i, 1));
        result = (int32_t)n;
    } else LOG("ee: FILEIO function %u not implemented", num);
    if (recv && rsize >= 4) ee_wr(recv, 4, (uint32_t)result);
    rpc_free(client);   /* the call is complete */
    { uint32_t fn = (uint32_t)ee_rd(client + 0x1C, 4);
      if (fn) ee_call_guest(fn, (uint32_t)ee_rd(client + 0x20, 4), 0, 0); }
    ee_kernel_signal_sema((int)(int32_t)ee_rd(client + 8, 4));
}

static void cmd_packet(uint32_t src, uint32_t size) {
    uint32_t cid = (uint32_t)ee_rd(src + 8, 4), opt = (uint32_t)ee_rd(src + 12, 4);
    (void)dump; (void)size;
    if (cid == 0x80000009u) rpc_bind(src);
    if (cid == 0x8000000Au) rpc_call(src);
    if (cid == 0x80000002u) {      /* SIF_CMD_INIT_CMD: opt 1 completes the handshake */
        if (opt == 1) {
            uint32_t sregs = (uint32_t)ee_rd(g_sreg[1] + 0x1C, 4);
            ee_wr(sregs, 4, 1);
        }
    }
}

uint32_t ee_sif_set_dma(uint32_t list, int count) {
    for (int i = 0; i < count; i++) {
        uint32_t src = (uint32_t)ee_rd(list + 16 * i, 4), dst = (uint32_t)ee_rd(list + 16 * i + 4, 4);
        uint32_t size = (uint32_t)ee_rd(list + 16 * i + 8, 4), attr = (uint32_t)ee_rd(list + 16 * i + 12, 4);
        (void)attr;
        if (dst == IOP_CMDBUF) cmd_packet(src, size);
        else if ((uint64_t)dst + size <= sizeof g_iop) { uint8_t *p = ee_ptr(src, size); if (p) memcpy(g_iop + dst, p, size); }
    }
    return 1;
}
uint32_t ee_sif_reg_rd(int reg) {
    if (reg & 0x10000) {
        reg &= 0xFFFF;
        if (reg == 4) return 0x70000;   /* the IOP side is up: command, RPC and boot flags set */
        return g_sreg[reg & 31];
    }
    return 0;
}
void ee_sif_reg_wr(int reg, uint32_t v) {
    if (reg & 0x10000) { g_sreg[reg & 31] = v; }
}