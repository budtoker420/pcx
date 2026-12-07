# PCX against real-hardware test results

PCX was run against **ps1-tests** (<https://github.com/JaCzekanski/ps1-tests>,
MIT licence, release build-158), a public collection of PlayStation test
programs. For most tests the suite includes the console output (`psx.log`)
or a VRAM image (`vram.png`) recorded on a real console. Nothing from the suite is
in this repository. The table below only describes the results.

How to reproduce (the suite folder is the unpacked `tests.zip` of a release;
the disc is one of your own, used only for the `cdrom/` tests and only read):

```
python -I tools\ps1tests.py <suite folder> <scratch folder> [--cd <disc.cue>]
```

Each test runs headless as a bare PS-X EXE (`pcx.exe <test>.exe --fast
--frames N --tty <file> --renderer software`, plus one `--shot` at the last
frame when there is a reference image). Text output is compared line by
line. VRAM is compared at 5 bits per channel. A VRAM test passes when every
pixel the test draws matches. Pixels the test never writes hold leftover data
on the console, and those are ignored.

Snapshot: December 2026, runtime after the EXE loader (`ps1_core.c`,
`library.c`) and `--tty` (`bios.c`), updated after the GTE and CPU
exception fixes (`gte.c`, `cpu.c`), the DMA, I/O bus and MDEC fixes
(`mem.c`, `mdec.c`) and the GPU fixes listed at the end. 48 test programs:
**18 pass, 21 fail, 9 cannot run headless.**

The GPU tests were also run with `--renderer hardware` (Direct3D 11, 4x
internal resolution; the VRAM image is read back from the graphics card).
Both renderers give the same result for every GPU test, and their VRAM
images are identical pixel for pixel.

| Area | Pass | Fail | Can't run |
|---|---|---|---|
| CD-ROM | 0 | 3 | 1 |
| CPU | 2 | 2 | 0 |
| DMA | 1 | 3 | 0 |
| GPU | 12 | 2 | 3 |
| GTE | 2 | 0 | 0 |
| MDEC | 0 | 9 | 0 |
| SPU | 1 | 1 | 3 |
| Timers | 0 | 1 | 1 |
| Input | 0 | 0 | 1 |

## Results

