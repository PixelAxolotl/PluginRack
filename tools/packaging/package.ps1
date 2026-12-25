# Package the Windows x64 build for distribution.
#
# Produces, in the output directory:
#   PluginRack-<version>-win64-portable.zip   app, Microsoft runtime, licenses, notices, notes
#   PluginRack-<version>-win64-symbols.zip    matching PluginRack.pdb
#   PluginRack-<version>-win64-setup.exe      Inno Setup installer (-Installer)
#   SHA256SUMS.txt                           checksums of every file above
#   release-notes.md                         notes for the release page
#
# The version defaults to the numeric CMake project version. Pass the full
# version (for example 2.4.0-beta.1 from a v2.4.0-beta.1 tag) to mark a
# pre-release; its numeric part must still match CMakeLists.txt.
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
    [string]$ThirdPartyLicensesPath,
    [string]$ReleaseNotesTemplate,
    [string]$InnoSetupCompiler,
    [string]$SignTool,
    [string]$Certificate,
    [string]$CertificatePasswordEnv = "PLUGINRACK_SIGN_CERT_PASSWORD",
    [string]$TimestampUrl = "http://timestamp.digicert.com",
    [switch]$Installer,
    [switch]$Sign,
    [switch]$Release,
    [switch]$Force
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$sourceUrl = "https://github.com/PixelAxolotl/PluginRack"

if (-not $BuildDir) { $BuildDir = Join-Path $repoRoot "build\dev\app\pluginrack_app_artefacts\Release" }
if (-not $OutputDir) { $OutputDir = Join-Path $repoRoot "dist" }
if (-not $NoticePath) { $NoticePath = Join-Path $repoRoot "NOTICE" }
if (-not $LicensePath) { $LicensePath = Join-Path $repoRoot "LICENSE" }
if (-not $ThirdPartyLicensesPath) { $ThirdPartyLicensesPath = Join-Path $PSScriptRoot "third-party-licenses.txt" }
if (-not $ReleaseNotesTemplate) { $ReleaseNotesTemplate = Join-Path $PSScriptRoot "release-notes.md" }

function Write-TextFile {
    param([string]$Path, [string]$Text)
    # BOM-less UTF-8: Windows PowerShell 5.1 otherwise writes a BOM that shows
    # up in release notes and README files.
    [IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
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
        if ($candidate -and (Test-Path -LiteralPath $candidate)) { return $candidate }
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
        if ($candidate -and (Test-Path -LiteralPath $candidate)) { return $candidate }
    }
    throw "Inno Setup 6 compiler (ISCC.exe) was not found. Install Inno Setup or pass -InnoSetupCompiler."
}

function Invoke-SignFile {
    param([string]$Path)
    $signToolPath = Resolve-SignTool
    $certificatePassword = [Environment]::GetEnvironmentVariable($CertificatePasswordEnv)
    & $signToolPath sign /fd SHA256 /f $Certificate /p $certificatePassword /tr $TimestampUrl /td SHA256 $Path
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

if ($Release -and -not $Sign) {
    throw "Refusing to package a release unsigned. Pass -Sign with a protected signing certificate, or drop -Release for a local artifact."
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
foreach ($component in @("JUCE", "VST3 SDK", "nlohmann/json", "Visual C++")) {
    if ($noticeText -notmatch [regex]::Escape($component)) {
        throw "NOTICE does not contain the required '$component' notice for the shipped package"
    }
}
if (-not (Test-Path -LiteralPath $LicensePath -PathType Leaf)) {
    throw "License file not found at $LicensePath"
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

# ---- Stage the portable package -----------------------------------------
Copy-Item -LiteralPath $executable -Destination (Join-Path $stagingDir "PluginRack.exe")
Get-ChildItem -LiteralPath $RuntimeDir -Filter "*.dll" -File |
    ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $stagingDir }
Copy-Item -LiteralPath $LicensePath -Destination (Join-Path $stagingDir "LICENSE")
Copy-Item -LiteralPath $NoticePath -Destination (Join-Path $stagingDir "NOTICE")
Copy-Item -LiteralPath $ThirdPartyLicensesPath -Destination (Join-Path $stagingDir "THIRD-PARTY-LICENSES.txt")

$prereleaseNote = ""
if ($prerelease) {
    $prereleaseNote = "> Pre-release build. Expect changes; keep a backup of important saves."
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

# ---- Optional signing (the release guard above makes it mandatory) ------
if ($Sign) {
    Invoke-SignFile -Path (Join-Path $stagingDir "PluginRack.exe")
}

# ---- Archives ------------------------------------------------------------
Compress-Archive -Path (Join-Path $stagingDir "*") -DestinationPath $portableZip -CompressionLevel Optimal
Compress-Archive -LiteralPath $symbols -DestinationPath $symbolsZip -CompressionLevel Optimal

# ---- Installer -----------------------------------------------------------
if ($Installer) {
    $iss = Join-Path $PSScriptRoot "PluginRack.iss"
    & $innoCompiler `
        "/DAppVersion=$numericVersion" `
        "/DAppDisplayVersion=$Version" `
        "/DSourceDir=$stagingDir" `
        "/DOutputDir=$OutputDir" `
        "/DRuntimeInstaller=$RuntimeInstaller" `
        $iss
    if ($LASTEXITCODE -ne 0) { throw "Inno Setup compilation failed (ISCC exit code $LASTEXITCODE)" }
    if (-not (Test-Path -LiteralPath $installerExe)) { throw "Inno Setup finished but $installerExe was not produced" }

    if ($Sign) {
        Invoke-SignFile -Path $installerExe
    }
}

# ---- Checksums -----------------------------------------------------------
$checksumTargets = Get-ChildItem -LiteralPath $OutputDir -File |
    Where-Object { $_.Name -notin @("SHA256SUMS.txt", "release-notes.md") } |
    Sort-Object Name
$checksumLines = foreach ($file in $checksumTargets) {
    $hash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    "$hash  $($file.Name)"
}
Set-Content -LiteralPath $checksumFile -Value ($checksumLines -join "`n") -Encoding ASCII

Write-Output "Packaged PluginRack $Version into $OutputDir"
Get-ChildItem -LiteralPath $OutputDir -File | Sort-Object Name | ForEach-Object { Write-Output "  $($_.Name)" }
