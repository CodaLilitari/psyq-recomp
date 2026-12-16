"""A small MIPS assembler for tests: encodes the instructions the tests use, by hand, with labels.

    a = Asm(0x80010000)
    a.label("loop"); a.addiu(T0, T0, -1); a.bne(T0, ZERO, "loop"); a.nop()
    image_bytes = a.assemble()
"""
from __future__ import annotations

import struct

ZERO, AT, V0, V1, A0, A1, A2, A3 = range(8)
T0, T1, T2, T3, T4, T5, T6, T7 = range(8, 16)
S0, S1, S2, S3, S4, S5, S6, S7 = range(16, 24)
T8, T9, K0, K1, GP, SP, FP, RA = range(24, 32)


class Asm:
    def __init__(self, base: int):
        self.base = base
        self.items: list = []          # int words, or (callable resolving labels -> int)
        self.labels: dict[str, int] = {}

    @property
    def here(self) -> int:
        return self.base + 4 * len(self.items)

    def label(self, name: str) -> int:
        self.labels[name] = self.here
        return self.here

    def word(self, value) -> None:
        self.items.append(value)

    def _addr(self, target) -> int:
        return self.labels[target] if isinstance(target, str) else target

    # Encoders
    def r(self, funct, rs=0, rt=0, rd=0, shamt=0):
        self.word((rs << 21) | (rt << 16) | (rd << 11) | (shamt << 6) | funct)

    def i(self, opcode, rs, rt, imm):
        self.word((opcode << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF))

    def branch(self, opcode, rs, rt, target):
        pc = self.here
        self.word(lambda: (opcode << 26) | (rs << 21) | (rt << 16) | (((self._addr(target) - pc - 4) >> 2) & 0xFFFF))

    def jump(self, opcode, target):
        self.word(lambda: (opcode << 26) | ((self._addr(target) >> 2) & 0x03FFFFFF))

    def nop(self): self.word(0)
    def sll(self, rd, rt, sa): self.r(0x00, rt=rt, rd=rd, shamt=sa)
    def srl(self, rd, rt, sa): self.r(0x02, rt=rt, rd=rd, shamt=sa)
    def sra(self, rd, rt, sa): self.r(0x03, rt=rt, rd=rd, shamt=sa)
    def sllv(self, rd, rt, rs): self.r(0x04, rs=rs, rt=rt, rd=rd)
    def srlv(self, rd, rt, rs): self.r(0x06, rs=rs, rt=rt, rd=rd)
    def srav(self, rd, rt, rs): self.r(0x07, rs=rs, rt=rt, rd=rd)
    def jr(self, rs): self.r(0x08, rs=rs)
    def jalr(self, rs, rd=RA): self.r(0x09, rs=rs, rd=rd)
    def syscall(self): self.r(0x0C)
    def brk(self, code=0): self.word((code << 6) | 0x0D)
    def mfhi(self, rd): self.r(0x10, rd=rd)
    def mthi(self, rs): self.r(0x11, rs=rs)
    def mflo(self, rd): self.r(0x12, rd=rd)
    def mtlo(self, rs): self.r(0x13, rs=rs)
    def mult(self, rs, rt): self.r(0x18, rs=rs, rt=rt)
    def multu(self, rs, rt): self.r(0x19, rs=rs, rt=rt)
    def div(self, rs, rt): self.r(0x1A, rs=rs, rt=rt)
    def divu(self, rs, rt): self.r(0x1B, rs=rs, rt=rt)
    def add(self, rd, rs, rt): self.r(0x20, rs, rt, rd)
    def addu(self, rd, rs, rt): self.r(0x21, rs, rt, rd)
    def sub(self, rd, rs, rt): self.r(0x22, rs, rt, rd)
    def subu(self, rd, rs, rt): self.r(0x23, rs, rt, rd)
    def and_(self, rd, rs, rt): self.r(0x24, rs, rt, rd)
    def or_(self, rd, rs, rt): self.r(0x25, rs, rt, rd)
    def xor(self, rd, rs, rt): self.r(0x26, rs, rt, rd)
    def nor(self, rd, rs, rt): self.r(0x27, rs, rt, rd)
    def slt(self, rd, rs, rt): self.r(0x2A, rs, rt, rd)
    def sltu(self, rd, rs, rt): self.r(0x2B, rs, rt, rd)
    def move(self, rd, rs): self.addu(rd, rs, ZERO)

    def bltz(self, rs, t): self.branch(0x01, rs, 0x00, t)
    def bgez(self, rs, t): self.branch(0x01, rs, 0x01, t)
    def bltzal(self, rs, t): self.branch(0x01, rs, 0x10, t)
    def bgezal(self, rs, t): self.branch(0x01, rs, 0x11, t)
    def beq(self, rs, rt, t): self.branch(0x04, rs, rt, t)
    def bne(self, rs, rt, t): self.branch(0x05, rs, rt, t)
    def blez(self, rs, t): self.branch(0x06, rs, 0, t)
    def bgtz(self, rs, t): self.branch(0x07, rs, 0, t)
    def b(self, t): self.beq(ZERO, ZERO, t)
    def j(self, t): self.jump(0x02, t)
    def jal(self, t): self.jump(0x03, t)

    def addi(self, rt, rs, imm): self.i(0x08, rs, rt, imm)
    def addiu(self, rt, rs, imm): self.i(0x09, rs, rt, imm)
    def slti(self, rt, rs, imm): self.i(0x0A, rs, rt, imm)
    def sltiu(self, rt, rs, imm): self.i(0x0B, rs, rt, imm)
    def andi(self, rt, rs, imm): self.i(0x0C, rs, rt, imm)
    def ori(self, rt, rs, imm): self.i(0x0D, rs, rt, imm)
    def xori(self, rt, rs, imm): self.i(0x0E, rs, rt, imm)
    def lui(self, rt, imm): self.i(0x0F, 0, rt, imm)

    def li(self, rt, value):
        value &= 0xFFFFFFFF
        if value < 0x8000:
            self.addiu(rt, ZERO, value)
        else:
            self.lui(rt, value >> 16)
            if value & 0xFFFF:
                self.ori(rt, rt, value & 0xFFFF)

    def la(self, rt, target):
        """lui + addiu of a label (resolved at assembly)."""
        self.word(lambda: (0x0F << 26) | (rt << 16) | (((self._addr(target) + 0x8000) >> 16) & 0xFFFF))
        self.word(lambda: (0x09 << 26) | (rt << 21) | (rt << 16) | (self._addr(target) & 0xFFFF))

    def lb(self, rt, off, base): self.i(0x20, base, rt, off)
    def lh(self, rt, off, base): self.i(0x21, base, rt, off)
    def lwl(self, rt, off, base): self.i(0x22, base, rt, off)
    def lw(self, rt, off, base): self.i(0x23, base, rt, off)
    def lbu(self, rt, off, base): self.i(0x24, base, rt, off)
    def lhu(self, rt, off, base): self.i(0x25, base, rt, off)
    def lwr(self, rt, off, base): self.i(0x26, base, rt, off)
    def sb(self, rt, off, base): self.i(0x28, base, rt, off)
    def sh(self, rt, off, base): self.i(0x29, base, rt, off)
    def swl(self, rt, off, base): self.i(0x2A, base, rt, off)
    def sw(self, rt, off, base): self.i(0x2B, base, rt, off)
    def swr(self, rt, off, base): self.i(0x2E, base, rt, off)

    def mfc0(self, rt, rd): self.word((0x10 << 26) | (0x00 << 21) | (rt << 16) | (rd << 11))
    def mtc0(self, rt, rd): self.word((0x10 << 26) | (0x04 << 21) | (rt << 16) | (rd << 11))
    def rfe(self): self.word(0x42000010)
    def mfc2(self, rt, rd): self.word((0x12 << 26) | (0x00 << 21) | (rt << 16) | (rd << 11))
    def cfc2(self, rt, rd): self.word((0x12 << 26) | (0x02 << 21) | (rt << 16) | (rd << 11))
    def mtc2(self, rt, rd): self.word((0x12 << 26) | (0x04 << 21) | (rt << 16) | (rd << 11))
    def ctc2(self, rt, rd): self.word((0x12 << 26) | (0x06 << 21) | (rt << 16) | (rd << 11))
    def lwc2(self, rt, off, base): self.i(0x32, base, rt, off)
    def swc2(self, rt, off, base): self.i(0x3A, base, rt, off)
    def gte(self, command): self.word(0x4A000000 | (command & 0x1FFFFFF))

    def data(self, *values):
        for value in values:
            self.word(lambda v=value: self._addr(v) if isinstance(v, str) else v & 0xFFFFFFFF)

    def align(self, boundary: int):
        while self.here % boundary:
            self.nop()

    def assemble(self) -> bytes:
        words = [item() if callable(item) else item for item in self.items]
        return struct.pack(f"<{len(words)}I", *[w & 0xFFFFFFFF for w in words])

    def exe(self, entry, gp: int = 0, stack: int = 0x801FFF00) -> bytes:
        """A PS-X EXE around the assembled text."""
        text = self.assemble()
        text += b"\0" * (-len(text) % 0x800)
        header = bytearray(0x800)
        header[0:8] = b"PS-X EXE"
        struct.pack_into("<10I", header, 0x10, self._addr(entry), gp, self.base, len(text), 0, 0, 0, 0, stack, 0)
        return bytes(header) + text
