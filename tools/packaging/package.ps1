# Package the Windows x64 build for distribution.
#
# Produces, in the output directory:
#   PluginRack-<version>-win64-portable.zip   app, Microsoft runtime, licenses, notices, notes
#   PluginRack-<version>-win64-symbols.zip    matching PluginRack.pdb
#   PluginRack-<version>-win64-setup.exe      Inno Setup installer (-Installer)
#   SHA256SUMS.txt                           checksums of the planned artifacts
#   release-notes.md                         notes for the release page
#
# The version defaults to the numeric CMake project version. Pass the full
# version (for example 2.4.0-beta.1 from a v2.4.0-beta.1 tag) to mark a
# pre-release; its numeric part must match CMakeLists.txt and the executable's
# version resource.
#
# Examples:
#   ./tools/packaging/package.ps1
#   ./tools/packaging/package.ps1 -Version 2.4.0-beta.1
#   ./tools/packaging/package.ps1 -Version 2.4.0-beta.1 -Installer -Release -Sign `
#       -Certificate $env:PLUGINRACK_SIGNING_PFX
[CmdletBinding()]
param(
    [string]$Version,
    [string]$BuildDir,
    [string]$OutputDir,
    [string]$RuntimeDir,
    [string]$RuntimeInstaller,
    [string]$NoticePath,
    [string]$LicensePath,
    [string]$GplLicensePath,
    [string]$ThirdPartyLicensesPath,
    [string]$ReleaseNotesTemplate,
    [string]$SBOM,
    [string]$InnoSetupCompiler,
    [string]$SignTool,
    [string]$Certificate,
    [string]$CertificatePasswordEnv = "PLUGINRACK_SIGN_CERT_PASSWORD",
    [string]$ThumbprintLog,
    [string]$TimestampUrl = "http://timestamp.digicert.com",
    [switch]$Installer,
    [switch]$Sign,
    [switch]$Release,
    [switch]$AllowUnsigned,
    [switch]$Force
)

$ErrorActionPreference = "Stop"
$script:ImportedSigningThumbprints = @()

$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$sourceUrl = "https://github.com/PixelAxolotl/PluginRack"

if (-not $BuildDir) { $BuildDir = Join-Path $repoRoot "build\dev\app\pluginrack_app_artefacts\Release" }
if (-not $OutputDir) { $OutputDir = Join-Path $repoRoot "dist" }
if (-not $NoticePath) { $NoticePath = Join-Path $repoRoot "NOTICE" }
if (-not $LicensePath) { $LicensePath = Join-Path $repoRoot "LICENSE" }
if (-not $GplLicensePath) { $GplLicensePath = Join-Path $repoRoot "GPL-3.0.txt" }
if (-not $ThirdPartyLicensesPath) { $ThirdPartyLicensesPath = Join-Path $PSScriptRoot "third-party-licenses.txt" }
if (-not $ReleaseNotesTemplate) { $ReleaseNotesTemplate = Join-Path $PSScriptRoot "release-notes.md" }
if (-not $ThumbprintLog) { $ThumbprintLog = Join-Path ([IO.Path]::GetTempPath()) "pluginrack-signing-thumbprints.txt" }
$officialGplSha256 = "3972DC9744F6499F0F9B2DBF76696F2AE7AD8AF9B23DDE66D6AF86C9DFB36986"

