# Fetches a shared FFmpeg build for Windows into third_party\ffmpeg (headers, import libraries
# and DLLs; Blood only builds against files inside the package) and copies the DLLs beside
# vein.exe. Dev only, like dev-ffmpeg.sh on macOS.
#
#   pwsh -File scripts\dev-ffmpeg-win.ps1              # FFmpeg 9.x, LGPL (BtbN's builds)
#   pwsh -File scripts\dev-ffmpeg-win.ps1 -Major 10    # another major version
#   pwsh -File scripts\dev-ffmpeg-win.ps1 -License gpl # adds libx264 and libx265
#
# The major version should match the FFmpeg the macOS build uses (9: libavcodec 63), so both
# compile against the same API. BtbN publishes the two newest release branches; if the one
# asked for is gone, this lists what there is.
param(
    [int]$Major = 9,
    [ValidateSet('lgpl', 'gpl')][string]$License = 'lgpl'
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is many times faster without the bar

$root = Split-Path -Parent $PSScriptRoot
$dst = Join-Path $root 'third_party\ffmpeg'
# (GitHub redirects this to wherever the BtbN builds repository lives now.)
$release = Invoke-RestMethod 'https://api.github.com/repos/BtbN/FFmpeg-Builds/releases/latest' -Headers @{ 'User-Agent' = 'vein-dev' }
$assets = @($release.assets | Where-Object { $_.name -match "^ffmpeg-n(\d+)\.\d+-latest-win64-$License-shared-[\d.]+\.zip$" })
$asset = $assets | Where-Object { $_.name -match "^ffmpeg-n$Major\." } | Sort-Object name | Select-Object -Last 1
if (-not $asset) {
    throw "no FFmpeg $Major.x win64 $License shared build in BtbN's latest release. There is: $(($assets | ForEach-Object name) -join ', ')"
}

$tmp = Join-Path ([System.IO.Path]::GetTempPath()) "vein-ffmpeg-$([System.Guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Path $tmp | Out-Null
try {
    $zip = Join-Path $tmp $asset.name
    Write-Output "downloading $($asset.name) ($([math]::Round($asset.size / 1MB)) MB)"
    Invoke-WebRequest $asset.browser_download_url -OutFile $zip
    # The release's checksums file, when there is one, must agree with what arrived.
    $sums = $release.assets | Where-Object { $_.name -eq 'checksums.sha256' } | Select-Object -First 1
    if ($sums) {
        $sumsFile = Join-Path $tmp 'checksums.sha256'
        Invoke-WebRequest $sums.browser_download_url -OutFile $sumsFile
        $line = Get-Content -LiteralPath $sumsFile | Where-Object { $_.EndsWith("  $($asset.name)") } | Select-Object -First 1
        $want = if ($line) { ($line -split '\s+')[0].ToLower() } else { '' }
        $got = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
        if ($want -and $want -ne $got) { throw "checksum mismatch for $($asset.name): expected $want, got $got" }
    }
    Expand-Archive -LiteralPath $zip -DestinationPath $tmp
    $src = Get-ChildItem -LiteralPath $tmp -Directory | Select-Object -First 1
    foreach ($need in 'include\libavcodec\avcodec.h', 'lib\avcodec.lib', 'bin') {
        if (-not (Test-Path (Join-Path $src.FullName $need))) { throw "unexpected archive layout: $need is missing" }
    }
    if (Test-Path $dst) { Remove-Item -LiteralPath $dst -Recurse -Force }
    New-Item -ItemType Directory -Path $dst | Out-Null
    foreach ($dir in 'include', 'lib', 'bin') { Copy-Item (Join-Path $src.FullName $dir) (Join-Path $dst $dir) -Recurse }
    # vein.exe loads these from its own folder.
    Copy-Item (Join-Path $dst 'bin\*.dll') $root
    Write-Output "FFmpeg $($asset.name) is in $dst; its DLLs are copied to $root"
} finally {
    Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
}
