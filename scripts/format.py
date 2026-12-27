#!/usr/bin/env python3
"""Format or verify C/C++ sources under include/, src/, and tests/ using clang-format."""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
from pathlib import Path

SOURCE_DIRS = ("include", "src", "tests")
SOURCE_EXTS = {".h", ".hpp", ".c", ".cc", ".cpp"}


def collect_files(repo_root: Path) -> list[Path]:
    files: list[Path] = []
    for rel_dir in SOURCE_DIRS:
        base = repo_root / rel_dir
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if path.is_file() and path.suffix in SOURCE_EXTS:
                files.append(path)
    return files


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Format C/C++ source files in include/, src/, and tests/ with clang-format."
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Check formatting without modifying files (exits non-zero on violations).",
    )
    parser.add_argument(
        "--clang-format",
        default="clang-format",
        help="Path or name of the clang-format executable (default: clang-format).",
    )
    args = parser.parse_args()

    clang_format = shutil.which(args.clang_format)
    if not clang_format:
        print(f"error: '{args.clang_format}' not found in PATH", file=sys.stderr)
        return 1

    repo_root = Path(__file__).resolve().parent.parent
    files = collect_files(repo_root)
    if not files:
        print("No C/C++ source files found.")
        return 0

    cmd = [clang_format, "-style=file"]
    if args.check:
        cmd.extend(["--dry-run", "--Werror"])
    else:
        cmd.append("-i")
    cmd.extend(str(f) for f in files)

    result = subprocess.run(cmd, cwd=repo_root)
    if result.returncode != 0:
        if args.check:
            print(
                f"Format check failed ({len(files)} file(s) scanned). "
                "Run 'make format' to fix.",
                file=sys.stderr,
            )
        return result.returncode

    action = "Checked" if args.check else "Formatted"
    print(f"{action} {len(files)} file(s) successfully.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
