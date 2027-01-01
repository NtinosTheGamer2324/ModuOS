#!/usr/bin/env python3
"""wumcs-emu.py - reference interpreter for UMCS 2.1 compute modules.

Executes a compute module exactly as sdk/UMCS_ABI.md describes it (work groups
run one after another; inside a group every invocation runs until it reaches
BAR, the group proceeds once all have). It exists to test compilers and kernels
without a GPU: it is NOT how the host backends run shaders, and it is slow.

Library use (see wumcs-emu-test.py):
    emu = Emu(umcs_bytes)
    emu.run(groups=(gx, gy, gz), buffers={0: bytearray(..)}, constants=bytes)
Float registers are IEEE single precision; every operation rounds to float32.
"""
import struct, sys, math
from wumcsc import (OPCODES, OP_SHIFT, FMT_SHIFT, PRED_SHIFT, FIELD10, FMT_R, FMT_I,
                    FMT_B, FMT_M, R_RD_SHIFT, R_RS_SHIFT, R_RT_SHIFT, R_RA_SHIFT,
                    R_MOD_SHIFT, I_RD_SHIFT, I_IMM_SHIFT, I_MOD_SHIFT, I_IMM_MASK,
                    B_OFFSET_BITS, B_OFFSET_MASK, M_RD_SHIFT, M_RS_SHIFT, M_TEX_SHIFT,
                    M_SZ_SHIFT, M_TEX_MASK, M_SZ_MASK, M_OFFSET_BITS, M_OFFSET_MASK,
                    UMCS_MAGIC)

NAMES = {v[0]: k for k, v in OPCODES.items()}
RZ = 1023
M32 = 0xFFFFFFFF


def f32(x):
    try:
        return struct.unpack("<f", struct.pack("<f", x))[0]
    except OverflowError:
        return math.copysign(math.inf, x)


def bits2f(b):
    return struct.unpack("<f", struct.pack("<I", b & M32))[0]


def f2bits(f):
    return struct.unpack("<I", struct.pack("<f", f32(f)))[0]


def s32(v):
    v &= M32
    return v - (1 << 32) if v & 0x80000000 else v


def sx(val, bits):
    return val - (1 << bits) if val & (1 << (bits - 1)) else val


class EmuError(Exception):
    pass


