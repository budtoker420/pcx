/* The IOP's communication modules in C: SIFMAN (DMA to the EE, flags,
 * interrupt on data from the EE), SIFCMD (command packets and the RPC
 * server engine), and the RPC servers a console has loaded: FILEIO
 * (0x80000001), IOP heap (0x80000003) and LOADFILE (0x80000006), plus
 * stand-in IOMAN/MODLOAD/ROMDRV libraries.
 *
 * Packet and structure layouts are the public ps2sdk header values
 * (sifcmd-common.h, sifrpc-common.h, sifman.h). The servers are registered
 * through the SIFCMD library's own exports, so they work the same whether
 * SIFCMD is this C module or the real module from a disc's image.
 *
 * Gaps: sceSifGetOtherData copies straight from EE memory instead of
 * asking the EE to send it; INIT_CMD is acknowledged by taking the EE
 * buffer address from its packet and sending nothing back; FILEIO knows
 * host:, rom0: and cdrom0: but no memory card or other devices (device
 * drivers added with AddDrv are recorded only). */
#include <stdlib.h>
#include <stdio.h>
#include "iop_hle.h"
#include "ee.h"
#include "ps2_state.h"

#ifdef _MSC_VER
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#endif

#define WTYPE_RPC 102
#define WTYPE_LF 103
#define CMD_SYS 0x80000000u

static uint32_t g_cmdbuf, g_ee_cmdbuf, g_sreg[32];
static int g_sifman_up, g_sifcmd_up;
static uint32_t g_sif1cb, g_sif1arg;
static uint32_t g_user_tab, g_user_n, g_sys_tab, g_sys_n;   /* handler tables set by sceSifSetCmdBuffer / sceSifSetSysCmdBuffer */
static uint32_t g_cont_stub;

/* ---- SIF0: transfers to the EE through IOP DMA channel 9 */
typedef struct S0Item { uint32_t src, dst, size; } S0Item;
typedef struct S0Batch { uint32_t tags; int id; } S0Batch;
static S0Batch g_sq[32];
static int g_sqn, g_sid, g_sdone, g_scur, g_srun;
static uint32_t g_tagring, g_tagpos, g_pktring, g_pktpos;
#define TAGRING 1024
#define PKTRING 2048

static int sif0_send(const S0Item *it, int n) {
    if (n <= 0 || n > 8 || g_sqn >= 32) return 0;
    if (g_tagpos + (uint32_t)n * 16 > TAGRING) g_tagpos = 0;
    uint32_t tags = g_tagring + g_tagpos;
    g_tagpos += (uint32_t)n * 16;
    for (int i = 0; i < n; i++) {
        int last = i == n - 1;
        uint32_t qwc = (it[i].size + 15) / 16;
        WR32(tags + 16u * (uint32_t)i, (it[i].src & 0xFFFFFF) | (last ? 0x80000000u : 0));
        WR32(tags + 16u * (uint32_t)i + 4, (it[i].size + 3) / 4);
        WR32(tags + 16u * (uint32_t)i + 8, qwc | ((last ? 7u : 0u) << 28));   /* the EE's DMAtag: cnt, then end */
        WR32(tags + 16u * (uint32_t)i + 12, it[i].dst);
    }
    g_sq[g_sqn].tags = tags; g_sq[g_sqn].id = ++g_sid; g_sqn++;
    return g_sid;
}
void sif_hle_poll(void) {
    if (!g_sifman_up) return;
    if (g_srun && !(iop_io_rd(0x1F801528u, 4) & (1u << 24))) { g_sdone = g_scur; g_srun = 0; }
    if (!g_srun && g_sqn) {
        S0Batch b = g_sq[0];
        memmove(&g_sq[0], &g_sq[1], (size_t)(--g_sqn) * sizeof g_sq[0]);
        iop_io_wr(0x1F80152Cu, 4, b.tags);
        iop_io_wr(0x1F801528u, 4, 0x01000401u);
        g_scur = b.id; g_srun = 1;
    }
}
static int sif0_stat(int id) { return id > 0 && id <= g_sid && id > g_sdone ? 1 : -1; }

/* ---- SIFMAN */
static void sif1_irq(uint32_t arg);
static void sif_arm_sif1(void) { iop_io_wr(0x1F801538u, 4, 0x41000200u); }
static void sif_man_init(void) {
    sif_reg_wr(1, 0x30, 0x10000);
    if (!g_sifman_up) {
        g_sifman_up = 1;
        g_tagring = sys_kzalloc(TAGRING); g_pktring = sys_kzalloc(PKTRING); g_tagpos = g_pktpos = 0;
        g_sqn = 0; g_sid = g_sdone = 0; g_srun = 0;
        intr_register(0x2B, 0, 0, 0, sif1_irq);
        intr_enable(0x2B);
        sif_arm_sif1();
    }
}
static uint32_t h_sm_init(void) { sif_man_init(); return 0; }
static uint32_t h_sm_setdma(void) {
    uint32_t p = ARG(0); int n = (int)ARG(1);
    S0Item it[8];
    if (n < 1 || n > 8) return 0;
    for (int i = 0; i < n; i++) { it[i].src = RD32(p + 16u * (uint32_t)i); it[i].dst = RD32(p + 16u * (uint32_t)i + 4); it[i].size = RD32(p + 16u * (uint32_t)i + 8); }
    return (uint32_t)sif0_send(it, n);
}
static uint32_t h_sm_dmastat(void) { return (uint32_t)sif0_stat((int)ARG(0)); }
static uint32_t h_sm_getms(void) { return sif_reg_rd(1, 0x20); }
static uint32_t h_sm_setms(void) { sif_reg_wr(1, 0x20, ARG(0)); return sif_reg_rd(1, 0x20); }
static uint32_t h_sm_getsm(void) { return sif_reg_rd(1, 0x30); }
static uint32_t h_sm_setsm(void) { sif_reg_wr(1, 0x30, ARG(0)); return sif_reg_rd(1, 0x30); }
static uint32_t h_sm_getmain(void) { return sif_reg_rd(1, 0x00); }
static uint32_t h_sm_getsub(void) { return sif_reg_rd(1, 0x10); }
static uint32_t h_sm_setsub(void) { uint32_t o = sif_reg_rd(1, 0x10); sif_reg_wr(1, 0x10, ARG(0)); return o; }
static uint32_t h_sm_check(void) { return (sif_reg_rd(1, 0x30) & 0x10000) ? 1u : 0u; }
static uint32_t h_sm_setcb(void) { g_sif1cb = ARG(0); g_sif1arg = ARG(1); return 0; }
static uint32_t h_sm_resetcb(void) { g_sif1cb = 0; return 0; }
static HleExp g_sifman[] = { { 4, hle_noop }, { 5, h_sm_init }, { 6, hle_noop }, { 7, h_sm_setdma }, { 8, h_sm_dmastat }, { 9, h_sm_setdma }, { 10, hle_noop }, { 11, hle_noop },
    { 21, h_sm_getms }, { 22, h_sm_setms }, { 23, h_sm_getsm }, { 24, h_sm_setsm }, { 25, h_sm_getmain }, { 26, h_sm_getsub }, { 27, h_sm_setsub }, { 28, hle_noop },
    { 29, h_sm_check }, { 30, h_sm_setcb }, { 31, h_sm_resetcb }, { 32, h_sm_setdma }, { 0, NULL } };