| Test | Result | Cause (where known) |
|---|---|---|
| cdrom/disc-swap | fail | 10 of 11 lines match (was 5). The test waits for the lid to be opened and closed by hand; `tools/ps1tests.py` now does that with `PSX_SWAP_TEST` and the same disc. The lid-open INT5 carries stat 01h, Getstat then reads 12h (the motor still turns), 10h once it has run down, and 00h after the lid closes, while the disc spins up, as on the console (see "CD-ROM controller" below). The last line cannot match: the console log was recorded with an older build of the test, which printed "Disc inserted?"; the release EXE prints "> Disc detected". |
| cdrom/getloc | fail | 38 of 44 lines match (was 6, then 14, then 27, then 29). GetlocL while the drive holds its position after Pause or Init now reports the header 3 sectors back (40:00:13 after reading 40:00:16, 00:01:72 after Init), as the console does. Fixed in `cdrom.c`: GetlocL fails with error 80h until a header has been read, SeekL updates GetlocL, failed seeks report stat 04h and make GetlocL/GetlocP fail, pregap Q positions and the lead-out track (AAh). Seeks now take a time that grows with the distance (see cdrom/timing), so the Getstat sent during the 40-minute seek shows 0x42, as on the console, and the rest of the log lines up. Init moves the head back to the start of the disc, and GetlocP then reads 00:01:67 as on the console (it read the last position before). After SeekL, GetlocP reads a few sectors before the target (the middle of the range psx-spx gives), and after Pause the last sector read. Still different: the release EXE's CD driver (PSn00bSDK, built April 2021) reads at most 7 response bytes (`80011510`: one byte, then up to 6 more), so the GetlocP absolute frame it prints is always 00 in PCX. The console log, recorded in March 2020 with an earlier build, shows the drive's real eighth byte, consistent with the other seven. No GetlocP line can match. Where the console lands varies from run to run (00:02:11 for a seek to 00:02:16, 00:00:33 for 00:00:30), and its GetlocL after a read or reset shows a header a few sectors back, from reading while it holds its position; PCX reports the last header it delivered. The reference disc accepts a seek to 74:00, past its 70:25 lead-out, and PCX now does too: SeekL and SeekP are accepted into the lead-out up to 74:00:00 and fail past it (74:30:00 fails, as on the console). After a SeekL to a sector outside the image (the pregap or the lead-out) GetlocL reports the sector before the target (00:00:29 for a seek to 00:00:30, 73:59:74 for 74:00:00), as the console does. The remaining six differing lines are all GetlocP lines: the absolute frame cannot match (see above), and the landing position varies from run to run on the console. |
| cdrom/terminal | can't run | Interactive UART terminal. |
| cdrom/timing | fail | `cdrom.c` now uses the documented average response times: about 50440 cycles for a command (console: 24k-180k, average 46k-58k), 75086 for Init (fitted to the console average; psx-spx says 81102), and Init completes after 476300 cycles, the console average (was 400000). Pause while reading completes after 2060494 (single speed) / 1036816 (double) cycles, fitted to this console's log (psx-spx's PAL PSone figures are 2.17M / 1.10M); the printed Pause Complete is now about 1011500 / 1036800 (console 1006k-1022k / 1029k-1046k). Still 2 of 19 lines: the console's values vary from run to run, so no numeric line can match exactly. The test prints less, because it drops some 65536-cycle timer wraps during long waits. Lines still differ because the console varies from run to run and PCX does not. Seek times are not documented. PCX now uses a fixed part taken from this log, the average time to the first sector minus one sector period (332520 cycles at single speed, 639453 at double speed), plus 250000 cycles per mm of head travel. The first sector now comes after about 788000 cycles at single speed and 869000 at double speed (console averages 784104 and 865245; it was 472000 and 246000). |
| cpu/access-time | fail | No assertions; the log lists cycles per load for 17 regions and 3 widths. 5 of 22 lines match with either setting (the fractions differ). By default (`[timing] memory = 0`) every load costs one cycle, so every region prints 1.0 (console 1-56). With `[timing] memory = 1` (`memtime.c`, see below) PCX prints RAM 5, BIOS ROM and expansion 1 7 / 13 / 25 (8 / 16 / 32 bits), expansion 3 6 / 6 / 10, CD-ROM 8 / 14 / 26, I/O ports 3, scratchpad and cache control 1, as on the console (within its 0.0-0.2 cycle noise). Still off by one: expansion 2 (12 / 27 / 57, console 11 / 26 / 56) and the SPU (18 / 18 / 40, console 18 / 18 / 39), from the recovery period after each access, which the test's loop does not quite cover in PCX. The fractions (hundredths of a cycle per load over 100 loads) come from instruction cache misses in the measuring code; with `[timing] cpu = 1` PCX's fractions move (0-27 hundredths), but they do not follow the console's, whose BIOS runs code of its own between measurements and evicts other lines. Still 5 of 22 lines. |
| cpu/code-in-io | pass | Code in the scratchpad, the MDEC ports and the interrupt registers raises a bus error (IBE). Code in the DMA and SPU registers runs, as on the console. |
| cpu/cop | pass | COP1-3 and LWC/SWC with the SR.CUn bit clear raise coprocessor unusable (LWC0/SWC0 need CU0 even in kernel mode). The invalid COP0 command `43E00000` does nothing on the console (no exception), and PCX does the same. Reserved instructions raise RI. The test's hook at kernel address 300h is called with the TCB holding EPC and Cause. |
| cpu/io-access-bitwidth | fail | 55 of 64 lines match (was 40, then 51, then 53). GPUSTAT bit 13 now reads 1 while interlace is off, as psx-spx says (the console's 14802000h). Fixed: expansion 2 reads FFh, 16/32-bit CD-ROM stores become byte writes to the same port, the MDEC status after reset, SIO1 mode read-back. An 8/16-bit store to an I/O register now passes the CPU's whole register (`cpu.c`, `recomp.h`), so the DMA registers get the full value. JOY_MODE keeps only bits 0-5 and 8 (`sio.c`). Still wrong: no BIOS ROM to read (HLE BIOS), no open-bus upper halves (I_MASK, timers, SIO_CTRL) or expansion 3 pattern (not documented). 32-bit stores to JOY_CTRL (1F80104Ah), SIO_CTRL (1F80105Ah) and SPUCNT (1F801DAAh) are misaligned: the console raises an address error (AdES), and so does PCX now (`cpu.c:mem_fault`). The test's A(40h) hook skips the store; the store sits in the delay slot of `jr ra`, so the hook's EPC+4 lands on the store again (without BD), which faults a second time (the same steps the console takes with this hook). The JOY_CTRL and SPUCNT "--CRASH--" lines now match; SIO_CTRL's line still differs in its 8/16-bit columns (open bus). The 32-bit reads in the test are `lwl`/`lwr` pairs (the compiler knew the addresses were misaligned) and raise nothing. |
| dma/chain-looping | fail | 7 of 10 lines match (was 6). The empty, terminated list completes with its IRQ, and the looping lists stay busy, as on the console. The work loop (lw, nop, addu, addiu, sw, bne, nop on one volatile RAM word) took 11 cycles a pass in PCX and 16 on the console. The load reads the word the store before it left in the write queue, so it waits for the queue to empty (psx-spx) and then 3 cycles more (fitted; `memtime.c`): 16 cycles a pass. The first measurement also runs three cache lines for the first time; with the instruction cache (`[timing] cpu`) it prints 16040 ticks, as the console. The later ones print 16008 (console 16032-16040): on the console, code run between the measurements evicts some of those lines, while PCX's HLE BIOS runs no code. With a looping GPU list the loop takes 25512 ticks (console 25632-25640). |
| dma/chopping | fail | Default: the sync-mode-1 lines take about 2080 cycles for every block size, and the program then waits for ever on the first sync-mode-0 transfer, which it starts without the trigger bit (1 of 132 lines). With `[timing] dma = 1` the program runs to the end (2 of 132 lines): a GPU transfer in sync mode 0 starts on the GPU's DMA request, and all 130 times are within about 2% of the console's (block size 1: 22673 cycles, console 22819; no chopping: 2201, console 2196; 1-word DMA and 4-cycle CPU windows: 22667, console 22834). Exact cycle counts rarely match. Since the transfers move block by block and burst by burst (see "DMA transfers over time" below) the times are on average within about 2% of the console's (at most 11%, for 2-word bursts with 1-cycle CPU windows: 9367, console 10520), with 4 of 132 lines matching as before. `mem.c:dg_step`. |
| dma/dpcr | pass | A start with the channel's DPCR enable off now waits (fixed in `mem.c:dma_start`). |
| dma/otc-test | fail | 13 of 15 checks pass by default (the reference log is from an older build without two of them). Fixed: OTC needs the trigger bit and the DPCR enable. By default CHCR shows the busy bits right after the start, because completion is scheduled 16 + 1 cycle per word later (completing at once with a CPU stall for OTC alone shifted an earlier 3D fighting game's and a PAL RPG's audio by 1-3 samples). With `[timing] dma = 1` the CPU waits for the transfer, as on the console, and all 15 checks pass. |
| gpu/animated-triangle | can't run | No reference. It runs and draws. |
| gpu/bandwidth | fail | With the default settings, fills, copies and draws take almost no time (console: 23-779 MB/s); GPU drawing time is only estimated (`gpu.c:gpu_account`). With `[timing] gpu = 1` (the default) every one of the 14 measurements comes within 0.7% of the console (see "GPU drawing time" at the end), the same in both renderers. 2 of 16 lines match; the others print the time to the microsecond. |
| gpu/benchmark | can't run | Performance screen. The reference is a screenshot of timings: 100 flat triangles of random size take 10.52 ms on the console; PCX draws the same triangles and shows 10.32 ms (2% faster) with `[timing] gpu = 1`. |
| gpu/clipping | pass | |
| gpu/clut-cache | pass | 0 pixels differ in both renderers (768 before the CLUT cache). The CLUT cache keeps a palette across a fill and across draws over the CLUT row, reloads it for a different CLUT, after GP0(01h), and when an 8-bit draw follows a 4-bit one, and keeps it for a 4-bit draw after an 8-bit one and across E1h writes. See "CLUT cache" below. |
| gpu/gp0-e1 | pass | |
| gpu/lines | fail | Line pixels, Gouraud line colours and dithering match. Left: the closing segment of each of the two shaded triangle outlines (32 px each, 64 px). The program sends black for the last vertex, and PCX draws the segment from cyan to black. The reference image fades to about (204,0,100) instead, so it was probably recorded with a different build of the test. |
| gpu/mask-bit | pass | |
| gpu/quad | pass | |
| gpu/rectangles | pass | |
| gpu/texture-flip | pass | |
| gpu/texture-overflow | pass | |
| gpu/transparency | pass | All four blend modes match. The differences are only in VRAM the test never writes. |
| gpu/triangle | pass | |
| gpu/uv-interpolation | pass | |
| gpu/version-detect | can't run | No reference. |
| gpu/vram-to-vram-overlap | pass | |
| gte/test-all | pass | 1150 of 1150 tests pass. The PCX output has one more line ("Total tests") than the reference log, which comes from an older build of the test. |
| gte-fuzz | pass | All 149475 lines match. Fixed: depth-cue commands with sf=0 now wrap (FC - colour) to 32 bits before IR saturation, RTPT computes MAC0/IR0 and their flags for the last vector only, and the MVMVA far-colour bug (tx=2) also applies with the garbage matrix (mx=3). |
| input/pad | can't run | Interactive pad viewer. |
| mdec/4bit, mdec/8bit | fail | The block is now read out and the picture matches (0 px differ; 2 px and 3 px before the dequantisation and IDCT fit in MDEC arithmetic below). The 8-bit hex dump matches except one byte (19h for 1Ah), a value 1/256 short of a rounding step. The test asks for 0 blocks of 32 words (BCR 00000020h). As psx-spx documents, 0 means 10000h blocks, so the channel takes the 8 decoded words and stays busy, and the test reports a timeout. The reference log comes from an older build of the test that asked for 1 block of 8 words, so it says nothing about this case. 4-bit output now rounds to nearest, as the reference shows. |
| mdec/frame (4 programs) | fail | The picture now decodes correctly. The cause of the noise: this encoder fills blocks up to coefficient 63 and writes no end code after them. The console ends the block there, but PCX read on into the next block, so every later block was garbage (`mdec.c:rle_halfword`). Game streams always end blocks with FE00h. CPU reads now return 8x8 blocks (DMA returns 16x16), and 15-bit output rounds to nearest. With the fitted dequantisation, IDCT and colour arithmetic (see MDEC arithmetic at the end) the differing pixels went from 17733 to 39 (15-bit DMA), 20839 to 3878 (15-bit PIO), 58078 to 180 (24-bit DMA) and 105397 to 97336 (24-bit PIO, see below); 99.9% of 24-bit output bytes are exact (63% at first), and the rest are off by 1. The PIO variants stop before the last 16-pixel column (15-bit PIO: 3878 = 39 + the 3840 pixels of that column): after the last word the program waits for the output FIFO to fill again. PCX's FIFO is empty there, and so is the console's in mdec/step-by-step-log (status 8604FFFFh after the last word), so the reference image probably comes from the DMA programs. The 24-bit PIO program does not reorder the 8x8 blocks (its library prints "Swizzling for colorDepth 24 not implemented"), and the reference image is the DMA picture, so most of that program's pixels cannot match; this is not an arithmetic difference. |
| mdec/movie (2 programs) | fail | Decodes correctly now (same fix as mdec/frame). Which video frame is on screen at the snapshot depends on timing, so the pixel counts say little. |
| mdec/step-by-step-log | fail | 1633 of 1639 lines match (was 198; 1556 before the first IDCT change, 1598 before the second). The MDEC now decodes while the data arrives (`mdec.c:run`), and every status word in the log matches: FIFO full and empty, busy, both DMA requests, the current block and the word count, at every step. Left: 3 lines print the program's load addresses, which differ from the build that made the reference log; 3 lines are two output words and the hex dump line with them, where four pixels of one colour have red 2 instead of 3 (5-bit; green and blue saturated). It was already wrong before the dequantisation and IDCT fit (see MDEC arithmetic at the end). |
| spu/memory-transfer | fail | 7 checks pass, 2 fail by default (was 5 and 20). Fixed: a sync-mode-0 SPU transfer without the trigger bit starts on the SPU's DMA request and completes. By default DMA to and from SPU RAM is too fast (16 + 1 cycle per word). With `[timing] dma = 1` all 9 checks pass (8 of 10 lines; the other two are the program's addresses): 4 bus cycles per word, plus 60 per word while the SPU writes each block to SPU RAM, and the CPU runs between blocks. |
| spu/ram-sandbox, spu/stereo, spu/toolbox | can't run | Interactive, or sound only. No reference. |
| spu/test | pass | No reference log. The test writes each bit to 1F801D80h with 16-bit and then 32-bit accesses and prints a line for every value that does not read back. PCX prints none. The 32-bit accesses reach D80h and D82h as two halfwords. The program then runs the invalid opcode FC000000 on purpose ("Done, crashing now..."). That is the end of the test, not a bug in the SPU code. On the console nothing handles the exception and the BIOS hangs in A(40h) SystemErrorUnresolvedException. PCX did not stop there: it took the A(40h) entry of the function table at 300h for a game's handler, called it, ran blank kernel RAM as code and repeated the exception forever. Fixed in `cpu.c:raise_exc` and `bios.c`: only an entry the game has replaced counts as a handler, so PCX now stops with "unresolved CPU exception ... reserved instruction" at the end of the test. |
| timer-dump | can't run | Needs a console modified to clock Timer 0 by hand. |
| timers | fail | 37 of 110 lines match (was 36). Fixed-cycle delays match exactly. Timer 1's HBlank count per frame now matches (263). Sync mode 2 now counts only during the blank and reads 0 outside it, as on the console. The reference console counts about 571,280 cycles per NTSC frame and 198-199 dot clocks per 1000 cycles. Those figures are NTSC mode on a PAL video clock (59.28 Hz). PCX gives a region-less test EXE an NTSC console (566,200 cycles, 59.83 Hz, 200-201). With a PAL clock forced, PCX matches within 0.02%. Still different: the first sample after a mode change (the console's slower BIOS printing shifts the phase), where in the line or frame the sync-mode samples fall, and the target-reset tick count. The counter now holds 0 for two ticks, but PCX's even-cycle poll loop sees only even values. With the timing settings on (the default) 32 lines match: each read of a timer register costs 3 cycles (ps1-tests cpu/access-time), so the fixed-cycle delays read 1013 (console 1011) and the sync-mode samples step by 127 cycles (console 123, two timer reads per step). This is not a timing difference: the console log was recorded with an older build of the test (September 2020; it lacks the mode-register test added later, and its ResetGraph line prints other addresses). In that build `read16` was a `static inline` in `common/io.h`; the release EXE calls a function in `common/io.c` (moved there in November 2020), which adds `jal`, its delay slot, `jr` and an `andi` around each read. The console's instruction count is not known, so these lines cannot calibrate the I/O read time; cpu/access-time, built from the same source as its log, measures 3 cycles. |

