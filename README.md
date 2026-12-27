<p align="center"><img src="docs/logo.png" alt="PCX" width="240"></p>

One Windows 11 program that plays PlayStation games from **your own disc
images**. Put your `.cue`/`.bin` images in your game folder and start
`pcx.exe`: it finds them, identifies them and runs the one you pick.
The PlayStation hardware (CPU, GPU, GTE, SPU, CD-ROM with CD audio and XA,
MDEC video, controllers, memory card, BIOS) is replaced by native code. No
BIOS file is needed.

The program contains **no game code or data**. Everything is read from your
disc when you play. Games currently run in the built-in MIPS interpreter
(many times faster than real time); a built-in translator that turns each
game's code into native x64 code on first launch is planned.

## PlayStation 2 progress

PlayStation 2 support is being built in rounds, BIOS-free like the
PlayStation side (the plan is in [docs/ps2-plan.md](docs/ps2-plan.md), the
details in [docs/ps2-hardware.md](docs/ps2-hardware.md)). PS2 discs start and
boot, but games are not playable yet: the first test disc plays its 3D intro
with sound, goes through its title screen and main menu, formats a memory card
and creates its save file (or skips saving), plays the new-game cutscene and
reaches gameplay with the player character walking the level, below real speed.
A second disc, a PAL fighting game, goes through its menus and options, saves
and loads on the memory card, and plays its arcade mode through all eight
stages, final included, and its story mode through the final fight, the
ending movie and the staff roll, with music and sound effects; its opening
movie plays at start-up, and its practice, training and 3D action modes play
too.

| Round | Part | Status |
|---|---|---|
| R0-R1 | Host/core split; PS2 discs found and identified | done |
| R2 | Emotion Engine CPU (integer, 128-bit MMI, FPU) and a small built-in kernel | done |
| R3 | DMA controller, timers, GIF, GS software renderer, display output | done: test programs draw on screen |
| R4 | Vector units (VU0/VU1), VIF, GIF paths 1 and 2 | done: vector unit and VIF test programs match the console |
| R5 | I/O processor, disc drive, the game's own IOP modules | done: the test disc reaches its boot screen |
| R6 | Controllers, memory cards, sound | done: DualShock 2 (keyboard and XInput), 8 MB memory cards (`saves\<serial>\Mcd001.ps2`) at the card port's own clock (formatting takes about 3 s, the first save about 6 s), SPU2 sound chip; the test disc loads its sound bank |
| R7 | GS completeness: the test disc in game | in progress: intro, title, menu, memory card format and save file, new-game cutscene and gameplay are reached; the player stays on the ground and the streaks across gameplay are gone |
| R8 | Video decoding (IPU) | done: MPEG-1/2 decoder, checked against a reference decoder; the PAL fighting game plays its opening movie and its story-mode ending movie (I, P and B pictures, matching a reference decoder) |
| R9+ | Speed (recompilers) and a Direct3D 11 GS renderer | in progress: x64 recompilers for the EE and both vector units are done (checked against the interpreters), the software GS renderer draws on several threads; the Direct3D 11 renderer is not started |

### Current roadblocks

- **Speed.** Headless test runs on a quiet machine reach about 67 VBlanks per
  second at boot and about 58 in gameplay (real speed is 60). The software GS
  renderer takes about 5 ms per VBlank on its own threads in gameplay; a
  Direct3D 11 GS renderer is still to come. A short
  key press is held until the game has drawn 2 new pictures, so it is not lost
  between two pad reads.
- **Not checked in detail yet.** The picture has not been compared with a real
  console. The GS samples each pixel at its integer centre, as the console
  does: this removed a teal line along the bottom of the picture and dark
  seams every 64 pixels in a PAL disc's menus, and sharpened text drawn 1:1.
  Black specks in text (a depth rounding error) are fixed; reports of
  dark dots on distant scenery and black streaks in fast camera moves are not
  reproduced yet.
- **Heavy effect stages.** Some stages of the PAL fighting game draw hundreds
  of large blended sprites from a reduced copy of the frame every picture, and
  run at about 15 VBlanks per second on a quiet machine with the default 6 GS
  drawing threads (about 1 to 2.5 under load before the sprite fill work); the
  GS threads are the limit there, at about 53 ms per VBlank. Drawing sprite
  rows two pixels at a time since cut the GS threads' time there by about 28%
  (measured under load: 8.1 to 9.8 VBlanks per second with 6 threads); a new
  quiet-machine figure is still to be taken.

ps2autotests (real-console results): 54 of 55 programs match. The other one,
the vector unit's elementary functions, matches 222 of its 223 lines; one result
is a unit low.

---

## What you need

- Your own disc images as `.cue` + `.bin` (raw 2352-byte sectors; cue sheets
  with one file per track are fine).
- For discs with LibCrypt protection (some PAL discs): the disc's
  **`.sbi`** file (subchannel data) dumped from your own disc, with the same
  name as the `.bin`, next to it. A `.bin` does not contain this data, and this
  project does not ship it.
