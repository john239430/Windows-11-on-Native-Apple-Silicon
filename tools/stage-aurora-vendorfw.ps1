# SPDX-License-Identifier: MIT
<#
.SYNOPSIS
    Verify and stage an aurora-installer vendorfw bundle for Windows 11 ARM64.

.DESCRIPTION
    Reads vendorfw\firmware.tar and vendorfw\manifest.txt produced by
    aurora-installer on the EFI System Partition (or an explicit directory),
    strictly validates every manifest entry, NTFS path constraint, USTAR header
    checksum, and SHA-256 digest without invoking external tar/symlink tools,
    materializes LINK entries as verified regular copies, and stages the tree
    atomically into C:\Windows\System32\drivers\aurora-firmware\.

    No proprietary Apple firmware is embedded in this script or repository.

.PARAMETER VendorFwDir
    Directory containing firmware.tar and manifest.txt (for example S:\vendorfw).
    If omitted, the script searches for vendorfw on the system EFI partition
    (temporarily mounting it with mountvol /S and unmounting it on exit).

.PARAMETER Destination
    Target Windows firmware root. Defaults to:
      C:\Windows\System32\drivers\aurora-firmware

.PARAMETER VerifyOnly
    Validate firmware.tar and manifest.txt without modifying Destination.

.PARAMETER ProvisionCentauriHash
    When set, writes the verified 32-byte SHA-256 of
    apple/centauri/<CentauriModel>-ftab.bin into the ACPI\AURA8130 device
    registry key (FirmwareSha256, REG_BINARY) required by AppleCentauriBus.sys.

.PARAMETER CentauriModel
    Apple model prefix for the N1 Centauri FTAB filename. When omitted, the
    script auto-detects the running machine's SMBIOS BaseBoardProduct (e.g.
    J815AP -> j815, J714sAP -> j714s, J804AP -> j804) before falling back to a
    single staged FTAB or j813.
.PARAMETER KeepList
    File of extra relative paths or wildcards (one per line, # comments) under
    Destination that must survive a restage unchanged, even when the new
    vendorfw set carries a file of the same name. Defaults to
    <Destination>\aurora-keep.txt when that file exists. Built in:
    apple\mesacal-*.bin and apple\msrk-*.bin (Touch ID calibration and root
    key, machine-specific and never part of vendorfw).
.NOTES
    Restaging replaces Destination atomically, so every existing file that the
    new vendorfw set does not provide (Touch ID calibration and keys, a
    tpmtfw-style firmware an installer placed there, anything else) is copied
    into the staging directory first, verified by SHA-256, and logged as
    "carried over"; keep-list files are carried even over a vendorfw file.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $false)]
    [string]$VendorFwDir,

    [Parameter(Mandatory = $false)]
    [string]$Destination = (Join-Path $env:SystemRoot 'System32\drivers\aurora-firmware'),

    [switch]$VerifyOnly,

    [switch]$ProvisionCentauriHash,

    [Parameter(Mandatory = $false)]
    [string]$CentauriModel = 'j813',
    [Parameter(Mandatory = $false)]
    [string]$KeepList
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$script:MaxManifestBytes = 4 * 1024 * 1024
$script:MaxEntries = 4096
$script:MaxFileBytes = 64 * 1024 * 1024
$script:MaxTotalBytes = 256 * 1024 * 1024

$script:ReservedDosNames = [System.Collections.Generic.HashSet[string]]::new(
    [string[]]@(
        'CON', 'PRN', 'AUX', 'NUL',
        'COM1', 'COM2', 'COM3', 'COM4', 'COM5', 'COM6', 'COM7', 'COM8', 'COM9',
        'LPT1', 'LPT2', 'LPT3', 'LPT4', 'LPT5', 'LPT6', 'LPT7', 'LPT8', 'LPT9'
    ),
    [System.StringComparer]::OrdinalIgnoreCase
)

