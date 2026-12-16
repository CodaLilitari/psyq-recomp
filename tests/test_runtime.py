"""The runtime with the baseline's devices: interrupts through the BIOS's exception path, timers, DMA.

Programs are assembled here, recompiled, compiled with the runtime and tests/harness.c, and run;
the checks are on what they leave in RAM. Needs a C11 compiler (tests/cc.py).
"""
import os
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

from asm import A0, A1, RA, S0, SP, T0, T1, T2, T9, V0, ZERO, Asm  # noqa: E402
from recomp.mips import analysis, emit  # noqa: E402
from cc import CC, EXE, EXTRA_FLAGS  # noqa: E402
from test_emit import RUNTIME  # noqa: E402

BASE = 0x80010000
DATA = 0x80100000
COUNTER, BUFFER, STACK_TOP = DATA, DATA + 0x10, DATA + 0x1F0


def bios_stub(a: Asm, name: str, vector: int, number: int) -> None:
    a.label(name)
    a.addiu(10, ZERO, vector)
    a.jr(10)
    a.addiu(9, ZERO, number)


@unittest.skipUnless(CC, "needs a C11 compiler: gcc, clang, or $CC")
class Runtime(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="psyq-recomp-runtime-"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.objects = []
        for name in RUNTIME + ["harness"]:
            source = ROOT / "runtime" / name if name != "harness" else HERE / "harness.c"
            obj = cls.tmp / (Path(name).stem + ".o")
            subprocess.run([CC, "-std=c11", "-O1", "-fwrapv", *EXTRA_FLAGS, "-I", str(ROOT / "runtime"), "-c",
                            str(source), "-o", str(obj)], check=True)
            cls.objects.append(obj)

    def run_program(self, a: Asm, entry: str, name: str) -> tuple[int, list[int], bytes]:
        code = a.assemble()
        image = analysis.Image(BASE, code)
        program = analysis.analyse(image, {a.labels[entry]}, use_pointers=False)
        files = emit.emit_program(program, emit.Options(), per_file=1000)
        work = self.tmp / name
        work.mkdir(exist_ok=True)
        sources = []
        for file_name, text in files.items():
            (work / file_name).write_text(text)
            if file_name.endswith(".c"):
                sources.append(str(work / file_name))
        binary = work / ("run" + EXE)
        subprocess.run([CC, "-std=c11", "-O1", "-fwrapv", "-w", *EXTRA_FLAGS, "-I", str(ROOT / "runtime"),
                        "-I", str(work), *sources, *map(str, self.objects), "-o", str(binary)], check=True)
        (work / "image.bin").write_bytes(code)
        regs = [0] * 32
        regs[SP] = 0x801FFF00
        regs[RA] = 0xFFFFFFF0
        (work / "regs.txt").write_text(" ".join(f"{v:08x}" for v in regs))
        result = subprocess.run([str(binary), str(work / "image.bin"), hex(BASE), str(work / "regs.txt"), hex(DATA),
                                 "512", hex(a.labels[entry])], capture_output=True, text=True,
                                env={**os.environ, "HARNESS_VERBOSE": "1", "HARNESS_TRACE": str(work / "trace.txt")},
                                timeout=120)
        self.last_trace = (work / "trace.txt").read_text() if (work / "trace.txt").exists() else ""
        self.last_stderr = result.stderr
        self.assertEqual(result.returncode, 0, result.stderr)
        head, regs_line, window = result.stdout.splitlines()[:3]
        return int(head.split()[1]), [int(x, 16) for x in regs_line.split()], bytes.fromhex(window)

    def test_vblank_interrupt_reaches_a_custom_exit(self):
        """The libetc pattern: SaveState + SetCustomExitFromException, then interrupts arrive there."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(A0, BUFFER); a.jal("SaveState"); a.nop()
        a.bne(V0, ZERO, "handler"); a.nop()                          # setjmp's second return lands here
        a.li(A0, BUFFER); a.jal("SetCustomExit"); a.nop()
        a.li(T0, STACK_TOP); a.li(T1, BUFFER); a.sw(T0, 4, T1)        # the handler runs on its own stack
        a.lui(T0, 0x1F80); a.addiu(T1, ZERO, 1); a.sh(T1, 0x1074, T0)  # I_MASK: vblank
        a.addiu(A0, ZERO, 2); a.syscall()                             # ExitCriticalSection
        a.li(S0, 0x5A5A)                                              # must survive the interrupts
        a.label("loop")
        a.li(T0, COUNTER); a.lw(T1, 0, T0); a.nop(); a.sltiu(T2, T1, 3); a.bne(T2, ZERO, "loop"); a.nop()
        a.sw(S0, 4, T0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("handler")
        a.li(T0, COUNTER); a.lw(T1, 0, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0, T0)
        a.sw(SP, 8, T0)                                               # where the handler's stack was
        a.lui(T0, 0x1F80); a.sh(ZERO, 0x1070, T0)                     # acknowledge: I_STAT = 0
        a.jal("ReturnFromException"); a.nop()
        bios_stub(a, "SaveState", 0xA0, 0x13)
        bios_stub(a, "SetCustomExit", 0xB0, 0x19)
        bios_stub(a, "ReturnFromException", 0xB0, 0x17)
        stop, regs, ram = self.run_program(a, "main", "vblank")
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-3000:])  # the program returned
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")       # noqa: E731
        self.assertEqual(word(0), 3)                                  # three vblank interrupts handled
        self.assertEqual(word(4), 0x5A5A)                             # s0 kept across them
        self.assertEqual(word(8), STACK_TOP)                          # the handler ran on the buffer's sp
        self.assertEqual(regs[SP], 0x801FFF00)

    def test_timer_target_interrupt_and_counter(self):
        """Timer 2 at system clock / 8 with an interrupt at its target, repeating."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(A0, BUFFER); a.jal("SaveState"); a.nop()
        a.bne(V0, ZERO, "handler"); a.nop()
        a.li(A0, BUFFER); a.jal("SetCustomExit"); a.nop()
        a.li(T0, STACK_TOP); a.li(T1, BUFFER); a.sw(T0, 4, T1)
        a.lui(T0, 0x1F80)
        a.addiu(T1, ZERO, 1000); a.sh(T1, 0x1128, T0)                 # T2 target
        a.addiu(T1, ZERO, 0x258); a.sh(T1, 0x1124, T0)                # T2 mode: /8, reset at target, IRQ at target, repeat
        a.addiu(T1, ZERO, 0x40); a.sh(T1, 0x1074, T0)                 # I_MASK: timer 2
        a.addiu(A0, ZERO, 2); a.syscall()
        a.label("loop")
        a.li(T0, COUNTER); a.lw(T1, 0, T0); a.nop(); a.sltiu(T2, T1, 5); a.bne(T2, ZERO, "loop"); a.nop()
        a.lui(T9, 0x1F80); a.lhu(T1, 0x1120, T9); a.nop(); a.sw(T1, 12, T0)   # counter stays below its target
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("handler")
        a.li(T0, COUNTER); a.lw(T1, 0, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0, T0)
        a.lui(T0, 0x1F80); a.sh(ZERO, 0x1070, T0)
        a.jal("ReturnFromException"); a.nop()
        bios_stub(a, "SaveState", 0xA0, 0x13)
        bios_stub(a, "SetCustomExit", 0xB0, 0x19)
        bios_stub(a, "ReturnFromException", 0xB0, 0x17)
        stop, _, ram = self.run_program(a, "main", "timer")
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")       # noqa: E731
        self.assertEqual(stop, 5)
        self.assertEqual(word(0), 5)
        self.assertLessEqual(word(12), 1000)

    def test_otc_dma_builds_an_ordering_table(self):
        a = Asm(BASE)
        a.label("main")
        a.lui(T0, 0x1F80)
        a.li(T1, 0x08000000); a.sw(T1, 0x10F0, T0)                    # DPCR: channel 6 enabled
        a.li(T1, DATA + 0x1C); a.sw(T1, 0x10E0, T0)                   # MADR: the last entry
        a.addiu(T1, ZERO, 8); a.sw(T1, 0x10E4, T0)                    # BCR: 8 entries
        a.li(T1, 0x11000002); a.sw(T1, 0x10E8, T0)                    # CHCR: start, trigger
        a.lw(A1, 0x10E8, T0); a.nop(); a.li(T2, DATA + 0x40); a.sw(A1, 0, T2)
        a.jr(RA); a.nop()
        stop, _, ram = self.run_program(a, "main", "otc")
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")       # noqa: E731
        self.assertEqual(stop, 5)
        self.assertEqual(word(0), 0x00FFFFFF)                         # the end marker comes first in memory
        for i in range(1, 8):
            self.assertEqual(word(4 * i), (DATA + 4 * (i - 1)) & 0x1FFFFF)
        self.assertEqual(word(0x40) & (1 << 24), 0)                   # busy cleared when it finished


if __name__ == "__main__":
    unittest.main()