After the timer and CD-ROM work (`timers.c`, `cdrom.c`), the pass/fail counts above are
unchanged, but more lines match: timers 36 -> 37 of 110, cdrom/getloc 6 -> 14 of 44.
After the seek timing work (`cdrom.c`), cdrom/getloc matches 27 of 44 lines; the
pass/fail counts are unchanged. After the CD-ROM controller work below, cdrom/getloc
matches 29 of 44 lines and cdrom/disc-swap runs (10 of 11 lines); no other result
changed.

DMA timing (`mem.c`, `pcx.ini [timing] dma`, on by default since v0.4.1). The whole
suite was run before the change, with the setting off and with it on
(`PSX_TIMING_DMA=1`):

| Run | Matching lines | Checks (pass / fail) |
|---|---|---|
| Before | 151294 of 151953 | 61 / 4 |
| Off | 151294 of 151953 | 61 / 4 |
| On | 151297 of 151953 | 65 / 0 |

With the setting off, every console output and VRAM image is byte for byte
the same as before. With it on, dma/chopping runs to the end, dma/otc-test
and spu/memory-transfer pass every check, and dma/chain-looping,
gpu/bandwidth and timers print other times (timers: one sample in some
rows moves by 1-5 cycles; same line count). The pass/fail table above was
measured with all timing settings off; since v0.4.1 they are on by default
(see "All three timing settings together").

GPU timing model (`[timing] gpu`, on by default since v0.4.1; `gpu.c:tm_account`).
The suite was run with the setting off and on (`PSX_TIMING_GPU=1`), with the
software renderer, and the GPU tests also with the hardware renderer.

- Off: every test's output and every VRAM image is byte-identical to the
  build before the model. The pass/fail counts and matching lines are the
  same as above.
- On: the pass/fail counts and the matching line and pixel counts are the
  same as with it off, in both renderers. Three outputs change:
  - gpu/bandwidth, scanlines for 400 operations (console / on / off):
    vramToCpu 15770 / 15912 / 7259, cpuToVram 12195 / 12303 / 7258,
    vramToVram 19132 / 19263 / 26, fill 1216 / 1249 / 30, rectangle
    7603 / 7677 / 31, semi-transparent 11455 / 11578 / 31, textured
    15138 / 15269 / 32, textured semi-transparent 15139 / 15270 / 32,
    quad 7727 / 7810 / 35, semi-transparent 11648 / 11712 / 35, textured
    39938 / 40820 / 30, textured semi-transparent 39938 / 40820 / 29, 1/4 off
    screen 5845 / 5891 / 34, 1/2 off screen 3968 / 3972 / 34. The hardware
    renderer gives the same figures within one scanline.
  - cpu/io-access-bitwidth: GPUSTAT now has bit 26 (ready for a command)
    set, as on the console (14802000h); the line still differs in bits 13
    and 31 (interlace field, line parity), as before.
  - dma/chopping: every DMA2 line now ends in "(GPU busy)": the GPU is still
    writing the uploaded pixels when the transfer ends. On the console 70 of
    its 130 DMA2 lines do; its transfers take 6000-23000 cycles, PCX's still
    about 2080 (DMA time is not modelled, see dma/chopping above).

The seven test games, 3000 frames each with the setting on, hardware
renderer: none crashes or hangs, and no picture is broken. A 3D platformer
(PAL) draws its title screen at 25 frames per second instead of 33, which is
the PAL release's rate on a console. A 3D fighting game's screenshots are identical to
those with the setting off. A PAL RPG, a two-disc survival-horror game, a 3D survival-horror game
and an earlier 3D fighting game keep their frame rates after loading (within 0.2 fps); their
movies and loading screens run a few frames earlier or later. An arcade-style action game's
language screen counts more frames with the setting on (23.5 and 41.6 per
second in the last 500 frames, against 21.3 and 37.4); the picture is the
same. No XA sectors are skipped in any game.

Fixed while running the suite (files owned by this work):

- `bios.c` printf: a flag after the width (`%2-d`) left-justifies, as on the
  console. Before, it printed `-d`.

GPU fixes, in both renderers (software / hardware differing pixels before
-> after):

- Flipped rectangles: X-flipped ones read U+1, U, U-1, ... and Y-flipped
  ones V, V-1, ... (texture-flip 134144 / 133120 -> 0).
- Colour and UV stepping: 12 fractional bits, gradients truncated toward
  zero, values starting half a step up (uv-interpolation 23618 / 23660 -> 0,
  triangle 26072 / 26000 -> 0).