function Write-TextFile {
    param([string]$Path, [string]$Text)
    # BOM-less UTF-8: Windows PowerShell 5.1 otherwise writes a BOM that shows
    # up in release notes and README files.
    [IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
}

function Read-LeU16 {
    param([byte[]]$Bytes, [int]$Offset)
    if ($Offset -lt 0 -or ($Offset + 2) -gt $Bytes.Length) { throw "Unexpected end of file at offset $Offset" }
    return [BitConverter]::ToUInt16($Bytes, $Offset)
}

function Read-LeU32 {
    param([byte[]]$Bytes, [int]$Offset)
    if ($Offset -lt 0 -or ($Offset + 4) -gt $Bytes.Length) { throw "Unexpected end of file at offset $Offset" }
    return [BitConverter]::ToUInt32($Bytes, $Offset)
}

function Convert-PeRvaToOffset {
    param([byte[]]$Bytes, [int]$SectionTable, [int]$SectionCount, [uint32]$Rva)
    for ($i = 0; $i -lt $SectionCount; $i++) {
        $section = $SectionTable + ($i * 40)
        $virtualSize = Read-LeU32 $Bytes ($section + 8)
        $virtualAddress = Read-LeU32 $Bytes ($section + 12)
        $rawSize = Read-LeU32 $Bytes ($section + 16)
        $rawPointer = Read-LeU32 $Bytes ($section + 20)
        $span = [Math]::Max($virtualSize, $rawSize)
        if ($Rva -ge $virtualAddress -and $Rva -lt ($virtualAddress + $span)) {
            return [int]($rawPointer + ($Rva - $virtualAddress))
        }
    }
    throw "RVA 0x$('{0:X}' -f $Rva) is not inside any PE section"
}

function Get-PeCodeViewRecord {
    param([string]$ExecutablePath)
    $bytes = [IO.File]::ReadAllBytes($ExecutablePath)
    if ($bytes.Length -lt 0x40 -or $bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) {
        throw "not a PE executable (missing MZ header)"
    }
    $peOffset = [int](Read-LeU32 $bytes 0x3C)
    if (($peOffset + 24) -gt $bytes.Length -or
        $bytes[$peOffset] -ne 0x50 -or $bytes[$peOffset + 1] -ne 0x45 -or
        $bytes[$peOffset + 2] -ne 0 -or $bytes[$peOffset + 3] -ne 0) {
        throw "not a PE executable (missing PE header)"
    }
    $sectionCount = [int](Read-LeU16 $bytes ($peOffset + 6))
    $optionalSize = [int](Read-LeU16 $bytes ($peOffset + 20))
    $optional = $peOffset + 24
    if (($optional + $optionalSize) -gt $bytes.Length) { throw "truncated PE optional header" }
    $magic = Read-LeU16 $bytes $optional
    if ($magic -eq 0x10B) {
        $dataDirectory = $optional + 96
    } elseif ($magic -eq 0x20B) {
        $dataDirectory = $optional + 112
    } else {
        throw "unsupported PE optional header magic 0x$('{0:X}' -f $magic)"
    }
    $directoryCount = Read-LeU32 $bytes ($dataDirectory - 4)
    if ($directoryCount -le 6) { throw "PE has no debug directory entry" }
    $debugRva = Read-LeU32 $bytes ($dataDirectory + (6 * 8))
    $debugSize = Read-LeU32 $bytes ($dataDirectory + (6 * 8) + 4)
    if ($debugRva -eq 0 -or $debugSize -lt 28) { throw "PE has no debug directory" }
    $sectionTable = $optional + $optionalSize
    if (($sectionTable + ($sectionCount * 40)) -gt $bytes.Length) { throw "truncated PE section table" }
    $debugOffset = Convert-PeRvaToOffset $bytes $sectionTable $sectionCount $debugRva
    if (($debugOffset + $debugSize) -gt $bytes.Length) { throw "debug directory extends past the end of the file" }

    $entryCount = [int][Math]::Floor($debugSize / 28)
    for ($i = 0; $i -lt $entryCount; $i++) {
        $entry = $debugOffset + ($i * 28)
        $debugType = Read-LeU32 $bytes ($entry + 12)
        if ($debugType -ne 2) { continue }
        $dataSize = [int](Read-LeU32 $bytes ($entry + 16))
        $dataRva = Read-LeU32 $bytes ($entry + 20)
        $dataPointer = [int](Read-LeU32 $bytes ($entry + 24))
        $dataOffset = $dataPointer
        if ($dataOffset -eq 0) { $dataOffset = Convert-PeRvaToOffset $bytes $sectionTable $sectionCount $dataRva }
        if ($dataSize -lt 24 -or ($dataOffset + $dataSize) -gt $bytes.Length) {
            throw "CodeView debug record extends past the end of the file"
        }
        if ($bytes[$dataOffset] -ne 0x52 -or $bytes[$dataOffset + 1] -ne 0x53 -or
            $bytes[$dataOffset + 2] -ne 0x44 -or $bytes[$dataOffset + 3] -ne 0x53) {
            throw "CodeView debug record is not in RSDS format"
        }
        $guidHex = ([BitConverter]::ToString($bytes, $dataOffset + 4, 16)).Replace("-", "")
        $age = Read-LeU32 $bytes ($dataOffset + 20)
        $pathEnd = $dataOffset + 24
        while ($pathEnd -lt ($dataOffset + $dataSize) -and $bytes[$pathEnd] -ne 0) { $pathEnd++ }
        $pdbName = [Text.Encoding]::ASCII.GetString($bytes, $dataOffset + 24, $pathEnd - ($dataOffset + 24))
        return [pscustomobject]@{ GuidHex = $guidHex; Age = $age; PdbPath = $pdbName }
    }
    throw "PE has no CodeView RSDS debug record"
}

function Get-PdbIdentity {
    param([string]$PdbPath)
    $bytes = [IO.File]::ReadAllBytes($PdbPath)
    $signature = [byte[]]@(
        0x4D, 0x69, 0x63, 0x72, 0x6F, 0x73, 0x6F, 0x66, 0x74, 0x20,
        0x43, 0x2F, 0x43, 0x2B, 0x2B, 0x20, 0x4D, 0x53, 0x46, 0x20, 0x37, 0x2E, 0x30, 0x30,
        0x0D, 0x0A, 0x1A, 0x44, 0x53, 0x00, 0x00, 0x00
    )
    if ($bytes.Length -lt 56) { throw "not a PDB file (too short for an MSF 7.0 superblock)" }
    for ($i = 0; $i -lt $signature.Length; $i++) {
        if ($bytes[$i] -ne $signature[$i]) { throw "not an MSF 7.0 PDB file" }
    }
    $blockSize = [int](Read-LeU32 $bytes 32)
    $blockCount = Read-LeU32 $bytes 40
    $directorySize = [int](Read-LeU32 $bytes 44)
    $blockMapBlock = [int](Read-LeU32 $bytes 52)
    if ($blockSize -lt 512 -or $blockSize -gt 65536 -or ($blockSize % 512) -ne 0) {
        throw "PDB has an invalid block size $blockSize"
    }
    if ($directorySize -le 0 -or $blockCount -eq 0 -or
        ([uint64]$blockCount * [uint64]$blockSize) -gt [uint64]$bytes.Length) {
        throw "PDB superblock describes data past the end of the file"
    }
    if ($blockMapBlock -lt 0 -or $blockMapBlock -ge $blockCount -or
        (($blockMapBlock + 1) * $blockSize) -gt $bytes.Length) {
        throw "PDB block map is outside the file"
    }
    $directoryBlocks = [int][Math]::Ceiling($directorySize / $blockSize)
    if ($directoryBlocks * 4 -gt $blockSize) { throw "PDB directory block map is too large" }
    $directory = New-Object byte[] $directorySize
    $copied = 0
    for ($i = 0; $i -lt $directoryBlocks; $i++) {
        $block = [int](Read-LeU32 $bytes ($blockMapBlock * $blockSize + $i * 4))
        if ($block -lt 0 -or $block -ge $blockCount) { throw "PDB directory block index is out of range" }
        $offset = $block * $blockSize
        if ($offset + $blockSize -gt $bytes.Length) { throw "PDB directory block is truncated" }
        $take = [Math]::Min($blockSize, $directorySize - $copied)
        [Array]::Copy($bytes, $offset, $directory, $copied, $take)
        $copied += $take
    }
    $streamCount = [int](Read-LeU32 $directory 0)
    if ($streamCount -lt 2) { throw "PDB has no PDB information stream" }
    if ((4 + 4 * $streamCount) -gt $directorySize) { throw "PDB stream table is truncated" }
    $stream0Size = Read-LeU32 $directory 4
    $stream1Size = Read-LeU32 $directory 8
    $blockListOffset = 4 + 4 * $streamCount
    $stream0Blocks = [int][Math]::Ceiling($stream0Size / $blockSize)
    $stream1Offset = $blockListOffset + ($stream0Blocks * 4)
    if (($stream1Offset + 4) -gt $directorySize) { throw "PDB stream 1 block list is truncated" }
    if ($stream1Size -lt 28) { throw "PDB information stream is too small" }
    $stream1Block = [int](Read-LeU32 $directory $stream1Offset)
    if ($stream1Block -lt 0 -or $stream1Block -ge $blockCount) {
        throw "PDB information stream block is out of range"
    }
    $stream1 = $stream1Block * $blockSize
    if (($stream1 + 28) -gt $bytes.Length) { throw "PDB information stream extends past the end of the file" }
    $age = Read-LeU32 $bytes ($stream1 + 8)
    $guidHex = ([BitConverter]::ToString($bytes, $stream1 + 12, 16)).Replace("-", "")
    return [pscustomobject]@{ GuidHex = $guidHex; Age = $age }
}

function Get-ExeVersionResource {
    param([string]$Path)
    try {
        $info = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($Path)
    } catch {
        throw "Could not read the version resource from ${Path}: $($_.Exception.Message)"
    }
    if ([string]::IsNullOrWhiteSpace($info.FileVersion)) {
        throw "Executable $Path has no version resource"
    }
    return "$($info.FileMajorPart).$($info.FileMinorPart).$($info.FileBuildPart).$($info.FilePrivatePart)"
}

function Get-DisplayVersionMarker {
    param([string]$ExecutablePath)
    $bytes = [IO.File]::ReadAllBytes($ExecutablePath)
    $text = [Text.Encoding]::GetEncoding(28591).GetString($bytes)
    $prefix = "PLUGINRACK_DISPLAY_VERSION="
    $values = @()
    $index = 0
    while ($true) {
        $found = $text.IndexOf($prefix, $index, [StringComparison]::Ordinal)
        if ($found -lt 0) { break }
        $valueStart = $found + $prefix.Length
        $terminator = $text.IndexOf([char]0, $valueStart)
        if ($terminator -lt 0) {
            throw "PLUGINRACK_DISPLAY_VERSION marker in $ExecutablePath has no terminator"
        }
        $values += $text.Substring($valueStart, $terminator - $valueStart)
        $index = $found + 1
    }
    if ($values.Count -eq 0) {
        throw "Executable $ExecutablePath has no PLUGINRACK_DISPLAY_VERSION marker"
    }
    if ($values.Count -gt 1) {
        throw "Executable $ExecutablePath has $($values.Count) PLUGINRACK_DISPLAY_VERSION markers; exactly one is required"
    }
    return $values[0]
}

function Find-VcRedistRoot {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path -LiteralPath $vswhere)) { return $null }
    $vsRoot = (& $vswhere -latest -products * -property installationPath | Select-Object -First 1)
    if (-not $vsRoot) { return $null }
    $redistRoot = Join-Path $vsRoot.Trim() "VC\Redist\MSVC"
    if (Test-Path -LiteralPath $redistRoot) { return $redistRoot }
    return $null
}