function Get-Sha256Hex {
    param([byte[]]$Bytes)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $hash = $sha.ComputeHash($Bytes)
        return [System.BitConverter]::ToString($hash).Replace('-', '').ToLowerInvariant()
    } finally {
        $sha.Dispose()
    }
}

function ConvertFrom-Hex64 {
    param([string]$Hex)
    if ($Hex -cnotmatch '^[0-9a-f]{64}$') {
        throw "Invalid 64-character lowercase SHA-256 hex digest: '$Hex'"
    }
    $out = New-Object byte[] 32
    for ($i = 0; $i -lt 32; $i++) {
        $out[$i] = [System.Convert]::ToByte($Hex.Substring($i * 2, 2), 16)
    }
    return ,$out
}

function Test-WindowsSafeRelativePath {
    param([string]$RelativePath)

    if ([string]::IsNullOrEmpty($RelativePath)) { return $false }
    $utf8 = [System.Text.Encoding]::UTF8.GetBytes($RelativePath)
    if ($utf8.Length -eq 0 -or $utf8.Length -gt 255) { return $false }
    if ($RelativePath -eq '.vendorfw.manifest' -or $RelativePath.StartsWith('.vendorfw.manifest/', [System.StringComparison]::Ordinal)) {
        return $false
    }

    foreach ($b in $utf8) {
        if ($b -lt 33 -or $b -gt 126) { return $false }
        # Reject Windows forbidden path characters: \ < > : " | ? *
        if ($b -eq 92 -or $b -eq 60 -or $b -eq 62 -or $b -eq 58 -or $b -eq 34 -or $b -eq 124 -or $b -eq 63 -or $b -eq 42) {
            return $false
        }
    }

    $parts = $RelativePath.Split([char[]]@('/'), [System.StringSplitOptions]::None)
    foreach ($part in $parts) {
        if ([string]::IsNullOrEmpty($part)) { return $false }
        if ($part -eq '.' -or $part -eq '..') { return $false }
        if ($part.EndsWith('.') -or $part.EndsWith(' ')) { return $false }
        $dotIndex = $part.IndexOf('.')
        $stem = if ($dotIndex -ge 0) { $part.Substring(0, $dotIndex) } else { $part }
        if ($script:ReservedDosNames.Contains($stem)) { return $false }
    }

    return $true
}

function Test-ValidSourceToken {
    param([string]$Source)
    if ([string]::IsNullOrEmpty($Source)) { return $false }
    $utf8 = [System.Text.Encoding]::UTF8.GetBytes($Source)
    if ($utf8.Length -gt 128) { return $false }
    foreach ($b in $utf8) {
        if ($b -lt 33 -or $b -gt 126) { return $false }
    }
    return $true
}