- Lines: the minor coordinate steps in 16.16 from the pixel centre (X-major
  lines round ties to the next row, Y-major lines do not), and Gouraud line
  colours use the polygon stepping (lines 362 / 362 -> 64).
- A primitive's palette is read when it starts (clut-cache 921 / 768 -> 768 /
  768).
- E1h bit 11 is stored only while GP1(09h) allows it (gp0-e1 9 / 12 lines ->
  12 / 12). The bit still has no drawing effect: no test with hardware
  results shows what a retail console draws with it.
- Hardware renderer: overlapping VRAM copies run row by row
  (vram-to-vram-overlap 0 / 7557 -> 0 / 0).

The pixel counts include VRAM the test never writes (transparency always
shows 447488 for that reason). Before these fixes, the hardware renderer's
VRAM images were not read back from the graphics card. Its "before" counts
come from the old renderer with that read-back added.

## US (NTSC) discs

Two US discs were run in PCX: a 3D platformer and a US top-down driving game
(USA). Until then almost all testing had used European (PAL) discs. Both
come up as NTSC consoles in NTSC mode: 263 lines of 3413 clocks at
53.693175 MHz, which is 59.817 Hz. GetID reports SCEA, read from the
licence sector. These values were checked against psx-spx (GPU video
timing, timers, CD-ROM GetID) and are unchanged.

- A 3D platformer (US): logos, title, map and the "Loading" screen for the first level, then where the character runs right through it
  (`--fast --frames 4801`, start at frame 1900, cross at 2100 and 2300,
  right held from 3000). The first level runs at 29.9 game frames per
  second (30 at 59.8 Hz). The title screen runs at 17-20, as the European
  disc does. Run in real time (no `--fast`), 2400 frames took about 40 s:
  the window showed 60 Hz, with audio on and no drops.
- A US top-down driving game stopped right after boot. Its card and pad set-up
  applies the BIOS patches that psx-spx lists under "BIOS Patches", among
  them patch_pad_error_handling_and_get_pad_enable_functions. That patch
  takes the addresses B(5Bh)+884h (SetPadEnableFlag) and B(5Bh)+894h
  (ClearPadEnableFlag) and later calls the first one. The HLE BIOS has no
  code there, so the CPU ran through empty kernel RAM into the delay code
  that another patch had written at B(5Bh)+9C8h, and then into data
  (reserved instruction at 0001095Ch). Calls to these two addresses now run
  HLE functions. They set or clear the pad enable flag, which psx-spx
  describes: while it is set, the pads are read into the InitPAD2 buffers
  on VBlank. InitPAD2 sets the flag, and InitCARD2(pad_enable) sets or
  clears it. With this fix the game plays the Take 2, VS and DMA logos and
  FMVs (with XA audio), then shows the title menu and the player select. In
  the city, the player walks (cross), gets into a car (square) and drives
  (`--fast --frames 7801`, cross presses from frame 3700 to 4900 to start a
  game).

Regressions: the seven European test games, 1800 frames
(`--fast --shot 300`), and a fight in a 3D fighting game (`--frames 3001 --shot 100
--scale 4`) give screenshots byte-identical to the build before. So does
A 3D platformer (US). Four of the European games call InitCARD2(0) without
calling InitPAD2 afterwards. Their pads still work, since they read the
controllers through the SIO ports themselves, and the 3D fighting game's fight
responds to its inputs as before. The ps1-tests suite gives the same
result lines before and after.

Not changed: GP1(00h) sets the GPUSTAT video mode to NTSC but does not
switch the line timing (only GP1(08h) does). It does not matter for NTSC
discs. PAL games set the mode again with GP1(08h) right after the reset.

## CLUT cache

The GPU keeps the palette of 4-bit and 8-bit textures in a CLUT cache
(psx-spx "GPU Texture Caching": kept between drawing commands, invalidated by
a different CLUT or GP0(01h); GP1(01h) also resets it). Both renderers model
it (`gpu.c:clut_use`). The console image of gpu/clut-cache gives the details:
a 4-bit draw loads 16 entries, an 8-bit draw 256 and a 15-bit draw none, and
the cache is reloaded only when the CLUT position differs, when it holds
fewer entries than the draw needs, or after GP0(01h), GP1(00h) or GP1(01h).
Fills and drawing over the CLUT row do not reach it until then. The test
does not show CPU-to-VRAM uploads; psx-spx names no other invalidation, so
PCX treats them the same way. The hardware renderer copies each loaded palette into a palette texture
on the graphics card, from the texture copy of VRAM it already keeps, so no
data is read back. It is always on.

Two cache lines. no$psx "GPU Texture Caching" (the problemkaputt.de edition
of psx-spx) describes the cache as two lines: 16 entries "shared for
4bpp/8bpp color 00h..0Fh" and 240 "solely used for 8bpp color 10h..FFh".
"Both 4bpp and 8bpp mode will update color 00h..0Fh when color 00h..0Fh had
used different CLUT. 8bpp mode will update color 00h..FFh when color
10h..FFh had used different CLUT (that case is always updating ALL colors,
even if color 00h..0Fh were already loaded from the desired CLUT)." (the
page prints "10h..0Fh" in the second sentence; the line it means is
10h..FFh). Loads happen "even if the RECT isn't drawn because outside of
the Drawing Area", and the VRAM copy commands and texture page changes that
empty the texel cache leave the CLUT cache alone. `gpu.c:clut_use` now keeps
a tag (CLUT X, Y) per line: a 4-bit draw reloads line 1 when its tag
differs; an 8-bit draw reloads all 256 entries and sets both tags when line
2's tag differs, else line 1 alone when its tag differs; a 15-bit draw loads
nothing. GP0(01h), GP1(00h) and GP1(01h) empty both lines. The hardware
renderer's palette row for a line 1 load takes entries 0-15 from VRAM and
16-255 from the row before (a copy on the graphics card).

Everything gpu/clut-cache checks comes out the same as with the single
block: a 4-bit draw after an 8-bit one at the same CLUT keeps both lines,
and in its "4 to 8" row the 8-bit draw finds line 2 tagged with the CLUT of
the row before, so it reloads everything. The two models differ only for an
8-bit draw whose CLUT is still in line 2 while line 1 was taken by a 4-bit
draw at another CLUT: the single block reloaded all 256 entries, the two
lines reload 16 and keep 10h-FFh as loaded before. No console test covers
that case.

Load time: no$psx "GPU Rendering Timings": "CLUT Cache misses take 1.00
clks per halfword" (33 MHz CPU clocks), 16 for a 16-colour CLUT and 256 for
a 256-colour one. The GPU timing model (`[timing] gpu`) now charges 1 CPU
clock per entry loaded, a line 1 reload alone 16. gpu/bandwidth's two
textured tests use a 4-bit rectangle with one CLUT (loaded once in 400
operations) and a 15-bit quad (no CLUT), so its figures do not move.

