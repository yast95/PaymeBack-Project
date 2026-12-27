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
import hashlib
import heapq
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
YIELD_COUNTER_ADDR = NATIVE_BASE + 0x4000  # shared 32-bit cooperative yield counter
SPECIFIC_BASE = NATIVE_BASE + NATIVE_SIZE   # per-thread pthread_getspecific tables
SPECIFIC_STRIDE = 0x1_0000                  # 64 KiB per thread (8192 x 8 slots)
SPECIFIC_SIZE = SPECIFIC_STRIDE * 256       # up to 256 guest threads
TLS_SPECIFIC_PTR_OFF = 0x3F00               # pointer to this thread's table inside its TLS block
TLS_BASE = 0x2000_0000
TLS_SIZE = 0x40_0000             # 4 MB: thread pointer blocks (16 KB per thread, up to 255 threads)
FAKE_BASE = 0x3000_0000        # JVM / JNIEnv tables, tokens, data objects
FAKE_SIZE = 0x10_0000
IMAGE_BASE = 0x4000_0000
HEAP_BASE = 0x5000_0000
HEAP_SIZE = 0x8000_0000        # 2 GB guest heap (lazily committed; engine requests 150 MB blocks)
STACK_BASE = 0xD000_0000
STACK_SIZE = 0x2000_0000        # 512 MB shared region, 2 MB per thread (up to 255 threads)
THREAD_STACK = 0x20_0000
SENTINEL = 0xF000_0000
MASK64 = 0xFFFFFFFFFFFFFFFF

RET_A64 = struct.pack("<I", 0xD65F03C0)


def _specific_slot(t: Thread, key: int) -> int | None:
    """Per-thread guest-memory slot for a pthread_key_create key, or None."""
    k = key & 0xFFFF
    if k & 7:
        return None
    return SPECIFIC_BASE + t.tid * SPECIFIC_STRIDE + (k >> 3) * 8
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


class Profiler:
    """Opt-in low-overhead profiler for the cooperative scheduler.

    No per-instruction UC_HOOK_CODE: that would slow Unicorn's TCG by an order
    of magnitude. Instead PC samples come from thread-slice boundaries and
    import thunk calls (caller LR). Optional periodic emu_start timeouts
    (--profile-preempt / PB_PROF_PREEMPT=1) are diagnostic-only and off by
    default: on this Unicorn build, finite emu_start timeouts alter guest state
    (observed aborting Vulkan init with a NULL vkCreateInstance).

    Three disjoint CPU/wall categories are reported:
      * exec_s: emulation time in productive slices, per guest thread;
      * spin_s: emulation time in short-slice yield loops that resume at the
        same PC (spin-wait loops), tracked separately by PC;
      * wait_s: wall time threads spend in `blocked` state, by wait_kind
        (summed over threads, so it can exceed wall time on multi-thread runs).
    Profiler instrumentation itself is timed with perf_counter() and reported.
    """

    WORLD_MARKER_OFF = 0x44920A4
    WORLD_MARKER_VAL = 0x3F7FBE77

    def __init__(self, threads: dict[int, Thread], directory: Path,
                 sample_us: int = 50000, preempt: bool = True):
        self.threads = threads
        self.directory = directory
        self.directory.mkdir(parents=True, exist_ok=True)
        self.sample_us = max(1000, sample_us)
        self.preempt = preempt
        self.overhead_s = 0.0
        self.overhead_calls = 0
        self.desc_cache: dict[int, str] = {}
        now = time.perf_counter()
        self._last_check = now
        self._phase_overhead = 0.0
        self.reset_phase("loading", now)

    def begin(self) -> float:
        return time.perf_counter()

    def end(self, t0: float) -> None:
        self.overhead_s += time.perf_counter() - t0
        self.overhead_calls += 1

    def desc(self, rt, pc: int) -> str:
        d = self.desc_cache.get(pc)
        if d is None:
            d = rt.describe(pc)
            self.desc_cache[pc] = d
        return d

    def reset_phase(self, phase: str, now: float | None = None) -> None:
        now = time.perf_counter() if now is None else now
        self.phase = phase
        self.start = now
        self.wall_s = 0.0
        self.guest_s = 0.0
        self.host_s = 0.0
        self.exec_s: dict[str, float] = {}
        self.exec_slices: dict[str, int] = {}
        self.spin_s: dict[str, float] = {}
        self.spin_pc_s: dict[int, float] = {}
        self.spin_pc_count: dict[int, int] = {}
        self.wait_s: dict[str, float] = {}
        self.wait_ticks: dict[str, int] = {}
        self.pc_samples: dict[int, int] = {}
        self.spin_samples: dict[int, int] = {}
        self.thunk_counts: dict[str, int] = {}
        self.slices = 0
        self.spin_slices = 0
        self.preempts = 0
        self.samples = 0
        self.presents_start = 0
        self.presents_end = 0
        self.cur_slice_samples: list[int] | None = None
        self._slice_start_pc = 0
        self._slice_t0 = now
        self._last_slice_start_pc: dict[str, int] = {}
        self._phase_overhead = self.overhead_s

    def tick(self, dt: float, slice_dt: float) -> None:
        """Attribute one scheduler interval to blocked waits and host time."""
        self.wall_s += dt
        self.guest_s += slice_dt
        self.host_s += max(0.0, dt - slice_dt)
        for th in self.threads.values():
            if th.state == "blocked":
                k = th.wait_kind or "unknown"
                self.wait_s[k] = self.wait_s.get(k, 0.0) + dt
                self.wait_ticks[k] = self.wait_ticks.get(k, 0) + 1

    def on_slice_start(self, start_pc: int) -> None:
        self.cur_slice_samples = [start_pc]
        self._slice_start_pc = start_pc
        self._slice_t0 = time.perf_counter()

    def on_sample(self, pc: int) -> None:
        if self.cur_slice_samples is not None:
            self.cur_slice_samples.append(pc)

    def on_slice_end(self, t: Thread, pc: int, yielded: bool, blocked: bool) -> float:
        dt = time.perf_counter() - self._slice_t0
        self.slices += 1
        if self.cur_slice_samples is None:
            self.cur_slice_samples = [pc]
        else:
            self.cur_slice_samples.append(pc)
        name = t.name
        prev_start = self._last_slice_start_pc.get(name)
        # A short slice that yielded without blocking and resumes at the same PC
        # is a cooperative spin-wait loop (sb/yield/nanosleep polling).
        spin = (yielded and not blocked and dt < 0.05 and
                prev_start is not None and abs(t.pc - prev_start) <= 16)
        self._last_slice_start_pc[name] = self._slice_start_pc
        samples = self.cur_slice_samples
        self.cur_slice_samples = None
        self.samples += len(samples)
        if spin:
            self.spin_slices += 1
            self.spin_s[name] = self.spin_s.get(name, 0.0) + dt
            self.spin_pc_s[pc] = self.spin_pc_s.get(pc, 0.0) + dt
            self.spin_pc_count[pc] = self.spin_pc_count.get(pc, 0) + 1
            for s in samples:
                self.spin_samples[s] = self.spin_samples.get(s, 0) + 1
        else:
            self.exec_s[name] = self.exec_s.get(name, 0.0) + dt
            self.exec_slices[name] = self.exec_slices.get(name, 0) + 1
            for s in samples:
                self.pc_samples[s] = self.pc_samples.get(s, 0) + 1
        return dt

    def _presents(self, rt) -> int:
        vb = getattr(rt, "vk_bridge", None)
        if vb is None:
            return 0
        return vb.call_names.get("vkQueuePresentKHR", 0)

    def maybe_switch_phase(self, rt, log, now: float) -> bool:
        if self.phase != "loading" or now - self._last_check < 1.0:
            return False
        self._last_check = now
        try:
            marker = rt.rd32(rt.base + self.WORLD_MARKER_OFF)
        except Exception:  # noqa: BLE001
            return False
        if marker != self.WORLD_MARKER_VAL:
            return False
        self.write_report(rt, log, "loading", completed=True)
        self.reset_phase("render", now)
        self.presents_start = self._presents(rt)
        log.log("PROF", "world completion marker reached -> switched to render phase")
        return True

    def write_report(self, rt, log, phase: str, completed: bool = True,
                     reason: str = "") -> None:
        now = time.perf_counter()
        self.wall_s = max(self.wall_s, now - self.start)
        self.guest_s = sum(self.exec_s.values()) + sum(self.spin_s.values())
        self.host_s = max(0.0, self.wall_s - self.guest_s)
        self.presents_end = self._presents(rt)
        presents = max(0, self.presents_end - self.presents_start)
        fps = presents / self.wall_s if self.wall_s > 0 else 0.0
        ov = max(0.0, self.overhead_s - self._phase_overhead)
        ov_pct = 100.0 * ov / self.wall_s if self.wall_s > 0 else 0.0

        def top_funcs(pc_map: dict[int, int], n: int = 18) -> list[tuple[str, int]]:
            agg: dict[str, int] = {}
            for pc, cnt in pc_map.items():
                nm = self.desc(rt, pc)
                agg[nm] = agg.get(nm, 0) + cnt
            return sorted(agg.items(), key=lambda kv: -kv[1])[:n]

        lines = [
            f"=== PROFILE REPORT: {phase} "
            f"({'completed' if completed else 'incomplete'}"
            + (f', {reason}' if reason else '') + ") ===",
            f"wall_s={self.wall_s:.2f} guest_s={self.guest_s:.2f} "
            f"host_s={self.host_s:.2f} (scheduler+shims+idle sleep)",
            f"FPS={fps:.3f} (vkQueuePresentKHR delta={presents} over {self.wall_s:.2f}s)",
            f"profiler_overhead_s={ov:.3f} ({ov_pct:.3f}% of wall, {self.overhead_calls} instrumentation calls) "
            f"sample_us={self.sample_us} preempt={int(self.preempt)}",
            f"slices={self.slices} preempt_samples={self.preempts} "
            f"pc_samples={self.samples} (productive={self.samples - sum(self.spin_samples.values())}, "
            f"spin={sum(self.spin_samples.values())})",
            "",
            "BLOCKED WAITS (wall time summed over threads, by wait_kind):",
        ]
        for k, v in sorted(self.wait_s.items(), key=lambda kv: -kv[1]):
            lines.append(f"  {k:14s} {v:9.2f}s  ({self.wait_ticks.get(k, 0)} scheduler ticks)")
        if not self.wait_s:
            lines.append("  (none)")
        lines += ["", "SPIN-WAIT LOOPS (emulation CPU time in short-slice yield loops):",
                  f"  total={sum(self.spin_s.values()):.2f}s  spin_slices={self.spin_slices}  "
                  f"by_thread=" + ", ".join(f"{k}:{v:.2f}s" for k, v in
                                            sorted(self.spin_s.items(), key=lambda kv: -kv[1])[:12])]
        for pc, v in sorted(self.spin_pc_s.items(), key=lambda kv: -kv[1])[:12]:
            lines.append(f"  0x{pc:x} {self.desc(rt, pc):48s} {v:8.2f}s  "
                         f"{self.spin_pc_count.get(pc, 0)} slices "
                         f"{self.spin_samples.get(pc, 0)} samples")
        lines += ["", "GUEST THREADS BY EMULATION TIME (exec = productive, spin = spin-wait loops):"]
        totals = {k: self.exec_s.get(k, 0.0) + self.spin_s.get(k, 0.0)
                  for k in set(self.exec_s) | set(self.spin_s)}
        for nm, v in sorted(totals.items(), key=lambda kv: -kv[1])[:30]:
            lines.append(f"  {nm:10s} {v:9.2f}s  exec={self.exec_s.get(nm, 0.0):8.2f}s "
                         f"spin={self.spin_s.get(nm, 0.0):8.2f}s "
                         f"slices={self.exec_slices.get(nm, 0):7d}")
        if not totals:
            lines.append("  (none)")
        lines += ["", "TOP FUNCTIONS BY PRODUCTIVE PC SAMPLES:"]
        for nm, v in top_funcs(self.pc_samples):
            lines.append(f"  {v:8d}  {nm}")
        lines += ["", "TOP IMPORT THUNKS BY CALLS:"]
        for nm, v in sorted(self.thunk_counts.items(), key=lambda kv: -kv[1])[:20]:
            lines.append(f"  {v:8d}  {nm}")
        lines.append("")

        text = "\n".join(lines)
        path = self.directory / f"prof_{phase}.txt"
        path.write_text(text, encoding="utf-8")
        for line in lines:
            log.log("PROF", line)
        log.log("PROF", f"report written to {path}")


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
        # Reusable helper threads (qsort comparator) keep their context live in
        # Unicorn between slices; only x0/x1/sp/lr are rewritten per call.
        self.live_ctx = False


