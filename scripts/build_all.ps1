# Configure, build and test both CMake projects (core first, then live-transport).
# Run from a shell where vcvars64.bat has been loaded (cl.exe on PATH),
# e.g. "x64 Native Tools Command Prompt for VS 2022".
$ErrorActionPreference = 'Stop'
$root = Resolve-Path (Join-Path $PSScriptRoot '..')
$preset = 'windows-msvc-debug'

if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    throw 'cl.exe not found on PATH. Load vcvars64.bat first.'
}

foreach ($project in @('core', 'live-transport')) {
    Write-Host "=== $project ===" -ForegroundColor Cyan
    Push-Location (Join-Path $root $project)
    try {
        cmake --preset $preset;          if ($LASTEXITCODE) { throw "$project configure failed" }
        cmake --build --preset $preset;  if ($LASTEXITCODE) { throw "$project build failed" }
        ctest --preset $preset;          if ($LASTEXITCODE) { throw "$project tests failed" }
    } finally {
        Pop-Location
    }
}
Write-Host 'All builds and tests passed.' -ForegroundColor Green
