"""Decoder tests: every R3000A opcode, the odd encodings, and words that are not instructions."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from recomp.mips import isa  # noqa: E402

PC = 0x80010000


def r_type(funct, rs=0, rt=0, rd=0, shamt=0):
    return (rs << 21) | (rt << 16) | (rd << 11) | (shamt << 6) | funct


def i_type(opcode, rs=0, rt=0, imm=0):
    return (opcode << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def d(word, pc=PC):
    return isa.decode(word, pc)


class Special(unittest.TestCase):
    def test_shifts_by_constant(self):
        for funct, name in ((0x00, "sll"), (0x02, "srl"), (0x03, "sra")):
            insn = d(r_type(funct, rt=9, rd=8, shamt=4))
            self.assertEqual((insn.op, insn.kind, insn.shamt), (name, isa.ALU, 4))
            self.assertEqual((insn.reads, insn.writes), ((9,), (8,)))
        self.assertEqual(d(0).text(), "nop")

    def test_shifts_by_register(self):
        for funct, name in ((0x04, "sllv"), (0x06, "srlv"), (0x07, "srav")):
            insn = d(r_type(funct, rs=10, rt=9, rd=8))
            self.assertEqual((insn.op, insn.reads, insn.writes), (name, (9, 10), (8,)))

    def test_three_register_alu(self):
        names = {0x20: "add", 0x21: "addu", 0x22: "sub", 0x23: "subu", 0x24: "and", 0x25: "or",
                 0x26: "xor", 0x27: "nor", 0x2A: "slt", 0x2B: "sltu"}
        for funct, name in names.items():
            insn = d(r_type(funct, rs=4, rt=5, rd=2))
            self.assertEqual((insn.op, insn.kind, insn.reads, insn.writes), (name, isa.ALU, (4, 5), (2,)))
        self.assertEqual(d(r_type(0x21, rs=4, rt=5, rd=2)).text(), "addu v0, a0, a1")

    def test_writes_to_r0_are_not_listed(self):
        self.assertEqual(d(r_type(0x21, rs=4, rt=5, rd=0)).writes, ())
        self.assertEqual(d(r_type(0x21, rs=0, rt=0, rd=3)).reads, ())

    def test_hi_lo(self):
        for funct, name in ((0x18, "mult"), (0x19, "multu"), (0x1A, "div"), (0x1B, "divu")):
            insn = d(r_type(funct, rs=4, rt=5))
            self.assertEqual((insn.op, insn.kind, insn.reads, insn.writes), (name, isa.MULDIV, (4, 5), ()))
        self.assertEqual(d(r_type(0x10, rd=2)).writes, (2,))
        self.assertEqual(d(r_type(0x12, rd=3)).op, "mflo")
        self.assertEqual(d(r_type(0x11, rs=4)).reads, (4,))
        self.assertEqual(d(r_type(0x13, rs=4)).op, "mtlo")

    def test_jr_and_jalr(self):
        jr = d(r_type(0x08, rs=31))
        self.assertEqual((jr.kind, jr.reads, jr.has_delay_slot, jr.ends_block), (isa.JR, (31,), True, True))
        jalr = d(r_type(0x09, rs=25, rd=31))
        self.assertEqual((jalr.kind, jalr.reads, jalr.writes, jalr.links), (isa.JALR, (25,), (31,), True))
        self.assertFalse(jalr.ends_block)

    def test_syscall_break(self):
        self.assertEqual(d(0x0000000C).kind, isa.SYSCALL)
        self.assertEqual(d(0x0007000D).kind, isa.BREAK)

    def test_unknown_functs_are_invalid(self):
        for funct in (0x01, 0x05, 0x0A, 0x0B, 0x0E, 0x0F, 0x14, 0x1C, 0x28, 0x2C, 0x3F):
            self.assertEqual(d(r_type(funct, rs=1, rt=2, rd=3)).kind, isa.INVALID, hex(funct))


class Immediate(unittest.TestCase):
    def test_alu_immediates(self):
        names = {0x08: "addi", 0x09: "addiu", 0x0A: "slti", 0x0B: "sltiu", 0x0C: "andi", 0x0D: "ori", 0x0E: "xori"}
        for opcode, name in names.items():
            insn = d(i_type(opcode, rs=4, rt=2, imm=0xFFF0))
            self.assertEqual((insn.op, insn.kind, insn.reads, insn.writes), (name, isa.ALU, (4,), (2,)))
            self.assertEqual((insn.imm, insn.uimm), (-16, 0xFFF0))
        lui = d(i_type(0x0F, rs=7, rt=8, imm=0x1F80))
        self.assertEqual((lui.op, lui.reads, lui.writes, lui.uimm), ("lui", (), (8,), 0x1F80))
        self.assertEqual(lui.text(), "lui t0, 0x1f80")

    def test_loads(self):
        names = {0x20: "lb", 0x21: "lh", 0x23: "lw", 0x24: "lbu", 0x25: "lhu"}
        for opcode, name in names.items():
            insn = d(i_type(opcode, rs=29, rt=2, imm=8))
            self.assertEqual((insn.op, insn.kind, insn.reads, insn.writes), (name, isa.LOAD, (29,), (2,)))
        for opcode, name in ((0x22, "lwl"), (0x26, "lwr")):
            insn = d(i_type(opcode, rs=4, rt=2, imm=3))
            self.assertEqual((insn.op, insn.reads, insn.writes), (name, (4, 2), (2,)))
        self.assertEqual(d(i_type(0x23, rs=29, rt=31, imm=20)).text(), "lw ra, 20(sp)")

    def test_stores(self):
        names = {0x28: "sb", 0x29: "sh", 0x2A: "swl", 0x2B: "sw", 0x2E: "swr"}
        for opcode, name in names.items():
            insn = d(i_type(opcode, rs=29, rt=16, imm=-4))
            self.assertEqual((insn.op, insn.kind, insn.reads, insn.writes, insn.imm), (name, isa.STORE, (29, 16), (), -4))

    def test_unused_primary_opcodes_are_invalid(self):
        for opcode in (0x11, 0x13, 0x14, 0x18, 0x1F, 0x27, 0x2C, 0x2F, 0x30, 0x31, 0x33, 0x38, 0x39, 0x3B, 0x3F):
            self.assertEqual(d(i_type(opcode, rs=1, rt=2, imm=4)).kind, isa.INVALID, hex(opcode))


class Control(unittest.TestCase):
    def test_conditional_branches(self):
        beq = d(i_type(0x04, rs=4, rt=5, imm=-1))
        self.assertEqual((beq.op, beq.kind, beq.target, beq.reads), ("beq", isa.BRANCH, PC, (4, 5)))
        bne = d(i_type(0x05, rs=4, rt=0, imm=3))
        self.assertEqual((bne.target, bne.reads), (PC + 16, (4,)))
        self.assertEqual(d(i_type(0x06, rs=4, imm=1)).op, "blez")
        self.assertEqual(d(i_type(0x07, rs=4, imm=1)).op, "bgtz")
        self.assertTrue(d(i_type(0x04, imm=2)).ends_block)    # b (beq zero, zero)
        self.assertFalse(beq.ends_block)

    def test_bcondz_and_link_rules(self):
        # rt bit 0 picks ge/lt; the link needs rt bits 4..1 = 1000b (psx-spx); others are plain branches.
        cases = {0x00: "bltz", 0x01: "bgez", 0x10: "bltzal", 0x11: "bgezal",
                 0x02: "bltz", 0x03: "bgez", 0x12: "bltz", 0x13: "bgez", 0x1E: "bltz", 0x1F: "bgez"}
        for rt, name in cases.items():
            insn = d(i_type(0x01, rs=4, rt=rt, imm=4))
            self.assertEqual(insn.op, name, hex(rt))
            self.assertEqual(insn.writes, (31,) if name.endswith("al") else ())
            self.assertEqual(insn.target, PC + 20)

    def test_jumps(self):
        j = d((0x02 << 26) | (0x80020000 >> 2 & 0x03FFFFFF))
        self.assertEqual((j.op, j.kind, j.target, j.ends_block), ("j", isa.JUMP, 0x80020000, True))
        jal = d((0x03 << 26) | (0x8007D590 >> 2 & 0x03FFFFFF))
        self.assertEqual((jal.op, jal.kind, jal.target, jal.writes, jal.links), ("jal", isa.CALL, 0x8007D590, (31,), True))
        # The top four bits come from the delay slot's address.
        self.assertEqual(d(0x0C000000, 0x8FFFFFFC).target, 0x90000000)


class Coprocessors(unittest.TestCase):
    def test_cop0(self):
        mfc0 = d((0x10 << 26) | (0x00 << 21) | (2 << 16) | (12 << 11))
        self.assertEqual((mfc0.op, mfc0.kind, mfc0.rd, mfc0.writes), ("mfc0", isa.COP0, 12, (2,)))
        mtc0 = d((0x10 << 26) | (0x04 << 21) | (2 << 16) | (12 << 11))
        self.assertEqual((mtc0.op, mtc0.reads), ("mtc0", (2,)))
        self.assertEqual(d(0x42000010).op, "rfe")
        self.assertEqual(d((0x10 << 26) | (0x02 << 21)).kind, isa.INVALID)  # cfc0
        self.assertEqual(d(0x42000001).kind, isa.INVALID)  # tlbr: no TLB on the R3000A of the PS1

    def test_gte_moves(self):
        for rs, name in ((0x00, "mfc2"), (0x02, "cfc2"), (0x04, "mtc2"), (0x06, "ctc2")):
            insn = d((0x12 << 26) | (rs << 21) | (8 << 16) | (31 << 11))
            self.assertEqual((insn.op, insn.kind, insn.rd), (name, isa.GTE_MOVE, 31))
            if name in ("mfc2", "cfc2"):
                self.assertEqual((insn.writes, insn.reads), ((8,), ()))
            else:
                self.assertEqual((insn.writes, insn.reads), ((), (8,)))

    def test_gte_commands(self):
        rtps = d(0x4A180001)
        self.assertEqual((rtps.kind, rtps.imm), (isa.GTE_CMD, 0x0180001))
        self.assertIn("RTPS", rtps.text())
        self.assertIn("RTPT", d(0x4A280030).text())
        self.assertIn("NCLIP", d(0x4B400006).text())

    def test_gte_transfers(self):
        lwc2 = d(i_type(0x32, rs=4, rt=0, imm=8))
        self.assertEqual((lwc2.op, lwc2.kind, lwc2.reads, lwc2.writes), ("lwc2", isa.GTE_MEM, (4,), ()))
        swc2 = d(i_type(0x3A, rs=4, rt=14, imm=0))
        self.assertEqual((swc2.op, swc2.rt, swc2.reads), ("swc2", 14, (4,)))


if __name__ == "__main__":
    unittest.main()
