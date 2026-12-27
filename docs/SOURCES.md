# Sources

These are the public sources used to write `docs/hardware-coverage.md` and to
check the runtime against the documented behaviour of the hardware.

## Primary reference

- **psx-spx, PlayStation specifications** (Martin "nocash" Korth, community
  edition)
  - Rendered: <https://psx-spx.consoledev.net/>
  - Source (Markdown): <https://github.com/psx-spx/psx-spx.github.io>
    (branch `stable`, folder `docs/`)
  - Original single page: <https://problemkaputt.de/psx-spx.htm>
  - Pages fetched and checked line by line in this pass: `kernelbios.md` (BIOS
    function summary, events, SYSCALL/BREAK), `cdromdrive.md` (commands,
    status, error codes), `interrupts.md`, `dmachannels.md`, `timers.md`.
    Pages relied on for the other sections (same site; check them against
    the matrix again when working on those areas):
    `graphicsprocessingunitgpu.md`, `geometrytransformationenginegte.md`,
    `soundprocessingunitspu.md`, `macroblockdecodermdec.md`,
    `controllersandmemorycards.md`, `serialinterfacessio.md`,
    `memorymap.md`, `iomap.md`, `memorycontrol.md`, `expansionportpio.md`.
    For the GPU's CLUT and texture caches, the "GPU Texture Caching",
    GP0(01h) "Clear Cache" and GP1(00h)/(01h) sections of
    `graphicsprocessingunitgpu.md` were read line by line.
    For the CPU exceptions (overflow, address and bus errors, Cause BD/BT,
    TAR, BadVaddr, the DCIC/BPC/BPCM/BDA/BDAM breakpoints and the debug
    vector 80000040h), the COP0 sections of `cpuspecifications.md` and the
    memory map's exception notes in `memorymap.md` were read.
    For the pad enable flag and the kernel functions that games find from
    B(5Bh)'s address, the "BIOS Joypad Functions" and "BIOS Patches"
    sections of `kernelbios.md` were read.
  - The problemkaputt.de edition (extracted from no$psx v2.3) is newer for
    the GPU texel cache. Its pages "GPU Texture Caching"
    (<https://problemkaputt.de/psxspx-gpu-texture-caching.htm>: cache line
    mapping, what empties the cache, when lines load, the new GPU's write
    buffer) and "GPU Memory Transfer Commands"
    (<https://problemkaputt.de/psxspx-gpu-memory-transfer-commands.htm>: the
    VRAM copy commands empty the texel cache, the fill does not) were read
    line by line; the texel cache in `runtime/gpu.c` follows them. The CLUT
    cache's two lines (entries 0-Fh and 10h-FFh) in `runtime/gpu.c:clut_use`
    follow "GPU Texture Caching" too, and its load time (1 CPU clock per
    entry) the "Cache Misses" part of "GPU Rendering Timings"
    (<https://problemkaputt.de/psxspx-gpu-rendering-timings.htm>), read for
    that part only.
  - **Licence:** none stated. The GitHub repository has no licence file. Its
    README says that no copyright or licence was obtained from the original
    author, and that the edition is republished under a fair-use /
    derivative-work rationale.
  - **Provenance caveat:** the same README states that psx-spx "isn't a clean
    room reverse engineering project". It says parts of it were copied or
    summarised from confidential Sony code and documentation, and that work
    derived from it "shouldn't be considered clean". For this reason `docs/LEGAL.md` does
    not describe PCX as a clean-room implementation. The project relies on
    psx-spx as published documentation of interfaces and behaviour, not as a
    clean-room specification.

## Test programs

- **ps1-tests** (JaCzekanski and contributors), MIT licence:
  <https://github.com/JaCzekanski/ps1-tests>. Test programs with results
  recorded on a real console. They are run inside PCX by
  `tools/ps1tests.py`, and the results are in `docs/hardware-tests.md`. No
  file of the suite is in this repository. The source of gpu/clut-cache was
  read to learn what each of its rows draws (the CLUT cache rules in
  `runtime/gpu.c` come from its console image). The sources of gpu/bandwidth and
  gpu/benchmark were read to learn what they draw and how they time it:
  the GPU drawing-time model in `runtime/gpu.c` is fitted to gpu/bandwidth's
  console log and checked against gpu/benchmark's console screenshot (100
  flat triangles, 10.52 ms). psx-spx gives no drawing rates ("GPU polygon
  rendering time is unknown", `dmachannels.md`).

## Data tables taken from public documentation

These numeric tables in `runtime/` are hardware constants written from the
tables published in psx-spx; they are not code:

- SPU 4-point Gaussian interpolation table (512 entries), `runtime/spu.c`.
- XA ADPCM zigzag resampling tables (29 taps), `runtime/cdrom.c`.

## Public hardware test results

- **ps1-tests** (Jakub Czekański): test programs with recorded results from real
  hardware, for the GPU, GTE, SPU, DMA, timers, CD-ROM and CPU.
  <https://github.com/JaCzekanski/ps1-tests>. Licence: MIT.
  This suite is listed as the reference for checking behaviour. This
  coverage pass did not run it against PCX.

## PlayStation 2 (Emotion Engine, runtime/ps2/)

- **ps2tek** (psi-rockin): <https://psi-rockin.github.io/ps2tek/>. The EE memory
  map (RAM, scratchpad, uncached and accelerated views, the I/O window), the
  COP0 register list, and the list of COP1 and MMI instructions, including the
  FPU's deviations from IEEE 754 (no NaN, Inf or denormals, round toward zero).
- **MIPS III/IV instruction set manuals** (public) for the integer set, branch
  likely, delay slots, LWL/LWR and friends, and the R5900 additions (three-operand
  MULT/MULTU, MULT1/DIV1/MADD, the 128-bit LQ/SQ, MMI, MTSA/MFSA).
- **ps2sdk** (ps2dev, AFL/BSD): only the public headers' facts, namely the EE
  kernel syscall numbers, the thread and semaphore structures
  (`ee_thread_t`, `ee_thread_status_t`, `ee_sema_t`), thread status and wait-type
  values. No ps2sdk source was copied. What the kernel's timer 3 handler slot
  (SetSyscall 0x12C) and syscall 8 do was read from ps2sdk's alarm patch
  (`ee/kernel/src/alarm.c`, `srcfile/src/alarm.c` and `dispatch.s`,
  `eenull/src/eenull.s`): the patch replaces the INTC 12 handler and calls
  each alarm's callback in user mode through a dispatcher that ends with
  syscall -8. The patch, built from those sources and taken from the
  installed `libkernel.a`, was run inside PCX as the check; nothing of it is
  in this repository.
- **ps2autotests** (unknownbrackets and contributors), ISC licence:
  <https://github.com/unknownbrackets/ps2autotests>. Test programs and results
  recorded on a real PlayStation 2. They run inside PCX through
  `tools/ps2tests.py`; no file of the suite is in this repository. Their
  `.expected` files were used to settle details the documents leave open: the
  FPU flag bits and writable FCR31 mask, the rounding of division and square
  root, the delayed visibility of the FPU condition bit to `bc1t`/`bc1f`, the
  branch-in-delay-slot behaviour, the layout of HI/LO after PMADDH, PHMADH and
  PHMSBH, SA as a byte count, and the performance counters (COP0 register 25).
  The test ELFs are linked against the ps2sdk C library; running them showed
  what its console output does (a SIF RPC to the IOP's FILEIO server), and
  `runtime/ps2/ee_sif.c` answers those calls itself. The program binaries were
  only run, not disassembled or copied.
  DMAC and timers (e_dmac.c, e_timer.c): ps2tek's DMAC and Timers pages
  gave the register layouts, D_STAT write semantics, tag IDs, CPCOND formula,
  timer modes and the NTSC and PAL line lengths. The recorded results of
  dma/dmac, dma/spr and kernel/ee/interrupt/dmac_order settled what the
  page leaves open: SADR masking, MADR bit 31 on the scratchpad channels,
  interleave skipping on the memory side (and the 8-bit SQWC fields), TADR
  after an END tag, CPCOND values and DMAC handler dispatch. The ps2sdk
  headers gave the DMAC syscall numbers.
- **GIF, GS privileged registers, PCRTC** (runtime/ps2/gif.c, gs_priv.c,
  pcrtc.c): ps2tek's GIF section (register map, GIFtag, the PACKED, REGLIST and
  IMAGE formats, PATH3 masking) and its register list and SetGsCrt/GsPutIMR
  notes; the ps2sdk headers (`gif_registers.h`, `gs_privileged.h`,
  `gs_registers.h`, AFL 2.0) for register numbers and bit layouts, and the
  PCRTC merge formula and PMODE/SMODE2 field meanings as published with the
  ps2sdk. The ps2autotests gs/signal and gs/label results settled the SIGNAL and
  LABEL behaviour. The CSR revision and ID values are not from a verified source.
  Where a television's picture lies in the signal: the defaults of ps2sdk's own
  libraries (ee/libgs `GsSetDefaultDisplayEnv`, ee/graph `graph_mode.c`, AFL 2.0;
  positions and sizes only, no code) and the values the two test discs set. Which
  field is the lower one: what the two test discs draw for each value of CSR.FIELD.
- **VIF0, VIF1 and GIF PATH1/PATH2** (runtime/ps2/vif.c, gif.c): ps2tek's VIF
  section (registers, VIFcode list, UNPACK formats, write cycles, masks,
  modes, double buffering) and GIF section (path priorities, GIF_STAT); the
  ps2sdk header `vif_registers.h` (AFL 2.0) for the register numbers. The
  recorded ps2autotests dma/vif results settled what the page leaves open:
  the i-bit stall and STAT values, MARK with the i bit, V2/V3 component
  fill, mode 3, column masks reading no data, filling and skipping writes,
  NUM for a count of 0. No emulator code was used.
  The test programs in `tools/ps2test/` are original code (MIT), built with
  the ps2dev toolchain (ps2sdk, AFL 2.0); the built ELFs are not committed.
- **VU elementary functions** (the EFU, runtime/ps2/vu.c): ps2tek gives only
  the latencies. The arithmetic is read from the results ps2autotests recorded
  on a console (vu/lower/efu, with cpu/ee_fpu/muldiv for the multiplier's
  fault): candidate models were run against the rows by search programs, and
  what fits is used. ESIN's form, sum order, guard bit and coefficients come out
  of that search; the vuESIN test program (F0bes,
  <https://github.com/F0bes/vuESIN>) lists ESIN results recorded on a console
  from -5 to 4.5, which settled between coefficient sets the rows left open.
  The rules for the divide and root unit are fitted to the same rows.
  EEXP's coefficients are fitted to its rows.
  EATAN's coefficients are fitted to its rows, starting from a minimax fit of
  the arc tangent computed for this purpose.
  No manufacturer document and no emulator code was used; what is fitted or
  assumed is marked in docs/ps2-hardware.md.
- No Sony BIOS, SDK, documentation or leaked material, and no code from
  PCSX2 or any other emulator, was used.

## Not used

The following were **not** used, consulted or referenced, for these documents
or for any status shown in them:

- Sony SDKs, including Psy-Q / PsyQ libraries, headers, sample code and
  manuals, and the "Net Yaroze" materials. This also covers copies that
  third parties host, such as the archive linked from the psx-spx README.
- Any BIOS ROM image, BIOS disassembly or decompilation.
- Leaked or confidential Sony documents.
- Source code of other emulators or replacement BIOSes.

## Statement for this work

The coverage matrix and this file were written from the public pages listed
above and from reading PCX's own source in `runtime/`. No Sony SDK code,
library, header or document was used, and no BIOS code, image or disassembly
was used. Each entry in the matrix gives the behaviour of a function or
register as documented publicly, plus where PCX implements it.

Places where the existing runtime code uses names or knowledge that seem to
come from somewhere other than psx-spx are listed for review in the
"Provenance notes" below. They were left unchanged. This pass edited no code.

## Provenance notes (for review)

- `runtime/bios.c`, comment in `bios_vblank_pads`: "as in PsyQ's PAD* masks"
  and "libapi's PadRead inverts it". These refer to the names and behaviour of
  SDK libraries. Either confirm that this knowledge came from observing game
  code, and reword the comment, or rewrite it from the psx-spx controller
  documentation.
- `runtime/bios.c`: several function names differ from psx-spx's names
  (`OutdatedPadInitAndStart`/`OutdatedPadGetButtons` for B(15h)/B(16h),
  `SetCustomExitFromException` for B(19h) HookEntryInt, `OpenThread`/
  `ChangeThread` for OpenTh/ChangeTh, `SetMemSize`, `_card_async_load_directory`).
  These names match conventions used in other emulator projects rather than
  psx-spx or the SDK. They do not show that any code was copied, but the
  record of where they came from should be kept, or the psx-spx names used.
- `tools/recompile.py`: the comment "Psy-Q layout is .rdata .text .data"
  describes executables built with the SDK. It is an observation of game
  binaries, not SDK material, but it can be worded without naming the SDK.

No code was found that looks transcribed from SDK source. The algorithms
(GTE divide table, ADPCM filters, reverb, dither table, MDEC zigzag, card
filesystem, event status values) match the formulas and tables published in
psx-spx.

### PS2 GS local memory and rasteriser (`gs_mem.c`, `gs_draw.c`, `tools/gs_selftest.c`)

- **ps2tek** (psi-rockin), GS section: register layouts and bit fields, pixel
  storage format codes, TRXDIR/TRXPOS semantics, test, alpha and blend rules.
  Its page, block and column layouts are drawn as pictures; the block and
  column orderings in `gs_mem.c` come from the publicly documented tables as
  known from public PS2 development notes, and are checked only for
  consistency (every format round-trips and addresses never alias), not
  against recorded hardware output. No emulator source (GPL or otherwise)
  was read or copied.
- **ps2sdk / gsKit headers** (ps2dev): register numbers and PSM values only.
- **gsKit** (ps2dev, AFL 2.0, `gsTexture.c`, `gsTexManager.c`,
  `gsToolkit.c`; <https://github.com/ps2dev/gsKit>) and **librw** (aap, MIT,
  `ps2raster.cpp`; <https://github.com/aap/librw>), libraries that run on the
  console: palettes are uploaded to CBP as 8x2 pixels for a 4-bit texture and
  16x16 for an 8-bit one, with 32-bit and 16-bit palettes alike, and only the
  8-bit ones have entries 8-15 and 16-23 of each 32 exchanged. Facts only, no
  code.
- For CSA, read but not settled: the MIT tools **noclip.website** (`GS.ts`,
  <https://github.com/magcius/noclip.website>) and **PDTools**
  (`TextureSetPS2Base.cs`, `GSStructs.cs`,
  <https://github.com/Nenkai/PDTools>), which find a 4-bit texture's palette
  CSA * 16 entries into the 16 pixel wide picture at CBP. A PDTools comment
  says a load goes to the CSA position of the CLUT buffer; neither says from
  where in local memory the console then reads.
- **themaister, "PlayStation 2 GS emulation - the final frontier of Vulkan
  compute emulation"** (2024,
  <https://themaister.net/blog/2024/07/03/playstation-2-gs-emulation-the-final-frontier-of-vulkan-compute-emulation/>):
  pixel centres on integer coordinates, top-left triangle rule, texel centres
  at +0.5, points snap to the nearest pixel; the CLUT is 1 KiB, one 256-entry
  32-bit palette or 32 of 16 entries at 16 bits. Facts only, no code.
- **PCSX2 GS discussion #5604, "TEX1 MTBA Info"**
  (<https://github.com/PCSX2/pcsx2/discussions/5604>): where MTBA puts mip
  levels 1-3 (packed after level 0, the texture taken as square at its width,
  TBW as (1 << TW) / 64), from test programs; with worked addresses. Facts
  only, no code.
- **jbit.net, "Pixel-Perfect Sprites on the PS2"**
  (<https://jbit.net/Pixel_Perfect_Sprites_on_the_PS2/>): pixel centre at .0,
  texel centre at .5, sprites leave out the right column and bottom row
  (measured coverage of 31x31 and 32x32 sprites).

### PS2 disc image, CDVD drive and boot (`ps2_disc.c`, `cdvd.c`, `ps2_core.c`, `ee_kernel.c`)

- **ECMA-119 / ISO 9660**: volume descriptors, directory records, the
  `;1` version suffix. Raw CD sector layout (sync, header, mode 2 subheader,
  user data, EDC/ECC) from the public CD-ROM format description.
- **ps2tek** (psi-rockin), CDVD section: register map, N and S command lists,
  interrupt reasons, drive status values, the DVD sector format. Unverified
  parts are marked in `docs/ps2-hardware.md`.
- **ps2sdk / libcdvd headers** (ps2dev): the register offsets, command
  numbers, disc-type and drive-status values, error codes, and the EE kernel
  syscall numbers (SetSyscall, Get/SetOsdConfigParam, ExecPS2,
  LoadExecPS2, SetAlarm, Deci2Call, the TLB, cache and GetCop0 calls) from
  `ee/include/syscallnr.h` and the prototypes in `kernel.h`, with the
  `osd_config` bit fields (japLanguage: 0 Japanese, 1 non-Japanese). The
  ps2sdk libgraph source (`graph_mode.c`, `graph_get_region`) shows how a
  program tells the console's region: ROMVER's fifth character 'E' is PAL,
  anything else NTSC. The letters J (Japan) and A (North America) are from
  the ConsoleMods wiki's PS2 region table.
- **SPU2** (R6, `runtime/ps2/spu2.c`): the SPU2 register layout (voice
  parameter, core, voice-address, effect-address and volume registers, ENDX,
  STATX, the IRQ info register at 0x7C2 and the ADMAS register) from the
  public ps2sdk headers `iop/sound/libsd/include/spu2regs.h`,
  `common/include/spu2_mmio_hwport.h` and `common/include/libsd-common.h`
  (ADSR macros, core attribute bits, transfer modes); how a library uses the
  registers (initialisation, DMA and AutoDMA block transfers, interrupt
  acknowledge, effect modes) from the ps2sdk `libsd` sources (`freesd.c`,
  `block.c`, `voice.c`, `effect.c`); AutoDMA, the MEMIN buffer layout and the
  SPU2 interrupt number from ps2tek (psi-rockin.github.io/ps2tek). The ADPCM
  filters, ADSR, volume sweep, Gaussian table, noise generator and reverb
  network are the public PS1 SPU documentation. The MMIX bit assignment and
  the reverb register mapping are inferred (see docs/ps2-hardware.md). No
  emulator source was read or copied.
- No emulator source (GPL or otherwise) was read or copied.

### PS2 IOP, SIF and the IOP's ROM modules (`iop*.c`, `ee_sif.c`)

- **ps2tek** (psi-rockin), IOP and SIF sections: the IOP memory map, interrupt
  sources, DMA channel numbers and register layout, the root counters, the SIF
  registers and the DMA tag formats. The one inferred item (the DICR2 slot per
  channel) is marked in `docs/ps2-hardware.md`.
- **ps2sdk headers** (ps2dev, public): the IOP library function numbers
  (loadcore, sysmem, intrman, dmacman, thbase, thsemap, thevent, thmsgbx,
  thfpool, sifman, sifcmd, ioman, timrman, vblank, sysclib, heaplib, stdio),
  error codes, the IRX import/export table layouts (`irx.h`), the SIF command and
  RPC packet and structure layouts (`sifcmd-common.h`, `sifrpc-common.h`),
  the SIF register names and flag bits, and the FILEIO function numbers.
  The layouts of the LOADFILE and IOP heap RPC arguments, the ROMDIR file
  format of an IOPRP image and the EE's SIF command data were taken from
  how real programs and modules use them (disassembly of programs and modules
  run only inside PCX), not from emulator source.
- **The IRX file format**: ELF type 0xFF80, the .iopmod section, SHT_REL
  relocations, as publicly documented.
- No emulator source (GPL or otherwise) was read or copied.

### PS2 memory cards (`memcard.c`)

- **ps2tek** (memory card command list: probe, page set, read, write, erase, specs, terminator, the F-series auth names; packet lengths) and the public **ps2sdk** MCMAN/SECRMAN headers and library descriptions (page and block sizes, the SECRMAN export names). The raw image layout (512 + 16 bytes a page, 8,650,752 bytes) and the 3-byte-per-128-byte Hamming ECC follow the public memory card file-system and tool descriptions. SECRMAN's card authentication is replaced by HLE that reports success; no key or MagicGate material is used. No emulator source was read or copied.

### PS2 SIO2 and controllers (`sio2.c`)

- **ps2tek** (SIO2 registers, controller protocol) and the public **ps2sdk** pad headers and library sources (command numbers, pad id bytes, button order). The RECV1 values and the pad answers to the config commands follow the PS1 DualShock behaviour already in `sio.c`. No emulator source was read or copied.

### PS2 IPU (`ipu.c`, `ipu_vlc.c`, `ipu_dct.c`)

- **ps2tek** (psi-rockin.github.io/ps2tek, public): the IPU register layout (IPU_CMD, IPU_CTRL, IPU_BP, IPU_TOP and their bit fields), the command codes (BCLR, IDEC, BDEC, VDEC, FDEC, SETIQ, SETVQ, CSC, PACK, SETTH) and their option bits, the FIFO addresses and the DMA channels 3 and 4.
- **ISO/IEC 13818-2 (MPEG-2 video) and ISO/IEC 11172-2 (MPEG-1 video)**: the syntax of slices and macroblocks, the variable length code tables B-1, B-2, B-3, B-4, B-9, B-10, B-11, B-12, B-13, B-14, B-15 and B-16 (the code values were read from the MPEG Software Simulation Group's published reference encoder tables, the standard's data reproduced as numbers, and checked by decoding encoder output; no program code was copied), the zigzag and alternate scans, the default quantiser matrices, the non-linear quantiser scale table, inverse quantisation (with the MPEG-2 mismatch control and the MPEG-1 oddification), the DC predictor and precision rules, and the IDCT definition (verified against a double-precision evaluation of it).
- **ITU-R BT.601**: the YCbCr to RGB coefficients (rounded to 7 bits).
- The dither matrix, the alpha thresholds rule, the RGB16 and PACK output details and the busy times are marked approximate in `docs/ps2-hardware.md`.
- Verification used FFmpeg only as an external encoder and decoder program run on generated test pictures; none of its source was read or used. No emulator source (GPL or otherwise) was read or copied.

- **ps2sdk MCMAN source** (ps2dev, AFL 2.0; `iop/memorycard/mcman/src/mcsio2.c`): read as a public description of the card probe
  sequence (commands 11h, F3h, 28h, 27h, 52h, which reply bytes MCMAN checks, and the bits of the SIO2 status word it tests).
  No code was copied.
