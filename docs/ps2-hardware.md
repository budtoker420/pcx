# PlayStation 2 hardware coverage (Emotion Engine)

What `runtime/ps2/` implements of the Emotion Engine (EE) and its kernel, as of
round R2. Status: **implemented** (written to the documentation and checked
against recorded real-console output), **partial**, **missing**. Sources are in
[SOURCES.md](SOURCES.md). Nothing here needs, loads or ships a BIOS: kernel calls are
high-level emulated.

## How it is checked

`python -I tools\ps2tests.py <ps2autotests folder> <scratch>` runs each test
program in PCX (`--ps2-elf`, headless) and compares its text output with the
`.expected` file recorded on a real PlayStation 2 (ps2autotests, ISC licence;
not included in this repository).

| Area | Tests | Pass | Notes |
| --- | --- | --- | --- |
| cpu/ee (integer, branches, delay slots, loads/stores, mul/div) | 6 | 6 | |
| cpu/ee_cop0 (performance counters) | 1 | 1 | |
| cpu/ee_fpu | 9 | 9 | |
| cpu/ee_simd (MMI) | 6 | 6 | |
| cpu/vu0_macro | 2 | 2 | COP2 transfers, control registers, LQC2/SQC2, VCALLMS, the integer operations |
| kernel/ee/thread | 8 | 8 | |
| kernel/ee/interrupt | 2 | 2 | INTC and DMAC handler order |
| memory/ee | 1 | 1 | |
| dma/dmac, dma/spr | 5 | 5 | CPCOND, tag interrupts, scratchpad normal/chain/interleave |
| dma/vif | 6 | 6 | VIF0/VIF1 stream, UNPACK, write cycles, modes, masks, i-bit stalls, MSKPATH3 (R4) |
| gs | 4 | 2 | gs/label and gs/signal pass |
| vu (micro mode) | 7 | 6 | branch, fdivdelay, integer, random, clip and the multiply-by-I program pass; efu matches 222 of 223 lines, one ERLENG result is a unit low (see the VU section) |
| **Total** | **55** | **54** | |

## CPU

| Feature | Status | Notes |
| --- | --- | --- |
| 64-bit GPRs, 128-bit access (LQ/SQ), HI/LO/HI1/LO1, SA | implemented | LQ/SQ ignore the low 4 address bits |
| MIPS III/IV integer set, 64-bit ops, LWL/LWR/LDL/LDR/SWL/SWR/SDL/SDR | implemented | |
| MULT/MULTU with a destination register, MULT1/MULTU1, DIV/DIVU/DIV1/DIVU1, MADD/MADDU/MADD1/MADDU1 | implemented | division by zero and INT_MIN / -1 follow the tests |
| Branches, branch likely, delay slots, a branch in a delay slot | implemented | |
| MMI: P(ADD/SUB)(W/H/B) with S and U forms, PADSBH, PCGT/PCEQ/PMAX/PMIN, PABS | implemented | |
| MMI: PEXT/PPAC/PINT/PCPY/PEXE/PEXC/PREV/PROT3W, QFSRV, PSLL/PSRL/PSRA (immediate and variable) | implemented | |
| MMI: PMULT/PMADD/PMSUB W, UW, H; PHMADH/PHMSBH; PDIVW/PDIVUW/PDIVBW; PMFHL/PMTHL; PMFHI/PMFLO/PMTHI/PMTLO; PLZCW | implemented | PMTHL only the LW form; PMFHL.SH saturation per the tests |
| COP0: Status, Cause, EPC, Count, Compare, PRId, Config, EI/DI, ERET, MFC0/MTC0 | partial | Count ticks once per instruction; no interrupts are taken from COP0, but Status IE, EIE (EI/DI), EXL and ERL gate the kernel's interrupt delivery (see Interrupts) |
| COP0 performance counters (MFPS/MTPS/MFPC/MTPC) | implemented | counts processor cycles only |
| TLB (TLBR/TLBWI/TLBWR/TLBP, mapped addresses) | missing | kuseg is identity-mapped to RAM; no TLB exceptions |
| Exceptions (overflow, traps, address error, reserved instruction, break) | partial | raised, logged, and the program stops: there is no handler to run without a BIOS |
| Interrupts (INTC, DMAC, timers) | partial | VBLANK, DMAC (D_STAT status and mask) and timer (INTC 9-12) interrupts run the handlers registered through the kernel, between instruction slices; COP0 does not take interrupts; BC0F/BC0T read the DMAC's CPCOND. A handler (and a SetSyscall routine) runs on the interrupted thread's stack 0x400 (0x100) down, rounded down to 16 bytes (the EE ABI keeps sp 16-byte aligned; the kernel's own handler stack is assumed aligned, not documented): the test disc's SIF command handler copies each packet to its stack with LQ/SQ, and on a stack 8 bytes off it read the command id as 0, dropped an RPC end and its card checks stopped for good. Masking (MIPS III manual, ps2tek COP0): an interrupt is delivered only while Status has IE and EIE set and EXL and ERL clear, and no handler or SetSyscall routine is running (the kernel's own code runs with EXL set; nothing nests). A masked one waits, INTC causes in a pending mask, the DMAC by its level, and is delivered at the next sub-step boundary, in cause order (assumed), at most 500 EE cycles after the EI (checked with a DI/EI program: no VBLANK handler ran during 3 frames of DI, the waiting one ran 285 cycles after EI; before, 2 ran inside the DI). INTC and DMAC lines are levels (ps2tek INTC, DMAC), so one that comes up while handlers run (a DMA a handler starts that is over at once) is taken as the kernel returns to an unmasked thread, before it runs another instruction: waiting for the next sub-step let the PAL disc's thread reach a DI section that clears the VIF1 and GIF D_STAT bits, the batch's last VIF1 interrupt was lost and its attract demo stayed black. With no thread to run, interrupts are taken whatever EIE says (assumed: the kernel's idle loop takes them; Status is not saved per thread). The pending mask is in save states (at the end of `EEKERN`; an older state loads with none waiting) |
| COP2 (VU0 macro mode), LQC2/SQC2, BC2 | implemented | see the VU0 and VU1 section |
| CACHE, PREF, SYNC | implemented | no-ops (no cache model) |
| Cycle timing | missing | one instruction = one cycle; no pipeline, no dual issue |
| Recompiler (`ee_jit.c`) | implemented | blocks (from an address to a branch and its delay slot, an instruction that must end a block (SYSCALL, BREAK, COP0, an FPU compare) or 32 instructions) become x64 code with exactly the interpreter's results: one cycle and one Count tick per instruction, brought up to date before every call out; pc/npc/in_delay as the one-at-a-time loop has them at each call out; a block runs only when the slice has room for all of it, otherwise its first instructions up to the slice end (up to a branch) run as a short block made for that length (kept in a 256K-entry table) and the rest is stepped, so slices end after the same instruction; the loop-skipping hit counter is kept inline after every taken backward branch. Integer ALU, MULT/MULTU, shifts, HI/LO, MFC1/MTC1, branches and jumps (delay slot compiled into both the taken and the not-taken path; BC1x tests the FPU condition bit, BC2x VU0 running; while it runs BC2x goes through the interpreter, which runs VU0 up to the EE's cycle first), loads/stores to main RAM (inline) and the scratchpad, the MMI moves, logic, compares, shifts by a constant, word and halfword minimum and maximum, pack/unpack/reorder ops, PMFHL (LW, UW, LH), PMULTH and PMADDH (SSE2), and COP2 while VU0 is idle (QMFC2/QMTC2 and LQC2/SQC2 as copies; operations, CFC2 and CTC2 call vu.c directly; while VU0 runs every COP2 access, with or without the I bit, goes through the interpreter) are x64; loads from INTC/DMAC registers call `ee_rd` without a state update (plain state, `ee_read_is_pure`); other MMI, FPU arithmetic and DIV call the interpreter's routines; VCALLMS(R), COP2 while VU0 runs, other I/O, LWL/LWR and the like, traps and exceptions call the interpreter for the instruction. Blocks chain through a per-word table of RAM. Overwritten code: the word-exact code map (`ee_priv.h`) counts the blocks built from each word; a store, DMA or loop skip to such a word drops exactly those blocks, and a store from a block ends the run after it. `PCX_EE_INTERP=1` interprets (`ee_block.c`/`ee_cpu.c`); `PCX_EE_CHECK=1` runs each block alone, then, when it only touched EE registers and memory, takes the state back and runs the interpreter over the same instructions, comparing all registers (128 bits), HI/LO, COP0, FPU, cycles, the loop counter, the VU0 registers and every byte stored (none of 1.09 billion blocks of the test disc's first 5000 frames differed); blocks that call out (and VU0 lower macro ops, which can write VU0 memory) are not compared |

## DMAC