function Find-VcRuntimeDir {
    $redistRoot = Find-VcRedistRoot
    if (-not $redistRoot) { return $null }
    return Get-ChildItem -LiteralPath $redistRoot -Directory |
        Sort-Object Name -Descending |
        ForEach-Object { Get-ChildItem -Path (Join-Path $_.FullName "x64\Microsoft.VC*.CRT") -Directory -ErrorAction SilentlyContinue } |
        Select-Object -First 1 -ExpandProperty FullName
}

function Find-VcRuntimeInstaller {
    $redistRoot = Find-VcRedistRoot
    if (-not $redistRoot) { return $null }
    return Get-ChildItem -Path (Join-Path $redistRoot "*\vc_redist.x64.exe") -File -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending |
        Select-Object -First 1 -ExpandProperty FullName
}

function Resolve-SignTool {
    $candidates = @($SignTool, (Get-Command signtool.exe -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source))
    $kitsRoot = Join-Path ${env:ProgramFiles(x86)} "Windows Kits\10\bin"
    if (Test-Path -LiteralPath $kitsRoot) {
        $candidates += Get-ChildItem -LiteralPath $kitsRoot -Directory |
            Sort-Object Name -Descending |
            ForEach-Object { Join-Path $_.FullName "x64\signtool.exe" }
    }
    foreach ($candidate in $candidates) {
        if ($candidate -and (Test-Path -LiteralPath $candidate -PathType Leaf)) { return $candidate }
    }
    throw "signtool.exe was not found. Install the Windows SDK signing tools or pass -SignTool."
}