void sif_init_sifman(void) { g_sifman_up = 0; hle_lib("sifman", 0x101, g_sifman); sif_man_init(); }

/* ---- SIFCMD: IOP to EE packets */
static uint32_t stage_pkt(uint32_t size) {
    size = (size + 15) & ~15u;
    if (g_pktpos + size > PKTRING) g_pktpos = 0;
    uint32_t a = g_pktring + g_pktpos; g_pktpos += size;
    return a;
}
static void refresh_eebuf(void) { uint32_t d = sif_reg_rd(1, 0); if (d) g_ee_cmdbuf = (uint32_t)ee_rd(d, 4); }
static uint32_t send_cmd(uint32_t cid, uint32_t pkt, uint32_t psize, uint32_t src_extra, uint32_t dest_extra, uint32_t size_extra) {
    uint32_t ee_data = sif_reg_rd(1, 0);   /* MSCOM: the EE's SIF command data; its first word is the buffer the EE receives packets in */
    if (ee_data) g_ee_cmdbuf = (uint32_t)ee_rd(ee_data, 4);
    if (!g_ee_cmdbuf) return 0;
    S0Item it[2]; int n = 0;
    WR32(pkt, (psize & 0xFF) | (size_extra << 8)); WR32(pkt + 4, dest_extra); WR32(pkt + 8, cid);
    if (size_extra) { it[n].src = src_extra; it[n].dst = dest_extra; it[n].size = size_extra; n++; }
    it[n].src = pkt; it[n].dst = g_ee_cmdbuf; it[n].size = psize; n++;
    return (uint32_t)sif0_send(it, n);
}
static uint32_t h_sc_init(void) {
    sif_reg_wr(1, 0x10, g_cmdbuf);
    sif_reg_wr(1, 0x30, 0x20000);
    g_sifcmd_up = 1;
    return 0;
}
static uint32_t h_sc_getsreg(void) { return ARG(0) < 32 ? g_sreg[ARG(0)] : 0; }
static uint32_t h_sc_setsreg(void) { if (ARG(0) < 32) g_sreg[ARG(0)] = ARG(1); return 0; }
static uint32_t h_sc_setcmdbuf(void) { uint32_t o = g_user_tab; g_user_tab = ARG(0); g_user_n = ARG(1); return o; }
static uint32_t h_sc_setsyscmdbuf(void) { uint32_t o = g_sys_tab; g_sys_tab = ARG(0); g_sys_n = ARG(1); return o; }
static uint32_t h_sc_addhandler(void) {
    uint32_t cid = ARG(0);
    if (cid & CMD_SYS) { uint32_t i = cid & 0xFFFF; if (!g_sys_tab || i >= g_sys_n) return 0; WR32(g_sys_tab + 12 * i, ARG(1)); WR32(g_sys_tab + 12 * i + 4, ARG(2)); }
    else { if (!g_user_tab || cid >= g_user_n) return 0; WR32(g_user_tab + 8 * cid, ARG(1)); WR32(g_user_tab + 8 * cid + 4, ARG(2)); }
    return 0;
}
static uint32_t h_sc_removehandler(void) {
    uint32_t cid = ARG(0);
    if (!(cid & CMD_SYS) && g_user_tab && cid < g_user_n) { WR32(g_user_tab + 8 * cid, 0); WR32(g_user_tab + 8 * cid + 4, 0); }
    return 0;
}
static uint32_t h_sc_sendcmd(void) { return send_cmd(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5)); }

/* the RPC engine: queues of servers, requests handed to the thread that runs the queue */
static uint32_t g_queues[16]; static int g_nq;
static uint32_t g_rpc_sd[128], g_rpc_ra[128];
#define SD_SID 0x00
#define SD_FUNC 0x04
#define SD_BUF 0x08
#define SD_SIZE 0x0C
#define SD_CLIENT 0x1C
#define SD_PKT 0x20
#define SD_RPCNO 0x24
#define SD_RECV 0x28
#define SD_RSIZE 0x2C
#define SD_RMODE 0x30
#define SD_RID 0x34
#define SD_LINK 0x38
#define SD_NEXT 0x3C
#define SD_BASE 0x40
#define QD_TID 0x00
#define QD_ACTIVE 0x04
#define QD_LINK 0x08
#define QD_START 0x0C
#define QD_END 0x10

