#Requires -RunAsAdministrator
<#
.SYNOPSIS
    Installs the clean qcpep8250 baseline and core Xiaomi Pad 6 (pipa) drivers
    from the pipa-drivers-arm64 CI artifact.
.PARAMETER ArtifactDir
    Path to the extracted pipa-drivers-arm64 CI artifact directory.
    Defaults to the directory containing this script.
#>
param(
    [string]$ArtifactDir = $PSScriptRoot
)

$ErrorActionPreference = "Stop"

Write-Host "=== Xiaomi Pad 6 (pipa) Clean PEP & Driver Installer ===" -ForegroundColor Cyan
Write-Host "ArtifactDir: $ArtifactDir"

# 1. Import pipa_test_cert.cer into LocalMachine\Root and LocalMachine\TrustedPublisher
$certPath = Join-Path $ArtifactDir "pipa_test_cert.cer"
if (-not (Test-Path $certPath)) {
    throw "Test certificate not found at: $certPath"
}

Write-Host "`n[1/3] Importing test certificate into Root and TrustedPublisher..." -ForegroundColor Yellow
Import-Certificate -FilePath $certPath -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
Import-Certificate -FilePath $certPath -CertStoreLocation "Cert:\LocalMachine\TrustedPublisher" | Out-Null
Write-Host "Certificate imported successfully." -ForegroundColor Green

# 2. Verify touch firmware binaries exist in C:\Windows\System32\drivers\ before nt36532spi.inf
Write-Host "`n[2/3] Verifying Novatek nt36532 touch firmware binaries..." -ForegroundColor Yellow
$driversDir = "C:\Windows\System32\drivers"
$requiredBins = @("nt36532_csot.bin", "nt36532_tianma.bin")
foreach ($bin in $requiredBins) {
    $binPath = Join-Path $driversDir $bin
    if (-not (Test-Path $binPath)) {
        throw "Missing required touch firmware: $binPath. Copy it before installing nt36532spi.inf."
    }
    Write-Host "  Found: $binPath" -ForegroundColor Green
}

# 3. Install drivers in required order: qcpep8250.inf first, then pipapwr, pipafg, ktz8866, nt36532spi
$infOrder = @(
    "qcpep8250.inf",
    "pipapwr.inf",
    "pipafg.inf",
    "ktz8866.inf",
    "nt36532spi.inf"
)

Write-Host "`n[3/3] Installing drivers via pnputil..." -ForegroundColor Yellow
foreach ($infName in $infOrder) {
    $infMatch = Get-ChildItem -Path $ArtifactDir -Filter $infName -Recurse | Select-Object -First 1
    if (-not $infMatch) {
        throw "Could not find $infName under $ArtifactDir"
    }
    Write-Host "  Installing $($infMatch.FullName)..." -ForegroundColor Cyan
    & pnputil.exe /add-driver $infMatch.FullName /install
    if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 3010) {
        throw "pnputil failed for $infName with exit code $LASTEXITCODE"
    }
}

Write-Host "`n=== All drivers installed successfully. Reboot recommended. ===" -ForegroundColor Green
