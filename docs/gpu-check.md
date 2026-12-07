# Checking PCX on a graphics card

PCX draws with Direct3D 11 and is written to behave the same on NVIDIA, AMD and
Intel graphics. This check confirms it on a particular PC: PCX runs one of
your games twice without a window, once on the graphics card and once with the
built-in software renderer (the reference), and compares the pictures pixel
by pixel.

It takes about five minutes. Nothing leaves your PC, and the run's
screenshots, logs and saves go to a temporary folder that is deleted
afterwards.

## What you need

- PCX built (`build.bat`) or unpacked from a release, with your own disc image
  of a game in `games\ps1\`. A 3D fighting game or a 3D platformer are good choices.
- PowerShell 7 (`pwsh`).

## Steps

1. Open PowerShell in the PCX folder.
2. Run the check with your disc:

   ```
   pwsh -File tools\gpucheck.ps1 -Disc "games\ps1\<Game>\<Game>.cue"
   ```

3. Read the result:
   - The **Graphics** line names the card PCX used, its driver and the
     Direct3D feature level. On a laptop with two graphics chips this should
     be the dedicated card (NVIDIA or AMD), not the built-in one.
   - **shot** is what you see on screen. The check passes when at least
     99.99% of pixels match; it usually shows 100%.
   - **vram** is for information only. Areas that are not on screen can differ
     there, and that is expected.
4. Also check at a higher internal resolution:

   ```
   pwsh -File tools\gpucheck.ps1 -Disc "<same cue>" -Scale 4
   ```

   The reference renderer draws at any scale from 1 to 8, so this should pass the same way
   at each (3x, 5x, 6x and 7x included).
5. On a laptop or PC with more than one graphics chip, try each one:

   ```
   pwsh -File tools\gpucheck.ps1 -Disc "<same cue>" -Adapter 0
   pwsh -File tools\gpucheck.ps1 -Disc "<same cue>" -Adapter 1
   ```

   `-Adapter` also takes part of a name, for example `-Adapter NVIDIA`, or
   `warp` for Microsoft's built-in software device.

## Playing check

Start the game normally (`pcx.exe`) and play for a few minutes:

- F11 switches to fullscreen and back; the picture should stay sharp and
  correctly placed.
- F8 steps through 1x, 2x, 4x and 8x; each should look the same, only sharper.
- Resize the window a few times.
- Lock the PC (Win+L) and unlock it, or change the screen resolution while
  PCX runs. The game should carry on; PCX recovers if the graphics driver
  restarts.

## Device loss check

To check recovery from a lost graphics device without resetting the driver,
set `PSX_FORCE_DEVICE_LOST` to a frame number before a headless run:

```
$env:PSX_FORCE_DEVICE_LOST = '450'
pcx.exe --fast --frames 1800 --shot 300 --renderer hardware "<cue>"
```

The log shows `device lost at frame 450 ... recreating it` and then
`recovered from the device loss`, and the screenshots after frame 450 are the
same as those of a run without the variable. With `450,nodevice` PCX acts as
if no new device could be made and continues on the software renderer. A
screenshot taken in the frame of the loss repeats the previous one.

Results on the PCs checked so far (December 2026): an AMD graphics card
and WARP (`-Adapter warp`) both matched the reference on 100% of shot pixels
in all images, for a 3D platformer and a 3D fighting game at 1x and 4x. The device loss
check gave screenshots identical to a run without a loss in all seven games
tried.

## What to send back

If anything fails, run the check again with `-Keep`. Then send:
- the Graphics line
- the result table
- the PCX log, `logs\<serial>\<serial>.log` in the kept folder

Before sharing the log, check it for anything you'd rather not share, such as
the folder names in disc paths.