static uint32_t h_rpc_init(void) { return 0; }
static uint32_t h_rpc_register(void) {   /* sceSifRegisterRpc(sd, sid, func, buf, cfunc, cbuf, qd) */
    uint32_t sd = ARG(0), qd = ARG(6);
    WR32(sd + SD_SID, ARG(1)); WR32(sd + SD_FUNC, ARG(2)); WR32(sd + SD_BUF, ARG(3)); WR32(sd + 0x10, ARG(4)); WR32(sd + 0x14, ARG(5));
    WR32(sd + SD_BASE, qd); WR32(sd + SD_LINK, RD32(qd + QD_LINK)); WR32(qd + QD_LINK, sd);
    return 0;
}
static uint32_t h_rpc_setqueue(void) {
    uint32_t qd = ARG(0);
    WR32(qd + QD_TID, ARG(1)); WR32(qd + QD_ACTIVE, 0); WR32(qd + QD_LINK, 0); WR32(qd + QD_START, 0); WR32(qd + QD_END, 0);
    for (int i = 0; i < g_nq; i++) if (g_queues[i] == qd) return 0;
    if (g_nq < 16) g_queues[g_nq++] = qd;
    return 0;
}
static uint32_t h_rpc_getnext(void) {
    uint32_t qd = ARG(0), sd = RD32(qd + QD_START);
    if (!sd) return 0;
    WR32(qd + QD_START, RD32(sd + SD_NEXT));
    if (!RD32(qd + QD_START)) WR32(qd + QD_END, 0);
    WR32(qd + QD_ACTIVE, 1);
    return sd;
}
/* run the server function of a request in this thread; h_rpc_cont finishes it */
static uint32_t rpc_dispatch(uint32_t sd, uint32_t ra_after) {
    int tid = thr_current();
    if (tid <= 0 || tid >= 128) return 0;
    g_rpc_sd[tid] = sd; g_rpc_ra[tid] = ra_after;
    g_iop.r[4] = RD32(sd + SD_RPCNO); g_iop.r[5] = RD32(sd + SD_BUF); g_iop.r[6] = RD32(sd + SD_SIZE);
    g_iop.r[31] = g_cont_stub;
    g_iop.pc = RD32(sd + SD_FUNC); g_iop.npc = g_iop.pc + 4;
    return HLE_NORET;
}
static uint32_t h_rpc_exec(void) { return rpc_dispatch(ARG(0), g_iop.r[31]); }
static uint32_t h_rpc_loop(void) {
    uint32_t qd = ARG(0), sd = h_rpc_getnext();
    if (!sd) return (uint32_t)thr_wait_cur_retry(WTYPE_RPC, (int)qd);
    return rpc_dispatch(sd, 0);
}
static uint32_t g_loop_stub_addr;
static uint32_t h_rpc_cont(void) {
    int tid = thr_current();
    uint32_t sd = g_rpc_sd[tid], res = g_iop.r[2], ra = g_rpc_ra[tid];
    uint32_t qd = RD32(sd + SD_BASE), client = RD32(sd + SD_CLIENT), recv = RD32(sd + SD_RECV), rsize = RD32(sd + SD_RSIZE);
    S0Item it[2]; int n = 0;
    if (res && rsize && recv) { it[n].src = res; it[n].dst = recv; it[n].size = rsize; n++; }
    uint32_t p = stage_pkt(0x30);
    WR32(p + 0x10, RD32(sd + SD_RID)); WR32(p + 0x14, RD32(sd + SD_PKT)); WR32(p + 0x18, RD32(sd + 0x18));
    WR32(p + 0x1C, client); WR32(p + 0x20, CMD_SYS | 0xA); WR32(p + 0x24, sd); WR32(p + 0x28, RD32(sd + SD_BUF)); WR32(p + 0x2C, RD32(sd + 0x14));
    WR32(p + 0x0C, 0);
    refresh_eebuf();
    it[n].src = p; it[n].dst = g_ee_cmdbuf; it[n].size = 0x30;
    WR32(p, 0x30); WR32(p + 4, 0); WR32(p + 8, CMD_SYS | 8);
    n++;
    if (g_ee_cmdbuf) sif0_send(it, n);
    WR32(sd + SD_CLIENT, 0);
    if (!ra) { g_iop.r[4] = qd; g_iop.pc = g_loop_stub_addr; g_iop.npc = g_iop.pc + 4; return HLE_NORET; }
    g_iop.r[2] = 0; g_iop.pc = ra; g_iop.npc = ra + 4;
    return HLE_NORET;
}
static uint32_t h_rpc_getother(void) {   /* sceSifGetOtherData(rd, src, dest, size, mode): copied from EE memory at once */
    uint32_t src = ARG(1), dst = ARG(2), size = ARG(3);
    uint8_t *s = ee_ptr(src, size), *d = iop_ptr(dst, size);
    if (s && d) memcpy(d, s, size); else LOG("iop: GetOtherData %08X -> %08X (%X bytes) is not in memory", src, dst, size);
    return 0;
}
static uint32_t h_rpc_remove(void) { return 0; }
static HleExp g_sifcmd[] = { { 4, h_sc_init }, { 5, hle_noop }, { 6, h_sc_getsreg }, { 7, h_sc_setsreg }, { 8, h_sc_setcmdbuf }, { 9, h_sc_setsyscmdbuf }, { 10, h_sc_addhandler }, { 11, h_sc_removehandler },
    { 12, h_sc_sendcmd }, { 13, h_sc_sendcmd }, { 14, h_rpc_init }, { 15, hle_noop }, { 16, hle_noop }, { 17, h_rpc_register }, { 18, hle_noop }, { 19, h_rpc_setqueue },
    { 20, h_rpc_getnext }, { 21, h_rpc_exec }, { 22, h_rpc_loop }, { 23, h_rpc_getother }, { 24, h_rpc_remove }, { 25, h_rpc_remove }, { 26, hle_noop }, { 27, hle_noop }, { 28, h_sc_sendcmd }, { 29, h_sc_sendcmd }, { 0, NULL } };

