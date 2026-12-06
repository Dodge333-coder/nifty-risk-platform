#!/usr/bin/env python3
"""Repository hygiene check (TPLAT-005).

Checks, over tracked files plus untracked files that are not git-ignored
(build/, out/, and .git/ are always skipped):

  - text files use LF only (zero CR bytes), have no trailing spaces or tabs,
    and end with a newline;
  - C++ sources and headers conform to the tracked .clang-format
    (build-and-reproducibility.md section 5.3), via `clang-format --dry-run
    --Werror`. clang-format is taken from PATH, else from the Visual Studio
    2022 Build Tools LLVM directory; if neither exists the check fails;
  - .gitignore ignores build output, secret/credential files, and user CMake
    presets, and does not ignore files that must stay trackable. Only the
    repository's ignore rules count (global excludes are disabled).

Binary files (NUL byte in the first 8 KiB) are skipped. Standard library and
local tools only; no network.

Usage:
  python scripts/check_repo_hygiene.py
  python scripts/check_repo_hygiene.py --self-test
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path, PurePosixPath

REPO_ROOT = Path(__file__).resolve().parent.parent

SKIPPED_TOP_DIRS = frozenset({"build", "out", ".git"})
CPP_SUFFIXES = frozenset({".cpp", ".cc", ".cxx", ".hpp", ".hh", ".hxx", ".h", ".ipp", ".inl"})

VS_CLANG_FORMAT = (Path("Microsoft Visual Studio") / "2022" / "BuildTools" / "VC" / "Tools"
                   / "Llvm" / "x64" / "bin" / "clang-format.exe")

# Paths .gitignore must ignore: build artifacts, secrets, user presets.
MUST_IGNORE = (
    "build/debug/app.exe",
    "out/release/app.exe",
    "cmake-build-debug/app.exe",
    "CMakeCache.txt",
    "CMakeFiles/x.log",
    "compile_commands.json",
    "CMakeUserPresets.json",
    ".env",
    ".env.local",
    "secrets/broker.json",
    "credentials/token.txt",
    "config/server.key",
    "config/server.pem",
    "config/client.p12",
    "config/client.pfx",
    "logs/run.log",
    ".vs/settings.json",
)
# Paths .gitignore must not ignore.
MUST_TRACK = (
    ".env.example",
    ".clang-format",
    "CMakeLists.txt",
    "CMakePresets.json",
    "src/domain_contracts/CMakeLists.txt",
    "include/trading_platform/version.hpp",
    "tests/test_smoke.cpp",
    "scripts/check_repo_hygiene.py",
    "docs/PROJECT_BOARD.md",
)


def is_skipped(path: str) -> bool:
    parts = PurePosixPath(path).parts
    return bool(parts) and parts[0] in SKIPPED_TOP_DIRS


def list_files(root: Path) -> list[str]:
    """Tracked plus untracked, non-ignored files that exist in the worktree."""
    result = subprocess.run(
        ["git", "-C", str(root), "ls-files", "-z", "--cached", "--others",
         "--exclude-standard"],
        capture_output=True, check=False)
    if result.returncode != 0:
        raise RuntimeError("git ls-files failed: "
                           + result.stderr.decode("utf-8", "replace").strip())
    names = {raw.decode("utf-8") for raw in result.stdout.split(b"\0") if raw}
    return sorted(n for n in names if not is_skipped(n) and (root / n).is_file())


def text_problems(data: bytes) -> list[str]:
    """Returns problems for one file's bytes; empty for binary or clean files."""
    if b"\0" in data[:8192]:
        return []
    problems: list[str] = []
    crs = data.count(b"\r")
    if crs:
        problems.append(f"{crs} CR byte(s); LF line endings required")
    trailing = [n for n, line in enumerate(data.split(b"\n"), start=1)
                if line.rstrip(b"\r").endswith((b" ", b"\t"))]
    if trailing:
        shown = ", ".join(str(n) for n in trailing[:10])
        more = f" (+{len(trailing) - 10} more)" if len(trailing) > 10 else ""
        problems.append(f"trailing whitespace on line(s) {shown}{more}")
    if data and not data.endswith(b"\n"):
        problems.append("no newline at end of file")
    return problems


