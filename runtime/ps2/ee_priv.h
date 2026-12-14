/* Shared by ee_cpu.c, ee_block.c and ee_mem.c: the memory fast paths, and the code-page bitmap the block cache
 * (ee_block.c) uses to notice that guest code was overwritten. Never includes psx.h. */
#pragma once
#include <string.h>
#include "ee.h"

extern uint32_t g_ee_ipc;       /* address of the instruction being executed */

/* Which words of main RAM cached code was built from: one byte per 32-bit word (bit 0, EE_CODE_BLOCK: a block of
 * ee_block.c; bits 1-7: how many recompiled blocks of ee_jit.c, in steps of EE_CODE_JIT), and per 4 KB page the
 * OR of those flags for any word in it. Word-exact, so data that sits next to code (common: constants and
 * variables between functions) can be written without dropping the code. */
enum { EE_CODE_BLOCK = 1, EE_CODE_JIT = 2 };
extern uint8_t g_ee_code_map[(32u << 20) / 4];
extern uint8_t g_ee_code_pg[(32u << 20) / 4096];

void ee_code_dirty(void);                              /* guest code changed: drop every cached block; a running block stops after the instruction */
void ee_code_range(uint32_t off, uint32_t len);        /* RAM offset range written: drops what was built from it */
void ee_code_hit(uint32_t off, uint32_t len);          /* a write touched marked words: drops what was built from them */
static __forceinline void ee_code_wr(uint32_t off, int size) {   /* an aligned access of at most 16 bytes */
    const uint8_t *m = g_ee_code_map + (off >> 2);
    uint32_t v = size <= 4 ? m[0] : size == 8 ? (uint32_t)(m[0] | m[1]) : (uint32_t)(m[0] | m[1] | m[2] | m[3]);
    if (v) ee_code_hit(off, (uint32_t)size);
}

/* Fast path for main RAM. It applies when the address is in kuseg, kseg0 or kseg1 (top nibble 0, 2, 8 or A:
 * bits 30, 28 and 27-25 clear) and the access lies inside the 32 MB: that is exactly what ee_mem.c's address
 * translation gives for M_RAM, so the result is the same as the general path (ee_rd, ee_wr, ee_fetch). */
static __forceinline uint8_t *ee_ram_ptr(uint32_t va, int size) {
    if ((va & 0x5E000000u) == 0 && (va & 0x01FFFFFFu) <= 0x02000000u - (uint32_t)size) return g_ee_ram + (va & 0x01FFFFFFu);
    return NULL;
}
/* The access size is a switch, not a memcpy of a variable length: that was a library call, and building the
 * value in a zeroed temporary and loading it back stalled on store forwarding. */
static __forceinline int ee_rd_ok(uint32_t a, int size, uint64_t *v) {
    uint8_t *p;
    if (a & (size - 1)) { ee_exception(4, a); g_ee.exc = 1; return 0; }
    if ((p = ee_ram_ptr(a, size)) != NULL) {
        switch (size) {
        case 1: *v = *p; break;
        case 2: { uint16_t t; memcpy(&t, p, 2); *v = t; break; }
        case 4: { uint32_t t; memcpy(&t, p, 4); *v = t; break; }
        default: { uint64_t t; memcpy(&t, p, 8); *v = t; break; }
        }
        return 1;
    }
    *v = ee_rd(a, size);
    return 1;
}
static __forceinline int ee_wr_ok(uint32_t a, int size, uint64_t v) {
    uint8_t *p;
    if (a & (size - 1)) { ee_exception(5, a); g_ee.exc = 1; return 0; }
    if ((p = ee_ram_ptr(a, size)) != NULL) {
        switch (size) {
        case 1: *p = (uint8_t)v; break;
        case 2: { uint16_t t = (uint16_t)v; memcpy(p, &t, 2); break; }
        case 4: { uint32_t t = (uint32_t)v; memcpy(p, &t, 4); break; }
        default: memcpy(p, &v, 8); break;
        }
        ee_code_wr((uint32_t)(p - g_ee_ram), size);
        return 1;
    }
    ee_wr(a, size, v);
    return 1;
}

/* ee_cpu.c, for the block cache and the recompiler */
void ee_exec_op(uint32_t op);                          /* one instruction through the general interpreter (g_ee_ipc and pc/npc set by the caller) */
int ee_loop_hit(EE *e, uint32_t b, uint32_t t, int n); /* a backward branch was executed: see loop_hit() in ee_cpu.c */
typedef struct EELoopHits { uint32_t t, b; int hits; } EELoopHits;
extern EELoopHits g_ee_loop_hits;                      /* the backward branch taken last and how often in a row (ee_loop_hit) */
void ee_mmi(uint32_t op);                              /* the MMI opcode group */
int ee_ref_steps(int k, int n, int spin);              /* run k instructions one at a time as ee_run_slice does (n left in the slice); returns n */

/* ee_jit.c: the recompiler */
int ee_jit_enabled(int spin);                          /* 1 if it runs (PCX_EE_INTERP=1: no); spin: loop skipping is on */
int ee_jit_run(int *n);                                /* 1 ran blocks, 0 nothing here for it, -1 the next block does not fit in the n left */
void ee_jit_flush(void);                               /* drop every recompiled block */
void ee_jit_invalidate(uint32_t off, uint32_t len);    /* RAM [off, off + len) was written: drop the blocks built from it */

/* ee_block.c: the block cache */
struct Block;
int ee_block_enabled(void);
const struct Block *ee_block_find(uint32_t pc);        /* the block starting at pc (compiled if needed), NULL if pc is not in main RAM */
int ee_block_size(const struct Block *b);              /* instructions the block can execute at most */
int ee_block_steps(const struct Block *b);             /* 1 if the block is "run one instruction the old way" */
int ee_block_run(const struct Block *b, int n, int spin);   /* run it; returns the instructions left of n */
