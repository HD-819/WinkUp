param(
    [string]$Version = "",
    [string]$Notes = "WinkUp v1.2.0：轻量化全局划词翻译、本地轻量 OCR 截图识别、多语种离线词典、生词本备注与自定义文件夹分类、个性化实时预览、多源自然 TTS 发音与一键检查更新。",
    [switch]$Deploy
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$verHeader = Join-Path $root "src\version.h"
$setupSrc = Join-Path $root "dist\WinkUp_Setup.exe"
$pubDir = Join-Path $root "update_worker\public"
$setupDst = Join-Path $pubDir "WinkUp_Setup.exe"
$manifestPath = Join-Path $pubDir "latest.json"

# Single source of truth: read version from src\version.h when -Version is omitted
$headerContent = Get-Content -Raw $verHeader
if (-not $Version) {
    if ($headerContent -match 'WINKUP_VERSION_STR\s+"([^"]+)"') {
        $Version = $Matches[1]
    } else {
        throw "无法从 src\version.h 读取版本号"
    }
} else {
    # Sync version back into src\version.h when explicitly specified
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
    Write-Host "[OK] Synced src\version.h -> v$Version"
}

# Keep companion website version label in sync if present
$siteHtml = "C:\Users\HarrizDevis\Desktop\winkup_website\index.html"
if (Test-Path $siteHtml) {
    $html = [IO.File]::ReadAllText($siteHtml, [Text.UTF8Encoding]::new($false))
    $updatedHtml = [regex]::Replace($html, 'v\d+\.\d+\.\d+', "v$Version")
    if ($updatedHtml -ne $html) {
        [IO.File]::WriteAllText($siteHtml, $updatedHtml, [Text.UTF8Encoding]::new($false))
        Write-Host "[OK] Synced winkup_website\index.html -> v$Version"
    }
}

if (-not (Test-Path $setupSrc)) {
    throw "未找到安装包: $setupSrc，请先运行 build.bat 和 installer\build_installer.bat"
}

New-Item -ItemType Directory -Force -Path $pubDir | Out-Null
Copy-Item -Force $setupSrc $setupDst

$sha256 = (Get-FileHash -Path $setupDst -Algorithm SHA256).Hash.ToLowerInvariant()
$today = (Get-Date).ToString("yyyy-MM-dd")

$manifest = [ordered]@{
    version      = $Version
    released_at  = $today
    notes        = $Notes
    download_url = "https://update.winkup.funcdle.win/WinkUp_Setup.exe"
    sha256       = $sha256
}

$jsonText = $manifest | ConvertTo-Json -Depth 4
[IO.File]::WriteAllText($manifestPath, $jsonText, [Text.UTF8Encoding]::new($false))
Write-Host "[OK] Updated manifest: $manifestPath (v$Version, sha256=$sha256)"

if ($Deploy) {
    Push-Location (Join-Path $root "update_worker")
    try {
        npx wrangler deploy
        if ($LASTEXITCODE -ne 0) { throw "wrangler deploy (winkup-update) failed" }
    } finally {
        Pop-Location
    }

    # Also keep companion website (winkup.funcdle.win) installer & version in sync
    $siteDir = "C:\Users\HarrizDevis\Desktop\winkup_website"
    $siteCfg = "C:\Users\HarrizDevis\.gemini\antigravity\brain\792e5741-1f3d-4ef5-a4a4-0b03b08f7a5a\scratch\winkup_site_wrangler.jsonc"
    if ((Test-Path $siteDir) -and (Test-Path $siteCfg)) {
        Copy-Item -Force $setupSrc (Join-Path $siteDir "WinkUp_Setup.exe")
        npx wrangler deploy -c $siteCfg
        if ($LASTEXITCODE -ne 0) { throw "wrangler deploy (winkup) failed" }
    }
}