static uint32_t find_server(uint32_t sid) {
    for (int i = 0; i < g_nq; i++) for (uint32_t sd = RD32(g_queues[i] + QD_LINK); sd; sd = RD32(sd + SD_LINK)) if (RD32(sd + SD_SID) == sid) return sd;
    return 0;
}
static void send_end(uint32_t pkt, uint32_t cid2, uint32_t sd) {
    uint32_t p = stage_pkt(0x30);
    WR32(p, 0x30); WR32(p + 4, 0); WR32(p + 8, CMD_SYS | 8); WR32(p + 12, 0);
    WR32(p + 0x10, RD32(pkt + 0x10)); WR32(p + 0x14, RD32(pkt + 0x14)); WR32(p + 0x18, RD32(pkt + 0x18)); WR32(p + 0x1C, RD32(pkt + 0x1C));
    WR32(p + 0x20, cid2); WR32(p + 0x24, sd); WR32(p + 0x28, sd ? RD32(sd + SD_BUF) : 0); WR32(p + 0x2C, sd ? RD32(sd + 0x14) : 0);
    S0Item it = { p, 0, 0x30 };
    refresh_eebuf(); it.dst = g_ee_cmdbuf;
    if (g_ee_cmdbuf) sif0_send(&it, 1);
}

/* a packet from the EE arrived in the command buffer */
static void cmd_packet(uint32_t pkt) {
    uint32_t cid = RD32(pkt + 8), opt = RD32(pkt + 12);
    if (!(cid & CMD_SYS)) {
        if (g_user_tab && cid < g_user_n && RD32(g_user_tab + 8 * cid)) iop_call_guest(RD32(g_user_tab + 8 * cid), pkt, RD32(g_user_tab + 8 * cid + 4), 0, 0);
        else LOG("iop: SIF command %08X has no handler", cid);
        return;
    }
    switch (cid) {
    case CMD_SYS | 1: { uint32_t i = RD32(pkt + 0x10); if (i < 32) g_sreg[i] = RD32(pkt + 0x14); break; }
    case CMD_SYS | 2:
        if (opt == 1) {   /* the EE says the handshake is done: tell it, through its software register 0 (RPC ready) */
            uint32_t p = stage_pkt(0x20);
            WR32(p + 0x10, 0); WR32(p + 0x14, 1);
            send_cmd(CMD_SYS | 1, p, 0x18, 0, 0, 0);
        }
        break;
    case CMD_SYS | 3: {   /* RESET_CMD: arglen, mode, the argument string */
        char arg[96]; iop_cstr(pkt + 0x18, arg, sizeof arg);
        LOG("iop: the EE asked for an IOP reset: \"%s\"", arg);
        iop_reset_request(arg);
        break;
    }
    case CMD_SYS | 9: {   /* RPC bind: client at +0x1C, server id at +0x20 */
        uint32_t sd = find_server(RD32(pkt + 0x20));
        if (!sd) LOG("iop: SIF RPC bind to server %08X: there is none", RD32(pkt + 0x20));
        LOGN(2, "iop: SIF RPC bind %08X -> %s", RD32(pkt + 0x20), sd ? "ok" : "none");
        send_end(pkt, CMD_SYS | 9, sd);
        break;
    }
    case CMD_SYS | 0xA: {   /* RPC call */
        uint32_t sd = RD32(pkt + 0x34);
        if (!sd || !RD32(sd + SD_BASE)) { LOG("iop: SIF RPC call to a server that does not exist (%08X)", sd); break; }
        WR32(sd + SD_CLIENT, RD32(pkt + 0x1C)); WR32(sd + SD_PKT, RD32(pkt + 0x14)); WR32(sd + SD_RPCNO, RD32(pkt + 0x20)); WR32(sd + SD_SIZE, RD32(pkt + 0x24));
        WR32(sd + SD_RECV, RD32(pkt + 0x28)); WR32(sd + SD_RSIZE, RD32(pkt + 0x2C)); WR32(sd + SD_RMODE, RD32(pkt + 0x30)); WR32(sd + SD_RID, RD32(pkt + 0x10)); WR32(sd + 0x18, RD32(pkt + 0x18));
        LOGN(2, "iop: SIF RPC call %08X function %u (%u bytes)", RD32(sd + SD_SID), RD32(pkt + 0x20), RD32(pkt + 0x24));
        WR32(sd + SD_NEXT, 0);
        uint32_t qd = RD32(sd + SD_BASE);
        if (RD32(qd + QD_START)) WR32(RD32(qd + QD_END) + SD_NEXT, sd); else WR32(qd + QD_START, sd);
        WR32(qd + QD_END, sd);
        thr_wake_wait(WTYPE_RPC, (int)qd);
        break;
    }
    default:
        if (g_sys_tab && (cid & 0xFFFF) < g_sys_n && RD32(g_sys_tab + 12 * (cid & 0xFFFF))) iop_call_guest(RD32(g_sys_tab + 12 * (cid & 0xFFFF)), pkt, RD32(g_sys_tab + 12 * (cid & 0xFFFF) + 4), 0, 0);
        else LOG("iop: SIF system command %08X is not handled", cid);
    }
}
/* SIF1 DMA complete (the EE's tag had the IRQ flag): the command buffer holds a packet */
static void sif1_irq(uint32_t arg) {
    (void)arg;
    sif_arm_sif1();
    if (g_sif1cb) iop_call_guest(g_sif1cb, g_sif1arg, 0, 0, 0);
    else if (g_sifcmd_up) cmd_packet(g_cmdbuf);
}
void sif_init_sifcmd(void) {
    g_cmdbuf = sys_kzalloc(0x100);
    memset(g_sreg, 0, sizeof g_sreg); g_user_tab = g_sys_tab = g_user_n = g_sys_n = 0; g_nq = 0; g_ee_cmdbuf = 0;
    g_cont_stub = hle_new_trap(h_rpc_cont);
    hle_lib("sifcmd", 0x101, g_sifcmd);
    g_loop_stub_addr = lib_fn("sifcmd", 22);
    h_sc_init();
}

