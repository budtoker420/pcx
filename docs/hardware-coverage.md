# PCX hardware and BIOS coverage

This matrix compares the original PlayStation hardware and kernel, as described
in public documentation (see [SOURCES.md](SOURCES.md)), with what the runtime
implements. Status was found by reading the dispatch code, not by guessing:

- **implemented**: the documented behaviour is there, perhaps with timing
  simplified.
- **partial**: present, but part of the documented behaviour is missing,
  stubbed or approximated.
- **missing**: not handled. For BIOS calls this usually means
  `bios_call()` ends in `fatal("unimplemented BIOS call")`.

Paths are relative to the repository root. `bios.c:bios_call` looks up the
function in the A, B or C table in kernel RAM, as the console does, and runs
the game's function if the game has replaced the entry. Otherwise
`bios.c:bios_hle` is the main switch, `bios.c:bios_libc` holds the A0 C
library and `bios.c:bios_more` holds the less common calls. A call that none
of the three switches handles is fatal.

Snapshot: written against the runtime as of December 2026.

---

## 1. BIOS / kernel

### 1.1 A0 functions (`call 0xA0`, function number in r9)

| Fn | Spec summary | Status | Where |
|---|---|---|---|
| A(00h)-A(09h) | open, lseek, read, write, close, ioctl, exit, isatty, getc, putc: the B(32h)-B(3Bh) functions (the table entries hold their addresses, as after C(1Ch) AdjustA0Table) | as B(32h)-B(3Bh) | bios.c:bios_hle |
| A(0Ah) | todigit(char) | implemented (0-9, 10-35 for letters, 9999999 (98967Fh) for other 7-bit characters; 80h-FFh is garbage on the BIOS, 9999999 here) | bios.c:bios_more |
| A(0Bh) | atof (uses COP1: the BIOS locks up in A(40h)) | left alone, fatal stop ("unimplemented BIOS call"; the console locks up) | bios.c:bios_hle |
| A(0Ch)/A(0Dh) | strtoul / strtol(src,src_end,base) | implemented (written as the BIOS: blanks 09h-0Dh and 20h skipped, "-" only for strtol, no "+", base 2-36 else 10, the prefixes "0b" "0x" "o" override any base, no overflow check, [src_end] = the address after the last character used, null src: 0 and [src_end] left alone) | bios.c:bios_strtol |
| A(0Eh)/A(0Fh) | abs / labs | implemented | bios.c:bios_libc |
| A(10h)/A(11h) | atoi / atol | implemented (as strtol base 10 with the prefixes, and a leading "0" is an octal prefix, as the BIOS: "010" is 8, "09" is 0) | bios.c:bios_strtol |
| A(12h) | atob(src,dst) | implemented (strtol base 10, the value to [dst], returns the end address) | bios.c:bios_libc |
| A(13h) | SaveState/setjmp(buf): saves ra,sp,fp,s0-s7,gp (30h bytes, psx-spx layout), returns 0 | implemented | bios.c:bios_hle |
| A(14h) | RestoreState/longjmp(buf,val) | implemented (r16-r23, gp, sp, fp, ra restored, val returned as is, 0 stays 0; interpreted code continues at the restored ra) | bios.c:bios_hle, cpu.c:interp_run |
| A(15h)-A(1Fh) | strcat, strncat, strcmp, strncmp, strcpy, strncpy, strlen, index, rindex, strchr, strrchr | implemented (a null pointer is refused as on the BIOS: strcat, strcpy and index family return 0, strlen 0, strcmp 0/-1/+1; strcmp compares sign-expanded bytes; strncpy pads with 00h and does not terminate; index of char 00h is the string end) | bios.c:bios_libc |
| A(20h)-A(23h) | strpbrk, strspn, strcspn, strtok | implemented (strtok as the BIOS: the first call copies the string, up to FFh characters, to a buffer in kernel RAM and cuts that copy; a leading separator gives an empty first fragment; the following separators are skipped only when the list is one character, the BIOS bug) | bios.c:bios_more, bios_libc |
| A(24h) | strstr (bugged in the BIOS) | implemented (correct, not bug-compatible) | bios.c:bios_more |
| A(25h)/A(26h) | toupper / tolower | implemented (the argument is ANDed with FFh; 80h-FFh unchanged, the BIOS adjusts some of them at random) | bios.c:bios_libc |
| A(27h)/A(28h) | bcopy(src,dst,n) / bzero(p,n) | implemented (bcopy is memcpy with the arguments swapped: refuses src 0 and n > 7FFFFFFFh, returns src (it returned dst); bzero is memset 0: returns p, or 0 for n = 0 or a refused fill) | bios.c:bios_libc |
| A(29h)/A(2Dh) | bcmp / memcmp | implemented, bug included (psx-spx: the result is the difference of the bytes after the first mismatch, so 0 can mean a mismatch; null pointers return 0; bytes compared unsigned, psx-spx does not say) | bios.c:bios_libc |
| A(2Ah)-A(2Ch) | memcpy, memset, memmove | implemented (refuse dst 0 and n > 7FFFFFFFh; memcpy and memmove return dst; memset returns dst, or 0 for n = 0 or a refused fill (it returned dst); memmove bug as psx-spx: backwards, n+1 bytes, only when src < dst and the blocks do not overlap, otherwise forwards, so an overlapping move to a higher address smears) | bios.c:bios_libc |
| A(2Eh) | memchr | implemented (refuses src 0 and n > 7FFFFFFFh: returns 0) | bios.c:bios_libc |
| A(2Fh)/A(30h) | rand (LCG 41C64E6Dh, +3039h) / srand | implemented | bios.c:bios_libc |
| A(31h) | qsort(base,n,size,cmp) | partial (stable insertion sort, any element size; the BIOS's quicksort order for elements that compare equal may differ) | bios.c:bios_more |
| A(32h) | strtod (uses COP1: the BIOS locks up in A(40h)) | left alone, fatal stop (as A(0Bh)) | bios.c:bios_hle |
| A(33h)/A(34h) | malloc / free on the InitHeap area | implemented (header words in guest RAM in the BIOS layout, first fit joining free neighbours; the BIOS starts searching near the latest block ("middle fit"), so a block's address can differ) | bios.c:heap_alloc/heap_free |
| A(35h) | lsearch(key,base,n,size,cmp) | implemented | bios.c:bios_more |
| A(36h) | bsearch | implemented | bios.c:bios_more |
| A(37h)/A(38h) | calloc / realloc | implemented (realloc(0,n) is malloc, realloc(p,0) frees and returns 0 (garbage on the BIOS), else copies the smaller of the two sizes) | bios.c:bios_libc |
| A(39h) | InitHeap(addr,size) | implemented | bios.c:bios_hle |
| A(3Ah) | _exit | implemented (fatal) | bios.c:bios_more |
| A(3Bh)-A(3Eh) | getchar, putchar, gets, puts: the B(3Ch)-B(3Fh) functions | partial (output goes to the log, no input; puts(0) prints "<NULL>"; no tab expansion) | bios.c:bios_hle |
| A(3Fh) | printf | partial (%s %d %i %c %u %x %X %o %p only) | bios.c:tty_printf |
| A(40h) | SystemErrorUnresolvedException | implemented (fatal: the BIOS hangs; a game's replacement in the table runs instead, for a direct call and for an unhandled exception) | bios.c:bios_more, bios_call, cpu.c:raise_exc |
| A(41h) | LoadTest(file,hdr) | implemented (`cdrom:` files; returns pc0) | bios.c:exe_load |
| A(42h) | Load(file,hdr) | implemented (header + text from the disc's ISO 9660 tree; drops stale compiled code) | bios.c:exe_load |
| A(43h) | Exec(hdr,p1,p2) | implemented (memfill, stack, gp; saves/restores sp,fp,gp,ra,s0; returns 1) | bios.c:exe_exec |
| A(44h) | FlushCache | implemented (re-verifies overlays and empties the instruction cache model; takes no time) | bios.c:bios_hle -> cpu.c:overlay_flush |
| A(45h) | init_a0_b0_c0_vectors | implemented (writes the four-opcode vectors at A0h, B0h and C0h; calls to those addresses are taken by address, so the words are only there for a game that reads them) | bios.c:bios_more |
| A(46h)/A(47h) | GPU_dw / gpu_send_dma (CPU->VRAM rectangle) | implemented (synchronous; an odd-sized rectangle sends its last halfword, which the BIOS leaves out; returns src+N*4 and 1F801810h) | bios.c:bios_more |
| A(48h) | SendGP1Command | implemented | bios.c:bios_more |
| A(49h) | GPU_cw (GP0 word) | implemented | bios.c:bios_hle |
| A(4Ah) | GPU_cwp(src,n) | implemented | bios.c:bios_more |
| A(4Bh) | send_gpu_linked_list | implemented (synchronous) | bios.c:bios_more |
| A(4Ch) | gpu_abort_dma | implemented (D2_CHCR = 401h, GP1(04h), GP1(02h), GP1(01h); returns 1F801814h) | bios.c:bios_more |
| A(4Dh) | GetGPUStatus | implemented | bios.c:bios_more |
| A(4Eh) | gpu_sync | partial (returns at once) | bios.c:bios_more |
| A(4Fh)/A(50h)/A(53h) | SystemError | implemented (logged once, returns 0) | bios.c:bios_dummy |
| A(51h) | LoadExec(file,sp,off) | implemented (on a load failure or return, the boot executable runs again) | bios.c:load_exec |
| A(52h) | GetSysSp | implemented (fixed 801FFFF0h) | bios.c:bios_more |
| A(54h)-A(5Ah) | _96_init, _bu_init, _96_remove, return 0 x4 | implemented (_96_init resets the BIOS CD driver, see A(78h); _96_remove does nothing, as its SysDeqIntRP bug leaves the handler in place; the others are stubs, like the hardware) | bios.c:bios_cd, bios_more |
| A(5Bh) | dev_tty_init | implemented (returns 0) | bios.c:bios_more |
| A(5Ch)-A(5Eh) | dev_tty_open / in_out / ioctl (take a FCB) | implemented for the dummy TTY (open and ioctl return 0; in_out cmd 2 writes [fcb+8], [fcb+0Ch] bytes to the log; the `tty:` device itself works through open/read/write, see B(32h)) | bios.c:bios_more |
| A(5Fh)-A(64h) | dev_cd_open/read/close/firstfile/nextfile/chdir | partial (open, read, close, chdir work on the FCB fields (mode, position [10h], error [18h], size [20h], first sector [24h]); the return values are a guess (1 ok, 0 error); firstfile and nextfile return 0 at once: `cdrom:` has no directory listing, B(42h) does not search it either) | bios.c:bios_more |
| A(65h)-A(6Eh) | dev_card_open/read/write/close/firstfile/nextfile/erase/undelete/format/rename | partial (return 0, as a failed call, logged once; the card files are reached through B(32h)-B(46h), which do not go through an FCB here) | bios.c:bios_dummy |
| A(6Fh) | card_clear_error(fcb) | implemented ([fcb+18h] = 0) | bios.c:bios_more |
| A(70h)-A(72h) | _bu_init, _96_init, _96_remove | implemented (as A(55h), A(54h), A(56h)) | bios.c:bios_cd, bios_hle |
| A(73h)-A(77h) | return 0 | implemented (logged once) | bios.c:bios_dummy |
| A(78h) | CdAsyncSeekL(src): Setloc (3 BCD bytes at src) and SeekL; 1 = started, 0 = failed | implemented (commands go to the CD-ROM controller through its registers; the BIOS CD handler goes on from the CD interrupts; event F0000003h,20h on INT2, 8000h on INT5; 0 while another request runs) | bios.c:bios_cd, cd_irq |
| A(79h)-A(7Bh), A(7Dh), A(7Fh)-A(80h), A(82h)-A(8Fh) | return 0 | implemented (logged once) | bios.c:bios_dummy |
| A(7Ch) | CdAsyncGetStatus(dst): Getstat, status byte to [dst] | implemented (event 20h on INT3, 8000h on INT5) | bios.c:bios_cd, cd_int |
| A(7Eh) | CdAsyncReadSector(count,dst,mode): Setmode(mode bits 0-7), ReadN (bit 8 = 0) or ReadS; sectors of 918h (bit 4), 924h (bit 5) or 800h bytes | implemented (each INT1's sector is taken from the data FIFO to dst; after the last one the drive is paused and events 10h and 20h are delivered; INT4 gives 80h, INT5 8000h. The data moves at the INT1, not by DMA3, so no DMA interrupt) | bios.c:bios_cd, cd_int |
| A(81h) | CdAsyncSetMode(mode): Setmode only | implemented (event 20h on INT3) | bios.c:bios_cd |
| A(90h)-A(93h) | CdromIoIrqFunc1, CdromDmaIrqFunc1, CdromIoIrqFunc2, CdromDmaIrqFunc2 | partial (return 0: the BIOS CD interrupt handlers are native, see A(78h)) | bios.c:bios_more |
| A(94h) | CdromGetInt5errCode(dst1,dst2): status and error code of the latest INT5 (not reset by later successes) | implemented | bios.c:bios_cd |
| A(95h) | CdInitSubFunc | implemented (as _96_init) | bios.c:bios_cd |
| A(96h)-A(99h) | AddCDROMDevice, AddMemCardDevice, AddDuartTtyDevice, AddDummyTtyDevice | partial (return 0: the cdrom, bu and dummy tty devices are always installed, in the DCB table at 150h) | bios.c:bios_more |
| A(9Ah)/A(9Bh) | SystemError | implemented (logged once, returns 0) | bios.c:bios_dummy |
| A(9Ch) | SetConf(EvCB,TCB,stacktop) | partial (the values are kept for GetConf; nothing is reallocated or reset) | bios.c:bios_more |
| A(9Dh) | GetConf | implemented (10h EvCB, 4 TCB, 801FFF00h, or the SetConf values) | bios.c:bios_more |
| A(9Eh) | SetCdromIrqAutoAbort(type,flag) | partial (ignored, logged once) | bios.c:bios_more |
| A(9Fh) | SetMemSize(MB) | partial (the size is kept at [60h], which GetSystemInfo(5) reads (2 at boot); the RAM mirroring is not changed) | bios.c:bios_more |
| A(A0h) | WarmBoot | implemented (runs the boot executable again as LoadExec does, without reloading SYSTEM.CNF) | bios.c:bios_more, load_exec |
| A(A1h) | SystemError(type,code) | implemented (logged once, returns 0) | bios.c:bios_dummy |
| A(A2h)/A(A3h) | EnqueueCdIntr / DequeueCdIntr | partial (no BIOS CD handler installed) | bios.c:bios_more |
| A(A4h) | CdGetLbn(filename): first sector of the file, -1 on error | implemented (from the disc's ISO 9660 tree, with or without "cdrom:"; a missing file gives -1, where the BIOS returns garbage) | bios.c:bios_cd, disc_find |
| A(A5h) | CdReadSector(count,sector,buf): mode 80h, waits; count or -1 | implemented (Setmode 80h, Setloc, ReadN through the controller, as A(7Eh); waits, letting time pass; events as A(7Eh)) | bios.c:bios_cd, cd_wait |
| A(A6h) | CdGetStatus: CdAsyncGetStatus and wait; status or -1 | implemented | bios.c:bios_cd |
| A(A7h)-A(AAh), A(AEh) | bu_callback_okay / err_write / err_busy / err_eject / err_prev_write | implemented (deliver F4000001h with spec 4, 8000h, 100h, 2000h, 8000h as the event table gives) | bios.c:bios_more |
| A(ABh) | _card_info(port) | implemented (event shortly after; both slots, timeout if slot 2 is turned off) | bios.c:card_info |
| A(ACh) | _card_load(port) | implemented (same path) | bios.c:bios_hle |
| A(ADh) | _card_auto(flag) | partial (ignored) | bios.c:bios_hle |
| A(AFh) | card_write_test(port) | implemented (as _card_info: event shortly after; there is no card-changed flag to reset) | bios.c:bios_more |
| A(B0h), A(B1h), A(B3h) | return 0 | implemented (logged once) | bios.c:bios_dummy |
| A(B2h) | ioabort_raw(param) | left alone, fatal stop (it restores the BIOS's own boot state, which does not exist here) | bios.c:bios_more |
| A(B4h) | GetSystemInfo(index) | implemented (date 19951204h, flags 3, RAM 2048 KB and the documented halfwords; index 2 points at PCX's own version string, not Sony's) | bios.c:bios_more |
| A(B5h)-A(BFh) | N/A (jump to 0) | left alone, fatal stop ("unimplemented BIOS call"): on the console the jump lands in a copy of the exception handler with no EPC and crashes | bios.c:bios_hle |

### 1.2 B0 functions (`call 0xB0`)

| Fn | Spec summary | Status | Where |
|---|---|---|---|
| B(00h)/B(01h) | alloc/free_kernel_memory | implemented (their own heap at A000D000h, 1000h bytes (the BIOS uses A000E000h; here the exception stack is below EF00h), apart from the program's InitHeap area; C(08h) moves it) | bios.c:bios_more, heap_alloc |
| B(02h) | init_timer(t,reload,flags) | partial (flag mapping approximate) | bios.c:bios_more -> timers.c:timers_write |
| B(03h) | get_timer(t) | implemented | bios.c:bios_more |
| B(04h)/B(05h) | enable/disable_timer_irq | implemented (I_MASK) | bios.c:bios_more |
| B(06h) | restart_timer | implemented | bios.c:bios_more |
| B(07h) | DeliverEvent(class,spec) | implemented | bios.c:deliver_event |
| B(08h) | OpenEvent(class,spec,mode,func), handle F1000000h+n | implemented (32 slots) | bios.c:open_event |
| B(09h) | CloseEvent | implemented | bios.c:bios_hle |
| B(0Ah) | WaitEvent (blocks until ready) | implemented (0 if disabled; blocks, skipping to the next hardware event; returns 0 for callback events and after 10 s instead of hanging) | bios.c:wait_event |
| B(0Bh) | TestEvent | implemented | bios.c:bios_hle |
| B(0Ch)/B(0Dh) | EnableEvent / DisableEvent | implemented | bios.c:bios_hle |
| B(0Eh) | OpenTh(pc,sp,gp), handle FF000000h+n | implemented (8 slots, host fibers) | bios.c:open_thread |
| B(0Fh) | CloseTh | implemented | bios.c:bios_more |
| B(10h) | ChangeTh | implemented (inside an IRQ handler the switch takes effect when the handler returns, as the BIOS returns from the exception into the new current thread; fatal inside a program's own 80000080h handler) | bios.c:change_thread, bios_irq |
| B(11h), B(24h)-B(29h), B(2Ch)-B(31h) | jump to 0 | left alone, fatal stop (as A(B5h)) | bios.c:bios_hle |
| B(12h) | InitPAD2(buf1,siz1,buf2,siz2) | implemented (port 2 = XInput controller 2 when connected, else absent) | bios.c:bios_hle, bios_vblank_pads |
| B(13h)/B(14h) | StartPAD2 / StopPAD2 | implemented | bios.c:bios_hle |
| B(15h) | PAD_init2(type,dest) | implemented | bios.c:bios_hle |
| B(16h) | PAD_dr | implemented | bios.c:bios_more |
| B(17h) | ReturnFromException | implemented (longjmp out of the HLE IRQ) | bios.c:bios_hle |
| B(18h) | ResetEntryInt | implemented (returns the default exit structure: ReturnFromException, exception stack top - 4) | bios.c:bios_hle |
| B(19h) | HookEntryInt(addr) | implemented | bios.c:bios_hle / bios_irq |
| B(1Ah)-B(1Fh), B(21h)-B(23h), B(2Ah)-B(2Bh) | SystemError | implemented (logged once, returns 0) | bios.c:bios_dummy |
| B(20h) | UnDeliverEvent | implemented | bios.c:bios_more |
| B(32h)-B(36h) | open/lseek/read/write/close | partial (`bu00:` and `bu10:`: create, "?" in names, whole 80h-byte sectors at aligned positions; synchronous read/write complete at once; async mode (bit 15) returns 0 and moves the data later, at the BIOS's pace of two frames per sector, then delivers the events (class fd, F4000001h, F0000011h, spec 4); `cdrom:` read only, synchronous, any length, read from the image without the drive; `tty:`/`tty00:`/`tty01:` the dummy TTY: output to the log, reads return 0, ports 2 and up error 06h; error numbers set) | bios.c:file_open/file_rw/file_seek, card_op_done |
| B(37h) | ioctl | partial (returns 0) | bios.c:bios_more |
| B(38h) | exit | implemented (fatal) | bios.c:bios_more |
| B(39h) | isatty | implemented (0: no device has the DUART TTY flag) | bios.c:bios_more |
| B(3Ah)/B(3Bh) | getc / putc | implemented (FileRead / FileWrite of one byte: getc returns the byte sign-expanded or -1, putc the byte count or -1; fd 0 gives -1, fd 1 the log) | bios.c:bios_more |
| B(3Ch)-B(3Fh) | getchar, putchar, gets, puts | partial (log only, no input; puts(0) prints "<NULL>"; no tab expansion) | bios.c:bios_hle |
| B(40h) | cd(name) | implemented (`cdrom:` paths without a leading "\" are looked up there; returns 1) | bios.c:bios_more, disc_find |
| B(41h) | format(dev) | implemented (`bu00:` / `bu10:`) | bios.c:bios_hle |
| B(42h)/B(43h) | firstfile2 / nextfile | implemented (`bu00:` and `bu10:`; "?" and "*"; deleted files in find mode 1) | bios.c:dir_next |
| B(44h) | rename | implemented (same card only; error numbers 02h, 11h, 12h) | bios.c:file_rename |
| B(45h) | erase | implemented | bios.c:file_erase |
| B(46h) | undelete | implemented (while all the file's blocks are still free) | bios.c:file_undelete |
| B(47h)-B(49h) | AddDrv, DelDrv, PrintInstalledDevices | partial (stubs) | bios.c:bios_more |
| B(4Ah)-B(4Ch) | InitCARD2 / StartCARD2 / StopCARD2 | partial (InitCARD2(pad_enable) sets or clears the pad enable flag; the rest are stubs) | bios.c:bios_hle |
| B(4Dh) | _card_info_subfunc | implemented | bios.c:bios_hle |
| B(4Eh)/B(4Fh) | _card_write / _card_read(port,sector,buf) | implemented (both slots; the sector moves when the request completes, with the event, a short time later) | bios.c:bios_hle, card_op_done |
| B(50h) | _new_card | partial (returns 1) | bios.c:bios_hle |
| B(51h)/B(53h) | Krom2RawAdd / Krom2Offset (Kanji font in BIOS ROM) | partial by design (returns -1, "not available": PCX does not ship Sony's font or ROM data, see [LEGAL.md](LEGAL.md)) | bios.c:bios_more |
| B(52h), B(5Ah) | SystemError | implemented (logged once, returns 0) | bios.c:bios_dummy |
| B(54h)/B(55h) | _get_errno / _get_error(fd) | implemented (02h, 09h, 10h, 11h, 12h, 13h, 16h, 18h, 1Ch from the file functions; FFFFFFFFh for an unused handle) | bios.c:bios_more |
| B(56h)/B(57h) | GetC0Table / GetB0Table | implemented (674h / 874h; entries the game writes are followed) | bios.c:bios_hle |
| B(58h) | get_bu_callback_port | implemented (the slot, 0 or 1, of the latest card request) | bios.c:bios_more |
| B(59h) | testdevice(name) | implemented (1 for tty, cdrom and bu with or without a hex port number, else 0 with error 13h; the return value is a guess, psx-spx only says the device function does nothing) | bios.c:bios_more |
| B(5Bh) | ChangeClearPAD(int) | implemented | bios.c:bios_hle |
| B(5Bh)+884h / B(5Bh)+894h | SetPadEnableFlag / ClearPadEnableFlag (no table entry; games find them from B(5Bh)'s address, psx-spx "BIOS Patches") | implemented (calls to these two addresses run the HLE functions; while the flag is clear the pads are not read into the InitPAD2 buffers on VBlank; InitPAD2 sets it) | bios.c:stub_decode, bios_hle |
| B(5Ch)/B(5Dh) | _card_status / _card_wait(slot) | implemented (02h/04h/08h busy while a read, write or info request is queued; then 01h ready or 11h timeout with no card; _card_wait lets time pass until the slot is not busy) | bios.c:bios_hle |
| B(5Eh)-B(FFh) | N/A | left alone, fatal stop (as A(B5h)) | bios.c:bios_hle |

### 1.3 C0 functions (`call 0xC0`)

| Fn | Spec summary | Status | Where |
|---|---|---|---|
| C(00h) | EnqueueTimerAndVblankIrqs(prio) | implemented (built into bios_irq) | bios.c:bios_more |
| C(01h) | EnqueueSyscallHandler(prio) | implemented (syscalls are native) | bios.c:bios_more |
| C(02h)/C(03h) | SysEnqIntRP / SysDeqIntRP(prio,struct) | implemented | bios.c:enq_int/deq_int |
| C(04h)/C(05h) | get_free_EvCB_slot / get_free_TCB_slot | implemented | bios.c:bios_more |
| C(06h) | ExceptionHandler | implemented (from a game's own 80000080h handler: runs the BIOS chain, then leaves the handler; the vector at 80000080h jumps to it directly, so replacing the table entry does not change where exceptions go) | bios.c:bios_hle, cpu.c:run_custom_vector |
| C(07h) | InstallExceptionHandlers | implemented (puts the default vector back at 80000080h and 80000000h, so a game's own handler there is removed) | bios.c:bios_more |
| C(08h) | SysInitMemory(addr,size) | implemented (re-initialises the kernel memory heap of B(00h), not the program's) | bios.c:bios_more |
| C(09h) | SysInitKernelVariables | implemented (does nothing: the console's boot overwrites its first opcode, so it no longer works there either) | bios.c:bios_more |
| C(0Ah) | ChangeClearRCnt(t,flag) | implemented | bios.c:bios_hle |
| C(0Bh) | SystemError | implemented (logged once, returns 0) | bios.c:bios_dummy |
| C(0Ch) | InitDefInt(prio) | partial (stub; the default handler is always last in the chain) | bios.c:bios_more |
| C(0Dh) | SetIrqAutoAck(irq,flag) | implemented (the default handler acknowledges that IRQ after delivering its event) | bios.c:bios_more, bios_irq |
| C(0Eh)-C(11h), C(14h) | return 0 | implemented (logged once) | bios.c:bios_dummy |
| C(1Eh)-C(7Fh) | N/A (jump to 0) | left alone, fatal stop (as A(B5h)) | bios.c:bios_hle |
| C(80h)-C(FFh) | mirror B(00h)-B(7Fh) | implemented | bios.c:bios_hle |
| C(12h)/C(13h) | InstallDevices / FlushStdInOutPut | partial (stubs) | bios.c:bios_more |
| C(15h)-C(19h) | tty_cdevinput, tty_cdevscan, tty_circgetc, tty_circputc, ioabort | partial (the four TTY circular buffer functions return 0: there is no DUART; ioabort prints its two strings and stops with an error, as ioabort_raw, A(B2h)) | bios.c:bios_more |
| C(1Ah)/C(1Dh) | set/get_card_find_mode | implemented (mode 1: firstfile2/nextfile find deleted files) | bios.c:bios_more |
| C(1Bh) | KernelRedirect(ttyflag) | implemented (0 mounts the dummy TTY, 1 stops with an error as the console hangs without a DUART, any other value removes the `tty:` device: opening it gives error 13h) | bios.c:bios_more |
| C(1Ch) | AdjustA0Table | implemented (the table already holds the B function addresses; nothing to do) | bios.c:bios_more |

### 1.4 SYSCALL and BREAK

| Item | Spec summary | Status | Where |
|---|---|---|---|
| SYS(00h) | NoFunction | implemented | cpu.c:do_syscall |
| SYS(01h) | EnterCriticalSection: clear IEc/IM2, return old state | implemented | cpu.c:do_syscall |
| SYS(02h) | ExitCriticalSection | implemented | cpu.c:do_syscall |
| SYS(03h) | ChangeThreadSubFunction(addr) | implemented (TCB address in kernel RAM -> ChangeTh) | cpu.c:do_syscall, bios.c:bios_change_thread_tcb |
| SYS(04h+) | DeliverEvent(F0000010h,4000h) | implemented | cpu.c:do_syscall |
| BREAK | DeliverEvent(F0000010h,1000h) + SystemError; BRK 1C00h/1800h div checks | partial (event delivered and logged; execution continues instead of the SystemError hang) | cpu.c:do_break |

### 1.5 Kernel events, threads, exceptions

| Item | Spec summary | Status | Where |
|---|---|---|---|
| EvCB status values | 0 free, 1000h disabled, 2000h enabled/busy, 4000h ready | implemented | bios.c (`ev[]`) |
| Event modes 1000h / 2000h | callback / mark ready | implemented | bios.c:deliver_event |
| Root counter events F2000000h-F2000003h, spec 2 | timers 0-2 and VBlank | implemented | bios.c:bios_irq |
| Memory card events F0000011h / F4000001h (4, 100h, 2000h, 8000h, 8001h), file events 0000000xh,4 | card I/O completion | partial (4, 100h (no card) and 8000h (bad sector) when the request completes; class fd,4 for file reads/writes. No 2000h or 8001h: the cards are never changed, unformatted or failing here, and a missing or unformatted card file is presented as a formatted card. Games still detect a "new" card: their libraries treat the first good access to a slot as a new card and acknowledge it with the dummy write to sector 3Fh, as a Japanese 3D platformer does) | bios.c:card_op_done, card_events_raise |
| Hardware events F0000001h-F000000Bh, spec 1000h | BIOS default IRQ handler (DefInt, last in the chain) | implemented (for each enabled IRQ still pending after the other handlers, unless one ended the chain with ReturnFromException; IRQ5 and IRQ6 both F0000006h, IRQ8 F000000Bh, IRQ9 F0000009h, IRQ10 F000000Ah; acknowledged only with SetIrqAutoAck. Events such as F0000009h,20h that games wait on come from their own libraries) | bios.c:bios_irq |
| CD events F0000003h (10h,20h,40h,80h,8000h) | BIOS CD driver | implemented for the BIOS CD functions (20h complete, 10h all sectors read, 80h end of disc, 8000h error; 40h is delivered only by functions the BIOS does not use). The handler takes the CD interrupt only while a BIOS CD request runs, where the console's handler sees every CD interrupt; programs that drive the controller themselves are not affected | bios.c:cd_irq, cd_int |
| Exception event F0000010h | BRK / bad syscall / overflow | implemented (BRK 1000h, SYS(04h+) 4000h; 1000h for an unresolved exception (Ov, AdEL/AdES, IBE/DBE, RI) before PCX stops) | cpu.c:do_syscall, do_break, raise_exc |
| EvCB/TCB arrays in kernel RAM (table of tables at 100h) | games can read TCBs directly | implemented (PCB, TCB and EvCB copied to kernel RAM on every change; writes by the game are not read back. The ExCB entries (4 x 8 bytes, the first element of each interrupt priority chain) are kept only in kernel RAM, so the chains are the ones a game sees and edits there) | bios.c:ev_store, tcb_store, bios_irq |
| Interrupt chain (4 priorities) with verifier/handler pairs | SysEnqIntRP structures | implemented (the chains start in the ExCB array in kernel RAM, so an element a library links in there itself, without SysEnqIntRP, is called too; a Japanese 3D platformer's memory card driver adds its handler this way, and without it the game waited forever at "memory card access in progress") | bios.c:bios_irq, enq_int, deq_int |
| Auto-acknowledge of VBlank/timer IRQs (ChangeClearPAD/RCnt) | | implemented | bios.c:bios_irq |
| Exception vector 80000080h, games patching it | custom low-level handler | implemented for IRQs (the default vector jumps straight to the C(06h) handler, as on the console; a changed vector runs in the interpreter; C(06h) passes on to the BIOS chain; syscalls stay native) | cpu.c:exception_irq |
| COP0 EPC/Cause/BadVaddr/TAR on exceptions | EPC = the instruction, or the branch with Cause.BD in a delay slot; BT and TAR (cop0r6) for a taken branch; BadVaddr only for address errors (psx-spx) | partial (interpreter exceptions set EPC, Cause (code, CE, BD, BT), TAR and, for AdEL/AdES, BadVaddr (a misaligned or user-mode fetch: the target). IRQs set Cause.IP2 only, EPC not written) | cpu.c:raise_exc, exception_irq |
| CPU exceptions: overflow (ADD/ADDI/SUB), address error, bus error, COP unusable, reserved instruction | | partial (interpreter: reserved instructions raise RI; COP1-3 and LWC/SWC with SR.CUn clear raise CpU (LWC0/SWC0 need CU0 even in kernel mode); other COP0 commands than RFE do nothing, as on the console; instruction fetch from the scratchpad and I/O ports raises IBE, except in the DMA and SPU registers, where code runs as on the console. The exception goes to a game's own 80000080h handler, else the kernel saves the TCB and calls the game's replacement for A(40h) (its function-table entry at 300h); with neither, RI/IBE stop with an error, as the console hangs in the BIOS's own A(40h) and CpU runs the instruction. ADD, ADDI and SUB raise Ov on signed overflow and leave rd/rt unchanged. A misaligned LH/LHU/LW/SH/SW/LWC2/SWC2 raises AdEL/AdES; so does any access to KSEG0-2 with SR.KUc = 1 (user mode). A jump to a misaligned address, or in user mode to KSEG0-2, runs its delay slot and the fetch at the target raises AdEL (EPC = BadVaddr = target; entering user mode checks the next fetch at once). Data accesses to KUSEG above 512 MB (20000000h-7FFFFFFFh) and to KSEG2 other than the cache control registers (FFFE0000h-FFFE01FFh) raise DBE, instruction fetches there IBE. A faulting load leaves its target register unchanged; a load in the instruction before it still completes. Not checked: unused regions inside the first 512 MB (RAM mirrors, gaps in the I/O area, expansion ranges), which depend on the memory control registers and read as before. With neither handler, these stop with an error, as RI. Recompiled code still treats RI as fatal and has none of these checks) | cpu.c:raise_exc, mem_fault, fetch_fault, exec_body, interp_run |
| COP0 SR / Cause write masks, Cause.IP2 | SR bits 6-7, 23-24, 26-27 always 0; Cause: only bits 8-9 (software interrupts) writable; bits 10-15 are the interrupt inputs (psx-spx "COP0 Register 12/13"; assumed from there, no console test) | partial (MTC0 applies both masks; MFC0 Cause reads IP2 (bit 10) as I_STAT AND I_MASK live, besides the bit exception_irq sets while the BIOS handler runs. Software interrupts (Cause bits 8-9 with SR.IM0/1) are not delivered) | cpu.c:cop0_write, cop0_read |
| COP0 debug registers (BPC, BPCM, BDA, BDAM, DCIC) | hardware breakpoints (psx-spx: DCIC bit 23 enables 24-31; break when ((pc XOR BPC) AND BPCM) = 0 or ((addr XOR BDA) AND BDAM) = 0; Cause code 9, vector 80000040h) | partial (program counter and data read/write breakpoints in the interpreter, in kernel and/or user mode (KD/UD): DCIC status bits 0-4 are set; with TR (bit 31) the debug exception goes to 80000040h (Cause 9, EPC/BD as usual; a data breakpoint stops before the access). DCIC bits 6-11 and 16-22 read 0. No trace breakpoints (TE) or jump redirection. Until DCIC arms one, a breakpoint costs one test per instruction) | cpu.c:cop0_write, bp_update, bp_pc_trap, mem_fault |
| Kernel RAM tables A0/B0/C0 at 200h/874h/674h | A0h/B0h/C0h jump through them | implemented (every entry holds an address of its own that the CPU module hands to the HLE function; calls through A0h/B0h/C0h follow the table, so an entry a game replaces runs the game's function, which may chain to the saved address; the stub area holds no code, so games that patch BIOS code through these addresses write to unused kernel RAM) | bios.c:bios_call, bios_init, cpu.c:call_addr |
| PS-X EXE boot: header, t_addr, sp from header or SYSTEM.CNF | | implemented (BSS memfill in the header ignored, RAM starts zeroed) | ps1_core.c:ps1_boot |
| SYSTEM.CNF TCB/EVENT counts | | partial (STACK used; TCB/EVENT ignored) | ps1_core.c / library.c |

---

## 2. GPU

### 2.1 GP0 commands

| Cmd | Spec summary | Status | Where |
|---|---|---|---|
| 00h, 03h-1Eh, E0h, E7h-EFh | NOP / unused | implemented (ignored) | gpu.c:exec_cmd |
| 01h | clear texture cache | implemented (empties the CLUT cache and the 2 KB texel cache, see the rows below the texture modes) | gpu.c:exec_cmd, clut_invalidate, tc_flush |
| 02h | fill VRAM rectangle (x&3F0h, width rounded to 16; ignores mask/clip) | implemented | gpu.c:cmd_fill |
| 1Fh | GPU IRQ request | implemented (with `[timing] gpu = 1` raised when the command leaves the FIFO) | gpu.c:exec_cmd, gpu_gp0 |
| 20h-3Fh | polygons: flat/gouraud, tri/quad, textured, semi-transparent, raw | implemented (quad split 0-1-2 / 1-2-3; size limit 1023x511; top-left fill rule; colour and UV stepped with 12 fractional bits, gradients truncated toward zero, values starting half a step up, as measured by ps1-tests; both renderers share the set-up; at higher internal resolutions sub-pixels sample at their centres, kept within the vertices' u, v range so edges do not fetch neighbouring texels, and the top-left one takes the exact native value; both renderers do this at every whole scale 1x-8x, the software one divides by the scale as the shader does, and the two give identical screenshots and VRAM images at all of them) | gpu.c:cmd_polygon, raster, gpu_tri_planes |
| 40h-47h, 50h-57h | single line, flat/gouraud (both end points drawn, up to 1023x511, clipped to the drawing area, flat and gouraud lines dithered) | implemented (minor axis stepped in 16.16 from the pixel centre, colours as polygons, matching ps1-tests gpu/lines; both renderers draw the same pixels: gpu.c:line_pixel) | gpu.c:draw_line, hw_line |
| 48h-4Fh, 58h-5Fh | polyline, terminated by 5xxx5xxxh in the first word of a vertex | implemented | gpu.c:gpu_gp0, line_vertex |
| 60h-7Fh | rectangles: variable / 1x1 / 8x8 / 16x16, textured, flip (E1 bits 12-13) | implemented (X flip reads U+1, U, U-1, ...; Y flip V, V-1, ..., as on the console) | gpu.c:cmd_rect |
| 80h-9Fh | VRAM to VRAM copy (mask aware, wraps at the VRAM edges) | implemented (row by row: with a downward overlap later rows read rows already written, as on the console; hardware renderer: texel-exact shader copy when a mask bit is used or the copy wraps) | gpu.c:cmd_copy, gpu_d3d11.c:hw_copy |
| A0h-BFh | CPU to VRAM (mask aware) | implemented (hardware renderer applies mask check on the GPU) | gpu.c:xfer_pixel, gpu_d3d11.c:hw_upload |
| C0h-DFh | VRAM to CPU (GPUREAD) | implemented | gpu.c:gpu_read |
| E1h | draw mode / texpage | partial (bit 10 draw-to-display is stored and reported only, see note below; bit 11 ("texture disable" / texture page Y base 2) is stored only while GP1(09h) allows it, and has no drawing effect, because no test with hardware results shows what a retail console draws) | gpu.c:exec_cmd, tex_absent |
| E2h | texture window | implemented | gpu.c:texel |
| E3h/E4h | drawing area | implemented | gpu.c:exec_cmd |
| E5h | drawing offset (11-bit signed) | implemented | gpu.c:exec_cmd |
| E6h | mask set / check | implemented | gpu.c:put |
| Dither (4x4 table) | 24-bit to 15-bit for shaded/modulated | implemented | gpu.c:shade |
| Semi-transparency modes 0-3, per-texel bit 15 | | implemented | gpu.c:blend |
| Texture modes 4/8/15 bit, CLUT | mode 3 reserved (same as 15 bit); CLUT cache kept between drawing commands, invalidated by a different CLUT or GP0(01h) (psx-spx "GPU Texture Caching"), and by GP1(01h) | implemented, both renderers. CLUT cache as no$psx "GPU Texture Caching" (problemkaputt.de edition) describes it, which ps1-tests gpu/clut-cache agrees with: two lines, entries 0-Fh (shared by 4-bit and 8-bit draws) and 10h-FFh (8-bit only), each tagged with the CLUT it holds. A 4-bit draw reloads line 1 (16 entries) if it holds another CLUT; an 8-bit draw reloads all 256 entries if line 2 holds another CLUT, otherwise line 1 alone if it does; a 15-bit draw loads nothing. Both lines are emptied by GP0(01h), GP1(00h) and GP1(01h), not by VRAM copies or fills. A load happens even for a rectangle outside the drawing area. VRAM writes to the CLUT row (fills and drawing, shown by the test; CPU uploads too, since psx-spx names no other invalidation) do not reach the cache until then. The hardware renderer copies each loaded palette on the graphics card. The 2 KB texel cache: next row | gpu.c:clut_use, texel, gpu_d3d11.c:hw_clut_load |
| Texel cache (2 KB) | 256 lines of 4 VRAM halfwords at fixed addresses (8/15-bit: X AND 1Ch, Y AND 1Fh; 4-bit: X AND 0Ch, Y AND 3Fh); emptied by GP0(01h), the VRAM copies GP0(80h)/(A0h)/(C0h) (not the fill), a change of texture page base or between 4-bit and other modes (E1h or a polygon's texpage, even with nothing drawn); lines load only for drawn pixels, also mask-protected ones; VRAM writes do not update it (no$psx psx-spx "GPU Texture Caching", "GPU Memory Transfer Commands") | implemented, both renderers, as documented. Assumed (not documented): GP1(00h) empties it (GP1(01h) does not); pixels drawn row by row, left to right, each reading its line before the next; lines held before a primitive keep their old texels where it draws over them, and lines it loads count as current afterwards. Not modelled: the new GPU's write buffer (VRAM writes landing after later cache loads). Tags are tracked for both renderers; a write that lands on texels read since the cache was emptied saves the old words (the hardware renderer copies them on the graphics card) and the primitives after it get a per-line table of which old words they read up to which pixel. No game tested ever does this, so their output is unchanged | gpu.c:tc_draw, tc_write, tc_walk, tex_word, gpu_d3d11.c:hw_tc_save, gpu_d3d11.hlsl:ps_prim |
| Drawing time / busy model | | partial. Default: an estimated pixel count, much faster than the console (see ps1-tests gpu/bandwidth in hardware-tests.md). With `[timing] gpu = 1` (the default since v0.4.1): a cost per command from its parameters, the same for both renderers, fitted to the console's gpu/bandwidth results (fills, VRAM copies, CPU-to-VRAM and VRAM-to-CPU, flat, semi-transparent and textured pixels, clipping to the drawing area, texture cache lines loaded); all 14 measurements come within 0.7% of the console, and gpu/benchmark's 100 flat triangles within 2%. Texture cache lines are counted by following the cache's tags as the GPU draws, kept from one primitive to the next until a command empties the cache (before, every pixel row was charged every line it crosses: about twice the lines in a 3D fighting game fight, whose drawing then ran past the next vertical blank). CLUT loads cost 1 CPU clock per entry loaded (16 or 256), as no$psx "GPU Rendering Timings" gives. Not measured, so not modelled: Gouraud shading, dithering | gpu.c:gpu_account, tm_account, tm_tex_tri |
| GP0 FIFO | 16 words; GP0(00h), (E3h)-(E5h) take no space | partial (with `[timing] gpu = 1` commands wait in it while the GPU is busy, and a linked-list DMA ends when its last word fits; the CPU is not stalled by a full FIFO, the command is taken anyway) | gpu.c:tm_account |

E1h bit 10 ("drawing to display area allowed") has no drawing effect. psx-spx
gives the bit but no rule for which pixels it protects, and says only that
vertical interlace "does affect" drawing, without saying how. PCX shows the
whole 480-line frame at every vertical blank, so drawing every line is what
looks right here; skipping the displayed field would leave stale lines. The
bit is reported in GPUSTAT bit 10.

### 2.2 GP1 commands

| Cmd | Spec summary | Status | Where |
|---|---|---|---|
| 00h | reset GPU | implemented (also empties the CLUT cache) | gpu.c:gpu_gp1 |
| 01h | reset command buffer | implemented (also empties the CLUT cache, as psx-spx says) | gpu.c:gpu_gp1 |
| 02h | acknowledge IRQ | implemented | gpu.c:gpu_gp1 |
| 03h | display enable | implemented | gpu.c:gpu_gp1 |
| 04h | DMA direction | implemented | gpu.c:gpu_gp1 |
| 05h | display area start | implemented | gpu.c:gpu_gp1 |
| 06h/07h | horizontal / vertical display range | implemented (vertical range sets the height) | gpu.c:gpu_gp1, gpu_get_display |
| 08h | display mode (res, PAL/NTSC, 24-bit, interlace, 368 px) | implemented (bit 3 PAL/NTSC lines, bit 5 interlace; the video clock stays the console's own) | gpu.c:gpu_gp1, timers.c:video_set_mode |
| 09h | allow E1h bit 11 (texture disable / texture page Y base 2) | implemented (bit 0 gates later E1h and texpage writes of bit 11; clearing it keeps the stored bit) | gpu.c:gpu_gp1 |
| 0Ah-0Fh, 20h | unused / VRAM size (v1 arcade GPU) | implemented (ignored, as on a retail v2 GPU) | - |
| 11h-1Fh | mirrors of 10h | implemented | gpu.c:gpu_gp1 |
| 10h | get GPU info: 2 texwin, 3/4 draw area, 5 offset, 7 version, 8 zero; 0/1/6/9-F keep the previous value | implemented (v2 GPU: index bits 0-3; 2-5 return the E2h-E5h words as written, 20/20/20/22 bits) | gpu.c:gpu_gp1 |

### 2.3 GPUSTAT bits

| Bits | Meaning | Status | Where |
|---|---|---|---|
| 0-3, 4, 5-6, 7-8 | texpage X/Y, semi mode, texture depth | implemented | gpu.c:gpu_stat |
| 9, 10 | dither, draw to display | implemented | gpu.c:gpu_stat |
| 11, 12 | mask set / check | implemented | gpu.c:gpu_stat |
| 13 | interlace field (always 1 while interlace, bit 22, is off) | implemented | gpu.c:gpu_stat |
| 14 | flip screen horizontally ("reverse", v1 arcade GPUs only) | implemented (always 0, as on a v2 GPU) | gpu.c:gpu_stat |
| 15 | E1h bit 11 as stored (see GP1(09h)) | implemented | gpu.c:gpu_stat |
| 16, 17-18 | horizontal resolution | implemented | gpu.c:gpu_stat |
| 19, 20, 21, 22 | vertical res, video mode, 24-bit, interlace | implemented (reported only) | gpu.c:gpu_stat |
| 23 | display disabled | implemented | gpu.c:gpu_stat |
| 24 | IRQ | implemented | gpu.c:gpu_stat |
| 25 | DMA request (depends on direction) | implemented (with `[timing] gpu = 1`: mode 1 FIFO not full, mode 2 bit 28, mode 3 bit 27) | gpu.c:gpu_stat |
| 26 | ready for command | implemented (busy model; with `[timing] gpu = 1` also 0 while GP0(A0h) takes data) | gpu.c:gpu_stat |
| 27 | ready to send VRAM to CPU | implemented (with `[timing] gpu = 1` from when GP0(C0h) leaves the FIFO) | gpu.c:gpu_stat |
| 28 | ready for DMA block | partial (always 1; with `[timing] gpu = 1`, 0 while a command runs, 1 while GP0(A0h) takes data) | gpu.c:gpu_stat |
| 29-30 | DMA direction | implemented | gpu.c:gpu_stat |
| 31 | even/odd line | implemented (scanline parity / field) | gpu.c:gpu_stat |

### 2.4 Host graphics (Direct3D 11)

Not console hardware: how the hardware renderer uses the PC's graphics card.
Checked on an AMD card and on WARP (December 2026); NVIDIA and Intel use the
same code paths but were not run.

| Item | Status | Where |
|---|---|---|
| Adapter choice | implemented (DXGI 1.6 high-performance order, else system order; pcx.ini `[video] adapter` = auto, warp, an index or part of a name; every adapter's vendor, memory and driver version is logged, and the one used with its feature level) | gpu_d3d11.c:enum_adapters, create_device, log_device |
| Feature levels | implemented (11_1, then 11_0, on each hardware adapter, then WARP; if a hardware device cannot finish the set-up (swap chain, formats, shaders) WARP is tried next; without any device: GDI output and the software renderer) | gpu_d3d11.c:create_with, create_device, d3d_init |
| Format support | implemented (every format is checked with CheckFormatSupport for the uses it has, with a second choice: VRAM RGBA8 or BGRA8, transfers R16_UINT or R32_UINT; no 16-bit colour format such as B5G5R5A1 is used) | gpu_d3d11.c:pick_format |
| Cleared resources | implemented (every GPU texture is cleared when created; staging textures are only read after a full copy; buffers are written before use; the back buffer is cleared each frame) | gpu_d3d11.c:tex2d, blit |
| Texel addressing | implemented (all VRAM, texture and palette reads are integer Load fetches; the only filtered read is the final scale to the window) | gpu_d3d11.hlsl |
| Rasterisation | implemented (exact positions in power-of-two viewports larger than VRAM, so the GPU never clips a visible primitive; before, WARP clipped primitives that reached past VRAM and drew a few edge pixels differently) | gpu_d3d11.c:prim_vp_size, flush |
| Swap chain | implemented (flip discard, then flip sequential, then blt discard; tearing allowed only when DXGI reports support; DXGI's Alt+Enter is turned off) | gpu_d3d11.c:create_swapchain |
| Shaders | implemented (precompiled by fxc at build time when the Windows SDK is present; otherwise, or if the driver rejects the bytecode, compiled at run time with D3DCompile) | build.bat, gpu_d3d11.c:make_vs, make_ps |
| Device loss | implemented (DXGI_ERROR_DEVICE_REMOVED, _RESET, _HUNG and _DRIVER_INTERNAL_ERROR from Present, Map, resizing or resource creation: the device and everything on it are recreated and VRAM is reloaded from the CPU copy; if no new device can be made, the game continues on the software renderer at the same internal resolution, 1x to 8x. Tested with PSX_FORCE_DEVICE_LOST, which simulates the loss at Present; a real driver reset (TDR) was not forced) | gpu_d3d11.c:check_hr, recover |
| Debug layer | implemented, not run (on in `build.bat debug` builds and with PSX_D3D_DEBUG=1 when the Windows "Graphics Tools" optional feature is installed, else the device is made without it; errors and warnings go to the log through ID3D11InfoQueue, at most 500. The PC used for the checks did not have the layers) | gpu_d3d11.c:create_on, drain_info_queue |
| Scales 1x-8x | implemented (the software renderer's high-resolution buffer and the shader take any scale from 1 to 8, not only powers of two: before, the software renderer fell back to 1x at 3x, 5x, 6x and 7x and to 4x at 8x, and the shader wrapped hi-res coordinates with a bit mask, which is wrong when 1024 x scale is not a power of two (15-bit texture reads, mask-bit check and the display read). The ps1-tests gpu programs, a 3D fighting game, a 3D platformer and a 3D survival-horror game give byte-identical screenshots and VRAM images in both renderers at every scale; 1x, 2x and 4x output is unchanged) | gpu.c:hires_at, hv_wrap, gpu_d3d11.hlsl:wraph |
| Screenshots at 8x | implemented (saved at half size when larger than 4096 x 2048; before, at 8x a picture wider than 512 or taller than 256 native pixels overran the frame buffer and crashed PCX) | gpu_d3d11.c:hw_capture |

---

## 3. GTE (COP2)

| Cmd | Spec summary | Status | Where |
|---|---|---|---|
| RTPS 01h / RTPT 30h | perspective transform (UNR divide, IR3 quirk; RTPT computes DQA/DQB, MAC0/IR0 and their flags for the last vector only) | implemented | gte.c:rtp |
| NCLIP 06h | normal clipping (MAC0) | implemented | gte.c:gte_command |
| OP 0Ch | outer product | implemented | gte.c:gte_command |
| DPCS 10h / DPCT 2Ah | depth cue single / triple ((FC - colour) wraps to 32 bits in MAC before IR saturates) | implemented | gte.c:depth_cue |
| INTPL 11h | interpolate IR to far colour | implemented | gte.c:gte_command |
| MVMVA 12h | matrix x vector + translation (mx=3 garbage matrix, cv=2 FC bug, also combined) | implemented | gte.c:gte_command |
| NCDS 13h / NCDT 16h | normal colour depth cue | implemented | gte.c:ncd |
| CDP 14h | colour depth cue | implemented | gte.c:gte_command |
| NCCS 1Bh / NCCT 3Fh | normal colour colour | implemented | gte.c:ncc |
| CC 1Ch | colour colour | implemented | gte.c:gte_command |
| NCS 1Eh / NCT 20h | normal colour | implemented | gte.c:nc |
| SQR 28h | square IR | implemented | gte.c:gte_command |
| DCPL 29h | depth cue light | implemented | gte.c:gte_command |
| AVSZ3 2Dh / AVSZ4 2Eh | average Z (ZSF3/ZSF4) | implemented | gte.c:gte_command |
| GPF 3Dh / GPL 3Eh | general purpose interpolation | implemented | gte.c:gte_command |
| Unknown opcodes | | partial (logged, no effect) | gte.c:gte_command |
| Register quirks: SXYP push, IRGB/ORGB, LZCS/LZCR, sign extension of 16-bit regs, FLAG write mask | | implemented | gte.c:gte_read/write_* |
| Command timing / stalls | 5-44 cycles per command (psx-spx command list); a register read (MFC2, CFC2, SWC2) or a new command waits for the command in progress | implemented in the interpreter, on by default (`[timing] cop`, `PSX_TIMING_COP=0` turns it off). RTPS 15, RTPT 23, NCLIP 8, OP 6, DPCS 8, INTPL 8, MVMVA 8, NCDS 19, CDP 13, NCDT 44, NCCS 17, CC 11, NCS 14, NCT 30, SQR 5, DCPL 8, DPCT 17, AVSZ3 5, AVSZ4 6, GPF 5, GPL 5, NCCT 39 cycles, counted from the end of the command instruction (assumed, as psx-spx describes for MULT/DIV). The command still computes at once, so results do not change. Writes (MTC2, CTC2, LWC2) do not wait. N/A command numbers take no time (not documented). No console results to check against | coptime.h, coptime.c, cpu.c:exec_body |
| Widescreen hack | not hardware | extra | gte.c:rtp |

### FLAG (cop2r63) bits

| Bit | Meaning | Status |
|---|---|---|
| 31 | error (OR of 30-23 and 18-13) | implemented |
| 30-28 / 27-25 | MAC1-3 positive / negative overflow (44-bit) | implemented |
| 24-22 | IR1-3 saturated | implemented (incl. RTPS IR3 quirk) |
| 21-19 | colour FIFO R/G/B saturated | implemented |
| 18 | SZ3/OTZ saturated | implemented |
| 17 | divide overflow | implemented |
| 16-15 | MAC0 positive / negative overflow | implemented |
| 14-13 | SX2 / SY2 saturated | implemented |
| 12 | IR0 saturated | implemented |
| 11-0 | unused (read 0) | implemented |

---

## 4. SPU

| Item | Spec summary | Status | Where |
|---|---|---|---|
| 24 voices, ADPCM decode (5 filters, shift, loop flags) | | implemented | spu.c:decode_block, advance_block |
| Sample interpolation | 4-point Gaussian table | implemented (documented table) | spu.c:gen_sample |
| Pitch (4000h max), pitch modulation (PMON) | | implemented | spu.c:gen_sample |
| KON / KOFF / ENDX | | implemented | spu.c:key_on, key_off |
| Loop/repeat address, write to repeat addr | | implemented | spu.c:spu_write |
| ADSR attack/decay/sustain/release, linear/exponential | | implemented (documented envelope counter) | spu.c:adsr_tick, env_tick |
| Current ADSR volume (voice reg +0Ch) | | implemented | spu.c:spu_read |
| Voice / main volume, fixed mode | | implemented | spu.c:vol_tick |
| Volume sweep mode | | implemented (envelope per sample, phase invert; untested on hardware edge cases) | spu.c:vol_tick, env_tick |
| Current volume regs (1F801E00h+, 1F801DB8h) | | implemented | spu.c:spu_read |
| Noise generator (NON, clock shift/step) | | implemented (documented timer) | spu.c:gen_sample |
| Reverb (all 32 regs, 22.05 kHz, work area) | | implemented | spu.c:reverb_step |
| Reverb enable (EON), master reverb enable | | implemented | spu.c:gen_sample, rv_set |
| SPU IRQ (IRQ9) on voice fetch, transfer, capture and reverb writes | | implemented (reverb: writes only; which reverb accesses trigger it is undocumented) | spu.c:check_irq |
| CD audio input (vol 1B0h/1B2h, enable, reverb) | | implemented | spu.c:gen_sample |
| External audio input (bits 1/3, vol 1B4h) | | missing (no device) | - |
| Capture buffers (CD L/R, voice 1/3 at 0-FFFh) | | implemented | spu.c:capture |
| Transfer modes (SPUCNT bits 4-5: stop/manual/DMA write/DMA read) | | implemented (manual-write FIFO and DMA4 follow the mode: DMA4 block transfers wait for DMA-write/DMA-read mode; a sync-mode-0 transfer in another mode is ignored, reads give 0) | spu.c:spu_write, fifo_flush, spu_dma_request; mem.c:dma_run |
| Transfer control 1ACh | | partial (bits 2-3 gate capture IRQs and STATX bit 11; other bits ignored) | spu.c:capture |
| Manual FIFO 1A8h | | implemented (32 halfwords, written in manual-write mode; no delay) | spu.c:spu_write |
| DMA4 read/write | | implemented (only in the matching transfer mode) | spu.c:spu_dma_write/read |
| SPUSTAT bits 0-5 mirror, 6 IRQ | | implemented | spu.c:spu_read |
| SPUSTAT 7-10 (DMA busy/request, busy), 11 capture half | | implemented (bit 10 set while DMA4 moves data in a DMA mode; manual-FIFO writes finish at once, bit 10 stays 0 for them) | spu.c:spu_read |
| Mute / enable (SPUCNT bits 14/15) | | implemented | spu.c:gen_sample |

---

## 5. CD-ROM

### 5.1 Commands

| Cmd | Spec (responses) | Status | Where |
|---|---|---|---|
| 00h Sync | INT5 invalid | implemented (INT5 40h) | cdrom.c:exec_command |
| 01h Getstat (Nop) | INT3 stat; clears shell-open bit | implemented (bit 4 clears once the lid is closed) | cdrom.c:exec_command |
| 02h Setloc mm,ss,ff | INT3; INT5 10h on bad BCD | implemented (packed BCD, ss < 60h, ff < 75h checked) | cdrom.c:exec_command |
| 03h Play [track] | INT3, then INT1 reports / INT4 at end | implemented | cdrom.c:start_play, play_event |
| 04h/05h Forward / Backward | INT3; error if spun down | implemented (INT5 80h with the motor off) | cdrom.c:exec_command |
| 06h ReadN / 1Bh ReadS | INT3, INT1 per sector | implemented (single sector buffer; after Pause, Read resumes at the last received sector; stat 42h during the seek, then 22h) | cdrom.c:read_event |
| 07h MotorOn | INT3, INT2; INT5(stat,20h) if already on | implemented (INT2 once spun up; error 20h with the motor on or spinning up) | cdrom.c:exec_command, spin_up |
| 08h Stop | INT3, INT2 | implemented (INT2 after the documented D38ACAh / 18A6076h cycles at single / double speed, 1D7Bh when already stopped; the first response already shows reading off, the motor bit clears with the second; the next command drops a pending Stop INT2, as psx-spx describes) | cdrom.c:exec_command |
| 09h Pause | INT3, INT2 | implemented (INT2 after 2060494 / 1036816 cycles at single / double speed, fitted to the ps1-tests console (about 4.6 sectors; psx-spx documents 21181Ch / 10BD93h for a PAL PSone, 4.8), 1DF2h when already paused, see docs/hardware-tests.md; during a seek the documented occasional error 80h is not modelled) | cdrom.c:exec_command |
| 0Ah Init | INT3, INT2; mode = 20h | implemented (INT3 after 75086 cycles (fitted to the ps1-tests console average; psx-spx documents 13CCEh), INT2 476300 cycles later (the ps1-tests console average) plus spin-up and the head's travel back to the start of the disc; GetlocP then reads 00:01:67 and GetlocL 00:01:72, as on the console; mode 20h; an Init sent while one runs is dropped without a response) | cdrom.c:exec_command |
| 0Bh Mute / 0Ch Demute | INT3 | implemented | cdrom.c:exec_command |
| 0Dh Setfilter file,chan | INT3 | implemented | cdrom.c:exec_command |
| 0Eh Setmode | INT3 | implemented (see mode bits) | cdrom.c:exec_command |
| 0Fh Getparam | stat,mode,0,file,chan | implemented | cdrom.c:exec_command |
| 10h GetlocL | 8-byte header + subheader; INT5 80h during seeks, CD-DA play, spun down | implemented (also 80h until a header has been read since power-on or a disc change; SeekL reads the target's header (for a target in the pregap or lead-out, the sector before it); while the drive holds its position after Pause or Init, the header 3 sectors before it, fitted to the ps1-tests console) | cdrom.c:exec_command, header_at |
| 11h GetlocP | track,index,rel mm:ss:ff,abs mm:ss:ff | implemented (LibCrypt via .sbi; lead-out track AAh; INT5 80h when spun down; SeekL / SeekP are accepted into the lead-out up to 74:00:00, as on the console, and fail with INT5 04h beyond (ReadN / ReadS still fail at the end of the image); after Pause the last sector read; after SeekL / SeekP the middle of psx-spx's landing ranges: N-4 / N-5 at single speed, N-2 / N-1 at double speed) | cdrom.c:q_for_lba |
| 12h SetSession | INT3, INT2 | partial (single session only: session 1 passes, 0 gives error 10h, 2 and up INT3 then two INT5(06h,40h) and the motor stops; error 80h while reading or playing) | cdrom.c:exec_command |
| 13h GetTN | first, last track | implemented | cdrom.c:exec_command |
| 14h GetTD | track start mm:ss (0 = lead-out) | implemented (INT5 10h on a bad track or a non-BCD number) | cdrom.c:exec_command |
| 15h SeekL / 16h SeekP | INT3, INT2; INT5(stat+4, 04h) past the lead-out | implemented (INT2 after the seek time, see the timing row; seek error past the end of the image, which stops the motor: stat 04h as on the console; SeekL on audio CDs, which fails only sometimes, gives no error) | cdrom.c:exec_command |
| 17h/18h SetClock / GetClock | INT5 on retail | implemented (INT5 40h via default) | cdrom.c:exec_command |
| 19h Test (sub-functions 04h,05h,20h,22h...) | | partial (only 20h version) | cdrom.c:exec_command |
| 1Ah GetID | INT3, INT2 with licence/region string | implemented (region from the sector 4 licence text, else the serial prefix; no disc, audio CD, unlicensed and shell-open answers) | cdrom.c:cmd_event, detect_region |
| 1Ch Reset | INT3, then 1/8 s | partial (INT3 with any parameter count; aborts reading and playing; the controller reboot and door-like effects are not modelled) | cdrom.c:exec_command |
| 1Dh GetQ | raw Q subchannel | missing (INT5 40h) | - |
| 1Eh ReadTOC | INT3, INT2 | implemented | cdrom.c:exec_command |
| 1Fh VideoCD / 50h-57h secret unlock | | missing (INT5 40h, as a retail drive) | - |

### 5.2 Errors, status, registers

| Item | Spec summary | Status | Where |
|---|---|---|---|
| stat bits 7/6/5 play/seek/read, 1 motor | only one of bits 5-7 at a time; bit 1 is 0 while spinning up | implemented (Read and Play show only the seek bit until the seek is over; bit 1 clears when Stop completes or the motor has run down after the lid opened, and stays 0 for the spin-up after the lid closes or when Read, Seek, Play, Init or MotorOn restart a stopped motor) | cdrom.c (stat), motor_update, spin_up |
| stat bit 4 shell open, bit 3 ID error, bit 2 seek error, bit 0 error | | partial (bit 4 via disc swap, bit 3 in INT1 with mode bit 4, bit 2 from a failed seek until the next Getstat, seek, read or play) | cdrom.c:resp_err, resp_seek_err, cdrom_open_shell |
| Error 10h invalid parameter | | partial (GetTD, Setloc) | cdrom.c:exec_command |
| Error 20h wrong parameter count | | implemented (also MotorOn with the motor on) | cdrom.c:param_count |
| Error 40h invalid command | | implemented | cdrom.c:exec_command |
| Error 80h cannot respond yet / no disc | | implemented (empty drive or open shell; GetlocL as above) | cdrom.c:needs_disc |
| Error 04h seek failed, 08h door opened | | implemented (04h when SeekL/SeekP/ReadN/ReadS target the lead-out or beyond; the drive keeps its old position; 08h on shell open) | cdrom.c:resp_seek_err, cdrom_open_shell |
| HSTS (1F801800h) bits 0-1,3-7 | | implemented | cdrom.c:cdrom_read |
| HSTS bit 2 ADPBUSY | | missing | - |
| HINTMSK / HINTSTS, INT1-INT5, response queue | | implemented (queue of 4; a command sent while another's second response is pending, such as Getstat during SeekL, no longer cancels that INT2; commands that start, stop or redirect the drive replace it) | cdrom.c:push_resp, queue_pump, cmd_schedule |
| HCHPCTL BFRD (data request), SMEN | | partial (BFRD only) | cdrom.c:cdrom_write |
| HCLRCTL ack + parameter reset | | implemented | cdrom.c:cdrom_write |
| ATV0-ATV3 volume matrix, ADPCTL apply (bit 5) | | implemented | cdrom.c:cdrom_write |
| ADPCTL bit 0 ADPCM mute | | implemented | cdrom.c:cdrom_write |
| Data FIFO read (port and DMA3), 800h / 924h | | implemented | cdrom.c:load_data_fifo, cdrom_dma_read |
| Mode bit 7 double speed | | implemented | cdrom.c:sector_period |
| Mode bit 6 XA-ADPCM, bit 3 filter | | implemented | cdrom.c:read_event |
| Mode bit 5 sector size 924h | | implemented | cdrom.c:load_data_fifo |
| Mode bit 4 ignore bit | | partial (keeps the previous sector size, INT1 stat bit 3; the random 0-3 sector offset is not modelled) | cdrom.c:exec_command |
| Mode bit 2 report, bit 1 auto-pause | | implemented | cdrom.c:play_event |
| Mode bit 0 CD-DA read (audio sectors via ReadN) | | partial (audio sectors need it, else error 40h; data is the raw sector, 800h/924h bytes) | cdrom.c:read_event |
| Response / seek / read timing | | partial (first response after the documented 0C4E1h cycles, 05CF4h with the motor stopped, 75086 (fitted; documented 13CCEh) for Init and ReadTOC; documented GetID, Stop and idle Pause second responses, Pause while reading fitted to the console; sector rate CPU clock * 930h / 4 / 44100; seek times are not documented: a fixed part from the ps1-tests console averages, 332520 cycles at single speed and 639453 at double speed, plus 250000 cycles per mm of head travel, an estimate above the console's lower bound in cdrom/getloc; a 40-minute seek takes about 5.6M cycles, a full stroke about 8.6M; spin-up is not documented either: half a second, an estimate) | cdrom.c:first_response_delay, sector_period |

### 5.3 XA, CD-DA, subchannel

| Item | Spec summary | Status | Where |
|---|---|---|---|
| XA-ADPCM 4-bit and 8-bit, mono/stereo, 37.8/18.9 kHz | | implemented | cdrom.c:xa_decode_sector |
| XA resampling to 44.1 kHz | zigzag tables | implemented (documented 29-tap tables; doc notes small rounding differences) | cdrom.c:xa_push37800 |
| XA submode handling (EOR/EOF, real-time) | | partial (audio+real-time and filter delivery rules; EOF ignored) | cdrom.c:read_event |
| CD-DA playback, track end, fast forward/rewind | | implemented | cdrom.c:play_event |
| CD-DA position reports (INT1, peak level) | | implemented | cdrom.c:play_event |
| Subchannel Q (GetlocP) incl. pregap countdown | | implemented (the countdown reaches 00:00:00 on the last pregap sector; positions before 00:02:00 are track 1's pregap) | cdrom.c:q_for_lba |
| LibCrypt Q from .sbi (keeps last valid Q) | | implemented | cdrom.c:load_sbi, q_for_lba |
| Raw subchannel P-W, GetQ | | missing | - |
| Cue sheets: multi-file, INDEX 01; PREGAP keyword | PREGAP mm:ss:ff is silence on the disc that is not in the file | partial (PREGAP on a track that starts its own file, tracks 2 and up: the track and the files after it move up by its length and reads of it give zeros, so the total and the track start match the same disc written with INDEX 00 in the file. Inside a file, and on track 1, it is logged and ignored) | cdrom.c:cdrom_open |
| Multi-disc games: open shell, change disc | | implemented (F7 / `--disc2`; the lid stays open about one second; INT5(01h,08h), then stat 12h until the motor has run down, 10h, and after closing 00h during the spin-up, as the ps1-tests console shows; GetID during the spin-up gives INT5(01h,80h)) | cdrom.c:cdrom_open_shell, cdrom_close_shell; ps1_core.c:disc_swap_frame |

---

## 6. MDEC

| Item | Spec summary | Status | Where |
|---|---|---|---|
| Cmd 1 decode macroblocks (RLE, zigzag, quant, IDCT) | a block ends with FE00h, or once coefficient 63 is written | implemented (coefficients in halves: AC (level*q*qscale)>>2, DC level*q*2, an even result moved one half toward zero (MPEG-1 style "oddification"); IDCT with the scale table >>3 (13 bits), first pass products >>7 and sum >>4, second pass products >>8 and sum rounded >>8, all rounded down; result saturated to -128..127 for colour output. Fitted to the ps1-tests frame: 99.9% of luma and chroma values exact, the rest off by 1 at a rounding edge) | mdec.c:rle_halfword, idct |
| Output depth 4/8/24/15 bit, signed, bit 15 | | implemented (15-bit rounds to nearest from the 8.3 sum, not from the 8-bit value; 4-bit rounds to nearest; as the console's output shows) | mdec.c:block_to_buffer |
| YUV to RGB | documented factors; exact fixed point unknown | implemented (factors 359, -88, -183, 454 /256; each product keeps 3 fraction bits, the sum is rounded once; fitted: matches every Y/Cr/Cb combination in the ps1-tests frame. 99.9% of 24-bit output bytes match the console, the rest are off by 1 from the IDCT) | mdec.c:block_to_buffer |
| Cmd 2 quant tables (luma / chroma) | | implemented | mdec.c:execute_table |
| Cmd 3 IDCT scale table | | implemented | mdec.c:execute_table |
| Cmd 0, 4-7 (no function) | | partial (ignored) | mdec.c:mdec_write |
| Control 1F801824h reset, DMA in/out enable | | implemented | mdec.c:mdec_write |
| Status bits 31, 29, 28, 27, 23-26, 0-15 | 23-26 from the command word at once; 80040000h after reset | implemented | mdec.c:mdec_read |
| Status bit 30 (data-in FIFO full), 16-18 current block | | implemented (decode: the input FIFO holds 32 words, or the command's last words; tables: last word received. 16-18: the block in the block buffer, else the one being decoded) | mdec.c:mdec_read |
| Decode speed pacing of DMA1 | | implemented (estimate) | mdec.c:mdec_out_finish |
| Output order: DMA1 16x16 pixels, CPU reads four 8x8 blocks | | implemented | mdec.c:mdec_dma_read, pio_read |
| Decoding while input arrives (32-word input FIFO, output FIFO) | | implemented (input read in 32-word pieces, one block in the run-length stage and one in the block buffer, 49-word output FIFO; sizes from the console's status in ps1-tests mdec/step-by-step-log, which PCX now matches at every step. DMA1 reads without the output limit) | mdec.c:run |

---

## 7. DMA

| Item | Spec summary | Status | Where |
|---|---|---|---|
| Ch0 MDEC in | | implemented | mem.c:dma_run |
| Ch1 MDEC out (waits for data) | | implemented (moves what is decoded and waits, busy, for the rest; with `[timing] dma = 1` block by block at the MDEC's decode speed) | mem.c:dma_run, dg_step, dma_mdec_out_ready |
| Ch2 GPU: block mode both directions, linked list | | implemented (looping lists kept busy; a list without GP0 words does not wait for the GPU) | mem.c:dma_run |
| Ch3 CD-ROM to RAM | | implemented | mem.c:dma_run |
| Ch4 SPU both directions | | implemented (block mode, and sync mode 0 without the trigger bit, wait for the SPU's DMA transfer mode) | mem.c:dma_run, dma_spu_request |
| Ch5 PIO | | missing (ignored) | - |
| Ch6 OTC (reverse clear, ends with FFFFFFh) | starts on the trigger bit | implemented (by default completes 16 + 1 cycle per word after the start, so the CPU can see it busy. With `[timing] dma = 1` the CPU waits while it runs and CHCR reads idle right after the start, as on the console) | mem.c:dma_run, dma_start |
| Sync mode 0 (manual, needs trigger bit 28) | | implemented (with `[timing] dma = 1` a GPU transfer also starts on the GPU's DMA request without the trigger bit, as in ps1-tests dma/chopping on the console; by default it waits for the trigger bit) | mem.c:dma_start |
| Sync mode 1 (blocks; MADR/BCR updated) | BS or BA 0 = 10000h | implemented (more than 80000h words is cut there. With `[timing] dma = 1` one block moves at a time: MADR and the block count follow each block, the CPU runs between blocks, MDEC output and SPU blocks wait for the device's request, and GPU blocks (with `[timing] gpu = 1` too) for the GPU's: GPUSTAT bit 25, set while the GPU is idle or running the CPU-to-VRAM copy the data is for (GP1(04h) = 2), or while the FIFO is not full (GP1(04h) = 1). Without it all blocks move at once) | mem.c:dma_run, dg_step |
| Sync mode 2 (linked list) | | implemented (with `[timing] dma = 1` node by node: MADR holds the next node and the CPU runs between nodes. With `[timing] gpu = 1` too, a node moves once the GPU's 16-word FIFO has taken the one before, so a list lasts about as long as its drawing and PCX, which draws a command the moment it arrives, draws it when the GPU would. This needs the drawing model to be close: a 3D fighting game draws its fights into the displayed buffer, and with the earlier model (texture cache lines estimated) the end of each frame's list, the fighters' limbs, came after the vertical blank, so nodes moved at the DMA's own pace until the model was corrected. The channel completes when the GPU's FIFO takes the last word. Without it the list is walked at once) | mem.c:dma_run, dg_node |
| CHCR step direction, chopping (bits 8, 16-22) | | implemented (sync mode 0, MADR ends at the last address and the count at 0. With `[timing] dma = 1` the bursts of 1 << N words move one at a time, MADR and the word count follow them, and each CPU window of C cycles costs C + 6 cycles with the CPU running in it; without it the data moves at once and the windows only lengthen the time to completion. Chopping in sync mode 1, which hangs the console's channel, is logged and ignored) | mem.c:dma_run, dg_step |
| CHCR bit 24 cleared during a transfer | stops the channel | implemented with `[timing] dma = 1` (a block, node or chopped transfer stops where it is, without the completion interrupt; a write that keeps bit 24 set leaves it running). Without it transfers are over at once | mem.c:dma_write |
| DPCR priorities / enable bits | reset value 07654321h (all channels disabled); priority 0 highest, equal priorities ranked by channel number, DMA6 highest | partial (a start with the channel's enable bit clear waits, busy, until the bit is set. With `[timing] dma = 1`, when units of several channels are due at the same time the highest priority moves first; a burst without chopping is never interrupted. Clearing the enable bit during a transfer does not stop it (not documented; pausing broke ps1-tests dma/dpcr, whose transfer is over on the console before the bit is cleared again). The CPU's own priority (bits 28-30) is not applied. Without the timing model transfers run whole when started, so no two channels compete. The HLE BIOS does not set DPCR: a program that relies on the BIOS having enabled a channel waits there. The seven test games enable their channels themselves) | mem.c:dma_start, dma_write, dg_pump |
| DICR force IRQ (15), enables (16-22), master enable (23), flags (24-30, write 1 to clear), master flag (31) | flag n set on completion only if bits 16+n and 23 are set; bit 31 = bit 15 OR (bit 23 AND any flag); IRQ3 on its 0-to-1 edge | implemented (bits 0-6 per-slice/list IRQ mode stored, not applied; bit 15 is never set by a bus error, addresses wrap in RAM) | mem.c:dma_complete, dicr_update_master |
| Transfer timing / CPU stall | RAM side about 17 cycles per 16 words; CD-ROM 24 (BIOS DEV5 setting) or 40 (games) cycles per word, SPU 4, PIO 20; the CPU stops while the DMA has the bus and runs between blocks, list nodes and in chopping windows | partial, on by default since v0.4.1 (`pcx.ini [timing] dma`, `--timing-dma`, `PSX_TIMING_DMA=1`). Off: completion after 16 + 1 cycle per word for every channel, plus chopping windows; the CPU is not stalled (a stall for OTC alone shifted the audio of two test games by 1-3 samples). On: a sync-mode-0 burst without chopping and OTC move at once and the CPU's cycle count jumps by their bus time (the per-channel rates; the CD-ROM rate from bit 8 of 1F801018h); a transfer that is over when the stall ends completes at once. Sync-mode-1 blocks, list nodes and chopped bursts move one at a time over emulated time (after v0.5.1): each takes its bus time from the CPU, then the CPU runs for the gap, about 10 cycles per block or list node and C + 6 per chopping window (both fitted to ps1-tests dma/chopping; PCX is on average within about 2% of the console's 2196-81926 cycles), and for SPU blocks 60 more cycles per word while the SPU writes its FIFO to SPU RAM (ps1-tests spu/memory-transfer accepts 6-70 cycles per word). MDEC output blocks wait for the MDEC's decode speed; a GPU list completes when the GPU's FIFO takes its last word. MADR, BCR and the target memory show the progress in between (runs of up to 32 empty list nodes are walked in one go, their CPU time after them), and DPCR priorities decide between channels due at the same time (see the rows above). A looping GPU list takes 3/8 of the CPU's time (dma/chain-looping: work takes 1.6 times as long). GPU blocks and list nodes wait for the GPU's DMA request when `[timing] gpu` is on too (see "Sync mode 1" and "Sync mode 2"). Not modelled: the CPU is stopped for a unit's whole bus time even when it only needs the cache, scratchpad or GTE, and units are moved when the CPU next checks for events, a few cycles late (the transfer keeps its own time and catches up)) | mem.c:dma_timed_finish, dg_pump, dma_event |

---

## 8. Interrupts (I_STAT / I_MASK)

| Bit | Source | Status | Where |
|---|---|---|---|
| 0 | VBlank | implemented (PAL console 49.75 Hz, NTSC console 59.83 Hz; interlaced 49.99 / 59.94 Hz) | timers.c:vblank_event |
| 1 | GPU (GP0 1Fh) | implemented | gpu.c:exec_cmd |
| 2 | CD-ROM | implemented | cdrom.c:deliver |
| 3 | DMA | implemented | mem.c:dicr_update_master |
| 4-6 | Timers 0-2 | implemented | timers.c:timer_event |
| 7 | SIO0 controller / memory card | implemented | sio.c:sio_ack_event |
| 8 | SIO1 | missing | - |
| 9 | SPU | implemented | spu.c:check_irq |
| 10 | Lightpen / PIO | missing | - |
| I_STAT write-0-to-ack, I_MASK | | implemented | mem.c:io_write |
| COP0 SR IEc/IM2, RFE stack | | implemented | cpu.c:run_events, op_rfe |

---

## 9. Timers (root counters)

| Item | Spec summary | Status | Where |
|---|---|---|---|
| Counter value, target, wrap at FFFFh | | implemented | timers.c:timer_value |
| Mode bit 3 reset at target | counts to the target included, then 0 for two ticks | implemented | timers.c:timer_raw |
| Mode bits 4/5 IRQ at target / FFFFh | | implemented | timers.c:timer_schedule |
| Mode bit 6 repeat vs one-shot | | implemented | timers.c:timer_event |
| Mode bit 7 pulse/toggle, bit 10 IRQ line | pulse: bit 10 low for a few cycles at each IRQ; toggle: bit 10 flips at each event and the IRQ comes when it falls (psx-spx "Timer Counter Mode") | partial (toggle mode: bit 10 flips at each event, the IRQ only when it goes 1 to 0, so every second event; no console test, taken from psx-spx. Pulse mode: IRQ at each event, bit 10 always reads 1, as the pulse is too short to see) | timers.c:timer_event |
| Mode bits 11/12 reached flags (clear on read) | | implemented | timers.c:timers_read |
| Timer 0 source: system clock / dot clock | | implemented (divider from the GP1(08h) resolution: 10/8/7/5/4 video clocks of the console's video clock, 53.203425 MHz PAL / 53.693175 MHz NTSC) | timers.c:tick_div, video_set_mode |
| Timer 1 source: system clock / HBlank | | implemented (counts line starts: 3406 / 3413 video clocks per line in PAL / NTSC mode) | timers.c:ticks_since |
| Timer 2 source: system clock / clock/8 | | implemented | timers.c:tick_div |
| Timer 0 sync modes 0-3 (HBlank pause/reset) | | implemented (HBlank = the part of each line outside the default 2560-clock display range, at the start of the line; mode 2 reads 0 outside the blank, as measured by ps1-tests) | timers.c:sync_cycles |
| Timer 1 sync modes 0-3 (VBlank pause/reset) | | implemented (VBlank = the lines outside 240 NTSC / 288 PAL visible ones, from the VBlank IRQ) | timers.c:sync_cycles |
| Timer 2 sync modes (0/3 stop, 1/2 free run) | | implemented | timers.c:timers_write |
| Video timing: PAL / NTSC, interlace | video clock per console region; 3406 / 3413 clocks per line; 314 / 263 lines (312.5 / 262.5 interlaced) | implemented (console region from the serial prefix at boot; lines and interlace from GP1(08h) bits 3 and 5; the video clock stays the console's) | timers.c:timers_init, video_set_mode |

---

## 10. SIO0: controllers and memory cards

| Item | Spec summary | Status | Where |
|---|---|---|---|
| JOY_DATA / STAT / MODE / CTRL / BAUD | | implemented | sio.c:sio_read/sio_write |
| /ACK pulse and IRQ7 timing | | implemented | sio.c:sio_ack_event |
| Port select (CTRL bit 13) | | implemented (port 2: XInput controller 2 if connected, and the slot 2 card) | sio.c:transfer |
| Digital pad (ID 41h), 42h read | | implemented | sio.c:pad_xfer |
| Analog / DualShock (ID 73h) | | implemented | sio.c:build_poll |
| 43h config mode enter/exit (ID F3h) | | implemented | sio.c:pad_xfer |
| 44h set analog mode + lock | | implemented | sio.c:pad_xfer |
| 45h get status | | implemented | sio.c:pad_xfer |
| 46h/47h/4Ch constant tables | | implemented | sio.c:pad_xfer |
| 4Dh rumble mapping | | implemented (per port) | sio.c:pad_xfer |
| Rumble motor output to the host | | implemented (42h motor bytes as mapped by 4Dh -> XInputSetState: large motor to the low-frequency motor, small to the high-frequency one) | sio.c:rumble_update |
| 40h, 41h, 48h, 49h-4Bh, 4Eh, 4Fh (button mask/pressure) | | implemented as a DualShock (SCPH-1200): 48h answers 01h for index 0-1; 40h/41h/4Fh are DualShock 2 commands and, like 49h-4Bh/4Eh, answer zeros (no pressure-sensitive mode) | sio.c:pad_xfer |
| Mouse, NeGcon, GunCon, Justifier, multitap | | missing | - |
| Card 52h read sector (ack, checksum, 47h end) | | implemented | sio.c:card_xfer |
| Card 57h write sector (checksum error 4Eh, bad sector FFh) | | implemented | sio.c:card_xfer |
| Card 53h get ID | | implemented | sio.c:card_xfer |
| Card FLAG byte (bit 3 new card cleared on write) | | implemented | sio.c:card_xfer |
| Slot 2 memory card | | implemented (`saves\<serial>\memcard2.mcd`; `[memcard] slot2 = 0` in pcx.ini removes it) | sio.c:card_xfer, bios.c:mc_select |
| Card filesystem (directory frames, MC header, checksums) | | implemented | bios.c:mc_format and friends |

## 11. SIO1

| Item | Spec summary | Status | Where |
|---|---|---|---|
| SIO1 registers 1F801050h-1F80105Eh, link cable, IRQ8 | | missing (reads 0, STAT reads 5, MODE bits 0-7 read back) | mem.c:io_read_ |

---

## 12. Memory map, cache, scratchpad, expansion

| Item | Spec summary | Status | Where |
|---|---|---|---|
| 2 MB RAM, mirrored in the first 8 MB, KUSEG/KSEG0/KSEG1 | | implemented | recomp.h:mem_r32 etc. |
| RAM_SIZE register 1F801060h (mirroring config) | | partial (stored, no effect on mirroring; reads 0B88h, the BIOS's value) | mem.c:io_write |
| Memory control 1F801000h-1F801020h (base addresses, delays) | | partial (stored. With `[timing] memory = 1` the HLE BIOS sets the boot values (psx-spx) and the delay/size registers and COM_DELAY, as the program last set them, give the access times of expansion 1-3, the BIOS ROM, the SPU and the CD-ROM; see the timing row. With it off they read 0 until written, as before. Base addresses, window sizes and the DMA timing fields have no effect) | mem.c:io_write, memtime.c |
| Scratchpad 1 KB at 1F800000h | | implemented (also reachable through KSEG1, which hardware does not allow) | recomp.h |
| Cache control FFFE0130h (scratchpad / I-cache enable) | | partial (stored. With `[timing] memory = 1` the HLE BIOS sets 0001E988h and clearing bit 11 makes code fetches uncached; with `[timing] cpu = 1` IBLKSZ (bits 8-9) sets the refill size of a miss at word 0. The scratchpad stays on) | mem.c, memtime.c |
| I-cache, cache isolation (SR bit 16) | 4 KB, 256 lines of 4 words, tag and a valid bit per word; KUSEG and KSEG0 cached, KSEG1 not | partial (timing only, on by default; `[timing] cpu`, `--timing-cpu` or `PSX_TIMING_CPU=1`. Lines, tags and valid bits as in psx-spx: a miss fills from the missed word to the end of the line (two words with IBLKSZ = 0), a miss on a line whose tag matches fills all four. A hit costs nothing; a miss 4 cycles for the first word and 3 for each further one (not documented: fitted to ps1-tests dma/chain-looping). Leaving isolation and FlushCache empty the whole cache. Isolated writes are dropped and do not reach the cache's code words. The interpreter always runs the code in RAM, so a program that relies on the cache still holding old code (stale code after a write without a flush) runs the new code. With `[timing] memory = 1` a fetch from uncached code (KSEG1, or the cache off) costs a 32-bit load from its region) | memtime.c:mt_ifetch, cpu.c:cop0_write, ic_fetch, interp_run |
| BIOS ROM 1FC00000h (512 KB) | | not provided by design (reads 0: PCX does not ship ROM data; games reading the version string or Kanji font get nothing) | mem.c:io_read_ |
| Expansion 1 1F000000h | | implemented (reads FFh, no ROM header) | mem.c:io_read_ |
| Expansion 2 1F802000h (DUART, POST 1F802041h) | | partial (writes ignored, reads FFh: nothing connected) | mem.c:io_read_ |
| Expansion 3 1FA00000h | | partial (reads 0) | mem.c:io_read_ |
| 8/16-bit stores to 32-bit I/O registers | the CPU puts its whole 32-bit register on the bus | implemented (SB/SH pass the whole register to io_write; a store to a DMA register's own address writes the whole value. Other devices keep their own handling of narrow writes) | recomp.h:mem_w8/mem_w16, mem.c:io_write |
| 16/32-bit access to the CD-ROM ports | byte accesses to the same port, low byte first | implemented | mem.c:io_read_, io_write |
| Open bus (upper halves of 16-bit registers read as 32 bits, BIOS ROM, expansion 3) | | missing (read 0) | mem.c:io_read_ |
| Unaligned access / bus error exceptions | misaligned halfword/word and user-mode KSEG accesses: address error; unused memory: bus error (psx-spx memory map) | partial (AdEL/AdES for misaligned data and fetches and user-mode KSEG access; DBE/IBE for KUSEG above 512 MB and KSEG2 outside the cache control registers; IBE for fetches from the scratchpad and most I/O ports, see 1.5. Unused ranges inside the first 512 MB are not checked) | cpu.c:mem_fault, fetch_fault, interp_run |
| Multiply/divide time (HI/LO interlock) | MULT/MULTU 6, 9 or 13 cycles by the size of rs, DIV/DIVU 36 (psx-spx); MFHI/MFLO before the result wait for it; MTHI/MTLO are not interlocked (IDT R30xx manual) | implemented in the interpreter, on by default (`[timing] cop`, `PSX_TIMING_COP=0` turns it off). The result is computed at once; MFHI/MFLO wait until 6/9/13 or 36 cycles after the MULT/DIV. MTHI/MTLO do not wait and write their register; a new MULT/DIV replaces the one in progress and its own time starts. HI/LO values are the same as without the setting (the R30xx manual leaves the companion register undefined after an early MTHI/MTLO). No console results to check against | coptime.h, cpu.c:exec_body |
| Load delay slot | | implemented (interpreter) | cpu.c:step |
| Instruction timing | one instruction per cycle from the cache; branches, jumps and the load delay slot cost nothing extra | implemented (1 cycle per instruction, `g_cpi` = 256, plus memory wait states and cache misses. MULT/DIV and GTE times are not counted) | cpu.c:exec_body, memtime.c |
| Memory access time (wait states) | RAM 5 cycles, scratchpad 1, I/O ports 3, expansion devices by their delay/size registers (ps1-tests cpu/access-time: 5-56); stores through a 4-entry write queue | partial (on by default since v0.4.1; `[timing] memory`, `--timing-memory` or `PSX_TIMING_MEMORY=1`. Loads stall by the region's time: RAM 5, I/O 3, cache control 1, scratchpad 1; BIOS ROM, expansion 1-3, SPU and CD-ROM from the psx-spx formula over the delay/size registers and COM_DELAY, with the recovery period between accesses and the 8/16-bit bus split into bus cycles; LWL/LWR/SWL/SWR count only the bytes they move. Stores cost one cycle unless the 4-entry write queue is full. From psx-spx: a load from an address with a store still in the queue waits until the queue is empty, and so does any KSEG1 access (KSEG1 stores bypass the queue and the CPU waits for them). Estimated, not documented: a queued store keeps the bus as long as a load would stall; other loads do not wait for queued stores except on the expansion bus; a RAM load that waited for the queue takes 3 cycles more (fitted to ps1-tests dma/chain-looping). Not modelled: RAM_SIZE bit 7 beyond that, DMA bus use; I-cache misses are the `cpu` setting's (see the I-cache row). ps1-tests timers reads 2 cycles more per counter read than its console log, which was recorded with an older build of the test that inlined the reads (see hardware-tests.md); not a timing rule. With it off every load and store costs one cycle, as before) | memtime.c, cpu.c:exec_one |

---

## Prioritised gaps

Ordered by how likely each gap is to break commercial games. Owner groups:
**(D)** BIOS/kernel/IRQ/DMA/timers, **(E)** CD-ROM/SPU/MDEC, **(C)** GPU/GTE.

1. ~~**(D) NTSC video timing.**~~ Done: NTSC discs (by serial prefix) and
   GP1(08h) bit 3 select 263 lines at about 59.8 Hz; PAL is unchanged.
2. ~~**(D) LoadExec / Load / Exec (A(51h), A(42h), A(43h)).**~~ Done: executables
   are loaded from the disc's file system (`cdrom:` paths).
3. ~~**(D) "return 0" and SystemError entries cause a fatal error.**~~ Done:
   they return 0 and are logged once (A(40h) still ends the game, as the BIOS
   hangs there).
4. ~~**(D) longjmp A(14h)**~~ Done for interpreted code (all code today);
   translated code will need a native unwind.
5. ~~**(D) Custom exception vector at 80000080h.**~~ Done for interrupts; the
   PCB, TCB and EvCB arrays are mirrored into kernel RAM (table of tables at
   100h).
6. ~~**(E) CD-ROM GetID region and disc type.**~~ Done: region from the
   licence sector or serial; no-disc, audio-CD and shell-open answers.
7. ~~**(E) CD error paths.**~~ Done: 80h, 20h, shell open / 08h, disc
   swaps (F7, `--disc2`) and seek error 04h (SeekL/SeekP/ReadN/ReadS past the
   lead-out).
8. ~~**(E) CD Read resume after Pause.**~~ Done.
9. ~~**(D) WaitEvent B(0Ah) does not block.**~~ Done.
10. ~~**(D) Timer 0/1 sync modes and dot-clock rate.**~~ Done (blanking
    windows approximated, not taken from GP1(06h)/GP1(07h)).
11. ~~**(E) SPU volume sweep.**~~ Done (shared envelope generator with ADSR).
12. ~~**(E) SPU transfer mode / SPUSTAT busy and DMA bits.**~~ Done (DMA4
    follows the transfer mode; STATX bit 10 during DMA4).
13. ~~**(E) SPU capture buffers and IRQ on capture/reverb.**~~ Done.
14. **(D) Krom2RawAdd / BIOS ROM contents.** Will stay "not available" (-1):
    PCX must not ship Sony's Kanji font or ROM data. Japanese games that draw
    save-screen text with the BIOS font show blanks there.
15. **(C) E1 draw-to-display bit (bit 10).** It has no drawing effect (see
    the note in 2.1). psx-spx does not document the rule. GP1(10h) indices,
    GP1(09h) and E1 bit 11 are done.
16. ~~**(C) GPU texture cache (GP0(01h)).**~~ Done. The CLUT cache is
    modelled in both renderers as no$psx's two lines (entries 0-Fh and
    10h-FFh, each tagged with its CLUT), with its load time in the GPU
    timing model, and ps1-tests gpu/clut-cache matches the console. No
    console test separates the two-line model from a single 256-entry
    block: that needs an 8-bit draw, a 4-bit draw at another CLUT, then an
    8-bit draw at the first CLUT after its entries 10h-FFh changed in VRAM.
    The 2 KB texel cache follows no$psx's "GPU Texture Caching"
    (problemkaputt.de edition of psx-spx): its line mapping, what empties it
    (GP0(01h), the VRAM copy commands, texture page base and 4-bit changes)
    and when lines load. Both renderers keep its tags and draw old texels
    where a primitive reads lines that VRAM writes have since changed (see
    the texel cache row). What the document leaves open is assumed: the
    pixel order within a primitive (row by row, left to right), GP1(00h)
    emptying it, and what lines loaded during a primitive that draws over its
    own texture hold. The new GPU's write buffer is not modelled. No test
    with console results checks the texel cache; none of the games tested
    reads an old texel, so they draw as before.
17. ~~**(D) Memory card slot 2 and controller port 2.**~~ Done (port 2 is the
    second XInput controller).
18. ~~**(D) DualShock commands 40h/41h/48h/4Fh and rumble output.**~~ Done as
    a DualShock 1 (no DualShock 2 pressure mode); rumble goes to XInput.
19. ~~**(D) syscall 03h/04h+ and BREAK events.**~~ Done; a BREAK delivers its
    event and continues rather than stopping in SystemError.
20. ~~**(E) XA resampling and ADPCM mute.**~~ Done.
21. ~~**(E) CD mode bit 0 (CDDA via ReadN) and bit 4.**~~ Done, partly (see 5.2).
22. ~~**(E) SPU Gaussian interpolation and noise timing.**~~ Done.
23. ~~**(D) DMA chopping, DPCR priorities and CPU stalls.**~~ Done behind
    `[timing] dma = 1` (on by default since v0.4.1; see 7): DICR flag/master
    rules, chopping windows, DPCR enable gating and priorities, CPU stalls,
    per-channel transfer rates, and data that moves block by block, node by
    node and burst by burst over emulated time. GPU blocks and list nodes
    wait for the GPU's DMA request (with `[timing] gpu` on too), since the
    drawing-time model follows the texture cache (see 2.1 and "Sync mode 2"
    in 7). Left: the CPU is stopped for every unit even when it could run
    from cache.
24. ~~**(C) GTE command timing.**~~ Done, with multiply/divide time
    (`[timing] cop`, see 3 and 12). Translated code has no such waits.
25. ~~**(E) MDEC integer colour conversion and status bits 16-18/30.**~~ Done.

Lower priority: SIO1 link cable; mouse, GunCon and multitap; the BIOS device functions A(5Ch)-A(6Fh), CD interrupt
sub-functions A(90h)-A(93h) and A(96h)-A(99h) (the BIOS CD functions
A(78h)-A(81h) and A(A4h)-A(A6h) are done); code
patches that games write into BIOS functions (psx-spx "BIOS Patches") land in
unused kernel RAM and have no effect (the SetPadEnableFlag /
ClearPadEnableFlag functions one of them fetches are implemented); bus errors for the unused ranges inside the first 512 MB of
the memory map (they depend on the memory control registers); COP0 trace
breakpoints and jump redirection; expansion port devices.