Results (build before / after, both renderers): the whole suite gives the
same output, every console log and VRAM image byte-identical, gpu/clut-cache
still 0 pixels differ and gpu/bandwidth the same 14 times (all within 0.7%
of the console). The nine test discs (seven EU, the US 3D platformer and the US top-down driving game) ran 1800 frames (`--fast --shot 300`) at 1x, at 4x and with the
software renderer: 9 of 324 images differ, in the same way in each setting:
the US 3D platformer's title shows its character in another pose at frame 1800 (its
last game fps line 17.7 -> 17.2) and an arcade-style action game's back buffer at frame 600
holds 32 other pixels. Both come from the load time: a build with the two
lines but without it gives the old images. Played through, a 3D fighting game's fight,
A 3D platformer on the first level, a 3D survival-horror game's walk and the US top-down driving game's city give the same game fps lines and the same kinds of log message
as before, with every fighter, character and car drawn whole and in its
colours. The US top-down driving game gives identical images. The others differ by
timing: in the 3D fighting game the fight is against another opponent and in a 3D survival-horror game the snow falls elsewhere (both random; without the load time both give
the old images), and on the character stands in another idle pose
in 2 of 14 shots. Per 50 Hz frame, a 3D fighting game's fight loads the
CLUT about 470 times (8400 entries: 1.2% of the frame's CPU cycles), a 3D platformer's level about 320 times (15400 entries, 2.3%). Fast forward
shows no consistent change in either renderer (repeated runs of both builds
vary by up to 15% either way on a busy machine).

gpu/clut-cache: 768 -> 0 pixels differ in both renderers. No other test
changed (whole suite, both renderers, before and after). Seven games (30
seconds each, both renderers for three of them, 2x software for two) gave
screenshots and VRAM images identical to the build before, at the same
speed. The 2 KB texel cache is described in the next section.

## Texel cache

The 2 KB texel cache follows no$psx's "GPU Texture Caching" (the
problemkaputt.de edition of psx-spx; see `SOURCES.md`): 256 lines of four
VRAM halfwords at fixed addresses, emptied by GP0(01h), the VRAM copy
commands and texture page base or 4-bit mode changes, but not by fills or
drawing, so a primitive can read texels that VRAM no longer holds. Both
renderers model it (`gpu.c`, "texel cache"; the hardware renderer copies
old lines on the graphics card, without readbacks). What the document leaves
open is listed as assumed in the texel cache row of `hardware-coverage.md`.

No ps1-tests program checks it. Only gpu/bandwidth draws over texels the
cache still holds, and nothing reads them afterwards, so no primitive in the
suite reads an old texel; every test gives the same result as before, in
both renderers. A scratch test program
(not in this repository) that loads lines, fills or draws over them and
reads them again, with conflicting lines, a mirrored read across an
eviction, a primitive drawing over its own texture, 8-bit lines read as
15-bit, and each emptying command, gave identical VRAM images in the software
renderer at 1x and 4x and the hardware renderer at 1x and 4x, showing the old
texels where the rules say.

None of the seven games tested ever draws over texels read since the cache
was emptied (counted over their first 30 seconds and in a 3D fighting game, a 3D platformer and a 3D survival-horror game's gameplay), so their screenshots and VRAM images
are identical to the build before (both renderers, 1x and 4x, 2x software for
A 3D survival-horror game), and the cost is a few comparisons per primitive.

## Memory timing (`[timing] memory`)

`[timing] memory = 1` in `pcx.ini` (or `--timing-memory`, or
`PSX_TIMING_MEMORY=1`) makes loads wait for the memory they read and sends
stores through the 4-entry write queue (`memtime.c`). It is on by default
since v0.4.1.
The access times come from psx-spx (memory control registers
1F801000h-1F801020h, cache control FFFE0130h) and from the console results of
cpu/access-time above; with it on, the HLE BIOS sets the boot values of those
registers.

The whole suite was run with both settings (`PSX_TIMING_MEMORY=1` for the
second run):

- Off: every result, console log and image is byte-identical to the build
  before the setting was added.
- On: the pass/fail counts are unchanged. timers matches 32 of 110 lines (37
  with it off) and timer-dump 57 of 283 (60). The fixed-cycle delays read 2
  cycles more than the console (1013 against 1011 for 1000 cycles): the
  first counter read now takes 3 cycles. The console ran an older build of
  the test, with the counter reads inlined, so its loop has other
  instructions (see the timers row above). Other changes: dma/chain-looping's work
  loop takes 11008 ticks (7008 with it off, console 16040), cdrom/timing
  shifts by under 100 cycles, cpu/io-access-bitwidth reads GPUSTAT bit 31
  (odd/even line) at a different moment, and spu/toolbox shows the boot
  values of the memory control registers. Line counts of all other tests
  are the same.

The seven test games were run for 3000 frames (`--fast --shot 300`) with
both settings. Off: screenshots, VRAM, audio and logs are byte-identical to
the build before. On: no crash, hang or broken picture, no XA sectors
skipped. The CPU runs about 40% fewer instructions in the same game time,
so loading and the intro movies reach each scene at a different frame.
A 3D platformer's gameplay runs at a steady 25 fps (with it off it
alternates between 25 and 33); the movies stay at 15 fps and a 3D fighting game at
20. The "VSync: timeout" message that every game's library prints at start
with it off no longer appears.

## CPU timing (`[timing] cpu`)

`[timing] cpu = 1` (the default; `PSX_TIMING_CPU=0` turns it off) models the
instruction cache (`memtime.c:mt_ifetch`): 256 lines of 4 words with a tag
and a valid bit per word, refilled from the missed word to the end of the
line (psx-spx). A hit costs nothing beyond the instruction's cycle; a miss 4
cycles for the first word and 3 for each further one, fitted to the first
measurement of dma/chain-looping (the cost of a refill is not documented).
Every instruction costs one cycle: the console runs the timers test's
4-instruction delay loop at 4 cycles a pass, so there are no extra cycles for
branches, jumps or the load delay slot. The old `g_cpi` of 384 ("1.5 cycles")
was charged one instruction at a time, (1 * 384) >> 8, so the interpreter
already charged 1 cycle; it is now 256. MULT/DIV and GTE times are left to
their own work.

The same change added two write-queue rules from psx-spx to `[timing]
memory`: a load from an address that still has a store in the queue waits
until the queue is empty (plus 3 cycles for RAM, fitted to dma/chain-looping),
and any KSEG1 access waits for the queue.

Suite results, against the build before:

| Settings | Lines that changed |
|---|---|
| Default (all on) | dma/chain-looping 6 -> 7 of 10 (16040 / 16008 / 25512 / 25512 ticks; console 16040 / 16032 / 25632 / 25640; it was 11008 / 11008 / 17536 / 17536). Timer sync-mode sample lines and timer-dump lines print other values, with the same counts (timers 32 of 110, timer-dump 57 of 283); cpu/access-time prints other fractions (5 of 22). All other results are the same. |
| All off (`gpu`, `dma`, `memory`, `cpu` = 0) | none: every console log, VRAM image and log file is byte-identical to the build before with all three of its settings off |

The seven test games ran 3000 frames (`--fast --shot 300`) with the default
settings: no crash, hang, broken picture or new log message, no XA sectors
skipped, and the games' own frame rates are unchanged (a 3D platformer 25,
A 3D fighting game 20, the movies 15). The CPU runs 5-25% fewer instructions in the
same game time (an earlier 3D fighting game the most, a 3D fighting game the least), so the intros reach
each scene at slightly different frames. A 3D fighting game's
character select still draws the empty player 2 silhouette with a rounded
head. Fast-forward runs at 318-390 frames per second (the build before:
271-389); a full valid line is checked inline, so the cache costs the
interpreter little.
With all settings off the screenshots, VRAM dumps and logs are byte-identical
to the build before.

## All three timing settings together

Run on the combined build (`gpu`, `dma` and `memory` merged), against the
v0.3.0 build, with the cdrom tests reading the 3D platformer disc:

| Settings | Suite result lines that differ from v0.3.0 |
|---|---|
| All off | none; all 140 game screenshots and VRAM images are byte-identical too |
| `gpu` only | none (only times inside gpu/bandwidth, dma/chopping and cpu/io-access-bitwidth output change) |
| `dma` only | dma/chopping 1 -> 2 of 132 lines; dma/otc-test 15 of 15 checks; spu/memory-transfer 9 of 9 checks |
| `memory` only | timers 37 -> 32 of 110 lines; timer-dump 60 -> 57 of 283 |
| All three (the default since v0.4.1) | dma/chopping 1 -> 4 of 132 lines, plus the `dma` and `memory` changes above |

All seven games ran 3000 frames with each setting alone and with all three
on: no crash, hang or error in the logs, and the pictures looked normal.
Turning settings on moves each game's timing, so most screenshots land on
other frames; a 3D fighting game's are unchanged with `gpu` alone. With all three on
the interpreter runs about half as many instructions per frame as with all
off (fewer cycles are free for the CPU), and fast-forward is faster.

