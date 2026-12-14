/* EE loop skipping: see ee_loop.c. Never includes psx.h. */
#pragma once
#include "ee.h"

#define EE_LOOP_MAXPATH 48
typedef struct EELoopPath {
    uint32_t pc[EE_LOOP_MAXPATH], op[EE_LOOP_MAXPATH];   /* the instructions of one iteration, in the order they were executed */
    int len;
} EELoopPath;

/* One iteration of a loop was just executed (path[0] is the delay slot of the closing backward branch, the last
 * entry that branch again); s0 are the general registers before that iteration, g_ee.r now. If the next
 * iterations can be proven to repeat the same path with every register and memory word changing by a constant
 * per iteration, up to max_iters of them are applied to the registers and memory and the number done is
 * returned (0: not understood; -1: understood but about to leave the loop; nothing changed). The caller adds the cycles. */
int ee_loop_skip(const EELoopPath *p, const Reg128 *s0, int max_iters);
/* The backward branch from b to t was just taken again (its delay slot is next) with n instructions left in the
 * slice. If a loop ee_loop_skip proved earlier (one that stores nothing) is provably in the same run, its next
 * iterations (at most n / len, at least two) are applied to the registers and their number returned, with the
 * path length in *len; 0 if not (nothing changed). The caller adds the cycles. */
int ee_loop_again(uint32_t b, uint32_t t, int n, int *len);
