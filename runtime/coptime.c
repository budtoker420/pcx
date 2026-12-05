/* Coprocessor and multiply/divide timing. On by default: pcx.ini [timing]
 * cop = 0 or PSX_TIMING_COP=0 turn it off, and then the CPU runs exactly as
 * before the setting existed (every operation finished at once).
 *
 * Sources: psx-spx (CPU Specifications, multiply/divide; GTE, command list
 * and "GTE Load Delay Slots") and the IDT R30xx Family Software Reference
 * Manual (MTHI/MTLO, Table 13.1). ps1-tests has no console results for
 * these times.
 *
 *   MULT/MULTU  6 cycles if rs is 0-7FFh (MULT: -800h-7FFh), 9 up to
 *               FFFFFh (MULT: -100000h-FFFFFh), else 13. DIV/DIVU 36.
 *               MFHI/MFLO before the result is ready stop the CPU until
 *               it is. MTHI/MTLO do not wait (they are not interlocked) and
 *               the operation goes on; a new MULT/DIV does not wait either
 *               and replaces the one in progress (starting takes one cycle).
 *               HI/LO keep the values PCX always gave them: the R30xx
 *               manual calls the companion register undefined after an
 *               MTHI/MTLO that follows a MULT/DIV before its result is read.
 *   GTE         RTPS 15, RTPT 23, NCLIP 8, OP 6, DPCS 8, INTPL 8, MVMVA 8,
 *               NCDS 19, CDP 13, NCDT 44, NCCS 17, CC 11, NCS 14, NCT 30,
 *               SQR 5, DCPL 8, DPCT 17, AVSZ3 5, AVSZ4 6, GPF 5, GPL 5,
 *               NCCT 39. Command numbers psx-spx marks N/A take no time
 *               (unknown). A register read (MFC2, CFC2, SWC2) or a new
 *               command while one runs stops the CPU until it ends. Writes
 *               (MTC2, CTC2, LWC2) do not wait; psx-spx names only reads.
 *
 * Not documented, so assumed: GTE times count from the end of the command
 * instruction, as psx-spx describes for MULT/DIV. Not modelled: translated
 * (recompiled) code, which has none of these waits. */
#include "coptime.h"

int g_timing_cop = 1;
uint64_t g_md_end, g_gte_end;

const uint8_t g_gte_cycles[64] = {
    [0x01] = 15, [0x06] = 8,  [0x0C] = 6,  [0x10] = 8,  [0x11] = 8,  [0x12] = 8,
    [0x13] = 19, [0x14] = 13, [0x16] = 44, [0x1B] = 17, [0x1C] = 11, [0x1E] = 14,
    [0x20] = 30, [0x28] = 5,  [0x29] = 8,  [0x2A] = 17, [0x2D] = 5,  [0x2E] = 6,
    [0x30] = 23, [0x3D] = 5,  [0x3E] = 5,  [0x3F] = 39,
};
