# Serves the browser build to phones on this PC's private networks (docs/WEB.md): a phone on the same Wi-Fi opens one of the
# printed addresses in Safari or Chrome. Listens on each private network's address and on this PC itself, never on a public one.
#   scripts\serve-web.ps1 [-Config release|debug] [-Port 8080] [-ThisPcOnly]
# (-ThisPcOnly: http://localhost only, for a test in this PC's own browser.) The server is scripts\serve_web.mjs, on Node, which
# this PC's firewall already lets accept connections (nothing in the firewall changes).
param(
    [ValidateSet('release', 'debug')][string]$Config = 'release',
    [int]$Port = 8080,
    [switch]$ThisPcOnly
)
. "$PSScriptRoot\env.ps1"

$dir = Join-Path $RF_ROOT "build\web-$Config\site"  # (the site as Netlify gets it; its room server too: docs/WEB.md)
if (-not (Test-Path (Join-Path $dir 'raveform.wasm'))) { throw "No browser build in $dir (run scripts\build-web.ps1 first)" }
$node = (Get-Command node -ErrorAction Stop).Source

$addresses = @('127.0.0.1')
if (-not $ThisPcOnly) {
    $private = Get-NetConnectionProfile -ErrorAction SilentlyContinue | Where-Object { $_.NetworkCategory -ne 'Public' } |
        Select-Object -ExpandProperty InterfaceAlias
    $lan = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
        Where-Object { $_.InterfaceAlias -in $private -and $_.IPAddress -notlike '169.254.*' } | Select-Object -ExpandProperty IPAddress
    if (-not $lan) { Write-Warning "No private network on this PC: only this PC can open the game" }
    $addresses += $lan
}
Write-Host "RAVEFORM in the browser:"
foreach ($a in $addresses) { Write-Host ("  http://{0}:{1}/{2}" -f $a, $Port, $(if ($a -eq '127.0.0.1') { '   (this PC)' } else { '' })) }
& $node (Join-Path $PSScriptRoot 'serve_web.mjs') $dir $Port @addresses
