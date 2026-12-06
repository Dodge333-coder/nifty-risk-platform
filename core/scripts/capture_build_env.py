#!/usr/bin/env python3
"""Build environment manifest capture (TPLAT-004).

Writes build/environment_manifest.json describing the environment of a
configured build tree, per docs/architecture/build-and-reproducibility.md
section 2.4. Local paths, the user name, and the machine name are redacted.

Reads only local files and runs only local, read-only commands (the compiler
banner, ninja --version, cmake --version, git). Standard library only; no
network access.

Usage:
  python scripts/capture_build_env.py --build-dir build/debug --preset windows-msvc-debug
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import platform
import re
import subprocess
import sys
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
MANIFEST_SCHEMA = "tplat-build-env/1"

# Architecture id reported by CMake -> target triple. MSVC has no native triple;
# this is the conventional LLVM spelling, recorded as derived.
MSVC_TRIPLES = {
    "x64": "x86_64-pc-windows-msvc",
    "ARM64": "aarch64-pc-windows-msvc",
}


def run(cmd: list[str], cwd: Path | None = None) -> tuple[int, str, str]:
    try:
        proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return -1, "", str(exc)
    return proc.returncode, proc.stdout, proc.stderr


def first_line(text: str) -> str:
    for line in text.splitlines():
        if line.strip():
            return line.strip()
    return ""


def read_cmake_cache(build_dir: Path) -> dict[str, str]:
    cache: dict[str, str] = {}
    entry = re.compile(r"^([^#/][^:=]*):[A-Z]+=(.*)$")
    for line in (build_dir / "CMakeCache.txt").read_text(encoding="utf-8").splitlines():
        match = entry.match(line)
        if match:
            cache[match.group(1)] = match.group(2)
    return cache


def read_compiler_info(build_dir: Path) -> dict[str, str]:
    """Reads CMakeFiles/<cmake-version>/CMakeCXXCompiler.cmake."""
    info: dict[str, str] = {}
    files = sorted((build_dir / "CMakeFiles").glob("*/CMakeCXXCompiler.cmake"))
    if not files:
        return info
    pattern = re.compile(r'^set\((CMAKE_CXX_[A-Z_]+)\s+"([^"]*)"\)$')
    for line in files[-1].read_text(encoding="utf-8").splitlines():
        match = pattern.match(line.strip())
        if match:
            info[match.group(1)] = match.group(2)
    return info


def compile_commands(build_dir: Path) -> list[dict[str, str]]:
    path = build_dir / "compile_commands.json"
    if not path.is_file():
        return []
    entries = json.loads(path.read_text(encoding="utf-8"))
    result = [{"file": e.get("file", ""), "command": e.get("command", "")} for e in entries]
    return sorted(result, key=lambda e: e["file"])


def git_info() -> dict[str, Any]:
    _, branch, _ = run(["git", "branch", "--show-current"], cwd=REPO_ROOT)
    _, sha, _ = run(["git", "rev-parse", "HEAD"], cwd=REPO_ROOT)
    _, status, _ = run(["git", "status", "--porcelain"], cwd=REPO_ROOT)
    lines = sorted(line for line in status.splitlines() if line.strip())
    return {
        "branch": branch.strip(),
        "commit_sha": sha.strip(),
        "clean": not lines,
        "status_porcelain": lines,
    }


def redaction_rules() -> list[tuple[re.Pattern[str], str]]:
    """Longest prefixes first so the most specific placeholder wins."""
    prefixes: list[tuple[str, str]] = [(str(REPO_ROOT), "<SOURCE_DIR>")]
    for var in ("LOCALAPPDATA", "APPDATA", "TEMP", "TMP", "USERPROFILE", "HOME"):
        value = os.environ.get(var)
        if value and len(value) > 3:
            prefixes.append((value, f"<{var}>"))
    rules: list[tuple[re.Pattern[str], str]] = []
    for value, placeholder in sorted(prefixes, key=lambda p: len(p[0]), reverse=True):
        # Match both slash styles, case-insensitively (Windows paths).
        parts = re.split(r"[\\/]+", value.rstrip("\\/"))
        pattern = r"[\\/]+".join(re.escape(p) for p in parts)
        rules.append((re.compile(pattern, re.IGNORECASE), placeholder))
    # User and machine names only as whole path segments or whole values,
    # never as substrings (a user name may occur inside hex digests).
    for var, placeholder in (("USERNAME", "<USER>"), ("COMPUTERNAME", "<HOST>")):
        value = os.environ.get(var)
        if value:
            segment = r"(?<![^\\/\s\"'])" + re.escape(value) + r"(?![^\\/\s\"'])"
            rules.append((re.compile(segment, re.IGNORECASE), placeholder))
    return rules


def redact(value: Any, rules: list[tuple[re.Pattern[str], str]]) -> Any:
    if isinstance(value, str):
        for pattern, placeholder in rules:
            value = pattern.sub(placeholder, value)
        return value
    if isinstance(value, list):
        return [redact(v, rules) for v in value]
    if isinstance(value, dict):
        return {k: redact(v, rules) for k, v in value.items()}
    return value


def leaked_prefixes(text: str) -> list[str]:
    """Returns sensitive prefixes still present after redaction."""
    leaks = []
    for candidate in (str(REPO_ROOT), os.environ.get("USERPROFILE", "")):
        if not candidate:
            continue
        for form in (candidate, candidate.replace("\\", "/"), candidate.replace("\\", "\\\\")):
            if form.lower() in text.lower():
                leaks.append(candidate)
                break
    return leaks


def build_manifest(build_dir: Path, preset: str) -> dict[str, Any]:
    cache = read_cmake_cache(build_dir)
    compiler = read_compiler_info(build_dir)

    cxx = cache.get("CMAKE_CXX_COMPILER", "")
    # cl.exe prints its full version banner to stderr when run without inputs.
    _, cl_out, cl_err = run([cxx]) if cxx else (-1, "", "")
    cmake_exe = cache.get("CMAKE_COMMAND", "")
    _, cmake_out, _ = run([cmake_exe, "--version"]) if cmake_exe else (-1, "", "")
    make_exe = cache.get("CMAKE_MAKE_PROGRAM", "")
    _, make_out, _ = run([make_exe, "--version"]) if make_exe else (-1, "", "")

    arch_id = compiler.get("CMAKE_CXX_COMPILER_ARCHITECTURE_ID", "")
    build_type = cache.get("CMAKE_BUILD_TYPE", "")
    flags_suffix = build_type.upper()

    windows_build = ""
    if hasattr(sys, "getwindowsversion"):
        wv = sys.getwindowsversion()
        windows_build = f"{wv.major}.{wv.minor}.{wv.build}"

    return {
        "schema": MANIFEST_SCHEMA,
        "captured_at_utc": datetime.datetime.now(datetime.timezone.utc)
        .replace(microsecond=0)
        .isoformat(),
        "os": {
            "system": platform.system(),
            "release": platform.release(),
            "version": platform.version(),
            "kernel_build": windows_build,
            "host_architecture": platform.machine(),
        },
        "compiler": {
            "id": compiler.get("CMAKE_CXX_COMPILER_ID", ""),
            "version": compiler.get("CMAKE_CXX_COMPILER_VERSION", ""),
            "version_banner": first_line(cl_err) or first_line(cl_out),
            "path": cxx,
            "architecture_id": arch_id,
            "target_triple": MSVC_TRIPLES.get(arch_id, "unknown"),
            "target_triple_source": "derived from CMAKE_CXX_COMPILER_ARCHITECTURE_ID",
        },
        "cmake": {
            "path": cmake_exe,
            "version": first_line(cmake_out),
        },
        "build_tool": {
            "generator": cache.get("CMAKE_GENERATOR", ""),
            "path": make_exe,
            "version": first_line(make_out),
        },
        "preset": preset,
        "build_mode": build_type,
        "flags": {
            "cmake_cxx_flags": cache.get("CMAKE_CXX_FLAGS", ""),
            f"cmake_cxx_flags_{flags_suffix.lower()}": cache.get(
                f"CMAKE_CXX_FLAGS_{flags_suffix}", ""
            ),
            "cmake_exe_linker_flags": cache.get("CMAKE_EXE_LINKER_FLAGS", ""),
            f"cmake_exe_linker_flags_{flags_suffix.lower()}": cache.get(
                f"CMAKE_EXE_LINKER_FLAGS_{flags_suffix}", ""
            ),
            "compile_commands": compile_commands(build_dir),
        },
        "dependencies": {
            "third_party": [],
            "note": "No third-party dependencies; nothing acquired from a network.",
        },
        "git": git_info(),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--build-dir", type=Path, required=True, help="configured build tree")
    parser.add_argument("--preset", required=True, help="configure preset name")
    parser.add_argument(
        "--output",
        type=Path,
        default=REPO_ROOT / "build" / "environment_manifest.json",
        help="manifest path (default: build/environment_manifest.json)",
    )
    args = parser.parse_args()

    build_dir = args.build_dir.resolve()
    if not (build_dir / "CMakeCache.txt").is_file():
        print(f"error: not a configured build tree: {args.build_dir}", file=sys.stderr)
        return 2
    output = args.output.resolve()
    build_root = (REPO_ROOT / "build").resolve()
    if build_root not in output.parents:
        print("error: manifest must be written under build/", file=sys.stderr)
        return 2

    manifest = redact(build_manifest(build_dir, args.preset), redaction_rules())
    text = json.dumps(manifest, indent=2, sort_keys=True) + "\n"

    leaks = leaked_prefixes(text)
    if leaks:
        print("error: redaction incomplete; manifest not written", file=sys.stderr)
        return 1

    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    print(f"environment manifest: {output.relative_to(REPO_ROOT).as_posix()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
