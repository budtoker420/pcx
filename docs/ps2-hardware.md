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
| kernel/ee/interrupt | 2 | 1 | INTC handler order passes; DMAC handlers need the DMAC (R3) |
| memory/ee | 1 | 1 | |
| dma, gs, vu | 22 | 0 | need the DMAC, GIF, VIF, VU (R3, R4) |
| **Total** | **55** | **31** | |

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
| Interrupts (INTC, DMAC, timers) | partial | VBLANK start/end handlers registered through the kernel are run once per video frame; hardware interrupt lines are not modelled |
| COP2 (VU0 macro mode), LQC2/SQC2, BC2 | missing | logged once, ignored |
| CACHE, PREF, SYNC | implemented | no-ops (no cache model) |
| Cycle timing | missing | one instruction = one cycle; no pipeline, no dual issue |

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
| I/O window 0x10000000: INTC (STAT, MASK), SIO TX (0x1000F180 to the console), DMAC and timer registers (read back what was written) | partial | no DMA transfers and no timer counting; any other register is logged once and reads 0 |
| SIF registers (0x1000F2xx and the kernel SifSetReg/SifGetReg) | partial | the IOP side is always "up"; see the IOP stand-in below |
| VU memories (0x11000000), GS registers (0x12000000), IOP RAM window, BIOS ROM window | partial | plain storage, zeros or log-once; no function |
| RAM above 32 MB, mirrors | missing | |

## HLE kernel (no BIOS)

| Feature | Status | Notes |
| --- | --- | --- |
| ELF loading (PT_LOAD), start at the entry point | implemented | `--ps2-elf` |
| SetupThread, SetupHeap, EndOfHeap, FlushCache, GetMemorySize, MachineType | implemented | |
| Threads: Create/Delete/Start/Exit/ExitDelete/Terminate, ChangePriority, Rotate, ReleaseWait, Sleep/Wakeup/CancelWakeup, Suspend/Resume, ReferThreadStatus, Enable/DisableDispatch | implemented | priority scheduling, FIFO within a priority; the i-forms share the code |
| Semaphores: Create/Delete/Signal/Wait/Poll/ReferSemaStatus | implemented | |
| INTC handlers: AddIntcHandler(2), RemoveIntcHandler, EnableIntc, DisableIntc | implemented | ordering (front, back, relative) and "a negative result ends the chain" per the tests; only VBLANK (causes 2, 3) ever fires |
| DMAC handlers, alarms, SBUS handlers, VTLB/V-common handlers | missing | accepted and ignored (logged once) |
| GsGetIMR/GsPutIMR, SetVSyncFlag, SetSyscall | stubs | |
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