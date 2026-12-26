"""The generated C, compiled and run, against tests/mips_ref.py: directed cases and random code.

Needs a C11 compiler (gcc, clang, or $CC; see tests/cc.py); skipped without one. Each case runs from the same registers and RAM in both, and the
registers, HI/LO, a window of RAM and how the run ended must match.
"""
import random
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(HERE))

from asm import (A0, A1, A2, A3, AT, GP, K0, K1, RA, S0, S1, S2, S3, S4, S5, S6, S7, SP, T0, T1, T2,  # noqa: E402
                 T3, T4, T5, T6, T7, T8, T9, V0, V1, ZERO, Asm)
import mips_ref  # noqa: E402
from cc import CC, EXE, EXTRA_FLAGS  # noqa: E402
from recomp.mips import analysis, emit  # noqa: E402

BASE = 0x80010000
DATA = 0x80100000          # RAM window compared after each run; k1 points into it
WINDOW = 0x200
RUNTIME = ["cpu.c", "memory.c", "bios.c", "gte.c", "time.c", "irq.c", "timers.c", "gpu.c", "dma.c", "cdrom.c", "spu.c",
           "audio_pack.c", "sio0.c", "mdec.c", "fiber.c", "card.c", "libetc.c", "libapi.c", "libcd_direct.c",
           "libgpu_direct.c", "libpad.c", "libmcrd.c", "libpress.c", "libspu.c"]
STOP_EXIT, STOP_ERROR = 5, 4

START_REGS = [0] * 32
for _i, _v in enumerate([0, 0x11111111, 0x7FFFFFFF, 0x80000000, 5, 0xFFFFFFFF, 0x1234, 0xFFFF8000,
                         0x00010001, 0xDEADBEEF, 3, 0x80000001, 0xFFFFFFFE, 1, 0x0000FFFF, 0x12345678,
                         7, 0xCAFEBABE, 0x100, 0x7FFF, 0x8000, 0xFF, 0x80, 0x40000000,
                         0x13579BDF, 0x2468ACE0]):
    START_REGS[_i] = _v
START_REGS[K0] = 0
START_REGS[K1] = DATA + 0x100
START_REGS[GP] = DATA
START_REGS[SP] = 0x801FFF00
START_REGS[30] = 0x801FFF00
START_REGS[RA] = mips_ref.RETURN


def data_words(seed: int) -> bytes:
    rng = random.Random(seed)
    return bytes(rng.randrange(256) for _ in range(WINDOW))


