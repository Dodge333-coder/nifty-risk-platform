#!/usr/bin/env python3
"""Offline secret scanner (TPLAT-005).

Scans the repository worktree for credentials that must never be committed
(ADR-0001 section 6; build-and-reproducibility.md section 7.2):

  - private key blocks;
  - provider token formats (AWS, GitHub, Slack, Google, Stripe-style, JWT);
  - bearer tokens and credentials embedded in URLs;
  - password / secret / token / key / PIN / TOTP assignments with literal values;
  - account identifiers assigned literal numeric values;
  - high-entropy literal values;
  - broker or other non-reserved URLs inside test fixtures;
  - key, certificate, and environment files that are tracked or not ignored.

Files come from `git ls-files --cached --others --exclude-standard`, so
.gitignore is respected; build/, out/, and .git/ are always skipped. Binary
files are skipped and counted. Findings print path, line, column, and rule
only; the matched value is never printed.

Standard library only; no network. There is no inline suppression mechanism:
a finding must be fixed or the rule changed under review.

Usage:
  python scripts/scan_secrets.py --check
  python scripts/scan_secrets.py --self-test
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import math
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path, PurePosixPath
from typing import Callable

REPO_ROOT = Path(__file__).resolve().parent.parent

SKIPPED_TOP_DIRS = frozenset({"build", "out", ".git"})

# Extensions and names whose unquoted `key = value` lines are treated as
# literal assignments (configuration files and shell scripts).
CONFIG_SUFFIXES = frozenset({
    ".env", ".ini", ".cfg", ".conf", ".properties", ".yaml", ".yml", ".toml",
    ".json", ".xml", ".sh", ".bash", ".ps1", ".psm1", ".bat", ".cmd",
})

# Path segments that mark test fixtures (build doc section 7.2).
FIXTURE_SEGMENTS = frozenset({"fixture", "fixtures", "testdata", "test_data"})

# Hosts allowed in fixtures: loopback and RFC 2606 / RFC 6761 reserved names.
RESERVED_HOSTS = frozenset({"localhost", "127.0.0.1", "[::1]", "example.com",
                            "example.net", "example.org"})
RESERVED_HOST_SUFFIXES = (".example.com", ".example.net", ".example.org",
                          ".example", ".test", ".invalid", ".localhost")

FORBIDDEN_SUFFIXES = frozenset({".pem", ".key", ".p12", ".pfx", ".jks",
                                ".keystore", ".ppk", ".kdbx"})
FORBIDDEN_NAMES = frozenset({"id_rsa", "id_dsa", "id_ecdsa", "id_ed25519",
                             ".netrc", "_netrc", ".pgpass"})
FORBIDDEN_DIRS = frozenset({"secrets", "credentials"})
ALLOWED_ENV_NAMES = frozenset({".env.example"})

# Key names whose literal values are credentials. Matched case-insensitively
# as the final segment of an identifier (so `db_password` matches but
# `password_hint` does not).
CRED_KEY = (
    r"(?:password|passwd|passphrase|pwd|secret|secret[_-]?key|client[_-]?secret"
    r"|api[_-]?secret|app[_-]?secret|api[_-]?key|apikey|app[_-]?key|access[_-]?key"
    r"|private[_-]?key|access[_-]?token|auth[_-]?token|refresh[_-]?token"
    r"|request[_-]?token|session[_-]?token|bearer[_-]?token|id[_-]?token"
    r"|consumer[_-]?(?:key|secret)|totp(?:[_-]?(?:secret|seed|key))?|m?pin)"
)
ASSIGN = r"[\"']?\s*(?::=|=|:)\s*"
KEY_START = r"(?<![A-Za-z0-9])"

QUOTED_CRED_RE = re.compile(
    KEY_START + CRED_KEY + ASSIGN + r"(?P<q>[\"'])(?P<val>[^\"'\r\n]*)(?P=q)",
    re.IGNORECASE)
UNQUOTED_CRED_RE = re.compile(
    KEY_START + CRED_KEY + ASSIGN + r"(?P<val>[^\s\"'`#;,()\[\]{}]+)",
    re.IGNORECASE)
ACCOUNT_RE = re.compile(
    KEY_START + r"(?:account|acct|client)[_-]?(?:id|no|num|number|code)?"
    + ASSIGN + r"[\"']?(?P<val>[A-Za-z]{0,4}[0-9]{6,})(?![A-Za-z0-9])",
    re.IGNORECASE)

PLACEHOLDER_RE = re.compile(
    r"^(?:[<${%*]|x{3,}$|\.{3}$|(?:redacted|placeholder|none|null|nil|true|false"
    r"|tbd|todo|dummy|example|required|optional|string|str|int)$)",
    re.IGNORECASE)

# Candidate high-entropy values: quoted strings or assignment right-hand sides.
ENTROPY_QUOTED_RE = re.compile(r"[\"']([A-Za-z0-9+/_=\-]{32,})[\"']")
ENTROPY_ASSIGN_RE = re.compile(r"[:=]\s*([A-Za-z0-9+/_=\-]{32,})(?![A-Za-z0-9+/_=\-])")
ENTROPY_MIN_BITS = 4.2
HEX_RE = re.compile(r"^[0-9a-fA-F]+$")

URL_RE = re.compile(r"\b(?:https?|wss?|ftp)://(?P<host>\[[^\]]*\]|[^\s/:?#\"'<>`)]+)",
                    re.IGNORECASE)


@dataclass(frozen=True)
class Finding:
    path: str
    line: int
    column: int
    rule: str

    def render(self) -> str:
        return f"{self.path}:{self.line}:{self.column}: {self.rule} ({RULE_TEXT[self.rule]})"


RULE_TEXT: dict[str, str] = {}


def shannon_bits(value: str) -> float:
    counts: dict[str, int] = {}
    for ch in value:
        counts[ch] = counts.get(ch, 0) + 1
    total = len(value)
    return -sum(c / total * math.log2(c / total) for c in counts.values())


def looks_high_entropy(value: str) -> bool:
    core = value.rstrip("=")
    if len(core) < 32 or HEX_RE.match(core):
        return False  # Hex is used for digests and commit ids.
    if "/" in core and re.search(r"[-_.]", core):
        return False  # Path-like; base64 and base64url do not mix these.
    if not (re.search(r"[a-z]", core) and re.search(r"[A-Z]", core)
            and re.search(r"[0-9]", core)):
        return False
    return shannon_bits(core) >= ENTROPY_MIN_BITS


def is_placeholder(value: str) -> bool:
    return len(value) < 4 or bool(PLACEHOLDER_RE.match(value))


def path_parts(path: str) -> tuple[str, ...]:
    return PurePosixPath(path).parts


def is_skipped(path: str) -> bool:
    parts = path_parts(path)
    return bool(parts) and parts[0] in SKIPPED_TOP_DIRS


def is_config(path: str) -> bool:
    p = PurePosixPath(path)
    return p.suffix.lower() in CONFIG_SUFFIXES or p.name.lower().startswith(".env")


def is_fixture(path: str) -> bool:
    return any(part.lower() in FIXTURE_SEGMENTS for part in path_parts(path)[:-1])


def host_is_reserved(host: str) -> bool:
    host = host.lower().rsplit("@", 1)[-1]
    return host in RESERVED_HOSTS or host.endswith(RESERVED_HOST_SUFFIXES)


# Each rule: (id, description, pattern, applies(path), accept(match)).
Accept = Callable[[re.Match[str]], bool]
RULES: list[tuple[str, str, re.Pattern[str], Callable[[str], bool], Accept]] = []


def rule(rule_id: str, text: str, pattern: re.Pattern[str] | str,
         applies: Callable[[str], bool] = lambda _p: True,
         accept: Accept = lambda _m: True) -> None:
    compiled = re.compile(pattern) if isinstance(pattern, str) else pattern
    RULES.append((rule_id, text, compiled, applies, accept))
    RULE_TEXT[rule_id] = text


rule("private-key", "private key block",
     r"-----BEGIN [A-Z0-9 ]*PRIVATE KEY(?: BLOCK)?-----")
rule("aws-access-key-id", "AWS access key id",
     r"(?<![A-Z0-9])(?:AKIA|ASIA|ABIA|ACCA)[0-9A-Z]{16}(?![A-Z0-9])")
rule("aws-secret-access-key", "AWS secret access key assignment",
     re.compile(r"aws_?secret_?access_?key[\"']?\s*[:=]\s*[\"']?[A-Za-z0-9/+=]{40}",
                re.IGNORECASE))
rule("github-token", "GitHub token",
     r"\b(?:gh[pousr]_[A-Za-z0-9]{36,}|github_pat_[A-Za-z0-9_]{22,})")
rule("slack-token", "Slack token", r"\bxox[abposr]-[A-Za-z0-9-]{10,}")
rule("slack-webhook", "Slack webhook URL",
     r"https://hooks\.slack\.com/services/T[A-Za-z0-9]+/B[A-Za-z0-9]+/[A-Za-z0-9]+")
rule("google-api-key", "Google API key", r"\bAIza[0-9A-Za-z_-]{35}")
rule("provider-secret-key", "provider secret key (sk-/sk_live_ style)",
     r"\b(?:(?:sk|rk|pk)_(?:live|test)_[A-Za-z0-9]{16,}|sk-[A-Za-z0-9_-]{20,})")
rule("jwt", "JSON web token (common broker session token format)",
     r"\beyJ[A-Za-z0-9_-]{10,}\.eyJ[A-Za-z0-9_-]{10,}\.[A-Za-z0-9_-]{10,}")
rule("bearer-token", "bearer token",
     re.compile(r"\bbearer\s+[A-Za-z0-9._~+/-]{20,}=*", re.IGNORECASE))
rule("url-credentials", "credentials embedded in URL",
     r"\b[a-z][a-z0-9+.-]*://[^\s/:@\"'<>]+:[^\s/@\"'<>]+@[^\s/\"'<>]+")
rule("credential-assignment", "password/secret/token/key/PIN assigned a literal",
     QUOTED_CRED_RE, accept=lambda m: not is_placeholder(m.group("val")))
rule("credential-assignment-unquoted",
     "password/secret/token/key/PIN assigned a literal in config or script",
     UNQUOTED_CRED_RE, applies=is_config,
     accept=lambda m: not is_placeholder(m.group("val")))
rule("account-identifier", "account identifier assigned a literal", ACCOUNT_RE)
rule("high-entropy-quoted", "high-entropy quoted literal", ENTROPY_QUOTED_RE,
     accept=lambda m: looks_high_entropy(m.group(1)))
rule("high-entropy-assignment", "high-entropy assigned value", ENTROPY_ASSIGN_RE,
     accept=lambda m: looks_high_entropy(m.group(1)))
rule("fixture-external-url", "non-reserved URL in test fixture (broker URLs forbidden)",
     URL_RE, applies=is_fixture, accept=lambda m: not host_is_reserved(m.group("host")))
RULE_TEXT["forbidden-filename"] = "key, certificate, credential, or env file present"


def filename_finding(path: str) -> Finding | None:
    p = PurePosixPath(path)
    name = p.name.lower()
    env_file = (name == ".env" or name.startswith(".env.")) and name not in ALLOWED_ENV_NAMES
    if (env_file or p.suffix.lower() in FORBIDDEN_SUFFIXES or name in FORBIDDEN_NAMES
            or any(part.lower() in FORBIDDEN_DIRS for part in p.parts[:-1])):
        return Finding(path, 0, 0, "forbidden-filename")
    return None


def scan_text(path: str, text: str) -> list[Finding]:
    findings: list[Finding] = []
    seen: set[tuple[int, str]] = set()
    for line_no, line in enumerate(text.splitlines(), start=1):
        for rule_id, _text, pattern, applies, accept in RULES:
            if not applies(path):
                continue
            for match in pattern.finditer(line):
                if accept(match) and (line_no, rule_id) not in seen:
                    seen.add((line_no, rule_id))
                    findings.append(Finding(path, line_no, match.start() + 1, rule_id))
    return findings


def list_files(root: Path) -> list[str]:
    """Tracked plus untracked, non-ignored files (respects .gitignore)."""
    result = subprocess.run(
        ["git", "-C", str(root), "ls-files", "-z", "--cached", "--others",
         "--exclude-standard"],
        capture_output=True, check=False)
    if result.returncode != 0:
        raise RuntimeError("git ls-files failed: "
                           + result.stderr.decode("utf-8", "replace").strip())
    names = {raw.decode("utf-8") for raw in result.stdout.split(b"\0") if raw}
    return sorted(n for n in names if not is_skipped(n))


def scan_repository(root: Path) -> tuple[list[Finding], int, int]:
    """Returns (findings, files scanned, binary files skipped)."""
    findings: list[Finding] = []
    scanned = binary = 0
    for rel in list_files(root):
        full = root / rel
        if not full.is_file():
            continue  # Tracked but deleted in the worktree.
        name_hit = filename_finding(rel)
        if name_hit:
            findings.append(name_hit)
        data = full.read_bytes()
        if b"\0" in data[:8192]:
            binary += 1
            continue
        scanned += 1
        findings.extend(scan_text(rel, data.decode("utf-8", "replace")))
    return findings, scanned, binary


def run_check(root: Path) -> int:
    try:
        findings, scanned, binary = scan_repository(root)
    except (RuntimeError, OSError) as exc:
        print(f"scan_secrets: ERROR - {exc}")
        return 2
    for finding in findings:
        print(f"SECRET: {finding.render()}")
    print(f"scan_secrets: {scanned} text files scanned, {binary} binary skipped, "
          f"{len(findings)} finding(s)")
    if findings:
        print("scan_secrets: FAIL")
        return 1
    print("scan_secrets: PASS")
    return 0


def _j(*parts: str) -> str:
    """Joins fragments so this file never contains a complete synthetic secret."""
    return "".join(parts)


def _synthetic_b64(seed: str, length: int) -> str:
    raw = base64.b64encode(hashlib.sha256(seed.encode()).digest() * 2).decode()
    return raw[:length]


def _self_test_cases() -> tuple[list[tuple[str, str, str]], list[tuple[str, str]]]:
    """Returns (positive (path, text, expected rule), negative (path, text))."""
    b64_40 = _synthetic_b64("tplat-005-aws", 40)
    entropy = _synthetic_b64("tplat-005-entropy", 44)
    digest = hashlib.sha256(b"synthetic fixture").hexdigest()
    positive = [
        ("config/k.txt", _j("-----BEGIN ", "RSA PRIVATE KEY-----"), "private-key"),
        ("config/k.txt", _j("-----BEGIN ", "OPENSSH PRIVATE KEY-----"), "private-key"),
        ("config/k.txt", _j("-----BEGIN ", "PRIVATE KEY-----"), "private-key"),
        ("src/a.cpp", _j('auto id = "', "AKIA", "SYNTHETIC0TEST12", '";'),
         "aws-access-key-id"),
        ("config/a.ini", _j("aws_secret_", "access_key = ", b64_40),
         "aws-secret-access-key"),
        ("src/a.py", _j('t = "', "ghp_", "A1b2" * 9, '"'), "github-token"),
        ("src/a.py", _j('t = "', "github_", "pat_", "11AAAA" * 5, '"'), "github-token"),
        ("src/a.py", _j('t = "', "xox", "b-", "123456789012-abcdefghijkl", '"'),
         "slack-token"),
        ("docs/n.md", _j("https://hooks.", "slack.com/services/", "T0SYNTH/B0SYNTH/",
                         "abcdefSYNTH"), "slack-webhook"),
        ("src/a.js", _j('k = "', "AIza", "Sy", "0123456789abcdefghij", "ABCDEFGHIJ_-x", '"'),
         "google-api-key"),
        ("src/a.js", _j('k = "', "sk_", "live_", "0123456789abcdefSYNT", '"'),
         "provider-secret-key"),
        ("src/a.js", _j('k = "', "sk-", "proj0123456789abcdefSYNTH", '"'),
         "provider-secret-key"),
        ("tests/fixtures/s.json",
         _j('{"session": "', "eyJ", "hbGciOiJIUzI1NiJ9", ".", "eyJ",
            "zdWIiOiJzeW50aGV0aWMifQ", ".", "c2lnbmF0dXJlLXN5bnRoZXRpYw", '"}'), "jwt"),
        ("src/a.cpp", _j('"Authorization: ', "Bearer ", "q1W2e3R4t5Y6u7I8o9P0asdf", '"'),
         "bearer-token"),
        ("src/a.cpp", _j('const char* pass', 'word = "', "hunter2hunter2", '";'),
         "credential-assignment"),
        ("tests/fixtures/c.json", _j('{"api', '_key": "', "synthetic-value-123", '"}'),
         "credential-assignment"),
        ("config/app.ini", _j("access", "_token = ", "abc123def456"),
         "credential-assignment-unquoted"),
        ("config/app.yaml", _j("broker_api", "_secret: ", "s3cr3tSynth"),
         "credential-assignment-unquoted"),
        ("config/app.yaml", _j("totp", "_secret: \"", "JBSWY3DPEHPK3PXP", '"'),
         "credential-assignment"),
        ("tests/fixtures/o.json", _j('{"m', 'pin": ', "123456", "}"),
         "credential-assignment-unquoted"),
        ("tests/fixtures/o.json", _j('{"account', '_id": "', "1100123456", '"}'),
         "account-identifier"),
        ("src/a.cpp", _j('client', '_code = "', "AB123456", '";'), "account-identifier"),
        ("src/a.cpp", _j('blob = "', entropy, '";'), "high-entropy-quoted"),
        ("config/app.ini", _j("signature = ", entropy), "high-entropy-assignment"),
        ("src/db.cpp", _j('"postgres://', "svc:pw1234@", 'db.internal/x"'),
         "url-credentials"),
        ("tests/fixtures/md.json", _j('{"source": "https://', 'feed.broker-synthetic.net/ws"}'),
         "fixture-external-url"),
        ("tests/testdata/md.csv", _j("wss://", "stream.synthetic-exchange.co.in/feed"),
         "fixture-external-url"),
    ]
    negative = [
        ("src/a.cpp", "std::string password_hint = get_hint();"),
        ("src/a.cpp", "if (password.empty()) { return false; }"),
        ("src/a.cpp", "const auto token = read_token_from_env();"),
        ("src/a.py", "password = os.environ['DB_PASSWORD']"),
        ("config/app.yaml", _j("pass", 'word: "<TBD>"')),
        ("config/app.yaml", _j("api", '_key: "${API_KEY}"')),
        ("config/app.ini", _j("sec", 'ret = "***"')),
        ("config/app.ini", _j("access", '_token = ""')),
        ("config/app.ini", _j("pass", "word=${DB_PASSWORD}")),
        ("config/app.yaml", _j("sec", "ret: false")),
        (".env.example", _j("API", "_KEY=<your-key-here>")),
        ("tests/fixtures/SHA256SUMS", f"{digest}  md.json"),
        ("docs/n.md", "HEAD ea75f19d1ffb543aea0cf9b3dc57ddedc6d85a47"),
        ("docs/n.md", "Test fixtures must never contain live account numbers, passwords, "
                      "API tokens, secret keys, or broker URLs."),
        ("docs/n.md", "Never commit private keys; bearer tokens expire."),
        ("tests/fixtures/a.json", '{"source": "https://example.com/feed"}'),
        ("tests/fixtures/a.json", '{"ws": "ws://localhost:8080/x", "h": "http://md.test/"}'),
        ("src/a.cpp", '// see https://en.cppreference.com/w/cpp/header'),
        ("src/a.cpp", 'auto s = "check_dependency_direction_self_test_TPLAT004_ok";'),
        ("src/a.py", 'p = "docs/agent-handoffs/TPLAT-BR-003-handoff-claude-2026-09-30"'),
        ("scripts/a.ps1", "$Preset = 'windows-msvc-debug'"),
        ("src/a.cpp", "int mpin_attempts = 3; int spinner = 0;"),
        ("src/a.cpp", 'static_assert(v == 202002L, "C++20 is the ratified baseline");'),
    ]
    return positive, negative


def _self_test_git() -> list[str]:
    """Checks list_files() respects .gitignore and skips build/ and out/."""
    failures: list[str] = []
    secret_line = _j("pass", 'word = "', "synthetic-value-9", '"\n')
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        init = subprocess.run(["git", "-c", "init.defaultBranch=main", "init", "-q", tmp],
                              capture_output=True, check=False)
        if init.returncode != 0:
            return ["git init failed in temporary directory"]
        (root / ".gitignore").write_text("ignored.txt\n", encoding="utf-8", newline="\n")
        (root / "clean.txt").write_text("nothing here\n", encoding="utf-8", newline="\n")
        (root / "ignored.txt").write_text(secret_line, encoding="utf-8", newline="\n")
        for top in ("build", "out"):
            (root / top).mkdir()
            (root / top / "x.txt").write_text(secret_line, encoding="utf-8", newline="\n")
        files = list_files(root)
        if files != [".gitignore", "clean.txt"]:
            failures.append(f"list_files returned {files}")
        findings, _, _ = scan_repository(root)
        if findings:
            failures.append(f"ignored/skipped files produced findings: {findings}")
        (root / "new.txt").write_text(secret_line, encoding="utf-8", newline="\n")
        findings, _, _ = scan_repository(root)
        if [f.rule for f in findings] != ["credential-assignment"]:
            failures.append(f"untracked non-ignored secret not caught: {findings}")
        (root / "server.pem").write_text("synthetic\n", encoding="utf-8", newline="\n")
        (root / ".gitignore").write_text("", encoding="utf-8", newline="\n")
        findings, _, _ = scan_repository(root)
        if "forbidden-filename" not in {f.rule for f in findings}:
            failures.append("non-ignored .pem file not reported")
    return failures


def run_self_test() -> int:
    positive, negative = _self_test_cases()
    failures: list[str] = []
    for path, text, expected in positive:
        rules = {f.rule for f in scan_text(path, text)}
        if expected not in rules:
            failures.append(f"missed {expected} in {path} (got {sorted(rules)})")
    for path, text in negative:
        rules = sorted({f.rule for f in scan_text(path, text)})
        if rules:
            failures.append(f"false positive {rules} in {path}")
    # Fixture URL rule applies only inside fixture paths.
    outside = _j('{"source": "https://', 'feed.broker-synthetic.net/ws"}')
    if scan_text("src/config_loader.cpp", outside):
        failures.append("fixture-external-url fired outside a fixture path")
    for name in ("config/.env", ".env.local", "keys/server.pem", "a/b.key", "id_rsa",
                 "secrets/readme.txt", "credentials/x.json", "c.p12"):
        if filename_finding(name) is None:
            failures.append(f"forbidden filename not reported: {name}")
    for name in (".env.example", "src/key_types.hpp", "docs/keys.md", "keyboard.pem.md"):
        if filename_finding(name) is not None:
            failures.append(f"allowed filename reported: {name}")
    for name, skipped in (("build/debug/a.txt", True), ("out/x", True), (".git/config", True),
                          ("src/build/x.cpp", False), ("scripts/out.py", False)):
        if is_skipped(name) != skipped:
            failures.append(f"is_skipped({name!r}) != {skipped}")
    failures.extend(_self_test_git())

    for failure in failures:
        print(f"SELF-TEST FAIL: {failure}")
    if failures:
        print(f"scan_secrets self-test: FAIL ({len(failures)} failure(s))")
        return 1
    print(f"scan_secrets self-test: PASS ({len(positive)} detections, "
          f"{len(negative)} benign cases, filename, path, and git checks)")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check", action="store_true", help="scan the repository worktree")
    mode.add_argument("--self-test", action="store_true", help="run built-in synthetic cases")
    parser.add_argument("--root", type=Path, default=REPO_ROOT, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    if args.self_test:
        return run_self_test()
    return run_check(args.root.resolve())


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
