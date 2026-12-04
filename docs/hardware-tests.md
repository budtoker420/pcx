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

Snapshot: December 2026, runtime after the EXE loader (`main.c`,
`library.c`) and `--tty` (`bios.c`), updated after the GTE and CPU
exception fixes (`gte.c`, `cpu.c`). 48 test programs:
**11 pass, 27 fail, 10 cannot run headless.**

| Area | Pass | Fail | Can't run |
|---|---|---|---|
| CD-ROM | 0 | 2 | 2 |
| CPU | 2 | 2 | 0 |
| DMA | 0 | 4 | 0 |
| GPU | 7 | 7 | 3 |
| GTE | 2 | 0 | 0 |
| MDEC | 0 | 9 | 0 |
| SPU | 0 | 2 | 3 |
| Timers | 0 | 1 | 1 |
| Input | 0 | 0 | 1 |

## Results

| Test | Result | Cause (where known) |
|---|---|---|
| cdrom/disc-swap | can't run | Waits for the lid to be opened and closed by hand. Up to that point it matches. |
| cdrom/getloc | fail | 14 of 44 lines match (was 6). Fixed in `cdrom.c`: GetlocL fails with error 80h until a header has been read, SeekL updates GetlocL, failed seeks report stat 04h and make GetlocL/GetlocP fail, pregap Q positions and the lead-out track (AAh). Still different: the test's driver reads only 7 response bytes, so the GetlocP absolute frame it prints is leftover buffer data, not drive output. The console lands a few sectors from the seek target and reads near 00:01:70 after a reset, where PCX lands exactly. The test seeks 40 minutes and sends Pause 1.5M cycles later. The console is still seeking then and shows 0x42; PCX's seek estimate is shorter (seek times are not documented). The reference disc accepts a seek to 74:00, past its 70:25 lead-out. None of the discs tried here reaches 74:00, and PCX rejects seeks past the lead-out. |
| cdrom/terminal | can't run | Interactive UART terminal. |
| cdrom/timing | fail | `cdrom.c` now uses the documented average response times: about 50440 cycles for a command (console: 24k-180k, average 46k-58k), 81136 for Init, and Init completes at about 400k (console average 476k). Pause completes after the documented 2.17M (single speed) / 1.10M (double) cycles. The test prints less, because it drops some 65536-cycle timer wraps during long waits. Lines still differ because the console varies from run to run and PCX does not. The first sector comes earlier than on the console (seek times are not documented). |
| cpu/access-time | fail | Every load costs one cycle. Real RAM, BIOS, expansion and I/O wait states (5-56 cycles) are not modelled. `cpu.c` / `mem.c` timing. |
| cpu/code-in-io | pass | Code in the scratchpad, the MDEC ports and the interrupt registers raises a bus error (IBE). Code in the DMA and SPU registers runs, as on the console. |
| cpu/cop | pass | COP1-3 and LWC/SWC with the SR.CUn bit clear raise coprocessor unusable (LWC0/SWC0 need CU0 even in kernel mode). The invalid COP0 command `43E00000` does nothing on the console (no exception), and PCX does the same. Reserved instructions raise RI. The test's hook at kernel address 300h is called with the TCB holding EPC and Cause. |
| cpu/io-access-bitwidth | fail | 8- and 16-bit writes to 32-bit I/O registers store only part of the value (the console writes the whole word), there is no BIOS ROM to read (HLE BIOS), expansion regions read 0 (console: open bus 0xFF), and the GPUSTAT/MDECSTAT idle values differ. `mem.c` I/O bus. |
| dma/chain-looping | fail | An empty, terminated GPU linked list never completes and raises no IRQ, and the elapsed time is too short. `mem.c:dma_run` / `dma_write`. |
| dma/chopping | fail | DMA takes the same time for every block size and chopping setting (about 2080 cycles, console 3400-22800). DMA time is not modelled. `mem.c:dma_schedule_done`. |
| dma/dpcr | fail | A transfer still runs when the DPCR master enable for the channel is off (on the console it times out). `mem.c:dma_write` ignores `dma_dpcr`. |
| dma/otc-test | fail | OTC starts without the start/trigger bit and with the master enable off. CHCR still has the busy bits right after the transfer, because completion is scheduled later. `mem.c:dma_write` (ch 6). |
| gpu/animated-triangle | can't run | No reference. It runs and draws. |
| gpu/bandwidth | fail | Fills, copies and draws take almost no time (console: 23-779 MB/s). GPU draw timing is not modelled. `gpu.c`. |
| gpu/benchmark | can't run | Performance screen. The reference is a screenshot of timings. |
| gpu/clipping | pass | |
| gpu/clut-cache | fail | The CLUT cache is not modelled: after the palette in VRAM changes, PCX draws with the new palette where the console still uses the cached one (921 px). `gpu.c` texture lookup. |
| gpu/gp0-e1 | fail | E1h bit 11 reaches GPUSTAT bit 15 even when GP1(09h) does not allow it. PCX treats GP1(09h) as the newer GPU's "allow texture page Y 2" and not as "allow texture disable". `gpu.c` GP0(E1h)/GP1(09h). |
| gpu/lines | fail | Gouraud lines are dithered differently, some polyline vertices and steep-line steps are off by a pixel, and two of the shaded line triangles differ along the diagonal (362 px). `gpu.c` line rasteriser. |
| gpu/mask-bit | pass | |
| gpu/quad | pass | |
| gpu/rectangles | pass | |
| gpu/texture-flip | fail | X- and Y-flipped rectangles (E1h bits 12/13) start one texel off, so the whole flipped image is shifted by one pixel. `gpu.c` rectangle texturing. |
| gpu/texture-overflow | pass | |
| gpu/transparency | pass | All four blend modes match. The differences are only in VRAM the test never writes. |
| gpu/triangle | fail | The triangle's shape matches, but the dither pattern and some span ends near the top differ. `gpu.c` Gouraud dithering and colour stepping. |
| gpu/uv-interpolation | fail | In a 2-texel quad the console reaches texel 1 across about half the width. PCX never does. UV stepping lacks the console's rounding/precision. `gpu.c` triangle UV setup. |
| gpu/version-detect | can't run | No reference. |
| gpu/vram-to-vram-overlap | pass | |
| gte/test-all | pass | 1150 of 1150 tests pass. The PCX output has one more line ("Total tests") than the reference log, which comes from an older build of the test. |
| gte-fuzz | pass | All 149475 lines match. Fixed: depth-cue commands with sf=0 now wrap (FC - colour) to 32 bits before IR saturation, RTPT computes MAC0/IR0 and their flags for the last vector only, and the MVMVA far-colour bug (tx=2) also applies with the garbage matrix (mx=3). |
| input/pad | can't run | Interactive pad viewer. |
| mdec/4bit, mdec/8bit | fail | The block is never read out: with block size 32 words and 8 words to read, BCR has 0 blocks, and PCX transfers nothing. `mem.c:dma_run` (words = bs * bc). The reference log comes from an older build of the test. |
| mdec/frame (4 programs) | fail | The decoded picture is blocky noise in all four variants (DMA and PIO, 15/24-bit). Games' videos decode correctly, so the problem is specific to this setup. Suspects: the uploaded IDCT table or the PIO read order. `mdec.c`. |
| mdec/movie (2 programs) | fail | Same picture fault as mdec/frame. The frame shown also depends on timing. |
| mdec/step-by-step-log | fail | MDEC_STATUS bits 25-26 (output depth) read 0 until the command runs. On the console they come from the command word at once. `mdec.c` status. |
| spu/memory-transfer | fail | SPU DMA in sync mode 0 never completes (nothing is read back), and DMA to and from SPU RAM is far too fast. `mem.c` DMA4 start and timing. |
| spu/ram-sandbox, spu/stereo, spu/toolbox | can't run | Interactive, or sound only. No reference. |
| spu/test | fail | Stops with "illegal instruction FC000000". The program reaches data. The cause is not found yet (32-bit SPU register access, `spu.c`/`mem.c`?). |
| timer-dump | can't run | Needs a console modified to clock Timer 0 by hand. |
| timers | fail | 37 of 110 lines match (was 36). Fixed-cycle delays match exactly. Timer 1's HBlank count per frame now matches (263). Sync mode 2 now counts only during the blank and reads 0 outside it, as on the console. The reference console counts about 571,280 cycles per NTSC frame and 198-199 dot clocks per 1000 cycles. Those figures are NTSC mode on a PAL video clock (59.28 Hz). PCX gives a region-less test EXE an NTSC console (566,200 cycles, 59.83 Hz, 200-201). With a PAL clock forced, PCX matches within 0.02%. Still different: the first sample after a mode change (the console's slower BIOS printing shifts the phase), where in the line or frame the sync-mode samples fall, and the target-reset tick count. The counter now holds 0 for two ticks, but PCX's even-cycle poll loop sees only even values. |

After the timer and CD-ROM work (`timers.c`, `cdrom.c`), the pass/fail counts above are
unchanged, but more lines match: timers 36 -> 37 of 110, cdrom/getloc 6 -> 14 of 44.

Fixed while running the suite (files owned by this work):

- `bios.c` printf: a flag after the width (`%2-d`) left-justifies, as on the
  console. Before, it printed `-d`.
