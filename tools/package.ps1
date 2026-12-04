# Builds a release zip of PCX: pcx-<version>-win64.zip in dist\.
#
#   tools\package.ps1 -Version 0.1.0
#
# Always rebuilds first, so the zip never holds a stale exe, then audits the
# source tree and the finished zip (tools\audit.ps1); any audit failure
# deletes the zip. Entries get a fixed date and "/" separators, so the same
# sources give the same zip.
param(
    [Parameter(Mandatory)][ValidatePattern('^\d+\.\d+\.\d+([-.][0-9A-Za-z.]+)?$')][string]$Version
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

& "$PSScriptRoot\audit.ps1"
if ($LASTEXITCODE -ne 0) { throw 'Source audit failed; nothing packaged.' }

cmd /c (Join-Path $root 'build.bat')
if ($LASTEXITCODE -ne 0) { throw 'Build failed; nothing packaged.' }

# What ships: the program, its documentation and an empty game folder layout.
$entries = [ordered]@{
    'pcx.exe'       = 'build\pcx.exe'
    'README.md'     = 'README.md'
    'LICENSE'       = 'LICENSE'
    'NOTICE.md'     = 'NOTICE.md'
    'docs/LEGAL.md' = 'docs\LEGAL.md'
}
$emptyDirs = @('games/ps1/', 'games/ps2/')
foreach ($k in $entries.Keys) {
    if (-not (Test-Path -LiteralPath $entries[$k])) { throw "Missing $($entries[$k])" }
}

New-Item -ItemType Directory -Force dist | Out-Null
$zipPath = Join-Path $root "dist\pcx-$Version-win64.zip"
if (Test-Path $zipPath) { Remove-Item $zipPath -Confirm:$false }

Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$fixed = [DateTimeOffset]::new(2026, 1, 1, 0, 0, 0, [TimeSpan]::Zero)
$fs = [IO.File]::Open($zipPath, 'CreateNew')
$zip = [IO.Compression.ZipArchive]::new($fs, 'Create')
try {
    foreach ($d in $emptyDirs) { $zip.CreateEntry($d).LastWriteTime = $fixed }
    foreach ($k in $entries.Keys) {
        $e = $zip.CreateEntry($k, 'Optimal')
        $e.LastWriteTime = $fixed
        $out = $e.Open()
        try { $b = [IO.File]::ReadAllBytes((Join-Path $root $entries[$k])); $out.Write($b, 0, $b.Length) }
        finally { $out.Dispose() }
    }
} finally { $zip.Dispose(); $fs.Dispose() }

& "$PSScriptRoot\audit.ps1" -Zip $zipPath
if ($LASTEXITCODE -ne 0) {
    Remove-Item $zipPath -Confirm:$false
    throw 'Release audit failed; zip deleted.'
}
$hash = (Get-FileHash $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
Write-Host "Packaged $zipPath"
Write-Host "SHA-256 $hash"