function Read-ManifestEntries {
    param([byte[]]$ManifestBytes)

    if ($null -eq $ManifestBytes -or $ManifestBytes.Length -eq 0 -or $ManifestBytes.Length -gt $script:MaxManifestBytes) {
        throw 'vendorfw manifest.txt is empty or exceeds maximum allowed size.'
    }

    $utf8Strict = [System.Text.UTF8Encoding]::new($false, $true)
    $text = $utf8Strict.GetString($ManifestBytes)
    if ($text.IndexOf("`r") -ge 0) {
        throw 'vendorfw manifest.txt contains unsupported CR characters.'
    }

    $rawLines = $text.Split([char[]]@("`n"), [System.StringSplitOptions]::None)
    $lineCount = $rawLines.Length
    if ($lineCount -gt 0 -and $rawLines[$lineCount - 1] -eq '') {
        $lineCount--
    }
    if ($lineCount -le 0 -or $lineCount -gt $script:MaxEntries) {
        throw "Invalid vendorfw manifest entry count: $lineCount"
    }

    $entries = [System.Collections.Generic.List[object]]::new()
    $regularFiles = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    $foldedNames = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $foldedDirs = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)

    for ($idx = 0; $idx -lt $lineCount; $idx++) {
        $line = $rawLines[$idx]
        if ([string]::IsNullOrEmpty($line)) {
            throw "Empty line at manifest line $($idx + 1)."
        }
        $parts = $line.Split([char[]]@(' '), [System.StringSplitOptions]::None)
        $verb = $parts[0]
        $name = $null
        $kind = $null
        $sha256 = $null
        $target = $null
        $source = $null

        if ($verb -ceq 'FILE') {
            if (($parts.Length -ne 4 -and -not ($parts.Length -eq 6 -and $parts[4] -ceq 'SOURCE')) -or
                $parts[2] -cne 'SHA256' -or
                $parts[3] -cnotmatch '^[0-9a-f]{64}$') {
                throw "Malformed FILE record at manifest line $($idx + 1)."
            }
            $name = $parts[1]
            $kind = 'FILE'
            $sha256 = $parts[3]
            if ($parts.Length -eq 6) { $source = $parts[5] }
        } elseif ($verb -ceq 'LINK') {
            if ($parts.Length -ne 3 -and -not ($parts.Length -eq 5 -and $parts[3] -ceq 'SOURCE')) {
                throw "Malformed LINK record at manifest line $($idx + 1)."
            }
            $name = $parts[1]
            $kind = 'LINK'
            $target = $parts[2]
            if (-not (Test-WindowsSafeRelativePath $target) -or $target -ceq $name -or -not $regularFiles.Contains($target)) {
                throw "Invalid or forward LINK target '$target' at manifest line $($idx + 1)."
            }
            if ($parts.Length -eq 5) { $source = $parts[4] }
        } else {
            throw "Unknown manifest verb '$verb' at line $($idx + 1)."
        }

        if ($null -ne $source -and -not (Test-ValidSourceToken $source)) {
            throw "Invalid SOURCE token at manifest line $($idx + 1)."
        }
        if (-not (Test-WindowsSafeRelativePath $name)) {
            throw "Unsafe Windows path '$name' at manifest line $($idx + 1)."
        }
        if ($foldedNames.Contains($name) -or $foldedDirs.Contains($name)) {
            throw "Duplicate or NTFS case-colliding path '$name' at manifest line $($idx + 1)."
        }

        $segments = $name.Split([char[]]@('/'), [System.StringSplitOptions]::None)
        $parent = ''
        for ($s = 0; $s -lt ($segments.Length - 1); $s++) {
            $parent = if ($parent.Length -eq 0) { $segments[$s] } else { "$parent/$($segments[$s])" }
            if ($foldedNames.Contains($parent)) {
                throw "Path '$name' conflicts with file '$parent' at manifest line $($idx + 1)."
            }
            [void]$foldedDirs.Add($parent)
        }
        [void]$foldedNames.Add($name)
        if ($kind -ceq 'FILE') {
            [void]$regularFiles.Add($name)
        }

        $entries.Add([pscustomobject]@{
            Name   = $name
            Kind   = $kind
            Sha256 = $sha256
            Target = $target
            Source = $source
        })
    }

    return ,$entries
}

function Read-NullTerminatedAscii {
    param(
        [byte[]]$Buffer,
        [int]$Offset,
        [int]$Length
    )
    $end = $Offset
    $limit = $Offset + $Length
    while ($end -lt $limit -and $Buffer[$end] -ne 0) {
        $b = $Buffer[$end]
        if ($b -lt 32 -or $b -gt 126) {
            throw "Non-ASCII byte $b in USTAR header field at offset $Offset."
        }
        $end++
    }
    if ($end -eq $Offset) { return '' }
    return [System.Text.Encoding]::ASCII.GetString($Buffer, $Offset, $end - $Offset)
}

function Read-TarOctal {
    param(
        [byte[]]$Buffer,
        [int]$Offset,
        [int]$Length
    )
    $text = (Read-NullTerminatedAscii -Buffer $Buffer -Offset $Offset -Length $Length).Trim(' ')
    if ($text.Length -eq 0) { return [int64]0 }
    [int64]$val = 0
    foreach ($ch in $text.ToCharArray()) {
        if ($ch -lt '0' -or $ch -gt '7') {
            throw "Invalid octal value '$text' in USTAR header."
        }
        if ($val -gt ([int64]::MaxValue -shr 3)) {
            throw "Octal overflow in USTAR header."
        }
        $val = ($val * 8) + ([int]$ch - [int][char]'0')
    }
    return $val
}

