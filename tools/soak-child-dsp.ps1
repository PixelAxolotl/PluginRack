param(
    [int]$Runs = 30,
    [int]$SoakSeconds = 20,
    # Empty means the app's default (child DSP). Pass "-AppArgs '--in-process-dsp'"
    # to soak the old whole-app rendering instead.
    [string[]]$AppArgs = @(),
    [int]$LoadSeconds = 24,
    [int]$ReadyTimeoutSeconds = 90,
    [string]$Exe = "",
    [string]$OutDir = ""
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
if (-not $Exe) { $Exe = Join-Path $repoRoot "PluginRack.exe" }
if (-not $OutDir) { $OutDir = Join-Path $repoRoot "build\soak" }
$appData = Join-Path $env:APPDATA "PluginRack"
$settingsPath = Join-Path $appData "PluginRack.settings"
$scenesDir = Join-Path $appData "scenes"
$markerPath = Join-Path $scenesDir "clean-exit.txt"
$logDir = Join-Path $appData "logs"
$logPath = Join-Path $logDir "PluginRack.log"

if (-not (Test-Path $Exe)) { throw "Executable not found: $Exe" }
New-Item -ItemType Directory -Path $OutDir -Force | Out-Null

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

        if ($process.HasExited) { $exitCode = $process.ExitCode }
        $process.Dispose()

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
            exitCode = $exitCode
            newCrashes = ($newCrashes -join ",")
            started = $started.ToString("s")
        }
        $results.Add($result)
        Write-Output ("run {0:D2}: {1} ready={2}ms exit={3} crashes={4}" -f $run, $outcome, $readyMs, $exitCode, ($newCrashes -join ","))
        Start-Sleep -Seconds 2
    }
}
finally {
    if ($null -ne $settingsBackup) {
        Set-Content -LiteralPath $settingsPath -Value $settingsBackup -NoNewline
    }
}

$results | Export-Csv -LiteralPath (Join-Path $OutDir "soak-results.csv") -NoTypeInformation
$summary = [pscustomobject]@{
    runs = $Runs
    failures = $failures
    soakSeconds = $SoakSeconds
    exe = $Exe
    finished = (Get-Date).ToString("s")
}
$summary | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $OutDir "soak-summary.json")
Write-Output ("SOAK RESULT: {0}/{1} runs ok, {2} failures" -f ($Runs - $failures), $Runs, $failures)
if ($failures -gt 0) { exit 1 }
