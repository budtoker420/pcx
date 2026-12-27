<p align="center"><img src="docs/logo.png" alt="PCX" width="240"></p>

PCX is a Windows 11 program that plays PlayStation games from **your own disc
images** (copies of your game discs, saved as `.cue`/`.bin` files). Put them in
your game folder and start `pcx.exe`. It finds your games, works out what they
are and runs the one you pick.

PCX does the job of the whole console: graphics, sound, video, disc drive,
controllers and memory cards. You do not need a BIOS file (the console's own
built-in software).

The program contains **no game code or data**. Everything is read from your disc
while you play. For now, PCX works through each game's instructions one at a
time, which is already many times faster than a real PlayStation. A built-in
translator, which would convert each game for your PC the first time you start
it, is planned but not done yet.

## PlayStation 2 progress

PlayStation 2 support is still being built, and **PlayStation 2 games are not
playable yet**. It does not need a BIOS file either. The work is split into
rounds: see [the plan](docs/ps2-plan.md) and
[the technical details](docs/ps2-hardware.md).

Two discs show how far it has come:

- **The first test disc** plays its 3D intro with sound, then goes through the
  title screen and main menu. It can set up a memory card and create a save
  file, or skip saving. It plays the new-game cutscene and reaches gameplay,
  where the player character can walk around the level. It runs below real speed.
- **A European (PAL) fighting game** plays its opening movie, and its menus and
  options work. It saves to and loads from the memory card. Arcade mode runs
  through all eight stages, including the final one. Story mode runs through the
  final fight, the ending movie and the credits, with music and sound effects.
  Its practice, training and 3D action modes play too.

| Round | What it covers | Status |
|---|---|---|
| R0-R1 | Preparing PCX for a second console; finding and recognising PS2 discs | done |
| R2 | The main processor and the basic built-in system software | done |
| R3 | Drawing the picture and showing it on screen | done: test programs draw on screen |
| R4 | The two extra processors, used mostly for 3D | done: test programs match a real console, except for one result (see below) |
| R5 | The disc drive and the processor that runs it | done: the first test disc reaches its boot screen |
| R6 | Controllers, memory cards and sound | done: play with a keyboard or an Xbox-compatible controller; 8 MB memory cards work at the real card's speed (about 3 seconds to format, about 6 for the first save) |
| R7 | Completing the graphics, so the first test disc works in game | in progress: the disc gets from its intro to gameplay |
| R8 | Playing video | done: the fighting game's opening and ending movies play, and the video matches a known-good player |
| R9+ | Speed, and drawing with the graphics card | in progress: game code is now translated for the PC, and drawing is shared between several processor cores; drawing with the graphics card is not started |

### Current roadblocks

- **Speed.** Real speed is 60 screen updates a second, or 50 for European
  discs. Played in a window on an 8-core PC doing nothing else, the first test
  disc reaches about 50 to 58 of 60 in gameplay, and a normal fight on the
  European disc 46 to 50 of 50. The fighting game's heaviest stage we have
  measured, with hundreds of large see-through images on every picture, now
  holds 50 on a processor with AVX2; it ran at about 28 before.
- **Fewer new pictures than the console.** In gameplay the first test disc
  shows a new picture only every second screen update, because one of the 3D
  processors runs at half its real speed. A fix exists, but it makes
  gameplay too slow for now: about 36 of 60 on the same PC.
- **Picture not fully checked.** The picture has not been compared with a real
  console yet. There are also open reports of dark dots on distant scenery and
  black streaks when the camera moves fast. We have not been able to reproduce
  these yet.

PCX is also checked with ps2autotests, a set of small test programs with results
recorded on a real console. 54 of the 55 programs match. The last one matches on
222 of its 223 lines, and one result on the remaining line is very
slightly too low.

---

## What you need

- Your own discs, saved as image files: a `.cue` file with its `.bin` file.
  Some discs have one `.bin` per track; that works too. The `.bin` must be a
  full raw copy of the disc (2352 bytes per sector).
