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
import ctypes
import math
import struct
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools" / "pylib"))

from unicorn import (  # noqa: E402
    Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_INVALID,
    UC_HOOK_INTR, UC_HOOK_INSN_INVALID, UC_PROT_ALL, UC_MEM_READ_UNMAPPED,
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
TLS_BASE = 0x2000_0000
TLS_SIZE = 0x10_0000             # 1 MB: thread pointer blocks (4 KB per thread, 4 KB errno)
FAKE_BASE = 0x3000_0000        # JVM / JNIEnv tables, tokens, data objects
FAKE_SIZE = 0x10_0000
IMAGE_BASE = 0x4000_0000
HEAP_BASE = 0x5000_0000
HEAP_SIZE = 0x1000_0000        # 256 MB
STACK_BASE = 0x6000_0000
STACK_SIZE = 0x800_0000        # 128 MB shared region, 2 MB per thread
THREAD_STACK = 0x20_0000
SENTINEL = 0x7000_0000
MASK64 = 0xFFFFFFFFFFFFFFFF

RET_A64 = struct.pack("<I", 0xD65F03C0)
NOP_A64 = struct.pack("<I", 0xD503201F)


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
    def __init__(self, path: Path | None):
        self.fh = open(path, "w", encoding="utf-8") if path else None
        self.seen: dict[str, int] = {}

    def log(self, cat: str, msg: str, limit_per_key: int = 0, key: str | None = None) -> None:
        if limit_per_key and key:
            c = self.seen.get(key, 0) + 1
            self.seen[key] = c
            if c > limit_per_key:
                return
            if c == limit_per_key:
                msg = f"{msg}  (further '{key}' lines suppressed)"
        line = f"[{cat}] {msg}"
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
        self.looper = 0
        self.wake_time: float | None = None
        self.looper_out: tuple[int, int, int] | None = None


class Runtime:
    def __init__(self, log: Logger, verbose: bool = True):
        self.log = log
        self.verbose = verbose
        self.trace = False
        self.trace_buf = []
        self.uc = uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        uc.mem_map(STUB_BASE, STUB_SIZE, UC_PROT_ALL)
        uc.mem_write(STUB_BASE, b"\x00" * 0x100)
        uc.mem_map(TLS_BASE, TLS_SIZE, UC_PROT_ALL)
        uc.mem_map(FAKE_BASE, FAKE_SIZE, UC_PROT_ALL)
        uc.mem_map(HEAP_BASE, HEAP_SIZE, UC_PROT_ALL)
        uc.mem_map(STACK_BASE, STACK_SIZE, UC_PROT_ALL)
        uc.mem_map(SENTINEL, 0x1000, UC_PROT_ALL)
        uc.mem_write(SENTINEL, NOP_A64)
        self.heap_ptr = HEAP_BASE + 0x1000
        self.alloc_sizes: dict[int, int] = {}
        self.fake_ptr = FAKE_BASE + 0x2000
        self.data_imports: dict[str, int] = {}
        self.thunks: list[tuple[str, str]] = []  # (kind, name)
        self.thunk_index: dict[tuple[str, str], int] = {}
        self.dlsym_cache: dict[str, int] = {}
        self.files: dict[int, dict] = {}
        self.file_objs: dict[int, dict] = {}
        self.next_fd = 10
        self.jstrings: dict[int, str] = {}
        self.next_token = 0x1000
        self.jni_counts: dict[str, int] = {}
        self.jni_method_info: dict[int, tuple[str, str, str]] = {}
        self.import_counts: dict[str, int] = {}
        self.unimpl: set[str] = set()
        self.class_tokens: dict[str, int] = {}
        self.vk_bridge = None  # opt-in runtime/vk_bridge.py (--enable-vk-bridge)
        self.java_natives: dict[int, dict[str, tuple[str, int]]] = {}
        # cooperative scheduler state
        self.threads: dict[int, Thread] = {}
        self.cur: Thread | None = None
        self.next_tid = 1
        self.last_tid = None
        self.yielded = False
        self.mutex_owner: dict[int, int] = {}
        self.mutex_waiters: dict[int, list[Thread]] = {}
        self.cond_waiters: dict[int, list[Thread]] = {}
        self.join_waiters: dict[int, list[Thread]] = {}
        self.once_waiters: dict[int, list[Thread]] = {}
        self.sem_state: dict[int, int] = {}
        self.sem_waiters: dict[int, list[Thread]] = {}
        self.loopers: dict[int, dict] = {}
        self._looper_log_count = 0
        self.lib = Elf(ROOT / "extracted" / "arm64" / "lib" / "arm64-v8a" / "libpayback3.so")
        self.base = IMAGE_BASE
        self.assets_root = ROOT / "extracted" / "assets"
        self.files_dir = ROOT / ".runtime-data" / "files"
        self.load_elf(self.lib)
        self.setup_jni()
        uc.hook_add(UC_HOOK_CODE, self._hook_thunk, begin=STUB_BASE, end=STUB_BASE + STUB_SIZE - 1)
        uc.hook_add(UC_HOOK_MEM_INVALID, self._hook_mem_invalid)
        uc.hook_add(UC_HOOK_INTR, self._hook_intr)
        uc.hook_add(UC_HOOK_INSN_INVALID, self._hook_insn_invalid)
        self.setup_regs()
        self.stopped = False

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

    def _hook_thunk(self, uc, address, size, user_data):
        idx = (address - STUB_BASE) // 16
        if idx >= len(self.thunks):
            return
        kind, name = self.thunks[idx]
        try:
            if kind == "jni":
                self._h_jni(name)
            elif kind == "jvm":
                self._h_jvm(name)
            else:
                self.import_counts[name] = self.import_counts.get(name, 0) + 1
                self._h_import(name)
        except StopExecution:
            self.stopped = True
            uc.emu_stop()
        except Exception as exc:  # noqa: BLE001
            self.log.log("ERROR", f"handler for {kind}:{name} raised {exc!r}")
            raise

    # -------------------------------------------------------------- memory
    def rd(self, addr: int, n: int) -> bytes:
        if n <= 0 or addr == 0:
            return b""
        return bytes(self.uc.mem_read(addr, n))

    def wr(self, addr: int, data: bytes) -> None:
        if data:
            self.uc.mem_write(addr, data)

    def wr64(self, addr: int, val: int) -> None:
        self.uc.mem_write(addr, struct.pack("<Q", val & 0xFFFFFFFFFFFFFFFF))

    def wr32(self, addr: int, val: int) -> None:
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

    def alloc(self, size: int, align: int = 16) -> int:
        size = max(size, 1)
        self.heap_ptr = (self.heap_ptr + align - 1) & ~(align - 1)
        if self.heap_ptr + size > HEAP_BASE + HEAP_SIZE:
            raise StopExecution("heap exhausted")
        addr = self.heap_ptr
        self.heap_ptr += size + 8
        self.alloc_sizes[addr] = size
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
        regs = []
        for i in range(8):
            regs.append(f"x{i}=0x{uc.reg_read(UC_X[i]):x}")
        self.log.log("REGS", " ".join(regs))
        self.log.log("REGS", f"sp=0x{uc.reg_read(UC_ARM64_REG_SP):x} fp=0x{uc.reg_read(UC_ARM64_REG_FP):x} "
                             f"lr=0x{uc.reg_read(UC_ARM64_REG_LR):x} pc=0x{uc.reg_read(UC_ARM64_REG_PC):x}")

    # --------------------------------------------------------------- setup
    def setup_regs(self) -> None:
        main = Thread(tid=0, handle=0x2000, tls=TLS_BASE + 0x1000)
        main.sp = STACK_BASE + STACK_SIZE - 0x1000
        main.regs[30] = SENTINEL
        main.exit_sentinel = SENTINEL
        main.state = "runnable"
        self.threads[0] = main
        self.cur = main
        self.restore_context(main)

    # ------------------------------------------------- cooperative scheduler
    def save_context(self, t: Thread, pc: int | None = None) -> None:
        uc = self.uc
        for i in range(29):
            t.regs[i] = uc.reg_read(UC_ARM64_REG_X0 + i)
        t.regs[29] = uc.reg_read(UC_ARM64_REG_FP)
        t.regs[30] = uc.reg_read(UC_ARM64_REG_LR)
        t.sp = uc.reg_read(UC_ARM64_REG_SP)
        t.pc = uc.reg_read(UC_ARM64_REG_PC) if pc is None else pc
        t.nzcv = uc.reg_read(UC_ARM64_REG_NZCV)
        t.q = [uc.reg_read(UC_ARM64_REG_Q0 + i) for i in range(32)]

    def restore_context(self, t: Thread) -> None:
        uc = self.uc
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

    def thread_by_handle(self, handle: int) -> Thread | None:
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

    def _make_runnable(self, t: Thread, ret: int = 0) -> None:
        t.wake_time = None
        if t.wait_mutex is not None:
            # A cond-wait (or mutex wait) only completes once the mutex is owned again.
            m = t.wait_mutex
            t.wait_mutex = None
            if self.mutex_owner.get(m) in (None, t.handle):
                self.mutex_owner[m] = t.handle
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
            return
        t.regs[0] = ret & MASK64
        t.wait_kind = None
        t.wait_obj = None
        t.state = "runnable"

    def new_thread(self, pc: int, arg: int = 0, on_exit=None, name: str | None = None) -> Thread:
        tid = self.next_tid
        self.next_tid += 1
        tls = TLS_BASE + 0x1000 + tid * 0x4000
        t = Thread(tid=tid, handle=0x2000 + tid, tls=tls)
        t.pc = pc
        t.regs[0] = arg & MASK64
        t.regs[30] = t.exit_sentinel
        t.sp = (STACK_BASE + STACK_SIZE - 0x1000 - tid * THREAD_STACK) & ~0xF
        t.on_exit = on_exit
        t.state = "runnable"
        if name:
            t.name = name
        self.threads[tid] = t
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

    def _pick_thread(self) -> Thread | None:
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
                self.mutex_owner[m] = w.handle
                w.wait_kind = None
                w.wait_obj = None
                w.regs[0] = w.pending_ret & MASK64
                w.state = "runnable"
                return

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

    def make_main_context(self, addr: int, args: list[int]) -> None:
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
        self.cur = main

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
            self.next_token += 8
            tok = self.next_token
            self.jni_method_info[tok] = (nm, sig, name)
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
                    details = f"cond='{self.rd_cstr(x(0))}', file='{self.rd_cstr(x(1))}', line={x(2)}"
                elif n == "android_set_abort_message":
                    details = f"msg='{self.rd_cstr(x(0)).decode('utf-8', 'replace')}'"
                elif n in ("_exit", "exit"):
                    details = f"code={x(0)}"
            except Exception:  # noqa: BLE001
                pass
            self.log.log("STOP", f"{n} called ({details}) from {self.describe(x(30))}")
            raise StopExecution(n)

        # ---- memory --------------------------------------------------
        if n == "malloc":
            self.set_x0(self.alloc(x(0)))
            return
        if n == "calloc":
            total = x(0) * x(1)
            addr = self.alloc(total)
            self.wr(addr, b"\x00" * total)
            self.set_x0(addr)
            return
        if n == "realloc":
            old, size = x(0), x(1)
            if old == 0:
                self.set_x0(self.alloc(size))
                return
            new = self.alloc(size)
            oldsz = self.alloc_sizes.get(old, 0)
            if oldsz:
                self.wr(new, self.rd(old, min(oldsz, size)))
            self.set_x0(new)
            return
        if n == "free":
            return
        if n == "malloc_usable_size":
            self.set_x0(self.alloc_sizes.get(x(0), 0))
            return
        if n in ("memalign", "aligned_alloc"):
            al = x(0) if n == "memalign" else x(1)
            sz = x(1) if n == "memalign" else x(0)
            self.set_x0(self.alloc(sz, max(al, 16)))
            return
        if n == "posix_memalign":
            pp, al, sz = x(0), x(1), x(2)
            self.wr64(pp, self.alloc(sz, max(al, 16)))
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
        if n in ("qsort", "bsearch"):
            self.log.log("LIBC", f"{n}(base=0x{x(0):x}, n={x(1)}, size={x(2)}) -> unhandled (returning unchanged/NULL)")
            self.set_x0(0)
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
                owner = self.mutex_owner.get(m)
                if owner is not None and owner != self.cur.handle:
                    self.mutex_waiters.setdefault(m, []).append(self.cur)
                    self.cur.pending_ret = 0
                    self.block_current("mutex", m)
                    return
                self.mutex_owner[m] = self.cur.handle
            self.set_x0(0)
            return
        if n == "pthread_mutex_trylock":
            m = x(0)
            if m:
                owner = self.mutex_owner.get(m)
                if owner is not None and owner != self.cur.handle:
                    self.set_x0(16)  # EBUSY
                    return
                self.mutex_owner[m] = self.cur.handle
            self.set_x0(0)
            return
        if n == "pthread_mutex_unlock":
            m = x(0)
            if m and self.mutex_owner.get(m) == self.cur.handle:
                self.mutex_owner.pop(m, None)
                self._mutex_handoff(m)
            self.set_x0(0)
            return
        if n == "pthread_mutex_init":
            m = x(0)
            if m:
                self.mutex_owner.pop(m, None)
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
                 "pthread_barrier_init", "pthread_barrier_destroy"):
            self.set_x0(0)
            return
        if n in ("pthread_cond_wait", "pthread_cond_timedwait", "pthread_cond_timedwait_monotonic_np"):
            cv, m = x(0), x(1)
            if m and self.mutex_owner.get(m) == self.cur.handle:
                self.mutex_owner.pop(m, None)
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
        if n in ("pthread_rwlock_rdlock", "pthread_rwlock_wrlock", "pthread_rwlock_unlock",
                 "pthread_rwlock_tryrdlock", "pthread_rwlock_trywrlock", "pthread_spin_lock",
                 "pthread_spin_unlock", "pthread_barrier_wait"):
            self.set_x0(0)
            return
        if n == "pthread_detach":
            t = self.thread_by_handle(x(0))
            if t is not None:
                t.join_retval_ptr = 0
            self.set_x0(0)
            return
        if n == "pthread_join":
            target = self.thread_by_handle(x(0))
            if target is None or target.state == "done":
                if target is not None and x(1):
                    try:
                        self.wr64(x(1), target.retval)
                    except UcError:
                        pass
                self.set_x0(0)
                return
            target.join_retval_ptr = x(1)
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
            t = self.new_thread(start, arg)
            if x(0):
                self.wr64(x(0), t.handle)
            self.log.log("PTHREAD", f"pthread_create(thread_out=0x{x(0):x}, start=0x{start:x} {self.describe(start)}, "
                                    f"arg=0x{arg:x}) -> handle=0x{t.handle:x} ({t.name}, runnable)", 50, key=n)
            self.set_x0(0)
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
        if n in ("munmap", "mprotect", "madvise", "msync"):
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
        if n in ("arc4random", "rand", "random"):
            self.set_x0(0x12345678)
            return
        if n in ("arc4random_buf",):
            import os as _os
            self.wr(x(0), _os.urandom(x(1)))
            return
        if n in ("arc4random_uniform",):
            self.set_x0(0 if x(0) == 0 else 1)
            return

        # ---- math ----------------------------------------------------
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
                    val = float(round(a0))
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
            handle = self.alloc(48)
            fd = {"name": fn, "data": data, "pos": 0}
            self.files[handle] = fd
            self.log.log("ASSET", f"AAssetManager_open('{fn}', mode={x(2)}) -> 0x{handle:x} "
                                  f"({'FOUND ' + str(len(fd['data'])) + ' bytes' if data is not None else 'NOT FOUND'})")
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
            # Report the feature as unsupported (SL_RESULT_CONTENT_UNSUPPORTED=9) so the
            # engine skips audio setup instead of calling through a NULL SLObjectItf.
            self.log.log("SLES", "slCreateEngine(...) -> SL_RESULT_CONTENT_UNSUPPORTED (no OpenSLES implementation)", 10, key=n)
            self.set_x0(9)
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
            data = self._fh_read(ent, size * nmemb)
            if data:
                self.wr(ptr, data)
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
            self.files.pop(fd, None)
            self.set_x0(0)
            return
        if n == "write":
            fd, buf, cnt = x(0), x(1), x(2)
            ent = self.files.get(fd)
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
        if n in ("open", "open64", "openat"):
            if n == "openat":
                at, path_arg = x(0), x(1)
            else:
                path_arg = x(0)
            path = self.rd_cstr(path_arg).decode("utf-8", "replace")
            self.log.log("SYS", f"{n}('{path}', flags=0x{x(2 if n == 'openat' else 1):x}) -> -1 (ENOENT stub)", 20, key=n)
            self.set_x0(-1)
            return
        if n == "close":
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

    # ------------------------------------------------------------ call
    def java_call(self, cls_name: str, method: str, *args: int,
                  obj: int = 0x1002, timeout_s: float = 20.0, yield_after: bool = False) -> int:
        """Emulate the Java side invoking a native method registered via RegisterNatives."""
        cls_tok = self.class_tokens.get(cls_name)
        entry = self.java_natives.get(cls_tok, {}).get(method) if cls_tok is not None else None
        if entry is None:
            self.log.log("JAVA", f"no registered native {cls_name}.{method}; skipping")
            return 0
        sig, fn = entry
        self.log.log("JAVA", f"Java calls native {cls_name}.{method}{sig} -> 0x{fn:x}")
        return self.call(fn, args=[self.env_addr, obj, *args], timeout_s=timeout_s)

    def call(self, addr: int, argc: int = 0, args: list[int] | None = None, timeout_s: float = 20.0) -> int:
        uc = self.uc
        args = args or []
        self.make_main_context(addr, args)
        self.stopped = False
        self.yielded = False
        t0 = time.time()
        deadline = t0 + timeout_s
        main = self.threads[0]
        main_done = False
        stop_reason = "unknown"
        while True:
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
    args = ap.parse_args()

    log_path = ROOT / "analysis" / "native_runtime.log"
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
        lib = rt.lib
        base = rt.base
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
            if handle and not rt.stopped and not args.no_lifecycle:
                ga = "com/google/androidgamesdk/GameActivity"
                surface = 0x100A
                steps = [
                    ("setInputConnectionNative", handle, 0),
                    ("onStartNative", handle),
                    ("onResumeNative", handle),
                    ("onSurfaceCreatedNative", handle, surface),
                    ("onSurfaceChangedNative", handle, surface, 1, 2400, 1080),
                    ("onWindowFocusChangedNative", handle, 1),
                    ("onWindowInsetsChangedNative", handle),
                ]
                for m, *a in steps:
                    log.log("LIFECYCLE", f"Java -> {m}{tuple(hex(v) for v in a)}")
                    rt.java_call(ga, m, *a, timeout_s=args.timeout)
                    if rt.stopped:
                        log.log("LIFECYCLE", f"stopped during {m}")
                        break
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
        log.log("SUMMARY", f"imports that fell through to the default neutral-0 path ({len(rt.unimpl)}): "
                           + ", ".join(sorted(rt.unimpl)[:80]))
        return 0
    finally:
        if rt is not None and rt.vk_bridge is not None:
            rt.vk_bridge.close()
        log.close()


if __name__ == "__main__":
    raise SystemExit(main())
