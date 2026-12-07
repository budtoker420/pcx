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
| cpu/ee_fpu | 9 | 8 | one rsqrt.s row differs (1/sqrt(25) rounds up on hardware, truncates here) |
| cpu/ee_simd (MMI) | 6 | 6 | |
| cpu/vu0_macro | 2 | 0 | VU0 macro mode not implemented (R4) |
| kernel/ee/thread | 8 | 8 | |
| kernel/ee/interrupt | 2 | 2 | INTC and DMAC handler order |
| memory/ee | 1 | 1 | |
| dma/dmac, dma/spr | 5 | 5 | CPCOND, tag interrupts, scratchpad normal/chain/interleave |
| dma/vif, gs, vu | 17 | 0 | need VIF, GS, VU (R3, R4); the VIF tests finish without hanging |
| **Total** | **55** | **36** | |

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
| COP0: Status, Cause, EPC, Count, Compare, PRId, Config, EI/DI, ERET, MFC0/MTC0 | partial | Count ticks once per instruction; no interrupts are taken from COP0 |
| COP0 performance counters (MFPS/MTPS/MFPC/MTPC) | implemented | counts processor cycles only |
| TLB (TLBR/TLBWI/TLBWR/TLBP, mapped addresses) | missing | kuseg is identity-mapped to RAM; no TLB exceptions |
| Exceptions (overflow, traps, address error, reserved instruction, break) | partial | raised, logged, and the program stops: there is no handler to run without a BIOS |
| Interrupts (INTC, DMAC, timers) | partial | VBLANK, DMAC (D_STAT status and mask) and timer (INTC 9-12) interrupts run the handlers registered through the kernel, between instruction slices; COP0 does not take interrupts; BC0F/BC0T read the DMAC's CPCOND |
| COP2 (VU0 macro mode), LQC2/SQC2, BC2 | missing | logged once, ignored |
| CACHE, PREF, SYNC | implemented | no-ops (no cache model) |
| Cycle timing | missing | one instruction = one cycle; no pipeline, no dual issue |

## DMAC

| Feature | Status | Notes |
| --- | --- | --- |
| Channel registers CHCR, MADR, QWC, TADR, ASR0/1, SADR (channels 0-9) | implemented | SADR keeps bits 2.. (0x3FF0); the scratchpad channels drop bit 31 of MADR (as measured) |
| D_CTRL, D_PCR, D_SQWC, D_RBSR, D_RBOR, D_STADR, D_ENABLER/D_ENABLEW | implemented | stored and read back; D_CTRL.DMAE=0 or D_ENABLEW bit 16 pauses all transfers; D_CTRL starts with DMAE set (no BIOS to do it) |
| D_STAT (status: write 1 clears; mask: write 1 toggles), DMAC interrupt on INTC bit 1 | implemented | edge into INTC when status and mask overlap; SIS/MEIS/BEIS bits exist, only BEIS (unmapped address) is ever set |
| CPCOND (D_PCR bits 0-9 against D_STAT bits 0-9) for BC0F/BC0T | implemented | matches the recorded behaviour |
| Normal and interleave transfers, channels 8 (SPR_FROM) and 9 (SPR_TO) | implemented | real data movement, SADR wraps in 16 KB; interleave skips on the memory side, MADR advances by transfer+skip per block |
| Source chain: refe, cnt, next, ref, refs, call, ret, end; ASP stack; TTE; TIE with the tag IRQ bit; CHCR tag field | implemented | refs does not stall; TTE sends the tag's data half to GIF as one quadword (approximate); TADR is not advanced by end |
| Destination chain (channel 8: cnt, cnts, end) | implemented | the tag comes from the scratchpad stream |
| GIF (channel 2) | partial | quadwords go to gif_path3_write while gif_path3_ready; GIF-side timing is the GIF's |
| VIF0, VIF1, IPU, SIF0/1/2 channels | partial | transfers complete and consume memory but the data is dropped (logged once) until those units exist |
| MFIFO, stall control, cycle stealing, channel priority | missing | registers stored only |
| Timing | approximate | one quadword per bus cycle (147.456 MHz), bursts of 8 per channel in turn; tag read 1 cycle; real memory latency is not modelled |