function Resolve-InnoCompiler {
    $candidates = @(
        $InnoSetupCompiler,
        (Get-Command iscc.exe -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source),
        (Join-Path ${env:ProgramFiles(x86)} "Inno Setup 6\ISCC.exe"),
        (Join-Path $env:ProgramFiles "Inno Setup 6\ISCC.exe")
    )
    foreach ($candidate in $candidates) {
        if ($candidate -and (Test-Path -LiteralPath $candidate -PathType Leaf)) {
            $versionInfo = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($candidate)
            $major = $versionInfo.FileMajorPart
            $minor = $versionInfo.FileMinorPart
            # 0.0 means the file records no version, as with the Chocolatey launcher.
            # The installer recipe then rejects an old compiler while compiling.
            $known = $major -ne 0 -or $minor -ne 0
            if ($known -and ($major -lt 6 -or ($major -eq 6 -and $minor -lt 3))) {
                throw "Inno Setup 6.3 or newer is required to build the installer; found $major.$minor at $candidate."
            }
            return $candidate
        }
    }
    throw "Inno Setup 6 compiler (ISCC.exe) was not found. Install Inno Setup 6.3 or newer or pass -InnoSetupCompiler."
}

function Import-SigningCertificate {
    $certificatePassword = [Environment]::GetEnvironmentVariable($CertificatePasswordEnv)
    $securePassword = $null
    $before = @{}
    foreach ($existing in Get-ChildItem -Path Cert:\CurrentUser\My) { $before[$existing.Thumbprint] = $true }
    try {
        $securePassword = ConvertTo-SecureString -String $certificatePassword -AsPlainText -Force
        $imported = @(Import-PfxCertificate -FilePath $Certificate -CertStoreLocation Cert:\CurrentUser\My -Password $securePassword)
    } finally {
        [Environment]::SetEnvironmentVariable($CertificatePasswordEnv, $null, 'Process')
        if ($CertificatePasswordEnv -ne "PLUGINRACK_SIGN_CERT_PASSWORD") {
            [Environment]::SetEnvironmentVariable("PLUGINRACK_SIGN_CERT_PASSWORD", $null, 'Process')
        }
        $certificatePassword = $null
        $securePassword = $null
    }
    $newThumbprints = @(
        Get-ChildItem -Path Cert:\CurrentUser\My |
            Where-Object { -not $before.ContainsKey($_.Thumbprint) } |
            ForEach-Object { $_.Thumbprint }
    )
    if ($newThumbprints.Count -eq 0) {
        throw "Importing $Certificate did not add a new certificate to Cert:\CurrentUser\My."
    }
    $script:ImportedSigningThumbprints = $newThumbprints
    $logPath = $ThumbprintLog
    if (-not [IO.Path]::IsPathRooted($logPath)) { $logPath = Join-Path (Get-Location).Path $logPath }
    $logDirectory = Split-Path -Parent $logPath
    if ($logDirectory -and -not (Test-Path -LiteralPath $logDirectory)) {
        New-Item -ItemType Directory -Force -Path $logDirectory | Out-Null
    }
    Set-Content -LiteralPath $logPath -Value $newThumbprints -Encoding ASCII
    $leaf = $imported | Where-Object { $_.HasPrivateKey } | Select-Object -First 1
    if (-not $leaf) { throw "Signing certificate $Certificate has no private key." }
    return $leaf.Thumbprint
}

