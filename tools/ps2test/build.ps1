# Builds the PCX PS2 test programs with the open-source ps2dev toolchain
# (ps2sdk, AFL 2.0; github.com/ps2dev/ps2dev, Windows build, no admin needed).
#   tools\ps2test\build.ps1 -Ps2dev <folder holding ps2dev\> -Out <output folder>
# The ELFs are never committed (audit.ps1 rejects .elf).
param(
    [Parameter(Mandatory)] [string]$Ps2dev,
    [Parameter(Mandatory)] [string]$Out
)
$ErrorActionPreference = 'Stop'
$root = Join-Path $Ps2dev 'ps2dev'
$sdk = Join-Path $root 'ps2sdk'
$gcc = Join-Path $root 'ee\bin\mips64r5900el-ps2-elf-gcc.exe'
New-Item -ItemType Directory -Force $Out | Out-Null
$env:PATH = (Join-Path $root 'ee\bin') + ';' + $env:PATH
$here = $PSScriptRoot
$cflags = @('-D_EE', '-O2', '-G0', '-Wall', "-I$sdk\ee\include", "-I$sdk\common\include")
$ldflags = @("-T$sdk\ee\startup\linkfile", "-L$sdk\ee\lib", '-Wl,-zmax-page-size=128')
function Build($name, $src, $extra) {
    & $gcc @cflags @extra "$here\$src" -o (Join-Path $Out "$name.elf") @ldflags -lkernel -ldebug -lc
    if ($LASTEXITCODE) { throw "build of $name failed" }
}
Build 'triangle' 'triangle.c' @()
Build 'triangle_fifo' 'triangle.c' @('-DUSE_FIFO')
Build 'gsregs' 'gsregs.c' @()
Get-ChildItem $Out -Filter *.elf | Select-Object Name, Length
