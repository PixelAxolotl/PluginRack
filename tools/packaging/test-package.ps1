# Checks package.ps1 without a build: synthetic PE/PDB and runtime inputs in
# a temp folder, then the success path and every rejection the release relies on.
# Run from the repository root: ./tools/packaging/test-package.ps1
# Add -Installer to also compile the Inno Setup installer (requires ISCC.exe).
param([switch]$Installer)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$packageScript = Join-Path $PSScriptRoot "package.ps1"
$work = Join-Path ([IO.Path]::GetTempPath()) ("pluginrack-packaging-test-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $work | Out-Null
$failures = 0

function Write-Pass { param([string]$Name) Write-Host "PASS $Name" }
function Write-Fail {
    param([string]$Name, [string]$Message)
    Write-Host "FAIL $Name : $Message"
    $script:failures++
}

function Assert-True {
    param([string]$Name, [bool]$Condition, [string]$Message = "")
    if ($Condition) { Write-Pass $Name } else { Write-Fail $Name $Message }
}

function Assert-Fails {
    param([string]$Name, [string]$Pattern, [scriptblock]$Action)
    try {
        & $Action | Out-Null
        Write-Fail $Name "expected a failure, but the command succeeded"
    }
    catch {
        $message = $_.Exception.Message
        if ($message -like "*$Pattern*") { Write-Pass $Name }
        else { Write-Fail $Name "expected '$Pattern' in the error, got: $message" }
    }
}

function Write-Utf8 {
    param([string]$Path, [string]$Text)
    [IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
}

# ---- Synthetic PE, PDB and version-resource fixtures ----------------------
function Set-U16 { param([byte[]]$Buffer, [int]$Offset, [int]$Value) $b = [BitConverter]::GetBytes([uint16]$Value); [Array]::Copy($b, 0, $Buffer, $Offset, 2) }
function Set-U32 { param([byte[]]$Buffer, [int]$Offset, [uint32]$Value) $b = [BitConverter]::GetBytes([uint32]$Value); [Array]::Copy($b, 0, $Buffer, $Offset, 4) }
function Set-U64 { param([byte[]]$Buffer, [int]$Offset, [uint64]$Value) $b = [BitConverter]::GetBytes([uint64]$Value); [Array]::Copy($b, 0, $Buffer, $Offset, 8) }
function Set-Ascii { param([byte[]]$Buffer, [int]$Offset, [string]$Text) $b = [Text.Encoding]::ASCII.GetBytes($Text); [Array]::Copy($b, 0, $Buffer, $Offset, $b.Length) }

function Join-Bytes {
    param([byte[]]$A, [byte[]]$B)
    $result = New-Object byte[] ($A.Length + $B.Length)
    [Array]::Copy($A, 0, $result, 0, $A.Length)
    [Array]::Copy($B, 0, $result, $A.Length, $B.Length)
    return ,$result
}

function New-VsBlock {
    param([string]$Key, [int]$ValueLength, [int]$Type, [byte[]]$Value, [object[]]$Children)
    $ms = New-Object IO.MemoryStream
    $writer = New-Object IO.BinaryWriter($ms)
    $writer.Write([uint16]0)
    $writer.Write([uint16]$ValueLength)
    $writer.Write([uint16]$Type)
    $writer.Write([Text.Encoding]::Unicode.GetBytes($Key + [char]0))
    $pad = (4 - ($ms.Length % 4)) % 4
    if ($pad -gt 0) { $writer.Write((New-Object byte[] $pad)) }
    if ($Value -and $Value.Length -gt 0) {
        $writer.Write($Value)
        $pad = (4 - ($ms.Length % 4)) % 4
        if ($pad -gt 0) { $writer.Write((New-Object byte[] $pad)) }
    }
    if ($Children) {
        foreach ($child in $Children) { $writer.Write([byte[]]$child) }
    }
    $pad = (4 - ($ms.Length % 4)) % 4
    if ($pad -gt 0) { $writer.Write((New-Object byte[] $pad)) }
    $writer.Flush()
    $bytes = $ms.ToArray()
    $lengthBytes = [BitConverter]::GetBytes([uint16]$bytes.Length)
    [Array]::Copy($lengthBytes, 0, $bytes, 0, 2)
    $writer.Dispose(); $ms.Dispose()
    return ,$bytes
}

function New-VsString {
    param([string]$Key, [string]$Value)
    $valueBytes = [Text.Encoding]::Unicode.GetBytes($Value + [char]0)
    return ,(New-VsBlock -Key $Key -ValueLength ($Value.Length + 1) -Type 1 -Value $valueBytes -Children @())
}

function New-VersionInfoBytes {
    param([int]$Major, [int]$Minor, [int]$Build, [int]$Revision, [string]$DisplayVersion)
    $fixed = New-Object byte[] 52
    Set-U32 $fixed 0 ([uint32]4277077181)
    Set-U32 $fixed 4 ([uint32]0x00010000)
    Set-U32 $fixed 8 ([uint32](($Major -shl 16) -bor $Minor))
    Set-U32 $fixed 12 ([uint32](($Build -shl 16) -bor $Revision))
    Set-U32 $fixed 16 ([uint32](($Major -shl 16) -bor $Minor))
    Set-U32 $fixed 20 ([uint32](($Build -shl 16) -bor $Revision))
    Set-U32 $fixed 24 ([uint32]0x3F)
    Set-U32 $fixed 28 ([uint32]0)
    Set-U32 $fixed 32 ([uint32]0x40004)
    Set-U32 $fixed 36 ([uint32]1)

    $numeric = "$Major.$Minor.$Build.$Revision"
    $strings = @(
        (New-VsString -Key "CompanyName" -Value "the PluginRack authors"),
        (New-VsString -Key "FileDescription" -Value "PluginRack"),
        (New-VsString -Key "FileVersion" -Value $numeric),
        (New-VsString -Key "ProductName" -Value "PluginRack"),
        (New-VsString -Key "ProductVersion" -Value $DisplayVersion)
    )
    $table = New-VsBlock -Key "040904E4" -ValueLength 0 -Type 1 -Value $null -Children $strings
    $stringFileInfo = New-VsBlock -Key "StringFileInfo" -ValueLength 0 -Type 1 -Value $null -Children @($table)
    $translation = [byte[]]@(0x09, 0x04, 0xE4, 0x04)
    $trans = New-VsBlock -Key "Translation" -ValueLength 4 -Type 0 -Value $translation -Children @()
    $varFileInfo = New-VsBlock -Key "VarFileInfo" -ValueLength 0 -Type 1 -Value $null -Children @($trans)
    return ,(New-VsBlock -Key "VS_VERSION_INFO" -ValueLength 52 -Type 0 -Value $fixed -Children @($stringFileInfo, $varFileInfo))
}

function New-PeFixture {
    param(
        [string]$Path,
        [string]$Version,
        [string]$PdbPath,
        [byte[]]$PdbGuid,
        [uint32]$PdbAge,
        [string[]]$DisplayMarkers = @()
    )
    $parts = $Version.Split('.')
    $major = [int]$parts[0]; $minor = [int]$parts[1]; $build = [int]$parts[2]
    $revision = 0
    if ($parts.Length -gt 3) { $revision = [int]$parts[3] }
    $versionData = New-VersionInfoBytes -Major $major -Minor $minor -Build $build -Revision $revision -DisplayVersion $Version
    $rsds = [Text.Encoding]::ASCII.GetBytes("RSDS")
    $rsds = Join-Bytes $rsds $PdbGuid
    $rsds = Join-Bytes $rsds ([BitConverter]::GetBytes([uint32]$PdbAge))
    $rsds = Join-Bytes $rsds ([Text.Encoding]::ASCII.GetBytes($PdbPath + [char]0))

    $section = New-Object byte[] 0x1000
    # Resource tree at RVA 0x2000 -> section offset 0.
    Set-U32 $section 0x00 ([uint32]0)
    Set-U32 $section 0x04 ([uint32]0)
    Set-U16 $section 0x08 0
    Set-U16 $section 0x0A 0
    Set-U16 $section 0x0C 0
    Set-U16 $section 0x0E 1
    Set-U32 $section 0x10 ([uint32]16)
    Set-U32 $section 0x14 ([uint32](2147483648 + 0x18))

    Set-U32 $section 0x18 ([uint32]0)
    Set-U32 $section 0x1C ([uint32]0)
    Set-U16 $section 0x20 0
    Set-U16 $section 0x22 0
    Set-U16 $section 0x24 0
    Set-U16 $section 0x26 1
    Set-U32 $section 0x28 ([uint32]1)
    Set-U32 $section 0x2C ([uint32](2147483648 + 0x30))

    Set-U32 $section 0x30 ([uint32]0)
    Set-U32 $section 0x34 ([uint32]0)
    Set-U16 $section 0x38 0
    Set-U16 $section 0x3A 0
    Set-U16 $section 0x3C 0
    Set-U16 $section 0x3E 1
    Set-U32 $section 0x40 ([uint32]0x0409)
    Set-U32 $section 0x44 ([uint32]0x48)

    Set-U32 $section 0x48 ([uint32]0x2100)
    Set-U32 $section 0x4C ([uint32]$versionData.Length)
    Set-U32 $section 0x50 ([uint32]0)
    Set-U32 $section 0x54 ([uint32]0)
    [Array]::Copy($versionData, 0, $section, 0x100, $versionData.Length)

    # Debug directory at RVA 0x2800 -> section offset 0x800; RSDS at 0x2900.
    Set-U32 $section 0x800 ([uint32]0)
    Set-U32 $section 0x804 ([uint32]0)
    Set-U16 $section 0x808 0
    Set-U16 $section 0x80A 0
    Set-U32 $section 0x80C ([uint32]2)
    Set-U32 $section 0x810 ([uint32]$rsds.Length)
    Set-U32 $section 0x814 ([uint32]0x2900)
    Set-U32 $section 0x818 ([uint32]0xD00)
    [Array]::Copy($rsds, 0, $section, 0x900, $rsds.Length)

    $markerOffset = 0xA00
    foreach ($markerValue in @($DisplayMarkers)) {
        if (-not $markerValue) { continue }
        $markerBytes = [Text.Encoding]::ASCII.GetBytes("PLUGINRACK_DISPLAY_VERSION=$markerValue" + [char]0)
        if (($markerOffset + $markerBytes.Length) -gt $section.Length) { throw "Synthetic display marker does not fit" }
        [Array]::Copy($markerBytes, 0, $section, $markerOffset, $markerBytes.Length)
        $markerOffset += 0x40
    }

    $file = New-Object byte[] 0x1400
    $file[0] = 0x4D; $file[1] = 0x5A
    Set-U32 $file 0x3C ([uint32]0x80)
    Set-Ascii $file 0x80 "PE`0`0"
    $coff = 0x84
    Set-U16 $file ($coff + 0) 0x8664
    Set-U16 $file ($coff + 2) 1
    Set-U32 $file ($coff + 4) ([uint32]0)
    Set-U32 $file ($coff + 8) ([uint32]0)
    Set-U32 $file ($coff + 12) ([uint32]0)
    Set-U16 $file ($coff + 16) 0xF0
    Set-U16 $file ($coff + 18) 0x22
    $opt = $coff + 20
    Set-U16 $file $opt 0x20B
    Set-U32 $file ($opt + 4) ([uint32]0x200)
    Set-U32 $file ($opt + 8) ([uint32]0x1000)
    Set-U32 $file ($opt + 20) ([uint32]0x1000)
    Set-U64 $file ($opt + 24) ([uint64]0x140000000)
    Set-U32 $file ($opt + 32) ([uint32]0x1000)
    Set-U32 $file ($opt + 36) ([uint32]0x200)
    Set-U16 $file ($opt + 40) 6
    Set-U16 $file ($opt + 48) 6
    Set-U32 $file ($opt + 56) ([uint32]0x3000)
    Set-U32 $file ($opt + 60) ([uint32]0x400)
    Set-U16 $file ($opt + 68) 2
    Set-U64 $file ($opt + 72) ([uint64]0x100000)
    Set-U64 $file ($opt + 80) ([uint64]0x1000)
    Set-U64 $file ($opt + 88) ([uint64]0x100000)
    Set-U64 $file ($opt + 96) ([uint64]0x1000)
    Set-U32 $file ($opt + 108) ([uint32]16)
    Set-U32 $file ($opt + 112 + 2 * 8) ([uint32]0x2000)
    Set-U32 $file ($opt + 112 + 2 * 8 + 4) ([uint32](0x100 + $versionData.Length))
    Set-U32 $file ($opt + 112 + 6 * 8) ([uint32]0x2800)
    Set-U32 $file ($opt + 112 + 6 * 8 + 4) ([uint32]28)
    $sectionHeader = $opt + 0xF0
    Set-Ascii $file $sectionHeader ".rdata`0`0"
    Set-U32 $file ($sectionHeader + 8) ([uint32]0x1000)
    Set-U32 $file ($sectionHeader + 12) ([uint32]0x2000)
    Set-U32 $file ($sectionHeader + 16) ([uint32]0x1000)
    Set-U32 $file ($sectionHeader + 20) ([uint32]0x400)
    Set-U32 $file ($sectionHeader + 36) ([uint32]0x40000040)
    [Array]::Copy($section, 0, $file, 0x400, $section.Length)
    [IO.File]::WriteAllBytes($Path, $file)
}

function New-PdbFixture {
    param([string]$Path, [byte[]]$Guid, [uint32]$Age)
    $blockSize = 512
    $file = New-Object byte[] ($blockSize * 5)
    $magic = [Text.Encoding]::ASCII.GetBytes("Microsoft C/C++ MSF 7.00")
    [Array]::Copy($magic, 0, $file, 0, $magic.Length)
    $file[24] = 0x0D; $file[25] = 0x0A; $file[26] = 0x1A; $file[27] = 0x44; $file[28] = 0x53
    Set-U32 $file 32 ([uint32]$blockSize)
    Set-U32 $file 36 ([uint32]1)
    Set-U32 $file 40 ([uint32]5)
    Set-U32 $file 44 ([uint32]16)
    Set-U32 $file 48 ([uint32]0)
    Set-U32 $file 52 ([uint32]2)
    Set-U32 $file (2 * $blockSize) ([uint32]3)
    $directory = 3 * $blockSize
    Set-U32 $file $directory ([uint32]2)
    Set-U32 $file ($directory + 4) ([uint32]0)
    Set-U32 $file ($directory + 8) ([uint32]28)
    Set-U32 $file ($directory + 12) ([uint32]4)
    $stream = 4 * $blockSize
    Set-U32 $file $stream ([uint32]20000404)
    Set-U32 $file ($stream + 4) ([uint32]2)
    Set-U32 $file ($stream + 8) $Age
    [Array]::Copy($Guid, 0, $file, ($stream + 12), 16)
    [IO.File]::WriteAllBytes($Path, $file)
}

function New-TestApp {
    param(
        [string]$Path,
        [string]$Version,
        [string[]]$Markers = @(),
        [switch]$NoPdb,
        [switch]$MismatchedPdb,
        [uint32]$PdbAge = 5
    )
    New-Item -ItemType Directory -Force -Path $Path | Out-Null
    $guid = [guid]::NewGuid().ToByteArray()
    $pdbPath = Join-Path $Path "PluginRack.pdb"
    if (-not $NoPdb) {
        $pdbGuid = $guid
        if ($MismatchedPdb) { $pdbGuid = [guid]::NewGuid().ToByteArray() }
        New-PdbFixture -Path $pdbPath -Guid $pdbGuid -Age $PdbAge
    }
    New-PeFixture -Path (Join-Path $Path "PluginRack.exe") -Version $Version -PdbPath $pdbPath -PdbGuid $guid -PdbAge $PdbAge -DisplayMarkers $Markers
}

function Get-ChecksumMap {
    param([string]$ChecksumPath)
    $map = @{}
    foreach ($line in Get-Content -LiteralPath $ChecksumPath) {
        if ($line -notmatch '^([0-9a-f]{64})  (.+)$') { throw "malformed checksum line: $line" }
        $map[$Matches[2]] = $Matches[1]
    }
    return $map
}

function Test-ChecksumFile {
    param([string]$ChecksumPath, [string]$Directory, [string[]]$ExpectedNames)
    if (-not (Test-Path -LiteralPath $ChecksumPath -PathType Leaf)) { return $false }
    $map = Get-ChecksumMap -ChecksumPath $ChecksumPath
    if ($map.Count -ne $ExpectedNames.Count) { return $false }
    foreach ($name in $ExpectedNames) {
        if (-not $map.ContainsKey($name)) { return $false }
        $file = Join-Path $Directory $name
        if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { return $false }
        $hash = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($hash -ne $map[$name]) { return $false }
    }
    return $true
}

try {
    $cmakeLists = Get-Content -LiteralPath (Join-Path $repoRoot "CMakeLists.txt") -Raw
    if ($cmakeLists -notmatch 'project\s*\(\s*PluginRack\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') {
        throw "Could not derive the project version from CMakeLists.txt"
    }
    $projectVersion = $Matches[1]
    $versionParts = $projectVersion.Split('.')
    $wrongNumeric = "$($versionParts[0]).$($versionParts[1]).$([int]$versionParts[2] + 1)"
    $wrongVersion = "$wrongNumeric-beta.1"
    $testVersion = "$projectVersion-beta.1"

    # ---- Synthetic inputs ------------------------------------------------
    $stableApp = Join-Path $work "app-stable"
    New-TestApp -Path $stableApp -Version $projectVersion -Markers @($projectVersion)
    $betaApp = Join-Path $work "app-beta"
    New-TestApp -Path $betaApp -Version $projectVersion -Markers @($testVersion)
    $wrongVersionApp = Join-Path $work "app-wrong-version"
    New-TestApp -Path $wrongVersionApp -Version $wrongNumeric -Markers @($wrongNumeric)
    $privatePartApp = Join-Path $work "app-private-part"
    New-TestApp -Path $privatePartApp -Version "$projectVersion.1" -Markers @($projectVersion)
    $pdbMismatchApp = Join-Path $work "app-pdb-mismatch"
    New-TestApp -Path $pdbMismatchApp -Version $projectVersion -Markers @($projectVersion) -MismatchedPdb
    $noPdbApp = Join-Path $work "app-no-pdb"
    New-TestApp -Path $noPdbApp -Version $projectVersion -Markers @($projectVersion) -NoPdb
    $missingMarkerApp = Join-Path $work "app-missing-marker"
    New-TestApp -Path $missingMarkerApp -Version $projectVersion
    $differentMarkerApp = Join-Path $work "app-different-marker"
    New-TestApp -Path $differentMarkerApp -Version $projectVersion -Markers @("9.9.9")
    $duplicateMarkerApp = Join-Path $work "app-duplicate-marker"
    New-TestApp -Path $duplicateMarkerApp -Version $projectVersion -Markers @($projectVersion, $projectVersion)

    $fakeRuntime = Join-Path $work "runtime"
    New-Item -ItemType Directory -Path $fakeRuntime | Out-Null
    foreach ($dll in "vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll", "concrt140.dll") {
        Set-Content -LiteralPath (Join-Path $fakeRuntime $dll) -Value "MZ fake dll"
    }

    $incompleteRuntime = Join-Path $work "incomplete-runtime"
    New-Item -ItemType Directory -Path $incompleteRuntime | Out-Null
    Set-Content -LiteralPath (Join-Path $incompleteRuntime "vcruntime140.dll") -Value "MZ fake dll"
    Set-Content -LiteralPath (Join-Path $incompleteRuntime "vcruntime140_1.dll") -Value "MZ fake dll"

    $noticeText = Get-Content -LiteralPath (Join-Path $repoRoot "NOTICE") -Raw
    $noticeWithoutRuntime = Join-Path $work "NOTICE-without-runtime"
    Write-Utf8 -Path $noticeWithoutRuntime -Text ($noticeText.Replace("Visual C++", "C++"))
    $noticeWithoutAsio = Join-Path $work "NOTICE-without-asio"
    Write-Utf8 -Path $noticeWithoutAsio -Text ($noticeText.Replace("ASIO SDK", "ASIO"))

    $notesWithoutVersion = Join-Path $work "release-notes-without-version.md"
    Write-Utf8 -Path $notesWithoutVersion -Text "# Notes`n`nReleased @DATE@."

    $gplText = [IO.File]::ReadAllText((Join-Path $repoRoot "GPL-3.0.txt"))
    $tamperedGpl = Join-Path $work "GPL-3.0-tampered.txt"
    Write-Utf8 -Path $tamperedGpl -Text ($gplText + "`nextra line")

    $dummyCertificate = Join-Path $work "dummy.pfx"
    Set-Content -LiteralPath $dummyCertificate -Value "not a certificate"
    $missingPasswordEnv = "PLUGINRACK_TEST_SIGN_PASSWORD_" + [guid]::NewGuid().ToString("N")
    $fakeRedist = Join-Path $work "vc_redist.x64.exe"
    Set-Content -LiteralPath $fakeRedist -Value "MZ synthetic redistributable"
    $oldInnoCompiler = Join-Path $work "old-iscc.exe"
    New-PeFixture -Path $oldInnoCompiler -Version "6.2.0" -PdbPath "iscc.pdb" -PdbGuid ([guid]::NewGuid().ToByteArray()) -PdbAge 1

    $base = @{ BuildDir = $stableApp; RuntimeDir = $fakeRuntime }
    $baseBeta = @{ BuildDir = $betaApp; RuntimeDir = $fakeRuntime }
    $missing = Join-Path $work "does-not-exist"

    # ---- Rejections ------------------------------------------------------
    Assert-Fails "rejects a version that differs from CMake" "does not match the CMake project version" {
        & $packageScript @base -Version $wrongVersion -OutputDir (Join-Path $work "case-wrong-version")
    }
    Assert-Fails "rejects a malformed version" "is not a MAJOR.MINOR.PATCH version" {
        & $packageScript @base -Version "$projectVersion.1" -OutputDir (Join-Path $work "case-malformed-version")
    }
    Assert-Fails "rejects a version-resource mismatch" "version resource is" {
        & $packageScript -BuildDir $wrongVersionApp -RuntimeDir $fakeRuntime -Version $testVersion -OutputDir (Join-Path $work "case-resource-mismatch")
    }
    Assert-Fails "rejects a non-zero FilePrivatePart" "version resource is" {
        & $packageScript -BuildDir $privatePartApp -RuntimeDir $fakeRuntime -Version $projectVersion -OutputDir (Join-Path $work "case-private-part")
    }
    Assert-Fails "rejects a missing display-version marker" "has no PLUGINRACK_DISPLAY_VERSION marker" {
        & $packageScript -BuildDir $missingMarkerApp -RuntimeDir $fakeRuntime -Version $projectVersion -OutputDir (Join-Path $work "case-no-marker")
    }
    Assert-Fails "rejects a different display-version marker" "display-version marker is" {
        & $packageScript -BuildDir $differentMarkerApp -RuntimeDir $fakeRuntime -Version $projectVersion -OutputDir (Join-Path $work "case-different-marker")
    }
    Assert-Fails "rejects duplicate display-version markers" "exactly one is required" {
        & $packageScript -BuildDir $duplicateMarkerApp -RuntimeDir $fakeRuntime -Version $projectVersion -OutputDir (Join-Path $work "case-duplicate-marker")
    }
    Assert-Fails "rejects a stable binary for a pre-release package" "display-version marker is" {
        & $packageScript @base -Version $testVersion -OutputDir (Join-Path $work "case-stable-for-beta")
    }
    Assert-Fails "rejects a pre-release binary for a stable package" "display-version marker is" {
        & $packageScript @baseBeta -Version $projectVersion -OutputDir (Join-Path $work "case-beta-for-stable")
    }
    Assert-Fails "rejects a missing PDB" "Symbols not found" {
        & $packageScript -BuildDir $noPdbApp -RuntimeDir $fakeRuntime -Version $projectVersion -OutputDir (Join-Path $work "case-no-pdb")
    }
    Assert-Fails "rejects a PDB from another build" "does not match" {
        & $packageScript -BuildDir $pdbMismatchApp -RuntimeDir $fakeRuntime -Version $projectVersion -OutputDir (Join-Path $work "case-pdb-mismatch")
    }
    Assert-Fails "rejects a missing runtime directory" "Microsoft Visual C++ runtime directory not found" {
        & $packageScript -BuildDir $stableApp -RuntimeDir (Join-Path $work "no-runtime") -OutputDir (Join-Path $work "case-no-runtime")
    }
    Assert-Fails "rejects an incomplete runtime" "msvcp140.dll is missing" {
        & $packageScript -BuildDir $stableApp -RuntimeDir $incompleteRuntime -OutputDir (Join-Path $work "case-incomplete-runtime")
    }
    Assert-Fails "rejects a missing notice" "Redistribution notice not found" {
        & $packageScript @base -NoticePath (Join-Path $missing "NOTICE") -OutputDir (Join-Path $work "case-no-notice")
    }
    Assert-Fails "rejects a notice without the runtime component" "required 'Visual C++' notice" {
        & $packageScript @base -NoticePath $noticeWithoutRuntime -OutputDir (Join-Path $work "case-notice-runtime")
    }
    Assert-Fails "rejects a notice without the ASIO SDK component" "required 'ASIO SDK' notice" {
        & $packageScript @base -NoticePath $noticeWithoutAsio -OutputDir (Join-Path $work "case-notice-asio")
    }
    Assert-Fails "rejects a missing license" "License file not found" {
        & $packageScript @base -LicensePath (Join-Path $missing "LICENSE") -OutputDir (Join-Path $work "case-no-license")
    }
    Assert-Fails "rejects a missing GPL-3.0.txt" "GPL-3.0.txt not found" {
        & $packageScript @base -GplLicensePath (Join-Path $missing "GPL-3.0.txt") -OutputDir (Join-Path $work "case-no-gpl")
    }
    Assert-Fails "rejects a modified GPL-3.0.txt" "not the official GNU GPLv3 text" {
        & $packageScript @base -GplLicensePath $tamperedGpl -OutputDir (Join-Path $work "case-bad-gpl")
    }
    Assert-Fails "rejects missing third-party license texts" "Third-party license texts not found" {
        & $packageScript @base -ThirdPartyLicensesPath (Join-Path $missing "THIRD-PARTY-LICENSES.txt") -OutputDir (Join-Path $work "case-no-third-party")
    }
    Assert-Fails "rejects release notes without the version placeholder" "missing the @VERSION@ placeholder" {
        & $packageScript @base -ReleaseNotesTemplate $notesWithoutVersion -OutputDir (Join-Path $work "case-notes")
    }
    Assert-Fails "rejects an unsigned release" "Refusing to package a release unsigned" {
        & $packageScript @baseBeta -Version $testVersion -Release -OutputDir (Join-Path $work "case-unsigned-release")
    }
    Assert-Fails "rejects -AllowUnsigned for a stable version" "pre-releases only" {
        & $packageScript @base -AllowUnsigned -OutputDir (Join-Path $work "case-unsigned-stable")
    }
    Assert-Fails "an allowed unsigned release still needs the installer" "needs the x64 installer" {
        & $packageScript @baseBeta -Version $testVersion -Release -AllowUnsigned -OutputDir (Join-Path $work "case-unsigned-no-installer")
    }
    Assert-Fails "rejects a signed release without the installer" "needs the x64 installer" {
        & $packageScript @baseBeta -Version $testVersion -Release -Sign -OutputDir (Join-Path $work "case-release-no-installer")
    }
    Assert-Fails "rejects -Sign without a certificate" "no certificate was provided" {
        & $packageScript @base -Sign -OutputDir (Join-Path $work "case-sign-no-cert")
    }
    Assert-Fails "rejects -Sign with a missing certificate file" "Signing certificate not found" {
        & $packageScript @base -Sign -Certificate (Join-Path $missing "sign.pfx") -OutputDir (Join-Path $work "case-sign-missing-cert")
    }
    Assert-Fails "rejects -Sign without the certificate password" "password is not set" {
        & $packageScript @base -Sign -Certificate $dummyCertificate -CertificatePasswordEnv $missingPasswordEnv -OutputDir (Join-Path $work "case-sign-no-password")
    }
    Assert-Fails "rejects an installer without the runtime redistributable" "redistributable not found" {
        & $packageScript @base -Installer -RuntimeInstaller (Join-Path $missing "vc_redist.x64.exe") -OutputDir (Join-Path $work "case-no-redist")
    }
    Assert-Fails "rejects Inno Setup older than 6.3" "Inno Setup 6.3 or newer is required" {
        & $packageScript @baseBeta -Version $testVersion -Installer -RuntimeInstaller $fakeRedist -InnoSetupCompiler $oldInnoCompiler -OutputDir (Join-Path $work "case-old-inno")
    }

    # ---- Success path (pre-release, with an SBOM and a leftover in dist) ---
    $out = Join-Path $work "success"
    New-Item -ItemType Directory -Path $out | Out-Null
    $sbom = Join-Path $out "sbom.cyclonedx.json"
    Set-Content -LiteralPath $sbom -Value '{"bomFormat":"CycloneDX"}'
    Set-Content -LiteralPath (Join-Path $out "leftover-from-old-dist.txt") -Value "must not be checksummed"
    & $packageScript @baseBeta -Version $testVersion -SBOM $sbom -OutputDir $out

    $portableZip = Join-Path $out "PluginRack-$testVersion-win64-portable.zip"
    $symbolsZip = Join-Path $out "PluginRack-$testVersion-win64-symbols.zip"
    Assert-True "writes the portable archive" (Test-Path -LiteralPath $portableZip -PathType Leaf) $portableZip
    Assert-True "writes the symbols archive" (Test-Path -LiteralPath $symbolsZip -PathType Leaf) $symbolsZip
    Assert-True "checksums only the planned artifacts and SBOM" (Test-ChecksumFile -ChecksumPath (Join-Path $out "SHA256SUMS.txt") -Directory $out -ExpectedNames @("PluginRack-$testVersion-win64-portable.zip", "PluginRack-$testVersion-win64-symbols.zip", "sbom.cyclonedx.json")) "SHA256SUMS.txt is missing, has unexpected entries, or has wrong hashes"

    $expanded = Join-Path $work "expanded-portable"
    Expand-Archive -LiteralPath $portableZip -DestinationPath $expanded
    foreach ($name in "PluginRack.exe", "NOTICE", "LICENSE", "GPL-3.0.txt", "THIRD-PARTY-LICENSES.txt", "README.txt", "release-notes.md", "vcruntime140.dll", "msvcp140.dll") {
        Assert-True "portable archive contains $name" (Test-Path -LiteralPath (Join-Path $expanded $name) -PathType Leaf)
    }
    $officialGplSha256 = "3972dc9744f6499f0f9b2dbf76696f2ae7ad8af9b23dde66d6af86c9dfb36986"
    Assert-True "repository GPL-3.0.txt is the official GNU GPLv3 text" ((Get-FileHash -LiteralPath (Join-Path $repoRoot "GPL-3.0.txt") -Algorithm SHA256).Hash.ToLowerInvariant() -eq $officialGplSha256)
    Assert-True "portable archive ships the verbatim GPL-3.0.txt" ((Test-Path -LiteralPath (Join-Path $expanded "GPL-3.0.txt") -PathType Leaf) -and ((Get-FileHash -LiteralPath (Join-Path $expanded "GPL-3.0.txt") -Algorithm SHA256).Hash.ToLowerInvariant() -eq $officialGplSha256))
    Assert-True "portable archive excludes the symbols" (-not (Test-Path -LiteralPath (Join-Path $expanded "PluginRack.pdb")))

    $expandedSymbols = Join-Path $work "expanded-symbols"
    Expand-Archive -LiteralPath $symbolsZip -DestinationPath $expandedSymbols
    Assert-True "symbols archive contains PluginRack.pdb" (Test-Path -LiteralPath (Join-Path $expandedSymbols "PluginRack.pdb") -PathType Leaf)

    $notes = Get-Content -LiteralPath (Join-Path $out "release-notes.md") -Raw
    Assert-True "release notes name the version" ($notes -like "*$testVersion*") "release-notes.md does not mention $testVersion"
    Assert-True "release notes mark a pre-release" ($notes -like "*Pre-release build*") "a -beta version must be marked as a pre-release"
    Assert-True "release notes have no unresolved placeholders" ($notes -notmatch '@[A-Z_]+@')

    Assert-True "a local package makes no signing claim" ($notes -notlike "*not code-signed*")
    $outUnsigned = Join-Path $work "success-unsigned"
    & $packageScript @baseBeta -Version $testVersion -AllowUnsigned -OutputDir $outUnsigned
    $unsignedNotes = Get-Content -LiteralPath (Join-Path $outUnsigned "release-notes.md") -Raw
    Assert-True "unsigned pre-release notes say so" ($unsignedNotes -like "*not code-signed*")

    # Stable version: no pre-release marker, no SBOM passed.
    $outStable = Join-Path $work "success-stable"
    & $packageScript @base -Version $projectVersion -OutputDir $outStable
    $stableNotes = Get-Content -LiteralPath (Join-Path $outStable "release-notes.md") -Raw
    Assert-True "stable release notes omit the pre-release marker" ($stableNotes -notlike "*Pre-release build*")
    Assert-True "stable checksums cover the two planned archives" (Test-ChecksumFile -ChecksumPath (Join-Path $outStable "SHA256SUMS.txt") -Directory $outStable -ExpectedNames @("PluginRack-$projectVersion-win64-portable.zip", "PluginRack-$projectVersion-win64-symbols.zip"))

    # ---- Installer recipe checks -----------------------------------------
    $issText = Get-Content -LiteralPath (Join-Path $PSScriptRoot "PluginRack.iss") -Raw
    Assert-True "installer recipe uses x64compatible" (($issText -match 'ArchitecturesAllowed=x64compatible') -and ($issText -match 'ArchitecturesInstallIn64BitMode=x64compatible'))
    Assert-True "installer recipe requires Inno Setup 6.3" ($issText -match 'VER < EncodeVer\(6,3\)')
    Assert-True "installer recipe compares all three runtime DLLs" (
        ($issText -match 'GetPackedVersion') -and ($issText -match 'ComparePackedVersion') -and
        ($issText -match 'FileNeedsUpdate\(ExpandConstant\(''\{sys\}\\vcruntime140\.dll''\)') -and
        ($issText -match 'FileNeedsUpdate\(ExpandConstant\(''\{sys\}\\vcruntime140_1\.dll''\)') -and
        ($issText -match 'FileNeedsUpdate\(ExpandConstant\(''\{sys\}\\msvcp140\.dll''\)'))
    $thirdPartyText = Get-Content -LiteralPath (Join-Path $PSScriptRoot "third-party-licenses.txt") -Raw
    Assert-True "third-party license texts reference GPL-3.0.txt" ($thirdPartyText -match 'GPL-3\.0\.txt')

    if ($Installer) {
        $outInstaller = Join-Path $work "installer"
        New-Item -ItemType Directory -Path $outInstaller | Out-Null
        Set-Content -LiteralPath (Join-Path $outInstaller "leftover-from-old-dist.txt") -Value "must not be checksummed"
        & $packageScript @baseBeta -Version $testVersion -Installer -RuntimeInstaller $fakeRedist -OutputDir $outInstaller
        $setup = Join-Path $outInstaller "PluginRack-$testVersion-win64-setup.exe"
        Assert-True "compiles the installer with Inno Setup" (Test-Path -LiteralPath $setup -PathType Leaf) $setup
        $setupHead = [IO.File]::ReadAllBytes($setup)
        Assert-True "installer is a PE executable" ($setupHead.Length -gt 2 -and $setupHead[0] -eq 0x4D -and $setupHead[1] -eq 0x5A)
        Assert-True "installer staging contains GPL-3.0.txt" (Test-Path -LiteralPath (Join-Path $outInstaller "PluginRack-$testVersion-win64-portable\GPL-3.0.txt") -PathType Leaf)
        Assert-True "installer checksums cover the three planned artifacts" (Test-ChecksumFile -ChecksumPath (Join-Path $outInstaller "SHA256SUMS.txt") -Directory $outInstaller -ExpectedNames @("PluginRack-$testVersion-win64-portable.zip", "PluginRack-$testVersion-win64-symbols.zip", "PluginRack-$testVersion-win64-setup.exe"))
    }
}
finally {
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
}

if ($failures -gt 0) {
    Write-Host "$failures packaging check(s) failed"
    exit 1
}
Write-Host "All packaging checks passed"