function Remove-ImportedSigningCertificates {
    $errors = @()
    $remaining = @()
    foreach ($thumbprint in @($script:ImportedSigningThumbprints)) {
        $certPath = "Cert:\CurrentUser\My\$thumbprint"
        try {
            if (Test-Path -LiteralPath $certPath) {
                Remove-Item -LiteralPath $certPath -Force -ErrorAction Stop
            }
        } catch {
            $errors += "could not remove $thumbprint ($($_.Exception.Message))"
        }
        if (Test-Path -LiteralPath $certPath) { $remaining += $thumbprint }
    }
    $script:ImportedSigningThumbprints = @()
    if ($errors.Count -gt 0 -or $remaining.Count -gt 0) {
        $details = @()
        if ($errors.Count -gt 0) { $details += ($errors -join '; ') }
        if ($remaining.Count -gt 0) { $details += "still present in Cert:\CurrentUser\My: $($remaining -join ', ')" }
        throw "Signing certificate cleanup failed: $($details -join '; ')"
    }
}

function Invoke-SignFile {
    param([string]$Path, [string]$Thumbprint)
    $signToolPath = Resolve-SignTool
    & $signToolPath sign /fd SHA256 /sha1 $Thumbprint /tr $TimestampUrl /td SHA256 $Path
    if ($LASTEXITCODE -ne 0) { throw "Signing failed for $Path (signtool exit code $LASTEXITCODE)" }
    & $signToolPath verify /pa $Path
    if ($LASTEXITCODE -ne 0) { throw "Signature verification failed for $Path" }
}

# ---- Version -------------------------------------------------------------
$cmakeLists = Get-Content -LiteralPath (Join-Path $repoRoot "CMakeLists.txt") -Raw
if ($cmakeLists -notmatch 'project\s*\(\s*PluginRack\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') {
    throw "Could not read the PluginRack version from CMakeLists.txt"
}
$cmakeVersion = $Matches[1]

