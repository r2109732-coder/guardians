# make_package.ps1 [-Dest folder]: assembles Halo 5 on our own host:
#   Guardians.exe            our host (src\guardians-host.exe) - the launcher, the loader, the console's system
#   guardians-engine.dll     our graphics engine (..\guardians-engine\src)
#   data\bin\avcodec-63.dll, avutil-61.dll   our minimal FFmpeg (XMA decoding; ..\third_party\build-ffmpeg.sh) if built
#   data\guardians.ini       the settings: the first time from the test copy's (the game's exe, display, HDR, name)
#   LICENSE.txt, data\bin\*-COPYING*.txt   the licenses (ours, FFmpeg's, MinGW's thread runtime's)
# -Clean: a package for other people (a release): settings start empty, nothing comes over from the test copy.
# Saves, logs and caches stay in data\ as they are. Files are replaced only when the game is not running from there.
param([string]$Dest = (Join-Path $PSScriptRoot '..\Guardians-own'), [switch]$Clean)
$ErrorActionPreference = 'Stop'
$rt = Resolve-Path (Join-Path $PSScriptRoot '..')
New-Item -ItemType Directory -Force $Dest, "$Dest\data", "$Dest\data\bin", "$Dest\data\logs", "$Dest\data\cache" | Out-Null
$Dest = (Resolve-Path $Dest).Path
$running = Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path.StartsWith($Dest, [StringComparison]::OrdinalIgnoreCase) }
if ($running) { throw "the game is running from $Dest (process $($running.Id)): not replacing its files" }

$files = @(
    @{ From = "$rt\guardians-host\src\guardians-host.exe"; To = "$Dest\Guardians.exe" },
    @{ From = "$rt\guardians-engine\src\guardians-engine.dll"; To = "$Dest\guardians-engine.dll" }
)
$ff = "$rt\third_party\ffmpeg-build\bin"
foreach ($n in 'avcodec-63.dll', 'avutil-61.dll', 'libwinpthread-1.dll') {   # avutil needs MinGW's thread runtime
    if (Test-Path "$ff\$n") { $files += @{ From = "$ff\$n"; To = "$Dest\data\bin\$n" } }
    else { "note: $n is not built yet (third_party\build-ffmpeg.sh): XMA sounds stay silent without it" }
}
# the licenses go with the files they cover (build-ffmpeg.sh puts FFmpeg's and winpthreads' next to the DLLs)
foreach ($n in 'FFmpeg-COPYING.LGPLv2.1.txt', 'winpthreads-COPYING.txt') {
    if (Test-Path "$ff\$n") { $files += @{ From = "$ff\$n"; To = "$Dest\data\bin\$n" } }
}
if (Test-Path "$rt\LICENSE") { $files += @{ From = "$rt\LICENSE"; To = "$Dest\LICENSE.txt" } }
foreach ($f in $files) {
    Copy-Item $f.From $f.To -Force
    "{0,-60} {1,10:N0} bytes" -f $f.To.Substring($Dest.Length + 1), (Get-Item $f.To).Length
}

# settings: ours from now on; the first time, the keys we use come over from the test copy
$ini = "$Dest\data\guardians.ini"
if (-not (Test-Path $ini)) {
    $src = "$rt\Guardians-rt\data\guardians.ini"
    $keep = @{ 'launcher' = @('game', 'display', 'player_name', 'hdr_peak', 'hdr_paper_white', 'hdr_black'); 'title-0d174c79' = @('exe', 'folder', 'hdr') }
    $out = New-Object System.Collections.Generic.List[string]
    $sec = ''
    $vals = @{}
    if (-not $Clean -and (Test-Path $src)) {
        foreach ($l in (Get-Content -Encoding Unicode $src)) {
            if ($l -match '^\[(.+)\]$') { $sec = $Matches[1].ToLower(); continue }
            if ($l -match '^([^=]+)=(.*)$' -and $keep.ContainsKey($sec) -and $keep[$sec] -contains $Matches[1].ToLower()) {
                $vals["$sec/$($Matches[1].ToLower())"] = $Matches[2]
            }
        }
    }
    foreach ($s in 'launcher', 'title-0d174c79') {
        $out.Add("[$s]")
        foreach ($k in $keep[$s]) { if ($vals.ContainsKey("$s/$k")) { $out.Add("$k=$($vals["$s/$k"])") } }
        $out.Add('')
    }
    [System.IO.File]::WriteAllLines($ini, $out, (New-Object System.Text.UnicodeEncoding($false, $true)))
    "data\guardians.ini written ($($vals.Count) settings from the test copy)"
}
"package: $Dest"
