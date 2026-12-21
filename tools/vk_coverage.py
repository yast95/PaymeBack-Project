#!/usr/bin/env python3
"""Report Vulkan bridge coverage against the imported symbol inventory.

Reads the `vk*` UND symbols from analysis/deps.txt and the handler table in
runtime/vk_bridge/vk_bridge.cpp, then prints which imported entry points are
translated and which are still missing.

Usage:
    python tools/vk_coverage.py            # summary + missing list
    python tools/vk_coverage.py --list     # also list implemented handlers
    python tools/vk_coverage.py --check    # exit 1 if the table is empty
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEPS = ROOT / "analysis" / "deps.txt"
BRIDGE = ROOT / "runtime" / "vk_bridge" / "vk_bridge.cpp"

# `UND vkCreateInstance` or `UND vkCreateInstance@VULKAN` in llvm-readelf output.
IMPORT_RE = re.compile(r"\bUND\s+(vk[A-Z]\w+)")
# `{"vkCreateInstance", h_vk_create_instance},` in the handler table.
# The second element must be a handler symbol: name-only string sets (such as
# void_returning()) start with `{` + newline too, and must not be counted.
HANDLER_RE = re.compile(r'\{\s*"(vk[A-Z]\w+)"\s*,\s*h_vk_\w+\s*\}')


def imported_vk_symbols(deps_path: Path) -> list[str]:
    if not deps_path.is_file():
        raise SystemExit(f"missing dependency inventory: {deps_path}")
    names: set[str] = set()
    for line in deps_path.read_text(encoding="utf-8", errors="replace").splitlines():
        match = IMPORT_RE.search(line)
        if match:
            names.add(match.group(1))
    return sorted(names)


def implemented_handlers(bridge_path: Path) -> list[str]:
    if not bridge_path.is_file():
        raise SystemExit(f"missing Vulkan bridge source: {bridge_path}")
    text = bridge_path.read_text(encoding="utf-8", errors="replace")
    return sorted(set(HANDLER_RE.findall(text)))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--list", action="store_true", help="list implemented handlers")
    parser.add_argument(
        "--check",
        action="store_true",
        help="exit non-zero when no handler is implemented",
    )
    args = parser.parse_args()

    imported = imported_vk_symbols(DEPS)
    implemented = implemented_handlers(BRIDGE)

    imported_set = set(imported)
    implemented_set = set(implemented)

    covered = sorted(imported_set & implemented_set)
    missing = sorted(imported_set - implemented_set)
    extra = sorted(implemented_set - imported_set)

    total = len(imported)
    pct = (100.0 * len(covered) / total) if total else 0.0

    print(f"imported vk* symbols : {total}")
    print(f"implemented handlers : {len(implemented)}")
    print(f"covered              : {len(covered)} ({pct:.1f}%)")
    print(f"missing              : {len(missing)}")
    if extra:
        print(f"handlers not imported: {len(extra)}")

    if args.list:
        print("\n-- implemented --")
        for name in implemented:
            print(f"  {name}")

    if missing:
        print("\n-- missing (imported, not translated) --")
        for name in missing:
            print(f"  {name}")

    if args.check and not implemented:
        print("\nerror: no Vulkan handler found in the bridge table", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