if (-not $Version) { $Version = $cmakeVersion }
$Version = $Version.Trim()
if ($Version.StartsWith("v")) { $Version = $Version.Substring(1) }
if ($Version -notmatch '^([0-9]+\.[0-9]+\.[0-9]+)(-[0-9A-Za-z.-]+)?$') {
    throw "Version '$Version' is not a MAJOR.MINOR.PATCH version with an optional pre-release suffix"
}
$numericVersion = $Matches[1]
$prerelease = [bool]$Matches[2]
if ($numericVersion -ne $cmakeVersion) {
    throw "Version '$Version' does not match the CMake project version '$cmakeVersion' in CMakeLists.txt. Bump both together."
}

# ---- Inputs and release guards -------------------------------------------
$executable = Join-Path $BuildDir "PluginRack.exe"
if (-not (Test-Path -LiteralPath $executable -PathType Leaf)) {
    throw "Built application not found at $executable. Build the app first or pass -BuildDir."
}
$symbols = Join-Path $BuildDir "PluginRack.pdb"
if (-not (Test-Path -LiteralPath $symbols -PathType Leaf)) {
    throw "Symbols not found at $symbols; a package without matching symbols cannot resolve crash reports."
}

$exeVersion = Get-ExeVersionResource -Path $executable
$expectedResourceVersion = "$numericVersion.0"
if ($exeVersion -ne $expectedResourceVersion) {
    throw "Executable version resource is '$exeVersion' but the requested version is '$Version' (expected '$expectedResourceVersion'). Rebuild the app for this version."
}
$displayMarker = Get-DisplayVersionMarker -ExecutablePath $executable
if ($displayMarker -cne $Version) {
    throw "Executable display-version marker is '$displayMarker' but the requested version is '$Version'. Rebuild the app for this version."
}

try {
    $codeView = Get-PeCodeViewRecord -ExecutablePath $executable
    $pdbIdentity = Get-PdbIdentity -PdbPath $symbols
} catch {
    throw "Could not verify that $symbols belongs to ${executable}: $($_.Exception.Message)"
}
if ($codeView.GuidHex -ne $pdbIdentity.GuidHex -or $codeView.Age -ne $pdbIdentity.Age) {
    throw "PDB $symbols does not match $executable (CodeView GUID/age mismatch). Rebuild or use the PDB from the same build."
}

if ($AllowUnsigned -and -not $prerelease) {
    throw "-AllowUnsigned is for pre-releases only; '$Version' is a stable version."
}
if ($Release -and -not $Sign -and -not $AllowUnsigned) {
    throw "Refusing to package a release unsigned. Pass -Sign with a protected signing certificate, -AllowUnsigned for a pre-release, or drop -Release for a local artifact."
}
if ($Release -and -not $Installer) {
    throw "A release needs the x64 installer: pass -Installer."
}

if ($Sign) {
    if (-not $Certificate) {
        throw "Signing requested but no certificate was provided. Pass -Certificate with a PFX path from a protected store."
    }
    if (-not (Test-Path -LiteralPath $Certificate -PathType Leaf)) {
        throw "Signing certificate not found at $Certificate"
    }
    if (-not [Environment]::GetEnvironmentVariable($CertificatePasswordEnv)) {
        throw "Signing certificate password is not set in environment variable '$CertificatePasswordEnv'"
    }
    $null = Resolve-SignTool
}

if (-not $RuntimeDir) { $RuntimeDir = Find-VcRuntimeDir }
if (-not $RuntimeDir -or -not (Test-Path -LiteralPath $RuntimeDir)) {
    throw "Microsoft Visual C++ runtime directory not found. Pass -RuntimeDir pointing at the x64 Microsoft.VC*.CRT folder."
}
foreach ($runtimeFile in @("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll")) {
    if (-not (Test-Path -LiteralPath (Join-Path $RuntimeDir $runtimeFile))) {
        throw "Microsoft Visual C++ runtime is incomplete: $runtimeFile is missing from $RuntimeDir"
    }
}

