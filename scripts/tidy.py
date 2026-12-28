#!/usr/bin/env python3
"""Run clang-tidy in parallel across ysftp's own C++ sources (excluding third_party/)."""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
from pathlib import Path

SOURCE_DIRS = ("src",)
SOURCE_EXTS = {".cc", ".cpp"}

HOMEBREW_CANDIDATES = (
    "/opt/homebrew/opt/llvm/bin/clang-tidy",
    "/usr/local/opt/llvm/bin/clang-tidy",
)


def find_clang_tidy(requested: str) -> str | None:
    found = shutil.which(requested)
    if found:
        return found
    if requested == "clang-tidy":
        for candidate in HOMEBREW_CANDIDATES:
            if os.path.isfile(candidate) and os.access(candidate, os.X_OK):
                return candidate
    return None


def collect_files(repo_root: Path, include_tests: bool) -> list[Path]:
    dirs = list(SOURCE_DIRS)
    if include_tests:
        dirs.append("tests")
    files: list[Path] = []
    for rel_dir in dirs:
        base = repo_root / rel_dir
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if path.is_file() and path.suffix in SOURCE_EXTS:
                files.append(path)
    return files


def run_one(
    clang_tidy: str,
    build_dir: Path,
    repo_root: Path,
    file_path: Path,
    warnings_as_errors: bool,
    extra_args: list[str],
) -> tuple[Path, int, str]:
    cmd = [clang_tidy, "-p", str(build_dir), "--quiet"]
    if warnings_as_errors:
        cmd.append("--warnings-as-errors=*")
    for arg in extra_args:
        cmd.append(f"--extra-arg={arg}")
    cmd.append(str(file_path))

    proc = subprocess.run(
        cmd,
        cwd=repo_root,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    return file_path, proc.returncode, proc.stdout


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Run clang-tidy in parallel across ysftp sources (skipping third_party/)."
    )
    parser.add_argument(
        "--build-dir",
        default="build",
        help="CMake build directory containing compile_commands.json (default: build).",
    )
    parser.add_argument(
        "--clang-tidy",
        default="clang-tidy",
        help="Path or name of the clang-tidy executable (default: auto-detect).",
    )
    parser.add_argument(
        "--warnings-as-errors",
        action="store_true",
        help="Treat all clang-tidy warnings as errors (CI gate mode).",
    )
    parser.add_argument(
        "--include-tests",
        action="store_true",
        help="Also analyze unit test files under tests/ (requires tests in compile_commands.json).",
    )
    parser.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=os.cpu_count() or 4,
        help="Number of parallel clang-tidy workers.",
    )
    args = parser.parse_args()

    clang_tidy = find_clang_tidy(args.clang_tidy)
    if not clang_tidy:
        print(
            "error: 'clang-tidy' not found in PATH or Homebrew LLVM keg.\n"
            "  macOS: brew install llvm\n"
            "  Ubuntu/Debian: sudo apt install clang-tidy",
            file=sys.stderr,
        )
        return 1

    repo_root = Path(__file__).resolve().parent.parent
    build_dir = (repo_root / args.build_dir).resolve()
    compdb = build_dir / "compile_commands.json"
    if not compdb.is_file():
        print(
            f"error: '{compdb}' not found. Run 'cmake -S . -B {args.build_dir}' or 'make build' first.",
            file=sys.stderr,
        )
        return 1

    files = collect_files(repo_root, args.include_tests)
    if not files:
        print("No C++ source files found.")
        return 0

    extra_args: list[str] = []
    if sys.platform == "darwin":
        sdk = subprocess.run(
            ["xcrun", "--show-sdk-path"],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
        )
        if sdk.returncode == 0 and sdk.stdout.strip():
            extra_args.append(f"-isysroot{sdk.stdout.strip()}")

    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futures = [
            pool.submit(
                run_one,
                clang_tidy,
                build_dir,
                repo_root,
                f,
                args.warnings_as_errors,
                extra_args,
            )
            for f in files
        ]
        for fut in futures:
            path, rc, output = fut.result()
            rel = path.relative_to(repo_root)
            if output.strip():
                print(output, end="" if output.endswith("\n") else "\n")
            if rc != 0:
                print(f"clang-tidy failed on {rel} (exit {rc})", file=sys.stderr)
                failed += 1

    if failed > 0:
        print(
            f"clang-tidy found issues in {failed}/{len(files)} file(s).",
            file=sys.stderr,
        )
        return 1

    print(f"clang-tidy checked {len(files)} file(s) cleanly.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
