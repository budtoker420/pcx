# Builds a shareable PCX release: release\PCX-v<version>.zip.
#
#   tools\package.ps1
#
# The version comes from runtime\version.h (bump it there only). Always
# rebuilds first, so the zip never holds a stale exe, then audits the source
# tree and the finished zip (tools\audit.ps1); any audit failure deletes the
# zip. Entries get a fixed date and "/" separators, so the same sources give
# the same zip.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$v = Get-Content runtime\version.h | Select-String '#define PCX_VERSION_(MAJOR|MINOR|PATCH) (\d+)' |
    ForEach-Object { $_.Matches[0].Groups[2].Value }
if ($v.Count -ne 3) { throw 'Could not read the version from runtime\version.h.' }
$Version = $v -join '.'
$name = "PCX-v$Version"
Write-Host "Packaging $name"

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

New-Item -ItemType Directory -Force release | Out-Null
$zipPath = Join-Path $root "release\$name.zip"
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
