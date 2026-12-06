# Harness verification (LIVE-TR-001; core live-transport-harness-spec.md
# section 4; ADR-0005 H2, H5, H8).
#
# Runs, in order, and stops at the first failure:
#   1. The core's scripts/verify_offline.ps1 in the sibling core/ directory,
#      unchanged.
#   2. The core is the sibling ../core directory of this repository (no
#      separate pinned clone).
#   3. The harness build: clean configure and clean build, warnings as
#      errors, checked against compile_commands.json.
#   4. Link edges: only the harness library links a network library, and only
#      winhttp or ws2_32; no third-party library; no core target is built
#      here; the core's own graph has no network library; no link that the
#      CMake graph cannot see (#pragma comment, run-time loading).
#   5. Source scan: no certificate-check bypass, trust store, certificate
#      file, proxy discovery, or legacy protocol; the required TLS options are
#      present; every URI host is an RFC 2606 reserved name; no IP address.
#   6. The core's secret scanner (self-test, then this repository).
#   7. The offline harness test suite.
# A final hygiene check confirms the run changed no source file.
#
# Must be run from a shell where vcvars64.bat has already been loaded, so
# that cl.exe is on PATH. Nothing here contacts a remote host, installs
# tools, or downloads anything.
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts/verify_transport.ps1

[CmdletBinding()]
param(
    [string]$Preset = 'windows-msvc-debug'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# The core is consumed from the sibling core/ directory of the same
# repository (the preset sets TPLAT_CORE_EXPORT to ${sourceDir}/../core).
$CoreExportPath = Join-Path $PSScriptRoot '..\..\core'
if (-not (Test-Path -LiteralPath $CoreExportPath -PathType Container)) {
    Write-Host "verify_transport: FAIL - core directory not found at $CoreExportPath"
    exit 1
}
$CoreExport = (Resolve-Path -LiteralPath $CoreExportPath).Path

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$BuildDir = Join-Path $RepoRoot 'build\debug'
$DotFile = Join-Path $BuildDir 'graphviz\targets.dot'
$CompileCommands = Join-Path $BuildDir 'compile_commands.json'
$CoreDotFile = Join-Path $CoreExport 'build\debug\graphviz\targets.dot'

# Mirrors NETWORK_LIBRARIES of the core's check_dependency_direction.py.
$NetworkLibraries = @('ws2_32', 'wsock32', 'mswsock', 'winhttp', 'wininet', 'httpapi',
    'websocket', 'urlmon', 'iphlpapi', 'dnsapi', 'curl', 'cpprest', 'ssl', 'socket', 'nsl')
$AllowedNetworkLibraries = @('winhttp', 'ws2_32')
# Non-network Windows system libraries a target may link (LIVE-TR-010): advapi32
# for the gateway pipe's security descriptor and the session mutex.
$AllowedSystemLibraries = @('advapi32')
$NetworkLinkingTargets = @('live_transport')

$Started = Get-Date

function Write-Step([string]$Message) {
    Write-Host ''
    Write-Host "==> $Message"
}

function Fail([string]$Message) {
    throw "FAIL: $Message"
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
        Fail "'$Exe $($Arguments -join ' ')' exited with code $code"
    }
}

# Runs git and returns its output lines and exit code without throwing.
function Invoke-Git([string]$Root, [string[]]$Arguments) {
    $saved = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $lines = & git -C $Root @Arguments 2>$null
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $saved
    }
    return [pscustomobject]@{ Lines = @($lines); Code = $code }
}

function Get-HarnessStatus {
    $r = Invoke-Git $RepoRoot @('status', '--porcelain', '--untracked-files=all')
    if ($r.Code -ne 0) { Fail 'git status failed in the harness repository' }
    return (@($r.Lines) | Sort-Object) -join "`n"
}

# Tracked and untracked, non-ignored harness files (repository-relative).
function Get-HarnessFiles {
    $r = Invoke-Git $RepoRoot @('ls-files', '--cached', '--others', '--exclude-standard')
    if ($r.Code -ne 0) { Fail 'git ls-files failed in the harness repository' }
    return @($r.Lines | Where-Object { $_ -and (Test-Path -LiteralPath (Join-Path $RepoRoot $_)) } |
            Sort-Object -Unique)
}

function Test-NetworkLibrary([string]$Name) {
    $stem = ($Name -split '[\\/]')[-1].ToLowerInvariant()
    $stem = $stem -replace '\.(lib|dll|a|so|dylib)$', ''
    if ($stem.StartsWith('lib') -and ($NetworkLibraries -contains $stem.Substring(3))) { return $true }
    return $NetworkLibraries -contains $stem
}

