/* VU0 macro mode: COP2 in the EE (transfers, the VU0 operations, VCALLMS,
 * the branch on VU0 busy lives in ee_cpu.c), LQC2 and SQC2. VU0 shares its
 * registers with micro mode (vu.c). Written from ps2tek (public) and checked
 * against the ps2autotests expectations recorded on real hardware. */
#include <string.h>
#include "ee.h"
#include "ps2_hw.h"
#include "vu.h"

#define R(n) (g_ee.r[n].d[0])

void vu0_cop2(uint32_t op) {
    Vu *u = &g_vu[0];
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, ibit = op & 1;
    vu0_sync();   /* VU0 has run alongside the EE up to this instruction */
    if (rs >= 16) {   /* an operation (and VCALLMS) waits for a running micro program (assumed) */
        int f = op & 63, sh = (op >> 6) & 31;
        vu0_wait();
        if (f == 0x38) { vu_start(0, (int)(((op >> 6) & 0x7FFF) << 3)); return; }   /* VCALLMS */
        if (f == 0x39) { vu_start(0, (int)(u->cmsar << 3)); return; }                /* VCALLMSR */
        if (f < 0x30 || (f >= 0x3C && sh < 12)) vu_macro_upper(op);
        else vu_macro_lower(op);
        return;
    }
    /* The I bit asks for the interlock: QMFC2.I and CFC2.I wait for the running VU0 program to end, QMTC2.I and
     * CTC2.I until it has run a pair with the M bit (or ended; ps2tek's M bit). Without it the transfer happens at
     * once, as a VPU-STAT poll needs. The ps2autotests transfer program encodes "cfc2.i" with bit 0 set and reads
     * TPC after the program's end behind it. */
    if (ibit) { if (rs == 5 || rs == 6) vu0_wait_m(); else vu0_wait(); }
    switch (rs) {
    case 1: if (rt) memcpy(&g_ee.r[rt], u->vf[rd], 16); break;                      /* QMFC2 */
    case 2: if (rt) R(rt) = (uint64_t)(int64_t)(int32_t)vu0_cfc(rd); break;          /* CFC2 */
    case 5: if (rd) memcpy(u->vf[rd], &g_ee.r[rt], 16); break;                       /* QMTC2 */
    case 6: vu0_ctc(rd, (uint32_t)R(rt)); break;                                     /* CTC2 */
    default: LOG("ee: unimplemented COP2 rs=%d", rs); break;
    }
}

void vu0_lqc2(uint32_t op) {
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31;
    Reg128 v;
    vu0_sync(); vu0_wait();   /* LQC2 and SQC2 wait for a running program (assumed) */
    ee_rd128((uint32_t)(R(rs) + (uint32_t)(int32_t)(int16_t)op) & ~15u, &v);
    if (rt) memcpy(g_vu[0].vf[rt], &v, 16);
}

void vu0_sqc2(uint32_t op) {
    int rs = (op >> 21) & 31, rt = (op >> 16) & 31;
    Reg128 v;
    vu0_sync(); vu0_wait();
    memcpy(&v, g_vu[0].vf[rt], 16);
    ee_wr128((uint32_t)(R(rs) + (uint32_t)(int32_t)(int16_t)op) & ~15u, &v);
}