/* ---- RPC servers written in C: the server function is a trap stub registered through the SIFCMD library */
typedef struct Server { uint32_t sid, res; } Server;
static uint32_t h_cdv_null(void);
static void rpc_register_server(uint32_t sid, HleFn fn, Server *s) {
    uint32_t qd = sys_kzalloc(0x20), sd = sys_kzalloc(0x48), buf = sys_kzalloc(fn == h_cdv_null ? 0x400 : 0x2000), cbuf = sys_kzalloc(0x100);
    s->sid = sid; s->res = sys_kzalloc(0x40);
    uint32_t f = hle_new_trap(fn);
    if (!lib_fn("sifcmd", 17)) { LOG("iop: no SIFCMD library: the RPC server %08X is not started", sid); return; }
    int tid = thr_create(lib_fn("sifcmd", 22), 0x30, 0x1000, 0, "rpc");
    uint32_t a1[2] = { qd, (uint32_t)(tid > 0 ? tid : 0) };
    iop_call_guest_n(lib_fn("sifcmd", 19), 2, a1);
    uint32_t a2[7] = { sd, sid, f, buf, 0, cbuf, qd };
    iop_call_guest_n(lib_fn("sifcmd", 17), 7, a2);
    if (tid > 0) thr_start(tid, qd, 0);
}

/* -- FILEIO (0x80000001): argument layouts as the EE library sends them */
typedef struct Fd { int used, kind; FILE *f; uint32_t lsn, size, pos; uint8_t *mem; } Fd;
static Fd g_fd[32];
static Server g_fio;
static int path_open(const char *path, int mode) {
    int fd = 3;
    while (fd < 32 && g_fd[fd].used) fd++;
    if (fd >= 32) return -24;
    Fd *f = &g_fd[fd];
    memset(f, 0, sizeof *f);
    if (!strncasecmp(path, "host", 4) && strchr(path, ':')) {
        const char *p = strchr(path, ':') + 1;
        const char *m = (mode & 3) == 1 ? "rb" : (mode & 0x400) ? "w+b" : "r+b";
        f->f = fopen(p, m);
        if (!f->f && (mode & 0x200)) f->f = fopen(p, "w+b");
        if (!f->f) return -2;
        f->kind = 1;
    } else if (!strncasecmp(path, "cdrom", 5) || !strncasecmp(path, "cdfs", 4)) {
        uint32_t lsn, sz;
        if (!ps2_disc_find(strchr(path, ':') + 1, &lsn, &sz)) return -2;
        f->kind = 2; f->lsn = lsn; f->size = sz;
    } else if (!strncasecmp(path, "rom0:", 5)) {
        uint8_t *d; uint32_t sz;
        if (file_load_whole(path, &d, &sz) < 0) return -2;
        f->kind = 3; f->mem = d; f->size = sz;
    } else return -2;
    f->used = 1;
    return fd;
}
static int fd_read(Fd *f, uint8_t *out, uint32_t n) {
    if (f->kind == 1) return (int)fread(out, 1, n, f->f);
    if (f->pos >= f->size) return 0;
    if (n > f->size - f->pos) n = f->size - f->pos;
    if (f->kind == 3) { memcpy(out, f->mem + f->pos, n); f->pos += n; return (int)n; }
    uint32_t first = f->pos / 2048, last = (f->pos + n - 1) / 2048, cnt = last - first + 1;
    uint8_t *tmp = malloc((size_t)cnt * 2048);
    if (!ps2_disc_read(f->lsn + first, (int)cnt, tmp)) { free(tmp); return -5; }
    memcpy(out, tmp + f->pos % 2048, n);
    free(tmp);
    f->pos += n;
    return (int)n;
}
static uint32_t h_fileio(void) {
    uint32_t fno = ARG(0), buf = ARG(1);
    int32_t r = 0;
    switch (fno) {
    case 0: { char path[260]; iop_cstr(buf + 4, path, sizeof path); r = path_open(path, (int)RD32(buf)); if (r < 0) LOG("iop: FILEIO open %s failed", path); break; }
    case 1: { uint32_t fd = RD32(buf); if (fd < 32 && g_fd[fd].used) { if (g_fd[fd].f) fclose(g_fd[fd].f); free(g_fd[fd].mem); g_fd[fd].used = 0; } else r = -9; break; }
    case 2: {   /* read(fd, ptr, size) into EE memory */
        uint32_t fd = RD32(buf), ptr = RD32(buf + 4), n = RD32(buf + 8);
        if (fd >= 32 || !g_fd[fd].used) { r = -9; break; }
        uint8_t *tmp = malloc(n ? n : 1);
        r = fd_read(&g_fd[fd], tmp, n);
        for (int i = 0; i < r; i++) ee_wr(ptr + (uint32_t)i, 1, tmp[i]);
        free(tmp);
        break;
    }
    case 3: {   /* write(fd, ptr, size): stdout and stderr are the console, files are host files */
        uint32_t fd = RD32(buf), ptr = RD32(buf + 4), n = RD32(buf + 8);
        r = (int32_t)n;
        if (fd == 1 || fd == 2) for (uint32_t i = 0; i < n; i++) ee_tty_putc((int)ee_rd(ptr + i, 1));
        else if (fd < 32 && g_fd[fd].used && g_fd[fd].kind == 1) { for (uint32_t i = 0; i < n; i++) fputc((int)ee_rd(ptr + i, 1), g_fd[fd].f); }
        else r = -9;
        break;
    }
    case 4: {   /* lseek(fd, offset, whence) */
        uint32_t fd = RD32(buf); int32_t off = (int32_t)RD32(buf + 4), wh = (int32_t)RD32(buf + 8);
        if (fd >= 32 || !g_fd[fd].used) { r = -9; break; }
        Fd *f = &g_fd[fd];
        if (f->kind == 1) { fseek(f->f, off, wh == 0 ? SEEK_SET : wh == 1 ? SEEK_CUR : SEEK_END); r = (int32_t)ftell(f->f); }
        else { int64_t np = wh == 0 ? off : wh == 1 ? (int64_t)f->pos + off : (int64_t)f->size + off; if (np < 0) np = 0; f->pos = (uint32_t)np; r = (int32_t)f->pos; }
        break;
    }
    case 255: break;   /* initialisation */
    default: LOG("iop: FILEIO function %u is not implemented", fno); r = -1; break;
    }
    WR32(g_fio.res, (uint32_t)r);
    return g_fio.res;
}
void sif_init_fileio(void) { memset(g_fd, 0, sizeof g_fd); rpc_register_server(0x80000001u, h_fileio, &g_fio); }