def check_text_files(root: Path, files: list[str]) -> tuple[list[str], int]:
    """Returns (failure lines, text files checked)."""
    failures: list[str] = []
    checked = 0
    for rel in files:
        data = (root / rel).read_bytes()
        if b"\0" in data[:8192]:
            continue
        checked += 1
        failures.extend(f"{rel}: {problem}" for problem in text_problems(data))
    return failures, checked


def find_clang_format() -> Path | None:
    on_path = shutil.which("clang-format")
    if on_path:
        return Path(on_path)
    program_files_x86 = os.environ.get("ProgramFiles(x86)")
    if program_files_x86:
        candidate = Path(program_files_x86) / VS_CLANG_FORMAT
        if candidate.is_file():
            return candidate
    return None


def check_format(root: Path, files: list[str], clang_format: Path | None) -> list[str]:
    cpp = [f for f in files if PurePosixPath(f).suffix.lower() in CPP_SUFFIXES]
    if not cpp:
        return []
    if not (root / ".clang-format").is_file():
        return [".clang-format: missing at repository root"]
    if clang_format is None:
        return ["clang-format: not found on PATH or in the VS 2022 Build Tools LLVM "
                "directory; formatting cannot be verified"]
    result = subprocess.run(
        [str(clang_format), "--style=file", "--dry-run", "--Werror", *cpp],
        cwd=root, capture_output=True, text=True, check=False)
    if result.returncode == 0:
        return []
    output = (result.stderr or result.stdout).strip().splitlines()
    unformatted = sorted({line.split(":", 1)[0] for line in output
                          if line.split(":", 1)[0] in cpp})
    failures = [f"{rel}: not formatted per .clang-format" for rel in unformatted]
    if not failures:
        failures.append(f"clang-format exited {result.returncode}: "
                        + " | ".join(output[:5]))
    return failures


def check_gitignore(root: Path) -> list[str]:
    if not (root / ".gitignore").is_file():
        return [".gitignore: missing"]
    # Bytes, not text mode: text mode on Windows would send CRLF-terminated paths.
    probe = ("\n".join(MUST_IGNORE + MUST_TRACK) + "\n").encode("utf-8")
    result = subprocess.run(
        ["git", "-C", str(root), "-c", "core.excludesFile=", "check-ignore",
         "--no-index", "--stdin"],
        input=probe, capture_output=True, check=False)
    if result.returncode not in (0, 1):
        return ["git check-ignore failed: "
                + result.stderr.decode("utf-8", "replace").strip()]
    ignored = set(result.stdout.decode("utf-8").splitlines())
    failures = [f".gitignore: does not ignore {p}" for p in MUST_IGNORE if p not in ignored]
    failures += [f".gitignore: must not ignore {p}" for p in MUST_TRACK if p in ignored]
    return failures


def run_check(root: Path) -> int:
    try:
        files = list_files(root)
    except RuntimeError as exc:
        print(f"check_repo_hygiene: ERROR - {exc}")
        return 2
    text_failures, text_checked = check_text_files(root, files)
    clang_format = find_clang_format()
    format_failures = check_format(root, files, clang_format)
    ignore_failures = check_gitignore(root)

    cpp_count = sum(1 for f in files if PurePosixPath(f).suffix.lower() in CPP_SUFFIXES)
    tool = str(clang_format) if clang_format else "not found"
    print(f"  line endings / whitespace / final newline: {text_checked} text files, "
          f"{len(text_failures)} problem(s)")
    print(f"  clang-format ({tool}): {cpp_count} C++ files, "
          f"{len(format_failures)} problem(s)")
    print(f"  .gitignore coverage: {len(MUST_IGNORE)} must-ignore, {len(MUST_TRACK)} "
          f"must-track probes, {len(ignore_failures)} problem(s)")
    failures = text_failures + format_failures + ignore_failures
    for failure in failures:
        print(f"HYGIENE: {failure}")
    if failures:
        print("check_repo_hygiene: FAIL")
        return 1
    print("check_repo_hygiene: PASS")
    return 0


