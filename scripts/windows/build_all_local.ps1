<#
.SYNOPSIS
    Local Windows ARM64 build, catalog, and test-sign pipeline for all woa-pipa
    kernel drivers (11) and user-mode helper tools (3) with zero GitHub dependency.

.DESCRIPTION
    Prerequisites on a local Windows 10/11 x64 or ARM64 PC:
      1. Visual Studio 2022 (or 2026) with "Desktop development with C++" AND
         "MSVC v143 - VS 2022 C++ ARM64/ARM64EC build tools (Latest)"
      2. Matching Windows SDK + Windows Driver Kit (WDK) 10 (e.g. 10.0.26100.0 or 10.0.28000.0)

    Outputs are staged into <repoRoot>\ci_artifacts\pipa-drivers-arm64\ (matching the
    GitHub Actions pipa-drivers-arm64 artifact layout) so phase scripts and offline
    staging tools can consume them directly.

.EXAMPLE
    .\scripts\windows\build_all_local.ps1
.EXAMPLE
    .\scripts\windows\build_all_local.ps1 -Clean -NoPause
.EXAMPLE
    .\scripts\windows\build_all_local.ps1 -Only pipahall,pipa-brightness -NoPause
#>
[CmdletBinding()]
param(
    [string]$OutDir = '',
    [string]$WdkVersion = '',
    [string]$CertPfx = '',
    [string]$CertPassword = 'pipa',
    [ValidateSet('Release', 'Debug')]
    [string]$Configuration = 'Release',
    [switch]$Clean,
    [switch]$SkipDrivers,
    [switch]$SkipTools,
    [string[]]$Only = @(),
    [switch]$NoPause
)

$ErrorActionPreference = 'Stop'

$scriptDir = $PSScriptRoot
$repoRoot = (Resolve-Path (Join-Path $scriptDir '..\..')).Path

if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $repoRoot 'ci_artifacts\pipa-drivers-arm64'
}
$OutDir = [System.IO.Path]::GetFullPath($OutDir)

$logDir = Split-Path -Parent $OutDir
if (-not (Test-Path $logDir)) {
    New-Item -ItemType Directory -Force -Path $logDir | Out-Null
}
$logPath = Join-Path $logDir 'build_all_local.log'

# Normalize -Only list (supports comma-separated or array)
$onlySet = @{}
foreach ($item in $Only) {
    foreach ($part in ($item -split ',')) {
        $trimmed = $part.Trim().ToLowerInvariant()
        if ($trimmed) { $onlySet[$trimmed] = $true }
    }
}
function Test-Selected([string]$Name) {
    if ($onlySet.Count -eq 0) { return $true }
    return $onlySet.ContainsKey($Name.ToLowerInvariant())
}

function Find-MSBuildX64 {
    $pf86 = ${env:ProgramFiles(x86)}
    $vswhereCandidates = @()
    if ($pf86) {
        $vswhereCandidates += (Join-Path $pf86 'Microsoft Visual Studio\Installer\vswhere.exe')
    }
    $cmdVswhere = Get-Command vswhere.exe -ErrorAction SilentlyContinue
    if ($cmdVswhere) { $vswhereCandidates += $cmdVswhere.Source }

    $vswhere = $vswhereCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if ($vswhere) {
        $vsPaths = & $vswhere -all -prerelease -products * -requires Microsoft.Component.MSBuild -sort -property installationPath
        foreach ($vs in $vsPaths) {
            if ([string]::IsNullOrWhiteSpace($vs)) { continue }
            $cand = Join-Path $vs 'MSBuild\Current\Bin\amd64\MSBuild.exe'
            if (Test-Path $cand) {
                return @{ MSBuild = $cand; VsRoot = $vs }
            }
        }
    }

    $cmdMsbuild = Get-Command msbuild.exe -ErrorAction SilentlyContinue
    if ($cmdMsbuild -and ($cmdMsbuild.Source -match '\\amd64\\')) {
        return @{ MSBuild = $cmdMsbuild.Source; VsRoot = '' }
    }

    throw @"
x64 MSBuild.exe was not found.
Install Visual Studio 2022 (or Build Tools 2022) with:
  - Desktop development with C++
  - MSVC C++ ARM64/ARM64EC build tools
  - Windows SDK + matching Windows Driver Kit (WDK) 10
(Note: x64 MSBuild is required by WDK InfVerif.dll.)
"@
}

