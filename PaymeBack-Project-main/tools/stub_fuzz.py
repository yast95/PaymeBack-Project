"""Differential fuzz harness for runtime/arm64_stubs.py.

Compares every native aarch64 stub against Python reference semantics over
randomized inputs, checks AAPCS64 callee-saved registers (x19-x28, q8-q15),
exercises the large-size slow-path boundary and the cooperative yield gate.
Needs only requirements.txt (Unicorn) — no local copy of the title.

Run: python tools/stub_fuzz.py [iterations]
"""
from __future__ import annotations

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


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def ref_expf(x):
    x = f32(x)
    try:
        return struct.unpack("<I", struct.pack("<f", math.exp(x)))[0] & 0xFFFFFFFF
    except OverflowError:
        return 0x7F800000
    except ValueError:
        return 0x7FC00000


def ref_sincosf(x):
    x = f32(x)
    try:
        s = struct.unpack("<I", struct.pack("<f", math.sin(x)))[0] & 0xFFFFFFFF
        c = struct.unpack("<I", struct.pack("<f", math.cos(x)))[0] & 0xFFFFFFFF
        return s, c
    except ValueError:
        return 0x7FC00000, 0x7FC00000


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 400
    os.environ["PB_NATIVE_STUBS"] = "all"
    rt = A.Runtime(QuietLog(), verbose=False, load_lib=False)
    stubs = rt.native_stubs
    rng = random.Random(20261223)
    failures = 0
    checks = 0

    def check(cond, msg):
        nonlocal failures
        if not cond:
            failures += 1
            if failures <= 20:
                print("FAIL:", msg)

    def call_stub(addr, args=None, float_args=None):
        """Call a stub with randomized callee-saved registers, return (thread, saved)."""
        rt.make_main_context(addr, list(args or []), float_args=float_args)
        m = rt.threads[0]
        xv = {r: rng.getrandbits(64) for r in range(19, 29)}
        qv = {r: rng.getrandbits(128) for r in range(8, 16)}
        for r, v in xv.items():
            m.regs[r] = v
        for r, v in qv.items():
            m.q[r] = v
        rt.stopped = False
        rt.yielded = False
        rt.restore_context(m)
        rt.uc.emu_start(addr, A.SENTINEL, timeout=5_000_000)
        # The cooperative yield gate may stop emulation at the stub body; resume
        # exactly as the runtime's scheduler does until the stub returns.
        while rt.yielded:
            rt.yielded = False
            rt.restore_context(m)
            rt.uc.emu_start(m.pc, A.SENTINEL, timeout=5_000_000)
        rt.save_context(m, pc=rt.uc.reg_read(A.UC_ARM64_REG_PC))
        for r, v in xv.items():
            check(m.regs[r] == v, f"{addr:#x}: x{r} clobbered {m.regs[r]:#x} != {v:#x}")
        for r, v in qv.items():
            check(m.q[r] == v, f"{addr:#x}: q{r} clobbered")
        return m

    # ---- expf -----------------------------------------------------------
    special = [0.0, -0.0, 1.0, -1.0, 88.722839, 88.72284, -103.97207, -103.97208,
               float("inf"), float("-inf"), float("nan"), 1e-30, 1e-45]
    for x in special + [f32(rng.uniform(-104.0, 89.0)) for _ in range(n)]:
        xv = f32(x)
        m = call_stub(stubs["expf"], float_args=[xv])
        got = m.q[0] & 0xFFFFFFFF
        want = ref_expf(xv)
        if want == 0x7F800000:
            check(got == want, f"expf({xv}) = {got:#x}, want +inf")
        elif want == 0x7FC00000:
            check((got & 0x7FC00000) == 0x7FC00000, f"expf({xv}) = {got:#x}, want NaN")
        else:
            g = struct.unpack("<f", struct.pack("<I", got))[0]
            w = struct.unpack("<f", struct.pack("<I", want))[0]
            rel = abs(g - w) / max(abs(w), 1e-38)
            check(rel < 2e-6, f"expf({xv}) = {g!r}, want {w!r}, rel={rel:.2e}")
        checks += 1
    print(f"expf: {n + len(special)} cases OK")

    # ---- sincosf --------------------------------------------------------
    sinp = rt.alloc(16)
    cosp = rt.alloc(16)
    for x in [0.0, -0.0, 0.5, -0.5, 1.5707963, 3.1415926, 6.283185, 1e4, -1e4,
              float("nan"), float("inf")] + [f32(rng.uniform(-1e4, 1e4)) for _ in range(n // 2)]:
        xv = f32(x)
        call_stub(stubs["sincosf"], args=[sinp, cosp], float_args=[xv])
        got_s = struct.unpack("<I", rt.uc.mem_read(sinp, 4))[0]
        got_c = struct.unpack("<I", rt.uc.mem_read(cosp, 4))[0]
        want_s, want_c = ref_sincosf(xv)
        if want_s == 0x7FC00000:
            check((got_s & 0x7FC00000) == 0x7FC00000, f"sincosf({xv}) sin NaN")
        else:
            gs = struct.unpack("<f", struct.pack("<I", got_s))[0]
            ws = struct.unpack("<f", struct.pack("<I", want_s))[0]
            check(abs(gs - ws) < 2e-5, f"sincosf({xv}) sin {gs} != {ws}")
        if want_c == 0x7FC00000:
            check((got_c & 0x7FC00000) == 0x7FC00000, f"sincosf({xv}) cos NaN")
        else:
            gc = struct.unpack("<f", struct.pack("<I", got_c))[0]
            wc = struct.unpack("<f", struct.pack("<I", want_c))[0]
            check(abs(gc - wc) < 2e-5, f"sincosf({xv}) cos {gc} != {wc}")
        checks += 1
    print(f"sincosf: {n // 2 + 11} cases OK")

    # ---- sinf / cosf (reuse sincosf via bl) -----------------------------
    for fname, ref in (("sinf", math.sin), ("cosf", math.cos)):
        for x in [0.0, -0.0, 0.5, -0.5, 1.5707963, 3.1415926, 6.283185,
                  1e4, -1e4, float("nan"), float("inf"), float("-inf")] \
                + [f32(rng.uniform(-1e4, 1e4)) for _ in range(n // 2)]:
            xv = f32(x)
            m = call_stub(stubs[fname], float_args=[xv])
            got = m.q[0] & 0xFFFFFFFF
            try:
                w = struct.unpack("<I", struct.pack("<f", ref(xv)))[0]
            except ValueError:
                w = 0x7FC00000
            if (w & 0x7FC00000) == 0x7FC00000:
                check((got & 0x7FC00000) == 0x7FC00000, f"{fname}({xv}) = {got:#x}, want NaN")
            else:
                g = struct.unpack("<f", struct.pack("<I", got))[0]
                wf = struct.unpack("<f", struct.pack("<I", w))[0]
                check(abs(g - wf) < 2e-5, f"{fname}({xv}) = {g}, want {wf}")
            checks += 1
        print(f"{fname}: {n // 2 + 12} cases OK")

    # ---- powf ----------------------------------------------------------
    for x, y in [(2.0, 3.0), (0.5, -2.0), (1.0, float("nan")), (2.0, 0.0),
                 (0.0, 2.0), (0.0, -2.0), (float("nan"), 2.0), (-2.0, 3.0),
                 (-2.0, 2.0), (-2.0, 2.5), (-1.0, 3.0), (-1.0, 2.0),
                 (1e-30, 2.0), (1e30, 0.5), (2.0, 100.0)] \
                + [(f32(10 ** rng.uniform(-38, 38)), f32(rng.uniform(-120, 120)))
                   for _ in range(n)]:
        xv, yv = f32(x), f32(y)
        m = call_stub(stubs["powf"], float_args=[xv, yv])
        got = m.q[0] & 0xFFFFFFFF
        try:
            w = struct.unpack("<I", struct.pack("<f", math.pow(xv, yv)))[0]
        except (OverflowError, ValueError):
            w = None
        g = struct.unpack("<f", struct.pack("<I", got))[0]
        if w is None:
            check(math.isinf(g) or math.isnan(g), f"powf({xv},{yv}) = {g}, want inf/nan")
        elif (w & 0x7FC00000) == 0x7FC00000:
            check((got & 0x7FC00000) == 0x7FC00000, f"powf({xv},{yv}) = {got:#x}, want NaN")
        elif (w & 0x7F800000) == 0x7F800000:
            check(got == w, f"powf({xv},{yv}) = {got:#x}, want {w:#x}")
        else:
            wf = struct.unpack("<f", struct.pack("<I", w))[0]
            rel = abs(g - wf) / max(abs(wf), 1e-38)
            check(rel < 3e-6, f"powf({xv},{yv}) = {g}, want {wf}, rel={rel:.2e}")
        checks += 1
    print(f"powf: {n + 15} cases OK")

    # ---- memory / string stubs -----------------------------------------
    size_pool = ([0, 1, 2, 3, 7, 8, 9, 15, 16, 63, 64, 255, 256]
                 + [1023, 1024, 1025, 2047, 2048, 2049, 4096, 8192]
                 + [rng.randint(0, 500) for _ in range(20)])
    # Two disjoint 64 KB regions so memcpy/memmove references never overlap.
    reg_a = rt.alloc(65536)
    reg_b = rt.alloc(65536)
    src = bytes(rng.getrandbits(8) for _ in range(65536))
    for name in ("memset", "memcpy", "memmove", "strcmp", "strncmp", "memcmp", "strlen"):
        for i in range(n):
            size = rng.choice(size_pool)
            off_a = rng.randint(0, 40000)
            off_b = rng.randint(0, 40000)
            a, b = reg_a + off_a, reg_b + off_b
            val = rng.randint(0, 255)
            rt.uc.mem_write(reg_b, src)
            if name == "memset":
                m = call_stub(stubs[name], args=[a, val, size])
                got = bytes(rt.uc.mem_read(a, size))
                want = bytes([val & 0xFF]) * size
                check(got == want, f"memset: data mismatch size={size}")
            elif name in ("memcpy", "memmove"):
                m = call_stub(stubs[name], args=[a, b, size])
                got = bytes(rt.uc.mem_read(a, size))
                want = src[off_b:off_b + size]
                check(got == want, f"{name}: data mismatch size={size}")
            elif name == "strlen":
                body = bytes((v or 1) for v in src[off_b:off_b + size]) + b"\x00"
                rt.uc.mem_write(b, body)
                m = call_stub(stubs[name], args=[b])
                want = len(body) - 1
                check(m.regs[0] == want, f"strlen: got {m.regs[0]}, want {want}")
            else:
                s1 = bytearray(src[off_b:off_b + size])
                l1 = rng.randint(0, min(size, 32))
                s1 = s1[:l1] + b"\x00" + bytes(rng.getrandbits(8) for _ in range(8))
                s2 = bytearray(s1)
                if rng.random() < 0.5 and l1 > 0:
                    idx = rng.randint(0, l1 - 1)
                    s2[idx] = (s2[idx] + rng.randint(1, 255)) & 0xFF
                rt.uc.mem_write(a, bytes(s1))
                rt.uc.mem_write(b, bytes(s2))
                if name == "strcmp":
                    m = call_stub(stubs[name], args=[a, b])
                    x = y = 0
                    while s1[x] == s2[y] and s1[x] != 0:
                        x += 1; y += 1
                    want = (s1[x] - s2[y]) & 0xFFFFFFFF
                elif name == "strncmp":
                    m = call_stub(stubs[name], args=[a, b, size])
                    want = 0
                    for k in range(size):
                        if s1[k] != s2[k] or s1[k] == 0:
                            want = (s1[k] - s2[k]) & 0xFFFFFFFF
                            break
                else:  # memcmp: compare raw bytes across the full size
                    raw1 = src[off_b:off_b + size]
                    raw2 = bytearray(raw1)
                    if rng.random() < 0.5 and size > 0:
                        idx = rng.randint(0, size - 1)
                        raw2[idx] = (raw2[idx] + rng.randint(1, 255)) & 0xFF
                    rt.uc.mem_write(a, raw1)
                    rt.uc.mem_write(b, bytes(raw2))
                    m = call_stub(stubs[name], args=[a, b, size])
                    want = 0
                    for k in range(size):
                        if raw1[k] != raw2[k]:
                            want = (raw1[k] - raw2[k]) & 0xFFFFFFFF
                            break
                # C strcmp/memcmp/strncmp only promise the sign, not magnitude.
                got = m.regs[0] & 0xFFFFFFFF
                got_sign = (got > 0) - (got >= (1 << 31))
                want_sign = (want > 0) - (want >= (1 << 31))
                check(got_sign == want_sign, f"{name}: got {got:#x}, want {want:#x}, size={size}")
            checks += 1
        print(f"{name}: {n} cases OK")

    # ---- overlapping memmove (forward and backward) ---------------------
    ov = rt.alloc(4096)
    for i in range(100):
        size = rng.randint(1, 512)
        d = rng.randint(0, 2048)
        s = rng.randint(0, 2048)
        payload = bytes(rng.getrandbits(8) for _ in range(4096))
        rt.uc.mem_write(ov, payload)
        ref = bytearray(payload)
        ref[d:d + size] = payload[s:s + size]
        call_stub(stubs["memmove"], args=[ov + d, ov + s, size])
        got = bytes(rt.uc.mem_read(ov + d, size))
        check(got == bytes(ref[d:d + size]), f"overlap memmove d={d} s={s} size={size}")
        checks += 1
    print("overlapping memmove: 100 cases OK")

    # ---- yield gate with randomized counter -----------------------------
    dst = rt.alloc(4096)
    srcp = rt.alloc(4096)
    payload = bytes(rng.getrandbits(8) for _ in range(4096))
    rt.uc.mem_write(srcp, payload)
    for k in range(12):
        cnt = rng.randint(1, 300)
        rt.uc.mem_write(A.YIELD_COUNTER_ADDR, struct.pack("<I", cnt))
        calls = rng.randint(1, 260)
        for _ in range(calls):
            rt.call(stubs["memcpy"], args=[dst, srcp, rng.randint(0, 1024)], timeout_s=5)
        check(bytes(rt.uc.mem_read(dst, 64)) == payload[:64], f"yield fuzz {k}: data mismatch")
        checks += 1
    print("yield gate: 12 randomized counter/call sequences OK")

    if failures:
        print(f"STUB FUZZ FAILED: {failures} failure(s) out of {checks} checks")
        return 1
    print(f"STUB FUZZ PASSED: {checks} checks, 0 failures")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
