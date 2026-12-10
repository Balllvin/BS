#!/usr/bin/env python3
"""Enforce BS Code repository structure invariants (Solsten/Crystal style).

Checks:
  1. Every .c and .h file under src/ is <= 500 lines.
  2. Zero Swift files anywhere in the repo.
  3. All required domain directories exist under src/.
"""

from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MAX_LINES = 500
REQUIRED_DIRS = ("core", "net", "agent", "tools", "tui", "cli")


def main() -> int:
    src = ROOT / "src"
    if not src.is_dir():
        print(f"FAIL: missing {src}")
        return 1

    errors: list[str] = []

    for d in REQUIRED_DIRS:
        if not (src / d).is_dir():
            errors.append(f"missing modular directory src/{d}")

    swift_files = [
        p.relative_to(ROOT)
        for p in ROOT.rglob("*.swift")
        if ".git" not in p.parts and "build" not in p.parts
    ]
    if swift_files:
        errors.append(f"forbidden Swift files found: {[str(p) for p in swift_files]}")

    c_headers = sorted(list(src.rglob("*.c")) + list(src.rglob("*.h")))
    if not c_headers:
        errors.append("no C/H files found under src/")

    for path in c_headers:
        lines = len(path.read_text(encoding="utf-8", errors="replace").splitlines())
        if lines > MAX_LINES:
            errors.append(f"{path.relative_to(ROOT)}: {lines} lines (max {MAX_LINES})")

    if errors:
        print("Structure check FAILED:")
        for e in errors:
            print(f"  - {e}")
        return 1

    print(f"Structure check OK ({len(c_headers)} source/header files, all <= {MAX_LINES} lines, 0 Swift files)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