| Feature | Status | Notes |
| --- | --- | --- |
| Channel registers CHCR, MADR, QWC, TADR, ASR0/1, SADR (channels 0-9) | implemented | SADR keeps bits 2.. (0x3FF0); the scratchpad channels drop bit 31 of MADR (as measured) |
| D_CTRL, D_PCR, D_SQWC, D_RBSR, D_RBOR, D_STADR, D_ENABLER/D_ENABLEW | implemented | stored and read back; D_CTRL.DMAE=0 or D_ENABLEW bit 16 pauses all transfers; D_CTRL starts with DMAE set (no BIOS to do it) |
| D_STAT (status: write 1 clears; mask: write 1 toggles), DMAC interrupt on INTC bit 1 | implemented | ps2tek: INT1 is a level while status and mask overlap: a bit that is set while the line is already up (a transfer started and finished inside a handler) is served on the next pass; SIS/MEIS/BEIS bits exist, only BEIS (unmapped address) is ever set |
| CPCOND (D_PCR bits 0-9 against D_STAT bits 0-9) for BC0F/BC0T | implemented | matches the recorded behaviour |
| Normal and interleave transfers, channels 8 (SPR_FROM) and 9 (SPR_TO) | implemented | real data movement, SADR wraps in 16 KB; interleave skips on the memory side, MADR advances by transfer+skip per block |
| Source chain: refe, cnt, next, ref, refs, call, ret, end; ASP stack; TTE; TIE with the tag IRQ bit; CHCR tag field | implemented | refs does not stall; TTE sends nothing to the GIF (the test disc's lists carry VIFcodes in the tag's data half and expect the GIF stream to be the data only) and sends the two VIFcodes of the data half to VIF0/VIF1 (the tag is read again later when the VIF's queue is full); TADR is not advanced by end; starting channel 0, 1 or 2 moves up to 128 quadwords at once (code that starts a VU microcode upload and calls VCALLMS a few cycles later relies on the upload having landed); so does channel 4 (up to the IPU's 8-quadword input FIFO): the PAL fighting game starts IPU_TO and stops it a few instructions later to save its registers and the FIFO count, and restarts it only if that saved state holds data |
| Source chain to the scratchpad (channel 9) with TTE | implemented | the 128-bit tag is written into the scratchpad ahead of its data (found from the test disc, not from a hardware test: it builds its gather lists for the scratchpad unpacker this way, and without the tag its layout is shifted by a quadword per packet, which made the unpacker read a garbage count and loop for billions of iterations) |
| Destination chain (channel 8: cnt, cnts, end) | implemented | the tag comes from the scratchpad stream |
| GIF (channel 2) | partial | quadwords go to gif_path3_write while gif_path3_ready; GIF-side timing is the GIF's |
| VIF0, VIF1 (including VIF1 to memory, DIR 0) | implemented | R4: `vif_dma_write` takes up to 8 quadwords per call and pushes and runs the VIF one quadword at a time, stopping when the VIF's queue (4 quadwords VIF0, 8 VIF1) is full (0: the channel retries); the order of pushes and VIF steps is that of one call per quadword. Inside an UNPACK the quadwords it reads whole are pushed together and the VIF runs once after them (a run after each would only unpack the vectors they complete; fewer than 4 words are ever left over, so the queue never fills in between); the quadword that ends the UNPACK is still followed by its own run. Interleave and to-memory: one quadword per call. Reads from RAM leave the code map alone; writes drop code built from what they overwrite |
| IPU_FROM (3), IPU_TO (4) | implemented | R8: one quadword at a time through `ipu_fifo_read` / `ipu_fifo_write`; an empty output FIFO or a full input FIFO stalls the channel (retried). While a command runs, the IPU also calls `dmac_ipu_pump` so the two 8-quadword FIFOs do not limit throughput to one slice per 8 quadwords. Chain mode works on channel 4; channel 3 is normal mode only |
| SIF0/1/2 channels | implemented | see the IOP section |
| MFIFO (D_CTRL MFD 2 VIF1, 3 GIF) | implemented | ps2tek: SPR_FROM's MADR and the drain's TADR (MADR for data in the ring) wrap to D_RBOR \| (addr & D_RBSR); a drain tag read at SPR_FROM's MADR stalls (STR stays 1) and sets D_STAT bit 14; REFE/REF/REFS with QWC set the bit without a stall. Assumed: the bit is set on every stalled attempt; ring data also stops at SPR_FROM's MADR. Checked on the PAL fighting game only (no console test) |
| stall control, cycle stealing, channel priority | missing | registers stored only |
| Timing | approximate | one quadword per bus cycle (147.456 MHz), bursts of 8 per channel in turn; tag read 1 cycle; real memory latency is not modelled; the DMAC runs after every 500 EE cycles, so a transfer starts at most that late (it ran after the EE's whole 20000-cycle slice before: the test disc started a 128-quadword copy into the scratchpad without waiting for it, wrote pointers into the same area about 1400 cycles later, and the late copy landed on them, so its bone code read a garbage pointer after the memory card prompt) |

## Timers

| Feature | Status | Notes |
| --- | --- | --- |
| COUNT, MODE, COMP, HOLD (timers 0 and 1) | implemented | COUNT follows executed cycles, so polling sees it move; HOLD is never loaded (no SBUS interrupt) |
| Clock select: bus (147.456 MHz), bus/16, bus/256, HBLANK | implemented | NTSC: 262 lines of 9370 bus cycles, PAL: 312 lines of 9436 (ps2tek Timers); the line count restarts each field |
| Count enable, zero return, compare and overflow flags (write 1 clears), edge-triggered interrupts on INTC 9-12 | implemented | the handler runs at the end of the current slice |
| Gate (HBLANK/VBLANK, modes 0-3) | partial | the HBLANK gate is a pulse per line (modes 1-3 reset each line, mode 0 counts always); the VBLANK gate is high from the VBLANK start to the end of the field (see VBLANK below) |
| VBLANK | implemented | one pass of the core's loop is one field (ps2tek Timers, Vertical Timings): NTSC 262 lines, 240 of display (VBOFF) then 22 of VBLANK (VBON); PAL 312, 286 and 26. Line 0 is the VBLANK end: INTC 3, IOP INTC 11, the timers' VBLANK gate falls. At line 240 (PAL 286) the VBLANK start: INTC 2 and SetVSyncFlag, GS CSR VSINT and FIELD, IOP INTC 0, the gate rises. The slice that holds an edge is cut there, so the edge lands on its line, not at the next slice end. Interlaced (SMODE2.INT), fields alternate 263 and 262 lines (313 and 312), a 525 (625) line frame as in the broadcast standards; the long field is the one that starts with CSR.FIELD = 1 and its extra line is blanking (assumed). The picture is read out at the field's end, the end of its VBLANK. Before, both interrupts and the gate edges came back to back at the frame's end, VBLANK had no length, and a frame was 246 (PAL 295) slices of 20000 cycles. A state saved by an older build resumes with the VBLANK end handlers run once more (they ran with the start's) |
| PAL timing | implemented | the line length follows the video mode set with SetGsCrt (mode 3: PAL, fields of 312 lines; anything else NTSC); so do HSINT, kernel alarm ticks and the host's frame pacing (59.95 Hz interlaced NTSC, 60.06 non-interlaced; PAL 50.01 and 50.09). VESA and DTV modes use the NTSC numbers (assumed); so do the IOP root counters' HBLANK source |

## FPU (COP1)

| Feature | Status | Notes |
| --- | --- | --- |
| No NaN, Inf or denormals; overflow clamps to the largest value; results truncated | implemented | exponent 255 is an ordinary number |
| ADD, SUB, MUL, MULA, ADDA, SUBA, MADD, MSUB, MADDA, MSUBA | implemented | a product that overflows decides the result; 1.0 x all-ones mantissa comes out one unit low, as on hardware |
| DIV, SQRT | implemented | round to nearest, as measured |
| RSQRT | implemented | a times the reciprocal root: root and reciprocal rounded to nearest, the product truncated; all recorded rows match. An underflowing product sets no U flag (assumed) |
| ABS, NEG, MOV, MAX, MIN, CVT.W.S, CVT.S.W, C.F/EQ/LT/LE | implemented | MIN/MAX order as integers (-0 < +0) |
| FCR0, FCR31 (flags, sticky flags, writable bits, FCC) | implemented | the compare result reaches FCR31 three instructions later, for CFC1 and for a BC1x whose delay slot is another branch (the ps2autotests chain, non-likely; the likely chain runs right after the other one left the bit set, so the old and new values agree and it cannot tell; the likely forms are assumed to follow the same rule); any other BC1x within those three instructions, likely forms included, sees the new result at once. The first reading of this (every BC1 sees the old value) made the test disc's float-to-text routine (`c.lt.s` then `bc1f`) take the negative path for every positive number, so each printed number came out as garbage; leaving BC1FL/BC1TL on the old value made its collision loop (`c.lt.s`, one instruction, `bc1tl`) act on the previous compare's answer, so ground hits were dropped and the player sank through the ground |
| Flag bits I, D, O, U | implemented | division and square-root underflow set no flag, as measured |

## Memory

| Feature | Status | Notes |
| --- | --- | --- |
| 32 MB RAM; kseg0/kseg1; 0x20000000 uncached and 0x30000000 uncached-accelerated views | implemented | |
| 16 KB scratchpad at 0x70000000 | implemented | |
| I/O window 0x10000000: INTC (STAT, MASK), SIO TX (0x1000F180 to the console), DMAC and timer registers | partial | see the DMAC and timers tables; any other register is logged once and reads 0 (unmapped addresses too, the first 256 of them: a copy through a garbage pointer no longer logs every quadword) |
| SIF registers (0x1000F2xx and the kernel SifSetReg/SifGetReg) | implemented | shared with the IOP's 0x1D000000 block; see the IOP section |
| VU memories (0x11000000), GS registers (0x12000000), IOP RAM window, BIOS ROM window | partial | plain storage, zeros or log-once; no function |
| RAM above 32 MB, mirrors | missing | |

## GIF and GS (R3: runtime/ps2/gif.c, gs_priv.c, pcrtc.c)

| Feature | Status | Notes |
| --- | --- | --- |
| GIFtag: NLOOP, EOP, PRE/PRIM (PACKED only), FLG, NREG (0 = 16), NLOOP = 0 | implemented | Q is 1.0 after a tag |
| PACKED: PRIM, RGBAQ (Q from the last ST), ST+Q, UV, XYZF2/XYZ2 with ADC (bit 111 selects XYZF3/XYZ3), FOG, A+D, NOP, TEX0/CLAMP (low 64 bits) | implemented | XYZF3/XYZ3 descriptors (0xC, 0xD) are read in the same packed layout, always no-kick (not documented). ST's Q goes to the GS Q register and reaches RGBAQ only with the next PACKED RGBA, so vertices kicked before that keep the old Q (assumed: ps2tek's STQ text can be read either way; the NTSC test disc's shadow sends RGBA, ST, XYZF2, ST, XYZF2, ST, XYZF2 with Q bits 0x0000000E in the first ST and only draws right this way. Console test booked) |
| REGLIST, IMAGE (to HWREG, two words per quadword) | implemented | an odd REGLIST count drops the last doubleword |
| PATH3: DMA channel 2 and the GIF FIFO (0x10006000) into a queue; M3R mask, VIF1 mask hook (`gif_set_vif_path3_mask`), IMT | implemented | a mask only acts between packets (and in IMAGE data with IMT); this is an approximation |
| GIF_CTRL (reset, temporary stop), GIF_MODE, GIF_STAT (masks, IMT, stop, PATH3 queued, output busy / active path, direction, FIFO count), GIF_TAG0-3, GIF_CNT | implemented | GIF_P3CNT/P3TAG read 0 (PATH3 is never interrupted mid-packet) |
| PATH1 (`gif_path1_kick`, VU1 XGKICK) and PATH2 (`gif_path2_write`, VIF1 DIRECT/DIRECTHL); path arbitration; GIF_STAT P1Q/P2Q/P3Q and APATH | implemented | R4. Each path has a queue; at a packet boundary PATH1 wins over PATH2 over PATH3, and a path keeps the GIF to its packet's EOP. With IMT a PATH3 IMAGE transfer pauses at a quadword boundary for PATH1/PATH2 data. XGKICK takes the packet out of VU1 memory at once (wrapping at 16 KB, cut off after 2048 quadwords without an EOP; decoded in place when the PATH1 queue is empty, what is left is copied); the real transfer is gradual. PATH2 holds the VIF back when 64 quadwords are queued. Not hardware-checked: no recorded test uses PATH1/PATH2 |
| Privileged registers: PMODE, SMODE1/2, SRFSH, SYNCH1/2, SYNCV, DISPFB1/2, DISPLAY1/2, EXTBUF/EXTDATA/EXTWRITE, BGCOLOR, SIGLBLID, BUSDIR | implemented | read back what was written; only the PCRTC uses the display ones |
| CSR: SIGNAL/FINISH/HSINT/VSINT flags (write 1 to clear), FIELD, FIFO (empty), revision 0x1B / ID 0x55, RESET; IMR (bits 8-14, 0x7F00 at reset) | implemented | VSINT is set and FIELD flips at the VBLANK start, line 240 (PAL 286) of the field; revision/ID values are from memory of public emulator notes and not verified; HSINT is set once per scanline as the EE timers count lines (they sync once per 20000-cycle slice, so two line ends in one slice are one event: 246 HSINT handler runs in a 262-line field); EDWINT, NFIELD never set |
| SIGNAL (SIGID under IDMSK, sets CSR.SIGNAL; a second SIGNAL stalls the GIF until CSR.SIGNAL is cleared), FINISH, LABEL (LBLID under IDMSK) | implemented | checked against the recorded gs/signal and gs/label results |
| PCRTC: two circuits from DISPFB/DISPLAY through the drawing side's `gs_read_row` (by the GS threads in queue order, see "EE and GS overlap"), merge per PMODE (ALP, SLBG, MMOD; Cs*A/128 with A capped at 128) and BGCOLOR | implemented | the picture is the rectangle around both circuits, in the smaller of their pixel sizes ((MAGH+1) clocks by (MAGV+1) lines; a frame-mode interlaced one in raster lines), BGCOLOR where neither is (assumed: with SLBG circuit 2 still shows where circuit 1 is not). Until now it was the first enabled circuit's rectangle only. Neither test disc has two circuits on: checked by `tools/pcrtc_selftest.c` only, as are borders and odd places (below). No analogue scaling, no AMOD/EXT inputs |
| PCRTC: place on the screen (DISPLAY's DX, DY, DW, DH) | partial | NTSC, PAL and 480p show the part of the signal a television does, 4:3 with a 640x448 (PAL 640x512) picture filling it, BGCOLOR around a smaller or moved one. Place: ps2sdk's libgs defaults, NTSC DX 636 DY 50, PAL 656 72, 480p 312 (halved lines without interlace); size: ps2sdk's graph library, 2560 clocks by 448 or 512 lines. 480p's lines are the PAL test disc's (50 to 497; libgs starts its 480 at 35). A picture up to 24 clocks and 8 lines off is taken as in place (assumed: libgs, the graph library and the discs differ by that much, NTSC test disc 652 58; a television hides more at each edge). Nothing is cut: a picture that reaches further widens the area and the aspect follows. Other modes, and a picture past the last line of the frame, fill the output as before |
| PCRTC: interlace, FFMD = 0 (field read) | implemented | the whole frame buffer at once (each field would show every other line of it) |
| PCRTC: interlace, FFMD = 1 (frame read) | implemented | raster line r (DISPLAY's lines are those of both fields: ps2sdk's libgs sets DH to twice the buffer's height here) belongs to the field with CSR.FIELD = r & 1, and every line of a field is the next buffer row, so the two fields stand half a row apart. FIELD is read at the end of the blanking and has flipped at its start: it is the field about to be shown. That FIELD = 1 is the lower one is what both test discs draw for (one moves XYOFFSET by half a row for it, the other starts its copy a line lower), not a console measurement. On a progressive screen (`gs_present_finish`): a program with a new picture for every field gets each field's rows on that field's own lines; a line between keeps what the last field put there if that row and the rows above and below are what they were a frame before, else it repeats the row above (this field's row goes one line lower in the lower field). A program that holds a picture for two fields or more (30 or 25 pictures/s) gets each row on both its lines whichever field it is, as before: a console shows the same row on both lines one after the other, and moving the picture with the field would shake it. New pictures in three of the last four fields make the first kind (assumed). Mean difference between consecutive fields of a still menu (0-255 per colour): 4.05 before, 0 now; the NTSC gameplay (30 pictures/s) is pixel for pixel as before |
## VIF0 and VIF1 (R4: runtime/ps2/vif.c)

Sources: ps2tek "VIF" (public), ps2sdk's vif_registers.h, and the recorded
ps2autotests dma/vif programs. Both units run the same code; VIF1 adds
OFFSET, BASE, MSKPATH3, FLUSH, FLUSHA, DIRECT, DIRECTHL, double buffering
(TOPS, TOP, DBF) and the local-to-host path. VIF0 treats those codes as
undefined (ER1) or ignores them (OFFSET, BASE, MSKPATH3).

| Feature | Status | Notes |
| --- | --- | --- |
| Word stream: DMA, the FIFO (0x10004000/0x10005000) and TTE tag VIFcodes feed one queue of 32-bit words per unit | implemented | VIFcodes and data may start anywhere in a quadword and span DMA packets; a full queue (VIF0 4, VIF1 8 quadwords for the DMA) makes `vif_dma_write` return 0 and the DMAC retry |
| Registers: STAT (VPS, VEW, VGW, MRK, DBF, VSS, VFS, VIS, INT, ER0/ER1, FDR, FQC), FBRST, ERR, MARK, CYCLE, MODE, NUM, MASK, CODE, ITOPS, BASE, OFST, TOPS, ITOP, TOP, R0-R3, C0-C3 | implemented | STAT, NUM, CODE, ITOPS, BASE, OFST, TOPS, ITOP, TOP are read-only (STAT.FDR is writable on VIF1); FBRST RST clears the queue, stalls and errors; STC clears VSS, VFS, VIS, INT, ER0, ER1; FBK and STP stall at the next VIFcode; writing MARK clears STAT.MRK. Which registers real hardware lets software write is from memory of public notes and not checked |
| NOP, STCYCL, OFFSET, BASE, ITOP, STMOD, MSKPATH3, MARK, STMASK, STROW, STCOL | implemented | MSKPATH3 calls `gif_set_vif_path3_mask`; NUM reads 256 for a count of 0 (VIF1; VIF0's register is 8 bits) |
| FLUSHE, FLUSH, FLUSHA, MSCAL, MSCALF, MSCNT | implemented | they wait (STAT.VEW / VGW) for the VU to stop and, per code, for PATH1/PATH2 (FLUSH, MSCALF) or all paths (FLUSHA, PATH3 data held back by a mask does not count); MSCAL/MSCNT copy ITOPS to ITOP, and on VIF1 TOP = TOPS, DBF toggles, TOPS = BASE + (DBF ? OFST : 0). The VU is started with `vu_start` |
| MPG | implemented | waits while the VU runs, then writes the micro memory (wraps at its size) |
| DIRECT, DIRECTHL | implemented | quadwords go to PATH2 while `gif_path2_ready`; DIRECTHL first waits for PATH3 to be idle |
| UNPACK: S/V2/V3/V4 at 32, 16 and 8 bits, V4-5-5-5-1, USN, FLG (adds TOPS on VIF1), addresses wrap at the VU data memory (256 or 1024 quadwords) | implemented | missing components: S repeats x, V2 gives x y x y, V3 gives w = 0 (recorded). Unmasked normal-mode writes take a short path with the same result; the bit reader and the mask table live in locals for the command's run. Data is packed in a bit stream and the last word is padding |
| Write cycles CL/WL: skipping (CL > WL), filling (CL < WL, the fill writes carry no data: zero), WL 0 (one unending cycle), CL 0 (as CL = WL) | implemented | NUM counts writes, not skipped slots. A vector whose four fields are all masked reads no data (recorded) |
| MASK (row, column, write protect; column index capped at 3), MODE: normal, offset, difference | implemented | mode 3 writes the data and the row takes it (recorded); row/column fields do not change the row |
| i bit | implemented | sets STAT.INT, raises INTC 4 (VIF0) / 5 (VIF1) and stalls before the next VIFcode (STAT.VIS, VPS 2) until FBRST.STC or RST; MARK with the i bit sets INT but does not stall (recorded); ERR.MII masks the i bit. FQC reads 0 behind that stall (recorded) |
| Undefined VIFcode | approximate | sets ER1; unless ERR.ME1 is set it raises the interrupt and stalls like an i bit; MPG is code 0x4A (the test emitter's 0x46 is not used) |
| VIF1 local-to-host (STAT.FDR, DMA channel 1 DIR 0, FIFO read) | approximate | a doubleword pair per quadword straight from `gs_read_hwreg`; FDR is not required, FQC does not count the data waiting in the GS |
| DMAtag ER0 (mismatch), DMA stalling by STAT.FDR, double buffering checks against UNPACK overflow, VU data memory busy during an XGKICK | missing | |
| Timing | approximate | commands take no time; they run when the data arrives or when the VU / GIF they wait for is done (`vif_run`; DMA, VU and VIF run in 40 sub-steps of each 20000-cycle slice, each sub-step after the EE's own 500 cycles, `PCX_SUBSTEPS=1` for one pass: with one pass a game that starts a VU1 program per mesh was capped at one program per slice, which made the test disc's title screen show a new picture every 26 VBlanks instead of every 5) |

## HLE kernel (no BIOS)

| Feature | Status | Notes |
| --- | --- | --- |
| ELF loading (PT_LOAD), start at the entry point | implemented | `--ps2-elf`, or the BOOT2 program of a disc (read through `ps2_disc_find`, argv[0] = the BOOT2 path, handed over by SetupThread) |
| SetupThread, SetupHeap, EndOfHeap, FlushCache, GetMemorySize, MachineType | implemented | |
| Threads: Create/Delete/Start/Exit/ExitDelete/Terminate, ChangePriority, Rotate, ReleaseWait, Sleep/Wakeup/CancelWakeup, Suspend/Resume, ReferThreadStatus, Enable/DisableDispatch | implemented | priority scheduling, FIFO within a priority; the i-forms share the code |
| Semaphores: Create/Delete/Signal/Wait/Poll/ReferSemaStatus | implemented | |
| INTC handlers: AddIntcHandler(2), RemoveIntcHandler, EnableIntc, DisableIntc | implemented | ordering (front, back, relative) and "a negative result ends the chain" per the tests; only VBLANK (causes 2, 3) ever fires |
| DMAC handlers: AddDmacHandler, RemoveDmacHandler, EnableDmac/DisableDmac (and the i-forms) | implemented | ordering and the negative-result rule per the tests; the status bit is cleared after the handlers run |
| Alarms: SetAlarm, ReleaseAlarm (and the i-forms) | implemented | a tick is one horizontal line (18743 EE cycles; PAL 18872, 9436 bus cycles per ps2tek); the handler runs once, from `ee_kernel_run`, between slices |
| Hardware beside a running handler | implemented | INTC and DMAC handlers and alarms run to their end before the thread goes on; the DMAC, the VUs and the VIFs keep running beside them (ps2tek DMAC: a started transfer runs on its own): every 500 EE cycles of handler time they get those cycles, as in a sub-step of the main loop. A shorter handler sees no change. A handler that waits for a transfer now sees it end: the PAL fighting game's VBLANK handler waits for the GIF upload of a movie picture before it starts the next one (before, it never returned and its P/B-picture movies stayed black). A handler still running after a million instructions is cut off (logged once) |
| Timer 3 handler set with SetSyscall(0x12C) (ps2sdk `InitAlarm`'s alarm patch: SetAlarm etc. as syscalls 0xFC-0xFF) | implemented | it replaces the kernel's INTC 12 handler: when timer 3's compare interrupt fires it runs as an interrupt handler (no EnableIntc needed: the kernel owns INTC 12); the syscall -8 (ResumeIntrDispatch) that ends each user-mode callback jumps back into it. With the patch from ps2sdk's libkernel a 100-line alarm fired 2371 cycles late (a timer interrupt reaches the kernel at the end of its 20000-cycle slice), alarms came in time order and a released one did not fire; before, no alarm ever fired |
| SBUS handlers, VTLB/V-common handlers (0x0A-0x0F) | missing | accepted and ignored (logged once) |
| SetSyscall | implemented | logged; a number set to guest code runs that code (kernel-style call: only v0 comes back, COP0 changes stay); how commercial start-up code patches the kernel (0x5A copies code into kernel RAM, 0x5B looks up handlers there) |
| ExecPS2, LoadExecPS2 | implemented | LoadExecPS2 reads `cdrom0:` files from the disc; the kernel forgets threads, semaphores, handlers, alarms and SetSyscall patches, then starts the new program on a fresh main thread with the given arguments |
| GetOsdConfigParam, SetOsdConfigParam (0x4B, 0x4A) | implemented | the OSD word is the default of a console of the disc's region (ps2sdk `osd_config.h`): version 1; English with japLanguage 1 (non-Japanese), or for a Japanese disc Japanese with japLanguage 0 |
| GetGsHParam, GetGsVParam, SetGsHParam, SetGsVParam (0x4C-0x4F) | missing | logged once, return 0; nothing is written to the caller's words |
| Deci2Call (0x7C) | stub | Open fails (no DECI2 host, programs then skip their DECI2 output), KPuts prints to the console, the rest returns 0 |
| TLB calls (PutTLBEntry, SetTLBEntry, GetTLBEntry, ProbeTLBEntry and the i-forms: 0x55-0x58), KSeg0, EnableCache, DisableCache (0x60-0x62), PSMode, ExecOSD | stubs | return 0: the TLB and the caches are not modelled (addresses map straight through); ExecOSD ends the run |
| GetCop0, iGetCop0 (0x63, -0x67) | implemented | the COP0 register with the given number |
| Enable/DisableIntcHandler, Enable/DisableDmacHandler and the i-forms (0x5C-0x5F) | missing | logged once, return 0 |
| SetGsCrt, GsGetIMR/GsPutIMR | implemented | SetGsCrt sets SMODE2 (interlace, frame read), PMODE.CRTMD and the video mode; GsPutIMR returns the old IMR |
| SetVSyncFlag | implemented | at each VBLANK start the flag word is set to 1 and the second word gets the GS field bit |
| GS interrupt (INTC cause 0) | implemented | raised when a CSR flag is set and unmasked in IMR (SIGNAL and FINISH when the GIF hands the register over: drawing takes no emulated time, so FINISH's drawing is done then); its handlers run at the start of the next EE sub-step, at most 500 cycles later (a FINISH sent by DMA had its handler run 253 cycles after the DMA start, a SIGNAL 292; before, both waited for the next VBLANK edge) |
| Console: syscall 0x75 (string), SIO TX register, and printf through the SIF FILEIO stand-in | implemented | to `--tty` and the log |
| Exit | implemented | ends the run |
| Everything else | missing | each unimplemented syscall is logged once with its number and returns 0 |

## Disc and CDVD (R5)

**Disc image** (`ps2_disc.c`). `.iso` files (2048-byte sectors), and `.bin`
files, alone or through a `.cue` sheet (its first FILE line), with raw
2352-byte sectors in mode 1 or mode 2 form 1: the sector size and the offset of
the user data are found from where `CD001` sits in sector 16. The rest of the
emulator sees 2048-byte user-data sectors only. The file stays open and is read
with 64-bit offsets. A raw image is a CD; an `.iso` of more than 360000
sectors (the 80-minute CD size) is a DVD, a smaller one is taken for a CD
(a small DVD image is therefore reported as a CD; reads work either way). A
dual-layer image holds both layers in one file: the primary volume
descriptor's size V is layer 0, and layer 1 (starting at LSN V) must carry a
descriptor of its own at V + 16; if it does, V is the layer-1 start. No dual-layer image was available to test
this. File lookup walks ISO 9660 directories (case-insensitive, `;1` optional,
`cdrom0:` prefix and either slash accepted).

**rom0 files** (`ps2_rom0_file`): ROMVER and EXTINFO only. Values are those of
a late retail model (ROM version 2.20, type C, date 2005-06-20; EXTINFO carries
the same date and version in BCD) of the disc's region: ROMVER's region letter
is E for a SCES/SLES disc, A for SCUS/SLUS, J for SCPS/SLPS/SLPM, and for any
other prefix E if SYSTEM.CNF says VMODE PAL, else A (assumed); `--ps2-elf`
programs get A. ps2sdk's libgraph picks PAL when the letter is E. Only the
console's own answers change: no game code or region check is touched. Only
the layout of ROMVER is documented publicly; the contents are plausible, not
from a dump. The CDVD model name (S command 0x17) stays "SCPH-700" for every
region.

**CDVD drive** (`cdvd.c`), registers at IOP 0x1F402000 as in libcdvd:

| Part | Status | Notes |
| --- | --- | --- |
| N commands 0x00-0x04 (nop, standby, pause, stop, seek) | implemented | standby from a stopped drive takes 500 ms (spin-up) |
| N commands 0x06 (CD read) and 0x08 (DVD read) | implemented | 11 parameters (LSN, count, retries, spindle byte, sector-size byte). CD sectors come as 2048, 2328 or 2340 bytes; DVD sectors as 2064 bytes (ID, IED, CPR_MAI, data, EDC; the PSN is LSN + 0x30000). An out-of-range read fails with error 0x30 |
| N command 0x09 (get TOC) | implemented | CD: lead-in points A0, A1, A2 and track 1 (1024 bytes); DVD: 2064-byte descriptor with the layer count and last PSN of each layer. The byte layout is from memory of the public notes and unverified |
| N commands 0x05, 0x07, 0x0C, 0x0E (CDDA, read key) | stubs | complete at once without data |
| Break (register 07) | implemented | ends the command with a "complete" interrupt |
| S commands | partial | version (3.6.2), tray request (no change), read clock (host time), NVM read/write (volatile, zeros), media mode, power off, i.Link ID, model name, config block (zeros); every other number is logged once and answered with one status byte of 0. Busy (register 17 bit 7) for 300 IOP cycles of the IOP clock (assumed length), so it also clears while an interrupt handler polls it: the PAL fighting game's CDVDMAN handler sends an S command and waits for it in place |
| Registers: ready (05), error (06), interrupt reason (08, write 1 to clear), drive status (0A), disc type (0F: 0x12 CD / 0x14 DVD at once), S status (17) | implemented | ready: 0x40 idle, 0x80 busy, bit 0 set when the last command failed; the key registers 38-3A only store what is written. The disc type never reads "detecting" (0x01): the console's boot code has recognised the disc before a game runs, and a 100 ms detection window after each IOP reboot left the test disc's streaming module asleep in its wait loop |
| IOP INTC bit 2 | implemented | reason bit 0 = command complete (the driver's handler reads the failure from bit 0 of the ready register), bit 1 = sector ready (never raised: the driver does not need it). The complete interrupt comes only once the data FIFO has been emptied by IOP DMA channel 3 (or 100 ms after the last sector if no DMA takes it): the driver checks each sector's ID in its buffer when the interrupt arrives. The bit order is from the driver's own interrupt handler; an earlier version had the two swapped |
| Data to the IOP | implemented | a 128 KB FIFO, drained by `cdvd_dma_read` (IOP DMA channel 3, which the driver programs before it issues the command); reading pauses while it is full. A DVD read with command 0x06 gives 2048-byte sectors, with 0x08 2064-byte ones (the driver sets the DMA size per command; it checks the PSN in each 2064-byte header) |
| Timing | approximate | seek 6 ms + up to 80 ms by distance (DVD), 10 + 110 ms (CD), +30 ms across the layer break; sectors every 1/2028 s (DVD) or 1/1200 s (CD) at full speed, slower for the spindle byte settings 1x, 2x, 4x, 12x |
| Not modelled | missing | CDDA audio, subchannel data, disc swap and tray, DVD copy-protection (key registers), media-mode switching, read retries |

**Booting a disc** (`ps2_core.c`). `ps2_boot` opens the image, reads
SYSTEM.CNF (`BOOT2`, `VER`, `VMODE`), loads the BOOT2 program into EE RAM the
way `--ps2-elf` files are loaded, passes its path as argv[0], and sets the
video mode (VMODE PAL: mode 3 and 50 Hz frames, anything else NTSC) and the
console region (see rom0 files above) before the program starts. Library entries for PS2 discs now start the PS2 core.

Test disc status: the program loads and runs, answers its own kernel
patching (SetSyscall), thread, semaphore, SIF and DECI2 calls, requests the
IOP reboot with the disc's module image (the IOP section below), binds the
modules' RPC servers, initialises LOADFILE (see below), loads its IOP modules
(sound, pad, memory card, streaming) from the disc, reads its files through
CDVD and shows the first boot screen (the publisher text on black). It then loads the rest of its first code file through the streaming module
(the EE links each object as it arrives) and asks for a sound bank. The wild
reads above RAM were two emulation faults, now fixed: the IOP switched threads
inside interrupt-off sections (a SIF packet was lost), and an answer from the
IOP could land in an EE packet buffer before the deferred SIF DMA had read it.
R6 part C: the sound bank (about 590 KB) now loads into SPU2 RAM, the
streaming module reads the rest of the first code file (about 11 MB) and the
game goes on to a black screen (the publisher text is on screen at frame 300 and
gone by frame 700). Three faults were behind the old stall: the CDVD interrupt reason bits
were swapped, the complete interrupt came before the data had left the FIFO
(the driver checks each sector's ID when it arrives), and the disc type read
"detecting" for 100 ms after each IOP reboot.

R7 part B (IOP): the streaming module does not stop answering. Traced on the IOP, every
RPC the EE sends (sound commands to server DEB1 about once a frame, the memory card server
every 1.7 s) is queued by the real SIFCMD and answered with a SIF0 end packet; the
module's threads are asleep because nothing is left to do. The disc reads end because the
level's data (about 11 MB of DGO, streamed 24 sectors at a time) is complete at about 15 s
of run time. The memory card ports were broken (see "Memory cards": the SIO2 mixed up the
command blocks), so MCMAN's probe failed; it now passes. Next blocker: the EE runs its
frame loop and prints that the level loaded, but VU1 only ever runs two short programs
(about 10 starts per frame, no XGKICK), so no 3D geometry reaches the GS; the screen shows
a fade over black. The disc's sound bank for that level is never requested and no sound is
played.

R7 part E (EE): the three stalls on the test disc, in the order they were found. (1) The garbled
number ("188.69" printed as "-00)).00") was the FPU compare model: the float-to-text routine does
`c.lt.s` then `bc1f` back to back, and a BC1 right behind a compare saw the old condition bit, so every
positive number took the negative path. A plain BC1 now sees the new result at once; only one whose
delay slot is a branch (the ps2autotests chain) still sees the old one. (2) With numbers right, the
game's scratchpad gather (DMA channel 9, chain mode with TTE) read a garbage count and looped for
billions of iterations: the tag has to be stored in the scratchpad ahead of its data, as the disc's
unpacker expects. With both fixed the EE builds geometry, VU1 draws it and the intro and title scenes
render with sound. (3) After the first scene the streaming module asks for 0xCAC00 bytes with
AllocSysMemory, which needs the IOP's memory to be no more crowded than on a console. The HLE kernel
area was 192 KB (16 bytes per stub, 8 KB per RPC server buffer, 16 KB per server thread stack, all out
of the same 2 MB); the request failed, the module used address 0 as its buffer and overwrote the stubs
and tables at the bottom of IOP RAM, so every later library call crashed its thread. The kernel area is
now 112 KB (4 bytes per stub, 1 KB buffers for the nine CDVD stand-in servers, 4 KB server stacks) and
the request succeeds with 26 KB to spare.

## IOP (R5: runtime/ps2/iop*.c)

The IOP is a MIPS R3000A at 36.864 MHz (one eighth of the EE clock) with 2 MB
of RAM (also visible to the EE at 0x1C000000). `iop_cpu.c` is the interpreter
(a separate copy of the idea in the PS1 core: no GTE, PRId 0x1F, one cycle per
instruction, no instruction cache), `iop_mem.c` the register window and
devices, `iop_sif.c` the SIF, `iop_hle*.c` and `iop_thread.c` the kernel.
Written from ps2tek and the public ps2sdk headers (library function numbers,
structure layouts, error codes, register addresses); no emulator source.

There is no BIOS. At power-on `iop_reset` leaves the IOP as a console would
be after start-up: the ROM modules are C functions that guest code reaches
through one-word BREAK stubs (code >= 0x10000) inside genuine IRX export
tables, so a module loaded from a disc links to them exactly as it links to
another module. The disc's own `IOP reboot` (EE `SifIopReset("rom0:UDNL
cdrom0:...IOPRP...IMG")`, received as the SIF RESET_CMD) reboots the IOP,
reads the image (a ROM directory of modules) with `ps2_disc_find` and
replaces the built-in modules of the same name by the image's, which then run
for real on the emulated IOP.

| Area | Status | Notes |
| --- | --- | --- |
| R3000A: all MIPS I integer instructions, load delay slots, delay slots, overflow traps, LWL/LWR/SWL/SWR, isolated cache stores ignored | implemented | exceptions other than interrupts end the faulting thread (there is no ROM exception code) |
| Interrupts | implemented | taken between instructions when SR.IEc is set; INTC I_STAT/I_MASK/I_CTRL (reading I_CTRL clears it, as in the PS1 documentation); the HLE INTRMAN acknowledges a source, then runs its handler (a guest function or C) nested with interrupts off |
| DMA channels 0-13, DPCR/DICR, DPCR2/DICR2 | partial | channel 3 pulls from `cdvd_dma_read` and retries until all bytes came; 2, 9, 10 are the SIF channels; OTC (6) is real; SIO2 moves bytes through its FIFOs, the others (SPU2, DEV9, MDEC, PIO) finish at once without moving data (R6). DICR2 has one slot per channel above 6 in a field: the SIF1 driver's enable bit is 18, so channels 8-13 use bits 0-5 and channel 7 bit 6 (inferred from the real SIFMAN's writes, not documented). Access widths (psx-spx, I/O access widths): an 8- or 16-bit write to a BCR changes only its own bytes (the sound library writes the block size and the block count as two halfwords: before, the count replaced the whole register and the PAL fighting game's sound banks arrived 1/16 at a time, so its music and most effects played silence); an 8- or 16-bit write to the other DMA registers is a 32-bit write of the value shifted to its address (psx-spx "w32"; the CPU's upper register bits are not kept, so they are zero: assumed); narrow reads return their bytes of the word |
| Root counters 0-5 | implemented | 16 and 32 bit counters, target and overflow flags and interrupts, prescalers; the pixel clock is 13.5 MHz in every video mode, the HBLANK source (timers 1 and 3, ps2tek) counts 9370 bus cycles a line in NTSC, 9436 in PAL, as the video mode set with SetGsCrt says; gating (mode bits 0-2) is ignored |
| VBLANK, EVBLANK | implemented | INTC bits 0 and 11 at the start and end of the blanking interval; the VBLANK module's waits and handlers, and THREADMAN's alarms, run when SR.IEc is set and wait otherwise, like every interrupt (before, they ran at once: a VBLANK handler that called sceSifSetDma in the middle of a thread's sceSifSetDma, inside CpuSuspendIntr, lost the thread's RPC answer and the test disc stood still for good) |
| CDVD registers (0x1F402000) | forwarded | to `cdvd_io_rd/wr` |
| SPU2 (0x1F900000), DEV9 (0x1F802000) | stand-ins | plain storage; any other unknown register is logged once |
| SIO2 (0x1F808200, `sio2.c`) | implemented | SEND3 (16 commands: port in bits 0-1, bytes out in 8-16, bytes in in 18-26), port settings, FIFO_OUT (0x260) and FIFO_IN (0x264) by register or DMA 11/12, CTRL bit 0 starts, interrupt on INTC bit 17 when the batch is done; on the card ports a command takes as long as its longer direction (full duplex), a byte being 8 clocks plus the PCTRL1 inter-byte period (bits 16-23; counted in the same clocks: assumed); the clock is 48 MHz over the port's divider, PCTRL0 bits 16-23 or bits 24-31 when SEND3 bit 30 is set (public ps2sdk: mx4sio_bd 2 = 24 MHz, sio2regs.h; C0h = 250 kHz as psx-spx gives for the pads), so MCMAN's settings (divider 2, inter-byte 5) give about 0.54 us a byte; the card's ACK delay and flash busy time are not modelled (assumed small). The pad ports still count both directions at the divider's rate (C0h = about 33 us a byte; the formula would shorten PADMAN's polls by a third and is not applied to them yet). The old assumed 8 us card floor hid a lost card check that was the EE's SIF handler stack, not the SIO2; RECV1 is the status of the whole batch: 0x1100 when every command found its device (ps2tek), and each command without a device adds 0xD000 and its own bit 16 + its index (one missing device alone gives ps2tek's 0x1D100). The disc's PADMAN treats bit 13 and bit 16 + the command index as a failed command and reads RECV1 once per batch (port 0 and port 1 polled together), so "the last command decides" made it report an error every frame and give up; RECV2 is 0xF. First byte 01h = controller, 81h = memory card |
| Controllers (`sio2.c`) | implemented | DualShock 2 in port 1 (keyboard and XInput 1; arrow keys also move the left stick when no gamepad is present), port 2 is XInput 2 when connected. Commands 40-4F: poll (id 41h digital, 73h analog, 79h with 12 pressure bytes, F3h in config mode), enter/leave config, set mode, model, act, comb, mode queries, motor mapping (rumble goes to XInput) and native mode. Pressures are 0 or FFh. The test disc's PADMAN now runs its whole setup (43h, 45h, 46h, 47h, 4Ch, 4Dh, 41h, 44h, 4Fh, 40h) and then polls with 21 bytes every frame. Replies follow psx-spx (config-mode polls are 9 bytes, 4Ch answers 04h/07h/00h for index 0/1/other, 40h keeps the button attributes, 4Fh ignores masks with bits 18-39 set); 41h ends in 5Ah, which the disc's PADMAN needs and psx-spx lists as 00h. CTRL bits 2-3 (reset) are not modelled |
| Memory cards (`memcard.c`) | implemented (R6) | an 8 MB card in each port, RECV1 0x1D100; see "Memory cards" below |
| SIF: MSCOM, SMCOM, MSFLG, SMFLG, CTRL, BD6 | implemented | MSFLG and SMFLG set bits from their own side and clear from the other; CTRL is stored |
| SIF0 (IOP DMA 9 to EE DMAC channel 5) | implemented | the IOP's tag is four words (address, end/IRQ in bits 31/30, word count, then the EE's 64-bit DMAtag); the EE side reads the tag from the FIFO (destination chain) |
| SIF1 (EE DMAC channel 6 to IOP DMA 10) | implemented | the EE's tag is sent with TTE; its upper 64 bits are the IOP's tag (address, IRQ and end flags, word count); the channel stops on the end flag, raises its DMA interrupt on the IRQ flag |
| SIF2 | implemented | plain block either way, untested |
| FIFOs | approximation | 32 quadwords each; a full FIFO stalls the sender |
| EE kernel calls SifSetDma, SifDmaStat, SifSetDChain, SifSetReg, SifGetReg | implemented | SifSetDma builds a tag chain in EE RAM at 0x4000 and runs channel 6; transfers queue; SifDmaStat is -1 once complete |

HLE ROM modules (C): SYSMEM (first-fit allocator), LOADCORE (RegisterLibraryEntries,
Release, link, reboot-notify handlers, the IRX linker and loader: ELF type
0xFF80, relocations R_MIPS_32/26/HI16/LO16, import tables patched to `j`
stubs), INTRMAN, EXCEPMAN (stubs), DMACMAN, SSBUSC, SYSCLIB, HEAPLIB, STDIO
(to the log), VBLANK, TIMRMAN, SECRMAN (stubs), THREADMAN (threads with a
priority scheduler, semaphores, event flags, mailboxes, fixed pools, delays,
alarms), SIFMAN, SIFCMD (commands, RPC server engine with the real
structures), IOMAN (device list only), FILEIO (open, close, read, write,
lseek on host:, cdrom0: and rom0:; stdout and stderr go to `--tty`),
LOADFILE (load and start a module from rom0:, host: or cdrom0:, from a
buffer, stop, unload, search by name, load an ELF into EE memory), the IOP
heap server and the ROM CDVD servers (0x80000592-0x8000059A, answering
zero until the disc's CDVDFSV replaces them). The `rom0:` and `tty` devices
are registered with IOMAN as real iop_device_t structures. A module that
the disc's image provides replaces the built-in one of the same name for
SIFMAN, SIFCMD, IOMAN, FILEIO, TIMEMANI, CDVDMAN, CDVDFSV and EESYNC; the
image's kernel modules (THREADMAN, MODLOAD, LOADFILE, ROMDRV) are ignored
because their real versions need the ROM's private kernel structures. Library
functions that are imported but not implemented are logged once and return 0.

LOADFILE function 255 (init) answers the 4-byte version tag, which the EE-side
library compares before it loads any module: the 4 digits after "PsIIloadfile"
in the booted image's own LOADFILE ("2210" for an SDK 2.2.1 image, "2430" for
2.4.3; each SDK's library accepts only its own), "2210" without an image. SPU2: each core's STATX (0x344,
0x744) always reads 0x80 (ready, not busy), other registers are storage, so the
sound library's reset polling ends at once.

Thread switches save the branch target (a thread cut off in a delay slot goes on
to it) and complete a load that is still in its delay slot; without that a thread
ran into zeroed memory.

Known gaps: SPU2 and memory cards are R6, the multitap is not modelled; `sceSifGetOtherData`
copies from EE memory at once instead of through the EE; the reply to
INIT_CMD with option 1 is a SET_SREG(0, 1) as the test programs need it, not
checked against hardware; the thread scheduler has no time slicing and
exceptions inside a thread end it; interrupt priority is by INTC bit number;
timings are approximate (every instruction one cycle, DMA unmetered).

## GS local memory and drawing (`gs_mem.c`, `gs_draw.c`)

The GS software rasteriser is the reference renderer. `tools/gs_selftest.c`
(built by hand, not part of pcx.exe) round-trips every pixel format through
host and local transfers and draws a test scene into local memory; the output
was inspected by eye, there are no recorded real-console GS images yet. `gs_read_pixel(psm, bp, bw, x, y)`
takes `bp` in 64-word blocks (a frame buffer pointer FBP counts 32 blocks).

| Area | Status | Notes |
| --- | --- | --- |
| Local memory, pages/blocks/columns for CT32, CT24, CT16, CT16S, T8, T4, T8H, T4HL, T4HH, Z32, Z24, Z16, Z16S | implemented | page and block orders and column layouts from public tables; the Z16S block order (no public source found; it is not the CT16S order XOR 24 that the other depth formats follow: assumed) is the least certain |
| BITBLTBUF, TRXPOS, TRXREG, TRXDIR; host-to-local, local-to-host, local-to-local | implemented | host transfers always run left-to-right, top-to-bottom; the direction flags (DIR) order local copies only. 24-bit pixels are packed 3 bytes, 4-bit low nibble first. CT24 writes keep the upper byte |
| PRIM, PRMODE, PRMODECONT, RGBAQ, ST, UV, XYZF2/XYZ2/XYZF3/XYZ3 (kick and no-kick), FOG, FOGCOL | implemented | PRMODECONT starts at 1 (PRIM attributes). Writing PRIM clears the vertex queue |
| Points, lines, line strips, triangles, strips, fans, sprites; flat and Gouraud | implemented | pixel centres at integer coordinates (pixel p covers p-0.5 to p+0.5; themaister 2024, jbit.net), top-left fill rule, 12.4 coordinates, XYOFFSET, scissor. Sprites draw the pixels whose centre is in [min, max) on each axis, so the right column and bottom row are left out (jbit.net: XY 0,0-31,31 fills 31x31, 0,0-31.0625,31.0625 fills 32x32); UV/STQ are taken at the pixel centre and texel centres sit at +0.5 (bilinear reads u-0.5). Points go to the nearest pixel (themaister 2024); a point exactly halfway goes right/down (assumed). Line pixels are the major-axis centres in [start, end), the minor axis rounds to the nearest centre (assumed). Gouraud and Z are interpolated in floating point (first vertex plus weighted differences, so a value all three vertices share stays exact) and truncated, so values can differ from hardware in the last bit. Lines are a simple DDA along the major axis; AA1 (anti-aliasing) is ignored |
| TEX0/TEX2/TEX1/CLAMP/MIPTBP/TEXA/TEXCLUT, TEXFLUSH | implemented | nearest and bilinear (weights in 1/16), ST with Q and UV, repeat/clamp/region clamp/region repeat, CLUT CSM1 and CSM2 (see the CLUT row), CPSM, CSA, CLD load conditions (loaded when TEX0/TEX2 is written), TCC, modulate/decal/highlight/highlight2 |
| CLUT palettes | partial | CSM1: at CBP, 16x16 for an 8-bit texture with entries 8-15 and 16-23 of each 32 exchanged, 8x2 for a 4-bit one, in every palette format (gsKit, librw; the NTSC test disc's 16-bit palettes for 4-bit textures are stored 8x2 with zeros to their right). CSM2: one row at COU * 16, COV. Entry read = CSA * 16 + index (ps2tek; CSA's top bit is ignored for 32-bit palettes). Assumed, console tests booked, used by neither test disc (both always have CSA 0): with CSA not 0 a load also reads the palette CSA * 16 entries into the 16 wide picture at CBP (file viewers find several 4-bit palettes under one CBP there, but whether the load itself moves or only its destination in the CLUT is unsourced); an 8-bit load ignores CSA; the CLUT is 1 KB (themaister 2024), so a 32-bit entry shares storage with two 16-bit ones, but here a 16-bit palette in entries 256-511 survives a 32-bit load; CSA with CSM2 (ps2tek: must be 0) moves only the destination |
| Mipmapping | partial | LOD = log2(1/\|Q\|) * 2^L + K (LCM 1: K), MMAG below 0, levels 1-6 from MIPTBP, all six MMIN filters, MXL caps the level; the *_MIPMAP_NEAREST filters take floor(LOD) (whether the console rounds, as the same-named OpenGL filters do, is unsourced: console test booked), the *_MIPMAP_LINEAR ones blend floor(LOD) and the next level by its fraction in 1/16. MTBA: levels 1-3 packed after level 0 (square at TW, widths (1 << TW) / 64 >> n, at least 1; each level's size in whole blocks); not for depth formats or a 1024-wide texture (public PCSX2 GS discussion #5604, test programs; 32 bits a texel for T8H/T4HL/T4HH assumed) |
| Fog | partial | (F*C + (256-F)*FOGCOL) >> 8 per pixel with F interpolated (assumed). ps2tek gives ((F*C) >> 8) + (((255-F)*FOGCOL) >> 8) but also says F = 0xFF leaves the colour unchanged, which that formula does not (C - 1 for C > 0); taken literally it darkened nearly every pixel of the NTSC test disc by about 1 a channel (up to 17 over the three channels where fogged layers stack), so it is not used until a console test settles F = 0xFF |
| TEST: alpha test (all modes, all AFAIL), destination alpha test, depth test | implemented | ZTE=0 is treated as always-pass |
| ALPHA, PABE, COLCLAMP, FBA, FBMSK, ZBUF ZMSK, DTHE/DIMX | implemented | (A-B)*C >> 7 + D with 0x80 = 1.0; dither only for 16-bit frames |
| SCANMSK | partial | MSK 2 skips even lines, MSK 3 odd lines |
| SIGNAL, FINISH, LABEL | forwarded | `gs_priv_event` |
| Reading the Z buffer as a texture or copying between formats | partial | raw stored bits are copied; no conversion |
| Drawing threads (`PCX_GS_THREADS`) | implemented | host-side only, the picture is byte-identical for any thread count; see "GS drawing threads" under Performance |

## VU0 and VU1 (R4: runtime/ps2/vu.c, vu0_macro.c)

Both vector units run micro programs from `vu_micro_mem` (4 KB and 16 KB; 8
bytes per instruction pair, lower word first) on 128-bit VF and 16-bit VI
registers. `vu_start` begins at a byte address (MSCAL, CALLMS, CMSAR1),
`vu_run` spends VU cycles (VU1: one per two EE cycles counted by the core; VU0
runs in step with the EE, see Timing) and a
program ends one instruction pair after the one with the E bit. VU0's data
addresses at 0x4000 and above (quadword 0x400) reach VU1's VF and VI
registers; the memories repeat every 4 KB (VU0) in the EE window.

| Area | Status | Notes |
| --- | --- | --- |
| Upper set: ADD/SUB/MUL/MADD/MSUB with vector, broadcast, I and Q forms, the A (ACC) forms, MAX/MINI, OPMULA/OPMSUB, ABS, ITOF/FTOI 0/4/12/15, CLIP, NOP | implemented | no NaN, Inf or denormals: exponent 255 is an ordinary number, overflow clamps to +-0x7FFFFFFF, underflow gives zero; add, subtract and multiply truncate and the smaller addend keeps two guard bits (matches the multiply-by-I program; the number of guard bits is a guess between 1 and 4) |
| Flags | implemented | MAC (O, U, S, Z per lane), status (current and sticky bits), clip (24 bits, shifted six per CLIP) reach their registers four cycles after the instruction (FCGET right behind a CLIP still sees the old value, as the tests measure). MAX, MINI, ITOF, FTOI and ABS leave the MAC and status flags alone (not verified on hardware) |
| Lower set: LQ/SQ/ILW/ISW and the increment/decrement/register forms, integer ALU, MOVE/MR32/MFIR/MTIR, B/BAL/JR/JALR and the conditional branches (delay slot; a branch in a delay slot starts after the first target instruction), FMAND/FMEQ/FMOR, FSAND/FSEQ/FSOR/FSSET, FCAND/FCEQ/FCOR/FCSET/FCGET, RINIT/RGET/RNEXT/RXOR, XTOP, XITOP, XGKICK | implemented | R is a 23-bit shift register with taps at bits 22 and 4; JALR reads its target before writing the link; XGKICK calls `gif_path1_kick` at once |
| DIV, SQRT, RSQRT, WAITQ, EFU instructions, WAITP, MFP | implemented | Q arrives 7 cycles after DIV and SQRT and 13 after RSQRT; a second divide, WAITQ, WAITP and an EFU op wait for the unit; FMAC results are read through a per-lane four-cycle interlock (these delays match fdivdelay exactly). EFU latencies are ps2tek's. RSQRT is a divided by the rounded root, truncated: the EE FPU's rule (product of the reciprocal root) is not used here, as no recorded row tests the VU's result. The EFU's own arithmetic is read from the recorded rows (vu/lower/efu): its adder keeps one guard bit, and its multiplier leaves out the +1 of the negative Booth digits in the low digits of its second operand (the fault the EE FPU shows in 1.0 x 0x3FFFFFFF), so a coefficient times a power of two comes out a unit low; four low digits are assumed (the rows need at least four and allow nine). ESIN is x + S2 x^3 + S3 x^5 + S4 x^7 + S5 x^9 with no range reduction, summed in that order: all 16 rows and the 19 public vuESIN hardware samples match; they leave the last unit of S5 and the order of one power product open. ESUM uses the same adder (assumed: its rows fit any guard count). The divide and root unit behind the EFU truncates with one bit set below the operand: quotient floor((a + 2^-24) / b), root floor(sqrt(m + 2^-24)), reciprocal root floor((1 + 2^-26) / root). This is fitted: it gives every ESQRT, ERSQRT and ERCPR row (round to nearest misses three), but the bit's place differs between the uses, so it stands for something not understood and other inputs may differ in the last bit. The sum of squares reaches the unit wider than a register: squares kept to 25 bits and their sum to 26 give every ESADD, ELENG and ERSADD row and all ERLENG rows but one (3pi/2, a unit low); fitted on rows whose three lanes are equal. DIV, SQRT and RSQRT themselves keep their rule (no recorded row shows their last bit). EEXP is 1 / (1 + E1 x + ... + E6 x^6)^4 with no range reduction, its quotient floor((1 + 2^-25) / b): all 16 rows match with fitted coefficients (the rows fix the polynomial's value at seven points, which leaves the six coefficients open: E5 and E6 to about 0.1%). EATAN is pi/4 + T1 t + ... + T8 t^15 with t = (x - 1) / (x + 1), EATANxy/xz the same with t = (y - x) / (y + x), on the same arithmetic and with the unit's quotient; the results for 0, -1, 0/0 and huge inputs follow from it (t clamps at the largest number), so none is copied any more. The rows fit with pi/4 added before the last term. All 48 rows match with fitted coefficients: about ten values of t leave the eight coefficients open, and the set used is the one that stays nearest the true arc tangent over the whole range (3.5e-7); inputs outside the rows may differ in the last bits |
| E bit, D/T bits, I bit, M bit | implemented | a D or T bit stops the unit when FBRST enables it and raises INTC cause 6 or 7; on VU0 a pair with the M bit ends the wait of a QMTC2.I/CTC2.I (ps2tek; the EE goes on once that pair has run: assumed) |
| Control registers (CFC2/CTC2 0-31) | implemented | status 0xFC0 writable (sticky bits), MAC read-only, clip 24 bits, R 23 bits, I/Q 32, TPC, CMSAR0/CMSAR1 (writing CMSAR1 starts VU1), FBRST (force break and reset per unit; reads 0), VPU_STAT (busy, D, T per unit), reserved registers read the values the test shows |
| VU0 macro mode (COP2) | implemented | QMFC2/QMTC2/CFC2/CTC2, all upper operations and VIADD/VISUB/VIADDI/VIAND/VIOR/VMOVE/VMR32/VLQI/VSQI/VLQD/VSQD/VDIV/VSQRT/VRSQRT/VWAITQ/VMTIR/VMFIR/VILWR/VISWR/VRNEXT/VRGET/VRINIT/VRXOR, VCALLMS/VCALLMSR, BC2F/BC2T/BC2FL/BC2TL (taken while VU0 runs), LQC2/SQC2. The I bit (bit 0) asks for the interlock: QMFC2.I/CFC2.I wait for a running VU0 program to end, QMTC2.I/CTC2.I until it has run a pair with the M bit or ended (ps2tek's M bit; the ps2autotests transfer program encodes `cfc2.i` with bit 0 set and reads TPC after the end behind it); without it the transfer happens at once, so a game can poll VPU-STAT or read results of a program still running. Operations, VCALLMS(R), LQC2 and SQC2 wait for the program to end (assumed). The EE's wait costs it no cycles (assumed); macro operations take effect completely at once |
| Timing | approximate | one pair per VU cycle plus stalls. VU1: two EE-side cycles per VU cycle, run at the end of each sub-step of the frame loop. VU0 runs at the EE clock (ps2tek: both 294.912 MHz), one VU cycle per EE cycle, in step with the EE: every EE look at VU0 (COP2, LQC2/SQC2, BC2x, VPU-STAT, VIF0 status, the VU0 memory window) first runs it for the EE cycles since the last look, and `vu_run` gives it what is left of the sub-step (all of it when the EE was idle). The EE here runs one instruction per cycle, so VU0 gets one pair per EE instruction (the console's EE averages less, so its VU0 gets more per instruction) |
| Recompiler (`vu_jit.c`) | implemented | micro mode on both units runs as x64 blocks (from a start address to a branch's delay slot, the pair after an E bit, or 64 pairs) with the interpreter's results, flags, stalls and cycle count. Integer, branch, move, flag (FS*/FM*/FC*), MFP and load/store lower instructions are x64 (on VU0 an address in the VU1 register window goes to the C routine). ADD/SUB/MUL/MADD/MSUB/MAX/MINI in all their forms, ITOF, FTOI, ABS and CLIP are SSE4.1 in the generated code: the code runs with MXCSR set to round toward zero, DAZ and FTZ, so a host float multiply or add gives the VU's truncated result; the smaller add operand first loses the bits below the VU's two guard bits; exponent-0 results become signed zeros with the U flag worked out per lane; a lane in the dest mask whose product or sum comes out as 0x7F7FFFFF or more (where round toward zero stops, and what an exponent-255 operand, an infinity or NaN to the host, always gives) goes to the C routine (exact double arithmetic, compared with the scalar routines on 64 million results at each `PCX_VU_CHECK` start); the EFU's libm functions and XGKICK run with the host's MXCSR. CLIP compares sign-magnitude integers (exponent 0 is zero), also in the interpreter. An upper result whose register the lower instruction of the pair uses is held in the stack frame until the lower one is done. The other instructions call the interpreter's routines. A block goes straight on to the next one while the cycle budget lasts. Operand stalls are only checked where a lane can still be in flight (written fewer than four pairs before, or before the block for its first three pairs); due results are landed by an x64 routine before a pair that reads the flags and when the block returns, only Q before DIV/SQRT/RSQRT and Q readers, only P before MFP and the EFU (landing is in order and Q/P commute with the flag queue); between readers the flag queue fills up and is emptied in batches (see "VU flag queue" under Performance). VU0 macro-mode FMAC operations use the same four-lane C routines (dated at the cycle itself); the EE recompiler calls the routine of the operation's own form (`vu_macro_fn`). The divider (DIV, SQRT, RSQRT) and the EFU's length, root and reciprocal instructions are called as routines of their own (`vu_jx_lo_fn`), not through the lower-instruction decoder. Blocks are kept per start address and code version and rechecked after any write to micro memory (VIF MPG, the EE window). With AVX a register copy and the operation on it are one VEX instruction (`PCX_VU_NOAVX=1`: SSE forms only). `PCX_VU_INTERP=1` interprets; `PCX_VU_CHECK=1` runs every SSE form on random and edge-case operands against the interpreter at start, compares each macro-mode operation with it, runs the recompiled code first (XGKICKs and interrupts held back), then the interpreter for real over the same pairs, and logs the first difference (none over the test disc's first 2400 frames and the vu tests) |

## Memory cards (R6: runtime/ps2/memcard.c)

SIO2 hands every packet that starts with 81h on SIO2 port 2 or 3 to `mc_xfer` (the cards are SIO2 ports 2 and 3, the pads ports 0
and 1; the disc's MCMAN sends only these). Each slot holds a card. A card answers RECV1 0x1100 (MCMAN accepts an answer when bits
12-15 are 1); a command it does not know (the PS1-style 52h/53h/57h) is not answered and RECV1 gets 0xD000 added.

**DMA blocks.** MCMAN fills the transmit buffer with one 0x24-word (144-byte) block per command and starts DMA 11 (and 12 for
the answers) with that block size and one block per command (BCR = count << 16 | 0x24). The SIO2 takes each command's bytes
from the start of its block and the rest of the block is dropped; the answers are padded to the same block size. This holds whenever there is a block for every command of the batch,
including a single probe in a single block (BCR 0x10024): padding only multi-block transfers left channel 12 waiting for 140
more bytes after each card probe, so it took PADMAN's next poll answers, PADMAN dropped the pad and set it up again, and the
test disc ignored the buttons for seconds after every card check. The block layout ends with the batch. Without that,
every command after the first one in a batch read from the wrong place. Bytes left in the transmit FIFO when a batch ends are
dropped too. The probe MCMAN runs (public ps2sdk mcman source: 11h up to five times with bit 12-15 of RECV1 = 1 and byte 3 not
66h, F3h, SECRMAN, 28h with byte 4 not 66h, 27h with 5Ah and byte 4 = 5Ah, then 26h, 23h and 43h reads) now succeeds.

**Packet.** 81h, command, parameters. The answer is FFh FFh and then N bytes, so the packet is N + 2 bytes. The card keeps a
terminator byte (55h after reset, changed by 27h) that ends most answers.

| Command | Packet bytes | Answer from byte 2 |
|---|---|---|
| 11h, 12h probe | 4 | 2Bh, terminator |
| 21h, 22h, 23h set page for erase, write, read | 9: page (4 bytes, low first), XOR of them, pad | at byte 7: 2Bh, terminator |
| 26h specs | 13 | 2Bh, page size 0200h, block size 16 (both 16-bit, low first), page count 16384 (32-bit), XOR of those 8 bytes, terminator |
| 27h / 28h set / get terminator | 5 | new / current terminator (27h: the answer ends with the terminator just set) |
| 42h write | size + 6: size (1..128), data, XOR of the data, 2 pads | 2Bh, terminator, pads, terminator (last byte) |
| 43h read | size + 6: size | 2Bh, terminator, data (from byte 4), XOR of the data, terminator |
| 81h end of read or write | 4 | 2Bh, terminator |
| 82h erase | 4 | 2Bh, terminator; erases the 16-page block holding the page set by 21h to FFh |
| BFh, F0h-F3h, F7h | any | fixed "accepted" (see Authentication) |

A page is 512 data bytes plus 16 ECC bytes (528 raw), moved as four 128-byte chunks (134-byte packets) and a 16-byte chunk
(a 22-byte packet: the public ps2sdk MCMAN source sizes the ECC packet as 6 + spare size and checks its last answer byte); the
write position inside the page advances with every chunk and is reset by 21h/22h/23h. A write whose XOR does not match is
ignored. The card only answered 134-byte packets before, so the ECC write failed and formatting ended in an error.
With that, the test disc formats a blank card (about 2 s of game time from the Yes), creates its save file (about 6 s; 29 s
and 83 s with the old assumed 8 us card byte, see SIO2) and a fresh boot finds the card formatted.

**Geometry.** 16384 pages, 16 pages per block (1024 blocks), 8,650,752 bytes.

**Image.** `saves\<serial>\Mcd001.ps2` (port 2: `Mcd002.ps2`), the raw page-with-ECC format other PS2 tools read. A new card
is all FFh (unformatted); the game's MCMAN formats it. A file is created on the first write; later changes are written as the
changed byte range about 1/60 s after the last change (at most ~0.5 s of continuous changes), so a crash loses little. Programs
run without a game profile (`--ps2-elf`) keep the card in the exe folder.

**ECC.** `mc_ecc` gives 3 bytes for 128 data bytes: column parity of the bits (the SmartMedia-style code, XOR 77h) and the line
parity of the byte positions that have odd parity, with its complement. The card does not check ECC (MCMAN computes it and writes
it as the 16-byte chunk); `mc_page_ecc` is provided for tools and tests. The exact masks were written from the public
description of the code and have not been compared with a real card image.

**Authentication.** A console's MCMAN asks SECRMAN to run the MagicGate handshake (F0h, F1h, F2h, F3h, F7h), which needs Sony's
keys. PCX replaces SECRMAN with HLE: `SecrAuthCard` and `SecrResetAuthCard` (exports 6, 7) simply return 1 (success) and the
handlers MCMAN registers with SECRMAN are never called, so no handshake bytes go to the card at all. The card is therefore a
plain card with no secret in it; nothing from Sony (keys, tables, cryptography) is in the repository. If a title ever sends
the F-series itself, the card answers a fixed, key-independent acknowledgement. Saves written this way are ordinary files and
not tied to any console.

Not done: MagicGate-protected PS2 saves cannot be verified (a title that needs the card's MagicGate identity would fail), PS1
cards in the PS2 ports, card removal and swapping at run time, bad-block reporting.

## SPU2 (R6: runtime/ps2/spu2.c)

Two cores (core 1 registers at +0x400), 24 voices each, 2 MB sound RAM (kept as
1M halfwords; every address below is a halfword address unless it says bytes).
Registers are at IOP 0x1F900000. `spu2_run` gets IOP cycles and makes one
48 kHz sample per 768 of them (both cores, core 0 first); the output is
resampled to 44.1 kHz by linear interpolation and pushed to the host in
512-frame chunks. This replaces the R5 stand-in described in the IOP section
(STATX always 0x80, now a real bit 7, see Transfers).

Register map (offsets in a core; the register layout is that of the ps2sdk
`spu2regs.h` and `spu2_mmio_hwport.h`):

| Offset | Register |
| --- | --- |
| 0x000 + 0x10 * voice | VOLL, VOLR, PITCH, ADSR1, ADSR2, ENVX, VOLXL, VOLXR |
| 0x180, 0x184, 0x188, 0x18C, 0x190, 0x194 | PMON, NON, VMIXL (dry left), VMIXEL (wet left), VMIXR (dry right), VMIXER (wet right): first halfword voices 0-15, second 16-23 |
| 0x198 / 0x19A / 0x19C | MMIX / ATTR / IRQA (two halfwords, high first) |
| 0x1A0 / 0x1A4 | KON / KOFF (two halfwords, voices 0-15 then 16-23) |
| 0x1A8, 0x1AC, 0x1B0 | TSA (two halfwords), the data port, ADMAS |
| 0x1C0 + 12 * voice | SSA, LSAX, NAX (each two halfwords, high first) |
| 0x2E0, 0x2E4-0x338, 0x33C | ESA, the reverb offsets (two halfwords each), EEA (high part only) |
| 0x340, 0x344 | ENDX (two halfwords), STATX |
| 0x760 + 0x28 * core | MVOLL/R, EVOLL/R, AVOLL/R, BVOLL/R, MVOLXL/R (current master volume, read-only), then the reverb volumes IIR_ALPHA, ACC_COEF_A-D, IIR_COEF, FB_ALPHA, FB_X, IN_COEF_L/R |
| 0x7C0, 0x7C2 | SPDIF_OUT; SPDIF_IRQINFO |

- **Voices.** ADPCM blocks of 8 halfwords decode with the PS1 filters; the
  flags are loop end (1), repeat (2) and loop start (4). Loop start writes
  LSAX; loop end sets the ENDX bit and jumps to LSAX, and a block without the
  repeat flag ends the voice. KON loads NAX from SSA, sets LSAX to SSA, clears
  the ENDX bit and starts the attack; KOFF starts the release. Pitch 0x1000 is
  48 kHz, 4-point Gaussian interpolation (the PS1 table), pitch modulation
  from the voice below, a noise generator clocked by ATTR bits 8-13. ENVX,
  VOLXL/R and NAX read live. ADSR1/2 and the volume and sweep formats are the
  PS1 SPU's (ADSR1 bit 15 exponential attack, 14-10 shift, 9-8 step, 7-4 decay
  shift, 3-0 sustain level; ADSR2 15 exp, 14 decrease, 12-8 shift, 7-6 step,
  5 release exp, 4-0 release shift; voice and master volumes: bit 15 sweep,
  else value * 2 with bit 14 the sign).
- **Mixing.** Each voice goes to dry (VMIXL/VMIXR) and wet (VMIXEL/VMIXER);
  MMIX gates the groups: bits 11/10 voice dry L/R, 9/8 voice wet L/R, 7/6 ADMA
  dry L/R, 5/4 ADMA wet L/R, 3/2 external input dry L/R, 1/0 external input
  wet L/R. This assignment is inferred from the defaults the sound library
  writes (0xFF0 on core 0, 0xFFC on core 1) and from the library clearing
  bits 7-6 when an AutoDMA stream ends; the left/right order inside each pair
  is a guess. Core 1's external input is core 0's output (after core 0's
  master volume), scaled by core 1's AVOL; the AutoDMA input is scaled by
  BVOL; EVOL, AVOL and BVOL are plain signed 16-bit values (the library
  writes 0x7FFF to core 1's AVOL for full level). ATTR bit 15 off silences
  the core; bit 14 (mute) is ignored.
- **Reverb.** ATTR bit 7 runs the PS1 reverb network (same-side and
  different-side reflections, four comb taps, two all-pass filters) at 24 kHz
  inside ESA..EEA (EEA is (EEA high << 16) | 0xFFFF), with the offsets from
  ESA: FB_SRC_A/B are the two all-pass sizes, the 20 address registers 0x2EC-
  0x338 follow the PS1 order (same L/R, comb 1, comb 2, same source, diff
  destination, comb 3, comb 4, diff source, all-pass 1, all-pass 2), the
  volumes are IIR_ALPHA = wall-IIR, ACC_COEF = combs, IIR_COEF = wall,
  FB_ALPHA/FB_X = all-pass, IN_COEF = input. The mapping of the SPU2 names to
  the PS1 network is positional (the register blocks are laid out in the same
  order), not taken from a document, so the reverb is approximate. The reverb
  output times EVOL is added to the dry mix before the master volume.
- **Transfers.** TSA is a 20-bit halfword address that every manual write or
  read of the data port (0x1AC) and every DMA advances (and writes back to the
  TSA registers). Manual writes land in sound RAM at once, so STATX bit 10
  (manual transfer in progress) never shows. IOP DMA channel 4 (core 0) and 7
  (core 1) call `spu2_dma_write/read`, which take everything at once. STATX (offset 0x344,
  per core) has one modelled bit: bit 7, set when a DMA transfer ends and
  cleared by the next ATTR write; bit 10 (busy) and the rest read 0. This is
  what the sound library needs: its reset writes ATTR = 0x8000 and waits for
  STATX & 0x7FF to read zero, and its DMA-done handler waits for bit 7. The
  values are inferred from that library's code, not from a document. (Before
  R6 part C STATX was a constant 0x80, so the reset always timed out with
  "SPU:T/O [wait (reset)]".) The ATTR DMA mode bits are plain storage.
- **AutoDMA.** While ADMAS has a core's bit set, DMA writes are 1024-byte
  blocks (256 left samples, then 256 right) into the two MEMIN buffers at
  0x2000 (core 0) or 0x2400 (core 1) halfwords (left at +0, +0x100; right at
  +0x200, +0x300). `spu2_dma_write` returns 0 (the DMA retries) while the
  buffer it needs is still unread; the mixer reads a buffer sample by sample
  once the whole block has arrived and plays silence while the next block is
  late. Clearing the core's ADMAS bit resets the stream.
- **IRQ.** With ATTR bit 6 set, an access of the IRQA address by a voice's
  block fetch, a data port or DMA transfer, or a reverb write raises IOP
  INTC bit 9 and sets SPDIF_IRQINFO bit 2 (core 0) or 3 (core 1). The flag
  stays until the driver clears that core's ATTR bit 6, which is what the
  library's interrupt handler does.
- **Testing.** `PCX_SPU2_WAV=<path>` records the 48 kHz stereo output to a
  WAV file (the header is kept valid while the file grows). With logging on,
  the first key-ons of each core and the first audible output sample are
  logged.

Known gaps: the 4-tap FIR resampler and the reverb's real 48 kHz
down/up-sampling, the capture buffers, the external CD/SPDIF inputs and
volume sweeps of EVOL/AVOL/BVOL are not modelled; STATX models bit 7 only;
voices start at the next sample instead of the hardware's key-on delay;
timing is approximate.

## IPU (R8: runtime/ps2/ipu.c)

The Image Processing Unit decodes MPEG-1/2 video for the FMV libraries. Files: `ipu.c` (registers, FIFOs, bit reader,
commands), `ipu_vlc.c` (the variable length code tables), `ipu_dct.c` (scans, quantisation, IDCT, colour conversion),
`ipu.h` and `ipu_dec.h`. Sources are in `docs/SOURCES.md`.

| Feature | Status | Notes |
| --- | --- | --- |
| IPU_CMD (0x10002000), IPU_CTRL (+0x10), IPU_BP (+0x20), IPU_TOP (+0x30) | implemented | CTRL: IFC, OFC, CBP (set by BDEC/IDEC), ECD (invalid code), SCD (IDEC met a start code), IDP, AS, IVF, QST, MP1, PCT (writable), RST (writing 1 resets and raises the IPU interrupt if a command ran), BUSY. CMD reads the result of the last FDEC/VDEC, or the next 32 bits when data is in the FIFO and no command was sent yet (ps2tek). Bit 63 of CMD and TOP (word at +4) is BUSY; TOP's is also set when fewer than 32 bits are available. BP: bit position, IFC, FP (the 2-quadword internal buffer) |
| Input FIFO (8 quadwords): DMA channel 4 and 128-bit writes to 0x10007010 | implemented | the bit reader keeps what a unit has read until the unit finishes, so a macroblock larger than the FIFO decodes; a unit that runs out of data is undone and retried when more arrives. A CPU write to a full FIFO runs the IPU until there is room (the real bus would stall) |
| Output FIFO (8 quadwords): DMA channel 3 and 128-bit reads of 0x10007000 | implemented | a macroblock's output waits in an internal buffer and moves into the FIFO as it drains; the command ends when everything is in the FIFO. A CPU read of an empty FIFO runs the IPU until data appears, else reads zero |
| BCLR | implemented | clears the FIFO and the buffer, sets BP |
| IDEC | implemented | one slice: macroblock address increment (none before the first macroblock, whose stream starts at its macroblock type: the PAL fighting game's intra movies misparse otherwise), intra macroblock type (table B-2), optional DCT type bit (DTD), quantiser_scale_code, six blocks, IDCT, colour conversion to RGB32 or RGB16 (OFM), DTE dithering (RGB16), SGN; QSC from the command, updated by macroblock_quant; DC predictors reset at the start of the command; ends when the next 23 bits are zero (SCD set), or (assumed from the PAL fighting game's intra movies, which end each picture in one more address increment and zeros up to a byte-aligned start code, then skip the start code with FDEC) when the bits up to the next byte boundary are followed by a start code: the bit pointer is left on the start code |
| BDEC | implemented | one macroblock: intra (MBI) or non-intra (reads the coded_block_pattern code, table B-9, and decodes only the coded blocks); DCR resets the DC predictors; DT (field DCT) puts the luma lines back in frame order; output is RAW16, 384 signed 16-bit samples (48 quadwords): luma as a 16x16 raster, then Cb and Cr 8x8 (assumed from the PAL fighting game's ending movie: its library adds its prediction to this and sends the sum to CSC; with the luma raster all 74 pictures checked match an independent MPEG-2 decoder within IDCT rounding, with four 8x8 luma blocks every moving macroblock drifted and the CSC input was scrambled); intra samples clipped to 0..255, non-intra residuals to -256..255 |
| VDEC | implemented | tables: macroblock address increment (35 = macroblock_escape, add 33; 34 = MPEG-1 stuffing), macroblock type for I/P/B/D pictures (PCT), motion code (signed, sign bit read), DMV. Result: the value in bits 0-15 (signed), the code length in bits 16-31, 0 for an invalid code (assumed, see below) |
| FDEC | implemented | skips FB bits, result = next 32 bits (not consumed) |
| SETIQ | implemented | 64 bytes in zigzag order into the intra (IQM 0) or non-intra matrix; defaults are the MPEG-2 default matrices |
| SETVQ, PACK | approximate | SETVQ reads the 16-entry RGB16 palette (32 bytes). PACK takes RGB32 macroblocks and writes RGB16 (DTE dither) or INDX4 (nearest palette entry by squared RGB distance, low nibble first) |
| CSC | implemented | reads MBC macroblocks of 4:2:0 bytes (Y 256, Cb 64, Cr 64) and writes RGB32 or RGB16 |
| SETTH | implemented | TH0 (bits 0-8) and TH1 (bits 16-24); alpha = 0x00 if Y < TH0, 0x40 if Y < TH1, else 0x80 |
| Decoding | implemented | MPEG-2 and MPEG-1 (MP1): zigzag and alternate scan (AS), intra VLC format (IVF, table B-15), linear and non-linear quantiser scale (QST), intra DC precision 8/9/10/11 bits, the first-coefficient rule for non-intra blocks, escape codes (MPEG-2 12-bit level, MPEG-1 8/16-bit), inverse quantisation with saturation, MPEG-2 mismatch control and the MPEG-1 oddification |
| IDCT | implemented | separable, 13-bit constants, 64-bit second pass; against a double-precision reference over 1.28 million samples (dense and sparse blocks, coefficients up to +-2047) the largest error was 1 (a rounding tie) |
| Interrupt | implemented | every command that finishes raises INTC bit 8 and calls the INTC handlers at the end of the slice |
| Timing | approximate | IDEC 900 EE cycles a macroblock, BDEC 600, CSC and PACK 350, SETIQ 100, others at once; the output and input DMA beats cost 2 EE cycles each. Register reads while BUSY advance the IPU by the EE cycles that passed |

Approximate or unverified against hardware (ps2tek does not give them): the bit layout of the VDEC macroblock-type
value (this implementation returns flags: 1 intra, 2 pattern, 4 backward, 8 forward, 16 quant), the VDEC result
word (value in bits 0-15, code length in bits 16-31, 0 = error) and the values 35 (escape) and 34 (stuffing) for
the macroblock address increment, and the RAW16 luma raster of BDEC: all four are what the PAL fighting game's MPEG
library expects (it reads the value from bits 0-15 and takes 0 as an error), and with them its ending movie's I, P
and B pictures match an independent MPEG-2 decoder; whether BDEC outputs field-DCT luma in frame order; the dither matrix
({-4,0,-3,1},{2,-2,3,-1},{-3,1,-4,0},{3,-1,2,-2}); the RGB16 alpha bit (taken from alpha bit 6); the PACK nearest-colour
rule; that IDEC's first macroblock has no address increment and that a slice also ends at a byte-aligned start code (both from one game's movies, not a hardware test); the CSC rounding (BT.601 with 7-bit coefficients, chroma replicated); that IPU_CTRL.RST keeps the quantiser
matrices and thresholds; the busy times. Not implemented: D (DC-only) pictures beyond the one-bit macroblock type,
4:2:2 and 4:4:4 chroma, IDEC macroblocks that skip addresses (the increment is decoded and ignored), the error
conditions the hardware reports in ECD beyond an undecodable code.

Verification (tests are throwaway programs in a scratch folder, not in the repository): the IPU files are compiled
into a harness that feeds bitstreams made by an MPEG-2/MPEG-1 encoder and compares with an independent decoder.
Intra pictures through IDEC (default and custom matrices, 8/9/10/11-bit DC, IVF, alternate scan, non-linear
quantiser, field DCT, high bit rates with escapes, MPEG-1): all 16x16 macroblock rows decode with a largest RGB
difference of 3 against the reference YCbCr converted by the same colour conversion. I, P and B pictures through
VDEC, FDEC and BDEC with a small motion compensator written in the harness (half-sample vectors, bidirectional
prediction, skipped macroblocks): ten-frame streams match the reference within 2 levels on every sample, with no
parse error. A guest program run in PCX (hand-assembled, DMA through channels 4 and 3, FDEC, IDEC, an INTC check) produced
the same bytes as the harness. In a game: the PAL fighting game's ending movie (MPEG-2, 640x448 interlaced, I, P and B
pictures decoded by its own library with VDEC, FDEC, BDEC and CSC): the CSC input of its first 74 pictures (its own
reconstruction) matches an independent decoder run on the movie's video sectors, I pictures exactly, P and B within 1
level (mean difference 0.03).

## Performance (R7)

Measured on the test disc with `--fast --frames 1500` (about 25 s of guest time; the start-up, the first scenes and
the first minute of play). Where the time went at the start of R7, from the built-in sampler (`PSX_PROFILE=1`, summarised by
`tools/profile.py` against `build\pcx.map`): the EE interpreter about 53%, `gs_mem_rd`/`gs_mem_wr` (a division-heavy block
lookup per pixel) 22%, the rest of the rasteriser and the read-out 14%, the IOP scheduler tick 4%.
Result: 105-141 s before, 36-51 s after (the machine was shared with other work, so each figure is a range of runs); in a
window the test disc went from about 11 to about 36 frames per second. Everything below is output-identical: the screenshots (every 100 frames), the SPU2 WAV (`PCX_SPU2_WAV`) and the
`--tty` output of the 1500-frame run are byte for byte the same as before, and so are the ps2autotests results.

- **EE memory access** (`ee_cpu.c`): fetches, loads and stores to main RAM through kuseg/kseg0/kseg1 go straight to
  the RAM array (the test is the same one `xlate()` in `ee_mem.c` makes); everything else takes the general path. The
  access size is a switch with fixed-size copies (a run-time-length `memcpy` was a library call, and a load built in a
  zeroed temporary stalled on store forwarding). `g_ee` is 64-byte aligned: the compiler merges the `branch_next` and
  `exc` flags into one 8-byte store, and at the old address that store straddled a 4 KB page and was the hottest
  instruction in the program.
- **Loop skipping** (`ee_loop.c`, `loop_hit()` in `ee_cpu.c`): the guest spends most of its time in busy-waits (poll a
  DMA channel with a timeout counter, a software `for (i = 0; i < 1000; i++);` delay, wait for the vertical blank in
  INTC_STAT). While a slice runs nothing but the EE can change RAM or those registers (the DMAC, timers, IOP and kernel
  run between slices), so such a loop is determined by its own state. When the same backward branch has been taken eight
  times in a row, one more iteration is run while its instructions are recorded, and the recording is executed
  symbolically with every register and memory word as an affine function of the iteration number. The skip is applied
  only if it is proven that (1) the instructions are of the kinds that can be expressed (add and subtract, compares,
  loads and stores of words and doublewords at fixed addresses, branches, logic and shifts on constants), (2) after
  one iteration each register and each word read before being written holds exactly what the next iteration starts with,
  (3) for the iterations skipped every branch goes the same way, every compare gives the same answer and no 32-bit
  result wraps, (4) every load outside main RAM is of INTC_STAT/MASK, a DMAC register or scratchpad (plain state), and
  no store goes outside main RAM or into the loop's own code. Then up to as many iterations as the slice has left are
  applied at once: registers become `c0 + c1 * k`, the stored words get the value of iteration `k - 1`, and the cycle
  count, COP0 Count and the performance counters advance by `k` times the iteration length, so the guest cannot tell.
  The slice still ends after the same number of instructions. A loop that cannot be proven is left to the interpreter
  and remembered (1024 entries; 32 kept in save states), so it is not analysed again. `PCX_NO_SPIN_SKIP=1` turns it off
  (a `PCX_EE_TRACE` run never skips). This took the interpreted instructions of the 1500-frame run from 3.6 billion to
  0.9 billion. The same loops come back every 500-cycle sub-step (the vertical-blank wait on INTC_STAT alone was about
  4200 analyses a frame in gameplay): a proven loop that stores nothing is kept with its start registers, slopes,
  proven length and the words it reads; hit again with the same code, the same words read and every register it names
  at start + q x slope, it is in iteration q of the proven run and is skipped without recording or analysis. A slice
  that starts inside the loop skipped last takes it up at its first branch instead of after eight. Neither changes what
  is skipped, only when: loop skipping (analysis, recording, hit handling) went from about 5% of the main thread to about 1% (gameplay, screenshots identical).
- **GS** (`gs_mem.c`, `gs_draw.c`, `pcrtc.c`): the block lookup uses shifts instead of six divisions, and the
  32-bit-per-pixel formats (CT32, CT24, Z32, Z24, nearly every pixel drawn) have a short path with constant page and block
  sizes; the PCRTC reads the displayed row block by block (`gs_read_row`); a host-to-local transfer works out its
  destination layout once and steps the pixel position instead of dividing by the width per pixel, and takes 32- and
  16-bit IMAGE data a whole pixel at a time; a fragment only reads the old frame buffer
  pixel when something uses it; sprites build the fixed part of the fragment once and compute texture coordinates per
  column and per row; triangles step the integer edge functions and interpolate only the attributes they use;
  `log2` is skipped when Q is exactly 1; the surface reads and writes, the texel fetch and the frame-buffer decode/encode
  are forced inline into the fragment path (they were calls), and a bilinear sample wraps its two columns and two rows
  once instead of once per texel.
- **EE FPU** (`ee_fpu.c`): `pack()` finds the top bit of the mantissa with `_BitScanReverse64` instead of a bit loop,
  as `vu.c` already did; the results are the same bit for bit.
- **IOP run loop** (`iop.c`, `iop_cpu.c`, `iop_mem.c`, `iop_thread.c`): every 32 IOP cycles the loop runs the devices,
  the root counters and the scheduler tick. The counters' IOP-clock sources (divided by 1, 8, 16 or 256) shift instead
  of a 64-bit divide per counter (the pixel clock and HBLANK divide by constants); the DMA step visits only the active
  channels, in the same order, from a mask kept with the channels' flags (not in save states: rebuilt from the flags
  when one loads); the scheduler tick's "nothing due yet" test is inline in the loop; and a slice's instructions run in
  one loop with the interpreter step inlined (a call per instruction before). The IOP went from about 7.3% to 5.4% of
  the main thread's samples in gameplay, about 2% less main-thread CPU time.
- **VIF UNPACK** (`vif.c`): the quadwords an UNPACK reads whole go into the queue together and the unit runs once
  after them (see the DMAC row); with no mask, every mode (offset, difference, mode 3) takes the direct path; 8- and
  16-bit parts on a word boundary (V2-16, V4-16, V4-8) come straight from the words; the MASK table is kept for the
  last MASK value in a static (a cache: the Vif is stored whole in save states). The VIF went from about 11.6% to
  8.5% of the main thread's samples in gameplay, about 2.8% less main-thread CPU time.
- **EE recompiler short blocks** (`ee_jit.c`): the table of short blocks has 256K entries in buckets of 4 (16K, direct
  mapped, before). In gameplay the old table replaced entries still in use for 86% of the short blocks it made: over
  600 000 blocks compiled in 1500 frames and the 128 MB code buffer filled and restarted every 500 frames; now under
  65 000 and no restart, about 0.8% less main-thread CPU time. Which blocks are kept changes only what is compiled
  again, never what runs.
- **GIF decoding** (`gif.c`): a tag's data is decoded as a run of quadwords with the tag's state in locals (the PACKED
  layouts inlined), not one pass of the decoder loop per quadword with a `gs_priv_stalled()` call each; inside a
  tag only a SIGNAL write can change what that loop checked, so a PACKED run hands back after an A+D write to
  0x60-0x6F. Data arriving at an empty path queue (XGKICK from VU1 memory, DMA channel 2, VIF1 DIRECT) is decoded
  where it is and only what is left is queued; XGKICK no longer copies through a buffer. Same writes in the same order.
  The GIF went from about 6.1% to 3.2% of the main thread's samples in gameplay, about 2.5% less main-thread CPU time.
- **VU flag queue** (`vu_jit.c`): an FMAC result's flags wait four cycles in a 16-entry queue. The recompiled code pushed
  each one with a look at the count (load, compare, branch, index from head and count) and, when the queue was full,
  landed the due ones one at a time, each landing rewriting the head, the count, MAC and the status word in memory
  (about 28 instructions an entry, the status word a chain through memory). Now a push writes its slot through a
  register that holds the queue's next slot and only counts it: the most entries the queue can hold is known where the
  code is made (at most 8 when a block starts, one more per pushing instruction; at 16 the due ones are landed first,
  which leaves at most 3; a block that may leave more than 8 lands at its end when it does), so the queue is never
  full at a push. The landing routine walks the due entries with head and count in registers, ORs the MAC values
  together and works the status out once: landing m1..mk in turn leaves MAC = mk and status = (status & 0xFF0) |
  any(mk) | any(m1 | ... | mk) << 6, since each landing replaces bits 0-3 and only adds to the sticky bits. The same
  results land by the same cycles and the queue's memory holds the same entries in the same slots (the save state after
  1500 gameplay frames is byte for byte the same; `PCX_VU_CHECK`: 0 of 7.3 million runs differ). Five pairs run at the
  same time from a gameplay state, 1500 frames: main-thread CPU time 4.4% less (3.0-4.8%).
  After that: the landing loop steps the slot offset itself and takes an entry's MAC, kind and clip as one word (8
  instructions an entry, 13 before); an FMAC operation on all four lanes no longer masks the MAC bits it gathered
  (the shuffle left the rest clear); and the test for "the host cannot hold this" looks at the products and sums
  only, not at the operands as well (4 instructions fewer in a MADD, 2 in an ADD or MUL): an operand of exponent 255
  is an infinity or NaN to the host, so its product or sum has exponent 255 too, and the cut of the smaller add
  operand never touches it. The self-test (which has exponent 254 and 255 operands in every form): 0 of 1 884 000
  differ. Two sets of five pairs: 0.9% and 2.0% less main-thread CPU time (the machine was busy; about 1.5%).
- **Shorter VU code** (`vu_jit.c`): the recompiled VU code responds to its size (the processor fetches and decodes it
  by the byte; a block of 64 pairs was up to 30 KB, far more than fits a decoded-instruction cache). Displacements
  were always four bytes. They take one byte when they fit, and the two base registers point where the busy fields
  do fit: the constants are addressed from 128 bytes in (the eleven the FMAC code uses most fall inside), and the Vu
  from 512 bytes in (ACC, I, Q, the flags, the integer registers and VF24-VF31); small immediates take one byte too.
  The largest block went from 29856 to 26304 bytes. Five pairs: 2.8% less main-thread CPU time (all five faster).
  With AVX (and the system saving its state; `PCX_VU_NOAVX=1` turns it off) a register copy and the operation on
  the copy are emitted as one VEX instruction (`movdqa t, a; pand t, b` as `vpand t, a, b`): the emitter holds a
  copy back and the next instruction takes it up if it is one of the two-operand operations with the copy as its
  destination, otherwise the copy is emitted as before. A MADD goes from about 100 instructions to about 83 (the
  largest block from 26304 to 23856 bytes), with the same lanes computed. The self-test and `PCX_VU_CHECK` pass
  with and without it, and the pictures and the save state are the same both ways. Five pairs: 1.6% less
  main-thread CPU time (all five faster) on a processor that already drops register copies when it renames; one
  that does not (the first AVX processors) stands to gain more.
  Then the adder's mask (which low bits the smaller operand loses) is worked out with the exponent difference left
  in the exponent field, and comes out of the conversion already negated: 13 instructions where there were 17. A
  broadcast operand (a lane, I or Q) is one `vbroadcastss` with AVX, and the push of an operation that wrote a VF
  register reuses the ready cycle it has just computed. Six pairs: 1.7% less main-thread CPU time (five faster).
- **MPG and the recompiler's blocks** (`vif.c`): the VIF marked VU micro memory as written (which makes every
  recompiled block recheck its words before it runs again, and ends the run of chained blocks) each time it looked
  at a pending MPG, also while it only waited for the running program to end or for data. It marks it when it writes.
  Five pairs: 0.5% less main-thread CPU time (all five faster, 0.3-1.8%).
- **More MMI in the EE recompiler** (`ee_jit.c`): gameplay sent about 52 000 MMI instructions per VBlank to the C
  routine (counted: PMADDH 22%, PSRAW 16%, PCGTW 9%, PMFHL 8%, PMULTH 8%, PSRLH 8%, PMINH 7%, PMAXW 6%, PMINW 6%,
  PSLLW 4%, PROT3W 3%, the rest under 1% each). Now SSE2 in the block: the shifts by a constant (PSLLH, PSRLH,
  PSRAH, PSLLW, PSRLW, PSRAW), the compares (PCGTW/H/B, PCEQW/H/B), PMAXH, PMINH, PMAXW and PMINW (as a compare and
  a select: SSE2 has no signed word maximum), PROT3W, PEXEW, PINTEH, PMFHL's LW, UW and LH forms, and PMULTH and
  PMADDH (the eight signed products from pmullw and pmulhw, spread over LO, HI and rd as the interpreter does).
  `PCX_EE_CHECK`: 0 of 21 million gameplay blocks differ; the ee_simd tests pass as before. Five pairs: 0.6% less
  main-thread CPU time (all five faster, 0.2-3.1%).
- **VU routines called straight** (`vu.c`, `vu_jit.c`, `ee_jit.c`): in gameplay VU1 runs about 55 000 DIVs and 15 000
  ERLENGs per VBlank, and the EE about 70 000 COP2 FMAC operations. The recompiled VU code called the interpreter's
  lower-instruction routine for each DIV, SQRT, RSQRT and EFU length, root or reciprocal (its field decoding and two
  switches every time): each now has a routine of its own, the same code the interpreter's case runs. The EE
  recompiler called `vu_macro_upper` for every COP2 FMAC operation (decode the operation, look its routine up, call
  it through a pointer shared by all of them, then the landing): it now calls a routine made for the operation's
  form, with the same steps in it, picked when the block is compiled. The EFU multiplier's left-out digits (a loop of
  four data-dependent tests per product, three products per length) are one expression: bit 2i of
  `(t >> 2) & ~(t & t >> 1)` for `t = b << 1`, checked against the loop for every 12-bit pattern. Five pairs run at
  the same time, 1500 gameplay frames: main-thread CPU time 3.7% less (3.2-4.5%); `vu.c` went from 12.1% to 8.9% of
  the main thread's samples.
- **Compiler flags** (`build.bat`), each measured as builds run at the same time from the gameplay state, 700 frames,
  two drawing threads, main-thread cycles. `/Ob3` (more inlining): 1.2% less, six runs of six (1.0-1.4%), kept.
  `/GS-`: nothing (four runs, 0.9% less to 0.6% more). `/Gw` gives an exe of the same size and was not timed alone;
  `/Gy` and `/OPT:REF,ICF` were already on by default. `/GL` with `/LTCG`: 1.6% less (2.1% with `/Ob3`), but
  **not usable**: MSVC 19.52 then takes the static sector buffer of `read_event` (`cdrom.c`) for all zeros although
  `fread` fills it one call down, drops the XA test, and PS1 discs lose XA sound. The PS2 checks all passed with that
  build; only the PS1 comparison showed it. Profile-guided optimisation needs `/GL`: 5.3-6.9% less on the whole
  program (PAL fight 8.7%, heavy stage 8.4%), 8.1% on the main-thread PS2 files alone, which leaves `cdrom.c`
  out. It is not in the build: the compiler fault's exact trigger is not known, and with `gs_draw.c` in the profile
  the linker twice grew past 14 GB without finishing.

Not done and what is next: the EE and VU recompilers (`ee_jit.c`, `vu_jit.c`) and the cached next-wake time in
`hle_tick()` came after R7, so the EE interpreter and the IOP thread scheduler are no longer the limit. The rasteriser
handles each fragment through `frag()`; textured sprites have per-column lookups, a decoded box and a build per format
(see "Sprite fill" below), triangles a build per format. On the main thread the VU work above (from "VU flag queue" on) took 16% off the
CPU time in gameplay (five pairs of the build before and after, run at the same time: 15.7-18.2%): alone on the
development machine with two drawing threads, 47-48 to 58 VBlanks per second, the main thread's part of a VBlank 19.2
to 15.3 ms. The recompiled VU code is still the largest item there, about 28% of the samples. What is left in it is
the FMAC arithmetic itself: a MADD is about 77 instructions with AVX and 95 without, most of them the exact add (the
cut of the smaller operand, the zero and underflow lanes, the flags), and it costs by its size, so fewer instructions
or bytes per operation is what pays (shorter dependency chains did not: keeping written registers in xmm8-xmm15, one
stall check per register instead of per lane, the divider's quotient inline and macro-mode flags landed without the
queue were each exact and each gained nothing measurable). After it come the VIF (10%), the COP2 macro operations and
the EFU in `vu.c` (10%), the DMAC (6.5%), the EE recompiler's code (6%), the IOP (6%) and the GIF (5%), each spread
over many small costs, and the wait for the GS at the read-out (about 1 ms per VBlank). Real speed in gameplay on
the main thread alone needs 16.7 ms per VBlank on the machine it runs on.

### GS drawing threads (`gs_thread.c`, `gs_draw.c`)

The GS thread applies the register writes in order as before, but no longer draws: it builds the drawing state once
per change of a register `draw_setup` depends on (a set-up block, shared read-only; rewriting a register with the value
it holds, or a per-context or texture register the drawing does not use at the time, is not a change, and a CLUT load
counts as one only when an entry differs) and passes each primitive through
a ring to `PCX_GS_THREADS` band threads (default two fewer than the processors, at most 6; `1` keeps the single-thread
path). Every band thread reads every primitive in order and draws only the rows whose 8-row strip it owns (strip `s`
belongs to thread `s mod N` to begin with; strips then move between threads, see below), so each pixel is drawn by one
thread at a time in the original order. Nothing about the console changes; the output is byte for byte the same for any
thread count.

That holds as long as no thread touches memory another thread writes at the same time. Tracked per 8 KB page. A wait
between primitives ("waits for" below) is carried by the later command and made by the band threads: none draws it, or
anything after it, before every thread has finished the earlier writes or reads. The GS thread goes on setting up the
next primitives meanwhile. Only the GS thread's own memory work (CLUT loads, IMAGE, copies, re-used CLUT copies and
set-up blocks, a full ring) makes it wait itself.

| Case | Handling |
| --- | --- |
| Frame/depth writes, same layout (base, width, format) | free: a layout ties each word to one pixel, so to one thread |
| Depth buffer with a test of ALWAYS or NEVER (or none) and ZMSK | not tracked: `frag` reads depth only for GEQUAL and GREATER and writes it only without ZMSK, so its pages are untouched (the PAL fighting game's effect stages draw with ZTST ALWAYS, ZMSK and a Z16S buffer on the CT16 frame's address: about 660 commands a VBlank were drawn alone as "two layouts over one page") |
| Page written with a second layout (a buffer reused in another format, Z over a frame buffer) | waits for the earlier writes |
| Texture page with writes still running | waits for them; pages are bounded by the primitive's own texture coordinates (a convex combination of the vertex values, every reachable mip level, the wrap modes) |
| Write to a page a running primitive reads as a texture | waits for those reads |
| Primitive reads its own target, writes two layouts over one page, or its layout is not one-to-one (wider than FBW, wraps round the 4 MB) | drawn whole by one band thread (every row, in order, as one thread drawing everything) once the commands drawn by every thread that touch its pages are done; while any such primitive runs the next ones go to the same thread, so they do not wait for each other; a later command touching their pages waits for them |
| Sprite whose texture is its own frame buffer (same layout, one mip level, no depth write) and every texel it reads inside itself lies below its pixel's row, or on it and not to the left | once every earlier command is done one band thread copies its texture pages (the GS thread goes on); the band threads draw it reading the copy (in drawing order each read sees the old value anyway), and nothing after it before the copy is taken |
| Block mode: from a set-up block's fifth primitive, when its whole scissor rectangle (frame and depth pages) and whole texture (every level and wrap range) pass the checks above as one primitive | checked and waited for once (by its first command in block mode); its later primitives skip the per-page work, the pages count as written by the block's last command |
| CLUT load (TEX0/TEX2 CLD) | waits for writes to the CLUT's pages; the expanded entries a texture reaches (256, or the 16 at its CSA offset) live in 2048 copies, more than the 1024 set-up blocks, so running primitives keep theirs and re-using a copy never waits |
| Host-to-local IMAGE | TRXDIR waits for drawing on the destination pages; a later IMAGE word waits for a primitive queued in between that touches them |
| Local-to-local copy | waits for all drawing |
| PCRTC read-out | a command of its own, read by every band thread in its strips; waits for the writes to the picture's pages, a later write or IMAGE word into them waits for it |
| Local-to-host, `gs_sync` | wait for all drawing |
| Save state load | new set-up block; an IMAGE transfer still open waits for all drawing until the next TRXDIR |

`PCX_GS_STATS=1` logs, with each status line, the band threads' summed busy time and how much of it they spent
waiting for each other, the GS thread's time waiting for them, primitives, the GS thread's waits, commands carrying a
wait, primitives drawn by one thread alone, sprites drawn from a copy and strips moved between band threads.

The waits between primitives moved from the GS thread to the band threads: in gameplay about 20 a VBlank had the GS
thread drain up to 2000 queued commands (a sprite reading the target the previous primitive drew, a depth page last
written with another width), 15 ms per VBlank at 2 band threads with nothing else running. Pairs run at the same time
(same load), 1000 gameplay frames from a save state, 2 band threads: GS thread busy 49-51 -> 41-44 ms per VBlank, the EE
waiting for it 23-24 -> 21 ms, wall 2-4% less; the band threads wait for each other about 5 ms per VBlank each.

Measured on the test disc's 3600-frame boot (`--fast`, one machine, other work running, so +-10%): GS thread busy
56 -> 25 ms per VBlank, the EE waiting for it 26 -> 2 ms, 17.6 -> 22 pictures/s, 155 -> 130 s wall. 2, 4 and 8
threads land within a few seconds of the default; 15 (more threads than free cores) is slower than 1. The GS thread
setting up primitives (~25 ms) and the EE (~40 ms) are now the limit, not the drawing. A band thread spins 2000 pauses
before it sleeps: 300 was clearly slower (wake-ups), 20000 the same as 2000. Each case gave the same screenshots as
the single thread.

The EE waits for the GS thread and the band threads only at a sync (local-to-host,
save states): it spins 4000 pauses, then sleeps on an event that the last thread to get there sets (it polled with
SwitchToThread and Sleep(1)/Sleep(0) before, which kept a core busy). The GS thread's own waits for the band threads
do the same (they polled with SwitchToThread/Sleep(0)): 4000 pauses, then an event set by the band thread that gets
there. Each band thread publishes its count with a LOCK-prefixed exchange before it looks at the waiters' flags, and a
waiter raises its flag with one before it looks at the counts, so a wake-up is never lost or late. On a shared machine,
pairs of runs at the same time, 1000 gameplay frames from a save state, 2 band threads, the GS thread busy went down
8-18% and the EE's wait for it 20-24% in both run orders, wall about 1% less. The producer wakes a sleeping GS thread once per
sleep, not at every publish. The queue positions (`gs_thread.c`: the producer's, the worker's, the producer's private
count; `gs_draw.c`: the position the band threads poll) each sit on a cache line of their own, the producer checks
for room against its last look at the worker's position, publishes every 64 entries instead of 16, and the
publish/sleep hand-shake uses a LOCK-prefixed exchange (the same full barrier as MFENCE, and cheaper). The GIF decoder
writes its registers (PACKED, REGLIST, A+D, IMAGE words) with an inline `gs_put` (`gs_queue.h`) that stores the entry
itself and calls `gs_write_reg` only when that would do more (no room, a publish due, the queue not running) or for
SIGNAL/FINISH/LABEL: the same entries and the same publishes as before. Pairs run at the same time, 1000 gameplay
frames, 2 band threads, 4 pairs: main thread CPU 34.7-36.7 -> 34.1-34.8 s (every pair less, 1.7-5.5%).

EE and GS overlap (`gs_present_start` in `pcrtc.c`, `gs_readout` in `gs_draw.c`, "Deferred pictures" in `host.c`). At
the end of a field the EE no longer waits for the GS threads, converts, hashes, uploads and presents the picture: it
takes the PCRTC registers, puts the read-out in the GS queue and goes on with the next field. A host thread waits for
the read-out, hashes the picture and presents it as soon as it is complete. At most one picture is out: the next field
end waits for the one before. All exact:

| Point | Why nothing changes |
| --- | --- |
| What the read-out sees | it has its place in the queue, behind the field's writes and before later ones; for the band threads it is a command that reads the picture's pages (both circuits) as a texture: it waits for their pending writes, later writes and an open host-to-local transfer wait for it, and the primitive after it starts a new block, so block mode cannot skip that check |
| Registers | PMODE, SMODE2, DISPFB, DISPLAY, BGCOLOR and the video mode are read at the field's end, as before |
| Picture count (decides how long a short press is held, the only way a picture reaches the guest) | read in two places, a button going down and one let go but still held on, plus save states; each first takes the outcome of the picture that is out, so the count is always the one the old code had |
| Screenshots, save states, exit | wait for the picture that is out first |
| Done in the main thread as before | with `PCX_GS_THREAD=0`, GDI output, and the present that recreates a lost device |

The host thread has the D3D device only while its picture is out; a window resize in that time is made when the
picture is taken. The main thread answers messages sent to the window while it waits (DXGI may send some from a
present), so neither can block the other. The status line's "for the last picture" is that wait; "main waited for it"
is the rest of the waits for the GS.

In a window at normal priority on a quiet 8-core machine, two runs of each build in the order old, new, new, old, VBlanks/s:
NTSC gameplay 51.4 and 51.3 -> 54.8 and 56.5, PAL fight 39.9 and 38.1 -> 48.6 and 49.1 (real speed is 50); the slowest 5%
of the PAL fight's fields take 24 ms instead of 30. The heavy effect stage, one run each: 22.7 -> 28.1. From a button's first
poll to the next new picture on screen in NTSC gameplay: 37.5 -> 36.2 ms.

Runs one after the other, headless, 6 band threads, above-normal priority on a machine with other work, old -> new
VBlanks/s: NTSC gameplay 38.8 -> 41.5 and 39.2 -> 43.6, PAL fight 27.2 -> 37.0 and 27.7 -> 46.3 (the load changed
during that last one), the heavy effect stage 14.5 -> 17.4; present 2.2, 9.9 and 51.0 -> 0.0, 0.0 and 38.4 ms per
VBlank, the main thread's own cycles 4-7% less in the NTSC and heavy scenes. Pairs run at the same time at normal
priority on a machine with more busy threads than cores: PAL 18.6 -> 22.9 and heavy 11.1 -> 12.4, but NTSC 29.9 ->
26.4: there the main thread never sleeps any more, so Windows gives its core away more often. The hash of every picture,
the shots and the end states are the same in every case (1, 2 and 6 band threads; but for the PAL disc's CDVD clock
bytes, which differ between any two runs).

Set-up and page tracking (later): a set-up block is built only when a register it reads changes; a block's pages are
checked once from its fifth primitive (block mode); sprites reading ahead in their own frame buffer draw from a copy.
Against the code before these, back to back on a quiet machine (runs within 5%): 3000 frames of gameplay from a save
state, GS thread busy 20.7 -> 12.4 ms per VBlank, the EE waiting for it 4.9 -> 2.1 ms, 95 -> 82 s wall, the EE's
waiting 14.8% -> 7.3% of its samples (`PSX_PROFILE`); the 3600-frame boot, GS thread busy 19.0 -> 12.1 ms, the EE
waiting 4.2 -> 1.7 ms, 25.6 -> 30.7 pictures/s, 88 -> 73 s wall. The event wait alone measured the same as the
polling on a quiet machine. The rest of the EE's wait was the GS thread finishing the frame before the read-out
(gone since, see "EE and GS overlap").

Sprite fill (`draw_sprite`, `frag`). The PAL fighting game's heavy effect stages draw about 400 large blended sprites a
picture (about 26 million pixels), bilinear from a 64x64 PSMT8 texture, depth-tested; the band threads spent about 90%
of their time in them. All exact, each step the same arithmetic:

| Step | Why it gives the same result |
| --- | --- |
| A sprite's mip level and filter are worked out once (its Q is the second vertex's); its texel columns, column weight, rows and row weight once per column and per row | U depends only on the column and V only on the row: the same expressions as per pixel |
| A band thread drawing its rows of a command drawn by every thread first decodes the box of texels they read (when that is under half the reads, at most 256K texels) and samples from it | nothing writes those texels while the command runs (it waits for writes to its texture pages, a later write waits for it, a primitive writing its own texture is drawn alone or from a copy); not done for a command drawn alone |
| Bilinear sums in 16-bit SIMD lanes (SSE2) when the weights are 0-15 | every product and partial sum is at most 255 * 256 |
| `frag` compiled per frame format class (CT32/Z32, CT24/Z24, CT16/CT16S) and depth class (none, Z32, Z24, Z16/Z16S) for sprites from a decoded box | the formats of a class take the same path in every step and have the same page shape; only the layout table differs, read from the surface |
| The destination alpha and depth tests run before the texture also with an alpha test; each pixel's frame and depth offsets are worked out once for the read and the write | the tests only read, and a fragment they drop is dropped whatever the alpha test gives |
| The blend's common selections ((Cs-Cd)*C+Cd, Cs*C+Cd, (0-Cs)*C+Cd) are written out, C once per pixel | the same sums |
| With a CT32 frame buffer and no fog, the texture function, blend and write run on the four channels at once (16-bit SSE2 lanes); (Cs-Cd)*C+Cd compiled as such | modulate T*C is at most 65025 (exact unsigned), >>7 at most 508, the minimum with 255 is clamp255; the blend's (A-B)*C is mulhi:mullo and its >>7 fits 16 bits; the saturating pack is clamp255, &255 keeps the low byte |
| The alpha test, AFAIL, PABE and ZMSK decisions come from a 256-entry table per set-up, indexed by the fragment's alpha | they depend only on that alpha and the set-up |
| In that path each row's line of the frame and depth layout tables and its first page are worked out once; per pixel only the column's part | the same sum modulo 2^32 before the 0x3FFF mask; the entry's nibble bit is 0 in every frame and depth layout |
| Triangles also get `frag` compiled per frame and depth format class | as for sprites |
| The column and row bilinear weights are multiplied together before the texels arrive; with modulate and TCC the alpha (and blend factor C = As) is read from the modulated alpha lane | (a*w)*v = a*(w*v), every value below 2^16; lane 3 is the same min(t*A>>7, 255) |

Pairs run at the same time from a save state in the attract demo's steam stage (both start orders), 60 frames, 2 band
threads: about 1.2 -> 5.3 VBlanks/s, GS thread busy about 800 -> 166 ms per VBlank (6 band threads about 2.5 -> 7.5).
Over the per-column work the vector lanes gave about 40%, the alpha table 9%, the row bases and the shorter chain 14%,
the triangle builds 4.5%. The NTSC test disc's gameplay (1500 frames from a save state): 29.7 -> 33.1 VBlanks/s with
2 band threads, the EE's wait for the GS 7.2 -> 2.3 ms per VBlank, band threads busy 1446 -> 1138 ms per status line;
boot (4200 frames) 47.2 -> 53.3; main thread CPU the same. Shots and end states (GS memory included) byte-identical at
2 and 6 band threads. A software prefetch of the frame and depth lines ahead gave nothing (not memory-bound).

Sprite rows two pixels at a time (`spr_row_v`, the vector path above: a CT32 frame buffer without fog, from a decoded
box). That stage's sprites are all one setting: Z16 GEQUAL, modulate with TCC, (Cs-Cd)*As+Cd with COLCLAMP, an alpha
test that fails into an RGB-only write. Per pixel the old path re-read every setting from the set-up (its stores
could alias them) and ran one long chain from the texels to the store. All exact:

| Step | Why it gives the same result |
| --- | --- |
| A row is done in two passes: first every pixel's texture colour (cs's R, G, B and the fragment alpha av in the top byte) into a row buffer, then the tests, blend and writes | the first pass reads only the decoded box and has no side effects (also for pixels the tests then drop); cs is 0-255 in every lane, so the byte pack keeps it |
| Both passes take two pixels at once in the 16-bit lanes (0-3 one pixel, 4-7 the next): the bilinear halves added per pixel, the blend's A, B, C and D per pixel's lanes (C = av is the pixel's own alpha lane, C = the old alpha its old pixel's) | lane by lane the same arithmetic; the two pixels are different frame words and different depth words (a command drawn by every band thread has one-to-one layouts, and a depth buffer sharing pages with the frame buffer shares its layout), so reading both before writing either reads what one at a time reads; each pixel still writes its frame word before its depth word |
| The bilinear sum as (16-wv) * h(v0) + wv * h(v1), h(v) = a*(16-wu) + b*wu the texel row's horizontal sum, the last two texel rows' h kept per sprite (neighbouring pixel rows of a magnified texture read the same texel rows) | the same integer; h is at most 4080 and the sum at most 65280, exact in unsigned 16-bit lanes |
| Frame and depth offsets from 32-bit copies of the layout tables (block * 256 + byte), the page part shared by an even-aligned pair: (page part << 8 + entry) & 0x3FFFFF | row_off's sum modulo 2^32, cut to its 22 bits; the low byte cannot carry into the block |
| Every setting read into locals once per row; compiled per depth class, per blend (the common (Cs-Cd)*C+Cd or any) and plain (no DATE, FBMSK, FBA) or not | the same decisions; an odd first or last pixel goes through `frag` |

Pairs run at the same time from the steam-stage save state (both start orders), 200 frames, on a loaded machine:
2 band threads 5.1 -> 6.6 VBlanks/s, GS thread busy 207-211 -> 149-151 ms per VBlank, band threads busy 402-410 ->
288-294 ms per VBlank; 6 band threads 8.1 -> 9.8 VBlanks/s, GS thread 113 -> 86 ms, band threads 526-531 -> 379-381
ms. Cycles per sprite pixel of that setting (rdtsc around each command, builds run at the same time) against the
old path in the same run: the pairs and passes -16%, with the kept texel rows -29 to -36%, with the 32-bit tables and
the plain variant -36%; a software prefetch 32 pixels ahead was again slower. Shots (the steam stage, the PAL attract
demo to frame 3400, the NTSC disc's boot and gameplay) byte-identical at 2 and 6 band threads, and so are the end
states but for the CDVD clock bytes the PAL disc reads (they differ between two runs of one build too). Reading the
whole row's frame and depth words in a first loop and blending and writing in a second (more reads in flight) was
clearly slower (-16% more cycles) and is not in.

Sprite rows eight pixels at a time (`spr_row_avx2`, on a processor with AVX2; `PCX_GS_NOAVX=1` keeps `spr_row_v`, the
SSE2 row above). Where the band threads' cycles went in the heavy effect stage before it (rdtsc, 6 threads): the tests,
blend and write pass 63%, the texture colour pass 16%, triangles 12%, sprites on the general path 7%, a sprite's column
and row set-up 4.5%, waits for each other 2.5%, the texel rows' sums 2%, decoding the texel box 0.7%. The second pass
took about 40 cycles a pixel: 72% of the pixels have an alpha of 0, and whether a pixel passes the alpha test is close
to random for the branch predictor. So the row has no branch on a pixel. All exact:

| Step | Why it gives the same result |
| --- | --- |
| The pixels x & ~7 .. x \| 7 of a row are read with two loads and written back with two stores | they are the 8-byte words 0, 2, 4, 6 (odd rows 1, 3, 5, 7) of one 64-byte column in CT32, Z32 and Z24, and the low (x & 8: high) halves of the same 32-bit words in Z16 and Z16S. The column's other pixels belong to the same strip, so to the same thread, and are written back as read; local memory now starts on a 64-byte boundary |
| Depth, destination alpha and alpha tests give lane masks; AFAIL, FBMSK, ZMSK choose the bits a pixel writes, the rest keeps the old ones | the same decisions; each ATST comparison is a range of alphas or its complement; Z32 compares as unsigned (the greater of the two equals one of them) |
| (A-B)*C >> 7 as the upper half of ((A-B) * 128) * (C * 4) | both factors fit in 16 signed bits, and (p * 512) >> 16 is p >> 7, floored |
| Without filtering, the bilinear sum with the weights 16 and 0 | (t * 16 * 16) >> 8 = t |
| Not for a depth buffer in the frame buffer's own layout | the two could be the same words |
| Also for CT16 and CT16S frames | they lie like the 16-bit depth formats; a pixel is spread to RGBA (fb_decode), handled as a CT32 one and packed again (fb_encode), which gives an unwritten pixel its own bits back; the dither is a saturating byte sum with the row's four DIMX entries |
| Also for sprites without a texture (clears, fades) | the colour is the sprite's in every pixel |
| Also for sprites drawn one to one (screen copies): the decoded box holds only the texel rows the thread's own rows read, and may be up to twice the texels read | a texel row left out is not read; full-screen copies took 180 cycles a pixel through `frag` |
| A group of eight pixels whose texels all have an alpha of 0 is left out (`a0skip`), when such a fragment is dropped, or writes no depth, keeps the old alpha and blends with C = As onto Cd | then nothing it writes differs from what is there. Which groups have an alpha is noted once per texel row; the bilinear sum of two rows without any is 0, and so is the fragment's alpha (a product with it, or it) |
| Columns four at a time in double lanes (`spr_cols_y`); a texel row's sums eight columns at a time (`spr_hrow_y`): two loads of eight texels and a permutation, worked out once per group and sprite | the same double operations in the same order; huge or NaN coordinates and weights outside 0-15 take the scalar path. (16-wu)*a + wu*b as a byte multiply-add is at most 4080 |
| The box decoded with the texture's format fixed per row (`texel_row`) | texel_at's address, its row part worked out once |

`tools/gs_selftest.c` draws 8000 random sprites (every blend, test, AFAIL, mask, texture function, filter and format, odd
starts and widths; UV and ST, every wrap mode) with one thread, with the band threads and with the band threads without AVX2, and compares local memory.
Shots and end states of all three scenes byte-identical at 2 and 6 band threads, with and without AVX2.

Pairs run at the same time from the heavy-stage save state (both start orders, other work running), old -> new:
6 band threads 16.7 and 16.9 -> 27.5 and 27.5 VBlanks/s, GS thread busy 60 -> 37 ms per VBlank, band threads
321-326 -> 188 ms; 2 band threads 9.1 -> 16.9 VBlanks/s, GS thread 111 -> 59 ms, band threads 213 -> 111 ms. NTSC
gameplay and the PAL fight the same (they hardly use this row). With CT16, untextured and one-to-one sprites added, against that build:
band threads 90 -> 58 and 79 -> 66 ms per VBlank in NTSC gameplay, 143 -> 124 and 170 -> 141 in the PAL fight.
With the last three rows of the table too, in the heavy stage: 216-224 -> 167-174 ms per VBlank (four pairs, a loaded machine;
the VBlanks/s moved with the load, not clearly with the build).
All of it against main before it, 6 band threads, a loaded machine: heavy stage 546 -> 173-176 ms per VBlank, 8.2 and 8.3 ->
16.9 and 18.0 VBlanks/s; NTSC gameplay 57-58 -> 45-47 ms and the PAL fight 114 -> 87-89 ms, the VBlanks/s the same (headless
the EE is the limit there).

In a window on a quiet 8-core machine, 6 band threads, two runs: the heavy stage holds 50.0 and 49.7 VBlanks/s, real speed
(28.1 in the one run before these rows). Old and new side by side, headless with 2 band threads, eight pairs, median time
of the new build: heavy stage 0.41 of the old one's, PAL fight 0.85, NTSC gameplay 1.00.

What is left in the heavy stage (rdtsc, 6 threads): triangles 51%, almost all at about 250 cycles a pixel through `frag`
(Gouraud, bilinear T4 and T8, blended, Z16); sprites 47% (the row 34%, columns and rows 6%, texel box 3%, texel row sums
3%); read-out 1%, waits for each other 1%. The big sprites cost 5.3 cycles a pixel, set-up included. In the PAL fight
and NTSC gameplay triangles are most of the band threads' time too, so a vector row for triangles is the next step.

Triangle texels (`tex_sample`): compiled per texture format (the page shape and access width as constants, the CLUT
or TEXA expansion chosen once; gs_mem.c's pages are 64x32 for the 32-bit layouts, 64x64 for the 16-bit ones, 128x64
for PSMT8, 128x128 for PSMT4), and a bilinear sample's two `ifloor`s and two weights converted together in SSE2
double lanes (cvttpd truncates as cvttsd2si does, INT_MIN out of range; the compare and the - 1 are ifloor's). About
-8% of the triangles' time in the steam stage; NTSC gameplay (pairs at the same time, 1500 frames, 2 band threads)
band threads busy 45.2 -> 43.0 and 41.7 -> 39.3 ms per VBlank, VBlanks/s the same (the EE is the limit there). Shots
and end states as above.

Strips move between band threads (`band_steal`, `band_give`, `bands_home`). A drain (the GS thread waiting at a
host-to-local transfer or CLUT load, the EE at a sync) ends when the slowest band thread is done, and the threads
did not end together: with 6 threads a 448-row picture is 56 strips, so threads 0 and 1 own 10 and the rest 9 (their busy
time ran 8-12% above the others' in the PAL fighting game's heavy effect stage), and on a shared machine the threads do
not run at the same speed anyway. While the GS thread or the EE waits for the band threads, a band thread with nothing
to draw asks the thread furthest behind for strips. That thread answers between two commands: the lower half of the
strips it owns in the next command it draws (none when it owns fewer than two there, or the taker is more than 256
commands ahead). From that command on the strips are the taker's: the taker draws their part of the commands up to
where it is, then keeps them. Exact: for any command each strip belongs to one thread, and the giver has drawn every
command before the one it gives from, so each pixel is still drawn in command order by one thread at a time. A thread's
published count never claims more than it has drawn: the taker lowers its count to the giver's before it asks, follows
the giver's count (read before the answer) while it waits, and counts from the strips' first command while it catches
up; the giver answers before it publishes a count past that command. Once every band thread has drawn everything handed
over, the GS thread puts each strip back on thread `s mod N` before its next primitive: kept, the moved strips left the
NTSC test disc's gameplay with its band threads waiting for each other twice as long (about 280 instead of 140 ms per
second at 4 threads) and 1-2% slower.

Pairs run at the same time from the heavy-stage save state (both start orders, 300 frames; another emulator was running
on the machine): 6 band threads 9.45 -> 10.62 and 9.30 -> 10.46 VBlanks/s (+12%), GS thread 93-94 -> 80 ms per VBlank,
the EE's wait for the GS 82-83 -> 68 ms; 4 threads 9.13 -> 9.76 and 8.52 -> 9.37, GS thread 98-106 -> 91-96 ms, the EE's
wait 89-96 -> 81-86 ms; 2 threads 6.76 -> 6.95 and 7.31 -> 7.45, the EE's wait 137 -> 133 and 124 -> 120 ms. The band
threads' summed busy time is the same. The NTSC test disc's gameplay (1500 frames from a save state, 4 threads, 4
pairs) the same: 38.32/38.14, 38.11/38.16, 38.03/38.16, 34.83/35.10 VBlanks/s. Shots (the heavy stage, the PAL attract
demo to frame 3400, the NTSC disc's boot and gameplay) and the end states' GS sections byte-identical at 2 and 6 band
threads (6 three times).

Measured and not in: strips of 4 rows instead of moving strips (6 threads 9.27/9.23 -> 9.10/9.17 VBlanks/s, band threads
busy 2% more: every row's set-up and the kept texel rows cost more than the evener split gives); a strip moved one at a
time and kept (+5% at 6 threads, but the NTSC gameplay 2% slower). Render-to-CLUT: the heavy stage draws into a page and
loads a CLUT from it in the next command, about 14 times a second, and each load waited for every band thread (11% of
the GS thread's time, with the band threads busy meanwhile). Handing the load and its expansion to a band thread instead
(a command that waits only for the writers of its pages) is not in: a build that did not wait at all (inexact, an upper
bound) gave no gain (6 threads 11.96/11.83 -> 11.83/11.70 VBlanks/s, 2 threads 7.08/6.95 -> 7.05/6.95), and the
deferred version queued about 10000 loads a second (every load after a deferred one until the band threads caught up),
each a wait between the band threads, and was slower.

## Save states (`runtime/ps2/ps2_state.c`)

Not hardware: a snapshot of the whole emulated machine at a frame boundary (the end of `host_present`), so a test can
start where it needs to instead of replaying the boot. Switches: [testing.md](testing.md); hotkeys: README, "Play".

**File.** A 64-byte header (magic `PCXSTATE`, format version, the PCX version that wrote it, the game's serial, the
frame), then one section per module, each an 8-byte tag, a byte count and the bytes, in this order: `CORE` (the host's
frame counter and held presses, the picture hash), `EECPU`, `EEMEM` (32 MB RAM, scratchpad, INTC, plain registers),
`EEKERN` (threads, semaphores, INTC/DMAC handlers, alarms, syscall overrides, argv, interrupts waiting for an EI: last, optional on load), `DMAC`, `TIMER`, `EESIF`, `GIF` (the
three path queues by content, the packet being decoded), `GSPRIV` (privileged registers, CSR/IMR, SIGNAL stall, video
mode), `GSMEM` (4 MB local memory, the image transfer in progress), `GSDRAW` (general registers with the vertex queue,
CLUT), `VU` (micro and data memory, registers, pipelines and pending flag/Q/P results), `VIF` (both units with their
word queues and unpack state), `IPU`, `IOP` (run-loop remainder, pending reboot), `IOPCPU` (registers, 2 MB RAM),
`IOPMEM` (INTC, DMA, timers), `IOPSIF`, `IOPHLE` (traps, libraries, SYSMEM, modules, the disc's module image),
`HLELIB`, `HLESIF` (SIF RPC state, FILEIO and ROM files), `IOPTHR` (threads, semaphores, event flags, message boxes,
pools, alarms), `CDVD` (command state, laser position, the read and its FIFO, NVM), `SIO2` (with the pads' modes),
`MCARD`, `SPU2` (sound RAM, registers, voices, ADMA, reverb, the output resampler). About 42 MB, uncompressed.

**Rules.** Every module stores its file-scope state through one function used for both directions, so save and load
cannot drift apart. Pointers are stored as offsets or names: a VIF unit's register destination as an offset in the unit,
the module image's entries as offsets into its bytes, a ROM file by its name; every C function an IOP trap, a thread's
exit hook or an interrupt handler holds is stored as (table, entry id) from the libraries' export tables and a few
small per-file tables, and a state that holds a function with no name is refused at save time. Caches are not stored:
the EE block cache and the VU recompiler's blocks are dropped after a load, the expanded CLUT is marked stale; the GS
layout tables, IPU VLC/IDCT tables and VU stall table are built from constants. The GS worker is drained before saving
and before loading. Not stored: the disc (read from the image), the memory cards (their files; pending writes are
flushed first), open `host:` files (closed, with a log line), log-once lists and log counters that are function-local
statics (their lines are logged again after a load) and the `--tty`/WAV files.

**Refused** with a `state:` log line: another game's serial, another PCX version or state format, a missing section or
one whose size differs from what the build reads (its structures changed: bump `STATE_FORMAT` when a stored structure
changes). Loading keeps a copy of the running machine and puts it back if the state turns out unusable, so a failed
F7 changes nothing. `PCX_STATE_CHECK=1` loads each state back as it is saved, saves again and logs any section
that differs (a pointer or field that does not survive the trip).

**Checked:** from the test disc's title screen (frame 3300), after the memory card prompt (4600) and in the intro
(8000) and in gameplay (26900, level streaming from disc), a run from the state gives byte-identical screenshots, `--tty` output and log lines to the run that saved it
(apart from the log-once and first-N log lines, see above). Headless
runs must not read a real pad (`--fast` ignores it): one attached to the PC steered a run and made a gameplay
state look broken after load.
