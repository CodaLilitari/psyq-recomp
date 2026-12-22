"""MIPS R3000A instruction decoder for PlayStation code.

Written from psx-spx ("CPU Specifications", "CPU Opcode Encoding", "COP0",
"GTE"). Decodes one 32-bit little-endian word at a known address into an
`Insn` that says what it is, which general registers it reads and writes, and
where it can transfer control. Words that are not R3000A instructions decode as
`invalid`, which is how analysis tells data from code.
"""
from __future__ import annotations

from dataclasses import dataclass

GPR_NAMES = ("zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
             "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra")
SP, RA = 29, 31

# Kinds of instruction, as analysis and the emitter use them.
ALU = "alu"            # register or immediate arithmetic, shifts, lui
LOAD = "load"
STORE = "store"
MULDIV = "muldiv"      # mult, multu, div, divu
HILO = "hilo"          # mfhi, mflo, mthi, mtlo
BRANCH = "branch"      # conditional, PC-relative; may also link (bltzal, bgezal)
JUMP = "jump"          # j
CALL = "call"          # jal
JR = "jr"
JALR = "jalr"
SYSCALL = "syscall"
BREAK = "break"
COP0 = "cop0"          # mfc0, mtc0, rfe
GTE_MOVE = "gte_move"  # mfc2, cfc2, mtc2, ctc2
GTE_MEM = "gte_mem"    # lwc2, swc2
GTE_CMD = "gte_cmd"    # a GTE command (RTPS, MVMVA, ...)
INVALID = "invalid"

_SPECIAL = {
    0x00: "sll", 0x02: "srl", 0x03: "sra", 0x04: "sllv", 0x06: "srlv", 0x07: "srav",
    0x08: "jr", 0x09: "jalr", 0x0C: "syscall", 0x0D: "break",
    0x10: "mfhi", 0x11: "mthi", 0x12: "mflo", 0x13: "mtlo",
    0x18: "mult", 0x19: "multu", 0x1A: "div", 0x1B: "divu",
    0x20: "add", 0x21: "addu", 0x22: "sub", 0x23: "subu",
    0x24: "and", 0x25: "or", 0x26: "xor", 0x27: "nor", 0x2A: "slt", 0x2B: "sltu",
}
_PRIMARY = {
    0x02: "j", 0x03: "jal", 0x04: "beq", 0x05: "bne", 0x06: "blez", 0x07: "bgtz",
    0x08: "addi", 0x09: "addiu", 0x0A: "slti", 0x0B: "sltiu", 0x0C: "andi", 0x0D: "ori", 0x0E: "xori", 0x0F: "lui",
    0x20: "lb", 0x21: "lh", 0x22: "lwl", 0x23: "lw", 0x24: "lbu", 0x25: "lhu", 0x26: "lwr",
    0x28: "sb", 0x29: "sh", 0x2A: "swl", 0x2B: "sw", 0x2E: "swr",
    0x32: "lwc2", 0x3A: "swc2",
}
LOADS = {"lb", "lh", "lwl", "lw", "lbu", "lhu", "lwr"}
STORES = {"sb", "sh", "swl", "sw", "swr"}

GTE_COMMANDS = {
    0x01: "RTPS", 0x06: "NCLIP", 0x0C: "OP", 0x10: "DPCS", 0x11: "INTPL", 0x12: "MVMVA", 0x13: "NCDS",
    0x14: "CDP", 0x16: "NCDT", 0x1B: "NCCS", 0x1C: "CC", 0x1E: "NCS", 0x20: "NCT", 0x28: "SQR",
    0x29: "DCPL", 0x2A: "DPCT", 0x2D: "AVSZ3", 0x2E: "AVSZ4", 0x30: "RTPT", 0x3D: "GPF", 0x3E: "GPL",
    0x3F: "NCCT",
}


