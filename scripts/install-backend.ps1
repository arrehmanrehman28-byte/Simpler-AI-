# Downloads the latest prebuilt Windows x64 llama-server.exe from ggml-org/llama.cpp
# into %USERPROFILE%\.simpler-ai\bin (or $env:SIMPLER_HOME\bin).
#
# Usage:
#   .\scripts\install-backend.ps1          # CPU (AVX2)
#   .\scripts\install-backend.ps1 -Vulkan  # Vulkan GPU (NVIDIA / AMD / Intel)

param(
    [switch]$Vulkan
)

$ErrorActionPreference = "Stop"
$SimplerHome = if ($env:SIMPLER_HOME) { $env:SIMPLER_HOME } else { Join-Path $env:USERPROFILE ".simpler-ai" }
$BinDir = Join-Path $SimplerHome "bin"
New-Item -ItemType Directory -Force -Path $BinDir | Out-Null

$Pattern = if ($Vulkan) { "bin-win-vulkan-x64\.zip$" } else { "bin-win-cpu-x64\.zip$" }
Write-Host "Fetching latest ggml-org/llama.cpp release metadata..."
$Release = Invoke-RestMethod -Uri "https://api.github.com/repos/ggml-org/llama.cpp/releases/latest" -Headers @{ "User-Agent" = "Simpler-AI" }
$Asset = $Release.assets | Where-Object { $_.name -match $Pattern } | Select-Object -First 1

if (-not $Asset -and -not $Vulkan) {
    $Asset = $Release.assets | Where-Object { $_.name -match "bin-win-avx2-x64\.zip$" } | Select-Object -First 1
}
if (-not $Asset) {
    throw "Could not find a matching Windows x64 asset ($Pattern) in release $($Release.tag_name). Download llama.cpp manually from https://github.com/ggml-org/llama.cpp/releases"
}

$TmpZip = Join-Path $env:TEMP ("llama-cpp-" + $Asset.name)
$TmpDir = Join-Path $env:TEMP ("llama-cpp-extract-" + [System.Guid]::NewGuid().ToString("N"))

try {
    Write-Host "Downloading $($Asset.name)..."
    Invoke-WebRequest -Uri $Asset.browser_download_url -OutFile $TmpZip -UseBasicParsing
    New-Item -ItemType Directory -Force -Path $TmpDir | Out-Null
    Expand-Archive -Path $TmpZip -DestinationPath $TmpDir -Force

    $Server = Get-ChildItem -Path $TmpDir -Recurse -Filter "llama-server.exe" | Select-Object -First 1
    if (-not $Server) {
        throw "llama-server.exe not found inside $($Asset.name)"
    }
    Copy-Item -Path (Join-Path $Server.DirectoryName "llama-server.exe") -Destination $BinDir -Force
    Get-ChildItem -Path $Server.DirectoryName -Filter "*.dll" | ForEach-Object {
        Copy-Item -Path $_.FullName -Destination $BinDir -Force
    }
    Write-Host "Installed llama-server.exe and runtime DLLs to $BinDir"
    Write-Host "Verify with: .\simpler.exe info"
} finally {
    Remove-Item -Force -ErrorAction SilentlyContinue $TmpZip
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $TmpDir
}
