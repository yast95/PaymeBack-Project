"""Native aarch64 stubs for the hottest imported libc/libm symbols.

The runtime normally routes every imported function through a Python hook on
the thunk page (``Runtime._hook_thunk``). That is fine for a few thousand calls
but the engine executes millions of calls to a handful of libc/libm functions
(``expf`` alone is ~8 M calls per session), and each one costs a full
Python/Unicorn round-trip.

This module assembles small aarch64 routines directly into guest memory at a
mapped, unhooked region.  ``Runtime.load_elf`` resolves those imports straight
to the native code, so the calls execute inside Unicorn's TCG engine with no
Python involvement at all.

Everything here is plain AArch64 integer/scalar-FP code assembled by hand; the
selftest (``.tmp/native_stubs_selftest.py``) checks each routine against the
Python reference implementations and disassembles the generated code with
capstone.
"""
from __future__ import annotations

import math
import struct

MASK64 = 0xFFFFFFFFFFFFFFFF

# Condition codes
EQ, NE, CS, CC, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE = range(14)

# Register helpers -----------------------------------------------------------
XZR = 31
SP = 31
WZR = 31


class Asm:
    """Minimal AArch64 assembler (only the instructions the stubs need)."""

    def __init__(self) -> None:
        self.code: list[int] = []
        self.labels: dict[str, int] = {}
        self.fixups: list[tuple[int, str, str]] = []
        self.pool: list[tuple[str, str, float | int]] = []

    # -- infrastructure ----------------------------------------------------
    def emit(self, word: int) -> int:
        self.code.append(word & 0xFFFFFFFF)
        return len(self.code) - 1

    def label(self, name: str) -> None:
        self.labels[name] = len(self.code)

    def _branch(self, kind: str, label: str, word: int) -> None:
        idx = self.emit(word)
        self.fixups.append((idx, kind, label))

    def pool_d(self, value: float) -> str:
        label = f"__lit_d{len(self.pool)}"
        self.pool.append((label, "d", value))
        return label

    def pool_s(self, value: float) -> str:
        label = f"__lit_s{len(self.pool)}"
        self.pool.append((label, "s", value))
        return label

    def pool_q(self, value: int) -> str:
        label = f"__lit_q{len(self.pool)}"
        self.pool.append((label, "q", value))
        return label

    def assemble(self, base: int = 0) -> bytes:
        code = list(self.code)
        if len(code) % 2:
            code.append(0xD503201F)  # NOP, keeps the literal pool 8-byte aligned
        labels = dict(self.labels)
        for label, kind, value in self.pool:
            if kind == "d" and len(code) % 2:
                code.append(0xD503201F)  # NOP padding for 8-byte literal alignment
            labels[label] = len(code)
            self.labels[label] = len(code)
            if kind == "d":
                lo, hi = struct.unpack("<II", struct.pack("<d", float(value)))
                code.extend((lo, hi))
            elif kind == "s":
                code.append(struct.unpack("<I", struct.pack("<f", float(value)))[0])
            elif kind == "q":
                lo, hi = struct.unpack("<II", struct.pack("<Q", int(value) & MASK64))
                code.extend((lo, hi))
        for idx, kind, label in self.fixups:
            delta = labels[label] - idx
            if kind == "b":
                code[idx] |= delta & 0x3FFFFFF
            elif kind in ("bc", "cbz", "lit"):
                code[idx] |= (delta & 0x7FFFF) << 5
            else:
                raise ValueError(f"unknown fixup kind {kind}")
        return b"".join(struct.pack("<I", w) for w in code)

    # -- integer instructions ---------------------------------------------
    def ret(self) -> None:
        self.emit(0xD65F03C0)

    def nop(self) -> None:
        self.emit(0xD503201F)

    def movz_x(self, rd: int, imm16: int, shift: int = 0) -> None:
        self.emit(0xD2800000 | ((shift // 16) << 21) | ((imm16 & 0xFFFF) << 5) | rd)

    def movk_x(self, rd: int, imm16: int, shift: int = 0) -> None:
        self.emit(0xF2800000 | ((shift // 16) << 21) | ((imm16 & 0xFFFF) << 5) | rd)

    def movz_w(self, rd: int, imm16: int, shift: int = 0) -> None:
        self.emit(0x52800000 | ((shift // 16) << 21) | ((imm16 & 0xFFFF) << 5) | rd)

    def mov_x(self, rd: int, rm: int) -> None:  # ORR Xd, XZR, Xm
        self.emit(0xAA0003E0 | (rm << 16) | rd)

    def mov_w(self, rd: int, rm: int) -> None:  # ORR Wd, WZR, Wm
        self.emit(0x2A0003E0 | (rm << 16) | rd)

    def and_w_imm(self, rd: int, rn: int, mask: int) -> None:
        # Logical immediate for a low-bits run (1, 3, 0xff, ...) in a 32-bit register.
        ones = bin(mask).count("1")
        if mask != (1 << ones) - 1 or ones == 0 or ones >= 32:
            raise ValueError(f"unsupported AND mask {mask:#x}")
        self.emit(0x12000000 | ((ones - 1) << 10) | (rn << 5) | rd)

    def add_imm_x(self, rd: int, rn: int, imm: int) -> None:
        self.emit(0x91000000 | ((imm & 0xFFF) << 10) | (rn << 5) | rd)

    def sub_imm_x(self, rd: int, rn: int, imm: int) -> None:
        self.emit(0xD1000000 | ((imm & 0xFFF) << 10) | (rn << 5) | rd)

    def cmp_imm_x(self, rn: int, imm: int) -> None:  # SUBS XZR, Xn, #imm
        self.emit(0xF1000000 | ((imm & 0xFFF) << 10) | (rn << 5) | XZR)

    def subs_w_imm(self, rd: int, rn: int, imm: int) -> None:  # SUBS Wd, Wn, #imm
        self.emit(0x71000000 | ((imm & 0xFFF) << 10) | (rn << 5) | rd)

    def add_reg_x(self, rd: int, rn: int, rm: int) -> None:
        self.emit(0x8B000000 | (rm << 16) | (rn << 5) | rd)

    def sub_reg_x(self, rd: int, rn: int, rm: int) -> None:
        self.emit(0xCB000000 | (rm << 16) | (rn << 5) | rd)

    def cmp_reg_x(self, rn: int, rm: int) -> None:  # SUBS XZR, Xn, Xm
        self.emit(0xEB000000 | (rm << 16) | (rn << 5) | XZR)

    def cmp_reg_w(self, rn: int, rm: int) -> None:  # SUBS WZR, Wn, Wm
        self.emit(0x6B000000 | (rm << 16) | (rn << 5) | WZR)

    def sub_reg_w(self, rd: int, rn: int, rm: int) -> None:
        self.emit(0x4B000000 | (rm << 16) | (rn << 5) | rd)

    def add_reg_w(self, rd: int, rn: int, rm: int) -> None:
        self.emit(0x0B000000 | (rm << 16) | (rn << 5) | rd)

    def lsl_imm_x(self, rd: int, rn: int, shift: int) -> None:
        if shift == 0:
            self.mov_x(rd, rn)
            return
        immr = (64 - shift) & 63
        imms = 63 - shift
        self.emit(0xD3400000 | (immr << 16) | (imms << 10) | (rn << 5) | rd)

    def lsr_imm_x(self, rd: int, rn: int, shift: int) -> None:
        self.emit(0xD3400000 | (shift << 16) | (63 << 10) | (rn << 5) | rd)

    def lsr_imm_w(self, rd: int, rn: int, shift: int) -> None:
        self.emit(0x53000000 | (shift << 16) | (31 << 10) | (rn << 5) | rd)

    def mul_x(self, rd: int, rn: int, rm: int) -> None:
        self.emit(0x9B000000 | (rm << 16) | (31 << 10) | (rn << 5) | rd)

    def csel_x(self, rd: int, rn: int, rm: int, cond: int) -> None:
        self.emit(0x9A800000 | (rm << 16) | (cond << 12) | (rn << 5) | rd)

    # -- loads / stores ----------------------------------------------------
    def ldr_x(self, rt: int, rn: int, off: int = 0) -> None:
        self.emit(0xF9400000 | ((off // 8) << 10) | (rn << 5) | rt)

    def str_x(self, rt: int, rn: int, off: int = 0) -> None:
        self.emit(0xF9000000 | ((off // 8) << 10) | (rn << 5) | rt)

    def ldr_w(self, rt: int, rn: int, off: int = 0) -> None:
        self.emit(0xB9400000 | ((off // 4) << 10) | (rn << 5) | rt)

    def str_w(self, rt: int, rn: int, off: int = 0) -> None:
        self.emit(0xB9000000 | ((off // 4) << 10) | (rn << 5) | rt)

    def ldrb_w(self, rt: int, rn: int, off: int = 0) -> None:
        self.emit(0x39400000 | ((off & 0xFFF) << 10) | (rn << 5) | rt)

    def strb_w(self, rt: int, rn: int, off: int = 0) -> None:
        self.emit(0x39000000 | ((off & 0xFFF) << 10) | (rn << 5) | rt)

    def ldr_x_post(self, rt: int, rn: int, imm: int = 8) -> None:
        self.emit(0xF8400400 | ((imm & 0x1FF) << 12) | (rn << 5) | rt)

    def str_x_post(self, rt: int, rn: int, imm: int = 8) -> None:
        self.emit(0xF8000400 | ((imm & 0x1FF) << 12) | (rn << 5) | rt)

    def ldrb_w_post(self, rt: int, rn: int, imm: int = 1) -> None:
        self.emit(0x38400400 | ((imm & 0x1FF) << 12) | (rn << 5) | rt)

    def strb_w_post(self, rt: int, rn: int, imm: int = 1) -> None:
        self.emit(0x38000400 | ((imm & 0x1FF) << 12) | (rn << 5) | rt)

    def ldr_x_reg(self, rt: int, rn: int, rm: int) -> None:  # LDR Xt, [Xn, Xm]
        self.emit(0xF8606800 | (rm << 16) | (rn << 5) | rt)

    def str_x_reg(self, rt: int, rn: int, rm: int) -> None:  # STR Xt, [Xn, Xm]
        self.emit(0xF8206800 | (rm << 16) | (rn << 5) | rt)

    def ldrb_w_reg(self, rt: int, rn: int, rm: int) -> None:  # LDRB Wt, [Xn, Xm]
        self.emit(0x38606800 | (rm << 16) | (rn << 5) | rt)

    def strb_w_reg(self, rt: int, rn: int, rm: int) -> None:  # STRB Wt, [Xn, Xm]
        self.emit(0x38206800 | (rm << 16) | (rn << 5) | rt)

    def ldr_s(self, st: int, rn: int, off: int = 0) -> None:
        self.emit(0xBD400000 | ((off // 4) << 10) | (rn << 5) | st)

    def str_s(self, st: int, rn: int, off: int = 0) -> None:
        self.emit(0xBD000000 | ((off // 4) << 10) | (rn << 5) | st)

    # -- branches ----------------------------------------------------------
    def b(self, label: str) -> None:
        self._branch("b", label, 0x14000000)

    def bl(self, label: str) -> None:
        self._branch("b", label, 0x94000000)

    def b_cond(self, cond: int, label: str) -> None:
        self._branch("bc", label, 0x54000000 | (cond & 0xF))

    def cbz_x(self, rt: int, label: str) -> None:
        self._branch("cbz", label, 0xB4000000 | rt)

    def cbnz_x(self, rt: int, label: str) -> None:
        self._branch("cbz", label, 0xB5000000 | rt)

    def cbz_w(self, rt: int, label: str) -> None:
        self._branch("cbz", label, 0x34000000 | rt)

    def cbnz_w(self, rt: int, label: str) -> None:
        self._branch("cbz", label, 0x35000000 | rt)

    # -- scalar floating point --------------------------------------------
    def fmov_s_from_w(self, sd: int, wn: int) -> None:
        self.emit(0x1E270000 | (wn << 5) | sd)

    def fmov_w_from_s(self, wd: int, sn: int) -> None:
        self.emit(0x1E260000 | (sn << 5) | wd)

    def fmov_d_from_x(self, dd: int, xn: int) -> None:
        self.emit(0x9E670000 | (xn << 5) | dd)

    def fmov_x_from_d(self, xd: int, dn: int) -> None:
        self.emit(0x9E660000 | (dn << 5) | xd)

    def fmov_d(self, dd: int, dn: int) -> None:
        self.emit(0x1E604000 | (dn << 5) | dd)

    def fcvt_d_from_s(self, dd: int, sn: int) -> None:
        self.emit(0x1E22C000 | (sn << 5) | dd)

    def fcvt_s_from_d(self, sd: int, dn: int) -> None:
        self.emit(0x1E624000 | (dn << 5) | sd)

    def scvtf_d_from_x(self, dd: int, xn: int) -> None:
        self.emit(0x9E620000 | (xn << 5) | dd)

    def fcvtzs_x_from_d(self, xd: int, dn: int) -> None:
        self.emit(0x9E780000 | (dn << 5) | xd)

    def fcvtzs_w_from_d(self, wd: int, dn: int) -> None:
        self.emit(0x1E780000 | (dn << 5) | wd)

    def frintn_d(self, dd: int, dn: int) -> None:
        self.emit(0x1E644000 | (dn << 5) | dd)

    def fadd_d(self, dd: int, dn: int, dm: int) -> None:
        self.emit(0x1E602800 | (dm << 16) | (dn << 5) | dd)

    def fsub_d(self, dd: int, dn: int, dm: int) -> None:
        self.emit(0x1E603800 | (dm << 16) | (dn << 5) | dd)

    def fmul_d(self, dd: int, dn: int, dm: int) -> None:
        self.emit(0x1E600800 | (dm << 16) | (dn << 5) | dd)

    def fmadd_d(self, dd: int, dn: int, dm: int, da: int) -> None:  # Dd = Da + Dn*Dm
        self.emit(0x1F400000 | (dm << 16) | (da << 10) | (dn << 5) | dd)

    def fneg_d(self, dd: int, dn: int) -> None:
        self.emit(0x1E614000 | (dn << 5) | dd)

    def fabs_d(self, dd: int, dn: int) -> None:  # FABS Dd, Dn
        self.emit(0x1E60C000 | (dn << 5) | dd)

    def fmul_s(self, sd: int, sn: int, sm: int) -> None:
        self.emit(0x1E200800 | (sm << 16) | (sn << 5) | sd)

    def fadd_s(self, sd: int, sn: int, sm: int) -> None:
        self.emit(0x1E202800 | (sm << 16) | (sn << 5) | sd)

    def fcmp_d(self, dn: int, dm: int) -> None:
        self.emit(0x1E602000 | (dm << 16) | (dn << 5))

    def fcmp_d_zero(self, dn: int) -> None:
        self.emit(0x1E602008 | (dn << 5))

    def ldr_lit_d(self, dt: int, label: str) -> None:
        self._branch("lit", label, 0x5C000000 | dt)

    def ldr_lit_s(self, st: int, label: str) -> None:
        self._branch("lit", label, 0x1C000000 | st)

    def ldr_lit_x(self, rt: int, label: str) -> None:  # LDR Xt, label
        self._branch("lit", label, 0x58000000 | rt)

    def br(self, rn: int) -> None:
        self.emit(0xD61F0000 | (rn << 5))


# ---------------------------------------------------------------------------
# Stub routines
# ---------------------------------------------------------------------------

def _slow_check(a: Asm, threshold: int) -> None:
    """Route large calls to the Python import thunk instead of the TCG loop.

    Unicorn translates the stub's byte/8-byte copy loop instruction by
    instruction, so for buffers of a few KB and up it is much slower than the
    host's C-level memcpy/memset behind the Python thunk. Sending large sizes to
    the thunk also restores the cooperative time-slicing tick (every 512th
    import call) for threads that only loop over big copies. The thunk address
    is written into the stub's literal pool by the runtime; x16 is the AAPCS64
    intra-procedure-call scratch register, so clobbering it is safe and the
    argument registers are left untouched for the thunk.
    """
    slot = a.pool_q(0)
    a.slow_slot = slot
    a.cmp_imm_x(2, threshold)
    a.b_cond(CS, "slow")
    a.b("fast")
    a.label("slow")
    a.ldr_lit_x(16, slot)
    a.br(16)
    a.label("fast")


def _yield_gate(a: Asm, body_label: str, counter_addr: int, threshold: int = 512) -> None:
    """Cooperative-scheduler yield gate for TCG-native stubs.

    Native stubs run entirely in Unicorn's TCG engine, bypassing the Python
    import hook that drives the cooperative yield tick. Without a gate, a worker
    looping over small libc calls starves the other threads (in particular the
    asset streamer), stalling startup. This gate decrements a shared 32-bit
    counter at ``counter_addr`` and every ``threshold`` calls tail-branches to a
    per-stub Python thunk that yields the Unicorn thread.

    The tail ``br`` leaves LR untouched (it still holds the caller's return
    address), and the thunk saves the thread PC at ``body_label`` so resuming
    re-runs the copy. x16/x17 are AAPCS64 intra-procedure-call scratch regs.
    """
    slot_cnt = a.pool_q(counter_addr)
    slot_thunk = a.pool_q(0)
    a.yield_thunk_slot = slot_thunk
    a.yield_body_label = body_label
    a.ldr_lit_x(17, slot_cnt)      # x17 = &counter
    a.ldr_w(16, 17)                # w16 = counter
    a.subs_w_imm(16, 16, 1)        # w16 = counter - 1
    a.str_w(16, 17)                # store decremented counter
    a.b_cond(NE, body_label)       # fast path: not due yet
    a.movz_w(16, threshold)        # reload and yield
    a.str_w(16, 17)
    a.ldr_lit_x(16, slot_thunk)
    a.br(16)                       # tail-call the yield thunk (never falls through)


def _emit_memset(a: Asm, counter_addr: int) -> None:
    _slow_check(a, 2048)
    _yield_gate(a, "memset", counter_addr)
    a.label("memset")
    a.mov_x(3, 0)                 # x3 = dst (running pointer)
    a.cbz_x(2, "done")
    a.and_w_imm(1, 1, 0xFF)       # w1 = c & 0xff
    a.movz_x(5, 0x0101, 0)
    a.movk_x(5, 0x0101, 16)
    a.movk_x(5, 0x0101, 32)
    a.movk_x(5, 0x0101, 48)
    a.mul_x(4, 1, 5)              # x4 = byte replicated 8 times
    a.label("loop8")
    a.cmp_imm_x(2, 8)
    a.b_cond(LT, "tail")
    a.str_x_post(4, 3, 8)
    a.sub_imm_x(2, 2, 8)
    a.b("loop8")
    a.label("tail")
    a.cbz_x(2, "done")
    a.label("tloop")
    a.strb_w_post(4, 3, 1)
    a.sub_imm_x(2, 2, 1)
    a.cbnz_x(2, "tloop")
    a.label("done")
    a.ret()


def _emit_memmove(a: Asm, counter_addr: int) -> None:
    _slow_check(a, 2048)
    _yield_gate(a, "memmove", counter_addr)
    a.label("memmove")
    a.mov_x(3, 0)                 # x3 = dst
    a.cbz_x(2, "done")
    a.cmp_reg_x(0, 1)
    a.b_cond(LS, "forward")       # dst <= src: copy forward
    a.add_reg_x(4, 1, 2)          # x4 = src + n
    a.cmp_reg_x(0, 4)
    a.b_cond(CS, "forward")       # dst >= src + n: no overlap, forward is fine
    # overlapping and dst > src: copy backwards
    a.label("back8")
    a.cmp_imm_x(2, 8)
    a.b_cond(LT, "backtail")
    a.sub_imm_x(2, 2, 8)
    a.ldr_x_reg(4, 1, 2)
    a.str_x_reg(4, 3, 2)
    a.b("back8")
    a.label("backtail")
    a.cbz_x(2, "done")
    a.label("backbyte")
    a.sub_imm_x(2, 2, 1)
    a.ldrb_w_reg(4, 1, 2)
    a.strb_w_reg(4, 3, 2)
    a.cbnz_x(2, "backbyte")
    a.b("done")
    a.label("forward")
    a.label("f8")
    a.cmp_imm_x(2, 8)
    a.b_cond(LT, "ftail")
    a.ldr_x_post(4, 1, 8)
    a.str_x_post(4, 3, 8)
    a.sub_imm_x(2, 2, 8)
    a.b("f8")
    a.label("ftail")
    a.cbz_x(2, "done")
    a.label("fbyte")
    a.ldrb_w_post(4, 1, 1)
    a.strb_w_post(4, 3, 1)
    a.sub_imm_x(2, 2, 1)
    a.cbnz_x(2, "fbyte")
    a.label("done")
    a.ret()


def _emit_strlen(a: Asm, counter_addr: int) -> None:
    _yield_gate(a, "strlen", counter_addr)
    a.label("strlen")
    a.mov_x(2, 0)
    a.label("loop")
    a.ldrb_w_post(1, 0, 1)
    a.cbz_w(1, "done")
    a.b("loop")
    a.label("done")
    a.sub_reg_x(0, 0, 2)
    a.sub_imm_x(0, 0, 1)
    a.ret()


def _emit_strcmp(a: Asm, counter_addr: int) -> None:
    _yield_gate(a, "strcmp", counter_addr)
    a.label("strcmp")
    a.label("loop")
    a.ldrb_w_post(2, 0, 1)
    a.ldrb_w_post(3, 1, 1)
    a.cmp_reg_w(2, 3)
    a.b_cond(NE, "diff")
    a.cbnz_w(2, "loop")
    a.movz_w(0, 0)
    a.ret()
    a.label("diff")
    a.sub_reg_w(0, 2, 3)
    a.ret()


def _emit_strncmp(a: Asm, counter_addr: int) -> None:
    _slow_check(a, 1024)
    _yield_gate(a, "strncmp", counter_addr)
    a.label("strncmp")
    a.cbz_x(2, "eq")
    a.label("loop")
    a.ldrb_w_post(3, 0, 1)
    a.ldrb_w_post(4, 1, 1)
    a.cmp_reg_w(3, 4)
    a.b_cond(NE, "diff")
    a.cbz_w(3, "eq")
    a.sub_imm_x(2, 2, 1)
    a.cbnz_x(2, "loop")
    a.label("eq")
    a.movz_w(0, 0)
    a.ret()
    a.label("diff")
    a.sub_reg_w(0, 3, 4)
    a.ret()


def _emit_memcmp(a: Asm, counter_addr: int) -> None:
    _slow_check(a, 1024)
    _yield_gate(a, "memcmp", counter_addr)
    a.label("memcmp")
    a.cbz_x(2, "eq")
    a.label("loop")
    a.ldrb_w_post(3, 0, 1)
    a.ldrb_w_post(4, 1, 1)
    a.cmp_reg_w(3, 4)
    a.b_cond(NE, "diff")
    a.sub_imm_x(2, 2, 1)
    a.cbnz_x(2, "loop")
    a.label("eq")
    a.movz_w(0, 0)
    a.ret()
    a.label("diff")
    a.sub_reg_w(0, 3, 4)
    a.ret()


def _emit_expf(a: Asm, counter_addr: int = 0) -> None:
    """float expf(float x): double-precision 2^(x*log2e) with Cody-Waite-free scaling."""
    log2e = 1.0 / math.log(2.0)
    # Round-to-nearest overflow threshold: 2^128 * (1 - 2^-25)
    hi = math.log(3.4028235677973366e38)
    # Round-to-nearest underflow-to-zero threshold: 0.5 * FLT_TRUE_MIN = 2^-150
    lo = math.log(0.7006492321624085e-45)
    ln2 = math.log(2.0)
    # 2^r = sum (r*ln2)^k / k!
    coeffs = [ln2 ** k / math.factorial(k) for k in range(9)]  # c0..c8
    lit_hi = a.pool_d(hi)
    lit_lo = a.pool_d(lo)
    lit_log2e = a.pool_d(log2e)
    lit_one = a.pool_d(1.0)
    lit_inf = a.pool_s(float("inf"))
    lit_c = [a.pool_d(c) for c in coeffs]

    a.label("expf")
    a.fcvt_d_from_s(0, 0)         # d0 = (double)x
    a.ldr_lit_d(1, lit_hi)
    a.fcmp_d(0, 1)
    a.b_cond(GT, "inf")
    a.ldr_lit_d(2, lit_lo)
    a.fcmp_d(0, 2)
    a.b_cond(MI, "zero")          # MI: ordered less-than (false for NaN)
    a.ldr_lit_d(3, lit_log2e)
    a.fmul_d(3, 0, 3)             # d3 = y = x*log2e
    a.frintn_d(4, 3)              # d4 = n = round(y)
    a.fsub_d(5, 3, 4)             # d5 = r = y - n
    a.fcvtzs_x_from_d(4, 4)       # x4 = (int)n
    # Horner: p = c8; p = p*r + c7 ... p = p*r + 1
    a.ldr_lit_d(6, lit_c[8])
    for k in range(7, 0, -1):
        a.ldr_lit_d(7, lit_c[k])
        a.fmadd_d(6, 6, 5, 7)
    a.ldr_lit_d(7, lit_one)
    a.fmadd_d(6, 6, 5, 7)
    # 2^n via exponent bits: (0x3FF + n) << 52
    a.movz_x(5, 0x3FF)
    a.lsl_imm_x(5, 5, 52)
    a.lsl_imm_x(6 + 8, 4, 52)     # x14 = n << 52 (do not clobber x6? x6 is integer reg, fine)
    a.add_reg_x(5, 5, 14)
    a.fmov_d_from_x(7, 5)
    a.fmul_d(0, 6, 7)
    a.fcvt_s_from_d(0, 0)
    a.ret()
    a.label("inf")
    a.ldr_lit_s(0, lit_inf)
    a.ret()
    a.label("zero")
    a.movz_w(0, 0)
    a.fmov_s_from_w(0, 0)
    a.ret()


def _emit_sincosf(a: Asm, counter_addr: int = 0) -> None:
    """void sincosf(float x, float *sin, float *cos) (x0=sin, x1=cos, s0=x).

    Only d0-d7/d16-d31 are touched: d8-d15 are callee-saved in AAPCS64 and the
    caller (the engine) keeps live values in them.
    """
    pio2_1 = 1.57079632673412561417e+00   # 0x3FF921FB54400000
    pio2_1t = 6.07710050650619224932e-11  # 0x3DD0B4611A626331
    two_over_pi = 2.0 / math.pi
    s1 = -1.66666666666666324348e-01
    s2 = 8.33333333332248946124e-03
    s3 = -1.98412698298579493134e-04
    s4 = 2.75573137070700676789e-06
    s5 = -2.50507602534068634195e-08
    c1 = 4.16666666666666019037e-02
    c2 = -1.38888888888741095749e-03
    c3 = 2.48015872894767294178e-05
    c4 = -2.75573143513906633035e-07
    c5 = 2.08757232129817482790e-09
    c6 = -1.13596475577881948265e-11

    l_2pi = a.pool_d(two_over_pi)
    l_p1 = a.pool_d(pio2_1)
    l_p1t = a.pool_d(pio2_1t)
    l_s = [a.pool_d(v) for v in (s1, s2, s3, s4, s5)]
    l_c = [a.pool_d(v) for v in (c1, c2, c3, c4, c5, c6)]
    l_nhalf = a.pool_d(-0.5)
    l_one = a.pool_d(1.0)
    l_big = a.pool_d(1e30)        # > FLT_MAX: catches +/-inf (NaN stays unordered)
    l_qnan = a.pool_s(float("nan"))

    a.label("sincosf")
    a.fcvt_d_from_s(0, 0)         # d0 = (double)x
    a.fabs_d(1, 0)
    a.ldr_lit_d(2, l_big)
    a.fcmp_d(1, 2)
    a.b_cond(GE, "nonfinite")     # +/-inf: both results are NaN per C99
    a.ldr_lit_d(1, l_2pi)
    a.fmul_d(2, 0, 1)             # x * 2/pi
    a.frintn_d(3, 2)              # k as double
    a.fcvtzs_x_from_d(9, 3)       # x9 = k
    a.scvtf_d_from_x(4, 9)        # k as double (exact for |k| < 2^53)
    a.ldr_lit_d(5, l_p1)
    a.fmul_d(6, 4, 5)
    a.fsub_d(0, 0, 6)             # x - k*pio2_1
    a.ldr_lit_d(5, l_p1t)
    a.fmul_d(6, 4, 5)
    a.fsub_d(0, 0, 6)             # r = ...
    a.fmul_d(7, 0, 0)             # d7 = z = r*r

    # sin poly: d19 = r + r*z*(S1 + z*(S2 + z*(S3 + z*(S4 + z*S5))))
    a.ldr_lit_d(16, l_s[4])
    for k in (3, 2, 1, 0):
        a.ldr_lit_d(17, l_s[k])
        a.fmadd_d(16, 16, 7, 17)
    a.fmul_d(18, 16, 7)           # poly * z
    a.fmadd_d(19, 18, 0, 0)       # sin = r + (poly*z)*r

    # cos poly: d21 = 1 + z*(-0.5 + z*(C1 + z*(C2 + ... C6)))
    a.ldr_lit_d(16, l_c[5])
    for k in (4, 3, 2, 1, 0):
        a.ldr_lit_d(17, l_c[k])
        a.fmadd_d(16, 16, 7, 17)
    a.ldr_lit_d(17, l_nhalf)
    a.fmadd_d(16, 16, 7, 17)      # P*z - 0.5
    a.fmul_d(16, 16, 7)           # z*(P*z - 0.5)
    a.ldr_lit_d(17, l_one)
    a.fadd_d(21, 17, 16)          # cos = 1 + ...

    a.fmov_d(22, 19)              # default: sin = S
    a.fmov_d(23, 21)              # default: cos = C
    a.and_w_imm(10, 9, 3)         # w10 = k & 3
    a.and_w_imm(11, 10, 1)        # w11 = q & 1
    a.cbz_w(11, "even")
    # odd quadrant: q == 1 -> (C, -S); q == 3 -> (-C, S)
    a.lsr_imm_w(12, 10, 1)        # w12 = q >> 1 (0 for q==1, 1 for q==3)
    a.cbnz_w(12, "q3")
    a.fmov_d(22, 21)
    a.fneg_d(23, 19)
    a.b("store")
    a.label("q3")
    a.fneg_d(22, 21)
    a.fmov_d(23, 19)
    a.b("store")
    a.label("even")
    a.cbz_w(10, "store")          # q == 0: keep (S, C)
    a.fneg_d(22, 19)              # q == 2: (-S, -C)
    a.fneg_d(23, 21)
    a.label("store")
    a.fcvt_s_from_d(1, 22)
    a.str_s(1, 0, 0)
    a.fcvt_s_from_d(2, 23)
    a.str_s(2, 1, 0)
    a.ret()
    a.label("nonfinite")
    a.ldr_lit_s(1, l_qnan)
    a.str_s(1, 0, 0)
    a.str_s(1, 1, 0)
    a.ret()

    # sinf/cosf share the sincosf body via a PC-relative bl. Each keeps a
    # 16-byte aligned frame to hold LR and the two float outputs.
    a.extra_entries = {"sinf": "sinf", "cosf": "cosf"}
    for fname, slot in (("sinf", 8), ("cosf", 12)):
        a.label(fname)
        a.sub_imm_x(31, 31, 16)
        a.str_x(30, 31, 0)
        a.add_imm_x(0, 31, 8)
        a.add_imm_x(1, 31, 12)
        a.bl("sincosf")
        a.ldr_s(0, 31, slot)
        a.ldr_x(30, 31, 0)
        a.add_imm_x(31, 31, 16)
        a.ret()


def _emit_powf(a: Asm, counter_addr: int = 0) -> None:
    """float powf(float x, float y): 2^(y * log2(x)) in double precision.

    Range-reduces x to m in [sqrt(0.5), sqrt(2)] so log2(m) uses a degree-16
    Taylor polynomial (relative error < 1e-6 across the float range), then
    computes 2^z with a degree-9 exp polynomial and exponent-bit scaling.
    C99 special cases: pow(x, +-0)=1, pow(1, y)=1, pow(0, y>0)=0,
    pow(0, y<0)=+inf, NaN inputs -> NaN, negative x with integer y keeps the
    odd/even sign and non-integer y gives NaN. Only caller-saved registers
    are touched.
    """
    ln2 = math.log(2.0)
    log2e = 1.0 / ln2
    lc = [log2e * ((-1) ** j) / (j + 1) for j in range(17)]  # log2(1+f)/f
    ec = [ln2 ** k / math.factorial(k) for k in range(1, 10)]  # c1..c9 of 2^r
    l_one = a.pool_d(1.0)
    l_half = a.pool_d(0.5)
    l_sqrt2 = a.pool_d(math.sqrt(2.0))
    l_128 = a.pool_d(128.0)
    l_neg150 = a.pool_d(-150.0)
    l_inf = a.pool_s(float("inf"))
    l_qnan = a.pool_s(float("nan"))
    l_lc = [a.pool_d(v) for v in lc]
    l_ec = [a.pool_d(v) for v in ec]

    a.label("powf")
    a.movz_w(12, 0)               # w12 = sign flag (1 if negative base, odd exponent)
    a.fmov_w_from_s(10, 0)        # w10 = float bits of x
    a.fmov_w_from_s(11, 1)        # w11 = float bits of y (unused but kept)
    a.fcvt_d_from_s(0, 0)         # d0 = (double)x
    a.fcvt_d_from_s(1, 1)         # d1 = (double)y
    a.fcmp_d_zero(1)
    a.b_cond(EQ, "one")           # y == 0 -> 1
    a.ldr_lit_d(2, l_one)
    a.fcmp_d(0, 2)
    a.b_cond(EQ, "one")           # x == 1 -> 1
    a.fcmp_d(0, 0)
    a.b_cond(VS, "nan")           # x is NaN
    a.fcmp_d(1, 1)
    a.b_cond(VS, "nan")           # y is NaN
    a.fcmp_d_zero(0)
    a.b_cond(LT, "negbase")       # x < 0: integer exponent -> odd/even sign
    a.b_cond(EQ, "xzero")         # x == 0
    a.b("positive")

    a.label("negbase")
    a.frintn_d(2, 1)              # d2 = round(y)
    a.fcmp_d(1, 2)
    a.b_cond(NE, "nan")           # non-integer exponent -> NaN
    a.fcvtzs_x_from_d(9, 1)
    a.and_w_imm(9, 9, 1)          # w9 = y & 1
    a.mov_w(12, 9)                # w12 = parity (0 or 1)
    a.and_w_imm(10, 10, 0x7FFFFFFF)  # w10 = |x| bits
    a.fmov_s_from_w(0, 10)
    a.fcvt_d_from_s(0, 0)         # d0 = (double)|x|

    a.label("positive")
    # log2(x): exponent from the IEEE-754 float bits, mantissa reduced to
    # [sqrt(0.5), sqrt(2)] so |f| <= 0.4142.
    a.lsr_imm_w(3, 10, 23)
    a.and_w_imm(3, 3, 0xFF)
    a.sub_imm_x(3, 3, 127)        # x3 = unbiased exponent e
    a.and_w_imm(4, 10, 0x7FFFFF)
    a.movz_w(5, 0x3F80, 16)       # 0x3F800000 (exponent 127)
    a.add_reg_w(4, 4, 5)
    a.fmov_s_from_w(4, 4)
    a.fcvt_d_from_s(5, 4)         # d5 = m in [1, 2)
    a.ldr_lit_d(6, l_sqrt2)
    a.fcmp_d(5, 6)
    a.b_cond(GT, "m_reduce")
    a.b("m_done")
    a.label("m_reduce")
    a.ldr_lit_d(6, l_half)
    a.fmul_d(5, 5, 6)
    a.add_imm_x(3, 3, 1)
    a.label("m_done")
    a.ldr_lit_d(6, l_one)
    a.fsub_d(7, 5, 6)             # d7 = f = m - 1
    a.ldr_lit_d(6, l_lc[16])
    for j in range(15, -1, -1):
        a.ldr_lit_d(16, l_lc[j])
        a.fmadd_d(6, 6, 7, 16)
    a.fmul_d(6, 6, 7)             # d6 = log2(m)
    a.scvtf_d_from_x(3, 3)        # d3 = (double)e
    a.fadd_d(6, 6, 3)             # d6 = log2(x)
    a.fmul_d(2, 1, 6)             # d2 = z = y * log2(x)

    # 2^z with overflow/underflow clamping.
    a.ldr_lit_d(3, l_128)
    a.fcmp_d(2, 3)
    a.b_cond(GT, "inf")
    a.ldr_lit_d(3, l_neg150)
    a.fcmp_d(2, 3)
    a.b_cond(MI, "zero")
    a.frintn_d(4, 2)              # d4 = n = round(z)
    a.fsub_d(5, 2, 4)             # d5 = r = z - n
    a.fcvtzs_x_from_d(9, 4)       # x9 = (int64)n
    a.ldr_lit_d(6, l_ec[8])
    for k in range(7, -1, -1):
        a.ldr_lit_d(7, l_ec[k])
        a.fmadd_d(6, 6, 5, 7)
    a.ldr_lit_d(7, l_one)
    a.fmadd_d(6, 6, 5, 7)         # d6 = 2^r
    a.movz_x(5, 0x3FF)
    a.lsl_imm_x(5, 5, 52)
    a.lsl_imm_x(14, 9, 52)        # x14 = n << 52
    a.add_reg_x(5, 5, 14)
    a.fmov_d_from_x(7, 5)
    a.fmul_d(0, 6, 7)
    a.b("finish")

    a.label("finish")
    a.cbz_w(12, "finish_pos")
    a.fneg_d(0, 0)                # negative base with odd integer exponent
    a.label("finish_pos")
    a.fcvt_s_from_d(0, 0)
    a.ret()
    a.label("one")
    a.ldr_lit_d(0, l_one)
    a.b("finish")
    a.label("xzero")
    a.fcmp_d_zero(1)
    a.b_cond(GT, "zero")          # x == 0, y > 0 -> 0
    a.b("inf")                    # x == 0, y < 0 -> +inf
    a.label("zero")
    a.movz_w(0, 0)
    a.fmov_s_from_w(0, 0)
    a.ret()
    a.label("inf")
    a.ldr_lit_s(0, l_inf)
    a.ret()
    a.label("nan")
    a.ldr_lit_s(0, l_qnan)
    a.ret()


def _emit_lroundf(a: Asm, counter_addr: int = 0) -> None:
    """long lroundf(float x): round to nearest, halfway away from zero (FCVTAS X0, S0)."""
    a.emit(0x9E240000)  # fcvtas x0, s0
    a.ret()


def _emit_llrintf(a: Asm, counter_addr: int = 0) -> None:
    """long long llrintf(float x): round to nearest, ties to even (FCVTNS X0, S0)."""
    a.emit(0x9E200000)  # fcvtns x0, s0
    a.ret()


def _emit_rand_r(a: Asm, counter_addr: int = 0) -> None:
    """bionic rand_r(unsigned int *seed): LCG in pure ARM64 (zero Python trap)."""
    a.cbz_x(0, "null")
    a.ldr_w(8, 0)                                       # w8 = *seed
    a.movz_w(9, 0x4E6D)
    a.emit(0x72A00000 | (0x41C6 << 5) | 9)              # movk w9, #0x41c6, lsl #16 (1103515245)
    a.emit(0x1B007C00 | (9 << 16) | (8 << 5) | 8)       # mul w8, w8, w9
    a.movz_w(10, 12345)
    a.add_reg_w(8, 8, 10)                               # w8 = w8 + 12345 (wraps mod 2^32)
    a.str_w(8, 0)                                       # *seed = w8
    a.and_w_imm(0, 8, 0x7FFFFFFF)                       # x0 = w8 & RAND_MAX
    a.ret()
    a.label("null")
    a.movz_x(0, 0)
    a.ret()


def _emit_pthread_getspecific(a: Asm, counter_addr: int = 0) -> None:
    """void* pthread_getspecific(pthread_key_t key) via per-thread table in TPIDR_EL0."""
    a.movz_x(9, 1, 16)                                  # x9 = 65536 (table capacity in slots)
    a.cmp_reg_x(0, 9)
    a.b_cond(2, "zero")                                 # b.hs: key >= 65536 -> NULL
    a.emit(0xD53BD048)                                  # mrs x8, tpidr_el0
    a.ldr_x(8, 8, 0x3800)                               # x8 = specific-table ptr at tp + 0x3800
    a.cbz_x(8, "zero")
    a.emit(0xF8607800 | (8 << 5) | 0)                   # ldr x0, [x8, x0, lsl #3]
    a.ret()
    a.label("zero")
    a.movz_x(0, 0)
    a.ret()


def _emit_pthread_setspecific(a: Asm, counter_addr: int = 0) -> None:
    """int pthread_setspecific(pthread_key_t key, const void* value) via TPIDR_EL0 table."""
    a.movz_x(9, 1, 16)
    a.cmp_reg_x(0, 9)
    a.b_cond(2, "zero")
    a.emit(0xD53BD048)                                  # mrs x8, tpidr_el0
    a.ldr_x(8, 8, 0x3800)
    a.cbz_x(8, "zero")
    a.emit(0xF8207800 | (8 << 5) | 1)                   # str x1, [x8, x0, lsl #3]
    a.movz_w(0, 0)
    a.ret()
    a.label("zero")
    a.movz_w(0, 0)
    a.ret()


_STUB_BUILDERS = [
    ("memset", _emit_memset),
    ("memmove", _emit_memmove),
    ("memcpy", _emit_memmove),   # same implementation handles non-overlapping copies
    ("strlen", _emit_strlen),
    ("strcmp", _emit_strcmp),
    ("strncmp", _emit_strncmp),
    ("memcmp", _emit_memcmp),
    ("expf", _emit_expf),
    ("sincosf", _emit_sincosf),
    ("powf", _emit_powf),
    ("lroundf", _emit_lroundf),
    ("llroundf", _emit_lroundf),
    ("llrintf", _emit_llrintf),
    ("lrintf", _emit_llrintf),
    ("rand_r", _emit_rand_r),
    ("pthread_getspecific", _emit_pthread_getspecific),
    ("pthread_setspecific", _emit_pthread_setspecific),
]


def build_stubs(counter_addr: int = 0) -> dict[str, tuple[bytes, int, dict[str, int]]]:
    """Assemble every stub into one blob.

    Returns ``{name: (code_bytes, offset_in_blob, labels)}``; labels are byte
    offsets from the start of the blob.
    """
    out: dict[str, tuple[bytes, int, dict[str, int]]] = {}
    for name, builder in _STUB_BUILDERS:
        a = Asm()
        builder(a, counter_addr)
        blob = a.assemble()
        labels = {k: v * 4 for k, v in a.labels.items()}
        out[name] = (blob, 0, labels)
        for ename, elabel in getattr(a, "extra_entries", {}).items():
            out[ename] = (blob, a.labels[elabel] * 4, labels)
    return out


def build_blob(counter_addr: int = 0) -> tuple[bytes, dict[str, int], dict[str, int], dict[str, tuple[int, int]]]:
    """Assemble every stub separately and concatenate them.

    Returns ``(bytes, name->offset, name->slow_slot_offset, name->(yield_slot_offset, body_offset))``.
    A stub with a slow-path slot expects the runtime to write the address of its
    Python import thunk (8-byte little-endian) at that blob offset before use.
    A stub with a yield gate expects the runtime to write the address of its
    dedicated Python yield thunk at ``yield_slot_offset``; ``body_offset`` is the
    guest address (offset from the blob base) where the stub resumes after the
    cooperative yield. ``counter_addr`` is patched directly into the gate's
    literal pool.
    """
    out = bytearray()
    offs: dict[str, int] = {}
    slots: dict[str, int] = {}
    yields: dict[str, tuple[int, int]] = {}
    nop = b"\x1f\x20\x03\xd5"
    for name, builder in _STUB_BUILDERS:
        a = Asm()
        builder(a, counter_addr)
        blob = a.assemble()
        while len(out) % 8:
            out += nop
        offs[name] = len(out)
        for ename, elabel in getattr(a, "extra_entries", {}).items():
            offs[ename] = offs[name] + a.labels[elabel] * 4
        slot = getattr(a, "slow_slot", None)
        if slot is not None:
            slots[name] = offs[name] + a.labels[slot] * 4
        yslot = getattr(a, "yield_thunk_slot", None)
        if yslot is not None:
            body = a.labels[a.yield_body_label] * 4
            yields[name] = (offs[name] + a.labels[yslot] * 4, offs[name] + body)
        out += blob
    return bytes(out), offs, slots, yields