/* -- IOP heap (0x80000003) */
static Server g_heap;
static uint32_t h_ioheap(void) {
    uint32_t fno = ARG(0), buf = ARG(1), r = 0;
    switch (fno) {
    case 1: r = sys_alloc(RD32(buf), 0, 0); break;
    case 2: r = (uint32_t)sys_free(RD32(buf)); break;
    case 4: r = sys_total_free(); break;
    case 5: r = sys_max_free(); break;
    default: LOG("iop: IOP heap function %u is not implemented", fno); break;
    }
    WR32(g_heap.res, r);
    return g_heap.res;
}

/* -- LOADFILE (0x80000006). The argument layouts follow the ps2sdk EE library: path at +8, arguments at +260 */
static Server g_lf;
static int g_lf_tid;
static void lf_start_done(int modid, int ret, void *ud) {
    (void)ud;
    WR32(g_lf.res, (uint32_t)modid); WR32(g_lf.res + 4, (uint32_t)ret);
    if (ret < 0) WR32(g_lf.res, (uint32_t)ret);
    thr_release(g_lf_tid, g_lf.res);
}
static uint32_t load_elf_to_ee(const char *path) {
    uint8_t *d; uint32_t sz;
    int r = file_load_whole(path, &d, &sz);
    if (r < 0) return (uint32_t)r;
    uint32_t phoff = *(uint32_t *)(d + 28), entry = *(uint32_t *)(d + 24);
    uint16_t phnum = *(uint16_t *)(d + 44), phent = *(uint16_t *)(d + 42);
    for (int i = 0; i < phnum; i++) {
        uint8_t *ph = d + phoff + (uint32_t)i * phent;
        uint32_t type = *(uint32_t *)ph, off = *(uint32_t *)(ph + 4), va = *(uint32_t *)(ph + 8), fs = *(uint32_t *)(ph + 16), ms = *(uint32_t *)(ph + 20);
        if (type != 1) continue;
        uint8_t *dst = ee_ptr(va, ms);
        if (!dst || (uint64_t)off + fs > sz) continue;
        memcpy(dst, d + off, fs); memset(dst + fs, 0, ms - fs);
    }
    free(d);
    return entry;
}
/* The version tag is the 4 digits after "PsIIloadfile" in the LOADFILE module of the booted image (an SDK 2.2.1 image says
 * "2210", an SDK 2.4.3 image "2430"; each SDK's EE library accepts only its own). No image, or no tag in it: "2210". */
static uint32_t lf_version_tag(void) {
    static const char key[] = "PsIIloadfile";
    const uint32_t klen = sizeof key - 1;
    uint32_t sz; const uint8_t *d = rom_file_lookup("LOADFILE", &sz);
    for (uint32_t i = 0; d && i + klen + 4 <= sz; i++) {
        if (memcmp(d + i, key, klen)) continue;
        const uint8_t *t = d + i + klen;
        if (t[0] >= '0' && t[0] <= '9' && t[1] >= '0' && t[1] <= '9' && t[2] >= '0' && t[2] <= '9' && t[3] >= '0' && t[3] <= '9')
            return (uint32_t)t[0] | (uint32_t)t[1] << 8 | (uint32_t)t[2] << 16 | (uint32_t)t[3] << 24;
    }
    return 0x30313232u;   /* "2210" */
}
static uint32_t h_loadfile(void) {
    uint32_t fno = ARG(0), buf = ARG(1);
    char path[260];
    g_lf_tid = thr_current();
    WR32(g_lf.res, 0); WR32(g_lf.res + 4, 0);
    switch (fno) {
    case 0: case 4: {   /* load and start a module from a file */
        uint32_t arglen = RD32(buf);
        iop_cstr(buf + 8, path, sizeof path);
        int id = mod_load_file_start(path, arglen, (const char *)iop_ptr(buf + 260, arglen ? arglen : 1), lf_start_done, NULL);
        if (id < 0) { WR32(g_lf.res, (uint32_t)id); break; }
        return (uint32_t)thr_wait_cur(WTYPE_LF, 0);   /* released with the result when the module's start function returns */
    }
    case 6: {   /* a module image the EE put in IOP memory */
        uint32_t ptr = RD32(buf), arglen = RD32(buf + 4), top = sys_block_top(ptr);
        uint32_t size = top ? sys_block_size(top) - (ptr - top) : 0x10000;
        uint8_t *img = iop_ptr(ptr, size);
        int id = img ? mod_load_image(img, size, "memory") : KE_ILLEGAL_OBJECT;
        if (id < 0) { WR32(g_lf.res, (uint32_t)id); break; }
        uint32_t am = 0;
        if (arglen) { am = sys_alloc(arglen, 0, 0); if (am) memcpy(iop_ram() + am, iop_ptr(buf + 8, arglen), arglen); }
        int r = mod_start(id, arglen, am, lf_start_done, NULL);
        if (am) sys_free(am);
        if (r < 0) { WR32(g_lf.res, (uint32_t)r); break; }
        return (uint32_t)thr_wait_cur(WTYPE_LF, 0);
    }
    case 1: case 5: {   /* load an ELF into EE memory: result = entry point, then gp */
        iop_cstr(buf + 8, path, sizeof path);
        uint32_t e = load_elf_to_ee(path);
        WR32(g_lf.res, e); WR32(g_lf.res + 4, 0);
        break;
    }
    case 7: WR32(g_lf.res, (uint32_t)mod_stop_unload((int)RD32(buf))); break;
    case 8: WR32(g_lf.res, (uint32_t)mod_stop_unload((int)RD32(buf))); break;
    case 9: iop_cstr(buf + 8, path, sizeof path); WR32(g_lf.res, (uint32_t)mod_find(path)); break;
    case 255: WR32(g_lf.res, lf_version_tag()); break;   /* initialisation: the reply is the LOADFILE version tag; the EE library refuses to load modules from any other */
    default: LOG("iop: LOADFILE function %u is not implemented", fno); break;
    }
    return g_lf.res;
}
void sif_init_loadfile(void) {
    rpc_register_server(0x80000006u, h_loadfile, &g_lf);
    rpc_register_server(0x80000003u, h_ioheap, &g_heap);
}

