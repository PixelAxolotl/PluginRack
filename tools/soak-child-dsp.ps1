param(
    [int]$Runs = 30,
    [int]$SoakSeconds = 20,
    # Empty means the app's default (child DSP). Pass "-AppArgs '--in-process-dsp'"
    # to soak the old whole-app rendering instead.
    [string[]]$AppArgs = @(),
    [int]$LoadSeconds = 24,
    [int]$ReadyTimeoutSeconds = 90,
    [string]$Exe = "",
    [string]$OutDir = "",
    # Stop launching once this many runs have failed; 0 keeps going.
    [int]$MaxFailures = 0,
    # Soak profile directory: <temp>\PluginRack-soak-<32 lowercase hex>.
    # Empty creates a fresh one. The live profile is never accepted.
    [string]$AppDataDir = "",
    # Validate the arguments and write soak-plan.json without launching anything.
    [switch]$DryRun
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
if (-not $Exe) { $Exe = Join-Path $repoRoot "PluginRack.exe" }
if (-not $OutDir) { $OutDir = Join-Path $repoRoot "build\soak" }

$tempRoot = [IO.Path]::GetFullPath([IO.Path]::GetTempPath()).TrimEnd('\', '/')
$liveProfile = [IO.Path]::GetFullPath((Join-Path $env:APPDATA "PluginRack")).TrimEnd('\', '/')

if (-not $AppDataDir) {
    do {
        $profileName = "PluginRack-soak-" + [guid]::NewGuid().ToString("N")
        $AppDataDir = Join-Path $tempRoot $profileName
    } while (Test-Path -LiteralPath $AppDataDir)
} else {
    $AppDataDir = [IO.Path]::GetFullPath($AppDataDir).TrimEnd('\', '/')
    $profileName = Split-Path -Leaf $AppDataDir
    $profileParent = (Split-Path -Parent $AppDataDir).TrimEnd('\', '/')
    if ($profileName -cnotmatch '^PluginRack-soak-[0-9a-f]{32}$') {
        throw "AppDataDir must be named PluginRack-soak-<32 lowercase hex>: $AppDataDir"
    }
    if (-not $profileParent.Equals($tempRoot, [StringComparison]::OrdinalIgnoreCase)) {
        throw "AppDataDir must be directly under $tempRoot (got $profileParent)"
    }
}
if ($AppDataDir.Equals($liveProfile, [StringComparison]::OrdinalIgnoreCase)) {
    throw "AppDataDir must not be the live profile: $liveProfile"
}

$scenesDir = Join-Path $AppDataDir "scenes"
$markerPath = Join-Path $scenesDir "clean-exit.txt"
$logDir = Join-Path $AppDataDir "logs"
$logPath = Join-Path $logDir "PluginRack.log"

New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
$resultsCsv = Join-Path $OutDir "soak-results.csv"
$summaryJson = Join-Path $OutDir "soak-summary.json"
$planJson = Join-Path $OutDir "soak-plan.json"

if ($Runs -lt 1) { throw "Runs must be at least 1 (got $Runs)" }
if ($LoadSeconds -lt 0 -or $SoakSeconds -lt 0) {
    throw "LoadSeconds and SoakSeconds must not be negative"
}
if ($ReadyTimeoutSeconds -lt 1) { throw "ReadyTimeoutSeconds must be at least 1" }
if ($MaxFailures -lt 0) { throw "MaxFailures must not be negative" }
if (-not (Test-Path -LiteralPath $Exe)) { throw "Executable not found: $Exe" }

if ($DryRun) {
    $plan = [pscustomobject]@{
        dryRun           = $true
        exe              = $Exe
        profile          = $profileName
        profileDir       = $AppDataDir
        profileEnv       = [pscustomobject]@{
            PLUGINRACK_SOAK_PROFILE      = $profileName
            PLUGINRACK_ENABLE_DIAGNOSTICS = "1"
        }
        outDir           = $OutDir
        runs             = $Runs
        loadSeconds      = $LoadSeconds
        soakSeconds      = $SoakSeconds
        readyTimeoutSec  = $ReadyTimeoutSeconds
        maxFailures      = $MaxFailures
        appArgs          = @($AppArgs)
        estimatedMinutes = [math]::Round((($LoadSeconds + $SoakSeconds + 2) * $Runs) / 60.0, 2)
        generated        = (Get-Date).ToString("s")
    }
    $plan | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $planJson
    Write-Output ("DRY RUN: {0} runs x ({1}s load + {2}s soak), exe={3}, profile={4}, out={5}" -f `
        $Runs, $LoadSeconds, $SoakSeconds, $Exe, $AppDataDir, $OutDir)
    exit 0
}

function Assert-NoRunningApp {
    $running = @(Get-Process -Name "PluginRack" -ErrorAction SilentlyContinue)
    if ($running.Count -gt 0) {
        throw ("PluginRack is already running (PID {0}); close it before a soak" -f `
            (($running | ForEach-Object { $_.Id }) -join ","))
    }
}

function Get-LogLength {
    if (Test-Path -LiteralPath $logPath) { return (Get-Item -LiteralPath $logPath).Length }
    return 0
}

function Wait-ForWindow {
    param([System.Diagnostics.Process]$Process, [datetime]$Started)
    # The app holds its log file open for writing, so readiness is observed
    # from the window handle; the load settle time covers scene restore and
    # device open (measured ~20 s on the reference rig).
    $deadline = $Started.AddSeconds($ReadyTimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        if ($Process.HasExited) { return $false }
        $Process.Refresh()
        if ($Process.MainWindowHandle -ne 0) { return $true }
        Start-Sleep -Milliseconds 500
    }
    return $false
}

Assert-NoRunningApp

# Never leave a previous pass's outputs beside a run that dies before writing.
Get-ChildItem -LiteralPath $OutDir -File -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -in @("soak-results.csv", "soak-summary.json", "soak-plan.json") -or
                   $_.Name -match '^run\d{2,}-log\.txt$' } |
    ForEach-Object { Remove-Item -LiteralPath $_.FullName -Force }

Write-Output ("profile: {0} ({1})" -f $profileName, $AppDataDir)

$crashBefore = @{}
Get-ChildItem -LiteralPath $logDir -Filter "crash-*.txt" -ErrorAction SilentlyContinue |
    ForEach-Object { $crashBefore[$_.FullName] = $true }

$results = New-Object System.Collections.Generic.List[object]
$failures = 0
$currentProcess = $null
$activeRun = 0
$status = "aborted"
$abortReason = ""

# The app chooses its soak profile from this environment; the harness restores
# whatever the shell had afterwards.
$previousProfile = [Environment]::GetEnvironmentVariable("PLUGINRACK_SOAK_PROFILE", "Process")
$previousDiagnostics = [Environment]::GetEnvironmentVariable("PLUGINRACK_ENABLE_DIAGNOSTICS", "Process")
[Environment]::SetEnvironmentVariable("PLUGINRACK_SOAK_PROFILE", $profileName, "Process")
[Environment]::SetEnvironmentVariable("PLUGINRACK_ENABLE_DIAGNOSTICS", "1", "Process")

try {
    for ($run = 1; $run -le $Runs; $run++) {
        $activeRun = $run
        $offset = Get-LogLength
        $runStartUtc = [DateTime]::UtcNow
        $started = Get-Date
        $line = "run {0:D2}/{1}: start {2:HH:mm:ss}" -f $run, $Runs, $started
        Write-Output $line

        $startArgs = @{ FilePath = $Exe; PassThru = $true; WindowStyle = 'Minimized' }
        if ($AppArgs.Count -gt 0) { $startArgs.ArgumentList = $AppArgs }
        $currentProcess = Start-Process @startArgs
        $ready = Wait-ForWindow -Process $currentProcess -Started $started
        $readyMs = [int]((Get-Date) - $started).TotalMilliseconds

        $outcome = "ok"
        $exitCode = $null
        if (-not $ready) {
            if ($currentProcess.HasExited) {
                $outcome = "exited-during-load"
            } else {
                $outcome = "never-ready"
            }
        } else {
            Start-Sleep -Seconds $LoadSeconds
            $readyMs = [int]((Get-Date) - $started).TotalMilliseconds
            if ($currentProcess.HasExited) {
                $outcome = "exited-during-load"
            } else {
                Start-Sleep -Seconds $SoakSeconds
                if ($currentProcess.HasExited) {
                    $outcome = "exited-during-soak"
                } else {
                    # Real shutdown path: exit autosave, plugin teardown, marker.
                    $currentProcess.CloseMainWindow() | Out-Null
                    if (-not $currentProcess.WaitForExit(20000)) {
                        $outcome = "close-timeout"
                    }
                }
            }
        }

        # A run that never became ready must not keep running into the next one.
        if (-not $currentProcess.HasExited) {
            if ($outcome -eq "ok") { $outcome = "close-timeout" }
            try {
                $currentProcess.Kill()
            } catch {
                if (-not $currentProcess.HasExited) { throw }
            }
            if (-not $currentProcess.WaitForExit(10000)) {
                throw ("run {0}: child process {1} still running after kill; aborting" -f `
                    $run, $currentProcess.Id)
            }
        }
        if ($currentProcess.HasExited) { $exitCode = $currentProcess.ExitCode }
        $currentProcess.Dispose()
        $currentProcess = $null
        if ($outcome -eq "ok" -and $null -ne $exitCode -and $exitCode -ne 0) {
            $outcome = "nonzero-exit"
        }

        # A clean shutdown refreshes the marker. An old marker means the app
        # closed without reaching its exit path, so the run is not a pass.
        $markerUtc = $null
        $markerRefreshed = $false
        if (Test-Path -LiteralPath $markerPath) {
            $markerUtc = (Get-Item -LiteralPath $markerPath).LastWriteTimeUtc
            $markerRefreshed = $markerUtc -ge $runStartUtc
        }
        if ($outcome -eq "ok" -and -not $markerRefreshed) {
            $outcome = if ($null -eq $markerUtc) { "marker-missing" } else { "marker-stale" }
        }

        $newCrashes = @()
        Get-ChildItem -LiteralPath $logDir -Filter "crash-*.txt" -ErrorAction SilentlyContinue |
            Where-Object { -not $crashBefore.ContainsKey($_.FullName) } |
            ForEach-Object {
                $newCrashes += $_.Name
                $crashBefore[$_.FullName] = $true
            }

        if ($newCrashes.Count -gt 0) { $outcome = "crash-log" }
        if ($outcome -ne "ok") {
            $runLog = Join-Path $OutDir ("run{0:D2}-log.txt" -f $run)
            if (Test-Path -LiteralPath $logPath) {
                $stream = [System.IO.File]::Open($logPath, 'Open', 'Read', 'ReadWrite')
                try {
                    $length = $stream.Length
                    $from = [Math]::Max($offset, $length - 200000)
                    $stream.Seek($from, 'Begin') | Out-Null
                    $reader = New-Object System.IO.StreamReader($stream)
                    Set-Content -LiteralPath $runLog -Value $reader.ReadToEnd()
                }
                finally { $stream.Dispose() }
            }
            $failures++
        }

        $result = [pscustomobject]@{
            run = $run
            outcome = $outcome
            readyMs = $readyMs
            durationSec = [int]((Get-Date) - $started).TotalSeconds
            exitCode = $exitCode
            markerUtc = if ($null -ne $markerUtc) { $markerUtc.ToString("s") } else { "" }
            markerRefreshed = $markerRefreshed
            newCrashes = ($newCrashes -join ",")
            started = $started.ToString("s")
        }
        $results.Add($result)
        Write-Output ("run {0:D2}: {1} ready={2}ms exit={3} marker={4} crashes={5}" -f `
            $run, $outcome, $readyMs, $exitCode, $markerRefreshed, ($newCrashes -join ","))
        if ($MaxFailures -gt 0 -and $failures -ge $MaxFailures) {
            Write-Output ("stopping after {0} failure(s): MaxFailures reached" -f $failures)
            break
        }
        Start-Sleep -Seconds 2
    }
    $status = "completed"
}
catch {
    $abortReason = $_.Exception.Message
    throw
}
finally {
    if ($null -ne $currentProcess) {
        try {
            if (-not $currentProcess.HasExited) {
                try { $currentProcess.Kill() } catch {
                    if (-not $currentProcess.HasExited) { throw }
                }
                if (-not $currentProcess.WaitForExit(10000) -and -not $abortReason) {
                    $abortReason = "run ${activeRun}: child process $($currentProcess.Id) still running after kill; aborting"
                }
            }
        } catch {
            if (-not $abortReason) { $abortReason = $_.Exception.Message }
        }
        try { $currentProcess.Dispose() } catch { }
        $currentProcess = $null
    }
    [Environment]::SetEnvironmentVariable("PLUGINRACK_SOAK_PROFILE", $previousProfile, "Process")
    [Environment]::SetEnvironmentVariable("PLUGINRACK_ENABLE_DIAGNOSTICS", $previousDiagnostics, "Process")

    if ($results.Count -gt 0) {
        $results | Export-Csv -LiteralPath $resultsCsv -NoTypeInformation
    }
    $completed = $results.Count
    $okRuns = $completed - $failures
    $aborted = $status -ne "completed"
    $passed = (-not $aborted) -and ($failures -eq 0)
    $summary = [pscustomobject]@{
        status = $status
        passed = $passed
        aborted = $aborted
        abortReason = $abortReason
        abortedRun = if ($aborted) { $activeRun } else { $null }
        plannedRuns = $Runs
        completedRuns = $completed
        okRuns = $okRuns
        failures = $failures
        skippedRuns = $Runs - $completed
        soakSeconds = $SoakSeconds
        loadSeconds = $LoadSeconds
        exe = $Exe
        profile = $profileName
        profileDir = $AppDataDir
        finished = (Get-Date).ToString("s")
    }
    $summary | ConvertTo-Json | Set-Content -LiteralPath $summaryJson
    if ($aborted) {
        Write-Output ("SOAK RESULT: ABORTED in run {0} ({1}); {2}/{3} runs ok, {4} failures" -f `
            $activeRun, $abortReason, $okRuns, $Runs, $failures)
    } else {
        Write-Output ("SOAK RESULT: {0}/{1} runs ok ({2} completed, {3} failures, {4} skipped)" -f `
            $okRuns, $Runs, $completed, $failures, ($Runs - $completed))
    }
}

if ($aborted -or $failures -gt 0) { exit 1 }