## Timers

| Feature | Status | Notes |
| --- | --- | --- |
| COUNT, MODE, COMP, HOLD (timers 0 and 1) | implemented | COUNT follows executed cycles, so polling sees it move; HOLD is never loaded (no SBUS interrupt) |
| Clock select: bus (147.456 MHz), bus/16, bus/256, HBLANK | implemented | NTSC: 262 lines of 9370 bus cycles; the line count restarts each frame |
| Count enable, zero return, compare and overflow flags (write 1 clears), edge-triggered interrupts on INTC 9-12 | implemented | the handler runs at the end of the current slice |
| Gate (HBLANK/VBLANK, modes 0-3) | partial | the HBLANK gate is a pulse per line (modes 1-3 reset each line, mode 0 counts always); the VBLANK level changes once per frame |
| PAL timing | missing | NTSC numbers only |

## FPU (COP1)

| Feature | Status | Notes |
| --- | --- | --- |
| No NaN, Inf or denormals; overflow clamps to the largest value; results truncated | implemented | exponent 255 is an ordinary number |
| ADD, SUB, MUL, MULA, ADDA, SUBA, MADD, MSUB, MADDA, MSUBA | implemented | a product that overflows decides the result; 1.0 x all-ones mantissa comes out one unit low, as on hardware |
| DIV, SQRT | implemented | round to nearest, as measured |
| RSQRT | partial | the root rounded to nearest, the division truncated; 65 of 66 recorded rows match |
| ABS, NEG, MOV, MAX, MIN, CVT.W.S, CVT.S.W, C.F/EQ/LT/LE | implemented | MIN/MAX order as integers (-0 < +0) |
| FCR0, FCR31 (flags, sticky flags, writable bits, FCC) | implemented | the compare result reaches FCR31 three instructions later |
| Flag bits I, D, O, U | implemented | division and square-root underflow set no flag, as measured |

## Memory

| Feature | Status | Notes |
| --- | --- | --- |
| 32 MB RAM; kseg0/kseg1; 0x20000000 uncached and 0x30000000 uncached-accelerated views | implemented | |
| 16 KB scratchpad at 0x70000000 | implemented | |
| I/O window 0x10000000: INTC (STAT, MASK), SIO TX (0x1000F180 to the console), DMAC and timer registers | partial | see the DMAC and timers tables; any other register is logged once and reads 0 |
| SIF registers (0x1000F2xx and the kernel SifSetReg/SifGetReg) | partial | the IOP side is always "up"; see the IOP stand-in below |
| VU memories (0x11000000), GS registers (0x12000000), IOP RAM window, BIOS ROM window | partial | plain storage, zeros or log-once; no function |
| RAM above 32 MB, mirrors | missing | |

## GIF and GS (R3: runtime/ps2/gif.c, gs_priv.c, pcrtc.c)