- To build: **Build Tools for Visual Studio** with *Desktop development with C++*.

## Updating

To update to a new release, just replace `pcx.exe` with the one from the new
zip. Your settings (`pcx.ini`), games, saves and logs stay where they are.

## Play

| Keyboard | PlayStation |
|---|---|
| Arrow keys | D-pad |
| X / Space | Cross |
| C | Circle |
| Z | Square |
| S | Triangle |
| Enter | Start |
| Backspace | Select |
| Q / E | L1 / R1 |
| 1 / 3 | L2 / R2 |

Xbox-compatible controllers work automatically, including analog sticks and
rumble. A second controller is player 2 (controller port 2).

- **F11** (or Alt+Enter): fullscreen
- **F8**: internal resolution 1x / 2x / 4x / 8x (8x with the hardware renderer)
- **F9**: 16:9 widescreen (experimental)
- **F7**: change disc (multi-disc games). Opens the drive's lid and lists the
  game's other discs; the chosen one goes in about a second later, as when
  you swap discs on the console. Discs are found next to the running one or
  in folders whose names differ only by "(Disc N)" (e.g.
  `games\ps1\My Game (Disc 1)\` and `...(Disc 2)\`), or give one
  with `--disc2 <disc image>`. Saves stay with the first disc's serial.
- **F5** / **F7** (PlayStation 2 only): save state / load state, one slot per
  game in `saves\<serial>\quick.pcxs`. Memory cards are not part of a state:
  a loaded state sees the card files as they are now.

Settings live in `pcx.ini` next to the exe, section `[video]`:

| Setting | Values |
|---|---|
| `renderer` | `hardware` (Direct3D 11, the default) or `software` (the reference renderer, used automatically if Direct3D 11 is unavailable) |
| `scale` | `1..8`, the internal resolution |
| `adapter` | which graphics card to use: `auto` (the default: the high-performance GPU, so laptops with two GPUs use the NVIDIA or AMD one), a number from the adapter list in the log (`0` is the first), part of the card's name (e.g. `adapter = Radeon`, `adapter = GeForce`, `adapter = Intel`), or `warp` (Windows' software rasteriser, slow; for testing) |

`--renderer`, `--scale` and `--adapter` on the command line override them.

The log lists every adapter with its vendor and driver version and says which
one is used. If the chosen card cannot run Direct3D 11 (feature level 11_0),
the next card is tried, then WARP, then the software renderer. If the
graphics driver resets or the card is removed while a game runs, the device
is recreated and the game continues.

Saves are kept **per title** in `saves\<serial>\memcard1.mcd` next to the
exe, standard 128 KB memory card images that emulators can also read. Logs and
screenshots go to `logs\<serial>\`.
Slot 2 holds a second card, `saves\<serial>\memcard2.mcd`, written only
when a game saves to it; `[memcard] slot2 = 0` in `pcx.ini` leaves slot 2
empty.

Section `[timing]` holds the console timing models. All five are on by
default; set one to `0` to turn it off (for comparing, or if a game runs
better without it):

| Setting | Values |
|---|---|
| `gpu` | `1` (the default) or `0`: drawing, fills and VRAM transfers take the time they take on the console, and GP0 commands wait in the GPU's 16-word FIFO while it is busy (see `gpu.c`). `PSX_TIMING_GPU=0` or `1` in the environment overrides the setting for one run. |
| `dma` | `1` (the default) or `0`: DMA transfers take the time they take on the console (per channel and block, with chopping): blocks, GPU list nodes and chopped bursts move one at a time, the CPU waits while a transfer has the bus and runs in between, DPCR priorities decide between channels, and (with `gpu` on too) data for the GPU waits until the GPU asks for it. `PSX_TIMING_DMA=0` or `1` overrides it for one run. See [docs/hardware-coverage.md](docs/hardware-coverage.md), section 7. |
| `memory` | `1` (the default): loads wait for the memory they read (RAM 5 cycles, I/O ports 3, BIOS ROM, expansion, CD-ROM and SPU from the memory control registers the program set, up to 56 cycles), stores go through the 4-entry write queue (a load from an address still in the queue, and any KSEG1 access, waits for it to empty), and code run uncached pays for each fetch. `0`: every load and store costs one CPU cycle. `PSX_TIMING_MEMORY=0` or `1` overrides it for one run. |
| `cop` | `1` (the default): GTE commands take their documented time (5-44 cycles), multiplies 6-13 cycles and divides 36, and the CPU waits when it reads a result (MFC2, CFC2, SWC2, MFHI, MFLO) or starts a GTE command before then. Results are the same either way. `0`: every operation finishes at once. `PSX_TIMING_COP=0` or `1` overrides it for one run. |
| `cpu` | `1` (the default): the CPU's 4 KB instruction cache is modelled (256 lines of 4 words); a fetch that misses refills the line from RAM, 4 cycles for the first word and 3 for each further one (see `memtime.c`). `0`: cached code never misses. Every instruction costs one cycle either way. `PSX_TIMING_CPU=0` or `1` overrides it for one run. |

## Build

```
build.bat
```

builds `build\pcx.exe` and `build\pcx.map` (game profiles are compiled in;
compiler output goes to `obj\`). No disc is needed to build. A `pcx.exe`
that is still running is renamed to `pcx.exe.old` so the new exe and its map
are always written together. The Direct3D shaders
(`runtime\gpu_d3d11.hlsl`) are precompiled with `fxc` from the Windows SDK
when it is installed; otherwise the program compiles them when it starts.

`build.bat debug` builds the same exe with debug symbols (`obj\pcx.pdb`)
and the Direct3D debug layer turned on at start-up: its warnings and errors
go to the log, and errors break into an attached debugger. The debug layer
needs the Windows optional feature *Graphics Tools*; without it the program
says so in the log and runs normally.

## Folder layout next to the exe

```
build\
  pcx.exe          the program
  pcx.ini          settings and the identified-disc cache (created on first start)
  games\ps1\<Game>\      your PlayStation disc images, one folder per game
  games\ps2\<Game>\      PlayStation 2 disc images (work in progress, not playable yet)
  saves\<serial>\        memory cards, one per title (created when a game saves)
  logs\<serial>\         log and screenshots per title (created when a game runs)
```

## Game library

`pcx.exe` looks for disc images (`.cue`, a `.bin` without a cue, or `.iso`) in
`games\ps1\` and `games\ps2\` next to the exe, including subfolders (e.g.
`games\ps1\My Game\My Game.cue`). More folders can be
added under `[library] folders` in `pcx.ini` (`;`-separated). Every
PlayStation disc found is listed by title (from a profile if there is one,
else the image name) and serial. With several games a picker opens (the last
played one is preselected; Enter or double-click starts, Esc quits); a single
game starts directly. `pcx.exe <disc.cue>` or
`pcx.exe --game <serial>` (e.g. `--game SLES-12345`) skips the picker.
`pcx.exe --game list` prints the library (serial, platform, title, image) and exits.

The platform is read from the disc's `SYSTEM.CNF` (`BOOT2` is a PlayStation 2
disc, `BOOT` a PlayStation disc), not from the folder. PlayStation 2 discs
(`.iso` with 2048-byte sectors, or a raw 2352-byte `.bin`/`.cue` CD) are
listed with their serial and marked "PS2"; choosing one boots it (work in
progress, not playable yet, see PlayStation 2 progress). Identifying a disc reads only
`SYSTEM.CNF` and the directory records.

## Profiles (optional)

`profiles/<id>/profile.ini` can describe a release: title, release text, whether
an `.sbi` is required, and analysis hints (overlays, entry points) for the
translator. A profile is matched by the SHA-1 of the disc's boot executable.
Games run without one. Profiles are not kept in git: write your own in
`profiles/` (the format is in [profiles/README.md](profiles/README.md)), and
`build.bat` compiles whatever is there into the exe.

## Layout

| Path | Contents |
|---|---|
| `runtime/` | the program: CPU interpreter, BIOS, GPU (software and Direct3D 11), GTE, SPU, CD-ROM, MDEC, SIO, library and picker, Windows host |
| `profiles/` | optional per-release profiles (local, not in git) |
| `tools/` | developer tools: disc reader, the MIPS-to-C reference recompiler and analysis (basis for the translator), test and profiling helpers |
| `build/` | the program and your games, saves and settings (never commit or share) |
| `obj/` | compiler output |

## Testing and debugging

- `pwsh -File tools\gpucheck.ps1 -Disc <cue>` checks the Direct3D 11 renderer on
  this PC's graphics card against the software renderer; see
  [docs/gpu-check.md](docs/gpu-check.md).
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
  recorded real-console output; see [docs/ps2-hardware.md](docs/ps2-hardware.md).
  `tools\ps2test\` holds small homebrew test programs (a Gouraud triangle by DMA and by the GIF
  FIFO, a GS-register printout) and `build.ps1` to build them with the open-source ps2dev
  toolchain; the ELFs are not committed.
- `python -I tools\ps1tests.py <suite folder> <scratch folder> [--cd <disc>]`
  runs the ps1-tests suite (MIT, not included) and compares it with the
  suite's real-hardware results; see [docs/hardware-tests.md](docs/hardware-tests.md).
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
- Debug switches: `PSX_DUMP_RAM=frame`, `PSX_WATCH=addr[,frame]` (stores to a
  word), `PSX_TRACE_SPIKES=1`, `PSX_GTE_STATS=1`, `PSX_CDDA_TEST=track,frame,secs`
  with `PSX_CD_RAW=1`, `PSX_SPU_RAW=1` (writes the mixed audio output,
  44.1 kHz stereo 16-bit, to `spu_out.raw`), `PSX_SWAP_TEST=frame` (opens the
  lid at that frame and inserts the `--disc2` disc or the game's next disc).
