"""Userspace aarch64 runtime prototype for libpayback3.so on Windows.

No VM, no Android emulator: an aarch64 CPU core (Unicorn) runs the game's arm64
machine code directly in this process, with Python shims standing in for bionic
libc/libm/libdl/liblog/libandroid/libOpenSLES/libvulkan and for the Java
(JNI / GameActivity) host.

Usage:
    python runtime/a64runtime.py [--call JNI_OnLoad|initializeNativeCode|init_array]
"""
from __future__ import annotations

import argparse
import bisect
import heapq
import hashlib
import ctypes
import lzma
import math
import pickle
import os
import struct
import zlib
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# Prefer the locally patched LTCG Unicorn 2.1.4 build (Windows TCG fixes and
# ~10% faster code generation) over the bundled upstream DLL. Set
# LIBUNICORN_PATH explicitly (or PB_UNICORN_UPSTREAM=1) to override.
_local_uc = ROOT / "tools" / "unicorn_local" / "unicorn.dll"
if _local_uc.is_file() and not os.environ.get("LIBUNICORN_PATH") and \
        os.environ.get("PB_UNICORN_UPSTREAM", "0") not in ("1", "true", "yes"):
    os.environ["LIBUNICORN_PATH"] = str(_local_uc.parent)
sys.path.insert(0, str(ROOT / "tools" / "pylib"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from arm64_stubs import build_blob as _build_arm64_stubs  # noqa: E402

from unicorn import (  # noqa: E402
    Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_INVALID,
    UC_HOOK_MEM_WRITE, UC_HOOK_INTR, UC_HOOK_INSN_INVALID, UC_PROT_ALL, UC_MEM_READ_UNMAPPED,
    UC_MEM_WRITE_UNMAPPED, UC_MEM_FETCH_UNMAPPED, UC_MEM_FETCH_PROT,
    UC_MEM_READ_PROT, UC_MEM_WRITE_PROT, UcError,
)
from unicorn.arm64_const import (  # noqa: E402
    UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X3,
    UC_ARM64_REG_X4, UC_ARM64_REG_X5, UC_ARM64_REG_X6, UC_ARM64_REG_X7,
    UC_ARM64_REG_X8, UC_ARM64_REG_SP, UC_ARM64_REG_PC, UC_ARM64_REG_LR,
    UC_ARM64_REG_FP, UC_ARM64_REG_TPIDR_EL0, UC_ARM64_REG_D0,
    UC_ARM64_REG_NZCV, UC_ARM64_REG_Q0,
)

UC_X = [UC_ARM64_REG_X0 + i for i in range(29)] + [UC_ARM64_REG_LR]
UC_D = [UC_ARM64_REG_D0 + i for i in range(8)]

# --------------------------------------------------------------------------
# Memory layout
# --------------------------------------------------------------------------
STUB_BASE = 0x1000_0000
STUB_SIZE = 0x20_0000          # 131072 thunks x 16 bytes
NATIVE_BASE = 0x1100_0000      # hand-assembled aarch64 stubs for hot imports (not hooked)
NATIVE_SIZE = 0x1_0000
# Per-thread pthread specific-key tables (512 KiB each = 65536 u64 slots, 256 threads).
TLS_SPEC_BASE = 0x2050_0000
TLS_SPEC_STRIDE = 0x8_0000
TLS_SPEC_SIZE = 0x800_0000
YIELD_COUNTER_ADDR = NATIVE_BASE + 0x4000  # shared 32-bit cooperative yield counter
TLS_BASE = 0x2000_0000
TLS_SIZE = 0x40_0000             # 4 MB: thread pointer blocks (16 KB per thread, up to 255 threads)
FAKE_BASE = 0x3000_0000        # JVM / JNIEnv tables, tokens, data objects
FAKE_SIZE = 0x10_0000
IMAGE_BASE = 0x4000_0000
HEAP_BASE = 0x5000_0000
# Guest heap size. Default 4.5 GB: the full world load transiently allocates
# ~2.2 GB (cache12: 2165 MB peak at t=1411 s, back to 563 MB at t=1421 s) and
# cache11 died at the old 2.75 GB ceiling. Override with PB_HEAP_MB.
# The stack/sentinel regions are placed right after the heap so the heap can
# grow without overlapping them.
HEAP_SIZE = max(256, int(os.environ.get("PB_HEAP_MB", "4608") or "4608")) << 20
STACK_BASE = (HEAP_BASE + HEAP_SIZE + 0xFFF) & ~0xFFF
STACK_SIZE = 0x2000_0000        # 512 MB shared region, 2 MB per thread (up to 255 threads)
THREAD_STACK = 0x20_0000
SENTINEL = STACK_BASE + STACK_SIZE
MASK64 = 0xFFFFFFFFFFFFFFFF

RET_A64 = struct.pack("<I", 0xD65F03C0)
NOP_A64 = struct.pack("<I", 0xD503201F)

# Loader-manager (t16, entry 0x39b918) script: every non-helper `bl` call site in
# 0x39b918..0x39e66c as "call_site_rva:target_rva". Hooked by PB_LM_TRACE to log
# the loader's progress stage by stage (see NOTES section 19.24+).
_LM_CALLS = (
    "39b948:10cf50,39b964:2307c8,39b974:163a30,39b994:179100,39b9f0:18714c,39b9f4:2636c4,"
    "39bacc:30d3a4,39bbb0:2e57a4,39bbc4:2e57a4,39bcc4:2e57a4,39bce0:2e5a04,39bde0:2e57a4,"
    "39bdf0:2e5b40,39befc:2e57a4,39c01c:2e587c,39c118:3d2980,39c130:3d2980,39c148:3d2980,"
    "39c250:2e57a4,39c264:2e57a4,39c360:2e57a4,39c3c0:2e57a4,39c3d4:2e57a4,39c4d4:2e57a4,"
    "39c4e8:2e57a4,39c524:2e5c40,39c548:2e5a10,39c55c:2e57a4,39c64c:2e57a4,39c660:2e57a4,"
    "39c678:2e57a4,39c690:2e57a4,39c6a0:341f5c,39c790:2e57a4,39c7a4:2e57a4,39c7b8:2e57a4,"
    "39c7cc:2e57a4,39c7d0:341da4,39c8c8:2e57a4,39c8dc:349f3c,39c8e0:4c00a8,39c8e4:26c8d0,"
    "39c930:4cbe80,39c934:4e5dd4,39c938:50aa84,39c940:1cdcc0,39ca48:34aa40,39ca4c:441938,"
    "39cb78:16a448,39cb9c:17bcf0,39cbc8:17bcf0,39cbf4:17bcf0,39cc1c:17bcf0,39cc44:17bcf0,"
    "39cc5c:1881d8,39ccac:165668,39cce0:165668,39cd14:165668,39cd48:165668,39cd7c:165668,"
    "39cdb4:165668,39cde8:165668,39ce1c:165668,39ce50:165668,39ce84:165668,39ceb8:165668,"
    "39ceec:165668,39cf10:16a448,39cf28:16a448,39cf3c:16a448,39cf50:16a448,39cf68:16a448,"
    "39cf80:16a448,39cf8c:16530c,39cfa0:16530c,39cfb4:16530c,39cfc8:16530c,39cfdc:16530c,"
    "39cff0:16530c,39d01c:16a448,39d030:16a448,39d044:16a448,39d058:16a448,39d06c:16a448,"
    "39d0b4:165668,39d0f4:165668,39d130:165668,39d16c:165668,39d1a8:165668,39d1dc:165668,"
    "39d210:165668,39d248:165668,39d284:165668,39d2c4:165668,39d300:165668,39d340:165668,"
    "39d37c:165668,39d3b0:165668,39d3e4:165668,39d420:165668,39d444:1632a4,39d44c:1632bc,"
    "39d464:5b64f0,39d560:1632a4,39d568:1632bc,39d580:5b64f0,39d594:5b64f0,39d5a8:5b64f0,"
    "39d67c:1632a4,39d684:1632bc,39d6a0:5b64f0,39d6b4:5b64f0,39d768:1632a4,39d770:1632bc,"
    "39d78c:5b64f0,39d7a0:5b64f0,39d840:163908,39d84c:165f00,39d858:165f00,39d86c:165f00,"
    "39d878:165f00,39d88c:165f00,39d898:165f00,39d8ac:165f00,39d8c0:165f00,39d8cc:165f00,"
    "39d8d8:165f00,39d8e4:165f00,39d8f0:165f00,39d8fc:165f00,39d908:165f00,39d910:164228,"
    "39d91c:16a448,39d93c:16a448,39da20:16a448,39daac:16a448,39dac8:16a448,39db24:16a448,"
    "39db6c:16a448,39db8c:16a448,39dbf8:16a448,39dcd8:16a448,39dd90:16a448,39ddb0:16a448,"
    "39de00:17bcf0,39de54:17bcf0,39df70:17bcf0,39e07c:17bcf0,39e180:17bcf0,39e20c:12ea80,"
    "39e2e8:12ea80,39e358:1c3e44,39e35c:1d3584,39e360:4f8d50,39e364:37e3a8,39e36c:3a3134,"
    "39e370:187860,39e44c:36ace0,39e450:40f674,39e4d0:1eddb8,39e598:1eddb8,39e5c4:441e90,"
    "39e620:335ff0,39e624:439450,39e638:163a30"
)

# --------------------------------------------------------------------------
# Persistent init-table snapshot ("PBS4") — see NOTES section 19.30
# --------------------------------------------------------------------------
# Caches the CPU-side lookup tables written by the engine's one-time init
# thread (entry 0x50b494, job dispatcher 0x52ef94 -> worker return 0x39af9c)
# so later launches skip that phase (~13 min in emulation). The snapshot only
# holds guest image/BSS pages (never heap pages: heap blocks belong to the
# run that created them) plus the allocator metadata for diagnostics.
# Header (128 bytes, little endian):
#   0x00  4s  magic "PBS4"
#   0x04  I   format version (INIT_CACHE_FORMAT)
#   0x08  I   runtime ABI (INIT_CACHE_ABI)
#   0x0C  I   game version code (25 = 3.0.6)
#   0x10  I   nruns (contiguous page runs)
#   0x14  32s sha256(libpayback3.so)
#   0x34  32s game version name ("3.0.6", NUL padded)
#   0x54  Q   created unix time
#   0x5C  Q   compressed payload length
#   0x64  Q   uncompressed payload length
#   0x6C  I   crc32(compressed payload)
#   0x70  I   crc32(header bytes with this field zeroed)
#   0x74  I   reserved
#   0x78  Q   reserved
# Payload (zlib level 1): u32 slen + pickle(alloc state) + nruns * (u64 start,
# u64 len, len bytes).
INIT_CACHE_MAGIC = b"PBS4"
INIT_CACHE_FORMAT = 1
INIT_CACHE_ABI = 1
INIT_CACHE_GAME_VERSION_CODE = 25
INIT_CACHE_GAME_VERSION = "3.0.6"
INIT_CACHE_HEADER_FMT = "<4sIIII32s32sQQQIIIQ"
INIT_CACHE_HEADER_SIZE = struct.calcsize(INIT_CACHE_HEADER_FMT)
assert INIT_CACHE_HEADER_SIZE == 128
DEFAULT_INIT_CACHE = ROOT / ".runtime-data" / "init_snap.bin"
DEFAULT_GOD_CONFIG = ROOT / ".runtime-data" / "godmode.ini"


def pbs4_pack_header(nruns: int, lib_sha: bytes, created: int, comp_len: int,
                     raw_len: int, comp_crc: int) -> bytes:
    name = INIT_CACHE_GAME_VERSION.encode("ascii")[:31].ljust(32, b"\x00")
    body = struct.pack(INIT_CACHE_HEADER_FMT, INIT_CACHE_MAGIC, INIT_CACHE_FORMAT,
                       INIT_CACHE_ABI, INIT_CACHE_GAME_VERSION_CODE, nruns,
                       lib_sha[:32].ljust(32, b"\x00"), name, created, comp_len, raw_len,
                       comp_crc, 0, 0, 0)
    hcrc = zlib.crc32(body) & 0xFFFFFFFF
    return body[:0x70] + struct.pack("<I", hcrc) + body[0x74:]


def pbs4_parse_header(raw: bytes):
    """Validate the PBS4 header; returns (fields dict, None) or (None, reason)."""
    if len(raw) < INIT_CACHE_HEADER_SIZE:
        return None, "truncated header"
    (magic, fmt, abi, gver, nruns, sha, name, created, comp_len, raw_len, comp_crc,
     hcrc, r0, r1) = struct.unpack_from(INIT_CACHE_HEADER_FMT, raw, 0)
    if magic != INIT_CACHE_MAGIC:
        if magic == b"PBS3":
            return None, "legacy PBS3 format (no versioning) - regenerate"
        return None, f"bad magic {magic!r}"
    zeroed = raw[:0x70] + b"\x00\x00\x00\x00" + raw[0x74:INIT_CACHE_HEADER_SIZE]
    if (zlib.crc32(zeroed) & 0xFFFFFFFF) != hcrc:
        return None, "header crc mismatch"
    if fmt != INIT_CACHE_FORMAT:
        return None, f"format {fmt} != {INIT_CACHE_FORMAT}"
    if abi != INIT_CACHE_ABI:
        return None, f"runtime ABI {abi} != {INIT_CACHE_ABI}"
    if gver != INIT_CACHE_GAME_VERSION_CODE:
        return None, f"game version code {gver} != {INIT_CACHE_GAME_VERSION_CODE}"
    if name.split(b"\x00", 1)[0].decode("ascii", "replace") != INIT_CACHE_GAME_VERSION:
        return None, f"game version name mismatch {name!r}"
    return dict(nruns=nruns, lib_sha=sha, created=created, comp_len=comp_len,
                raw_len=raw_len, comp_crc=comp_crc), None


def page_down(x: int) -> int:
    return x & ~0xFFF


def page_up(x: int) -> int:
    return (x + 0xFFF) & ~0xFFF


class Elf:
    """Minimal ELF64 loader (AArch64, RELA, no versioning)."""

    def __init__(self, path: Path):
        self.path = path
        self.data = path.read_bytes()
        d = self.data
        if d[:4] != b"\x7fELF" or d[4] != 2:
            raise ValueError(f"{path} is not ELF64")
        self.phoff = struct.unpack_from("<Q", d, 0x20)[0]
        self.phentsize = struct.unpack_from("<H", d, 0x36)[0]
        self.phnum = struct.unpack_from("<H", d, 0x38)[0]
        self.shoff = struct.unpack_from("<Q", d, 0x28)[0]
        self.shentsize = struct.unpack_from("<H", d, 0x3A)[0]
        self.shnum = struct.unpack_from("<H", d, 0x3C)[0]
        self.shstrndx = struct.unpack_from("<H", d, 0x3E)[0]
        self.sections = []
        for i in range(self.shnum):
            b = self.shoff + i * self.shentsize
            self.sections.append(dict(
                name_off=struct.unpack_from("<I", d, b)[0],
                type=struct.unpack_from("<I", d, b + 4)[0],
                addr=struct.unpack_from("<Q", d, b + 0x10)[0],
                off=struct.unpack_from("<Q", d, b + 0x18)[0],
                size=struct.unpack_from("<Q", d, b + 0x20)[0],
                link=struct.unpack_from("<I", d, b + 0x28)[0],
                entsize=struct.unpack_from("<Q", d, b + 0x38)[0],
            ))
        shstr = self.sections[self.shstrndx]
        sd = d[shstr["off"]:shstr["off"] + shstr["size"]]
        for s in self.sections:
            e = sd.find(b"\x00", s["name_off"])
            s["name"] = sd[s["name_off"]:e].decode()

        self.dynamic = {}
        dyn = next(s for s in self.sections if s["type"] == 6)
        dstr = self.sections[dyn["link"]]
        ds = d[dstr["off"]:dstr["off"] + dstr["size"]]
        off, end = dyn["off"], dyn["off"] + dyn["size"]
        while off + 16 <= end:
            tag, val = struct.unpack_from("<qQ", d, off)
            off += 16
            if tag == 0:
                break
            self.dynamic.setdefault(tag, []).append(val)
        self.dynstr = ds
        self.needed = [self._cstr(ds, v).decode() for v in self.dynamic.get(1, [])]

        sym = next(s for s in self.sections if s["type"] == 11)
        strs = d[self.sections[sym["link"]]["off"]:][:self.sections[sym["link"]]["size"]]
        self.symbols = []   # (name, type, shndx, value, size)
        self.export = {}    # name -> (value, type)
        self.undef = {}     # name -> type
        for i in range(sym["size"] // 24):
            b = sym["off"] + i * 24
            st_name = struct.unpack_from("<I", d, b)[0]
            st_info = d[b + 4]
            st_shndx = struct.unpack_from("<H", d, b + 6)[0]
            st_value = struct.unpack_from("<Q", d, b + 8)[0]
            st_size = struct.unpack_from("<Q", d, b + 16)[0]
            if st_name == 0:
                # Keep index alignment with the symbol table (entry 0 is the
                # null symbol; RELA r_info symbol indices refer to it).
                self.symbols.append(("", 0, 0, 0, 0))
                continue
            e = strs.find(b"\x00", st_name)
            name = strs[st_name:e].decode("utf-8", "replace")
            typ = st_info & 0xF
            bind = st_info >> 4
            self.symbols.append((name, typ, st_shndx, st_value, st_size))
            if st_shndx != 0:
                if bind in (1, 2):
                    self.export.setdefault(name, (st_value, typ))
            else:
                self.undef.setdefault(name, typ)

        self.rela = []      # (offset, type, symidx, addend)
        for tag, sz_tag, ent in ((7, 8, 9), (23, 2, None)):
            if tag in self.dynamic and sz_tag in self.dynamic:
                off = self.dynamic[tag][0]
                sz = self.dynamic[sz_tag][0]
                entsz = self.dynamic.get(ent, [24])[0] if ent else 24
                for i in range(sz // entsz):
                    r_off, r_info, r_add = struct.unpack_from("<QQq", d, off + i * entsz)
                    self.rela.append((r_off, r_info & 0xFFFFFFFF, r_info >> 32, r_add))

        # Android packed relative relocations: DT_ANDROID_RELR (0x6fffe000),
        # DT_ANDROID_RELRSZ (0x6fffe001), DT_ANDROID_RELRENT (0x6fffe003).
        self.relr: list[int] = []
        if 0x6FFFE000 in self.dynamic and 0x6FFFE001 in self.dynamic:
            relr_va = self.dynamic[0x6FFFE000][0]
            relr_sz = self.dynamic[0x6FFFE001][0]
            relr_off = self._va_to_off(relr_va)
            n = relr_sz // 8
            self.relr = list(struct.unpack_from(f"<{n}Q", d, relr_off))

    def _va_to_off(self, va: int) -> int:
        for vaddr, off, filesz, _ in self.segments():
            if vaddr <= va < vaddr + filesz:
                return off + (va - vaddr)
        raise ValueError(f"vaddr 0x{va:x} not in any PT_LOAD")

    @staticmethod
    def _cstr(buf: bytes, o: int) -> bytes:
        e = buf.find(b"\x00", o)
        return buf[o:e if e >= 0 else len(buf)]

    def segments(self):
        for i in range(self.phnum):
            b = self.phoff + i * self.phentsize
            p_type, p_flags = struct.unpack_from("<II", self.data, b)
            if p_type != 1:
                continue
            p_offset = struct.unpack_from("<Q", self.data, b + 8)[0]
            p_vaddr = struct.unpack_from("<Q", self.data, b + 0x10)[0]
            p_filesz = struct.unpack_from("<Q", self.data, b + 0x20)[0]
            p_memsz = struct.unpack_from("<Q", self.data, b + 0x28)[0]
            yield p_vaddr, p_offset, p_filesz, p_memsz

    def init_array(self):
        arr = None
        for s in self.sections:
            if s["name"] == ".init_array":
                arr = s
        if not arr:
            return []
        out = []
        for i in range(0, arr["size"], 8):
            out.append(struct.unpack_from("<Q", self.data, arr["off"] + i)[0])
        return out


# --------------------------------------------------------------------------
# JNI native interface table (JNI 1.6)
# --------------------------------------------------------------------------
def jni_table_names() -> list[str]:
    n = ["Reserved0", "Reserved1", "Reserved2", "Reserved3",
         "GetVersion", "DefineClass", "FindClass", "FromReflectedMethod",
         "FromReflectedField", "ToReflectedMethod", "GetSuperclass",
         "IsAssignableFrom", "ToReflectedField", "Throw", "ThrowNew",
         "ExceptionOccurred", "ExceptionDescribe", "ExceptionClear",
         "FatalError", "PushLocalFrame", "PopLocalFrame", "NewGlobalRef",
         "DeleteGlobalRef", "DeleteLocalRef", "IsSameObject", "NewLocalRef",
         "EnsureLocalCapacity", "AllocObject", "NewObject", "NewObjectV",
         "NewObjectA", "GetObjectClass", "IsInstanceOf", "GetMethodID",
         "CallObjectMethod", "CallObjectMethodV", "CallObjectMethodA",
         "CallBooleanMethod", "CallBooleanMethodV", "CallBooleanMethodA",
         "CallByteMethod", "CallByteMethodV", "CallByteMethodA",
         "CallCharMethod", "CallCharMethodV", "CallCharMethodA",
         "CallShortMethod", "CallShortMethodV", "CallShortMethodA",
         "CallIntMethod", "CallIntMethodV", "CallIntMethodA",
         "CallLongMethod", "CallLongMethodV", "CallLongMethodA",
         "CallFloatMethod", "CallFloatMethodV", "CallFloatMethodA",
         "CallDoubleMethod", "CallDoubleMethodV", "CallDoubleMethodA",
         "CallVoidMethod", "CallVoidMethodV", "CallVoidMethodA"]
    for t in ("Object", "Boolean", "Byte", "Char", "Short", "Int", "Long", "Float", "Double", "Void"):
        n.append(f"CallNonvirtual{t}Method")
        n.append(f"CallNonvirtual{t}MethodV")
        n.append(f"CallNonvirtual{t}MethodA")
    n += ["GetFieldID", "GetObjectField", "GetBooleanField", "GetByteField",
          "GetCharField", "GetShortField", "GetIntField", "GetLongField",
          "GetFloatField", "GetDoubleField", "SetObjectField", "SetBooleanField",
          "SetByteField", "SetCharField", "SetShortField", "SetIntField",
          "SetLongField", "SetFloatField", "SetDoubleField", "GetStaticMethodID"]
    for t in ("Object", "Boolean", "Byte", "Char", "Short", "Int", "Long", "Float", "Double", "Void"):
        n.append(f"CallStatic{t}Method")
        n.append(f"CallStatic{t}MethodV")
        n.append(f"CallStatic{t}MethodA")
    n += ["GetStaticFieldID", "GetStaticObjectField", "GetStaticBooleanField",
          "GetStaticByteField", "GetStaticCharField", "GetStaticShortField",
          "GetStaticIntField", "GetStaticLongField", "GetStaticFloatField",
          "GetStaticDoubleField", "SetStaticObjectField", "SetStaticBooleanField",
          "SetStaticByteField", "SetStaticCharField", "SetStaticShortField",
          "SetStaticIntField", "SetStaticLongField", "SetStaticFloatField",
          "SetStaticDoubleField", "NewString", "GetStringLength", "GetStringChars",
          "ReleaseStringChars", "NewStringUTF", "GetStringUTFLength",
          "GetStringUTFChars", "ReleaseStringUTFChars", "GetArrayLength",
          "NewObjectArray", "GetObjectArrayElement", "SetObjectArrayElement",
          "NewBooleanArray", "NewByteArray", "NewCharArray", "NewShortArray",
          "NewIntArray", "NewLongArray", "NewFloatArray", "NewDoubleArray",
          "GetBooleanArrayElements", "GetByteArrayElements", "GetCharArrayElements",
          "GetShortArrayElements", "GetIntArrayElements", "GetLongArrayElements",
          "GetFloatArrayElements", "GetDoubleArrayElements",
          "ReleaseBooleanArrayElements", "ReleaseByteArrayElements",
          "ReleaseCharArrayElements", "ReleaseShortArrayElements",
          "ReleaseIntArrayElements", "ReleaseLongArrayElements",
          "ReleaseFloatArrayElements", "ReleaseDoubleArrayElements",
          "GetBooleanArrayRegion", "GetByteArrayRegion", "GetCharArrayRegion",
          "GetShortArrayRegion", "GetIntArrayRegion", "GetLongArrayRegion",
          "GetFloatArrayRegion", "GetDoubleArrayRegion", "SetBooleanArrayRegion",
          "SetByteArrayRegion", "SetCharArrayRegion", "SetShortArrayRegion",
          "SetIntArrayRegion", "SetLongArrayRegion", "SetFloatArrayRegion",
          "SetDoubleArrayRegion", "RegisterNatives", "UnregisterNatives",
          "MonitorEnter", "MonitorExit", "GetJavaVM", "GetStringRegion",
          "GetStringUTFRegion", "GetPrimitiveArrayCritical",
          "ReleasePrimitiveArrayCritical", "GetStringCritical",
          "ReleaseStringCritical", "NewWeakGlobalRef", "DeleteWeakGlobalRef",
          "ExceptionCheck", "NewDirectByteBuffer", "GetDirectBufferAddress",
          "GetDirectBufferCapacity", "GetObjectRefType"]
    return n


JNI_NAMES = jni_table_names()
JNI_INDEX = {name: i for i, name in enumerate(JNI_NAMES)}


class Logger:
    # Categories always printed/flushed even in PB_FAST quiet mode.
    _QUIET_KEEP = {"ERROR", "FAULT", "STOP", "SUMMARY", "LIFECYCLE", "SNAP5", "CACHE", "UCERR", "POKE", "PRBREG", "STATE", "HOLD", "INPUT", "FPS", "PCSAMPLE", "THUNKPROF", "UNIMPL", "MENU_FIX", "WAITL", "LM", "REGS", "SCREEN", "PROF", "PROBE", "VKLR", "RAMP"}

    def __init__(self, path: Path | None):
        self.fh = open(path, "w", encoding="utf-8") if path else None
        self.seen: dict[str, int] = {}
        # PB_FAST=1 (NOTES 19.49): skip console printing and per-line flushing for
        # non-essential categories (big win during the ~25 min load; the log file
        # is still written, buffered).
        self.quiet = os.environ.get("PB_FAST", "").strip() not in ("", "0")
        # PB_LOG_SILENT=1 (NOTES 19.58): en mode quiet, ne meme plus ecrire dans le
        # fichier les categories non essentielles (VULKAN/VKBRIDGE/PTHREAD/...) ->
        # supprime le formatage + I/O par appel Vulkan (gain FPS).
        self.silent = self.quiet and os.environ.get("PB_LOG_SILENT", "").strip() not in ("", "0")

    def log(self, cat: str, msg: str, limit_per_key: int = 0, key: str | None = None) -> None:
        if limit_per_key and key:
            c = self.seen.get(key, 0) + 1
            self.seen[key] = c
            if c > limit_per_key:
                return
            if c == limit_per_key:
                msg = f"{msg}  (further '{key}' lines suppressed)"
        line = f"[{cat}] {msg}"
        if self.quiet and cat not in self._QUIET_KEEP:
            if self.silent:
                return
            if self.fh:
                self.fh.write(line + "\n")
            return
        try:
            print(line, flush=True)
        except UnicodeEncodeError:
            print(line.encode("ascii", "replace").decode(), flush=True)
        if self.fh:
            self.fh.write(line + "\n")
            self.fh.flush()

    def close(self):
        if self.fh:
            self.fh.close()


class Thread:
    """A cooperative user-mode thread: saved aarch64 context + its own stack/TLS."""

    def __init__(self, tid: int, handle: int, tls: int):
        self.tid = tid
        self.handle = handle
        self.name = "main" if tid == 0 else f"t{tid}"
        self.regs = [0] * 31          # x0..x30 (x30 = LR)
        self.sp = 0
        self.pc = 0
        self.nzcv = 0
        self.q = [0] * 32
        self.tls = tls
        self.state = "runnable"       # runnable | blocked | done
        self.wait_kind = None
        self.wait_obj = None
        self.wait_mutex = None
        self.pending_ret = 0
        self.exit_sentinel = SENTINEL + 0x100 + tid * 8
        self.retval = 0
        self.on_exit = None
        self.join_retval_ptr = 0
        self.specific: dict[int, int] = {}
        self.ctx_buf = None           # 800-byte raw _AjitCpuState buffer (fast context switch)
        self.ctx_addr = 0
        self.looper = 0
        self.wake_time: float | None = None
        self.looper_out: tuple[int, int, int] | None = None


class GodMode:
    """Runtime-level God Mode / cheat layer (see NOTES section 19.31).

    Config file (default .runtime-data/godmode.ini, override with PB_GOD_CONFIG):
        [general]
        enabled = 0|1                  # initial state (PB_GOD_MODE overrides)
        [locks]
        <va> <size> <value>            # re-written every ~100 ms while enabled
        [ret]
        <rva> <value|void>             # function entry -> 'mov w0,#value; ret' (or 'ret')
        [nop]
        <rva>                          # instruction -> NOP (0xD503201F)
    Inline env equivalents:
        PB_GOD_LOCK="0x4537a760:4:100,..."   PB_GOD_RET="0x39e66c:0,..."   PB_GOD_NOP="0x123456,..."
    State: PB_GOD_MODE=1 starts enabled (default off). Toggle key in the --hold window:
    PB_GOD_KEY=<VK code> (default 0x71 = F2, 0 disables).
    IMPORTANT: the addresses are game-specific and must be calibrated in a live
    gameplay session; with an empty config the layer is armed but inert (it logs
    'no calibrated addresses yet'). See NOTES 19.31 for the calibration procedure.
    """

    def __init__(self, rt: "Runtime"):
        self.rt = rt
        self.log = rt.log
        env_mode = os.environ.get("PB_GOD_MODE", "").strip().lower()
        self.enabled = env_mode in ("1", "true", "yes", "on") if env_mode else False
        self._env_mode_set = bool(env_mode)
        self.key_vk = int(os.environ.get("PB_GOD_KEY", "0x71") or "0x71", 0)
        self.locks: list[tuple[int, int, int, bytes]] = []
        self.patches: list[dict] = []
        self._next_tick = 0.0
        self._writes = 0
        self._reads = 0
        self.config_path = os.environ.get("PB_GOD_CONFIG", "").strip() or str(DEFAULT_GOD_CONFIG)
        self._load_config()
        if self._env_mode_set:
            # PB_GOD_MODE always wins over the config file's [general] enabled.
            self.enabled = env_mode in ("1", "true", "yes", "on")
        self._load_env()
        for p in self.patches:
            try:
                p["orig"] = rt.rd(p["va"], len(p["new"]))
            except Exception:  # noqa: BLE001
                p["orig"] = b""
        if self.enabled:
            self._apply_patches(True)

    # ------------------------------------------------------------ parsing
    def _load_config(self) -> None:
        p = Path(self.config_path)
        if not p.is_file():
            return
        section = ""
        try:
            for raw in p.read_text(encoding="utf-8", errors="replace").splitlines():
                line = raw.split("#", 1)[0].split(";", 1)[0].strip()
                if not line:
                    continue
                if line.startswith("[") and line.endswith("]"):
                    section = line[1:-1].strip().lower()
                    continue
                toks = line.replace("=", " ").replace(",", " ").split()
                if section == "general" and len(toks) >= 2 and toks[0].lower() == "enabled":
                    self.enabled = toks[1].lower() in ("1", "true", "yes", "on")
                elif section == "locks" and len(toks) >= 3:
                    self._add_lock(toks[0], toks[1], toks[2])
                elif section == "ret" and len(toks) >= 1:
                    self._add_ret(toks[0], toks[1] if len(toks) > 1 else "void")
                elif section == "nop" and len(toks) >= 1:
                    self._add_nop(toks[0])
        except Exception as exc:  # noqa: BLE001
            self.log.log("GOD", f"config {p} parse error: {exc!r}")

    def _load_env(self) -> None:
        for tok in (os.environ.get("PB_GOD_LOCK", "") or "").split(","):
            tok = tok.strip()
            parts = tok.split(":")
            if tok and len(parts) == 3:
                self._add_lock(parts[0], parts[1], parts[2])
        for tok in (os.environ.get("PB_GOD_RET", "") or "").split(","):
            tok = tok.strip()
            if tok:
                a, v = tok.split(":", 1) if ":" in tok else (tok, "void")
                self._add_ret(a, v)
        for tok in (os.environ.get("PB_GOD_NOP", "") or "").split(","):
            tok = tok.strip()
            if tok:
                self._add_nop(tok)

    def _va(self, s: str) -> int:
        a = int(s.strip(), 0)
        return a + self.rt.base if a < IMAGE_BASE else a

    def _add_lock(self, a_s: str, size_s: str, val_s: str) -> None:
        try:
            va = self._va(a_s)
            size = int(size_s, 0)
            if size not in (1, 2, 4, 8):
                raise ValueError("size must be 1/2/4/8")
            val = int(val_s, 0)
            data = (val & ((1 << (8 * size)) - 1)).to_bytes(size, "little")
            self.locks.append((va, size, val, data))
        except Exception as exc:  # noqa: BLE001
            self.log.log("GOD", f"bad lock entry {a_s} {size_s} {val_s}: {exc!r}")

    def _add_ret(self, a_s: str, val_s: str) -> None:
        try:
            va = self._va(a_s)
            if val_s.strip().lower() in ("", "void", "none", "ret"):
                new = struct.pack("<I", 0xD65F03C0)  # ret
                label = "ret"
            else:
                v = int(val_s.strip(), 0) & 0xFFFF
                new = struct.pack("<II", 0x52800000 | (v << 5), 0xD65F03C0)  # mov w0,#v; ret
                label = f"mov w0,#0x{v:x}; ret"
            self.patches.append({"va": va, "rva": va - self.rt.base, "new": new,
                                 "orig": b"", "label": label, "applied": False})
        except Exception as exc:  # noqa: BLE001
            self.log.log("GOD", f"bad ret entry {a_s} {val_s}: {exc!r}")

    def _add_nop(self, a_s: str) -> None:
        try:
            va = self._va(a_s)
            self.patches.append({"va": va, "rva": va - self.rt.base,
                                 "new": struct.pack("<I", 0xD503201F), "orig": b"",
                                 "label": "nop", "applied": False})
        except Exception as exc:  # noqa: BLE001
            self.log.log("GOD", f"bad nop entry {a_s}: {exc!r}")

    # ------------------------------------------------------------ runtime
    def _apply_patches(self, on: bool) -> None:
        for p in self.patches:
            try:
                if on and not p["applied"]:
                    self.rt.wr(p["va"], p["new"])
                    p["applied"] = True
                elif not on and p["applied"]:
                    if p["orig"]:
                        self.rt.wr(p["va"], p["orig"])
                    p["applied"] = False
            except Exception as exc:  # noqa: BLE001
                self.log.log("GOD", f"patch rva 0x{p['rva']:x} failed: {exc!r}")

    def _apply_locks(self) -> None:
        for va, size, val, data in self.locks:
            try:
                self._reads += 1
                if self.rt.rd(va, size) != data:
                    self.rt.wr(va, data)
                    self._writes += 1
            except Exception:  # noqa: BLE001
                pass

    def tick(self) -> None:
        if not self.enabled or not self.locks:
            return
        now = time.time()
        if now < self._next_tick:
            return
        self._next_tick = now + 0.1
        self._apply_locks()

    def toggle(self) -> None:
        self.enabled = not self.enabled
        self._apply_patches(self.enabled)
        if self.enabled:
            self._apply_locks()
        self.log.log("GOD", f"toggled {'ON' if self.enabled else 'OFF'} "
                            f"(locks={len(self.locks)}, patches={len(self.patches)}, "
                            f"writes={self._writes})")

    def summary(self) -> str:
        s = (f"state={'ON' if self.enabled else 'off'} "
             f"key={'VK_0x%x' % self.key_vk if self.key_vk else 'none'} "
             f"locks={len(self.locks)} patches={len(self.patches)} config={self.config_path}")
        if not (self.locks or self.patches):
            s += " (no calibrated addresses yet - see NOTES 19.31)"
        return s


# ---------------------------------------------------------------------------
# Native x86_64 Dynarmic backend (runtime/a64_jit/a64_jit.dll)
# Exposes the subset of Unicorn's Uc API used by Runtime while running guest ARM64
# blocks on Dynarmic's x86_64 JIT. Guest memory lives in a shared 8 GiB fastmem
# arena inside the DLL; CPU state is cached in a ctypes struct for cheap Python
# reg_read/reg_write, synced to/from the C++ Jit around emu_start and callbacks.
# ---------------------------------------------------------------------------
class _AjitCpuState(ctypes.Structure):
    _fields_ = [
        ("x", ctypes.c_uint64 * 31),
        ("sp", ctypes.c_uint64),
        ("pc", ctypes.c_uint64),
        ("tpidr", ctypes.c_uint64),
        ("pstate", ctypes.c_uint32),
        ("fpcr", ctypes.c_uint32),
        ("fpsr", ctypes.c_uint32),
        ("pad0", ctypes.c_uint32),
        ("v", ctypes.c_uint64 * 64),
    ]


class DynarmicUc:
    """Drop-in Unicorn-like facade backed by Dynarmic (a64_jit.dll)."""

    _lib = None
    _lib_path = None
    _CODE_CB = ctypes.CFUNCTYPE(None, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint32)
    _INTR_CB = ctypes.CFUNCTYPE(None, ctypes.c_uint64, ctypes.c_uint32)
    _INSN_CB = ctypes.CFUNCTYPE(None, ctypes.c_uint64, ctypes.c_uint64)
    _MEM_CB = ctypes.CFUNCTYPE(None, ctypes.c_uint64, ctypes.c_uint32,
                               ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint64)

    @classmethod
    def _load_lib(cls) -> ctypes.CDLL:
        if cls._lib is not None:
            return cls._lib
        dll_path = Path(__file__).resolve().parent / "a64_jit" / "a64_jit.dll"
        if not dll_path.is_file():
            raise FileNotFoundError(f"a64_jit.dll not found: {dll_path}")
        lib = ctypes.CDLL(str(dll_path))
        vp = ctypes.c_void_p
        u64 = ctypes.c_uint64
        u32 = ctypes.c_uint32
        u8p = ctypes.c_char_p

        lib.ajit_create.argtypes = [ctypes.c_int, u64]
        lib.ajit_create.restype = vp
        lib.ajit_destroy.argtypes = [vp]
        lib.ajit_destroy.restype = None
        lib.ajit_mem_map.argtypes = [vp, u64, u64, u32]
        lib.ajit_mem_map.restype = ctypes.c_int
        lib.ajit_mem_unmap.argtypes = [vp, u64, u64]
        lib.ajit_mem_unmap.restype = ctypes.c_int
        lib.ajit_mem_protect.argtypes = [vp, u64, u64, u32]
        lib.ajit_mem_protect.restype = ctypes.c_int
        lib.ajit_mem_query_page.argtypes = [vp, u64, ctypes.POINTER(u32)]
        lib.ajit_mem_query_page.restype = u64
        lib.ajit_mem_read.argtypes = [vp, u64, vp, u64]
        lib.ajit_mem_read.restype = ctypes.c_int
        lib.ajit_mem_write.argtypes = [vp, u64, u8p, u64]
        lib.ajit_mem_write.restype = ctypes.c_int
        lib.ajit_get_state.argtypes = [vp, ctypes.POINTER(_AjitCpuState)]
        lib.ajit_get_state.restype = None
        lib.ajit_set_state.argtypes = [vp, ctypes.POINTER(_AjitCpuState)]
        lib.ajit_set_state.restype = None
        lib.ajit_set_thunk_range.argtypes = [vp, u64, u64]
        lib.ajit_set_thunk_range.restype = None
        lib.ajit_set_sentinel_range.argtypes = [vp, u64, u64, ctypes.c_int]
        lib.ajit_set_sentinel_range.restype = None
        lib.ajit_set_callbacks.argtypes = [vp, u64, cls._CODE_CB, cls._INTR_CB, cls._INSN_CB, cls._MEM_CB]
        lib.ajit_set_callbacks.restype = None
        lib.ajit_set_fast_thunks.argtypes = [vp, ctypes.POINTER(u64), ctypes.POINTER(ctypes.c_char_p), ctypes.c_size_t]
        lib.ajit_set_fast_thunks.restype = None
        lib.ajit_take_coop_yield.argtypes = [vp]
        lib.ajit_take_coop_yield.restype = ctypes.c_int
        lib.ajit_arena_base.argtypes = []
        lib.ajit_arena_base.restype = u64
        lib.ajit_set_cur_handle.argtypes = [vp, u64]
        lib.ajit_set_cur_handle.restype = None
        lib.ajit_mutex_get.argtypes = [vp, u64, ctypes.POINTER(u64),
                                       ctypes.POINTER(u32), ctypes.POINTER(u32)]
        lib.ajit_mutex_get.restype = ctypes.c_int
        lib.ajit_mutex_set.argtypes = [vp, u64, u64, u32, u32]
        lib.ajit_mutex_set.restype = None
        lib.ajit_mutex_set_waiters.argtypes = [vp, u64, u32]
        lib.ajit_mutex_set_waiters.restype = None
        lib.ajit_set_vk_dispatch.argtypes = [vp, vp, vp, ctypes.POINTER(u64),
                                             ctypes.POINTER(ctypes.c_char_p), ctypes.c_size_t]
        lib.ajit_set_vk_dispatch.restype = None
        lib.ajit_set_code_hooks.argtypes = [vp, ctypes.POINTER(u64), ctypes.c_size_t]
        lib.ajit_set_code_hooks.restype = None
        lib.ajit_invalidate_cache.argtypes = [vp, u64, u64]
        lib.ajit_invalidate_cache.restype = None
        lib.ajit_clear_cache.argtypes = [vp]
        lib.ajit_clear_cache.restype = None
        lib.ajit_emu_stop.argtypes = [vp]
        lib.ajit_emu_stop.restype = None
        lib.ajit_emu_start.argtypes = [vp, u64, u64, u64, ctypes.POINTER(ctypes.c_double),
                                      ctypes.POINTER(ctypes.c_double)]
        lib.ajit_emu_start.restype = ctypes.c_int
        lib.ajit_gate_wait.argtypes = [vp, u64, u32, ctypes.c_int, u32]
        lib.ajit_gate_wait.restype = ctypes.c_int
        lib.ajit_gate_wake.argtypes = [vp, u64, ctypes.c_int]
        lib.ajit_gate_wake.restype = None
        lib.ajit_fastheap_config.argtypes = [vp, u64, u64, ctypes.POINTER(u64)]
        lib.ajit_fastheap_config.restype = None
        lib.ajit_fastheap_stats.argtypes = [vp, ctypes.POINTER(u64), ctypes.c_int]
        lib.ajit_fastheap_stats.restype = None
        lib.ajit_fastheap_usable_size.argtypes = [vp, u64]
        lib.ajit_fastheap_usable_size.restype = u64
        lib.ajit_fastheap_free.argtypes = [vp, u64]
        lib.ajit_fastheap_free.restype = ctypes.c_int
        lib.ajit_fastheap_malloc.argtypes = [vp, u64]
        lib.ajit_fastheap_malloc.restype = u64

        cls._lib = lib
        cls._lib_path = dll_path
        return lib

    def __init__(self):
        import unicorn as _um

        lib = self._load_lib()
        cycle_chunk = int(os.environ.get("PB_JIT_CYCLE_CHUNK", "262144") or "262144")
        self._h = lib.ajit_create(-1, cycle_chunk)
        if not self._h:
            raise RuntimeError("ajit_create failed")
        lib.ajit_set_thunk_range(self._h, STUB_BASE, STUB_SIZE)
        lib.ajit_set_sentinel_range(self._h, SENTINEL, 0x1000, 1)

        self._um = _um
        self._cs = _AjitCpuState()
        self._cs_addr = ctypes.addressof(self._cs)
        self._dirty = False
        self._next_hid = 1
        self._hooks: dict[int, tuple] = {}
        self._code_thunk_hooks: list = []
        self._code_point_hooks: dict[int, list] = {}
        self._code_range_hooks: list = []
        self._mem_invalid_hooks: list = []
        self._intr_hooks: list = []
        self._insn_hooks: list = []
        self._last_c_pairs: tuple | None = None

        self._rbuf_size = 131072
        self._rbuf = ctypes.create_string_buffer(self._rbuf_size)
        self._rbuf_ptr = ctypes.addressof(self._rbuf)
        self._out_g = ctypes.c_double(0.0)
        self._out_s = ctypes.c_double(0.0)

        self._cb_exc: BaseException | None = None
        self._emu_stop_seen = False
        self._last_fault_access = 19
        self.coop_yielded = False

        self._cb_refs = (
            self._CODE_CB(self._on_c_code),
            self._INTR_CB(self._on_c_intr),
            self._INSN_CB(self._on_c_insn),
            self._MEM_CB(self._on_c_mem),
        )
        lib.ajit_set_callbacks(self._h, 0, *self._cb_refs)

        self._regions: list[tuple[int, int, int]] = []  # (begin, end_inclusive, prot)

        # Optional C++ profiler feed (vkb_prof_add_guest_time) — pure C++, zero Python loop
        self._prof_add = None
        if os.environ.get("PB_PROF_CSV", "").strip():
            try:
                vk_dll = ctypes.CDLL(str(Path(__file__).resolve().parent / "vk_bridge" / "vk_bridge.dll"))
                fn = vk_dll.vkb_prof_add_guest_time
                fn.argtypes = [ctypes.c_double, ctypes.c_double]
                fn.restype = None
                self._prof_dll_ref = vk_dll
                self._prof_add = fn
            except Exception:  # noqa: BLE001
                self._prof_add = None

    # ---- state sync helpers ----
    def _pull(self) -> None:
        type(self)._lib.ajit_get_state(self._h, ctypes.byref(self._cs))
        self._dirty = False

    def _push(self) -> None:
        if self._dirty:
            type(self)._lib.ajit_set_state(self._h, ctypes.byref(self._cs))
            self._dirty = False

    # ---- C callback entry points (called from C++ outer loop, outside Run()) ----
    def _on_c_code(self, _user: int, addr: int, size: int) -> None:
        self._pull()
        try:
            a = int(addr)
            if STUB_BASE <= a < STUB_BASE + STUB_SIZE:
                for ent in self._code_thunk_hooks:
                    ent[1](self, a, int(size), ent[2])
            else:
                lst = self._code_point_hooks.get(a)
                if lst:
                    for ent in lst:
                        ent[1](self, a, int(size), ent[2])
                for ent in self._code_range_hooks:
                    if ent[3] <= a <= ent[4]:
                        ent[1](self, a, int(size), ent[2])
            self._push()
        except BaseException as exc:  # noqa: BLE001
            self._cb_exc = exc
            self.emu_stop()

    def _on_c_intr(self, _user: int, intno: int) -> None:
        self._pull()
        try:
            for ent in list(self._intr_hooks):
                ent[1](self, int(intno), ent[2])
            self._push()
        except BaseException as exc:  # noqa: BLE001
            self._cb_exc = exc
            self.emu_stop()

    def _on_c_insn(self, _user: int, _pc: int) -> None:
        self._pull()
        try:
            for ent in list(self._insn_hooks):
                ent[1](self, ent[2])
            self._push()
        except BaseException as exc:  # noqa: BLE001
            self._cb_exc = exc
            self.emu_stop()

    def _on_c_mem(self, _user: int, access: int, addr: int, size: int, value: int) -> None:
        self._pull()
        self._last_fault_access = int(access)
        try:
            for ent in list(self._mem_invalid_hooks):
                ent[1](self, int(access), int(addr), int(size), int(value), ent[2])
            self._push()
        except BaseException as exc:  # noqa: BLE001
            self._cb_exc = exc
            self.emu_stop()

    # ---- Unicorn-compatible API ----
    def _rebuild_hooks(self) -> None:
        self._code_thunk_hooks = []
        self._code_point_hooks = {}
        self._code_range_hooks = []
        self._mem_invalid_hooks = []
        self._intr_hooks = []
        self._insn_hooks = []
        pairs: list[tuple[int, int]] = []
        for ent in self._hooks.values():
            ht, cb, ud, b, e = ent
            if ht == UC_HOOK_CODE:
                if b <= STUB_BASE and e >= STUB_BASE + STUB_SIZE - 1:
                    self._code_thunk_hooks.append(ent)
                    continue
                if b == e:
                    self._code_point_hooks.setdefault(b, []).append(ent)
                else:
                    self._code_range_hooks.append(ent)
                pairs.append((b, e))
            elif ht == UC_HOOK_MEM_INVALID:
                self._mem_invalid_hooks.append(ent)
            elif ht == UC_HOOK_INTR:
                self._intr_hooks.append(ent)
            elif ht == UC_HOOK_INSN_INVALID:
                self._insn_hooks.append(ent)
            elif ht == UC_HOOK_MEM_WRITE:
                # Guest memory-write watchpoints are opt-in diagnostics only;
                # ignore silently in dynarmic mode (unsupported by fastmem JIT).
                pass
        key = tuple(pairs)
        if key != self._last_c_pairs:
            self._last_c_pairs = key
            n = len(pairs)
            arr = (ctypes.c_uint64 * (2 * max(1, n)))()
            for i, (b, e) in enumerate(pairs):
                arr[2 * i] = b
                arr[2 * i + 1] = e
            type(self)._lib.ajit_set_code_hooks(self._h, arr, n)

    def hook_add(self, htype, callback, user_data=None, begin=1, end=0, *args, **kwargs):
        b = int(begin) if begin else 0
        e = int(end) if end else MASK64
        if b > e and not (begin == 1 and end == 0):
            b, e = e, b
        hid = self._next_hid
        self._next_hid += 1
        self._hooks[hid] = (int(htype), callback, user_data, b, e)
        self._rebuild_hooks()
        return hid

    def hook_del(self, hid) -> None:
        if hid in self._hooks:
            del self._hooks[int(hid)]
            self._rebuild_hooks()

    def mem_map(self, addr, size, prot=UC_PROT_ALL):
        addr, size = int(addr), int(size)
        ok = type(self)._lib.ajit_mem_map(self._h, addr, size, int(prot))
        if not ok:
            raise self._um.UcError(self._um.UC_ERR_MAP)
        lo = addr & ~0xFFF
        hi = (addr + size + 0xFFF) & ~0xFFF
        p = int(prot)
        out: list[tuple[int, int, int]] = []
        for rb, re_inc, rp in self._regions:
            re_ex = re_inc + 1
            if re_ex <= lo or rb >= hi:
                out.append((rb, re_inc, rp))
                continue
            if rb < lo:
                out.append((rb, lo - 1, rp))
            if re_ex > hi:
                out.append((hi, re_inc, rp))
        out.append((lo, hi - 1, p))
        out.sort(key=lambda t: t[0])
        self._regions = out

    def mem_unmap(self, addr, size):
        addr, size = int(addr), int(size)
        type(self)._lib.ajit_mem_unmap(self._h, addr, size)
        lo = addr & ~0xFFF
        hi = (addr + size + 0xFFF) & ~0xFFF
        out: list[tuple[int, int, int]] = []
        for rb, re_inc, rp in self._regions:
            re_ex = re_inc + 1
            if re_ex <= lo or rb >= hi:
                out.append((rb, re_inc, rp))
                continue
            if rb < lo:
                out.append((rb, lo - 1, rp))
            if re_ex > hi:
                out.append((hi, re_inc, rp))
        out.sort(key=lambda t: t[0])
        self._regions = out

    def mem_protect(self, addr, size, prot):
        addr, size = int(addr), int(size)
        type(self)._lib.ajit_mem_protect(self._h, addr, size, int(prot))
        lo = addr & ~0xFFF
        hi = (addr + size + 0xFFF) & ~0xFFF
        out: list[tuple[int, int, int]] = []
        for rb, re_inc, rp in self._regions:
            re_ex = re_inc + 1
            if re_ex <= lo or rb >= hi:
                out.append((rb, re_inc, rp))
                continue
            if rb < lo:
                out.append((rb, lo - 1, rp))
            if re_ex > hi:
                out.append((hi, re_inc, rp))
        out.append((lo, hi - 1, int(prot)))
        out.sort(key=lambda t: t[0])
        self._regions = out

    def mem_regions(self):
        return list(self._regions)

    def mem_read(self, addr, size):
        addr, size = int(addr), int(size)
        if size <= 0:
            return b""
        lib = type(self)._lib
        if size <= self._rbuf_size:
            ok = lib.ajit_mem_read(self._h, addr, self._rbuf_ptr, size)
            if not ok:
                raise self._um.UcError(self._um.UC_ERR_READ_UNMAPPED)
            return self._rbuf.raw[:size]
        buf = ctypes.create_string_buffer(size)
        ok = lib.ajit_mem_read(self._h, addr, ctypes.addressof(buf), size)
        if not ok:
            raise self._um.UcError(self._um.UC_ERR_READ_UNMAPPED)
        return buf.raw

    def mem_write(self, addr, data):
        if not data:
            return
        b = data if type(data) is bytes else bytes(data)
        ok = type(self)._lib.ajit_mem_write(self._h, int(addr), b, len(b))
        if not ok:
            raise self._um.UcError(self._um.UC_ERR_WRITE_UNMAPPED)

    def reg_read(self, reg_id: int):
        r = int(reg_id)
        cs = self._cs
        if 199 <= r <= 227:  # X0..X28
            return cs.x[r - 199]
        if r == 1:           # FP (X29)
            return cs.x[29]
        if r == 2:           # LR (X30)
            return cs.x[30]
        if r == 4:           # SP
            return cs.sp
        if r == 260:         # PC
            return cs.pc
        if r == 3:           # NZCV / PSTATE
            return cs.pstate
        if r in (262, 263):  # TPIDR_EL0 / TPIDRRO_EL0
            return cs.tpidr
        if 104 <= r <= 135:  # Q0..Q31 (128-bit int)
            i = 2 * (r - 104)
            return (cs.v[i + 1] << 64) | cs.v[i]
        if 40 <= r <= 71:    # D0..D31 (low 64 bits)
            return cs.v[2 * (r - 40)]
        if r == 291:
            return cs.fpcr
        if r == 292:
            return cs.fpsr
        raise self._um.UcError(self._um.UC_ERR_ARG)

    def reg_write(self, reg_id: int, val: int) -> None:
        r = int(reg_id)
        v = int(val)
        cs = self._cs
        if 199 <= r <= 227:
            cs.x[r - 199] = v & MASK64
        elif r == 1:
            cs.x[29] = v & MASK64
        elif r == 2:
            cs.x[30] = v & MASK64
        elif r == 4:
            cs.sp = v & MASK64
        elif r == 260:
            cs.pc = v & MASK64
        elif r == 3:
            cs.pstate = v & 0xFFFFFFFF
        elif r in (262, 263):
            cs.tpidr = v & MASK64
        elif 104 <= r <= 135:
            i = 2 * (r - 104)
            cs.v[i] = v & MASK64
            cs.v[i + 1] = (v >> 64) & MASK64
        elif 40 <= r <= 71:
            cs.v[2 * (r - 40)] = v & MASK64
        elif r == 291:
            cs.fpcr = v & 0xFFFFFFFF
        elif r == 292:
            cs.fpsr = v & 0xFFFFFFFF
        else:
            raise self._um.UcError(self._um.UC_ERR_ARG)
        self._dirty = True

    def ctl_remove_cache(self, begin, end=None):
        b = int(begin)
        sz = (int(end) - b) if end is not None else 4
        if sz > 0:
            type(self)._lib.ajit_invalidate_cache(self._h, b, sz)

    def fastheap_config(self, base: int, size: int, addrs: list[int]) -> bool:
        arr = (ctypes.c_uint64 * 5)(*addrs[:5])
        type(self)._lib.ajit_fastheap_config(self._h, int(base), int(size), arr)
        return True

    def fastheap_stats(self) -> list[int]:
        arr = (ctypes.c_uint64 * 10)()
        type(self)._lib.ajit_fastheap_stats(self._h, arr, 10)
        return list(arr)

    def fastheap_usable_size(self, ptr: int) -> int:
        return int(type(self)._lib.ajit_fastheap_usable_size(self._h, int(ptr)))

    def fastheap_free(self, ptr: int) -> int:
        return int(type(self)._lib.ajit_fastheap_free(self._h, int(ptr)))

    def fastheap_malloc(self, size: int) -> int:
        return int(type(self)._lib.ajit_fastheap_malloc(self._h, int(size)))

    def emu_stop(self):
        self._emu_stop_seen = True
        type(self)._lib.ajit_emu_stop(self._h)

    def set_fast_thunks(self, entries) -> None:
        if not entries:
            return
        n = len(entries)
        vas = (ctypes.c_uint64 * n)(*[int(a) for a, _ in entries])
        names = (ctypes.c_char_p * n)(*[str(nm).encode("utf-8") for _, nm in entries])
        type(self)._lib.ajit_set_fast_thunks(self._h, vas, names, n)

    def set_vk_dispatch(self, fn_dispatch: int, fn_dispatch_args: int, entries) -> None:
        n = len(entries)
        vas = (ctypes.c_uint64 * n)(*[int(a) for a, _ in entries])
        names = (ctypes.c_char_p * n)(*[str(nm).encode("utf-8") for _, nm in entries])
        type(self)._lib.ajit_set_vk_dispatch(self._h, fn_dispatch, fn_dispatch_args,
                                             vas, names, n)

    def arena_base(self) -> int:
        return int(type(self)._lib.ajit_arena_base())

    def native_vk_mem_callbacks(self, read_ctype, write_ctype):
        """Wrap ajit_mem_read/write as C callbacks for vk_bridge (no Python)."""
        lib = type(self)._lib
        lib.ajit_mem_read.argtypes = [ctypes.c_void_p, u64, ctypes.c_void_p, ctypes.c_size_t]
        lib.ajit_mem_read.restype = ctypes.c_int
        lib.ajit_mem_write.argtypes = [ctypes.c_void_p, u64, ctypes.c_void_p, ctypes.c_size_t]
        lib.ajit_mem_write.restype = ctypes.c_int
        rd_addr = ctypes.cast(lib.ajit_mem_read, ctypes.c_void_p).value
        wr_addr = ctypes.cast(lib.ajit_mem_write, ctypes.c_void_p).value
        return read_ctype(rd_addr), write_ctype(wr_addr), self._h

    def set_cur_handle(self, handle: int) -> None:
        type(self)._lib.ajit_set_cur_handle(self._h, int(handle))

    def mutex_get(self, m: int) -> tuple[int, int, int]:
        owner = ctypes.c_uint64(0)
        cnt = ctypes.c_uint32(0)
        wt = ctypes.c_uint32(0)
        if not type(self)._lib.ajit_mutex_get(self._h, int(m), ctypes.byref(owner),
                                              ctypes.byref(cnt), ctypes.byref(wt)):
            return (0, 0, 0)
        return (int(owner.value), int(cnt.value), int(wt.value))

    def mutex_set(self, m: int, owner: int, count: int, waiters: int) -> None:
        type(self)._lib.ajit_mutex_set(self._h, int(m), int(owner), int(count), int(waiters))

    def mutex_set_waiters(self, m: int, waiters: int) -> None:
        type(self)._lib.ajit_mutex_set_waiters(self._h, int(m), int(waiters))

    def emu_start(self, begin, until, timeout=0, count=0):
        self._cb_exc = None
        self._emu_stop_seen = False
        self.coop_yielded = False
        self._push()
        lib = type(self)._lib
        st = lib.ajit_emu_start(
            self._h, int(begin), int(until), int(max(0, timeout)),
            ctypes.byref(self._out_g), ctypes.byref(self._out_s),
        )
        self.coop_yielded = bool(lib.ajit_take_coop_yield(self._h))
        self._pull()
        if self._prof_add is not None:
            g = self._out_g.value
            s = self._out_s.value
            if g > 0.0 or s > 0.0:
                self._prof_add(g, s)
        exc = self._cb_exc
        if exc is not None:
            self._cb_exc = None
            raise exc
        if st != 0 and not self._emu_stop_seen:
            um = self._um
            mapping = {
                19: um.UC_ERR_READ_UNMAPPED, 20: um.UC_ERR_WRITE_UNMAPPED,
                21: um.UC_ERR_FETCH_UNMAPPED, 22: um.UC_ERR_WRITE_PROT,
                23: um.UC_ERR_READ_PROT, 24: um.UC_ERR_FETCH_PROT,
            }
            raise um.UcError(mapping.get(self._last_fault_access, um.UC_ERR_INSN_INVALID))


class Runtime:
    def __init__(self, log: Logger, verbose: bool = True, load_lib: bool = True):
        self.log = log
        self.verbose = verbose
        self.trace = False
        self.trace_buf = []
        self._backend = os.environ.get("PB_BACKEND", "unicorn").strip().lower()
        if self._backend in ("dynarmic", "jit", "a64_jit"):
            self._backend = "dynarmic"
            self.uc = uc = DynarmicUc()
        else:
            self._backend = "unicorn"
            self.uc = uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        self._watch_lo = self._watch_hi = 0
        self._watch_ranges: list[tuple[int, int]] = []
        self._watch_count = 0
        self._yield_enabled = False
        self._yield_tick = 0
        uc.mem_map(STUB_BASE, STUB_SIZE, UC_PROT_ALL)
        uc.mem_write(STUB_BASE, b"\x00" * 0x100)
        uc.mem_map(TLS_BASE, TLS_SIZE, UC_PROT_ALL)
        uc.mem_map(TLS_SPEC_BASE, TLS_SPEC_SIZE, UC_PROT_ALL)
        self._tls_spec_zero = b"\x00" * TLS_SPEC_STRIDE
        self._ctx_fast = (isinstance(uc, DynarmicUc)
                          and os.environ.get("PB_CTX_FAST", "1").strip() not in ("", "0"))
        uc.mem_map(FAKE_BASE, FAKE_SIZE, UC_PROT_ALL)
        uc.mem_map(HEAP_BASE, HEAP_SIZE, UC_PROT_ALL)
        uc.mem_map(STACK_BASE, STACK_SIZE, UC_PROT_ALL)
        uc.mem_map(SENTINEL, 0x1000, UC_PROT_ALL)
        uc.mem_write(SENTINEL, NOP_A64)
        # Native aarch64 stubs for the hottest imported libc/libm functions
        # (expf, memcpy, memset, ...). They live outside the hooked thunk page,
        # so calls run directly in Unicorn's TCG engine with no Python hook.
        uc.mem_map(NATIVE_BASE, NATIVE_SIZE, UC_PROT_ALL)
        self.native_stubs: dict[str, int] = {}
        self.native_blob = b""
        self._native_slow_slots: dict[str, int] = {}
        self._native_yields: dict[str, tuple[int, int]] = {}
        # Native stubs run directly in Unicorn's TCG engine with no Python
        # round-trip. The libc routines (memset/memcpy/memmove/str*/memcmp) now
        # carry a periodic yield gate so they keep the cooperative scheduler
        # ticking; large copies still tail-call the host Python thunk via their
        # slow-path slot. Without that gate, texture-streaming workers starved
        # the submitter thread and the hold phase became ~4x slower (run32/35).
        # PB_NATIVE_STUBS=all binds every stub; PB_NATIVE_STUBS=name1,name2
        # picks specific ones; PB_NO_NATIVE_STUBS=1 disables all (or a comma
        # list to subtract names from the selection).
        default_stubs = ("expf", "sincosf", "sinf", "cosf", "powf",
                         "memset", "memcpy", "memmove",
                         "strlen", "strcmp", "strncmp", "memcmp",
                         "lroundf", "llroundf", "llrintf", "lrintf",
                         "rand_r", "pthread_getspecific", "pthread_setspecific")
        sel = os.environ.get("PB_NATIVE_STUBS", "").strip()
        no = os.environ.get("PB_NO_NATIVE_STUBS", "").strip()
        if no == "1" or sel in ("none", "0"):
            enabled: set[str] = set()
        else:
            blob, offs, slots, yields = _build_arm64_stubs(YIELD_COUNTER_ADDR)
            uc.mem_write(NATIVE_BASE, blob)
            self.native_blob = blob
            uc.mem_write(YIELD_COUNTER_ADDR, struct.pack("<I", 512))
            if sel == "all":
                enabled = set(offs)
            elif sel:
                enabled = {s.strip() for s in sel.split(",") if s.strip()}
            else:
                enabled = set(default_stubs)
            if no:
                enabled -= {s.strip() for s in no.split(",") if s.strip()}
            self.native_stubs = {k: NATIVE_BASE + v for k, v in offs.items() if k in enabled}
            self._native_slow_slots = {k: v for k, v in slots.items() if k in enabled}
            self._native_yields = {k: v for k, v in yields.items() if k in enabled}
        self.heap_ptr = HEAP_BASE + 0x1000
        self.alloc_sizes: dict[int, int] = {}
        # Heap attribution (cache12+): live requested bytes per guest call site
        # (LR of the malloc/realloc/... call) so HOLD snapshots show which code
        # owns the heap. PB_HEAP_TRACE=1 dumps the top owners every ~30 s.
        self.alloc_lr: dict[int, int] = {}
        self.live_by_lr: dict[int, int] = {}
        self._fast = os.environ.get("PB_FAST", "").strip() not in ("", "0")
        self._thunk_prof_on = os.environ.get("PB_THUNK_PROF", "0").strip() not in ("", "0")
        self._opt_initprog = (not self._fast) and os.environ.get("PB_INITPROG", "1").strip() not in ("", "0")
        self._opt_pcsample = os.environ.get("PB_PC_SAMPLE", "0").strip() not in ("", "0")
        self._heap_trace = (not self._fast) and os.environ.get("PB_HEAP_TRACE", "0").strip() not in ("", "0")
        self._heap_trace_next = 0.0
        # Free-list heap: blocks are tracked by start address; freed blocks are
        # reused best-fit and coalesced with free neighbours so long sessions do
        # not exhaust the bump frontier.
        self._blk_addrs: list[int] = []          # sorted block start addresses
        self._blk_sizes: dict[int, int] = {}     # start -> usable (16-byte rounded) size
        self._free_set: set[int] = set()         # starts of free blocks
        self._free_sorted: list[tuple[int, int]] = []  # (size, addr) sorted for best-fit
        self.heap_alloc_count = 0
        self.heap_free_count = 0
        self.heap_live = 0
        self.heap_max_live = 0
        self.fake_ptr = FAKE_BASE + 0x2000
        self.data_imports: dict[str, int] = {}
        self.thunks: list[tuple[str, str]] = []  # (kind, name)
        self.thunk_index: dict[tuple[str, str], int] = {}
        # Native stubs with a slow path (large memcpy/memset/...): write the
        # address of their Python import thunk into the stub's literal pool so
        # big calls tail-call the host implementation instead of the TCG loop.
        for sname, slot in self._native_slow_slots.items():
            thunk = self.new_thunk("import", sname)
            uc.mem_write(NATIVE_BASE + slot, struct.pack("<Q", thunk))
        # Native stubs with a yield gate tail-branch to a dedicated thunk whose
        # handler yields and resumes at the stub body with all registers intact.
        self._yield_bodies: dict[str, int] = {}
        for sname, (slot, body_off) in self._native_yields.items():
            thunk = self.new_thunk("yield", sname)
            uc.mem_write(NATIVE_BASE + slot, struct.pack("<Q", thunk))
            self._yield_bodies[sname] = NATIVE_BASE + body_off
        # C++ fast guest heap (malloc/free/realloc/calloc/malloc_usable_size handled
        # directly in a64_jit.dll BRK loop with no Python callback). Default on for Dynarmic.
        # It occupies the upper part of the HEAP reservation; the Python bump heap
        # (internal strings, memalign/posix_memalign and the fast-heap overflow
        # fallback) is capped at PB_PY_HEAP_MB so the C++ heap gets the rest. The
        # loader has a ~2.1 GB transient heap peak, far above the 1408 MiB window
        # the heap used to get above SENTINEL (run11: exhausted -> fault at t=138s).
        # Stacks, SENTINEL and every other layout constant stay where they are.
        self._fast_heap = False
        self._fast_heap_range: tuple[int, int] = (0, 0)
        self.py_heap_end = HEAP_BASE + HEAP_SIZE
        self.py_heap_overflow_fast = 0
        if isinstance(uc, DynarmicUc) and os.environ.get("PB_FAST_HEAP", "1").strip() not in ("", "0"):
            try:
                py_mb = int(os.environ.get("PB_PY_HEAP_MB", "1024") or "1024")
                py_size = max(64, min(HEAP_SIZE >> 20, py_mb)) << 20
                fh_base = (HEAP_BASE + py_size + 0xFFF) & ~0xFFF
                fh_size = HEAP_BASE + HEAP_SIZE - fh_base
                if fh_size >= 0x1000_0000:
                    fh_addrs = [self.new_thunk("import", nm) for nm in
                                ("malloc", "free", "realloc", "calloc", "malloc_usable_size")]
                    uc.fastheap_config(fh_base, fh_size, fh_addrs)
                    self._fast_heap = True
                    self._fast_heap_range = (fh_base, fh_base + fh_size)
                    self.py_heap_end = fh_base
                    self.log.log("HEAP", f"C++ fast heap enabled at 0x{fh_base:x}..0x{fh_base + fh_size:x} "
                                         f"({fh_size >> 20} MiB, C++ BRK handler); Python heap capped at "
                                         f"0x{fh_base:x} ({py_size >> 20} MiB)")
            except Exception as exc:  # noqa: BLE001
                self.log.log("HEAP", f"C++ fast heap init failed, using Python heap: {exc!r}")
        self.dlsym_cache: dict[str, int] = {}
        self.files: dict[int, dict] = {}
        self.file_objs: dict[int, dict] = {}
        self.next_fd = 10
        self.jstrings: dict[int, str] = {}
        self.next_token = 0x1000
        self.jni_counts: dict[str, int] = {}
        # Fake OpenSLES object model (lazy-built at first slCreateEngine call).
        self.sl_counts: dict[str, int] = {}
        self._sl_ready = False
        self._sl_play_state = 1  # SL_PLAYSTATE_STOPPED
        self.jni_method_info: dict[int, tuple[str, str, str]] = {}
        self.import_counts: dict[str, int] = {}
        self.unimpl: set[str] = set()
        self._rand_state = 1
        self._rand_tbl = None
        self._rand_fptr = 3
        self._rand_rptr = 0
        self._sort_jobs: dict[int, dict] = {}
        self.class_tokens: dict[str, int] = {}
        self.vk_bridge = None  # opt-in runtime/vk_bridge.py (--enable-vk-bridge)
        self._load_start = time.time()
        self._load_last_draw = 0.0
        self._load_done = False
        self._load_100_time = None
        self.java_natives: dict[int, dict[str, tuple[str, int]]] = {}
        # Minimal Java object model: tokens handed to the guest for MotionEvent /
        # KeyEvent objects and the method IDs returned by GetMethodID (stable per
        # class+name+signature so cached IDs stay valid).
        self.java_objects: dict[int, dict] = {}
        self.java_obj_class: dict[int, int] = {}
        self.jni_method_ids: dict[tuple[int, str, str, str], int] = {}
        self.jni_method_cls: dict[int, int] = {}
        # Opt-in experiment override for neutral Java method returns, e.g.
        # PB_JAVA_RET="GMS_isSignedIn=1,ANDROID_GetAdViewed=1". Off by default.
        self.java_ret_override: dict[str, int] = {}
        # Diagnostics: count Java method invocations by name to see what the
        # frontend polls while sitting on the splash/spinner.
        self.java_method_counts: dict[str, int] = {}
        self.java_method_rets: dict[str, int] = {}
        for tok in os.environ.get("PB_JAVA_RET", "").split(","):
            if "=" in tok:
                k, v = tok.split("=", 1)
                try:
                    self.java_ret_override[k.strip()] = int(v.strip(), 0)
                except ValueError:
                    pass
        self.ga_handle = 0
        self.input_log_count = 0
        self.input_event_count = 0
        self.key_events: list[dict] = []
        # cooperative scheduler state
        self.threads: dict[int, Thread] = {}
        self.cur: Thread | None = None
        self.next_tid = 1
        # Recycle tid/TLS/stack slots when threads exit: the engine spawns
        # thousands of short-lived helper threads during startup and gameplay,
        # which otherwise exhaust the 256-slot TLS and stack regions.
        self.free_tids: list[int] = []
        # Unique, never-reused pthread_t handles. tid/TLS slots are recycled, so
        # deriving the handle from the tid made a stale pthread_t (saved by the
        # game before its owner thread exited) resolve to an unrelated NEW thread
        # sharing the recycled tid -> pthread_join hung forever (e.g. a thread
        # joining itself). Handles are mapped explicitly instead.
        self.next_handle = 0x100000
        self.handles: dict[int, Thread] = {}
        self.last_tid = None
        self.yielded = False
        self.mutex_owner: dict[int, int] = {}
        self.mutex_count: dict[int, int] = {}
        self.mutex_waiters: dict[int, list[Thread]] = {}
        self.rwlock_owner: dict[int, int] = {}
        self.rwlock_waiters: dict[int, list[Thread]] = {}
        self.barrier_limit: dict[int, int] = {}
        self.barrier_waiters: dict[int, list[Thread]] = {}
        self.cond_waiters: dict[int, list[Thread]] = {}
        self.join_waiters: dict[int, list[Thread]] = {}
        self.once_waiters: dict[int, list[Thread]] = {}
        self.sem_state: dict[int, int] = {}
        self.sem_waiters: dict[int, list[Thread]] = {}
        self.loopers: dict[int, dict] = {}
        self._looper_log_count = 0
        self.lib = None
        self.base = IMAGE_BASE
        self.assets_root = ROOT / "extracted" / "assets"
        self.files_dir = ROOT / ".runtime-data" / "files"
        if load_lib:
            self.lib = Elf(ROOT / "extracted" / "arm64" / "lib" / "arm64-v8a" / "libpayback3.so")
            self.load_elf(self.lib)
            self._register_fast_thunks()
            # Optional startup memory pokes: PB_POKE="0x4537a644=1,0x...=0x1234"
            poke = os.environ.get("PB_POKE", "").strip()
            if poke:
                for tok in poke.split(","):
                    tok = tok.strip()
                    if not tok or "=" not in tok:
                        continue
                    a_s, v_s = tok.split("=", 1)
                    pa = int(a_s.strip(), 16)
                    pv = int(v_s.strip(), 0)
                    if pa < IMAGE_BASE:
                        pa += IMAGE_BASE
                    uc.mem_write(pa, struct.pack("<I", pv & 0xFFFFFFFF))
                    self.log.log("POKE", f"wrote 0x{pv & 0xFFFFFFFF:x} at 0x{pa:x} (rva 0x{pa - self.base:x})")
            # Automatic WorldCache bypass (PB_AUTO_BYPASS=0 to disable).
            # The phone / APKPure 3.0.6 cache has 4647 entries (header idx14 == 0x1227)
            # while this binary expects 4715 (0x126b) -> ROAD_CheckWorldSignature asserts
            # (Road.cpp:2533). When WorldCache.bin is present in the runtime files dir:
            #  - set the "package fingerprint known" flag (0x405f33b0 = 1) and write the
            #    cache's own APK fingerprint (header +8) to 0x405f3410 (the reader compares
            #    header+8 against that global, so it must match the file exactly);
            #  - if the entry count differs from the expected 0x126b, nop the assert branch
            #    at 0x40479d94 (b.ne -> nop). If the count matches, keep the assert intact.
            if os.environ.get("PB_AUTO_BYPASS", "1").strip() not in ("", "0"):
                try:
                    wc = self.files_dir / "WorldCache.bin"
                    if wc.is_file():
                        with open(wc, "rb") as fh:
                            hdr = fh.read(0x60)
                        if len(hdr) >= 0x60 and struct.unpack_from("<I", hdr, 0)[0] == 0x43574250:
                            h = struct.unpack_from("<Q", hdr, 8)[0]
                            idx14 = struct.unpack_from("<I", hdr, 0x20 + 14 * 4)[0]
                            uc.mem_write(self.base + 0x5f33b0, b"\x01")
                            uc.mem_write(self.base + 0x5f3410, struct.pack("<Q", h))
                            self.log.log("AUTOBYPASS", f"WorldCache.bin present: hash=0x{h:016x} "
                                          f"idx14=0x{idx14:x}; flag 0x5f33b0=1, hash -> 0x5f3410")
                            if idx14 != 0x126B:
                                uc.mem_write(self.base + 0x479d94, struct.pack("<I", 0xD503201F))
                                self.log.log("AUTOBYPASS", f"entry count mismatch ({idx14} != "
                                              f"{0x126B}); nop at 0x479d94 "
                                              f"(ROAD_CheckWorldSignature assert bypassed)")
                except Exception as exc:  # noqa: BLE001
                    self.log.log("AUTOBYPASS", f"skipped: {exc!r}")
        self.setup_jni()
        # God Mode cheat layer (locks + entry patches, toggle key; NOTES 19.31).
        self.god = GodMode(self)
        self.log.log("GOD", self.god.summary())
        # PB_MENU_FIX (NOTES 19.58-19.63): after st=5, the main loop reaches
        # 0x402ed458 (x0=p1920, w1=1 -> 0x2eddf8 w2=0 -> bl 0x40329dd4 start) or
        # 0x402eddd8 (cbz w9 -> 0x402eee98 44.1 ms sleep -> 0x2ed458), then re-arms
        # flag=1 at 0x2ede14. Redirect both sites to the existing common join
        # block 0x402ede20 (after the flag re-arm and start call) with pre-verified
        # original words so the start/tick ping-pong loop cannot restart.
        self._menu_fix = os.environ.get("PB_MENU_FIX", "1").strip() not in ("", "0")
        if self._menu_fix:
            try:
                for _rva, _exp, _new in (
                    (0x2ED458, 0xAA0803E0, 0x14000272),  # b #0x402ede20
                    (0x2EDDD8, 0x34008609, 0x14000012),  # b #0x402ede20
                ):
                    _va = self.base + _rva
                    _cur = int.from_bytes(bytes(uc.mem_read(_va, 4)), "little")
                    if _cur == _exp:
                        uc.mem_write(_va, struct.pack("<I", _new))
                        try:
                            uc.ctl_remove_cache(_va, _va + 4)
                        except Exception:  # noqa: BLE001
                            pass
                        self.log.log("MENU_FIX", f"patched 0x{_va:x}: 0x{_cur:x} -> 0x{_new:x} (tb flushed)")
                    elif _cur == _new:
                        self.log.log("MENU_FIX", f"0x{_va:x} already patched")
                    else:
                        self.log.log("MENU_FIX",
                                     f"SKIP 0x{_va:x}: unexpected word 0x{_cur:x} (expected 0x{_exp:x})")
            except Exception as _mf_exc:  # noqa: BLE001
                self.log.log("MENU_FIX", f"patch error: {_mf_exc!r}")
        self._screen_trace = {"n": 0, "last": None}
        if os.environ.get("PB_TRACE_SCREEN", "").strip() not in ("", "0"):
            for _rva in (0x444890, 0x33c230, 0x329dd4):
                _pa = self.base + _rva
                uc.hook_add(UC_HOOK_CODE, self._hook_trace_screen, begin=_pa, end=_pa)
        # PB_RAMP_FIX (opt-in, post-loader-release only, zero code patches):
        # breaks the start(progress=0,target=256) -> tick(target=0, returns 0) loop.
        # 1) keep flag8b4 (0x2fec8b4) = 1 once start has completed so the outer
        #    loop cannot re-run start (which resets progress=0) before ramp/drain;
        # 2) during ramp, force x8=0 at 0x329eb8 (tick's ldrb of byte 0x42fa05ec)
        #    so target stays 0x100 and progress ramps up in 0x328058;
        # 3) once progress reaches 0x100 (or plateaus), stop forcing x8 so guest
        #    naturally sets target=0 and drains progress -> returns event 5.
        # All forcing stops permanently as soon as tick returns a nonzero event.
        # PB_RAMP_MENU_FIX_AFTER (default on with PB_RAMP_FIX): apply the exact
        # PB_MENU_FIX branch patches (0x2ED458, 0x2EDDD8 -> 0x2ede20) only AFTER
        # native menu state 0x12 has called SetScreen so current_screen != NULL
        # (standalone PB_MENU_FIX at init crashes at 0x402012e4 on cur==NULL).
        self._ramp_menu_fix_after = os.environ.get("PB_RAMP_MENU_FIX_AFTER", "1").strip() not in ("", "0")
        self._ramp_state = {"started": False, "draining": False, "done": False,
                            "ticks": 0, "max_prog": 0, "stall_ticks": 0,
                            "post_events": 0, "last_phase_drain": False,
                            "hold": os.environ.get("PB_RAMP_HOLD", "0").strip() not in ("", "0"),
                            "menu_st_entered": False, "p1920_cleared": False,
                            "menu_fix_applied": False}
        if os.environ.get("PB_RAMP_FIX", "0").strip() not in ("", "0"):
            for _rva, _cb in ((0x2ED224, self._hook_ramp_flag8b4),
                              (0x2EDE14, self._hook_ramp_started),
                              (0x329EB8, self._hook_ramp_tick_gate),
                              (0x2ED308, self._hook_ramp_tick_ret),
                              (0x2ED7BC, self._hook_ramp_st_store),
                              (0x2EAFF4, self._hook_ramp_menu_setscr),
                              (0x2EB478, self._hook_ramp_menu_tail)):
                _pa = self.base + _rva
                uc.hook_add(UC_HOOK_CODE, _cb, begin=_pa, end=_pa)
            self.log.log("RAMP", "PB_RAMP_FIX armed (soft hooks active only after loader release)")
        uc.hook_add(UC_HOOK_CODE, self._hook_thunk, begin=STUB_BASE, end=STUB_BASE + STUB_SIZE - 1)
        uc.hook_add(UC_HOOK_MEM_INVALID, self._hook_mem_invalid)
        uc.hook_add(UC_HOOK_INTR, self._hook_intr)
        uc.hook_add(UC_HOOK_INSN_INVALID, self._hook_insn_invalid)
        watch = os.environ.get("PB_WATCH_ADDR", "").strip()
        self._watch_ranges: list[tuple[int, int]] = []
        self._watch_count = 0
        if watch:
            default_len = int(os.environ.get("PB_WATCH_LEN", "8"), 0)
            for tok in watch.split(","):
                tok = tok.strip()
                if not tok:
                    continue
                if ":" in tok:
                    a_s, l_s = tok.split(":", 1)
                    wa, wl = int(a_s.strip(), 16), int(l_s.strip(), 0)
                else:
                    wa, wl = int(tok, 16), default_len
                self._watch_ranges.append((wa, wa + wl))
                # Widen the hook window: Unicorn reports the start address of wide
                # (16-byte stp) accesses, so watch a margin around the target bytes.
                uc.hook_add(UC_HOOK_MEM_WRITE, self._hook_watch,
                            begin=max(wa - 0x40, 0), end=wa + wl + 0x40)
        self.setup_regs()
        self.stopped = False
        # Optional function-entry probes: PB_PROBES="0x3a1788,0x489f44,..."
        # Addresses are ELF vaddrs (IMAGE_BASE is added automatically).
        self._probe_counts: dict[int, int] = {}
        # Optional: make the main loading function (0x3a1788) wait until the engine's
        # one-time table init thread has set its ready flag (0x4537a644).
        # Startup synchronization (enabled by default): the engine's one-time
        # lookup-table init (entry 0x50b494, ~17 min in emulation) and world generation
        # (t27) must finish before the main thread (t1) runs the loading-loop
        # signature check, otherwise ROAD_CheckWorldSignature asserts on an
        # empty record table. Set PB_WAIT_INIT=0 / PB_WAIT_WORLD=0 to disable.
        self._wait_init_hits = 0
        if os.environ.get("PB_WAIT_INIT", "1").strip() not in ("", "0"):
            wi = self.base + 0x3a1788
            uc.hook_add(UC_HOOK_CODE, self._hook_wait_init, begin=wi, end=wi)
        self._wait_world_hits = 0
        if os.environ.get("PB_WAIT_WORLD", "1").strip() not in ("", "0"):
            for wa in (self.base + 0x3a1be0, self.base + 0x3a2204):
                uc.hook_add(UC_HOOK_CODE, self._hook_wait_world, begin=wa, end=wa)
        # PB_WAIT_LOADER: the loader-manager thread (entry 0x3b9b918 in RVA terms
        # 0x39b918) fills the ObjStructure*.dat tables (globals 0x430ace68/80/88)
        # asynchronously. The main thread's loading function (0x3a1788) can return
        # before that and enter the level-start init (0x2e6d34) which dereferences
        # those tables -> NULL fault at 0x4028de24. Hold the main thread at the
        # level-start entry until the loader manager finished (hook on its normal
        # exit 0x39e66c) or at least the three ObjStructure pointers are set.
        self._loader_done = False
        self._wait_loader_hits = 0
        self._wait_loader_t0 = 0.0
        # World-thread init completion flags (cache10+): the world thread (t17)
        # calls 0x404a2144, which builds the terrain park cells (0x404feb34 sets
        # s_parkCell [0x4537a7b8]) and fills the park array [0x4537a770]. The
        # ack byte 0x4449205a is set BEFORE that call, so releasing t1 on ack
        # alone raced t11 into _TERRAIN_ParkPoint with s_parkCell == NULL
        # (assert Terrain.cpp:17773, cache9). Wait until 0x404a2144 has returned
        # (hook at 0x403d2950, instruction after the bl) and optionally until the
        # rest of the world-thread sequence has finished (hook at 0x403d2964).
        self._world_init_done = False
        self._world_init_t = 0.0
        self._world_seq_done = False
        self._world_seq_gaveup = False
        # Terrain-detail milestone (cache11+): the loader manager (t16) calls
        # 0x404f8d50 at 0x4039e360; that function loads
        # "Data/Additional/TerrainDetail.dat" via 0x402e57a4(path, out) with
        # out = 0x4537a760 (= terrain struct 0x4537a640 + 0x120), which is the
        # 512-wide byte height grid sampled by 0x404ce05c. That global is
        # written NOWHERE else in the binary (verified: 0x402e57a4 stores the
        # loaded buffer through its 2nd arg). Releasing t1 before t16 reaches
        # 0x4039e364 makes t11's terrain job read [0x4537a760] == NULL ->
        # fault at 0x404cfaac addr 0xa54d (cache10).
        self._terrain_detail_loaded = False
        if os.environ.get("PB_WAIT_LOADER", "1").strip() not in ("", "0"):
            lv = self.base + 0x2e6d34
            uc.hook_add(UC_HOOK_CODE, self._hook_wait_loader, begin=lv, end=lv)
            ld = self.base + 0x39e66c
            uc.hook_add(UC_HOOK_CODE, self._hook_loader_exit, begin=ld, end=ld)
            os_ = self.base + 0x39c8dc
            uc.hook_add(UC_HOOK_CODE, self._hook_loader_step, begin=os_, end=os_)
            wd = self.base + 0x3d2950
            uc.hook_add(UC_HOOK_CODE, self._hook_world_init_done, begin=wd, end=wd)
            wq = self.base + 0x3d2964
            uc.hook_add(UC_HOOK_CODE, self._hook_world_seq_done, begin=wq, end=wq)
            td0 = self.base + 0x39e360
            uc.hook_add(UC_HOOK_CODE, self._hook_terrain_detail_start, begin=td0, end=td0)
            td1 = self.base + 0x39e364
            uc.hook_add(UC_HOOK_CODE, self._hook_terrain_detail_done, begin=td1, end=td1)
            # Stage-by-stage loader-manager trace (PB_LM_TRACE=0 to disable):
            # every non-helper bl of 0x39b918..0x39e66c is logged (first 3 hits)
            # with elapsed time, so a slow loader shows its exact position.
            self._lm_trace = (not self._fast) and os.environ.get("PB_LM_TRACE", "1").strip() not in ("", "0")
            self._lm_counts: dict[int, int] = {}
            self._lm_t0 = time.time()
            if self._lm_trace:
                for pair in _LM_CALLS.split(","):
                    a_s, t_s = pair.split(":")
                    a, t = int(a_s, 16), int(t_s, 16)
                    self._lm_counts[a] = 0
                    uc.hook_add(UC_HOOK_CODE, self._hook_lm_stage,
                                user_data=(a, t), begin=self.base + a, end=self.base + a)
        # Optional job-queue tracing: 0x39af98 = worker blr (fn,arg), 0x39af9c =
        # worker return, 0x39b034 = enqueue signal, 0x39b0a8 = wait_all poll,
        # 0x39b0cc = wait_all released. Used to diagnose the one-time init (t17)
        # deadlock in wait_all while the loading loop waits for byte[0x4537a644].
        self._job_trace = os.environ.get("PB_JOB_TRACE", "0").strip() not in ("", "0")
        self._job_wait_counts: dict[int, int] = {}
        if self._job_trace:
            for ja, kind in ((0x39af98, "start"), (0x39af9c, "done"),
                             (0x39b034, "queue"), (0x39b0a8, "wait"),
                             (0x39b0cc, "waitdone")):
                va = self.base + ja
                uc.hook_add(UC_HOOK_CODE, self._hook_job_trace,
                            user_data=(ja, kind), begin=va, end=va)
        # Optional main-loop frame watch: 0x2f3390 is the backward branch closing
        # the ~34 KiB OrigMain frame loop (0x2eac14..0x2f3390).
        self._frame_watch = os.environ.get("PB_FRAME_WATCH", "0").strip() not in ("", "0")
        self._frame_count = 0
        if self._frame_watch:
            fa = self.base + 0x2f3390
            uc.hook_add(UC_HOOK_CODE, self._hook_frame_watch, begin=fa, end=fa)
        # PB_FRAME_COUNT=1: compteur de frames léger (sans log par frame) pour
        # mesurer les FPS dans [HOLD] (NOTES 19.58).
        # Profil par thread (NOTES 19.60) : temps d'emulation cumule + nb de slices.
        self._thr_time = {}
        self._thr_slices = {}
        self._last_thunk = {}
        # PB_NO_AUDIO=1 (NOTES 19.61) : ne plus alimenter waveOut ni tirer les callbacks
        # OpenSLES (le thread de mixage guest s'arrete -> CPU libere pour la frame).
        self._no_audio = os.environ.get("PB_NO_AUDIO", "").strip() not in ("", "0")
        self._frame_count_on = os.environ.get("PB_FRAME_COUNT", "0").strip() not in ("", "0")
        if self._frame_count_on and not self._frame_watch:
            fa = self.base + 0x2f3390
            uc.hook_add(UC_HOOK_CODE, self._hook_frame_count, begin=fa, end=fa)
        probes = os.environ.get("PB_PROBES", "").strip()
        # PB_WORLD_WATCH=1: trace every guest write to the world-thread handoff
        # byte 0x449205a (and adjacent sync words) with guest backtrace.
        self._world_watch = os.environ.get("PB_WORLD_WATCH", "").strip() == "1"
        if self._world_watch:
            uc.hook_add(UC_HOOK_MEM_WRITE, self._hook_world_sync_write,
                        begin=self.base + 0x4492058, end=self.base + 0x449205b)
        if probes:
            for tok in probes.split(","):
                tok = tok.strip()
                if not tok:
                    continue
                pa = int(tok, 16)
                if pa < IMAGE_BASE:
                    pa += IMAGE_BASE
                self._probe_counts[pa] = 0
                uc.hook_add(UC_HOOK_CODE, self._hook_probe, user_data=pa, begin=pa, end=pa)
        # PB_PROBE_REGS (NOTES 19.50): log selected register values at code
        # addresses, only when the value tuple changes (cap 120 lines/address).
        # Syntax: space-separated entries "0xRVA:x0,x23,w9" or fixed memory
        # "0xRVA:m:0x42fec930:4" (RVA:length, read as little-endian u32/u64/hex).
        self._probe_regs_counts = {}
        self._probe_regs_last = {}
        regspec = os.environ.get("PB_PROBE_REGS", "").strip()
        if regspec:
            for tok in regspec.split():
                if ":" not in tok:
                    continue
                a_s, r_s = tok.split(":", 1)
                try:
                    pa = int(a_s, 16)
                except ValueError:
                    continue
                if pa < IMAGE_BASE:
                    pa += IMAGE_BASE
                regs = [r.strip().lower() for r in r_s.split(",") if r.strip()]
                self._probe_regs_counts[pa] = 0
                self._probe_regs_last[pa] = None
                uc.hook_add(UC_HOOK_CODE, self._hook_probe_regs,
                            user_data=(pa, regs), begin=pa, end=pa)
        # Persistent init-table snapshot cache (PBS4, NOTES 19.30).
        # Default path .runtime-data/init_snap.bin; modes (PB_INIT_CACHE_MODE):
        #   auto: load if valid, else run cold and save when init ends
        #   load: only load if valid (never save)   save: always regenerate
        #   off (DEFAULT) / PB_NO_INIT_CACHE=1: disabled
        # Default is OFF on purpose: a cached run measured 2 bridge access
        # violations (vkUpdateDescriptorSets reading a stale host pointer) that
        # cold runs never show, because restored BSS pages contain host Vulkan
        # pointers from the snapshot process and the 0x50b494 init thread's own
        # heap side effects are skipped. Opt in explicitly once validated.
        # The restore is deferred to the engine's init-thread entry 0x50b494:
        # applying a late snapshot at process start makes the engine believe it
        # is already initialised (JNI_OnLoad skips RegisterNatives, lifecycle
        # silent). Applying it at that entry keeps the fresh startup state.
        self._cache_path = ""
        self._cache_mode = "off"
        self._cache_done = False
        self._cache_applied = False
        self._cache_apply_hook = None
        self._cache_save_hook = None
        self._init_tbl: dict[int, bytes] = {}
        self._init_tbl_wr = None
        self._lib_sha_cache: bytes | None = None
        if os.environ.get("PB_NO_INIT_CACHE", "0").strip() not in ("", "0"):
            mode = "off"
        else:
            mode = (os.environ.get("PB_INIT_CACHE_MODE", "") or "").strip().lower()
            if mode not in ("auto", "load", "save", "off"):
                mode = "off"
        raw_cache = os.environ.get("PB_INIT_CACHE", "").strip()
        if mode != "off":
            self._cache_mode = mode
            self._cache_path = raw_cache or str(DEFAULT_INIT_CACHE)
            cp = Path(self._cache_path)
            loaded = False
            if mode in ("auto", "load") and cp.is_file():
                why = self._init_cache_validate(cp)
                if why is None:
                    self._cache_apply_hook = uc.hook_add(
                        UC_HOOK_CODE, self._hook_cache_apply,
                        begin=self.base + 0x50b494, end=self.base + 0x50b494)
                    loaded = True
                    self.log.log("CACHE", f"snapshot {cp} valid (PBS4, lib {self._lib_sha256()[:8].hex()}) "
                                          f"-> restore at init-thread entry 0x50b494")
                else:
                    self.log.log("CACHE", f"snapshot {cp} rejected: {why}")
            if not loaded and mode in ("auto", "save"):
                self.log.log("CACHE", f"will write a fresh snapshot to {cp} when the init thread "
                                      f"finishes (0x50f350)")
                self._install_cache_save_hooks(uc)
        # Experimental init-job output cache (opt-in, off by default). The
        # 6-worker pool running the dispatcher at 0x52ef94 computes ~900
        # lookup-table jobs (~11 min in TCG). Save records each job's guest
        # writes keyed by (fn, w1, w2); load replays those writes and returns
        # from the dispatcher directly. NOTE: job writes also depend on
        # evolving global state, so the same key can produce different outputs
        # across batches; this cache is therefore not enabled by default.
        # Enable with PB_JOB_CACHE=<path> (PB_JOB_CACHE_MODE=save|load).
        self._job_cache_path = os.environ.get("PB_JOB_CACHE", "").strip()
        self._job_cache_mode = os.environ.get("PB_JOB_CACHE_MODE", "").strip()
        self._job_cache: dict[tuple[int, int, int], list[tuple[int, bytes]]] = {}
        self._job_cap: dict[int, bytearray] | None = None
        self._job_key: tuple[int, int, int] | None = None
        self._job_hits = 0
        self._job_misses = 0
        self._job_saved = 0
        self._job_wr_hook = None
        if self._job_cache_path:
            jp = Path(self._job_cache_path)
            if self._job_cache_mode != "save" and jp.exists():
                try:
                    self._job_cache = pickle.loads(lzma.decompress(jp.read_bytes()))
                    self.log.log("JOBCACHE", f"loaded {len(self._job_cache)} job outputs from {jp}")
                except Exception as exc:  # noqa: BLE001
                    self.log.log("JOBCACHE", f"load failed: {exc!r}")
            jd = self.base + 0x52ef94
            jret = self.base + 0x39af9c
            uc.hook_add(UC_HOOK_CODE, self._hook_job_entry, begin=jd, end=jd)
            uc.hook_add(UC_HOOK_CODE, self._hook_job_exit, begin=jret, end=jret)

    def _hook_job_entry(self, uc, address, size, user_data):
        x0 = uc.reg_read(UC_ARM64_REG_X0)
        try:
            fn = self.rd64(x0 + 8)
            w1 = self.rd32(x0 + 0x10)
            w2 = self.rd32(x0 + 0x14)
        except Exception:  # noqa: BLE001
            return
        key = (fn, w1, w2)
        writes = self._job_cache.get(key)
        if writes is not None and self._job_cache_mode != "save":
            for addr, data in writes:
                self.wr(addr, data)
            lr = uc.reg_read(UC_ARM64_REG_LR)
            t = self.cur
            self.save_context(t, pc=lr)
            t.state = "runnable"
            self.yielded = True
            uc.emu_stop()
            self._job_hits += 1
            return
        # Save mode (or a load-mode miss): capture the job's guest writes.
        self._job_misses += 1
        self._job_key = key
        self._job_cap = {}
        if self._job_wr_hook is None:
            # Cover guest image + low heap; excludes stacks (0xD0000000+).
            # Install only while a job runs, to avoid slowing startup.
            self._job_wr_hook = uc.hook_add(
                UC_HOOK_MEM_WRITE, self._hook_job_write,
                begin=IMAGE_BASE, end=HEAP_BASE + 0x1000_0000)

    def _hook_job_exit(self, uc, address, size, user_data):
        cap, key = self._job_cap, self._job_key
        self._job_cap = None
        self._job_key = None
        if self._job_wr_hook is not None:
            uc.hook_del(self._job_wr_hook)
            self._job_wr_hook = None
        if cap and key is not None and key not in self._job_cache:
            # Coalesce adjacent writes into contiguous runs so replay needs only
            # a handful of uc.mem_write calls instead of tens of thousands.
            runs: list[tuple[int, bytes]] = []
            for a in sorted(cap):
                b = cap[a]
                if runs and runs[-1][0] + len(runs[-1][1]) == a:
                    runs[-1] = (runs[-1][0], runs[-1][1] + bytes(b))
                else:
                    runs.append((a, bytes(b)))
            self._job_cache[key] = runs
            self._job_saved += 1
            if self._job_saved % 100 == 0:
                self._job_cache_flush()

    def _hook_job_write(self, uc, access, addr, size, value, user_data):
        if self._job_cap is not None:
            # Unicorn passes 8-byte write values as signed int64 in Python.
            data = struct.pack("<Q", value & 0xFFFF_FFFF_FFFF_FFFF)[:size]
            prev = self._job_cap.get(addr)
            if prev is None:
                self._job_cap[addr] = bytearray(data)
            else:
                prev[:len(data)] = data
        return True

    def _job_cache_flush(self):
        if not self._job_cache_path or not self._job_cache:
            return
        try:
            t0 = time.time()
            data = lzma.compress(pickle.dumps(self._job_cache, protocol=5), preset=1)
            Path(self._job_cache_path).write_bytes(data)
            self.log.log("JOBCACHE", f"saved {len(self._job_cache)} job outputs "
                                     f"({len(data)/1024:.0f} KiB, {time.time()-t0:.1f}s)")
        except Exception as exc:  # noqa: BLE001
            self.log.log("JOBCACHE", f"save failed: {exc!r}")

    # Host pointers returned by the Vulkan bridge / Win32 shims live in the
    # Windows user-space range [2^40, 2^48); guest pointers and float tables do
    # not (packed float32 pairs are >= 2^61). On restore those qwords keep the
    # fresh process's own value instead of the stale snapshot value.
    _HOST_PTR_LO = 1 << 40
    _HOST_PTR_HI = 1 << 48

    def _init_cache_regions(self):
        """Return list of (start, length) *mapped* guest regions holding init outputs."""
        # Writable image (data/rel.ro/bss) intersected with the real Unicorn
        # mappings (the ELF has unmapped gaps between segments), plus the heap
        # bump region. Reading across a gap raises UC_ERR_READ_UNMAPPED.
        img_lo = self.base + 0x5bb690
        img_hi = self.base + 0x537ec58
        out = []
        for reg in self.uc.mem_regions():
            b, e = reg[0], reg[1]
            lo, hi = max(b, img_lo), min(e + 1, img_hi)
            if lo < hi:
                out.append((lo, hi - lo))
        if self.heap_ptr > HEAP_BASE:
            out.append((HEAP_BASE, self.heap_ptr - HEAP_BASE))
        return out

    def _init_cache_alloc_state(self):
        return {
            "heap_ptr": self.heap_ptr,
            "alloc_sizes": self.alloc_sizes,
            "blk_addrs": self._blk_addrs,
            "blk_sizes": self._blk_sizes,
            "free_set": self._free_set,
            "free_sorted": self._free_sorted,
            "heap_live": self.heap_live,
            "heap_max_live": self.heap_max_live,
            "heap_alloc_count": self.heap_alloc_count,
            "heap_free_count": self.heap_free_count,
        }

    def _lib_sha256(self) -> bytes:
        if self._lib_sha_cache is None:
            p = ROOT / "extracted" / "arm64" / "lib" / "arm64-v8a" / "libpayback3.so"
            self._lib_sha_cache = hashlib.sha256(p.read_bytes()).digest()
        return self._lib_sha_cache

    def _install_cache_save_hooks(self, uc) -> None:
        """Hook the end of the init thread (0x50f350: after broadcast+unlock)
        and capture the pages written by its job functions (0x52ef94 ->
        0x39af9c) so the snapshot holds only pure lookup tables."""
        if self._cache_save_hook is not None:
            return
        mark = self.base + 0x50f350
        self._cache_save_hook = uc.hook_add(UC_HOOK_CODE, self._hook_cache_save,
                                            begin=mark, end=mark)
        self._init_tbl = {}
        self._init_tbl_wr = None
        uc.hook_add(UC_HOOK_CODE, self._hook_tbl_entry,
                    begin=self.base + 0x52ef94, end=self.base + 0x52ef94)
        uc.hook_add(UC_HOOK_CODE, self._hook_tbl_exit,
                    begin=self.base + 0x39af9c, end=self.base + 0x39af9c)

    def _init_cache_validate(self, cp: Path) -> str | None:
        """Header-only validation (fast). Returns None if the snapshot can be
        restored, else a human-readable rejection reason."""
        try:
            with open(cp, "rb") as fh:
                raw = fh.read(INIT_CACHE_HEADER_SIZE)
            hdr, why = pbs4_parse_header(raw)
            if why is not None:
                return why
            if hdr["lib_sha"] != self._lib_sha256():
                return f"lib sha256 mismatch (snapshot {hdr['lib_sha'][:8].hex()} != current {self._lib_sha256()[:8].hex()})"
            size = cp.stat().st_size
            if size != INIT_CACHE_HEADER_SIZE + hdr["comp_len"]:
                return f"file size {size} != header payload {INIT_CACHE_HEADER_SIZE + hdr['comp_len']}"
            return None
        except Exception as exc:  # noqa: BLE001
            return f"unreadable ({exc!r})"

    def _hook_cache_apply(self, uc, address, size, user_data):
        """Apply the deferred init snapshot at entry 0x50b494; on success skip
        the init thread body, on failure let the cold init run (and regenerate)."""
        if self._cache_applied:
            return
        self._cache_applied = True
        if self._cache_apply_hook is not None:
            try:
                uc.hook_del(self._cache_apply_hook)
            except Exception:  # noqa: BLE001
                pass
            self._cache_apply_hook = None
        ok = self._init_cache_restore(Path(self._cache_path))
        if not ok:
            self.log.log("CACHE", "restore failed: falling back to a cold table init"
                                  + (" (a fresh snapshot will be saved at 0x50f350)"
                                     if self._cache_mode in ("auto", "save") else ""))
            if self._cache_mode in ("auto", "save"):
                self._install_cache_save_hooks(uc)
            return
        # Return from the init thread immediately: jump to LR (its exit sentinel)
        # without executing the already-translated original entry block.
        try:
            lr = uc.reg_read(UC_ARM64_REG_LR)
            t = self.cur
            if t is not None:
                self.save_context(t, pc=lr)
                t.state = "runnable"
                self.yielded = True
                uc.emu_stop()
        except Exception:  # noqa: BLE001
            pass

    def _hook_tbl_entry(self, uc, address, size, user_data):
        if self._init_tbl_wr is None:
            # Watch guest image + low heap only while a job runs (excludes stacks).
            self._init_tbl_wr = uc.hook_add(
                UC_HOOK_MEM_WRITE, self._hook_tbl_write,
                begin=IMAGE_BASE, end=HEAP_BASE + 0x1000_0000)

    def _hook_tbl_exit(self, uc, address, size, user_data):
        if self._init_tbl_wr is not None:
            uc.hook_del(self._init_tbl_wr)
            self._init_tbl_wr = None

    def _hook_tbl_write(self, uc, access, addr, size, value, user_data):
        data = struct.pack("<Q", value & 0xFFFF_FFFF_FFFF_FFFF)[:size]
        page = addr & ~0xFFF
        off = addr & 0xFFF
        pg = self._init_tbl.get(page)
        if pg is None:
            pg = self._init_tbl[page] = bytearray(4096)
        if off + size <= 4096:
            pg[off:off + size] = data
        else:  # write crossing a page boundary (rare)
            n1 = 4096 - off
            pg[off:] = data[:n1]
            pg2 = self._init_tbl.get(page + 4096)
            if pg2 is None:
                pg2 = self._init_tbl[page + 4096] = bytearray(4096)
            pg2[:size - n1] = data[n1:]
        return True

    def _hook_cache_save(self, uc, address, size, user_data):
        if self._cache_done:
            return
        self._cache_done = True
        cp = Path(self._cache_path)
        try:
            t0 = time.time()
            # Coalesce the touched 4 KiB pages into contiguous runs. Read the
            # FULL page from guest memory at save time (not the zero-filled job
            # write buffer): PBS3's zero-filled pages wiped non-job bytes of
            # partially written pages, which was one cause of its instability.
            pages = sorted(self._init_tbl)
            runs: list[tuple[int, bytes]] = []
            for p in pages:
                try:
                    b = self.rd(p, 4096)
                except Exception:  # noqa: BLE001
                    b = bytes(self._init_tbl[p])
                if runs and runs[-1][0] + len(runs[-1][1]) == p:
                    runs[-1] = (runs[-1][0], runs[-1][1] + b)
                else:
                    runs.append((p, b))
            st = pickle.dumps(self._init_cache_alloc_state(), protocol=5)
            body = bytearray(struct.pack("<I", len(st)))
            body += st
            total = 0
            for start, data in runs:
                body += struct.pack("<QQ", start, len(data))
                body += data
                total += len(data)
            comp = zlib.compress(bytes(body), 1)
            comp_crc = zlib.crc32(comp) & 0xFFFFFFFF
            hdr = pbs4_pack_header(len(runs), self._lib_sha256(), int(time.time()),
                                   len(comp), len(body), comp_crc)
            cp.parent.mkdir(parents=True, exist_ok=True)
            tmp = cp.with_name(cp.name + ".tmp")
            with open(tmp, "wb") as fh:
                fh.write(hdr)
                fh.write(comp)
            os.replace(tmp, cp)
            self.log.log("CACHE", f"saved PBS4 snapshot to {cp} "
                                  f"({cp.stat().st_size/1048576:.1f} MB, {total/1048576:.1f} MB "
                                  f"of tables in {len(runs)} runs, lib {self._lib_sha256()[:8].hex()}, "
                                  f"{time.time()-t0:.1f}s); next launches skip the table-init phase only")
        except Exception as exc:  # noqa: BLE001
            self.log.log("CACHE", f"save failed: {exc!r}")

    def _init_cache_restore(self, cp: Path) -> bool:
        try:
            t0 = time.time()
            raw = cp.read_bytes()
            hdr, why = pbs4_parse_header(raw)
            if why is not None:
                raise ValueError(why)
            if hdr["lib_sha"] != self._lib_sha256():
                raise ValueError("lib sha256 mismatch")
            comp = raw[INIT_CACHE_HEADER_SIZE:INIT_CACHE_HEADER_SIZE + hdr["comp_len"]]
            if len(comp) != hdr["comp_len"]:
                raise ValueError("truncated payload")
            if (zlib.crc32(comp) & 0xFFFFFFFF) != hdr["comp_crc"]:
                raise ValueError("payload crc mismatch")
            body = zlib.decompress(comp)
            if len(body) != hdr["raw_len"]:
                raise ValueError(f"payload length {len(body)} != {hdr['raw_len']}")
            slen = struct.unpack_from("<I", body, 0)[0]
            state = pickle.loads(body[4:4 + slen])
            off = 4 + slen
            runs: list[tuple[int, bytes]] = []
            for _ in range(hdr["nruns"]):
                start, length = struct.unpack_from("<QQ", body, off)
                off += 16
                data = body[off:off + length]
                off += length
                if len(data) != length:
                    raise ValueError("truncated run")
                runs.append((start, data))
            # Everything validated: now apply. Never replace the live allocator
            # metadata with the snapshot's (the current run already allocated
            # live blocks on its own free lists -> overlapping allocations).
            if os.environ.get("PB_SNAP_ALLOC_STATE", "").strip() == "1":
                self.heap_ptr = state["heap_ptr"]
                self.alloc_sizes = state["alloc_sizes"]
                self._blk_addrs = state["blk_addrs"]
                self._blk_sizes = state["blk_sizes"]
                self._free_set = state["free_set"]
                self._free_sorted = state["free_sorted"]
                self.heap_live = state["heap_live"]
                self.heap_max_live = state["heap_max_live"]
                self.heap_alloc_count = state["heap_alloc_count"]
                self.heap_free_count = state["heap_free_count"]
            # BSS ranges holding HOST Vulkan handles created by the snapshot
            # process (GPU buffer/memory pools initialised at startup before the
            # 0x50b494 init thread). Restoring them brings stale host pointers
            # into this process -> access violation in the host driver (e.g.
            # vkUpdateDescriptorSets reading 0x1682DD873F0). Keep this run's
            # fresh values for these ranges instead. Override/extend with
            # PB_SNAP_KEEP="0xstart-0xend,...".
            keep: list[tuple[int, int]] = [
                (0x44288588, 0x442885d8),   # 5 pool structs {VkBuffer/VkDeviceMemory handle, guest ptr}
                (0x4457a070, 0x4457a160),   # 6 pool structs {host handle, guest ptr}
            ]
            env_keep = os.environ.get("PB_SNAP_KEEP", "").strip()
            if env_keep:
                for part in env_keep.split(","):
                    part = part.strip()
                    if "-" in part:
                        a, b = part.split("-", 1)
                        try:
                            keep.append((int(a, 0), int(b, 0)))
                        except ValueError:
                            pass
            def _in_keep(addr: int, end: int) -> bool:
                for ka, kb in keep:
                    if addr < kb and end > ka:
                        return True
                return False
            def _write_masked(start: int, data: bytes) -> int:
                """Write a restored run skipping the keep ranges; returns bytes kept."""
                kept = 0
                pos = 0
                n = len(data)
                # Walk segments between keep ranges.
                segs: list[tuple[int, int]] = []
                cur = 0
                for ka, kb in sorted(keep):
                    if kb <= start or ka >= start + n:
                        continue
                    a = max(ka, start) - start
                    b = min(kb, start + n) - start
                    if a > cur:
                        segs.append((cur, a))
                    kept += b - a
                    cur = max(cur, b)
                if cur < n:
                    segs.append((cur, n))
                for a, b in segs:
                    self.wr(start + a, data[a:b])
                    pos += b - a
                return kept
            heap_ptr_before = self.heap_ptr
            total = 0
            skipped_heap = 0
            preserved = 0
            for start, data in runs:
                # Only restore static image/BSS tables. Heap pages from the
                # snapshot run belong to different heap blocks in this run and
                # are referenced by pointers not captured in these pages.
                if start < HEAP_BASE:
                    if keep and _in_keep(start, start + len(data)):
                        kept = _write_masked(start, data)
                        preserved += kept
                        total += len(data) - kept
                        for ka, kb in keep:
                            for qa in range(max(ka, start), min(kb, start + len(data)), 8):
                                so = qa - start
                                if so + 8 <= len(data):
                                    snapv = struct.unpack_from("<Q", data, so)[0]
                                    try:
                                        curv = self.rd64(qa)
                                    except Exception:  # noqa: BLE001
                                        curv = 0
                                    if snapv != curv and (snapv >> 40 or curv >> 40):
                                        self.log.log("CACHE", f"keep 0x{qa:x}: snapshot=0x{snapv:x} -> current=0x{curv:x}")
                    else:
                        self.wr(start, data)
                        total += len(data)
                else:
                    skipped_heap += len(data)
            # Skip the 0x50b494 init thread body (return immediately) and mark flag set.
            self.wr32(self.base + 0x50b494, 0xD65F03C0)  # ret
            self.wr32(self.base + 0x537a644, 1)
            created = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(hdr["created"]))
            # Optional: also restore the heap runs written by the init jobs
            # (the lookup tables the init thread allocated on the heap and whose
            # pointers are stored in the restored BSS pages). Each run is reserved
            # as a live block at its snapshot address in this run's allocator, so
            # later allocations cannot reuse it. Skipped if it overlaps a block
            # this run already allocated before the restore point.
            heap_reserved = 0
            heap_runs_skipped = 0
            heap_runs_restored = 0
            if os.environ.get("PB_SNAP_HEAP", "0").strip() in ("1", "true", "yes", "2"):
                for start, data in runs:
                    if start < HEAP_BASE:
                        continue
                    n = len(data)
                    rounded = (n + 15) & ~15
                    clash = False
                    i0 = bisect.bisect_left(self._blk_addrs, start)
                    # block containing start
                    if i0 > 0 and self._blk_addrs[i0 - 1] + self._blk_sizes[self._blk_addrs[i0 - 1]] > start:
                        clash = True
                    if not clash and i0 < len(self._blk_addrs) and self._blk_addrs[i0] < start + rounded:
                        clash = True
                    if clash:
                        if os.environ.get("PB_SNAP_HEAP", "").strip() == "2":
                            # Experimental: overwrite the overlapping fresh block's bytes
                            # anyway (assumes deterministic startup layout -> same logical
                            # block). Allocator metadata is left untouched.
                            self.wr(start, data)
                            heap_reserved += n
                            heap_runs_restored += 1
                            continue
                        heap_runs_skipped += 1
                        if heap_runs_skipped <= 20:
                            self.log.log("CACHE", f"heap run 0x{start:x}+{n} skipped: overlaps fresh block(s) "
                                                  f"near 0x{self._blk_addrs[min(i0, len(self._blk_addrs)-1)]:x}")
                        continue
                    self.wr(start, data)
                    self._heap_block_insert(start, rounded)
                    self.alloc_sizes[start] = rounded
                    self.alloc_lr[start] = 0
                    self.live_by_lr[0] = self.live_by_lr.get(0, 0) + rounded
                    self.heap_live += rounded
                    if self.heap_live > self.heap_max_live:
                        self.heap_max_live = self.heap_live
                    if start + rounded > self.heap_ptr:
                        self.heap_ptr = start + rounded
                    heap_reserved += n
                    heap_runs_restored += 1
                self.log.log("CACHE", f"heap runs restored: {heap_runs_restored} run(s) "
                                      f"({heap_reserved/1048576:.1f} MB) reserved as live blocks, "
                                      f"{heap_runs_skipped} skipped (overlap), heap_ptr=0x{self.heap_ptr:x}, "
                                      f"live={self.heap_live/1048576:.1f} MB")
            self.log.log("CACHE", f"restored PBS4 snapshot from {cp} "
                                  f"(created {created}, lib {hdr['lib_sha'][:8].hex()}, "
                                  f"{time.time()-t0:.1f}s, {total/1048576:.1f} MB BSS written, "
                                  f"{preserved} B preserved as fresh host handles, "
                                  f"{skipped_heap/1048576:.1f} MB heap runs "
                                  f"{'restored' if heap_runs_restored else 'skipped'}, {len(runs)} runs, "
                                  f"heap_ptr_before=0x{heap_ptr_before:x}); "
                                  f"allocator preserved, init body skipped, flag set")
            self.log.log("CACHE", "note: snapshot restore is experimental (skips the 0x50b494 init "
                                  "thread side effects); if the game misbehaves run with "
                                  "PB_NO_INIT_CACHE=1 for a cold table init")
            return True
        except Exception as exc:  # noqa: BLE001
            self.log.log("CACHE", f"restore failed: {exc!r}")
            return False

    # ------------------------------------------------ PBS5 post-loader snapshot
    # Full runtime snapshot taken after the loader manager has finished, the
    # dialog has been dismissed and the world/heap are stable (NOTES 19.42).
    # Captures: mapped image/BSS regions, live heap blocks (merged), thread
    # stacks, TLS blocks and all thread contexts + allocator metadata.
    # Bridge (host Vulkan) handles are NOT serializable; restore of PBS5 is
    # therefore limited to the guest side (documented in the notes).
    def capture_post_loader_snapshot(self, path: Path) -> None:
        try:
            t0 = time.time()
            runs: list[tuple[int, bytes]] = []
            # (a) image / BSS mapped regions
            for reg in self.uc.mem_regions():
                b, e = reg[0], reg[1] + 1
                lo, hi = max(b, IMAGE_BASE), min(e, HEAP_BASE)
                if lo < hi:
                    runs.append((lo, self.rd(lo, hi - lo)))
            # (b) live heap blocks, merged when adjacent
            live = sorted(a for a in self._blk_sizes if a not in self._free_set)
            cur_a = cur_e = None
            for a in live:
                sz = self._blk_sizes[a]
                if cur_a is not None and a == cur_e:
                    cur_e = a + sz
                else:
                    if cur_a is not None:
                        runs.append((cur_a, self.rd(cur_a, cur_e - cur_a)))
                    cur_a, cur_e = a, a + sz
            if cur_a is not None:
                runs.append((cur_a, self.rd(cur_a, cur_e - cur_a)))
            # (c) thread contexts + stacks + TLS
            threads_meta = []
            for t in sorted(self.threads.values(), key=lambda x: x.tid):
                if t.ctx_buf is not None:
                    xs = struct.unpack_from("<31Q", t.ctx_buf, 0)
                    t.regs = list(xs)
                    t.sp = struct.unpack_from("<Q", t.ctx_buf, 248)[0]
                    t.pc = struct.unpack_from("<Q", t.ctx_buf, 256)[0]
                    t.nzcv = struct.unpack_from("<I", t.ctx_buf, 272)[0]
                    vs = struct.unpack_from("<64Q", t.ctx_buf, 288)
                    t.q = [(vs[2 * i + 1] << 64) | vs[2 * i] for i in range(32)]
                tm = {
                    "tid": t.tid, "handle": t.handle, "name": t.name, "regs": list(t.regs),
                    "sp": t.sp, "pc": t.pc, "nzcv": t.nzcv, "q": list(t.q), "tls": t.tls,
                    "state": t.state, "wait_kind": t.wait_kind, "wait_obj": t.wait_obj,
                    "wait_mutex": t.wait_mutex, "pending_ret": t.pending_ret,
                    "exit_sentinel": t.exit_sentinel, "retval": t.retval,
                    "specific": dict(t.specific), "looper": t.looper,
                    "looper_out": t.looper_out,
                    "entry": getattr(t, "entry", 0),
                }
                threads_meta.append(tm)
                stack_top = STACK_BASE + STACK_SIZE - (0x1000 if t.tid == 0 else t.tid * THREAD_STACK)
                lo = (t.sp - 0x20000) & ~0xFFF if t.sp else stack_top - 0x20000
                lo = max(lo, STACK_BASE + t.tid * THREAD_STACK)
                hi = min(stack_top, STACK_BASE + STACK_SIZE)
                if hi > lo:
                    runs.append((lo, self.rd(lo, hi - lo)))
                if t.tls:
                    try:
                        runs.append((t.tls, self.rd(t.tls, 0x4000)))
                    except Exception:  # noqa: BLE001
                        pass
            meta = {
                "created": int(time.time()), "lib_sha": self._lib_sha256(),
                "threads": threads_meta,
                "alloc": self._init_cache_alloc_state(),
                "next_tid": self.next_tid, "next_handle": self.next_handle,
                "wait_init_hits": self._wait_init_hits,
            }
            meta_b = zlib.compress(pickle.dumps(meta, protocol=5), 1)
            path.parent.mkdir(parents=True, exist_ok=True)
            tmp = path.with_name(path.name + ".tmp")
            payload_len = 0
            payload_raw = 0
            crc = 0
            with open(tmp, "wb") as fh:
                fh.write(b"\x00" * 128)
                fh.write(struct.pack("<Q", len(meta_b)))
                fh.write(meta_b)
                payload_len += 8 + len(meta_b)
                crc = zlib.crc32(meta_b, crc)
                for addr, data in runs:
                    comp = zlib.compress(data, 1)
                    hdr = struct.pack("<QQQ", addr, len(data), len(comp))
                    fh.write(hdr)
                    fh.write(comp)
                    payload_len += len(hdr) + len(comp)
                    payload_raw += len(data)
                    crc = zlib.crc32(comp, crc)
            comp_total = payload_len
            hdr = struct.pack("<4sIIII32sQQQIIIIQ", b"PBS5", 1, 1, 25, len(runs),
                              self._lib_sha256(), int(time.time()), comp_total,
                              payload_raw, crc & 0xFFFFFFFF, 0, 0, 0, 0)
            hdr = hdr + b"\x00" * (128 - len(hdr))
            crc_h = zlib.crc32(hdr) & 0xFFFFFFFF
            hdr = hdr[:0x50] + struct.pack("<I", crc_h) + hdr[0x54:]
            with open(tmp, "r+b") as fh:
                fh.write(hdr)
            os.replace(tmp, path)
            self.log.log("SNAP5", f"post-loader snapshot saved to {path} "
                                  f"({path.stat().st_size/1048576:.1f} MB, {payload_raw/1048576:.1f} MB raw "
                                  f"in {len(runs)} runs, {len(threads_meta)} threads, "
                                  f"heap_live={self.heap_live/1048576:.1f} MB, {time.time()-t0:.1f}s)")
        except Exception as exc:  # noqa: BLE001
            self.log.log("SNAP5", f"capture failed: {exc!r}")

    def restore_post_loader_snapshot(self, path: Path) -> bool:
        """Restore the guest side of a PBS5 snapshot (memory, allocator, threads).
        Host Vulkan handles in the restored pages are stale; bridge state is not
        restored (diagnostic only)."""
        try:
            t0 = time.time()
            with open(path, "rb") as fh:
                hdr = fh.read(128)
                magic, fmt, abi, ver, nruns, sha, created, clen, rlen, crc, chk, _, _, _ = \
                    struct.unpack("<4sIIII32sQQQIIIIQ", hdr[:100])
                if magic != b"PBS5":
                    raise ValueError("not a PBS5 snapshot")
                if sha != self._lib_sha256():
                    raise ValueError("lib sha256 mismatch")
                mlen = struct.unpack("<Q", fh.read(8))[0]
                meta = pickle.loads(zlib.decompress(fh.read(mlen)))
                runs = []
                for _ in range(nruns):
                    addr, raw_len, comp_len = struct.unpack("<QQQ", fh.read(24))
                    data = zlib.decompress(fh.read(comp_len))
                    if len(data) != raw_len:
                        raise ValueError("run length mismatch")
                    runs.append((addr, data))
            for addr, data in runs:
                self.wr(addr, data)
            st = meta["alloc"]
            self.heap_ptr = st["heap_ptr"]
            self.alloc_sizes = st["alloc_sizes"]
            self._blk_addrs = st["blk_addrs"]
            self._blk_sizes = st["blk_sizes"]
            self._free_set = st["free_set"]
            self._free_sorted = st["free_sorted"]
            self.heap_live = st["heap_live"]
            self.heap_max_live = st["heap_max_live"]
            self.heap_alloc_count = st["heap_alloc_count"]
            self.heap_free_count = st["heap_free_count"]
            self.threads = {}
            self.handles = {}
            for tm in meta["threads"]:
                t = Thread(tid=tm["tid"], handle=tm["handle"], tls=tm["tls"])
                t.name = tm["name"]; t.regs = list(tm["regs"]); t.sp = tm["sp"]
                t.pc = tm["pc"]; t.nzcv = tm["nzcv"]; t.q = list(tm["q"])
                t.state = tm["state"]; t.wait_kind = tm["wait_kind"]
                t.wait_obj = tm["wait_obj"]; t.wait_mutex = tm["wait_mutex"]
                t.pending_ret = tm["pending_ret"]; t.exit_sentinel = tm["exit_sentinel"]
                t.retval = tm["retval"]; t.specific = dict(tm["specific"])
                t.looper = tm["looper"]; t.looper_out = tm["looper_out"]
                t.entry = tm.get("entry", 0)
                self.threads[t.tid] = t
                self.handles[t.handle] = t
            self.next_tid = meta.get("next_tid", self.next_tid)
            self.next_handle = meta.get("next_handle", self.next_handle)
            self.log.log("SNAP5", f"restored PBS5 snapshot from {path} ({len(runs)} runs, "
                                  f"{len(self.threads)} threads, heap_live={self.heap_live/1048576:.1f} MB, "
                                  f"{time.time()-t0:.1f}s); guest state only, bridge handles NOT restored")
            return True
        except Exception as exc:  # noqa: BLE001
            self.log.log("SNAP5", f"restore failed: {exc!r}")
            return False

    def _hook_wait_init(self, uc, address, size, user_data):
        """PB_WAIT_INIT: park the caller at 0x3a1788 until the table-init flag is set."""
        try:
            ready = self.rd32(self.base + 0x537a644) & 0xFF
        except Exception:  # noqa: BLE001
            return
        if ready:
            self.log.log("WAIT", f"table init ready after {self._wait_init_hits} wait(s); "
                                 f"loading loop may start")
            return
        self._wait_init_hits += 1
        if self._wait_init_hits == 1 or self._wait_init_hits % 15 == 0:
            self.log.log("WAIT", f"loading loop waiting for table init (poll #{self._wait_init_hits})")
        t = self.cur
        self.save_context(t, pc=address)
        t.state = "blocked"
        t.wait_kind = "sleep"
        t.wait_obj = 0
        t.wake_time = time.time() + 1.0
        self.yielded = True
        uc.emu_stop()

    def _hook_wait_world(self, uc, address, size, user_data):
        """PB_WAIT_WORLD: park the caller at a ROAD_CheckWorldSignature call site
        until the world record table (count @0x445607c8) is populated."""
        try:
            cnt = self.rd32(self.base + 0x45607c8)
            ptr = self.rd64(self.base + 0x45607c0)
        except Exception:  # noqa: BLE001
            return
        if cnt == 0xD76B:
            self.log.log("WAITW", f"world table ready (count={cnt}, ptr=0x{ptr:x}) after "
                                  f"{self._wait_world_hits} wait(s); proceeding to check")
            return
        self._wait_world_hits += 1
        if self._wait_world_hits == 1 or self._wait_world_hits % 20 == 0:
            self.log.log("WAITW", f"waiting for world table (poll #{self._wait_world_hits}, "
                                  f"count={cnt}, ptr=0x{ptr:x})")
        # Never release t1 into ROAD_CheckWorldSignature on an incomplete table:
        # that is a guaranteed __assert2 (Road.cpp:2533). Default limit is 0
        # (wait indefinitely until the caller's own timeout); PB_WAIT_WORLD_POLLS
        # sets an explicit poll cap for diagnostics.
        max_polls = int(os.environ.get("PB_WAIT_WORLD_POLLS", "0") or "0")
        if max_polls > 0 and self._wait_world_hits > max_polls:
            self.log.log("WAITW", f"giving up after {max_polls} polls (world table never filled)")
            return
        t = self.cur
        self.save_context(t, pc=address)
        t.state = "blocked"
        t.wait_kind = "sleep"
        t.wait_obj = 0
        t.wake_time = time.time() + 1.0
        self.yielded = True
        uc.emu_stop()

    def _hook_loader_exit(self, uc, address, size, user_data):
        if not self._loader_done:
            self._loader_done = True
            self.log.log("WAITL", f"loader manager reached its normal exit (t={self.cur.name})")

    def _hook_loader_step(self, uc, address, size, user_data):
        self.log.log("WAITL", f"loader manager at ObjStructure step 0x39c8dc (t={self.cur.name})")

    def _hook_world_init_done(self, uc, address, size, user_data):
        if not self._world_init_done:
            self._world_init_done = True
            self._world_init_t = time.time()
            self.log.log("WAITL", f"world thread finished 0x404a2144 (t={self.cur.name}); "
                                  f"park cells / terrain init built")

    def _hook_world_seq_done(self, uc, address, size, user_data):
        if not self._world_seq_done:
            self._world_seq_done = True
            self.log.log("WAITL", f"world thread finished its whole init sequence (t={self.cur.name})")

    def _hook_terrain_detail_start(self, uc, address, size, user_data):
        self.log.log("WAITL", f"loader manager entering terrain-detail loader 0x404f8d50 (t={self.cur.name})")

    def _hook_terrain_detail_done(self, uc, address, size, user_data):
        if not self._terrain_detail_loaded:
            self._terrain_detail_loaded = True
            try:
                hp = self.rd64(self.base + 0x537a760)
            except Exception:  # noqa: BLE001
                hp = 0
            self.log.log("WAITL", f"terrain-detail loader returned (t={self.cur.name}); "
                                  f"height grid [0x4537a760]=0x{hp:x}")

    def _hook_lm_stage(self, uc, address, size, user_data):
        a, t = user_data
        n = self._lm_counts.get(a, 0) + 1
        self._lm_counts[a] = n
        if n <= 3:
            self.log.log("LM", f"stage 0x{a:x} -> bl 0x{t:x} (hit#{n}, t={self.cur.name}, "
                               f"+{time.time() - self._lm_t0:.0f}s)")

    def _hook_wait_loader(self, uc, address, size, user_data):
        """PB_WAIT_LOADER: park the main thread at level-start init until the
        loader manager (entry 0x39b918) and the world thread (entry 0x3d28cc)
        have finished their init work.
        Release condition (cache11+): the loader manager reached its normal exit
        (0x39e66c) AND the world thread returned from 0x404a2144 (hook 0x3d2950)
        AND its sequence finished (0x3d2964, capped by PB_WAIT_WORLDSEQ_MAXS).
        History: releasing on the 3 pointers alone crashed at 0x4034c850
        (0x430ace90 still NULL, cache6); waiting only for the loader exit parked
        t1 forever (cache7/8); releasing on ack alone raced t11 into
        _TERRAIN_ParkPoint with s_parkCell NULL (assert Terrain.cpp:17773, cache9);
        releasing on ack + world-thread init without the loader manager exit
        raced t11's terrain job into 0x404ce05c with the height grid
        [0x4537a760] still NULL (fault 0x404cfaac addr 0xa54d, cache10) because
        t16 only loads Data/Additional/TerrainDetail.dat into that global at
        0x4039e360 (inside 0x404f8d50). From cache11 on, the release requires
        the loader manager's normal exit (0x39e66c) AND the world-thread init
        (0x404a2144 returned, sequence done or PB_WAIT_WORLDSEQ_MAXS elapsed)."""
        try:
            op = self.rd64(self.base + 0x30ace68)
            op2 = self.rd64(self.base + 0x30ace80)
            op3 = self.rd64(self.base + 0x30ace88)
            op4 = self.rd64(self.base + 0x30ace90)
            ack = self.rd(self.base + 0x449205a, 1)[0]
        except Exception:  # noqa: BLE001
            return
        now = time.time()
        stage2_ok = self._world_seq_done
        if not stage2_ok and self._world_init_done:
            seq_max = float(os.environ.get("PB_WAIT_WORLDSEQ_MAXS", "300") or "300")
            if seq_max > 0 and (now - self._world_init_t) > seq_max:
                stage2_ok = True
                if not self._world_seq_gaveup:
                    self._world_seq_gaveup = True
                    self.log.log("WAITL", f"world-thread sequence still running {seq_max:.0f}s after "
                                          f"0x404a2144 returned; proceeding without waiting for it")
        if self._loader_done and self._world_init_done and stage2_ok:
            lr = uc.reg_read(UC_ARM64_REG_LR)
            sp = uc.reg_read(UC_ARM64_REG_SP)
            if not getattr(self, "_loader_released", False):
                self._loader_released = True
                self._loader_release_t = now
                self.log.log("WAITL", f"loader ready (done={self._loader_done}, "
                                      f"obj=0x{op:x}/0x{op2:x}/0x{op3:x}, objarr=0x{op4:x}, "
                                      f"ack={ack}, world_init={self._world_init_done}, "
                                      f"world_seq={self._world_seq_done}, "
                                      f"terrain_detail={self._terrain_detail_loaded}) "
                                      f"after {self._wait_loader_hits} wait(s); proceeding to level init")
            else:
                rh = getattr(self, "_post_rel_entry_n", 0) + 1
                self._post_rel_entry_n = rh
                if rh <= 20 or rh % 60 == 0:
                    self.log.log("WAITL", f"re-entry 0x2e6d34 #{rh} thread={self.cur.name} "
                                          f"lr_rva=0x{lr - self.base:x} sp=0x{sp:x}")
            return
        self._wait_loader_hits += 1
        if not getattr(self, "_wait_loader_t0", 0.0):
            self._wait_loader_t0 = now
        if self._wait_loader_hits == 1 or self._wait_loader_hits % 20 == 0:
            self.log.log("WAITL", f"holding t1 before level init (poll #{self._wait_loader_hits}, "
                                  f"obj=0x{op:x}/0x{op2:x}/0x{op3:x}, objarr=0x{op4:x}, ack={ack}, "
                                  f"done={self._loader_done}, world_init={self._world_init_done}, "
                                  f"world_seq={self._world_seq_done}, "
                                  f"terrain_detail={self._terrain_detail_loaded})")
        max_polls = int(os.environ.get("PB_WAIT_LOADER_POLLS", "0") or "0")
        if max_polls > 0 and self._wait_loader_hits > max_polls:
            self.log.log("WAITL", f"giving up after {max_polls} polls (loader never finished)")
            return
        max_s = float(os.environ.get("PB_WAIT_LOADER_MAXS", "2400") or "2400")
        if max_s > 0 and (now - self._wait_loader_t0) > max_s:
            self.log.log("WAITL", f"giving up after {max_s:.0f}s of waiting (loader still not done: "
                                  f"obj=0x{op:x}/0x{op2:x}/0x{op3:x}, objarr=0x{op4:x}); "
                                  f"proceeding anyway")
            return
        t = self.cur
        self.save_context(t, pc=address)
        t.state = "blocked"
        t.wait_kind = "sleep"
        t.wait_obj = 0
        t.wake_time = time.time() + 1.0
        self.yielded = True
        uc.emu_stop()

    def _hook_trace_screen(self, uc, address, size, user_data):
        try:
            st = self._screen_trace
            st["n"] += 1
            n = st["n"]
            lr = uc.reg_read(UC_ARM64_REG_LR)
            x0 = uc.reg_read(UC_X[0])
            rva = address - self.base
            if rva == 0x444890:
                t = self.rd32(x0 + 0x10) if x0 else -1
                tag = "setscr"
            elif rva == 0x329dd4:
                t = -3
                tag = "loadfn"
            else:
                t = -2
                tag = "f33c230"
            cur = self.rd64(self.base + 0x44bbe90)
            w1 = uc.reg_read(UC_X[1]) & 0xFFFFFFFF
            w2 = uc.reg_read(UC_X[2]) & 0xFFFFFFFF
            key = (tag, x0, t, lr, w1, w2, cur)
            if key != st["last"] or (n % 50 == 0):
                st["last"] = key
                if n <= 800 or (n % 50 == 0):
                    self.log.log("SCREEN", f"#{n} {tag} x0=0x{x0:x} type={t} w1={w1} w2={w2} "
                                          f"cur=0x{cur:x} lr_rva=0x{lr - self.base:x} thread={self.cur.name}")
        except Exception as exc:  # noqa: BLE001
            self.log.log("SCREEN", f"err {exc!r}")

    def _ramp_common(self):
        r = self._ramp_state
        if not getattr(self, "_loader_released", False) or not self.base + 0x30560f0:
            return None
        try:
            r["prog"] = self.rd32(self.base + 0x30560f0)
            r["tgt"] = self.rd32(self.base + 0x5dec04)
            r["cur"] = self.rd64(self.base + 0x44bbe90)
            r["act"] = self.rd64(self.base + 0x44bbe88)
            r["st"] = self.rd32(self.base + 0x2fec930)
            r["evvar"] = self.rd32(self.base + 0x3056124)
        except Exception:  # noqa: BLE001
            return None
        return r

    def _hook_ramp_flag8b4(self, uc, address, size, user_data):
        if not getattr(self, "_loader_released", False):
            return
        r = self._ramp_state
        if r["menu_st_entered"] and self._ramp_menu_fix_after:
            try:
                if self.rd32(self.base + 0x2fec8b4) != 0:
                    self.wr32(self.base + 0x2fec8b4, 0)
                if self.rd64(self.base + 0x3001920) != 0:
                    self.wr64(self.base + 0x3001920, 0)
            except Exception:  # noqa: BLE001
                pass
            return
        if r["started"] and not r["done"]:
            try:
                if self.rd32(self.base + 0x2fec8b4) != 1:
                    self.wr32(self.base + 0x2fec8b4, 1)
            except Exception:  # noqa: BLE001
                pass

    def _hook_ramp_started(self, uc, address, size, user_data):
        if not getattr(self, "_loader_released", False):
            return
        r = self._ramp_state
        r["started"] = True
        if not r["done"] and (r["ticks"] < 4 or r["ticks"] % 64 == 0):
            try:
                self.log.log("RAMP", f"start completed prog={self.rd32(self.base + 0x30560f0)} "
                                      f"tgt={self.rd32(self.base + 0x5dec04)}")
            except Exception:  # noqa: BLE001
                pass

    def _hook_ramp_tick_gate(self, uc, address, size, user_data):
        if not getattr(self, "_loader_released", False):
            return
        r = self._ramp_common()
        if r is None or r["done"] or not r["started"]:
            return
        prog = r["prog"]
        if prog > r["max_prog"]:
            r["max_prog"] = prog
            r["stall_ticks"] = 0
        else:
            r["stall_ticks"] += 1
        if prog >= 0x100 or (r["max_prog"] > 0 and r["stall_ticks"] > 80):
            r["draining"] = True
        if (r.get("hold") and r["max_prog"] >= 0x100
                and not getattr(self, "_menu_input_seen", False)):
            # PB_RAMP_HOLD: keep the title menu up (no fade-out) until the
            # first real input arrives, then let the normal ramp drain run.
            r["draining"] = False
        phase_switched = r["draining"] != r["last_phase_drain"]
        r["last_phase_drain"] = r["draining"]
        if not r["draining"]:
            uc.reg_write(UC_X[8], 0)
        r["ticks"] += 1
        if r["ticks"] <= 8 or r["ticks"] % 16 == 0 or phase_switched or r["draining"]:
            self.log.log("RAMP", f"tick#{r['ticks']} phase={'drain' if r['draining'] else 'ramp'} "
                                 f"prog={prog} tgt={r['tgt']} max={r['max_prog']} evvar={r['evvar']} "
                                 f"st=0x{r['st']:x} cur=0x{r['cur']:x} act=0x{r['act']:x}")

    def _hook_ramp_tick_ret(self, uc, address, size, user_data):
        if not getattr(self, "_loader_released", False):
            return
        r = self._ramp_state
        if not r["started"]:
            return
        try:
            ev = uc.reg_read(UC_X[0]) & 0xFFFFFFFF
        except Exception:  # noqa: BLE001
            return
        if not r["done"]:
            if ev != 0:
                r["done"] = True
                m = self._ramp_common() or r
                self.log.log("RAMP", f"NONZERO EVENT w0=0x{ev:x} after {r['ticks']} ticks "
                                     f"prog={m.get('prog')} tgt={m.get('tgt')} evvar={m.get('evvar')} "
                                     f"st=0x{m.get('st', 0):x} cur=0x{m.get('cur', 0):x} "
                                     f"act=0x{m.get('act', 0):x} -> ramp forcing OFF")
                if (os.environ.get("PB_RAMP_PATCH_AT_DONE", "0").strip() not in ("", "0")
                        and not r.get("menu_fix_at_done")):
                    r["menu_fix_at_done"] = True
                    try:
                        for _rva, _exp, _new in (
                            (0x2ED458, 0xAA0803E0, 0x14000272),  # b #0x402ede20
                            (0x2EDDD8, 0x34008609, 0x14000012),  # b #0x402ede20
                        ):
                            _va = self.base + _rva
                            _cur = self.rd32(_va)
                            if _cur == _exp:
                                uc.mem_write(_va, struct.pack("<I", _new))
                                try:
                                    uc.ctl_remove_cache(_va, _va + 4)
                                except Exception:  # noqa: BLE001
                                    pass
                                self.log.log("MENU_FIX", f"ramp-done patch 0x{_va:x}: 0x{_cur:x} -> 0x{_new:x}")
                            elif _cur == _new:
                                self.log.log("MENU_FIX", f"ramp-done 0x{_va:x} already patched")
                            else:
                                self.log.log("MENU_FIX", f"ramp-done SKIP 0x{_va:x}: word 0x{_cur:x}")
                    except Exception as exc:  # noqa: BLE001
                        self.log.log("MENU_FIX", f"ramp-done patch error: {exc!r}")
        elif r["post_events"] < 30:
            r["post_events"] += 1
            m = self._ramp_common() or r
            self.log.log("RAMP", f"post-done tick ret w0=0x{ev:x} prog={m.get('prog')} tgt={m.get('tgt')} "
                                 f"st=0x{m.get('st', 0):x} cur=0x{m.get('cur', 0):x} act=0x{m.get('act', 0):x}")

    def _hook_ramp_st_store(self, uc, address, size, user_data):
        """At 0x2ed7bc (str w23 -> st): when tick emits event 5 while current_screen
        is still NULL, the natural state-5 default path returns to state 0 and lets
        the engine fade the title screen out and enter the mission. Redirecting to
        0x12 instead switches to the unpopulated 0x444fb0a8 screen and stays black,
        so that redirect is opt-in via PB_RAMP_MENU_ST (e.g. "0x12")."""
        if not getattr(self, "_loader_released", False):
            return
        r = self._ramp_state
        try:
            w23 = uc.reg_read(UC_X[23]) & 0xFFFFFFFF
            if w23 != 5:
                return
            cur = self.rd64(self.base + 0x44bbe90)
            mst_s = os.environ.get("PB_RAMP_MENU_ST", "0").strip()
            mst = int(mst_s, 0) if mst_s else 0
            if mst and cur == 0 and not r["menu_st_entered"]:
                uc.reg_write(UC_X[23], mst)
                self.log.log("RAMP", f"event 5 with cur=0 -> redirect st 5 -> 0x{mst:x} "
                                     f"(native menu state handler)")
        except Exception as exc:  # noqa: BLE001
            self.log.log("RAMP", f"st_store hook err {exc!r}")

    def _hook_ramp_menu_setscr(self, uc, address, size, user_data):
        if not getattr(self, "_loader_released", False):
            return
        r = self._ramp_state
        r["menu_st_entered"] = True
        try:
            self.log.log("RAMP", f"native menu state 0x12 executing SetScreen(0x{x0:x})" if (x0 := uc.reg_read(UC_X[0])) else "native menu state SetScreen")
        except Exception:  # noqa: BLE001
            pass

    def _hook_ramp_menu_tail(self, uc, address, size, user_data):
        """At 0x2eb478 (st=0 reset in state-0x12 tail): clear p1920 (0x43001920) so
        the outer loop stops requesting a fresh loading start() and runs normal frames."""
        if not getattr(self, "_loader_released", False):
            return
        r = self._ramp_state
        if r["menu_st_entered"] and not r["p1920_cleared"]:
            r["p1920_cleared"] = True
            try:
                self.wr64(self.base + 0x3001920, 0)
                self.log.log("RAMP", f"cleared p1920=0 after menu state 0x12; "
                                     f"cur=0x{self.rd64(self.base + 0x44bbe90):x} "
                                     f"act=0x{self.rd64(self.base + 0x44bbe88):x} "
                                     f"fb30={self.rd(self.base + 0x2fafb30, 1)[0]}")
            except Exception as exc:  # noqa: BLE001
                self.log.log("RAMP", f"clear p1920 err {exc!r}")
        if r["menu_st_entered"] and self._ramp_menu_fix_after and not r["menu_fix_applied"]:
            try:
                cur = self.rd64(self.base + 0x44bbe90)
                if cur == 0:
                    self.log.log("RAMP", "delayed MENU_FIX deferred: current_screen still NULL")
                    return
                for _rva, _exp, _new in (
                    (0x2ED458, 0xAA0803E0, 0x14000272),  # b #0x402ede20
                    (0x2EDDD8, 0x34008609, 0x14000012),  # b #0x402ede20
                ):
                    _va = self.base + _rva
                    _cur = self.rd32(_va)
                    if _cur == _exp:
                        uc.mem_write(_va, struct.pack("<I", _new))
                        try:
                            uc.ctl_remove_cache(_va, _va + 4)
                        except Exception:  # noqa: BLE001
                            pass
                        self.log.log("MENU_FIX", f"delayed patch 0x{_va:x}: 0x{_cur:x} -> 0x{_new:x} (tb flushed)")
                    elif _cur == _new:
                        self.log.log("MENU_FIX", f"delayed 0x{_va:x} already patched")
                    else:
                        self.log.log("MENU_FIX",
                                     f"delayed SKIP 0x{_va:x}: word 0x{_cur:x} (expected 0x{_exp:x})")
                        return
                self.wr32(self.base + 0x2fec8b4, 0)
                self.wr64(self.base + 0x3001920, 0)
                r["menu_fix_applied"] = True
                self.log.log("MENU_FIX", f"delayed MENU_FIX active with current_screen=0x{cur:x}; "
                                         f"flag8b4=0 p1920=0 locked per outer pass")
            except Exception as exc:  # noqa: BLE001
                self.log.log("MENU_FIX", f"delayed patch error: {exc!r}")

    def _hook_probe_regs(self, uc, address, size, user_data):
        pa, regs = user_data
        c = self._probe_regs_counts.get(pa, 0)
        if c >= 120:
            return
        parts = []
        key = []
        for r in regs:
            try:
                if r.startswith("x") and r[1:].isdigit():
                    idx = int(r[1:])
                    v = uc.reg_read(UC_X[idx])
                    parts.append(f"{r}=0x{v:x}")
                    key.append(v)
                elif r.startswith("w") and r[1:].isdigit():
                    idx = int(r[1:])
                    v = uc.reg_read(UC_X[idx]) & 0xFFFFFFFF
                    sv = v - (1 << 32) if v & 0x80000000 else v
                    parts.append(f"{r}=0x{v:x}({sv})")
                    key.append(v)
                elif r.startswith("m:") and r.count(":") == 2:
                    _, a_s, l_s = r.split(":")
                    a = int(a_s, 16)
                    if a < IMAGE_BASE:
                        a += IMAGE_BASE
                    ln = int(l_s, 0)
                    try:
                        raw = self.rd(a, ln)
                    except Exception:  # noqa: BLE001
                        raw = b""
                    if ln == 4 and len(raw) == 4:
                        v = int.from_bytes(raw, "little")
                        parts.append(f"[0x{a - self.base:x}]={v}(0x{v:x})")
                        key.append(v)
                    else:
                        parts.append(f"[0x{a - self.base:x}]={raw.hex()}")
                        key.append(raw)
            except Exception:  # noqa: BLE001
                parts.append(f"{r}=?")
        keyt = tuple(key)
        if keyt == self._probe_regs_last.get(pa):
            return
        self._probe_regs_last[pa] = keyt
        self._probe_regs_counts[pa] = c + 1
        lr = uc.reg_read(UC_ARM64_REG_LR)
        self.log.log("PRBREG", f"0x{pa - self.base:x} hit#{c + 1} thread={self.cur.name} "
                               f"lr_rva=0x{lr - self.base:x} " + " ".join(parts))

    def _hook_probe(self, uc, address, size, user_data):
        pa = user_data
        c = self._probe_counts.get(pa, 0) + 1
        self._probe_counts[pa] = c
        if c <= 40:
            t = self.cur
            lr = uc.reg_read(UC_ARM64_REG_LR)
            bt = ""
            if os.environ.get("PB_PROBE_BT", "0").strip() not in ("", "0"):
                try:
                    bt = f" bt: {self._backtrace()}"
                except Exception:  # noqa: BLE001
                    bt = ""
            self.log.log("PROBE", f"0x{pa - self.base:x} hit#{c} thread={t.name} "
                                  f"x0=0x{self.x(0):x} x1=0x{self.x(1):x} x2=0x{self.x(2):x} "
                                  f"lr=0x{lr:x} ({self.describe(lr)}){bt}")

    def _hook_job_trace(self, uc, address, size, user_data):
        rva, kind = user_data
        t = self.cur
        q = 0x44287448  # VA (adrp 0x44287000 + 0x448), NOT RVA
        try:
            pend = self.rd32(q + 0x1098)
            act = self.rd32(q + 0x109c)
            out = self.rd32(q + 0x1094)
            head = self.rd32(q + 0x1090)
            wr = self.rd32(q + 0x108c)
        except Exception:  # noqa: BLE001
            pend = act = out = head = wr = -1
        cnt = self._job_wait_counts.get(rva, 0) + 1
        self._job_wait_counts[rva] = cnt
        name = t.name if t else "?"
        if kind == "wait" and cnt > 20 and cnt % 25 != 0:
            return
        if kind == "start":
            fn = uc.reg_read(UC_X[22])
            arg = uc.reg_read(UC_X[20])
            extra = f"fn=0x{fn:x} ({self.describe(fn)}) arg=0x{arg:x}"
        elif kind == "queue":
            fn = uc.reg_read(UC_X[21])
            arg = uc.reg_read(UC_X[20])
            extra = f"enq fn=0x{fn:x} ({self.describe(fn)}) arg=0x{arg:x}"
        elif kind == "done":
            extra = f"x0=0x{uc.reg_read(UC_ARM64_REG_X0):x}"
        else:
            extra = ""
        t0 = getattr(self, "_job_t0", None)
        if t0 is None:
            t0 = self._job_t0 = time.time()
        self.log.log("JOBTRACE", f"t={time.time() - t0:.1f}s {kind} by {name} #{cnt} "
                                 f"pend={pend} act={act} out={out} head={head} wr={wr} {extra}")

    def _hook_frame_count(self, uc, address, size, user_data):
        self._frame_count += 1

    def _hook_frame_watch(self, uc, address, size, user_data):
        self._frame_count += 1
        if self._frame_count % 30 != 0:
            return
        try:
            def _w32(off: int) -> int:
                return self.rd32(off)
            def _b(off: int) -> int:
                return self.rd(off, 1)[0]
            self.log.log("FRAMEW", f"frame#{self._frame_count} "
                         f"state5cd690={_w32(0x405cd690)} gate5dcbf8={_w32(0x405dcbf8)} "
                         f"ready5a644={_b(0x4537a644)} wcnt={_w32(0x45607c8)} "
                         f"onlinePerm={_b(0x5e6790)} flag5d650c={_b(0x5d650c)} "
                         f"cloudSaveBusy={_b(0x405f33c5)} "
                         f"mode44920d8={_w32(0x44920d8)} "
                         f"f42f15fd8={_b(0x42f15fd8)} f42f1603c={_w32(0x42f1603c)} "
                         f"state5de770={_w32(0x405de770)} b42fec89c={_b(0x42fec89c)}")
        except Exception as exc:  # noqa: BLE001
            self.log.log("FRAMEW", f"err: {exc!r}")

    def _hook_world_sync_write(self, uc, access, addr, size, value, user_data):
        rel = addr - self.base
        v = value & ((1 << (size * 8)) - 1)
        self.log.log("WWATCH",
                     f"write[{size}] off=0x{rel:x} (byte05a={addr <= self.base + 0x449205a < addr + size}) "
                     f"val=0x{v:x} thread={self.cur.name if self.cur else '?'} "
                     f"pc=0x{uc.reg_read(UC_ARM64_REG_PC):x} bt={self._backtrace(10)}", 200)

    def _waitgraph_dump(self, log):
        """Log exact join/mutex dependency edges for all blocked threads."""
        by_tid = {t.tid: t for t in self.threads.values()}
        edges = []
        for t in sorted(self.threads.values(), key=lambda x: x.tid):
            if t.state != "blocked":
                continue
            wk = t.wait_kind or ""
            info = f"{t.name}({wk}@0x{t.pc:x})"
            if wk == "join":
                tgt = next((x for x in self.handles.values()
                            if x.tid == t.wait_obj and x.state != "done"), None)
                info += f" -> join_tid={t.wait_obj}" + (
                    f"({tgt.name} start=0x{tgt.start - self.base:x})" if tgt and getattr(tgt, "start", None)
                    else "")
            elif wk == "mutex":
                oh = self._mutex_get(t.wait_obj)[0] or None
                ot = self.handles.get(oh) if oh else None
                info += f" -> mutex=0x{t.wait_obj:x} owner=" + (
                    f"{ot.name}(start=0x{ot.start - self.base:x})" if ot and getattr(ot, "start", None)
                    else (f"handle=0x{oh:x}" if oh else "none"))
            elif wk == "cond":
                mo = (self._mutex_get(t.wait_mutex)[0] or None) if t.wait_mutex else None
                info += f" cv=0x{t.wait_obj:x}" + (f" reacq_mutex_owner=0x{mo:x}" if mo else "")
            edges.append(info)
        log.log("WAITGRAPH", f"{len(edges)} blocked: " + " | ".join(edges[:50]))

    def _backtrace(self, max_frames: int = 24) -> str:
        """Walk the guest x29 frame-pointer chain for diagnostics."""
        uc = self.uc
        out = []
        try:
            fp = uc.reg_read(UC_ARM64_REG_FP)
            lr = uc.reg_read(UC_ARM64_REG_LR)
        except Exception:  # noqa: BLE001
            return ""
        out.append(f"lr=0x{lr:x}({self.describe(lr)})")
        seen = set()
        for _ in range(max_frames):
            if fp == 0 or fp in seen or fp & 7:
                break
            seen.add(fp)
            if not (STACK_BASE <= fp < STACK_BASE + STACK_SIZE):
                break
            try:
                nxt = self.rd64(fp)
                ret = self.rd64(fp + 8)
            except Exception:  # noqa: BLE001
                break
            if not (IMAGE_BASE <= ret < IMAGE_BASE + 0x8000000):
                break
            out.append(f"0x{ret - self.base:x}({self.describe(ret)})")
            if nxt <= fp:
                break
            fp = nxt
        return " <- ".join(out)

    # ------------------------------------------------------------------ ELF
    def load_elf(self, elf: Elf) -> None:
        uc = self.uc
        ranges = []
        for vaddr, _, _, memsz in elf.segments():
            ranges.append((page_down(self.base + vaddr), page_up(self.base + vaddr + memsz)))
        ranges.sort()
        merged = []
        for lo, hi in ranges:
            if merged and lo <= merged[-1][1]:
                merged[-1] = (merged[-1][0], max(merged[-1][1], hi))
            else:
                merged.append((lo, hi))
        for lo, hi in merged:
            uc.mem_map(lo, hi - lo, UC_PROT_ALL)
        for vaddr, off, filesz, memsz in elf.segments():
            if filesz:
                uc.mem_write(self.base + vaddr, elf.data[off:off + filesz])

        # Apply Android RELR packed relative relocations (each listed word += load bias).
        relr_count = 0
        loc = None
        for entry in elf.relr:
            if (entry & 1) == 0:
                loc = entry
                if loc:
                    w = struct.unpack("<Q", bytes(uc.mem_read(self.base + loc, 8)))[0]
                    uc.mem_write(self.base + loc, struct.pack("<Q", (w + self.base) & MASK64))
                    relr_count += 1
            else:
                for bit in range(1, 64):
                    if entry & (1 << bit):
                        wloc = loc + bit * 8
                        w = struct.unpack("<Q", bytes(uc.mem_read(self.base + wloc, 8)))[0]
                        uc.mem_write(self.base + wloc, struct.pack("<Q", (w + self.base) & MASK64))
                        relr_count += 1
                loc += 63 * 8

        def resolve(name: str) -> int:
            if name in elf.export:
                return self.base + elf.export[name][0]
            if name in self.native_stubs:
                return self.native_stubs[name]
            typ = elf.undef.get(name, 2)
            if typ == 1:  # OBJECT
                return self._data_import(name)
            return self.new_thunk("import", name)

        for r_off, r_type, r_sym, r_add in elf.rela:
            where = self.base + r_off
            if r_type == 1027:  # RELATIVE
                uc.mem_write(where, struct.pack("<Q", self.base + r_add))
            elif r_type in (1025, 1026, 257, 1024):  # GLOB_DAT, JUMP_SLOT, ABS64, COPY
                if r_sym == 0:
                    val = self.base + r_add
                else:
                    name = elf.symbols[r_sym][0] if r_sym < len(elf.symbols) else ""
                    val = resolve(name)
                uc.mem_write(where, struct.pack("<Q", val & 0xFFFFFFFFFFFFFFFF))
            elif r_type == 1032:  # IRELATIVE
                val = self.base + r_add
                uc.mem_write(where, struct.pack("<Q", val))
                self.log.log("RELOC", f"IRELATIVE at 0x{where:x} -> resolver 0x{val:x} (not resolved, called directly)")
        self.log.log("LOAD", f"{elf.path.name}: mapped at 0x{self.base:x}, "
                              f"{len(elf.rela)} RELA entries, {relr_count} RELR relative entries applied, "
                              f"{len(elf.export)} defined symbols, {len(elf.undef)} undefined")

    def _data_import(self, name: str) -> int:
        if name not in self.data_imports:
            addr = self.fake_ptr
            self.fake_ptr += 0x1000
            self.data_imports[name] = addr
            self.log.log("IMPORT", f"data object '{name}' -> 0x{addr:x}")
        return self.data_imports[name]

    # --------------------------------------------------------------- thunks
    def new_thunk(self, kind: str, name: str) -> int:
        key = (kind, name)
        if key in self.thunk_index:
            return STUB_BASE + self.thunk_index[key] * 16
        idx = len(self.thunks)
        if idx * 16 + 16 > STUB_SIZE:
            raise RuntimeError("out of thunk space")
        self.thunks.append(key)
        self.thunk_index[key] = idx
        addr = STUB_BASE + idx * 16
        self.uc.mem_write(addr, RET_A64)
        return addr

    def register_vk_fast(self) -> None:
        """Route vk* import thunks directly to vk_bridge.dll in C++ (no Python)."""
        uc = self.uc
        vb = getattr(self, "vk_bridge", None)
        if not isinstance(uc, DynarmicUc) or vb is None or not getattr(vb, "native", False):
            return
        if os.environ.get("PB_VK_FAST", "1").strip() in ("", "0"):
            return
        if os.environ.get("PB_VK_LR", "").strip() not in ("", "0"):
            return
        fda = getattr(vb, "_vk_dispatch_args", None)
        fd = getattr(vb, "_vk_dispatch", None)
        if fda is None and fd is None:
            return
        entries = [(STUB_BASE + i * 16, name)
                   for i, (kind, name) in enumerate(self.thunks)
                   if kind == "import" and name.startswith("vk")]
        if not entries:
            return
        uc.set_vk_dispatch(
            ctypes.cast(fd, ctypes.c_void_p).value if fd is not None else 0,
            ctypes.cast(fda, ctypes.c_void_p).value if fda is not None else 0,
            entries)
        self.log.log("VKBRIDGE", f"C++ fast vk thunks registered: {len(entries)} symbols")

    def _register_fast_thunks(self) -> None:
        """Register hot imported math thunks for the C++ native fast path."""
        uc = self.uc
        if not isinstance(uc, DynarmicUc):
            return
        entries = []
        for i, (kind, name) in enumerate(self.thunks):
            if kind == "import":
                entries.append((STUB_BASE + i * 16, name))
        if entries:
            uc.set_fast_thunks(entries)

    def _hook_thunk(self, uc, address, size, user_data):
        idx = (address - STUB_BASE) // 16
        if idx >= len(self.thunks):
            return
        kind, name = self.thunks[idx]
        # Dernier thunk HLE appele par thread (NOTES 19.62) : affiche dans la ligne
        # threads de [HOLD] pour identifier ce que font les threads workers.
        _lt = self._last_thunk
        if _lt is not None:
            _lt[self.cur.name] = name
        _tp0 = time.perf_counter() if self._thunk_prof_on else None
        try:
            if kind == "jni":
                self._h_jni(name)
            elif kind == "jvm":
                self._h_jvm(name)
            elif kind == "sl":
                self._h_sl(name)
            elif kind == "yield":
                self.yield_at(self._yield_bodies[name])
            else:
                self.import_counts[name] = self.import_counts.get(name, 0) + 1
                if name == "expf":
                    self._fast_expf()
                elif name == "rand":
                    uc.reg_write(UC_X[0], self._rand_next())
                else:
                    self._h_import(name)
                if self._yield_enabled and not self.yielded and not self.stopped:
                    self._yield_tick += 1
                    if (self._yield_tick & 0x1FF) == 0:
                        # Cooperative time-slicing at a safe point (stub return):
                        # keeps one CPU-bound worker from starving the other threads.
                        self.yield_current(self.x(0))
        except StopExecution:
            self.stopped = True
            uc.emu_stop()
        except Exception as exc:  # noqa: BLE001
            self.log.log("ERROR", f"handler for {kind}:{name} raised {exc!r}")
            raise
        finally:
            if _tp0 is not None:
                dt = time.perf_counter() - _tp0
                tp = getattr(self, "_thunk_prof", None)
                if tp is None:
                    tp = self._thunk_prof = {}
                ent = tp.get(name)
                if ent is None:
                    tp[name] = [dt, 1]
                else:
                    ent[0] += dt
                    ent[1] += 1
                now = time.time()
                if now >= getattr(self, "_tp_log_next", 0.0):
                    self._tp_log_next = now + 120.0
                    top = sorted(tp.items(), key=lambda kv: -kv[1][0])[:15]
                    self.log.log("THUNKPROF", "total_s: " + ", ".join(
                        f"{k}={v[0]:.1f}s/{v[1]}x" for k, v in top))

    def _fast_expf(self) -> None:
        """Hot-path float expf: single D0 read/write avoids generic dispatch overhead."""
        uc = self.uc
        cur = uc.reg_read(UC_D[0])
        v = struct.unpack("<f", struct.pack("<I", cur & 0xFFFFFFFF))[0]
        try:
            bits = struct.unpack("<I", struct.pack("<f", math.exp(v)))[0]
        except (OverflowError, ValueError):
            bits = 0x7F800000 if v > 0 else 0
        uc.reg_write(UC_D[0], (cur & 0xFFFFFFFF00000000) | bits)

    # -------------------------------------------------------------- memory
    def rd(self, addr: int, n: int) -> bytes:
        if n <= 0 or addr == 0:
            return b""
        return bytes(self.uc.mem_read(addr, n))

    def _in_watch(self, addr: int, n: int) -> bool:
        for lo, hi in self._watch_ranges:
            if addr < hi and addr + n > lo:
                return True
        return False

    def _check_py_watch(self, addr: int, n: int, value: int) -> None:
        if self._in_watch(addr, n):
            self._watch_count += 1
            if self._watch_count <= 60:
                import traceback as _tb
                stack = " | ".join(f"{f.name}:{f.lineno}" for f in _tb.extract_stack()[-6:-1])
                self.log.log("WATCH", f"PY-WRITE addr=0x{addr:x} n={n} value=0x{value:x} via {stack}")

    def wr(self, addr: int, data: bytes) -> None:
        if data:
            if self._in_watch(addr, len(data)):
                val = int.from_bytes(data[:8], "little") if len(data) >= 8 else int.from_bytes(data, "little")
                self._check_py_watch(addr, len(data), val)
            self.uc.mem_write(addr, data)

    def wr64(self, addr: int, val: int) -> None:
        self._check_py_watch(addr, 8, val)
        self.uc.mem_write(addr, struct.pack("<Q", val & 0xFFFFFFFFFFFFFFFF))

    def wr32(self, addr: int, val: int) -> None:
        self._check_py_watch(addr, 4, val)
        self.uc.mem_write(addr, struct.pack("<I", val & 0xFFFFFFFF))

    def rd64(self, addr: int) -> int:
        return struct.unpack("<Q", self.rd(addr, 8))[0]

    def rd32(self, addr: int) -> int:
        return struct.unpack("<I", self.rd(addr, 4))[0]

    def rd_cstr(self, addr: int, maxlen: int = 4096) -> bytes:
        if addr == 0:
            return b""
        out = bytearray()
        while len(out) < maxlen:
            chunk = self.rd(addr + len(out), min(64, maxlen - len(out)))
            z = chunk.find(b"\x00")
            if z >= 0:
                out += chunk[:z]
                break
            out += chunk
        return bytes(out)

    def x(self, i: int) -> int:
        uc = self.uc
        if i < 8:
            return uc.reg_read(UC_X[i])
        sp = uc.reg_read(UC_ARM64_REG_SP)
        return self.rd64(sp + 8 * (i - 8))

    def set_x0(self, val: int) -> None:
        self.uc.reg_write(UC_ARM64_REG_X0, val & 0xFFFFFFFFFFFFFFFF)

    def d(self, i: int) -> float:
        bits = self.uc.reg_read(UC_D[i])
        return struct.unpack("<d", struct.pack("<Q", bits))[0]

    def f(self, i: int) -> float:
        bits = self.uc.reg_read(UC_D[i]) & 0xFFFFFFFF
        return struct.unpack("<f", struct.pack("<I", bits))[0]

    def ret_float(self, val: float) -> None:
        bits = struct.unpack("<I", struct.pack("<f", val))[0]
        cur = self.uc.reg_read(UC_D[0])
        self.uc.reg_write(UC_D[0], (cur & 0xFFFFFFFF00000000) | bits)

    def ret_double(self, val: float) -> None:
        self.uc.reg_write(UC_D[0], struct.unpack("<Q", struct.pack("<d", val))[0])

    def _heap_block_insert(self, addr: int, size: int) -> None:
        i = bisect.bisect_left(self._blk_addrs, addr)
        self._blk_addrs.insert(i, addr)
        self._blk_sizes[addr] = size

    def _free_list_add(self, addr: int) -> None:
        self._free_set.add(addr)
        bisect.insort(self._free_sorted, (self._blk_sizes[addr], addr))

    def _free_list_remove(self, addr: int) -> None:
        self._free_set.discard(addr)
        item = (self._blk_sizes[addr], addr)
        i = bisect.bisect_left(self._free_sorted, item)
        if i < len(self._free_sorted) and self._free_sorted[i] == item:
            self._free_sorted.pop(i)
        else:
            try:
                self._free_sorted.remove(item)
            except ValueError:
                pass

    def heap_live_bytes(self) -> int:
        return self.heap_live

    def _is_fast_heap_ptr(self, ptr: int) -> bool:
        """True for a pointer inside the C++ fast heap VA window (see alloc())."""
        lo, hi = getattr(self, "_fast_heap_range", (0, 0))
        return lo != 0 and lo <= ptr < hi

    def _free_any(self, ptr: int) -> None:
        """free() for a pointer from either heap (the C++ BRK handler normally
        intercepts fast-heap pointers before Python ever sees the call)."""
        if self._is_fast_heap_ptr(ptr):
            self.uc.fastheap_free(ptr)
        else:
            self.free_block(ptr)

    def free_block(self, addr: int) -> bool:
        """Release a guest allocation back to the free list, coalescing neighbours."""
        size = self._blk_sizes.get(addr)
        if size is None or addr in self._free_set:
            return False
        asz = self.alloc_sizes.pop(addr, size)
        lr = self.alloc_lr.pop(addr, 0)
        self.live_by_lr[lr] = self.live_by_lr.get(lr, 0) - asz
        self.heap_live -= size
        self.heap_free_count += 1
        i = bisect.bisect_left(self._blk_addrs, addr)
        # Coalesce with the following block while it is free and adjacent.
        while i + 1 < len(self._blk_addrs):
            naddr = self._blk_addrs[i + 1]
            nsize = self._blk_sizes[naddr]
            if naddr != addr + size or naddr not in self._free_set:
                break
            self._free_list_remove(naddr)
            self._blk_sizes[addr] = size + nsize
            self._blk_sizes.pop(naddr, None)
            self._blk_addrs.pop(i + 1)
            size += nsize
        # Coalesce with the preceding block if it is free and adjacent.
        if i > 0:
            paddr = self._blk_addrs[i - 1]
            psize = self._blk_sizes[paddr]
            if paddr + psize == addr and paddr in self._free_set:
                self._free_list_remove(paddr)
                self._blk_sizes[paddr] = psize + size
                self._blk_sizes.pop(addr, None)
                self._blk_addrs.pop(i)
                self._free_list_add(paddr)
                return True
        self._free_list_add(addr)
        return True

    def _alloc_lr(self) -> int:
        """Guest call site of the current malloc/calloc/realloc import call.
        Uses x30 when it is a code address; otherwise (fibre/coroutine callers
        that use x30 as scratch, seen in cache12 as stack/heap-valued LRs) walks
        the x29 frame chain, then scans the first stack slots for a code pointer."""
        lr = self.uc.reg_read(UC_ARM64_REG_LR)
        lo, hi = self.base, self.base + 0x600000
        if lo <= lr < hi:
            return lr
        try:
            fp = self.uc.reg_read(UC_ARM64_REG_FP)
            seen = 0
            while fp and (fp & 7) == 0 and STACK_BASE <= fp < STACK_BASE + STACK_SIZE and seen < 16:
                seen += 1
                ret = self.rd64(fp + 8)
                if lo <= ret < hi:
                    return ret
                nxt = self.rd64(fp)
                if nxt <= fp:
                    break
                fp = nxt
        except Exception:  # noqa: BLE001
            pass
        try:
            sp = self.uc.reg_read(UC_ARM64_REG_SP)
            for off in range(0, 0x60, 8):
                v = self.rd64(sp + off)
                if lo <= v < hi:
                    return v
        except Exception:  # noqa: BLE001
            pass
        return lr

    def alloc(self, size: int, align: int = 16, lr: int = 0) -> int:
        size = max(size, 1)
        if align < 16:
            align = 16
        rounded = (size + 15) & ~15
        # Best-fit reuse of a freed block (all blocks are 16-byte aligned).
        if align <= 16:
            i = bisect.bisect_left(self._free_sorted, (rounded, 0))
            if i < len(self._free_sorted):
                bsize, baddr = self._free_sorted[i]
                self._free_list_remove(baddr)
                rem = bsize - rounded
                if rem >= 64:
                    # Split: keep the remainder as a free block right after.
                    self._blk_sizes[baddr] = rounded
                    raddr = baddr + rounded
                    self._heap_block_insert(raddr, rem)
                    self._free_list_add(raddr)
                    taken = rounded
                else:
                    taken = bsize
                self.alloc_sizes[baddr] = size
                self.alloc_lr[baddr] = lr
                self.live_by_lr[lr] = self.live_by_lr.get(lr, 0) + size
                self.heap_alloc_count += 1
                self.heap_live += taken
                if self.heap_live > self.heap_max_live:
                    self.heap_max_live = self.heap_live
                return baddr
        # Bump-allocate a fresh block from the top of the heap.
        addr = (self.heap_ptr + align - 1) & ~(align - 1)
        if addr + rounded > getattr(self, "py_heap_end", HEAP_BASE + HEAP_SIZE):
            # Python bump heap full: a 16-byte-aligned request can still go to the
            # C++ fast heap (free/realloc/malloc_usable_size are intercepted there
            # by address range, so alloc_sizes does not need to know about it).
            if self._fast_heap and align <= 16 and isinstance(self.uc, DynarmicUc):
                fp = self.uc.fastheap_malloc(size)
                if fp:
                    self.py_heap_overflow_fast += 1
                    return fp
            self.log.log("HEAP", f"heap exhausted: need {rounded} bytes (align {align}, lr=0x{lr:x}), "
                                 f"bump used {(self.heap_ptr - HEAP_BASE) >> 20} MB, "
                                 f"live {self.heap_live_bytes()} bytes, blocks {len(self._blk_addrs)}, "
                                 f"free blocks {len(self._free_sorted)}")
            raise StopExecution("heap exhausted")
        self.heap_ptr = addr + rounded
        self._heap_block_insert(addr, rounded)
        self.alloc_sizes[addr] = size
        self.alloc_lr[addr] = lr
        self.live_by_lr[lr] = self.live_by_lr.get(lr, 0) + size
        self.heap_alloc_count += 1
        self.heap_live += rounded
        if self.heap_live > self.heap_max_live:
            self.heap_max_live = self.heap_live
        return addr

    def write_cstr(self, data: bytes) -> int:
        addr = self.alloc(len(data) + 1)
        self.wr(addr, data + b"\x00")
        return addr

    def new_jstring(self, text: str) -> int:
        self.next_token += 8
        tok = self.next_token
        self.jstrings[tok] = text
        return tok

    # ------------------------------------------------------------ hooks
    def _hook_mem_invalid(self, uc, access, address, size, value, user_data):
        try:
            pc = uc.reg_read(UC_ARM64_REG_PC)
            lr = uc.reg_read(UC_ARM64_REG_LR)
            self.log.log("FAULT", f"invalid memory access type={access} addr=0x{address:x} size={size} "
                                  f"value=0x{value:x} pc=0x{pc:x} ({self.describe(pc)}) lr=0x{lr:x} ({self.describe(lr)})")
            self.dump_registers()
            self.dump_trace()
        except Exception as exc:  # noqa: BLE001
            self.log.log("FAULT", f"(failed to dump state: {exc!r})")
        self.stopped = True
        return False

    def _hook_watch(self, uc, access, address, size, value, user_data):
        hit = False
        for lo, hi in self._watch_ranges:
            if not (address + size <= lo or address >= hi):
                hit = True
                break
        if not hit:
            return
        self._watch_count += 1
        if self._watch_count > 120:
            return
        pc = uc.reg_read(UC_ARM64_REG_PC)
        lr = uc.reg_read(UC_ARM64_REG_LR)
        self.log.log("WATCH", f"write addr=0x{address:x} size={size} value=0x{value:x} "
                              f"pc=0x{pc:x} ({self.describe(pc)}) lr=0x{lr:x} ({self.describe(lr)})")

    def _hook_intr(self, uc, intno, user_data):
        pc = uc.reg_read(UC_ARM64_REG_PC)
        try:
            insn = bytes(uc.mem_read(pc, 4)).hex()
        except UcError:
            insn = "??"
        self.log.log("INTR", f"interrupt/svc intno={intno} at pc=0x{pc:x} ({self.describe(pc)}) insn={insn}")
        self.dump_registers()
        lr = uc.reg_read(UC_ARM64_REG_LR)
        self.log.log("INTR", f"lr=0x{lr:x} ({self.describe(lr)})")
        self.dump_trace()
        self.stopped = True
        uc.emu_stop()

    def _hook_insn_invalid(self, uc, user_data):
        pc = uc.reg_read(UC_ARM64_REG_PC)
        self.log.log("INSN", f"invalid instruction at pc=0x{pc:x} ({self.describe(pc)})")
        self.stopped = True
        return False

    def describe(self, addr: int) -> str:
        if not (self.base <= addr < self.base + 0x800000):
            if STUB_BASE <= addr < STUB_BASE + STUB_SIZE:
                idx = (addr - STUB_BASE) // 16
                if idx < len(self.thunks):
                    return f"thunk {self.thunks[idx][0]}:{self.thunks[idx][1]}"
            if NATIVE_BASE <= addr < NATIVE_BASE + len(self.native_blob):
                for nm, ad in self.native_stubs.items():
                    if ad == addr:
                        return f"native stub {nm}"
                return "native stub"
            return "-"
        off = addr - self.base
        best = None
        for name, (val, typ) in self.lib.export.items():
            if val <= off and (best is None or val > best[1]):
                best = (name, val)
        if best:
            return f"{best[0]}+0x{off - best[1]:x}"
        return f"lib+0x{off:x}"

    def enable_trace(self) -> None:
        self.trace = True
        self.uc.hook_add(UC_HOOK_CODE, self._hook_trace, begin=IMAGE_BASE, end=IMAGE_BASE + 0x800000)

    def _hook_trace(self, uc, address, size, user_data):
        buf = self.trace_buf
        buf.append((address, uc.reg_read(UC_ARM64_REG_LR), uc.reg_read(UC_X[0]), uc.reg_read(UC_X[1])))
        if len(buf) > 80:
            del buf[:40]

    def dump_trace(self) -> None:
        if not self.trace_buf:
            return
        self.log.log("TRACE", "last executed instruction addresses (oldest first):")
        for pc, lr, a0, a1 in self.trace_buf:
            self.log.log("TRACE", f"  pc=0x{pc:x} {self.describe(pc)}  lr=0x{lr:x} x0=0x{a0:x} x1=0x{a1:x}")

    def dump_registers(self) -> None:
        uc = self.uc
        for row in (range(0, 8), range(8, 16), range(16, 24), range(24, 29)):
            regs = [f"x{i}=0x{uc.reg_read(UC_X[i]):x}" for i in row]
            self.log.log("REGS", " ".join(regs))
        self.log.log("REGS", f"x29=0x{uc.reg_read(UC_ARM64_REG_FP):x} sp=0x{uc.reg_read(UC_ARM64_REG_SP):x} "
                             f"fp=0x{uc.reg_read(UC_ARM64_REG_FP):x} "
                             f"lr=0x{uc.reg_read(UC_ARM64_REG_LR):x} pc=0x{uc.reg_read(UC_ARM64_REG_PC):x}")

    # --------------------------------------------------------------- setup
    def setup_regs(self) -> None:
        main = Thread(tid=0, handle=0x2000, tls=TLS_BASE + 0x1000)
        self.handles[main.handle] = main
        main.sp = STACK_BASE + STACK_SIZE - 0x1000
        main.regs[30] = SENTINEL
        main.exit_sentinel = SENTINEL
        main.state = "runnable"
        self.threads[0] = main
        self.cur = main
        self.wr64(main.tls + 0x3800, TLS_SPEC_BASE)  # tid 0 specific table
        self.restore_context(main)

    # ------------------------------------------------- cooperative scheduler
    def save_context(self, t: Thread, pc: int | None = None) -> None:
        uc = self.uc
        if getattr(self, "_ctx_fast", False) and t.ctx_buf is not None:
            # Single C memcpy of the 800-byte _AjitCpuState cache (x0..x30, sp, pc,
            # tpidr, pstate, fpcr, fpsr, v0..v31) instead of ~140 Python ctypes ops.
            ctypes.memmove(t.ctx_addr, uc._cs_addr, 800)
            pv = int(pc) if pc is not None else int(uc._cs.pc)
            struct.pack_into("<Q", t.ctx_buf, 256, pv)  # offset of pc in AjitCpuState
            t.pc = pv
            t.regs[0] = int(uc._cs.x[0])
            t.regs[1] = int(uc._cs.x[1])
            t.regs[30] = int(uc._cs.x[30])
            t.sp = int(uc._cs.sp)
            t.nzcv = int(uc._cs.pstate)
            return
        for i in range(29):
            t.regs[i] = uc.reg_read(UC_ARM64_REG_X0 + i)
        t.regs[29] = uc.reg_read(UC_ARM64_REG_FP)
        t.regs[30] = uc.reg_read(UC_ARM64_REG_LR)
        t.sp = uc.reg_read(UC_ARM64_REG_SP)
        t.pc = uc.reg_read(UC_ARM64_REG_PC) if pc is None else pc
        t.nzcv = uc.reg_read(UC_ARM64_REG_NZCV)
        t.q = [uc.reg_read(UC_ARM64_REG_Q0 + i) for i in range(32)]
        if getattr(self, "_ctx_fast", False) and isinstance(uc, DynarmicUc):
            t.ctx_buf = (ctypes.c_char * 800)()
            ctypes.memmove(ctypes.addressof(t.ctx_buf), uc._cs_addr, 800)
            t.ctx_addr = ctypes.addressof(t.ctx_buf)

    def restore_context(self, t: Thread) -> None:
        uc = self.uc
        if getattr(self, "_ctx_fast", False) and t.ctx_buf is not None and isinstance(uc, DynarmicUc):
            ctypes.memmove(uc._cs_addr, t.ctx_addr, 800)
            cs = uc._cs
            # Apply only fields that scheduler helpers may modify between save/restore.
            cs.x[0] = int(t.regs[0]) & MASK64
            cs.x[1] = int(t.regs[1]) & MASK64
            cs.pc = int(t.pc)
            cs.sp = int(t.sp)
            cs.tpidr = int(t.tls)
            uc._dirty = True
            self.cur = t
            uc.set_cur_handle(t.handle)
            return
        for i in range(29):
            uc.reg_write(UC_ARM64_REG_X0 + i, t.regs[i])
        uc.reg_write(UC_ARM64_REG_FP, t.regs[29])
        uc.reg_write(UC_ARM64_REG_LR, t.regs[30])
        uc.reg_write(UC_ARM64_REG_SP, t.sp)
        uc.reg_write(UC_ARM64_REG_NZCV, t.nzcv)
        for i in range(32):
            uc.reg_write(UC_ARM64_REG_Q0 + i, t.q[i])
        uc.reg_write(UC_ARM64_REG_TPIDR_EL0, t.tls)
        uc.reg_write(UC_ARM64_REG_PC, t.pc)
        self.cur = t
        if isinstance(uc, DynarmicUc):
            uc.set_cur_handle(t.handle)

    # ---- mutex bookkeeping (C++ fast table when using Dynarmic) -----------
    def _mutex_get(self, m: int) -> tuple[int, int, int]:
        uc = self.uc
        if isinstance(uc, DynarmicUc):
            return uc.mutex_get(m)
        return (self.mutex_owner.get(m, 0), self.mutex_count.get(m, 1),
                len(self.mutex_waiters.get(m, [])))

    def _mutex_set(self, m: int, owner: int, count: int = 1,
                   waiters: int | None = None) -> None:
        if waiters is None:
            waiters = len(self.mutex_waiters.get(m, []))
        uc = self.uc
        if isinstance(uc, DynarmicUc):
            uc.mutex_set(m, owner, count, waiters)
        else:
            if owner:
                self.mutex_owner[m] = owner
                self.mutex_count[m] = count
            else:
                self.mutex_owner.pop(m, None)
                self.mutex_count.pop(m, None)

    def _mutex_sync_waiters(self, m: int) -> None:
        uc = self.uc
        if isinstance(uc, DynarmicUc):
            uc.mutex_set_waiters(m, len(self.mutex_waiters.get(m, [])))

    def thread_by_handle(self, handle: int) -> Thread | None:
        t = self.handles.get(handle)
        if t is not None:
            return t
        for t in self.threads.values():
            if t.handle == handle:
                return t
        return None

    def block_current(self, kind: str, obj: int, ret: int = 0, mutex_reacquire: int | None = None) -> None:
        """Block the running thread as if the stub returned `ret`; stop emulation to reschedule."""
        t = self.cur
        lr = self.uc.reg_read(UC_ARM64_REG_LR)
        self.save_context(t, pc=lr)
        t.regs[0] = ret & MASK64
        t.state = "blocked"
        t.wait_kind = kind
        t.wait_obj = obj
        t.wait_mutex = mutex_reacquire
        self.yielded = True
        self.uc.emu_stop()

    def yield_current(self, ret: int = 0) -> None:
        """Let other runnable threads run, then resume this one with `ret` in x0."""
        t = self.cur
        lr = self.uc.reg_read(UC_ARM64_REG_LR)
        self.save_context(t, pc=lr)
        t.regs[0] = ret & MASK64
        t.state = "runnable"
        self.yielded = True
        self.uc.emu_stop()

    def yield_at(self, pc: int) -> None:
        """Yield from a TCG-native stub, resuming at `pc` with all regs intact.

        Unlike ``yield_current``, this does not overwrite x0 (which holds a live
        argument in a native memcpy/memset/strcmp) and resumes at the stub body
        rather than LR, because the gate reached this thunk via a tail ``br``.
        """
        t = self.cur
        self.save_context(t, pc=pc)
        t.state = "runnable"
        self.yielded = True
        self.uc.emu_stop()

    def _make_runnable(self, t: Thread, ret: int = 0) -> None:
        t.wake_time = None
        if t.wait_mutex is not None:
            # A cond-wait only completes once the mutex is owned again.
            m = t.wait_mutex
            t.wait_mutex = None
            owner = self._mutex_get(m)[0]
            if owner in (0, t.handle):
                self._mutex_set(m, t.handle, 1)
                t.regs[0] = ret & MASK64
                t.wait_kind = None
                t.wait_obj = None
                t.state = "runnable"
            else:
                t.pending_ret = ret
                t.wait_kind = "mutex"
                t.wait_obj = m
                t.state = "blocked"
                self.mutex_waiters.setdefault(m, []).append(t)
                self._mutex_sync_waiters(m)
            return
        t.regs[0] = ret & MASK64
        t.wait_kind = None
        t.wait_obj = None
        t.state = "runnable"

    def new_thread(self, pc: int, arg: int = 0, on_exit=None, name: str | None = None,
                   zero_tls: bool = True) -> Thread:
        if self.free_tids:
            tid = heapq.heappop(self.free_tids)
        else:
            tid = self.next_tid
            self.next_tid += 1
        tls = TLS_BASE + 0x1000 + tid * 0x4000
        handle = self.next_handle
        self.next_handle += 0x10
        t = Thread(tid=tid, handle=handle, tls=tls)
        t.entry = pc
        self.handles[handle] = t
        t.pc = pc
        t.regs[0] = arg & MASK64
        t.regs[30] = t.exit_sentinel
        t.sp = (STACK_BASE + STACK_SIZE - 0x1000 - tid * THREAD_STACK) & ~0xF
        # Clear the recycled TLS slot so stale thread-specific values from the
        # previous owner of this tid cannot leak into the new thread.
        if zero_tls:
            try:
                self.wr(tls, b"\x00" * 0x4000)
            except UcError:
                pass
        # Per-tid native pthread specific table (slot 0x3800 in the 16 KiB TLS block).
        try:
            tbl = TLS_SPEC_BASE + tid * TLS_SPEC_STRIDE
            if tid < 256:
                self.wr64(tls + 0x3800, tbl)
                # Clear table for recycled tids so stale keys never leak to the new owner.
                if zero_tls or tid in getattr(self, "_used_spec_tids", set()):
                    self.wr(tbl, self._tls_spec_zero)
                if not hasattr(self, "_used_spec_tids"):
                    self._used_spec_tids = set()
                self._used_spec_tids.add(tid)
        except Exception:  # noqa: BLE001
            pass
        t.on_exit = on_exit
        t.state = "runnable"
        if name:
            t.name = name
        self.threads[tid] = t
        if pc == self.base + 0x50b494:
            self._init_tid = tid
        return t

    def _on_thread_exit(self, t: Thread) -> None:
        t.retval = t.regs[0]
        for j in self.join_waiters.pop(t.tid, []):
            if j.join_retval_ptr:
                try:
                    self.wr64(j.join_retval_ptr, t.retval)
                except UcError:
                    pass
            self._make_runnable(j, 0)
        if t.on_exit:
            try:
                t.on_exit(t)
            except Exception as exc:  # noqa: BLE001
                self.log.log("ERROR", f"on_exit of {t.name}: {exc!r}")
        # Recycle the tid/TLS/stack slot so long sessions cannot exhaust the
        # 256-slot regions. Keep the exited Thread object (with its retval) in
        # dead_threads so a later pthread_join still sees it.
        if t.tid != 0:
            self.threads.pop(t.tid, None)
            self.handles[t.handle] = t
            # Bound the finished-thread table (oldest handles first). Prune in
            # batches: scanning the dict on every thread exit was O(n) per exit
            # and dominated qsort's per-comparison cost.
            if len(self.handles) > 16384:
                finished = [h for h, th in self.handles.items()
                            if th.state == "done" and th.tid != 0]
                for h in finished[:len(self.handles) - 8192]:
                    self.handles.pop(h, None)
            heapq.heappush(self.free_tids, t.tid)

    def _pick_thread(self) -> Thread | None:
        # qsort comparators get priority: they are tiny leaf calls and waiting a
        # full round-robin for each of ~N log N comparisons made sorting take
        # hours on large tables.
        qtid = getattr(self, "_qsort_tid", None)
        if qtid is not None:
            qt = self.threads.get(qtid)
            if qt is not None and qt.state == "runnable":
                return qt
        # Round-robin over runnable threads, starting after the last one scheduled.
        tids = sorted(self.threads)
        start = 0
        if self.last_tid is not None:
            start = self.last_tid + 1
        order = [i for i in tids if i >= start] + [i for i in tids if i < start]
        for tid in order:
            t = self.threads[tid]
            if t.state == "runnable":
                return t
        return None

    def _timeout_timedwaits(self, now: float | None = None) -> bool:
        now = time.time() if now is None else now
        woke = False
        for t in list(self.threads.values()):
            if t.state != "blocked" or t.wake_time is None or t.wake_time > now:
                continue
            if t.wait_kind == "cond_timed":
                lst = self.cond_waiters.get(t.wait_obj, [])
                if t in lst:
                    lst.remove(t)
                t.wake_time = None
                self._make_runnable(t, 110)  # ETIMEDOUT
                woke = True
            elif t.wait_kind == "sleep":
                t.wake_time = None
                self._make_runnable(t, 0)
                woke = True
            elif t.wait_kind == "looper":
                lp = self.loopers.get(t.wait_obj)
                if lp and t in lp["waiters"]:
                    lp["waiters"].remove(t)
                t.wake_time = None
                t.looper_out = None
                self._make_runnable(t, (-3) & MASK64)  # ALOOPER_POLL_TIMEOUT
                woke = True
        return woke

    def _mutex_handoff(self, m: int) -> None:
        """Give a just-released mutex to the first blocked waiter and make it runnable."""
        waiters = self.mutex_waiters.get(m, [])
        while waiters:
            w = waiters.pop(0)
            if w.state == "blocked" and w.wait_kind == "mutex":
                self._mutex_set(m, w.handle, 1, waiters=len(waiters))
                w.wait_kind = None
                w.wait_obj = None
                w.regs[0] = w.pending_ret & MASK64
                w.state = "runnable"
                return
        self._mutex_set(m, 0, 0, waiters=0)

    def _next_deadline(self) -> float | None:
        ds = [t.wake_time for t in self.threads.values()
              if t.state == "blocked" and t.wake_time is not None]
        return min(ds) if ds else None

    def _wake_cond(self, cv: int, n: int) -> int:
        lst = self.cond_waiters.get(cv, [])
        woken = 0
        while lst and woken < n:
            t = lst.pop(0)
            if t.state == "blocked" and t.wait_kind in ("cond", "cond_timed"):
                self._make_runnable(t, 0)
                woken += 1
        return woken

    def make_main_context(self, addr: int, args: list[int],
                          stack_args: list[int] | None = None,
                          float_args: list[float] | None = None) -> None:
        main = self.threads[0]
        main.regs = [0] * 31
        for i, a in enumerate(args[:8]):
            main.regs[i] = a & MASK64
        main.regs[30] = SENTINEL
        main.sp = STACK_BASE + STACK_SIZE - 0x1000
        main.pc = addr
        main.exit_sentinel = SENTINEL
        main.state = "runnable"
        main.tls = TLS_BASE + 0x1000
        main.nzcv = 0
        main.q = [0] * 32
        # Fresh top-level call: invalidate cached fast context buffer so the next
        # restore_context takes the slow path once and populates ctx_buf from the
        # new regs[0..30]/q/sp/pc/nzcv (regs[2..7] and q args are not in ctx_buf yet).
        main.ctx_buf = None
        main.ctx_addr = 0
        if stack_args:
            for i, v in enumerate(stack_args):
                self.wr64(main.sp + 8 * i, int(v) & MASK64)
        if float_args:
            for i, fv in enumerate(float_args[:8]):
                main.q[i] = struct.unpack("<I", struct.pack("<f", float(fv)))[0]
        self.cur = main
        if isinstance(self.uc, DynarmicUc):
            self.uc.set_cur_handle(main.handle)

    def setup_jni(self) -> None:
        """Fake JavaVM, JNIEnv and JNINativeInterface tables built from thunks."""
        uc = self.uc
        self.jvm_addr = FAKE_BASE + 0x100
        self.jvm_vtable = FAKE_BASE + 0x200
        self.env_addr = FAKE_BASE + 0x400
        self.jni_table = FAKE_BASE + 0x1000
        # JNIInvokeInterface: 3 reserved slots, then DestroyJavaVM,
        # AttachCurrentThread, DetachCurrentThread, GetEnv,
        # AttachCurrentThreadAsDaemon (jni.h layout, 8 pointers).
        jvm_names = ["Reserved0", "Reserved1", "Reserved2", "DestroyJavaVM",
                     "AttachCurrentThread", "DetachCurrentThread", "GetEnv",
                     "AttachCurrentThreadAsDaemon"]
        for i, nm in enumerate(jvm_names):
            addr = self.new_thunk("jvm", nm)
            self.wr64(self.jvm_vtable + 8 * i, addr)
        self.wr64(self.jvm_addr, self.jvm_vtable)
        self.wr64(self.env_addr, self.jni_table)
        for i, nm in enumerate(JNI_NAMES):
            addr = self.new_thunk("jni", nm)
            self.wr64(self.jni_table + 8 * i, addr)
        self.log.log("JNI", f"built JavaVM@0x{self.jvm_addr:x} JNIEnv@0x{self.env_addr:x} "
                            f"with {len(JNI_NAMES)} native-interface thunks")

    # --------------------------------------------------------------- JVM/JNI
    def _h_jvm(self, name: str) -> None:
        uc = self.uc
        if name in ("GetEnv", "AttachCurrentThread", "AttachCurrentThreadAsDaemon"):
            penv = self.x(1)
            if penv:
                self.wr64(penv, self.env_addr)
            self.log.log("JVM", f"{name}(version=0x{self.x(2):x}) -> JNI_OK, env=0x{self.env_addr:x}", 50)
            self.set_x0(0)
        elif name == "DetachCurrentThread":
            self.set_x0(0)
        elif name == "DestroyJavaVM":
            self.set_x0(0)
        else:
            self.log.log("JVM", f"{name}(...) -> 0")
            self.set_x0(0)

    # ------------------------------------------------------------ OpenSLES
    # Minimal fake OpenSLES object model so the engine's audio setup succeeds.
    # The engine imports only SL_IID_ENGINE, SL_IID_PLAY,
    # SL_IID_ANDROIDSIMPLEBUFFERQUEUE, SL_IID_ANDROIDCONFIGURATION and
    # slCreateEngine; every interface is a guest object whose first qword points
    # at a vtable of thunks dispatched by _h_sl.
    _SL_OBJECT_VTABLE = [
        "Object.Realize", "Object.Resume", "Object.GetState", "Object.GetInterface",
        "Object.RegisterCallback", "Object.AbortAsyncOperation", "Object.Destroy",
        "Object.SetPriority", "Object.GetPriority", "Object.SetLossOfControlInterfaces",
    ]
    # Layouts match AOSP frameworks/wilhelm include/SLES/OpenSLES.h and
    # OpenSLES_Android.h (SLEngineItf_ has 15 slots; CreateAudioPlayer is slot 2,
    # CreateOutputMix slot 7; SLPlayItf_ has GetDuration before GetPosition).
    _SL_ENGINE_VTABLE = [
        "Engine.CreateLEDDevice", "Engine.CreateVibraDevice", "Engine.CreateAudioPlayer",
        "Engine.CreateAudioRecorder", "Engine.CreateMidiPlayer", "Engine.CreateListener",
        "Engine.Create3DGroup", "Engine.CreateOutputMix", "Engine.CreateMetadataExtractor",
        "Engine.CreateExtensionObject", "Engine.QueryNumSupportedInterfaces",
        "Engine.QuerySupportedInterfaces", "Engine.QueryNumSupportedExtensions",
        "Engine.QuerySupportedExtension", "Engine.IsExtensionSupported",
    ]
    _SL_PLAY_VTABLE = [
        "Play.SetPlayState", "Play.GetPlayState", "Play.GetDuration", "Play.GetPosition",
        "Play.RegisterCallback", "Play.SetCallbackEventsMask", "Play.GetCallbackEventsMask",
        "Play.SetMarkerPosition", "Play.ClearMarkerPosition", "Play.GetMarkerPosition",
        "Play.SetPositionUpdatePeriod", "Play.GetPositionUpdatePeriod",
    ]
    _SL_QUEUE_VTABLE = [
        "Queue.Enqueue", "Queue.Clear", "Queue.GetState", "Queue.RegisterCallback",
    ]
    _SL_CONFIG_VTABLE = [
        "Config.SetConfiguration", "Config.GetConfiguration", "Config.AcquireJavaProxy",
        "Config.ReleaseJavaProxy",
    ]

    def setup_opensles(self) -> None:
        if self._sl_ready:
            return
        self._sl_ready = True
        self._sl_pool = FAKE_BASE + 0x8000
        self._sl_objs: dict[int, str] = {}
        self._sl_ifaces: dict[int, dict[int, int]] = {}
        # SL_IID_* are pointer variables: the guest loads the pointer *stored*
        # at the symbol address and passes it as the interface id. Write a
        # distinct non-zero value there (the raw address alone is all zeros).
        self._sl_iids: dict[str, set[int]] = {}
        for nm in ("SL_IID_ENGINE", "SL_IID_PLAY", "SL_IID_ANDROIDSIMPLEBUFFERQUEUE",
                   "SL_IID_ANDROIDCONFIGURATION"):
            addr = self._data_import(nm)
            val = (addr + 0x800) & 0xFFFFFFFFFFFF
            self.wr64(addr, val)
            self._sl_iids[nm] = {addr, val}
        self._sl_vtables: dict[str, int] = {}

        def build(kind: str, names: list[str]) -> None:
            vt = self._sl_pool
            self._sl_pool += 8 * (len(names) + 2)
            for i, nm in enumerate(names):
                self.wr64(vt + 8 * i, self.new_thunk("sl", nm))
            for i in range(len(names), len(names) + 2):
                self.wr64(vt + 8 * i, self.new_thunk("sl", kind + ".Unknown"))
            self._sl_vtables[kind] = vt

        build("object", self._SL_OBJECT_VTABLE)
        build("engine_itf", self._SL_ENGINE_VTABLE)
        build("play", self._SL_PLAY_VTABLE)
        build("queue", self._SL_QUEUE_VTABLE)
        build("config", self._SL_CONFIG_VTABLE)

    def _sl_new(self, kind: str) -> int:
        obj = self._sl_pool
        self._sl_pool += 0x40
        vt = self._sl_vtables["object" if kind in ("engine", "player", "outputmix") else kind]
        self.wr64(obj, vt)
        self._sl_objs[obj] = kind
        return obj

    def _h_sl_create_engine(self) -> None:
        self.setup_opensles()
        pengine = self.x(0)
        eng = self._sl_new("engine")
        if pengine:
            self.wr64(pengine, eng)
        self.log.log("SLES", f"slCreateEngine -> engine=0x{eng:x}", 5)
        self.set_x0(0)

    def _h_sl(self, name: str) -> None:
        uc = self.uc
        obj, a1, a2, a3, a4, a5 = (self.x(i) for i in range(6))
        c = self.sl_counts.get(name, 0) + 1
        self.sl_counts[name] = c
        show = c <= 3
        if name == "Object.Realize" or name == "Object.Resume":
            self.set_x0(0)
            return
        if name == "Object.GetState":
            if a1:
                self.wr32(a1, 2)  # SL_OBJECT_STATE_REALIZED
            self.set_x0(0)
            return
        if name == "Object.GetInterface":
            kind = self._sl_objs.get(obj)
            iid, pitf = a1, a2
            target = None
            if kind == "engine" and iid in self._sl_iids["SL_IID_ENGINE"]:
                target = "engine_itf"
            elif kind == "player":
                if iid in self._sl_iids["SL_IID_PLAY"]:
                    target = "play"
                elif iid in self._sl_iids["SL_IID_ANDROIDSIMPLEBUFFERQUEUE"]:
                    target = "queue"
                elif iid in self._sl_iids["SL_IID_ANDROIDCONFIGURATION"]:
                    target = "config"
            if target is None:
                if show:
                    self.log.log("SLES", f"GetInterface(obj=0x{obj:x} kind={kind} iid=0x{iid:x}) "
                                         f"-> SL_RESULT_FEATURE_UNSUPPORTED(12)")
                self.set_x0(12)
                return
            m = self._sl_ifaces.setdefault(obj, {})
            itf = m.get(iid)
            if itf is None:
                itf = self._sl_new(target)
                m[iid] = itf
            if pitf:
                self.wr64(pitf, itf)
            if show:
                self.log.log("SLES", f"GetInterface({kind}, {target}) -> 0x{itf:x}")
            self.set_x0(0)
            return
        if name in ("Object.RegisterCallback", "Object.Destroy", "Object.AbortAsyncOperation"):
            self.set_x0(0)
            return
        if name in ("Engine.QueryNumSupportedInterfaces", "Engine.QueryNumSupportedExtensions"):
            if a1:
                self.wr32(a1, 0)
            self.set_x0(0)
            return
        if name in ("Engine.QuerySupportedInterfaces", "Engine.QuerySupportedExtension"):
            self.set_x0(2)  # SL_RESULT_PARAMETER_INVALID (index out of range)
            return
        if name == "Engine.CreateOutputMix":
            mix = self._sl_new("outputmix")
            if a1:
                self.wr64(a1, mix)
            if show:
                self.log.log("SLES", f"CreateOutputMix -> 0x{mix:x}")
            self.set_x0(0)
            return
        if name == "Engine.CreateAudioPlayer":
            pplayer, psrc, psnk = a1, a2, a3
            info = ""
            rate = ch = bits = 0
            try:
                loc = self.rd64(psrc)
                fmt = self.rd64(psrc + 8)
                loc_type = self.rd32(loc) if loc else 0
                num_buf = self.rd32(loc + 4) if loc else 0
                if fmt:
                    ftype = self.rd32(fmt)
                    ch = self.rd32(fmt + 4)
                    rate = self.rd32(fmt + 8)
                    bits = self.rd32(fmt + 12)
                    cont = self.rd32(fmt + 16)
                    info = (f" src_loc=0x{loc_type:x}(n={num_buf}) fmt={ftype} ch={ch} "
                            f"rate_mHz={rate} bits={bits} cont={cont}")
                sloc = self.rd64(psnk)
                if sloc:
                    info += f" sink_loc=0x{self.rd32(sloc):x}"
            except Exception:  # noqa: BLE001
                pass
            player = self._sl_new("player")
            if pplayer:
                self.wr64(pplayer, player)
            if rate and ch and bits:
                self._sl_pcm = (rate // 1000 if rate > 1000 else rate, ch, bits)
            self.log.log("SLES", f"CreateAudioPlayer -> 0x{player:x}{info}", 5)
            self.set_x0(0)
            return
        if name == "Play.SetPlayState":
            self._sl_play_state = a1 & 0xFFFFFFFF
            self.log.log("SLES", f"SetPlayState({a1})", 5)
            self._sl_audio_state_change(self._sl_play_state)
            self.set_x0(0)
            return
        if name == "Play.GetPlayState":
            if a1:
                self.wr32(a1, self._sl_play_state)
            self.set_x0(0)
            return
        if name == "Play.GetPosition":
            if a1:
                self.wr32(a1, 0)
            self.set_x0(0)
            return
        if name == "Play.GetDuration":
            if a1:
                self.wr32(a1, 0xFFFFFFFF)
            self.set_x0(0)
            return
        if name in ("Play.RegisterCallback", "Play.SetCallbackEventsMask", "Play.GetCallbackEventsMask"):
            if name == "Play.GetCallbackEventsMask" and a1:
                self.wr32(a1, 0)
            self.set_x0(0)
            return
        if name == "Queue.Enqueue":
            buf, size = a1, a2
            self._sl_enq = getattr(self, "_sl_enq", 0) + 1
            if self._sl_enq <= 3 or self._sl_enq % 100 == 0:
                self.log.log("SLES", f"Queue.Enqueue #{self._sl_enq} buf=0x{buf:x} size={size}", 5)
            self._sl_audio_enqueue(buf, size)
            self.set_x0(0)
            return
        if name == "Queue.RegisterCallback":
            self._sl_qcb, self._sl_qctx, self._sl_qitf = a1, a2, obj
            self.log.log("SLES", f"Queue.RegisterCallback(cb=0x{a1:x}, ctx=0x{a2:x})", 5)
            self.set_x0(0)
            return
        if name == "Queue.Clear":
            self.set_x0(0)
            return
        if name == "Queue.GetState":
            if a1:
                self.wr32(a1, 0)
                self.wr32(a1 + 4, 0)
            self.set_x0(0)
            return
        if name == "Queue.GetPosition":
            if a1:
                self.wr32(a1, 0)
            self.set_x0(0)
            return
        if name in ("Config.SetConfiguration", "Config.GetConfiguration",
                    "Config.SetAudioRecorderPreset"):
            if name == "Config.GetConfiguration" and a2:
                # leave the caller's buffer untouched; report size 0
                pass
            self.set_x0(0)
            return
        self.log.log("SLES", f"{name}(obj=0x{obj:x}, a1=0x{a1:x}, a2=0x{a2:x}) -> 0 (stub)", 10)
        self.set_x0(0)

    # ---- OpenSLES -> Windows waveOut audio output -------------------------
    class _WAVEFORMATEX(ctypes.Structure):
        _fields_ = [("wFormatTag", ctypes.c_ushort), ("nChannels", ctypes.c_ushort),
                    ("nSamplesPerSec", ctypes.c_uint), ("nAvgBytesPerSec", ctypes.c_uint),
                    ("nBlockAlign", ctypes.c_ushort), ("wBitsPerSample", ctypes.c_ushort),
                    ("cbSize", ctypes.c_ushort)]

    class _WAVEHDR(ctypes.Structure):
        _fields_ = [("lpData", ctypes.c_void_p), ("dwBufferLength", ctypes.c_uint),
                    ("dwBytesRecorded", ctypes.c_uint), ("dwUser", ctypes.c_size_t),
                    ("dwFlags", ctypes.c_uint), ("dwLoops", ctypes.c_uint),
                    ("lpNext", ctypes.c_void_p), ("reserved", ctypes.c_size_t)]

    def _sl_audio_open(self, rate: int = 48000, ch: int = 2, bits: int = 16) -> None:
        if getattr(self, "_sl_audio", None) is not None:
            return
        self._sl_audio = {"hwo": None, "hdrs": [], "pending": 0, "last_poll": 0.0,
                          "last_cb": 0.0, "rate": rate, "ch": ch, "bits": bits}
        try:
            winmm = ctypes.WinDLL("winmm")
            hwo = ctypes.c_void_p()
            block = max(1, ch * bits // 8)
            fmt = self._WAVEFORMATEX(1, ch, rate, rate * block, block, bits, 0)
            rc = winmm.waveOutOpen(ctypes.byref(hwo), ctypes.c_uint(0xFFFFFFFF),
                                   ctypes.byref(fmt), 0, 0, 0)
            if rc == 0:
                self._sl_audio["hwo"] = hwo
                self._sl_audio["winmm"] = winmm
                self.log.log("SLES", f"waveOutOpen OK: {rate} Hz, {ch} ch, {bits} bit")
            else:
                self.log.log("SLES", f"waveOutOpen failed rc={rc} (audio will be silent)")
        except Exception as exc:  # noqa: BLE001
            self.log.log("SLES", f"waveOut init failed: {exc!r}")

    def _sl_audio_enqueue(self, buf: int, size: int) -> None:
        if getattr(self, "_no_audio", False):
            return
        try:
            data = self.rd(buf, size)
        except Exception:  # noqa: BLE001
            return
        st = getattr(self, "_sl_audio", None)
        if st is None:
            rate, ch, bits = getattr(self, "_sl_pcm", (48000, 2, 16))
            self._sl_audio_open(rate, ch, bits)
            st = self._sl_audio
        hwo = st.get("hwo")
        if not hwo:
            st["pending"] += 1
            return
        try:
            bufarr = ctypes.create_string_buffer(data, len(data))
            hdr = self._WAVEHDR()
            hdr.lpData = ctypes.cast(bufarr, ctypes.c_void_p)
            hdr.dwBufferLength = len(data)
            winmm = st["winmm"]
            winmm.waveOutPrepareHeader(hwo, ctypes.byref(hdr), ctypes.sizeof(hdr))
            winmm.waveOutWrite(hwo, ctypes.byref(hdr), ctypes.sizeof(hdr))
            st["hdrs"].append((hdr, bufarr))
        except Exception as exc:  # noqa: BLE001
            self.log.log("SLES", f"waveOutWrite failed: {exc!r}", 5)

    def _sl_audio_state_change(self, state: int) -> None:
        st = getattr(self, "_sl_audio", None)
        if st is None:
            return
        hwo = st.get("hwo")
        if not hwo:
            return
        winmm = st["winmm"]
        try:
            if state == 3:      # SL_PLAYSTATE_PLAYING
                winmm.waveOutRestart(hwo)
            elif state == 2:    # SL_PLAYSTATE_PAUSED
                winmm.waveOutPause(hwo)
            elif state == 1:    # SL_PLAYSTATE_STOPPED
                winmm.waveOutReset(hwo)
        except Exception:  # noqa: BLE001
            pass

    def _tick_audio(self) -> None:
        """Poll completed waveOut buffers and fire the OpenSLES buffer-queue callback."""
        if getattr(self, "_no_audio", False):
            return
        st = getattr(self, "_sl_audio", None)
        if st is None:
            return
        now = time.time()
        if now - st.get("last_poll", 0.0) < 0.02:
            return
        st["last_poll"] = now
        fired = 0
        hwo = st.get("hwo")
        if hwo:
            winmm = st["winmm"]
            keep = []
            for hdr, bufarr in st["hdrs"]:
                if hdr.dwFlags & 1:  # WHDR_DONE
                    try:
                        winmm.waveOutUnprepareHeader(hwo, ctypes.byref(hdr), ctypes.sizeof(hdr))
                    except Exception:  # noqa: BLE001
                        pass
                    fired += 1
                else:
                    keep.append((hdr, bufarr))
            st["hdrs"] = keep
        elif st.get("pending", 0) > 0 and now - st.get("last_cb", 0.0) >= 0.0107:
            fired = 1
            st["pending"] -= 1
        if not fired:
            return
        st["last_cb"] = now
        cb = getattr(self, "_sl_qcb", 0)
        if not cb:
            return
        for _ in range(min(fired, 4)):
            try:
                t = self.new_thread(cb, arg=getattr(self, "_sl_qitf", 0), name="slcb")
                t.regs[1] = getattr(self, "_sl_qctx", 0)
            except Exception:  # noqa: BLE001
                break

    def _h_jni(self, name: str) -> None:
        uc = self.uc
        c = self.jni_counts.get(name, 0) + 1
        self.jni_counts[name] = c
        show = c <= 3
        args = [self.x(i) for i in range(1, 6)]
        if name == "GetVersion":
            self.set_x0(0x00010006)
            return
        if name == "FindClass":
            s = self.rd_cstr(args[0]).decode("utf-8", "replace")
            if s in self.class_tokens:
                tok = self.class_tokens[s]
                if show:
                    self.log.log("JNI", f"FindClass('{s}') -> cached class 0x{tok:x}")
            else:
                self.next_token += 8
                tok = self.next_token
                self.class_tokens[s] = tok
                if show:
                    self.log.log("JNI", f"FindClass('{s}') -> fake class 0x{tok:x}")
            self.set_x0(tok)
            return
        if name in ("GetMethodID", "GetStaticMethodID", "GetFieldID", "GetStaticFieldID"):
            cls, nm, sig = args[0], self.rd_cstr(args[1]).decode("utf-8", "replace"), self.rd_cstr(args[2]).decode("utf-8", "replace")
            key = (cls, nm, sig, name)
            tok = self.jni_method_ids.get(key)
            if tok is None:
                self.next_token += 8
                tok = self.next_token
                self.jni_method_ids[key] = tok
                self.jni_method_info[tok] = (nm, sig, name)
                self.jni_method_cls[tok] = cls
                if show:
                    self.log.log("JNI", f"{name}(cls=0x{cls:x}, '{nm}', '{sig}') -> fake id 0x{tok:x}")
            self.set_x0(tok)
            return
        if name in ("NewGlobalRef", "NewLocalRef", "NewWeakGlobalRef"):
            self.set_x0(args[0])
            return
        if name in ("DeleteGlobalRef", "DeleteLocalRef", "DeleteWeakGlobalRef", "ExceptionClear",
                    "ExceptionDescribe", "PushLocalFrame", "PopLocalFrame", "MonitorEnter",
                    "MonitorExit", "UnregisterNatives", "FatalError", "Throw", "ThrowNew"):
            if name in ("Throw", "ThrowNew", "FatalError") and show:
                self.log.log("JNI", f"{name}(arg0=0x{args[0]:x})")
            self.set_x0(0)
            return
        if name == "ExceptionCheck":
            self.set_x0(0)
            return
        if name == "ExceptionOccurred":
            self.set_x0(0)
            return
        if name == "GetObjectClass":
            known = self.java_obj_class.get(args[0])
            if known is not None:
                self.set_x0(known)
                return
            self.next_token += 8
            self.set_x0(self.next_token)
            return
        if name == "IsSameObject":
            self.set_x0(1 if args[0] == args[1] else 0)
            return
        if name == "GetJavaVM":
            if args[0]:
                self.wr64(args[0], self.jvm_addr)
            self.set_x0(0)
            return
        if name == "NewStringUTF":
            s = self.rd_cstr(args[0]).decode("utf-8", "replace")
            self.next_token += 8
            tok = self.next_token
            self.jstrings[tok] = s
            if show:
                self.log.log("JNI", f"NewStringUTF('{s[:120]}') -> 0x{tok:x}")
            self.set_x0(tok)
            return
        if name == "GetStringUTFChars":
            tok, iscopy = args[0], args[1]
            s = self.jstrings.get(tok, "")
            p = self.write_cstr(s.encode("utf-8"))
            if iscopy:
                self.wr32(iscopy, 1)
            if show:
                self.log.log("JNI", f"GetStringUTFChars(0x{tok:x}) -> '{s[:80]}' @0x{p:x}")
            self.set_x0(p)
            return
        if name in ("GetStringLength", "GetStringUTFLength"):
            s = self.jstrings.get(args[0], "")
            self.set_x0(len(s.encode("utf-16-le")) // 2 if name == "GetStringLength" else len(s.encode("utf-8")))
            return
        if name == "ReleaseStringUTFChars":
            return
        if name == "RegisterNatives":
            cls_tok, methods, n = args[0], args[1], args[2]
            reg = self.java_natives.setdefault(cls_tok, {})
            for i in range(n):
                b = methods + i * 24
                try:
                    nm = self.rd_cstr(self.rd64(b)).decode("utf-8", "replace")
                    sg = self.rd_cstr(self.rd64(b + 8)).decode("utf-8", "replace")
                    fn = self.rd64(b + 16)
                except UcError:
                    break
                reg[nm] = (sg, fn)
                if c <= 30:
                    self.log.log("JNI", f"  RegisterNatives  {nm}{sg} -> 0x{fn:x} ({self.describe(fn)})")
            self.log.log("JNI", f"RegisterNatives(cls=0x{cls_tok:x}, n={n}) recorded {len(reg)} method(s) for class")
            self.set_x0(0)
            return
        if name == "GetArrayLength":
            self.set_x0(0)
            return
        if name.startswith("Call") or name.startswith("CallStatic") or name.startswith("CallNonvirtual"):
            if show:
                info = self.jni_method_info.get(args[1])
                mi = f"{info[0]}{info[1]}" if info else "?"
                self.log.log("JNI", f"{name}(obj/cls=0x{args[0]:x}, method=0x{args[1]:x} {mi}, ...)")
            obj = self.java_objects.get(args[0])
            info = self.jni_method_info.get(args[1])
            # Context.getCacheDir() / getFilesDir() etc.: return a fake java.io.File
            # pointing at the host files dir. Without this getCacheDir returned NULL,
            # so the native base-path string (0x405f36f8) stayed empty and the engine
            # never read or wrote WorldCache.bin (full world rebuild every launch).
            if info is not None and info[0] in (
                    "getCacheDir", "getFilesDir", "getExternalFilesDir",
                    "getExternalCacheDir", "getNoBackupFilesDir"):
                pdir = self.files_dir
                try:
                    pdir.mkdir(parents=True, exist_ok=True)
                except Exception:  # noqa: BLE001
                    pass
                self.next_token += 8
                ftok = self.next_token
                self.java_objects[ftok] = {"kind": "file", "path": str(pdir)}
                self.java_method_counts[info[0]] = self.java_method_counts.get(info[0], 0) + 1
                self.log.log("JNI", f"{info[0]}() -> fake File({str(pdir)!r}, tok=0x{ftok:x})")
                self.set_x0(ftok)
                return
            if info is not None and os.environ.get("PB_JAVA_CALLERS", "1").strip() not in ("", "0"):
                jcs = getattr(self, "java_method_callers", None)
                if jcs is None:
                    jcs = self.java_method_callers = {}
                s = jcs.setdefault(info[0], set())
                if len(s) < 64:
                    s.add(uc.reg_read(UC_ARM64_REG_LR))
            if obj is not None and info is not None:
                ret = self._jni_call_ret(name)
                va = args[2] if len(args) > 2 else 0
                if name.endswith("MethodA"):
                    val = self._java_event_method(obj, info[0], info[1], va, array=True)
                elif name.endswith("MethodV"):
                    val = self._java_event_method(obj, info[0], info[1], va)
                else:
                    val = self._java_event_method(obj, info[0], info[1], 0)
                self._set_jni_call_ret(ret, val)
                if isinstance(val, int):
                    self.java_method_rets[info[0]] = val
                if self.input_log_count < 300:
                    self.input_log_count += 1
                    self.log.log("INPUT", f"{obj.get('kind', 'obj')}.{info[0]}{info[1]} -> {val!r}")
                return
            ov = self.java_ret_override.get(info[0]) if info is not None else None
            if ov is not None:
                if info is not None:
                    self.java_method_counts[info[0]] = self.java_method_counts.get(info[0], 0) + 1
                    self.java_method_rets[info[0]] = ov
                if name.endswith("FloatMethod") or name.endswith("FloatMethodV") or name.endswith("FloatMethodA"):
                    self.ret_float(float(ov))
                elif name.endswith("DoubleMethod") or name.endswith("DoubleMethodV") or name.endswith("DoubleMethodA"):
                    self.ret_double(float(ov))
                else:
                    self.set_x0(ov & 0xFFFF_FFFF_FFFF_FFFF)
                return
            if info is not None:
                mn = info[0]
                self.java_method_counts[mn] = self.java_method_counts.get(mn, 0) + 1
                self.java_method_rets[mn] = 0
                last = self.java_method_rets.get(mn, 0)
            else:
                mn = "?"
                last = 0
            if name.endswith("FloatMethod") or name.endswith("FloatMethodV") or name.endswith("FloatMethodA"):
                self.ret_float(0.0)
            elif name.endswith("DoubleMethod") or name.endswith("DoubleMethodV") or name.endswith("DoubleMethodA"):
                self.ret_double(0.0)
            else:
                self.set_x0(0)
            return
        if name == "NewObject" or name == "NewObjectV" or name == "NewObjectA" or name == "AllocObject":
            self.next_token += 8
            tok = self.next_token
            if show:
                self.log.log("JNI", f"{name}(...) -> fake object 0x{tok:x}")
            self.set_x0(tok)
            return
        if show:
            self.log.log("JNI", f"{name}(x1=0x{args[0]:x}, x2=0x{args[1]:x}, x3=0x{args[2]:x}) -> 0 (default)")
        if name in ("NewDirectByteBuffer", "NewString", "GetObjectRefType", "GetDirectBufferCapacity"):
            self.set_x0(0)
        else:
            self.set_x0(0)

    # ------------------------------------------------------------- imports
    def _fmt(self, fmt: bytes, int_args: list[int], fp_args: list[float]) -> str:
        out = []
        i = 0
        ai = 0
        fi = 0
        while i < len(fmt):
            ch = fmt[i]
            if ch != 0x25:  # '%'
                out.append(chr(ch))
                i += 1
                continue
            i += 1
            if i < len(fmt) and fmt[i] == 0x25:
                out.append("%")
                i += 1
                continue
            spec = "%"
            while i < len(fmt) and chr(fmt[i]) in "-+ #0123456789.*'":
                spec += chr(fmt[i])
                i += 1
            length = ""
            while i < len(fmt) and chr(fmt[i]) in "hlzjLt":
                length += chr(fmt[i])
                i += 1
            if i >= len(fmt):
                break
            conv = chr(fmt[i])
            i += 1
            try:
                if conv == "s":
                    p = int_args[ai] if ai < len(int_args) else 0
                    ai += 1
                    s = self.rd_cstr(p).decode("utf-8", "replace")
                    out.append(("%" + spec[1:] + "s") % s if len(spec) > 1 else s)
                elif conv == "c":
                    v = int_args[ai] if ai < len(int_args) else 0
                    ai += 1
                    out.append(chr(v & 0xFF))
                elif conv in "di":
                    v = int_args[ai] if ai < len(int_args) else 0
                    ai += 1
                    if length in ("l", "ll", "z", "t"):
                        v = v - (1 << 64) if v >= (1 << 63) else v
                    else:
                        v &= 0xFFFFFFFF
                        v = v - (1 << 32) if v >= (1 << 31) else v
                    out.append(("%" + spec[1:] + "d") % v if len(spec) > 1 else str(v))
                elif conv in "uoxX":
                    v = int_args[ai] if ai < len(int_args) else 0
                    ai += 1
                    if length not in ("l", "ll", "z", "t"):
                        v &= 0xFFFFFFFF
                    out.append(("%" + spec[1:] + conv) % v if len(spec) > 1 else format(v, conv))
                elif conv == "p":
                    v = int_args[ai] if ai < len(int_args) else 0
                    ai += 1
                    out.append(f"0x{v:x}")
                elif conv in "fFeEgG":
                    v = fp_args[fi] if fi < len(fp_args) else 0.0
                    fi += 1
                    out.append(("%" + spec[1:] + conv) % v if len(spec) > 1 else str(v))
                else:
                    out.append(conv)
            except Exception:  # noqa: BLE001
                out.append(f"<{conv}?>")
        return "".join(out)

    def _printf_args(self, fmt_arg_index: int, arg_start: int, max_int: int = 12):
        ints = [self.x(i) for i in range(arg_start, max_int)]
        fps = [self.d(i) for i in range(8)]
        return ints, fps

    # ---- cooperative libc callbacks (qsort / bsearch) ---------------------
    def _qsort_gen(self, elems):
        """Bottom-up merge sort generator: yields (elem_a, elem_b), receives cmp result."""
        n = len(elems)
        src = list(elems)
        dst = [None] * n
        width = 1
        while width < n:
            for left in range(0, n, 2 * width):
                mid = min(left + width, n)
                right = min(left + 2 * width, n)
                i, j, k = left, mid, left
                while i < mid and j < right:
                    r = yield (src[i], src[j])
                    if r <= 0:
                        dst[k] = src[i]
                        i += 1
                    else:
                        dst[k] = src[j]
                        j += 1
                    k += 1
                while i < mid:
                    dst[k] = src[i]
                    i += 1
                    k += 1
                while j < right:
                    dst[k] = src[j]
                    j += 1
                    k += 1
            src, dst = dst, src
            width *= 2
        return src

    # Known pure qsort comparators (guest-code fingerprint). Running them via a
    # Python sort avoids ~N log N guest-thread round trips (which took hours for
    # the 55k-record world table).
    _QSORT_FAST_COMPARATORS = {
        0x404A7B5C: (0xb9400008, 0xb9400029, 0x6b09011f, 0x540000a1, 0xb9400408,
                     0xb9400429, 0x4b090100, 0xd65f03c0, 0x12800008, 0x5a883500,
                     0xd65f03c0),
        # 0x401462dc: 20-byte elements; compares big-endian keys in order:
        # rev64 @0 (be64), rev32 @8 (be32), be24 from bytes 12..14, then
        # signed i32 difference at offset 16.
        0x401462DC: (0xf9400008, 0xf9400029, 0xdac00d08, 0xdac00d29, 0xeb09011f,
                     0x54000161, 0xb9400808, 0xb9400829, 0x5ac00908, 0x5ac00929,
                     0xeb09011f, 0x540000a1, 0x2a1f03e8, 0x340000ff, 0x2a0803e0,
                     0xd65f03c0, 0xeb09011f, 0x12800008, 0x5a883508, 0x35ffff68,
                     0x39403808, 0x79401809, 0x3940382a, 0x7940182b, 0x2a084128,
                     0x2a0a4169, 0x5ac00908, 0x5ac00929, 0x6b09011f, 0x1a9f97e8,
                     0x5a9f2108, 0x35fffde8, 0xb9401008, 0xb9401029, 0x4b090108,
                     0x2a0803e0, 0xd65f03c0),
    }

    def _qsort_fast_cmp(self, compar: int, size: int):
        """Python equivalent of a fingerprint-verified guest comparator."""
        if compar == 0x404A7B5C and size >= 8:
            u = struct.Struct("<Ii")

            def _cmp(ea: bytes, eb: bytes) -> int:
                a0, a4 = u.unpack_from(ea, 0)
                b0, b4 = u.unpack_from(eb, 0)
                if a0 != b0:
                    return -1 if a0 < b0 else 1
                d = (a4 - b4) & 0xFFFFFFFF
                if d >= 0x80000000:
                    d -= 0x100000000
                return d

            return _cmp
        if compar == 0x401462DC and size >= 20:
            i32 = struct.Struct("<i")

            def _cmp20(ea: bytes, eb: bytes) -> int:
                a0 = int.from_bytes(ea[0:8], "big")
                b0 = int.from_bytes(eb[0:8], "big")
                if a0 != b0:
                    return -1 if a0 < b0 else 1
                a1 = int.from_bytes(ea[8:12], "big")
                b1 = int.from_bytes(eb[8:12], "big")
                if a1 != b1:
                    return -1 if a1 < b1 else 1
                a2 = int.from_bytes(ea[12:15], "big")
                b2 = int.from_bytes(eb[12:15], "big")
                if a2 != b2:
                    return -1 if a2 < b2 else 1
                d = (i32.unpack_from(ea, 16)[0] - i32.unpack_from(eb, 16)[0]) & 0xFFFFFFFF
                if d >= 0x80000000:
                    d -= 0x100000000
                return d

            return _cmp20
        return None

    def _qsort_try_fast(self, base: int, nmemb: int, size: int, compar: int,
                        elems: list[bytes]) -> bool:
        words = self._QSORT_FAST_COMPARATORS.get(compar)
        if words is None:
            return False
        cmp_fn = self._qsort_fast_cmp(compar, size)
        if cmp_fn is None:
            return False
        try:
            got = struct.unpack(f"<{len(words)}I", self.rd(compar, 4 * len(words)))
        except Exception:  # noqa: BLE001
            return False
        if got != words:
            return False
        try:
            import functools
            elems.sort(key=functools.cmp_to_key(cmp_fn))
            self.wr(base, b"".join(elems))
        except Exception:  # noqa: BLE001
            return False
        self.log.log("LIBC", f"qsort fast-path (known comparator 0x{compar:x}, n={nmemb})")
        return True

    def _qsort_start(self, base: int, nmemb: int, size: int, compar: int) -> None:
        self.log.log("LIBC", f"qsort(base=0x{base:x}, n={nmemb}, size={size}, compar=0x{compar:x})")
        if nmemb <= 1 or size <= 0 or not compar:
            return
        try:
            raw = self.rd(base, nmemb * size)
        except Exception:  # noqa: BLE001
            return
        elems = [raw[i * size:(i + 1) * size] for i in range(nmemb)]
        if self._qsort_try_fast(base, nmemb, size, compar, elems):
            return
        token = self.next_token
        self.next_token += 8
        job = {
            "base": base, "size": size, "compar": compar,
            "gen": self._qsort_gen(elems), "waiter": self.cur, "token": token,
            "scratch": self.alloc(size * 2),
        }
        self._sort_jobs[token] = job
        self._qsort_advance(job)
        self.block_current("qsort", token, ret=0)

    def _qsort_advance(self, job: dict, cmp_res: int | None = None) -> None:
        try:
            pair = next(job["gen"]) if cmp_res is None else job["gen"].send(cmp_res)
        except StopIteration as done:
            try:
                self.wr(job["base"], b"".join(done.value))
            except Exception:  # noqa: BLE001
                pass
            try:
                self.free_block(job["scratch"])
            except Exception:  # noqa: BLE001
                pass
            self._sort_jobs.pop(job["token"], None)
            self._qsort_tid = None
            waiter = job["waiter"]
            if waiter is not None and waiter.state == "blocked":
                self._make_runnable(waiter, 0)
            return
        a, b = pair
        scratch = job["scratch"]
        size = job["size"]
        self.wr(scratch, a)
        self.wr(scratch + size, b)

        def _cmp_done(t, _job=job):
            r = t.retval & 0xFFFFFFFF
            if r >= 0x80000000:
                r -= 0x100000000
            self._qsort_advance(_job, r)

        # Comparator is a short leaf function; skip the 16 KiB TLS zeroing
        # (it dominated the per-comparison cost on large qsort runs).
        t = self.new_thread(job["compar"], scratch, on_exit=_cmp_done, name="qsort",
                            zero_tls=False)
        self._qsort_tid = t.tid
        t.regs[1] = (scratch + size) & MASK64

    def _bsearch_gen(self, base: int, nmemb: int, size: int, elems):
        lo, hi = 0, nmemb
        while lo < hi:
            mid = (lo + hi) // 2
            r = yield elems[mid]
            if r == 0:
                return base + mid * size
            if r < 0:
                hi = mid
            else:
                lo = mid + 1
        return 0

    def _bsearch_start(self, key: int, base: int, nmemb: int, size: int, compar: int) -> None:
        self.log.log("LIBC", f"bsearch(key=0x{key:x}, base=0x{base:x}, n={nmemb}, size={size})")
        if nmemb <= 0 or size <= 0 or not compar:
            self.set_x0(0)
            return
        try:
            raw = self.rd(base, nmemb * size)
        except Exception:  # noqa: BLE001
            self.set_x0(0)
            return
        elems = [raw[i * size:(i + 1) * size] for i in range(nmemb)]
        token = self.next_token
        self.next_token += 8
        job = {
            "key": key, "base": base, "size": size, "compar": compar,
            "gen": self._bsearch_gen(base, nmemb, size, elems),
            "waiter": self.cur, "token": token, "scratch": self.alloc(size),
        }
        self._sort_jobs[token] = job
        self._bsearch_advance(job)
        self.block_current("bsearch", token, ret=0)

    def _bsearch_advance(self, job: dict, cmp_res: int | None = None) -> None:
        try:
            elem = next(job["gen"]) if cmp_res is None else job["gen"].send(cmp_res)
        except StopIteration as done:
            result = done.value or 0
            try:
                self.free_block(job["scratch"])
            except Exception:  # noqa: BLE001
                pass
            self._sort_jobs.pop(job["token"], None)
            waiter = job["waiter"]
            if waiter is not None and waiter.state == "blocked":
                self._make_runnable(waiter, result)
            return
        scratch = job["scratch"]
        self.wr(scratch, elem)

        def _cmp_done(t, _job=job):
            r = t.retval & 0xFFFFFFFF
            if r >= 0x80000000:
                r -= 0x100000000
            self._bsearch_advance(_job, r)

        t = self.new_thread(job["compar"], job["key"], on_exit=_cmp_done, name="bsearch")
        t.regs[1] = scratch & MASK64

    # ---- Android/Bionic-compatible random()/rand() -------------------------
    # Bionic (libc/upstream-netbsd/common/lib/libc/stdlib/random.c, built with
    # USE_BETTER_RANDOM) uses the NetBSD/BSD 31-entry additive-feedback table.
    # rand()/srand() are aliases of random()/srandom() in bionic (bionic/rand.cpp).
    _BIONIC_RANDTBL = (
        0x991539b1, 0x16a5bce3, 0x6774a4cd, 0x3e01511e, 0x4e508aaa, 0x61048c05,
        0xf5500617, 0x846b7115, 0x6a19892c, 0x896a97af, 0xdb48f936, 0x14898454,
        0x37ffd106, 0xb58bff9c, 0x59e17104, 0xcf918a49, 0x09378c83, 0x52c7a471,
        0x8d293ea9, 0x1f4fc301, 0xc3db71be, 0x39b44e1c, 0xf8a44ef9, 0x4c8b80b1,
        0x19edc328, 0x87bf4bdd, 0xc9b240e5, 0xe9ee4b1b, 0x4382aee7, 0x535b6b41,
        0xf3bec5da,
    )

    def _rand_reset(self) -> None:
        self._rand_tbl = list(self._BIONIC_RANDTBL)
        self._rand_fptr = 3
        self._rand_rptr = 0

    def _rand_seed(self, seed: int) -> None:
        # srandom_unlocked(): state[0] = seed; state[i] = Park-Miller(state[i-1]).
        st = [0] * 31
        st[0] = seed & 0xFFFFFFFF
        for i in range(1, 31):
            prev = st[i - 1]
            if prev >= 0x80000000:  # C int is signed; match truncating / and %
                prev -= 0x100000000
            hi = int(prev / 127773)  # truncate toward zero like C
            lo = prev - hi * 127773
            test = 16807 * lo - 2836 * hi
            if test <= 0:
                test += 0x7FFFFFFF
            st[i] = test & 0xFFFFFFFF
        self._rand_tbl = st
        self._rand_fptr = 3
        self._rand_rptr = 0
        for _ in range(310):
            self._rand_next()

    def _rand_next(self) -> int:
        if self._rand_tbl is None:
            self._rand_reset()
        st = self._rand_tbl
        f = self._rand_fptr
        r = self._rand_rptr
        v = (st[f] + st[r]) & 0xFFFFFFFF
        st[f] = v
        val = (v >> 1) & 0x7FFFFFFF
        f += 1
        if f >= 31:
            f = 0
            r += 1
        else:
            r += 1
            if r >= 31:
                r = 0
        self._rand_fptr = f
        self._rand_rptr = r
        return val

    def _h_import(self, name: str) -> None:
        uc = self.uc
        x = self.x
        n = name

        # ---- log -----------------------------------------------------
        if n == "__android_log_print":
            prio = x(0)
            tag = self.rd_cstr(x(1)).decode("utf-8", "replace")
            fmt = self.rd_cstr(x(2))
            ints = [x(i) for i in range(3, 8)] + [self.rd64(uc.reg_read(UC_ARM64_REG_SP) + 8 * i) for i in range(5)]
            fps = [self.d(i) for i in range(8)]
            msg = self._fmt(fmt, ints, fps)
            self.log.log("ALOG", f"({prio}) {tag}: {msg[:600]}")
            self.set_x0(len(msg))
            return
        if n in ("__android_log_write", "syslog", "fputc", "fputs"):
            if n == "__android_log_write":
                prio = x(0)
                tag = self.rd_cstr(x(1)).decode("utf-8", "replace")
                msg = self.rd_cstr(x(2)).decode("utf-8", "replace")
                self.log.log("ALOG", f"({prio}) {tag}: {msg[:600]}")
                self.set_x0(len(msg))
            else:
                self.set_x0(0)
            return
        if n in ("__android_log_assert", "__assert2", "__assert", "abort", "_exit", "exit",
                 "android_set_abort_message", "__stack_chk_fail", "pthread_exit", "kill", "raise",
                 "longjmp", "siglongjmp"):
            details = ""
            try:
                if n == "__android_log_assert":
                    details = f"cond='{self.rd_cstr(x(0))}', tag='{self.rd_cstr(x(1))}', fmt='{self.rd_cstr(x(2))}'"
                elif n == "__assert2":
                    fname = self.rd_cstr(x(0)).decode("utf-8", "replace")
                    funcname = self.rd_cstr(x(2)).decode("utf-8", "replace")
                    expr = self.rd_cstr(x(3)).decode("utf-8", "replace")
                    details = f"file='{fname}', line={x(1)}, func='{funcname}', expr='{expr}'"
                    if "ROAD_CheckWorldSignature" in funcname:
                        try:
                            b = self.base
                            cnt = self.rd32(b + 0x45607c8)
                            f2 = self.rd32(b + 0x45607fc)
                            f3 = self.rd32(b + 0x4560800)
                            f4 = self.rd32(b + 0x4560758)
                            ptr = self.rd64(b + 0x45607c0)
                            cap = self.rd32(b + 0x45607cc)
                            sig = (f"SIG count={cnt} (exp {0xd76b}) f2=0x{f2:x} (exp 0x6a0e) "
                                   f"f3=0x{f3:x} (exp 0x7f8a) f4=0x{f4:x} (exp 0x126b) "
                                   f"cap={cap} ptr=0x{ptr:x}")
                            if 0 < cnt <= 200000 and ptr:
                                raw = self.rd(ptr, cnt * 0x88)
                                h = 0x811C9DC5
                                for off in range(0, cnt * 0x88, 0x88):
                                    v1 = int.from_bytes(raw[off + 0x48:off + 0x4c], "little")
                                    v2 = int.from_bytes(raw[off + 0x50:off + 0x54], "little")
                                    v3 = int.from_bytes(raw[off + 0x2c:off + 0x30], "little")
                                    h = ((h ^ v1) * 0x01000193) & 0xFFFFFFFF
                                    h = ((h ^ v2) * 0x01000193) & 0xFFFFFFFF
                                    h = ((h ^ v3) * 0x01000193) & 0xFFFFFFFF
                                rec0 = raw[:0x88]
                                sig += (f" | hash=0x{h:08x} (exp 0xe71157a0) "
                                        f"rec0[2c]={int.from_bytes(rec0[0x2c:0x30],'little'):#x} "
                                        f"rec0[48]={int.from_bytes(rec0[0x48:0x4c],'little'):#x} "
                                        f"rec0[50]={int.from_bytes(rec0[0x50:0x54],'little'):#x}")
                            self.log.log("STOP", sig)
                        except Exception as sig_exc:  # noqa: BLE001
                            self.log.log("STOP", f"SIG dump failed: {sig_exc!r}")
                elif n == "android_set_abort_message":
                    details = f"msg='{self.rd_cstr(x(0)).decode('utf-8', 'replace')}'"
                elif n in ("_exit", "exit"):
                    details = f"code={x(0)}"
            except Exception:  # noqa: BLE001
                pass
            self.log.log("STOP", f"{n} called ({details}) from {self.describe(x(30))} "
                                  f"[thread={self.cur.name} bt: {self._backtrace()}]")
            raise StopExecution(n)

        # ---- memory --------------------------------------------------
        # Heap attribution uses the REAL guest LR register (UC_ARM64_REG_LR):
        # self.x(30) reads the [sp+0xb0] stack slot, not x30 (cache12 first try
        # logged stack pointers there).
        if n == "malloc":
            self.set_x0(self.alloc(x(0), lr=self._alloc_lr()))
            return
        if n == "calloc":
            a, b = x(0), x(1)
            if a and b > MASK64 // a:  # size_t overflow: calloc must fail, not wrap
                self.set_x0(0)
                return
            total = a * b
            addr = self.alloc(total, lr=self._alloc_lr())
            self.wr(addr, b"\x00" * total)
            self.set_x0(addr)
            return
        if n == "realloc":
            old, size = x(0), x(1)
            lr = self._alloc_lr()
            if old == 0:
                self.set_x0(self.alloc(size, lr=lr))
                return
            if size == 0:
                self._free_any(old)
                self.set_x0(0)
                return
            if self._is_fast_heap_ptr(old):
                # Reached only when the C++ handler passed the call down (fast heap
                # full). Move the block to the Python heap, copying the old payload.
                cap = self.uc.fastheap_usable_size(old)
                new = self.alloc(size, lr=lr)
                if cap:
                    self.wr(new, self.rd(old, min(cap, size)))
                self.uc.fastheap_free(old)
                self.set_x0(new)
                return
            oldsz = self.alloc_sizes.get(old, 0)
            blk = self._blk_sizes.get(old, 0)
            if old in self.alloc_sizes and blk >= ((size + 15) & ~15):
                # Existing block already large enough: shrink in place.
                self.alloc_sizes[old] = size
                self.set_x0(old)
                return
            new = self.alloc(size, lr=lr)
            if oldsz:
                self.wr(new, self.rd(old, min(oldsz, size)))
            self.free_block(old)
            self.set_x0(new)
            return
        if n == "free":
            self._free_any(x(0))
            return
        if n == "malloc_usable_size":
            if self._is_fast_heap_ptr(x(0)):
                self.set_x0(self.uc.fastheap_usable_size(x(0)))
            else:
                self.set_x0(self.alloc_sizes.get(x(0), 0))
            return
        if n in ("memalign", "aligned_alloc"):
            al = x(0) if n == "memalign" else x(1)
            sz = x(1) if n == "memalign" else x(0)
            self.set_x0(self.alloc(sz, max(al, 16), lr=self._alloc_lr()))
            return
        if n == "posix_memalign":
            pp, al, sz = x(0), x(1), x(2)
            self.wr64(pp, self.alloc(sz, max(al, 16), lr=self._alloc_lr()))
            self.set_x0(0)
            return
        if n in ("memcpy", "memmove"):
            dst, src, cnt = x(0), x(1), x(2)
            self.wr(dst, self.rd(src, cnt))
            self.set_x0(dst)
            return
        if n == "memset":
            dst, c, cnt = x(0), x(1) & 0xFF, x(2)
            self.wr(dst, bytes([c]) * cnt)
            self.set_x0(dst)
            return
        if n in ("__memcpy_chk", "__memmove_chk", "__memset_chk", "__strcpy_chk", "__strncpy_chk",
                 "__strcat_chk", "__strncat_chk", "__snprintf_chk", "__vsnprintf_chk", "__vsprintf_chk",
                 "__sprintf_chk", "__fprintf_chk", "__vfprintf_chk", "__printf_chk"):
            if n == "__memcpy_chk":
                self.wr(x(0), self.rd(x(1), x(2)))
                self.set_x0(x(0))
                return
            if n == "__memmove_chk":
                self.wr(x(0), self.rd(x(1), x(2)))
                self.set_x0(x(0))
                return
            if n == "__memset_chk":
                self.wr(x(0), bytes([x(1) & 0xFF]) * x(2))
                self.set_x0(x(0))
                return
            if n == "__strcpy_chk":
                s = self.rd_cstr(x(1))
                self.wr(x(0), s + b"\x00")
                self.set_x0(x(0))
                return
            if n == "__strcat_chk":
                s = self.rd_cstr(x(0)) + self.rd_cstr(x(1))
                self.wr(x(0), s + b"\x00")
                self.set_x0(x(0))
                return
            if n == "__snprintf_chk":
                self._do_snprintf(x(0), x(1), x(4), 5)
                return
            if n in ("__vsnprintf_chk", "__vsprintf_chk"):
                self.log.log("LIBC", f"{n} unsupported variadic-object call")
                self.set_x0(-1)
                return
            self.set_x0(0)
            return
        if n == "memcmp":
            a, b, cnt = self.rd(x(0), x(2)), self.rd(x(1), x(2)), x(2)
            self.set_x0(0 if cnt == 0 else (-1 if a < b else (1 if a > b else 0)))
            return
        if n in ("bcmp",):
            a, b = self.rd(x(0), x(2)), self.rd(x(1), x(2))
            self.set_x0(0 if a == b else 1)
            return
        if n == "memchr":
            data, c, cnt = self.rd(x(0), x(2)), x(1) & 0xFF, x(2)
            idx = data.find(bytes([c]))
            self.set_x0(x(0) + idx if idx >= 0 else 0)
            return
        if n == "strlen":
            self.set_x0(len(self.rd_cstr(x(0), 1 << 20)))
            return
        if n == "strnlen":
            self.set_x0(min(len(self.rd_cstr(x(0), x(1))), x(1)))
            return
        if n in ("strcmp", "strcasecmp"):
            a, b = self.rd_cstr(x(0)), self.rd_cstr(x(1))
            if n == "strcasecmp":
                a, b = a.lower(), b.lower()
            self.set_x0(0 if a == b else (-1 if a < b else 1))
            return
        if n in ("strncmp", "strncasecmp"):
            a, b, cnt = self.rd_cstr(x(0)), self.rd_cstr(x(1)), x(2)
            a, b = a[:cnt], b[:cnt]
            if n == "strncasecmp":
                a, b = a.lower(), b.lower()
            self.set_x0(0 if a == b else (-1 if a < b else 1))
            return
        if n in ("strcpy", "stpcpy"):
            s = self.rd_cstr(x(1))
            self.wr(x(0), s + b"\x00")
            self.set_x0(x(0) + len(s) if n == "stpcpy" else x(0))
            return
        if n == "strncpy":
            s = self.rd_cstr(x(1))[:x(2)]
            self.wr(x(0), s + b"\x00" * (x(2) - len(s)))
            self.set_x0(x(0))
            return
        if n == "strcat":
            s = self.rd_cstr(x(0)) + self.rd_cstr(x(1))
            self.wr(x(0), s + b"\x00")
            self.set_x0(x(0))
            return
        if n == "strncat":
            base = self.rd_cstr(x(0))
            s = base + self.rd_cstr(x(1))[:x(2)]
            self.wr(x(0), s + b"\x00")
            self.set_x0(x(0))
            return
        if n == "strchr":
            idx = self.rd_cstr(x(0)).find(bytes([x(1) & 0xFF]))
            self.set_x0(x(0) + idx if idx >= 0 else 0)
            return
        if n == "strrchr":
            idx = self.rd_cstr(x(0)).rfind(bytes([x(1) & 0xFF]))
            self.set_x0(x(0) + idx if idx >= 0 else 0)
            return
        if n == "strstr":
            hay, needle = self.rd_cstr(x(0)), self.rd_cstr(x(1))
            idx = hay.find(needle)
            self.set_x0(x(0) + idx if idx >= 0 else 0)
            return
        if n == "strdup":
            self.set_x0(self.write_cstr(self.rd_cstr(x(0))))
            return
        if n == "remove":
            path = self.rd_cstr(x(0)).decode("utf-8", "replace")
            try:
                p = Path(path)
                if not p.is_absolute():
                    p = self.files_dir / path
                p = p.resolve()
                if str(p).startswith(str(self.files_dir.resolve()) + os.sep) and p.is_file():
                    p.unlink()
                    self.log.log("SYS", f"remove('{path}') -> 0 (deleted)")
                    self.set_x0(0)
                    return
            except Exception:  # noqa: BLE001
                pass
            self.log.log("SYS", f"remove('{path}') -> -1")
            self.set_x0(-1)
            return
        if n == "rename":
            old_p = self.rd_cstr(x(0)).decode("utf-8", "replace")
            new_p = self.rd_cstr(x(1)).decode("utf-8", "replace")
            try:
                a = Path(old_p)
                if not a.is_absolute():
                    a = self.files_dir / old_p
                b = Path(new_p)
                if not b.is_absolute():
                    b = self.files_dir / new_p
                a, b = a.resolve(), b.resolve()
                if str(a).startswith(str(ROOT.resolve())) and str(b).startswith(str(ROOT.resolve())):
                    os.replace(a, b)
                    self.log.log("SYS", f"rename('{old_p}', '{new_p}') -> 0 (host)")
                    self.set_x0(0)
                    return
            except Exception as exc:  # noqa: BLE001
                self.log.log("SYS", f"rename('{old_p}', '{new_p}') failed: {exc!r}")
            self.set_x0(-1)
            return
            return
        if n == "strndup":
            self.set_x0(self.write_cstr(self.rd_cstr(x(0), x(1))))
            return
        if n == "strerror_r":
            msg = f"errno {x(0)}".encode()
            if x(2):
                self.wr(x(1), msg[:max(x(2) - 1, 0)] + b"\x00")
            self.set_x0(0)
            return
        if n == "strerror":
            self.set_x0(self.write_cstr(f"errno {x(0)}".encode()))
            return
        if n in ("atoi", "atol", "atoll"):
            s = self.rd_cstr(x(0)).strip()
            try:
                self.set_x0(int(s.split()[0]) & 0xFFFFFFFFFFFFFFFF)
            except Exception:  # noqa: BLE001
                self.set_x0(0)
            return
        if n in ("strtol", "strtoll", "strtoul", "strtoull"):
            s = self.rd_cstr(x(0))
            base = x(2) or 10
            endp = x(1)
            cut = 0
            while cut < len(s) and chr(s[cut]) in " \t\n\r+-":
                cut += 1
            st = cut
            digits = "0123456789abcdefghijklmnopqrstuvwxyz"[:base]
            while cut < len(s) and chr(s[cut]).lower() in digits:
                cut += 1
            txt = s[:cut].decode("ascii", "ignore")
            try:
                val = int(txt, base)
            except Exception:  # noqa: BLE001
                val = 0
            if endp:
                self.wr64(endp, x(0) + (cut if txt else 0))
            self.set_x0(val & 0xFFFFFFFFFFFFFFFF)
            return
        if n in ("strtod", "strtof", "strtold"):
            try:
                s = self.rd_cstr(x(0)).decode("ascii", "replace").strip()
                val = float(s.split()[0])
            except Exception:  # noqa: BLE001
                val = 0.0
            if x(1):
                try:
                    self.wr64(x(1), x(0))
                except UcError:
                    pass
            self.ret_float(val) if n == "strtof" else self.ret_double(val)
            return
        if n == "__errno":
            self.set_x0(self.cur.tls + 0x1000)
            return
        if n in ("wcstol", "wcstoul", "wcstoll", "wcstoull", "wcstod", "wcstof", "wcstold"):
            self.set_x0(0)
            if n in ("wcstod", "wcstold"):
                self.ret_double(0.0)
            return
        if n in ("abs", "labs", "llabs"):
            v = x(0)
            if v >= (1 << 63):
                v -= 1 << 64
            self.set_x0(abs(v))
            return
        if n == "qsort":
            self._qsort_start(x(0), x(1), x(2), x(3))
            return
        if n == "bsearch":
            self._bsearch_start(x(0), x(1), x(2), x(3), x(4))
            return

        # ---- stdio / formatting -------------------------------------
        if n in ("snprintf", "sprintf", "vsnprintf", "vsprintf", "vasprintf", "swprintf"):
            if n == "snprintf":
                self._do_snprintf(x(0), x(1), x(2), 3)
                return
            if n == "sprintf":
                self._do_snprintf(x(0), 1 << 30, x(1), 2)
                return
            if n in ("vasprintf",):
                self.log.log("LIBC", "vasprintf unsupported")
                self.set_x0(-1)
                return
            self.log.log("LIBC", f"{n} with va_list unsupported")
            self.set_x0(-1)
            return
        if n in ("fprintf", "vfprintf", "printf", "puts", "fwrite", "fread", "fopen", "fclose", "fflush",
                 "fgets", "fputs", "fputc", "fgetc", "vfprintf", "setvbuf", "fileno", "fdopen",
                 "funopen", "fseek", "fseeko", "ftell", "ftello", "ferror", "feof", "fsync",
                 "ftruncate", "open_memstream", "fscanf"):
            self._h_stdio(n)
            return

        # ---- time / system -------------------------------------------
        if n == "clock_gettime":
            clk, ts = x(0), x(1)
            t = time.time() if clk == 0 else time.monotonic()
            if ts:
                self.wr64(ts, int(t))
                self.wr64(ts + 8, int((t % 1) * 1e9))
            self.set_x0(0)
            return
        if n == "gettimeofday":
            tv = x(0)
            t = time.time()
            if tv:
                self.wr64(tv, int(t))
                self.wr64(tv + 8, int((t % 1) * 1e6))
            self.set_x0(0)
            return
        if n in ("nanosleep", "usleep", "sleep"):
            if n == "sleep" and not getattr(self, "_fatal_dumped", False) and \
                    uc.reg_read(UC_ARM64_REG_LR) == self.base + 0x1131e8:
                # Engine fatal path on graphics init failure: while (1) sleep(1); after
                # calling its error reporter. Dump the reporter's message strings once.
                self._fatal_dumped = True
                try:
                    mid = self.rd64(self.base + 0x5E2578)
                    info = self.jni_method_info.get(mid)
                    mn = f"{info[0]}{info[1]}" if info else "unknown"
                    obj = self.rd64(self.rd64(self.rd64(self.base + 0x5E24D8) + 0x10) + 0x18)
                    self.log.log("FATAL", "engine entered fatal sleep loop after graphics init failure; "
                                          f"it calls Java method id {mid:#x} ({mn}) on object 0x{obj:x} via "
                                          f"CallVoidMethodV(env=0x{self.rd64(self.base + 0x5E24C8):x})")
                except Exception as exc:  # noqa: BLE001
                    self.log.log("FATAL", f"engine entered fatal sleep loop (could not resolve reporter call: {exc!r})")
            if n == "nanosleep":
                req = x(0)
                secs = self.rd64(req) + self.rd64(req + 8) / 1e9 if req else 0
            elif n == "usleep":
                secs = x(0) / 1e6
            else:
                secs = x(0)
            if secs > 0:
                # Cooperative sleep: park this thread until its wake time, keep others running.
                self.cur.wake_time = time.time() + min(secs, 5.0)
                self.block_current("sleep", 0)
            else:
                self.yield_current(0)
            return
        if n == "time":
            if x(0):
                self.wr64(x(0), int(time.time()))
            self.set_x0(int(time.time()))
            return
        if n in ("getpid", "gettid", "getppid", "getuid", "geteuid", "getgid", "getegid"):
            self.set_x0(1000)
            return
        if n == "getauxval":
            typ = x(0)
            table = {3: 0x400000, 6: 4096, 16: 0x3, 17: 0, 25: TLS_BASE + 0x100, 11: 1000, 12: 1000,
                     13: 1000, 14: 1000, 23: 0, 24: 0, 31: 0, 26: 0, 6: 4096}
            val = table.get(typ, 0)
            if typ == 25 and not getattr(self, "_rand_written", False):
                self.wr(TLS_BASE + 0x100, bytes(range(16)))
                self._rand_written = True
            self.set_x0(val)
            return
        if n == "sysconf":
            k = x(0)
            self.set_x0(6 if k in (96, 97, 98) else (4096 if k in (30, 39) else (2 if k == 2 else 1)))
            return
        if n in ("getrlimit", "setrlimit", "prlimit", "prctl", "getrusage", "sched_yield",
                 "sched_getaffinity", "sched_setaffinity", "setpriority", "getpriority",
                 "sysinfo", "uname", "getrandom", "getentropy"):
            if n in ("getrandom", "getentropy") and x(0):
                import os as _os
                self.wr(x(0), _os.urandom(x(1)))
                self.set_x0(x(1))
                return
            self.set_x0(0)
            return
        if n == "getpagesize":
            self.set_x0(4096)
            return
        if n == "syscall":
            self.log.log("SYSCALL", f"syscall({x(0)}, 0x{x(1):x}, 0x{x(2):x}, 0x{x(3):x}) -> -1", 20, key="syscall")
            self.set_x0(-1)
            return
        if n == "getenv":
            self.set_x0(0)
            return
        if n == "__system_property_get":
            k = self.rd_cstr(x(0)).decode("utf-8", "replace")
            vals = {"ro.build.version.sdk": b"33", "ro.product.model": b"PC", "ro.build.version.release": b"13"}
            v = vals.get(k, b"")
            if x(1):
                self.wr(x(1), v + b"\x00")
            self.set_x0(len(v))
            return
        if n == "__cxa_atexit":
            self.log.log("CXA", f"__cxa_atexit(fn=0x{x(0):x}, arg=0x{x(1):x}, dso=0x{x(2):x}) -> 0", 10, key=n)
            self.set_x0(0)
            return
        if n in ("__cxa_finalize", "__cxa_thread_atexit_impl", "__cxa_thread_atexit",
                 "__register_atfork", "__cxa_guard_abort"):
            self.set_x0(0)
            return
        if n in ("__cxa_guard_acquire", "__cxa_guard_release", "__cxa_guard_init"):
            p = x(0)
            if n == "__cxa_guard_init":
                if p:
                    self.wr64(p, 0)
                self.set_x0(p)
            elif n == "__cxa_guard_acquire":
                v = self.rd(p, 8)
                if v == b"\x00" * 8:
                    self.wr(p, bytes([1]) + b"\x00" * 7)
                    self.set_x0(1)
                else:
                    self.set_x0(0)
            else:
                self.wr(p, bytes([1]) + b"\x00" * 7)
            return
        if n in ("__cxa_allocate_exception", "__cxa_allocate_dependent_exception"):
            self.set_x0(self.alloc(x(0)))
            return
        if n in ("__cxa_free_exception", "__cxa_free_dependent_exception", "__cxa_decrement_exception_refcount",
                 "__cxa_increment_exception_refcount", "__cxa_end_catch"):
            self.set_x0(0)
            return
        if n in ("__cxa_throw", "__cxa_rethrow", "__cxa_rethrow_primary_exception", "__cxa_call_terminate",
                 "__cxa_call_unexpected", "__cxa_bad_cast", "__cxa_bad_typeid", "__cxa_throw_bad_array_new_length",
                 "__clang_call_terminate"):
            self.log.log("STOP", f"C++ exception path: {n}(x0=0x{x(0):x}, x1=0x{x(1):x}) from {self.describe(x(30))}")
            raise StopExecution(n)
        if n in ("__cxa_begin_catch", "__cxa_get_exception_ptr", "__cxa_current_primary_exception",
                 "__cxa_current_exception_type", "__cxa_get_globals", "__cxa_get_globals_fast",
                 "__cxa_uncaught_exceptions", "__cxa_uncaught_exception", "_ZSt18uncaught_exceptionv",
                 "_ZSt19uncaught_exceptionsv", "__cxxabiv1::__cxa_get_globals" ):
            if n in ("__cxa_get_globals", "__cxa_get_globals_fast"):
                self.set_x0(TLS_BASE + 0x3000)
            else:
                self.set_x0(0)
            return
        if n in ("__cxa_demangle",):
            self.set_x0(0)
            return
        if n in ("_Znwm", "_Znam", "_ZnwmRKSt9nothrow_t", "_ZnamRKSt9nothrow_t"):
            self.set_x0(self.alloc(x(0)))
            return
        if n in ("_ZnwmSt11align_val_t", "_ZnamSt11align_val_t", "_ZnwmSt11align_val_tRKSt9nothrow_t",
                 "_ZnamSt11align_val_tRKSt9nothrow_t"):
            self.set_x0(self.alloc(x(0), max(x(1), 16)))
            return
        if n in ("_ZdlPv", "_ZdaPv", "_ZdlPvm", "_ZdaPvm", "_ZdlPvRKSt9nothrow_t", "_ZdaPvRKSt9nothrow_t",
                 "_ZdlPvSt11align_val_t", "_ZdaPvSt11align_val_t", "_ZdlPvmSt11align_val_t", "_ZdaPvmSt11align_val_t"):
            return

        # ---- pthread ------------------------------------------------
        if n in ("pthread_mutex_lock", "pthread_mutex_timedlock"):
            m = x(0)
            if m:
                owner, cnt, _wt = self._mutex_get(m)
                if owner and owner != self.cur.handle:
                    self.mutex_waiters.setdefault(m, []).append(self.cur)
                    self._mutex_sync_waiters(m)
                    self.cur.pending_ret = 0
                    self.block_current("mutex", m)
                    return
                if owner == self.cur.handle:
                    # Recursive lock by the owner: count nesting depth.
                    self._mutex_set(m, owner, cnt + 1)
                else:
                    self._mutex_set(m, self.cur.handle, 1)
            self.set_x0(0)
            return
        if n == "pthread_mutex_trylock":
            m = x(0)
            if m:
                owner, cnt, _wt = self._mutex_get(m)
                if owner and owner != self.cur.handle:
                    self.set_x0(16)  # EBUSY
                    return
                if owner == self.cur.handle:
                    self._mutex_set(m, owner, cnt + 1)
                else:
                    self._mutex_set(m, self.cur.handle, 1)
            self.set_x0(0)
            return
        if n == "pthread_mutex_unlock":
            m = x(0)
            if m:
                owner, cnt, _wt = self._mutex_get(m)
                if owner == self.cur.handle:
                    if cnt > 1:
                        self._mutex_set(m, owner, cnt - 1)
                    else:
                        self._mutex_set(m, 0, 0)
                        self._mutex_handoff(m)
            self.set_x0(0)
            return
        if n == "pthread_mutex_init":
            m = x(0)
            if m:
                self._mutex_set(m, 0, 0)
            self.set_x0(0)
            return
        if n in ("pthread_mutex_destroy", "pthread_mutexattr_init", "pthread_mutexattr_destroy",
                 "pthread_mutexattr_settype", "pthread_mutexattr_setpshared", "pthread_condattr_init",
                 "pthread_condattr_destroy", "pthread_condattr_setclock", "pthread_condattr_setpshared",
                 "pthread_rwlockattr_init", "pthread_rwlockattr_destroy", "pthread_attr_init",
                 "pthread_attr_destroy", "pthread_attr_setdetachstate", "pthread_attr_setstacksize",
                 "pthread_attr_setschedpolicy", "pthread_attr_setinheritsched", "pthread_attr_setschedparam",
                 "pthread_getschedparam", "pthread_setschedparam", "pthread_setname_np", "pthread_sigmask",
                 "pthread_atfork", "pthread_cond_init", "pthread_cond_destroy", "pthread_rwlock_init",
                 "pthread_rwlock_destroy", "pthread_spin_init", "pthread_spin_destroy",
                 "pthread_barrier_destroy"):
            self.set_x0(0)
            return
        if n in ("pthread_cond_wait", "pthread_cond_timedwait", "pthread_cond_timedwait_monotonic_np"):
            cv, m = x(0), x(1)
            if m and self._mutex_get(m)[0] == self.cur.handle:
                self._mutex_set(m, 0, 0)
                self._mutex_handoff(m)
            self.cond_waiters.setdefault(cv, []).append(self.cur)
            kind = "cond" if n == "pthread_cond_wait" else "cond_timed"
            if kind == "cond_timed":
                abstime = x(2)
                try:
                    sec = self.rd64(abstime)
                    nsec = self.rd64(abstime + 8)
                    self.cur.wake_time = sec + nsec / 1e9 if sec else time.time() + 0.05
                except UcError:
                    self.cur.wake_time = time.time() + 0.05
            self.log.log("PTHREAD", f"{n}(cv=0x{cv:x}, mutex=0x{m:x}) by {self.cur.name} -> block", 20)
            self.block_current(kind, cv, 0, mutex_reacquire=m)
            return
        if n in ("pthread_cond_signal", "pthread_cond_broadcast"):
            cv = x(0)
            woken = self._wake_cond(cv, 1 if n == "pthread_cond_signal" else 1 << 30)
            if woken:
                self.log.log("PTHREAD", f"{n}(cv=0x{cv:x}) woke {woken} thread(s)", 20)
            self.set_x0(0)
            return
        if n in ("pthread_rwlock_rdlock", "pthread_rwlock_wrlock", "pthread_spin_lock"):
            lk = x(0)
            if lk:
                owner = self.rwlock_owner.get(lk)
                if owner is not None and owner != self.cur.handle:
                    self.rwlock_waiters.setdefault(lk, []).append(self.cur)
                    self.cur.pending_ret = 0
                    self.block_current("rwlock", lk)
                    return
                self.rwlock_owner[lk] = self.cur.handle
            self.set_x0(0)
            return
        if n in ("pthread_rwlock_tryrdlock", "pthread_rwlock_trywrlock", "pthread_spin_trylock"):
            lk = x(0)
            if lk:
                owner = self.rwlock_owner.get(lk)
                if owner is not None and owner != self.cur.handle:
                    self.set_x0(16)  # EBUSY
                    return
                self.rwlock_owner[lk] = self.cur.handle
            self.set_x0(0)
            return
        if n in ("pthread_rwlock_unlock", "pthread_spin_unlock"):
            lk = x(0)
            if lk and self.rwlock_owner.get(lk) == self.cur.handle:
                self.rwlock_owner.pop(lk, None)
                waiters = self.rwlock_waiters.get(lk, [])
                while waiters:
                    w = waiters.pop(0)
                    if w.state == "blocked" and w.wait_kind == "rwlock":
                        self.rwlock_owner[lk] = w.handle
                        w.wait_kind = None
                        w.wait_obj = None
                        w.regs[0] = w.pending_ret & MASK64
                        w.state = "runnable"
                        break
            self.set_x0(0)
            return
        if n == "pthread_barrier_init":
            bar = x(0)
            if bar:
                self.barrier_limit[bar] = x(2)
                self.barrier_waiters[bar] = []
            self.set_x0(0)
            return
        if n == "pthread_barrier_wait":
            bar = x(0)
            limit = self.barrier_limit.get(bar, 0)
            if limit <= 1 or not bar:
                self.set_x0(0)
                return
            waiters = self.barrier_waiters.setdefault(bar, [])
            waiters.append(self.cur)
            if len(waiters) >= limit:
                for w in waiters:
                    if w is self.cur:
                        continue
                    w.wait_kind = None
                    w.wait_obj = None
                    w.regs[0] = 0
                    w.state = "runnable"
                waiters.clear()
                self.set_x0(1)  # PTHREAD_BARRIER_SERIAL_THREAD
                return
            self.block_current("barrier", bar)
            return
        if n == "pthread_detach":
            t = self.thread_by_handle(x(0))
            if t is not None:
                t.join_retval_ptr = 0
            self.set_x0(0)
            return
        if n == "pthread_join":
            target = self.thread_by_handle(x(0))
            if target is self.cur:
                # POSIX EDEADLK: never block a thread joining itself.
                self.log.log("PTHREAD", f"pthread_join(self) by {self.cur.name} -> EDEADLK", 10)
                self.set_x0(35)
                return
            if target is None or target.state == "done":
                if target is not None and x(1):
                    try:
                        self.wr64(x(1), target.retval)
                    except UcError:
                        pass
                self.set_x0(0)
                return
            # Store the retval out-pointer on the *joiner* (self.cur): _on_thread_exit
            # reads j.join_retval_ptr on each waiter to deliver target.retval.
            self.cur.join_retval_ptr = x(1)
            self.join_waiters.setdefault(target.tid, []).append(self.cur)
            self.log.log("PTHREAD", f"pthread_join({target.name}) by {self.cur.name} -> block", 20)
            self.block_current("join", target.tid)
            return
        if n == "pthread_self":
            self.set_x0(self.cur.handle)
            return
        if n == "pthread_equal":
            self.set_x0(1 if x(0) == x(1) else 0)
            return
        if n == "pthread_once":
            ctl, fn = x(0), x(1)
            if not ctl:
                self.set_x0(0)
                return
            try:
                st = self.rd32(ctl)
            except UcError:
                st = 0
            if st == 2:
                self.set_x0(0)
                return
            if st == 1:
                self.once_waiters.setdefault(ctl, []).append(self.cur)
                self.block_current("once", ctl)
                return
            self.wr32(ctl, 1)

            def _once_done(_t, _ctl=ctl):
                self.wr32(_ctl, 2)
                for w in self.once_waiters.pop(_ctl, []):
                    self._make_runnable(w, 0)

            self.log.log("PTHREAD", f"pthread_once(ctl=0x{ctl:x}, init=0x{fn:x} {self.describe(fn)}) "
                                    f"-> helper thread runs init", 20)
            self.new_thread(fn, 0, on_exit=_once_done, name="once")
            self.once_waiters.setdefault(ctl, []).append(self.cur)
            self.block_current("once", ctl)
            return
        if n == "pthread_key_create":
            self.next_token += 8
            if x(0):
                self.wr32(x(0), self.next_token & 0xFFFF)
            self.log.log("PTHREAD", f"pthread_key_create -> key {self.next_token & 0xFFFF}", 20, key=n)
            self.set_x0(0)
            return
        if n == "pthread_key_delete":
            self.set_x0(0)
            return
        if n == "pthread_getspecific":
            self.set_x0(self.cur.specific.get(x(0), 0))
            return
        if n == "pthread_setspecific":
            self.cur.specific[x(0)] = x(1)
            self.set_x0(0)
            return
        if n == "pthread_create":
            start, arg = x(2), x(3)
            on_exit = None
            if os.environ.get("PB_DUMP_PACK") and start == 0x40181B28:
                def _dump_pack(t, a=arg):
                    try:
                        out = self.rd64(a + 0x18)
                        sz = self.rd64(a + 0x20)
                        self.log.log("DEBUG", f"shader pack worker done: out=0x{out:x} size={sz}")
                        if out and 0 < sz < 64 * 1024 * 1024:
                            Path(".tmp/shaders_unpacked.bin").write_bytes(self.rd(out, sz))
                    except Exception as exc:  # noqa: BLE001
                        self.log.log("DEBUG", f"shader pack dump failed: {exc!r}")
                on_exit = _dump_pack
            t = self.new_thread(start, arg, on_exit=on_exit)
            if x(0):
                self.wr64(x(0), t.handle)
            self.log.log("PTHREAD", f"pthread_create(thread_out=0x{x(0):x}, start=0x{start:x} {self.describe(start)}, "
                                    f"arg=0x{arg:x}) -> handle=0x{t.handle:x} ({t.name}, runnable)", 50, key=n)
            self.set_x0(0)
            # Real pthread_create lets the new thread start immediately; yield so
            # cooperative worker threads (asset/shader loaders) get CPU time.
            if os.environ.get("PB_YIELD_ON_CREATE", "1") == "1":
                self.yield_current(0)
            return
        if n == "pthread_getname_np":
            name = self.cur.name.encode()
            if x(1) and x(2):
                self.wr(x(1), name[:max(x(2) - 1, 0)] + b"\x00")
            self.set_x0(0)
            return
        if n == "pthread_exit":
            t = self.cur
            t.regs[0] = x(0)
            self.save_context(t, pc=t.exit_sentinel)
            t.state = "done"
            self.log.log("PTHREAD", f"{t.name} called pthread_exit(0x{x(0):x})")
            self._on_thread_exit(t)
            self.yielded = True
            self.uc.emu_stop()
            return
        # ---- semaphores ----------------------------------------------
        if n == "sem_init":
            self.sem_state[x(0)] = x(2)
            self.set_x0(0)
            return
        if n == "sem_destroy":
            self.set_x0(0)
            return
        if n == "sem_post":
            sem = x(0)
            waiters = self.sem_waiters.get(sem, [])
            woken = False
            while waiters:
                w = waiters.pop(0)
                if w.state == "blocked" and w.wait_kind == "sem":
                    self._make_runnable(w, 0)
                    woken = True
                    break
            if not woken:
                self.sem_state[sem] = self.sem_state.get(sem, 0) + 1
            self.set_x0(0)
            return
        if n in ("sem_wait", "sem_trywait", "sem_timedwait"):
            sem = x(0)
            cnt = self.sem_state.get(sem, 0)
            if cnt > 0:
                self.sem_state[sem] = cnt - 1
                self.set_x0(0)
                return
            if n == "sem_trywait":
                self.set_x0(-1)
                return
            self.sem_waiters.setdefault(sem, []).append(self.cur)
            self.block_current("sem", sem)
            return
        if n == "sem_getvalue":
            if x(1):
                self.wr32(x(1), self.sem_state.get(x(0), 0))
            self.set_x0(0)
            return

        # ---- signals / files / sockets -------------------------------
        if n in ("sigaction", "sigemptyset", "sigfillset", "sigaddset", "sigdelset", "sigismember",
                 "sigprocmask", "sigaltstack", "signal", "raise", "pthread_kill", "alarm", "setitimer"):
            self.set_x0(0)
            return
        if n in ("open", "open64", "openat", "creat", "close", "read", "write", "lseek", "lseek64",
                 "pread64", "pread", "pwrite64", "pwrite",
                 "fcntl", "fcntl64", "ioctl", "fstat", "fstat64", "stat", "stat64", "lstat", "access",
                 "unlink", "mkdir", "rmdir", "rename", "opendir", "readdir", "closedir", "readlink",
                 "fsync", "ftruncate", "ftruncate64", "dup", "dup2", "pipe", "poll", "ppoll", "select",
                 "pselect", "socket", "connect", "setsockopt", "getsockopt", "recv", "send", "recvfrom",
                 "sendto", "bind", "listen", "accept", "shutdown", "getaddrinfo", "freeaddrinfo",
                 "gai_strerror", "inet_pton", "inet_ntop", "inotify_init", "inotify_add_watch",
                 "eventfd", "epoll_create", "epoll_ctl", "epoll_wait", "timerfd_create", "signalfd"):
            return self._h_syscall_stub(n)
        if n in ("mmap", "mmap64"):
            length = x(1)
            addr = self.alloc(page_up(length) + 0x1000, align=0x1000)
            self.log.log("MMAP", f"mmap(len=0x{length:x}, prot={x(2)}, flags=0x{x(3):x}, fd={x(4)}) -> 0x{addr:x}", 20, key=n)
            self.set_x0(addr)
            return
        if n == "munmap":
            self.free_block(x(0))
            self.set_x0(0)
            return
        if n in ("mprotect", "madvise", "msync"):
            self.set_x0(0)
            return
        if n in ("dlopen", "dlsym", "dlclose", "dlerror", "dladdr", "dl_iterate_phdr", "android_dlopen_ext"):
            if n in ("dlopen", "android_dlopen_ext"):
                fn = self.rd_cstr(x(0)).decode("utf-8", "replace")
                self.log.log("DL", f"{n}('{fn}', flags=0x{x(1):x}) -> fake handle 1")
                self.set_x0(1)
                return
            if n == "dlsym":
                sym = self.rd_cstr(x(1)).decode("utf-8", "replace")
                if sym not in self.dlsym_cache:
                    if sym in self.native_stubs:
                        self.dlsym_cache[sym] = self.native_stubs[sym]
                        self.log.log("DL", f"dlsym(handle=0x{x(0):x}, '{sym}') -> native stub 0x{self.dlsym_cache[sym]:x}")
                    else:
                        self.dlsym_cache[sym] = self.new_thunk("import", sym)
                        self.log.log("DL", f"dlsym(handle=0x{x(0):x}, '{sym}') -> new thunk 0x{self.dlsym_cache[sym]:x}")
                else:
                    self.log.log("DL", f"dlsym(handle=0x{x(0):x}, '{sym}') -> cached 0x{self.dlsym_cache[sym]:x}")
                self.set_x0(self.dlsym_cache[sym])
                return
            if n in ("dlclose",):
                self.set_x0(0)
                return
            if n == "dlerror":
                self.set_x0(0)
                return
            if n == "dladdr":
                self.set_x0(0)
                return
            self.log.log("DL", f"{n}(...) -> 0")
            self.set_x0(0)
            return
        if n == "arc4random":
            self.set_x0(0x12345678)
            return
        if n in ("random", "rand"):
            self.set_x0(self._rand_next())
            return
        if n in ("srand", "srandom"):
            self._rand_seed(x(0))
            self.set_x0(0)
            return
        if n == "rand_r":
            # bionic (netbsd rand_r.c): (*seed = *seed * 1103515245 + 12345) & RAND_MAX
            sp = x(0)
            if sp:
                nv = (self.rd32(sp) * 1103515245 + 12345) & 0xFFFFFFFF
                self.wr32(sp, nv)
                self.set_x0(nv & 0x7FFFFFFF)
            else:
                self.set_x0(0)
            return
        if n in ("arc4random_buf",):
            import os as _os
            self.wr(x(0), _os.urandom(x(1)))
            return
        if n in ("arc4random_uniform",):
            self.set_x0(0 if x(0) == 0 else 1)
            return

        # ---- frexp / ldexp (NOTES 19.61) --------------------------------
        # Ces deux symboles n'etaient pas implementes : ~300k appels chacun
        # tombaient dans le chemin UNIMPL (describe(lr) + log) -> ~130 s de CPU
        # et retour 0 (maths fausses). Implementation conforme bionic.
        if n in ("frexp", "frexpf"):
            try:
                v = self.d(0) if n == "frexp" else self.f(0)
                m, e = math.frexp(v)
                ptr = x(0)
                if ptr:
                    self.wr32(ptr, e & 0xFFFFFFFF)
                if n == "frexp":
                    self.ret_double(m)
                else:
                    self.ret_float(m)
            except Exception:  # noqa: BLE001
                if n == "frexp":
                    self.ret_double(0.0)
                else:
                    self.ret_float(0.0)
            return
        if n in ("ldexp", "ldexpf", "scalbn", "scalbnf"):
            is_dbl = n in ("ldexp", "scalbn")
            try:
                e = x(0) & 0xFFFFFFFF
                if e & 0x80000000:
                    e -= 0x100000000
                v = self.d(0) if is_dbl else self.f(0)
                r = math.ldexp(v, e)
            except OverflowError:
                v = self.d(0) if is_dbl else self.f(0)
                r = float("inf") if v >= 0 else float("-inf")
            except Exception:  # noqa: BLE001
                r = 0.0
            if is_dbl:
                self.ret_double(r)
            else:
                self.ret_float(r)
            return
        # ---- math ----------------------------------------------------
        if n == "sincosf":
            v = self.f(0)
            # AAPCS64: the float argument uses s0; the two pointers use x0/x1.
            psin, pcos = x(0), x(1)
            if psin:
                self.wr(psin, struct.pack("<f", math.sin(v)))
            if pcos:
                self.wr(pcos, struct.pack("<f", math.cos(v)))
            self.set_x0(0)
            return
        if n == "sincos":
            v = self.d(0)
            # AAPCS64: the double argument uses d0; the two pointers use x0/x1.
            psin, pcos = x(0), x(1)
            if psin:
                self.wr(psin, struct.pack("<d", math.sin(v)))
            if pcos:
                self.wr(pcos, struct.pack("<d", math.cos(v)))
            self.set_x0(0)
            return
        if n == "mallopt":
            self.set_x0(1)
            return
        if n.startswith("APerformanceHint_"):
            # Optional API-33 performance hint library (dlsym'd by the engine):
            # report no hint manager / session so the engine keeps its own pacing.
            self.set_x0(0)
            return
        if n in ("lroundf", "lround", "llroundf", "llround",
                 "lrintf", "lrint", "llrintf", "llrint"):
            # Integer-returning rounding (result in x0, NOT s0/d0).
            # lround: half away from zero; lrint: current rounding mode (FE_TONEAREST).
            a0 = self.f(0) if n.endswith("f") else self.d(0)
            try:
                if not math.isfinite(a0):
                    val = 0
                elif n.startswith("lround"):
                    val = math.floor(a0 + 0.5) if a0 >= 0.0 else math.ceil(a0 - 0.5)
                else:
                    val = round(a0)
            except Exception:  # noqa: BLE001
                val = 0
            self.set_x0(val)
            return
        if n in ("sinf", "cosf", "tanf", "asinf", "acosf", "atanf", "sinhf", "coshf", "tanhf", "asinhf",
                 "acoshf", "atanhf", "expf", "exp2f", "expm1f", "logf", "log2f", "log10f", "log1pf",
                 "sqrtf", "cbrtf", "fabsf", "floorf", "ceilf", "roundf", "truncf", "fmodf", "rintf",
                 "nearbyintf", "copysignf", "fmaxf", "fminf", "fdimf", "powf", "atan2f", "hypotf",
                 "remainderf", "lgammaf", "tgammaf", "erff", "erfcf", "nextafterf"):
            fn = n[:-1]
            a0 = self.f(0)
            a1 = self.f(1) if n in ("powf", "atan2f", "hypotf", "fmodf", "copysignf", "fmaxf", "fminf",
                                    "fdimf", "remainderf", "nextafterf") else None
            try:
                if n == "powf":
                    val = math.pow(a0, a1)
                elif n == "atan2f":
                    val = math.atan2(a0, a1)
                elif n == "hypotf":
                    val = math.hypot(a0, a1)
                elif n == "fmodf":
                    val = math.fmod(a0, a1)
                elif n == "copysignf":
                    val = math.copysign(a0, a1)
                elif n == "fmaxf":
                    val = max(a0, a1)
                elif n == "fminf":
                    val = min(a0, a1)
                elif n == "fdimf":
                    val = max(a0 - a1, 0.0)
                elif n == "remainderf":
                    val = math.remainder(a0, a1)
                elif n == "fabsf":
                    val = abs(a0)
                elif n == "sqrtf":
                    val = math.sqrt(a0)
                elif n == "cbrtf":
                    val = math.copysign(abs(a0) ** (1.0 / 3.0), a0)
                elif n == "expf":
                    val = math.exp(a0)
                elif n == "exp2f":
                    val = 2.0 ** a0
                elif n == "expm1f":
                    val = math.expm1(a0)
                elif n == "logf":
                    val = math.log(a0)
                elif n == "log2f":
                    val = math.log2(a0)
                elif n == "log10f":
                    val = math.log10(a0)
                elif n == "log1pf":
                    val = math.log1p(a0)
                elif n == "floorf":
                    val = math.floor(a0)
                elif n == "ceilf":
                    val = math.ceil(a0)
                elif n == "roundf":
                    val = float(math.floor(a0 + 0.5) if a0 >= 0.0 else math.ceil(a0 - 0.5))
                elif n == "truncf":
                    val = math.trunc(a0)
                elif n == "rintf" or n == "nearbyintf":
                    val = float(round(a0))
                elif n == "sinhf":
                    val = math.sinh(a0)
                elif n == "coshf":
                    val = math.cosh(a0)
                elif n == "tanhf":
                    val = math.tanh(a0)
                elif n == "asinhf":
                    val = math.asinh(a0)
                elif n == "acoshf":
                    val = math.acosh(a0)
                elif n == "atanhf":
                    val = math.atanh(a0)
                elif n in ("lgammaf", "tgammaf", "erff", "erfcf"):
                    val = 0.0
                elif n == "nextafterf":
                    val = math.nextafter(a0, a1)
                else:
                    val = getattr(math, fn)(a0)
            except Exception:  # noqa: BLE001
                val = 0.0
            self.ret_float(val)
            return
        if n in ("sin", "cos", "tan", "asin", "acos", "atan", "atan2", "sinh", "cosh", "tanh",
                 "exp", "exp2", "expm1", "log", "log2", "log10", "log1p", "sqrt", "cbrt", "fabs",
                 "floor", "ceil", "round", "trunc", "fmod", "pow", "hypot", "copysign", "fmax", "fmin",
                 "lgamma", "tgamma", "erf", "erfc", "nextafter", "fdim"):
            a0 = self.d(0)
            a1 = self.d(1) if n in ("atan2", "pow", "hypot", "fmod", "copysign", "fmax", "fmin",
                                    "nextafter", "fdim") else None
            try:
                if n == "atan2":
                    val = math.atan2(a0, a1)
                elif n == "pow":
                    val = math.pow(a0, a1)
                elif n == "hypot":
                    val = math.hypot(a0, a1)
                elif n == "fmod":
                    val = math.fmod(a0, a1)
                elif n == "copysign":
                    val = math.copysign(a0, a1)
                elif n == "fmax":
                    val = max(a0, a1)
                elif n == "fmin":
                    val = min(a0, a1)
                elif n == "fdim":
                    val = max(a0 - a1, 0.0)
                elif n == "nextafter":
                    val = math.nextafter(a0, a1)
                elif n == "cbrt":
                    val = math.copysign(abs(a0) ** (1.0 / 3.0), a0)
                elif n in ("lgamma", "tgamma", "erf", "erfc"):
                    val = 0.0
                elif n in ("rint", "nearbyint"):
                    val = float(round(a0))
                else:
                    val = getattr(math, n)(a0)
            except Exception:  # noqa: BLE001
                val = 0.0
            self.ret_double(val)
            return
        if n in ("__isnanf", "__isinf", "__finitef", "__signbitf"):
            v = self.f(0)
            self.set_x0({"__isnanf": int(math.isnan(v)), "__isinf": int(math.isinf(v)),
                         "__signbitf": int(math.copysign(1.0, v) < 0)}.get(n, int(math.isfinite(v))))
            return
        if n in ("__isnan", "__isinf", "__finite", "__signbit"):
            v = self.d(0)
            self.set_x0(int({"__isnan": math.isnan(v), "__isinf": math.isinf(v),
                             "__signbit": math.copysign(1.0, v) < 0}.get(n, math.isfinite(v))))
            return

        # ---- libandroid: assets --------------------------------------
        if n in ("AAssetManager_fromJava", "AAssetManager_create"):
            self.set_x0(self.jvm_addr)  # fake manager handle
            return
        if n == "AAssetManager_open":
            fn = self.rd_cstr(x(1)).decode("utf-8", "replace")
            cand = (self.assets_root / fn).resolve()
            if str(cand).startswith(str(self.assets_root.resolve())) and cand.is_file():
                data = cand.read_bytes()
            else:
                data = None
            if data is None:
                # Real AAssetManager_open returns NULL for missing assets; the
                # engine relies on that to fall back (e.g. GlyphNoClip_vert.spv).
                self.log.log("ASSET", f"AAssetManager_open('{fn}', mode={x(2)}) -> NULL (NOT FOUND)")
                self.set_x0(0)
                return
            handle = self.alloc(48)
            fd = {"name": fn, "data": data, "pos": 0}
            self.files[handle] = fd
            self.log.log("ASSET", f"AAssetManager_open('{fn}', mode={x(2)}) -> 0x{handle:x} "
                                  f"(FOUND {len(fd['data'])} bytes)")
            self.set_x0(handle)
            return
        if n == "AAsset_read":
            h = self.files.get(x(0))
            if not h or h["data"] is None:
                self.set_x0(-1)
                return
            data = h["data"]
            off = h["pos"]
            cnt = min(x(2), len(data) - off)
            if cnt > 0:
                self.wr(x(1), data[off:off + cnt])
                h["pos"] += cnt
            self.set_x0(max(cnt, 0))
            return
        if n in ("AAsset_seek64", "AAsset_seek"):
            h = self.files.get(x(0))
            if not h or h["data"] is None:
                self.set_x0(-1)
                return
            off = struct.unpack("<i", struct.pack("<I", x(1) & 0xFFFFFFFF))[0]
            if x(2) == 0:
                h["pos"] = off
            elif x(2) == 1:
                h["pos"] += off
            else:
                h["pos"] = len(h["data"]) + off
            self.set_x0(h["pos"])
            return
        if n in ("AAsset_close", "AAssetManager_close"):
            self.set_x0(0)
            return
        if n in ("AAsset_getLength64", "AAsset_getLength", "AAsset_getRemainingLength64",
                 "AAsset_getRemainingLength"):
            h = self.files.get(x(0))
            if not h or h["data"] is None:
                self.set_x0(0)
                return
            if "Remaining" in n:
                self.set_x0(len(h["data"]) - h["pos"])
            else:
                self.set_x0(len(h["data"]))
            return
        if n in ("AAsset_openFileDescriptor64", "AAsset_openFileDescriptor"):
            self.log.log("ASSET", f"{n}('{self.files.get(x(0), {}).get('name', '?')}') -> -1 (not supported)", 10, key=n)
            self.set_x0(-1)
            return
        if n.startswith("ALooper_"):
            self._h_alooper(n)
            return
        if n.startswith("AAsset") or n.startswith("AConfiguration") or \
                n.startswith("ANativeWindow") or n.startswith("ASensor") or n.startswith("AInput") or \
                n.startswith("ASensorManager") or n.startswith("ASensorEventQueue") or \
                n.startswith("AWindow"):
            if n == "ANativeWindow_fromSurface":
                # A real Surface has no host window here; hand back a non-null token
                # so the SDK continues and reports its own surface state to the app.
                w = self.fake_ptr
                self.fake_ptr += 0x100
                self.log.log("ANDROID", f"{n}(surface=0x{x(1):x}) -> fake ANativeWindow 0x{w:x}")
                self.set_x0(w)
                return
            if n in ("ANativeWindow_getWidth", "ANativeWindow_getHeight"):
                self.log.log("ANDROID", f"{n}(window=0x{x(0):x}) -> 2400x1080 (fake)", 5, key=n)
                self.set_x0(2400 if "Width" in n else 1080)
                return
            if n in ("ANativeWindow_acquire", "ANativeWindow_release"):
                self.set_x0(0)
                return
            if n == "ASensorManager_getInstanceForPackage":
                self.set_x0(0x3000_9000)
                return
            self.log.log("ANDROID", f"{n}(x0=0x{x(0):x}, x1=0x{x(1):x}) -> 0", 3, key=n)
            self.set_x0(0)
            return

        # ---- OpenSLES / Vulkan / zlib / sockets ----------------------
        if n.startswith("SL_IID_") or n.startswith("SL_IID"):
            self.set_x0(self._data_import(n))
            return
        if n in ("slCreateEngine",):
            self._h_sl_create_engine()
            return
        if n.startswith("SL"):
            self.log.log("SLES", f"{n}(...) -> 0 (stub)", 3, key=n)
            self.set_x0(0)
            return
        if n.startswith("vk"):
            if self.vk_bridge is not None:
                argc = 10 if n == "vkCmdPipelineBarrier" else 8
                self.set_x0(self.vk_bridge.call(n, [x(i) for i in range(argc)], uc.reg_read(UC_ARM64_REG_LR)))
                return
            self.log.log("VULKAN", f"{n}(x0=0x{x(0):x}, x1=0x{x(1):x}, x2=0x{x(2):x}) lr=0x{uc.reg_read(UC_ARM64_REG_LR):x} -> VK_ERROR_INCOMPATIBLE_DRIVER(-9) (stub, no Vulkan implementation)", 5, key=n)
            self.set_x0(-9 & 0xFFFFFFFF)
            return
        if n.startswith("inflate") or n.startswith("deflate") or n == "zlibVersion" or n.startswith("crc32") or n.startswith("adler32") or n.startswith("compress"):
            self.log.log("ZLIB", f"{n}(...) -> 0 (stub)", 5, key=n)
            self.set_x0(0)
            return

        # ---- default -------------------------------------------------
        if n in ("__sF",):
            self.set_x0(self._data_import(n))
            return
        if n.startswith("_ZN") or n.startswith("_Z") or n.startswith("_ZNK"):
            # C++ symbol that is not defined in this DSO: almost certainly
            # something that should have resolved internally; log and fail.
            self.log.log("UNRES", f"imported C++ symbol '{n}' called from {self.describe(x(30))}")
            if n.startswith("_ZNK") or "length_error" in n or "__throw" in n:
                raise StopExecution(f"unresolved C++ exception symbol {n}")
            self.set_x0(0)
            return
        self.unimpl.add(n)
        self.log.log("UNIMPL", f"{n}(x0=0x{x(0):x}, x1=0x{x(1):x}, x2=0x{x(2):x}, x3=0x{x(3):x}) -> 0 [from {self.describe(uc.reg_read(UC_ARM64_REG_LR))}]", 10, key=n)
        self.set_x0(0)

    # ---------------------------------------------------------- ALooper (NDK)
    def _looper_log(self, msg: str) -> None:
        self._looper_log_count += 1
        if self._looper_log_count <= 80:
            self.log.log("LOOPER", msg)
            if self._looper_log_count == 80:
                self.log.log("LOOPER", "(further looper lines suppressed)")

    def _looper_for_thread(self, t: Thread | None = None) -> int:
        t = t or self.cur
        if not t.looper:
            addr = self.fake_ptr
            self.fake_ptr += 0x100
            t.looper = addr
            self.loopers[addr] = {"owner": t.handle, "fds": {}, "waiters": [], "wake": False}
        return t.looper

    def _fd_ready(self, fd: int) -> bool:
        ent = self.files.get(fd)
        if not ent:
            return False
        kind = ent.get("kind")
        if kind == "pipe_r":
            return len(ent["buf"]) > 0
        if kind == "eventfd":
            return ent.get("counter", 0) > 0
        return False

    def _notify_fd(self, fd: int) -> None:
        need_wake = False
        for lp in self.loopers.values():
            if fd in lp["fds"] and lp["waiters"]:
                need_wake = True
        if need_wake:
            for la in list(self.loopers):
                lp = self.loopers[la]
                if fd in lp["fds"] and lp["waiters"]:
                    self._looper_wake(la)

    def _looper_wake(self, la: int) -> None:
        lp = self.loopers.get(la)
        if not lp:
            return
        for t in list(lp["waiters"]):
            if t.state != "blocked" or t.wait_kind != "looper":
                lp["waiters"].remove(t)
                continue
            ready = None
            for fd in sorted(lp["fds"]):
                if self._fd_ready(fd):
                    ready = fd
                    break
            lp["waiters"].remove(t)
            t.wake_time = None
            out = t.looper_out
            t.looper_out = None
            if ready is not None:
                info = lp["fds"][ready]
                if out:
                    outfd, outevents, outdata = out
                    if outfd:
                        self.wr32(outfd, ready)
                    if outevents:
                        self.wr32(outevents, 1)  # ALOOPER_EVENT_INPUT
                    if outdata:
                        self.wr64(outdata, info["data"])
                ret = info["ident"] if info["ident"] != 0 else ready
                if info["callback"]:
                    self._looper_log(f"fd {ready} ready with C callback 0x{info['callback']:x} (callback not invoked)")
                self._looper_log(f"wake {t.name}: fd {ready} ready -> pollOnce returns {ret:#x}")
                self._make_runnable(t, ret)
            elif lp.get("wake"):
                lp["wake"] = False
                self._looper_log(f"wake {t.name}: ALooper_wake -> pollOnce returns WAKE")
                self._make_runnable(t, (-1) & MASK64)  # ALOOPER_POLL_WAKE
            else:
                # Spurious wake: keep it blocked on the same looper.
                t.state = "blocked"
                t.wait_kind = "looper"
                t.wait_obj = la
                t.looper_out = out
                lp["waiters"].append(t)

    def _h_alooper(self, n: str) -> None:
        x = self.x
        if n == "ALooper_prepare":
            self.set_x0(self._looper_for_thread())
            return
        if n == "ALooper_forThread":
            # On Android every Java thread already has a main looper prepared.
            self.set_x0(self._looper_for_thread())
            return
        if n in ("ALooper_acquire", "ALooper_release"):
            self.set_x0(0)
            return
        if n == "ALooper_addFd":
            looper, fd, ident, events, cb, data = x(0), x(1), x(2), x(3), x(4), x(5)
            la = looper or self._looper_for_thread()
            lp = self.loopers.setdefault(la, {"owner": self.cur.handle, "fds": {}, "waiters": [], "wake": False})
            lp["fds"][fd] = {"ident": ident, "events": events, "callback": cb, "data": data}
            self.log.log("LOOPER", f"addFd(looper=0x{la:x}, fd={fd}, ident=0x{ident:x}, events=0x{events:x}, "
                                  f"cb=0x{cb:x}, data=0x{data:x})")
            self.set_x0(1)
            return
        if n == "ALooper_removeFd":
            la = x(0) or self._looper_for_thread()
            lp = self.loopers.get(la)
            if lp and x(1) in lp["fds"]:
                del lp["fds"][x(1)]
                self.set_x0(1)
            else:
                self.set_x0(0)
            return
        if n == "ALooper_wake":
            la = x(0) or self._looper_for_thread()
            lp = self.loopers.get(la)
            if lp:
                lp["wake"] = True
                self._looper_wake(la)
            return
        if n in ("ALooper_pollOnce", "ALooper_pollAll"):
            timeout_ms = x(0)
            if timeout_ms >= 0x80000000:
                timeout_ms -= 1 << 32
            outfd, outevents, outdata = x(1), x(2), x(3)
            la = self._looper_for_thread()
            lp = self.loopers[la]
            for fd in sorted(lp["fds"]):
                if self._fd_ready(fd):
                    info = lp["fds"][fd]
                    if outfd:
                        self.wr32(outfd, fd)
                    if outevents:
                        self.wr32(outevents, 1)
                    if outdata:
                        self.wr64(outdata, info["data"])
                    ret = info["ident"] if info["ident"] != 0 else fd
                    self._looper_log(f"{self.cur.name}: pollOnce({timeout_ms}) -> fd {fd} ident {ret:#x} "
                                     f"data {info['data']:#x}")
                    if info["callback"]:
                        self.log.log("LOOPER", f"fd {fd} has C callback 0x{info['callback']:x}; not invoked", 5, key=None) if False else None
                    self.set_x0(ret)
                    return
            if lp.get("wake"):
                lp["wake"] = False
                self._looper_log(f"{self.cur.name}: pollOnce({timeout_ms}) -> WAKE")
                self.set_x0((-1) & MASK64)
                return
            if timeout_ms == 0:
                self._looper_log(f"{self.cur.name}: pollOnce(0) -> TIMEOUT")
                self.set_x0((-3) & MASK64)
                return
            self.cur.wake_time = time.time() + timeout_ms / 1000.0 if timeout_ms > 0 else None
            self.cur.looper_out = (outfd, outevents, outdata)
            lp["waiters"].append(self.cur)
            self._looper_log(f"{self.cur.name}: pollOnce({timeout_ms}) -> block on looper 0x{la:x}")
            self.block_current("looper", la)
            return
        self.log.log("LOOPER", f"{n}(...) -> 0 (stub)", 5, key=n)
        self.set_x0(0)

    # ---------------------------------------------------------- stdio FILE*
    def _fh_read(self, ent: dict, cnt: int) -> bytes:
        if ent.get("host") is not None:
            try:
                return ent["host"].read(cnt)
            except Exception:  # noqa: BLE001
                return b""
        bk = ent.get("bk")
        if not bk or bk.get("data") is None:
            return b""
        data = bk["data"]
        off = ent["pos"]
        chunk = data[off:off + cnt]
        ent["pos"] += len(chunk)
        bk["pos"] = ent["pos"]
        return chunk

    def _fh_seek(self, ent: dict, off: int, whence: int) -> int:
        if ent.get("host") is not None:
            try:
                ent["host"].seek(off, whence)
                ent["pos"] = ent["host"].tell()
                return 0
            except Exception:  # noqa: BLE001
                return -1
        bk = ent.get("bk")
        size = len(bk["data"]) if bk and bk.get("data") is not None else 0
        base = 0 if whence == 0 else (ent["pos"] if whence == 1 else size)
        ent["pos"] = max(0, base + off)
        if bk is not None:
            bk["pos"] = ent["pos"]
        return 0

    def _h_stdio(self, n: str) -> None:
        x = self.x
        objs = self.file_objs
        if n == "fprintf":
            fmt = self.rd_cstr(x(1))
            sp = self.uc.reg_read(UC_ARM64_REG_SP)
            ints = [x(2), x(3), x(4), x(5), x(6), x(7)] + [self.rd64(sp + 8 * i) for i in range(6)]
            fps = [self.d(i) for i in range(8)]
            self.log.log("STDIO", self._fmt(fmt, ints, fps)[:400])
            self.set_x0(0)
            return
        if n == "funopen":
            cookie, rfn, wfn, sfn, cfn = x(0), x(1), x(2), x(3), x(4)
            h = self.alloc(0x40)
            ent = {"kind": "funopen", "cookie": cookie, "read": rfn, "write": wfn, "seek": sfn,
                   "close": cfn, "pos": 0, "bk": None, "host": None}
            asset = self.files.get(cookie)
            if asset and asset.get("data") is not None:
                ent["bk"] = asset
            objs[h] = ent
            self.log.log("STDIO", f"funopen(cookie=0x{cookie:x}, read=0x{rfn:x}, write=0x{wfn:x}, "
                                  f"seek=0x{sfn:x}, close=0x{cfn:x}) -> FILE 0x{h:x} "
                                  f"({'backed by asset ' + asset.get('name', '?') if ent['bk'] else 'no backing'})")
            self.set_x0(h)
            return
        if n == "fopen":
            path = self.rd_cstr(x(0)).decode("utf-8", "replace")
            mode = self.rd_cstr(x(1)).decode("utf-8", "replace")
            host = None
            try:
                p = Path(path)
                if not p.is_absolute():
                    p = (self.files_dir if getattr(self, "files_dir", None) else ROOT / ".runtime-data" / "files") / path
                p = p.resolve()
                if str(p).startswith(str(ROOT.resolve())):
                    pm = ("r" if "+" in mode else mode.replace("t", "").replace("b", "")) or "r"
                    pm = {"r": "rb", "w": "wb", "a": "ab", "r+": "r+b", "w+": "w+b", "a+": "a+b"}.get(pm, "rb")
                    p.parent.mkdir(parents=True, exist_ok=True)
                    host = open(p, pm)
            except Exception:  # noqa: BLE001
                host = None
            if host is None:
                self.log.log("STDIO", f"fopen('{path}', '{mode}') -> NULL")
                self.set_x0(0)
                return
            h = self.alloc(0x40)
            objs[h] = {"kind": "fopen", "pos": 0, "bk": None, "host": host}
            self.log.log("STDIO", f"fopen('{path}', '{mode}') -> FILE 0x{h:x} (host file)")
            self.set_x0(h)
            return
        if n == "fread":
            ptr, size, nmemb, h = x(0), x(1), x(2), x(3)
            ent = objs.get(h)
            if ent is None or size == 0:
                self.set_x0(0)
                return
            pos_before = ent.get("pos")
            data = self._fh_read(ent, size * nmemb)
            if data:
                self.wr(ptr, data)
            if os.environ.get("PB_TRACE_STDIO"):
                bk = ent.get("bk")
                nm = bk.get("name") if isinstance(bk, dict) else ("host" if ent.get("host") else "?")
                self.log.log("STDIO", f"TRACE fread(h=0x{h:x} [{nm}], size={size}, nmemb={nmemb}, pos={pos_before}) -> {len(data)} bytes")
            self.set_x0(len(data) // size)
            return
        if n == "fwrite":
            ptr, size, nmemb, h = x(0), x(1), x(2), x(3)
            ent = objs.get(h)
            data = self.rd(ptr, size * nmemb) if ptr else b""
            if ent is not None and ent.get("host") is not None:
                try:
                    ent["host"].write(data)
                except Exception:  # noqa: BLE001
                    pass
            elif h in (1, 2):
                try:
                    sys.stdout.write(data.decode("utf-8", "replace"))
                except Exception:  # noqa: BLE001
                    pass
            self.set_x0(nmemb)
            return
        if n in ("fseek", "fseeko"):
            h, off, whence = x(0), x(1), x(2)
            if off >= (1 << 63):
                off -= 1 << 64
            ent = objs.get(h)
            if ent is None:
                self.set_x0(-1)
                return
            if os.environ.get("PB_TRACE_STDIO"):
                bk = ent.get("bk")
                nm = bk.get("name") if isinstance(bk, dict) else ("host" if ent.get("host") else "?")
                self.log.log("STDIO", f"TRACE fseek(h=0x{h:x} [{nm}], off={off}, whence={whence}, pos={ent.get('pos')})")
            self.set_x0(self._fh_seek(ent, off, whence))
            return
        if n in ("ftell", "ftello"):
            ent = objs.get(x(0))
            self.set_x0(ent["pos"] if ent is not None else -1)
            return
        if n == "fclose":
            h = x(0)
            ent = objs.pop(h, None)
            if ent is not None and ent.get("host") is not None:
                try:
                    ent["host"].close()
                except Exception:  # noqa: BLE001
                    pass
            self.set_x0(0)
            return
        if n in ("fflush", "ferror", "feof", "setvbuf", "fsync"):
            if n in ("fflush", "fsync"):
                ent = objs.get(x(0))
                if ent is not None and ent.get("host") is not None:
                    try:
                        ent["host"].flush()
                    except Exception:  # noqa: BLE001
                        pass
            self.set_x0(0)
            return
        if n == "fileno":
            self.set_x0(-1)
            return
        if n == "fgets":
            buf, size, h = x(0), x(1), x(2)
            ent = objs.get(h)
            if ent is None or size <= 1:
                self.set_x0(0)
                return
            out = bytearray()
            while len(out) < size - 1:
                ch = self._fh_read(ent, 1)
                if not ch:
                    break
                out += ch
                if ch == b"\n":
                    break
            if not out:
                self.set_x0(0)
                return
            self.wr(buf, bytes(out) + b"\x00")
            self.set_x0(buf)
            return
        if n == "fgetc":
            ent = objs.get(x(0))
            ch = self._fh_read(ent, 1) if ent is not None else b""
            self.set_x0(ch[0] if ch else -1)
            return
        if n == "fputc":
            self.set_x0(x(0) & 0xFF)
            return
        if n in ("fputs", "puts", "printf", "vfprintf", "fdopen", "open_memstream", "fscanf"):
            self.log.log("STDIO", f"{n}(...) -> neutral", 5, key=n)
            self.set_x0(-1 if n == "fscanf" else 0)
            return
        self.log.log("STDIO", f"{n}(...) -> neutral", 5, key=n)
        self.set_x0(0)

    def _do_snprintf(self, buf: int, size: int, fmt_ptr: int, arg_start: int) -> None:
        fmt = self.rd_cstr(fmt_ptr)
        ints = [self.x(i) for i in range(arg_start, 8)] + [self.rd64(self.uc.reg_read(UC_ARM64_REG_SP) + 8 * i) for i in range(8)]
        fps = [self.d(i) for i in range(8)]
        s = self._fmt(fmt, ints, fps)
        out = s.encode("utf-8")[:max(size - 1, 0)] if size > 0 else b""
        if buf and size > 0:
            self.wr(buf, out + b"\x00")
        self.set_x0(len(out))

    def _h_syscall_stub(self, n: str) -> None:
        x = self.x
        if n in ("pipe", "pipe2"):
            pfd = x(0)
            if not pfd:
                self.set_x0(-1)
                return
            rfd = self.next_fd
            wfd = self.next_fd + 1
            self.next_fd += 2
            buf = bytearray()
            self.files[rfd] = {"kind": "pipe_r", "buf": buf, "peer": wfd}
            self.files[wfd] = {"kind": "pipe_w", "buf": buf, "peer": rfd}
            self.wr32(pfd, rfd)
            self.wr32(pfd + 4, wfd)
            self.log.log("SYS", f"{n}(flags=0x{x(1):x}) -> rfd={rfd} wfd={wfd}")
            self.set_x0(0)
            return
        if n == "eventfd":
            fd = self.next_fd
            self.next_fd += 1
            self.files[fd] = {"kind": "eventfd", "counter": x(0) & 0xFFFFFFFF}
            self.set_x0(fd)
            return
        if n in ("fcntl", "fcntl64"):
            fd, cmd = x(0), x(1)
            # F_GETFL=3, F_SETFL=4, F_GETFD=1, F_SETFD=2, F_DUPFD=0
            if cmd == 3:
                self.set_x0(0x800)  # O_NONBLOCK
            elif cmd == 0:
                nfd = self.next_fd
                self.next_fd += 1
                if fd in self.files:
                    self.files[nfd] = self.files[fd]
                self.set_x0(nfd)
            else:
                self.set_x0(0)
            return
        if n == "close":
            fd = x(0)
            ent = self.files.get(fd)
            if ent and ent.get("kind") == "pipe_r":
                peer = self.files.get(ent.get("peer"))
                if peer:
                    peer["peer"] = None
            if ent and ent.get("kind") == "host_fd":
                try:
                    os.close(ent["osfd"])
                except Exception:  # noqa: BLE001
                    pass
            self.files.pop(fd, None)
            self.set_x0(0)
            return
        if n == "write":
            fd, buf, cnt = x(0), x(1), x(2)
            ent = self.files.get(fd)
            if ent and ent.get("kind") == "host_fd":
                try:
                    nwr = os.write(ent["osfd"], self.rd(buf, cnt))
                    self.set_x0(nwr)
                except Exception:  # noqa: BLE001
                    self.set_x0(-1)
                return
            if ent and ent.get("kind") == "pipe_w":
                ent["buf"] += self.rd(buf, cnt)
                peer = ent.get("peer")
                if peer is not None:
                    self._notify_fd(peer)
                self.set_x0(cnt)
                return
            if ent and ent.get("kind") == "eventfd":
                val = struct.unpack("<Q", self.rd(buf, 8))[0]
                ent["counter"] = ent.get("counter", 0) + val
                self._notify_fd(fd)
                self.set_x0(8)
                return
            if fd in (1, 2):
                try:
                    sys.stdout.write(self.rd(buf, cnt).decode("utf-8", "replace"))
                except Exception:  # noqa: BLE001
                    pass
                self.set_x0(cnt)
                return
            self.set_x0(cnt)
            return
        if n == "read":
            fd, buf, cnt = x(0), x(1), x(2)
            ent = self.files.get(fd)
            if ent and ent.get("kind") == "pipe_r":
                data = bytes(ent["buf"][:cnt])
                del ent["buf"][:len(data)]
                if data:
                    self.wr(buf, data)
                    self.set_x0(len(data))
                else:
                    self.set_x0(-1)  # EAGAIN (no errno plumbing)
                return
            if ent and ent.get("kind") == "eventfd":
                if ent.get("counter", 0) > 0:
                    val = ent["counter"]
                    ent["counter"] = 0
                    self.wr(buf, struct.pack("<Q", val))
                    self.set_x0(8)
                else:
                    self.set_x0(-1)
                return
            if ent and ent.get("kind") == "host_fd":
                try:
                    data = os.read(ent["osfd"], cnt)
                    if data:
                        self.wr(buf, data)
                    self.set_x0(len(data))
                except Exception:  # noqa: BLE001
                    self.set_x0(-1)
                return
            self.set_x0(-1)
            return
        if n in ("lseek", "lseek64"):
            fd, off, wh = x(0), x(1), x(2)
            # sign-extend 64-bit offset
            if off >= (1 << 63):
                off -= (1 << 64)
            ent = self.files.get(fd)
            if ent and ent.get("kind") == "host_fd":
                try:
                    self.set_x0(os.lseek(ent["osfd"], off, wh))
                    return
                except Exception:  # noqa: BLE001
                    pass
            self.set_x0(-1)
            return
        if n in ("pread64", "pread", "pwrite64", "pwrite"):
            fd, buf, cnt, off = x(0), x(1), x(2), x(3)
            ent = self.files.get(fd)
            if ent and ent.get("kind") == "host_fd":
                osfd = ent["osfd"]
                try:
                    cur = os.lseek(osfd, 0, os.SEEK_CUR)
                    os.lseek(osfd, off, os.SEEK_SET)
                    try:
                        if n.startswith("pread"):
                            data = os.read(osfd, cnt)
                            if data:
                                self.wr(buf, data)
                            self.set_x0(len(data))
                        else:
                            nwr = os.write(osfd, self.rd(buf, cnt))
                            self.set_x0(nwr)
                    finally:
                        os.lseek(osfd, cur, os.SEEK_SET)
                    return
                except Exception:  # noqa: BLE001
                    self.set_x0(-1)
                    return
            self.set_x0(-1)
            return
        if n == "fsync":
            ent = self.files.get(x(0))
            if ent and ent.get("kind") == "host_fd":
                try:
                    os.fsync(ent["osfd"])
                except Exception:  # noqa: BLE001
                    pass
            self.set_x0(0)
            return
        if n == "ftruncate" or n == "ftruncate64":
            ent = self.files.get(x(0))
            if ent and ent.get("kind") == "host_fd":
                try:
                    os.ftruncate(ent["osfd"], x(1))
                    self.set_x0(0)
                    return
                except Exception:  # noqa: BLE001
                    pass
            self.set_x0(-1)
            return
        if n in ("unlink", "unlinkat"):
            pstr = self.rd_cstr(x(1) if n == "unlinkat" else x(0)).decode("utf-8", "replace")
            try:
                p = Path(pstr)
                if not p.is_absolute():
                    p = self.files_dir / pstr
                p = p.resolve()
                if str(p).startswith(str(ROOT.resolve())) and p.is_file():
                    p.unlink()
                    self.set_x0(0)
                    return
            except Exception:  # noqa: BLE001
                pass
            self.set_x0(-1)
            return
        if n in ("poll", "ppoll"):
            fds, nfds = x(0), x(1)
            ready = 0
            for i in range(min(nfds, 64)):
                base = fds + i * 8
                fd = self.rd32(base)
                if self._fd_ready(fd):
                    self.wr32(base + 6, 0x001)  # POLLIN
                    ready += 1
                else:
                    self.wr32(base + 6, 0)
            self.set_x0(ready)
            return
        if n in ("epoll_create", "epoll_create1"):
            fd = self.next_fd
            self.next_fd += 1
            self.files[fd] = {"kind": "epoll"}
            self.set_x0(fd)
            return
        if n == "epoll_ctl":
            self.set_x0(0)
            return
        if n == "epoll_wait":
            self.set_x0(0)
            return
        if n in ("open", "open64", "openat", "creat"):
            if n == "openat":
                path_arg = x(1)
                flags = x(2)
            else:
                path_arg = x(0)
                flags = x(1)
            path = self.rd_cstr(path_arg).decode("utf-8", "replace")
            try:
                p = Path(path)
                if not p.is_absolute():
                    p = self.files_dir / path
                p = p.resolve()
                if not str(p).startswith(str(ROOT.resolve())):
                    raise OSError("outside workspace")
                if n == "creat":
                    oflags = os.O_WRONLY | os.O_CREAT | os.O_TRUNC
                else:
                    oflags = flags & 3  # 0=O_RDONLY, 1=O_WRONLY, 2=O_RDWR (same on Windows & bionic)
                    # bionic aarch64 O_CREAT=0x40, O_TRUNC=0x200, O_APPEND=0x400
                    if flags & 0x40:
                        oflags |= os.O_CREAT
                    if flags & 0x200:
                        oflags |= os.O_TRUNC
                    if flags & 0x400:
                        oflags |= os.O_APPEND
                osfd = os.open(str(p), oflags, 0o666)
                fd = self.next_fd
                self.next_fd += 1
                self.files[fd] = {"kind": "host_fd", "osfd": osfd, "path": str(p)}
                self.log.log("SYS", f"{n}('{path}', flags=0x{flags:x}) -> fd={fd} (host {p.name})")
                self.set_x0(fd)
                return
            except Exception as exc:  # noqa: BLE001
                self.log.log("SYS", f"{n}('{path}', flags=0x{flags:x}) -> -1 ({exc!r})", 40, key=n + path)
                self.set_x0(-1)
                return
        if n == "access":
            path = self.rd_cstr(x(0)).decode("utf-8", "replace")
            mode = x(1)
            try:
                p = Path(path)
                if not p.is_absolute():
                    p = self.files_dir / path
                p = p.resolve()
                ok = str(p).startswith(str(ROOT.resolve())) and os.access(str(p), mode)
                self.set_x0(0 if ok else -1)
            except Exception:  # noqa: BLE001
                self.set_x0(-1)
            return
        if n == "close":
            ent = self.files.get(x(0))
            if ent and ent.get("kind") == "host_fd":
                try:
                    os.close(ent["osfd"])
                except Exception:  # noqa: BLE001
                    pass
            self.files.pop(x(0), None)
            self.set_x0(0)
            return
        if n == "read":
            self.set_x0(-1)
            return
        if n == "write":
            fd, buf, cnt = x(0), x(1), x(2)
            if fd in (1, 2):
                try:
                    sys.stdout.write(self.rd(buf, cnt).decode("utf-8", "replace"))
                except Exception:  # noqa: BLE001
                    pass
                self.set_x0(cnt)
                return
            self.set_x0(-1)
            return
        if n in ("getaddrinfo",):
            self.log.log("NET", f"getaddrinfo('{self.rd_cstr(x(0)).decode('utf-8', 'replace')}') -> EAI_FAIL", 10, key=n)
            self.set_x0(-4)
            return
        if n in ("freeaddrinfo",):
            return
        if n in ("socket", "connect", "recv", "send", "select", "setsockopt", "bind", "listen", "accept"):
            self.log.log("NET", f"{n}(...) -> -1 (offline)", 5, key=n)
            self.set_x0(-1)
            return
        if n == "poll" or n == "ppoll":
            self.set_x0(0)
            return
        if n in ("opendir", "readdir", "closedir", "stat", "stat64", "fstat", "fstat64", "lstat"):
            self.set_x0(-1)
            return
        self.log.log("SYS", f"{n}(x0=0x{x(0):x}, x1=0x{x(1):x}) -> -1/-ENOSYS stub", 5, key=n)
        self.set_x0(-1)

    # ------------------------------------------------------- java object model
    @staticmethod
    def _jni_call_ret(name: str) -> str:
        rest = name
        for prefix in ("CallStatic", "CallNonvirtual", "Call"):
            if rest.startswith(prefix):
                rest = rest[len(prefix):]
                break
        for key, r in (("Boolean", "int"), ("Byte", "int"), ("Char", "int"), ("Short", "int"),
                       ("Int", "int"), ("Long", "long"), ("Float", "float"), ("Double", "double"),
                       ("Object", "obj"), ("Void", "void")):
            if rest.startswith(key + "Method"):
                return r
        return "int"

    def _set_jni_call_ret(self, ret: str, val) -> None:
        if ret == "int":
            self.set_x0(int(val or 0) & 0xFFFFFFFF)
        elif ret == "long":
            self.set_x0(int(val or 0) & MASK64)
        elif ret == "float":
            self.ret_float(float(val or 0.0))
        elif ret == "double":
            self.ret_double(float(val or 0.0))
        elif ret == "obj":
            self.set_x0(int(val or 0))
        else:
            self.set_x0(0)

    def _new_token(self) -> int:
        self.next_token += 8
        return self.next_token

    def make_pointer(self, x: float, y: float, pid: int = 0, tool_type: int = 1,
                     pressure: float = 1.0, size: float = 0.0, **extra) -> dict:
        """Build one pointer of a fake MotionEvent (axes keyed by Android AXIS_* index)."""
        axes = {0: float(x), 1: float(y), 2: float(pressure), 3: float(size),
                4: float(extra.get("touchMajor", 0.0)), 5: float(extra.get("touchMinor", 0.0)),
                6: float(extra.get("toolMajor", 0.0)), 7: float(extra.get("toolMinor", 0.0)),
                8: float(extra.get("orientation", 0.0)), 9: float(extra.get("vscroll", 0.0)),
                10: float(extra.get("hscroll", 0.0)), 24: float(extra.get("distance", 0.0)),
                27: float(extra.get("relX", 0.0)), 28: float(extra.get("relY", 0.0))}
        for k, v in extra.get("axes", {}).items():
            axes[int(k)] = float(v)
        return {"id": int(pid), "toolType": int(tool_type), "axes": axes,
                "rawX": float(extra.get("rawX", x)), "rawY": float(extra.get("rawY", y))}

    def make_motion_event(self, action: int, pointers: list[dict], event_time_ms: int | None = None,
                          down_time_ms: int | None = None, device_id: int = 0, source: int = 0x1002,
                          flags: int = 0, meta_state: int = 0, action_button: int = 0,
                          button_state: int = 0, classification: int = 0, edge_flags: int = 0,
                          x_precision: float = 1.0, y_precision: float = 1.0,
                          history: list[dict] | None = None) -> int:
        """Create a fake MotionEvent object token (returned to the guest as a jobject)."""
        tok = self._new_token()
        now = int(time.time() * 1000)
        ev_time = now if event_time_ms is None else int(event_time_ms)
        obj = {"kind": "motion", "action": int(action), "pointers": list(pointers),
               "eventTime": ev_time, "downTime": ev_time if down_time_ms is None else int(down_time_ms),
               "deviceId": int(device_id), "source": int(source), "flags": int(flags),
               "metaState": int(meta_state), "actionButton": int(action_button),
               "buttonState": int(button_state), "classification": int(classification),
               "edgeFlags": int(edge_flags), "xPrecision": float(x_precision),
               "yPrecision": float(y_precision), "history": list(history or [])}
        self.java_objects[tok] = obj
        return tok

    def make_key_event(self, action: int, key_code: int, event_time_ms: int | None = None,
                       down_time_ms: int | None = None, meta_state: int = 0, device_id: int = 0,
                       source: int = 0x101, flags: int = 0, repeat_count: int = 0) -> int:
        """Create a fake KeyEvent object token (action 0 = DOWN, 1 = UP)."""
        tok = self._new_token()
        now = int(time.time() * 1000)
        ev_time = now if event_time_ms is None else int(event_time_ms)
        self.java_objects[tok] = {"kind": "key", "action": int(action), "keyCode": int(key_code),
                                  "eventTime": ev_time,
                                  "downTime": ev_time if down_time_ms is None else int(down_time_ms),
                                  "metaState": int(meta_state), "deviceId": int(device_id),
                                  "source": int(source), "flags": int(flags),
                                  "repeatCount": int(repeat_count)}
        return tok

    def _va_read_args(self, va_ptr: int, sig: str, array: bool = False) -> list:
        """Read variadic Java-call arguments from an AAPCS64 va_list (or a jvalue array)."""
        if not va_ptr or "(" not in sig:
            return []
        params = sig[sig.find("(") + 1: sig.rfind(")")]
        types = []
        i = 0
        while i < len(params):
            ch = params[i]
            i += 1
            if ch == "[":
                while i < len(params) and params[i] == "[":
                    i += 1
                if i < len(params) and params[i] == "L":
                    while i < len(params) and params[i] != ";":
                        i += 1
                    i += 1
                else:
                    i += 1
                types.append("L")
                continue
            if ch == "L":
                while i < len(params) and params[i] != ";":
                    i += 1
                i += 1
                types.append("L")
                continue
            types.append(ch)
        out = []
        if array:
            off = va_ptr
            for ch in types:
                if ch == "J":
                    out.append(self.rd64(off))
                    off += 8
                elif ch == "D":
                    out.append(struct.unpack("<d", self.rd(off, 8))[0])
                    off += 8
                elif ch == "F":
                    out.append(struct.unpack("<f", self.rd(off, 4))[0])
                    off += 8
                elif ch in "ZBCSI":
                    v = self.rd32(off)
                    out.append(v - 0x100000000 if v >= 0x80000000 else v)
                    off += 8
                else:
                    out.append(self.rd64(off))
                    off += 8
            return out
        stack = self.rd64(va_ptr)
        gr_top = self.rd64(va_ptr + 8)
        vr_top = self.rd64(va_ptr + 16)
        gr_offs = struct.unpack("<i", self.rd(va_ptr + 24, 4))[0]
        vr_offs = struct.unpack("<i", self.rd(va_ptr + 28, 4))[0]
        for ch in types:
            if ch in "ZBCSIJ":
                if gr_offs < 0:
                    addr = gr_top + gr_offs
                    gr_offs += 8
                else:
                    addr = stack
                    stack += 8
                v = self.rd64(addr)
                if ch == "J":
                    out.append(v)
                else:
                    v &= 0xFFFFFFFF
                    out.append(v - 0x100000000 if v >= 0x80000000 else v)
            elif ch in "FD":
                if vr_offs < 0:
                    addr = vr_top + vr_offs
                    vr_offs += 16
                else:
                    addr = stack
                    stack += 8
                bits = self.rd64(addr)
                if ch == "F":
                    out.append(struct.unpack("<f", struct.pack("<I", bits & 0xFFFFFFFF))[0])
                else:
                    out.append(struct.unpack("<d", struct.pack("<Q", bits))[0])
            else:
                out.append(0)
        return out

    def _java_event_method(self, obj: dict, mname: str, sig: str, va_ptr: int,
                           array: bool = False):
        """Answer a Java method call on a fake MotionEvent / KeyEvent object."""
        if obj.get("kind") == "file":
            if mname in ("getAbsolutePath", "getPath", "getCanonicalPath"):
                return self.new_jstring(obj["path"])
            if mname == "exists":
                return 1 if Path(obj["path"]).exists() else 0
            if mname in ("isDirectory", "canWrite", "mkdir", "mkdirs"):
                try:
                    Path(obj["path"]).mkdir(parents=True, exist_ok=True)
                except Exception:  # noqa: BLE001
                    pass
                return 1
            return 0

        args = self._va_read_args(va_ptr, sig, array=array) if va_ptr else []

        def ai(i: int, default: int = 0) -> int:
            return int(args[i]) if i < len(args) else default

        if obj.get("kind") == "key":
            if mname in ("getAction", "getActionMasked"):
                return obj["action"]
            if mname == "getKeyCode":
                return obj["keyCode"]
            if mname == "getMetaState":
                return obj["metaState"]
            if mname == "getEventTime":
                return obj["eventTime"]
            if mname == "getDownTime":
                return obj["downTime"]
            if mname == "getDeviceId":
                return obj["deviceId"]
            if mname == "getSource":
                return obj["source"]
            if mname == "getFlags":
                return obj["flags"]
            if mname == "getRepeatCount":
                return obj["repeatCount"]
            if mname in ("getScanCode", "getUnicodeChar", "getNumber"):
                return 0
            if mname.startswith("is") and mname.endswith("Pressed"):
                return 0
            return 0

        pointers = obj.get("pointers", [])
        hist = obj.get("history", [])

        def ptr(idx: int) -> dict:
            if 0 <= idx < len(pointers):
                return pointers[idx]
            return self.make_pointer(0.0, 0.0, pid=-1, tool_type=0, pressure=0.0)

        def axis(idx: int, axis_id: int) -> float:
            return float(ptr(idx)["axes"].get(axis_id, 0.0))

        if mname == "getAction":
            return obj["action"]
        if mname == "getActionMasked":
            return obj["action"] & 0xFF
        if mname == "getActionIndex":
            return (obj["action"] >> 8) & 0xFF
        if mname == "getPointerCount":
            return len(pointers)
        if mname == "getHistorySize":
            return len(hist)
        if mname == "getEventTime":
            return obj["eventTime"]
        if mname == "getDownTime":
            return obj["downTime"]
        if mname == "getMetaState":
            return obj["metaState"]
        if mname == "getSource":
            return obj["source"]
        if mname == "getDeviceId":
            return obj["deviceId"]
        if mname == "getFlags":
            return obj["flags"]
        if mname == "getEdgeFlags":
            return obj["edgeFlags"]
        if mname == "getActionButton":
            return obj["actionButton"]
        if mname == "getButtonState":
            return obj["buttonState"]
        if mname == "getClassification":
            return obj["classification"]
        if mname == "getXPrecision":
            return obj["xPrecision"]
        if mname == "getYPrecision":
            return obj["yPrecision"]
        if mname == "getPointerId":
            return int(ptr(ai(0))["id"])
        if mname == "getToolType":
            return int(ptr(ai(0))["toolType"])
        if mname in ("getX", "getY", "getRawX", "getRawY"):
            p = ptr(ai(0))
            if mname in ("getX", "getRawX"):
                return p["axes"][0] if mname == "getX" else p["rawX"]
            return p["axes"][1] if mname == "getY" else p["rawY"]
        if mname == "getAxisValue":
            return axis(ai(1), ai(0))
        if mname in ("getPressure", "getSize", "getTouchMajor", "getTouchMinor",
                     "getToolMajor", "getToolMinor", "getOrientation"):
            axis_id = {"getPressure": 2, "getSize": 3, "getTouchMajor": 4, "getTouchMinor": 5,
                       "getToolMajor": 6, "getToolMinor": 7, "getOrientation": 8}[mname]
            return axis(ai(0), axis_id)
        if mname == "getHistoricalEventTime":
            h = ai(0)
            return int(hist[h]["eventTime"]) if 0 <= h < len(hist) else obj["eventTime"]
        if mname in ("getHistoricalX", "getHistoricalY", "getHistoricalPressure", "getHistoricalSize",
                     "getHistoricalTouchMajor", "getHistoricalTouchMinor", "getHistoricalToolMajor",
                     "getHistoricalToolMinor", "getHistoricalOrientation"):
            h = ai(1)
            if not (0 <= h < len(hist)):
                return 0.0
            hp = hist[h]["pointers"]
            p = hp[ai(0)] if 0 <= ai(0) < len(hp) else self.make_pointer(0.0, 0.0)
            axis_id = {"getHistoricalX": 0, "getHistoricalY": 1, "getHistoricalPressure": 2,
                       "getHistoricalSize": 3, "getHistoricalTouchMajor": 4,
                       "getHistoricalTouchMinor": 5, "getHistoricalToolMajor": 6,
                       "getHistoricalToolMinor": 7, "getHistoricalOrientation": 8}[mname]
            return float(p["axes"].get(axis_id, 0.0))
        if mname == "getHistoricalAxisValue":
            h = ai(2)
            if not (0 <= h < len(hist)):
                return 0.0
            hp = hist[h]["pointers"]
            p = hp[ai(1)] if 0 <= ai(1) < len(hp) else self.make_pointer(0.0, 0.0)
            return float(p["axes"].get(ai(0), 0.0))
        if mname in ("getPointerCoords", "getHistoricalRawPointerCoords", "getRawPointerCoords"):
            return 0
        if mname == "isTouchEvent":
            return 1
        if mname == "isButtonPressed":
            return 0
        return 0

    # ------------------------------------------------------------ call
    def java_call(self, cls_name: str, method: str, *args: int,
                  obj: int = 0x1002, timeout_s: float = 20.0, yield_after: bool = False,
                  stack_args: list[int] | None = None, float_args: list[float] | None = None) -> int:
        """Emulate the Java side invoking a native method registered via RegisterNatives."""
        cls_tok = self.class_tokens.get(cls_name)
        entry = self.java_natives.get(cls_tok, {}).get(method) if cls_tok is not None else None
        if entry is None:
            self.log.log("JAVA", f"no registered native {cls_name}.{method}; skipping")
            return 0
        sig, fn = entry
        self.log.log("JAVA", f"Java calls native {cls_name}.{method}{sig} -> 0x{fn:x}")
        return self.call(fn, args=[self.env_addr, obj, *args], timeout_s=timeout_s,
                         stack_args=stack_args, float_args=float_args)

    def send_touch(self, action: int, pointers: list[dict], timeout_s: float = 15.0, **kw) -> int:
        """Deliver a touch MotionEvent to the guest (GameActivity.onTouchEventNative).

        `action` uses Android MotionEvent constants (0 down, 1 up, 2 move,
        0x105 pointer down, 0x106 pointer up, 3 cancel); `pointers` are dicts
        from `make_pointer`.
        """
        ga = "com/google/androidgamesdk/GameActivity"
        event_tok = self.make_motion_event(action, pointers, **kw)
        obj = self.java_objects[event_tok]
        self.java_obj_class[event_tok] = self.class_tokens.get("android/view/MotionEvent", 0)
        stack = [obj["action"], obj["eventTime"], obj["downTime"], obj["flags"], obj["metaState"],
                 obj["actionButton"], obj["buttonState"], obj["classification"], obj["edgeFlags"]]
        floats = [obj["xPrecision"], obj["yPrecision"]]
        self.input_event_count += 1
        self.log.log("INPUT", f"Java -> onTouchEventNative action=0x{action:x} "
                              f"pointers={[(p['id'], round(p['axes'][0], 1), round(p['axes'][1], 1)) for p in pointers]}")
        try:
            rc = self.java_call(ga, "onTouchEventNative", self.ga_handle, event_tok, len(pointers),
                                len(obj["history"]), obj["deviceId"], obj["source"],
                                timeout_s=timeout_s, stack_args=stack, float_args=floats)
        finally:
            self.java_objects.pop(event_tok, None)
            self.java_obj_class.pop(event_tok, None)
        return rc

    def send_key(self, action: int, key_code: int, timeout_s: float = 15.0) -> int:
        """Deliver a key event (action 0 = down, 1 = up) to the guest."""
        ga = "com/google/androidgamesdk/GameActivity"
        key_tok = self.make_key_event(action, key_code)
        self.java_obj_class[key_tok] = self.class_tokens.get("android/view/KeyEvent", 0)
        method = "onKeyDownNative" if action == 0 else "onKeyUpNative"
        self.input_event_count += 1
        self.log.log("INPUT", f"Java -> {method} keyCode={key_code}")
        try:
            rc = self.java_call(ga, method, self.ga_handle, key_tok, timeout_s=timeout_s)
        finally:
            self.java_objects.pop(key_tok, None)
            self.java_obj_class.pop(key_tok, None)
        return rc

    def pump(self, duration_s: float | None = None, on_tick=None) -> None:
        """Keep the guest scheduler running cooperatively.

        Threads are only switched when they block or yield inside a stub (never
        preempted at arbitrary instructions, which can leave inconsistent saved
        state). `on_tick` is called between thread switches and returns False to
        stop; `duration_s` (when > 0) is a wall-clock limit in seconds. The main
        thread (tid 0) is parked when it returns to its sentinel; worker threads
        keep running.
        """
        uc = self.uc
        end = time.time() + duration_s if duration_s and duration_s > 0 else None
        self.stopped = False
        self.yielded = False
        self._yield_enabled = True
        try:
            self._pump_loop(end, on_tick)
        finally:
            self._yield_enabled = False

    def _tick_frontend_assist(self) -> None:
        """Opt-in PB_FRONTEND_ASSIST: apply Java-side permission/cloud flags.

        On Android the Java layer calls OnlinePermissionNotRequired and
        CloudSaveComplete to release the splash; our fake Java layer never
        does, so these guest flags can be driven directly for testing.
        Format: "0x5e6790=1,0x5d650c=0,0x5f33c5=0" (offsets relative to base).
        """
        spec = os.environ.get("PB_FRONTEND_ASSIST", "").strip()
        if not spec:
            return
        now = time.time()
        if now < getattr(self, "_assist_next", 0.0):
            return
        self._assist_next = now + 2.0
        try:
            for tok in spec.split(","):
                tok = tok.strip()
                if not tok or "=" not in tok:
                    continue
                a_s, v_s = tok.split("=", 1)
                off = int(a_s.strip(), 0)
                val = int(v_s.strip(), 0) & 0xFF
                if off < self.base:
                    off += self.base
                # Only write when the byte actually differs: every uc.mem_write
                # flushes Unicorn's TB/JIT cache, so unconditional periodic pokes
                # slow the whole emulation down ~3x.
                if self.rd(off, 1) != bytes([val]):
                    self.wr(off, bytes([val]))
        except Exception as exc:  # noqa: BLE001
            self.log.log("ASSIST", f"assist error: {exc!r}")
            self._assist_next = now + 30.0

    def _tick_loading(self) -> None:
        """Drive the optional blue charging/progress overlay during startup.

        Disabled by default (user feedback: the blue GDI overlay hides the real
        game frames for ~20 min). Set PB_LOAD_BAR=1 to re-enable it for diagnostics.
        """
        self.god.tick()
        if self._fast:
            return
        self._tick_frontend_assist()
        if self._opt_initprog:
            now = time.time()
            if now >= getattr(self, "_initprog_next", 0.0):
                self._initprog_next = now + 30.0
                try:
                    ready = self.rd(0x4537a644, 1)[0]
                    wr = self.rd32(0x442881d4)
                    head = self.rd32(0x442881d8)
                    act = self.rd32(0x442881dc)
                    ths = [th for th in self.threads.values() if getattr(th, "entry", None) == self.base + 0x50b494 and th.state != "done"]
                    t17s = ",".join(f"{th.name}:{th.state}@{th.pc - self.base:#x}" for th in ths) or "none"
                    wths = [th for th in self.threads.values() if getattr(th, "entry", None) == self.base + 0x3D28CC and th.state != "done"]
                    wts = ",".join(f"{th.name}:{th.state}@{th.pc - self.base:#x}" for th in wths) or "none"
                    wcnt = self.rd32(0x445607C8)
                    ack = self.rd(0x4449205A, 1)[0]
                    self.log.log("INITPROG", f"ready={ready} wr={wr} head={head} act={act} "
                                             f"waits={self._wait_init_hits} initThread=[{t17s}] "
                                             f"worldThread=[{wts}] wcnt={wcnt} ack={ack}")
                except Exception as exc:  # noqa: BLE001
                    self.log.log("INITPROG", f"err: {exc!r}")
        # Optional PC sampling profiler (PB_PC_SAMPLE=1) to find where CPU time goes.
        # Samples saved PC of runnable threads (plus current uc PC if inside .text),
        # filtering out thunks/stubs and our own wait-hook stop address. Read-only.
        if self._opt_pcsample:
            now = time.time()
            if now >= getattr(self, "_pcs_next", 0.0):
                self._pcs_next = now + 1.0
                try:
                    lo, hi = self.base, self.base + 0x5BB690
                    exc_pc = self.base + 0x3A1788
                    hist = getattr(self, "_pc_hist", None)
                    if hist is None:
                        hist = self._pc_hist = {}
                    for th in self.threads.values():
                        pc = th.pc
                        if th.state == "runnable" and lo <= pc < hi and pc != exc_pc:
                            key = pc - self.base
                            hist[key] = hist.get(key, 0) + 1
                    pc = self.uc.reg_read(UC_ARM64_REG_PC)
                    if lo <= pc < hi and pc != exc_pc:
                        key = pc - self.base
                        hist[key] = hist.get(key, 0) + 1
                    last_dump = getattr(self, "_pcs_dump_t", 0.0)
                    if now - last_dump >= 30.0 and hist:
                        self._pcs_dump_t = now
                        top = sorted(hist.items(), key=lambda kv: -kv[1])[:20]
                        tot = sum(hist.values())
                        self.log.log("PCSAMPLE", f"total={tot} top: " + ", ".join(
                            f"0x{k:x}:{v}" for k, v in top))
                except Exception:  # noqa: BLE001
                    pass
        if os.environ.get("PB_LOAD_BAR", "0").strip() not in ("", "0"):
            pass
        else:
            return
        if self._load_done or self.vk_bridge is None:
            return
        now = time.time()
        if now - self._load_last_draw < 0.12:
            return
        self._load_last_draw = now
        try:
            counts = getattr(self.vk_bridge, "call_names", {})
            pipes = counts.get("vkCreateGraphicsPipelines", 0) if hasattr(counts, "get") else 0
            presents = counts.get("vkQueuePresentKHR", 0) if hasattr(counts, "get") else 0
            elapsed = now - self._load_start
            if presents >= 3:
                pct = 100
                status = "Loading complete - starting game..."
                if self._load_100_time is None:
                    self._load_100_time = now
                elif now - self._load_100_time > 1.5:
                    self.vk_bridge.set_loading(-1)
                    self._load_done = True
                    return
            else:
                # Smooth time curve + real pipeline compilation progress
                t_part = 1.0 - math.exp(-elapsed / 48.0)
                p_part = min(pipes / 950.0, 1.0)
                pct = max(2, min(96, int(45 * t_part + 55 * p_part)))
                status = f"Loading game data & compiling shaders ({min(pipes, 950)}/~950)..."
            self.vk_bridge.set_loading(pct, status)
        except Exception:  # noqa: BLE001
            self._load_done = True

    def _pump_loop(self, end: float | None, on_tick) -> None:
        uc = self.uc
        while True:
            self._tick_loading()
            self._tick_audio()
            if self.stopped:
                break
            if on_tick is not None and not on_tick():
                break
            now = time.time()
            if end is not None and now >= end:
                break
            self._timeout_timedwaits(now)
            t = self._pick_thread()
            if t is None:
                if self._timeout_timedwaits(now):
                    continue
                nxt = self._next_deadline()
                if nxt is not None:
                    time.sleep(max(0.0, min(nxt - now, 0.01)))
                    continue
                break  # all threads blocked and nothing pending
            self.restore_context(t)
            self.last_tid = t.tid
            self.yielded = False
            until = SENTINEL if t.tid == 0 else t.exit_sentinel
            try:
                # timeout=0: run until the thread blocks/yields or exits.
                # Profil par thread (NOTES 19.60) : temps d'emulation cumule + slices.
                _tt0 = time.perf_counter()
                uc.emu_start(t.pc, until, timeout=0)
                _ttd = time.perf_counter() - _tt0
                _pt = self._thr_time
                _pt[t.name] = _pt.get(t.name, 0.0) + _ttd
                self._thr_slices[t.name] = self._thr_slices.get(t.name, 0) + 1
                if getattr(uc, "coop_yielded", False):
                    uc.coop_yielded = False
                    _cy_pc = uc.reg_read(UC_ARM64_REG_PC)
                    self.save_context(t, pc=_cy_pc)
                    continue
            except UcError as exc:
                pc = uc.reg_read(UC_ARM64_REG_PC)
                self.log.log("UCERR", f"{exc} at pc=0x{pc:x} ({self.describe(pc)}) in {t.name}")
                self.stopped = True
                break
            pc = uc.reg_read(UC_ARM64_REG_PC)
            if self.stopped:
                self.save_context(t, pc=pc)
                break
            if self.yielded:
                continue
            if pc == until:
                self.save_context(t, pc=pc)
                if t.tid == 0:
                    # Main thread returned: park it so worker threads keep the floor.
                    t.state = "blocked"
                    t.wait_kind = "idle"
                    t.wait_obj = None
                    t.wake_time = None
                    continue
                t.state = "done"
                if t.name != "qsort":
                    self.log.log("PTHREAD", f"{t.name} exited (retval=0x{t.regs[0]:x})")
                self._on_thread_exit(t)
                continue
            self.save_context(t, pc=pc)

    def call(self, addr: int, argc: int = 0, args: list[int] | None = None, timeout_s: float = 20.0,
             stack_args: list[int] | None = None, float_args: list[float] | None = None) -> int:
        uc = self.uc
        args = args or []
        self.make_main_context(addr, args, stack_args=stack_args, float_args=float_args)
        self.stopped = False
        self.yielded = False
        t0 = time.time()
        deadline = t0 + timeout_s
        main = self.threads[0]
        main_done = False
        stop_reason = "unknown"
        while True:
            self._tick_loading()
            self._timeout_timedwaits(time.time())
            t = self._pick_thread()
            if t is None:
                # Nothing runnable: let timed waits expire, otherwise deadlock.
                now = time.time()
                if self._timeout_timedwaits(now):
                    continue
                nxt = self._next_deadline()
                if nxt is not None:
                    time.sleep(max(0.0, min(nxt - now, 0.02)))
                    if time.time() >= deadline:
                        stop_reason = "timeout"
                        break
                    continue
                blocked = ", ".join(f"{th.name}:{th.wait_kind}" for th in self.threads.values()
                                    if th.state == "blocked")
                stop_reason = f"all threads blocked ({blocked})"
                self.log.log("SCHED", f"deadlock: {stop_reason}")
                break
            remaining = deadline - time.time()
            if remaining <= 0:
                stop_reason = "timeout"
                break
            self.restore_context(t)
            self.last_tid = t.tid
            self.yielded = False
            until = SENTINEL if t is main else t.exit_sentinel
            try:
                uc.emu_start(t.pc, until, timeout=int(max(remaining, 0.001) * 1_000_000))
                if getattr(uc, "coop_yielded", False):
                    uc.coop_yielded = False
                    _cy_pc = uc.reg_read(UC_ARM64_REG_PC)
                    self.save_context(t, pc=_cy_pc)
                    continue
            except UcError as exc:
                pc = uc.reg_read(UC_ARM64_REG_PC)
                self.log.log("UCERR", f"{exc} at pc=0x{pc:x} ({self.describe(pc)}) in {t.name}")
                self.stopped = True
                stop_reason = f"fault in {t.name}"
                break
            pc = uc.reg_read(UC_ARM64_REG_PC)
            if self.stopped:
                self.save_context(t, pc=pc)
                stop_reason = f"stopped in {t.name}"
                break
            if self.yielded:
                # Context already saved by the blocking/yielding stub.
                continue
            if pc == until:
                self.save_context(t, pc=pc)
                if t is main:
                    main_done = True
                    break
                t.state = "done"
                if t.name != "qsort":
                    self.log.log("PTHREAD", f"{t.name} exited (retval=0x{t.regs[0]:x})")
                self._on_thread_exit(t)
                continue
            # Wall-clock timeout inside a single thread slice.
            self.save_context(t, pc=pc)
            stop_reason = f"timeout in {t.name} at 0x{pc:x} ({self.describe(pc)})"
            break
        dt = time.time() - t0
        if main_done:
            status = "returned"
            pc = SENTINEL
            x0 = main.regs[0]
        elif self.stopped:
            pc = uc.reg_read(UC_ARM64_REG_PC)
            x0 = uc.reg_read(UC_ARM64_REG_X0)
            status = f"STOPPED at 0x{pc:x} ({self.describe(pc)})"
        else:
            pc = uc.reg_read(UC_ARM64_REG_PC)
            x0 = uc.reg_read(UC_ARM64_REG_X0)
            status = f"INCOMPLETE ({stop_reason}); pc=0x{pc:x} ({self.describe(pc)})"
        self.log.log("RUN", f"call 0x{addr:x} ({self.describe(addr)}): {status}, x0=0x{x0:x}, {dt:.2f}s")
        return x0


class StopExecution(Exception):
    pass


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--call", default="all")
    ap.add_argument("--timeout", type=float, default=20.0)
    ap.add_argument("--trace", action="store_true")
    ap.add_argument("--only", type=int, default=-1, help="only run .init_array[index]")
    ap.add_argument("--no-lifecycle", action="store_true", help="stop after initializeNativeCode")
    ap.add_argument("--enable-vk-bridge", action="store_true",
                    help="opt-in prototype: translate initial vk* calls to host vulkan-1.dll (default: disabled)")
    ap.add_argument("--show-window", action="store_true",
                    help="show the Vulkan bridge's Win32 window so rendered frames are visible on screen")
    ap.add_argument("--hold", type=float, default=None, metavar="SECONDS",
                    help="after the lifecycle steps keep running the engine threads for SECONDS "
                         "(0 or negative: until the window is closed or Ctrl+C)")
    ap.add_argument("--autotouch", action="store_true",
                    help="with --hold: inject a synthetic tap every 5 seconds (tests the input path "
                         "without a human at the window)")
    ap.add_argument("--surface-size", default=None, metavar="WxH",
                    help="surface size reported to onSurfaceChanged (default: bridge window client size, "
                         "or 2400x1080 without a bridge window)")
    ap.add_argument("--capture-dir", default=None, metavar="DIR",
                    help="save every frame presented by the engine (read back from the Vulkan "
                         "swapchain) as DIR/vk_0001.bmp, vk_0002.bmp, ... (at most PB_CAPTURE_MAX, default 60)")
    ap.add_argument("--log", default=None, metavar="FILE",
                    help="write the runtime log to FILE instead of analysis/native_runtime.log "
                         "(use for experiments so the versioned evidence log is untouched)")
    ap.add_argument("--post-restore", default=None, metavar="FILE",
                    help="experimental: restore a PBS5 post-loader snapshot (guest memory + threads + "
                         "allocator; Vulkan bridge handles are NOT restored) and run the threads for "
                         "--hold seconds without replaying the startup lifecycle")
    ap.add_argument("--java-callbacks", default=None, metavar="N1,N2",
                    help="after the lifecycle, call these PaybackActivity native callbacks "
                         "from the emulated Java side (e.g. GAME_OnlinePermissionNotRequired). "
                         "Also settable with PB_JAVA_CALLBACKS; off by default.")
    args = ap.parse_args()
    if args.capture_dir:
        cap_dir = Path(args.capture_dir)
        cap_dir.mkdir(parents=True, exist_ok=True)
        os.environ["PB_CAPTURE_DIR"] = str(cap_dir.resolve())

    log_path = Path(args.log) if args.log else ROOT / "analysis" / "native_runtime.log"
    log = Logger(log_path)
    log.log("INIT", f"native_runtime prototype start, log={log_path}")
    rt = None
    try:
        rt = Runtime(log)
        if args.trace:
            rt.enable_trace()
        if args.enable_vk_bridge:
            from vk_bridge import VulkanBridge
            rt.vk_bridge = VulkanBridge(rt, log)
            if args.show_window and not rt.vk_bridge.show_window(True):
                log.log("LIFECYCLE", "WARNING: --show-window requested but the native bridge window is unavailable")
            rt.register_vk_fast()
        lib = rt.lib
        base = rt.base
        if args.post_restore:
            log.log("SNAP5", f"--post-restore {args.post_restore} (bridge handles not restored)")
            if not rt.restore_post_loader_snapshot(Path(args.post_restore)):
                return 2
            # diagnostic run: let the restored threads run for a while
            hold_s = args.hold if args.hold is not None else 60.0
            start = time.time()
            last = [start]

            def _tick_pr() -> bool:
                now = time.time()
                if hold_s > 0 and now - start >= hold_s:
                    return False
                if now - last[0] >= 10.0:
                    last[0] = now
                    runnable = sum(1 for th in rt.threads.values() if th.state == "runnable")
                    try:
                        fh_live_mb = rt.uc.fastheap_stats()[9] / 1048576
                    except Exception:  # noqa: BLE001
                        fh_live_mb = -1.0
                    log.log("HOLD", f"post-restore t={now - start:.0f}s runnable={runnable} "
                                    f"threads={len(rt.threads)} heap_live_mb={rt.heap_live / 1048576:.1f}"
                                    f"+{fh_live_mb:.1f}fh")
                return True

            try:
                rt.pump(hold_s if hold_s > 0 else None, on_tick=_tick_pr)
            except Exception as exc:  # noqa: BLE001
                log.log("SNAP5", f"post-restore pump error: {exc!r}")
            log.log("SNAP5", f"post-restore finished after {time.time() - start:.1f}s")
            return 0
        if args.call in ("all", "init_array"):
            arr = lib.init_array()
            log.log("INIT", f".init_array has {len(arr)} entries: {[hex(base + a) for a in arr]}")
            for idx, a in enumerate(arr):
                if a == 0:
                    continue
                if args.only >= 0 and idx != args.only:
                    continue
                rt.call(base + a, timeout_s=args.timeout)
                if rt.stopped:
                    log.log("INIT", "stopped during init_array; aborting")
                    return 2
        if args.call in ("all", "JNI_OnLoad", "initializeNativeCode"):
            jni_onload = base + lib.export["JNI_OnLoad"][0]
            log.log("INIT", "calling JNI_OnLoad(JavaVM*, NULL)")
            rt.call(jni_onload, args=[rt.jvm_addr, 0], timeout_s=args.timeout)
            if rt.stopped:
                log.log("INIT", "stopped during JNI_OnLoad")
                return 2
        if args.call in ("initializeNativeCode", "all"):
            fn = base + lib.export["Java_com_google_androidgamesdk_GameActivity_initializeNativeCode"][0]
            data_dir = ROOT / ".runtime-data"
            data_dir.mkdir(exist_ok=True)
            (data_dir / "files").mkdir(exist_ok=True)
            (data_dir / "obb").mkdir(exist_ok=True)
            js_files = rt.new_jstring(str(data_dir / "files"))
            js_obb = rt.new_jstring(str(data_dir / "obb"))
            js_ext = rt.new_jstring(str(data_dir / "files"))
            asset_mgr = 0x1005
            config_obj = 0x1007
            log.log("INIT", f"calling initializeNativeCode at 0x{fn:x} with fake env/activity/vm/activity, "
                            f"paths='{data_dir / 'files'}'")
            handle = rt.call(fn, args=[rt.env_addr, 0x1002, js_files, js_obb, js_ext,
                                       asset_mgr, 0, config_obj], timeout_s=args.timeout)
            rt.ga_handle = handle
            if handle and not rt.stopped and not args.no_lifecycle:
                ga = "com/google/androidgamesdk/GameActivity"
                surface = 0x100A
                surf_w, surf_h = 2400, 1080
                if rt.vk_bridge is not None:
                    cw, ch = rt.vk_bridge.client_size()
                    if cw > 0 and ch > 0:
                        surf_w, surf_h = cw, ch
                if args.surface_size:
                    try:
                        sw, sh = args.surface_size.lower().split("x")
                        surf_w, surf_h = int(sw), int(sh)
                    except ValueError:
                        log.log("LIFECYCLE", f"WARNING: bad --surface-size {args.surface_size!r}; using {surf_w}x{surf_h}")
                log.log("LIFECYCLE", f"surface size: {surf_w}x{surf_h}")
                steps = [
                    ("setInputConnectionNative", handle, 0),
                    ("onStartNative", handle),
                    ("onResumeNative", handle),
                    ("onSurfaceCreatedNative", handle, surface),
                    ("onSurfaceChangedNative", handle, surface, 1, surf_w, surf_h),
                    ("onWindowFocusChangedNative", handle, 1),
                    ("onWindowInsetsChangedNative", handle),
                ]
                for m, *a in steps:
                    log.log("LIFECYCLE", f"Java -> {m}{tuple(hex(v) for v in a)}")
                    rt.java_call(ga, m, *a, timeout_s=args.timeout)
                    if rt.stopped:
                        log.log("LIFECYCLE", f"stopped during {m}")
                        break
                # Optional opt-in Java->native callbacks on PaybackActivity that Android
                # normally delivers (online permission result, cloud save complete, ...).
                # Default off so experiments can isolate their effect.
                cb_list = [c.strip() for c in
                           (args.java_callbacks or os.environ.get("PB_JAVA_CALLBACKS", "")).split(",")
                           if c.strip()]
                for cb in cb_list:
                    if rt.stopped:
                        break
                    log.log("LIFECYCLE", f"Java -> PaybackActivity.{cb}() (opt-in)")
                    rt.java_call("net/apex_designs/pb3/PaybackActivity", cb,
                                 timeout_s=args.timeout, obj=0x1002)
                if args.hold is not None and not rt.stopped:
                    hold_s = args.hold
                    label = f"{hold_s:.0f}s" if hold_s > 0 else "until window close / Ctrl+C"
                    log.log("LIFECYCLE", f"hold: keeping guest threads running ({label})")
                    start = time.time()
                    state = {"last_report": start, "down": False, "x": surf_w / 2.0, "y": surf_h / 2.0,
                             "next_auto": start + 4.0, "last_touch": 0.0, "events": 0}

                    def _map_xy(wx: int, wy: int) -> tuple[float, float]:
                        cw, ch = (rt.vk_bridge.client_size() if rt.vk_bridge is not None else (0, 0))
                        if cw <= 0 or ch <= 0:
                            cw, ch = 1280, 720
                        sx = max(0.0, min(float(surf_w), wx * surf_w / cw))
                        sy = max(0.0, min(float(surf_h), wy * surf_h / ch))
                        return sx, sy

                    def _touch(action: int, sx: float, sy: float) -> None:
                        try:
                            rt.send_touch(action, [rt.make_pointer(sx, sy, pid=0)])
                        except Exception as exc:  # noqa: BLE001
                            log.log("INPUT", f"send_touch(0x{action:x}) failed: {exc!r}")

                    def _key(down: bool, android_code: int) -> None:
                        try:
                            rt.send_key(0 if down else 1, android_code)
                        except Exception as exc:  # noqa: BLE001
                            log.log("INPUT", f"send_key({android_code}) failed: {exc!r}")

                    vk_to_android = {0x1B: 4, 0x0D: 66, 0x20: 62, 0x26: 19, 0x28: 20, 0x25: 21, 0x27: 22,
                                     0x08: 67, 0x09: 61}
                    for c in range(0x41, 0x5B):
                        vk_to_android[c] = 29 + (c - 0x41)
                    for c in range(0x30, 0x3A):
                        vk_to_android[c] = 7 + (c - 0x30)

                    def _pump_input() -> None:
                        bridge = rt.vk_bridge
                        if bridge is None or not hasattr(bridge, "poll_input"):
                            return
                        raw = bridge.poll_input()
                        if not raw:
                            return
                        # Coalesce consecutive drag moves to the latest position so a fast
                        # mouse drag does not queue one guest call per pixel.
                        events = []
                        for ev in raw:
                            if ev[0] == 2 and events and events[-1][0] == 2:
                                events[-1] = ev
                            else:
                                events.append(ev)
                        for etype, ex, ey, extra in events[:8]:
                            if state["events"] >= 100000:
                                break
                            if etype == 0:
                                sx, sy = _map_xy(ex, ey)
                                state["down"], state["x"], state["y"] = True, sx, sy
                                state["events"] += 1
                                if not getattr(rt, "_menu_input_seen", False) and getattr(rt, "_loader_released", False):
                                    rt._menu_input_seen = True
                                    log.log("INPUT", f"pointer down at ({sx:.0f},{sy:.0f}): releasing PB_RAMP_HOLD")
                                _touch(0, sx, sy)
                            elif etype == 2 and state["down"]:
                                sx, sy = _map_xy(ex, ey)
                                state["x"], state["y"] = sx, sy
                                state["events"] += 1
                                _touch(2, sx, sy)
                            elif etype == 1 and state["down"]:
                                sx, sy = _map_xy(ex, ey)
                                state["down"] = False
                                state["events"] += 1
                                _touch(1, sx, sy)
                            elif etype == 3:
                                state["events"] += 1
                                _key(True, 4)   # BACK
                            elif etype == 4:
                                state["events"] += 1
                                _key(False, 4)
                            elif etype in (6, 7):
                                vk_code = extra & 0xFFFF
                                if rt.god.key_vk and vk_code == rt.god.key_vk:
                                    # God Mode toggle key: handled by the runtime,
                                    # never forwarded to the game.
                                    if etype == 6:
                                        state["events"] += 1
                                        rt.god.toggle()
                                    continue
                                code = vk_to_android.get(vk_code)
                                if code is not None:
                                    state["events"] += 1
                                    _key(etype == 6, code)
                            elif etype == 5:
                                pass  # wheel: no touch equivalent yet

                    tap_xy = None
                    tap_every = 6.0
                    tap_delay = 0.0
                    tap_after_release = os.environ.get("PB_TAP_AFTER_RELEASE", "").strip()
                    _tap_at = os.environ.get("PB_TAP_AT", "").strip()
                    if _tap_at:
                        try:
                            _tx, _ty = _tap_at.split(",", 1)
                            tap_xy = (float(_tx), float(_ty))
                            tap_every = float(os.environ.get("PB_TAP_EVERY", "6") or "6")
                            tap_delay = float(tap_after_release or os.environ.get("PB_TAP_DELAY", "0") or "0")
                            if not tap_after_release:
                                state["next_tap"] = time.time() + tap_delay
                            log.log("INPUT", f"scripted tap armed at ({tap_xy[0]:.0f},{tap_xy[1]:.0f}) "
                                             f"every {tap_every}s" +
                                             (f" starting {tap_delay:.0f}s after loader release"
                                              if tap_after_release else f" delay {tap_delay:.0f}s"))
                        except Exception as exc:  # noqa: BLE001
                            log.log("INPUT", f"PB_TAP_AT parse error: {exc!r}")
                            tap_xy = None

                    # Poke mémoire après release (NOTES 19.55): PB_POKE_REL="0xRVA:val:delay;..."
                    # écrit val (u32) à l'adresse guest 0x40000000+RVA, delay secondes
                    # après la libération du loader (une seule fois par entrée).
                    _pokes = []
                    _poke_env = os.environ.get("PB_POKE_REL", "").strip()
                    if _poke_env:
                        for _item in _poke_env.split(";"):
                            _item = _item.strip()
                            if not _item:
                                continue
                            try:
                                _a_s, _v_s, _d_s = _item.split(":")
                                _a = int(_a_s, 16)
                                if _a >= IMAGE_BASE:
                                    _a -= IMAGE_BASE  # accepte VA (0x430560f0) ou RVA
                                _pokes.append([_a, int(_v_s, 0), float(_d_s), False])
                            except Exception as _exc:  # noqa: BLE001
                                log.log("POKE", f"PB_POKE_REL parse error ({_item}): {_exc!r}")
                        log.log("POKE", f"armed {len(_pokes)} poke(s): " + "; ".join(
                            f"rva 0x{p[0]:x} (va 0x{p[0] + IMAGE_BASE:x})<-0x{p[1]:x}@{p[2]:.0f}s" for p in _pokes))

                    def _hold_tick() -> bool:
                        now = time.time()
                        if hold_s > 0 and now - start >= hold_s:
                            return False
                        if rt.vk_bridge is not None and rt.vk_bridge.pump_messages():
                            log.log("LIFECYCLE", "hold: bridge window closed by user")
                            return False
                        if rt.vk_bridge is not None:
                            _pump_input()
                        # Scripted fixed-coordinate tap (NOTES 19.41): PB_TAP_AT="x,y"
                        # taps the same surface pixel every PB_TAP_EVERY seconds (default 6),
                        # starting PB_TAP_DELAY seconds after the hold loop starts.
                        if tap_xy is not None:
                            _tap_ready = True
                            if tap_after_release:
                                if not getattr(rt, "_loader_released", False):
                                    _tap_ready = False
                                elif "next_tap" not in state:
                                    state["next_tap"] = now + tap_delay
                                    log.log("INPUT", f"scripted tap delay elapsed, first tap at "
                                                     f"({tap_xy[0]:.0f},{tap_xy[1]:.0f})")
                            if _tap_ready and now >= state.get("next_tap", 0.0):
                                state["next_tap"] = now + tap_every
                                log.log("INPUT", f"scripted tap at ({tap_xy[0]:.0f},{tap_xy[1]:.0f})")
                                rt._menu_input_seen = True
                                _touch(0, tap_xy[0], tap_xy[1])
                                _touch(1, tap_xy[0], tap_xy[1])
                        if _pokes and getattr(rt, "_loader_released", False):
                            _el = now - getattr(rt, "_loader_release_t", now)
                            for _pk in _pokes:
                                if not _pk[3] and _el >= _pk[2]:
                                    _pk[3] = True
                                    try:
                                        rt.wr32(rt.base + _pk[0], _pk[1])
                                        _flushed = ""
                                        # Unicorn garde le TB traduit : un patch de code
                                        # (RVA < taille du segment .text 0x5bb690) n'a
                                        # d'effet qu'apres ctl_remove_cache (NOTES 19.58).
                                        if _pk[0] < 0x5BB690:
                                            try:
                                                rt.uc.ctl_remove_cache(rt.base + _pk[0], rt.base + _pk[0] + 4)
                                                _flushed = " [tb flushed]"
                                            except Exception as _fe:  # noqa: BLE001
                                                _flushed = f" [tb flush err: {_fe!r}]"
                                        log.log("POKE", f"wrote 0x{_pk[1]:x} to 0x{_pk[0]:x} ({_el:.0f}s after release){_flushed}")
                                    except Exception as _exc:  # noqa: BLE001
                                        log.log("POKE", f"err: {_exc!r}")
                        # PBS5 post-loader snapshot (NOTES 19.42): PB_POST_SNAP=<path>
                        # + PB_POST_SNAP_DELAY=<s after loader release> (default 90).
                        _ps = os.environ.get("PB_POST_SNAP", "").strip()
                        if _ps and getattr(rt, "_loader_released", False) \
                                and not getattr(rt, "_post_snap_done", False):
                            _ps_delay = float(os.environ.get("PB_POST_SNAP_DELAY", "90") or "90")
                            if now - getattr(rt, "_loader_release_t", now) >= _ps_delay:
                                rt._post_snap_done = True
                                log.log("SNAP5", f"triggering post-loader snapshot ({_ps_delay:.0f}s after loader release)")
                                rt.capture_post_loader_snapshot(Path(_ps))
                        if args.autotouch and now >= state["next_auto"]:
                            state["next_auto"] = now + 5.0
                            # Sweep several key screen zones (fractions of the
                            # surface) and send BACK every 3rd step, so a menu or
                            # transition button is hit instead of only the exact
                            # centre (cache15 diagnostic, NOTES 19.34).
                            k = state.get("auto_i", 0)
                            state["auto_i"] = k + 1
                            if k % 3 == 2:
                                log.log("INPUT", f"autotouch BACK key (step #{k})")
                                _key(True, 4)
                                _key(False, 4)
                            else:
                                zones = [(0.50, 0.50), (0.85, 0.85), (0.15, 0.50),
                                         (0.85, 0.15), (0.50, 0.88), (0.15, 0.85),
                                         (0.85, 0.50), (0.50, 0.12)]
                                ti = state.get("auto_tap_i", 0)
                                state["auto_tap_i"] = ti + 1
                                fx, fy = zones[ti % len(zones)]
                                cx, cy = surf_w * fx, surf_h * fy
                                log.log("INPUT", f"autotouch tap #{ti} at ({cx:.0f},{cy:.0f}) "
                                                 f"zone=({fx:.2f},{fy:.2f})")
                                _touch(0, cx, cy)
                                _touch(1, cx, cy)
                        if now - state["last_report"] >= 10.0:
                            state["last_report"] = now
                            runnable = sum(1 for th in rt.threads.values() if th.state == "runnable")
                            vk_calls = sum(rt.vk_bridge.call_names.values()) if rt.vk_bridge else 0
                            _fr = rt._frame_count
                            _ft = state.get("last_frames_t")
                            _ff = state.get("last_frames", _fr)
                            _fps = ((_fr - _ff) / (now - _ft)) if (_ft is not None and now > _ft) else 0.0
                            state["last_frames"] = _fr
                            state["last_frames_t"] = now
                            _tt = rt._thr_time
                            _ts = rt._thr_slices
                            _prev = state.get("last_thr_time", {})
                            _deltas = sorted(((v - _prev.get(k, 0.0), k, _ts.get(k, 0)) for k, v in _tt.items()), reverse=True)
                            state["last_thr_time"] = dict(_tt)
                            _thr_str = " ".join(f"{k}={d:.1f}s/{n}" for d, k, n in _deltas[:6])
                            _ui = sorted(rt.unimpl)
                            if _ui and _ui != state.get("last_unimpl"):
                                state["last_unimpl"] = _ui
                                log.log("UNIMPL", "unimplemented imports called: " + ", ".join(_ui[:40]))
                            try:
                                fh_live_mb = rt.uc.fastheap_stats()[9] / 1048576
                            except Exception:  # noqa: BLE001
                                fh_live_mb = -1.0
                            log.log("HOLD", f"t={now - start:.0f}s runnable_threads={runnable} "
                                            f"vk_calls={vk_calls} heap_live_mb={rt.heap_live / 1048576:.1f}"
                                            f"+{fh_live_mb:.1f}fh "
                                            f"input_events={rt.input_event_count} "
                                            f"frames={_fr} fps={_fps:.2f} "
                                            f"god={'ON' if rt.god.enabled else 'off'} thr=[{_thr_str}]")
                            # Game state-machine / transition flags (NOTES 19.33):
                            # w32 [0x42fec930] = main-loop state (0..0x12),
                            # byte[0x42fec89c] = pending-resume flag,
                            # byte[0x42fafb28] = per-frame branch flag (set in state 3),
                            # byte[0x42fec8d4] = state/transition flag,
                            # w32 [0x43001920] = transition trigger -> state 5 at 0x2ed7bc.
                            try:
                                st = rt.rd32(rt.base + 0x2fec930)
                                f89c = rt.rd(rt.base + 0x2fec89c, 1)[0]
                                fb28 = rt.rd(rt.base + 0x2fafb28, 1)[0]
                                f8d4 = rt.rd(rt.base + 0x2fec8d4, 1)[0]
                                p1920 = rt.rd32(rt.base + 0x3001920)
                                objcnt = rt.rd32(rt.base + 0x5de754)
                                objarr = rt.rd64(rt.base + 0x2fafb38)
                                f8cc = rt.rd32(rt.base + 0x2fec8cc)
                                f8d0 = rt.rd32(rt.base + 0x2fec8d0)
                                cur = rt.rd64(rt.base + 0x44bbe90)
                                cur_t = rt.rd32(cur + 0x10) if cur else -1
                                t940 = rt.rd32(rt.base + 0x44fb0b8)
                                t998 = rt.rd32(rt.base + 0x44bbea8)
                                f8b4 = rt.rd32(rt.base + 0x2fec8b4)
                                prog = rt.rd32(rt.base + 0x30560f0)
                                tgt = rt.rd32(rt.base + 0x5dec04)
                                e770 = rt.rd32(rt.base + 0x5de770)
                                log.log("STATE", f"st=0x{st:x}({st}) f89c={f89c} fb28={fb28} "
                                                 f"f8d4={f8d4} p1920=0x{p1920:x} f8cc={f8cc} f8d0={f8d0} "
                                                 f"objcnt={objcnt} objarr=0x{objarr:x} cur=0x{cur:x} "
                                                 f"cur_t={cur_t} t940={t940} t998={t998} f8b4={f8b4} "
                                                 f"prog={prog} tgt={tgt} e770={e770}")
                            except Exception as exc:  # noqa: BLE001
                                log.log("STATE", f"err: {exc!r}")
                            if rt._heap_trace and now >= rt._heap_trace_next:
                                rt._heap_trace_next = now + 30.0
                                try:
                                    top = sorted(((v, k) for k, v in rt.live_by_lr.items() if v > 0),
                                                 reverse=True)[:8]
                                    parts = []
                                    for v, k in top:
                                        if k == 0:
                                            ks = "rt"
                                        elif rt.base <= k < rt.base + 0x600000:
                                            ks = f"0x{k - rt.base:x}"
                                        else:
                                            ks = f"0x{k:x}"
                                        parts.append(f"{ks}={(v >> 20)}MB")
                                    log.log("HEAPTOP", f"live={sum(rt.live_by_lr.values()) >> 20}MB "
                                                       f"blocks={len(rt._blk_addrs)} top: " + ", ".join(parts))
                                except Exception as exc:  # noqa: BLE001
                                    log.log("HEAPTOP", f"err: {exc!r}")
                            if os.environ.get("PB_JOB_WATCH", "0").strip() not in ("", "0"):
                                try:
                                    q = 0x44287448  # VA
                                    pend = rt.rd32(q + 0x1098)
                                    act = rt.rd32(q + 0x109c)
                                    out = rt.rd32(q + 0x1094)
                                    head = rt.rd32(q + 0x1090)
                                    wr = rt.rd32(q + 0x108c)
                                    ready = rt.rd(0x4537a644, 1)[0]
                                    log.log("JOBWATCH", f"pend={pend} act={act} out={out} "
                                            f"head={head} wr={wr} ready5a644={ready}")
                                    run = [f"{th.name}@0x{th.pc:x}"
                                           for th in rt.threads.values() if th.state == "runnable"]
                                    log.log("JOBWATCH", "runnable: " + ", ".join(run[:24]))
                                except Exception as exc:  # noqa: BLE001
                                    log.log("JOBWATCH", f"err: {exc!r}")
                            if os.environ.get("PB_JAVA_TRACE", "0") not in ("", "0"):
                                if rt.java_method_counts:
                                    jmc = sorted(rt.java_method_counts.items(), key=lambda kv: -kv[1])
                                    jcs = getattr(rt, "java_method_callers", {})
                                    log.log("JAVATOP", "top: " + ", ".join(f"{k} x{v}" for k, v in jmc[:15]))
                                    top_loop = [(k, v) for k, v in jmc if v >= 20][:6]
                                    for k, v in top_loop:
                                        lrs = sorted(jcs.get(k, ()))[:6]
                                        lrs_s = ",".join(f"0x{x - rt.base:x}" if rt.base <= x < rt.base + 0x600000 else f"0x{x:x}" for x in lrs)
                                        retv = rt.java_method_rets.get(k, None)
                                        log.log("JAVACALLERS", f"{k} x{v} last_ret={retv} lr(RVA)=[{lrs_s}]")
                            if os.environ.get("PB_LOAD_PROBE2", "0") not in ("", "0"):
                                # Exact mirror of 0x4503d8 + 0x38ca2c:
                                # nitems = [0x4455df98], stages = byte[[0x4427cb68] + i],
                                # arr_n = [0x4427cb70], stage weight = byte & 3, 0xFF = skip.
                                try:
                                    ni = rt.rd32(rt.base + 0x455df98)
                                    sp_ = rt.rd64(rt.base + 0x427cb68)
                                    an = rt.rd32(rt.base + 0x427cb70)
                                    lim = min(ni, an) if 0 < an < 1_000_000 else ni
                                    if 0 < lim < 1_000_000 and sp_:
                                        raw = rt.rd(sp_, lim)
                                        hist = {}
                                        tot = 0
                                        act = 0
                                        for b in raw:
                                            if b == 0xFF:
                                                continue
                                            act += 1
                                            v = b & 3
                                            tot += v
                                            hist[v] = hist.get(v, 0) + 1
                                        pct = (tot * 100 // (3 * act)) if act else -1
                                        log.log("LOADPROBE2", f"pct={pct}% active={act}/{ni} "
                                                + "stages=" + ",".join(f"{k}:{v}"
                                                for k, v in sorted(hist.items())))
                                    else:
                                        log.log("LOADPROBE2", f"uninit nitems={ni} arr_n={an} sp=0x{sp_:x}")
                                except Exception as exc:  # noqa: BLE001
                                    log.log("LOADPROBE2", f"err: {exc!r}")
                            if os.environ.get("PB_LOAD_PROBE", "0") not in ("", "0"):
                                # Engine loading-progress state read straight from guest memory
                                # (offsets found by disassembling GAME_GetPercentComplete and the
                                # online-permission / cloud-save callbacks).
                                try:
                                    nitems = rt.rd32(rt.base + 0x455df98)
                                    st_ptr = rt.rd64(rt.base + 0x455e018)
                                    arr_ptr = rt.rd64(rt.base + 0x427cb68)
                                    arr_n = rt.rd32(rt.base + 0x427cb70)
                                    active = 0
                                    done_units = 0
                                    hist: dict[int, int] = {}
                                    if 0 < nitems < 1000000 and st_ptr and arr_ptr:
                                        lim = min(nitems, arr_n)
                                        raw = rt.rd(st_ptr, lim)
                                        st = rt.rd(arr_ptr, lim)
                                        for b, s in zip(raw, st):
                                            if b == 0xFF:
                                                continue
                                            active += 1
                                            done_units += s & 3
                                            hist[s & 3] = hist.get(s & 3, 0) + 1
                                    pct = (done_units * 100 // (3 * active)) if active else -1

                                    def _b(off: int) -> int:
                                        return rt.uc.mem_read(rt.base + off, 1)[0]
                                    wcnt = rt.rd32(rt.base + 0x45607c8)
                                    wptr = rt.rd64(rt.base + 0x45607c0)
                                    log.log("LOADPROBE",
                                            f"loadPct={pct}% active={active} (nitems={nitems} arr_n={arr_n}) "
                                            f"stages=" + ",".join(f"{k}:{v}" for k, v in sorted(hist.items()))
                                            + f" wcnt={wcnt} wptr=0x{wptr:x} ack9205a={_b(0x449205a)}"
                                            + f" onlinePerm={_b(0x5e6790)}"
                                            + f" flag5d650c={_b(0x5d650c)}"
                                            + f" cloudSaveBusy={_b(0x5f33c5)}"
                                            + f" gate5dcbf8={rt.rd32(rt.base + 0x5dcbf8)}"
                                            + f" mode44920d8={rt.rd32(rt.base + 0x44920d8)}"
                                            + f" f42f15fd8={_b(0x2f15fd8)}"
                                            + f" f42f1603c={rt.rd32(rt.base + 0x2f1603c)}"
                                            + (f" t1sp58={rt.rd32(rt.threads[1].sp + 0x58)}"
                                               f" t1sp24={rt.rd32(rt.threads[1].sp + 0x24)}"
                                               if 1 in rt.threads else ""))
                                except Exception as exc:  # noqa: BLE001
                                    log.log("LOADPROBE", f"probe error: {exc!r}")
                            # Compact thread map: name=R|B(kind)@pc, to see who is busy or waiting.
                            states = " ".join(
                                f"{th.name}={'R' if th.state == 'runnable' else 'B'}"
                                f"{'(' + th.wait_kind + ')' if th.state == 'blocked' and th.wait_kind else ''}"
                                f"@0x{th.pc:x}"
                                + (f"({rt._last_thunk.get(th.name)})" if rt._last_thunk.get(th.name) else "")
                                for th in sorted(rt.threads.values(), key=lambda x: x.tid))
                            log.log("HOLD", f"  threads: {states}")
                            if os.environ.get("PB_WAITGRAPH", "0").strip() not in ("", "0"):
                                rt._waitgraph_dump(log)
                        return True

                    try:
                        rt.pump(0.0, on_tick=_hold_tick)
                    except KeyboardInterrupt:
                        log.log("LIFECYCLE", "hold: interrupted (Ctrl+C)")
                    log.log("LIFECYCLE", f"hold: finished after {time.time() - start:.1f}s")
        if args.call == "GameActivity_onCreate":
            fn = base + lib.export["GameActivity_onCreate"][0]
            log.log("INIT", f"calling GameActivity_onCreate at 0x{fn:x} with zeroed fake android_app")
            app = rt.alloc(0x400)
            rt.call(fn, args=[app, 0, 0], timeout_s=args.timeout)
        called = sorted(rt.import_counts.items(), key=lambda kv: -kv[1])
        log.log("SUMMARY", f"import thunks called: {len(called)} distinct symbols, "
                           f"{sum(rt.import_counts.values())} calls")
        log.log("SUMMARY", "  top: " + ", ".join(f"{k} x{v}" for k, v in called[:25]))
        jni_sorted = sorted(rt.jni_counts.items(), key=lambda kv: -kv[1])
        log.log("SUMMARY", f"JNIEnv calls: {len(jni_sorted)} distinct, {sum(rt.jni_counts.values())} calls: "
                           + ", ".join(f"{k} x{v}" for k, v in jni_sorted[:20]))
        if rt.java_method_counts:
            jmc = sorted(rt.java_method_counts.items(), key=lambda kv: -kv[1])
            log.log("SUMMARY", f"Java methods called via JNI ({len(jmc)} distinct, "
                               f"{sum(rt.java_method_counts.values())} calls) top: "
                   + ", ".join(f"{k} x{v}" for k, v in jmc[:40]))
        log.log("SUMMARY", f"imports that fell through to the default neutral-0 path ({len(rt.unimpl)}): "
                           + ", ".join(sorted(rt.unimpl)[:80]))
        log.log("SUMMARY", f"heap: bump used {(rt.heap_ptr - HEAP_BASE) / 1048576:.1f} MB of "
                           f"{HEAP_SIZE / 1048576:.0f} MB, live {rt.heap_live / 1048576:.1f} MB, "
                           f"peak live {rt.heap_max_live / 1048576:.1f} MB, blocks {len(rt._blk_addrs)}, "
                           f"free blocks {len(rt._free_sorted)}, allocs {rt.heap_alloc_count}, frees {rt.heap_free_count}")
        if getattr(rt, "_fast_heap", False):
            try:
                fs = rt.uc.fastheap_stats()
                lo, hi = rt._fast_heap_range
                log.log("SUMMARY", f"C++ fast heap: window={(hi - lo) >> 20} MiB bump={fs[1] >> 20} MiB "
                                    f"committed={fs[2] >> 20} MiB live={fs[9] >> 20} MiB peak_live={fs[8] >> 20} MiB "
                                    f"malloc={fs[3]} free={fs[4]} realloc={fs[5]} "
                                    f"py_fallback={fs[6]} live_blocks={fs[7]} "
                                    f"py_overflow_to_fast={rt.py_heap_overflow_fast}")
            except Exception:  # noqa: BLE001
                pass
        if rt._job_cache_path:
            log.log("JOBCACHE", f"hits={rt._job_hits} misses={rt._job_misses} "
                                f"entries={len(rt._job_cache)}")
        return 0
    finally:
        if rt is not None:
            if rt._job_cache_path:
                rt._job_cache_flush()
            if rt.vk_bridge is not None:
                rt.vk_bridge.close()
        log.close()


if __name__ == "__main__":
    raise SystemExit(main())
