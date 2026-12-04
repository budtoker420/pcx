# Checks PCX's Direct3D 11 renderer on this PC's graphics card against the
# software (reference) renderer. Runs one of your games twice without a
# window, then compares the screenshots and VRAM images pixel by pixel.
#
#   tools\gpucheck.ps1 -Disc "games\ps1\Tekken 3\Tekken 3.cue"
#   tools\gpucheck.ps1 -Disc <cue> -Frames 3000 -Every 100 -Scale 1 -Adapter auto
#
# Prints the graphics card PCX used and how many pixels match. Nothing from
# the run (screenshots, logs, saves) is kept in the repo: it goes to a
# temporary folder that is deleted afterwards unless -Keep is given.
param(
    [Parameter(Mandatory)][string]$Disc,
    [int]$Frames = 3000,
    [int]$Every = 100,
    [int]$Scale = 1,
    [string]$Adapter = 'auto',
    [string]$Exe,
    [switch]$Keep
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (-not $Exe) { $Exe = Join-Path $root 'build\pcx.exe' }
$Exe = (Resolve-Path -LiteralPath $Exe).Path
$Disc = (Resolve-Path -LiteralPath $Disc).Path
$work = Join-Path ([IO.Path]::GetTempPath()) ("pcx-gpucheck-" + [Guid]::NewGuid().ToString('N').Substring(0, 8))

function Invoke-Run([string]$renderer) {
    $dir = Join-Path $work $renderer
    New-Item -ItemType Directory -Force $dir | Out-Null
    Copy-Item -LiteralPath $Exe (Join-Path $dir 'pcx.exe')
    # Draw instantly: the two renderers estimate GPU drawing time differently,
    # which would shift game timing and make frames differ for that reason only.
    $env:PSX_GPU_INSTANT = '1'
    $runArgs = @("`"$Disc`"", '--fast', '--frames', $Frames, '--shot', $Every,
              '--renderer', $renderer, '--scale', $Scale)
    if ($renderer -eq 'hardware') { $runArgs += @('--adapter', $Adapter) }
    $p = Start-Process (Join-Path $dir 'pcx.exe') -ArgumentList $runArgs -WorkingDirectory $dir -Wait -PassThru
    Remove-Item Env:\PSX_GPU_INSTANT
    $logs = Get-ChildItem (Join-Path $dir 'logs') -Directory | Select-Object -First 1
    if ($p.ExitCode -ne 0 -or -not $logs) { throw "The $renderer run failed (exit code $($p.ExitCode))." }
    return $logs.FullName
}

# Pixel comparison of two uncompressed BMPs, compiled once (a PowerShell loop
# over millions of pixels would take minutes).
Add-Type -TypeDefinition @"
public static class PcxBmp {
    public static long[] Compare(string pa, string pb) {
        byte[] a = System.IO.File.ReadAllBytes(pa), b = System.IO.File.ReadAllBytes(pb);
        int offA = System.BitConverter.ToInt32(a, 10), offB = System.BitConverter.ToInt32(b, 10);
        int w = System.BitConverter.ToInt32(a, 18), h = System.Math.Abs(System.BitConverter.ToInt32(a, 22));
        int bpp = System.BitConverter.ToInt16(a, 28) / 8;
        if (w != System.BitConverter.ToInt32(b, 18) || h != System.Math.Abs(System.BitConverter.ToInt32(b, 22))
            || bpp != System.BitConverter.ToInt16(b, 28) / 8) return null;
        int row = ((w * bpp * 8 + 31) / 32) * 4;
        long diff = 0;
        for (int r = 0; r < h; r++)
            for (int c = 0; c < w; c++) {
                int ia = offA + r * row + c * bpp, ib = offB + r * row + c * bpp;
                for (int k = 0; k < bpp; k++) if (a[ia + k] != b[ib + k]) { diff++; break; }
            }
        return new long[] { diff, (long)w * h };
    }
}
"@

try {
    Write-Host "Running the hardware renderer ($Frames frames)..."
    $hw = Invoke-Run 'hardware'
    Write-Host "Running the software renderer ($Frames frames)..."
    $sw = Invoke-Run 'software'

    $line = Get-ChildItem $hw -Filter *.log | Select-Object -First 1 | Get-Content |
        Select-String 'd3d11: using' | Select-Object -First 1
    Write-Host ''
    if ($line) { Write-Host ("Graphics: " + ($line.Line -replace '^.*d3d11: using ', '')) }
    else { Write-Host 'Graphics: Direct3D 11 was not used (the software fallback ran instead).' -ForegroundColor Yellow }

    $rows = @()
    foreach ($kind in 'shot', 'vram') {
        $same = 0; $n = 0; $skipped = 0; $diffPx = 0; $totalPx = 0
        foreach ($f in Get-ChildItem $hw -Filter "${kind}_*.bmp") {
            $other = Join-Path $sw $f.Name
            if (-not (Test-Path -LiteralPath $other)) { $skipped++; continue }
            $r = [PcxBmp]::Compare($f.FullName, $other)
            if (-not $r) { $skipped++; continue }
            $n++; if ($r[0] -eq 0) { $same++ }
            $diffPx += $r[0]; $totalPx += $r[1]
        }
        $pct = if ($totalPx) { 100.0 * ($totalPx - $diffPx) / $totalPx } else { 0 }
        $rows += [pscustomobject]@{
            Images = $kind; Compared = $n; Identical = $same; 'Pixels matching %' = [Math]::Round($pct, 4); 'Not comparable' = $skipped
        }
    }
    $rows | Format-Table -AutoSize | Out-String | Write-Host
    # The verdict uses what is on screen. VRAM images are for information: the
    # hardware renderer copies GPU-drawn areas back to the CPU's copy of VRAM
    # only when the game reads them, so off-screen areas may differ there.
    $shot = $rows | Where-Object Images -eq 'shot'
    if ($shot.Compared -gt 0 -and $shot.'Pixels matching %' -ge 99.99) {
        Write-Host 'PASS: the graphics card draws the same as the reference renderer.' -ForegroundColor Green
        $code = 0
    } else {
        Write-Host 'CHECK: the images differ. Run again with -Keep and send the numbers above.' -ForegroundColor Yellow
        $code = 1
    }
} finally {
    if ($Keep) { Write-Host "Run folders kept in $work" } else { Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue }
}
exit $code