## Coprocessor and multiply/divide timing (`[timing] cop`)

`[timing] cop = 1` (the default; `PSX_TIMING_COP=0` turns it off for one
run) gives GTE commands, MULT/MULTU and DIV/DIVU their documented times, and
the CPU waits when it reads a result before it is ready (`coptime.c`). The
times come from psx-spx and the IDT R30xx manual; ps1-tests has no console
results for them, so a small test program run in PCX checked the waits
(Timer 2 cycles around each sequence, minus the empty sequence): MULTU with
a small rs then MFLO 8 (the same as 8 one-cycle instructions, as psx-spx
says), with a medium rs 11, a large rs 15, DIV then MFHI 38, RTPS then MFC2
17, RTPS then RTPS 17, RTPT then MFC2 25, NCDT then MFC2 46, AVSZ3 with 5
instructions before MFC2 7 (no wait), RTPS then MTC2 2 (no wait). With the
setting off every sequence takes one cycle per instruction.

The whole suite was run before the change, and after it with the setting on
and off (cdrom tests reading the 3D platformer disc):

| Run | Result lines that differ from before |
|---|---|
| Before | - |
| Off | none; every console output, VRAM image and log is byte-identical (status lines with the host's speed left out) |
| On | none. Only times change: gpu/bandwidth's measurements move by up to 27 scanlines (fill 1288, before 1261, console 1216; still 2 of 16 lines), and timers moves some samples by 1-2 ticks (still 32 of 110 lines) |

gte-fuzz (149475 of 149475 lines) and gte/test-all (1150 of 1150 tests)
pass in all three runs: only the timing of the GTE changed.

The seven test games were run for 3000 frames (`--fast --shot 300`). With
the setting off, the screenshots, VRAM images and logs are byte-identical to
the build before. With it on: no crash, hang, broken picture or new log
message, and no XA sectors skipped. The game frame rates the logs print
every 250 frames are the same as before, except a 3D survival-horror game's intro (within
0.2 fps): a PAL RPG, a two-disc survival-horror game, a 3D survival-horror game and
an earlier 3D fighting game at 15, a 3D platformer at 25, a 3D fighting game at 20, an arcade-style action game's language
screen at 12.5. A PAL RPG, an arcade-style action game, a two-disc survival-horror game, an earlier 3D fighting game and
A 3D fighting game gives the same screenshots as before. A 3D platformer's title
screen and a 3D survival-horror game's intro movie are at other moments of their
animations in some shots. A 3D fighting game's character select still draws the empty
player 2 silhouette with a rounded head. Fast-forward speed did not change
measurably (the runs varied by about 10% on a busy machine).

## DMA transfers over time (`[timing] dma`)

With `[timing] dma = 1` (the default) sync-mode-1 blocks, linked-list nodes
and chopped sync-mode-0 bursts now move one at a time over emulated time
(`mem.c:dg_pump`), as psx-spx "DMA Channels" describes: the CPU is stopped
for each unit's bus time and runs in between, MADR and BCR follow the
transfer, MDEC output blocks wait for the decode speed, and DPCR priorities
pick between channels due at the same time. Runs of empty list nodes (up to
32) are walked in one event. Before, the data moved at once and only the
completion and the CPU stall were spread out.

A first version also held each GPU list node back until the GPU's FIFO had
taken the one before, so a list lasted as long as its drawing. It was
reverted: in a 3D fighting game's fights the fighters were drawn in floating pieces.
A trace showed the list's data never changed while it was sent and no other
GPU write came in between; the cause is that PCX draws each command into
VRAM the moment it arrives. A 3D fighting game draws its fights into the displayed
buffer (GP1(05h) start 0 every frame) with one list of about 1200 nodes
started a quarter of the way into the frame, and the drawing-time model
puts its end about 80000 cycles after the next vertical blank. With the
list paced by the model about 250 nodes were still unsent at the blank:
the front-most ordering-table entries, the fighters' limbs, which were
drawn after the picture was taken and covered by the next frame's
background. Walking the list at once (as before), or node by node at the
DMA's own pace, gives whole fighters; holding nodes for the GPU, with or
without the CPU stalls and MADR updates, did not. GPU nodes and blocks then
moved at the DMA's own pace, and the channel still completed when the FIFO
took the last word. The drawing model has since been corrected and GPU DMA
waits for the GPU again (see "GPU drawing time" below).

The whole suite was run before the change and after it, with the setting on
and off (cdrom tests reading the 3D platformer disc):

| Run | Result lines that differ from before |
|---|---|
| Off (`PSX_TIMING_DMA=0`) | none; every console output and VRAM image is byte-identical |
| On | none. Only times change: dma/chopping prints other cycle counts (still 4 of 132 lines; on average 2.4% from the console's, at most 11%, as before), timers moves some frame-delay samples (still 32 of 110 lines) |

dma/dpcr first went from 14 to 12 of 14 lines when a transfer paused while
its DPCR enable bit was cleared: the test restores the bit (its waiting
transfer starts) and clears it again for the next case right after a
printf, which the HLE BIOS does in almost no time, so the transfer was
still running. The enable bit now only gates the start. mdec/4bit and
mdec/8bit first went from 1 and 2 to 50 differing pixels when MDEC output
moved only in whole blocks: the test asks for 32-word blocks with 8 words
decoded. Less than a block now moves as it is, as before.

The seven test games ran 1800 frames (`--fast --shot 300`). With the
setting off, every screenshot, VRAM image and log is byte-identical to the
build before (apart from the wall-clock status lines). With it on: no
crash, hang or new log message apart from the DMA model's own line, and
every screenshot is the same as before. Some VRAM images differ by one or
two 24-pixel columns of an FMV frame being decoded at the moment of the
capture (a PAL RPG, an arcade-style action game, an earlier 3D fighting game, a 3D fighting game).

Gameplay, compared with the build before: the 3D fighting game's fights
(`--frames 3001 --shot 100 --scale 4`, start presses to frame 1100, then
cross at the character select; four variants of the presses gave four
matchups) show whole fighters in every shot from frame 2200 on; the
reverted version tore them in the same runs. An earlier fight in a 3D fighting game gives the
same screenshots as before. A 3D platformer reaches the first level and
runs right as before (a start press lands on another frame, so the pause
screen shows at other moments). A 3D survival-horror game's walk through the foggy town
from the first cutscene looks the same, a few frames ahead in places.
Fast-forward speed is the same within the runs' spread (a 3D fighting game's fight
about 1% slower, a 3D platformer the same, on a busy machine).

## CD-ROM controller

Changes in `cdrom.c`, checked against the ps1-tests cdrom logs and psx-spx
"CDROM Drive":

- **Second responses.** A command written while another's second response is
  pending no longer cancels it: a Getstat during a SeekL used to lose the
  SeekL's INT2. Commands that start, stop or redirect the drive (Read, Seek,
  Play, Pause, Stop, Init, MotorOn, SetSession, GetID, ReadTOC, Reset) replace
  it, any command drops a pending Stop INT2, and an Init sent while an Init
  runs is dropped without a response (psx-spx).
- **Motor.** Stat bit 1 now follows the spindle: it clears with Stop's second
  response (the first already shows reading off), after the lid opens once
  the motor has run down (the Stop time), and stays 0 while the motor spins up
  after the lid closes or when Read, Seek, Play, Init or MotorOn restart a
  stopped drive. The spin-up time is not documented; half a second is an
  estimate. GetID during spin-up gives INT5(01h,80h), MotorOn with the motor
  on INT5(stat,20h), Forward/Backward with it off INT5(stat,80h) (psx-spx).
- **Lid.** The lid-open INT5 carries stat 01h, as in the cdrom/disc-swap log
  (psx-spx says 11h).
- **Init** sets mode 20h (psx-spx) and completes after 476300 cycles, the
  cdrom/timing console average.
- **GetlocL** while the drive holds its position after Pause or Init reports
  the header 3 sectors back, fitted to the two cdrom/getloc results.