| Feature | Status | Notes |
| --- | --- | --- |
| GIFtag: NLOOP, EOP, PRE/PRIM (PACKED only), FLG, NREG (0 = 16), NLOOP = 0 | implemented | Q is 1.0 after a tag |
| PACKED: PRIM, RGBAQ (Q from the last ST), ST+Q, UV, XYZF2/XYZ2 with ADC (bit 111 selects XYZF3/XYZ3), FOG, A+D, NOP, TEX0/CLAMP (low 64 bits) | implemented | XYZF3/XYZ3 descriptors (0xC, 0xD) are read in the same packed layout, always no-kick (not documented) |
| REGLIST, IMAGE (to HWREG, two words per quadword) | implemented | an odd REGLIST count drops the last doubleword |
| PATH3: DMA channel 2 and the GIF FIFO (0x10006000) into a queue; M3R mask, VIF1 mask hook (`gif_set_vif_path3_mask`), IMT | implemented | a mask only acts between packets (and in IMAGE data with IMT); this is an approximation |
| GIF_CTRL (reset, temporary stop), GIF_MODE, GIF_STAT (masks, IMT, stop, PATH3 queued, output busy / active path, direction, FIFO count), GIF_TAG0-3, GIF_CNT | implemented | GIF_P3CNT/P3TAG read 0 (PATH3 is never interrupted mid-packet) |
| PATH1/PATH2 (VIF), GIF_STAT queued bits for them | missing | R4 |
| Privileged registers: PMODE, SMODE1/2, SRFSH, SYNCH1/2, SYNCV, DISPFB1/2, DISPLAY1/2, EXTBUF/EXTDATA/EXTWRITE, BGCOLOR, SIGLBLID, BUSDIR | implemented | read back what was written; only the PCRTC uses the display ones |
| CSR: SIGNAL/FINISH/VSINT flags (write 1 to clear), FIELD, FIFO (empty), revision 0x1B / ID 0x55, RESET; IMR (bits 8-14, 0x7F00 at reset) | implemented | revision/ID values are from memory of public emulator notes and not verified; HSINT, EDWINT, NFIELD never set |
| SIGNAL (SIGID under IDMSK, sets CSR.SIGNAL; a second SIGNAL stalls the GIF until CSR.SIGNAL is cleared), FINISH, LABEL (LBLID under IDMSK) | implemented | checked against the recorded gs/signal and gs/label results |
| PCRTC: two circuits from DISPFB/DISPLAY through the drawing side's `gs_read_pixel`, merge per PMODE (ALP, SLBG, MMOD; Cs*A/128 with A capped at 128) and BGCOLOR, interlace weave (field read) or line repeat (frame read) | implemented | picture size is (DW+1)/(MAGH+1) by (DH+1)/(MAGV+1), 4:3; no analogue scaling, no AMOD/EXT inputs |
## HLE kernel (no BIOS)

| Feature | Status | Notes |
| --- | --- | --- |
| ELF loading (PT_LOAD), start at the entry point | implemented | `--ps2-elf` |
| SetupThread, SetupHeap, EndOfHeap, FlushCache, GetMemorySize, MachineType | implemented | |
| Threads: Create/Delete/Start/Exit/ExitDelete/Terminate, ChangePriority, Rotate, ReleaseWait, Sleep/Wakeup/CancelWakeup, Suspend/Resume, ReferThreadStatus, Enable/DisableDispatch | implemented | priority scheduling, FIFO within a priority; the i-forms share the code |
| Semaphores: Create/Delete/Signal/Wait/Poll/ReferSemaStatus | implemented | |
| INTC handlers: AddIntcHandler(2), RemoveIntcHandler, EnableIntc, DisableIntc | implemented | ordering (front, back, relative) and "a negative result ends the chain" per the tests; only VBLANK (causes 2, 3) ever fires |
| DMAC handlers: AddDmacHandler, RemoveDmacHandler, EnableDmac/DisableDmac (and the i-forms) | implemented | ordering and the negative-result rule per the tests; the status bit is cleared after the handlers run |
| Alarms, SBUS handlers, VTLB/V-common handlers | missing | accepted and ignored (logged once) |
| SetGsCrt, GsGetIMR/GsPutIMR | implemented | SetGsCrt sets SMODE2 (interlace, frame read), PMODE.CRTMD and the video mode; GsPutIMR returns the old IMR |
| SetVSyncFlag, SetSyscall | stubs | |
| GS interrupt (INTC cause 0) | implemented | raised when a CSR flag is set and unmasked in IMR; its handlers run at the next VBLANK edge, not instantly |
| Console: syscall 0x75 (string), SIO TX register, and printf through the SIF FILEIO stand-in | implemented | to `--tty` and the log |
| Exit | implemented | ends the run |
| Everything else | missing | each unimplemented syscall is logged once with its number and returns 0 |

