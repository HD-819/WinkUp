param(
    [string]$Version = "",
    [string]$Notes = "WinkUp v1.5.0：下架 macOS 版本、推出原生 Linux 版、全量修复 OneNote/Office/PDF/Electron 取词兼容，并全量优化内存占用。",
    [switch]$Deploy
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$verHeader = Join-Path $root "src\version.h"
$linuxVerHeader = Join-Path $root "linux\src\version.h"
$setupSrc = Join-Path $root "dist\WinkUp_Setup.exe"
$linuxDebSrc = Join-Path $root "dist\WinkUp_Linux_x86_64.deb"
$linuxTarSrc = Join-Path $root "dist\WinkUp_Linux_x86_64.tar.gz"
$pubDir = Join-Path $root "update_worker\public"
$setupDst = Join-Path $pubDir "WinkUp_Setup.exe"
$linuxDebDst = Join-Path $pubDir "WinkUp_Linux_x86_64.deb"
$linuxTarDst = Join-Path $pubDir "WinkUp_Linux_x86_64.tar.gz"
$manifestPath = Join-Path $pubDir "latest.json"

$headerContent = Get-Content -Raw $verHeader
if (-not $Version) {
    if ($headerContent -match 'WINKUP_VERSION_STR\s+"([^"]+)"') {
        $Version = $Matches[1]
    } else {
        throw "无法从 src\version.h 读取版本号"
    }
} else {
    $parts = $Version.TrimStart('v', 'V').Split('.')
    $maj = if ($parts.Count -ge 1) { [int]$parts[0] } else { 1 }
    $min = if ($parts.Count -ge 2) { [int]$parts[1] } else { 0 }
    $pat = if ($parts.Count -ge 3) { [int]$parts[2] } else { 0 }
    $Version = "$maj.$min.$pat"
    $newHeader = @"
#pragma once

#define WINKUP_VER_MAJOR $maj
#define WINKUP_VER_MINOR $min
#define WINKUP_VER_PATCH $pat

#define WINKUP_VERSION_STR "$Version"
#define WINKUP_VERSION_WSTR L"$Version"
#define WINKUP_VERSION_RC_STR "$Version.0"
"@
    [IO.File]::WriteAllText($verHeader, $newHeader, [Text.UTF8Encoding]::new($false))
    if (Test-Path (Split-Path -Parent $linuxVerHeader)) {
        [IO.File]::WriteAllText($linuxVerHeader, $newHeader, [Text.UTF8Encoding]::new($false))
    }
    Write-Host "[OK] Synced version headers -> v$Version"
}

$repoSiteHtml = Join-Path $root "website\index.html"
if (Test-Path $repoSiteHtml) {
    $html = [IO.File]::ReadAllText($repoSiteHtml, [Text.UTF8Encoding]::new($false))
    $updatedHtml = [regex]::Replace($html, 'v\d+\.\d+\.\d+', "v$Version")
    if ($updatedHtml -ne $html) {
        [IO.File]::WriteAllText($repoSiteHtml, $updatedHtml, [Text.UTF8Encoding]::new($false))
        Write-Host "[OK] Synced website\index.html -> v$Version"
    }
}

$readmePath = Join-Path $root "README.md"
if (Test-Path $readmePath) {
    $rm = [IO.File]::ReadAllText($readmePath, [Text.UTF8Encoding]::new($false))
    $updatedRm = [regex]::Replace($rm, 'v\d+\.\d+\.\d+', "v$Version")
    if ($updatedRm -ne $rm) {
        [IO.File]::WriteAllText($readmePath, $updatedRm, [Text.UTF8Encoding]::new($false))
        Write-Host "[OK] Synced README.md -> v$Version"
    }
}

New-Item -ItemType Directory -Force -Path $pubDir | Out-Null

$sha256 = ""
if (Test-Path $setupSrc) {
    Copy-Item -Force $setupSrc $setupDst
    $sha256 = (Get-FileHash -Path $setupDst -Algorithm SHA256).Hash.ToLowerInvariant()
}
if (Test-Path $linuxDebSrc) { Copy-Item -Force $linuxDebSrc $linuxDebDst }
if (Test-Path $linuxTarSrc) { Copy-Item -Force $linuxTarSrc $linuxTarDst }

$today = (Get-Date).ToString("yyyy-MM-dd")
$manifest = [ordered]@{
    version       = $Version
    released_at   = $today
    notes         = $Notes
    download_url  = "https://update.winkup.funcdle.win/WinkUp_Setup.exe"
    sha256        = $sha256
    linux_deb_url = "https://update.winkup.funcdle.win/WinkUp_Linux_x86_64.deb"
    linux_tar_url = "https://update.winkup.funcdle.win/WinkUp_Linux_x86_64.tar.gz"
}
$jsonText = $manifest | ConvertTo-Json -Depth 4
[IO.File]::WriteAllText($manifestPath, $jsonText, [Text.UTF8Encoding]::new($false))
Write-Host "[OK] Updated manifest: $manifestPath (v$Version)"

if ($Deploy) {
    Push-Location (Join-Path $root "update_worker")
    try {
        npx wrangler deploy
        if ($LASTEXITCODE -ne 0) { throw "wrangler deploy (winkup-update) failed" }
    } finally {
        Pop-Location
    }

    Push-Location (Join-Path $root "website")
    try {
        npx wrangler deploy
        if ($LASTEXITCODE -ne 0) { throw "wrangler deploy (winkup) failed" }
    } finally {
        Pop-Location
    }

    if (Get-Command gh -ErrorAction SilentlyContinue) {
        $tag = "v$Version"
        $assets = @()
        if (Test-Path $setupDst)    { $assets += $setupDst }
        if (Test-Path $linuxDebDst) { $assets += $linuxDebDst }
        if (Test-Path $linuxTarDst) { $assets += $linuxTarDst }
        if ($assets.Count -gt 0) {
            gh release upload $tag @assets --clobber -R HD-819/WinkUp
        }
    }
}