function Read-UstarArchive {
    param([byte[]]$TarBytes)

    if ($null -eq $TarBytes -or $TarBytes.Length -lt 1024 -or ($TarBytes.Length % 512) -ne 0) {
        throw 'vendorfw firmware.tar is truncated or not 512-byte aligned.'
    }

    $members = @{}
    [int64]$offset = 0
    [int64]$totalPayload = 0
    $sawEnd = $false

    while ($offset -lt $TarBytes.Length) {
        $allZero = $true
        for ($i = 0; $i -lt 512; $i++) {
            if ($TarBytes[$offset + $i] -ne 0) {
                $allZero = $false
                break
            }
        }
        if ($allZero) {
            if (($offset + 1024) -gt $TarBytes.Length) {
                throw 'Truncated USTAR end-of-archive blocks.'
            }
            for ($k = $offset + 512; $k -lt $TarBytes.Length; $k++) {
                if ($TarBytes[$k] -ne 0) {
                    throw 'Unexpected non-zero trailing data after USTAR end-of-archive.'
                }
            }
            $sawEnd = $true
            break
        }

        # Verify USTAR magic "ustar\0" at 257..262.
        if ($TarBytes[$offset + 257] -ne 0x75 -or
            $TarBytes[$offset + 258] -ne 0x73 -or
            $TarBytes[$offset + 259] -ne 0x74 -or
            $TarBytes[$offset + 260] -ne 0x61 -or
            $TarBytes[$offset + 261] -ne 0x72 -or
            $TarBytes[$offset + 262] -ne 0x00) {
            throw "Archive entry at offset $offset is not standard USTAR."
        }

        $storedChecksum = Read-TarOctal -Buffer $TarBytes -Offset ($offset + 148) -Length 8
        [int64]$computedChecksum = 0
        for ($i = 0; $i -lt 512; $i++) {
            if ($i -ge 148 -and $i -lt 156) {
                $computedChecksum += 32
            } else {
                $computedChecksum += [int]$TarBytes[$offset + $i]
            }
        }
        if ($computedChecksum -ne $storedChecksum) {
            throw "USTAR header checksum mismatch at offset $offset."
        }

        $baseName = Read-NullTerminatedAscii -Buffer $TarBytes -Offset $offset -Length 100
        $prefix = Read-NullTerminatedAscii -Buffer $TarBytes -Offset ($offset + 345) -Length 155
        $fullName = if ($prefix.Length -gt 0) { "$prefix/$baseName" } else { $baseName }
        if (-not (Test-WindowsSafeRelativePath $fullName) -or $members.ContainsKey($fullName)) {
            throw "Unsafe or duplicate USTAR entry '$fullName'."
        }

        $size = Read-TarOctal -Buffer $TarBytes -Offset ($offset + 124) -Length 12
        if ($size -lt 0 -or $size -gt $script:MaxFileBytes) {
            throw "USTAR entry '$fullName' exceeds size budget ($size bytes)."
        }

        $typeflag = $TarBytes[$offset + 156]
        $offset += 512

        if ($typeflag -eq 0 -or $typeflag -eq 0x30) {
            [int64]$padded = ($size + 511) -band (-bnot [int64]511)
            if ($size -gt ($script:MaxTotalBytes - $totalPayload) -or $padded -gt ($TarBytes.Length - $offset)) {
                throw "USTAR entry '$fullName' exceeds archive bounds or total memory budget."
            }
            $totalPayload += $size
            $payload = New-Object byte[] $size
            if ($size -gt 0) {
                [System.Buffer]::BlockCopy($TarBytes, [int]$offset, $payload, 0, [int]$size)
            }
            for ($p = $offset + $size; $p -lt ($offset + $padded); $p++) {
                if ($TarBytes[$p] -ne 0) {
                    throw "Non-zero padding after USTAR entry '$fullName'."
                }
            }
            $members[$fullName] = [pscustomobject]@{
                Kind   = 'FILE'
                Bytes  = $payload
                Sha256 = (Get-Sha256Hex -Bytes $payload)
                Target = $null
            }
            $offset += $padded
        } elseif ($typeflag -eq 0x31) {
            if ($size -ne 0) {
                throw "USTAR hardlink '$fullName' must have zero size."
            }
            $target = Read-NullTerminatedAscii -Buffer $TarBytes -Offset ($offset - 512 + 157) -Length 100
            if (-not (Test-WindowsSafeRelativePath $target)) {
                throw "Unsafe USTAR hardlink target '$target' for '$fullName'."
            }
            $members[$fullName] = [pscustomobject]@{
                Kind   = 'LINK'
                Bytes  = $null
                Sha256 = $null
                Target = $target
            }
        } else {
            throw "Refusing unsupported USTAR entry type $typeflag for '$fullName' (symlinks and special files are forbidden)."
        }

        if ($members.Count -gt $script:MaxEntries) {
            throw 'USTAR archive exceeds maximum entry limit.'
        }
    }

    if (-not $sawEnd -or $members.Count -eq 0) {
        throw 'vendorfw firmware.tar is empty or missing end-of-archive marker.'
    }

    return $members
}

