# PCX project rules

These apply to this repo on top of the owner's baseline rules. They add to the
baseline and never override it.

## Content and legal ([docs/LEGAL.md](docs/LEGAL.md), [docs/SOURCES.md](docs/SOURCES.md))

- **No game titles anywhere in the repo:** not in code, comments, docs, commit
  messages, test names or file names. Say "the test disc", "a 3D platformer",
  "a racing game" and so on. Titles are fine in chat, never in a file or commit.
- **No Sony material:** no SDK code or headers, no BIOS image, no BIOS disassembly.
  BIOS functions are rewritten from their documented behaviour; no BIOS file is
  needed or loaded.
- **No game content:** no game code, data or assets. `profiles/` holds only facts
  about a release (serial, hashes, address hints); everything else is read at run
  time from the user's own disc images.
- **No ROM data:** BIOS ROM contents (such as the Kanji font) are never shipped;
  those calls return "not available".
- **No circumventing copy protection:** LibCrypt discs need the user's own `.sbi`;
  no region or modchip checks are patched.
- **Never commit or share** disc images, `.sbi` files or BIOS images.

## Sources

- PS1 facts come from published documentation (mainly psx-spx), public hardware
  test results and observed game behaviour.
- PS2 is clean-room: ps2tek, public PCSX2 and Play! documentation (facts, never
  code) and the ps2sdk headers. No code from GPL emulators.
- Every behaviour change needs a documented source or a console test result.
  Anything assumed is marked as assumed in the docs.

## Engineering

- **Accuracy first, speed second.** Both graphics renderers must give the same
  picture at 1x.
- **Host/core split:** `runtime/host.c` is shared by both consoles. PS2 code lives
  in `runtime/ps2/` with the `ee_`, `iop_`, `gs_` and `spu2_` prefixes and never
  includes `psx.h`.
- **Coverage docs:** every hardware or BIOS change updates its row in
  [docs/hardware-coverage.md](docs/hardware-coverage.md) or
  [docs/ps2-hardware.md](docs/ps2-hardware.md), in the same terse style.
- **README:** after every major development (a new feature, a console or
  subsystem reaching a new level, a big speed or compatibility change), update
  [README.md](README.md) in the same commit or right after, so it always
  matches what PCX can do. Above all the "PlayStation 2 progress" section: the
  round table, the current roadblocks (add new ones, drop fixed ones) and the
  speed figures.
- **Test suites:** ps1-tests and ps2autotests pass counts must not go down. Run
  the affected suite before committing a hardware change.

## Commits

- Message starts with an area prefix (`PS1 BIOS:`, `SIO2:`, `GS:`, `Audio:` ...),
  then a body that explains why, with its source.

## Testing and agents

- Run downloaded test programs only inside PCX. Run Python on downloads with `-I`.
- Never close a `pcx.exe` you did not start.