@dataclass(frozen=True, slots=True)
class Insn:
    address: int
    word: int
    op: str                       # mnemonic
    kind: str
    rs: int = 0
    rt: int = 0
    rd: int = 0
    shamt: int = 0
    imm: int = 0                  # sign-extended 16-bit immediate (or GTE command word)
    target: int | None = None     # branch or jump destination
    reads: tuple[int, ...] = ()   # general registers read
    writes: tuple[int, ...] = ()  # general registers written (r0 never listed)

    @property
    def uimm(self) -> int:
        return self.imm & 0xFFFF

    @property
    def has_delay_slot(self) -> bool:
        return self.kind in (BRANCH, JUMP, CALL, JR, JALR)

    @property
    def register_jump(self) -> bool:
        """A non-linking register jump. jalr zero,rs discards its link just like jr rs."""
        return self.kind == JR or (self.kind == JALR and self.rd == 0)

    @property
    def ends_block(self) -> bool:
        """Control never falls through past the delay slot."""
        if self.kind == JUMP or self.register_jump:
            return True
        return self.op == "beq" and self.rs == 0 and self.rt == 0

    @property
    def links(self) -> bool:
        return self.kind == CALL or (self.kind == JALR and self.rd != 0) or self.op in ("bltzal", "bgezal")

    def text(self) -> str:
        """A short disassembly, for comments in generated code and for logs."""
        r = GPR_NAMES
        k, op = self.kind, self.op
        if k == INVALID:
            return f".word 0x{self.word:08x}"
        if op in ("sll", "srl", "sra"):
            return "nop" if self.word == 0 else f"{op} {r[self.rd]}, {r[self.rt]}, {self.shamt}"
        if op in ("sllv", "srlv", "srav"):
            return f"{op} {r[self.rd]}, {r[self.rt]}, {r[self.rs]}"
        if k == ALU and op in _SPECIAL.values():
            return f"{op} {r[self.rd]}, {r[self.rs]}, {r[self.rt]}"
        if op == "lui":
            return f"lui {r[self.rt]}, 0x{self.uimm:04x}"
        if op in ("andi", "ori", "xori"):
            return f"{op} {r[self.rt]}, {r[self.rs]}, 0x{self.uimm:04x}"
        if k == ALU:
            return f"{op} {r[self.rt]}, {r[self.rs]}, {self.imm}"
        if k in (LOAD, STORE):
            return f"{op} {r[self.rt]}, {self.imm}({r[self.rs]})"
        if k == GTE_MEM:
            return f"{op} ${self.rt}, {self.imm}({r[self.rs]})"
        if k == MULDIV:
            return f"{op} {r[self.rs]}, {r[self.rt]}"
        if op in ("mfhi", "mflo"):
            return f"{op} {r[self.rd]}"
        if op in ("mthi", "mtlo"):
            return f"{op} {r[self.rs]}"
        if k in (JUMP, CALL):
            return f"{op} 0x{self.target:08x}"
        if k == BRANCH:
            if op in ("beq", "bne"):
                return f"{op} {r[self.rs]}, {r[self.rt]}, 0x{self.target:08x}"
            return f"{op} {r[self.rs]}, 0x{self.target:08x}"
        if k == JR:
            return f"jr {r[self.rs]}"
        if k == JALR:
            return f"jalr {r[self.rd]}, {r[self.rs]}"
        if k in (SYSCALL, BREAK):
            return op
        if k == COP0:
            return op if op == "rfe" else f"{op} {r[self.rt]}, ${self.rd}"
        if k == GTE_MOVE:
            return f"{op} {r[self.rt]}, ${self.rd}"
        if k == GTE_CMD:
            return f"gte {GTE_COMMANDS.get(self.imm & 0x3F, hex(self.imm & 0x3F))} 0x{self.imm:07x}"
        return op


def _sext16(value: int) -> int:
    return value - 0x10000 if value & 0x8000 else value


def _regs(*numbers: int) -> tuple[int, ...]:
    return tuple(n for n in numbers if n != 0)


