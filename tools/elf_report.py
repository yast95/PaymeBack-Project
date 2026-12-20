"""Report ELF facts for the native libraries under extracted/arm64.

Usage: python tools/elf_report.py [--root <project-root>]
Writes analysis/elf_report.json. Reads only; never executes the binaries.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
from pathlib import Path

MACHINES = {0x3E: "x86-64", 0xB7: "aarch64", 0x28: "arm", 0xF3: "riscv"}
KEYWORDS = [
    b"Vulkan", b"vulkan", b"libvulkan", b"GLESv2", b"GLESv3", b"EGL", b"glDraw",
    b"AAudio", b"SLAndroidSimpleBufferQueue", b"OpenSLES", b"JNI_OnLoad",
    b"ANativeActivity", b"android_log", b"__android_log_print", b"AAssetManager",
    b"x86_64", b"aarch64", b"Windows", b"WIN32", b"SDL_", b"GLFW", b"d3d11",
    b"d3d12", b"Direct3D", b"UnityPlayer", b"il2cpp", b"mono", b"Unreal",
    b"cocos", b"PGL", b"pglarmor", b"coherence", b"Photon", b"Google Play",
    b"licensing", b"LVL", b"obb", b"OBB", b"Data/", b"assets/", b"/proc/self",
]
JNI_PREFIXES = (b"Java_", b"JNI_OnLoad", b"JNI_OnUnload")


def u16(b: bytes, o: int) -> int:
    return struct.unpack_from("<H", b, o)[0]


def u32(b: bytes, o: int) -> int:
    return struct.unpack_from("<I", b, o)[0]


def u64(b: bytes, o: int) -> int:
    return struct.unpack_from("<Q", b, o)[0]


def cstr(data: bytes, off: int) -> bytes:
    end = data.find(b"\x00", off)
    if end < 0:
        end = len(data)
    return data[off:end]


def parse_elf(path: Path) -> dict:
    data = path.read_bytes()
    info: dict = {
        "file": path.name,
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
    }
    if data[:4] != b"\x7fELF" or data[4] != 2:
        info["error"] = "not ELF64"
        return info
    info["machine"] = MACHINES.get(u16(data, 0x12), hex(u16(data, 0x12)))
    info["type"] = {2: "ET_EXEC", 3: "ET_DYN"}.get(u16(data, 0x10), str(u16(data, 0x10)))
    shoff = u64(data, 0x28)
    shentsize = u16(data, 0x3A)
    shnum = u16(data, 0x3C)
    shstrndx = u16(data, 0x3E)
    sections = []
    for i in range(shnum):
        base = shoff + i * shentsize
        name_off = u32(data, base)
        sh_type = u32(data, base + 4)
        sh_offset = u64(data, base + 0x18)
        sh_size = u64(data, base + 0x20)
        sh_link = u32(data, base + 0x28)
        sh_entsize = u64(data, base + 0x38)
        sections.append({
            "name_off": name_off, "type": sh_type, "offset": sh_offset,
            "size": sh_size, "link": sh_link, "entsize": sh_entsize,
        })
    shstr = sections[shstrndx]
    shstr_data = data[shstr["offset"]:shstr["offset"] + shstr["size"]]
    for s in sections:
        s["name"] = cstr(shstr_data, s["name_off"]).decode("utf-8", "replace")

    needed, soname, exports, imports = [], "", [], []
    for s in sections:
        if s["type"] == 6:  # SHT_DYNAMIC
            strtab = sections[s["link"]]
            strs = data[strtab["offset"]:strtab["offset"] + strtab["size"]]
            off = s["offset"]
            end = off + s["size"]
            while off + 16 <= end:
                tag = struct.unpack_from("<q", data, off)[0]
                val = u64(data, off + 8)
                off += 16
                if tag == 0:
                    break
                if tag == 1:
                    needed.append(cstr(strs, val).decode("utf-8", "replace"))
                elif tag == 14:
                    soname = cstr(strs, val).decode("utf-8", "replace")
        if s["type"] in (11, 2):  # SHT_DYNSYM, SHT_SYMTAB
            strtab = sections[s["link"]]
            strs = data[strtab["offset"]:strtab["offset"] + strtab["size"]]
            entsize = s["entsize"] or 24
            for j in range(s["size"] // entsize):
                base = s["offset"] + j * entsize
                st_name = u32(data, base)
                st_info = data[base + 4]
                st_shndx = u16(data, base + 6)
                if st_name == 0:
                    continue
                name = cstr(strs, st_name)
                bind = st_info >> 4
                if s["type"] == 11 and st_shndx == 0:
                    imports.append(name.decode("utf-8", "replace"))
                elif s["type"] == 11 and bind in (1, 2):
                    exports.append(name)
                elif s["type"] == 2 and bind in (1, 2):
                    exports.append(name)
    uniq = []
    seen = set()
    for e in exports:
        if e not in seen:
            seen.add(e)
            uniq.append(e)
    info["soname"] = soname
    info["needed"] = sorted(set(needed))
    info["export_count"] = len(uniq)
    info["exports_sample"] = [e.decode("utf-8", "replace") for e in uniq[:200] if not e.startswith(JNI_PREFIXES)][:40]
    info["jni_exports"] = sorted(e.decode("utf-8", "replace") for e in uniq if e.startswith(JNI_PREFIXES))
    info["import_count"] = len(set(imports))

    blob = data
    hits = {}
    for kw in KEYWORDS:
        c = blob.count(kw)
        if c:
            hits[kw.decode("ascii", "replace")] = c
    info["string_hits"] = hits
    info["has_text_relocs"] = any(s["type"] == 4 for s in sections)
    return info


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    args = ap.parse_args()
    root = args.root.resolve()
    lib_dir = root / "extracted" / "arm64"
    report = {"libraries": [parse_elf(p) for p in sorted(lib_dir.rglob("*.so"))]}
    out = root / "analysis" / "elf_report.json"
    out.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    for lib in report["libraries"]:
        print(f'{lib["file"]}: machine={lib.get("machine")} needed={lib.get("needed")} '
              f'exports={lib.get("export_count")} jni={len(lib.get("jni_exports", []))}')
    print(f"wrote {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
