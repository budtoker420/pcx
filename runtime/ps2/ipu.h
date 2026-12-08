/* The Image Processing Unit (IPU): the PlayStation 2's MPEG-2 decoder.
 * Registers at EE 0x10002000-0x1000203F, FIFOs at 0x10007000 (out) and
 * 0x10007010 (in), DMA channels 3 (IPU_FROM) and 4 (IPU_TO). Source: ps2tek
 * (public) and the MPEG-2 standard's published tables (docs/SOURCES.md). */
#pragma once
#include <stdint.h>

void ipu_reset(void);
void ipu_run(int ee_cycles);                    /* advance the running command by this much EE time */
uint32_t ipu_io_rd(uint32_t a);                 /* a = address & 0xFFFF, 0x2000-0x203F (32-bit halves) */
void ipu_io_wr(uint32_t a, uint32_t v);
int ipu_fifo_write(const uint8_t *qw);          /* DMA channel 4: one quadword in, 0 if the input FIFO is full */
int ipu_fifo_read(uint8_t *qw);                 /* DMA channel 3: one quadword out, 0 if the output FIFO is empty */
void ipu_cpu_write(const uint8_t *qw);          /* 128-bit write to 0x10007010 (runs the IPU if the FIFO is full) */
void ipu_cpu_read(uint8_t *qw);                 /* 128-bit read of 0x10007000 (runs the IPU if the FIFO is empty) */
int dmac_ipu_pump(void);                        /* ee_dmac.c: run channels 3 and 4 now; returns the bus cycles used */
uint64_t ipu_ee_clock(void);                    /* ee_mem.c: the EE cycle counter (the IPU's clock for register polling) */
