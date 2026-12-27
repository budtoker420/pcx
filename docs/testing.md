# Testing and debugging

This page is for people working on PCX; commands and paths are from the repo folder.

- `pwsh -File tools\gpucheck.ps1 -Disc <cue>` checks the Direct3D 11 renderer on
  this PC's graphics card against the software renderer; see
  [gpu-check.md](gpu-check.md).
- `python tools\difftest.py build <scratch dir> --game <serial>` runs a game
  without a window in a scratch folder (copies of the exe, ini, profiles and
  memory card) and saves screenshots; with translated code it compares
  translated against interpreted runs byte for byte.
- `PSX_PROFILE=1` samples where the time goes; summarise with
  `python tools\profile.py <folder of the run>\<serial> --map build\pcx.map`
  (it stops if the map is not from the exe that ran: both carry its link stamp).
  Time outside the exe (system DLLs, the graphics driver, waiting) is listed by
  module and by the function in the exe that called out.
- `pcx.exe <program.exe>` runs a homebrew or test program (a bare PS-X EXE)
  without a disc: the text section, entry point, gp and stack come from the
  EXE header, the BIOS is set up as for a disc boot, and the header's region
  text picks NTSC or PAL timing (logs go to `logs\SLUS-EXE\`, `SLES-EXE` or
  `SLPS-EXE`). `--cd <disc image>` puts a disc in the drive for it; without
  one the drive is empty. All the switches below work with it.
- `--fast --frames N --shot K --input "<script>"` runs without pacing, stops
  after N frames, saves a screenshot every K frames and presses buttons from a
  script of comma-separated items: `frame:button+hold` (one press, hold in
  frames, default 3), `first..last:button+hold every N` (a press every N frames
  from first to last) or `first..last:button` (held throughout). Buttons:
  `select l3 r3 start up right down left l2 r2 l1 r1 triangle circle cross square`.
- Save states (PlayStation 2): `--save-state <file> --save-at <frame>` saves
  the whole machine when that frame has been shown, then exits, unless
  `--frames` asks for more (`--save-state` alone saves at the `--frames`
  frame). `--load-state <file>` starts from a state: `--frames` then counts on
  from the state's frame, while `--shot` and `--input` keep counting absolute
  frames, so the same input script works with or without the state. A run
  from a state gives the same screenshots, log and `--tty` output as the run
  that saved it. A state is refused (with a `state:` log line) when it is from
  another game, another PCX version or a build whose structures differ; the
  memory card files are not in it. Example: reach gameplay once with
  `--fast --frames 27000 --input "..." --save-state play.pcxs`, then test from
  there with `--fast --load-state play.pcxs --frames 300 --shot 50`.
  `PCX_STATE_CHECK=1` loads every state back right after saving it and logs
  any section that does not come out the same.
- Runs started with `--frames`, `--shot` or `--input` are tests and play
  silence, also in a window (the sound device and its timing stay the same).
  Their window does not take the focus, and only the `--input` script
  presses buttons.
- `--tty <file>` writes the program's console output (BIOS putchar, puts,
  printf, putc and write to fd 1) to a file unchanged; it is also in the log
  as `console:` lines. Output stops at 64 MB.
- `--ps2-elf <file.elf>` (PlayStation 2, work in progress) runs a 32-bit MIPS
  homebrew test program on the Emotion Engine interpreter with a small
  high-level kernel, headless-friendly (`--fast --frames N`); its printf output
  goes to `--tty`; the picture comes from the GS software renderer. `python -I
  tools\ps2tests.py <ps2autotests folder> <scratch folder>` runs the
  ps2autotests programs (ISC, not included) and compares them with their
  recorded real-console output; see [ps2-hardware.md](ps2-hardware.md).
  `tools\ps2test\` holds small homebrew test programs (a Gouraud triangle by DMA and by the GIF
  FIFO, a GS-register printout) and `build.ps1` to build them with the open-source ps2dev
  toolchain; the ELFs are not committed.
- `python -I tools\ps1tests.py <suite folder> <scratch folder> [--cd <disc>]`
  runs the ps1-tests suite (MIT, not included) and compares it with the
  suite's real-hardware results; see [hardware-tests.md](hardware-tests.md).
- `--fast --frames N` runs without a window and exits after N frames;
  `--shot N` saves a screenshot every N frames; `--scale N` sets the internal
  resolution. Native crashes are logged with offsets that resolve against
  `build\pcx.map` (the log names the exe's stamp, which the matching map shows
  as `Timestamp is`).
- Direct3D switches: `PSX_D3D_DEBUG=1` (debug layer in any build),
  `PSX_FORCE_DEVICE_LOST=frame` (pretend the device was lost at that frame,
  to test recovery; `frame,nodevice` also pretends no new device can be
  made, to test the fall-back to the software renderer), `PSX_D3D_FALLBACKS=1` (use the fallback formats, fills
  and run-time shader compilation, to test them on a GPU that does not need
  them).
- PlayStation 2 vector units: `PCX_VU_INTERP=1` runs VU micro programs on the
  interpreter instead of the recompiler, `PCX_VU_CHECK=1` runs every
  recompiled block in both and logs the first difference.
- PlayStation 2 Emotion Engine: `PCX_EE_INTERP=1` runs the EE on the
  interpreter instead of the recompiler, `PCX_EE_CHECK=1` compares every
  recompiled block with the interpreter and logs the first differences.
- PlayStation 2 GS drawing: `PCX_GS_THREADS=N` sets how many threads draw
  (default: two fewer than the processor count, at most 6; `1` draws on the
  single GS thread as before). The picture is the same for every N.
  `PCX_GS_STATS=1` logs their busy time, waits and primitives drawn alone with
  each status line. `PCX_GS_THREAD=0` runs the GS on the main thread.
  `PCX_GS_NOAVX=1` draws sprites without AVX2, as on an older processor.
- Debug switches: `PSX_DUMP_RAM=frame`, `PSX_WATCH=addr[,frame]` (stores to a
  word), `PSX_TRACE_SPIKES=1`, `PSX_GTE_STATS=1`, `PSX_CDDA_TEST=track,frame,secs`
  with `PSX_CD_RAW=1`, `PSX_SPU_RAW=1` (writes the mixed audio output,
  44.1 kHz stereo 16-bit, to `spu_out.raw`), `PSX_SWAP_TEST=frame` (opens the
  lid at that frame and inserts the `--disc2` disc or the game's next disc).

## Timing settings

`PSX_TIMING_GPU`, `PSX_TIMING_DMA`, `PSX_TIMING_MEMORY`, `PSX_TIMING_COP` and
`PSX_TIMING_CPU`, set to `0` or `1` in the environment, override the matching
`[timing]` setting in `pcx.ini` for one run. What each one models is in
[hardware-coverage.md](hardware-coverage.md).