function Find-WdkVersion([string]$KitsRoot, [string]$Requested) {
    if (-not [string]::IsNullOrWhiteSpace($Requested)) {
        $kmCheck = Join-Path $KitsRoot "Include\$Requested\km\ntddk.h"
        if (-not (Test-Path $kmCheck)) {
            throw "Requested WDK version '$Requested' not found (missing $kmCheck)."
        }
        return $Requested
    }

    $kmHeaders = Get-ChildItem (Join-Path $KitsRoot 'Include\*\km\ntddk.h') -ErrorAction SilentlyContinue
    if (-not $kmHeaders) {
        throw @"
Windows Driver Kit (WDK) kernel headers were not found under '$KitsRoot\Include'.
Install a matching Windows SDK + WDK 10 (e.g. 10.0.26100.0 or 10.0.28000.0):
  https://learn.microsoft.com/en-us/windows-hardware/drivers/download-the-wdk
"@
    }

    $versions = foreach ($h in $kmHeaders) {
        $verStr = $h.Directory.Parent.Name
        $hasUm = Test-Path (Join-Path $KitsRoot "Include\$verStr\um\windows.h")
        $parsed = $null
        try { $parsed = [version]$verStr } catch { $parsed = [version]'0.0.0.0' }
        [pscustomobject]@{
            Name    = $verStr
            Version = $parsed
            HasUm   = $hasUm
        }
    }

    # Prefer newest version that has BOTH km\ntddk.h and um\windows.h
    $best = $versions | Sort-Object @{ Expression = 'HasUm'; Descending = $true }, @{ Expression = 'Version'; Descending = $true } | Select-Object -First 1
    return $best.Name
}

function Find-KitTool([string]$KitsRoot, [string]$WdkVer, [string]$ToolName, [string[]]$PreferredArchs) {
    foreach ($arch in $PreferredArchs) {
        $exact = Join-Path $KitsRoot "bin\$WdkVer\$arch\$ToolName"
        if (Test-Path $exact) { return $exact }
    }
    foreach ($arch in $PreferredArchs) {
        $found = Get-ChildItem (Join-Path $KitsRoot 'bin') -Recurse -File -Filter $ToolName -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\$arch\\" } |
            Sort-Object FullName |
            Select-Object -Last 1
        if ($found) { return $found.FullName }
    }
    $any = Get-ChildItem (Join-Path $KitsRoot 'bin') -Recurse -File -Filter $ToolName -ErrorAction SilentlyContinue |
        Sort-Object FullName |
        Select-Object -Last 1
    if ($any) { return $any.FullName }
    return $null
}

function Ensure-TestCert([string]$PfxPath, [string]$Password, [string]$StageDir) {
    $cerSibling = [System.IO.Path]::ChangeExtension($PfxPath, '.cer')
    $stageCer = Join-Path $StageDir 'pipa_test_cert.cer'

    if (-not (Test-Path $PfxPath)) {
        Write-Host "No test-signing certificate at '$PfxPath'; creating a reusable 5-year self-signed cert..." -ForegroundColor Yellow
        $pfxDir = Split-Path -Parent $PfxPath
        if ($pfxDir -and -not (Test-Path $pfxDir)) {
            New-Item -ItemType Directory -Force -Path $pfxDir | Out-Null
        }
        $cert = New-SelfSignedCertificate `
            -Type CodeSigningCert `
            -Subject 'CN=woa-pipa Test Signing' `
            -CertStoreLocation 'Cert:\CurrentUser\My' `
            -NotAfter (Get-Date).AddYears(5)
        $secPass = ConvertTo-SecureString -String $Password -Force -AsPlainText
        Export-PfxCertificate -Cert $cert -FilePath $PfxPath -Password $secPass | Out-Null
        Export-Certificate -Cert $cert -FilePath $cerSibling | Out-Null
        Write-Host "Created: $PfxPath"
        Write-Host "Created: $cerSibling"
    } else {
        Write-Host "Reusing test-signing certificate: $PfxPath"
        if (-not (Test-Path $cerSibling)) {
            Write-Host "Exporting public .cer from existing .pfx..."
            $x509 = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2
            $x509.Import($PfxPath, $Password, [System.Security.Cryptography.X509Certificates.X509KeyStorageFlags]::Exportable)
            [System.IO.File]::WriteAllBytes($cerSibling, $x509.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))
            $x509.Dispose()
        }
    }

    Copy-Item -Path $cerSibling -Destination $stageCer -Force
    return @{ Pfx = $PfxPath; Cer = $stageCer }
}