def decode(word: int, address: int) -> Insn:
    """Decode one instruction word found at `address`."""
    word &= 0xFFFFFFFF
    opcode = word >> 26
    rs, rt, rd = (word >> 21) & 31, (word >> 16) & 31, (word >> 11) & 31
    shamt, funct = (word >> 6) & 31, word & 0x3F
    imm = _sext16(word & 0xFFFF)

    def make(op: str, kind: str, **fields) -> Insn:
        return Insn(address=address, word=word, op=op, kind=kind, rs=rs, rt=rt, rd=rd, shamt=shamt, imm=imm, **fields)

    if opcode == 0x00:
        op = _SPECIAL.get(funct)
        if op is None:
            return make(".word", INVALID)
        if op in ("sll", "srl", "sra"):
            return make(op, ALU, reads=_regs(rt), writes=_regs(rd))
        if op in ("sllv", "srlv", "srav"):
            return make(op, ALU, reads=_regs(rt, rs), writes=_regs(rd))
        if op == "jr":
            return make(op, JR, reads=_regs(rs))
        if op == "jalr":
            return make(op, JALR, reads=_regs(rs), writes=_regs(rd))
        if op == "syscall":
            return make(op, SYSCALL)
        if op == "break":
            return make(op, BREAK)
        if op in ("mfhi", "mflo"):
            return make(op, HILO, writes=_regs(rd))
        if op in ("mthi", "mtlo"):
            return make(op, HILO, reads=_regs(rs))
        if op in ("mult", "multu", "div", "divu"):
            return make(op, MULDIV, reads=_regs(rs, rt))
        return make(op, ALU, reads=_regs(rs, rt), writes=_regs(rd))

    if opcode == 0x01:
        # BcondZ: bit 16 chooses lt/ge; the link happens only when bits 20..17 are 1000b (psx-spx).
        op = ("bgez" if rt & 1 else "bltz") + ("al" if (rt & 0x1E) == 0x10 else "")
        target = (address + 4 + (imm << 2)) & 0xFFFFFFFF
        return make(op, BRANCH, target=target, reads=_regs(rs), writes=(RA,) if op.endswith("al") else ())

    if opcode in (0x02, 0x03):
        target = ((address + 4) & 0xF0000000) | ((word & 0x03FFFFFF) << 2)
        if opcode == 0x02:
            return make("j", JUMP, target=target)
        return make("jal", CALL, target=target, writes=(RA,))

    if opcode in (0x04, 0x05, 0x06, 0x07):
        op = _PRIMARY[opcode]
        target = (address + 4 + (imm << 2)) & 0xFFFFFFFF
        reads = _regs(rs, rt) if opcode in (0x04, 0x05) else _regs(rs)
        return make(op, BRANCH, target=target, reads=reads)

    if 0x08 <= opcode <= 0x0F:
        op = _PRIMARY[opcode]
        reads = () if op == "lui" else _regs(rs)
        return make(op, ALU, reads=reads, writes=_regs(rt))

    if opcode == 0x10:  # COP0
        if rs == 0x00:
            return make("mfc0", COP0, writes=_regs(rt))
        if rs == 0x04:
            return make("mtc0", COP0, reads=_regs(rt))
        if rs == 0x10 and funct == 0x10:
            return make("rfe", COP0)
        return make(".word", INVALID)

    if opcode == 0x12:  # COP2, the GTE
        if word & (1 << 25):
            return Insn(address=address, word=word, op="gte", kind=GTE_CMD, imm=word & 0x1FFFFFF)
        moves = {0x00: "mfc2", 0x02: "cfc2", 0x04: "mtc2", 0x06: "ctc2"}
        op = moves.get(rs)
        if op is None:
            return make(".word", INVALID)
        if op in ("mfc2", "cfc2"):
            return make(op, GTE_MOVE, writes=_regs(rt))
        return make(op, GTE_MOVE, reads=_regs(rt))

    op = _PRIMARY.get(opcode)
    if op is None:
        return make(".word", INVALID)
    if op in LOADS:
        # lwl and lwr merge with the old value of rt, so they read it too.
        reads = _regs(rs, rt) if op in ("lwl", "lwr") else _regs(rs)
        return make(op, LOAD, reads=reads, writes=_regs(rt))
    if op in STORES:
        return make(op, STORE, reads=_regs(rs, rt))
    if op in ("lwc2", "swc2"):
        return make(op, GTE_MEM, reads=_regs(rs))
    return make(".word", INVALID)
