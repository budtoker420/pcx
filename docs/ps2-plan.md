# PlayStation 2 support: plan

Status: rounds R0 to R5 are done (host split, disc identification, the EE, DMAC,
timers, GIF, GS, VU0, VU1, VIF, the IOP, SIF and CDVD). PS2 discs boot: the
first commercial test disc reaches its boot screen. `pcx --ps2-elf file.elf`
runs a homebrew test program and shows its picture and text output. What is covered is in
[ps2-hardware.md](ps2-hardware.md).

## Goals and approach

PCX should play PS2 games from the user's own disc images, the way it plays
PS1 games: no game code in the program, no BIOS file to supply.

- **BIOS-free hybrid.** PCX does high-level emulation of the Emotion Engine
  (EE) kernel and of the roughly twelve IOP modules that live in the console's
  ROM. The disc's own IOP replacement image (IOPRP) and its IRX modules are
  loaded and run on an emulated IOP (the I/O processor, a PS1-class MIPS CPU).
  No BIOS image is used, not even as an option.
- **Accuracy first.** Speed comes later (R9+). The two GS renderers (software
  and Direct3D 11) are only required to produce the same picture at 1x
  internal resolution; upscaling may differ.
- **Clean-room, public sources only.** Facts come from public documentation:
  ps2tek, the public PCSX2 and Play! documentation (facts, not code), and
  numbers from the ps2sdk headers. No code from GPL emulators and no Sony SDK
  or BIOS material enters the repository.

## Structure

- **Host/core split.** `runtime/host.c` and `host.h` hold what is the same for
  every console: window and fullscreen, D3D11/GDI presentation, keyboard and
  XInput, audio output, frame pacing, `--shot` screenshots, the profiler, the
  crash filter, ini and data paths and logging. A small `Core` interface
  (identify a file, boot, run, produce the picture, shut down) connects a
  console to it. `main()` picks the core from `GameInfo.platform`.
- **PS1** stays as it is in `runtime/ps1_core.c` and the existing modules.
- **PS2** lives in `runtime/ps2/` with the prefixes `ee_` (CPU, kernel HLE,
  DMAC, VIF, VU), `iop_` (IOP CPU, modules, SIF, CDVD), `gs_` (graphics
  synthesizer and renderers) and `spu2_`. It never includes `psx.h`; it uses
  `host.h` only.
- **The IOP** is a copied and adapted `cpu.c` (same MIPS R3000A family, with
  the PS2's differences), kept separate so the PS1 core is not disturbed.

## Rounds

| Round | Content |
| --- | --- |
| R0 | Host split: `host.c`/`host.h`, the Core interface, the PS1 core behind it, a PS2 stub that reports "not supported yet". PS1 output unchanged. |
| R1 | PS2 disc identification (SYSTEM.CNF, ISO and image scanning, picker). |
| R2 | **Done.** EE interpreter (MIPS R5900 with 128-bit registers, MMI, COP0/COP1), the EE memory map, an HLE kernel (threads, semaphores, INTC handlers) and an ELF runner. 31 of 55 ps2autotests programs pass: all the EE CPU, MMI, FPU (all but one rsqrt row), thread, INTC and memory tests; the VU, DMA and GS ones wait for later rounds. |
| R3 | DMAC, GIF and a basic GS software renderer (a homebrew triangle). |
| R4 | **Done.** VU0 and VU1 (micro mode, VU0 macro mode through COP2), VIF0 and VIF1, GIF PATH1 and PATH2. 53 of 55 ps2autotests programs pass; the two others differ in the last bit of a few results. |
| R5 | **Done.** IOP, SIF, IRX loader, ROM-module HLE and CDVD. The first commercial PS2 test disc boots from its own SYSTEM.CNF, reboots the IOP with its IOPRP image, loads its own IRX modules and reaches its boot screen. Next blocker: the EE reads above 32 MB after that screen. |
| R6 | SIO2 pads, memory cards and SPU2 sound. |
| R7 | GS completeness: the test disc in game. **In progress:** GIF/DMA fixes, memory card ports, exact EE loop skipping and fast paths (about 3x faster), the FPU compare-to-branch result, SPR_TO tags with TTE, room for the streaming module's IOP buffer. The test disc plays its 3D intro with sound and reaches its title screen; Start reaches the main menu (the SIO2 status register RECV1 now reports a connected pad as OK, so the disc's pad module sets up the DualShock 2). |
| R8 | IPU (video decoding) and streaming. **IPU done:** MPEG-1/2 decoding checked against a reference decoder; not yet used by a game. |
| R9+ | EE and VU1 JIT; a Direct3D 11 GS renderer. |

## Test programs

`tools/ps2tests.py` runs ps2autotests (ISC licence, prebuilt ELFs and results
recorded on a real PS2; downloaded separately, never committed) the way
`tools/ps1tests.py` runs ps1-tests.

## Rules for this work

- Every round keeps PS1 output bit-identical (ps1-tests suite and the
  reference screenshots).
- Tests and test programs come from the user's own discs or from public
  open-source homebrew; nothing proprietary is committed.
