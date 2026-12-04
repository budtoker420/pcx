# Third-party notices

PCX is released under the MIT licence (see `LICENSE`). It contains no
third-party source code, libraries, fonts, shaders or data files: nothing is
vendored into this repository.

## What the build uses

PCX is built with the Microsoft Visual C++ toolchain and links only against
parts of Windows and Visual Studio that every user already has or that
Microsoft permits developers to redistribute:

| Component | How it is used | Licence |
|---|---|---|
| MSVC compiler, C runtime headers and libraries | compile and link `pcx.exe` | Visual Studio / Build Tools licence |
| Windows SDK headers and import libraries (`user32`, `gdi32`, `winmm`, `d3d11`, `dxgi`, `d3dcompiler`, `dxguid`, `bcrypt`, `xinput.h`) | compile and link | Windows SDK licence |
| `d3d11.dll`, `dxgi.dll`, `d3dcompiler_47.dll` | loaded from Windows at run time | part of Windows; not shipped with PCX |
| `xinput1_4.dll` (or `xinput9_1_0.dll`) | loaded with `LoadLibrary` if present, for controllers | part of Windows; not shipped with PCX |

The Python scripts in `tools/` use only the Python standard library.

## C runtime linkage

`build.bat` passes neither `/MD` nor `/MT` to `cl`, so MSVC's default, `/MT`,
applies: the C runtime is linked statically into `pcx.exe`, and no
`vcruntime*.dll` or `ucrtbase.dll` redistributable is required alongside it.
Microsoft's Visual Studio licence terms (the "Distributable Code" provisions)
allow developers to distribute programs that statically link the Visual C++
runtime libraries, subject to those terms.

## Credits

Built with [Claude Code](https://claude.com/claude-code).
