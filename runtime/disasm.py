"""Tiny disassembly helper for the local runtime investigations.

Usage: python runtime/disasm.py <hex va> [count]
VA is relative to the ELF load base 0x40000000 (i.e. the runtime address).
"""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools" / "pylib"))

import capstone  # noqa: E402

BASE = 0x40000000


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    va = int(sys.argv[1], 16)
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 30
    before = int(sys.argv[3]) if len(sys.argv) > 3 else 0
    data = (ROOT / "extracted" / "arm64" / "lib" / "arm64-v8a" / "libpayback3.so").read_bytes()
    # For this ELF the first PT_LOAD maps file offset 0 at vaddr 0.
    off = va - BASE - before * 4
    code = data[off:off + (count + before) * 4]
    md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    md.detail = True
    for i, ins in enumerate(md.disasm(code, va - before * 4)):
        mark = ">>" if ins.address == va else "  "
        print(f"{mark} 0x{ins.address:08x}: {ins.mnemonic:<8} {ins.op_str}")
        if i + 1 >= count + before:
            break
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