# Parses a CMake graphviz file into nodes (id -> label, shape) and edges.
function Read-TargetGraph([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) { Fail "graph not found: $Path" }
    $nodes = @{}
    $edges = New-Object System.Collections.Generic.List[object]
    foreach ($line in Get-Content -LiteralPath $Path) {
        $n = [regex]::Match($line, '^\s*"(node\d+)"\s*\[\s*label\s*=\s*"([^"]+)"\s*,\s*shape\s*=\s*(\w+)')
        if ($n.Success) {
            $nodes[$n.Groups[1].Value] = [pscustomobject]@{ Label = $n.Groups[2].Value; Shape = $n.Groups[3].Value }
            continue
        }
        $e = [regex]::Match($line, '^\s*"(node\d+)"\s*->\s*"(node\d+)"')
        if ($e.Success) {
            $edges.Add([pscustomobject]@{ From = $e.Groups[1].Value; To = $e.Groups[2].Value })
        }
    }
    foreach ($edge in $edges) {
        if (-not $nodes.ContainsKey($edge.From) -or -not $nodes.ContainsKey($edge.To)) {
            Fail "graph edge with an unknown node in $Path"
        }
    }
    return [pscustomobject]@{ Nodes = $nodes; Edges = $edges }
}

$TextExtensions = @('.cpp', '.hpp', '.h', '.txt', '.json', '.md', '.ps1', '.cmake', '.gitignore',
    '.gitattributes', '.py', '.yml', '.yaml', '.ini', '.cfg', '.xml')

function Test-TextFile([string]$Relative) {
    $leaf = Split-Path -Leaf $Relative
    $ext = [System.IO.Path]::GetExtension($leaf)
    if ($leaf -like '.git*') { return $true }
    return $TextExtensions -contains $ext.ToLowerInvariant()
}

