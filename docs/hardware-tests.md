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
`library.c`) and `--tty` (`bios.c`), and after the GPU fixes listed at the
end. 48 test programs:
**11 pass, 27 fail, 10 cannot run headless.**

The GPU tests were also run with `--renderer hardware` (Direct3D 11, 4x
internal resolution; the VRAM image is read back from the graphics card).
Both renderers give the same result for every GPU test, and their VRAM
images are identical pixel for pixel.

| Area | Pass | Fail | Can't run |
|---|---|---|---|
| CD-ROM | 0 | 2 | 2 |
| CPU | 0 | 4 | 0 |
| DMA | 0 | 4 | 0 |
| GPU | 11 | 3 | 3 |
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
| cpu/code-in-io | fail | Running code from the scratchpad and the MDEC ports should raise a bus error (instruction fetch). PCX runs the code instead and then stops with "illegal instruction" in the DMA registers. `cpu.c` instruction fetch. |
| cpu/cop | fail | The run stops at the 3rd check: an invalid COP0 opcode (`43E00000`) should raise a reserved-instruction exception, but PCX treats it as fatal. `cpu.c` decoder. |
| cpu/io-access-bitwidth | fail | 8- and 16-bit writes to 32-bit I/O registers store only part of the value (the console writes the whole word), there is no BIOS ROM to read (HLE BIOS), expansion regions read 0 (console: open bus 0xFF), and the GPUSTAT/MDECSTAT idle values differ. `mem.c` I/O bus. |
| dma/chain-looping | fail | An empty, terminated GPU linked list never completes and raises no IRQ, and the elapsed time is too short. `mem.c:dma_run` / `dma_write`. |
| dma/chopping | fail | DMA takes the same time for every block size and chopping setting (about 2080 cycles, console 3400-22800). DMA time is not modelled. `mem.c:dma_schedule_done`. |
| dma/dpcr | fail | A transfer still runs when the DPCR master enable for the channel is off (on the console it times out). `mem.c:dma_write` ignores `dma_dpcr`. |
| dma/otc-test | fail | OTC starts without the start/trigger bit and with the master enable off. CHCR still has the busy bits right after the transfer, because completion is scheduled later. `mem.c:dma_write` (ch 6). |
| gpu/animated-triangle | can't run | No reference. It runs and draws. |
| gpu/bandwidth | fail | Fills, copies and draws take almost no time (console: 23-779 MB/s). GPU drawing time is only estimated (`gpu.c:gpu_account`). Not changed: slower drawing would shift the timing of every game (frame pacing, loading), so it needs its own round of game testing. |
| gpu/benchmark | can't run | Performance screen. The reference is a screenshot of timings. |
| gpu/clipping | pass | |
| gpu/clut-cache | fail | A primitive's palette is read when it starts, as on the console (a rectangle drawn over its own CLUT row keeps the old colours). The console's CLUT cache can also keep a palette across some later VRAM writes: it survives a fill (GP0(02h)) but not a line drawn over it, and in 4-bit and mode-3 draws it brings back colours from earlier primitives. PCX always reads the current palette, so 3 of the test's 18 rows differ (768 px, both renderers). Not modelled: the rule cannot be read off this test, and games change palettes by uploading them and expect the new colours. |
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
| gte/test-all | fail | Stops at test 201 (DPCS, sf=0). See gte-fuzz. |
| gte-fuzz | fail | 99.5% of lines match. Wrong: every depth-cue command with sf=0 (DPCS, DPCT, INTPL, NCDS, NCDT, CDP, DCPL) gives wrong MAC/IR/RGB. The intermediate (FC - colour) should be cut to 32 bits like a MAC register before IR saturation. `gte.c:depth_cue`. Also MVMVA with tx=2 (the far-colour bug) and RTPT setting MAC0/IR0 flags from the first two vertices. `gte.c`. |
| input/pad | can't run | Interactive pad viewer. |
| mdec/4bit, mdec/8bit | fail | The block is never read out: with block size 32 words and 8 words to read, BCR has 0 blocks, and PCX transfers nothing. `mem.c:dma_run` (words = bs * bc). The reference log comes from an older build of the test. |
| mdec/frame (4 programs) | fail | The decoded picture is blocky noise in all four variants (DMA and PIO, 15/24-bit). Games' videos decode correctly, so the problem is specific to this setup. Suspects: the uploaded IDCT table or the PIO read order. `mdec.c`. |
| mdec/movie (2 programs) | fail | Same picture fault as mdec/frame. The frame shown also depends on timing. |
| mdec/step-by-step-log | fail | MDEC_STATUS bits 25-26 (output depth) read 0 until the command runs. On the console they come from the command word at once. `mdec.c` status. |
| spu/memory-transfer | fail | SPU DMA in sync mode 0 never completes (nothing is read back), and DMA to and from SPU RAM is far too fast. `mem.c` DMA4 start and timing. |
| spu/ram-sandbox, spu/stereo, spu/toolbox | can't run | Interactive, or sound only. No reference. |
| spu/test | fail | Stops with "illegal instruction FC000000". The program reaches data. The cause is not found yet (32-bit SPU register access, `spu.c`/`mem.c`?). |
| timer-dump | can't run | Needs a console modified to clock Timer 0 by hand. |
| timers | fail | Fixed-cycle delays match exactly. Frame-length counts are 1-5% lower than on the console, and the first sample after a mode change does not show the console's partial frame. Hblank sync modes 0-3 give different counts. `timers.c` video timing and sync modes. |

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
