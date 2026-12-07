# SPDX-License-Identifier: MIT
<#
Installs the J715 driver package in this folder on a Windows 11 test machine:
  1. checks that test signing is on;
  2. checks that every file the INF needs is here (the firmware you copy from your own Mac);
  3. signs the driver and its catalog with a code-signing certificate made on this PC
     (nothing from this repository is trusted: the certificate and its key never leave this PC);
  4. installs the package with pnputil.

Run in an elevated PowerShell, in the package folder:
  powershell -ExecutionPolicy Bypass -File .\install.ps1
#>
#Requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'
$dir = $PSScriptRoot
$inf = Get-ChildItem -Path $dir -Filter *.inf | Select-Object -First 1
if (-not $inf) { throw "No .inf file in $dir" }
$text = Get-Content -Raw $inf.FullName

# 1. Test signing.
$bcd = (bcdedit /enum '{current}') -join "`n"
if ($bcd -notmatch '(?im)^testsigning\s+Yes') {
    Write-Host 'Test signing is off. Turn it on, restart, then run this again:' -ForegroundColor Yellow
    Write-Host '  bcdedit /set testsigning on'
    exit 1
}

# 2. Every file the INF copies.
$m = [regex]::Match($text, '(?ms)^\[SourceDisksFiles\][^\r\n]*\r?\n(.*?)(?=^\[)')
$files = @($m.Groups[1].Value -split "\r?\n" | ForEach-Object { ($_ -split '[=;]')[0].Trim() } | Where-Object { $_ })
$missing = @($files | Where-Object { -not (Test-Path (Join-Path $dir $_)) })
if ($missing.Count) {
    Write-Host 'These files are missing. Copy them from your Mac as README.txt explains:' -ForegroundColor Yellow
    $missing | ForEach-Object { Write-Host "  $_" }
    exit 1
}

# 3. A code-signing certificate made on this PC, reused next time.
$subject = 'CN=Local driver test signing (this PC only)'
$cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object { $_.Subject -eq $subject -and $_.HasPrivateKey } |
    Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject -CertStoreLocation Cert:\LocalMachine\My `
        -KeyExportPolicy NonExportable -NotAfter (Get-Date).AddYears(5)
    $cer = Join-Path $env:TEMP 'local-driver-test-signing.cer'
    Export-Certificate -Cert $cert -FilePath $cer | Out-Null
    Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\Root | Out-Null
    Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher | Out-Null
    Remove-Item $cer
}

# 4. Sign the driver, catalog the package, sign the catalog, install.
foreach ($sys in Get-ChildItem -Path $dir -Filter *.sys) {
    $r = Set-AuthenticodeSignature -FilePath $sys.FullName -Certificate $cert -HashAlgorithm SHA256
    if ($r.Status -ne 'Valid') { throw "Signing $($sys.Name) failed: $($r.StatusMessage)" }
}
$catName = [regex]::Match($text, '(?im)^\s*CatalogFile\s*=\s*(\S+)').Groups[1].Value
& (Join-Path $dir 'makecat16.exe') $dir $catName $inf.Name @files
if ($LASTEXITCODE) { throw "makecat16 failed ($LASTEXITCODE)" }
$r = Set-AuthenticodeSignature -FilePath (Join-Path $dir $catName) -Certificate $cert -HashAlgorithm SHA256
if ($r.Status -ne 'Valid') { throw "Signing $catName failed: $($r.StatusMessage)" }
pnputil /add-driver $inf.FullName /install
