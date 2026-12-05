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

Snapshot: December 2026, runtime after the DMA, I/O bus and MDEC fixes
(`mem.c`, `mdec.c`). 48 test programs:
**8 pass, 30 fail, 10 cannot run headless.**

| Area | Pass | Fail | Can't run |
|---|---|---|---|
| CD-ROM | 0 | 2 | 2 |
| CPU | 0 | 4 | 0 |
| DMA | 1 | 3 | 0 |
| GPU | 7 | 7 | 3 |
| GTE | 0 | 2 | 0 |
| MDEC | 0 | 9 | 0 |
| SPU | 0 | 2 | 3 |
| Timers | 0 | 1 | 1 |
| Input | 0 | 0 | 1 |

## Results

| Test | Result | Cause (where known) |
|---|---|---|
| cdrom/disc-swap | can't run | Waits for the lid to be opened and closed by hand. Up to that point it matches. |
| cdrom/getloc | fail | GetlocL succeeds right after reset (the console answers with error IRQ 5) and reports mode 0 and [00:00:00]. GetlocP reports index 01 in the pregap. GetStat does not show the reading bit (0x42) during ReadN. `cdrom.c` command handling. |
| cdrom/terminal | can't run | Interactive UART terminal. |
| cdrom/timing | fail | Every command is acknowledged after a fixed 25040 cycles (console: 24k-180k, varying), init completes about 6x too early, and Pause completes at once (console: about 1 M cycles). Sector timing is close (451k vs 446k single speed). `cdrom.c` response scheduling. |
| cpu/access-time | fail | Every load costs one cycle. Real RAM, BIOS, expansion and I/O wait states (5-56 cycles) are not modelled. `cpu.c` / `mem.c` timing. |
| cpu/code-in-io | fail | Running code from the scratchpad and the MDEC ports should raise a bus error (instruction fetch). PCX runs the code instead and then stops with "illegal instruction" (now at expansion 2, which reads FFFFFFFFh). `cpu.c` instruction fetch. |
| cpu/cop | fail | The run stops at the 3rd check: an invalid COP0 opcode (`43E00000`) should raise a reserved-instruction exception, but PCX treats it as fatal. `cpu.c` decoder. |
| cpu/io-access-bitwidth | fail | 40 of 64 lines match (was 29). Fixed: expansion 2 reads FFh, 16/32-bit CD-ROM stores become byte writes to the same port, the MDEC status after reset, SIO1 mode read-back. Still wrong: an 8/16-bit store to a 32-bit register should write the CPU's whole register. `mem.c` does that with the value it gets, but `cpu.c`/`recomp.h` pass only the low 8/16 bits. Also no BIOS ROM to read (HLE BIOS), no open-bus upper halves (I_MASK, timers) or expansion 3 pattern, JOY_MODE not masked (`sio.c`), GPUSTAT idle value (`gpu.c`). |
| dma/chain-looping | fail | The empty, terminated list now completes with its IRQ, and the looping lists stay busy, as on the console. Only the elapsed times differ: the CPU runs the work loop about 2.3x too fast, and the DMA does not slow it down. `cpu.c` timing, DMA stalls. |
| dma/chopping | fail | DMA takes the same time for every block size and chopping setting (about 2080 cycles, console 3400-22800). DMA time is not modelled. `mem.c:dma_schedule_done`. |
| dma/dpcr | pass | A start with the channel's DPCR enable off now waits (fixed in `mem.c:dma_start`). |
| dma/otc-test | fail | 13 of 15 checks pass (the reference log is from an older build without two of them). Fixed: OTC needs the trigger bit and the DPCR enable. Still wrong: CHCR shows the busy bits right after the start, because completion is scheduled 16 + 1 cycle per word later. On the console the CPU waits for the DMA. Completing at once with that stall shifted Tekken 2's and Breath of Fire IV's audio by 1-3 samples, so it waits for DMA stalls on every channel. |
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
| gte/test-all | fail | Stops at test 201 (DPCS, sf=0). See gte-fuzz. |
| gte-fuzz | fail | 99.5% of lines match. Wrong: every depth-cue command with sf=0 (DPCS, DPCT, INTPL, NCDS, NCDT, CDP, DCPL) gives wrong MAC/IR/RGB. The intermediate (FC - colour) should be cut to 32 bits like a MAC register before IR saturation. `gte.c:depth_cue`. Also MVMVA with tx=2 (the far-colour bug) and RTPT setting MAC0/IR0 flags from the first two vertices. `gte.c`. |
| input/pad | can't run | Interactive pad viewer. |
| mdec/4bit, mdec/8bit | fail | The block is now read out and the picture matches except 1 px (4-bit) and 2 px (8-bit), from IDCT rounding. The test asks for 0 blocks of 32 words (BCR 00000020h). As psx-spx documents, 0 means 10000h blocks, so the channel takes the 8 decoded words and stays busy, and the test reports a timeout. The reference log comes from an older build of the test that asked for 1 block of 8 words, so it says nothing about this case. 4-bit output now rounds to nearest, as the reference shows. |
| mdec/frame (4 programs) | fail | The picture now decodes correctly. The cause of the noise: this encoder fills blocks up to coefficient 63 and writes no end code after them. The console ends the block there, but PCX read on into the next block, so every later block was garbage (`mdec.c:decode_block`). Game streams always end blocks with FE00h. CPU reads now return 8x8 blocks (DMA returns 16x16), and 15-bit output rounds to nearest. Left: 15-bit DMA 17733 px differ by one 5-bit step (was 76529); about 63% of 24-bit output bytes are exact and the rest are off by 1-3 (IDCT/colour fixed point, undocumented). The PIO variants stop before the last 16-pixel column: after the last word the program waits for the output FIFO to fill again, which it does on the console (cause unknown). The 24-bit PIO program does not reorder the 8x8 blocks, and the reference image is the DMA picture. |
| mdec/movie (2 programs) | fail | Decodes correctly now (same fix as mdec/frame). Which video frame is on screen at the snapshot depends on timing, so the pixel counts say little. |
| mdec/step-by-step-log | fail | 198 of 1639 lines match (was 104). Fixed: status bits 23-26 now come from the command word at once. Left: the console decodes while the data arrives (32-word input FIFO, output after each macroblock). PCX decodes a command when its last word arrives. `mdec.c`. |
| spu/memory-transfer | fail | 7 checks pass, 2 fail (was 5 and 20). Fixed: a sync-mode-0 SPU transfer without the trigger bit starts on the SPU's DMA request and completes. Left: DMA to and from SPU RAM is too fast (16 + 1 cycle per word; the documented 4 cycles per word and CPU stalls are not applied, see hardware-coverage section 7). |
| spu/ram-sandbox, spu/stereo, spu/toolbox | can't run | Interactive, or sound only. No reference. |
| spu/test | fail | Stops with "illegal instruction FC000000". The program reaches data. The cause is not found yet (32-bit SPU register access, `spu.c`/`mem.c`?). |
| timer-dump | can't run | Needs a console modified to clock Timer 0 by hand. |
| timers | fail | Fixed-cycle delays match exactly. Frame-length counts are 1-5% lower than on the console, and the first sample after a mode change does not show the console's partial frame. Hblank sync modes 0-3 give different counts. `timers.c` video timing and sync modes. |

Fixed while running the suite (files owned by this work):

- `bios.c` printf: a flag after the width (`%2-d`) left-justifies, as on the
  console. Before, it printed `-d`.
