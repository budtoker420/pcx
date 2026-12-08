# Release audit for PCX. Fails (exit 1) if anything that must never be
# shared would be committed or shipped: disc images, BIOS images, dumps,
# saves, logs, debug files, or the build machine's paths and user name.
#
#   tools\audit.ps1                 audit the files git would commit
#   tools\audit.ps1 -Zip <file>     audit a release zip
#   tools\audit.ps1 -Path <dir>     audit every file under a folder
param(
    [string]$Zip,
    [string]$Path
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot

# Extensions that are never part of the source or a release.
$forbiddenExt = @('.bin','.cue','.iso','.img','.chd','.pbp','.ecm','.sbi','.sub',
    '.mcd','.mcr','.gme','.srm','.sav','.map','.pdb','.ilk','.obj','.log','.bmp',
    '.png','.jpg','.wav','.raw','.dmp',
    # PlayStation 2: executables and modules from a disc or BIOS, NVRAM, MEC
    '.elf','.irx','.nvm','.mec')
# The project's own artwork, exempt from the type check above (still searched
# for personal text below). Anything else with those extensions is refused.
$allowedAssets = @('docs/logo.png')
# Executables are allowed only in a release zip, and only pcx.exe.
$maxBytes = 5MB

# Text that would reveal the build machine or the user. The user name and
# profile folder are read from this machine, never written into this file.
$needles = New-Object System.Collections.Generic.List[string]
$parent = Split-Path -Parent $root
# Private words (your names, handles, emails) go one per line in
# tools\audit.local.txt, which is git-ignored and never shipped, so this
# script itself never names anyone.
$private = @()
$localList = Join-Path $PSScriptRoot 'audit.local.txt'
if (Test-Path -LiteralPath $localList) {
    $private = Get-Content -LiteralPath $localList | ForEach-Object { $_.Trim() } |
        Where-Object { $_ -and -not $_.StartsWith('#') }
}
foreach ($n in @($env:USERNAME, $env:USERPROFILE, $env:COMPUTERNAME, $env:USERDOMAIN,
                 $root, ($root -replace '\\','/'), $parent, ($parent -replace '\\','/'),
                 # global identity only: the repo-local one is the anonymous "PCX contributors"
                 (git config --global user.name 2>$null), (git config --global user.email 2>$null)) + $private) {
    if ($n -and $n.Length -ge 4 -and -not $needles.Contains($n)) { $needles.Add($n) }
}
$needles.Add('C:\Users\'); $needles.Add('C:/Users/')


$problems = New-Object System.Collections.Generic.List[string]
function Add-Problem([string]$name, [string]$why) { $problems.Add("${name}: $why") }

function Test-Entry([string]$name, [byte[]]$bytes, [bool]$inZip) {
    $ext = [IO.Path]::GetExtension($name).ToLowerInvariant()
    if ($forbiddenExt -contains $ext -and -not ($allowedAssets -contains $name.Replace([char]92, [char]47))) { Add-Problem $name "forbidden file type $ext" }
    if ($ext -eq '.exe' -and -not ($inZip -and $name -eq 'pcx.exe')) {
        Add-Problem $name 'executable outside a release zip'
    }
    if ($name -match '(^|/)(crash_ram|ram|vram|spu)[^/]*\.(bin|dat)$') { Add-Problem $name 'memory dump' }
    if ($bytes.Length -gt $maxBytes) { Add-Problem $name ("{0:N0} bytes, over the 5 MB limit" -f $bytes.Length) }
    if ($bytes.Length -eq 512KB) { Add-Problem $name 'is exactly 512 KB, the size of a PlayStation BIOS image' }
    if ($bytes.Length -eq 4MB) { Add-Problem $name 'is exactly 4 MB, the size of a PlayStation 2 BIOS image' }
    # Search as Latin-1 (byte-preserving) and as UTF-16LE (Windows strings in the exe).
    $latin = [Text.Encoding]::GetEncoding(28591).GetString($bytes)
    $utf16 = [Text.Encoding]::Unicode.GetString($bytes)
    $utf16b = if ($bytes.Length -gt 1) { [Text.Encoding]::Unicode.GetString($bytes, 1, $bytes.Length - 1) } else { '' }
    foreach ($n in $needles) {
        if ($latin.IndexOf($n, [StringComparison]::OrdinalIgnoreCase) -ge 0 -or
            $utf16.IndexOf($n, [StringComparison]::OrdinalIgnoreCase) -ge 0 -or
            $utf16b.IndexOf($n, [StringComparison]::OrdinalIgnoreCase) -ge 0) {
            Add-Problem $name 'contains personal or build-machine text (see tools\audit.local.txt / this PC''s names)'
        }
    }
    # Email addresses identify people; only placeholder/noreply ones may ship.
    foreach ($m in [regex]::Matches($latin, '[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}')) {
        if ($m.Value -notmatch '(noreply|no-reply|example\.(com|org))') {
            Add-Problem $name 'contains an email address'
            break
        }
    }
    if ($ext -in '.exe','.dll') {
        # A CodeView record ("RSDS" + GUID + path) means the exe names its PDB,
        # whose path reveals the build folder. Release builds carry none.
        if ($latin.Contains('RSDS') -and $latin -match 'RSDS[\s\S]{20}[^\x00]*\.pdb') {
            Add-Problem $name 'has a debug record naming a .pdb (build without /Zi and /DEBUG)'
        }
        # A version resource could carry company/author fields.
        if ($utf16.Contains('CompanyName') -or $utf16b.Contains('CompanyName')) {
            Add-Problem $name 'has a version resource with CompanyName; leave it out'
        }
    }
    if ($latin -match 'Sony Computer Entertainment Inc|Licensed by Sony') {
        Add-Problem $name 'contains Sony copyright/licence text (possible BIOS or disc data)'
    }
}

$checked = 0
if ($Zip) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $z = [IO.Compression.ZipFile]::OpenRead((Resolve-Path $Zip))
    try {
        foreach ($e in $z.Entries) {
            if ($e.FullName.EndsWith('/')) { continue }
            if ($e.FullName.Contains('\')) { Add-Problem $e.FullName 'path uses "\" instead of "/"' }
            $s = $e.Open(); $ms = New-Object IO.MemoryStream; $s.CopyTo($ms); $s.Dispose()
            Test-Entry $e.FullName $ms.ToArray() $true; $checked++
        }
    } finally { $z.Dispose() }
} elseif ($Path) {
    $base = (Get-Item -LiteralPath $Path).FullName.TrimEnd('\') + '\'
    foreach ($f in Get-ChildItem -LiteralPath $base -Recurse -File) {
        $rel = $f.FullName.Substring($base.Length).Replace('\','/')
        Test-Entry $rel ([IO.File]::ReadAllBytes($f.FullName)) $false; $checked++
    }
} else {
    # What git would commit: tracked files plus untracked files that are not ignored.
    $files = git -C $root ls-files --cached --others --exclude-standard
    if ($LASTEXITCODE -ne 0) { throw 'git ls-files failed' }
    foreach ($rel in $files) {
        if ($rel -eq 'tools/audit.ps1') { continue }   # holds the patterns themselves
        $full = Join-Path $root $rel
        if (-not (Test-Path -LiteralPath $full)) { continue }
        Test-Entry $rel ([IO.File]::ReadAllBytes($full)) $false; $checked++
    }
}

if ($problems.Count) {
    Write-Host "AUDIT FAILED ($($problems.Count) problem(s) in $checked file(s)):" -ForegroundColor Red
    $problems | ForEach-Object { Write-Host "  $_" }
    exit 1
}
Write-Host "Audit OK: $checked file(s) checked." -ForegroundColor Green
exit 0