try {
    $statusBefore = Get-HarnessStatus

    # ------------------------------------------------------------------
    Write-Step 'Step 0: tools'
    foreach ($tool in @('cl', 'cmake', 'ninja', 'ctest', 'python', 'git', 'powershell')) {
        if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) {
            Fail "'$tool' not found on PATH (load vcvars64.bat first)"
        }
        Write-Host "  $tool found"
    }
    if (-not (Test-Path -LiteralPath (Join-Path $CoreExport 'scripts\verify_offline.ps1'))) {
        Fail "core not found at $CoreExport"
    }

    # ------------------------------------------------------------------
    Write-Step 'Step 1: core verify_offline.ps1 in ../core (unchanged)'
    Invoke-Native 'powershell' @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
        (Join-Path $CoreExport 'scripts\verify_offline.ps1'))
    Write-Host '  core verify_offline PASS'

    # ------------------------------------------------------------------
    Write-Step 'Step 2: core consumed from ../core (same repository; no pinned clone)'
    if (-not (Test-Path -LiteralPath (Join-Path $CoreExport 'include\trading_platform\adapters\http_transport_port.hpp'))) {
        Fail 'core public header http_transport_port.hpp not found under ../core/include'
    }
    Write-Host "  core at $CoreExport"

    # ------------------------------------------------------------------
    Write-Step 'Step 3: harness build (clean configure, clean build, warnings as errors)'
    Push-Location $RepoRoot
    try {
        Invoke-Native 'cmake' @('--preset', $Preset, '--fresh', "--graphviz=$DotFile")
        Invoke-Native 'cmake' @('--build', '--preset', $Preset, '--clean-first')
    } finally {
        Pop-Location
    }
    $commands = Get-Content -Raw -LiteralPath $CompileCommands | ConvertFrom-Json
    if (@($commands).Count -eq 0) { Fail 'compile_commands.json is empty' }
    foreach ($entry in @($commands)) {
        $cmd = $entry.command
        foreach ($flag in @('/WX', '/W4', '/permissive-')) {
            if ($cmd -notmatch [regex]::Escape($flag)) { Fail "$($entry.file) compiled without $flag" }
        }
        if ($cmd -notmatch '[/-]std:c\+\+20') { Fail "$($entry.file) compiled without /std:c++20" }
    }
    Write-Host "  $(@($commands).Count) translation units, each with /W4 /WX /permissive- /std:c++20"

    # ------------------------------------------------------------------
    Write-Step 'Step 4: link edges'
    $graph = Read-TargetGraph $DotFile
    $sawWinhttp = $false
    foreach ($node in $graph.Nodes.Values) {
        if ($node.Shape -eq 'septagon') {
            $stem = ($node.Label -replace '\.lib$', '').ToLowerInvariant()
            if ($AllowedSystemLibraries -contains $stem) { continue }
            if (-not (Test-NetworkLibrary $node.Label) -or -not ($AllowedNetworkLibraries -contains $stem)) {
                Fail "external library not allowed: $($node.Label)"
            }
        }
    }
    foreach ($edge in $graph.Edges) {
        $from = $graph.Nodes[$edge.From].Label
        $to = $graph.Nodes[$edge.To].Label
        if (Test-NetworkLibrary $to) {
            if (-not ($NetworkLinkingTargets -contains $from)) {
                Fail "$from links network library $to (only $($NetworkLinkingTargets -join ', ') may)"
            }
            if ($to -eq 'winhttp') { $sawWinhttp = $true }
        }
    }
    if (-not $sawWinhttp) { Fail 'live_transport does not link winhttp' }
    Write-Host "  harness graph: $($graph.Nodes.Count) nodes, $($graph.Edges.Count) edges; network edges only from live_transport"

    $coreGraph = Read-TargetGraph $CoreDotFile
    $coreTargets = @($coreGraph.Nodes.Values | Where-Object { $_.Shape -ne 'septagon' } | ForEach-Object { $_.Label })
    foreach ($node in $coreGraph.Nodes.Values) {
        if (Test-NetworkLibrary $node.Label) { Fail "core graph contains network library $($node.Label)" }
    }
    foreach ($node in $graph.Nodes.Values) {
        if ($coreTargets -contains $node.Label) { Fail "core target built by the harness: $($node.Label)" }
    }
    Write-Host "  core graph (../core): $($coreGraph.Nodes.Count) nodes, $($coreGraph.Edges.Count) edges, no network library; no core target in the harness build"

    $files = Get-HarnessFiles
    $bypass = @(
        @{ Pattern = '#\s*pragma\s+comment\s*\(\s*lib'; Text = 'library linked by #pragma comment' },
        @{ Pattern = '\bLoadLibrary(Ex)?[AW]?\b'; Text = 'run-time library load' },
        @{ Pattern = '\bGetProcAddress\b'; Text = 'run-time symbol lookup' },
        @{ Pattern = ('Fetch' + 'Content'); Text = 'CMake download' },
        @{ Pattern = ('External' + 'Project'); Text = 'CMake external project' },
        @{ Pattern = 'Trading Platform'; Text = 'reference to the core repository path' }
    )
    foreach ($rel in $files) {
        if ($rel -eq 'scripts/verify_transport.ps1' -or $rel -like 'docs/*' -or $rel -eq 'README.md') { continue }
        if (-not (Test-TextFile $rel)) { continue }
        $content = Get-Content -Raw -LiteralPath (Join-Path $RepoRoot $rel)
        if ($null -eq $content) { continue }
        foreach ($rule in $bypass) {
            if ($content -match $rule.Pattern) { Fail "$($rule.Text) in $rel" }
        }
    }
    foreach ($forbidden in @('.gitmodules', 'vcpkg.json', 'conanfile.txt', 'conanfile.py')) {
        if (Test-Path -LiteralPath (Join-Path $RepoRoot $forbidden)) { Fail "$forbidden present" }
    }
    $subdirs = Select-String -LiteralPath (Join-Path $RepoRoot 'CMakeLists.txt') -Pattern 'add_subdirectory\s*\(\s*([^)\s]+)' -AllMatches |
        ForEach-Object { $_.Matches } | ForEach-Object { $_.Groups[1].Value }
    foreach ($dir in @($subdirs)) {
        if ($dir -ne 'tests') { Fail "add_subdirectory outside tests: $dir" }
    }
    Write-Host '  no hidden link, download, submodule, package manager, or core path'

    # ------------------------------------------------------------------
    Write-Step 'Step 5: source scan (TLS policy, trust stores, endpoints)'
    $flag = 'SECURITY_' + 'FLAG_'
    $tlsForbidden = @(
        @{ Pattern = $flag; Text = 'security flag (certificate check bypass)' },
        @{ Pattern = 'WINHTTP_OPTION_' + 'SECURITY_FLAGS'; Text = 'security flags option' },
        @{ Pattern = 'INTERNET_FLAG_' + 'IGNORE'; Text = 'WinINet ignore flag' },
        @{ Pattern = 'WINHTTP_OPTION_' + 'CLIENT_CERT'; Text = 'client certificate option' },
        @{ Pattern = '\bCert(Open|Add|Create|Set|Delete)\w*'; Text = 'certificate store call' },
        @{ Pattern = '\bPFXImport'; Text = 'certificate import' },
        @{ Pattern = '-----' + 'BEGIN'; Text = 'embedded PEM material' },
        @{ Pattern = 'WINHTTP_FLAG_SECURE_PROTOCOL_(SSL2|SSL3|TLS1|TLS1_1|ALL)\b'; Text = 'legacy protocol' },
        @{ Pattern = 'WINHTTP_ACCESS_TYPE_(DEFAULT|AUTOMATIC)_PROXY'; Text = 'proxy discovery' },
        @{ Pattern = 'WinHttp(GetProxyForUrl|DetectAutoProxyConfigUrl|GetIEProxyConfigForCurrentUser|GetDefaultProxyConfiguration)'; Text = 'proxy discovery' },
        @{ Pattern = 'WINHTTP_AUTOLOGON_SECURITY_LEVEL_(LOW|MEDIUM)'; Text = 'automatic logon' },
        @{ Pattern = 'WINHTTP_OPTION_REDIRECT_POLICY_(ALWAYS|DISALLOW_HTTPS_TO_HTTP)'; Text = 'redirect policy other than never' }
    )
    $tlsRequired = @('WINHTTP_ENABLE_SSL_REVOCATION', 'WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2',
        'WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3', 'WINHTTP_OPTION_REDIRECT_POLICY_NEVER',
        'WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH', 'WINHTTP_DISABLE_REDIRECTS', 'WINHTTP_FLAG_SECURE')
    $certificateExtensions = @('.pem', '.crt', '.cer', '.der', '.p7b', '.p7c', '.p12', '.pfx', '.jks', '.key', '.sst')
    $reservedHosts = @('example.com', 'example.net', 'example.org', 'localhost')
    $reservedSuffixes = @('.example.com', '.example.net', '.example.org', '.example', '.test', '.invalid', '.localhost')
    # User information, if any, is skipped: the host is what follows '@'.
    $uriPattern = '(?i)\b[a-z][a-z0-9+.-]*://(?:[^@\s/?#"''<>]*@)?([a-z0-9._-]+)'
    $ipPattern = '(?<![\w.])(?:\d{1,3}\.){3}\d{1,3}(?![\w.])'

    $sourceText = ''
    $scanned = 0
    foreach ($rel in $files) {
        $leaf = Split-Path -Leaf $rel
        $ext = [System.IO.Path]::GetExtension($leaf).ToLowerInvariant()
        if ($certificateExtensions -contains $ext -or $leaf -match '(?i)(truststore|cacert|ca-bundle)') {
            Fail "certificate or trust store file: $rel"
        }
        if (-not (Test-TextFile $rel)) { continue }
        $content = Get-Content -Raw -LiteralPath (Join-Path $RepoRoot $rel)
        if ($null -eq $content) { continue }
        $scanned++
        foreach ($rule in $tlsForbidden) {
            if ($content -match $rule.Pattern) { Fail "$($rule.Text) in $rel" }
        }
        foreach ($m in [regex]::Matches($content, $uriPattern)) {
            $host_ = $m.Groups[1].Value.ToLowerInvariant().TrimEnd('.')
            $ok = ($reservedHosts -contains $host_)
            foreach ($suffix in $reservedSuffixes) {
                if ($host_.EndsWith($suffix)) { $ok = $true }
            }
            if (-not $ok) { Fail "URI host is not an RFC 2606 reserved name in ${rel}: $host_" }
        }
        if ($content -match $ipPattern) { Fail "IP address literal in $rel" }
        if ($rel -like 'src/*') { $sourceText += $content }
    }
    foreach ($token in $tlsRequired) {
        if ($sourceText -notmatch [regex]::Escape($token)) { Fail "required TLS policy token missing from src/: $token" }
    }
    Write-Host "  $scanned text files scanned; required TLS policy present; reserved hosts only; no IP address"

    # ------------------------------------------------------------------
    Write-Step 'Step 6: secret scan (core scan_secrets.py from ../core)'
    $scanner = Join-Path $CoreExport 'scripts\scan_secrets.py'
    Invoke-Native 'python' @($scanner, '--self-test')
    Invoke-Native 'python' @($scanner, '--check', '--root', $RepoRoot)

    # ------------------------------------------------------------------
    Write-Step 'Step 7: offline harness test suite'
    Push-Location $RepoRoot
    try {
        Invoke-Native 'ctest' @('--preset', $Preset)
    } finally {
        Pop-Location
    }

    # ------------------------------------------------------------------
    Write-Step 'Hygiene: the run changed no harness source file'
    $statusAfter = Get-HarnessStatus
    if ($statusAfter -ne $statusBefore) {
        Write-Host 'git status before:'
        Write-Host $statusBefore
        Write-Host 'git status after:'
        Write-Host $statusAfter
        Fail 'the run changed tracked or untracked source files'
    }
    Write-Host '  git status unchanged'

    $elapsed = [int]((Get-Date) - $Started).TotalSeconds
    Write-Host ''
    Write-Host "verify_transport: PASS (7/7 steps, $elapsed s)"
    exit 0
} catch {
    Write-Host ''
    Write-Host $_.Exception.Message
    Write-Host 'verify_transport: FAIL'
    exit 1
}
