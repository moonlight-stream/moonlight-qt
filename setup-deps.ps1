$ErrorActionPreference = 'Stop'

$TargetDir = Join-Path $PSScriptRoot "libs\windows"
$Assets = [ordered]@{
    "https://github.com/moonlight-stream/moonlight-qt-deps/releases/download/v28/Windows-x64.zip"   = "25ea03d59beb704379bbf9f28d630e985772bd33b82504b3cc699b45998fadc1"
    "https://github.com/moonlight-stream/moonlight-qt-deps/releases/download/v28/Windows-ARM64.zip" = "6b8cc50d110f13b3e2dd4d106cb8f89e3ffe25f5ce806648917907ec3fecfe89"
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