if (-not (Test-Path -LiteralPath $NoticePath -PathType Leaf)) {
    throw "Redistribution notice not found at $NoticePath"
}
$noticeText = Get-Content -LiteralPath $NoticePath -Raw
foreach ($component in @("JUCE", "VST3 SDK", "ASIO SDK", "nlohmann/json", "Visual C++")) {
    if ($noticeText -notmatch [regex]::Escape($component)) {
        throw "NOTICE does not contain the required '$component' notice for the shipped package"
    }
}
if (-not (Test-Path -LiteralPath $LicensePath -PathType Leaf)) {
    throw "License file not found at $LicensePath"
}
if (-not (Test-Path -LiteralPath $GplLicensePath -PathType Leaf)) {
    throw "GPL-3.0.txt not found at $GplLicensePath"
}
$gplHash = (Get-FileHash -LiteralPath $GplLicensePath -Algorithm SHA256).Hash.ToUpperInvariant()
if ($gplHash -ne $officialGplSha256) {
    throw "GPL-3.0.txt at $GplLicensePath is not the official GNU GPLv3 text (SHA-256 $gplHash)"
}
if (-not (Test-Path -LiteralPath $ThirdPartyLicensesPath -PathType Leaf)) {
    throw "Third-party license texts not found at $ThirdPartyLicensesPath"
}
if (-not (Test-Path -LiteralPath $ReleaseNotesTemplate -PathType Leaf)) {
    throw "Release notes template not found at $ReleaseNotesTemplate"
}
$notesTemplate = Get-Content -LiteralPath $ReleaseNotesTemplate -Raw
foreach ($token in @("@VERSION@", "@DATE@", "@SOURCE_URL@", "@PRERELEASE_NOTE@")) {
    if ($notesTemplate -notmatch [regex]::Escape($token)) {
        throw "Release notes template $ReleaseNotesTemplate is missing the $token placeholder"
    }
}

if ($Installer) {
    if (-not $RuntimeInstaller) { $RuntimeInstaller = Find-VcRuntimeInstaller }
    if (-not $RuntimeInstaller -or -not (Test-Path -LiteralPath $RuntimeInstaller -PathType Leaf)) {
        throw "Microsoft Visual C++ redistributable not found. Pass -RuntimeInstaller pointing at vc_redist.x64.exe."
    }
    $innoCompiler = Resolve-InnoCompiler
}

$sbomPath = $null
if ($SBOM) {
    if (-not [IO.Path]::IsPathRooted($SBOM)) { $SBOM = Join-Path (Get-Location).Path $SBOM }
    $sbomPath = [IO.Path]::GetFullPath($SBOM)
    if (-not (Test-Path -LiteralPath $sbomPath -PathType Leaf)) {
        throw "SBOM file not found at $sbomPath"
    }
}

# ---- Output paths --------------------------------------------------------
if (-not [IO.Path]::IsPathRooted($OutputDir)) { $OutputDir = Join-Path (Get-Location).Path $OutputDir }
$OutputDir = [IO.Path]::GetFullPath($OutputDir)
$portableName = "PluginRack-$Version-win64-portable"
$stagingDir = Join-Path $OutputDir $portableName
$portableZip = Join-Path $OutputDir "$portableName.zip"
$symbolsZip = Join-Path $OutputDir "PluginRack-$Version-win64-symbols.zip"
$installerExe = Join-Path $OutputDir "PluginRack-$Version-win64-setup.exe"
$checksumFile = Join-Path $OutputDir "SHA256SUMS.txt"
$notesFile = Join-Path $OutputDir "release-notes.md"

$plannedArtifacts = @($portableZip, $symbolsZip)
if ($Installer) { $plannedArtifacts += $installerExe }

if (-not $Force) {
    foreach ($artifact in $plannedArtifacts) {
        if (Test-Path -LiteralPath $artifact) {
            throw "Artifact $artifact already exists. Pass -Force to replace it."
        }
    }
} else {
    foreach ($artifact in $plannedArtifacts) {
        if (Test-Path -LiteralPath $artifact) { Remove-Item -LiteralPath $artifact -Force }
    }
    if (Test-Path -LiteralPath $stagingDir) { Remove-Item -LiteralPath $stagingDir -Recurse -Force }
}

New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null
New-Item -ItemType Directory -Force -Path $stagingDir | Out-Null

