"""The runtime with the baseline's devices: interrupts through the BIOS's exception path, timers, DMA,
the controller port.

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

from asm import A0, A1, RA, S0, SP, T0, T1, T2, T9, V0, V1, ZERO, Asm  # noqa: E402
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

    def run_program(self, a: Asm, entry: str, name: str, env: dict | None = None,
                    overlays: list[tuple[str, Asm, list[str]]] | None = None) -> tuple[int, list[int], bytes]:
        code = a.assemble()
        image = analysis.Image(BASE, code)
        program = analysis.analyse(image, {a.labels[entry]}, use_pointers=False)
        files = emit.emit_program(program, emit.Options(), per_file=1000)
        for ov_name, ov, ov_entries in overlays or []:
            ov_image = analysis.Image(ov.base, ov.assemble())
            ov_program = analysis.analyse(ov_image, {ov.labels[e] for e in ov_entries}, use_pointers=False)
            files.update(emit.emit_program(ov_program, emit.Options(), per_file=1000, overlay=ov_name))
        files["recomp_overlays.c"] = emit.emit_overlay_list([n for n, _, _ in overlays or []])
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
                                env={**os.environ, "HARNESS_VERBOSE": "1", "HARNESS_TRACE": str(work / "trace.txt"),
                                     **(env or {})},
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

    def test_pad_read_on_the_controller_port(self):
        """A digital pad read by polling, as the libraries do it: 01 42 00 00 00, /ACK after all but the last."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.lui(T0, 0x1F80)
        a.addiu(T1, ZERO, 0x40); a.sh(T1, 0x104A, T0)                 # JOY_CTRL: reset
        a.sh(ZERO, 0x104A, T0)
        a.addiu(T1, ZERO, 0x0D); a.sh(T1, 0x1048, T0)                 # JOY_MODE
        a.addiu(T1, ZERO, 0x88); a.sh(T1, 0x104E, T0)                 # JOY_BAUD: about 250 kHz
        a.li(T1, 0x1003); a.sh(T1, 0x104A, T0)                        # TXEN, /JOY1, ACK interrupt
        a.li(S0, DATA)                                                # replies go to the start of the window
        for i, byte in enumerate([0x01, 0x42, 0x00, 0x00, 0x00]):
            a.addiu(A0, ZERO, byte); a.jal("xfer"); a.nop()
            a.sb(V0, i, S0); a.sb(V1, 8 + i, S0)
        a.lui(T0, 0x1F80); a.sh(ZERO, 0x104A, T0)                     # deselect
        a.li(T1, 0x3003); a.sh(T1, 0x104A, T0)                        # slot 2: nothing plugged in
        a.addiu(A0, ZERO, 0x01); a.jal("xfer"); a.nop()
        a.sb(V0, 16, S0); a.sb(V1, 17, S0)
        a.lui(T0, 0x1F80); a.sh(ZERO, 0x104A, T0)
        a.li(T1, 0x1003); a.sh(T1, 0x104A, T0)                        # slot 1 again: a memory card's address
        a.addiu(A0, ZERO, 0x81); a.jal("xfer"); a.nop()
        a.sb(V0, 18, S0); a.sb(V1, 19, S0)
        a.lui(T0, 0x1F80); a.sh(ZERO, 0x104A, T0)
        a.lhu(T1, 0x1044, T0); a.nop(); a.sh(T1, 20, S0)              # JOY_STAT when idle
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        # xfer(a0): send a byte, return the reply in v0 and in v1 whether IRQ7 (/ACK) followed
        a.label("xfer")
        a.lui(T0, 0x1F80)
        a.label("tx_ready"); a.lhu(T1, 0x1044, T0); a.nop(); a.andi(T1, T1, 1); a.beq(T1, ZERO, "tx_ready"); a.nop()
        a.sb(A0, 0x1040, T0)
        a.label("rx_ready"); a.lhu(T1, 0x1044, T0); a.nop(); a.andi(T1, T1, 2); a.beq(T1, ZERO, "rx_ready"); a.nop()
        a.lbu(V0, 0x1040, T0)
        a.addiu(T2, ZERO, 200); a.addiu(V1, ZERO, 0)
        a.label("ack_wait"); a.lw(T1, 0x1070, T0); a.nop(); a.andi(T1, T1, 0x80); a.bne(T1, ZERO, "acked"); a.nop()
        a.addiu(T2, T2, -1); a.bne(T2, ZERO, "ack_wait"); a.nop()
        a.jr(RA); a.nop()
        a.label("acked"); a.addiu(V1, ZERO, 1)
        a.label("ack_high"); a.lhu(T1, 0x1044, T0); a.nop(); a.andi(T1, T1, 0x80); a.bne(T1, ZERO, "ack_high"); a.nop()
        a.lhu(T1, 0x104A, T0); a.nop(); a.ori(T1, T1, 0x10); a.sh(T1, 0x104A, T0)   # acknowledge JOY_STAT.9
        a.addiu(T1, ZERO, -129); a.sw(T1, 0x1070, T0)                 # and IRQ7 in I_STAT
        a.jr(RA); a.nop()
        stop, _, ram = self.run_program(a, "main", "pad", env={"HARNESS_PAD": hex(0x4008)})   # cross + start
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-3000:])
        self.assertEqual(list(ram[0:5]), [0xFF, 0x41, 0x5A, 0xF7, 0xBF])   # high-Z, ID 5A41h, buttons active low
        self.assertEqual(list(ram[8:13]), [1, 1, 1, 1, 0])                 # no /ACK after the last byte
        self.assertEqual(list(ram[16:18]), [0xFF, 0])                      # empty slot: high-Z, no /ACK
        self.assertEqual(list(ram[18:20]), [0xFF, 0])                      # no memory card
        stat = int.from_bytes(ram[20:22], "little")
        self.assertEqual(stat & 0x0287, 0x0005)                            # idle: TX ready 1 and 2, no IRQ
        self.assertIn("SIO0 slot 1: 01>ff 42>41 00>5a 00>f7 00>bf (4 ACK)", self.last_trace)

    def test_overlays_share_a_region(self):
        """Two overlays loaded in turn at one address: each call runs the one in RAM at the time."""
        OVL = 0x80180000
        overlays = []
        for tag, value in (("a", 0x1111), ("b", 0x2222)):
            o = Asm(OVL)
            o.label("entry")
            o.addiu(SP, SP, -24); o.sw(RA, 20, SP)
            o.jal(BASE + 0x400); o.nop()                              # back into the main program: bump()
            o.lw(RA, 20, SP); o.addiu(V0, ZERO, value)
            o.jr(RA); o.addiu(SP, SP, 24)
            o.word(0x3C000000 | value)                                # data that differs too
            overlays.append((f"part_{tag}.ovr", o, ["entry"]))
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for n, which in enumerate(("blob_a", "blob_b", "blob_a")):
            a.la(A0, which); a.jal("load"); a.nop()
            a.li(T9, OVL); a.jalr(T9); a.nop()                         # call into the region
            a.sw(V0, 4 * n, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("load")                                               # copy an overlay's words to OVL
        a.li(T0, OVL); a.addiu(T2, ZERO, len(overlays[0][1].assemble()) // 4)
        a.label("copy"); a.lw(T1, 0, A0); a.addiu(A0, A0, 4); a.sw(T1, 0, T0); a.addiu(T2, T2, -1)
        a.bne(T2, ZERO, "copy"); a.addiu(T0, T0, 4)
        a.jr(RA); a.nop()
        while a.here < BASE + 0x400:
            a.nop()
        a.label("bump")                                               # called from the overlays
        a.li(T0, DATA + 0x20); a.lw(T1, 0, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0, T0)
        a.jr(RA); a.nop()
        for tag, (_, o, _) in zip(("a", "b"), overlays):
            a.label(f"blob_{tag}")
            for i in range(0, len(o.assemble()), 4):
                a.word(int.from_bytes(o.assemble()[i:i + 4], "little"))
        stop, _, ram = self.run_program(a, "main", "overlays", overlays=overlays)
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-3000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")       # noqa: E731
        self.assertEqual([word(0), word(4), word(8)], [0x1111, 0x2222, 0x1111])
        self.assertEqual(word(0x20), 3)                               # each call went back into the main program
        self.assertIn("overlay part_b.ovr in use at 80180000", self.last_trace)


if __name__ == "__main__":
    unittest.main()