function Resolve-VendorFwSource {
    param([string]$ExplicitDir)

    if (-not [string]::IsNullOrWhiteSpace($ExplicitDir)) {
        return [pscustomobject]@{
            Directory     = $ExplicitDir
            MountedLetter = $null
        }
    }

    foreach ($letter in @('S', 'Y', 'Z', 'E', 'F', 'V')) {
        $candidate = "${letter}:\vendorfw"
        if ((Test-Path -LiteralPath (Join-Path $candidate 'firmware.tar') -PathType Leaf) -and
            (Test-Path -LiteralPath (Join-Path $candidate 'manifest.txt') -PathType Leaf)) {
            return [pscustomobject]@{
                Directory     = $candidate
                MountedLetter = $null
            }
        }
    }

    $usedLetters = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($drive in [System.IO.DriveInfo]::GetDrives()) {
        [void]$usedLetters.Add($drive.Name.Substring(0, 1))
    }

    $freeLetter = $null
    foreach ($code in [int][char]'Z'..[int][char]'M') {
        $cand = [string][char]$code
        if (-not $usedLetters.Contains($cand)) {
            $freeLetter = $cand
            break
        }
    }
    if ($null -eq $freeLetter) {
        throw 'No free drive letter available to mount the EFI System Partition.'
    }

    $mountOutput = & mountvol.exe "${freeLetter}:" /S 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to mount EFI System Partition via mountvol ${freeLetter}: /S (run as Administrator): $mountOutput"
    }

    return [pscustomobject]@{
        Directory     = "${freeLetter}:\vendorfw"
        MountedLetter = $freeLetter
    }
}