function Invoke-SignFile([string]$SignTool, [string]$PfxPath, [string]$Password, [string]$TargetFile) {
    & $SignTool sign /fd sha256 /f $PfxPath /p $Password $TargetFile
    if ($LASTEXITCODE -ne 0) {
        throw "signtool.exe failed on '$TargetFile' (exit $LASTEXITCODE)"
    }
}

$exitCode = 0
Start-Transcript -Path $logPath -Force | Out-Null
try {
    Push-Location $repoRoot
    Write-Host '================================================================' -ForegroundColor Cyan
    Write-Host ' woa-pipa Local Windows ARM64 Driver & Tool Builder' -ForegroundColor Cyan
    Write-Host '================================================================' -ForegroundColor Cyan
    Write-Host "Repo root     : $repoRoot"
    Write-Host "Output dir    : $OutDir"
    Write-Host "Configuration : $Configuration|ARM64"
    Write-Host "Log file      : $logPath"

    # 1. Discover MSBuild (x64), ARM64 MSVC, and WDK/SDK tools
    $vsInfo = Find-MSBuildX64
    $msbuild = $vsInfo.MSBuild
    Write-Host "MSBuild (x64) : $msbuild"

    if ($vsInfo.VsRoot) {
        $arm64Cl = Get-ChildItem (Join-Path $vsInfo.VsRoot 'VC\Tools\MSVC') -Recurse -File -Filter 'cl.exe' -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match '\\arm64\\cl\.exe$' } |
            Select-Object -First 1
        if (-not $arm64Cl) {
            throw @"
ARM64 C++ compiler (cl.exe for ARM64) was not found under '$($vsInfo.VsRoot)\VC\Tools\MSVC'.
Open Visual Studio Installer -> Modify -> Individual components -> install:
  'MSVC v143 - VS 2022 C++ ARM64/ARM64EC build tools (Latest)'
"@
        }
        Write-Host "ARM64 cl.exe  : $($arm64Cl.FullName)"
    }

    $pf86 = ${env:ProgramFiles(x86)}
    if (-not $pf86) { throw 'Environment variable ProgramFiles(x86) is not set.' }
    $kitsRoot = Join-Path $pf86 'Windows Kits\10'
    if (-not (Test-Path $kitsRoot)) {
        throw "Windows Kits 10 directory not found at '$kitsRoot'."
    }

    $wdkVer = Find-WdkVersion -KitsRoot $kitsRoot -Requested $WdkVersion
    Write-Host "WDK/SDK ver   : $wdkVer"

    $signtool = Find-KitTool -KitsRoot $kitsRoot -WdkVer $wdkVer -ToolName 'signtool.exe' -PreferredArchs @('x64', 'arm64', 'x86')
    if (-not $signtool) { throw "signtool.exe not found under '$kitsRoot\bin'." }
    Write-Host "signtool.exe  : $signtool"

    $inf2cat = Find-KitTool -KitsRoot $kitsRoot -WdkVer $wdkVer -ToolName 'Inf2Cat.exe' -PreferredArchs @('x86', 'x64')
    if (-not $inf2cat) {
        Write-Warning "Inf2Cat.exe not found under '$kitsRoot\bin'. Drivers without pre-generated .cat files will fail."
    } else {
        Write-Host "Inf2Cat.exe   : $inf2cat"
    }

    # 2. Prepare staging directory and test-signing certificate
    if ($Clean -and (Test-Path $OutDir)) {
        Write-Host "Cleaning output directory: $OutDir"
        Remove-Item -Path $OutDir -Recurse -Force
    }
    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

    if ([string]::IsNullOrWhiteSpace($CertPfx)) {
        $CertPfx = Join-Path $repoRoot 'pipa_test_cert.pfx'
    }
    $certInfo = Ensure-TestCert -PfxPath $CertPfx -Password $CertPassword -StageDir $OutDir

    $msbuildTarget = if ($Clean) { '/t:Rebuild' } else { '/t:Build' }

    # 3. Build, catalog, and sign all 11 ARM64 drivers
    $drivers = @(
        @{ Name = 'qcpep8250';  Project = 'drivers\qualcommpep\QualcommPEP\QcPep8250.sln'; Root = 'drivers\qualcommpep\QualcommPEP\ARM64'; Sys = 'qcpep.sys';      Inf = 'qcpep8250.inf';  Cat = 'qcpep.cat' },
        @{ Name = 'ktz8866';    Project = 'drivers\ktz8866\ktz8866.vcxproj';               Root = 'drivers\ktz8866';                       Sys = 'ktz8866.sys';    Inf = 'ktz8866.inf';    Cat = 'ktz8866.cat' },
        @{ Name = 'nt36532spi'; Project = 'drivers\nt36532spi\nt36532spi.vcxproj';         Root = 'drivers\nt36532spi';                    Sys = 'nt36532spi.sys'; Inf = 'nt36532spi.inf'; Cat = 'nt36532spi.cat' },
        @{ Name = 'pipahall';   Project = 'drivers\pipahall\pipahall.vcxproj';             Root = 'drivers\pipahall';                      Sys = 'pipahall.sys';   Inf = 'pipahall.inf';   Cat = 'pipahall.cat' },
        @{ Name = 'pipapwr';    Project = 'drivers\pipapwr\pipapwr.vcxproj';               Root = 'drivers\pipapwr';                       Sys = 'pipapwr.sys';    Inf = 'pipapwr.inf';    Cat = 'pipapwr.cat' },
        @{ Name = 'pipabt';     Project = 'drivers\pipabt\pipabt.vcxproj';                 Root = 'drivers\pipabt';                        Sys = 'pipabt.sys';     Inf = 'pipabt.inf';     Cat = 'pipabt.cat' },
        @{ Name = 'pipausbc';   Project = 'drivers\pipausbc\pipausbc.vcxproj';             Root = 'drivers\pipausbc';                      Sys = 'pipausbc.sys';   Inf = 'pipausbc.inf';   Cat = 'pipausbc.cat' },
        @{ Name = 'pipabatt';   Project = 'drivers\pipabatt\pipabatt.vcxproj';             Root = 'drivers\pipabatt';                      Sys = 'pipabatt.sys';   Inf = 'pipabatt.inf';   Cat = 'pipabatt.cat' },
        @{ Name = 'pipafg';     Project = 'drivers\pipafg\pipafg.vcxproj';                 Root = 'drivers\pipafg';                        Sys = 'pipafg.sys';     Inf = 'pipafg.inf';     Cat = 'pipafg.cat' },
        @{ Name = 'pipagpu';    Project = 'drivers\pipagpu\pipagpu.vcxproj';               Root = 'drivers\pipagpu';                       Sys = 'pipagpu.sys';    Inf = $null;            Cat = $null },
        @{ Name = 'pipaamp';    Project = 'drivers\pipaamp\pipaamp.vcxproj';               Root = 'drivers\pipaamp';                       Sys = 'pipaamp.sys';    Inf = 'pipaamp.inf';    Cat = 'pipaamp.cat' }
    )

    if (-not $SkipDrivers) {
        foreach ($d in $drivers) {
            if (-not (Test-Selected $d.Name)) { continue }

            Write-Host ''
            Write-Host "=== Building driver: $($d.Name) ($($d.Project)) ===" -ForegroundColor Cyan
            if (-not (Test-Path $d.Project)) {
                throw "Driver project not found: $($d.Project)"
            }

            & $msbuild $d.Project $msbuildTarget /m `
                "/p:Configuration=$Configuration" `
                '/p:Platform=ARM64' `
                "/p:WindowsTargetPlatformVersion=$wdkVer" `
                '/p:SignMode=Off' `
                '/v:minimal'
            if ($LASTEXITCODE -ne 0) {
                throw "MSBuild failed for $($d.Name) ($($d.Project)) with exit code $LASTEXITCODE"
            }

            $pkgDir = Join-Path $OutDir $d.Name
            New-Item -ItemType Directory -Force -Path $pkgDir | Out-Null

            # Copy .sys (and .inf if present)
            $copyFiles = @($d.Sys)
            if ($d.Inf) { $copyFiles += $d.Inf }

            foreach ($fileName in $copyFiles) {
                $found = Get-ChildItem $d.Root -Recurse -File -Filter $fileName -ErrorAction SilentlyContinue |
                    Where-Object { $_.FullName -match "ARM64\\$Configuration" -and $_.FullName -notmatch '\\obj\\' } |
                    Select-Object -First 1
                if (-not $found) {
                    $found = Get-ChildItem $d.Root -Recurse -File -Filter $fileName -ErrorAction SilentlyContinue |
                        Where-Object { $_.FullName -match 'ARM64' -and $_.FullName -notmatch '\\obj\\' } |
                        Select-Object -First 1
                }
                if (-not $found) {
                    $found = Get-ChildItem $d.Root -Recurse -File -Filter $fileName -ErrorAction SilentlyContinue |
                        Select-Object -First 1
                }
                if (-not $found) {
                    throw "Missing build output '$fileName' under '$($d.Root)'"
                }
                Copy-Item -Path $found.FullName -Destination (Join-Path $pkgDir $fileName) -Force
            }

            $sysDst = Join-Path $pkgDir $d.Sys
            if ($d.Cat) {
                $catFound = Get-ChildItem $d.Root -Recurse -File -Filter $d.Cat -ErrorAction SilentlyContinue |
                    Where-Object { $_.FullName -match "ARM64\\$Configuration" } |
                    Select-Object -First 1
                if (-not $catFound) {
                    $catFound = Get-ChildItem $d.Root -Recurse -File -Filter $d.Cat -ErrorAction SilentlyContinue |
                        Where-Object { $_.FullName -match 'ARM64' } |
                        Select-Object -First 1
                }

                if ($catFound) {
                    Copy-Item -Path $catFound.FullName -Destination (Join-Path $pkgDir $d.Cat) -Force
                } elseif ($inf2cat) {
                    Write-Host "Running Inf2Cat for $($d.Name)..."
                    $resolvedPkg = (Resolve-Path $pkgDir).Path
                    & $inf2cat "/driver:$resolvedPkg" /os:10_VB_ARM64 /uselocaltime
                    if ($LASTEXITCODE -ne 0) {
                        Write-Host "Retrying Inf2Cat with 10_RS5_ARM64 for $($d.Name)..."
                        & $inf2cat "/driver:$resolvedPkg" /os:10_RS5_ARM64 /uselocaltime
                        if ($LASTEXITCODE -ne 0) {
                            throw "Inf2Cat failed for $($d.Name) with exit code $LASTEXITCODE"
                        }
                    }
                } else {
                    throw "No pre-built '$($d.Cat)' and Inf2Cat.exe was not found."
                }

                $catPath = Join-Path $pkgDir $d.Cat
                if (-not (Test-Path $catPath)) {
                    $anyCat = Get-ChildItem $pkgDir -Filter '*.cat' | Select-Object -First 1
                    if (-not $anyCat) { throw "Expected catalog file missing for $($d.Name)" }
                    $catPath = $anyCat.FullName
                }

                Invoke-SignFile -SignTool $signtool -PfxPath $certInfo.Pfx -Password $CertPassword -TargetFile $sysDst
                Invoke-SignFile -SignTool $signtool -PfxPath $certInfo.Pfx -Password $CertPassword -TargetFile $catPath
            } else {
                # Standalone boot-start WDM driver without INF/CAT (pipagpu.sys)
                Invoke-SignFile -SignTool $signtool -PfxPath $certInfo.Pfx -Password $CertPassword -TargetFile $sysDst
            }

            Write-Host "Staged $($d.Name):" -ForegroundColor Green
            Get-ChildItem $pkgDir | Format-Table Name, Length -AutoSize
        }
    }

    # 4. Build and sign ARM64 user-mode tools
    $tools = @(
        @{
            Name    = 'pipa-brightness'
            Project = 'tools\pipa-brightness\pipa-brightness.vcxproj'
            Root    = 'tools\pipa-brightness'
            Exe     = 'pipa-brightness.exe'
            Extras  = @('pipa-brightness.ps1', 'README.md')
        },
        @{
            Name    = 'pipa-audio-sync'
            Project = 'tools\pipa-audio-sync\pipa_audio_sync.vcxproj'
            Root    = 'tools\pipa-audio-sync'
            Exe     = 'pipa-audio-sync.exe'
            Extras  = @('install_pipa_audio_sync.ps1', 'README.md')
        },
        @{
            Name    = 'pipa-control'
            Project = 'tools\pipa-control\pipa-control.vcxproj'
            Root    = 'tools\pipa-control'
            Exe     = 'pipa-control.exe'
            Extras  = @('install_pipa_control.ps1', 'README.md')
        }
    )

    if (-not $SkipTools) {
        foreach ($t in $tools) {
            if (-not (Test-Selected $t.Name)) { continue }

            Write-Host ''
            Write-Host "=== Building tool: $($t.Name) ($($t.Project)) ===" -ForegroundColor Cyan
            if (-not (Test-Path $t.Project)) {
                throw "Tool project not found: $($t.Project)"
            }

            & $msbuild $t.Project $msbuildTarget /m `
                "/p:Configuration=$Configuration" `
                '/p:Platform=ARM64' `
                "/p:WindowsTargetPlatformVersion=$wdkVer" `
                '/v:minimal'
            if ($LASTEXITCODE -ne 0) {
                throw "MSBuild failed for tool $($t.Name) ($($t.Project)) with exit code $LASTEXITCODE"
            }

            $toolDir = Join-Path $OutDir (Join-Path 'tools' $t.Name)
            New-Item -ItemType Directory -Force -Path $toolDir | Out-Null

            $exeFound = Get-ChildItem $t.Root -Recurse -File -Filter $t.Exe -ErrorAction SilentlyContinue |
                Where-Object { $_.FullName -match "ARM64\\$Configuration" -and $_.FullName -notmatch '\\obj\\' } |
                Select-Object -First 1
            if (-not $exeFound) {
                $exeFound = Get-ChildItem $t.Root -Recurse -File -Filter $t.Exe -ErrorAction SilentlyContinue |
                    Where-Object { $_.FullName -match 'ARM64' -and $_.FullName -notmatch '\\obj\\' } |
                    Select-Object -First 1
            }
            if (-not $exeFound) {
                throw "Missing build output '$($t.Exe)' under '$($t.Root)'"
            }

            $exeDst = Join-Path $toolDir $t.Exe
            Copy-Item -Path $exeFound.FullName -Destination $exeDst -Force
            Invoke-SignFile -SignTool $signtool -PfxPath $certInfo.Pfx -Password $CertPassword -TargetFile $exeDst

            foreach ($extra in $t.Extras) {
                $extraPath = Join-Path $t.Root $extra
                if (Test-Path $extraPath) {
                    Copy-Item -Path $extraPath -Destination (Join-Path $toolDir $extra) -Force
                }
            }

            Write-Host "Staged tool $($t.Name):" -ForegroundColor Green
            Get-ChildItem $toolDir | Format-Table Name, Length -AutoSize
        }
    }

    # 5. Generate MD5SUMS.txt and SHA256SUMS.txt matching CI artifact format
    $artifactFiles = Get-ChildItem $OutDir -Recurse -File |
        Where-Object { $_.Name -notin @('MD5SUMS.txt', 'SHA256SUMS.txt') } |
        Sort-Object FullName
    $rootFull = (Resolve-Path $OutDir).Path.TrimEnd('\', '/') + '\'

    $md5Lines = foreach ($f in $artifactFiles) {
        $h = (Get-FileHash -Path $f.FullName -Algorithm MD5).Hash.ToLowerInvariant()
        $rel = $f.FullName.Substring($rootFull.Length).Replace('\', '/')
        "$h  $rel"
    }
    $shaLines = foreach ($f in $artifactFiles) {
        $h = (Get-FileHash -Path $f.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
        $rel = $f.FullName.Substring($rootFull.Length).Replace('\', '/')
        "$h  $rel"
    }
    [System.IO.File]::WriteAllLines((Join-Path $OutDir 'MD5SUMS.txt'), [string[]]$md5Lines)
    [System.IO.File]::WriteAllLines((Join-Path $OutDir 'SHA256SUMS.txt'), [string[]]$shaLines)

    Write-Host ''
    Write-Host '================================================================' -ForegroundColor Green
    Write-Host " BUILD COMPLETE -> $OutDir" -ForegroundColor Green
    Write-Host '================================================================' -ForegroundColor Green
    Write-Host "Staged files : $($artifactFiles.Count)"
    Write-Host "Test cert    : $($certInfo.Cer)"
    Write-Host "Checksums    : $(Join-Path $OutDir 'SHA256SUMS.txt')"
} catch {
    $exitCode = 1
    Write-Host ''
    Write-Host "BUILD FAILED: $_" -ForegroundColor Red
    Write-Host "Full log: $logPath" -ForegroundColor Yellow
} finally {
    Pop-Location
    Stop-Transcript | Out-Null
}

if (-not $NoPause) {
    Read-Host 'Press Enter to exit'
}
exit $exitCode
