@echo off
rem Builds build\pcx.exe: one program that runs PlayStation disc images
rem from your game library. It contains no game code; games are identified
rem and run from the disc at startup.
rem
rem   build.bat            build the exe (game profiles are compiled in)
rem   build.bat debug      same, with debug symbols (obj\pcx.pdb) and the
rem                        Direct3D debug layer turned on at start-up
rem
rem Set PSX_EXE=path to build a test exe elsewhere. The exe and its .map are
rem always written together; a pcx.exe that is still running is renamed to
rem pcx.exe.old first (deleted by the next build once it has closed).
rem Needs: Visual Studio Build Tools (Desktop development with C++).
setlocal enableextensions
cd /d "%~dp0"
set "DBG_CL="
set "DBG_LINK="
if /i "%~1"=="debug" (
  set "DBG_CL=/Zi /Fdobj\pcx.pdb /DPCX_D3D_DEBUG"
  set "DBG_LINK=/DEBUG /PDB:obj\pcx.pdb /INCREMENTAL:NO /OPT:REF /OPT:ICF"
)

rem ---- locate the MSVC toolchain via vswhere (ships with every VS install)
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
  echo error: Visual Studio Build Tools not found.
  echo Install "Build Tools for Visual Studio" with "Desktop development with C++".
  goto :err
)
set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
  echo error: the C++ build tools are missing. In the Visual Studio Installer,
  echo add the "Desktop development with C++" workload.
  goto :err
)
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || goto :err
rem build\ holds only the program and the user's things (games\, saves\,
rem logs\, pcx.ini); compiler output goes to obj\
if not exist build mkdir build
if not exist build\games\ps1 mkdir build\games\ps1
if not exist build\games\ps2 mkdir build\games\ps2
if not exist obj mkdir obj
del /q obj\*.obj 2>nul

rem ---- game profiles (titles, hints) are compiled into the exe
where python >nul 2>nul && (
  python -I tools\embed_profiles.py profiles obj\profiles.c || goto :err
) || (
  echo note: Python not found, building without game profiles
  > obj\profiles.c echo #include "psx.h"
  >> obj\profiles.c echo const EmbeddedProfile g_embedded_profiles[] = { { 0 } };
  >> obj\profiles.c echo const int g_embedded_profile_count = 0;
)

rem ---- shaders: the HLSL text is always embedded (compiled at run time with
rem D3DCompile if needed); with fxc from the Windows SDK they are also
rem precompiled to shader model 5.0 bytecode, which the program prefers
if not exist obj\shaders mkdir obj\shaders
del /q obj\shaders\*.h 2>nul
powershell -NoProfile -ExecutionPolicy Bypass -File tools\embed_hlsl.ps1 runtime\gpu_d3d11.hlsl obj\gpu_d3d11_hlsl.h || goto :err
set "SHADER_DEF="
where fxc >nul 2>nul && (
  for %%s in (vs_prim vs_full) do fxc /nologo /O3 /T vs_5_0 /E %%s /Vn g_%%s /Fh obj\shaders\%%s.h runtime\gpu_d3d11.hlsl >nul || goto :err
  for %%s in (ps_prim ps_upload ps_copy ps_readback ps_display ps_blit ps_fill) do fxc /nologo /O3 /T ps_5_0 /E %%s /Vn g_%%s /Fh obj\shaders\%%s.h runtime\gpu_d3d11.hlsl >nul || goto :err
  set "SHADER_DEF=/DPCX_FXC_SHADERS"
  echo shaders: precompiled with fxc
) || echo note: fxc not found, shaders will be compiled at run time

rem /Ob3 inlines more. Never add /GL (link-time code generation, and pgo, which
rem needs it): MSVC 19.52 then takes read_event's static sector buffer
rem (cdrom.c) for all zeros although fread fills it, and PS1 discs lose XA sound
cl /nologo /c /Brepro /O2 /Ob3 /MP /W3 /Iruntime /Iobj /D_CRT_SECURE_NO_WARNINGS %SHADER_DEF% %DBG_CL% /Fo"obj\\" runtime\*.c runtime\ps2\*.c obj\profiles.c || goto :err
if not defined PSX_EXE set "PSX_EXE=build\pcx.exe"
rem a running exe cannot be overwritten (link stops with LNK1104 and writes
rem neither file) but it can be renamed. Without this a build while the game
rem ran meant building elsewhere and copying the exe over, which left the old
rem .map next to the new exe: profiles and crash offsets then named the wrong
rem functions.
if exist "%PSX_EXE%.old" del /q "%PSX_EXE%.old" 2>nul
if exist "%PSX_EXE%" (
  del /q "%PSX_EXE%" 2>nul
  if exist "%PSX_EXE%" move /y "%PSX_EXE%" "%PSX_EXE%.old" >nul && echo note: %PSX_EXE% is running: it was renamed to %PSX_EXE%.old
)
rem the exe's file properties (version from runtime\version.h)
rc /nologo /Iruntime /fo obj\pcx.res runtime\pcx.rc || goto :err
link /nologo /Brepro %DBG_LINK% /NOIMPLIB /NOEXP /OUT:"%PSX_EXE%" /MAP:"%PSX_EXE:.exe=.map%" /SUBSYSTEM:WINDOWS /STACK:67108864 "obj\*.obj" obj\pcx.res user32.lib gdi32.lib winmm.lib d3d11.lib dxgi.lib d3dcompiler.lib dxguid.lib bcrypt.lib || goto :err
echo Build OK: %PSX_EXE%
exit /b 0
:err
echo BUILD FAILED
exit /b 1