$sourceInfo = Resolve-VendorFwSource -ExplicitDir $VendorFwDir
try {
    $tarPath = Join-Path $sourceInfo.Directory 'firmware.tar'
    $manifestPath = Join-Path $sourceInfo.Directory 'manifest.txt'
    if (-not (Test-Path -LiteralPath $tarPath -PathType Leaf)) {
        throw "Missing vendorfw archive: $tarPath"
    }
    if (-not (Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
        throw "Missing vendorfw manifest: $manifestPath"
    }

    $manifestBytes = [System.IO.File]::ReadAllBytes($manifestPath)
    $tarBytes = [System.IO.File]::ReadAllBytes($tarPath)

    $entries = Read-ManifestEntries -ManifestBytes $manifestBytes
    $members = Read-UstarArchive -TarBytes $tarBytes

    if ($members.Count -ne $entries.Count) {
        throw "Archive entry count ($($members.Count)) disagrees with manifest entry count ($($entries.Count))."
    }

    $verifiedFiles = [System.Collections.Generic.List[object]]::new()
    $verifiedByName = @{}

    foreach ($entry in $entries) {
        if (-not $members.ContainsKey($entry.Name)) {
            throw "Manifest entry '$($entry.Name)' is missing from firmware.tar."
        }
        $member = $members[$entry.Name]
        if ($entry.Kind -ceq 'FILE') {
            if ($member.Kind -cne 'FILE') {
                throw "Archive kind mismatch for '$($entry.Name)' (expected FILE)."
            }
            if ($member.Sha256 -cne $entry.Sha256) {
                throw "SHA-256 mismatch for '$($entry.Name)': manifest=$($entry.Sha256) archive=$($member.Sha256)"
            }
            $record = [pscustomobject]@{
                RelativePath = $entry.Name
                Sha256       = $member.Sha256
                Bytes        = $member.Bytes
                FromLink     = $null
                Source       = $entry.Source
            }
            $verifiedByName[$entry.Name] = $record
            $verifiedFiles.Add($record)
        } else {
            if ($member.Kind -cne 'LINK' -or $member.Target -cne $entry.Target) {
                throw "Hardlink mismatch for '$($entry.Name)' (expected target '$($entry.Target)')."
            }
            if (-not $verifiedByName.ContainsKey($entry.Target)) {
                throw "Hardlink target '$($entry.Target)' for '$($entry.Name)' was not verified."
            }
            $targetRecord = $verifiedByName[$entry.Target]
            $record = [pscustomobject]@{
                RelativePath = $entry.Name
                Sha256       = $targetRecord.Sha256
                Bytes        = $targetRecord.Bytes
                FromLink     = $entry.Target
                Source       = $entry.Source
            }
            $verifiedByName[$entry.Name] = $record
            $verifiedFiles.Add($record)
        }
    }

    if (-not $VerifyOnly) {
        $destFull = [System.IO.Path]::GetFullPath($Destination)
        $parentDir = [System.IO.Path]::GetDirectoryName($destFull)
        if (-not (Test-Path -LiteralPath $parentDir -PathType Container)) {
            [void](New-Item -ItemType Directory -Path $parentDir -Force)
        }

        $stagingDir = Join-Path $parentDir (".aurora-firmware.staging.$PID.$([guid]::NewGuid().ToString('N'))")
        $backupDir = Join-Path $parentDir (".aurora-firmware.prev.$PID.$([guid]::NewGuid().ToString('N'))")
        [void](New-Item -ItemType Directory -Path $stagingDir -Force)

        # What is there now. Files the new set does not provide, and keep-list
        # files, are carried over; nothing that is already there is lost.
        $keepPatterns = [System.Collections.Generic.List[string]]::new()
        $keepPatterns.Add('apple\mesacal-*.bin')
        $keepPatterns.Add('apple\msrk-*.bin')
        if (-not $KeepList) { $KeepList = Join-Path $destFull 'aurora-keep.txt' }
        if (Test-Path -LiteralPath $KeepList -PathType Leaf) {
            foreach ($line in [System.IO.File]::ReadAllLines($KeepList)) {
                $t = $line.Trim()
                if ($t -and -not $t.StartsWith('#')) { $keepPatterns.Add($t.Replace('/', '\')) }
            }
        }
        $existing = [System.Collections.Generic.Dictionary[string, string]]::new([System.StringComparer]::OrdinalIgnoreCase)
        if (Test-Path -LiteralPath $destFull -PathType Container) {
            foreach ($f in Get-ChildItem -LiteralPath $destFull -Recurse -File -Force) {
                $existing[$f.FullName.Substring($destFull.Length).TrimStart('\')] = $f.FullName
            }
        }
        $isKept = {
            param([string]$rel)
            foreach ($k in $keepPatterns) { if ($rel -like $k) { return $true } }
            return $false
        }
        $provided = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)

        try {
            foreach ($rec in $verifiedFiles) {
                $winRel = $rec.RelativePath.Replace('/', '\')
                if ($existing.ContainsKey($winRel) -and (& $isKept $winRel)) {
                    Write-Output "  keep-list: existing $winRel kept, vendorfw copy not used"
                    continue
                }
                [void]$provided.Add($winRel)
                $outFile = Join-Path $stagingDir $winRel
                $outDir = [System.IO.Path]::GetDirectoryName($outFile)
                if (-not (Test-Path -LiteralPath $outDir -PathType Container)) {
                    [void](New-Item -ItemType Directory -Path $outDir -Force)
                }
                [System.IO.File]::WriteAllBytes($outFile, $rec.Bytes)
                $readBack = [System.IO.File]::ReadAllBytes($outFile)
                $readHash = Get-Sha256Hex -Bytes $readBack
                if ($readHash -cne $rec.Sha256) {
                    throw "On-disk verification failed for staged file '$outFile'."
                }
            }
            [void]$provided.Add('manifest.txt')
            $carried = 0
            foreach ($rel in $existing.Keys) {
                if ($provided.Contains($rel)) { continue }
                $src = $existing[$rel]
                $outFile = Join-Path $stagingDir $rel
                $outDir = [System.IO.Path]::GetDirectoryName($outFile)
                if (-not (Test-Path -LiteralPath $outDir -PathType Container)) {
                    [void](New-Item -ItemType Directory -Path $outDir -Force)
                }
                $bytes = [System.IO.File]::ReadAllBytes($src)
                [System.IO.File]::WriteAllBytes($outFile, $bytes)
                if ((Get-Sha256Hex -Bytes ([System.IO.File]::ReadAllBytes($outFile))) -cne (Get-Sha256Hex -Bytes $bytes)) {
                    throw "On-disk verification failed for carried-over file '$outFile'."
                }
                $why = if (& $isKept $rel) { 'keep-list' } else { 'not in vendorfw' }
                Write-Output "  carried over ($why): $rel"
                $carried++
            }
            if ($carried) { Write-Output "  $carried existing file(s) carried over into the new $Destination" }
            [System.IO.File]::WriteAllBytes((Join-Path $stagingDir 'manifest.txt'), $manifestBytes)

            $hadPrevious = Test-Path -LiteralPath $destFull
            if ($hadPrevious) {
                Move-Item -LiteralPath $destFull -Destination $backupDir
            }
            try {
                Move-Item -LiteralPath $stagingDir -Destination $destFull
            } catch {
                if ($hadPrevious -and (Test-Path -LiteralPath $backupDir) -and -not (Test-Path -LiteralPath $destFull)) {
                    Move-Item -LiteralPath $backupDir -Destination $destFull
                }
                throw
            }
            if ($hadPrevious -and (Test-Path -LiteralPath $backupDir)) {
                Remove-Item -LiteralPath $backupDir -Recurse -Force
            }
        } catch {
            if (Test-Path -LiteralPath $stagingDir) {
                Remove-Item -LiteralPath $stagingDir -Recurse -Force -ErrorAction SilentlyContinue
            }
            throw
        }

        if ($ProvisionCentauriHash) {
            $resolvedModel = $CentauriModel
            if (-not $PSBoundParameters.ContainsKey('CentauriModel')) {
                $biosKey = 'HKLM:\HARDWARE\DESCRIPTION\System\BIOS'
                $detectedModel = $null
                if (Test-Path -LiteralPath $biosKey) {
                    try {
                        $boardProduct = (Get-ItemProperty -LiteralPath $biosKey -Name 'BaseBoardProduct' -ErrorAction Stop).BaseBoardProduct
                        if (-not [string]::IsNullOrWhiteSpace($boardProduct)) {
                            $candidate = $boardProduct.Trim().ToLowerInvariant()
                            if ($candidate.EndsWith('ap') -and $candidate.Length -gt 2) {
                                $candidate = $candidate.Substring(0, $candidate.Length - 2)
                            }
                            if ($candidate -cmatch '^[jk][0-9]+[a-z]*$') {
                                $detectedModel = $candidate
                            }
                        }
                    } catch {
                        $detectedModel = $null
                    }
                }
                if ($null -ne $detectedModel -and $verifiedByName.ContainsKey("apple/centauri/$detectedModel-ftab.bin")) {
                    $resolvedModel = $detectedModel
                } elseif (-not $verifiedByName.ContainsKey("apple/centauri/$resolvedModel-ftab.bin")) {
                    $avail = @($verifiedFiles | Where-Object { $_.RelativePath -like 'apple/centauri/*-ftab.bin' })
                    if ($avail.Count -eq 1) {
                        $centauriKey = $avail[0].RelativePath
                    }
                }
            }
            if (-not (Get-Variable -Name 'centauriKey' -Scope Local -ErrorAction SilentlyContinue)) {
                $centauriKey = "apple/centauri/$resolvedModel-ftab.bin"
            }
            if ($centauriKey -cnotmatch '^apple/centauri/[jk][0-9]+[a-z]*-ftab\.bin$') {
                throw "Invalid CentauriModel identifier: '$resolvedModel'"
            }
            if (-not $verifiedByName.ContainsKey($centauriKey)) {
                throw "Cannot provision Centauri hash: '$centauriKey' is absent from staged vendorfw."
            }
            $hashBytes = ConvertFrom-Hex64 -Hex $verifiedByName[$centauriKey].Sha256
            $enumBase = 'HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\AURA8130'
            if (-not (Test-Path -LiteralPath $enumBase)) {
                throw "ACPI\AURA8130 device enum key not found; install AppleCentauriBus first."
            }
            $instances = @(Get-ChildItem -LiteralPath $enumBase)
            if ($instances.Count -eq 0) {
                throw 'No ACPI\AURA8130 device instances found in registry.'
            }
            foreach ($inst in $instances) {
                $paramsKey = Join-Path $inst.PSPath 'Device Parameters'
                if (-not (Test-Path -LiteralPath $paramsKey)) {
                    [void](New-Item -Path $paramsKey -Force)
                }
                Set-ItemProperty -LiteralPath $paramsKey -Name 'FirmwareSha256' -Value $hashBytes -Type Binary
                Write-Output "Provisioned FirmwareSha256 ($($verifiedByName[$centauriKey].Sha256)) on $paramsKey"
            }
        }
    }

    $ispCount = @($verifiedFiles | Where-Object { $_.RelativePath -like 'apple/isp_*.dat' }).Count
    $alsPresent = $verifiedByName.ContainsKey('apple/aop-als-cal.bin') -or $verifiedByName.ContainsKey('apple/j700-aop-als-cal.bin') -or $verifiedByName.ContainsKey('apple/j804-aop-als-cal.bin')
    $centauriList = @($verifiedFiles | Where-Object { $_.RelativePath -like 'apple/centauri/*-ftab.bin' })
    $brcmCount = @($verifiedFiles | Where-Object { $_.RelativePath -like 'brcm/*' }).Count
    $mtpCount = @($verifiedFiles | Where-Object { $_.RelativePath -like 'apple/tpmtfw-*.bin' }).Count

    $modeLabel = if ($VerifyOnly) { 'VERIFIED' } else { 'STAGED' }
    Write-Output "$modeLabel $($verifiedFiles.Count) vendor firmware files from $($sourceInfo.Directory) -> $Destination"
    Write-Output "  ISP setfiles: $ispCount | ALS cal: $alsPresent | Centauri FTABs: $($centauriList.Count) | Broadcom: $brcmCount | MTP: $mtpCount"
    foreach ($c in $centauriList) {
        Write-Output "  Centauri $($c.RelativePath) SHA256=$($c.Sha256)"
    }
} finally {
    if ($null -ne $sourceInfo.MountedLetter) {
        & mountvol.exe "$($sourceInfo.MountedLetter):" /D 2>$null | Out-Null
    }
}
