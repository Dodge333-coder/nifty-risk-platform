# One-command offline demo of the core platform (synthetic data only).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File demo\run_demo.ps1
#
# 1. Builds core/trading_platform_runner if it is missing (needs cl.exe and
#    cmake on PATH: run from a shell where vcvars64.bat has been loaded).
# 2. Session 1: runs demo/scenario.txt into a new journal, demo/out/journal.log.
# 3. Session 2: restarts on the same journal (demo/restart.txt). The runner
#    re-reads and verifies the whole SHA-256 hash chain before it appends.
# 4. Tampers with a copy of the journal (one byte) and shows that the runner
#    refuses to open it (exit status 2).
#
# Nothing opens a network connection: time is a ManualClock moved by the
# script, market data comes from `tick` lines, and the PAPER venue is the
# in-process synthetic XTS sandbox. Output goes to demo/out/ (git-ignored).
$ErrorActionPreference = 'Stop'

$demo = $PSScriptRoot
$root = Resolve-Path (Join-Path $demo '..')
$core = Join-Path $root 'core'
$runner = Join-Path $core 'build\debug\src\platform_runner\trading_platform_runner.exe'
$out = Join-Path $demo 'out'
$preset = 'windows-msvc-debug'

# Synthetic session times: 2026-03-02 09:15 IST, and a restart at 09:20 IST.
$startNs = '1772423100000000000'
$restartNs = '1772423400000000000'

function Write-Banner([string]$text) {
    Write-Host ''
    Write-Host ('=' * 72) -ForegroundColor Cyan
    Write-Host $text -ForegroundColor Cyan
    Write-Host ('=' * 72) -ForegroundColor Cyan
}

function Invoke-Runner([string]$script, [string]$journal, [string]$startAt) {
    $arguments = @(
        '--risk-config', (Join-Path $demo 'risk_config.cfg'),
        '--approval', (Join-Path $demo 'approval.txt'),
        '--start-ns', $startAt,
        '--script', (Join-Path $demo $script),
        '--journal', $journal
    )
    # Standard error (a refusal message) is merged in as plain text; in
    # Windows PowerShell 5.1 it would otherwise become a terminating error.
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $lines = & $runner @arguments 2>&1 | ForEach-Object { "$_" }
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $previous
    }
    return [pscustomobject]@{ Text = (($lines -join "`n") + "`n"); ExitCode = $code }
}

# --- Build if needed ----------------------------------------------------
if (-not (Test-Path $runner)) {
    Write-Banner 'Building core/trading_platform_runner (first run only)'
    if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue) -or
        -not (Get-Command cmake -ErrorAction SilentlyContinue)) {
        Write-Host 'error: cl.exe or cmake not found on PATH.' -ForegroundColor Red
        Write-Host 'Load the MSVC environment first, for example:' -ForegroundColor Red
        Write-Host '  cmd /c "call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" && powershell -NoProfile -ExecutionPolicy Bypass -File demo\run_demo.ps1"' -ForegroundColor Red
        exit 1
    }
    Push-Location $core
    try {
        cmake --preset $preset
        if ($LASTEXITCODE) { throw 'core configure failed' }
        cmake --build --preset $preset --target trading_platform_runner
        if ($LASTEXITCODE) { throw 'core build failed' }
    } finally {
        Pop-Location
    }
}

# A new journal every run: FileJournal continues the chain of an existing file.
New-Item -ItemType Directory -Force $out | Out-Null
$journal = Join-Path $out 'journal.log'
$tampered = Join-Path $out 'journal-tampered.log'
foreach ($f in @($journal, $tampered, (Join-Path $out 'transcript.txt'))) {
    if (Test-Path $f) { Remove-Item -Force $f }
}

# --- Session 1: the scenario -------------------------------------------
Write-Banner 'Session 1: demo/scenario.txt (PAPER, synthetic NIFTY options)'
$s1 = Invoke-Runner 'scenario.txt' $journal $startNs
Write-Host $s1.Text
if ($s1.ExitCode -ne 0) { throw "session 1 failed with exit status $($s1.ExitCode)" }
$size1 = (Get-Item $journal).Length

# --- Session 2: restart on the same journal ------------------------------
Write-Banner 'Session 2: restart on the same journal (demo/restart.txt)'
$s2 = Invoke-Runner 'restart.txt' $journal $restartNs
Write-Host $s2.Text
if ($s2.ExitCode -ne 0) { throw "session 2 failed with exit status $($s2.ExitCode)" }
$size2 = (Get-Item $journal).Length
Write-Host "journal hash chain verified on reopen; $size1 bytes after session 1, $size2 after session 2" -ForegroundColor Green

# --- Session 3: a tampered journal is refused ----------------------------
Write-Banner 'Session 3: one byte of a journal copy changed'
$bytes = [System.IO.File]::ReadAllBytes($journal)
$offset = [int]($size1 / 2)
$bytes[$offset] = $bytes[$offset] -bxor 0x01
[System.IO.File]::WriteAllBytes($tampered, $bytes)
$s3 = Invoke-Runner 'restart.txt' $tampered $restartNs
Write-Host "flipped one bit at byte offset $offset of journal-tampered.log"
Write-Host $s3.Text.TrimEnd()
if ($s3.ExitCode -ne 2) { throw "a tampered journal was not refused (exit status $($s3.ExitCode))" }
Write-Host 'tampered journal refused (exit status 2): the hash chain does not verify' -ForegroundColor Green

$transcript = $s1.Text + $s2.Text
[System.IO.File]::WriteAllText((Join-Path $out 'transcript.txt'), $transcript,
                               (New-Object System.Text.UTF8Encoding $false))
$hash = (Get-FileHash -Algorithm SHA256 $journal).Hash.ToLowerInvariant()
Write-Banner 'Done'
Write-Host "transcript : $(Join-Path $out 'transcript.txt')"
Write-Host "journal    : $journal"
Write-Host "sha256     : $hash (identical on every run: the session is deterministic)"