/* -- the ROM's CDVD servers (0x80000592-0x8000059A) answer every call with zeros until the disc's own CDVDFSV replaces them */
static Server g_cdv[9];
static uint32_t g_zero;
static uint32_t h_cdv_null(void) {
    static uint32_t seen[32]; static int n;
    int tid = thr_current();
    uint32_t sid = tid > 0 && tid < 128 ? RD32(g_rpc_sd[tid] + SD_SID) : 0, key = (sid << 8) ^ ARG(0);
    int dup = 0;
    for (int i = 0; i < n; i++) if (seen[i] == key) dup = 1;
    if (!dup && n < 32) { seen[n++] = key; LOG("iop: CDVD server %08X function %u: the built-in stand-in answers zero", sid, ARG(0)); }
    return g_zero;
}
void sif_init_cdvdstub(void) {
    g_zero = sys_kzalloc(0x2000);
    for (int i = 0; i < 9; i++) rpc_register_server(0x80000592u + (uint32_t)i, h_cdv_null, &g_cdv[i]);
}

/* ---- libraries for modules that import them (the real ones are not in the ROM image the EE loads from) */
static uint32_t h_adddrv(void) { char n[40]; uint32_t dev = ARG(0); iop_cstr(RD32(dev), n, sizeof n); LOG("iop: device driver %s added", n); return 0; }
static HleExp g_ioman[] = { { 20, h_adddrv }, { 21, hle_noop }, { 0, NULL } };
void sif_init_ioman(void) { hle_lib("ioman", 0x101, g_ioman); }
/* IOMAN's built-in console is registered with it right after, by the tty driver of STDIO */
static HleExp g_modload[] = { { 3, hle_noop }, { 0, NULL } };
void sif_init_modload(void) { hle_lib("modload", 0x101, g_modload); }
/* rom0: and tty: as IOMAN devices (iop_device_t: name, type, version, desc, ops; iop_file_t: mode, unit, device, privdata) */
typedef struct RomFile { int used; const uint8_t *d; uint32_t size, pos; char name[64]; } RomFile;   /* name: to find d again after a state is loaded */
static RomFile g_rf[16];
static uint32_t h_dev_ok(void) { return 0; }
static uint32_t h_dev_err(void) { return (uint32_t)-5; }
static uint32_t h_rom_open(void) {
    char name[64]; iop_cstr(ARG(1), name, sizeof name);
    uint32_t sz; const uint8_t *d = rom_file_lookup(name, &sz);
    if (!d) { LOG("iop: rom0:%s does not exist", name); return (uint32_t)-2; }
    for (int i = 0; i < 16; i++) if (!g_rf[i].used) { g_rf[i] = (RomFile){ 1, d, sz, 0, { 0 } }; strncpy(g_rf[i].name, name, sizeof g_rf[i].name - 1); WR32(ARG(0) + 12, (uint32_t)i + 1); return 0; }
    return (uint32_t)-24;
}
static RomFile *rom_of(void) { uint32_t i = RD32(ARG(0) + 12); return i >= 1 && i <= 16 && g_rf[i - 1].used ? &g_rf[i - 1] : NULL; }
static uint32_t h_rom_close(void) { RomFile *r = rom_of(); if (r) r->used = 0; return 0; }
static uint32_t h_rom_read(void) {
    RomFile *r = rom_of(); uint32_t n = ARG(2);
    if (!r) return (uint32_t)-9;
    if (r->pos >= r->size) return 0;
    if (n > r->size - r->pos) n = r->size - r->pos;
    uint8_t *p = iop_ptr(ARG(1), n);
    if (p) memcpy(p, r->d + r->pos, n);
    r->pos += n;
    return n;
}
static uint32_t h_rom_lseek(void) {
    RomFile *r = rom_of(); int32_t off = (int32_t)ARG(1), wh = (int32_t)ARG(2);
    if (!r) return (uint32_t)-9;
    int64_t np = wh == 0 ? off : wh == 1 ? (int64_t)r->pos + off : (int64_t)r->size + off;
    if (np < 0) np = 0;
    r->pos = (uint32_t)np;
    return r->pos;
}
static uint32_t h_tty_write(void) {
    uint32_t n = ARG(2); char b[300]; uint32_t k = n < 299 ? n : 299;
    for (uint32_t i = 0; i < k; i++) b[i] = (char)iop_rd(ARG(1) + i, 1);
    b[k] = 0; hle_console_put(b);
    return n;
}
static void add_device(const char *name, uint32_t type, const char *desc, const HleFn ops[17]) {
    uint32_t dev = sys_kzalloc(0x20), tab = sys_kzalloc(17 * 4), nm = sys_kzalloc(16), ds = sys_kzalloc(48);
    strncpy((char *)iop_ram() + nm, name, 15); strncpy((char *)iop_ram() + ds, desc, 47);
    for (int i = 0; i < 17; i++) WR32(tab + 4u * (uint32_t)i, hle_new_trap(ops[i]));
    WR32(dev, nm); WR32(dev + 4, type); WR32(dev + 8, 0x101); WR32(dev + 12, ds); WR32(dev + 16, tab);
    if (!lib_fn("ioman", 20)) { LOG("iop: no IOMAN: the %s device is not added", name); return; }
    uint32_t a[1] = { dev };
    iop_call_guest_n(lib_fn("ioman", 20), 1, a);
}
void sif_init_romdrv(void) {
    static const HleFn ops[17] = { h_dev_ok, h_dev_ok, h_dev_err, h_rom_open, h_rom_close, h_rom_read, h_dev_err, h_rom_lseek, h_dev_err, h_dev_err, h_dev_err, h_dev_err, h_dev_err, h_dev_err, h_dev_err, h_dev_err, h_dev_err };
    memset(g_rf, 0, sizeof g_rf);
    add_device("rom", 0x10, "ROM file driver", ops);
}
void sif_init_ttydrv(void) {
    static const HleFn ops[17] = { h_dev_ok, h_dev_ok, h_dev_err, h_dev_ok, h_dev_ok, h_dev_err, h_tty_write, h_dev_err, h_dev_err, h_dev_err, h_dev_err, h_dev_err, h_dev_err, h_dev_err, h_dev_err, h_dev_err, h_dev_err };
    add_device("tty", 0x03, "TTY via SIO", ops);
}