- For some European (PAL) discs with LibCrypt copy protection: the disc's
  **`.sbi`** file as well, made from your own disc. Give it the same name as
  the `.bin` and put it next to it. The `.bin` does not contain this data, and
  PCX does not come with it.
- Only if you want to build PCX yourself: **Build Tools for Visual Studio**
  with *Desktop development with C++*.

## Updating

Replace `pcx.exe` with the one from the new zip. Your settings (`pcx.ini`),
games, saves and logs stay where they are.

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

Xbox-compatible controllers work without any setup, including the sticks and
rumble. A second controller is player 2.

These keys work while a game runs:

| Key | What it does |
|---|---|
| **F11** or Alt+Enter | Fullscreen on or off |
| **F8** (PlayStation) | Sharper picture: switches between 1x, 2x, 4x and 8x the console's resolution (8x only with the `hardware` renderer) |
| **F9** (PlayStation) | 16:9 widescreen on or off (experimental) |
| **F7** (PlayStation) | Change disc, for games with more than one |
| **F5** (PlayStation 2) | Save state: saves the exact point you are at |
| **F7** (PlayStation 2) | Load state: goes back to that point |

**Changing discs.** F7 shows the game's other discs. Pick one, and it goes in
about a second later, as if you had swapped it on the console. PCX finds the
other discs if they are in the same folder, or in folders with the same name
except for the disc number, such as `games\ps1\My Game (Disc 1)\` and
`games\ps1\My Game (Disc 2)\`. You can also name the disc yourself by starting
PCX with `--disc2 <disc image>`. All discs of a game use the first disc's
saves.

**Save states.** Each PlayStation 2 game has one save state, in
`saves\<serial>\quick.pcxs`. Memory cards are not part of a save state. If you
load an old state, the memory card stays as it is now.

`<serial>` is the game's code, such as `SLES-12345`. PCX reads it from the disc
and uses it to name folders.

### Saves and logs

Each game has its own memory cards, in the `saves` folder next to `pcx.exe`.
For PlayStation games they are:

- `saves\<serial>\memcard1.mcd`: the card in slot 1.
- `saves\<serial>\memcard2.mcd`: the card in slot 2. The file is only written
  when a game saves to it. To leave slot 2 empty, set `slot2 = 0` under
  `[memcard]` in `pcx.ini`.

These are standard 128 KB memory card files, so other emulators can read them.

For PlayStation 2 games the card is `saves\<serial>\Mcd001.ps2` (8 MB).

Logs and screenshots go to `logs\<serial>\`. A log is a text file where PCX
writes down what it did. It is the first place to look when something goes
wrong.

### Picture settings

Settings are in `pcx.ini`, next to `pcx.exe`. The picture settings are under
`[video]`:

| Setting | Values |
|---|---|
| `renderer` | What draws the picture. `hardware` (the default) uses your graphics card, through Direct3D 11. `software` uses the processor instead; PCX switches to it by itself if Direct3D 11 does not work. |
| `scale` | `1` to `8`: how many times sharper than the console the picture is drawn. The default is `4`. |
| `adapter` | Which graphics card to use. `auto` (the default) picks the faster one on laptops with two. You can also give a number from the list in the log (`0` is the first), or part of the card's name, such as `adapter = Radeon`, `adapter = GeForce` or `adapter = Intel`. `warp` uses no graphics card; it is slow and meant for testing. |

To change one of these for a single run, start PCX with `--renderer`, `--scale`
or `--adapter` and the value, for example `pcx.exe --scale 2`.

The log lists your graphics cards and says which one is in use. If the chosen
card cannot run Direct3D 11, PCX tries the next one, and after that draws
without a graphics card. If the graphics driver restarts while you play, the
game carries on.

### Timing settings

A real PlayStation needs time for everything it does, and some games depend on
that. The settings under `[timing]` make PCX take the same time. All five are
on (`1`) by default. Set one to `0` to turn it off, to compare or if a game
runs better without it.

| Setting | What it makes behave like the real console |
|---|---|
| `gpu` | Drawing the picture takes time. |
| `dma` | Moving blocks of data between parts of the console takes time, and the processor sometimes has to wait for it. |
| `memory` | Reading and writing memory takes time. |
| `cop` | 3D calculations, multiplying and dividing take time. |
| `cpu` | The processor keeps recently used code close by, and needs extra time to fetch code that is not there. |

The details are in [docs/hardware-coverage.md](docs/hardware-coverage.md).

## Build

You only need this if you want to make `pcx.exe` yourself. Run:

```
build.bat
```

This makes `build\pcx.exe`, and `build\pcx.map`, which helps find the cause of
a crash. You do not need a disc to build. Any game profiles you have (see
below) are built into the program.

If `pcx.exe` is still running, the old one is renamed to `pcx.exe.old` and the
new one takes its place. If the Windows SDK's shader compiler (`fxc`) is
installed, the drawing code for the graphics card (`runtime\gpu_d3d11.hlsl`) is
prepared during the build. If not, PCX prepares it when it starts.

`build.bat debug` makes a version for finding bugs. It adds debug information
(`obj\pcx.pdb`) and turns on Direct3D's own error checks. Its messages go to
the log, and an error stops the program in a debugger if one is attached. The
checks need the optional Windows feature *Graphics Tools*. Without it, PCX says
so in the log and runs normally.

## Folder layout next to the exe

```
build\
  pcx.exe          the program
  pcx.ini          your settings, and a list of discs PCX already knows (made on first start)
  games\ps1\<Game>\      your PlayStation disc images, one folder per game
  games\ps2\<Game>\      your PlayStation 2 disc images (work in progress, not playable yet)
  saves\<serial>\        memory cards and save states, one folder per game (made when a game saves)
  logs\<serial>\         log and screenshots, one folder per game (made when a game runs)