try {
    # ---- Stage the portable package --------------------------------------
    Copy-Item -LiteralPath $executable -Destination (Join-Path $stagingDir "PluginRack.exe")
    Get-ChildItem -LiteralPath $RuntimeDir -Filter "*.dll" -File |
        ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $stagingDir }
    Copy-Item -LiteralPath $LicensePath -Destination (Join-Path $stagingDir "LICENSE")
    Copy-Item -LiteralPath $GplLicensePath -Destination (Join-Path $stagingDir "GPL-3.0.txt")
    Copy-Item -LiteralPath $NoticePath -Destination (Join-Path $stagingDir "NOTICE")
    Copy-Item -LiteralPath $ThirdPartyLicensesPath -Destination (Join-Path $stagingDir "THIRD-PARTY-LICENSES.txt")

    $prereleaseNote = ""
    if ($prerelease) {
        $prereleaseNote = "> Pre-release build. Expect changes; keep a backup of important saves."
    }
    if ($AllowUnsigned -and -not $Sign) {
        $prereleaseNote += "`n>`n> The Windows files are not code-signed. Windows may warn about an unknown publisher; check the download against SHA256SUMS.txt before running it."
    }
    $notes = $notesTemplate
    $notes = $notes.Replace("@VERSION@", $Version)
    $notes = $notes.Replace("@DATE@", (Get-Date -Format "yyyy-MM-dd"))
    $notes = $notes.Replace("@SOURCE_URL@", $sourceUrl)
    $notes = $notes.Replace("@PRERELEASE_NOTE@", $prereleaseNote)
    Write-TextFile -Path (Join-Path $stagingDir "release-notes.md") -Text $notes
    Write-TextFile -Path $notesFile -Text $notes

    $portableReadme = @"
PluginRack $Version - portable build for Windows 10/11 x64

1. Extract this folder somewhere you can write to.
2. Run PluginRack.exe.

The Microsoft Visual C++ runtime is included beside the executable, so no
installer is needed. Saves, settings and recordings are stored in
%APPDATA%\PluginRack and are kept when you replace this folder with a newer
build. Back them up before a major upgrade.

ASIO support depends on your audio interface driver. VST3 plugins are scanned
from the standard folders and any folders you add in the app.

Source, license and third-party notices: $sourceUrl
PluginRack is free software under the GNU Affero General Public License v3.
"@
    Write-TextFile -Path (Join-Path $stagingDir "README.txt") -Text $portableReadme

    # ---- Signing (certificate imported by thumbprint, removed in finally) -
    $signingThumbprint = $null
    if ($Sign) {
        $signingThumbprint = Import-SigningCertificate
        Invoke-SignFile -Path (Join-Path $stagingDir "PluginRack.exe") -Thumbprint $signingThumbprint
    }

    # ---- Archives --------------------------------------------------------
    Compress-Archive -Path (Join-Path $stagingDir "*") -DestinationPath $portableZip -CompressionLevel Optimal
    Compress-Archive -LiteralPath $symbols -DestinationPath $symbolsZip -CompressionLevel Optimal

    # ---- Installer -------------------------------------------------------
    if ($Installer) {
        $iss = Join-Path $PSScriptRoot "PluginRack.iss"
        & $innoCompiler `
            "/DAppNumericVersion=$numericVersion" `
            "/DAppDisplayVersion=$Version" `
            "/DSourceDir=$stagingDir" `
            "/DOutputDir=$OutputDir" `
            "/DRuntimeInstaller=$RuntimeInstaller" `
            $iss
        if ($LASTEXITCODE -ne 0) { throw "Inno Setup compilation failed (ISCC exit code $LASTEXITCODE)" }
        if (-not (Test-Path -LiteralPath $installerExe -PathType Leaf)) {
            throw "Inno Setup finished but $installerExe was not produced"
        }

        if ($Sign) {
            Invoke-SignFile -Path $installerExe -Thumbprint $signingThumbprint
        }
    }

    # ---- Checksums (planned artifacts only, never leftovers) -------------
    $checksumPaths = @($portableZip, $symbolsZip)
    if ($Installer) { $checksumPaths += $installerExe }
    if ($sbomPath) { $checksumPaths += $sbomPath }
    $checksumLines = foreach ($path in $checksumPaths) {
        $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
        "$hash  $([IO.Path]::GetFileName($path))"
    }
    Set-Content -LiteralPath $checksumFile -Value ($checksumLines -join "`n") -Encoding ASCII

    $written = @($portableZip, $symbolsZip)
    if ($Installer) { $written += $installerExe }
    if ($sbomPath) { $written += $sbomPath }
    $written += @($checksumFile, $notesFile)
    Write-Output "Packaged PluginRack $Version into $OutputDir"
    foreach ($path in $written) { Write-Output "  $([IO.Path]::GetFileName($path))" }
}
finally {
    if ($script:ImportedSigningThumbprints.Count -gt 0) {
        Remove-ImportedSigningCertificates
    }
}