@unittest.skipUnless(CC, "needs a C11 compiler: gcc, clang, or $CC")
class Emitted(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="psyq-recomp-test-"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.objects = []
        for name in RUNTIME + ["harness"]:
            source = ROOT / "runtime" / name if name != "harness" else HERE / "harness.c"
            obj = cls.tmp / (Path(name).stem + ".o")
            subprocess.run([CC, "-std=c11", "-O1", "-fwrapv", "-fno-strict-aliasing", *EXTRA_FLAGS,
                            "-I", str(ROOT / "runtime"), "-c", str(source), "-o", str(obj)], check=True)
            cls.objects.append(obj)

    def compare(self, a: Asm, entries: list[str], seed: int = 1, name: str = "case", *, wrapper=None):
        """Recompile `a`, run each entry in C and in the reference, and compare."""
        code = a.assemble()
        image_bytes = code + b"\0" * ((DATA - BASE) - len(code)) + data_words(seed)
        addresses = [a.labels[e] for e in entries]
        image = analysis.Image(BASE, code)
        program = analysis.analyse(image, set(addresses), use_pointers=False)
        opts = emit.Options()
        if wrapper:
            opts.wrappers[a.labels[wrapper]] = "run_reference"
        files = emit.emit_program(program, opts, per_file=1000)
        if wrapper:
            files["wrap.c"] = ('#include "recomp_funcs.h"\n#include <stdlib.h>\n'
                               'void run_reference(psx_cpu *c, psx_func ref, uint32_t entry) {\n'
                               f'    if (entry != {a.labels[wrapper]}u) abort();\n'
                               '    static int inside; if (inside++) abort(); ref(c); inside--;\n}\n')
        files["recomp_overlays.c"] = emit.emit_overlay_list([])
        work = self.tmp / name
        work.mkdir(exist_ok=True)
        sources = []
        for file_name, text in files.items():
            (work / file_name).write_text(text)
            if file_name.endswith(".c"):
                sources.append(str(work / file_name))
        binary = work / ("run" + EXE)
        subprocess.run([CC, "-std=c11", "-O1", "-fwrapv", "-fno-strict-aliasing", "-w", *EXTRA_FLAGS,
                        "-I", str(ROOT / "runtime"), "-I", str(work), *sources, *map(str, self.objects),
                        "-o", str(binary)], check=True)
        (work / "image.bin").write_bytes(image_bytes)
        (work / "regs.txt").write_text(" ".join(f"{v:08x}" for v in START_REGS))
        out = subprocess.run([str(binary), str(work / "image.bin"), hex(BASE), str(work / "regs.txt"), hex(DATA),
                              str(WINDOW), *map(hex, addresses)], check=True, capture_output=True, text=True).stdout
        lines = out.splitlines()
        self.assertEqual(len(lines), 3 * len(entries), out)
        for n, (label, address) in enumerate(zip(entries, addresses)):
            head, regs, window = lines[3 * n:3 * n + 3]
            _, stop, stop_pc = head.split()
            values = [int(x, 16) for x in regs.split()]
            ref = mips_ref.Machine()
            ref.load_image(BASE, image_bytes)
            ref.r = list(START_REGS)
            expected_stop, expected_pc = STOP_EXIT, 0
            try:
                ref.run(address)
            except mips_ref.Stop as why:
                expected_stop, expected_pc = STOP_ERROR, why.pc
            with self.subTest(entry=label):
                self.assertEqual((int(stop), int(stop_pc, 16)), (expected_stop, expected_pc), f"{label}: how it ended")
                for i in range(32):
                    self.assertEqual(values[i], ref.r[i], f"{label}: r{i}")
                self.assertEqual((values[32], values[33]), (ref.hi, ref.lo), f"{label}: hi/lo")
                o = DATA & 0x1FFFFF
                self.assertEqual(window, ref.ram[o:o + WINDOW].hex(), f"{label}: RAM window")

    # ---- directed cases -------------------------------------------------------------------------
    def test_callable_reference(self):
        a = Asm(BASE)
        a.label("direct")
        a.move(T0, RA); a.jal("wrapped"); a.nop()
        a.move(RA, T0); a.jr(RA); a.nop()
        a.label("wrapped")
        a.addiu(V0, ZERO, 47); a.jr(RA); a.sw(V0, 0, GP)
        self.compare(a, ["direct", "wrapped"], name="reference", wrapper="wrapped")

    def test_alu(self):
        a = Asm(BASE)
        a.label("alu")
        a.addu(T0, A0, A1); a.subu(T1, A2, A3); a.and_(T2, T7, S0); a.or_(T3, S1, S2); a.xor(T4, T5, T6)
        a.nor(T5, A1, ZERO); a.slt(T6, A2, A3); a.sltu(T7, A2, A3); a.slt(S0, A3, A2); a.sltu(S1, A3, A2)
        a.sll(S2, A1, 31); a.srl(S3, A2, 1); a.sra(S4, A3, 7); a.sllv(S5, T9, A0); a.srlv(S6, A3, T6)
        a.srav(S7, A3, A0); a.addiu(V0, A1, -1); a.slti(V1, A3, -5); a.sltiu(A0, A3, -5); a.andi(A1, A1, 0xF0F0)
        a.ori(A2, ZERO, 0x8001); a.xori(A3, T9, 0xFFFF); a.lui(T8, 0x8000); a.addu(ZERO, A0, A1)
        a.add(T9, A0, A0); a.addi(GP, GP, -4); a.sub(K0, A1, A0)
        a.jr(RA); a.nop()
        self.compare(a, ["alu"], name="alu")

    def test_mult_div(self):
        a = Asm(BASE)
        for label, (x, y) in {"m1": (A2, A3), "m2": (A1, A1), "m3": (T7, T0)}.items():
            a.label(label); a.mult(x, y); a.mfhi(V0); a.mflo(V1); a.multu(x, y); a.mfhi(T0); a.mflo(T1)
            a.jr(RA); a.nop()
        cases = {"d_by_zero": (A0, ZERO), "d_neg_by_zero": (A1, ZERO), "d_min_by_minus1": (V1, A1),
                 "d_neg_by_pos": (T1, T2), "d_pos_by_neg": (T7, T4), "d_neg_by_neg": (A3, T4), "d_plain": (S7, A0)}
        for label, (x, y) in cases.items():
            a.label(label); a.div(x, y); a.mfhi(V0); a.mflo(V1); a.divu(x, y); a.mfhi(T0); a.mflo(T1)
            a.mthi(A0); a.mtlo(A1); a.jr(RA); a.nop()
        self.compare(a, ["m1", "m2", "m3", *cases], name="muldiv")

    def test_loads_and_stores(self):
        a = Asm(BASE)
        a.label("ls")
        a.sb(A3, 0, K1); a.sh(T7, 2, K1); a.sw(S7, 4, K1); a.sb(A1, -1, K1)
        a.lb(T0, 0, K1); a.lbu(T1, 0, K1); a.lh(T2, 2, K1); a.lhu(T3, 2, K1); a.lw(T4, 4, K1)
        a.lb(T5, -1, K1); a.lbu(T6, -1, K1); a.lh(V0, -0x100, K1); a.lw(V1, 0xFC, K1)
        a.jr(RA); a.nop()
        a.label("unaligned")
        for off in range(4):
            a.lwl(T0 + off, 16 + off, K1); a.lwr(T0 + off, 16 + off, K1)
            a.lwr(S0 + off, 32 + off, K1); a.lwl(S0 + off, 35 + off, K1)       # the usual unaligned load pair
        for off in range(4):
            a.swl(A1, 64 + 8 * off + off, K1); a.swr(A2, 96 + 8 * off + off, K1)
        a.swr(A3, 128, K1); a.swl(A3, 131, K1)                                    # the usual unaligned store pair
        a.swr(T7, 133, K1); a.swl(T7, 136, K1)
        a.jr(RA); a.nop()
        self.compare(a, ["ls", "unaligned"], name="loadstore")

    def test_control(self):
        a = Asm(BASE)
        a.label("loop")
        a.addiu(V0, ZERO, 0); a.addiu(T0, ZERO, 10)
        a.label("again"); a.addu(V0, V0, T0); a.addiu(T0, T0, -1); a.bgtz(T0, "again"); a.sll(V1, V0, 1)
        a.jr(RA); a.nop()

        a.label("cond_in_slot")                      # the delay slot changes the register the branch tests
        a.addiu(T0, ZERO, 0); a.beq(T0, ZERO, "taken"); a.addiu(T0, T0, 1)
        a.addiu(V0, ZERO, 99)
        a.label("taken"); a.bne(T0, ZERO, "out"); a.addiu(T0, ZERO, 0)
        a.addiu(V0, ZERO, 98)
        a.label("out"); a.jr(RA); a.move(V1, T0)

        a.label("slot_target")                       # a branch to another branch's delay slot
        a.addiu(S0, ZERO, 0); a.addiu(A0, ZERO, 1); a.jal("ds"); a.nop(); a.move(S0, V0)
        a.addiu(A0, ZERO, 0); a.jal("ds"); a.nop(); a.move(S1, V0)
        a.lw(RA, 0, SP); a.addiu(RA, ZERO, 0); a.lui(RA, mips_ref.RETURN >> 16); a.ori(RA, RA, mips_ref.RETURN & 0xFFFF)
        a.jr(RA); a.nop()
        a.label("ds")
        a.addiu(V0, ZERO, 0); a.bne(A0, ZERO, "mid"); a.nop()
        a.b("end")
        a.label("mid"); a.addiu(V0, V0, 5)
        a.addiu(V0, V0, 100)
        a.label("end"); a.jr(RA); a.nop()

        a.label("links")                             # bltzal/bgezal link whether taken or not; jalr; bal
        a.move(S7, RA)
        a.bltzal(A0, "leaf"); a.addiu(T0, ZERO, 1); a.move(S0, RA)
        a.bgezal(A0, "leaf"); a.addiu(T1, ZERO, 2); a.move(S1, RA)
        a.bgezal(ZERO, "leaf"); a.nop(); a.move(S2, RA)
        a.la(T9, "leaf"); a.jalr(T9); a.addiu(T2, ZERO, 3); a.move(S3, RA)
        a.move(RA, S7)
        a.jr(RA); a.nop()
        a.label("leaf"); a.addiu(V0, V0, 7); a.jr(RA); a.addiu(V1, V1, 1)
        self.compare(a, ["loop", "cond_in_slot", "slot_target", "links"], name="control")

    def test_call_after_directly_entered_slot(self):
        a = Asm(BASE)
        a.label("entry"); a.move(S7, RA)
        a.bne(A0, ZERO, "slot"); a.nop()
        a.j("exit")
        a.label("slot"); a.li(V0, 7)    # direct entry continues to jal, the jump skips it
        a.jal("leaf"); a.nop()
        a.label("exit"); a.move(RA, S7); a.jr(RA); a.nop()
        a.label("leaf"); a.jr(RA); a.addiu(V0, V0, 11)
        self.compare(a, ["entry"], name="slot_call")

    def test_invalid_entry(self):
        a = Asm(BASE)
        a.label("entry"); a.move(S7, RA); a.jal("bad"); a.nop()
        a.move(RA, S7); a.jr(RA); a.li(V0, 1)
        a.label("bad"); a.word(0xFFFFFFFF)
        self.compare(a, ["entry", "bad"], name="invalid_entry")

    def test_switch(self):
        a = Asm(BASE)
        a.label("switch")
        a.addiu(S0, ZERO, 0); a.addiu(A0, ZERO, 0)
        a.label("top")
        a.sltiu(V0, A0, 4); a.beq(V0, ZERO, "done"); a.sll(V0, A0, 2)
        a.word(0); a.addu(AT, AT, V0); a.word(0)
        patch = len(a.items) - 3
        a.nop(); a.jr(V0); a.nop()
        a.label("c0"); a.b("next"); a.addiu(S0, S0, 1)
        a.label("c1"); a.b("next"); a.addiu(S0, S0, 10)
        a.label("c2"); a.addiu(S0, S0, 100)
        a.label("c3"); a.addiu(S0, S0, 1000)
        a.label("next"); a.b("top"); a.addiu(A0, A0, 1)
        a.label("done"); a.jr(RA); a.move(V0, S0)
        a.label("table"); a.data("c0", "c1", "c2", "c3")
        table = a.labels["table"]
        a.items[patch] = (0x0F << 26) | (AT << 16) | (((table + 0x8000) >> 16) & 0xFFFF)
        a.items[patch + 2] = (0x23 << 26) | (AT << 21) | (V0 << 16) | (table & 0xFFFF)
        self.compare(a, ["switch"], name="switch")

    def test_switch_back_edge(self):
        a = Asm(BASE)
        a.label("entry"); a.li(T1, 4); a.la(T0, "table")
        a.label("top"); a.addiu(T1, T1, -1)
        a.beq(T1, ZERO, "exit"); a.nop()
        a.lw(T2, 0, T0); a.nop()
        jump = a.here
        a.jr(T2); a.nop()
        a.label("exit"); a.jr(RA); a.nop()
        a.nop(); a.label("table"); a.data("top")
        self.compare(a, ["entry"], name="switch_back")
        # A RAM-only loop can otherwise miss every scheduled event, including the budget.
        generated = (self.tmp / "switch_back" / "recomp_000.c").read_text()
        self.assertIn(f"PSX_LOOP(c, 0x{jump:08X}u);", generated)

    def test_load_delay(self):
        a = Asm(BASE)
        a.label("delay")
        a.lw(T0, 0, K1); a.addu(V0, T0, ZERO)        # the next instruction sees the old t0
        a.addu(V1, T0, ZERO)                           # and the one after sees the loaded value
        a.lw(T1, 4, K1); a.beq(T1, ZERO, "z"); a.addu(A0, T1, ZERO)   # the branch sees old t1, its slot the new
        a.addiu(A1, ZERO, 1)
        a.label("z")
        a.lw(T2, 8, K1); a.addiu(T2, ZERO, 5)          # a direct write in the delay slot wins
        a.lbu(T3, 12, K1); a.sll(A2, T3, 4)
        a.jr(RA); a.nop()

        a.label("delay_branch_target")                 # branch lands directly on a load delay slot (and fallthrough runs delayed)
        a.bne(A0, ZERO, "ld_target"); a.addiu(T0, ZERO, 10)
        a.lw(T0, 0, K1)
        a.label("ld_target")
        a.addiu(V0, T0, -1)                            # sees old t0 (10 -> 9) on fallthrough or direct branch
        a.addu(V1, T0, ZERO)                           # sees loaded word on fallthrough, or 10 on direct branch
        a.jr(RA); a.nop()

        a.label("delay_branch_fallthrough")            # same pattern entered through the load itself (A0 == 0)
        a.addiu(A0, ZERO, 0); a.b("delay_branch_target"); a.nop()
        self.compare(a, ["delay", "delay_branch_target", "delay_branch_fallthrough"], name="delay")

    def test_chained_load_delays(self):
        a = Asm(BASE)
        a.label("chain")
        a.sw(ZERO, 0, K1); a.move(T0, K1); a.li(T1, 7)
        a.lw(T0, 0, K1); a.lw(T1, 0, T0); a.move(V0, T1)
        a.jr(RA); a.move(V1, T1)

        a.label("same_reg")
        a.move(T0, K1); a.sw(A0, 0, K1); a.sw(A1, 4, K1)
        a.lw(T0, 0, K1); a.lw(T0, 4, T0); a.move(V0, T0)
        a.jr(RA); a.move(V1, T0)

        a.label("merge")
        a.move(T0, K1); a.sw(A0, 0, K1)
        # The second load uses old t0 as its base and the first load as its merge operand.
        a.lw(T0, 0, K1); a.lwl(T0, 4, T0); a.move(V0, T0)
        a.jr(RA); a.move(V1, T0)
        self.compare(a, ["chain", "same_reg", "merge"], name="chained_loads")

    def test_branch_slot_load_delays(self):
        a = Asm(BASE)
        a.label("unconditional")
        a.sw(ZERO, 0, K1); a.li(T1, 7)
        a.b("target"); a.lw(T1, 0, K1)
        a.nop()  # unreachable, so target is the only possible delay consumer
        a.label("target"); a.move(V0, T1)
        a.jr(RA); a.move(V1, T1)

        # Reach the same target either immediately or one instruction later.
        a.label("taken"); a.li(T0, 1); a.b("test"); a.nop()
        a.label("untaken"); a.li(T0, 0)
        a.label("test"); a.li(T1, 7)
        a.bne(T0, ZERO, "both"); a.lw(T1, 0, K1)
        a.move(S0, T1)
        a.label("both"); a.move(V0, T1)
        a.jr(RA); a.move(V1, T1)

        a.label("loop")
        a.li(T0, 2); a.li(T1, 7)
        a.label("top"); a.addu(V0, V0, T1); a.addiu(T0, T0, -1)
        a.bne(T0, ZERO, "top"); a.lw(T1, 0, K1)
        a.jr(RA); a.move(V1, T1)
        self.compare(a, ["unconditional", "taken", "untaken", "loop"], name="branch_slot_loads")

    def test_jalr_zero_tail_call(self):
        a = Asm(BASE)
        a.label("entry")
        a.la(T9, "leaf")
        a.jalr(T9, ZERO); a.li(T9, 0)  # jump uses t9 before the slot, keeps original ra
        a.label("unreachable"); a.li(V0, 0); a.jr(RA); a.nop()
        a.label("leaf"); a.li(V0, 7); a.jr(RA); a.nop()
        a.label("via_ra")
        a.move(S0, RA); a.la(RA, "leaf")
        a.jalr(RA, ZERO); a.move(RA, S0)  # restore the caller's ra in the slot, after reading the target
        a.jr(RA); a.nop()
        a.label("return_ra")
        a.jalr(RA, ZERO); a.li(V0, 9)     # true return through the incoming ra
        prog = analysis.analyse(analysis.Image(BASE, a.assemble()), {BASE, a.labels["leaf"]})
        self.assertNotIn(a.labels["unreachable"], prog.functions[BASE].body)
        self.assertIn(a.labels["unreachable"], prog.unreferenced)          # a function of its own, not the entry's
        self.compare(a, ["entry", "leaf", "via_ra", "return_ra"], name="jalr_zero")

    def test_return_through_another_register(self):
        """Hand-written code that keeps ra in a register across its calls and returns through that one."""
        a = Asm(BASE)
        a.label("entry")
        a.move(S7, RA); a.li(V0, 1); a.jal("keeps"); a.li(T0, 3)
        a.move(RA, S7); a.jr(RA); a.addiu(V1, V0, 1)     # still runs after the call
        a.label("keeps")
        a.move(S2, RA); a.la(S1, "leaf")
        a.label("again"); a.jalr(S1); a.addiu(T0, T0, -1)
        a.bgtz(T0, "again"); a.nop()
        a.jr(S2); a.addiu(V0, V0, 1)
        a.label("tail"); a.la(T9, "leaf"); a.jr(T9); a.nop()     # the same instruction, a real tail call
        a.label("leaf"); a.jr(RA); a.addiu(V0, V0, 7)
        self.compare(a, ["entry", "keeps", "tail", "leaf"], name="return_register")

    def test_overflow_traps(self):
        a = Asm(BASE)
        a.label("ovf"); a.addiu(T1, ZERO, 1); a.add(T0, S7, S7); a.addiu(T1, ZERO, 2); a.jr(RA); a.nop()
        a.label("ovf_imm"); a.addi(T0, V0, 1); a.jr(RA); a.nop()
        a.label("ovf_sub"); a.sub(T0, V1, A0); a.jr(RA); a.nop()
        a.label("no_ovf"); a.add(T0, V0, A1); a.addi(T1, V1, 1); a.sub(T2, V1, A1); a.jr(RA); a.nop()
        self.compare(a, ["ovf", "ovf_imm", "ovf_sub", "no_ovf"], name="overflow")

    # ---- random code ----------------------------------------------------------------------------
    def test_random_code(self):
        rng = random.Random(20261215)
        regs = [V0, V1, A0, A1, A2, A3, T0, T1, T2, T3, T4, T5, T6, T7, S0, S1, S2, S3, S4, S5, S6, S7, T8, T9]
        a = Asm(BASE)
        entries = []

        def operand():
            return rng.choice(regs + [ZERO])

        def plain(allow_load: bool):
            """One random instruction with no delay slot. Returns 'load' for loads."""
            kind = rng.random()
            d = rng.choice(regs + [ZERO]) if rng.random() < 0.95 else ZERO
            if kind < 0.40:
                getattr(a, rng.choice(["addu", "subu", "and_", "or_", "xor", "nor", "slt", "sltu"]))(d, operand(), operand())
            elif kind < 0.50:
                getattr(a, rng.choice(["sll", "srl", "sra"]))(d, operand(), rng.randrange(32))
            elif kind < 0.55:
                getattr(a, rng.choice(["sllv", "srlv", "srav"]))(d, operand(), operand())
            elif kind < 0.72:
                op = rng.choice(["addiu", "slti", "sltiu", "andi", "ori", "xori"])
                getattr(a, op)(d, operand(), rng.randrange(0x10000) if rng.random() < 0.5 else rng.choice([0, 1, 0x7FFF, 0x8000, 0xFFFF]))
            elif kind < 0.75:
                a.lui(d, rng.randrange(0x10000))
            elif kind < 0.80:
                getattr(a, rng.choice(["mult", "multu", "div", "divu"]))(operand(), operand())
            elif kind < 0.84:
                getattr(a, rng.choice(["mfhi", "mflo"]))(d)
            elif kind < 0.92 or not allow_load:
                op = rng.choice(["sb", "sh", "sw", "swl", "swr"])
                align = {"sh": 2, "sw": 4}.get(op, 1)
                getattr(a, op)(operand(), rng.randrange(-0x100, 0xFC) // align * align, K1)
                return "store"
            else:
                op = rng.choice(["lb", "lbu", "lh", "lhu", "lw", "lwl", "lwr"])
                align = {"lh": 2, "lhu": 2, "lw": 4}.get(op, 1)
                getattr(a, op)(d, rng.randrange(-0x100, 0xFC) // align * align, K1)
                return ("load", d)
            return "alu"

        for n in range(48):
            name = f"r{n}"
            entries.append(name)
            a.label(name)
            labels_due: list[tuple[int, str]] = []      # (instruction count at which to place, label)
            count = rng.randrange(24, 64)
            last = None
            for i in range(count):
                for at, lab in [x for x in labels_due if x[0] <= i]:
                    if isinstance(last, tuple):            # never put a label right after a load
                        labels_due.remove((at, lab)); labels_due.append((i + 1, lab)); continue
                    a.label(lab); labels_due.remove((at, lab))
                if rng.random() < 0.12 and i + 4 < count:
                    lab = f"{name}_{i}"
                    getattr(a, rng.choice(["beq", "bne"]))(operand(), operand(), lab) if rng.random() < 0.5 else \
                        getattr(a, rng.choice(["blez", "bgtz", "bltz", "bgez"]))(operand(), lab)
                    plain(allow_load=False)                  # delay slot: no load
                    labels_due.append((i + rng.randrange(2, 6), lab))
                    last = None
                    continue
                prev = last
                result = plain(allow_load=not isinstance(prev, tuple))
                if isinstance(result, tuple) and isinstance(prev, tuple) and result[1] == prev[1]:
                    pass
                last = result
            if isinstance(last, tuple):
                a.nop()
            for _, lab in labels_due:
                a.label(lab)
            a.jr(RA); a.nop()
        self.compare(a, entries, seed=7, name="random")

    def test_missing_delay_slot_emits_invalid(self):
        """A branch at the final word of an image has no delay slot and must emit psx_invalid instead of crashing."""
        # Single instruction at 0x80010000: jr ra (0x03e00008), no following word in the image.
        blob = (0x03E00008).to_bytes(4, "little")
        img = analysis.Image(0x80010000, blob)
        prog = analysis.analyse(img, {0x80010000})
        files = emit.emit_program(prog, emit.Options())
        code = "".join(v for k, v in files.items() if k.startswith("recomp_"))
        self.assertIn("psx_invalid(c, 0x80010004u", code)

    def test_extra_switches_indirect_jr(self):
        """Explicit extra_switches turn a register-held computed goto (jr reg) into an in-function switch."""
        a = Asm(0x80010000)
        a.label("entry")
        # jr a0; nop  (target passed in a0)
        a.jr(A0); a.nop()
        a.label("arm0")
        a.addiu(V0, ZERO, 11); a.jr(RA); a.nop()
        a.label("arm1")
        a.addiu(V0, ZERO, 22); a.jr(RA); a.nop()
        blob = a.assemble()
        img = analysis.Image(0x80010000, blob)
        prog = analysis.analyse(img, {a.labels["entry"]}, extra_switches={
            a.labels["entry"]: [a.labels["arm0"], a.labels["arm1"]],
        })
        self.assertEqual(prog.entries, [0x80010000])
        files = emit.emit_program(prog, emit.Options())
        code = "".join(v for k, v in files.items() if k.startswith("recomp_"))
        self.assertIn("switch (t)", code)
        self.assertIn(f"case 0x{a.labels['arm0']:08x}u:", code)
        self.assertIn(f"case 0x{a.labels['arm1']:08x}u:", code)


if __name__ == "__main__":
    unittest.main()