```

## Game library

Put your games in `games\ps1\` and `games\ps2\` next to `pcx.exe`. Subfolders
are fine, for example `games\ps1\My Game\My Game.cue`. PCX looks for `.cue`
files, `.bin` files without a `.cue`, and `.iso` files.

To use other folders too, add them to `folders` under `[library]` in `pcx.ini`,
with a `;` between them.

If you have one game, it starts right away. If you have more, PCX shows a list
with the last game you played already selected. Press Enter or double-click to
start a game, or Esc to quit.

You can also skip the list from the command line:

- `pcx.exe <disc.cue>` starts that disc.
- `pcx.exe --game <serial>` starts the game with that code, for example
  `--game SLES-12345`.
- `pcx.exe --game list` prints all your games (code, console, title and file)
  and exits.

PCX checks the disc itself to see which console it is for, so a game in the
wrong folder still works. PlayStation 2 discs (`.iso`, or `.cue` with `.bin`
for CDs) are marked "PS2" in the list. You can start one, but PlayStation 2
support is a work in progress and not playable yet.

## Profiles (optional)

A profile is a small text file, `profiles/<id>/profile.ini`, that describes one
release of a game: its title, its release, whether it needs an `.sbi` file, and
some hints for the planned translator. PCX recognises the game by its main
program file on the disc. Games run fine without a profile.

Profiles are not included in the source code. You can write your own in
`profiles/`, and `build.bat` builds them into the program. The format is
explained in [profiles/README.md](profiles/README.md).

## Layout

What is in the source code folders:

| Path | Contents |
|---|---|
| `runtime/` | the program itself: the code that stands in for each part of the console, the game list and the Windows window, sound and controls |
| `profiles/` | your own game profiles (optional, not in git) |
| `tools/` | helper programs for developers: reading discs, testing, measuring speed, and an early tool that turns game code into C, which the planned translator builds on |
| `build/` | the finished program and your games, saves and settings (never commit or share) |
| `obj/` | temporary files made by the build |

## Testing and debugging

PCX can run games and test programs without a window, press buttons from a
script, take screenshots and compare its results with a real console. These
tools are for people working on PCX, not needed to play. They are described in
[docs/testing.md](docs/testing.md).
