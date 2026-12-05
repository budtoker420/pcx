# Game profiles

Profiles are optional and stay on your machine: git ignores everything in
this folder except this file. `build.bat` compiles every
`profiles/<id>/profile.ini` it finds into the exe; games run without one.

A profile holds only facts about one release: names, the SHA-1 of the boot
executable and analysis hints. It never holds game code or data.

```ini
[game]
id = mygame-pal              ; folder name
title = My Game
release = Europe, SCES-00000
exe = SCES_000.00            ; boot executable named in SYSTEM.CNF
exe_sha1 = <SHA-1 of that executable, from your own disc>
require_sbi = no             ; yes if the release needs the disc's LibCrypt .sbi

[recomp]
extra_funcs = extra_funcs.txt   ; optional: extra function entry points, one hex address per line
```