def _git_init(path: Path) -> bool:
    result = subprocess.run(["git", "-c", "init.defaultBranch=main", "init", "-q", str(path)],
                            capture_output=True, check=False)
    return result.returncode == 0


def run_self_test() -> int:
    failures: list[str] = []

    text_cases = (
        (b"ok\n", 0),
        (b"", 0),
        (b"a\r\nb\r\n", 1),
        (b"a \nb\t\n", 1),
        (b"no newline", 1),
        (b"a\r\nb \nc", 3),
        (b"\0binary \r", 0),
    )
    for data, expected in text_cases:
        got = text_problems(data)
        if len(got) != expected:
            failures.append(f"text_problems({data!r}) gave {got}, expected {expected}")

    good_ignore = ("build/\nout/\ncmake-build-*/\nCMakeFiles/\nCMakeCache.txt\n"
                   "compile_commands.json\nCMakeUserPresets.json\n.env\n.env.*\n"
                   "!.env.example\nsecrets/\ncredentials/\n*.key\n*.pem\n*.p12\n*.pfx\n"
                   "logs/\n*.log\n.vs/\n")
    ignore_cases = (
        ("good", good_ignore, set()),
        ("no user presets", good_ignore.replace("CMakeUserPresets.json\n", ""),
         {".gitignore: does not ignore CMakeUserPresets.json"}),
        ("no key rule", good_ignore.replace("*.key\n", ""),
         {".gitignore: does not ignore config/server.key"}),
        ("example ignored", good_ignore.replace("!.env.example\n", ""),
         {".gitignore: must not ignore .env.example"}),
    )
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        if not _git_init(root):
            failures.append("git init failed in temporary directory")
        else:
            for label, content, expected in ignore_cases:
                (root / ".gitignore").write_text(content, encoding="utf-8", newline="\n")
                got = set(check_gitignore(root))
                if got != expected:
                    failures.append(f"gitignore case '{label}': got {sorted(got)}")

            # list_files skips build/ and ignored files.
            (root / ".gitignore").write_text("*.log\n", encoding="utf-8", newline="\n")
            (root / "a.txt").write_text("x\n", encoding="utf-8", newline="\n")
            (root / "run.log").write_text("x \r\n", encoding="utf-8", newline="\n")
            (root / "build").mkdir()
            (root / "build" / "b.txt").write_text("x \r\n", encoding="utf-8", newline="\n")
            if list_files(root) != [".gitignore", "a.txt"]:
                failures.append(f"list_files returned {list_files(root)}")

            clang_format = find_clang_format()
            if clang_format is None:
                failures.append("clang-format not found; formatting self-test cannot run")
            else:
                shutil.copyfile(REPO_ROOT / ".clang-format", root / ".clang-format")
                (root / "good.cpp").write_text(
                    "int add(int a, int b)\n{\n    const int sum = a + b;\n    return sum;\n}\n",
                    encoding="utf-8", newline="\n")
                (root / "bad.cpp").write_text(
                    "int  add(int a,int b){const int sum=a+b;\nreturn sum;}\n",
                    encoding="utf-8", newline="\n")
                got = check_format(root, ["good.cpp", "bad.cpp"], clang_format)
                if got != ["bad.cpp: not formatted per .clang-format"]:
                    failures.append(f"format check gave {got}")
                if check_format(root, ["good.cpp"], None) == []:
                    failures.append("missing clang-format did not fail closed")
                (root / ".clang-format").unlink()
                if check_format(root, ["good.cpp"], clang_format) == []:
                    failures.append("missing .clang-format did not fail")

    for failure in failures:
        print(f"SELF-TEST FAIL: {failure}")
    if failures:
        print(f"check_repo_hygiene self-test: FAIL ({len(failures)} failure(s))")
        return 1
    print(f"check_repo_hygiene self-test: PASS ({len(text_cases)} text cases, "
          f"{len(ignore_cases)} .gitignore cases, file listing, clang-format cases)")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--self-test", action="store_true", help="run built-in cases")
    parser.add_argument("--root", type=Path, default=REPO_ROOT, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    if args.self_test:
        return run_self_test()
    return run_check(args.root.resolve())


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
