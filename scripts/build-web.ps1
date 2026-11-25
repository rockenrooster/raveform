# Builds the browser build (docs/WEB.md): Emscripten, Ninja, WebGL2, one thread.
#   scripts\build-web.ps1 [-Config release|debug] [-Clean] [-Emsdk <folder>]
# Output: build\web-<config>\site\, the whole site (index.html, raveform.js, raveform.wasm, the manifest, the icons, the sound
# bank in parts and Netlify's _headers): what scripts\serve-web.ps1 serves to the phones on this PC's networks and what Netlify
# publishes (docs/WEB.md; the room server's function is in web\netlify\, beside it).
param(
    [ValidateSet('release', 'debug')][string]$Config = 'release',
    [switch]$Clean,
    [string]$Emsdk = 'D:\Stuff\DevFolder\emsdk'  # (shared with GLOWTIDE's web build: read only, never reinstalled from here)
)
. "$PSScriptRoot\env.ps1"

$emscripten = Join-Path $Emsdk 'upstream\emscripten'
if (-not (Test-Path (Join-Path $emscripten 'emcc.py'))) { throw "No Emscripten SDK at $Emsdk (docs/WEB.md: emsdk install and activate)" }

$buildType = @{ release = 'Release'; debug = 'Debug' }[$Config]
$dir = Join-Path $RF_ROOT "build\web-$Config"
if ($Clean -and (Test-Path $dir)) { Remove-Item -Recurse -Force $dir }
New-Item -ItemType Directory -Force $dir | Out-Null
$ninja = (Get-Command ninja -ErrorAction Stop).Source

# The sound bank, baked here by the desktop tool and served beside the page (web/pre.js), so no phone bakes it (first, before the
# SDK's environment puts its own clang on the PATH).
. "$PSScriptRoot\audio-common.ps1"
$headless = Build-RfHeadless
& $headless --bake-cache (Join-Path $dir 'baked_audio.bin') | Out-Host
if ($LASTEXITCODE -ne 0) { throw "baking the sound bank failed ($LASTEXITCODE)" }

# The SDK's environment for this process only (its own Python, Node and LLVM).
& (Join-Path $Emsdk 'emsdk_env.ps1') *> $null
if (-not $env:EMSDK) { throw "emsdk_env.ps1 did not set up the environment" }

if (-not (Test-Path (Join-Path $dir 'build.ninja'))) {
    & $RF_CMAKE -S $RF_ROOT -B $dir -G Ninja "-DCMAKE_BUILD_TYPE=$buildType" "-DCMAKE_MAKE_PROGRAM=$ninja" `
        "-DCMAKE_TOOLCHAIN_FILE=$emscripten\cmake\Modules\Platform\Emscripten.cmake"
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed ($LASTEXITCODE)" }
}
& $RF_CMAKE --build $dir --parallel $RF_JOBS --target raveform_web  # at most 4 jobs (env.ps1 also confines the process tree)
if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }

# The icons (the home screen's and the tab's), from the iOS icon: one picture, several sizes.
$source = Join-Path $RF_ROOT 'ios\Assets.xcassets\AppIcon.appiconset\icon_1024.png'
Add-Type -AssemblyName System.Drawing
foreach ($size in 180, 192, 512) {
    $out = Join-Path $dir "icon-$size.png"
    if ((Test-Path $out) -and (Get-Item $out).LastWriteTime -ge (Get-Item $source).LastWriteTime) { continue }
    $img = [System.Drawing.Image]::FromFile($source)
    $bmp = New-Object System.Drawing.Bitmap $size, $size
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.DrawImage($img, 0, 0, $size, $size)
    $bmp.Save($out, [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose(); $img.Dispose()
}
# The site, from scratch: the page, the game, the icons, Netlify's headers, and the sound bank in parts under 8 MB (a CDN keeps
# small files best) named by the bank's hash (a browser keeps them for good: web/_headers; a new bank is new names), which
# bank.json lists for web/pre.js.
$site = Join-Path $dir 'site'
if (Test-Path $site) { Remove-Item -Recurse -Force $site }
New-Item -ItemType Directory -Force (Join-Path $site 'bank') | Out-Null
foreach ($f in 'index.html', 'manifest.webmanifest', 'raveform.js', 'raveform.wasm', 'icon-180.png', 'icon-192.png', 'icon-512.png') {
    Copy-Item (Join-Path $dir $f) $site
}
Copy-Item (Join-Path $RF_ROOT 'web\_headers') $site
$bankFile = Join-Path $dir 'baked_audio.bin'
$bank = [System.IO.File]::ReadAllBytes($bankFile)
$hash = (Get-FileHash -Algorithm SHA256 $bankFile).Hash.Substring(0, 16).ToLowerInvariant()
$parts = @()
for ($at = 0; $at -lt $bank.Length; $at += 8MB) {
    $n = [Math]::Min(8MB, $bank.Length - $at)
    $piece = New-Object byte[] $n
    [Array]::Copy($bank, $at, $piece, 0, $n)
    $name = "bank/$hash-$($parts.Count).bin"
    [System.IO.File]::WriteAllBytes((Join-Path $site $name), $piece)
    $parts += $name
}
[ordered]@{ bytes = $bank.Length; parts = $parts } | ConvertTo-Json | Set-Content -Encoding ascii (Join-Path $site 'bank.json')
$wasm = Get-Item (Join-Path $site 'raveform.wasm')
Write-Host ("[build] {0} (raveform.wasm {1:N1} MB, sound bank {2:N1} MB in {3} parts)" -f $site, ($wasm.Length / 1MB), ($bank.Length / 1MB), $parts.Count)