- **SetSession** 0 gives error 10h, 2 and up two INT5(06h,40h) on a
  single-session disc; **Reset** (1Ch) answers INT3 and aborts reading;
  **GetTD** rejects a non-BCD track.
- Seek error 04h (SeekL/SeekP/ReadN/ReadS past the lead-out) was already in
  place; the coverage gap list said otherwise.

Which logs can be compared: cdrom/getloc and cdrom/timing have one commit each
(March/April 2020) and their logs were recorded then; the release EXEs were
built in April 2021 against a newer PSn00bSDK. The test code is the same
(the format strings match), but the getloc driver reads only 7 response
bytes (see above). The disc-swap log comes from a build before the first
commit (its last line is not in the source).

cdrom/timing cannot match line for line: the console's times vary from run
to run (Nop 24k-137k cycles). Its numbers still show things that the model
follows or that differ from psx-spx:

- The time between sectors averages 446100 cycles at single speed (exact
  rate 451584) and 222300 at double speed (225792): the measurement leaves out
  the BIOS calls around each measurement (EnterCriticalSection and
  ExitCriticalSection), which take a few thousand cycles on the console and
  almost none in PCX's HLE BIOS. PCX prints 451215 and 225617.
- Pause complete: the timer wraps every 524288 cycles and the test adds only
  one wrap, so the printed values are the time modulo 524288 plus 524280.
  Read that way, the console takes 2060494 cycles at single speed and 1036816
  at double speed (4.56 and 4.59 sectors). psx-spx's PAL PSone figures are
  2168860 and 1097107 (4.80 and 4.86 sectors); the two consoles differ by
  about 5%. PCX uses the test console's values (fitted).
- Init acknowledges after 75086 cycles on average (psx-spx 81102); PCX uses
  75086 (fitted).

Commercial games (the 7 EU discs, 3000 frames each, and the 3D fighting game's fight,
A 3D platformer to the first level, a 3D survival-horror game walking and a two-disc survival-horror game
disc swap): the same CD command streams, no CD errors, XA decoded/skipped the
same (a PAL RPG decodes 798 sectors in 3000 frames instead of 799;
A 3D fighting game's fight still skips 656-657 per 250 frames). Screenshots match or
differ only in random elements (a 3D survival-horror game's snow, a 3D fighting game's random
opponent) and FMV frame phase.

## GPU drawing time (`[timing] gpu`) and GPU DMA pacing

The drawing-time model (`gpu.c:tm_account`) was too slow for a 3D fighting game's
fights: one GPU list of about 1050 commands (1430 triangles, 218000 4-bit
textured pixels) starts 169000 cycles after the vertical blank, and the
model put the end of its drawing at 685000 cycles on average, past the next
blank (681000 on PAL). A count per cost item in a fight frame (temporary
instrumentation) showed where: 808000 GPU clocks per frame, of which 530000
were texture cache lines (26500 lines at 20 clocks), 91000 triangle setup,
53000 per-row costs, 79000 textured pixels. The model charged every pixel
row each cache line it crosses and kept nothing between primitives, so a
row of 16 4-bit texels mapped 1:1 cost one line per row and primitive even
where the cache (256 lines of 16 4-bit texels, psx-spx / no$psx "GPU Texture
Caching") still held it.

The model now follows the cache's tags as the GPU draws
(`gpu.c:tm_tex_tri`, `tm_tex_rect`): row by row, left to right, as the
texel cache already models them, a cache line at a time (the pixels up to
the next line boundary read the line just checked), with the tags kept from
one primitive to the next until a command empties the cache (GP0(01h), the
VRAM copies, a texture page change, GP1(00h)). The same fight frame now
loads 13300 lines, about one per 16 texels, and costs 568000 GPU clocks.
psx-spx gives no drawing rates ("GPU polygon rendering time is unknown",
"DMA Channels"), so the figures are fitted again to gpu/bandwidth's console
log, now with the CPU's own time between the operations as the other timing
settings give it (they made every measurement 1-6% slow since they were
turned on):

| Figure (GPU clocks) | Before | Now |
|---|---|---|
| texture cache line loaded | 20 | 19.4 |
| textured pixel | 0.36 | 0.44 |
| flat pixel / semi-transparent pixel | 0.835 / 1.265 | 0.824 / 1.246 |
| fill, per row besides 8 pixels per clock | 3 | 0.48 |
| VRAM copy / CPU-to-VRAM / VRAM-to-CPU, per pixel | 2 / 1.355 / 1.752 | 1.98 / 1.34 / 1.73 |

The two textured tests load exactly 20 lines per row (4-bit rectangle, 320
texels: 16 lines over 4 cache entries per texel row, so every line is
reloaded) and about 64 per row (15-bit quad, 256 texels squeezed into 320
pixels); the estimate counted 21 and 65.

gpu/bandwidth, scanlines for 400 operations (console / before / now):
vramToCpu 15770 / 15929 / 15751, cpuToVram 12195 / 12321 / 12181,
vramToVram 19132 / 19274 / 19135, fill 1216 / 1287 / 1214, rectangle 7603 /
7715 / 7610, semi-transparent 11455 / 11617 / 11441, textured 15138 / 15308 /
15150, textured semi-transparent 15139 / 15308 / 15150, quad 7727 / 7852 /
7745, semi-transparent 11648 / 11754 / 11576, textured 39938 / 40836 / 39926,
textured semi-transparent 39938 / 40836 / 39926, 1/4 off screen 5845 / 5932 /
5853, 1/2 off screen 3968 / 4015 / 3961. All within 0.7% (before: up to
5.8%). The hardware renderer prints the same output. gpu/benchmark (a
console screenshot only) shows 10.32 ms for its 100 flat triangles, console
10.52 ms.

With the drawing model this close, GPU DMA waits for the GPU again, with
`[timing] dma` and `[timing] gpu` both on (`mem.c:dg_node`, `dg_step`): a
list node moves once the GPU's 16-word FIFO has taken the node before, and
a sync-mode-1 block once the GPU asks for one (GPUSTAT bit 25:
`gpu.c:gpu_dma_request_at`). In a 3D fighting game's fights the list now ends 543000
cycles after the blank on average (at most 586000 over 900 fight frames,
drawing done by 612000), about 95000 cycles before the next one.

The whole suite (cdrom tests reading the 3D platformer disc) was run with
the build before and after, with the defaults and with
`PSX_TIMING_GPU=0`:

| Run | Result lines that differ from before |
|---|---|
| `PSX_TIMING_GPU=0` | none; every console output and VRAM image is byte-identical |
| Defaults | no result line changes. gpu/bandwidth prints the times above (still 2 of 16 lines); dma/chopping prints the same times (one fewer line ends in "(GPU busy)": 78, console 70; still 4 of 132 lines); cpu/io-access-bitwidth reads GPUSTAT 14800000h instead of 94800000h (bit 31, the line parity, now as on the console's 14802000h; still 51 of 64 lines) |

The seven test games ran 1800 frames (`--fast --shot 300`) with both
builds: no crash, hang or new log message, the same game frame rates
(a 3D platformer's title and demo 20.9 / 17.5 against 21.1 / 17.1, the
others identical) and no XA sector skipped that was not skipped before;
every screenshot is identical except two of a 3D platformer's (its demo
runs a few frames apart).

Gameplay: the 3D fighting game's fights (`--frames 3001 --shot 100 --scale 4`, start
presses to frame 1100, cross at the character select on four pairs of
frames: Xiaoyu against Eddy, Paul, Lei and Nina) show whole fighters in
every shot from frame 2200 on; the game runs at 20 fps as before. An earlier fight in a 3D fighting game, a 3D platformer into the first level and a 3D survival-horror game's walk
through the town look right and keep their frame rates (within 0.2 fps of
the build before; an earlier 3D fighting game 49.7, a 3D survival-horror game 24.9). Fast-forward speed is
the same within the runs' spread (a fight in a 3D fighting game, two runs each: 13.4 and
12.4 s before, 14.1 and 12.6 s now, on a busy machine).

