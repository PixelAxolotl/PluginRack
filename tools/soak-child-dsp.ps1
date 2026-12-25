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
    # Root that holds PluginRack.settings, scenes and logs. Override it to keep
    # a harness check away from the real profile.
    [string]$AppDataDir = "",
    # Validate the arguments and write soak-plan.json without launching anything.
    [switch]$DryRun
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
if (-not $Exe) { $Exe = Join-Path $repoRoot "PluginRack.exe" }
if (-not $OutDir) { $OutDir = Join-Path $repoRoot "build\soak" }
if (-not $AppDataDir) { $AppDataDir = Join-Path $env:APPDATA "PluginRack" }
$settingsPath = Join-Path $AppDataDir "PluginRack.settings"
$scenesDir = Join-Path $AppDataDir "scenes"
$markerPath = Join-Path $scenesDir "clean-exit.txt"
$logDir = Join-Path $AppDataDir "logs"
$logPath = Join-Path $logDir "PluginRack.log"

if ($Runs -lt 1) { throw "Runs must be at least 1 (got $Runs)" }
if ($LoadSeconds -lt 0 -or $SoakSeconds -lt 0) {
    throw "LoadSeconds and SoakSeconds must not be negative"
}
if ($ReadyTimeoutSeconds -lt 1) { throw "ReadyTimeoutSeconds must be at least 1" }
if ($MaxFailures -lt 0) { throw "MaxFailures must not be negative" }
if (-not (Test-Path $Exe)) { throw "Executable not found: $Exe" }
New-Item -ItemType Directory -Path $OutDir -Force | Out-Null

