# Checks package.ps1 without a build: synthetic app and runtime inputs in a
# temp folder, then the success path and every rejection the release relies on.
# Run from the repository root: ./tools/packaging/test-package.ps1
$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$packageScript = Join-Path $PSScriptRoot "package.ps1"
$testVersion = "2.4.0-beta.1"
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

try {
    # ---- Synthetic inputs -------------------------------------------------
    $fakeApp = Join-Path $work "app"
    New-Item -ItemType Directory -Path $fakeApp | Out-Null
    Set-Content -LiteralPath (Join-Path $fakeApp "PluginRack.exe") -Value "MZ fake executable"
    Set-Content -LiteralPath (Join-Path $fakeApp "PluginRack.pdb") -Value "fake symbols"

    $fakeRuntime = Join-Path $work "runtime"
    New-Item -ItemType Directory -Path $fakeRuntime | Out-Null
    foreach ($dll in "vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll", "concrt140.dll") {
        Set-Content -LiteralPath (Join-Path $fakeRuntime $dll) -Value "MZ fake dll"
    }

    $incompleteRuntime = Join-Path $work "incomplete-runtime"
    New-Item -ItemType Directory -Path $incompleteRuntime | Out-Null
    Set-Content -LiteralPath (Join-Path $incompleteRuntime "vcruntime140.dll") -Value "MZ fake dll"
    Set-Content -LiteralPath (Join-Path $incompleteRuntime "vcruntime140_1.dll") -Value "MZ fake dll"

    $noticeWithoutRuntime = Join-Path $work "NOTICE-without-runtime"
    (Get-Content -LiteralPath (Join-Path $repoRoot "NOTICE") -Raw).Replace("Visual C++", "C++") |
        Set-Content -LiteralPath $noticeWithoutRuntime

    $notesWithoutVersion = Join-Path $work "release-notes-without-version.md"
    "# Notes`n`nReleased @DATE@." | Set-Content -LiteralPath $notesWithoutVersion

    $base = @{ BuildDir = $fakeApp; RuntimeDir = $fakeRuntime }
    $missing = Join-Path $work "does-not-exist"

    # ---- Rejections -------------------------------------------------------
    Assert-Fails "rejects a version that differs from CMake" "does not match the CMake project version" {
        & $packageScript @base -Version "2.3.0-beta.1" -OutputDir (Join-Path $work "case-wrong-version")
    }
    Assert-Fails "rejects a malformed version" "is not a MAJOR.MINOR.PATCH version" {
        & $packageScript @base -Version "2.4.0.1" -OutputDir (Join-Path $work "case-malformed-version")
    }
    Assert-Fails "rejects a missing runtime directory" "Microsoft Visual C++ runtime directory not found" {
        & $packageScript -BuildDir $fakeApp -RuntimeDir (Join-Path $work "no-runtime") -OutputDir (Join-Path $work "case-no-runtime")
    }
    Assert-Fails "rejects an incomplete runtime" "msvcp140.dll is missing" {
        & $packageScript -BuildDir $fakeApp -RuntimeDir $incompleteRuntime -OutputDir (Join-Path $work "case-incomplete-runtime")
    }
    Assert-Fails "rejects a missing notice" "Redistribution notice not found" {
        & $packageScript @base -NoticePath (Join-Path $missing "NOTICE") -OutputDir (Join-Path $work "case-no-notice")
    }
    Assert-Fails "rejects a notice without the runtime component" "required 'Visual C++' notice" {
        & $packageScript @base -NoticePath $noticeWithoutRuntime -OutputDir (Join-Path $work "case-notice-runtime")
    }
    Assert-Fails "rejects a missing license" "License file not found" {
        & $packageScript @base -LicensePath (Join-Path $missing "LICENSE") -OutputDir (Join-Path $work "case-no-license")
    }
    Assert-Fails "rejects release notes without the version placeholder" "missing the @VERSION@ placeholder" {
        & $packageScript @base -ReleaseNotesTemplate $notesWithoutVersion -OutputDir (Join-Path $work "case-notes")
    }
    Assert-Fails "rejects an unsigned release" "Refusing to package a release unsigned" {
        & $packageScript @base -Version $testVersion -Release -OutputDir (Join-Path $work "case-unsigned-release")
    }
    Assert-Fails "rejects an installer without the runtime redistributable" "redistributable not found" {
        & $packageScript @base -Installer -RuntimeInstaller (Join-Path $missing "vc_redist.x64.exe") -OutputDir (Join-Path $work "case-no-redist")
    }

    # ---- Success path -----------------------------------------------------
    $out = Join-Path $work "success"
    & $packageScript @base -Version $testVersion -OutputDir $out

    $portableZip = Join-Path $out "PluginRack-$testVersion-win64-portable.zip"
    $symbolsZip = Join-Path $out "PluginRack-$testVersion-win64-symbols.zip"
    Assert-True "writes the portable archive" (Test-Path -LiteralPath $portableZip) $portableZip
    Assert-True "writes the symbols archive" (Test-Path -LiteralPath $symbolsZip) $symbolsZip

    $checksumsOk = $false
    $checksumFile = Join-Path $out "SHA256SUMS.txt"
    if (Test-Path -LiteralPath $checksumFile) {
        $checksumsOk = $true
        foreach ($line in Get-Content -LiteralPath $checksumFile) {
            if ($line -notmatch '^([0-9a-f]{64})  (.+)$') { $checksumsOk = $false; break }
            $expected = $Matches[1]
            $file = Join-Path $out $Matches[2]
            if (-not (Test-Path -LiteralPath $file) -or
                (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant() -ne $expected) {
                $checksumsOk = $false
                break
            }
        }
    }
    Assert-True "writes matching SHA-256 checksums" $checksumsOk "SHA256SUMS.txt is missing or does not match the artifacts"

    $expanded = Join-Path $work "expanded-portable"
    Expand-Archive -LiteralPath $portableZip -DestinationPath $expanded
    foreach ($name in "PluginRack.exe", "NOTICE", "LICENSE", "THIRD-PARTY-LICENSES.txt", "README.txt", "release-notes.md", "vcruntime140.dll", "msvcp140.dll") {
        Assert-True "portable archive contains $name" (Test-Path -LiteralPath (Join-Path $expanded $name))
    }
    Assert-True "portable archive excludes the symbols" (-not (Test-Path -LiteralPath (Join-Path $expanded "PluginRack.pdb")))

    $expandedSymbols = Join-Path $work "expanded-symbols"
    Expand-Archive -LiteralPath $symbolsZip -DestinationPath $expandedSymbols
    Assert-True "symbols archive contains PluginRack.pdb" (Test-Path -LiteralPath (Join-Path $expandedSymbols "PluginRack.pdb"))

    $notes = Get-Content -LiteralPath (Join-Path $out "release-notes.md") -Raw
    Assert-True "release notes name the version" ($notes -like "*$testVersion*") "release-notes.md does not mention $testVersion"
    Assert-True "release notes mark a pre-release" ($notes -like "*Pre-release build*") "a -beta version must be marked as a pre-release"
    Assert-True "release notes have no unresolved placeholders" ($notes -notmatch '@[A-Z_]+@')
}
finally {
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
}

if ($failures -gt 0) {
    Write-Host "$failures packaging check(s) failed"
    exit 1
}
Write-Host "All packaging checks passed"
