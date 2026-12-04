# Build the 3DS port (development build), run it in Azahar with scripted input, then verify what it drew.
#
#   powershell -File tools\verify_run.ps1 [-Seconds 90] [-Inputs "25000 25250 4000;40000 40250 4000"] [-Trace 0] [-Launch <file>] [-Extra "fastskin 0"]
#   Inputs: "<from_ms> <to_ms> <psp_buttons_hex>" entries separated by ';'
#   (PSP buttons: 4000 cross, 2000 circle, 8 start, 10 up, 40 down, 80 left, 20 right)
#
# Outputs (under work\verify):
#   shots\*.png      top-screen screenshots every 150 frames (taken from the GPU render target)
#   texcheck\        report.txt + side-by-side PNGs for any texture that differs from the game files
#   log.txt          the runtime log
# Exit code 1 if any texture MISMATCH was found or the runtime hit a FATAL error.
param(
    [int]$Seconds = 90,
    [string]$Inputs = "25000 25250 4000;40000 40250 4000;48000 48250 40;50000 50250 4000",
    [int]$Trace = 0,
    [string]$Launch = '',         # default: port\invizimals_dev.3dsx (make DEV=1: log and test aids); or an installed .cia's .app file
    [string]$Extra = ''           # extra debug.txt lines, ';'-separated (e.g. "fastskin 0;gxtile 0")
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$sd = "$env:APPDATA\Azahar\sdmc\3ds\invizimals"
$out = "$root\work\verify"

# --- build
$env:MSYSTEM = 'MSYS'
& C:\devkitPro\msys2\usr\bin\bash.exe -lc "cd '$($root -replace '\\','/' -replace '^C:','/c')/port' && export DEVKITPRO=/opt/devkitpro DEVKITARM=/opt/devkitpro/devkitARM && export PATH=/opt/devkitpro/tools/bin:/opt/devkitpro/devkitARM/bin:`$PATH && make -j8 DEV=1 2>&1 | grep -E 'error|built'; exit `${PIPESTATUS[0]}"
if ($LASTEXITCODE -ne 0 -or -not (Test-Path "$root\port\invizimals_dev.3dsx")) { throw "build failed" }

# --- configure debug options and scripted input on the emulated SD card
$dbg = "shots 150`ntexcheck 1`nprof 1"
if ($Trace -gt 0) { $dbg += "`ntrace $Trace" }
foreach ($x in ($Extra -split ';')) { if ($x) { $dbg += "`n$x" } }
$dbg | Out-File -Encoding ascii "$sd\debug.txt"
($Inputs -split ';') | Out-File -Encoding ascii "$sd\autoinput.txt"
Remove-Item "$sd\shot_*.bmp", "$sd\tex_*.bmp", "$sd\rtt_*.raw" -ErrorAction SilentlyContinue
Remove-Item "$sd\texcheck" -Recurse -ErrorAction SilentlyContinue

# --- run
if (-not $Launch) { $Launch = "$root\port\invizimals_dev.3dsx" }
$p = Start-Process "C:\Program Files\Azahar\azahar.exe" -ArgumentList "`"$Launch`"" -PassThru
Start-Sleep $Seconds
$null = $p.CloseMainWindow(); Start-Sleep 3
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }

# --- collect
Remove-Item $out -Recurse -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$out\shots" | Out-Null
Copy-Item "$sd\log.txt" "$out\log.txt"
if (Get-ChildItem "$sd\rtt_*.raw" -ErrorAction SilentlyContinue) {    # render-to-texture dumps (RGBA, see gpu_3ds.c)
    New-Item -ItemType Directory -Force "$out\rtt" | Out-Null
    Move-Item "$sd\rtt_*.raw" "$out\rtt"
}
foreach ($b in Get-ChildItem "$sd\shot_*.bmp") {
    ffmpeg -hide_banner -loglevel error -y -i $b.FullName "$out\shots\$($b.BaseName).png"
}
$fail = $false
if (Test-Path "$sd\texcheck") {
    python -I "$root\tools\texcheck.py" "$sd\texcheck" "$root\work\mpak" "$out\texcheck" | Select-String -NotMatch '^OK'
    if (Select-String -Path "$out\texcheck\report.txt" -Pattern '^MISMATCH' -Quiet) { $fail = $true }
}
$fatal = Select-String -Path "$out\log.txt" -Pattern 'FATAL'
if ($fatal) { $fatal | ForEach-Object { $_.Line }; $fail = $true }
Select-String -Path "$out\log.txt" -Pattern 'status:' | Select-Object -Last 1 | ForEach-Object { $_.Line }
"screenshots: $((Get-ChildItem "$out\shots").Count) in $out\shots"
if ($fail) { "VERIFY: FAILED"; exit 1 } else { "VERIFY: OK" }
