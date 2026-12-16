"""A slow, plain MIPS R3000A interpreter for tests: the reference the generated C is checked against.

Written separately from recomp/mips/emit.py, from the same documents (psx-spx, "CPU Specifications"):
branch delay slots, the load delay slot (the next instruction sees the old value; LWL/LWR in the
delay slot of each other merge with the pending value; a direct write by the next instruction wins),
the R3000A's DIV/DIVU results for division by zero and INT_MIN / -1, overflow traps.
Only RAM, as a flat 2 MB array; no I/O, no BIOS.
"""
from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from recomp.mips import isa  # noqa: E402

M = 0xFFFFFFFF
RETURN = 0xFFFFFFF0       # ra at entry: reaching it ends the run


class Stop(Exception):
    def __init__(self, why: str, pc: int):
        super().__init__(why)
        self.why, self.pc = why, pc


def s32(v: int) -> int:
    v &= M
    return v - (1 << 32) if v & 0x80000000 else v


class Machine:
    def __init__(self):
        self.ram = bytearray(0x200000)
        self.r = [0] * 32
        self.hi = self.lo = 0
        self.steps = 0

    # memory
    def offset(self, a: int, size: int) -> int:
        if a & (size - 1):
            raise Stop("misaligned", a)
        physical = a & 0x1FFFFFFF
        if physical >= 0x800000:
            raise Stop(f"outside RAM {a:#x}", a)
        return physical & 0x1FFFFF

    def read(self, a: int, size: int) -> int:
        o = self.offset(a, size)
        return int.from_bytes(self.ram[o:o + size], "little")

    def write(self, a: int, v: int, size: int) -> None:
        o = self.offset(a, size)
        self.ram[o:o + size] = (v & ((1 << (8 * size)) - 1)).to_bytes(size, "little")

    def load_image(self, base: int, data: bytes) -> None:
        o = base & 0x1FFFFF
        self.ram[o:o + len(data)] = data

    def run(self, entry: int, max_steps: int = 2_000_000) -> None:
        r = self.r
        pc, next_pc = entry, entry + 4
        pending = None                     # (register, value) of the load in flight
        while True:
            if pc == RETURN:
                if pending:
                    self.set(pending[0], pending[1])
                return
            self.steps += 1
            if self.steps > max_steps:
                raise Stop("too many steps", pc)
            insn = isa.decode(self.read(pc, 4), pc)
            branch_to = None
            direct_write = None            # register this instruction writes immediately
            new_load = None
            op, k = insn.op, insn.kind
            rs, rt, rd = r[insn.rs], r[insn.rt], insn.rd
            imm, uimm = insn.imm & M, insn.uimm
            if k == isa.INVALID:
                raise Stop("invalid", pc)
            elif k == isa.ALU:
                if op == "sll": v, d = rt << insn.shamt, rd
                elif op == "srl": v, d = rt >> insn.shamt, rd
                elif op == "sra": v, d = s32(rt) >> insn.shamt, rd
                elif op == "sllv": v, d = rt << (rs & 31), rd
                elif op == "srlv": v, d = rt >> (rs & 31), rd
                elif op == "srav": v, d = s32(rt) >> (rs & 31), rd
                elif op in ("add", "sub", "addi"):
                    b = imm if op == "addi" else rt
                    exact = s32(rs) + s32(b) if op != "sub" else s32(rs) - s32(b)
                    if exact != s32(exact):
                        raise Stop("overflow", pc)
                    v, d = exact, (insn.rt if op == "addi" else rd)
                elif op == "addu": v, d = rs + rt, rd
                elif op == "subu": v, d = rs - rt, rd
                elif op == "and": v, d = rs & rt, rd
                elif op == "or": v, d = rs | rt, rd
                elif op == "xor": v, d = rs ^ rt, rd
                elif op == "nor": v, d = ~(rs | rt), rd
                elif op == "slt": v, d = int(s32(rs) < s32(rt)), rd
                elif op == "sltu": v, d = int(rs < rt), rd
                elif op == "addiu": v, d = rs + imm, insn.rt
                elif op == "slti": v, d = int(s32(rs) < insn.imm), insn.rt
                elif op == "sltiu": v, d = int(rs < imm), insn.rt
                elif op == "andi": v, d = rs & uimm, insn.rt
                elif op == "ori": v, d = rs | uimm, insn.rt
                elif op == "xori": v, d = rs ^ uimm, insn.rt
                elif op == "lui": v, d = uimm << 16, insn.rt
                else:
                    raise Stop(op, pc)
                direct_write = (d, v & M)
            elif k == isa.MULDIV:
                if op == "mult":
                    p = s32(rs) * s32(rt) & 0xFFFFFFFFFFFFFFFF
                    self.lo, self.hi = p & M, p >> 32
                elif op == "multu":
                    p = rs * rt
                    self.lo, self.hi = p & M, p >> 32
                elif op == "div":
                    n, dv = s32(rs), s32(rt)
                    if dv == 0:
                        self.lo, self.hi = (1 if n < 0 else M), rs
                    elif rs == 0x80000000 and dv == -1:
                        self.lo, self.hi = 0x80000000, 0
                    else:
                        q = abs(n) // abs(dv) * (1 if (n < 0) == (dv < 0) else -1)
                        self.lo, self.hi = q & M, (n - q * dv) & M
                else:
                    if rt == 0:
                        self.lo, self.hi = M, rs
                    else:
                        self.lo, self.hi = rs // rt, rs % rt
            elif k == isa.HILO:
                if op == "mfhi": direct_write = (rd, self.hi)
                elif op == "mflo": direct_write = (rd, self.lo)
                elif op == "mthi": self.hi = rs
                else: self.lo = rs
            elif k == isa.LOAD:
                a = (rs + imm) & M
                t = insn.rt
                old = pending[1] if pending and pending[0] == t and op in ("lwl", "lwr") else r[t]
                if op == "lb": v = s32(self.read(a, 1) << 24) >> 24
                elif op == "lbu": v = self.read(a, 1)
                elif op == "lh": v = s32(self.read(a, 2) << 16) >> 16
                elif op == "lhu": v = self.read(a, 2)
                elif op == "lw": v = self.read(a, 4)
                else:
                    w = self.read(a & ~3, 4)
                    sh = (a & 3) * 8
                    if op == "lwl":
                        keep = 0x00FFFFFF >> sh
                        v = (old & keep) | ((w << (24 - sh)) & M)
                    else:
                        keep = (M << (32 - sh)) & M if sh else 0
                        v = (old & keep) | (w >> sh)
                new_load = (t, v & M)
            elif k == isa.STORE:
                a = (rs + imm) & M
                if op == "sb": self.write(a, rt, 1)
                elif op == "sh": self.write(a, rt, 2)
                elif op == "sw": self.write(a, rt, 4)
                else:
                    al, sh = a & ~3, (a & 3) * 8
                    w = self.read(al, 4)
                    if op == "swl":
                        keep = 0 if sh == 24 else (0xFFFFFF00 << sh) & M
                        self.write(al, (w & keep) | (rt >> (24 - sh)), 4)
                    else:
                        keep = M >> (32 - sh) if sh else 0
                        self.write(al, (w & keep) | ((rt << sh) & M), 4)
            elif k == isa.BRANCH:
                cond = {"beq": rs == rt, "bne": rs != rt, "blez": s32(rs) <= 0, "bgtz": s32(rs) > 0,
                        "bltz": s32(rs) < 0, "bgez": s32(rs) >= 0, "bltzal": s32(rs) < 0,
                        "bgezal": s32(rs) >= 0}[op]
                if insn.links:
                    direct_write = (31, pc + 8)
                if cond:
                    branch_to = insn.target
            elif k in (isa.JUMP, isa.CALL):
                if k == isa.CALL:
                    direct_write = (31, pc + 8)
                branch_to = insn.target
            elif k == isa.JR:
                branch_to = rs
            elif k == isa.JALR:
                direct_write = (rd, pc + 8)
                branch_to = rs
            elif k == isa.BREAK:
                raise Stop("break", pc)
            else:
                raise Stop(f"unsupported {op}", pc)

            # The load in flight lands now, unless this instruction writes the register directly.
            if pending and not (direct_write and direct_write[0] == pending[0]):
                self.set(pending[0], pending[1])
            pending = new_load
            if direct_write:
                self.set(*direct_write)
            pc, next_pc = next_pc, (branch_to if branch_to is not None else next_pc + 4)

    def set(self, reg: int, value: int) -> None:
        if reg:
            self.r[reg] = value & M