## IOP stand-in (temporary)

Programs built with the ps2sdk C library print through a SIF RPC to the IOP's
FILEIO server. Until the IOP exists (R5), `ee_sif.c` plays the server for
`write` to file descriptors 1 and 2 only, and completes bind and call requests
the way the IOP's replies would (marks the request packet free, runs the
client's end function, signals its semaphore). Everything else it is asked
returns 0 and is logged.
## GS local memory and drawing (`gs_mem.c`, `gs_draw.c`)

The GS software rasteriser is the reference renderer. `tools/gs_selftest.c`
(built by hand, not part of pcx.exe) round-trips every pixel format through
host and local transfers and draws a test scene into local memory; the output
was inspected by eye, there are no recorded real-console GS images yet. `gs_read_pixel(psm, bp, bw, x, y)`
takes `bp` in 64-word blocks (a frame buffer pointer FBP counts 32 blocks).

| Area | Status | Notes |
| --- | --- | --- |
| Local memory, pages/blocks/columns for CT32, CT24, CT16, CT16S, T8, T4, T8H, T4HL, T4HH, Z32, Z24, Z16, Z16S | implemented | page and block orders and column layouts from public tables; the Z16S block order and the CLUT entry order for 16-bit CLUTs are the least certain |
| BITBLTBUF, TRXPOS, TRXREG, TRXDIR; host-to-local, local-to-host, local-to-local | implemented | host transfers always run left-to-right, top-to-bottom; the direction flags (DIR) order local copies only. 24-bit pixels are packed 3 bytes, 4-bit low nibble first. CT24 writes keep the upper byte |
| PRIM, PRMODE, PRMODECONT, RGBAQ, ST, UV, XYZF2/XYZ2/XYZF3/XYZ3 (kick and no-kick), FOG, FOGCOL | implemented | PRMODECONT starts at 1 (PRIM attributes). Writing PRIM clears the vertex queue |
| Points, lines, line strips, triangles, strips, fans, sprites; flat and Gouraud | implemented | pixel centres at +0.5, top-left fill rule, 12.4 coordinates, XYOFFSET, scissor. Gouraud and Z are interpolated in floating point and truncated, so values can differ from hardware in the last bit. Lines are a simple DDA along the major axis; AA1 (anti-aliasing) is ignored |
| TEX0/TEX2/TEX1/CLAMP/MIPTBP/TEXA/TEXCLUT, TEXFLUSH | implemented | nearest and bilinear (weights in 1/16), ST with Q and UV, repeat/clamp/region clamp/region repeat, CLUT CSM1 and CSM2, CPSM, CSA, CLD load conditions (loaded when TEX0/TEX2 is written), TCC, modulate/decal/highlight/highlight2 |
| Mipmapping | partial | LOD from Q, L, K (or fixed K), levels 1-6 from MIPTBP, all six MMIN filters; the level choice truncates LOD, MTBA is ignored |
| Fog | partial | (F*C + (256-F)*FOGCOL) >> 8 per pixel with F interpolated |
| TEST: alpha test (all modes, all AFAIL), destination alpha test, depth test | implemented | ZTE=0 is treated as always-pass |
| ALPHA, PABE, COLCLAMP, FBA, FBMSK, ZBUF ZMSK, DTHE/DIMX | implemented | (A-B)*C >> 7 + D with 0x80 = 1.0; dither only for 16-bit frames |
| SCANMSK | partial | MSK 2 skips even lines, MSK 3 odd lines |
| SIGNAL, FINISH, LABEL | forwarded | `gs_priv_event` |
| Reading the Z buffer as a texture or copying between formats | partial | raw stored bits are copied; no conversion |
