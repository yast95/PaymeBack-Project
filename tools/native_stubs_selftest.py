"""Semantic selftest for runtime/arm64_stubs.py (native aarch64 import stubs).

Run: python tools/native_stubs_selftest.py
Exercises every native stub against Python reference results, checks the
AAPCS64 callee-saved registers, the large-size slow path through the Python
import thunk and the GOT relocation targets. Needs only requirements.txt
(Unicorn) — no local copy of the title.
"""
import math
import os
import random
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "runtime"))
sys.path.insert(0, str(ROOT / "tools" / "pylib"))

import a64runtime as A  # noqa: E402


class QuietLog:
    def log(self, cat, msg, *a, **k):
        if cat in ("ERROR", "UCERR", "INSN"):
            print(f"[{cat}] {msg}")

    def close(self):
        pass


def f2u(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def u2f(u):
    return struct.unpack("<f", struct.pack("<I", u & 0xFFFFFFFF))[0]


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def s32(v):
    v &= 0xFFFFFFFF
    return v - (1 << 32) if v >= (1 << 31) else v


def main():
    # The test exercises every stub, including the libc ones that are opt-in
    # (PB_NATIVE_STUBS=all); the default run binds only expf and sincosf.
    os.environ["PB_NATIVE_STUBS"] = "all"
    rt = A.Runtime(QuietLog(), verbose=False, load_lib=False)
    stubs = rt.native_stubs
    print("native stubs:", {k: hex(v) for k, v in stubs.items()})
    assert "expf" in stubs and "memcpy" in stubs

    failures = 0
    # NATIVE_STUBS_QUICK=1 shrinks the random sweeps for CI / verify.ps1 runs
    # (the full sweep calls the stub ~25,000 times and takes a few minutes).
    quick = os.environ.get("NATIVE_STUBS_QUICK") == "1"
    n_expf = 1500 if quick else 20000
    n_sincos = 500 if quick else 5000

    def check(cond, msg):
        nonlocal failures
        if not cond:
            failures += 1
            print("FAIL:", msg)

    # ---- expf -----------------------------------------------------------
    def call_expf(x):
        rt.call(stubs["expf"], args=[], float_args=[x], timeout_s=5)
        return rt.threads[0].q[0] & 0xFFFFFFFF

    # edge cases
    for x in [0.0, 1.0, -1.0, 10.0, -10.0, 88.0, -87.0, -103.0, 88.722839, 88.72284, -103.97207]:
        xf = f32(x)
        got = u2f(call_expf(xf))
        try:
            exp = struct.unpack("<f", struct.pack("<f", math.exp(xf)))[0]
        except OverflowError:
            exp = float("inf")
        if math.isinf(exp):
            check(math.isinf(got) and got > 0, f"expf({xf}) = {got!r} expected {exp!r}")
        else:
            rel = abs(got - exp) / max(abs(exp), 1e-38)
            check(rel < 2e-7, f"expf({xf}) = {got!r} expected {exp!r} rel={rel:.2e}")
    got = u2f(call_expf(100.0))
    check(math.isinf(got) and got > 0, f"expf(100) = {got!r}")
    got = u2f(call_expf(-200.0))
    check(got == 0.0, f"expf(-200) = {got!r}")
    got = u2f(call_expf(float("nan")))
    check(math.isnan(got), f"expf(nan) = {got!r}")
    got = u2f(call_expf(float("inf")))
    check(math.isinf(got) and got > 0, f"expf(inf) = {got!r}")
    got = u2f(call_expf(float("-inf")))
    check(got == 0.0, f"expf(-inf) = {got!r}")

    rng = random.Random(1234)
    worst = 0.0
    for _ in range(n_expf):
        x = f32(rng.uniform(-103.9, 88.7))
        bits = call_expf(x)
        got = u2f(bits)
        exp = struct.unpack("<f", struct.pack("<f", math.exp(x)))[0]
        if exp == 0.0:
            check(got == 0.0, f"expf({x}) underflow got {got!r}")
            continue
        rel = abs(got - exp) / abs(exp)
        worst = max(worst, rel)
        if rel > 2e-7:
            check(False, f"expf({x}): got {got!r} ({bits:#x}) exp {exp!r} rel={rel:.2e}")
            if failures > 10:
                break
    print(f"expf: {n_expf} random values, worst rel error {worst:.3e}")
    # dense sweep of a few million values would be slow through call(); sweep 2000 points near 0
    for i in range(-1000, 1001):
        x = f32(i * 0.001)
        got = u2f(call_expf(x))
        exp = struct.unpack("<f", struct.pack("<f", math.exp(x)))[0]
        rel = abs(got - exp) / abs(exp)
        if rel > 2e-7:
            check(False, f"expf({x}): got {got!r} exp {exp!r} rel={rel:.2e}")
            break

    # ---- sincosf ---------------------------------------------------------
    sin_ptr = rt.alloc(16)
    cos_ptr = rt.alloc(16)

    def call_sincosf(x):
        rt.call(stubs["sincosf"], args=[sin_ptr, cos_ptr], float_args=[x], timeout_s=5)
        s = struct.unpack("<f", rt.uc.mem_read(sin_ptr, 4))[0]
        c = struct.unpack("<f", rt.uc.mem_read(cos_ptr, 4))[0]
        return s, c

    worst_s = worst_c = 0.0
    for x0 in [0.0, 1e-8, -1e-8, 0.5, -0.5, 1.0, math.pi / 2, math.pi, 3 * math.pi / 2,
               2 * math.pi, -math.pi / 4, 10.0, -10.0, 100.0, -1000.0, 12345.678, 1e5, 1e6]:
        x = f32(x0)
        s, c = call_sincosf(x)
        es = struct.unpack("<f", struct.pack("<f", math.sin(x)))[0]
        ec = struct.unpack("<f", struct.pack("<f", math.cos(x)))[0]
        err = max(abs(s - es), abs(c - ec))
        check(err < 1e-5, f"sincosf({x}): got ({s!r},{c!r}) exp ({es!r},{ec!r}) err={err:.2e}")
    for _ in range(n_sincos):
        x = f32(rng.uniform(-10000.0, 10000.0))
        s, c = call_sincosf(x)
        es = struct.unpack("<f", struct.pack("<f", math.sin(x)))[0]
        ec = struct.unpack("<f", struct.pack("<f", math.cos(x)))[0]
        worst_s = max(worst_s, abs(s - es))
        worst_c = max(worst_c, abs(c - ec))
        if abs(s - es) > 1e-5 or abs(c - ec) > 1e-5:
            check(False, f"sincosf({x}): got ({s!r},{c!r}) exp ({es!r},{ec!r})")
            break
    print(f"sincosf: {n_sincos} random values in [-1e4,1e4], worst abs error sin={worst_s:.2e} cos={worst_c:.2e}")

    # ---- sinf / cosf / powf ---------------------------------------------
    def call_f1(name, x):
        rt.call(stubs[name], float_args=[x], timeout_s=5)
        return struct.unpack("<f", struct.pack("<I", rt.threads[0].q[0] & 0xFFFFFFFF))[0]

    worst_sf = worst_cf = 0.0
    for x in [0.0, 0.5, -0.5, 1.5707963, 3.1415926, 6.283185, 1e4, -1e4] + \
             [struct.unpack("<f", struct.pack("<f", rng.uniform(-1e4, 1e4)))[0] for _ in range(n_sincos // 4)]:
        xf = struct.unpack("<f", struct.pack("<f", x))[0]
        gs, gc = call_f1("sinf", xf), call_f1("cosf", xf)
        es = struct.unpack("<f", struct.pack("<f", math.sin(xf)))[0]
        ec = struct.unpack("<f", struct.pack("<f", math.cos(xf)))[0]
        worst_sf = max(worst_sf, abs(gs - es))
        worst_cf = max(worst_cf, abs(gc - ec))
        check(abs(gs - es) < 1e-5 and abs(gc - ec) < 1e-5,
              f"sinf/cosf({xf}): got ({gs!r},{gc!r}) exp ({es!r},{ec!r})")
    # sinf/cosf of +/-inf must be NaN
    for x in [float("inf"), float("-inf")]:
        check(math.isnan(call_f1("sinf", x)) and math.isnan(call_f1("cosf", x)),
              f"sinf/cosf({x}) must be NaN")
    print(f"sinf/cosf: worst abs error sin={worst_sf:.2e} cos={worst_cf:.2e}")

    def call_powf(x, y):
        rt.call(stubs["powf"], float_args=[x, y], timeout_s=5)
        return struct.unpack("<f", struct.pack("<I", rt.threads[0].q[0] & 0xFFFFFFFF))[0]

    worst_p = 0.0
    pow_cases = [(2.0, 3.0), (0.5, -2.0), (2.0, 0.0), (1.0, float("nan")),
                 (-2.0, 3.0), (-2.0, 2.0), (-2.0, 2.5), (0.0, 2.0),
                 (0.0, -2.0), (1e-30, 2.0), (1e30, 0.5), (2.0, 100.0)]
    for _ in range(n_sincos // 4):
        pow_cases.append((struct.unpack("<f", struct.pack("<f", 10 ** rng.uniform(-38, 38)))[0],
                          struct.unpack("<f", struct.pack("<f", rng.uniform(-120, 120)))[0]))
    for x, y in pow_cases:
        xf, yf = struct.unpack("<f", struct.pack("<f", x))[0], struct.unpack("<f", struct.pack("<f", y))[0]
        got = call_powf(xf, yf)
        try:
            want = struct.unpack("<f", struct.pack("<f", math.pow(xf, yf)))[0]
        except (OverflowError, ValueError):
            want = float("nan") if (xf < 0 or (xf == 0 and yf < 0)) and not math.isnan(yf) and xf < 0 else None
        if want is None:
            check(math.isinf(got), f"powf({xf},{yf}) = {got!r}, want inf")
        elif math.isnan(want):
            check(math.isnan(got), f"powf({xf},{yf}) = {got!r}, want NaN")
        elif math.isinf(want):
            check(got == want, f"powf({xf},{yf}) = {got!r}, want {want!r}")
        else:
            rel = abs(got - want) / max(abs(want), 1e-38)
            worst_p = max(worst_p, rel)
            check(rel < 3e-6, f"powf({xf},{yf}) = {got!r}, want {want!r}, rel={rel:.2e}")
    print(f"powf: {len(pow_cases)} cases, worst relative error {worst_p:.2e}")

    # ---- memory / string routines ---------------------------------------
    def call_mem(name, *args):
        return rt.call(stubs[name], args=list(args), timeout_s=5)

    for n in [0, 1, 2, 7, 8, 9, 15, 16, 31, 64, 257, 1024, 4097]:
        dst = rt.alloc(max(n, 1) + 16)
        rt.uc.mem_write(dst, b"\xAA" * (n + 16))
        rc = call_mem("memset", dst, 0x1234565A, n)
        check(rc == dst, f"memset returned {rc:#x} != {dst:#x}")
        data = bytes(rt.uc.mem_read(dst, n + 16))
        check(data[:n] == bytes([0x5A]) * n, f"memset n={n} bad fill")
        check(data[n:] == b"\xAA" * 16, f"memset n={n} wrote past end")

        src = rt.alloc(max(n, 1) + 16)
        pattern = bytes((i * 37 + 11) & 0xFF for i in range(n + 16))
        rt.uc.mem_write(src, pattern)
        dst2 = rt.alloc(max(n, 1) + 16)
        rt.uc.mem_write(dst2, b"\x00" * (n + 16))
        rc = call_mem("memcpy", dst2, src, n)
        check(rc == dst2, f"memcpy returned {rc:#x} != {dst2:#x}")
        data = bytes(rt.uc.mem_read(dst2, n + 16))
        check(data[:n] == pattern[:n], f"memcpy n={n} bad copy")
        check(data[n:] == b"\x00" * 16, f"memcpy n={n} wrote past end")

    # memmove overlap: both directions, many distances
    for n in [1, 7, 8, 9, 33, 100]:
        for delta in [-40, -9, -8, -1, 1, 8, 9, 40]:
            total = n + 128
            buf = rt.alloc(total)
            base = buf + 48
            init = bytes((i * 13 + 5) & 0xFF for i in range(total))
            rt.uc.mem_write(buf, init)
            src = base
            dst = base + delta
            rc = call_mem("memmove", dst, src, n)
            check(rc == dst, f"memmove rc {rc:#x}")
            data = bytearray(rt.uc.mem_read(buf, total))
            expect = bytearray(init)
            # emulate memmove on bytearray
            src_i = src - buf
            dst_i = dst - buf
            chunk = bytes(expect[src_i:src_i + n])
            expect[dst_i:dst_i + n] = chunk
            check(data == expect, f"memmove n={n} delta={delta} mismatch")

    # slow path: sizes at or above each stub's threshold tail-call the Python
    # import thunk (host C-level copy, keeps the scheduler's yield ticks alive)
    big = 5000
    src_big = rt.alloc(big + 64)
    dst_big = rt.alloc(big + 64)
    pattern = bytes((i * 91 + 7) & 0xFF for i in range(big))
    rt.uc.mem_write(src_big, pattern)
    rt.uc.mem_write(dst_big, b"\x00" * (big + 64))
    before = rt.import_counts.get("memcpy", 0)
    rc = call_mem("memcpy", dst_big, src_big, big)
    check(rc == dst_big, f"large memcpy returned {rc:#x} != {dst_big:#x}")
    check(bytes(rt.uc.mem_read(dst_big, big)) == pattern, "large memcpy (slow path) bad copy")
    check(rt.import_counts.get("memcpy", 0) == before + 1, "large memcpy did not reach the Python thunk")
    before = rt.import_counts.get("memset", 0)
    rc = call_mem("memset", dst_big, 0x3C, big)
    check(rc == dst_big and bytes(rt.uc.mem_read(dst_big, big)) == b"\x3c" * big, "large memset (slow path) bad fill")
    check(rt.import_counts.get("memset", 0) == before + 1, "large memset did not reach the Python thunk")
    # just below the threshold still runs natively (no thunk call)
    before = rt.import_counts.get("memset", 0)
    call_mem("memset", dst_big, 0x11, 2047)
    check(rt.import_counts.get("memset", 0) == before, "memset(2047) should stay on the native path")
    # large overlapping memmove, both directions
    for delta in (-3, 3, -2048, 2048):
        total = big + 4096
        buf = rt.alloc(total)
        base = buf + 2048
        init = bytes((i * 13 + 5) & 0xFF for i in range(total))
        rt.uc.mem_write(buf, init)
        rc = call_mem("memmove", base + delta, base, big)
        data = bytes(rt.uc.mem_read(buf, total))
        expect = bytearray(init)
        chunk = bytes(expect[2048:2048 + big])
        expect[2048 + delta:2048 + delta + big] = chunk
        check(rc == base + delta and data == bytes(expect), f"large memmove delta={delta} mismatch")
    # large memcmp / strncmp take the slow path (n >= 1024)
    s_big = rt.alloc(big + 64)
    t_big = rt.alloc(big + 64)
    rt.uc.mem_write(s_big, pattern + b"\x00" * 64)
    rt.uc.mem_write(t_big, pattern + b"\x00" * 64)
    before = rt.import_counts.get("memcmp", 0)
    check(s32(call_mem("memcmp", s_big, t_big, big)) == 0, "large memcmp equal strings != 0")
    check(rt.import_counts.get("memcmp", 0) == before + 1, "large memcmp did not reach the Python thunk")
    rt.uc.mem_write(t_big + 4000, b"\x00")
    check(s32(call_mem("memcmp", s_big, t_big, big)) > 0, "large memcmp differing byte not detected")
    rt.uc.mem_write(t_big + 4000, bytes([pattern[4000]]))
    rt.uc.mem_write(s_big, b"a" * 2048 + b"\x00")
    rt.uc.mem_write(t_big, b"a" * 100 + b"b" + b"a" * 1947 + b"\x00")
    before = rt.import_counts.get("strncmp", 0)
    check(s32(call_mem("strncmp", s_big, t_big, 2048)) < 0, "large strncmp sign wrong")
    check(rt.import_counts.get("strncmp", 0) == before + 1, "large strncmp did not reach the Python thunk")

    # strlen / strcmp / strncmp / memcmp
    a_buf = rt.alloc(64)
    b_buf = rt.alloc(64)
    for sa, sb in [(b"", b""), (b"abc", b"abc"), (b"abc", b"abd"), (b"abd", b"abc"),
                   (b"abc", b"ab"), (b"ab", b"abc"), (b"hello world", b"hello there"),
                   (b"\xff\x01", b"\xff\x02")]:
        rt.uc.mem_write(a_buf, sa + b"\x00" * (64 - len(sa)))
        rt.uc.mem_write(b_buf, sb + b"\x00" * (64 - len(sb)))
        rc = call_mem("strlen", a_buf)
        check(rc == len(sa), f"strlen({sa!r}) = {rc}")
        rc = s32(call_mem("strcmp", a_buf, b_buf))
        check((rc == 0) == (sa == sb), f"strcmp({sa!r},{sb!r}) = {rc}")
        if sa != sb:
            # sign of result must match first differing byte comparison
            first_diff = next((i for i in range(min(len(sa), len(sb))) if sa[i] != sb[i]), None)
            if first_diff is not None:
                check((rc > 0) == (sa[first_diff] > sb[first_diff]), f"strcmp sign {sa!r} {sb!r} rc={rc}")
        for n in (0, 1, 2, 3, len(sa), len(sa) + 1):
            rc = s32(call_mem("strncmp", a_buf, b_buf, n))
            exp = 0 if sa[:n] == sb[:n] else (-1 if sa[:n] < sb[:n] else 1)
            check((rc > 0) - (rc < 0) == exp, f"strncmp({sa!r},{sb!r},{n}) = {rc} exp {exp}")
        for n in (0, 1, 2, 3, len(sa)):
            rc = s32(call_mem("memcmp", a_buf, b_buf, n))
            exp = 0 if sa[:n] == sb[:n] else (-1 if sa[:n] < sb[:n] else 1)
            check((rc > 0) - (rc < 0) == exp, f"memcmp({sa!r},{sb!r},{n}) = {rc} exp {exp}")

    # ---- AAPCS64 callee-saved registers must survive every stub ---------
    def call_raw(addr, args=None, float_args=None):
        rt.make_main_context(addr, list(args or []), float_args=float_args)
        m = rt.threads[0]
        for i in range(19, 29):
            m.regs[i] = 0x1111000000000000 + i
        for i in range(8, 16):
            m.q[i] = 0x2222000000000000 + i
        rt.stopped = False
        rt.yielded = False
        rt.restore_context(m)
        rt.uc.emu_start(addr, A.SENTINEL, timeout=5_000_000)
        rt.save_context(m, pc=rt.uc.reg_read(A.UC_ARM64_REG_PC))
        return m

    b1 = rt.alloc(64)
    b2 = rt.alloc(64)
    rt.uc.mem_write(b1, b"callee-save-check\x00")
    rt.uc.mem_write(b2, b"callee-save-check\x00")
    sp_ptr = rt.alloc(8)
    cp_ptr = rt.alloc(8)
    for nm, args, fa in [("memset", [b1, 0x41, 12], None), ("memcpy", [b2, b1, 12], None),
                         ("memmove", [b2, b1, 12], None), ("strlen", [b1], None),
                         ("strcmp", [b1, b2], None), ("strncmp", [b1, b2, 8], None),
                         ("memcmp", [b1, b2, 8], None), ("expf", [], [1.25]),
                         ("sincosf", [sp_ptr, cp_ptr], [1.25]), ("sinf", [], [1.25]),
                         ("cosf", [], [1.25]), ("powf", [], [2.0, 3.0])]:
        m = call_raw(stubs[nm], args, fa)
        for i in range(19, 29):
            check(m.regs[i] == 0x1111000000000000 + i, f"{nm} clobbered x{i}: {m.regs[i]:#x}")
        for i in range(8, 16):
            check(m.q[i] == 0x2222000000000000 + i, f"{nm} clobbered q{i}: {m.q[i]:#x}")

    # ---- verify the imports really resolve to the native stubs ----------
    lib_path = ROOT / "extracted" / "arm64" / "lib" / "arm64-v8a" / "libpayback3.so"
    if lib_path.exists():
        rt2 = A.Runtime(QuietLog(), verbose=False)
        # locate the GOT slot for expf / memcpy via relocations
        lib = rt2.lib
        name_by_sym = {i: s[0] for i, s in enumerate(lib.symbols)}
        resolved = {}
        for r_off, r_type, r_sym, r_add in lib.rela:
            if r_type in (1025, 1026, 257):
                nm = name_by_sym.get(r_sym, "")
                if nm in ("expf", "memcpy", "memset", "sincosf"):
                    val = struct.unpack("<Q", rt2.uc.mem_read(rt2.base + r_off, 8))[0]
                    resolved[nm] = val
        for nm, val in resolved.items():
            check(val == rt2.native_stubs[nm], f"GOT slot for {nm} = {val:#x}, expected native stub {rt2.native_stubs[nm]:#x}")
        print("GOT resolved:", {k: hex(v) for k, v in resolved.items()})
    else:
        print("GOT check skipped: extracted/ copy not present")

    # ---- verify no thunk hook fires for a native stub call --------------
    before = dict(rt.import_counts)
    for _ in range(1000):
        call_expf(0.5)
    check(not any(k == "expf" for k in rt.import_counts), "expf still counted in import_counts")

    # ---- default selection: libm hot spots + gated libc -------------------
    os.environ.pop("PB_NATIVE_STUBS", None)
    rt_def = A.Runtime(QuietLog(), verbose=False, load_lib=False)
    expected_default = {"expf", "sincosf", "sinf", "cosf", "powf",
                        "memset", "memcpy", "memmove", "strlen", "strcmp",
                        "strncmp", "memcmp", "pthread_getspecific"}
    check(set(rt_def.native_stubs) == expected_default,
          f"default native stub set is {sorted(rt_def.native_stubs)}")
    # every default libc stub must carry a yield thunk whose resume PC is set
    libm = {"expf", "sincosf", "sinf", "cosf", "powf"}
    check(set(rt_def._native_yields) == expected_default - libm,
          f"yield-gated stubs are {sorted(rt_def._native_yields)}")
    check(set(rt_def._yield_bodies) == expected_default - libm,
          "yield bodies not wired for all gated stubs")

    # ---- native pthread_getspecific uses the guest specific table -------
    key, val = 0x4028, 0x1122334455667788
    rt_def.cur.specific[key] = val
    rt_def.wr64(A._specific_slot(rt_def.cur, key), val)
    calls_before = rt_def.import_counts.get("pthread_getspecific", 0)
    rt_def.call(rt_def.native_stubs["pthread_getspecific"], args=[key], timeout_s=5)
    check(rt_def.threads[0].regs[0] == val,
          "native pthread_getspecific returned the wrong value")
    check(rt_def.import_counts.get("pthread_getspecific", 0) == calls_before,
          "native pthread_getspecific fast path hit the Python thunk")

    # Per-thread isolation: a second thread must see its own slot.
    t2 = rt_def.new_thread(0x1000, name="tls-test")
    rt_def.wr64(A._specific_slot(t2, key), 0xCAFEBABE)
    rt_def.uc.reg_write(A.UC_ARM64_REG_TPIDR_EL0, t2.tls)
    rt_def.uc.reg_write(A.UC_ARM64_REG_X0, key)
    rt_def.uc.reg_write(A.UC_ARM64_REG_LR, A.SENTINEL)
    rt_def.uc.emu_start(rt_def.native_stubs["pthread_getspecific"], A.SENTINEL, count=64)
    check(rt_def.uc.reg_read(A.UC_ARM64_REG_X0) == 0xCAFEBABE,
          "native pthread_getspecific did not use tpidr_el0 per-thread table")
    rt_def.uc.reg_write(A.UC_ARM64_REG_TPIDR_EL0, rt_def.cur.tls)

    # ---- yield gate: fires every 512 calls, preserves x0 and arguments ----
    # Initialize the shared counter to 2 so the second call decrements it to 0
    # and must yield; verify the counter reloads to 512 and memcpy still
    # completes with x0 intact.
    dst = rt.alloc(16)
    src = rt.alloc(16)
    rt.uc.mem_write(src, b"abcdefgh" * 2)
    rt.uc.mem_write(A.YIELD_COUNTER_ADDR, struct.pack("<I", 2))
    for _ in range(2):
        rt.call(rt.native_stubs["memcpy"], args=[dst, src, 16], timeout_s=5)
    yield_hits = [n for (k, n) in rt.thunks if k == "yield"]
    check(rt.uc.mem_read(A.YIELD_COUNTER_ADDR, 4) == struct.pack("<I", 512),
          "yield counter did not reload to 512")
    check(rt.threads[0].regs[0] == dst, "yield gate clobbered x0 (dst)")
    check(bytes(rt.uc.mem_read(dst, 16)) == b"abcdefgh" * 2,
          "memcpy across a yield gate produced wrong data")
    check(yield_hits, "no yield thunk was registered")
    print("yield gate: counter reload, x0 survival and memcpy OK")

    os.environ["PB_NO_NATIVE_STUBS"] = "1"
    rt_off = A.Runtime(QuietLog(), verbose=False, load_lib=False)
    check(not rt_off.native_stubs, "PB_NO_NATIVE_STUBS=1 did not disable all stubs")
    os.environ.pop("PB_NO_NATIVE_STUBS", None)

    if failures:
        print(f"NATIVE STUBS SELFTEST FAILED: {failures} failure(s)")
        return 1
    print("NATIVE STUBS SELFTEST PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
