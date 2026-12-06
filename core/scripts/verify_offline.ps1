# Offline verification (TPLAT-004; secret scan and repo hygiene added in TPLAT-005).
#
# Runs, in order: tool checks, secret scan, repo hygiene (line endings,
# whitespace, clang-format, .gitignore), clean configure, clean build
# (warnings as errors), ctest, dependency-direction check, environment manifest
# capture, and a source-tree hygiene check. Stops at the first failure.
#
# Must be run from a shell where vcvars64.bat has already been loaded, so that
# cl.exe is on PATH. The script does not locate or load vcvars itself.
# Nothing here installs tools or downloads anything.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File scripts/verify_offline.ps1

[CmdletBinding()]
param(
    [string]$Preset = 'windows-msvc-debug'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$BuildDir = Join-Path $RepoRoot 'build\debug'
$GraphDir = Join-Path $BuildDir 'graphviz'
$DotFile = Join-Path $GraphDir 'targets.dot'

function Write-Step([string]$Message) {
    Write-Host ''
    Write-Host "==> $Message"
}

# Runs a native command and throws on a non-zero exit code. Native stderr is
# not treated as a failure; only the exit code is.
function Invoke-Native([string]$Exe, [string[]]$Arguments) {
    Write-Host "> $Exe $($Arguments -join ' ')"
    $saved = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & $Exe @Arguments
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $saved
    }
    if ($code -ne 0) {
        throw "'$Exe $($Arguments -join ' ')' failed with exit code $code"
    }
}

function Get-GitStatus {
    $saved = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $lines = & git -C $RepoRoot status --porcelain --untracked-files=all
        if ($LASTEXITCODE -ne 0) { throw 'git status failed' }
    } finally {
        $ErrorActionPreference = $saved
    }
    return (@($lines) | Sort-Object) -join "`n"
}

Push-Location $RepoRoot
try {
    Write-Step 'Tool check (no installs; tools must already be on PATH)'
    foreach ($tool in @('cl', 'cmake', 'ninja', 'ctest', 'python', 'git')) {
        $cmd = Get-Command $tool -ErrorAction SilentlyContinue
        if ($null -eq $cmd) {
            throw "Required tool '$tool' not found on PATH. Load vcvars64.bat first."
        }
        Write-Host "  found $tool"
    }

    $statusBefore = Get-GitStatus

    Write-Step 'Secret scan'
    Invoke-Native 'python' @('scripts/scan_secrets.py', '--self-test')
    Invoke-Native 'python' @('scripts/scan_secrets.py', '--check')

    Write-Step 'Repo hygiene (line endings, whitespace, clang-format, .gitignore)'
    Invoke-Native 'python' @('scripts/check_repo_hygiene.py')

    Write-Step "Configure (fresh) with preset $Preset"
    New-Item -ItemType Directory -Force -Path $GraphDir | Out-Null
    Invoke-Native 'cmake' @('--preset', $Preset, '--fresh', "--graphviz=$DotFile")

    Write-Step 'Build (clean first; warnings are errors)'
    Invoke-Native 'cmake' @('--build', '--preset', $Preset, '--clean-first')

    Write-Step 'Test'
    Invoke-Native 'ctest' @('--preset', $Preset)

    Write-Step 'Dependency-direction check'
    Invoke-Native 'python' @('scripts/check_dependency_direction.py', '--self-test')
    Invoke-Native 'python' @('scripts/check_dependency_direction.py', '--dot', $DotFile)

    Write-Step 'Environment manifest'
    Invoke-Native 'python' @('scripts/capture_build_env.py', '--build-dir', $BuildDir, '--preset', $Preset)

    Write-Step 'Source-tree hygiene (build must not modify tracked or untracked source files)'
    $statusAfter = Get-GitStatus
    if ($statusAfter -ne $statusBefore) {
        Write-Host 'git status before:'
        Write-Host $statusBefore
        Write-Host 'git status after:'
        Write-Host $statusAfter
        throw 'Source tree changed during verification (possible in-source output).'
    }
    Write-Host '  git status unchanged'

    Write-Host ''
    Write-Host 'verify_offline: PASS'
    exit 0
} catch {
    Write-Host ''
    Write-Host "verify_offline: FAIL - $($_.Exception.Message)"
    exit 1
} finally {
    Pop-Location
}
