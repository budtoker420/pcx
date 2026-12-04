# Legal notes

This page explains what PCX is and is not, what you must supply yourself, and
where responsibility lies. It is not legal advice.

## Independent implementation

PCX is an independent reimplementation of the console's documented behaviour,
written for interoperability: so that games you own can run on a PC. It was
written from publicly available documentation, chiefly the community-maintained
psx-spx (Nocash PSX specifications), from public hardware test results, and
from observing how games behave when run.

PCX contains no Sony code: no SDK (Psy-Q) library, header or sample code, no
BIOS image, and no BIOS disassembly. The BIOS functions games call are
reimplemented from their documented behaviour; PCX does not need or load a BIOS
file.

PCX does not claim to be a "clean-room" project in the strict sense. psx-spx
itself states that it is not a clean-room document and that parts of it were
summarised from confidential material; PCX uses it only as published
documentation of interfaces and behaviour. See `docs/SOURCES.md`.

## What PCX contains

PCX contains no game code, game data, game assets or BIOS code. The files under
`profiles/` hold only facts about particular releases (titles, serial numbers,
SHA-1 hashes of boot executables, and memory addresses used as hints) so that a
disc can be recognised. Everything PCX runs is read at run time, or at build
time on your own machine, from disc images you provide.

### BIOS ROM contents

The console's BIOS ROM also holds data that is not code: the Kanji font that
`Krom2RawAdd` (B(51h)) and `Krom2Offset` (B(53h)) point into, and version
strings. PCX does not ship this data and will not: those calls return -1 ("not
available"), and reads from the ROM area (1FC00000h) return 0. Japanese games
that draw text with the BIOS font show blanks there instead.

## What you must supply

- **Your own disc images.** Make them yourself from PlayStation discs you own,
  for example as `.cue` + `.bin` files.
- **`.sbi` files, where needed.** Some discs store LibCrypt data in the
  subchannel, which `.bin` files do not hold. For those discs you must dump the
  `.sbi` file from your own disc and place it next to the disc image. PCX does
  not include or download `.sbi` files.

Do not ask for, share or distribute disc images, `.sbi` files, BIOS images or
other copyrighted material in this project's issues, pull requests or
discussions. Contributions that include such material will be rejected.

## No circumvention of copy protection

PCX does not patch, disable or bypass any game's copy-protection, region or
modchip checks. Discs that use LibCrypt run only when you supply the
subchannel data read from your own original disc, which PCX reports to the
game as the disc drive would.

## Trademarks

"PlayStation" is a registered trademark of Sony Interactive Entertainment Inc.
Game titles are trademarks of their respective owners. They are used here only
to describe compatibility. PCX is not affiliated with, endorsed by or sponsored
by Sony Interactive Entertainment or any game publisher.

## Your responsibility

Laws on making and using copies of software, and on interoperability, differ
from country to country. You are responsible for making sure that your use of
PCX, and the way you obtain your disc images and `.sbi` files, complies with the
laws that apply to you.