class Runtime:
    def __init__(self, log: Logger, verbose: bool = True, load_lib: bool = True):
        self.log = log
        self.verbose = verbose
        self.trace = False
        self.trace_buf = []
        self.uc = uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        self._watch_lo = self._watch_hi = 0
        self._watch_count = 0
        self._table_watch_hook = None
        self._table_watch_count = 0
        self._yield_enabled = False
        self._yield_tick = 0
        uc.mem_map(STUB_BASE, STUB_SIZE, UC_PROT_ALL)
        uc.mem_write(STUB_BASE, b"\x00" * 0x100)
        uc.mem_map(TLS_BASE, TLS_SIZE, UC_PROT_ALL)
        uc.mem_map(FAKE_BASE, FAKE_SIZE, UC_PROT_ALL)
        uc.mem_map(HEAP_BASE, HEAP_SIZE, UC_PROT_ALL)
        uc.mem_map(STACK_BASE, STACK_SIZE, UC_PROT_ALL)
        uc.mem_map(SENTINEL, 0x1000, UC_PROT_ALL)
        uc.mem_write(SENTINEL, NOP_A64)
        # Native aarch64 stubs for the hottest imported libc/libm functions
        # (expf, memcpy, memset, ...). They live outside the hooked thunk page,
        # so calls run directly in Unicorn's TCG engine with no Python hook.
        uc.mem_map(NATIVE_BASE, NATIVE_SIZE, UC_PROT_ALL)
        uc.mem_map(SPECIFIC_BASE, SPECIFIC_SIZE, UC_PROT_ALL)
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
                         "pthread_getspecific")
        sel = os.environ.get("PB_NATIVE_STUBS", "").strip()
        no = os.environ.get("PB_NO_NATIVE_STUBS", "").strip()
        if no == "1" or sel in ("none", "0"):
            enabled: set[str] = set()
        else:
            blob, offs, slots, yields = _build_arm64_stubs(
                YIELD_COUNTER_ADDR, specific_addr=SPECIFIC_BASE,
                tls_specific_ptr_off=TLS_SPECIFIC_PTR_OFF)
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
        # Opt-in scheduler profiler (--profile / PB_PROFILE=1). Off by default:
        # zero instrumentation cost in normal runs.
        self._pin_thread: Thread | None = None
        self.prof: Profiler | None = None
        if os.environ.get("PB_PROFILE", "").strip() not in ("", "0"):
            pdir = Path(os.environ.get("PB_PROFILE_DIR", "").strip()
                        or (ROOT / ".runtime-data" / "profile"))
            p_us = int(os.environ.get("PB_PROF_SAMPLE_US", "50000") or "50000")
            preempt = os.environ.get("PB_PROF_PREEMPT", "0").strip() not in ("", "0")
            self.prof = Profiler(self.threads, pdir, sample_us=p_us, preempt=preempt)
            self.log.log("PROF", f"enabled: dir={pdir} sample_us={p_us} preempt={int(preempt)} "
                                 f"(slice-boundary + thunk-caller sampling; preempt=1 is "
                                 f"diagnostic-only: Unicorn emu_start timeout alters guest state)")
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
        self.setup_jni()
        uc.hook_add(UC_HOOK_CODE, self._hook_thunk, begin=STUB_BASE, end=STUB_BASE + STUB_SIZE - 1)
        uc.hook_add(UC_HOOK_MEM_INVALID, self._hook_mem_invalid)
        uc.hook_add(UC_HOOK_INTR, self._hook_intr)
        uc.hook_add(UC_HOOK_INSN_INVALID, self._hook_insn_invalid)
        watch = os.environ.get("PB_WATCH_ADDR")
        self._watch_lo = self._watch_hi = 0
        if watch:
            wa = int(watch, 16)
            wl = int(os.environ.get("PB_WATCH_LEN", "8"), 0)
            self._watch_count = 0
            self._watch_lo, self._watch_hi = wa, wa + wl
            # Widen the hook window: Unicorn reports the start address of wide
            # (16-byte stp) accesses, so watch a margin around the target bytes.
            uc.hook_add(UC_HOOK_MEM_WRITE, self._hook_watch, begin=max(wa - 0x40, 0), end=wa + wl + 0x40)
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
        # Optional diagnostic checkpoint just before a known crash site.
        # PB_CHECKPOINT_DIR=.runtime-data/checkpoint PB_CHECKPOINT_PC=0x4ce05c
        # PB_CHECKPOINT_THREAD=t18 PB_CHECKPOINT_X4_NULL=1
        cp_dir = os.environ.get("PB_CHECKPOINT_DIR", "").strip()
        self._checkpoint_dir = Path(cp_dir) if cp_dir else None
        self._checkpoint_pc = int(os.environ.get("PB_CHECKPOINT_PC", "0") or "0", 0)
        self._checkpoint_thread = os.environ.get("PB_CHECKPOINT_THREAD", "").strip()
        self._checkpoint_x4_null = os.environ.get("PB_CHECKPOINT_X4_NULL", "0").strip() in ("1", "true")
        self._checkpoint_done = False
        self._checkpoint_replay_dir = None
        self._checkpoint_replay_repeats = int(
            os.environ.get("PB_CHECKPOINT_REPLAY", "0") or "0")
        if self._checkpoint_dir and self._checkpoint_pc:
            cpa = self.base + self._checkpoint_pc
            uc.hook_add(UC_HOOK_CODE, self._hook_checkpoint, begin=cpa, end=cpa)
        # PB_TRACE_X4=1: log all three call sites of 0x4ce05c plus its entry
        # (0x4cdf08 reads [0x537a760]; 0x4fd430 selects [0x537a000]/[0x537a0d8];
        # 0x4f04ec is the third caller).
        if os.environ.get("PB_TRACE_X4", "").strip() == "1":
            for ta in (0x4cdf08, 0x4f04ec, 0x4fd430, 0x4ce05c):
                pa = self.base + ta
                self._probe_counts[pa] = 0
                uc.hook_add(UC_HOOK_CODE, self._hook_x4_trace, user_data=pa, begin=pa, end=pa)
        probes = os.environ.get("PB_PROBES", "").strip()
        # PB_WORLD_WATCH=1: trace every guest write to the world-thread handoff
        # byte 0x449205a (and adjacent sync words) with guest backtrace.
        self._world_watch = os.environ.get("PB_WORLD_WATCH", "").strip() == "1"
        if self._world_watch:
            uc.hook_add(UC_HOOK_MEM_WRITE, self._hook_world_sync_write,
                        begin=self.base + 0x4492058, end=self.base + 0x449205b)
        # Opt-in dynamic watch for the NULL table pointers seen in the
        # post-signature streaming crash (0x537a760 / 0x537a838).
        # PB_WATCH_TABLE=1 installs immediately (slows startup ~1.8x because
        # any mem-write hook disables TCG optimizations); PB_WATCH_TABLE=late
        # installs only once the world completion marker is reached.
        self._table_watch = os.environ.get("PB_WATCH_TABLE", "").strip()
        self._table_watch_hook = None
        self._table_watch_count = 0
        if self._table_watch == "1":
            self._install_table_watch()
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
        # Optional init-table cache: save/restore the deterministic one-time
        # lookup tables computed by the 0x50b494 thread so later launches could skip ~17 min.
        self._cache_path = os.environ.get("PB_INIT_CACHE", "").strip()
        self._cache_mode = os.environ.get("PB_INIT_CACHE_MODE", "").strip()
        self._cache_done = False
        self._cache_applied = False
        self._cache_apply_hook = None
        if self._cache_path:
            cp = Path(self._cache_path)
            if self._cache_mode == "load" and cp.exists():
                # Defer the restore until the engine's init thread (entry 0x50b494)
                # starts (entry 0x50b494). Restoring at process start makes the
                # engine believe it is already initialised (JNI_OnLoad skips
                # RegisterNatives, the lifecycle goes silent), because the
                # snapshot is a late-run state. Applying it at that entry keeps
                # the fresh startup state and only injects its outputs.
                self._cache_apply_hook = uc.hook_add(
                    UC_HOOK_CODE, self._hook_cache_apply,
                    begin=self.base + 0x50b494, end=self.base + 0x50b494)
            elif self._cache_mode == "save":
                # Snapshot after the init thread's broadcast + unlock (0x50f350), not at the
                # flag write (0x50f340): at this point the init mutex is released
                # and the condvar has been broadcast.
                mark = self.base + 0x50f350
                uc.hook_add(UC_HOOK_CODE, self._hook_cache_save, begin=mark, end=mark)
                # Collect the exact bytes written by the init job functions
                # (dispatcher 0x52ef94 -> worker return 0x39af9c) so the
                # snapshot holds only pure lookup tables, not unrelated engine
                # state (textures, Vulkan handles) that would corrupt a fresh run.
                self._init_tbl: dict[int, bytes] = {}
                self._init_tbl_wr = None
                uc.hook_add(UC_HOOK_CODE, self._hook_tbl_entry,
                            begin=self.base + 0x52ef94, end=self.base + 0x52ef94)
                uc.hook_add(UC_HOOK_CODE, self._hook_tbl_exit,
                            begin=self.base + 0x39af9c, end=self.base + 0x39af9c)
        # Versioned init-job output cache (opt-in, off by default). The
        # 6-worker pool running the dispatcher at 0x52ef94 computes ~900
        # lookup-table jobs (~11 min in TCG). Save records each job's guest
        # writes keyed by (lib_version, fn, w1, w2); load replays those writes
        # and returns from the dispatcher directly. Because job writes can
        # depend on evolving global state, every cached entry is verified
        # against a normal computation on first use (and periodically after),
        # and any mismatch replaces the entry with the freshly computed output.
        # Enable with PB_JOB_CACHE=<path> (PB_JOB_CACHE_MODE=save|load).
        self._job_cache_path = os.environ.get("PB_JOB_CACHE", "").strip()
        self._job_cache_mode = os.environ.get("PB_JOB_CACHE_MODE", "").strip()
        self._job_version = self._job_lib_version() if self._job_cache_path else ""
        _JobKey = tuple[str, int, int, int]
        self._job_cache: dict[_JobKey, list[tuple[int, bytes]]] = {}
        self._job_verified: set[_JobKey] = set()
        self._job_cap: dict[int, bytearray] | None = None
        self._job_key: _JobKey | None = None
        self._job_verify_pending = False
        self._job_verify = os.environ.get("PB_JOB_CACHE_VERIFY", "1").strip()
        self._job_verify_every = int(os.environ.get("PB_JOB_CACHE_VERIFY_EVERY", "64") or "0")
        self._job_hits = 0
        self._job_misses = 0
        self._job_saved = 0
        self._job_replays = 0
        self._job_verify_hits = 0
        self._job_verify_ok = 0
        self._job_verify_mismatch = 0
        self._job_wr_hook = None
        if self._job_cache_path:
            jp = Path(self._job_cache_path)
            if self._job_cache_mode != "save" and jp.exists():
                try:
                    blob = pickle.loads(lzma.decompress(jp.read_bytes()))
                    if isinstance(blob, tuple) and len(blob) == 2 and blob[0] == "PB_JOB_CACHE_V2":
                        loaded = blob[1]
                    else:
                        self.log.log("JOBCACHE", "unversioned cache format discarded")
                        loaded = {}
                    if isinstance(loaded, dict):
                        self._job_cache = {
                            k: v for k, v in loaded.items()
                            if isinstance(k, tuple) and len(k) == 4 and k[0] == self._job_version
                        }
                    dropped = len(loaded) - len(self._job_cache) if isinstance(loaded, dict) else 0
                    self.log.log("JOBCACHE", f"loaded {len(self._job_cache)} v2 job outputs from {jp} "
                                             f"(version={self._job_version}, dropped={dropped}); "
                                             f"first use of every entry is verified against normal computation")
                except Exception as exc:  # noqa: BLE001
                    self.log.log("JOBCACHE", f"load failed: {exc!r}")
            jd = self.base + 0x52ef94
            jret = self.base + 0x39af9c
            uc.hook_add(UC_HOOK_CODE, self._hook_job_entry, begin=jd, end=jd)
            uc.hook_add(UC_HOOK_CODE, self._hook_job_exit, begin=jret, end=jret)

    @staticmethod
    def _job_lib_version() -> str:
        """Library-version tag included in every cache key."""
        lib = ROOT / "extracted" / "arm64" / "lib" / "arm64-v8a" / "libpayback3.so"
        inp = ROOT / "analysis" / "input.sha256"
        lib_sha = hashlib.sha256(lib.read_bytes()).hexdigest()[:16] if lib.is_file() else "nolib"
        xapk_sha = inp.read_text(encoding="utf-8").strip().split()[0][:16] if inp.is_file() else "noinput"
        return f"{lib_sha}:{xapk_sha}"

    def _hook_job_entry(self, uc, address, size, user_data):
        x0 = uc.reg_read(UC_ARM64_REG_X0)
        try:
            fn = self.rd64(x0 + 8)
            w1 = self.rd32(x0 + 0x10)
            w2 = self.rd32(x0 + 0x14)
        except Exception:  # noqa: BLE001
            return
        key = (self._job_version, fn, w1, w2)
        writes = self._job_cache.get(key)
        need_verify = False
        if writes is not None and self._job_cache_mode != "save":
            if self._job_verify not in ("0", "none", "off"):
                self._job_replays += 1
                if key not in self._job_verified:
                    need_verify = True  # first use: verify against normal computation
                elif self._job_verify_every > 0 and (self._job_replays % self._job_verify_every) == 0:
                    need_verify = True  # periodic drift check
            if not need_verify:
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
        # Save mode, a load-mode miss, or a load-mode verification:
        # execute the job normally and capture its guest writes.
        if need_verify:
            self._job_verify_hits += 1
        else:
            self._job_misses += 1
        self._job_key = key
        self._job_cap = {}
        self._job_verify_pending = need_verify
        if self._job_wr_hook is None:
            # Cover guest image + low heap; excludes stacks (0xD0000000+).
            # Install only while a job runs, to avoid slowing startup.
            self._job_wr_hook = uc.hook_add(
                UC_HOOK_MEM_WRITE, self._hook_job_write,
                begin=IMAGE_BASE, end=HEAP_BASE + 0x1000_0000)

    @staticmethod
    def _coalesce_writes(cap: dict[int, bytearray]) -> list[tuple[int, bytes]]:
        """Coalesce adjacent writes into contiguous runs for fast replay."""
        runs: list[tuple[int, bytes]] = []
        for a in sorted(cap):
            b = cap[a]
            if runs and runs[-1][0] + len(runs[-1][1]) == a:
                runs[-1] = (runs[-1][0], runs[-1][1] + bytes(b))
            else:
                runs.append((a, bytes(b)))
        return runs

    def _hook_job_exit(self, uc, address, size, user_data):
        cap, key, verify = self._job_cap, self._job_key, self._job_verify_pending
        self._job_cap = None
        self._job_key = None
        self._job_verify_pending = False
        if self._job_wr_hook is not None:
            uc.hook_del(self._job_wr_hook)
            self._job_wr_hook = None
        if cap is None or key is None:
            return
        runs = self._coalesce_writes(cap)
        if verify:
            cached = self._job_cache.get(key)
            if cached == runs:
                self._job_verify_ok += 1
                self._job_verified.add(key)
            else:
                self._job_verify_mismatch += 1
                self._job_verified.discard(key)
                self._job_cache[key] = runs
                self.log.log("JOBCACHE", f"VERIFY MISMATCH fn=0x{key[1]:x} w1={key[2]} w2={key[3]}: "
                                         f"cached_runs={len(cached or [])} fresh_runs={len(runs)}; "
                                         f"replaced with normal computation")
                if self._job_verify_mismatch % 100 == 0:
                    self._job_cache_flush()
        elif key not in self._job_cache:
            self._job_cache[key] = runs
            self._job_verified.add(key)  # freshly computed normally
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
            data = lzma.compress(pickle.dumps(("PB_JOB_CACHE_V2", self._job_cache), protocol=5), preset=1)
            Path(self._job_cache_path).write_bytes(data)
            self.log.log("JOBCACHE", f"saved {len(self._job_cache)} v2 job outputs "
                                     f"(version={self._job_version}, {len(data)/1024:.0f} KiB, "
                                     f"{time.time()-t0:.1f}s)")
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

    def _hook_cache_apply(self, uc, address, size, user_data):
        """Apply the deferred init snapshot at entry 0x50b494, then skip that thread body."""
        if self._cache_applied:
            return
        self._cache_applied = True
        if self._cache_apply_hook is not None:
            try:
                uc.hook_del(self._cache_apply_hook)
            except Exception:  # noqa: BLE001
                pass
            self._cache_apply_hook = None
        self._init_cache_restore(Path(self._cache_path))
        # Return from the init thread immediately: jump to LR (its exit sentinel) without
        # executing the already-translated original entry block.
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
            # Coalesce the touched 4 KiB pages into contiguous runs.
            pages = sorted(self._init_tbl)
            runs: list[tuple[int, bytes]] = []
            for p in pages:
                b = bytes(self._init_tbl[p])
                if runs and runs[-1][0] + len(runs[-1][1]) == p:
                    runs[-1] = (runs[-1][0], runs[-1][1] + b)
                else:
                    runs.append((p, b))
            comp = zlib.compressobj(1)
            with open(cp, "wb") as fh:
                st = pickle.dumps(self._init_cache_alloc_state(), protocol=5)
                hdr = struct.pack("<4sII", b"PBS3", len(st), len(runs))
                fh.write(comp.compress(hdr))
                fh.write(comp.compress(st))
                total = 0
                for start, data in runs:
                    fh.write(comp.compress(struct.pack("<QQ", start, len(data))))
                    fh.write(comp.compress(data))
                    total += len(data)
                fh.write(comp.flush())
            self.log.log("CACHE", f"saved init table snapshot to {cp} "
                                  f"({cp.stat().st_size/1048576:.1f} MB compressed from "
                                  f"{total/1048576:.1f} MB in {len(runs)} runs, {time.time()-t0:.1f}s)")
        except Exception as exc:  # noqa: BLE001
            self.log.log("CACHE", f"save failed: {exc!r}")

    def _init_cache_restore(self, cp: Path):
        try:
            t0 = time.time()
            dec = zlib.decompressobj()
            fh = open(cp, "rb")
            buf = bytearray()

            def need(n: int) -> bytes:
                while len(buf) < n:
                    raw = fh.read(1 << 20)
                    if not raw:
                        raise EOFError("truncated init snapshot")
                    buf.extend(dec.decompress(raw))
                out = bytes(buf[:n])
                del buf[:n]
                return out

            magic, slen, nruns = struct.unpack("<4sII", need(12))
            assert magic == b"PBS3", f"bad snapshot magic {magic!r}"
            state = pickle.loads(need(slen))
            # Never replace the live allocator metadata with the snapshot's:
            # the current run has already allocated live blocks on its own free
            # lists, so importing snapshot free blocks / block sizes causes
            # overlapping allocations (use-after-free style corruption).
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
            total = 0
            skipped_heap = 0
            for _ in range(nruns):
                start, length = struct.unpack("<QQ", need(16))
                data = need(length)
                # Only restore static image/BSS tables. Heap pages from the
                # snapshot run belong to different heap blocks in this run and
                # are referenced by pointers not captured in these pages.
                if start < HEAP_BASE:
                    self.wr(start, data)
                    total += length
                else:
                    skipped_heap += length
            fh.close()
            # Skip the 0x50b494 init thread body (return immediately) and mark flag set.
            self.wr32(self.base + 0x50b494, 0xD65F03C0)  # ret
            self.wr32(self.base + 0x537a644, 1)
            self.log.log("CACHE", f"restored init table snapshot from {cp} "
                                  f"({time.time()-t0:.1f}s, {total/1048576:.1f} MB BSS written, "
                                  f"{skipped_heap/1048576:.1f} MB heap runs skipped, {nruns} runs); "
                                  f"allocator preserved, init body skipped, flag set")
        except Exception as exc:  # noqa: BLE001
            self.log.log("CACHE", f"restore failed: {exc!r}")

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
        t.wait_kind = "poll_init"
        t.wait_obj = 0
        t.wake_time = time.time() + 1.0
        self.yielded = True
        uc.emu_stop()

    def _hook_wait_world(self, uc, address, size, user_data):
        """PB_WAIT_WORLD: park the caller at a ROAD_CheckWorldSignature call site
        until world generation has fully completed.

        The world record table count (0x45607c8) reaches 0xD76B inside the
        world thread's 0x4a2144 builder, but that thread still runs several
        passes afterwards (point appends counted at 0x4560758, 0x187138,
        0x4549a4, 0x3fec50, 0x1bda18, 0x209794). Only at the very end does it
        write the completion marker 0x3f7fbe77 to 0x44920a4. Checking the
        signature before that marker is set sees a half-built world (f4 and
        the record hash are not final yet) and asserts in
        ROAD_CheckWorldSignature (Road.cpp:2533)."""
        try:
            cnt = self.rd32(self.base + 0x45607c8)
            ptr = self.rd64(self.base + 0x45607c0)
            f4 = self.rd32(self.base + 0x4560758)
            marker = self.rd32(self.base + 0x44920a4)
        except Exception:  # noqa: BLE001
            return
        count_only = os.environ.get("PB_WAIT_WORLD_COUNT_ONLY", "").strip() == "1"
        ready = cnt == 0xD76B and (count_only or marker == 0x3F7FBE77)
        if ready:
            self.log.log("WAITW", f"world table ready (count={cnt}, ptr=0x{ptr:x}, f4=0x{f4:x}, "
                                  f"marker=0x{marker:x}) after {self._wait_world_hits} wait(s); "
                                  f"proceeding to check")
            return
        self._wait_world_hits += 1
        if self._wait_world_hits == 1 or self._wait_world_hits % 20 == 0:
            self.log.log("WAITW", f"waiting for world table (poll #{self._wait_world_hits}, "
                                  f"count={cnt}, ptr=0x{ptr:x}, f4=0x{f4:x}, marker=0x{marker:x})")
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
        t.wait_kind = "poll_world"
        t.wait_obj = 0
        t.wake_time = time.time() + 1.0
        self.yielded = True
        uc.emu_stop()

    def _hook_probe(self, uc, address, size, user_data):
        pa = user_data
        c = self._probe_counts.get(pa, 0) + 1
        self._probe_counts[pa] = c
        if c <= 40:
            t = self.cur
            lr = uc.reg_read(UC_ARM64_REG_LR)
            self.log.log("PROBE", f"0x{pa - self.base:x} hit#{c} thread={t.name} "
                                  f"x0=0x{self.x(0):x} x1=0x{self.x(1):x} x2=0x{self.x(2):x} "
                                  f"lr=0x{lr:x} ({self.describe(lr)})")

    def _hook_checkpoint(self, uc, address, size, user_data):
        """Opt-in diagnostic checkpoint save (never modifies guest state)."""
        if self._checkpoint_done:
            return
        if self._checkpoint_thread and (self.cur is None or self.cur.name != self._checkpoint_thread):
            return
        if self._checkpoint_x4_null and uc.reg_read(UC_X[4]) != 0:
            return
        from checkpoint import save
        self._checkpoint_done = True
        summary = save(self, self._checkpoint_dir,
                       label=f"pc=0x{address - self.base:x} thread={self.cur.name if self.cur else '?'}")
        self.log.log("CHECKPOINT", f"saved to {self._checkpoint_dir}: {summary}")
        if self._checkpoint_replay_repeats > 0:
            self._checkpoint_replay_dir = Path(self._checkpoint_dir)

    def _hook_x4_trace(self, uc, address, size, user_data):
        """Diagnostic-only trace of the two paths that pass x4 into 0x4ce05c."""
        pa = user_data
        c = self._probe_counts.get(pa, 0) + 1
        self._probe_counts[pa] = c
        if c > 120:
            return
        regs = [uc.reg_read(UC_X[i]) for i in range(8)]
        lr = uc.reg_read(UC_ARM64_REG_LR)
        ptrs = [self.rd64(self.base + off) for off in (0x537a000, 0x537a0d8, 0x537a760, 0x537a838)]
        self.log.log("X4", f"0x{pa - self.base:x} hit#{c} thread={self.cur.name if self.cur else '?'} "
                           f"x0..x7={[hex(v) for v in regs]} lr=0x{lr:x} ({self.describe(lr)}) "
                           f"tbl=[{', '.join(hex(v) for v in ptrs)}] bt={self._backtrace(12)}",
                     400, key=f"x4_{pa - self.base:x}")

    def _hook_world_sync_write(self, uc, access, addr, size, value, user_data):
        rel = addr - self.base
        v = value & ((1 << (size * 8)) - 1)
        self.log.log("WWATCH",
                     f"write[{size}] off=0x{rel:x} (byte05a={addr <= self.base + 0x449205a < addr + size}) "
                     f"val=0x{v:x} thread={self.cur.name if self.cur else '?'} "
                     f"pc=0x{uc.reg_read(UC_ARM64_REG_PC):x} bt={self._backtrace(10)}", 200)

    def _install_table_watch(self) -> None:
        if self._table_watch_hook is not None:
            return
        self._table_watch_hook = self.uc.hook_add(
            UC_HOOK_MEM_WRITE, self._hook_table_write,
            begin=self.base + 0x537a740, end=self.base + 0x537a840)
        self.log.log("TWATCH", "installed write watch on 0x537a740..0x537a840")

    def _hook_table_write(self, uc, access, addr, size, value, user_data):
        """Log writes touching the streaming table pointers 0x537a760 / 0x537a838."""
        rel = addr - self.base
        for off in (0x537a760, 0x537a838):
            if rel <= off < rel + size:
                self._table_watch_count += 1
                v = value & ((1 << (size * 8)) - 1)
                self.log.log("TWATCH",
                             f"#{self._table_watch_count} write[{size}] off=0x{off:x} val=0x{v:x} "
                             f"thread={self.cur.name if self.cur else '?'} "
                             f"pc=0x{uc.reg_read(UC_ARM64_REG_PC):x} "
                             f"({self.describe(uc.reg_read(UC_ARM64_REG_PC))}) "
                             f"bt={self._backtrace(12)}", 400, key=f"tbl_{off:x}")
                return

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
                oh = self.mutex_owner.get(t.wait_obj)
                ot = self.handles.get(oh) if oh else None
                info += f" -> mutex=0x{t.wait_obj:x} owner=" + (
                    f"{ot.name}(start=0x{ot.start - self.base:x})" if ot and getattr(ot, "start", None)
                    else (f"handle=0x{oh:x}" if oh else "none"))
            elif wk == "cond":
                mo = self.mutex_owner.get(t.wait_mutex) if t.wait_mutex else None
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

    def _hook_thunk(self, uc, address, size, user_data):
        idx = (address - STUB_BASE) // 16
        if idx >= len(self.thunks):
            return
        kind, name = self.thunks[idx]
        prof = self.prof
        if prof is not None:
            tp = prof.begin()
            prof.thunk_counts[name] = prof.thunk_counts.get(name, 0) + 1
            prof.on_sample(uc.reg_read(UC_ARM64_REG_LR))
            prof.end(tp)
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

    def _check_py_watch(self, addr: int, n: int, value: int) -> None:
        if self._watch_hi and addr < self._watch_hi and addr + n > self._watch_lo:
            self._watch_count += 1
            if self._watch_count <= 60:
                import traceback as _tb
                stack = " | ".join(f"{f.name}:{f.lineno}" for f in _tb.extract_stack()[-6:-1])
                self.log.log("WATCH", f"PY-WRITE addr=0x{addr:x} n={n} value=0x{value:x} via {stack}")
        # uc.mem_write() does not trigger UC_HOOK_MEM_WRITE; host-side shims
        # (memcpy/memset) can therefore zero the streaming table pointers
        # invisibly to _hook_table_write. Mirror those writes when armed.
        if self._table_watch_hook is not None:
            for off in (0x537a760, 0x537a838):
                if addr <= self.base + off < addr + n:
                    self._table_watch_count += 1
                    if self._table_watch_count <= 200:
                        import traceback as _tb
                        stack = " | ".join(f"{f.name}:{f.lineno}" for f in _tb.extract_stack()[-6:-1])
                        self.log.log("HWATCH",
                                     f"#{self._table_watch_count} PY-WRITE off=0x{off:x} n={n} "
                                     f"value=0x{value:x} thread={self.cur.name if self.cur else '?'} "
                                     f"via {stack}", 400, key=f"htbl_{off:x}")
                    break

    def wr(self, addr: int, data: bytes) -> None:
        if data:
            if self._watch_hi or self._table_watch_hook is not None:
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

    def free_block(self, addr: int) -> bool:
        """Release a guest allocation back to the free list, coalescing neighbours."""
        size = self._blk_sizes.get(addr)
        if size is None or addr in self._free_set:
            return False
        self.alloc_sizes.pop(addr, None)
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

    def alloc(self, size: int, align: int = 16) -> int:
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
                self.heap_alloc_count += 1
                self.heap_live += taken
                if self.heap_live > self.heap_max_live:
                    self.heap_max_live = self.heap_live
                return baddr
        # Bump-allocate a fresh block from the top of the heap.
        addr = (self.heap_ptr + align - 1) & ~(align - 1)
        if addr + rounded > HEAP_BASE + HEAP_SIZE:
            self.log.log("HEAP", f"heap exhausted: need {rounded} bytes (align {align}), "
                                 f"bump used {(self.heap_ptr - HEAP_BASE) >> 20} MB, "
                                 f"live {self.heap_live_bytes()} bytes, blocks {len(self._blk_addrs)}, "
                                 f"free blocks {len(self._free_sorted)}")
            raise StopExecution("heap exhausted")
        self.heap_ptr = addr + rounded
        self._heap_block_insert(addr, rounded)
        self.alloc_sizes[addr] = size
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
        if address + size <= self._watch_lo or address >= self._watch_hi:
            return
        self._watch_count += 1
        if self._watch_count > 60:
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
        if self.lib is None:
            return f"lib+0x{addr - self.base:x}"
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
        fp = uc.reg_read(UC_ARM64_REG_FP)
        self.log.log("REGS", f"x29/fp=0x{fp:x} sp=0x{uc.reg_read(UC_ARM64_REG_SP):x} "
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
        self.wr64(main.tls + TLS_SPECIFIC_PTR_OFF, SPECIFIC_BASE)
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

    def _restore_for_slice(self, t: Thread) -> None:
        if t.live_ctx:
            # Fast path for reusable helper threads: the full register file is
            # already in Unicorn from the previous slice, only the call frame
            # (x0/x1 args, stack pointer, return sentinel) changed.
            uc = self.uc
            uc.reg_write(UC_ARM64_REG_X0, t.regs[0])
            uc.reg_write(UC_ARM64_REG_X1, t.regs[1])
            uc.reg_write(UC_ARM64_REG_SP, t.sp)
            uc.reg_write(UC_ARM64_REG_LR, t.regs[30])
            uc.reg_write(UC_ARM64_REG_TPIDR_EL0, t.tls)
            self.cur = t
        else:
            self.restore_context(t)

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
            if self.mutex_owner.get(m) in (None, t.handle):
                self.mutex_owner[m] = t.handle
                self.mutex_count[m] = 1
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
        if self.free_tids:
            tid = heapq.heappop(self.free_tids)
        else:
            tid = self.next_tid
            self.next_tid += 1
        tls = TLS_BASE + 0x1000 + tid * 0x4000
        handle = self.next_handle
        self.next_handle += 0x10
        t = Thread(tid=tid, handle=handle, tls=tls)
        self.handles[handle] = t
        t.pc = pc
        t.regs[0] = arg & MASK64
        t.regs[30] = t.exit_sentinel
        t.sp = (STACK_BASE + STACK_SIZE - 0x1000 - tid * THREAD_STACK) & ~0xF
        # Clear the recycled TLS slot so stale thread-specific values from the
        # previous owner of this tid cannot leak into the new thread.
        try:
            self.wr(tls, b"\x00" * 0x4000)
            self.wr64(tls + TLS_SPECIFIC_PTR_OFF, SPECIFIC_BASE + tid * SPECIFIC_STRIDE)
        except UcError:
            pass
        t.on_exit = on_exit
        t.state = "runnable"
        if name:
            t.name = name
        self.threads[tid] = t
        return t

    def _on_thread_exit(self, t: Thread) -> bool:
        """Finalize an exited thread. Returns True when an on_exit callback
        re-armed the thread for more work (reusable qsort comparator) so the
        thread must stay alive with its tid/stack/TLS slot."""
        t.retval = t.regs[0]
        # Clear pthread_getspecific slots for this thread so a recycled tid
        # cannot inherit stale TLS pointers from the previous owner.
        for key in t.specific:
            slot = _specific_slot(t, key)
            if slot is not None:
                try:
                    self.wr64(slot, 0)
                except UcError:
                    pass
        for j in self.join_waiters.pop(t.tid, []):
            if j.join_retval_ptr:
                try:
                    self.wr64(j.join_retval_ptr, t.retval)
                except UcError:
                    pass
            self._make_runnable(j, 0)
        if t.on_exit:
            try:
                if t.on_exit(t):
                    return True
            except Exception as exc:  # noqa: BLE001
                self.log.log("ERROR", f"on_exit of {t.name}: {exc!r}")
        # Recycle the tid/TLS/stack slot so long sessions cannot exhaust the
        # 256-slot regions. Keep the exited Thread object (with its retval) in
        # dead_threads so a later pthread_join still sees it.
        if t.tid != 0:
            self.threads.pop(t.tid, None)
            self.handles[t.handle] = t
            # Bound the finished-thread table (oldest handles first).
            if len(self.handles) > 8192:
                finished = [h for h, th in self.handles.items()
                            if th.state == "done" and th.tid != 0]
                for h in finished[:len(self.handles) - 8192]:
                    self.handles.pop(h, None)
            heapq.heappush(self.free_tids, t.tid)
        return False

    def _pick_thread(self) -> Thread | None:
        # A profiler preemption tick resumes the same thread (never switches at
        # an arbitrary instruction) so cooperative state stays consistent.
        pin = self._pin_thread
        self._pin_thread = None
        if pin is not None and pin.state == "runnable" and pin.tid in self.threads:
            return pin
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
            elif t.wait_kind in ("sleep", "poll_init", "poll_world"):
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
                self.mutex_count[m] = 1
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
        if stack_args:
            for i, v in enumerate(stack_args):
                self.wr64(main.sp + 8 * i, int(v) & MASK64)
        if float_args:
            for i, fv in enumerate(float_args[:8]):
                main.q[i] = struct.unpack("<I", struct.pack("<f", float(fv)))[0]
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
                if self.input_log_count < 300:
                    self.input_log_count += 1
                    self.log.log("INPUT", f"{obj.get('kind', 'obj')}.{info[0]}{info[1]} -> {val!r}")
                return
            ov = self.java_ret_override.get(info[0]) if info is not None else None
            if ov is not None:
                if name.endswith("FloatMethod") or name.endswith("FloatMethodV") or name.endswith("FloatMethodA"):
                    self.ret_float(float(ov))
                elif name.endswith("DoubleMethod") or name.endswith("DoubleMethodV") or name.endswith("DoubleMethodA"):
                    self.ret_double(float(ov))
                else:
                    self.set_x0(ov & 0xFFFF_FFFF_FFFF_FFFF)
                return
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

    def _qsort_start(self, base: int, nmemb: int, size: int, compar: int) -> None:
        self.log.log("LIBC", f"qsort(base=0x{base:x}, n={nmemb}, size={size}, compar=0x{compar:x})")
        if nmemb <= 1 or size <= 0 or not compar:
            return
        try:
            raw = self.rd(base, nmemb * size)
        except Exception:  # noqa: BLE001
            return
        elems = [raw[i * size:(i + 1) * size] for i in range(nmemb)]
        token = self.next_token
        self.next_token += 8
        job = {
            "base": base, "size": size, "compar": compar,
            "gen": self._qsort_gen(elems), "waiter": self.cur, "token": token,
            "scratch": self.alloc(size * 2),
            "thread": None, "sp": 0,
        }
        self._sort_jobs[token] = job
        self._qsort_advance(job)
        self.block_current("qsort", token, ret=0)

    def _qsort_advance(self, job: dict, cmp_res: int | None = None) -> bool:
        """Feed the next comparison pair to the job's reusable comparator thread.
        Returns True when the thread was (re-)armed for another comparison and
        must stay alive; False when the sort finished and the thread may exit."""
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
            job["thread"] = None
            waiter = job["waiter"]
            if waiter is not None and waiter.state == "blocked":
                self._make_runnable(waiter, 0)
            return False
        a, b = pair
        scratch = job["scratch"]
        size = job["size"]
        self.wr(scratch, a)
        self.wr(scratch + size, b)
        t = job["thread"]
        if t is None:
            # One comparator thread per sort, reused for every comparison:
            # creating a fresh guest thread per comparison cost ~10 ms each and
            # dominated world generation (hundreds of thousands of compares).
            def _cmp_done(th, _job=job):
                r = th.retval & 0xFFFFFFFF
                if r >= 0x80000000:
                    r -= 0x100000000
                return self._qsort_advance(_job, r)

            t = self.new_thread(job["compar"], scratch, on_exit=_cmp_done, name="qsort")
            t.regs[1] = (scratch + size) & MASK64
            job["thread"] = t
            job["sp"] = t.sp
        else:
            # Re-arm the existing comparator thread: the register file stays
            # live in Unicorn, only the call frame is rewritten (see
            # _restore_for_slice). ABI-wise the comparator never relies on
            # incoming x2..x30/q[] values, so they are left as-is.
            t.regs[0] = scratch & MASK64
            t.regs[1] = (scratch + size) & MASK64
            t.regs[30] = t.exit_sentinel
            t.sp = job["sp"]
            t.pc = job["compar"]
            t.retval = 0
            t.wait_kind = None
            t.wait_obj = None
            t.wait_mutex = None
            t.state = "runnable"
            t.live_ctx = True
        return True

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
            if size == 0:
                self.free_block(old)
                self.set_x0(0)
                return
            oldsz = self.alloc_sizes.get(old, 0)
            blk = self._blk_sizes.get(old, 0)
            if old in self.alloc_sizes and blk >= ((size + 15) & ~15):
                # Existing block already large enough: shrink in place.
                self.alloc_sizes[old] = size
                self.set_x0(old)
                return
            new = self.alloc(size)
            if oldsz:
                self.wr(new, self.rd(old, min(oldsz, size)))
            self.free_block(old)
            self.set_x0(new)
            return
        if n == "free":
            self.free_block(x(0))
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
                owner = self.mutex_owner.get(m)
                if owner is not None and owner != self.cur.handle:
                    self.mutex_waiters.setdefault(m, []).append(self.cur)
                    self.cur.pending_ret = 0
                    self.block_current("mutex", m)
                    return
                if owner == self.cur.handle:
                    # Recursive lock by the owner: count nesting depth.
                    self.mutex_count[m] = self.mutex_count.get(m, 1) + 1
                else:
                    self.mutex_owner[m] = self.cur.handle
                    self.mutex_count[m] = 1
            self.set_x0(0)
            return
        if n == "pthread_mutex_trylock":
            m = x(0)
            if m:
                owner = self.mutex_owner.get(m)
                if owner is not None and owner != self.cur.handle:
                    self.set_x0(16)  # EBUSY
                    return
                if owner == self.cur.handle:
                    self.mutex_count[m] = self.mutex_count.get(m, 1) + 1
                else:
                    self.mutex_owner[m] = self.cur.handle
                    self.mutex_count[m] = 1
            self.set_x0(0)
            return
        if n == "pthread_mutex_unlock":
            m = x(0)
            if m and self.mutex_owner.get(m) == self.cur.handle:
                cnt = self.mutex_count.get(m, 1) - 1
                if cnt > 0:
                    self.mutex_count[m] = cnt
                else:
                    self.mutex_owner.pop(m, None)
                    self.mutex_count.pop(m, None)
                    self._mutex_handoff(m)
            self.set_x0(0)
            return
        if n == "pthread_mutex_init":
            m = x(0)
            if m:
                self.mutex_owner.pop(m, None)
                self.mutex_count.pop(m, None)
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
            if m and self.mutex_owner.get(m) == self.cur.handle:
                self.mutex_owner.pop(m, None)
                self.mutex_count.pop(m, None)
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
            key = x(0)
            for th in list(self.threads.values()) + [self.cur]:
                th.specific.pop(key, None)
                slot = _specific_slot(th, key)
                if slot is not None:
                    try:
                        self.wr64(slot, 0)
                    except UcError:
                        pass
            self.set_x0(0)
            return
        if n == "pthread_getspecific":
            slot = _specific_slot(self.cur, x(0))
            self.set_x0(self.rd64(slot) if slot is not None else self.cur.specific.get(x(0), 0))
            return
        if n == "pthread_setspecific":
            key, val = x(0), x(1)
            self.cur.specific[key] = val
            slot = _specific_slot(self.cur, key)
            if slot is not None:
                self.wr64(slot, val)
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

    def _prof_tick(self, dt: float, slice_dt: float) -> None:
        prof = self.prof
        if prof is None:
            return
        tp = prof.begin()
        prof.tick(dt, slice_dt)
        switched = prof.maybe_switch_phase(self, self.log, time.perf_counter())
        if switched and self._table_watch == "late":
            self._install_table_watch()
        prof.end(tp)

    def _prof_slice_start(self, start_pc: int) -> None:
        prof = self.prof
        if prof is None:
            return
        tp = prof.begin()
        prof.on_slice_start(start_pc)
        prof.end(tp)

    def _prof_slice_end(self, t: Thread, pc: int, yielded: bool, blocked: bool) -> float:
        prof = self.prof
        if prof is None:
            return 0.0
        tp = prof.begin()
        dt = prof.on_slice_end(t, pc, yielded, blocked)
        prof.end(tp)
        return dt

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

    def _tick_loading(self) -> None:
        """Drive the native charging/progress bar during engine startup (throttled)."""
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
        prof = self.prof
        last_ts = time.perf_counter()
        last_slice_dt = 0.0
        while True:
            ts = time.perf_counter()
            if prof is not None:
                self._prof_tick(ts - last_ts, last_slice_dt)
            last_ts = ts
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
            start_pc = t.pc
            self._restore_for_slice(t)
            self.last_tid = t.tid
            self.yielded = False
            until = SENTINEL if t.tid == 0 else t.exit_sentinel
            self._prof_slice_start(start_pc)
            s0 = time.perf_counter()
            try:
                # With the profiler on, cap one slice at sample_us so long
                # compute loops produce periodic PC samples without switching
                # to another guest thread.
                uc.emu_start(t.pc, until,
                             timeout=prof.sample_us if (prof is not None and prof.preempt) else 0)
            except UcError as exc:
                pc = uc.reg_read(UC_ARM64_REG_PC)
                self.log.log("UCERR", f"{exc} at pc=0x{pc:x} ({self.describe(pc)}) in {t.name}")
                self.stopped = True
                break
            slice_dt = time.perf_counter() - s0
            pc = uc.reg_read(UC_ARM64_REG_PC)
            if prof is not None:
                tp = prof.begin()
                prof.on_sample(pc)
                prof.end(tp)
            if self.stopped:
                self.save_context(t, pc=pc)
                last_slice_dt = self._prof_slice_end(t, pc, self.yielded, False)
                break
            if self.yielded:
                last_slice_dt = self._prof_slice_end(t, pc, True, t.state == "blocked")
                continue
            if pc == until:
                last_slice_dt = self._prof_slice_end(t, pc, False, False)
                if t.live_ctx:
                    # Context stays live in Unicorn; only the return value is
                    # needed by the exit callback.
                    t.regs[0] = uc.reg_read(UC_ARM64_REG_X0)
                    t.pc = pc
                else:
                    self.save_context(t, pc=pc)
                if t.tid == 0:
                    # Main thread returned: park it so worker threads keep the floor.
                    t.state = "blocked"
                    t.wait_kind = "idle"
                    t.wait_obj = None
                    t.wake_time = None
                    continue
                t.state = "done"
                if not self._on_thread_exit(t):
                    self.log.log("PTHREAD", f"{t.name} exited (retval=0x{t.regs[0]:x})")
                continue
            self.save_context(t, pc=pc)
            t.live_ctx = False
            last_slice_dt = self._prof_slice_end(t, pc, False, False)
            if prof is not None and prof.preempt and slice_dt >= prof.sample_us * 0.8e-6:
                # Periodic sample tick: resume this same thread, do not switch.
                tp = prof.begin()
                prof.preempts += 1
                prof.end(tp)
                self._pin_thread = t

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
        prof = self.prof
        last_ts = time.perf_counter()
        last_slice_dt = 0.0
        while True:
            ts = time.perf_counter()
            if prof is not None:
                self._prof_tick(ts - last_ts, last_slice_dt)
            last_ts = ts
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
            start_pc = t.pc
            self._restore_for_slice(t)
            self.last_tid = t.tid
            self.yielded = False
            until = SENTINEL if t is main else t.exit_sentinel
            self._prof_slice_start(start_pc)
            slice_us = int(max(remaining, 0.001) * 1_000_000)
            if prof is not None and prof.preempt:
                slice_us = min(slice_us, prof.sample_us)
            s0 = time.perf_counter()
            try:
                uc.emu_start(t.pc, until, timeout=slice_us)
            except UcError as exc:
                pc = uc.reg_read(UC_ARM64_REG_PC)
                self.log.log("UCERR", f"{exc} at pc=0x{pc:x} ({self.describe(pc)}) in {t.name}")
                self.stopped = True
                stop_reason = f"fault in {t.name}"
                break
            slice_dt = time.perf_counter() - s0
            pc = uc.reg_read(UC_ARM64_REG_PC)
            if prof is not None:
                tp = prof.begin()
                prof.on_sample(pc)
                prof.end(tp)
            if self.stopped:
                self.save_context(t, pc=pc)
                last_slice_dt = self._prof_slice_end(t, pc, self.yielded, False)
                stop_reason = f"stopped in {t.name}"
                break
            if self.yielded:
                # Context already saved by the blocking/yielding stub.
                last_slice_dt = self._prof_slice_end(t, pc, True, t.state == "blocked")
                continue
            if pc == until:
                last_slice_dt = self._prof_slice_end(t, pc, False, False)
                if t.live_ctx:
                    t.regs[0] = uc.reg_read(UC_ARM64_REG_X0)
                    t.pc = pc
                else:
                    self.save_context(t, pc=pc)
                if t is main:
                    main_done = True
                    break
                t.state = "done"
                if not self._on_thread_exit(t):
                    self.log.log("PTHREAD", f"{t.name} exited (retval=0x{t.regs[0]:x})")
                continue
            # Wall-clock timeout inside a single thread slice.
            self.save_context(t, pc=pc)
            t.live_ctx = False
            last_slice_dt = self._prof_slice_end(t, pc, False, False)
            if prof is not None and prof.preempt and slice_dt >= prof.sample_us * 0.8e-6:
                tp = prof.begin()
                prof.preempts += 1
                prof.end(tp)
                self._pin_thread = t
                continue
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
    ap.add_argument("--java-callbacks", default=None, metavar="N1,N2",
                    help="after the lifecycle, call these PaybackActivity native callbacks "
                         "from the emulated Java side (e.g. GAME_OnlinePermissionNotRequired). "
                         "Also settable with PB_JAVA_CALLBACKS; off by default.")
    ap.add_argument("--profile", action="store_true",
                    help="opt-in scheduler profiler: per-thread emulation time, PC samples, "
                         "blocked waits and spin loops separated, two reports (loading / render) "
                         "plus FPS and profiler overhead (PB_PROFILE=1)")
    ap.add_argument("--profile-dir", default=None, metavar="DIR",
                    help="directory for prof_loading.txt / prof_render.txt "
                         "(default .runtime-data/profile; PB_PROFILE_DIR)")
    ap.add_argument("--profile-sample-us", type=int, default=50000, metavar="US",
                    help="periodic PC sampling interval in microseconds (PB_PROF_SAMPLE_US)")
    ap.add_argument("--profile-preempt", action="store_true",
                    help="diagnostic-only: enable periodic emu_start timeouts (alters guest "
                         "state on this Unicorn build; default off)")
    args = ap.parse_args()
    if args.profile:
        os.environ["PB_PROFILE"] = "1"
    if args.profile_dir:
        os.environ["PB_PROFILE_DIR"] = args.profile_dir
    if args.profile:
        os.environ["PB_PROF_SAMPLE_US"] = str(args.profile_sample_us)
        if args.profile_preempt:
            os.environ["PB_PROF_PREEMPT"] = "1"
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
                                code = vk_to_android.get(extra & 0xFFFF)
                                if code is not None:
                                    state["events"] += 1
                                    _key(etype == 6, code)
                            elif etype == 5:
                                pass  # wheel: no touch equivalent yet

                    def _hold_tick() -> bool:
                        now = time.time()
                        if hold_s > 0 and now - start >= hold_s:
                            return False
                        if rt.vk_bridge is not None and rt.vk_bridge.pump_messages():
                            log.log("LIFECYCLE", "hold: bridge window closed by user")
                            return False
                        if rt.vk_bridge is not None:
                            _pump_input()
                        if args.autotouch and now >= state["next_auto"]:
                            state["next_auto"] = now + 5.0
                            cx, cy = surf_w / 2.0, surf_h / 2.0
                            log.log("INPUT", f"autotouch tap at ({cx:.0f},{cy:.0f})")
                            _touch(0, cx, cy)
                            _touch(1, cx, cy)
                        if now - state["last_report"] >= 10.0:
                            state["last_report"] = now
                            runnable = sum(1 for th in rt.threads.values() if th.state == "runnable")
                            vk_calls = sum(rt.vk_bridge.call_names.values()) if rt.vk_bridge else 0
                            log.log("HOLD", f"t={now - start:.0f}s runnable_threads={runnable} "
                                            f"vk_calls={vk_calls} heap_live_mb={rt.heap_live / 1048576:.1f} "
                                            f"input_events={rt.input_event_count}")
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
                                            + f" cloudSaveBusy={_b(0x5f33c5)}")
                                except Exception as exc:  # noqa: BLE001
                                    log.log("LOADPROBE", f"probe error: {exc!r}")
                            # Compact thread map: name=R|B(kind)@pc, to see who is busy or waiting.
                            states = " ".join(
                                f"{th.name}={'R' if th.state == 'runnable' else 'B'}"
                                f"{'(' + th.wait_kind + ')' if th.state == 'blocked' and th.wait_kind else ''}"
                                f"@0x{th.pc:x}"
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
                    # Opt-in in-process checkpoint validation: roll back guest
                    # state N times and replay the crash to check determinism.
                    # Host Vulkan objects stay alive in vk_bridge.dll.
                    restore_dir = os.environ.get("PB_CHECKPOINT_RESTORE", "").strip()
                    restore_repeats = int(os.environ.get("PB_CHECKPOINT_RESTORE_REPEATS", "0") or "0")
                    if not restore_dir and rt._checkpoint_replay_dir is not None:
                        restore_dir = str(rt._checkpoint_replay_dir)
                        restore_repeats = rt._checkpoint_replay_repeats
                    if restore_dir and restore_repeats > 0:
                        from checkpoint import restore as cp_restore
                        for rep in range(1, restore_repeats + 1):
                            try:
                                rsum = cp_restore(rt, Path(restore_dir))
                                log.log("RESTORE", f"#{rep} from {restore_dir}: {rsum}")
                                rt.pump(0.0, on_tick=_hold_tick)
                                log.log("RESTORE", f"#{rep} replay ended (stopped={rt.stopped})")
                            except KeyboardInterrupt:
                                log.log("RESTORE", f"#{rep} interrupted (Ctrl+C)")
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
        log.log("SUMMARY", f"heap: bump used {(rt.heap_ptr - HEAP_BASE) / 1048576:.1f} MB of "
                           f"{HEAP_SIZE / 1048576:.0f} MB, live {rt.heap_live / 1048576:.1f} MB, "
                           f"peak live {rt.heap_max_live / 1048576:.1f} MB, blocks {len(rt._blk_addrs)}, "
                           f"free blocks {len(rt._free_sorted)}, allocs {rt.heap_alloc_count}, frees {rt.heap_free_count}")
        if rt._job_cache_path:
            log.log("JOBCACHE", f"version={rt._job_version} hits={rt._job_hits} "
                                f"misses={rt._job_misses} saved={rt._job_saved} "
                                f"entries={len(rt._job_cache)} "
                                f"verify(hits={rt._job_verify_hits}, ok={rt._job_verify_ok}, "
                                f"mismatch={rt._job_verify_mismatch})")
        if rt.prof is not None:
            if rt.prof.phase == "loading":
                rt.prof.write_report(rt, log, "loading", completed=False,
                                     reason="world completion marker not reached")
                note = ("=== PROFILE REPORT: render (not reached) ===\n"
                        "world completion marker 0x44920a4 == 0x3f7fbe77 was never reached; "
                        "the render phase did not start.\n")
                (rt.prof.directory / "prof_render.txt").write_text(note, encoding="utf-8")
                log.log("PROF", "render phase not reached; wrote prof_render.txt")
            else:
                rt.prof.write_report(rt, log, "render", completed=True,
                                     reason="run ended")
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