class Emu:
    def __init__(self, module, max_steps=2_000_000):
        magic, major, minor, count, caps, rsv = struct.unpack("<IHHIII", module[:20])
        if magic != UMCS_MAGIC or major != 2 or minor < 1 or caps:
            raise EmuError("not a UMCS 2.1 compute module")
        self.local = (rsv & 0xFF, (rsv >> 8) & 0xFF, (rsv >> 16) & 0x7F)
        self.shared_bytes = (rsv >> 23) * 64
        if len(module) != 20 + 8 * count:
            raise EmuError("bad module size")
        self.code = []
        for i in range(count):
            (w,) = struct.unpack_from("<Q", module, 20 + 8 * i)
            self.code.append(self.decode(w, i))
        self.max_steps = max_steps

    @staticmethod
    def decode(w, idx):
        op = (w >> OP_SHIFT) & 0xFF
        fmt = (w >> FMT_SHIFT) & 3
        pred = (w >> PRED_SHIFT) & 0xF
        name = NAMES.get(op, "?%x" % op)
        d = dict(name=name, pred=pred, fmt=fmt)
        if name == "EXIT" or fmt == FMT_R:
            d.update(rd=(w >> R_RD_SHIFT) & FIELD10, rs=(w >> R_RS_SHIFT) & FIELD10,
                     rt=(w >> R_RT_SHIFT) & FIELD10, ra=(w >> R_RA_SHIFT) & FIELD10,
                     mod=(w >> R_MOD_SHIFT) & FIELD10)
        elif fmt == FMT_I:
            d.update(rd=(w >> I_RD_SHIFT) & FIELD10, imm=(w >> I_IMM_SHIFT) & I_IMM_MASK)
        elif fmt == FMT_B:
            d["off"] = sx(w & B_OFFSET_MASK, B_OFFSET_BITS)
        else:
            d.update(rd=(w >> M_RD_SHIFT) & FIELD10, rs=(w >> M_RS_SHIFT) & FIELD10,
                     tex=(w >> M_TEX_SHIFT) & M_TEX_MASK, sz=(w >> M_SZ_SHIFT) & M_SZ_MASK,
                     off=sx(w & M_OFFSET_MASK, M_OFFSET_BITS))
        return d

    # ---- one invocation, run until BAR / EXIT; returns 'bar' | 'exit'
    def step(self, inv, ctx):
        code, r, p = self.code, inv["r"], inv["p"]
        pc = inv["pc"]
        buffers, shared, consts = ctx["buffers"], ctx["shared"], ctx["consts"]

        def R(i):
            return 0 if i == RZ else r[i]

        def W(i, v):
            if i != RZ:
                r[i] = v & M32

        def mem(space, off, size=4):
            if off < 0 or off + size > len(space) or off & 3:
                raise EmuError("access out of range / unaligned: %d (size %d)" % (off, len(space)))

        while True:
            inv["steps"] += 1
            if inv["steps"] > self.max_steps:
                raise EmuError("step limit")
            if not 0 <= pc < len(code):
                raise EmuError("pc out of range")
            i = code[pc]
            n = i["name"]
            pr = i["pred"]
            if n == "BRAPN":
                pc = pc + i["off"] if not p[pr] else pc + 1
                continue
            if not p[pr]:
                pc += 1
                continue
            nxt = pc + 1
            if n == "EXIT":
                inv["pc"] = pc
                return "exit"
            if n == "BAR":
                if pr:
                    raise EmuError("predicated BAR")
                inv["pc"] = pc + 1
                return "bar"
            if n in ("BRA", "BRAP"):
                nxt = pc + i["off"]
            elif n == "MOVI":
                W(i["rd"], i["imm"])
            elif n == "MOV":
                W(i["rd"], R(i["rs"]))
            elif n in ("LDG", "STG", "LDS", "STS", "LDU", "ATOMIC"):
                addr = (R(i["rs"]) + i["off"]) & M32
                if n == "LDU":
                    space = consts
                elif n in ("LDS", "STS") or (n == "ATOMIC" and i["tex"] == 0xFF):
                    space = shared
                else:
                    space = buffers.get(i["tex"])
                    if space is None:
                        raise EmuError("storage slot %d not bound" % i["tex"])
                if n != "ATOMIC" and i["sz"] != 2:
                    raise EmuError("only 32-bit access")
                if n == "LDU" and (addr + 4 > len(space)):
                    W(i["rd"], 0)
                elif n in ("LDG", "LDS", "LDU"):
                    mem(space, addr)
                    W(i["rd"], struct.unpack_from("<I", space, addr)[0])
                elif n in ("STG", "STS"):
                    mem(space, addr)
                    struct.pack_into("<I", space, addr, R(i["rd"]))
                else:
                    mem(space, addr)
                    old = struct.unpack_from("<I", space, addr)[0]
                    v = R(i["rd"])
                    op = i["sz"]
                    new = {0: old + v, 1: min(s32(old), s32(v)), 2: max(s32(old), s32(v)),
                           3: min(old, v), 4: max(old, v), 5: old & v, 6: old | v, 7: old ^ v}[op]
                    struct.pack_into("<I", space, addr, new & M32)
                    W(i["rd"], old)
            else:
                self.alu(i, R, W, p)
            pc = nxt

    def alu(self, i, R, W, p):
        n, rd = i["name"], i.get("rd", 0)
        if i["fmt"] != FMT_R:
            raise EmuError("unsupported op " + n)
        a, b = R(i["rs"]), R(i["rt"])
        fa, fb = bits2f(a), bits2f(b)
        mod = i["mod"]
        if n in ("FADD", "FSUB", "FMUL", "FRSQ", "FSQRT", "FMIN", "FMAX", "I2F", "F2I") and mod:
            raise EmuError("float modifiers are not modelled")
        if n == "IADD": W(rd, a + b)
        elif n == "ISUB": W(rd, a - b)
        elif n == "IMUL": W(rd, a * b)
        elif n in ("IDIV", "IMOD"):
            x, y = s32(a), s32(b)
            if y == 0: q = 0
            elif n == "IDIV": q = abs(x) // abs(y) * (1 if (x < 0) == (y < 0) else -1)
            else: q = x - y * (abs(x) // abs(y) * (1 if (x < 0) == (y < 0) else -1))
            W(rd, q)
        elif n == "AND": W(rd, a & b)
        elif n == "OR": W(rd, a | b)
        elif n == "XOR": W(rd, a ^ b)
        elif n == "NOT": W(rd, ~a)
        elif n == "SHL": W(rd, a << (b & 31))
        elif n == "SHR": W(rd, a >> (b & 31))
        elif n == "SAR": W(rd, s32(a) >> (b & 31))
        elif n == "FADD": W(rd, f2bits(fa + fb))
        elif n == "FSUB": W(rd, f2bits(fa - fb))
        elif n == "FMUL": W(rd, f2bits(fa * fb))
        elif n == "FRSQ": W(rd, f2bits(1.0 / math.sqrt(fa) if fa > 0 else math.inf))
        elif n == "FSQRT": W(rd, f2bits(math.sqrt(fa) if fa >= 0 else math.nan))
        elif n == "FMIN": W(rd, f2bits(min(fa, fb)))
        elif n == "FMAX": W(rd, f2bits(max(fa, fb)))
        elif n == "I2F": W(rd, f2bits(float(s32(a))))
        elif n == "F2I": W(rd, int(fa) if abs(fa) < 2**31 else 0)
        elif n in ("ISEL", "FSEL"): W(rd, a if p[i["ra"] & 15] else b)
        elif n in ("ICMP", "FCMP"):
            x, y = (s32(a), s32(b)) if n == "ICMP" else (fa, fb)
            c = mod & 7
            res = [x == y, x != y, x < y, x <= y, x > y, x >= y,
                   (a & M32) < (b & M32), (a & M32) >= (b & M32)][c]
            if rd & 15:
                p[rd & 15] = 1 if res else 0
        else:
            raise EmuError("unsupported op " + n)

    # ---- dispatch
    def run(self, groups, buffers, constants=b""):
        lx, ly, lz = self.local
        gx, gy, gz = groups
        n_local = lx * ly * lz
        consts = bytearray(constants)
        for gz_ in range(gz):
            for gy_ in range(gy):
                for gx_ in range(gx):
                    shared = bytearray(self.shared_bytes)
                    ctx = dict(buffers=buffers, shared=shared, consts=consts)
                    invs = []
                    for z in range(lz):
                        for y in range(ly):
                            for x in range(lx):
                                r = [0] * 1024
                                flat = x + y * lx + z * lx * ly
                                r[0:4] = [x, y, z, flat]
                                r[4:7] = [gx_, gy_, gz_]
                                r[8:11] = [gx_ * lx + x, gy_ * ly + y, gz_ * lz + z]
                                r[12:15] = [gx, gy, gz]
                                r[16:19] = [lx, ly, lz]
                                invs.append(dict(r=r, p=[1] + [0] * 15, pc=0, steps=0))
                    live = invs
                    while live:
                        res = [self.step(v, ctx) for v in live]
                        if "bar" in res and "exit" in res:
                            raise EmuError("barrier divergence: some invocations exited "
                                           "while others wait at BAR (undefined on a GPU)")
                        live = [v for v, s in zip(live, res) if s == "bar"]
        return buffers


if __name__ == "__main__":
    print(__doc__)