## MDEC arithmetic

psx-spx gives the steps (dequantisation, zigzag, a two-pass IDCT with the
uploaded scale table, YCbCr to RGB with the factors 1.402, -0.3437,
-0.7143, 1.772) but not the exact rounding. The rounding was fitted to
mdec/frame. The 24-bit output gives the console's IDCT values: each 2x2
group of pixels shares one Cr/Cb pair, so its 12 output bytes pin down
four integer Y values and the pair. That works for all 19200 groups (4
need luma saturated to -128, see below). Every step below is the best of
the variants tried and is marked as fitted in `mdec.c`. The variants were
searched with a scratch program against these values (about 3 million
combinations: coefficient precision and rounding, table precision and
rounding, product and sum shifts and roundings in each pass, rounding
offsets, sign handling of the products, pass order):

| Step | Arithmetic | Evidence |
|---|---|---|
| Dequantisation | in halves: AC (level * q * qscale) >> 2 (the documented /8 to 1 fraction bit, rounded down), DC level * q * 2 (the same with qscale 8); then a nonzero even value moves one half toward zero, so every coefficient is odd, as in MPEG-1's inverse quantisation ("oddification"); saturated to -800h..7FFh | projecting the console's 64 output values of each block back onto the DCT basis gives its coefficients to about 0.3; averaged per level and q they sit at these odd halves (level 1, q 19: 2.375 exact, 1.45 measured, 1.5 here; level -1, q 16: -2.0 exact, -1.58 measured, -1.5 here). Without the oddification no IDCT variant gets below 12% of luma values wrong |
| IDCT | scale table entry >> 3 (13 bits, as psx-spx's /8, rounded down); first pass: each product >> 7, the sum of 8 >> 4 (3 fraction bits left); second pass: each product >> 8, the sum (+ 80h) >> 8; every cut rounds down (two's complement); psx-spx's pass order | 99.9% of Y and 99.98% of Cr/Cb values exact (76733 of 76800, 38392 of 38400); every remaining one is a value within 1/256 of a rounding step, off by 1. Before: 88% / 93% |
| Saturation | the IDCT result is saturated to -128..127 before the colour conversion | 7 luma values the IDCT puts at -129..-135 are -128 on the console |
| YCbCr to RGB | R = Y + 359*Cr/256, G = Y - 88*Cb/256 - 183*Cr/256, B = Y + 454*Cb/256; each product >> 5 (3 fraction bits, floor), the sum + 4 >> 3 | matches all 666 Cr/Cb pairs in the frame for G; rounding once instead leaves 7% of G one too high |
| 15-bit output | from the same 8.3 sum: (sum + 400h + 20h) >> 6, clamped to 0-31 | rounding the 8-bit value instead differs in 2.5 times as many pixels |

mdec/4bit and mdec/8bit decode one block with all 63 AC coefficients;
their pictures now match, and of the 8-bit hex dump only one byte differs
(again a value 1/256 short of a rounding step). The few values still off
are all on the edge of the final rounding, mostly where the console's
result is a little nearer zero; no product or rounding variant tried fixes
them without breaking others. Monochrome output keeps psx-spx's signed
9-bit wrap before saturating; it makes no difference in these tests. With
q_scale 0 (psx-spx: level * 2, no table) the value is not made odd; no
test covers it. The new IDCT, like the one before, skips zero
coefficients and uses 32-bit products, with plain shifts instead of
cuts toward zero: about 120 ns for a typical FMV block against 164 ns
before (scratch benchmark, same machine).

The dequantisation and second IDCT fit were checked against the build
before: the whole suite (only the mdec tests change; mdec/movie by 1 pixel,
a timing snapshot), and a 3D survival-horror game, a 3D fighting game, a PAL RPG and
A two-disc survival-horror game (Disc 1) for 3000 frames (`--fast --shot 300`). FMV frames
differ by at most 5 of 255 per channel and show no artefacts; frame rates
and the XA sectors decoded and skipped are the same.

The first fit (the colour conversion and the IDCT before it) was checked
with the build before it: the whole suite (no other test
changes), the seven EU test games and a US top-down driving game for 3000
frames (`--fast --shot 100`), the 3D fighting game's fight and a 3D platformer into
the first level. FMV frames differ only by these small amounts and look
the same; where an arcade-style action game and a PAL RPG show MDEC pictures
later on, those shots differ the same way (at most 11 of 255 per channel). Frame rates and
the XA sectors decoded and skipped are the same in every game. A 3D platformer's shots and the shots of the 3D fighting game's fight after its intro FMV are
identical.

## CPU exceptions

The interpreter raises the R3000A exceptions psx-spx lists for the PS1
(`cpu.c:raise_exc`, `mem_fault`, `fetch_fault`; see hardware-coverage.md 1.5
and 12). ps1-tests has no test aimed at them; cpu/io-access-bitwidth now
matches two more lines (53 of 64), because its 32-bit stores to JOY_CTRL and
SPUCNT are misaligned and raise AdES, as the console's "--CRASH--" shows.
cpu/cop and cpu/code-in-io still pass; no other test changed.

A small test program (run only inside PCX, not part of the repository)
installed its own handler at 80000080h and 80000040h and recorded Cause,
EPC, BadVaddr and TAR for each case: ADD, ADDI and SUB overflow (Cause 30h,
EPC the instruction, rd unchanged; 80000000h + FFFFFFFFh and 80000000h - 1
trap, ADDU does not); misaligned LW, LH, LHU (AdEL) and SH, SW (AdES) with
BadVaddr the address and the target register unchanged, while a load in the
instruction before still completes; a misaligned load in the delay slot of
a taken branch (Cause C0000010h: BD and BT, EPC the branch, TAR its target)
and an overflow in the delay slot of a branch not taken (BD only); a jump to
a misaligned address (AdEL after the delay slot, EPC = BadVaddr = the
target); data access to 20000000h and C0000000h (DBE, BadVaddr unchanged),
a read of the cache control register at FFFE0130h (no exception), a jump to
20000000h (IBE); a program counter breakpoint and a data write breakpoint
(Cause 24h at 80000040h, EPC the instruction; the read of the same address
does not stop, the store does not happen), and with DCIC.TR clear only the
status bits (DCIC reads 2A800015h); in user mode a load and a store to KSEG0
(AdEL, AdES), a jump to KSEG0 (AdEL at the target) and a load from KUSEG
RAM (no exception).

Games: the seven EU and two US discs (1800 frames) and the four gameplay
runs (a fight in a 3D fighting game, a 3D platformer into the first level, a 3D survival-horror game
walk, the US top-down driving game in the city) give screenshots and logs identical to
the build before; none of them raises one of the new exceptions.
Fast-forward speed: processor time per run, the two builds run side by side
on separate cores, 1-2% more (the same as the spread between two copies of
the old build). A program counter breakpoint is checked where the
interpreter checks for hardware events, so it costs nothing until DCIC arms
one.

## Every scale from 1x to 8x

The software renderer's high-resolution buffer and the D3D11 shader now take any scale from 1 to 8 (before, the software renderer fell back to 1x at 3x, 5x, 6x and 7x, and the shader wrapped scaled coordinates with a bit mask that is wrong when 1024 x scale is not a power of two). The ps1-tests gpu programs (400 frames, screenshot and VRAM image) gave byte-identical files in both renderers at 1x to 8x; a 3D fighting game (fight, 3001 frames) did at 2x to 8x, and a 3D platformer (the first level) and a 3D survival-horror game (walking) at 3x, 5x and 6x. Before the change the hardware renderer at 3x differed from the 1x software picture in 11 of 14 programs, naturally, since the software renderer was not drawing at 3x. At 1x and 2x every screenshot and VRAM image is byte-identical to the build before, and the full ps1-tests run at 1x gives the same results in both renderers. Fast-forward speed (a 3D platformer, 2500 frames, hardware 1x and 4x, software 4x) is unchanged within the spread.