if ($DryRun) {
    $plan = [pscustomobject]@{
        dryRun           = $true
        exe              = $Exe
        appDataDir       = $AppDataDir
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
    $plan | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $OutDir "soak-plan.json")
    Write-Output ("DRY RUN: {0} runs x ({1}s load + {2}s soak), exe={3}, appData={4}, out={5}" -f `
        $Runs, $LoadSeconds, $SoakSeconds, $Exe, $AppDataDir, $OutDir)
    exit 0
}

# The soak owns closeToTray for its duration so WM_CLOSE runs the real shutdown
# path (and the exit autosave) instead of hiding the window to the tray.
$settingsBackup = $null
if (Test-Path $settingsPath) {
    $settingsBackup = Get-Content -LiteralPath $settingsPath -Raw
    $patched = $settingsBackup -replace 'name="closeToTray" val="[^"]*"', 'name="closeToTray" val="0"'
    if ($patched -notmatch 'name="closeToTray"') {
        $patched = $settingsBackup -replace '</PROPERTIES>', '  <VALUE name="closeToTray" val="0"/>' + "`r`n</PROPERTIES>"
    }
    Set-Content -LiteralPath $settingsPath -Value $patched -NoNewline
}

# A stale autosave from an earlier session would raise the recovery prompt on
# every launch and block the loop, so declare the pre-soak state clean once.
New-Item -ItemType Directory -Path $scenesDir -Force | Out-Null
Set-Content -LiteralPath $markerPath -Value ([string][DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds())

$crashBefore = @{}
Get-ChildItem -LiteralPath $logDir -Filter "crash-*.txt" -ErrorAction SilentlyContinue |
    ForEach-Object { $crashBefore[$_.FullName] = $true }

function Get-LogLength {
    if (Test-Path $logPath) { return (Get-Item -LiteralPath $logPath).Length }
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

$results = New-Object System.Collections.Generic.List[object]
$failures = 0

try {
    for ($run = 1; $run -le $Runs; $run++) {
        $offset = Get-LogLength
        $started = Get-Date
        $line = "run {0:D2}/{1}: start {2:HH:mm:ss}" -f $run, $Runs, $started
        Write-Output $line

        $startArgs = @{ FilePath = $Exe; PassThru = $true; WindowStyle = 'Minimized' }
        if ($AppArgs.Count -gt 0) { $startArgs.ArgumentList = $AppArgs }
        $process = Start-Process @startArgs
        $ready = Wait-ForWindow -Process $process -Started $started
        $readyMs = [int]((Get-Date) - $started).TotalMilliseconds

        $outcome = "ok"
        $exitCode = $null
        if (-not $ready) {
            if ($process.HasExited) {
                $outcome = "exited-during-load"
            } else {
                $outcome = "never-ready"
            }
        } else {
            Start-Sleep -Seconds $LoadSeconds
            $readyMs = [int]((Get-Date) - $started).TotalMilliseconds
            if ($process.HasExited) {
                $outcome = "exited-during-load"
            } else {
                Start-Sleep -Seconds $SoakSeconds
                if ($process.HasExited) {
                    $outcome = "exited-during-soak"
                } else {
                    # Real shutdown path: exit autosave, plugin teardown, marker.
                    $closed = $process.CloseMainWindow()
                    if (-not $process.WaitForExit(20000)) {
                        $outcome = "close-timeout"
                        $process.Kill()
                        $process.WaitForExit(10000) | Out-Null
                    }
                }
            }
        }

        # A run that never became ready must not keep running into the next one.
        if (-not $process.HasExited) {
            if ($outcome -eq "ok") { $outcome = "close-timeout" }
            try {
                $process.Kill()
                $process.WaitForExit(10000) | Out-Null
            } catch {
                # It exited between the check and the kill; the exit code below
                # is still read.
            }
        }
        if ($process.HasExited) { $exitCode = $process.ExitCode }
        $process.Dispose()
        if ($outcome -eq "ok" -and $null -ne $exitCode -and $exitCode -ne 0) {
            $outcome = "nonzero-exit"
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
            $failures++
            # Leave a clean marker so the next launch is not stopped by the
            # recovery prompt; the run's own evidence is in the crash file.
            Set-Content -LiteralPath $markerPath -Value ([string][DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds())
            $runLog = Join-Path $OutDir ("run{0:D2}-log.txt" -f $run)
            if (Test-Path $logPath) {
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
        }

        $result = [pscustomobject]@{
            run = $run
            outcome = $outcome
            readyMs = $readyMs
            durationSec = [int]((Get-Date) - $started).TotalSeconds
            exitCode = $exitCode
            newCrashes = ($newCrashes -join ",")
            started = $started.ToString("s")
        }
        $results.Add($result)
        Write-Output ("run {0:D2}: {1} ready={2}ms exit={3} crashes={4}" -f $run, $outcome, $readyMs, $exitCode, ($newCrashes -join ","))
        if ($MaxFailures -gt 0 -and $failures -ge $MaxFailures) {
            Write-Output ("stopping after {0} failure(s): MaxFailures reached" -f $failures)
            break
        }
        Start-Sleep -Seconds 2
    }
}
finally {
    if ($null -ne $settingsBackup) {
        Set-Content -LiteralPath $settingsPath -Value $settingsBackup -NoNewline
    }
}

$results | Export-Csv -LiteralPath (Join-Path $OutDir "soak-results.csv") -NoTypeInformation
$completed = $results.Count
$okRuns = $completed - $failures
$summary = [pscustomobject]@{
    plannedRuns = $Runs
    completedRuns = $completed
    okRuns = $okRuns
    failures = $failures
    skippedRuns = $Runs - $completed
    soakSeconds = $SoakSeconds
    loadSeconds = $LoadSeconds
    exe = $Exe
    appDataDir = $AppDataDir
    finished = (Get-Date).ToString("s")
}
$summary | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $OutDir "soak-summary.json")
Write-Output ("SOAK RESULT: {0}/{1} runs ok ({2} completed, {3} failures, {4} skipped)" -f `
    $okRuns, $Runs, $completed, $failures, ($Runs - $completed))
if ($failures -gt 0) { exit 1 }