/* ---- save states */
static const HleExp k_sif_fns[] = {
    { 1, h_rpc_cont }, { 2, h_fileio }, { 3, h_ioheap }, { 4, h_loadfile }, { 5, h_cdv_null }, { 6, h_dev_ok }, { 7, h_dev_err },
    { 8, h_rom_open }, { 9, h_rom_close }, { 10, h_rom_read }, { 11, h_rom_lseek }, { 12, h_tty_write }, { 0, NULL }
};
void sif_hle_fn_tables(void) { hle_fn_table("hlesif", k_sif_fns); }
void (*sif_lf_done_fn(void))(int, int, void *) { return lf_start_done; }
void (*sif_sif1_irq_fn(void))(uint32_t) { return sif1_irq; }

/* SIFMAN/SIFCMD state, the RPC servers, FILEIO's open files (a rom0: file's bytes are stored; a host: file cannot
 * be and is closed, with a log line) and the ROM driver's open files (found again by name) */
void iop_hle_sif_state(StIO *s) {
    ST(s, g_cmdbuf); ST(s, g_ee_cmdbuf); ST(s, g_sreg); ST(s, g_sifman_up); ST(s, g_sifcmd_up); ST(s, g_sif1cb); ST(s, g_sif1arg);
    ST(s, g_user_tab); ST(s, g_user_n); ST(s, g_sys_tab); ST(s, g_sys_n); ST(s, g_cont_stub);
    ST(s, g_sq); ST(s, g_sqn); ST(s, g_sid); ST(s, g_sdone); ST(s, g_scur); ST(s, g_srun);
    ST(s, g_tagring); ST(s, g_tagpos); ST(s, g_pktring); ST(s, g_pktpos);
    ST(s, g_queues); ST(s, g_nq); ST(s, g_rpc_sd); ST(s, g_rpc_ra); ST(s, g_loop_stub_addr);
    ST(s, g_fio); ST(s, g_heap); ST(s, g_lf); ST(s, g_lf_tid); ST(s, g_cdv); ST(s, g_zero);
    for (int i = 0; i < 32; i++) {
        Fd *f = &g_fd[i];
        int32_t used = f->used, kind = f->kind;
        if (!st_loading(s) && used && kind == 1) { LOG("state: FILEIO host file %d is open: it is not part of the state", i); used = 0; }
        if (st_loading(s)) {
            if (f->used && f->f) fclose(f->f);
            if (f->used) free(f->mem);
            memset(f, 0, sizeof *f);
        }
        ST(s, used); ST(s, kind); ST(s, f->lsn); ST(s, f->size); ST(s, f->pos);
        if (used && kind == 3) {
            if (st_loading(s)) {
                if (s->err) return;
                f->mem = malloc(f->size ? f->size : 1);
                if (!f->mem) { st_fail(s, "out of memory"); return; }
            }
            st_io(s, f->mem, f->size);
        }
        if (st_loading(s)) { f->used = used; f->kind = kind; }
    }
    for (int i = 0; i < 16; i++) {
        RomFile *r = &g_rf[i];
        ST(s, r->used); ST(s, r->size); ST(s, r->pos); ST(s, r->name);
        if (st_loading(s)) {
            uint32_t sz = 0;
            r->name[sizeof r->name - 1] = 0;
            r->d = r->used ? rom_file_lookup(r->name, &sz) : NULL;
            if (r->used && !r->d) { LOG("state: rom0:%s is not there any more", r->name); r->used = 0; }
        }
    }
}
