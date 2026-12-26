$ErrorActionPreference = 'Stop'

$TargetDir = Join-Path $PSScriptRoot "libs\windows"
$Assets = [ordered]@{
    "https://github.com/moonlight-stream/moonlight-qt-deps/releases/download/v27/Windows-x64.zip"   = "7ddf7857275f602fe342854a5ef458d0bddbca7a6dc409d266475149dff2ef59"
    "https://github.com/moonlight-stream/moonlight-qt-deps/releases/download/v27/Windows-ARM64.zip" = "336ac0bbfd1df94b16bb3f69cac6bdcf0e40439f1c5d8717cef0dc2fab074416"
}

if (Test-Path $TargetDir) {
    Write-Host "Cleaning target directory..." -ForegroundColor Cyan
    Remove-Item -Path "$TargetDir\*" -Recurse -Force
} else {
    New-Item -ItemType Directory -Path $TargetDir | Out-Null
}

foreach ($Url in $Assets.Keys) {
    $ExpectedHash = $Assets[$Url]
    $AssetName = Split-Path -Leaf $Url
    $ArchivePath = Join-Path $env:TEMP $AssetName

    Write-Host "Downloading $AssetName..." -ForegroundColor Cyan
    curl.exe -s -L -f -o "$ArchivePath" "$Url"
    if ($LASTEXITCODE -ne 0) {
        if (Test-Path $ArchivePath) {
            Remove-Item $ArchivePath -Force
        }
        exit $LASTEXITCODE
    }

    Write-Host "Verifying $AssetName..." -ForegroundColor Cyan
    $ActualHash = (Get-FileHash -Path $ArchivePath -Algorithm SHA256).Hash
    if ($ActualHash -ine $ExpectedHash) {
        Remove-Item $ArchivePath -Force
        Write-Host "Error: SHA256 mismatch for ${AssetName}: expected $($ExpectedHash.ToLowerInvariant()), got $($ActualHash.ToLowerInvariant())" -ForegroundColor Red
        exit 1
    }

    Write-Host "Extracting $AssetName..." -ForegroundColor Cyan
    Expand-Archive -Path $ArchivePath -DestinationPath $TargetDir -Force
    Remove-Item $ArchivePath
}

Write-Host "Dependencies successfully deployed" -ForegroundColor Green