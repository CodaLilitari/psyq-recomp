"""The runtime with the baseline's devices: interrupts through the BIOS's exception path, timers, DMA,
the controller port.

Programs are assembled here, recompiled, compiled with the runtime and tests/harness.c, and run;
the checks are on what they leave in RAM. Needs a C11 compiler (tests/cc.py).
"""
import os
import re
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

from asm import A0, A1, A2, A3, RA, S0, S2, SP, T0, T1, T2, T3, T9, V0, V1, ZERO, Asm  # noqa: E402
from recomp.mips import analysis, emit  # noqa: E402
from cc import CC, EXE, EXTRA_FLAGS  # noqa: E402
from test_emit import RUNTIME  # noqa: E402

BASE = 0x80010000
DATA = 0x80100000
COUNTER, BUFFER, STACK_TOP = DATA, DATA + 0x10, DATA + 0x1F0


def gte_set(a: Asm, data: dict[int, int], ctrl: dict[int, int]) -> None:
    for reg, value in data.items():
        a.li(T0, value)
        a.mtc2(T0, reg)
    for reg, value in ctrl.items():
        a.li(T0, value)
        a.ctc2(T0, reg)


GP0 = 0x1810   # offsets from 0x1F800000: GP0/GPUREAD and GP1/GPUSTAT
GP1 = 0x1814


def gp0(a: Asm, *words: int) -> None:
    """Send words to GP0 (T2 must hold 0x1F800000)."""
    for word in words:
        a.li(T0, word)
        a.sw(T0, GP0, T2)


def gpu_readback(a: Asm, x: int, y: int, w: int, h: int, offset: int) -> None:
    """A VRAM-to-CPU transfer of w*h halfwords, stored into the RAM window at DATA+offset."""
    gp0(a, 0xC0000000, (y << 16) | x, (h << 16) | w)
    a.li(T3, DATA + offset)
    for _ in range((w * h + 1) // 2):
        a.lw(T0, GP0, T2)
        a.nop()
        a.sw(T0, 0, T3)
        a.addiu(T3, T3, 4)


def gte_store(a: Asm, regs: list[int], offset: int = 0) -> None:
    """Copy GTE data registers to the RAM window, then FLAG (control register 31) after them."""
    a.li(T2, DATA)
    for i, reg in enumerate(regs):
        a.swc2(reg, offset + 4 * i, T2)
    a.cfc2(T0, 31)
    a.nop()
    a.sw(T0, offset + 4 * len(regs), T2)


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
                    overlays: list[tuple[str, Asm, list[str]]] | None = None,
                    overrides: dict[str, str] | None = None,
                    roots: list[str] | None = None) -> tuple[int, list[int], bytes]:
        code = a.assemble()
        image = analysis.Image(BASE, code)
        starts = {a.labels[entry]} | {a.labels[r] for r in roots or []} | {a.labels[k] for k in overrides or {}}
        program = analysis.analyse(image, starts, use_pointers=False)
        options = emit.Options(overrides={a.labels[k]: v for k, v in (overrides or {}).items()})
        files = emit.emit_program(program, options, per_file=1000)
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

    @staticmethod
    def _emit_pad_xfer(a: Asm):
        """xfer(a0): send one byte on SIO0; the reply in v0, in v1 whether IRQ7 (/ACK) followed."""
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

    def test_native_libetc_vsync(self):
        """The native VSync replacement (harness_vsync, an emitter override): the vblank
        counter is kept by a guest handler, the "registers" are RAM words the layout points
        at. Mode -1 reads the counter without waiting, 0 waits one vblank, 3 waits until
        three more have passed, 1 reports the timer ticks since the last waiting call."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(A0, BUFFER); a.jal("SaveState"); a.nop()
        a.bne(V0, ZERO, "handler"); a.nop()
        a.li(A0, BUFFER); a.jal("SetCustomExit"); a.nop()
        a.li(T0, STACK_TOP); a.li(T1, BUFFER); a.sw(T0, 4, T1)
        a.li(T0, DATA)
        a.li(T1, DATA + 0x68); a.sw(T1, 0x60, T0)          # gpustat_ptr -> fake GPUSTAT word
        a.li(T1, DATA + 0x6C); a.sw(T1, 0x64, T0)          # timer_ptr -> fake timer word
        a.sw(ZERO, 0x68, T0)                               # GPUSTAT: not interlaced
        a.li(T1, 1000); a.sw(T1, 0x6C, T0)                 # timer reads 1000
        a.li(T1, 900); a.sw(T1, 8, T0)                     # last_timer 900
        a.lui(T0, 0x1F80); a.addiu(T1, ZERO, 1); a.sh(T1, 0x1074, T0)  # I_MASK: vblank
        a.addiu(A0, ZERO, 2); a.syscall()                  # ExitCriticalSection
        a.addiu(A0, ZERO, -1); a.jal("vsync"); a.nop()     # the counter, at once
        a.li(T0, DATA); a.sw(V0, 0x40, T0); a.lw(T1, 0, T0); a.nop(); a.sw(T1, 0x44, T0)
        a.addiu(A0, ZERO, 0); a.jal("vsync"); a.nop()      # one vblank
        a.li(T0, DATA); a.sw(V0, 0x48, T0); a.lw(T1, 0, T0); a.nop(); a.sw(T1, 0x4C, T0)
        a.addiu(A0, ZERO, 3); a.jal("vsync"); a.nop()      # three more
        a.li(T0, DATA); a.sw(V0, 0x50, T0); a.lw(T1, 0, T0); a.nop(); a.sw(T1, 0x54, T0)
        a.li(T1, 1050); a.sw(T1, 0x6C, T0)                 # the timer has moved on
        a.addiu(A0, ZERO, 1); a.jal("vsync"); a.nop()      # elapsed only
        a.li(T0, DATA); a.sw(V0, 0x58, T0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("handler")
        a.li(T0, COUNTER); a.lw(T1, 0, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0, T0)
        a.lui(T0, 0x1F80); a.sh(ZERO, 0x1070, T0)
        a.jal("ReturnFromException"); a.nop()
        a.label("vsync"); a.jr(RA); a.nop()                # native (tests/harness.c)
        bios_stub(a, "SaveState", 0xA0, 0x13)
        bios_stub(a, "SetCustomExit", 0xB0, 0x19)
        bios_stub(a, "ReturnFromException", 0xB0, 0x17)
        stop, _, ram = self.run_program(a, "main", "vsync", overrides={"vsync": "harness_vsync"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-3000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")       # noqa: E731
        self.assertEqual((word(0x40), word(0x44)), (0, 0))    # counter read, nothing waited out
        self.assertEqual((word(0x48), word(0x4C)), (100, 1))  # one vblank; 1000 - 900 ticks
        self.assertEqual((word(0x50), word(0x54)), (0, 4))    # three more; timer unchanged
        self.assertEqual(word(0x58), 50)                      # 1050 - 1000
        self.assertEqual((word(4), word(8)), (4, 1000))      # last_counter, last_timer left behind

    def test_native_libetc_halfwords(self):
        """The mode swap (harness_etc_swap_halfword through the pointer
        word at DATA+0x68) answers the old halfword and stores the new
        one; the getter (harness_etc_get_halfword at DATA+0x6C) just
        answers it."""
        a = Asm(BASE)
        a.label("swap"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("gethw"); a.jr(RA); a.nop()                 # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, DATA + 0x80); a.sw(T1, 0x68, S0)           # mode halfword lives at +0x80
        a.li(T1, 0x1234); a.sh(T1, 0x80, S0)
        a.li(T1, 0xABCD); a.sh(T1, 0x6C, S0)                # the getter's halfword
        a.li(A0, 0x5678)
        a.jal("swap"); a.nop(); a.sw(V0, 0x100, S0)
        a.lhu(T1, 0x80, S0); a.nop(); a.sw(T1, 0x104, S0)
        a.li(A0, 0x9ABC)
        a.jal("swap"); a.nop(); a.sw(V0, 0x108, S0)
        a.jal("gethw"); a.nop(); a.sw(V0, 0x10C, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "etchalfwords",
            overrides={"swap": "harness_etc_swap_halfword", "gethw": "harness_etc_get_halfword"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0x100), word(0x104), word(0x108), word(0x10C)),
                         (0x1234, 0x5678, 0x5678, 0xABCD))

    def test_native_libetc_small_leaves(self):
        """Four small libetc leaves: the timer mark stores the timer
        halfword and the argument; the state check answers 0 only for
        a nonzero halfword at +230 with byte 255 at +70; the control
        setters mask the word their pointer names with 0xF0FFFFFF and
        set 0x20000000 (the first) or 0x22000000 (the second)."""
        a = Asm(BASE)
        a.label("mark"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("check"); a.jr(RA); a.nop()
        a.label("bits20"); a.jr(RA); a.nop()
        a.label("bits22"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, 0xBEEF); a.sh(T1, 0x70, S0)                # timer reading
        a.li(A0, 0x1234)
        a.jal("mark"); a.nop()
        a.lw(T1, 0x74, S0); a.nop(); a.sw(T1, 0x100, S0)
        a.lw(T1, 0x78, S0); a.nop(); a.sw(T1, 0x104, S0)
        for i, (half, byte) in enumerate(((0, 0xFF), (5, 0xFF), (5, 0x10))):
            a.li(T1, half); a.sh(T1, 0x80 + 230, S0)
            a.li(T1, byte); a.sb(T1, 0x80 + 70, S0)
            a.li(A0, DATA + 0x80)
            a.jal("check"); a.nop(); a.sw(V0, 0x108 + 4 * i, S0)
        a.li(T1, DATA + 0x90); a.sw(T1, 0x7C, S0)           # control pointer
        a.li(T1, 0x0F0F0F0F); a.sw(T1, 0x90, S0)
        a.jal("bits20"); a.nop()
        a.lw(T1, 0x90, S0); a.nop(); a.sw(T1, 0x114, S0)
        a.li(T1, 0x0F0F0F0F); a.sw(T1, 0x90, S0)
        a.jal("bits22"); a.nop()
        a.lw(T1, 0x90, S0); a.nop(); a.sw(T1, 0x118, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "etcleaves",
            overrides={"mark": "harness_etc_timer_mark", "check": "harness_etc_check_state",
                       "bits20": "harness_etc_control20", "bits22": "harness_etc_control22"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0x100), word(0x104)), (0xBEEF, 0x1234))
        self.assertEqual((word(0x108), word(0x10C), word(0x110)), (1, 0, 1))
        self.assertEqual((word(0x114), word(0x118)), (0x200F0F0F, 0x220F0F0F))

    def test_native_libetc_timer_and_stores(self):
        """The timer-mark check and three small stores. Elapsed: the
        marked words sit at +0xA0/+0xA4, the timer at +0x70 (mode
        +0x74, target +0x78). Plain, wrapped (target 0 and nonzero),
        and shifted cases answer 1 once the interval is reached. The
        table store writes the halfword plain or shifted; the
        change-only store writes only on a difference; the word clear
        zeroes the span."""
        a = Asm(BASE)
        a.label("elapsed"); a.jr(RA); a.nop()               # native (tests/harness.c)
        a.label("tabhalf"); a.jr(RA); a.nop()
        a.label("chg"); a.jr(RA); a.nop()
        a.label("clear"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x120

        def elapsed(mark, interval, now, mode, target):
            nonlocal out
            a.li(T1, mark); a.sw(T1, 0xA0, S0)
            a.li(T1, interval); a.sw(T1, 0xA4, S0)
            a.li(T1, now); a.sh(T1, 0x70, S0)
            a.li(T1, mode); a.sh(T1, 0x74, S0)
            a.li(T1, target); a.sh(T1, 0x78, S0)
            a.jal("elapsed"); a.nop(); a.sw(V0, out, S0)
            out += 4

        elapsed(100, 50, 120, 0x200, 0)      # diff 20 < 50 -> 0
        elapsed(100, 50, 200, 0x200, 0)      # diff 100 -> 1
        elapsed(600, 1000, 100, 0x200, 700)  # wrap by target: 800-600=200 < 1000 -> 0
        elapsed(60000, 100, 100, 0x200, 0)   # wrap +0x10000: diff 6636 -> 1
        elapsed(0, 10, 100, 0, 0)            # shifted: 100>>3=12 >= 10 -> 1
        elapsed(0, 13, 100, 0, 0)            # shifted: 12 < 13 -> 0
        a.li(T1, DATA + 0x140); a.sw(T1, 0x68, S0)          # table pointer
        a.li(T1, 4); a.sw(T1, 0x6C, S0)                     # shift 4
        a.li(A0, 3); a.li(A1, 0x1234); a.li(A2, 0)
        a.jal("tabhalf"); a.nop()
        a.lhu(T1, 0x146, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(A0, 4); a.li(A1, 0x12340); a.li(A2, 1)
        a.jal("tabhalf"); a.nop()
        a.lhu(T1, 0x148, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(T1, 0x77); a.sw(T1, 0x108, S0)                 # table entry 2
        a.li(A0, 2); a.li(A1, 0x77)
        a.jal("chg"); a.nop()
        a.li(A0, 2); a.li(A1, 0x88)
        a.jal("chg"); a.nop()
        a.lw(T1, 0x108, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(T1, 0xEE); a.sw(T1, 0x150, S0); a.sw(T1, 0x154, S0); a.sw(T1, 0x158, S0)
        a.li(A0, DATA + 0x150); a.li(A1, 2)
        a.jal("clear"); a.nop()
        for i in range(3):
            a.lw(T1, 0x150 + 4 * i, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "etcstores",
            overrides={"elapsed": "harness_etc_timer_elapsed",
                       "tabhalf": "harness_etc_table_half",
                       "chg": "harness_etc_store_changed",
                       "clear": "harness_etc_clear_words"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x120 + 4 * i) for i in range(6)], [0, 1, 0, 1, 1, 0])
        self.assertEqual([word(0x138 + 4 * i) for i in range(6)],
                         [0x1234, 0x1234, 0x88, 0, 0, 0xEE])

    def test_native_libetc_tick_adjust_delay(self):
        """The state tick, the value adjust and the busy delay. The
        tick bumps +76 each call; state 1 counts +74 to 2 and then
        finishes (state 255, +73 = 2); another state counts to 4 and
        runs the callback when +73 is set; the tail writes 255/0
        through +48 and clears +232 unless the +60 byte is 243. The
        adjust rounds by the modulus and masks, shifts, and stores
        or answers by index. The delay just runs."""
        a = Asm(BASE)
        a.label("cbstub")
        a.li(T9, DATA); a.lw(T2, 0x28, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x28, T9)
        a.sw(A0, 0x2C, T9); a.jr(RA); a.nop()
        a.label("tick"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("adjust"); a.jr(RA); a.nop()
        a.label("delay"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x160

        def words(off, count):
            nonlocal out
            for i in range(count):
                a.lw(T1, off + 4 * i, S0); a.nop(); a.sw(T1, out, S0)
                out += 4

        a.li(T1, a.labels["cbstub"]); a.sw(T1, 0x68, S0)
        # struct at +0xC0: state 1 from sub 1 -> 2 -> finish over 2 ticks
        a.li(T1, DATA + 0x1F8); a.sw(T1, 0xC0 + 60, S0)
        a.li(T1, DATA + 0x1FA); a.sw(T1, 0xC0 + 48, S0)
        a.li(T1, 41); a.sw(T1, 0xC0 + 76, S0)
        a.li(T1, (1 << 24) | (2 << 16) | (1 << 8) | 1); a.sw(T1, 0xC0 + 68, S0)
        # +68 word holds bytes 68..71: 1 at +70 (state) comes from byte 2; set bytes by hand instead
        a.sb(ZERO, 0xC0 + 68, S0); a.sb(ZERO, 0xC0 + 69, S0)
        a.li(T1, 1); a.sb(T1, 0xC0 + 70, S0)
        a.sb(ZERO, 0xC0 + 71, S0); a.sb(ZERO, 0xC0 + 72, S0)
        a.sb(ZERO, 0xC0 + 73, S0); a.sb(T1, 0xC0 + 74, S0)
        a.li(T1, 7); a.sb(T1, 0xC0 + 232, S0)
        a.li(A0, DATA + 0xC0)
        a.jal("tick"); a.nop()
        a.lw(T1, 0xC0 + 68, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.lw(T1, 0xC0 + 72, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.lw(T1, 0xC0 + 76, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(A0, DATA + 0xC0)
        a.jal("tick"); a.nop()
        a.lw(T1, 0xC0 + 68, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.lw(T1, 0xC0 + 72, S0); a.nop(); a.sw(T1, out, S0); out += 4
        # state 7, sub 4, +73 set -> callback, then the tail writes
        a.li(T1, 7); a.sb(T1, 0xC0 + 70, S0)
        a.li(T1, 1); a.sb(T1, 0xC0 + 73, S0)
        a.li(T1, 4); a.sb(T1, 0xC0 + 74, S0)
        a.li(A0, DATA + 0xC0)
        a.jal("tick"); a.nop()
        a.lhu(T1, 0x1FA, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.lbu(T1, 0xC0 + 232, S0); a.nop(); a.sw(T1, out, S0); out += 4
        # state 0 with +60 byte 243 -> the tail is skipped
        a.li(T1, 243); a.sb(T1, 0x1F8, S0)
        a.sb(ZERO, 0xC0 + 70, S0)
        a.li(T1, 9); a.sb(T1, 0xC0 + 232, S0)
        a.li(A0, DATA + 0xC0)
        a.jal("tick"); a.nop()
        a.lbu(T1, 0xC0 + 232, S0); a.nop(); a.sw(T1, out, S0); out += 4
        # adjust: table at +0x140, enable 1, shift 4, modulus 100, mask 0xF0
        a.li(T1, DATA + 0x140); a.sw(T1, 0x80, S0)
        a.li(T1, 1); a.sw(T1, 0x80 + 36, S0)
        a.li(T1, 4); a.sw(T1, 0x80 + 40, S0)
        a.li(T1, 100); a.sw(T1, 0x80 + 44, S0)
        a.li(T1, 0xF0); a.sw(T1, 0x80 + 48, S0)
        a.li(A0, 2); a.li(A1, 250)          # 250%100=50 -> (350 & ~0xF0)=270 -> >>4=16
        a.jal("adjust"); a.nop(); a.sw(V0, out, S0); out += 4
        a.lhu(T1, 0x144, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(A0, -2); a.li(A1, 200)         # divides evenly -> unshifted answer
        a.jal("adjust"); a.nop(); a.sw(V0, out, S0); out += 4
        a.li(A0, -1); a.li(A1, 0x12345)     # shifted 16-bit answer
        a.jal("adjust"); a.nop(); a.sw(V0, out, S0); out += 4
        a.jal("delay"); a.nop(); a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "etctick",
            overrides={"tick": "harness_etc_state_tick",
                       "adjust": "harness_etc_adjust_value",
                       "delay": "harness_etc_busy_delay"},
            roots=["cbstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        # after tick 1: state word bytes 68..71 = 0,0,1,0; sub word at 72 = +73=0,+74=2
        self.assertEqual((word(0x160), word(0x164), word(0x168)), (1 << 16, 2 << 16, 42))
        # after tick 2: state 255 at +70; +73 = 2 at byte 73 of the +72 word
        self.assertEqual((word(0x16C), word(0x170)), (0xFF << 16, (2 << 16) | (2 << 8)))
        # callback ran once with the struct; tail wrote 0x00FF and cleared +232
        self.assertEqual((word(0x28), word(0x2C)), (1, DATA + 0xC0))
        self.assertEqual((word(0x174), word(0x178), word(0x17C)), (0xFF, 0, 9))
        self.assertEqual([word(0x180 + 4 * i) for i in range(5)], [270, 16, 200, 0x1230, 0])

    def test_native_libetc_call_wrappers(self):
        """The one-call wrappers: each runs the callee with the
        layout's return address in ra and answers as it does. The
        plain shape passes the arguments through; the shifted
        shape moves a0 to a1 under a fixed a0; the fixed shape
        supplies both; the store pair writes a0/a1 to two words
        first; the invert shape answers the inverted word after
        the call. The stub records (a0, a1, ra) for each."""
        a = Asm(BASE)
        a.label("callee")
        a.li(T9, DATA); a.lw(T2, 0x30, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x30, T9)
        a.sw(A0, 0x34, T9); a.sw(A1, 0x38, T9); a.sw(RA, 0x3C, T9)
        a.li(V0, 0x123); a.jr(RA); a.nop()
        a.label("plain"); a.jr(RA); a.nop()                 # natives (tests/harness.c)
        a.label("shifted"); a.jr(RA); a.nop()
        a.label("fixed"); a.jr(RA); a.nop()
        a.label("storepair"); a.jr(RA); a.nop()
        a.label("invert"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100

        def record():
            nonlocal out
            a.sw(V0, out, S0); out += 4
            for off in (0x34, 0x38, 0x3C):
                a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4

        a.li(T1, a.labels["callee"]); a.sw(T1, 0x50, S0)
        a.li(T1, 0x0000FFFF); a.sw(T1, 0x68, S0)            # the invert shape's word
        a.li(A0, 11); a.li(A1, 22); a.jal("plain"); a.nop(); record()
        a.li(A0, 77); a.li(A1, 88); a.jal("shifted"); a.nop(); record()
        a.li(A0, 1); a.li(A1, 2); a.jal("fixed"); a.nop(); record()
        a.li(A0, 0xAAAA); a.li(A1, 0xBBBB); a.jal("storepair"); a.nop(); record()
        a.li(A0, 5); a.li(A1, 6); a.jal("invert"); a.nop(); record()
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "etcwrap",
            overrides={"plain": "harness_etc_call_plain",
                       "shifted": "harness_etc_call_shifted",
                       "fixed": "harness_etc_call_fixed",
                       "storepair": "harness_etc_call_store_pair",
                       "invert": "harness_etc_call_invert_word"},
            roots=["callee"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        ret = 0x0BADF00D
        rows = [[word(0x100 + 16 * i + 4 * j) for j in range(4)] for i in range(5)]
        self.assertEqual(rows, [
            [0x123, 11, 22, ret],
            [0x123, 4, 77, ret],
            [0x123, 0xF0000003, 0x20, ret],
            [0x123, 0xAAAA, 0xBBBB, ret],
            [0xFFFF0000, 5, 6, ret],
        ])
        self.assertEqual((word(0x30), word(0x60), word(0x64)), (5, 0xAAAA, 0xBBBB))

    def test_native_libetc_table_and_words(self):
        """The table calls, the fixed-third-argument call, the word
        swap and the word getter. The table shapes run the entry
        the table word names, plain or with a0 shifted under a
        fixed one; the bool shape passes 12 in a2 and answers
        whether the callee's unsigned answer was under 1. The
        record stub answers the word at +0x44 each time, so one
        value serves every shape in turn."""
        a = Asm(BASE)
        a.label("callee")
        a.li(T9, DATA); a.lw(T2, 0x30, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x30, T9)
        a.sw(A0, 0x34, T9); a.sw(A1, 0x38, T9); a.sw(RA, 0x3C, T9); a.sw(A2, 0x40, T9)
        a.lw(V0, 0x44, T9); a.jr(RA); a.nop()
        a.label("tblplain"); a.jr(RA); a.nop()              # natives (tests/harness.c)
        a.label("tblshift"); a.jr(RA); a.nop()
        a.label("arg2bool"); a.jr(RA); a.nop()
        a.label("swapword"); a.jr(RA); a.nop()
        a.label("getword"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100

        def record():
            nonlocal out
            a.sw(V0, out, S0); out += 4
            for off in (0x34, 0x38, 0x3C, 0x40):
                a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4

        a.li(T1, DATA + 0x80); a.sw(T1, 0x70, S0)           # the table, from the table word
        a.li(T1, a.labels["callee"])
        a.sw(T1, 0x88, S0); a.sw(T1, 0x94, S0)              # entries +8 and +20
        a.sw(T1, 0x50, S0)                                  # the bool shape's callee
        a.li(T1, 7); a.sw(T1, 0x44, S0)                     # the stub's answer
        a.li(A0, 21); a.li(A1, 22); a.jal("tblplain"); a.nop(); record()
        a.li(A0, 33); a.jal("tblshift"); a.nop(); record()
        a.li(A0, 41); a.li(A1, 42); a.jal("arg2bool"); a.nop(); record()   # answer 7 -> 0
        a.sw(ZERO, 0x44, S0)
        a.li(A0, 43); a.li(A1, 44); a.jal("arg2bool"); a.nop(); record()   # answer 0 -> 1
        a.li(T1, 0x1111); a.sw(T1, 0x78, S0)
        a.li(A0, 0x2222); a.jal("swapword"); a.nop(); a.sw(V0, out, S0); out += 4
        a.li(T1, 0x3333); a.sw(T1, 0x7C, S0)
        a.jal("getword"); a.nop(); a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "etctbl",
            overrides={"tblplain": "harness_etc_call_table",
                       "tblshift": "harness_etc_call_table_shifted",
                       "arg2bool": "harness_etc_call_arg2_bool",
                       "swapword": "harness_etc_swap_word",
                       "getword": "harness_etc_get_word"},
            roots=["callee"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        ret = 0x0BADF00D
        rows = [[word(0x100 + 20 * i + 4 * j) for j in range(5)] for i in range(4)]
        self.assertEqual(rows, [
            [7, 21, 22, ret, 0],
            [7, 4, 33, ret, 0],
            [0, 41, 42, ret, 12],
            [1, 43, 44, ret, 12],
        ])
        self.assertEqual((word(0x30), word(0x150), word(0x154), word(0x78)), (4, 0x1111, 0x3333, 0x2222))

    def test_native_masks_stores_and_header(self):
        """The mask set/clear pair, the zero-pair call, the
        three-word argument store, the word copy and the filled
        packet header. The masks work on the word at block+4 by
        the table entry a0 names; the set answers a0 < 3, the
        clear answers 1. The rest are checked by what lands
        where."""
        a = Asm(BASE)
        a.label("callee")
        a.li(T9, DATA); a.sw(A0, 0x34, T9); a.sw(RA, 0x3C, T9)
        a.li(V0, 0x123); a.jr(RA); a.nop()
        a.label("maskset"); a.jr(RA); a.nop()              # natives (tests/harness.c)
        a.label("maskclear"); a.jr(RA); a.nop()
        a.label("zeropair"); a.jr(RA); a.nop()
        a.label("store3"); a.jr(RA); a.nop()
        a.label("copywords"); a.jr(RA); a.nop()
        a.label("hdrword"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        a.li(T1, DATA + 0x190); a.sw(T1, 0x160, S0)         # block pointer word
        for i, m in enumerate((0x2, 0x10, 0x800, 0x1)):
            a.li(T1, m); a.sw(T1, 0x170 + 4 * i, S0)
        a.li(T1, 0x100); a.sw(T1, 0x194, S0)                # block+4
        for call, idx in (("maskset", 2), ("maskset", 3), ("maskclear", 1), ("maskclear", 2)):
            a.li(A0, idx); a.jal(call); a.nop()
            a.sw(V0, out, S0); out += 4
            a.lw(T1, 0x194, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(T1, a.labels["callee"]); a.sw(T1, 0x50, S0)
        a.li(T1, 9); a.sw(T1, 0x188, S0)
        a.li(T1, 8); a.sw(T1, 0x18C, S0)
        a.li(A0, 55); a.jal("zeropair"); a.nop(); a.sw(V0, out, S0); out += 4
        a.li(A0, 11); a.li(A1, 22); a.li(A2, 33); a.jal("store3"); a.nop()
        for i, v in enumerate((0xA1, 0xB2, 0xC3)):
            a.li(T1, v); a.sw(T1, 0x1B0 + 4 * i, S0)
        a.li(A0, DATA + 0x1C0); a.li(A1, DATA + 0x1B0); a.li(A2, 3)
        a.jal("copywords"); a.nop()
        a.li(A0, DATA + 0x1D0); a.jal("hdrword"); a.nop()
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "etcmsk",
            overrides={"maskset": "harness_etc_mask_set",
                       "maskclear": "harness_etc_mask_clear",
                       "zeropair": "harness_etc_call_zero_pair",
                       "store3": "harness_cd_store_args3",
                       "copywords": "harness_cd_copy_words",
                       "hdrword": "harness_gpu_prim_header_word"},
            roots=["callee"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        pairs = [(word(0x100 + 8 * i), word(0x104 + 8 * i)) for i in range(4)]
        self.assertEqual(pairs, [(1, 0x900), (0, 0x901), (1, 0x901), (1, 0x101)])
        self.assertEqual((word(0x120), word(0x34), word(0x188), word(0x18C)), (0x123, 55, 0, 0))
        self.assertEqual([word(0x1A0 + 4 * i) for i in range(3)], [11, 22, 33])
        self.assertEqual([word(0x1C0 + 4 * i) for i in range(3)], [0xA1, 0xB2, 0xC3])
        self.assertEqual((ram[0x1D3], ram[0x1D7], word(0x1E4)), (5, 0x48, 0x55555555))

    def _record_stub(self, a, name, base, answer_off):
        """A stub recording (a0, a1, ra, count) at base and
        answering the word at answer_off."""
        a.label(name)
        a.li(T9, DATA); a.lw(T2, base + 12, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, base + 12, T9)
        a.sw(A0, base, T9); a.sw(A1, base + 4, T9); a.sw(RA, base + 8, T9)
        a.lw(V0, answer_off, T9); a.jr(RA); a.nop()

    def test_native_call_chains(self):
        """The three-call sequences, the two-stage init chain and
        the draw-mode packet. Each stub records what it was
        called with; the chain stops at a nonzero first answer."""
        a = Asm(BASE)
        self._record_stub(a, "sA", 0x80, 0x5C)
        self._record_stub(a, "sB", 0x90, 0x60)
        self._record_stub(a, "sC", 0xA0, 0x64)
        a.label("c3zero"); a.jr(RA); a.nop()               # natives (tests/harness.c)
        a.label("c3args"); a.jr(RA); a.nop()
        a.label("c3clear"); a.jr(RA); a.nop()
        a.label("chain"); a.jr(RA); a.nop()
        a.label("modeprim"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        for i, name in enumerate(("sA", "sB", "sC")):
            a.li(T1, a.labels[name]); a.sw(T1, 0x50 + 4 * i, S0)

        def snapshot():
            # v0, then (a0, ra, count) per stub, with a1 kept for B
            nonlocal out
            a.sw(V0, out, S0); out += 4
            for base, offs in ((0x80, (0, 8, 12)), (0x90, (0, 4, 8, 12)), (0xA0, (0, 8, 12))):
                for off in offs:
                    a.lw(T1, base + off, S0); a.nop(); a.sw(T1, out, S0); out += 4

        a.li(A0, 31); a.li(A1, 32); a.jal("c3zero"); a.nop(); snapshot()
        a.li(A0, 41); a.li(A1, 42); a.jal("c3args"); a.nop(); snapshot()
        a.li(T1, 6); a.sw(T1, 0x68, S0)
        a.li(A0, 51); a.jal("c3clear"); a.nop(); snapshot()
        a.li(T1, 5); a.sw(T1, 0x5C, S0)                     # first stage nonzero
        a.jal("chain"); a.nop(); snapshot()
        a.sw(ZERO, 0x5C, S0); a.sw(ZERO, 0x60, S0)          # both stages zero
        a.jal("chain"); a.nop(); snapshot()
        a.li(A0, DATA + 0x1E0); a.li(A1, 1); a.li(A2, 1); a.li(A3, 0xFFFF)
        a.jal("modeprim"); a.nop()
        a.li(A0, DATA + 0x1E8); a.li(A1, 0); a.li(A2, 0); a.li(A3, 0)
        a.jal("modeprim"); a.nop()
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "chains",
            overrides={"c3zero": "harness_etc_call3_zero",
                       "c3args": "harness_etc_call3_args",
                       "c3clear": "harness_etc_call3_clear",
                       "chain": "harness_cd_init_chain",
                       "modeprim": "harness_gpu_draw_mode_prim"},
            roots=["sA", "sB", "sC"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        rows = [[word(0x100 + 44 * i + 4 * j) for j in range(11)] for i in range(5)]
        # c3zero: B saw a0 = 0; counts 1 each
        self.assertEqual(rows[0], [1, 31, 0xA1, 1, 0, 32, 0xA2, 1, 0, 0xA3, 1])
        # c3args: B saw (1, 0x80100130); counts 2 each
        self.assertEqual(rows[1], [1, 41, 0xA1, 2, 1, DATA + 0x130, 0xA2, 2, 1, 0xA3, 2])
        # c3clear: args unchanged; counts 3 each; word zeroed
        self.assertEqual(rows[2], [0, 51, 0xA1, 3, 51, DATA + 0x130, 0xA2, 3, 51, 0xA3, 3])
        self.assertEqual(word(0x68), 0)
        # chain with first nonzero: answer 0, B not called again
        self.assertEqual((rows[3][0], rows[3][2], rows[3][3], rows[3][7]), (0, 0xB1, 4, 3))
        # chain with both zero: answer 1, B called with ret2
        self.assertEqual((rows[4][0], rows[4][6], rows[4][7]), (1, 0xB2, 4))
        self.assertEqual((ram[0x1E3], word(0x1E4), word(0x1EC)), (1, 0xE1000FFF, 0xE1000000))

    def test_native_install_light_entries(self):
        """The handler install, the light init and the ring-entry
        clear. The install clears through its clear stub, zeroes
        through its pointer word and registers (3, handler); the
        light init zeroes its four words and registers (2,
        handler) after a pass-through call."""
        a = Asm(BASE)
        self._record_stub(a, "sA", 0x80, 0x5C)
        self._record_stub(a, "sB", 0x90, 0x60)
        a.label("install"); a.jr(RA); a.nop()              # natives (tests/harness.c)
        a.label("light"); a.jr(RA); a.nop()
        a.label("entries"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["sA"]); a.sw(T1, 0x50, S0)
        a.li(T1, a.labels["sB"]); a.sw(T1, 0x54, S0)
        a.li(T1, DATA + 0x158); a.sw(T1, 0x15C, S0)
        a.li(T1, 7); a.sw(T1, 0x158, S0)
        a.jal("install"); a.nop(); a.sw(V0, 0x100, S0)
        for i in range(4):
            a.li(T1, i + 1); a.sw(T1, 0x160 + 4 * i, S0)
        a.li(T1, 0x77); a.sw(T1, 0x60, S0)                  # B's answer, the light init's own
        a.li(A0, 21); a.li(A1, 22); a.jal("light"); a.nop(); a.sw(V0, 0x104, S0)
        a.li(T1, DATA + 0x180); a.sw(T1, 0x140, S0)
        for off in (0x180, 0x1A0, 0x1C0, 0x1E0):
            a.li(T1, 9); a.sw(T1, off, S0)
        a.li(A0, 1); a.li(A1, 2); a.jal("entries"); a.nop()
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "install",
            overrides={"install": "harness_cd_install_handler",
                       "light": "harness_cd_init_light",
                       "entries": "harness_cd_clear_entries"},
            roots=["sA", "sB"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        got = lambda base: [word(base + 4 * i) for i in range(4)]  # noqa: E731
        # install: A cleared (DATA+0x150, 8), B registered (3, 0x1234), answer 0x5678
        # light afterwards overwrote both records: A pass-through (21, 22), B (2, 0x1234)
        self.assertEqual((word(0x100), word(0x104), word(0x158)), (0x5678, 0x77, 0))
        self.assertEqual(got(0x80), [21, 22, 0xD1, 2])
        self.assertEqual(got(0x90), [2, 0x1234, 0xD2, 2])
        self.assertEqual([word(0x160 + 4 * i) for i in range(4)], [0, 0, 0, 0])
        self.assertEqual([word(o) for o in (0x180, 0x1A0, 0x1C0, 0x1E0)], [9, 0, 0, 9])

    def test_native_tail_abs_and_install_set(self):
        """The loaded tail call, the signed-angle wrapper and the
        set-style install. The tail call hands the callee the
        caller's own return address with v0 preloaded; the
        wrapper folds a0 to its 12-bit magnitude and negates the
        answer for a negative angle."""
        a = Asm(BASE)
        a.label("vrec")                                     # records v0 and ra
        a.li(T9, DATA); a.sw(V0, 0x70, T9); a.sw(RA, 0x74, T9)
        a.li(V0, 0x99); a.jr(RA); a.nop()
        self._record_stub(a, "sA", 0x80, 0x5C)
        self._record_stub(a, "sB", 0x90, 0x60)
        a.label("tail"); a.jr(RA); a.nop()                  # natives (tests/harness.c)
        a.label("abs12"); a.jr(RA); a.nop()
        a.label("installset"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        a.li(T1, a.labels["vrec"]); a.sw(T1, 0x50, S0)
        a.li(T1, 0xBEEF); a.sw(T1, 0x78, S0)
        a.jal("tail"); a.nop(); a.label("aftertail")
        a.sw(V0, out, S0); out += 4
        a.li(T1, a.labels["sA"]); a.sw(T1, 0x50, S0)
        a.li(T1, 7); a.sw(T1, 0x5C, S0)                     # the angle stub's answer
        for angle in (0x1234, -0x1234, 5):
            a.li(A0, angle); a.jal("abs12"); a.nop()
            a.sw(V0, out, S0); out += 4
            a.lw(T1, 0x80, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(T1, a.labels["sB"]); a.sw(T1, 0x54, S0)
        a.li(T1, DATA + 0x154); a.sw(T1, 0x150, S0)
        a.li(T1, 3); a.sw(T1, 0x154, S0)
        a.li(T1, 9); a.sw(T1, 0x15C, S0)
        a.jal("installset"); a.nop(); a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "tailabs",
            overrides={"tail": "harness_etc_tail_call_loaded",
                       "abs12": "harness_etc_call_abs12",
                       "installset": "harness_cd_install_set"},
            roots=["vrec", "sA", "sB"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        got = lambda base: [word(base + 4 * i) for i in range(4)]  # noqa: E731
        # the tail callee saw the preloaded v0 and main's own return address
        self.assertEqual((word(0x70), word(0x74), word(0x100)), (0xBEEF, a.labels["aftertail"], 0x99))
        rows = [(word(0x104 + 8 * i), word(0x108 + 8 * i)) for i in range(3)]
        self.assertEqual(rows, [(7, 0x234), (0xFFFFFFF9, 0x234), (7, 5)])
        # install: A cleared (DATA+0x160, 8) last, B registered (0, 0x4321)
        self.assertEqual(got(0x80), [DATA + 0x160, 8, 0xF1, 4])
        self.assertEqual(got(0x90), [0, 0x4321, 0xF2, 1])
        self.assertEqual((word(0x11C), word(0x154), word(0x15C)), (0x8765, 0x100, 0))

    def test_native_range_flags_wait_flush(self):
        """The ranged adjust, the flag pair, the wait-then-call
        and the pending-word flush. The adjust answers 0 outside
        [base, base+span] and never calls; inside it keeps the
        callee's answer in the halfword and shifts it back up.
        The flush consumes a non-negative word once."""
        a = Asm(BASE)
        self._record_stub(a, "sA", 0x80, 0x5C)
        self._record_stub(a, "sB", 0x90, 0x60)
        a.label("range"); a.jr(RA); a.nop()                # natives (tests/harness.c)
        a.label("flags"); a.jr(RA); a.nop()
        a.label("waitcall"); a.jr(RA); a.nop()
        a.label("flush"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        a.li(T1, a.labels["sA"]); a.sw(T1, 0x50, S0)
        a.li(T1, a.labels["sB"]); a.sw(T1, 0x54, S0)
        a.li(T1, 0x1F); a.sw(T1, 0x5C, S0)                  # the adjust stub's answer
        a.li(T1, 3); a.sw(T1, 0x134, S0)                    # the shift word
        a.li(T1, 0x77); a.sw(T1, 0x130, S0)                 # the halfword cell, preset
        for value in (0x1000, 0x1010, 0x7FFF8, 0x7FFF9):
            a.li(A0, value); a.jal("range"); a.nop()
            a.sw(V0, out, S0); out += 4
        a.li(T1, DATA + 0x150); a.sw(T1, 0x140, S0)         # the flag block
        for b4, b0 in ((0, 1), (1, 1), (3, 2)):
            a.li(T1, b0); a.sw(T1, 0x150, S0)
            a.li(T1, b4); a.sw(T1, 0x154, S0)
            a.jal("flags"); a.nop(); a.sw(V0, out, S0); out += 4
        a.jal("waitcall"); a.nop()                          # the wait word is already 0
        a.li(T1, 5); a.sw(T1, 0x164, S0)
        a.jal("flush"); a.nop()
        a.jal("flush"); a.nop()                             # now -1: no second call
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "rangeflg",
            overrides={"range": "harness_etc_adjust_range",
                       "flags": "harness_etc_flag_pair",
                       "waitcall": "harness_etc_wait_call2",
                       "flush": "harness_etc_flush_word"},
            roots=["sA", "sB"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        got = lambda base: [word(base + 4 * i) for i in range(4)]  # noqa: E731
        # range: below -> 0, at base and at span edge -> 0x1F << 3, past -> 0
        self.assertEqual([word(0x100 + 4 * i) for i in range(4)], [0, 0xF8, 0xF8, 0])
        self.assertEqual(int.from_bytes(ram[0x130:0x132], "little"), 0x1F)
        # flags: both bits needed
        self.assertEqual([word(0x110 + 4 * i) for i in range(3)], [0, 1, 0])
        # A was the adjust twice, the wait's first (7, 0), the flush once (5);
        # its last record is the flush's, count 4. B ran once as the second.
        self.assertEqual(got(0x80), [5, 0, 0xE3, 4])
        self.assertEqual(got(0x90), [7, 0, 0xE2, 1])
        self.assertEqual(word(0x164), 0xFFFFFFFF)

    def test_native_clamp_delay_chain_format(self):
        """The clamped call, the halfword-clear delay, the reset
        chain and the code formatter. The clamp caps a1 unsigned
        and clears its word only when the flag reads zero; the
        formatter copies its template and writes two nibble
        digits into it."""
        a = Asm(BASE)
        self._record_stub(a, "sA", 0x80, 0x5C)
        self._record_stub(a, "sB", 0x90, 0x60)
        self._record_stub(a, "sC", 0xA0, 0x64)
        a.label("clamp"); a.jr(RA); a.nop()                # natives (tests/harness.c)
        a.label("halfdelay"); a.jr(RA); a.nop()
        a.label("chain"); a.jr(RA); a.nop()
        a.label("fmt"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        for i, name in enumerate(("sA", "sB", "sC")):
            a.li(T1, a.labels[name]); a.sw(T1, 0x50 + 4 * i, S0)
        a.li(T1, 7); a.sw(T1, 0x174, S0)                    # flag 0 (unset): clear word preset
        a.li(A0, 11); a.li(A1, 0x100); a.jal("clamp"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.li(T1, 1); a.sw(T1, 0x170, S0)                    # flag set: word stays
        a.li(T1, 7); a.sw(T1, 0x174, S0)
        a.li(A0, 11); a.li(A1, 0x80000); a.jal("clamp"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.li(T1, DATA + 0x180); a.sw(T1, 0x178, S0)
        a.li(T1, 9); a.sh(T1, 0x18A, S0)
        a.jal("halfdelay"); a.nop()
        for i in range(4):
            a.li(T1, 4); a.sw(T1, 0x190 + 4 * i, S0)
        a.jal("chain"); a.nop()
        a.li(T1, DATA + 0x1C0)
        for i, ch in enumerate(b"AB??EF"):
            a.li(T1, ch); a.sb(T1, 0x1C0 + i, S0)
        a.li(A0, 0x2A); a.li(A1, DATA + 0x1D0); a.jal("fmt"); a.nop()
        a.li(A0, 0x25); a.li(A1, DATA + 0x1D8); a.jal("fmt"); a.nop()
        a.li(A0, -1); a.li(A1, DATA + 0x1E0); a.jal("fmt"); a.nop()
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "clampfmt",
            overrides={"clamp": "harness_etc_clamp_call",
                       "halfdelay": "harness_etc_clear_half_delay",
                       "chain": "harness_etc_reset_chain",
                       "fmt": "harness_etc_format_code"},
            roots=["sA", "sB", "sC"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        got = lambda base: [word(base + 4 * i) for i in range(4)]  # noqa: E731
        # clamp: unclamped then clamped answers; the clear ran first time only
        self.assertEqual((word(0x100), word(0x104), word(0x174)), (0x100, 0x7EFF0, 7))
        # A: clamp twice then the chain's first; B and C once each in the chain
        self.assertEqual(got(0x80), [11, 0x7EFF0, 0xE1, 3])
        self.assertEqual(got(0x90), [11, 0x7EFF0, 0xE2, 1])
        self.assertEqual(got(0xA0), [7, DATA + 0x130, 0xE3, 1])
        self.assertEqual(int.from_bytes(ram[0x18A:0x18C], "little"), 0)
        self.assertEqual([word(0x190 + 4 * i) for i in range(5)], [0, 0, 0, 4, 0xFFFFFFFF])
        self.assertEqual((ram[0x1D0:0x1D6], ram[0x1D8:0x1DE], ram[0x1E0:0x1E6]),
                         (b"AB2:EF", b"AB25EF", b"AB0/EF"))

    def test_native_map_triple_readat(self):
        """The code mapper, the triple call and the composed
        sector read. The triple's stub appends each call's
        (a0, a1, a2); the read's four stubs check the position
        buffer is shared between the conversion and the send."""
        a = Asm(BASE)
        a.label("app")                                      # appends (a0, a1, a2) at the cursor
        a.li(T9, DATA); a.lw(T2, 0xB8, T9); a.nop()
        a.addu(T3, T9, T2)
        a.sw(A0, 0, T3); a.sw(A1, 4, T3); a.sw(A2, 8, T3)
        a.addiu(T2, T2, 12); a.sw(T2, 0xB8, T9)
        a.li(V0, 0); a.jr(RA); a.nop()
        self._record_stub(a, "sA", 0x80, 0x5C)
        self._record_stub(a, "sB", 0x90, 0x60)
        self._record_stub(a, "sC", 0xA0, 0x64)
        self._record_stub(a, "sD", 0x140, 0x68)
        a.label("map"); a.jr(RA); a.nop()                   # natives (tests/harness.c)
        a.label("triple"); a.jr(RA); a.nop()
        a.label("readat"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        for value in (0, 1, 2, 3, 4, 5, -7, 0x1234):
            a.li(A0, value); a.jal("map"); a.nop()
            a.sw(V0, out, S0); out += 4
        a.li(T1, a.labels["app"]); a.sw(T1, 0x50, S0)
        a.li(T1, 0xC0); a.sw(T1, 0xB8, S0)                  # the append cursor
        a.li(T1, 0x15); a.sh(T1, 0x130, S0)
        a.li(T1, 2); a.sw(T1, 0x134, S0)
        a.li(A0, 0xAA); a.li(A1, 0xBB); a.jal("triple"); a.nop()
        a.sw(V0, out, S0); out += 4
        for i, name in enumerate(("sA", "sB", "sC", "sD")):
            a.li(T1, a.labels[name]); a.sw(T1, 0x40 + 4 * i, S0)
        a.li(A0, 9); a.li(A1, 12345); a.li(A2, DATA + 0x180)
        a.jal("readat"); a.nop(); a.sw(V0, out, S0); out += 4
        a.li(T1, 2); a.sw(T1, 0x68, S0)                     # the wait answers 2 now
        a.li(A0, 9); a.li(A1, 12345); a.li(A2, DATA + 0x180)
        a.jal("readat"); a.nop(); a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "maptrip",
            overrides={"map": "harness_etc_map_code",
                       "triple": "harness_etc_triple_call",
                       "readat": "harness_cd_read_at"},
            roots=["app", "sA", "sB", "sC", "sD"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        got = lambda base: [word(base + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual([word(0x100 + 4 * i) for i in range(8)],
                         [0, 2, 1, 0x8003, 3, 0x8005, 0xFFFFFFF9, 0x9234])
        calls = [[word(0xC0 + 12 * i + 4 * j) for j in range(3)] for i in range(3)]
        self.assertEqual(calls, [[2, 0x54, 0], [0, 0x54, 0], [3, 0xAA, 0xBB]])
        self.assertEqual(word(0x120), 0xBB)                 # the triple answers a1
        # read_at: position in, shared buffer, start (9, dest, 0x80), wait
        self.assertEqual(got(0x80)[:1] + got(0x80)[3:], [12345, 2])
        self.assertEqual(got(0x90)[0], 2)
        self.assertEqual(word(0x84), word(0x94))            # the same stack buffer
        self.assertEqual(got(0xA0), [9, DATA + 0x180, 0xF3, 2])
        self.assertEqual((word(0x124), word(0x128)), (1, 0))

    def test_native_claim_fields_dispatch(self):
        """The state claim, the gated field copy and the
        eight-slot dispatch. The claim marks a free block and
        reports a busy one; the copy gates each halfword on its
        flag bit (or a zero flag word); the dispatch bumps its
        counter and runs the nonzero slots."""
        a = Asm(BASE)
        self._record_stub(a, "sA", 0x80, 0x5C)
        self._record_stub(a, "sB", 0x90, 0x60)
        a.label("claim"); a.jr(RA); a.nop()                # natives (tests/harness.c)
        a.label("fields"); a.jr(RA); a.nop()
        a.label("disp"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        a.li(T1, a.labels["sB"]); a.sw(T1, 0x40, S0)        # busy reporter
        a.li(T1, a.labels["sA"]); a.sw(T1, 0x50, S0)        # claim callee
        a.li(A0, 0x77); a.jal("claim"); a.nop()              # block free (0)
        a.sw(V0, out, S0); out += 4
        a.li(T1, 5); a.sw(T1, 0x170, S0)
        a.li(A0, 0x88); a.jal("claim"); a.nop()              # block busy
        a.sw(V0, out, S0); out += 4
        a.li(T1, DATA + 0x10); a.sw(T1, 0x140, S0)          # the field table base
        a.li(T1, 0x1111); a.sh(T1, 0x158, S0)
        a.li(T1, 0x2222); a.sh(T1, 0x15A, S0)
        for flags in (0, 2, 4, 1):
            a.li(T1, 0xEE); a.sh(T1, 0x160, S0); a.sh(T1, 0x162, S0)
            a.li(T1, 0xEE); a.sh(T1, 0x194, S0); a.sh(T1, 0x196, S0)
            a.li(T1, flags); a.sw(T1, 0x150, S0)
            a.li(A0, DATA + 0x150); a.jal("fields"); a.nop()
            a.lhu(T1, 0x160, S0); a.nop(); a.sw(T1, out, S0); out += 4
            a.lhu(T1, 0x162, S0); a.nop(); a.sw(T1, out, S0); out += 4
            a.lhu(T1, 0x194, S0); a.nop(); a.sw(T1, out, S0); out += 4
            a.lhu(T1, 0x196, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(T1, 9); a.sw(T1, 0x148, S0)
        for i, name in enumerate((None, "sA", None, "sB", None, None, None, "sA")):
            if name:
                a.li(T1, a.labels[name]); a.sw(T1, 0x1A0 + 4 * i, S0)
        a.jal("disp"); a.nop()
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "claimfld",
            overrides={"claim": "harness_etc_claim_state",
                       "fields": "harness_etc_copy_fields",
                       "disp": "harness_cd_dispatch8"},
            roots=["sA", "sB"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        got = lambda base: [word(base + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual((word(0x100), word(0x104)), (1, 0))          # claimed, then busy
        self.assertEqual([word(0x170 + 4 * i) for i in range(4)], [5, 0, 0, 0x77])
        rows = [[word(0x108 + 16 * i + 4 * j) for j in range(4)] for i in range(4)]
        self.assertEqual(rows, [
            [0x1111, 0x2222, 0x1111, 0x2222],               # flags 0: both
            [0x1111, 0xEE, 0x1111, 0xEE],                   # bit 1: first
            [0xEE, 0x2222, 0xEE, 0x2222],                   # bit 2: second
            [0xEE, 0xEE, 0xEE, 0xEE],                       # flags 1: neither
        ])
        # A: claim once + dispatch twice; B: busy report + dispatch once
        self.assertEqual((got(0x80)[3], got(0x90)[3], word(0x148)), (3, 2, 10))
        self.assertEqual(got(0x90)[:2], [DATA + 0x150, 0x88])   # B's dispatch call, args as left

    def test_native_move_and_volume(self):
        """The byte move and the raw volume write. The move goes
        forward below the source (answering its end pointer) and
        backward at or above it (answering the destination); a
        zero count copies nothing. The volume write's port words
        point at plain bytes here, so each port keeps its last
        write."""
        a = Asm(BASE)
        a.label("move"); a.jr(RA); a.nop()                  # natives (tests/harness.c)
        a.label("vol"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        for i, ch in enumerate(b"ABCDEFGH"):
            a.li(T1, ch); a.sb(T1, 0x180 + i, S0)
        # forward overlap: copy 6 from +0x182 down to +0x180
        a.li(A0, DATA + 0x180); a.li(A1, DATA + 0x182); a.li(A2, 6)
        a.jal("move"); a.nop(); a.sw(V0, out, S0); out += 4
        # backward overlap: copy 4 from +0x180 up to +0x182
        a.li(A0, DATA + 0x182); a.li(A1, DATA + 0x180); a.li(A2, 4)
        a.jal("move"); a.nop(); a.sw(V0, out, S0); out += 4
        # zero count
        a.li(A0, DATA + 0x190); a.li(A1, DATA + 0x180); a.li(A2, 0)
        a.jal("move"); a.nop(); a.sw(V0, out, S0); out += 4
        for i in range(4):
            a.li(T1, DATA + 0x150 + i); a.sw(T1, 0x140 + 4 * i, S0)
        for i, v in enumerate((10, 20, 30, 40)):
            a.li(T1, v); a.sb(T1, 0x158 + i, S0)
        a.li(A0, DATA + 0x158); a.jal("vol"); a.nop(); a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "movevol",
            overrides={"move": "harness_etc_move_bytes", "vol": "harness_cd_volume_write"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        # after the forward then backward copies: CDCDEFGH
        self.assertEqual(ram[0x180:0x188], b"CDCDEFGH")
        self.assertEqual([word(0x100 + 4 * i) for i in range(3)],
                         [DATA + 0x186, DATA + 0x182, DATA + 0x190])
        # ports keep their last writes: index 3, byte2, byte3, apply
        self.assertEqual((ram[0x150], ram[0x151], ram[0x152], ram[0x153], word(0x10C)),
                         (3, 30, 40, 0x20, 0))

    def test_native_block_cluster(self):
        """The guarded block's init, open and start. The init
        refuses a raised guard, else does its pointer writes and
        tails into the start stub with its frame left in place
        (main pops it back); the open raises the guard and
        copies two fields out; the start runs on a caller frame
        main fakes, and tears it down itself."""
        a = Asm(BASE)
        self._record_stub(a, "sA", 0x80, 0x5C)
        self._record_stub(a, "sB", 0x90, 0x60)
        self._record_stub(a, "sC", 0xA0, 0x64)
        self._record_stub(a, "sD", 0xB0, 0x68)
        a.label("binit"); a.jr(RA); a.nop()                 # natives (tests/harness.c)
        a.label("bopen"); a.jr(RA); a.nop()
        a.label("bstart"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        a.li(T1, DATA + 0x150); a.sw(T1, 0x40, S0)          # ptr cells A/B/C
        a.li(T1, DATA + 0x152); a.sw(T1, 0x44, S0)
        a.li(T1, DATA + 0x154); a.sw(T1, 0x48, S0)
        a.li(T1, DATA + 0x1C0); a.sw(T1, 0x4C, S0)          # the dispatch table
        a.li(T1, a.labels["sA"]); a.sw(T1, 0x50, S0)        # clear / install A
        a.li(T1, a.labels["sB"]); a.sw(T1, 0x54, S0)        # ser / stub
        a.li(T1, a.labels["sC"]); a.sw(T1, 0x58, S0)        # next / install B
        a.li(T1, a.labels["sB"]); a.sw(T1, 0x6C, S0)        # sync
        a.li(T1, a.labels["sD"]); a.sw(T1, 0x70, S0)        # first
        a.li(T1, 0x1111); a.sw(T1, 0x5C, S0)                # A's answer
        a.li(T1, 0x2222); a.sw(T1, 0x64, S0)                # C's answer
        a.li(T1, 1); a.sh(T1, 0x160, S0)                    # guard raised
        a.jal("binit"); a.nop(); a.sw(V0, out, S0); out += 4
        a.li(T1, 0xEE); a.sh(T1, 0x150, S0)
        a.li(T1, 0x77); a.sh(T1, 0x152, S0)
        a.sh(ZERO, 0x160, S0)
        a.jal("binit"); a.nop(); a.addiu(SP, SP, 24)        # init left its frame...
        a.li(S0, DATA)                                      # ...and its block in s0
        a.li(T1, 0x1234); a.sh(T1, 0x192, S0)
        a.li(T1, 0x0BADF00D); a.sw(T1, 0x194, S0)
        a.jal("bopen"); a.nop(); a.sw(V0, out, S0); out += 4
        a.jal("bopen"); a.nop(); a.sw(V0, out, S0); out += 4          # guard now up
        a.addiu(SP, SP, -24)
        a.li(T1, 0xAAAA); a.sw(T1, 20, SP)
        a.li(T1, 0xBBBB); a.sw(T1, 16, SP)
        a.li(V0, 5); a.jal("bstart"); a.nop()
        a.li(T9, DATA)
        a.sw(RA, out, T9); a.sw(S0, out + 4, T9); a.sw(V0, out + 8, T9); out += 12
        a.li(S0, DATA)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "blockcl",
            overrides={"binit": "harness_etc_block_init",
                       "bopen": "harness_etc_block_open",
                       "bstart": "harness_etc_block_start"},
            roots=["sA", "sB", "sC", "sD"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        got = lambda base: [word(base + 4 * i) for i in range(4)]  # noqa: E731
        half = lambda o: int.from_bytes(ram[o:o + 2], "little")  # noqa: E731
        self.assertEqual((word(0x100), word(0x104), word(0x108)), (0, DATA + 0x160, 0))
        # open copied the fields out; the guard is up
        self.assertEqual((half(0x160), half(0x152), word(0x154)), (1, 0x1234, 0x0BADF00D))
        # init's pointer writes landed before open overwrote the B/C cells
        self.assertEqual(half(0x150), 0)
        # start tore down the fake frame, answered the guard block,
        # stored its self pointer and kept both install answers
        self.assertEqual((word(0x10C), word(0x110), word(0x114)), (0xAAAA, 0xBBBB, DATA + 0x160))
        self.assertEqual((word(0x19C), word(0x1D4), word(0x1C4)), (DATA + 0x19C + 0xFDC, 0x1111, 0x2222))
        # A: clear once + install A once; D: first once
        self.assertEqual((got(0x80)[3], got(0xB0)[3]), (2, 1))

    def test_native_once_and_setup(self):
        """The one-shot init and the block set-up. The init runs
        once behind its guard word and answers the guard's value
        after; the open callee's answer is kept and handed on.
        The set-up plants two addresses and registers the block
        twice."""
        a = Asm(BASE)
        self._record_stub(a, "sA", 0x80, 0x78)
        self._record_stub(a, "sB", 0x90, 0x7C)
        self._record_stub(a, "sC", 0xA0, 0x64)
        self._record_stub(a, "sD", 0xB0, 0x68)
        a.label("once"); a.jr(RA); a.nop()                  # natives (tests/harness.c)
        a.label("setup"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        a.li(T1, a.labels["sA"]); a.sw(T1, 0x50, S0)        # reg
        a.li(T1, a.labels["sB"]); a.sw(T1, 0x54, S0)        # enter / exit
        a.li(T1, a.labels["sC"]); a.sw(T1, 0x58, S0)        # open / reg2
        a.li(T1, a.labels["sD"]); a.sw(T1, 0x60, S0)        # use
        a.li(T1, 0x4242); a.sw(T1, 0x64, S0)                # the open's answer
        a.jal("once"); a.nop(); a.sw(V0, out, S0); out += 4
        a.jal("once"); a.nop(); a.sw(V0, out, S0); out += 4          # guarded now
        a.jal("setup"); a.nop(); a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "onceblk",
            overrides={"once": "harness_etc_once_init", "setup": "harness_etc_block_setup"},
            roots=["sA", "sB", "sC", "sD"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        got = lambda base: [word(base + 4 * i) for i in range(4)]  # noqa: E731
        # once: first answers the exit stub's 0, second the guard's 1
        self.assertEqual((word(0x100), word(0x104), word(0x108)), (0, 1, 1))
        self.assertEqual((word(0x170), word(0x174)), (1, 0x4242))
        # A: reg once (0x80100130) + setup reg (1, block); D: use once with the kept answer
        self.assertEqual(got(0x80), [1, DATA + 0x180, 0xE7, 2])
        self.assertEqual(got(0xB0), [0x4242, 0x20, 0xE4, 1])
        # the planted block
        self.assertEqual([word(0x180 + 4 * i) for i in range(4)], [0, 0xAAAA, 0xBBBB, 0])

    def test_native_mode_and_poll(self):
        """The mode-selected call and the polling dispatch. The
        mode call runs its triple at mode zero and its
        alternate otherwise, answering a1 either way. The poll
        returns a nonzero first answer at once, answers 1 when
        the second poll reads zero, and otherwise moves the
        state pair out and dispatches the callback."""
        a = Asm(BASE)
        a.label("app")                                      # appends (a0, a1, a2) at the cursor
        a.li(T9, DATA); a.lw(T2, 0xB8, T9); a.nop()
        a.addu(T3, T9, T2)
        a.sw(A0, 0, T3); a.sw(A1, 4, T3); a.sw(A2, 8, T3)
        a.addiu(T2, T2, 12); a.sw(T2, 0xB8, T9)
        a.li(V0, 0); a.jr(RA); a.nop()
        a.label("flip")                                     # middle: counts, arms the poll
        a.li(T9, DATA); a.lw(T2, 0x9C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x9C, T9)
        a.li(T1, 5); a.sw(T1, 0x7C, T9)
        a.li(V0, 0); a.jr(RA); a.nop()
        self._record_stub(a, "sP", 0x80, 0x7C)             # the poll
        self._record_stub(a, "sM", 0x90, 0x60)             # the mode alternate
        self._record_stub(a, "sC", 0xA0, 0x64)             # the callback
        a.label("mode"); a.jr(RA); a.nop()                  # natives (tests/harness.c)
        a.label("poll"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        a.li(T1, a.labels["app"]); a.sw(T1, 0x50, S0)       # mode's main callee
        a.li(T1, a.labels["sM"]); a.sw(T1, 0x54, S0)        # mode's alternate / poll's middle
        a.li(T1, 0xC0); a.sw(T1, 0xB8, S0)                  # the append cursor
        a.li(T1, 0x15); a.sh(T1, 0x130, S0)
        a.li(T1, 2); a.sw(T1, 0x134, S0)
        a.li(A0, 0xAA); a.li(A1, 0xBB); a.jal("mode"); a.nop()      # mode word 0: triple
        a.sw(V0, out, S0); out += 4
        a.li(T1, 1); a.sw(T1, 0x170, S0)
        a.li(A0, 0xAA); a.li(A1, 0xBB); a.jal("mode"); a.nop()      # mode set: alternate
        a.sw(V0, out, S0); out += 4
        a.li(T1, a.labels["sP"]); a.sw(T1, 0x50, S0)        # the poll callee now
        a.li(T1, 9); a.sw(T1, 0x7C, S0)                     # poll answers 9 at once
        a.jal("poll"); a.nop(); a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x7C, S0)                                # poll answers 0 twice
        a.jal("poll"); a.nop(); a.sw(V0, out, S0); out += 4
        # third: first poll 0, the middle stub arms 5, second poll dispatches
        a.li(T1, a.labels["flip"]); a.sw(T1, 0x54, S0)
        a.li(T1, 0x111); a.sw(T1, 0x160, S0)
        a.li(T1, 0x222); a.sw(T1, 0x164, S0)
        a.li(T1, a.labels["sC"]); a.sw(T1, 0x1A0, S0)       # state+0x40 callback
        a.jal("poll"); a.nop(); a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "modepoll",
            overrides={"mode": "harness_etc_mode_call", "poll": "harness_etc_poll_state"},
            roots=["app", "flip", "sP", "sM", "sC"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        got = lambda base: [word(base + 4 * i) for i in range(4)]  # noqa: E731
        # both mode paths answer the original a1
        self.assertEqual((word(0x100), word(0x104)), (0xBB, 0xBB))
        calls = [[word(0xC0 + 12 * i + 4 * j) for j in range(3)] for i in range(3)]
        self.assertEqual(calls, [[2, 0x54, 0], [1, 0x54, 0], [3, 0xAA, 0xBB]])
        # poll answers: first nonzero as-is, then 1, then the callback's 0x222-kept...
        self.assertEqual((word(0x108), word(0x10C)), (9, 1))
        # the third poll moved the pair out, cleared the state, dispatched
        self.assertEqual((word(0x160), word(0x164), word(0x168)), (0, 0, 1))
        self.assertEqual((word(0x1B0), word(0x1B4)), (0x111, 0x222))
        self.assertEqual(got(0xA0), [0x111, 0x222, 0xE4, 1])

    def test_native_sine_and_ranges(self):
        """The quadrant sine and the range search. The sine
        mirrors its quarter table past 1024 and negates past
        2048; the search answers 1 at or inside an entry's span,
        skips bit-31 entries and stops at a bit-30 one."""
        a = Asm(BASE)
        a.label("sine"); a.jr(RA); a.nop()                  # natives (tests/harness.c)
        a.label("search"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        table = 0x80180000                                  # outside the read-back window
        a.li(T9, table)
        for index, value in ((0, 1000), (100, 1100), (1024, 2024)):
            a.li(T1, value); a.sh(T1, 2 * index, T9)
        for angle in (0, 100, 1948, 2048, 2148, 3072, 3996):
            a.li(A0, angle); a.jal("sine"); a.nop()
            a.sw(V0, out, S0); out += 4
        a.li(T1, 1); a.sw(T1, 0x134, S0)                    # the search shift
        entries = [(0x80000005, 9), (100, 50), (300, 40), (0x40000000, 0)]
        for i, (head, length) in enumerate(entries):
            a.li(T1, head); a.sw(T1, 0x180 + 8 * i, S0)
            a.li(T1, length); a.sw(T1, 0x184 + 8 * i, S0)
        a.li(T1, DATA + 0x180); a.sw(T1, 0x170, S0)
        for value in (10, 60, 80, 200):
            a.li(A0, value); a.jal("search"); a.nop()
            a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x170, S0)
        a.li(A0, 10); a.jal("search"); a.nop(); a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "sinerng",
            overrides={"sine": "harness_gte_sine_quadrant", "search": "harness_etc_range_search"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x100 + 4 * i) for i in range(7)],
                         [1000, 1100, 1100, 1000, -1100 & 0xFFFFFFFF,
                          -2024 & 0xFFFFFFFF, -1100 & 0xFFFFFFFF])
        self.assertEqual([word(0x11C + 4 * i) for i in range(5)], [1, 1, 1, 0, 0])
        self.assertEqual(out, 0x130)

    def test_native_block_close_and_wait(self):
        """The guarded block close and the counter wait. With
        the guard clear the close answers 0 untouched; set, it
        saves the mid halfword and high word into the block,
        zeroes the halfword back through the low pointer, masks
        the high word and clears the guard. The wait answers 0
        at once when the counter already reads at the target;
        a zero lap budget times out into the report and stubs."""
        a = Asm(BASE)
        self._record_stub(a, "sA", 0x60, 0x170)
        self._record_stub(a, "sB", 0x70, 0x174)
        self._record_stub(a, "report", 0x80, 0x178)
        a.label("close"); a.jr(RA); a.nop()                 # natives (tests/harness.c)
        a.label("wait"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x13C
        a.li(T1, a.labels["sA"]); a.sw(T1, 0x50, S0)
        a.li(T1, a.labels["sB"]); a.sw(T1, 0x54, S0)
        a.li(T1, a.labels["report"]); a.sw(T1, 0x58, S0)
        a.li(T1, 0x57); a.sw(T1, 0x174, S0)                 # stub B's answer
        a.li(T1, DATA + 0x160); a.sw(T1, 0x128, S0)         # low pointer
        a.li(T1, DATA + 0x164); a.sw(T1, 0x12C, S0)         # mid pointer
        a.li(T1, DATA + 0x168); a.sw(T1, 0x130, S0)         # high pointer
        a.jal("close"); a.nop()                             # guard clear
        a.sw(V0, out, S0); out += 4
        a.li(T1, 1); a.sh(T1, 0x180, S0)                    # raise the guard
        a.li(T1, 0x9ABC); a.sh(T1, 0x160, S0)
        a.li(T1, 0x1234); a.sh(T1, 0x164, S0)
        a.li(T1, 0x89ABCDEF); a.sw(T1, 0x168, S0)
        a.jal("close"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.li(T1, 5); a.sw(T1, 0x134, S0)                    # the counter
        a.li(A0, 3); a.li(A1, 7); a.jal("wait"); a.nop()    # already past
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x134, S0)
        a.li(A0, 1); a.li(A1, 0); a.jal("wait"); a.nop()    # first-lap timeout
        a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "closewait",
            overrides={"close": "harness_etc_block_close", "wait": "harness_cd_wait_count"},
            roots=["sA", "sB", "report"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        half = lambda o: int.from_bytes(ram[o:o + 2], "little")  # noqa: E731
        self.assertEqual([word(0x13C + 4 * i) for i in range(4)],
                         [0, DATA + 0x180, 0, 0x57])
        self.assertEqual(half(0x180), 0)                    # guard cleared
        self.assertEqual(half(0x1B2), 0x1234)               # block+0x32
        self.assertEqual(word(0x1B4), 0x89ABCDEF)           # block+0x34
        self.assertEqual(half(0x164), 0)                    # mid halfword zeroed
        self.assertEqual(half(0x160), 0)                    # low halfword copy-back
        self.assertEqual(word(0x168), 0x01234567)           # high word masked
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60)[2:], [0xE4, 2])          # stub A: close + wait
        self.assertEqual(got(0x70), [3, 0, 0xE5, 2])        # stub B: last call wins
        self.assertEqual(got(0x80), [DATA + 0x16C, 0, 0xE3, 1])

    def test_native_cosine_and_swap(self):
        """The quadrant cosine and the indexed slot swap. The
        cosine reads the quarter table from the far end, with
        signs by quadrant, and takes the argument positive. The
        swap answers the old slot word; on a change it stores
        the new one and updates the control word's bit."""
        a = Asm(BASE)
        a.label("cosine"); a.jr(RA); a.nop()                # natives (tests/harness.c)
        a.label("swap"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x100
        table = 0x80180000
        a.li(T9, table)
        for index, value in ((0, 1000), (100, 1100), (1024, 2024)):
            a.li(T1, value); a.sh(T1, 2 * index, T9)
        for angle in (0, 924, 1024, 1124, 2048, 2972, 3172, -924):
            a.li(A0, angle); a.jal("cosine"); a.nop()
            a.sw(V0, out, S0); out += 4
        a.li(T1, DATA + 0x140); a.sw(T1, 0x170, S0)         # the control pointer
        a.li(T1, 0xFF123456); a.sw(T1, 0x140, S0)           # the control word
        a.li(T1, 0xAAAA); a.sw(T1, 0x18C, S0)               # slot 3
        for index, value in ((3, 0xAAAA), (3, 0xBBBB), (3, 0)):
            a.li(A0, index); a.li(A1, value); a.jal("swap"); a.nop()
            a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "cosineswap",
            overrides={"cosine": "harness_gte_cosine_quadrant", "swap": "harness_cd_indexed_swap"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x100 + 4 * i) for i in range(8)],
                         [2024, 1100, 1000, -1100 & 0xFFFFFFFF, -2024 & 0xFFFFFFFF,
                          -1100 & 0xFFFFFFFF, 1100, 1100])
        self.assertEqual([word(0x120 + 4 * i) for i in range(3)], [0xAAAA, 0xAAAA, 0xBBBB])
        self.assertEqual(word(0x18C), 0)                    # slot cleared last
        self.assertEqual(word(0x140), 0x00923456)           # masked, bit 23, bit 19 off

    def test_native_normalize_regs_and_patch(self):
        """The register normalize entry and the verify-and-patch
        body. The normalize takes (3, 4, 0) in t0-t2 against
        the constant-4096 table, as the long form's case does.
        The patch body finds its destination through the BIOS
        stub's answer; a mismatch at word 2 leaves it alone, a
        full match installs the patch set; the tail stubs run
        either way."""
        a = Asm(BASE)
        self._record_stub(a, "sA", 0x60, 0x170)
        self._record_stub(a, "sB", 0x70, 0x174)
        self._record_stub(a, "bios", 0x80, 0x178)
        self._record_stub(a, "sC", 0x90, 0x17C)
        a.label("regs"); a.jr(RA); a.nop()                  # natives (tests/harness.c)
        a.label("patch"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T9, DATA + 0x400); a.addiu(T3, ZERO, 0)        # rsqrt table: all 4096
        a.label("fillregs")
        a.li(T1, 4096); a.sh(T1, 0, T9); a.addiu(T9, T9, 2); a.addiu(T3, T3, 1)
        a.addiu(T1, T3, -128); a.bne(T1, ZERO, "fillregs"); a.nop()
        a.li(T0, 3); a.li(T1, 4); a.li(T2, 0); a.jal("regs"); a.nop()
        a.sw(T0, 0x1A0, S0); a.sw(T1, 0x1A4, S0); a.sw(T2, 0x1A8, S0); a.sw(V0, 0x1AC, S0)
        a.li(T1, a.labels["sA"]); a.sw(T1, 0x50, S0)
        a.li(T1, a.labels["sB"]); a.sw(T1, 0x54, S0)
        a.li(T1, a.labels["bios"]); a.sw(T1, 0x58, S0)
        a.li(T1, a.labels["sC"]); a.sw(T1, 0x5C, S0)
        a.li(T1, DATA + 0x140); a.sw(T1, 0x178, S0)         # the BIOS answer
        a.li(T1, 0x5C); a.sw(T1, 0x17C, S0)                 # the last tail's answer
        a.li(T1, DATA + 0x180 - 0x28); a.sw(T1, 0x158, S0)  # answer+0x18
        for i, v in enumerate((11, 22, 33, 44, 55, 66)):
            a.li(T1, v); a.sw(T1, 0x100 + 4 * i, S0)        # the check set
        for i in range(6):
            a.li(T1, 0xA1 + i); a.sw(T1, 0x120 + 4 * i, S0)  # the patch set
        for i, v in enumerate((11, 22, 77, 44, 55, 66)):
            a.li(T1, v); a.sw(T1, 0x180 + 4 * i, S0)        # mismatch at word 2
        a.jal("patch"); a.nop(); a.sw(V0, 0x1B0, S0)
        a.li(T1, 33); a.sw(T1, 0x188, S0)                   # now a full match
        a.jal("patch"); a.nop(); a.sw(V0, 0x1B4, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "regspatch",
            overrides={"regs": "harness_gte_normalize_regs", "patch": "harness_etc_check_patch"},
            roots=["sA", "sB", "bios", "sC"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x1A0 + 4 * i) for i in range(4)], [3072, 4096, 0, 25])
        self.assertEqual([word(0x180 + 4 * i) for i in range(6)],
                         [0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6])
        self.assertEqual([word(0x1B0), word(0x1B4)], [0x5C, 0x5C])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60)[2:], [0xE1, 2])
        self.assertEqual(got(0x70)[2:], [0xE3, 2])
        self.assertEqual(got(0x80)[2:], [0xE2, 2])
        self.assertEqual(got(0x90)[2:], [0xE4, 2])

    def test_native_entry_search_and_confirm(self):
        """The 128-entry search and the state confirm. The
        search passes entry 0's key, confirms entry 1 through
        the match stub and answers 2; with the stub answering
        nonzero the zero key at entry 2 ends it at -1. The
        confirm answers 1 off either state word, passes a
        non-1 callee answer through for a0 other than 1, stores
        on an answer of 1, and retries once when the callee's
        first answer is 0 (its answer cell is its own count,
        planted at -1)."""
        a = Asm(BASE)
        self._record_stub(a, "match", 0x60, 0x170)
        self._record_stub(a, "callee", 0x74, 0x80)
        a.label("search"); a.jr(RA); a.nop()                # natives (tests/harness.c)
        a.label("confirm"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x1B0
        a.li(T1, a.labels["match"]); a.sw(T1, 0x50, S0)
        a.li(T1, a.labels["callee"]); a.sw(T1, 0x54, S0)
        a.li(T1, 0x111); a.sw(T1, 0x100, S0)                # entry keys 0, 1, 2
        a.li(T1, 0x222); a.sw(T1, 0x12C, S0)
        a.sw(ZERO, 0x158, S0)
        a.sw(ZERO, 0x170, S0)                               # match answers 0
        a.li(A0, 0x222); a.li(A1, 0x99); a.jal("search"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.li(T1, 1); a.sw(T1, 0x170, S0)                    # match answers 1
        a.li(A0, 0x222); a.li(A1, 0x99); a.jal("search"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.li(T1, 0x77); a.sw(T1, 0x148, S0)                 # word C
        a.li(T1, 1); a.sw(T1, 0x140, S0)                    # word A set
        a.li(A0, 3); a.jal("confirm"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x140, S0); a.li(T1, 1); a.sw(T1, 0x144, S0)   # word B set
        a.li(A0, 3); a.jal("confirm"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x144, S0)
        a.li(T1, 6); a.sw(T1, 0x80, S0)                     # callee answers 7
        a.li(A0, 3); a.jal("confirm"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x80, S0)                                # callee answers 1
        a.li(A0, 3); a.jal("confirm"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x144, S0)
        a.li(T1, -1); a.sw(T1, 0x80, S0)                    # 0, then 1
        a.li(A0, 1); a.jal("confirm"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "searchconfirm",
            overrides={"search": "harness_cd_entry_search", "confirm": "harness_etc_state_confirm"},
            roots=["match", "callee"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x1B0 + 4 * i) for i in range(7)],
                         [2, 0xFFFFFFFF, 1, 1, 7, 1, 1])
        self.assertEqual(word(0x144), 1)                    # word B stored last
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60), [0x99, DATA + 0x134, 0xE1, 2])
        self.assertEqual([got(0x74)[0]] + got(0x74)[2:], [0x77, 0xE3, 1])

    def test_native_port_cycle_and_drain(self):
        """The CD port cycle and the drain-and-finish body.
        The cycle's spin needs the controller to clear its own
        status bits, so the case here starts idle and checks
        the closing stores. The drain clears the status
        halfword's bits itself, then finishes through the
        fallback with no callback planted, and through the
        callback (after the gated delay) with one."""
        a = Asm(BASE)
        self._record_stub(a, "delay", 0x60, 0x170)
        self._record_stub(a, "fallback", 0x70, 0x174)
        self._record_stub(a, "cb", 0x84, 0x178)
        a.label("cycle"); a.jr(RA); a.nop()                 # natives (tests/harness.c)
        a.label("drain"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x1B0
        for i, off in enumerate((0x140, 0x141, 0x142, 0x148)):
            a.li(T1, DATA + off); a.sw(T1, 0x128 + 4 * i, S0)
        a.li(T1, 0xEE); a.sb(T1, 0x140, S0)
        a.li(T1, 0x08); a.sb(T1, 0x141, S0)                 # idle: low bits clear
        a.jal("cycle"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.li(T1, a.labels["delay"]); a.sw(T1, 0x50, S0)
        a.li(T1, a.labels["fallback"]); a.sw(T1, 0x58, S0)
        a.li(T1, 0x33); a.sw(T1, 0x174, S0)
        a.li(T1, 0x44); a.sw(T1, 0x178, S0)
        a.li(T1, DATA + 0x40); a.sw(T1, 0x104, S0)          # the base pointer
        a.li(T1, 0xFFFF); a.sh(T1, 0x1EA, S0)               # base+0x1aa
        a.li(T1, 1); a.sw(T1, 0x100, S0)                    # gate set: no delay
        a.sw(ZERO, 0x108, S0)                               # no callback
        a.jal("drain"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x100, S0)                               # gate clear: delay runs
        a.li(T1, a.labels["cb"]); a.sw(T1, 0x108, S0)
        a.jal("drain"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "portdrain",
            overrides={"cycle": "harness_cd_port_cycle", "drain": "harness_etc_drain_finish"},
            roots=["delay", "fallback", "cb"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        half = lambda o: int.from_bytes(ram[o:o + 2], "little")  # noqa: E731
        self.assertEqual([word(0x1B0 + 4 * i) for i in range(3)], [0x1325, 0x33, 0x44])
        self.assertEqual(word(0x140), 0)                    # ports idled
        self.assertEqual(word(0x148), 0x1325)
        self.assertEqual(word(0x150), 2)                    # state bytes 2, 0, 0
        self.assertEqual(half(0x1EA), 0xFFCF)               # bits 4-5 cleared
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60)[2:], [0xE1, 1])
        self.assertEqual(got(0x70), [0xF0000009, 0x20, 0xE3, 1])
        self.assertEqual([got(0x84)[0]] + got(0x84)[2:], [0xF0000000, 0xE2, 1])

    def test_native_table_clears(self):
        """The two kernel-table clears. Both take their base
        from the BIOS stub's answer word at +0x16c; the first
        plants base+0x884 and +0x894 and zeroes eleven words
        at +0x594, the second zeroes nine at +0x62c. The
        cleared runs sit outside the read-back window, so the
        program copies them back for the checks."""
        a = Asm(BASE)
        self._record_stub(a, "sA", 0x60, 0x170)
        self._record_stub(a, "bios", 0x74, 0x174)
        self._record_stub(a, "tail", 0x88, 0x178)
        self._record_stub(a, "tailb", 0x9C, 0x17C)
        a.label("plant"); a.jr(RA); a.nop()                 # natives (tests/harness.c)
        a.label("clear"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        base = 0x80180000
        a.li(T1, a.labels["sA"]); a.sw(T1, 0x50, S0)
        a.li(T1, a.labels["bios"]); a.sw(T1, 0x54, S0)
        a.li(T1, a.labels["tail"]); a.sw(T1, 0x58, S0)
        a.li(T1, a.labels["tailb"]); a.sw(T1, 0x5C, S0)
        a.li(T1, DATA + 0x40); a.sw(T1, 0x174, S0)          # the BIOS answer
        a.li(T1, base); a.sw(T1, 0x1AC, S0)                 # its word at +0x16c
        a.li(T1, 0xEEEEEEEE)
        for at, count, tag in ((base + 0x594, 11, "fill1"), (base + 0x62C, 9, "fill2")):
            a.li(T9, at); a.addiu(T3, ZERO, 0)
            a.label(tag)
            a.sw(T1, 0, T9); a.addiu(T9, T9, 4); a.addiu(T3, T3, 1)
            a.addiu(T2, T3, -count); a.bne(T2, ZERO, tag); a.nop()
        a.jal("plant"); a.nop()
        a.jal("clear"); a.nop()
        out = 0x1B0
        for at, count, tag in ((base + 0x594, 11, "back1"), (base + 0x62C, 9, "back2")):
            a.li(T9, at); a.addiu(T3, ZERO, 0)
            a.label(tag)
            a.lw(T1, 0, T9); a.nop(); a.sw(T1, out, S0); out += 4
            a.addiu(T9, T9, 4); a.addiu(T3, T3, 1)
            a.addiu(T2, T3, -count); a.bne(T2, ZERO, tag); a.nop()
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "tableclears",
            overrides={"plant": "harness_etc_plant_and_clear", "clear": "harness_etc_table_clear"},
            roots=["sA", "bios", "tail", "tailb"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x120), word(0x124)], [base + 0x884, base + 0x894])
        self.assertEqual([word(0x1B0 + 4 * i) for i in range(20)], [0] * 20)
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60)[2:], [0xE4, 2])
        self.assertEqual(got(0x74)[2:], [0xE5, 2])
        self.assertEqual(got(0x88)[2:], [0xE6, 2])
        self.assertEqual(got(0x9C)[2:], [0xE7, 1])

    def test_native_init_sequences(self):
        """The twin seven-call init sequences. Six sequence
        callees share one recording stub (six calls each run);
        each twin's final callee records the kept arguments;
        both mark the done word and answer 1."""
        a = Asm(BASE)
        self._record_stub(a, "seq", 0x60, 0x170)
        self._record_stub(a, "fina", 0x74, 0x174)
        self._record_stub(a, "finb", 0x88, 0x178)
        a.label("seqa"); a.jr(RA); a.nop()                  # natives (tests/harness.c)
        a.label("seqb"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for off in (0x40, 0x44, 0x48, 0x4C, 0x50, 0x54):
            a.li(T1, a.labels["seq"]); a.sw(T1, off, S0)
        a.li(T1, a.labels["fina"]); a.sw(T1, 0x58, S0)
        a.li(T1, a.labels["finb"]); a.sw(T1, 0x5C, S0)
        a.li(A0, 0xA0); a.li(A1, 0xB1); a.li(A2, 0xC2); a.li(A3, 0xD3)
        a.jal("seqa"); a.nop(); a.sw(V0, 0x104, S0)
        a.li(A0, 0x1A); a.li(A1, 0x2B); a.li(A2, 0x3C); a.li(A3, 0x4D)
        a.jal("seqb"); a.nop(); a.sw(V0, 0x108, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "initseq",
            overrides={"seqa": "harness_etc_init_seq_a", "seqb": "harness_etc_init_seq_b"},
            roots=["seq", "fina", "finb"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x104), word(0x108)], [1, 1])
        self.assertEqual(word(0x100), 1)                    # the done word
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60), [0, 0x2B, 0xE6, 12])    # last seq call: a0 zeroed
        self.assertEqual(got(0x74), [0xA0, 0xB1, 0xE7, 1])
        self.assertEqual(got(0x88), [0x1A, 0x2B, 0xE8, 1])

    def test_native_entry_mode_and_code_claim(self):
        """The entry mode builder and the code claim. The mode
        cases cover each flag branch and the out-of-range
        answer 0 (with a sentinel past the table). The claim
        refuses a busy state at -1, else sets the named mask
        bit and answers the map stub's word."""
        a = Asm(BASE)
        self._record_stub(a, "format", 0x60, 0x1D0)
        self._record_stub(a, "mida", 0x74, 0x1D4)
        self._record_stub(a, "midb", 0x88, 0x1D8)
        self._record_stub(a, "midc", 0x9C, 0x1DC)
        self._record_stub(a, "map", 0xB0, 0x1E0)
        self._record_stub(a, "busy", 0xC4, 0x1E4)
        a.label("mode"); a.jr(RA); a.nop()                  # natives (tests/harness.c)
        a.label("claim"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x190
        a.li(T1, DATA + 0x140); a.sw(T1, 0x100, S0)         # the mode table
        a.li(T1, 0x5EED5EED); a.sw(T1, 0x170, S0)           # past-the-table sentinel
        for index, value, flags in ((0, 0xBEEF, 0), (1, 0x1234, 0x11), (1, 0x55, 0x1010),
                                    (2, 0x77, 0), (2, 0x88, 0x1001), (3, 0x99, 0)):
            a.li(A0, index); a.li(A1, value); a.li(A2, flags); a.jal("mode"); a.nop()
            a.sw(V0, out, S0); out += 4
        for name, off in (("format", 0x40), ("mida", 0x44), ("midb", 0x48),
                          ("midc", 0x4C), ("map", 0x50), ("busy", 0x54)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)
        a.li(T1, 0x64); a.sw(T1, 0x1DC, S0)                 # mid C's answer
        a.li(T1, 0x77); a.sw(T1, 0x1E0, S0)                 # the map's answer
        a.li(T1, 5); a.sw(T1, 0x180, S0)                    # busy state
        a.li(A0, 0x42); a.jal("claim"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x180, S0)
        a.li(T1, 3); a.sw(T1, 0x18C, S0)                    # the mask shift
        a.li(T1, 0x100); a.sw(T1, 0x17C, S0)                # the mask word
        a.li(A0, 0x42); a.jal("claim"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "modeclaim",
            overrides={"mode": "harness_etc_entry_mode", "claim": "harness_etc_code_claim"},
            roots=["format", "mida", "midb", "midc", "map", "busy"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        half = lambda o: int.from_bytes(ram[o:o + 2], "little")  # noqa: E731
        self.assertEqual([word(0x190 + 4 * i) for i in range(6)], [1, 1, 1, 1, 1, 0])
        self.assertEqual([(half(0x144 + 16 * i), half(0x148 + 16 * i)) for i in range(3)],
                         [(0x148, 0xBEEF), (0x159, 0x55), (0x58, 0x88)])
        self.assertEqual(word(0x170), 0x5EED5EED)
        self.assertEqual([word(0x1A8), word(0x1AC)], [0xFFFFFFFF, 0x77])
        self.assertEqual(word(0x17C), 0x108)                # mask bit 3 set
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual([got(0x60)[0]] + got(0x60)[2:], [0x42, 0xE1, 1])
        self.assertEqual([got(0xB0)[0]] + got(0xB0)[2:], [0x64, 0xE5, 1])
        self.assertEqual([got(0xC4)[0]] + got(0xC4)[2:], [0xBEE5, 0xE6, 1])

    def test_native_marked_claims(self):
        """The twin marked claims. Each refusal reports its
        own text and answers 0; a clean claim plants the mark
        (5 for the first twin, 6 for the second), keeps the
        arguments in the state block and answers 1."""
        a = Asm(BASE)
        self._record_stub(a, "busy", 0x60, 0x170)
        self._record_stub(a, "claim", 0x74, 0x174)
        a.label("claima"); a.jr(RA); a.nop()                # natives (tests/harness.c)
        a.label("claimb"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x190
        a.li(T1, a.labels["busy"]); a.sw(T1, 0x40, S0)
        a.li(T1, a.labels["claim"]); a.sw(T1, 0x44, S0)
        a.li(T1, -1); a.sw(T1, 0x110, S0)                   # state+0x10 negative
        a.jal("claima"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(T1, 0x60, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.sw(ZERO, 0x110, S0); a.li(T1, 2); a.sw(T1, 0x100, S0)   # state busy
        a.jal("claima"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(T1, 0x60, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.sw(ZERO, 0x100, S0)
        a.li(A2, 0x40); a.jal("claima"); a.nop()            # a2 low bits
        a.sw(V0, out, S0); out += 4
        a.lw(T1, 0x60, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(A2, 0x80); a.li(A1, 0x01); a.jal("claima"); a.nop()   # a1 low bits
        a.sw(V0, out, S0); out += 4
        a.lw(T1, 0x60, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(A0, 0xAA); a.li(A1, 0x80); a.li(A2, 0x80); a.jal("claima"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x100, S0)
        a.li(A0, 0xBB); a.jal("claimb"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "markclaim",
            overrides={"claima": "harness_etc_marked_claim_a", "claimb": "harness_etc_marked_claim_b"},
            roots=["busy", "claim"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x190 + 4 * i) for i in range(10)],
                         [0, 0xA001, 0, 0xA002, 0, 0xA003, 0, 0xA004, 1, 1])
        self.assertEqual([word(0x100 + 4 * i) for i in range(3)], [6, 0, 0])
        self.assertEqual([word(0x114), word(0x118), word(0x11C)], [0x80, 0x80, 0xBB])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60), [0xA004, 0x01, 0xE1, 4])
        self.assertEqual(got(0x74), [0xB006, 0x80, 0xE2, 2])

    def test_native_mode_bit_and_retry(self):
        """The mode bit setter and the buffer retry. The bit
        clears on 0, sets on 1 through either the flag word or
        a zero check answer, clears on a nonzero check answer,
        and holds for other arguments (the answer always the
        mode word). The retry refuses a set state at -1,
        answers 0 on the first success and 1 after fifteen
        failures, the third callee seeing the attempt index."""
        a = Asm(BASE)
        self._record_stub(a, "check", 0xC4, 0x1E4)
        self._record_stub(a, "busy", 0x60, 0x1D0)
        self._record_stub(a, "fa", 0x74, 0x1D4)
        self._record_stub(a, "fb", 0x88, 0x1D8)
        self._record_stub(a, "fc", 0x9C, 0x1DC)
        self._record_stub(a, "fd", 0xB0, 0x1E0)
        a.label("bit"); a.jr(RA); a.nop()                   # natives (tests/harness.c)
        a.label("retry"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x190
        a.li(T1, a.labels["check"]); a.sw(T1, 0x40, S0)
        a.li(T1, DATA + 0x40); a.sw(T1, 0x100, S0)          # the bit's base
        a.li(T1, 0xFFFF); a.sh(T1, 0x1EA, S0)               # base+0x1aa
        a.li(A0, 0); a.jal("bit"); a.nop()                  # clear
        a.sw(V0, out, S0); out += 4
        a.sh(ZERO, 0x1EA, S0); a.li(T1, 1); a.sw(T1, 0x108, S0)   # flag set
        a.li(A0, 1); a.jal("bit"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x108, S0); a.sw(ZERO, 0x1E4, S0)        # check answers 0
        a.li(A0, 1); a.jal("bit"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.li(T1, 0xFFFF); a.sh(T1, 0x1EA, S0)
        a.li(T1, 1); a.sw(T1, 0x1E4, S0)                    # check answers 1
        a.li(A0, 1); a.jal("bit"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.li(A0, 7); a.jal("bit"); a.nop()                  # other: read back
        a.sw(V0, out, S0); out += 4
        for name, off in (("busy", 0x44), ("fa", 0x48), ("fb", 0x4C),
                          ("fc", 0x50), ("fd", 0x54)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)
        a.li(T1, 1); a.sw(T1, 0x180, S0)                    # state set
        a.li(A0, 0x42); a.jal("retry"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x180, S0)
        a.li(T1, 3); a.sw(T1, 0x1E0, S0)                    # D succeeds at once
        a.li(A0, 0x42); a.jal("retry"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x1E0, S0)                               # D never succeeds
        a.li(A0, 0x42); a.jal("retry"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "bitretry",
            overrides={"bit": "harness_etc_mode_bit", "retry": "harness_etc_buffer_retry"},
            roots=["check", "busy", "fa", "fb", "fc", "fd"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        half = lambda o: int.from_bytes(ram[o:o + 2], "little")  # noqa: E731
        self.assertEqual([word(0x190 + 4 * i) for i in range(5)], [0, 1, 1, 0, 0])
        self.assertEqual(half(0x1EA), 0xFF7F)
        self.assertEqual([word(0x1A4 + 4 * i) for i in range(3)], [0xFFFFFFFF, 0, 1])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0xC4)[3], 2)                   # the check ran twice
        self.assertEqual([got(0x60)[0]] + got(0x60)[2:], [0xBEE5, 0xE2, 1])
        self.assertEqual(got(0x9C), [0x42, 14, 0xE5, 16])   # attempts 0..14 plus one
        self.assertEqual(got(0xB0)[3], 16)

    def test_native_channel_kick_and_handler(self):
        """The channel kick and the interrupt handler body.
        The kick's poll is satisfied by pointing its third
        word store at the status byte (0x43 has bit 6). The
        handler's status stub answers from its own count
        planted at -6, walking every callback branch before
        the zero that restores the kept port bits; a second
        run exits at once."""
        a = Asm(BASE)
        self._record_stub(a, "status", 0x60, 0x6C)
        self._record_stub(a, "cba", 0x74, 0x1D0)
        self._record_stub(a, "cbb", 0x88, 0x1D4)
        a.label("kick"); a.jr(RA); a.nop()                  # natives (tests/harness.c)
        a.label("handler"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x190
        for i, off in enumerate((0x140, 0x144, 0x140, 0x148, 0x14C, 0x150, 0x154, 0x158)):
            a.li(T1, DATA + off); a.sw(T1, 0x100 + 4 * i, S0)
        a.li(T1, 0x2000); a.sw(T1, 0x14C, S0)
        a.li(A0, 0xAAAA0001); a.li(A1, 0x55); a.jal("kick"); a.nop()
        a.sw(V0, out, S0); out += 4
        for off in (0x140, 0x144, 0x148, 0x14C, 0x150, 0x154, 0x158):
            a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(T1, a.labels["status"]); a.sw(T1, 0x40, S0)
        a.li(T1, a.labels["cba"]); a.sw(T1, 0x144, S0)
        a.li(T1, a.labels["cbb"]); a.sw(T1, 0x148, S0)
        a.li(T1, DATA + 0x15C); a.sw(T1, 0x100, S0)         # the port pointer
        a.li(T1, 0xFE); a.sb(T1, 0x15C, S0)                 # kept bits: 2
        a.li(T1, 0xB0); a.sb(T1, 0x140, S0)                 # state bytes
        a.li(T1, 0xA1); a.sb(T1, 0x141, S0)
        a.li(T1, -6); a.sw(T1, 0x6C, S0)                    # status: -5..0
        a.li(V0, DATA + 0x15C); a.jal("handler"); a.nop()
        a.li(T1, -1); a.sw(T1, 0x6C, S0)                    # status: 0 at once
        a.li(V0, DATA + 0x15C); a.jal("handler"); a.nop()
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "kickhandler",
            overrides={"kick": "harness_cd_channel_kick", "handler": "harness_cd_handler_body"},
            roots=["status", "cba", "cbb"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        byte = lambda o: ram[o]  # noqa: E731
        self.assertEqual(word(0x190), 0)
        self.assertEqual([word(0x194 + 4 * i) for i in range(7)],
                         [0x21020843, 0x80, 0x1325, 0xA000,
                          0xAAAA0001, 0x10055, 0x11400100])
        self.assertEqual(byte(0x15C), 2)                    # kept bits restored
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60)[2:], [0xE1, 0])          # count cell walked to 0
        self.assertEqual(got(0x74), [0xA1, 0xAAAA, 0xE2, 4])
        self.assertEqual(got(0x88), [0xB0, 0xBBBB, 0xE3, 3])

    def test_native_kick_wait_and_volume_tail(self):
        """The waiting channel kick and the volume tail. The
        kick's first poll is satisfied by the aliased store
        (0x43 has bit 6) and its second by running the DMA
        channel the model completes at once. The volume tail
        plants its extra pair only when both guard halfwords
        read zero, and its port bytes land in order."""
        a = Asm(BASE)
        a.label("kickw"); a.jr(RA); a.nop()                 # natives (tests/harness.c)
        a.label("volt"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x190
        a.lui(T9, 0x1F80)
        a.lw(T1, 0x10F0, T9); a.nop()                       # enable DMA channel 3
        a.ori(T1, T1, 0x8000); a.sw(T1, 0x10F0, T9)
        for i, value in enumerate((DATA + 0x140, DATA + 0x144, DATA + 0x140, DATA + 0x148,
                                   DATA + 0x14C, 0x1F8010B0, 0x1F8010B4, 0x1F8010B8)):
            a.li(T1, value); a.sw(T1, 0x100 + 4 * i, S0)
        a.li(T1, 0x2000); a.sw(T1, 0x14C, S0)
        a.li(A0, DATA + 0x400); a.li(A1, 1); a.jal("kickw"); a.nop()
        a.sw(V0, out, S0); out += 4
        for off in (0x140, 0x144, 0x148, 0x14C):
            a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(T1, DATA + 0x40); a.sw(T1, 0x100, S0)          # the volume base
        for i, off in enumerate((0x160, 0x161, 0x162, 0x163)):
            a.li(T1, DATA + off); a.sw(T1, 0x104 + 4 * i, S0)
        a.jal("volt"); a.nop()                              # both guards zero
        a.sw(V0, out, S0); out += 4
        a.lhu(T1, 0x1C0, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.sh(ZERO, 0x1C0, S0)
        a.li(T1, 1); a.sh(T1, 0x1F8, S0)                    # first guard nonzero
        a.jal("volt"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "kickvolt",
            overrides={"kickw": "harness_cd_channel_kick_wait", "volt": "harness_cd_volume_tail"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        half = lambda o: int.from_bytes(ram[o:o + 2], "little")  # noqa: E731
        self.assertEqual([word(0x190 + 4 * i) for i in range(5)],
                         [0, 0x2000943, 0x80, 0x1325, 0xA000])
        self.assertEqual([word(0x1A4), word(0x1A8), word(0x1AC)], [0, 0x3FFF, 0])
        self.assertEqual(half(0x1C0), 0)                    # not replanted
        self.assertEqual([half(0x1EA), half(0x1F0), half(0x1F2)], [0xC001, 0x3FFF, 0x3FFF])
        self.assertEqual(word(0x160), 0x80200003)           # the port bytes in order

    def test_native_state_reset_and_double_read(self):
        """The state reset and the double read. The reset's
        fill runs only on a zero argument; its zeroed words
        and kept word land across the base either way. The
        double read answers 0 on each failure step and the
        destination after the copy, its two tail words
        zeroed over their sentinels."""
        a = Asm(BASE)
        self._record_stub(a, "sA", 0x60, 0x1D0)
        self._record_stub(a, "sB", 0x74, 0x1D4)
        self._record_stub(a, "sC", 0x88, 0x1D8)
        self._record_stub(a, "fin", 0x9C, 0x1DC)
        a.label("reset"); a.jr(RA); a.nop()                 # natives (tests/harness.c)
        a.label("dread"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x190
        for name, off in (("sA", 0x40), ("sB", 0x44), ("sC", 0x48), ("fin", 0x4C)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)
        a.li(T1, 0x12345678); a.sw(T1, 0x1E0, S0)           # the kept word
        a.li(T1, 0x99); a.sw(T1, 0x1DC, S0)                 # the finisher's answer
        for off in (0xB4, 0x104, 0x108, 0x10C, 0x110, 0x114, 0x124, 0x128,
                    0x164, 0x178, 0x17C, 0x180):
            a.li(T1, 0xEEEEEEEE); a.sw(T1, off, S0)         # sentinels over the base
        a.li(T1, 0x7777); a.sh(T1, 0x162, S0)               # the fill's top halfword
        a.li(A0, 5); a.jal("reset"); a.nop()                # nonzero: no fill
        a.sw(V0, out, S0); out += 4
        a.lhu(T1, 0x162, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(A0, 0); a.jal("reset"); a.nop()                # zero: fill runs
        a.sw(V0, out, S0); out += 4
        a.lhu(T1, 0x162, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(T1, a.labels["sA"]); a.sw(T1, 0x40, S0)        # read stub
        a.li(T1, a.labels["sB"]); a.sw(T1, 0x44, S0)        # wait stub
        a.li(T1, 0xEE); a.sw(T1, 0x160, S0); a.sw(T1, 0x164, S0)
        a.sw(ZERO, 0x1D0, S0)                               # read fails
        a.jal("dread"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.li(T1, 1); a.sw(T1, 0x1D0, S0)
        a.li(T1, 5); a.sw(T1, 0x1D4, S0)                    # wait fails
        a.jal("dread"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x1D4, S0)                               # both pass
        a.jal("dread"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "resetdread",
            overrides={"reset": "harness_etc_state_reset", "dread": "harness_cd_double_read"},
            roots=["sA", "sB", "sC", "fin"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        half = lambda o: int.from_bytes(ram[o:o + 2], "little")  # noqa: E731
        self.assertEqual([word(0x190), word(0x194), word(0x198)],
                         [0x99, 0x7777, 0x99])
        self.assertEqual([half(0x134), word(0x19C)], [0xC000, 0xC000])
        self.assertEqual([word(o) for o in (0xB4, 0x104, 0x108, 0x10C, 0x110, 0x124, 0x128,
                                            0x164, 0x178, 0x17C, 0x180)], [0] * 11)
        self.assertEqual(word(0x114), 0x12345678)           # the kept word planted
        self.assertEqual([word(0x1A0 + 4 * i) for i in range(3)], [0, 0, DATA + 0x140])
        self.assertEqual([word(0x160), word(0x164)], [0, 0])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x9C), [0xD1, 0x12345678, 0xE4, 2])
        self.assertEqual(got(0x60)[2:], [0xE3, 6])          # resets + reads
        self.assertEqual(got(0x74)[2:], [0xE4, 5])          # resets + waits

    def test_native_slot_states(self):
        """The twin slot state machines. The drive covers
        every state value: 0 claims and becomes 10, 5 idles,
        10 refuses on a set state word, plants 5 there on a
        negative open answer, and falls into the open claim
        on a good one; 11 claims open and becomes 20; 20
        closes the slot; 99 idles. The second twin clears
        its own word."""
        a = Asm(BASE)
        self._record_stub(a, "claim", 0x60, 0x170)
        self._record_stub(a, "open", 0x74, 0x174)
        self._record_stub(a, "close", 0x88, 0x178)
        a.label("slota"); a.jr(RA); a.nop()                 # natives (tests/harness.c)
        a.label("slotb"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x190
        a.li(T1, a.labels["claim"]); a.sw(T1, 0x40, S0)
        a.li(T1, a.labels["open"]); a.sw(T1, 0x44, S0)
        a.li(T1, a.labels["close"]); a.sw(T1, 0x48, S0)
        a.li(T1, 1); a.sw(T1, 0x180, S0)                    # clear word A
        a.li(T1, 1); a.sw(T1, 0x184, S0)                    # clear word B
        a.li(A0, DATA + 0x188); a.jal("slota"); a.nop()     # cell 0 -> claim, 10
        a.sw(V0, out, S0); out += 4
        a.li(T1, 5); a.sw(T1, 0x188, S0)
        a.li(A0, DATA + 0x188); a.jal("slota"); a.nop()     # 5: idle
        a.sw(V0, out, S0); out += 4
        a.li(T1, 10); a.sw(T1, 0x188, S0)
        a.li(T1, 7); a.sw(T1, 0x100, S0)                    # state word set
        a.li(A0, DATA + 0x188); a.jal("slota"); a.nop()     # 10: refuse
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x100, S0)
        a.li(T1, -3); a.sw(T1, 0x174, S0)                   # open fails
        a.li(A0, DATA + 0x188); a.jal("slota"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x100, S0)
        a.li(T1, 4); a.sw(T1, 0x174, S0)                    # open succeeds
        a.li(A0, DATA + 0x188); a.jal("slota"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.li(T1, 11); a.sw(T1, 0x188, S0)
        a.li(A0, DATA + 0x188); a.jal("slota"); a.nop()     # 11: open claim
        a.sw(V0, out, S0); out += 4
        a.li(T1, 0x66); a.sw(T1, 0x10C, S0)                 # the slot value
        a.li(T1, 20); a.sw(T1, 0x188, S0)
        a.li(A0, DATA + 0x188); a.jal("slota"); a.nop()     # 20: close
        a.sw(V0, out, S0); out += 4
        a.li(T1, 99); a.sw(T1, 0x188, S0)
        a.li(A0, DATA + 0x188); a.jal("slota"); a.nop()     # 99: idle
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x188, S0)
        a.li(A0, DATA + 0x188); a.jal("slotb"); a.nop()     # twin B claims
        a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "slotstates",
            overrides={"slota": "harness_etc_slot_state_a", "slotb": "harness_etc_slot_state_b"},
            roots=["claim", "open", "close"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x190 + 4 * i) for i in range(9)],
                         [0, 0, 1, 1, 0, 0, 1, 0, 0])
        self.assertEqual([word(0x180), word(0x184)], [0, 0])  # both clear words hit
        self.assertEqual(word(0x188), 10)                   # twin B's claim stands
        self.assertEqual(word(0x100), 0)                    # state word after reset
        self.assertEqual(word(0x10C), 0xFFFFFFFF)           # slot closed to -1
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual([got(0x60)[0]] + got(0x60)[2:], [0xB000, 0xE1, 4])
        self.assertEqual([got(0x74)[0]] + got(0x74)[2:], [DATA + 0x11C, 0xE2, 2])
        self.assertEqual([got(0x88)[0]] + got(0x88)[2:], [0x66, 0xE4, 1])

    def test_native_args_claims(self):
        """The twin argument claims. Each refusal reports its
        own text; a clean claim formats and copies the code,
        marks the state (3, then 4 for the twin) and keeps all
        five arguments in it. The fifth argument rides the
        caller's stack slot."""
        a = Asm(BASE)
        self._record_stub(a, "claim", 0x60, 0x170)
        self._record_stub(a, "format", 0x74, 0x174)
        self._record_stub(a, "copy", 0x88, 0x178)
        self._record_stub(a, "busy", 0x9C, 0x17C)
        a.label("aclaima"); a.jr(RA); a.nop()               # natives (tests/harness.c)
        a.label("aclaimb"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x190
        for name, off in (("claim", 0x40), ("format", 0x44), ("copy", 0x48), ("busy", 0x4C)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)
        a.li(T1, 0x80); a.sw(T1, 16, SP)                    # the fifth argument
        a.li(T1, 2); a.sw(T1, 0x100, S0)                    # state word above zero
        a.jal("aclaima"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(T1, 0x9C, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.sw(ZERO, 0x100, S0)                               # state+0x10 nonnegative
        a.jal("aclaima"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(T1, 0x9C, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(T1, -1); a.sw(T1, 0x110, S0)
        a.li(T1, 0x40); a.sw(T1, 16, SP)                    # fifth argument low bits
        a.jal("aclaima"); a.nop()
        a.sw(V0, out, S0); out += 4
        a.lw(T1, 0x9C, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(T1, 0x80); a.sw(T1, 16, SP)
        a.li(A3, 0x01); a.jal("aclaima"); a.nop()           # a3 low bits
        a.sw(V0, out, S0); out += 4
        a.lw(T1, 0x9C, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.li(A0, 0xAA); a.li(A1, 0xBB); a.li(A2, 0xCC); a.li(A3, 0x80)
        a.jal("aclaima"); a.nop()                           # claims, mark 3
        a.sw(V0, out, S0); out += 4
        a.sw(ZERO, 0x100, S0)
        a.li(A0, 0x11); a.jal("aclaimb"); a.nop()           # twin B, mark 4
        a.sw(V0, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "argsclaim",
            overrides={"aclaima": "harness_etc_args_claim_a", "aclaimb": "harness_etc_args_claim_b"},
            roots=["claim", "format", "copy", "busy"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x190 + 4 * i) for i in range(10)],
                         [0, 0xA001, 0, 0xA002, 0, 0xA003, 0, 0xA004, 1, 1])
        self.assertEqual([word(0x100 + 4 * i) for i in range(3)], [4, 0, 0])
        self.assertEqual([word(0x10C), word(0x114), word(0x118), word(0x11C)],
                         [0x11, 0x80, 0x80, 0xCC])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60), [0xB004, 0xBB, 0xE4, 2])
        self.assertEqual(got(0x74), [0x11, DATA + 0x120, 0xE1, 2])
        self.assertEqual(got(0x88), [DATA + 0x120, 0xBB, 0xE2, 2])
        self.assertEqual(got(0x9C), [0xA004, 0, 0xE3, 4])

    def test_native_state_sync(self):
        """The state-block sync. An empty block (first and
        done words zero) answers -1 in both modes; a poll
        while the done word is clear copies the pending pair
        and answers 0; a set done word copies the result
        pair, clears the flag and answers 1 — including when
        only the done word is set at entry. The wait mode's
        spin itself is not exercised (nothing in a synthetic
        test sets the done word); the wait cases enter with
        it already set, which covers the wait path's copy
        and clear tail."""
        a = Asm(BASE)
        a.label("sync"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, 0x333); a.sw(T1, 0x148, S0)                # the result pair
        a.li(T1, 0x444); a.sw(T1, 0x14C, S0)
        out = 0x180
        cases = [
            (0, 0x222, 0, 1, True),                         # empty, poll
            (0, 0x222, 0, 0, True),                         # empty, wait
            (0x111, 0x222, 0, 1, True),                     # poll, pending
            (0x111, 0x222, 0, 1, False),                    # poll, pending, no pointers
            (0x111, 0x222, 1, 1, True),                     # poll, done
            (0, 0x222, 2, 1, True),                         # poll, done word only
            (0x111, 0x222, 3, 0, True),                     # wait, already done
            (0, 0x222, 4, 0, True),                         # wait, done word only
        ]
        for first, second, done, mode, ptrs in cases:
            a.li(T1, first); a.sw(T1, 0x100, S0)
            a.li(T1, second); a.sw(T1, 0x104, S0)
            a.li(T1, done); a.sw(T1, 0x108, S0)
            a.li(T1, 0xEE); a.sw(T1, 0x160, S0); a.sw(T1, 0x164, S0)
            a.li(A0, mode)
            if ptrs:
                a.li(A1, DATA + 0x160); a.li(A2, DATA + 0x164)
            else:
                a.li(A1, 0); a.li(A2, 0)
            a.jal("sync"); a.nop()
            a.sw(V0, out, S0); out += 4
            a.lw(T1, 0x160, S0); a.nop(); a.sw(T1, out, S0); out += 4
            a.lw(T1, 0x164, S0); a.nop(); a.sw(T1, out, S0); out += 4
            a.lw(T1, 0x108, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "statesync",
            overrides={"sync": "harness_etc_state_sync"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x180 + 4 * i) for i in range(32)],
                         [0xFFFFFFFF, 0xEE, 0xEE, 0,
                          0xFFFFFFFF, 0xEE, 0xEE, 0,
                          0, 0x111, 0x222, 0,
                          0, 0xEE, 0xEE, 0,
                          1, 0x333, 0x444, 0,
                          1, 0x333, 0x444, 0,
                          1, 0x333, 0x444, 0,
                          1, 0x333, 0x444, 0])
        self.assertEqual([word(0x100), word(0x104), word(0x148), word(0x14C)],
                         [0, 0x222, 0x333, 0x444])

    def test_native_code_states(self):
        """The twin code-word drivers. Other codes answer 0
        untouched; code 0 clears its counter and becomes 10
        (twin A chains into the drive at once, twin B waits
        for the next call); code 10 runs the loop callee
        until its answer matches slot[1] — the stub answers
        its own count and slot[1] is 2, so two passes — then
        the middle callee, then the twin's own wait callee
        (answers -1, then 0 from its count planted at -2),
        and becomes 30. Code 30 stops at a 0 probe answer;
        a 0 next answer finishes at once; a nonzero next
        answer counts up, retries at code 10 while the count
        stays below 4, and finishes at 4 with the finish
        answer in the result word."""
        a = Asm(BASE)
        self._record_stub(a, "loop", 0x60, 0x6C)            # answers its count
        self._record_stub(a, "mid", 0x70, 0xD0)
        self._record_stub(a, "waita", 0x80, 0x8C)           # answers its count
        self._record_stub(a, "waitb", 0x90, 0x9C)           # answers its count
        self._record_stub(a, "probe", 0xA0, 0xD4)
        self._record_stub(a, "nexts", 0xB0, 0xD8)
        self._record_stub(a, "finish", 0xC0, 0xDC)
        a.label("cstatea"); a.jr(RA); a.nop()               # natives (tests/harness.c)
        a.label("cstateb"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x150
        for name, off in (("loop", 0x40), ("mid", 0x44), ("waita", 0x48), ("probe", 0x4C),
                          ("nexts", 0x50), ("finish", 0x54), ("waitb", 0x58)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        def case(entry, code, plants, snaps):
            nonlocal out
            plant(0x110, code)
            for off, val in plants:
                plant(off, val)
            a.li(A0, DATA + 0x110); a.jal(entry); a.nop()
            a.sw(V0, out, S0); out += 4
            for off in (0x110,) + tuple(snaps):
                a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4

        for off, val in ((0x100, 0x51), (0x104, 2), (0x108, 0x53), (0x10C, 0x54)):
            plant(off, val)                                 # the slot block
        plant(0xD0, 0x99)                                   # mid's ignored answer
        plant(0xDC, 0x77)                                   # the finish answer
        case("cstatea", 7, [], [])                         # other code
        case("cstatea", 11, [], [])                        # other code
        case("cstatea", 0, [(0x144, 9), (0x6C, 0), (0x8C, -2)], [0x6C, 0x8C])
        case("cstatea", 10, [(0x6C, 0), (0x8C, -2)], [0x6C, 0x8C])
        case("cstatea", 30, [(0xD4, 0)], [])               # probe says not yet
        case("cstatea", 30, [(0xD4, 1), (0xD8, 0), (0x140, 0xEE)], [0x140])
        case("cstatea", 30, [(0xD4, 1), (0xD8, 5), (0x144, 2)], [0x144])
        case("cstatea", 30, [(0xD4, 1), (0xD8, 5), (0x144, 3), (0x140, 0xEE)], [0x144, 0x140])
        case("cstateb", 0, [(0x148, 9)], [0x148])          # twin B does not chain
        case("cstateb", 10, [(0x6C, 0), (0x9C, -2)], [0x6C, 0x9C])
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "codestate",
            overrides={"cstatea": "harness_etc_code_state_a", "cstateb": "harness_etc_code_state_b"},
            roots=["loop", "mid", "waita", "waitb", "probe", "nexts", "finish"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x150 + 4 * i) for i in range(31)],
                         [0, 7,
                          0, 11,
                          0, 30, 2, 0,
                          0, 30, 2, 0,
                          0, 30,
                          1, 30, 0x77,
                          0, 10, 3,
                          1, 30, 4, 0x77,
                          0, 10, 0,
                          0, 30, 2, 0])
        self.assertEqual([word(0x110), word(0x140), word(0x144), word(0x148)],
                         [30, 0x77, 4, 0])
        self.assertEqual([word(0x100 + 4 * i) for i in range(4)], [0x51, 2, 0x53, 0x54])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60), [0x51, 2, 0xE1, 2])
        self.assertEqual(got(0x70), [0x51, 2, 0xE2, 3])
        self.assertEqual(got(0x80), [0x51, 0x54, 0xE3, 0])
        self.assertEqual(got(0x90), [0x51, 0x54, 0xE7, 0])
        self.assertEqual([word(0xA0), word(0xA8), word(0xAC)], [DATA + 0x110, 0xE4, 4])
        self.assertEqual([word(0xB0), word(0xB8), word(0xBC)], [DATA + 0x110, 0xE5, 3])
        self.assertEqual([word(0xC0), word(0xC8), word(0xCC)], [5, 0xE6, 2])

    def test_native_index_toggle(self):
        """The guarded indexed toggle. An unchanged value
        and a zero guard halfword both answer the old entry
        with no other effect; a real change rewrites the
        entry and moves the index's bit in both mask
        halfwords (their high halves survive, proving the
        halfword stores), and indices 0, 4, 5 and 6 notify
        through the stubs with their channel and off flag.
        The set stub's a0 is snapshotted after each notify
        case; its a1 and the first stub's a0 are pinned by
        the closing records (their last calls carry off=1)."""
        a = Asm(BASE)
        self._record_stub(a, "first", 0x60, 0xC0)
        self._record_stub(a, "setfn", 0x70, 0xC4)
        a.label("toggle"); a.jr(RA); a.nop()                # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x160
        arow = 0x148
        for name, off in (("first", 0x40), ("setfn", 0x44)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        def case(idx, val, plants, notify=False):
            nonlocal out, arow
            for off, v in plants:
                plant(off, v)
            a.li(A0, idx); a.li(A1, val); a.jal("toggle"); a.nop()
            a.sw(V0, out, S0); out += 4
            for off in (0x104 + 4 * idx, 0x144, 0x130):
                a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4
            if notify:
                a.lw(T1, 0x70, S0); a.nop(); a.sw(T1, arow, S0); arow += 4

        plant(0x100, 1)                                     # the guard halfword
        plant(0x130, 0xBB000002)                            # the block mask halfword
        plant(0x140, DATA + 0x144)                          # the mask pointer
        plant(0x144, 0xAA000080)                            # the mask cell
        case(2, 0x55, [(0x10C, 0x55)])                      # unchanged
        case(2, 0x66, [(0x100, 0)])                         # locked
        case(2, 0x66, [(0x100, 1), (0x10C, 0)])             # set index 2
        case(2, 0, [])                                      # clear index 2
        case(0, 0x11, [(0x104, 0)], notify=True)            # set index 0
        case(0, 0, [], notify=True)                         # clear index 0
        case(4, 0x44, [(0x114, 0)], notify=True)            # set index 4
        case(5, 0x55, [(0x118, 0)], notify=True)            # set index 5
        case(6, 0x66, [(0x11C, 0)], notify=True)            # set index 6
        case(6, 0, [], notify=True)                         # clear index 6
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "idxtoggle",
            overrides={"toggle": "harness_etc_index_toggle"},
            roots=["first", "setfn"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        cell, bm = 0xAA000000, 0xBB000000
        self.assertEqual([word(0x160 + 4 * i) for i in range(40)],
                         [0x55, 0x55, cell | 0x80, bm | 0x02,
                          0x55, 0x55, cell | 0x80, bm | 0x02,
                          0, 0x66, cell | 0x84, bm | 0x06,
                          0x66, 0, cell | 0x80, bm | 0x02,
                          0, 0x11, cell | 0x81, bm | 0x03,
                          0x11, 0, cell | 0x80, bm | 0x02,
                          0, 0x44, cell | 0x90, bm | 0x12,
                          0, 0x55, cell | 0xB0, bm | 0x32,
                          0, 0x66, cell | 0xF0, bm | 0x72,
                          0x66, 0, cell | 0xB0, bm | 0x32])
        self.assertEqual([word(0x148 + 4 * i) for i in range(6)], [3, 3, 0, 1, 2, 2])
        self.assertEqual([word(0x100), word(0x140)], [1, DATA + 0x144])
        self.assertEqual([word(0x104 + 4 * i) for i in (0, 2, 4, 5, 6)],
                         [0, 0, 0x44, 0x55, 0])
        self.assertEqual([word(0x60), word(0x68), word(0x6C)], [1, 0xE1, 2])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x70), [2, 1, 0xE5, 6])

    def test_native_pending_dispatch(self):
        """The pending-bit dispatcher. The handler stubs
        record their a0 and clear their own bit in the
        control cell, as the real handlers (or the register
        behind the pointer) must for the rescan to end.
        Bits 1 and 3 dispatch in order, a lone bit 1
        redispatches on the next call, and a set bit with a
        zero table entry is acknowledged without a call
        (a later handled bit keeps the scan finite). The
        report stub stays uncalled throughout."""
        a = Asm(BASE)

        def handler(name, base, bit):
            a.label(name)
            a.li(T9, DATA)
            a.sw(A0, base, T9)
            a.lw(T2, base + 4, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, base + 4, T9)
            a.lw(T2, 0x104, T9); a.nop()
            a.li(T3, (~(1 << bit)) & 0xFFFFFFFF); a.and_(T2, T2, T3); a.sw(T2, 0x104, T9)
            a.jr(RA); a.nop()

        handler("h1", 0x60, 25)
        handler("h3", 0x68, 27)
        self._record_stub(a, "report", 0x70, 0xC0)
        a.label("disp"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x180

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        a.li(T1, a.labels["report"]); a.sw(T1, 0x40, S0)
        plant(0x100, DATA + 0x104)                          # the control pointer
        for i in range(7):
            plant(0x110 + 4 * i, 0)                         # the handler table
        a.li(T1, a.labels["h1"]); a.sw(T1, 0x114, S0)
        a.li(T1, a.labels["h3"]); a.sw(T1, 0x11C, S0)
        for ctl in (0x00001234, 0x0A001234, 0x02001234, 0x03001234):
            plant(0x104, ctl)
            a.jal("disp"); a.nop()
            a.sw(V0, out, S0); out += 4
            a.lw(T1, 0x104, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "dispatch",
            overrides={"disp": "harness_etc_pending_dispatch"},
            roots=["h1", "h3", "report"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x180 + 4 * i) for i in range(8)],
                         [0, 0x1234, 0, 0x1234, 0, 0x1234, 0, 0x1234])
        self.assertEqual([word(0x60), word(0x64)], [DATA + 0x104, 3])
        self.assertEqual([word(0x68), word(0x6C)], [DATA + 0x104, 1])
        self.assertEqual(word(0x7C), 0)                     # the report never ran

    def test_native_pending_report(self):
        """The dispatcher's report tail. A top byte of
        exactly 0x80 and a set bit 15 each print the head
        call (head text, control word) and seven line calls
        (line text, index, list word) through the appending
        report stub; a full seven-bit pending word with an
        empty handler table is acknowledged down to its low
        half with no report."""
        a = Asm(BASE)
        a.label("report")
        a.li(T9, DATA)
        a.lw(T2, 0x70, T9); a.nop()                         # the log cursor
        a.sw(A0, 0, T2); a.sw(A1, 4, T2); a.sw(A2, 8, T2)
        a.addiu(T2, T2, 12); a.sw(T2, 0x70, T9)
        a.lw(T2, 0x74, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x74, T9)
        a.jr(RA); a.nop()
        a.label("disp"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x78

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        a.li(T1, a.labels["report"]); a.sw(T1, 0x40, S0)
        plant(0x100, DATA + 0x104)                          # the control pointer
        plant(0x130, DATA + 0x400)                          # the list pointer
        for i in range(7):
            plant(0x110 + 4 * i, 0)                         # the handler table
            plant(0x400 + 16 * i, 0xA0 + i)                 # the list words
        for ctl, cursor in ((0x80005678, DATA + 0x140), (0x00008000, DATA + 0x1A0),
                            (0x7F005678, 0)):
            if cursor:
                plant(0x70, cursor)
            plant(0x104, ctl)
            a.jal("disp"); a.nop()
            a.sw(V0, out, S0); out += 4
            a.lw(T1, 0x104, S0); a.nop(); a.sw(T1, out, S0); out += 4
            a.lw(T1, 0x74, S0); a.nop(); a.sw(T1, out, S0); out += 4
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "pendreport",
            overrides={"disp": "harness_etc_pending_dispatch"},
            roots=["report"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x78 + 4 * i) for i in range(9)],
                         [0, 0x80005678, 8, 0, 0x8000, 16, 0, 0x5678, 16])
        lines = [w for i in range(7) for w in (0xA002, i, 0xA0 + i)]
        self.assertEqual([word(0x140), word(0x144)], [0xA001, 0x80005678])
        self.assertEqual([word(0x14C + 4 * i) for i in range(21)], lines)
        self.assertEqual([word(0x1A0), word(0x1A4)], [0xA001, 0x8000])
        self.assertEqual([word(0x1AC + 4 * i) for i in range(21)], lines)

    def test_native_dma_start(self):
        """The DMA channel start. The control register
        starts clear (no busy wait) and the status byte has
        bit 6 set (no status wait); the busy poll with its
        timeout report and the status spin are not iterated
        here because the model completes DMA at once and
        nothing sets the status byte mid-call. What lands
        is checked exactly: the flags byte's channel bit
        (sixth stack byte 1 sets it, 0 clears it), the
        enable word's channel bit, the address and block
        registers, and the control register written from
        the fifth stack argument and answered read back.
        The fifth and sixth arguments ride the caller's
        stack slots."""
        a = Asm(BASE)
        self._record_stub(a, "report", 0x60, 0xC0)
        a.label("dstart"); a.jr(RA); a.nop()                # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x180

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        a.li(T1, a.labels["report"]); a.sw(T1, 0x40, S0)
        plant(0x100, DATA + 0x110)                          # the flags pointer
        plant(0x104, 0x1F8010F0)                            # the enable pointer (DPCR)
        plant(0x108, DATA + 0x114)                          # the status pointer
        plant(0x110, 0x00F00000)                            # flags byte at +2
        plant(0x114, 0x43)                                  # status byte, bit 6 set
        a.lui(T9, 0x1F80)
        a.sw(ZERO, 0x10F0, T9)                              # DPCR = 0
        a.sw(ZERO, 0x10B8, T9)                              # channel 3 control = 0

        def case(madr, blocks, words, chcr, flag):
            nonlocal out
            a.li(T1, chcr); a.sw(T1, 16, SP)                # the fifth argument
            a.li(T1, flag); a.sw(T1, 20, SP)                # the sixth argument
            a.li(A0, 3); a.li(A1, madr); a.li(A2, blocks); a.li(A3, words)
            a.jal("dstart"); a.nop()
            a.sw(V0, out, S0); out += 4
            a.lw(T1, 0x110, S0); a.nop(); a.sw(T1, out, S0); out += 4
            a.lui(T9, 0x1F80)
            for off in (0x10F0, 0x10B0, 0x10B4, 0x10B8):
                a.lw(T1, off, T9); a.nop(); a.sw(T1, out, S0); out += 4

        case(DATA + 0x400, 1, 2, 0x185, 1)                  # set the flags bit
        case(DATA + 0x500, 2, 3, 0x185, 0)                  # clear it again
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "dmastart",
            overrides={"dstart": "harness_etc_dma_start"},
            roots=["report"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x180 + 4 * i) for i in range(12)],
                         [0x185, 0x00F80000, 0x8000, 0x100400, 0x00010002, 0x185,
                          0x185, 0x00F00000, 0x8000, 0x100500, 0x00020003, 0x185])
        self.assertEqual(word(0x6C), 0)                     # no timeout report

    def test_native_slot_claim(self):
        """The slot claim driver. A nonnegative slot reports
        busy and answers -1; a nonnegative open answer
        lands in the slot and answers 0. Past a negative
        open answer, a clear block word takes the claim arm
        (block 2, next words cleared, code kept, claim
        under the name) while a set one reports the block
        text; the synced word then decides — 7 answers,
        0 answers as 5, a steady 2 retries five attempts
        and answers 2, and a 3 retries at once (the step
        stub flips the sync word to 7 after the first pass
        so the second pass answers)."""
        a = Asm(BASE)
        self._record_stub(a, "report", 0x60, 0x160)
        self._record_stub(a, "format", 0x70, 0x164)
        self._record_stub(a, "copy", 0x80, 0x168)
        self._record_stub(a, "mid", 0x90, 0x16C)
        self._record_stub(a, "open", 0xA0, 0x150)
        self._record_stub(a, "claim", 0xB0, 0x170)
        a.label("step")                                     # records, answers, maybe flips
        a.li(T9, DATA)
        a.lw(T2, 0xCC, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0xCC, T9)
        a.sw(A0, 0xC0, T9); a.sw(A1, 0xC4, T9); a.sw(RA, 0xC8, T9)
        a.lw(T3, 0x158, T9); a.nop()
        a.bne(T2, T3, "step_done"); a.nop()
        a.lw(T3, 0x15C, T9); a.nop(); a.sw(T3, 0x148, T9)
        a.label("step_done")
        a.lw(V0, 0x154, T9); a.jr(RA); a.nop()
        a.label("sync")                                     # records, writes *a2
        a.li(T9, DATA)
        a.lw(T2, 0xDC, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0xDC, T9)
        a.sw(A0, 0xD0, T9); a.sw(A1, 0xD4, T9); a.sw(RA, 0xD8, T9)
        a.lw(T2, 0x148, T9); a.nop(); a.sw(T2, 0, A2)
        a.li(V0, 1); a.jr(RA); a.nop()
        a.label("claim_call"); a.jr(RA); a.nop()            # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x180

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        def case(plants, snaps):
            nonlocal out
            for off, v in plants:
                plant(off, v)
            a.li(A0, 0x11); a.li(A1, 0x22); a.li(A2, 0x33)
            a.jal("claim_call"); a.nop()
            a.sw(V0, out, S0); out += 4
            for off in snaps:
                a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4

        for name, off in (("report", 0x40), ("format", 0x44), ("copy", 0x48), ("mid", 0x4C),
                          ("open", 0x50), ("step", 0x54), ("claim", 0x58), ("sync", 0x5C)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)
        plant(0x154, 0x51)                                  # the step answer (kept word)
        case([(0x100, 0)], [0x100, 0x60, 0x68])             # busy slot
        case([(0x100, -1), (0x150, 0)], [0x100, 0xFC])      # opens at once
        case([(0x100, -1), (0xF0, 0), (0xF4, 0xEE), (0xF8, 0xEE), (0xFC, 0xEE),
              (0x150, -1), (0x148, 7)], [0x100, 0xF0, 0xF4, 0xF8, 0xFC, 0x144])
        case([(0x100, -1), (0xF0, 2), (0x148, 0)], [0xF0])  # block report, 0 as 5
        case([(0x100, -1), (0xF0, 0), (0x148, 2)], [])      # five attempts on 2
        case([(0x100, -1), (0xF0, 0), (0x148, 3), (0x158, 16), (0x15C, 7)], [])
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "slotclaim",
            overrides={"claim_call": "harness_etc_slot_claim"},
            roots=["report", "format", "copy", "mid", "open", "step", "claim", "sync"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x180 + 4 * i) for i in range(18)],
                         [0xFFFFFFFF, 0, 0xA001, 0xE1,
                          0, 0, 0x11,
                          7, 0xFFFFFFFF, 2, 0, 0, 0x11, 0x51,
                          5, 2,
                          2,
                          7])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual([word(0x60), word(0x68), word(0x6C)], [0xA002, 0xE2, 7])
        self.assertEqual(got(0x70), [0x11, DATA + 0x110, 0xE3, 5])
        self.assertEqual(got(0x80), [DATA + 0x110, 0x22, 0xE4, 5])
        self.assertEqual(got(0x90)[2:], [0xE5, 10])
        self.assertEqual(got(0xA0), [DATA + 0x110, 0x8033, 0xE6, 10])
        self.assertEqual([word(0xB0), word(0xB8), word(0xBC)], [0xB001, 0xE9, 3])
        self.assertEqual(got(0xC0), [0x51, 0, 0xE8, 18])
        self.assertEqual(got(0xD0), [0, 0, 0xEA, 9])

    def test_native_range_walk(self):
        """The chunked range walk. Indices 10 and -1
        (unsigned) and a nonzero check answer refuse with
        -1. A two-chunk walk at shift 0, the index-0 tail
        walk and a shifted one-chunk walk run the mode
        triple (2, cursor), (1, cursor), (3, base, chunk)
        per chunk with the cursor advancing by 0x400,
        logged by the appending mode stub; the flag word
        (1) and a nonzero saved word come back restored,
        and read back untouched when they start at 0."""
        a = Asm(BASE)
        self._record_stub(a, "check", 0x60, 0x80)
        self._record_stub(a, "wait", 0x70, 0x84)
        a.label("mode")                                     # appending (a0, a1, a2) log
        a.li(T9, DATA)
        a.lw(T2, 0x88, T9); a.nop()                         # the log cursor
        a.sw(A0, 0, T2); a.sw(A1, 4, T2); a.sw(A2, 8, T2)
        a.addiu(T2, T2, 12); a.sw(T2, 0x88, T9)
        a.lw(T2, 0x8C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x8C, T9)
        a.li(V0, 0); a.jr(RA); a.nop()
        a.label("walk"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0xD0

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        def case(idx, plants, with_flags=False):
            nonlocal out
            for off, v in plants:
                plant(off, v)
            a.li(A0, idx); a.jal("walk"); a.nop()
            a.sw(V0, out, S0); out += 4
            if with_flags:
                for off in (0xC0, 0xC4):
                    a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4

        for name, off in (("check", 0x40), ("mode", 0x44), ("wait", 0x48)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)
        plant(0x88, DATA + 0x100)                           # the mode log
        plant(0xC8, 0x99)                                   # the wait argument
        case(10, [])                                        # out of range
        case(-1, [])                                        # out of range, unsigned
        case(3, [(0x9C, 0x3000), (0x80, 1)])                # check refuses
        case(3, [(0x9C, 0xF800), (0x80, 0), (0xBC, 0), (0xC0, 1), (0xC4, 0x77)],
             with_flags=True)                               # two chunks
        case(0, [(0x90, 0x1234), (0xC4, 0x88)], with_flags=True)  # the tail walk
        case(5, [(0xA4, 0xFFC0), (0xBC, 2), (0xC0, 0), (0xC4, 0)],
             with_flags=True)                               # shifted, no stash
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "rangewalk",
            overrides={"walk": "harness_etc_range_walk"},
            roots=["check", "mode", "wait"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0xD0 + 4 * i) for i in range(12)],
                         [0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF,
                          0, 1, 0x77, 0, 1, 0x88, 0, 0, 0])
        log = [word(0x100 + 4 * i) for i in range(36)]
        self.assertEqual([log[3 * i] for i in range(12)],
                         [2, 1, 3, 2, 1, 3, 2, 1, 3, 2, 1, 3])
        self.assertEqual([log[3 * i + 1] for i in range(12)],
                         [0xF800, 0xF800, 0xB002, 0xFC00, 0xFC00, 0xB002,
                          0xFFF0, 0xFFF0, 0xB002, 0x3FF00, 0x3FF00, 0xB002])
        self.assertEqual([log[3 * i + 2] for i in (2, 5, 8, 11)],
                         [0x400, 0x400, 0x10, 0x100])
        self.assertEqual(word(0x8C), 12)
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual([word(0x60), word(0x68), word(0x6C)], [0xFFC0, 0xE1, 4])
        self.assertEqual(got(0x70), [0x99, 0xB002, 0xE5, 4])

    def test_native_data_write(self):
        """The halfword data write. The register block is
        plain RAM behind the pointer word, so every
        halfword landing is visible: the seed at +0x1a6, the
        data register at +0x1a8 keeping the last halfword
        of each chunk (proving the copy length per chunk),
        and the control halfword's set-then-clear of bits
        4/5 around the walk. A stuck busy bit runs the
        chunk wait out to its timeout report, and a status
        flipped by the wait stub after the entry save runs
        the tail wait out to its own."""
        a = Asm(BASE)
        self._record_stub(a, "report", 0x70, 0xC4)
        a.label("wait")                                     # records, answers, maybe flips
        a.li(T9, DATA)
        a.lw(T2, 0x6C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x6C, T9)
        a.sw(A0, 0x60, T9); a.sw(A1, 0x64, T9); a.sw(RA, 0x68, T9)
        a.lw(T3, 0xC8, T9); a.nop()
        a.bne(T2, T3, "wait_done"); a.nop()
        a.lw(T3, 0xCC, T9); a.nop(); a.sh(T3, 0x1AE, T9)
        a.label("wait_done")
        a.lw(V0, 0xC0, T9); a.jr(RA); a.nop()
        a.label("dwrite"); a.jr(RA); a.nop()                # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0xD0

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        def case(count, status, report_snap=False):
            nonlocal out
            plant(0x1A8, 0xFFFF0000)                        # control | data
            plant(0x1AC, status << 16)                      # status halfword
            a.li(A0, DATA + 0x400); a.li(A1, count)
            a.jal("dwrite"); a.nop()
            a.sw(V0, out, S0); out += 4
            for off in (0x1A4, 0x1A8, 0x1AC):
                a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4
            if report_snap:
                for off in (0x70, 0x74, 0x78):
                    a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4

        for name, off in (("wait", 0x40), ("report", 0x44)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)
        plant(0x1B0, DATA)                                  # the block pointer
        plant(0x1B4, 0xBEEF)                                # the seed halfword
        for i in range(17):
            plant(0x400 + 4 * i, (0x1001 + 2 * i) << 16 | (0x1000 + 2 * i))
        case(0, 0x0123)                                     # nothing to write
        case(0x40, 0x0123)                                  # one full chunk
        case(0x41, 0x0123)                                  # a chunk and a byte
        case(2, 0x0523, report_snap=True)                   # busy bit stuck
        a.lw(T1, 0x6C, S0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0xC8, S0)
        plant(0xCC, 0x0456)                                 # flip the status on entry
        case(0, 0x0123)                                     # tail wait times out
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "datawrite",
            overrides={"dwrite": "harness_etc_data_write"},
            roots=["wait", "report"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0xD0 + 4 * i) for i in range(23)],
                         [0x123, 0xBEEF0000, 0xFFCF0000, 0x01230000,
                          0x123, 0xBEEF0000, 0xFFCF101F, 0x01230000,
                          0x123, 0xBEEF0000, 0xFFCF1020, 0x01230000,
                          0x523, 0xBEEF0000, 0xFFCF1000, 0x05230000,
                          0xA001, 0xA002, 0xE5,
                          0, 0xBEEF0000, 0xFFCF0000, 0x04560000])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60), [DATA + 0x400, 0x123, 0xE1, 17])
        self.assertEqual(got(0x70), [0xA001, 0xA003, 0xE6, 2])

    def test_native_half_dispatch(self):
        """The halfword pending dispatcher. The handler
        stubs record their a0 and write a planted absolute
        value back to the stat cell, standing in for the
        register's write-to-acknowledge semantics after the
        dispatcher's complement write. A zero guard reports
        and kicks first; bits 1 and 3 dispatch in order; a
        mask keeping bit 3 out leaves it for the tail
        counter; a stuck raw intersection counts up and,
        past 2048, reports and clears both the counter and
        the stat cell; a ptr_b-masked bit never dispatches
        and the counter just zeroes."""
        a = Asm(BASE)

        def handler(name, base, val_off):
            a.label(name)
            a.li(T9, DATA)
            a.sw(A0, base, T9)
            a.lw(T2, base + 4, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, base + 4, T9)
            a.lw(T2, val_off, T9); a.nop(); a.sh(T2, 0x150, T9)
            a.jr(RA); a.nop()

        handler("h1", 0x60, 0x158)
        handler("h3", 0x70, 0x15C)
        self._record_stub(a, "kick", 0x80, 0xC0)
        self._record_stub(a, "report", 0x90, 0xC4)
        a.label("hdisp"); a.jr(RA); a.nop()                 # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x180

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        def case(guard, mask, stata, statb, counter, report_snap=False):
            nonlocal out
            plant(0x100, guard)                             # guard | state halfwords
            plant(0x130, mask)                              # the block mask
            plant(0x150, stata)
            plant(0x154, statb)
            plant(0x148, counter)
            a.jal("hdisp"); a.nop()
            for off in (0x100, 0x150, 0x148):
                a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4
            if report_snap:
                for off in (0x90, 0x94, 0x98):
                    a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4

        for name, off in (("kick", 0x40), ("report", 0x44)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)
        plant(0x140, DATA + 0x150)                          # ptr_a -> stat cell
        plant(0x144, DATA + 0x154)                          # ptr_b -> mask cell
        plant(0x158, 0x0008)                                # h1 leaves bit 3 pending
        plant(0x15C, 0x0000)                                # h3 drains it
        a.li(T1, a.labels["h1"]); a.sw(T1, 0x108, S0)       # handler table
        a.li(T1, a.labels["h3"]); a.sw(T1, 0x110, S0)
        case(0, 0xFFFF, 0, 0xFFFF, 7, report_snap=True)     # guard zero: report + kick
        case(1, 0xFFFF, 0x000A, 0xFFFF, 7)                  # bits 1 and 3 dispatch
        case(1, 0x0002, 0x000A, 0xFFFF, 5)                  # bit 3 masked out, counts
        case(1, 0, 0x0004, 0xFFFF, 5)                       # no dispatch, counts
        case(1, 0, 0x0004, 0xFFFF, 2049)                    # stuck: report and clear
        case(1, 0xFFFF, 0x0002, 0xFFFD, 3)                  # ptr_b masks the bit
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "halfdispatch",
            overrides={"hdisp": "harness_etc_half_dispatch"},
            roots=["h1", "h3", "kick", "report"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x180 + 4 * i) for i in range(21)],
                         [0, 0, 0, 0xA001, 0, 0xE3,
                          1, 0, 0,
                          1, 8, 6,
                          1, 4, 6,
                          1, 0, 0,
                          1, 2, 0])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual([word(0x60), word(0x64)], [0xA, 2])
        self.assertEqual([word(0x70), word(0x74)], [0xA, 1])
        self.assertEqual([word(0x88), word(0x8C)], [0xE2, 7])
        self.assertEqual(got(0x90), [0xA002, 4, 0xE4, 2])

    def test_native_state_claim(self):
        """The state claim driver. A nonzero state word
        reports busy and answers -1; a nonzero open answer
        answers 0 with the mask bit for the old field set.
        The claim arm plants 2, clears the next words and
        keeps the code; the claim and report stubs set the
        done word (as the real machinery would) so the
        open-coded sync copies the result word and clears
        it. Results 7 and 9 answer, 0 answers as 5, a steady
        2 retries four attempts, and a 3 retries at once
        (the step stub flips the result to 7 after the first
        pass). The both-words-zero sync skip needs a callee
        to zero the state word mid-drive and is not
        exercised."""
        a = Asm(BASE)

        def stub_store(name, base, answer_off, store_off, value_off):
            a.label(name)
            a.li(T9, DATA)
            a.lw(T2, base + 12, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, base + 12, T9)
            a.sw(A0, base, T9); a.sw(A1, base + 4, T9); a.sw(RA, base + 8, T9)
            a.lw(T2, value_off, T9); a.nop(); a.sw(T2, store_off, T9)
            a.lw(V0, answer_off, T9); a.jr(RA); a.nop()

        stub_store("report", 0x60, 0xC0, 0x108, 0x158)      # sets the done word
        self._record_stub(a, "format", 0x70, 0xC4)
        self._record_stub(a, "copy", 0x80, 0xC8)
        a.label("open")                                     # records, answers, maybe sets state
        a.li(T9, DATA)
        a.lw(T2, 0x9C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x9C, T9)
        a.sw(A0, 0x90, T9); a.sw(A1, 0x94, T9); a.sw(RA, 0x98, T9)
        a.lw(T2, 0x15C, T9); a.nop()
        a.beq(T2, ZERO, "open_done"); a.nop()
        a.sw(T2, 0x100, T9)
        a.label("open_done")
        a.lw(V0, 0xCC, T9); a.jr(RA); a.nop()
        a.label("step")                                     # records, answers, maybe flips
        a.li(T9, DATA)
        a.lw(T2, 0xAC, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0xAC, T9)
        a.sw(A0, 0xA0, T9); a.sw(A1, 0xA4, T9); a.sw(RA, 0xA8, T9)
        a.lw(T3, 0x160, T9); a.nop()
        a.bne(T2, T3, "step_done2"); a.nop()
        a.lw(T3, 0x164, T9); a.nop(); a.sw(T3, 0x14C, T9)
        a.label("step_done2")
        a.lw(V0, 0xD0, T9); a.jr(RA); a.nop()
        stub_store("claim", 0xB0, 0xD4, 0x108, 0x158)       # sets the done word
        a.label("sclaim"); a.jr(RA); a.nop()                # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x180

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        def case(plants, snaps):
            nonlocal out
            for off, v in plants:
                plant(off, v)
            a.li(A0, 0x11); a.li(A1, 0x22)
            a.jal("sclaim"); a.nop()
            a.sw(V0, out, S0); out += 4
            for off in snaps:
                a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4

        for name, off in (("report", 0x40), ("format", 0x44), ("copy", 0x48),
                          ("open", 0x4C), ("step", 0x50), ("claim", 0x54)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)
        plant(0xD0, 0x51)                                   # the step answer (kept word)
        plant(0x158, 1)                                     # the done value stubs plant
        case([(0x100, 3)], [0x60, 0x68])                    # busy
        case([(0x100, 0), (0x10C, 3), (0xFC, 0), (0xCC, 9), (0x15C, 0)], [0xFC, 0x10C])
        case([(0x100, 0), (0x104, 0xEE), (0x108, 0xEE), (0x10C, 3), (0xFC, 0),
              (0xCC, 0), (0x14C, 7)], [0x100, 0x104, 0x108, 0x10C, 0x154, 0xFC])
        case([(0x100, 0), (0x108, 1), (0x15C, 5), (0x14C, 9)], [0x100, 0x108])
        case([(0x100, 0), (0x15C, 0), (0x14C, 0)], [0x100])  # result 0 as 5
        case([(0x100, 0), (0x14C, 2)], [])                  # four attempts on 2
        plant(0x164, 7)
        a.lw(T1, 0xAC, S0); a.nop(); a.addiu(T1, T1, 2); a.sw(T1, 0x160, S0)
        case([(0x100, 0), (0x14C, 3)], [])                  # 3 retries into 7
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "stateclaim",
            overrides={"sclaim": "harness_etc_state_claim"},
            roots=["report", "format", "copy", "open", "step", "claim"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x180 + 4 * i) for i in range(20)],
                         [0xFFFFFFFF, 0xA001, 0xE1,
                          0, 8, 3,
                          7, 2, 0, 0, 0x11, 0x51, 8,
                          9, 5, 0,
                          5, 2,
                          2,
                          7])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual([word(0x60), word(0x68), word(0x6C)], [0xA002, 0xE2, 6])
        self.assertEqual([word(0x70), word(0x78), word(0x7C)], [0x11, 0xE3, 6])
        self.assertEqual(word(0x74), word(0x80))            # the frame buffer both ways
        self.assertEqual(got(0x80)[1:], [0x22, 0xE4, 6])
        self.assertEqual([word(0x98), word(0x9C)], [0xE5, 10])
        self.assertEqual(got(0xA0), [0x51, 0x22, 0xE7, 18])
        self.assertEqual([word(0xB0), word(0xB8), word(0xBC)], [0xB001, 0xE8, 4])

    def test_native_code_step(self):
        """The code-step driver. Negative and other codes
        answer 0 untouched; code 0 clears the kept and
        counter words and counts up through 10 to 11 (as
        does a direct 10, without the clears). At 11 a zero
        probe answers 0; next answers sub-dispatch: 4
        finishes on 4, 3 and -1 clear the field's mask bit
        and finish on the kept word, 0 finishes on a planted
        4 while the mask bit is clear and on the kept 0
        while it is set, 1 and 2 count up and retry at code
        10 below five, and an exhausted counter takes the
        mask-clear finish."""
        a = Asm(BASE)
        self._record_stub(a, "mid", 0x60, 0xC0)
        self._record_stub(a, "step", 0x70, 0xC4)
        self._record_stub(a, "probe", 0x80, 0xC8)
        self._record_stub(a, "nexts", 0x90, 0xCC)
        self._record_stub(a, "finish", 0xA0, 0xD0)
        a.label("cstep"); a.jr(RA); a.nop()                 # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x120

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        def case(plants, snaps):
            nonlocal out
            for off, v in plants:
                plant(off, v)
            a.li(A0, DATA + 0x110)
            a.jal("cstep"); a.nop()
            a.sw(V0, out, S0); out += 4
            for off in snaps:
                a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4

        for name, off in (("mid", 0x40), ("step", 0x44), ("probe", 0x48),
                          ("nexts", 0x4C), ("finish", 0x50)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)
        plant(0xD0, 0x77)                                   # the finish answer
        case([(0x110, -3)], [0x110])                        # negative code
        case([(0x110, 7)], [0x110])                         # other code
        case([(0x110, 0), (0x100, 0xEE), (0x104, 0xEE), (0x108, 0x33)],
             [0x110, 0x100, 0x104])                         # 0 clears, counts to 11
        case([(0x110, 10), (0x100, 0xEE), (0x104, 0xEE)], [0x110, 0x100, 0x104])
        case([(0x110, 11), (0xC8, 0)], [0x110])             # probe says not yet
        case([(0x110, 11), (0xC8, 1), (0xCC, 4), (0x114, 0xEE)],
             [0x110, 0x114, 0x100])                         # finish on 4
        case([(0x110, 11), (0xCC, 3), (0x108, 3), (0x10C, 0xFF), (0x114, 0xEE)],
             [0x110, 0x10C, 0x114])                         # 3: clear-mask finish
        case([(0x110, 11), (0xCC, 0), (0x10C, 0)], [0x110, 0x100, 0xA0])
        case([(0x110, 11), (0x10C, 0x8)], [0x110, 0x100, 0xA0])
        case([(0x110, 11), (0xCC, 1), (0x104, 3)], [0x110, 0x104])
        case([(0x110, 11), (0xCC, 2), (0x104, 4), (0x10C, 0xFF)],
             [0x110, 0x104, 0x10C])                         # exhausted counter
        case([(0x110, 11), (0xCC, -1), (0x10C, 0xFF)], [0x110, 0x10C])
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "codestep",
            overrides={"cstep": "harness_etc_code_step"},
            roots=["mid", "step", "probe", "nexts", "finish"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x120 + 4 * i) for i in range(40)],
                         [0, 0xFFFFFFFD,
                          0, 7,
                          0, 11, 0, 0,
                          0, 11, 0xEE, 0xEE,
                          0, 11,
                          1, 11, 0x77, 4,
                          1, 11, 0xF7, 0x77,
                          1, 11, 4, 4,
                          1, 11, 0, 0,
                          0, 10, 4,
                          1, 11, 5, 0xF7,
                          1, 11, 0xF7])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual(got(0x60)[2:], [0xE1, 2])
        self.assertEqual([word(0x70), word(0x78), word(0x7C)], [0x33, 0xE2, 2])
        self.assertEqual([word(0x88), word(0x8C)], [0xE3, 8])
        self.assertEqual([word(0x98), word(0x9C)], [0xE4, 7])
        self.assertEqual([word(0xA0), word(0xA8), word(0xAC)], [0xFFFFFFFF, 0xE7, 6])

    def test_native_state_drive(self):
        """The state drive driver. A nonzero state word
        reports busy and answers -1. A nonnegative first
        open closes on its answer and answers 6; a negative
        first open followed by a nonnegative loop open
        closes and answers 0 (the open stub flips its answer
        cell after the first call). The claim arm, the
        block-report arm (the open stub raising the state
        word), result 9, result 0 answering 7, the four
        attempts on result 2 and the 3-retry into 9 follow,
        with the claim and report stubs setting the done
        word as the real machinery would."""
        a = Asm(BASE)

        def stub_store(name, base, answer_off, store_off, value_off):
            a.label(name)
            a.li(T9, DATA)
            a.lw(T2, base + 12, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, base + 12, T9)
            a.sw(A0, base, T9); a.sw(A1, base + 4, T9); a.sw(RA, base + 8, T9)
            a.lw(T2, value_off, T9); a.nop(); a.sw(T2, store_off, T9)
            a.lw(V0, answer_off, T9); a.jr(RA); a.nop()

        stub_store("report", 0x60, 0xC0, 0x108, 0x158)      # sets the done word
        self._record_stub(a, "format", 0x70, 0xC4)
        self._record_stub(a, "copy", 0x80, 0xC8)
        a.label("open")                                     # records, sequences, maybe sets state
        a.li(T9, DATA)
        a.lw(T2, 0x9C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x9C, T9)
        a.sw(A0, 0x90, T9); a.sw(A1, 0x94, T9); a.sw(RA, 0x98, T9)
        a.lw(V0, 0xCC, T9); a.nop()
        a.lw(T3, 0x160, T9); a.nop()
        a.bne(T2, T3, "open_nf2"); a.nop()
        a.lw(T3, 0x164, T9); a.nop(); a.sw(T3, 0xCC, T9)    # next answer flip
        a.label("open_nf2")
        a.lw(T3, 0x168, T9); a.nop()
        a.beq(T3, ZERO, "open_done2"); a.nop()
        a.sw(T3, 0x100, T9)                                 # raise the state word
        a.label("open_done2")
        a.jr(RA); a.nop()
        a.label("step")                                     # records, answers, maybe flips
        a.li(T9, DATA)
        a.lw(T2, 0xAC, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0xAC, T9)
        a.sw(A0, 0xA0, T9); a.sw(A1, 0xA4, T9); a.sw(RA, 0xA8, T9)
        a.lw(T3, 0x170, T9); a.nop()
        a.bne(T2, T3, "step_done3"); a.nop()
        a.lw(T3, 0x174, T9); a.nop(); a.sw(T3, 0x14C, T9)   # next result flip
        a.label("step_done3")
        a.lw(V0, 0xD0, T9); a.jr(RA); a.nop()
        stub_store("claim", 0xB0, 0xD4, 0x108, 0x158)       # sets the done word
        self._record_stub(a, "close", 0xE0, 0xD8)
        a.label("sdrive"); a.jr(RA); a.nop()                # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        out = 0x180

        def plant(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        def case(plants, snaps):
            nonlocal out
            for off, v in plants:
                plant(off, v)
            a.li(A0, 0x11); a.li(A1, 0x22); a.li(A2, 0x33)
            a.jal("sdrive"); a.nop()
            a.sw(V0, out, S0); out += 4
            for off in snaps:
                a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0); out += 4

        for name, off in (("report", 0x40), ("format", 0x44), ("copy", 0x48),
                          ("open", 0x4C), ("step", 0x50), ("claim", 0x54), ("close", 0x58)):
            a.li(T1, a.labels[name]); a.sw(T1, off, S0)
        plant(0xD0, 0x51)                                   # the step answer (kept word)
        plant(0x158, 1)                                     # the done value stubs plant
        case([(0x100, 3)], [0x60, 0x68])                    # busy
        case([(0x100, 0), (0x10C, 3), (0xFC, 0), (0xCC, 0x44)], [0xFC])
        plant(0x164, 0x55)
        a.lw(T1, 0x9C, S0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x160, S0)
        case([(0x100, 0), (0xCC, -1)], [])                  # loop open closes
        case([(0x100, 0), (0xCC, -1), (0x160, 0), (0x14C, 9)], [0x100, 0x154])
        case([(0x100, 0), (0x14C, 0)], [])                  # result 0 answers 7
        case([(0x100, 0), (0x14C, 2)], [])                  # four attempts on 2
        plant(0x174, 9)
        a.lw(T1, 0xAC, S0); a.nop(); a.addiu(T1, T1, 2); a.sw(T1, 0x170, S0)
        case([(0x100, 0), (0x14C, 3)], [])                  # 3 retries into 9
        case([(0x100, 0), (0x170, 0), (0x168, 5), (0x14C, 9)], [0x100])
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "statedrive",
            overrides={"sdrive": "harness_etc_state_drive"},
            roots=["report", "format", "copy", "open", "step", "claim", "close"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0x180 + 4 * i) for i in range(14)],
                         [0xFFFFFFFF, 0xA001, 0xE1,
                          6, 8,
                          0,
                          9, 2, 0x51,
                          7,
                          2,
                          9,
                          9, 5])
        got = lambda o: [word(o + 4 * i) for i in range(4)]  # noqa: E731
        self.assertEqual([word(0x60), word(0x68), word(0x6C)], [0xA002, 0xE2, 6])
        self.assertEqual(word(0x74), word(0x80))            # the frame buffer both ways
        self.assertEqual([word(0x9C)], [17])
        self.assertEqual(got(0xE0), [0x55, 0x330200, 0xE8, 2])
        self.assertEqual([word(0xA0), word(0xA8), word(0xAC)], [0x51, 0xEA, 18])
        self.assertEqual([word(0xB0), word(0xB8), word(0xBC)], [0xB001, 0xEB, 4])

    def test_native_libcd_position_conversions(self):
        """The native CdPosToInt/CdIntToPos replacements (emitter overrides): BCD minutes,
        seconds and frames to a sector number counting the two-second pregap, and back."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(T0, DATA)
        a.li(T1, 0x56); a.sb(T1, 2, T0)                    # 02:34:56 as three BCD bytes
        a.li(T1, 0x34); a.sb(T1, 1, T0)
        a.li(T1, 0x02); a.sb(T1, 0, T0)
        a.li(A0, DATA); a.jal("pos2int"); a.nop()
        a.li(T0, DATA); a.sw(V0, 16, T0)                   # the sector number
        a.addu(A0, V0, ZERO); a.li(A1, DATA + 32); a.jal("int2pos"); a.nop()
        a.li(T0, DATA); a.sw(V0, 20, T0)                   # the returned pointer
        a.addiu(A0, ZERO, 0); a.li(A1, DATA + 48); a.jal("int2pos"); a.nop()   # sector 0
        a.li(T0, DATA); a.sw(ZERO, 0, T0)                  # 00:00:00
        a.li(A0, DATA); a.jal("pos2int"); a.nop()
        a.li(T0, DATA); a.sw(V0, 24, T0)                   # -150
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("pos2int"); a.jr(RA); a.nop()              # native (tests/harness.c)
        a.label("int2pos"); a.jr(RA); a.nop()
        stop, _, ram = self.run_program(a, "main", "cdpos",
                                        overrides={"pos2int": "harness_pos_to_int",
                                                   "int2pos": "harness_int_to_pos"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        self.assertEqual(word(16), (2 * 60 + 34) * 75 + 56 - 150)
        self.assertEqual(int.from_bytes(ram[20:24], "little"), DATA + 32)
        self.assertEqual(ram[32:35], bytes([0x02, 0x34, 0x56]))
        self.assertEqual(ram[48:51], bytes([0x00, 0x02, 0x00]))
        self.assertEqual(word(24), -150)

    def test_native_libcd_mix(self):
        """The native CdMix (emitter override): writes the volume registers through the
        register-address words and returns 1, leaving the command machinery (index,
        parameter FIFO, responses) exactly as a following Setmode expects to find it."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for i, port in enumerate((0x1F801800, 0x1F801801, 0x1F801802, 0x1F801803)):
            a.li(T1, port); a.sw(T1, 0x70 + 4 * i, S0)     # the layout words
        a.li(T1, 0x40302010); a.sw(T1, 0x60, S0)           # the four volume bytes
        a.li(A0, DATA + 0x60); a.jal("mix"); a.nop()
        a.sw(V0, 0, S0)
        a.lui(T0, 0x1F80)                                  # Setmode must still answer correctly
        a.sb(ZERO, 0x1800, T0)
        a.addiu(T1, ZERO, 0x40); a.sb(T1, 0x1802, T0)
        a.addiu(T1, ZERO, 0x0E); a.sb(T1, 0x1801, T0)
        a.jal("cdwait"); a.nop(); a.sw(V0, 4, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("cdwait")
        a.lui(T0, 0x1F80)
        a.addiu(T1, ZERO, 1); a.sb(T1, 0x1800, T0)
        a.label("cdwait_poll"); a.lbu(T1, 0x1803, T0); a.nop()
        a.andi(T1, T1, 0x1F); a.beq(T1, ZERO, "cdwait_poll"); a.nop()
        a.lbu(V0, 0x1801, T0)
        a.addiu(T1, ZERO, 0x1F); a.sb(T1, 0x1803, T0)
        a.jr(RA); a.nop()
        a.label("mix"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        stop, _, ram = self.run_program(a, "main", "cdmix", overrides={"mix": "harness_cd_mix"})
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        self.assertEqual(word(0), 1)                       # CdMix returns 1
        self.assertEqual(word(4), 0x2)                     # Setmode answered: motor on

    def test_native_libcd_waits(self):
        """The native CD_sync/CD_ready/CD_datasync (emitter overrides) over synthetic
        library state: completion codes and result copies, the immediate answer while
        pending, datasync's busy bit, manual callback dispatch with the index port
        restored, and the timeout. Guest helpers are small stubs in the program."""
        a = Asm(BASE)
        a.label("vsync_stub")                              # returns the counter, then steps it
        a.li(T0, DATA); a.lw(V0, 0x160, T0); a.lw(T1, 0x188, T0); a.nop()
        a.addu(T1, T1, V0); a.sw(T1, 0x160, T0); a.jr(RA); a.nop()
        a.label("irq_stub")
        a.li(T0, DATA); a.lw(V0, 0x164, T0); a.jr(RA); a.nop()
        a.label("poll_stub")                               # reports the bits once, acknowledging them
        a.li(T0, DATA); a.lw(V0, 0x168, T0); a.sw(ZERO, 0x168, T0)
        a.lui(T1, 0x1F80); a.addiu(T2, ZERO, 2); a.sb(T2, 0x1800, T1)   # disturbs the index
        a.jr(RA); a.nop()
        a.label("reset_stub")
        a.li(T0, DATA); a.lw(T1, 0x16C, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x16C, T0)
        a.jr(RA); a.nop()
        a.label("data_cb")
        a.li(T0, DATA); a.sw(A0, 0x170, T0); a.sw(A1, 0x174, T0)
        a.lw(T1, 0x180, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x180, T0); a.jr(RA); a.nop()
        a.label("sync_cb")
        a.li(T0, DATA); a.sw(A0, 0x178, T0); a.sw(A1, 0x17C, T0)
        a.lw(T1, 0x184, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x184, T0); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA); a.sw(SP, 0x24, S0)                 # stack pointer before
        a.li(T1, 0x1F801800); a.sw(T1, 0x138, S0)          # port0 word
        a.li(T1, DATA + 0x140); a.sw(T1, 0x13C, S0)        # busy word points at a RAM word
        for slot, stub in ((0x150, "vsync_stub"), (0x154, "irq_stub"), (0x158, "poll_stub"),
                           (0x15C, "reset_stub"), (0x130, "data_cb"), (0x134, "sync_cb")):
            a.li(T1, a.labels[stub]); a.sw(T1, slot, S0)
        a.li(T1, 0x04030201); a.sw(T1, 0x108, S0)          # three 8-byte result blocks
        a.li(T1, 0x08070605); a.sw(T1, 0x10C, S0)
        a.li(T1, 0x14131211); a.sw(T1, 0x110, S0)
        a.li(T1, 0x18171615); a.sw(T1, 0x114, S0)
        a.li(T1, 0x24232221); a.sw(T1, 0x118, S0)
        a.li(T1, 0x28272625); a.sw(T1, 0x11C, S0)
        a.addiu(T1, ZERO, 5); a.sb(T1, 0x100, S0)          # command finished with code 5
        a.addiu(A0, ZERO, 1); a.li(A1, DATA + 0x190); a.jal("sync"); a.nop(); a.sw(V0, 0, S0)
        a.lbu(T1, 0x100, S0); a.nop(); a.sw(T1, 0x2C, S0)  # the byte it leaves behind
        a.lw(T1, 0x120, S0); a.nop(); a.sw(T1, 0x38, S0)   # deadline block snapshot
        a.lw(T1, 0x124, S0); a.nop(); a.sw(T1, 0x3C, S0)
        a.lw(T1, 0x128, S0); a.nop(); a.sw(T1, 0x40, S0)
        a.addiu(T1, ZERO, 1); a.sb(T1, 0x100, S0)          # still pending
        a.addiu(A0, ZERO, 1); a.li(A1, DATA + 0x190); a.jal("sync"); a.nop(); a.sw(V0, 4, S0)
        a.lbu(T1, 0x100, S0); a.nop(); a.sw(T1, 0x34, S0)
        a.addiu(T1, ZERO, 3); a.sb(T1, 0x101, S0)          # both data codes set
        a.addiu(T1, ZERO, 7); a.sb(T1, 0x102, S0)
        a.addiu(A0, ZERO, 1); a.li(A1, DATA + 0x1A0); a.jal("ready"); a.nop(); a.sw(V0, 8, S0)
        a.lw(T1, 0x100, S0); a.nop(); a.sw(T1, 0x30, S0)   # end byte cleared, ready byte kept
        a.addiu(A0, ZERO, 1); a.li(A1, DATA + 0x1A8); a.jal("ready"); a.nop(); a.sw(V0, 0xC, S0)
        a.li(T1, 0x01000000); a.sw(T1, 0x140, S0)          # DMA busy
        a.addiu(A0, ZERO, 1); a.jal("datasync"); a.nop(); a.sw(V0, 0x10, S0)
        a.sw(ZERO, 0x140, S0)
        a.addiu(A0, ZERO, 1); a.jal("datasync"); a.nop(); a.sw(V0, 0x14, S0)
        a.lui(T0, 0x1F80); a.addiu(T1, ZERO, 1); a.sb(T1, 0x1800, T0)   # index 1
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x164, S0)          # interrupts not delivering
        a.addiu(T1, ZERO, 6); a.sw(T1, 0x168, S0)          # both callback bits
        a.sb(ZERO, 0x100, S0)
        a.addiu(T1, ZERO, 0x2A); a.sb(T1, 0x101, S0)
        a.addiu(A0, ZERO, 1); a.li(A1, DATA + 0x190); a.jal("sync"); a.nop(); a.sw(V0, 0x18, S0)
        a.lui(T0, 0x1F80); a.lbu(T1, 0x1800, T0); a.nop(); a.andi(T1, T1, 3); a.sw(T1, 0x1C, S0)
        a.sw(ZERO, 0x164, S0)
        a.addiu(T1, ZERO, 500); a.sw(T1, 0x188, S0)        # vblanks run past the deadline
        a.addiu(A0, ZERO, 0); a.li(A1, DATA + 0x190); a.jal("sync"); a.nop(); a.sw(V0, 0x20, S0)
        a.sw(SP, 0x28, S0)                                 # stack pointer after
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("sync"); a.jr(RA); a.nop()                 # native (tests/harness.c)
        a.label("ready"); a.jr(RA); a.nop()
        a.label("datasync"); a.jr(RA); a.nop()
        stop, _, ram = self.run_program(
            a, "main", "cdwaits",
            overrides={"sync": "harness_cd_sync", "ready": "harness_cd_ready",
                       "datasync": "harness_cd_datasync"},
            roots=["vsync_stub", "irq_stub", "poll_stub", "reset_stub", "data_cb", "sync_cb"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0), 5)                       # the finished command's code
        self.assertEqual(ram[0x190:0x198], bytes(range(1, 9)))
        self.assertEqual(word(0x2C), 2)                    # sync leaves 2 in the byte
        self.assertEqual((word(0x38), word(0x3C)), (960, 1))   # deadline, one pass counted
        self.assertEqual(uword(0x40), DATA + 0x200)        # CD_sync's reason
        self.assertEqual((word(4), word(0x34)), (0, 1))    # pending: 0 at once, byte kept
        self.assertEqual(word(8), 7)                       # data-end wins over data-ready
        self.assertEqual(ram[0x1A0:0x1A8], bytes(range(0x21, 0x29)))
        self.assertEqual(ram[0x30:0x33], bytes([1, 3, 0]))     # end cleared, ready kept
        self.assertEqual(word(0xC), 3)
        self.assertEqual(ram[0x1A8:0x1B0], bytes(range(0x11, 0x19)))
        self.assertEqual((word(0x10), word(0x14)), (1, 0))     # datasync busy, then idle
        self.assertEqual(word(0x18), 0)                    # dispatch ran, still pending
        self.assertEqual((word(0x180), word(0x170)), (1, 0x2A))   # data callback, code byte
        self.assertEqual(uword(0x174), DATA + 0x110)       # its result block
        self.assertEqual((word(0x184), word(0x178)), (1, 0))      # sync callback
        self.assertEqual(uword(0x17C), DATA + 0x108)
        self.assertEqual(word(0x1C), 1)                    # index port restored
        self.assertEqual((word(0x20), word(0x16C)), (-1, 1))      # timeout, reset ran once
        self.assertEqual(word(0x24), word(0x28))           # stack pointer preserved

    def test_native_libcd_cw(self):
        """The native CD_cw (emitter override) over synthetic library state and RAM
        ports: -2 when parameters are missing (nothing sent), the Setloc save and
        second-response clear, index/parameters/command writes, the wait for the
        answer with its result copy, -1 on code 5, and the no-wait answer."""
        a = Asm(BASE)
        a.label("vsync_stub")                              # steps the counter; completes at a target
        a.li(T0, DATA); a.lw(V0, 0x160, T0); a.lw(T1, 0x188, T0); a.nop()
        a.addu(T1, T1, V0); a.sw(T1, 0x160, T0)
        a.lw(T2, 0x1DC, T0); a.nop(); a.beq(T2, ZERO, "vs_done"); a.nop()
        a.slt(T3, T1, T2); a.bne(T3, ZERO, "vs_done"); a.nop()
        a.lbu(T2, 0x1E0, T0); a.nop(); a.sb(T2, 0x100, T0)
        a.label("vs_done"); a.jr(RA); a.nop()
        a.label("irq_stub")
        a.li(T0, DATA); a.lw(V0, 0x164, T0); a.jr(RA); a.nop()
        a.label("poll_stub")
        a.li(T0, DATA); a.lw(V0, 0x168, T0); a.jr(RA); a.nop()
        a.label("reset_stub")
        a.li(T0, DATA); a.lw(T1, 0x16C, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x16C, T0)
        a.jr(RA); a.nop()
        a.label("sync_stub")                               # the drain: counts, answers 2
        a.li(T0, DATA); a.lw(T1, 0x1D8, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1D8, T0)
        a.addiu(V0, ZERO, 2); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, stub in ((0x150, "vsync_stub"), (0x154, "irq_stub"), (0x158, "poll_stub"),
                           (0x15C, "reset_stub"), (0x1D4, "sync_stub")):
            a.li(T1, a.labels[stub]); a.sw(T1, slot, S0)
        a.li(T1, DATA + 0x1C8); a.sw(T1, 0x138, S0)        # port words point at RAM bytes
        a.li(T1, DATA + 0x1C9); a.sw(T1, 0x1CC, S0)
        a.li(T1, DATA + 0x1CA); a.sw(T1, 0x1D0, S0)
        a.li(T1, 0xFFFFFFFF); a.sw(T1, 0x1C8, S0)          # port sentinels
        a.addiu(T1, ZERO, 3); a.sw(T1, 0x300 + 36, S0)     # parameter counts: cmd 9 takes 3
        a.addiu(T1, ZERO, 4); a.sw(T1, 0x300 + 8, S0)      # Setloc 4
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x300 + 56, S0)     # Setmode 1
        a.sw(T1, 0x3A0 + 8, S0)                            # Setloc has a second response
        a.li(T1, 0x24232221); a.sw(T1, 0x108, S0)          # the response block
        a.li(T1, 0x28272625); a.sw(T1, 0x10C, S0)
        a.li(T1, 0x04030201); a.sw(T1, 0x1E4, S0)          # parameters 01 02 03 04
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x188, S0)          # vblank step
        a.addiu(T1, ZERO, 2); a.sb(T1, 0x1E0, S0)          # completion code (changed later)
        a.addiu(A0, ZERO, 9); a.addiu(A1, ZERO, 0); a.li(A2, DATA + 0x1E8)
        a.addiu(A3, ZERO, 0); a.jal("cw"); a.nop(); a.sw(V0, 0, S0)     # missing parameters
        a.lw(T1, 0x1D8, S0); a.nop(); a.sw(T1, 0x18, S0)   # drain calls so far
        a.lw(T1, 0x1C8, S0); a.nop(); a.sw(T1, 0x1C, S0)   # ports so far
        a.addiu(T1, ZERO, 9); a.sb(T1, 0x100, S0)          # stale codes to be cleared
        a.addiu(T1, ZERO, 8); a.sb(T1, 0x101, S0)
        a.addiu(T1, ZERO, 4); a.sw(T1, 0x1DC, S0)          # complete at counter 4
        a.addiu(A0, ZERO, 2); a.li(A1, DATA + 0x1E4); a.li(A2, DATA + 0x1E8)
        a.addiu(A3, ZERO, 0); a.jal("cw"); a.nop(); a.sw(V0, 4, S0)     # Setloc
        a.lw(T1, 0x128, S0); a.nop(); a.sw(T1, 0x10, S0)   # deadline reason
        a.lbu(T1, 0x101, S0); a.nop(); a.sw(T1, 0x14, S0)  # second code after
        a.lbu(T1, 0x1C5, S0); a.nop(); a.sw(T1, 0x20, S0)  # last command
        a.addiu(T1, ZERO, 5); a.sb(T1, 0x1E0, S0)          # fail the next one
        a.addiu(T1, ZERO, 7); a.sw(T1, 0x1DC, S0)
        a.addiu(T1, ZERO, 0x40); a.sb(T1, 0x1E4, S0)
        a.addiu(A0, ZERO, 14); a.li(A1, DATA + 0x1E4); a.li(A2, DATA + 0x1E8)
        a.addiu(A3, ZERO, 0); a.jal("cw"); a.nop(); a.sw(V0, 8, S0)     # Setmode, code 5
        a.sw(ZERO, 0x1DC, S0)                              # nothing completes now
        a.addiu(T1, ZERO, 7); a.sb(T1, 0x100, S0)
        a.addiu(A0, ZERO, 9); a.li(A1, DATA + 0x1E4); a.li(A2, DATA + 0x1E8)
        a.addiu(A3, ZERO, 1); a.jal("cw"); a.nop(); a.sw(V0, 0xC, S0)   # no wait
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("cw"); a.jr(RA); a.nop()                   # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdcw", overrides={"cw": "harness_cd_cw"},
            roots=["vsync_stub", "irq_stub", "poll_stub", "reset_stub", "sync_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0), -2)                      # parameters missing
        self.assertEqual(word(0x18), 0)                    # the drain was not called
        self.assertEqual(uword(0x1C), 0xFFFFFFFF)          # and nothing was sent
        self.assertEqual(word(4), 0)                       # Setloc answered
        self.assertEqual(ram[0x1C0:0x1C4], bytes([1, 2, 3, 4]))   # its parameters saved
        self.assertEqual(word(0x14), 0)                    # second code cleared
        self.assertEqual(ram[0x1E8:0x1F0], bytes(range(0x21, 0x29)))   # response copied
        self.assertEqual(uword(0x10), DATA + 0x1F4)        # CD_cw's reason
        self.assertEqual(word(0x20), 2)                    # last command
        self.assertEqual(word(8), -1)                      # code 5 fails
        self.assertEqual(ram[0x1C4], 0x40)                 # mode byte saved
        self.assertEqual(word(0xC), 0)                     # no-wait answers 0
        self.assertEqual(ram[0x100], 0)                    # code cleared, never completed
        self.assertEqual((ram[0x1C8], ram[0x1C9], ram[0x1CA]), (0, 9, 3))   # index, command, last param
        self.assertEqual(word(0x1D8), 3)                   # one drain per sent command

    def test_native_libcd_control(self):
        """The native CdControl sends (emitter overrides) over a CD_cw stub that logs
        its arguments and fails on request: the Getstat and Setloc pre-sends and when
        they are skipped, the callback held off and restored, four tries then 0, the
        no-result form's dropped result and no-wait send, and the blocking form's
        CD_sync answer."""
        a = Asm(BASE)
        a.label("cw_stub")                                 # logs a0/a2/a3, fails while asked to
        a.li(T0, DATA); a.lw(T1, 0x190, T0); a.nop()
        a.addiu(T2, T0, 0x194); a.addu(T2, T2, T1); a.sb(A0, 0, T2)
        a.addiu(T2, T0, 0x170); a.addu(T2, T2, T1); a.sb(A2, 0, T2)
        a.addiu(T2, T0, 0x1AC); a.addu(T2, T2, T1); a.sb(A3, 0, T2)
        a.addiu(T1, T1, 1); a.sw(T1, 0x190, T0)
        a.lw(T1, 0x1C4, T0); a.nop(); a.beq(T1, ZERO, "cw_ok"); a.nop()
        a.addiu(T1, T1, -1); a.sw(T1, 0x1C4, T0); a.addiu(V0, ZERO, -1); a.jr(RA); a.nop()
        a.label("cw_ok"); a.addu(V0, ZERO, ZERO); a.jr(RA); a.nop()
        a.label("sync_stub")                               # counts, answers the word at 0x1C8
        a.li(T0, DATA); a.lw(T1, 0x1CC, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1CC, T0)
        a.lw(V0, 0x1C8, T0); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["cw_stub"]); a.sw(T1, 0x1E0, S0)
        a.li(T1, a.labels["sync_stub"]); a.sw(T1, 0x1E4, S0)
        a.li(T1, 0xCA11); a.sw(T1, 0x134, S0)              # the registered command callback
        a.addiu(T1, ZERO, 0x10); a.sb(T1, 0x1F0, S0)       # status asks for Getstat first
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x300 + 84, S0)     # command 0x15 wants a Setloc first

        def call(form, cmd, out):
            a.addiu(A0, ZERO, cmd); a.li(A1, DATA + 0x1D0); a.li(A2, DATA + 0x1D4)
            a.jal(form); a.nop(); a.sw(V0, out, S0)

        call("ctl", 0x15, 0)                               # Getstat, Setloc, command
        a.lw(T1, 0x134, S0); a.nop(); a.sw(T1, 0x20, S0)   # callback after
        call("ctl", 1, 4)                                  # Getstat itself: no pre-sends
        a.sb(ZERO, 0x1F0, S0)                              # status clear now
        call("ctl", 0x15, 8)                               # Setloc, command
        a.addiu(T1, ZERO, 10); a.sw(T1, 0x1C4, S0)         # CD_cw keeps failing
        call("ctl", 0x15, 0xC)                             # four tries, then 0
        a.lw(T1, 0x134, S0); a.nop(); a.sw(T1, 0x24, S0)   # callback after giving up
        a.sw(ZERO, 0x1C4, S0)
        a.addiu(T1, ZERO, 0x10); a.sb(T1, 0x1F0, S0)
        call("ctln", 0x15, 0x10)                           # no-result form
        a.sb(ZERO, 0x1F0, S0)
        a.addiu(T1, ZERO, 2); a.sw(T1, 0x1C8, S0)          # CD_sync will say 2
        call("ctlb", 0x15, 0x14)                           # blocking form
        a.addiu(T1, ZERO, 5); a.sw(T1, 0x1C8, S0)          # CD_sync will say 5
        call("ctlb", 0x15, 0x18)
        a.addiu(T1, ZERO, 10); a.sw(T1, 0x1C4, S0)         # sends fail again
        call("ctlb", 0x15, 0x1C)                           # blocking give-up: no sync
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("ctl"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("ctln"); a.jr(RA); a.nop()
        a.label("ctlb"); a.jr(RA); a.nop()
        stop, _, ram = self.run_program(
            a, "main", "cdctl",
            overrides={"ctl": "harness_cd_control", "ctln": "harness_cd_control_no_result",
                       "ctlb": "harness_cd_control_blocking"},
            roots=["cw_stub", "sync_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        n = word(0x190)
        self.assertEqual(ram[0x194:0x194 + n],
                         bytes([1, 2, 0x15, 1, 2, 0x15, 2, 2, 2, 2, 1, 2, 0x15,
                                2, 0x15, 2, 0x15, 2, 2, 2, 2]))            # the sends, in order
        self.assertEqual(ram[0x1AC:0x1AC + n], bytes([0] * 12 + [1] + [0] * 8))  # one no-wait
        a2 = ram[0x170:0x170 + n]
        self.assertEqual(a2[10:13], bytes(3))              # no-result drops the result pointer
        self.assertEqual(a2[2], 0xD4)                      # plain passes it through (log 0 is Getstat)
        self.assertEqual([word(o) for o in (0, 4, 8, 0xC, 0x10, 0x14, 0x18, 0x1C)],
                         [1, 1, 1, 0, 1, 1, 0, 0])
        self.assertEqual((word(0x20), word(0x24)), (0xCA11, 0xCA11))   # callback restored
        self.assertEqual(word(0x1CC), 2)                   # CD_sync only on sent blockings

    def test_native_libcd_cd_init(self):
        """The native CD_init (emitter override): clears the library state, installs
        the handler through the guest helpers, acknowledges a pending interrupt on
        the real CD model, primes COM_DELAY and the result codes, then Getstat (twice
        while the status bit is set by the install stub), Init, Demute and CD_sync
        through a recording CD_cw stub; a failing Init answers -1 at once."""
        a = Asm(BASE)
        a.label("enter_stub")
        a.li(T0, DATA); a.lw(T1, 0x1A4, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1A4, T0)
        a.jr(RA); a.nop()
        a.label("install_stub")                            # records (2, handler); revives the status bit
        a.li(T0, DATA); a.sw(A0, 0x1A8, T0); a.sw(A1, 0x1AC, T0)
        a.lw(T1, 0x1B0, T0); a.nop(); a.beq(T1, ZERO, "inst_done"); a.nop()
        a.addiu(T1, ZERO, 0x10); a.sb(T1, 0x1F8, T0)
        a.label("inst_done"); a.jr(RA); a.nop()
        a.label("cw_stub")                                 # logs commands; fails the named one
        a.li(T0, DATA); a.lw(T1, 0x190, T0); a.nop()
        a.addiu(T2, T0, 0x194); a.addu(T2, T2, T1); a.sb(A0, 0, T2)
        a.addiu(T1, T1, 1); a.sw(T1, 0x190, T0)
        a.lw(T1, 0x1B4, T0); a.nop(); a.bne(A0, T1, "cw_ok"); a.nop()
        a.addiu(V0, ZERO, -1); a.jr(RA); a.nop()
        a.label("cw_ok"); a.addu(V0, ZERO, ZERO); a.jr(RA); a.nop()
        a.label("sync_stub")
        a.li(T0, DATA); a.lw(T1, 0x1BC, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1BC, T0)
        a.lw(V0, 0x1C8, T0); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, stub in ((0x1D8, "enter_stub"), (0x1DC, "install_stub"),
                           (0x1E0, "cw_stub"), (0x1D4, "sync_stub")):
            a.li(T1, a.labels[stub]); a.sw(T1, slot, S0)
        a.li(T1, 0x1F801800); a.sw(T1, 0x138, S0)          # real CD ports through the words
        a.li(T1, 0x1F801801); a.sw(T1, 0x1CC, S0)
        a.li(T1, 0x1F801802); a.sw(T1, 0x1D0, S0)
        a.li(T1, 0x1F801803); a.sw(T1, 0x1EC, S0)
        a.li(T1, 0x1F801020); a.sw(T1, 0x1E4, S0)
        a.li(T1, 0xCA11); a.sw(T1, 0x134, S0)              # callbacks and saved bytes to clear
        a.li(T1, 0xCA12); a.sw(T1, 0x130, S0)
        a.addiu(T1, ZERO, 0x66); a.sb(T1, 0x1C4, S0)
        a.addiu(T1, ZERO, 0x77); a.sb(T1, 0x1C5, S0)
        a.li(T1, 0xFFFFFFFF); a.sw(T1, 0x1E8, S0)
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x1B0, S0)          # install revives the status bit
        a.addiu(T1, ZERO, 0xFF); a.sw(T1, 0x1B4, S0)       # no command fails yet
        a.addiu(T1, ZERO, 2); a.sw(T1, 0x1C8, S0)          # CD_sync will say 2
        a.lui(T0, 0x1F80)                                  # raise a pending CD interrupt
        a.sb(ZERO, 0x1800, T0)
        a.addiu(T1, ZERO, 1); a.sb(T1, 0x1801, T0)
        a.sb(T1, 0x1800, T0)                               # index 1: watch the interrupt flags
        a.label("pend"); a.lbu(T1, 0x1803, T0); a.nop(); a.andi(T1, T1, 7)
        a.beq(T1, ZERO, "pend"); a.nop()
        a.jal("init"); a.nop(); a.sw(V0, 0, S0)
        a.lui(T0, 0x1F80); a.addiu(T1, ZERO, 1); a.sb(T1, 0x1800, T0)
        a.lbu(T1, 0x1803, T0); a.nop(); a.andi(T1, T1, 7); a.sw(T1, 0xC, S0)   # flags after
        a.lui(T0, 0x1F80); a.lw(T1, 0x1020, T0); a.nop(); a.sw(T1, 8, S0)      # COM_DELAY
        a.addiu(T1, ZERO, 10); a.sw(T1, 0x1B4, S0)         # Init fails this time
        a.sw(ZERO, 0x190, S0)                              # fresh command log
        a.jal("init"); a.nop(); a.sw(V0, 4, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("init"); a.jr(RA); a.nop()                 # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdinit", overrides={"init": "harness_cd_init"},
            roots=["enter_stub", "install_stub", "cw_stub", "sync_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(4)), (0, -1))      # success, then Init refuses
        self.assertEqual(word(0xC), 0)                     # pending interrupt acknowledged
        self.assertEqual(word(8), 4901)                    # COM_DELAY primed
        self.assertEqual(ram[0x194:0x194 + word(0x190)], bytes([1, 1, 10]))   # second run's sends
        self.assertEqual(word(0x1A4), 2)                   # enter helper, once per run
        self.assertEqual((word(0x1A8), uword(0x1AC)), (2, DATA + 0xABC))       # handler installed
        self.assertEqual((ram[0x1C4], ram[0x1C5]), (0, 0))                     # saved bytes cleared
        self.assertEqual((word(0x130), word(0x134), uword(0x1E8)), (0, 0, 0))  # callbacks, word cleared
        self.assertEqual(ram[0x100:0x103], bytes([2, 0, 0]))                   # result codes primed
        self.assertEqual(word(0x1BC), 1)                   # CD_sync only on the good run

    def test_native_libcd_cdinit(self):
        """The native CdInit (emitter override): retries the guest combiner, installs
        the three internal callbacks and clears the neighbouring word on the first
        success (answers 1), and answers 0 after five failures with nothing installed."""
        a = Asm(BASE)
        a.label("once_stub")                               # fails while asked to, then answers 1
        a.li(T0, DATA); a.lw(T1, 0x190, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x190, T0)
        a.lw(T1, 0x194, T0); a.nop(); a.beq(T1, ZERO, "once_ok"); a.nop()
        a.addiu(T1, T1, -1); a.sw(T1, 0x194, T0); a.addu(V0, ZERO, ZERO); a.jr(RA); a.nop()
        a.label("once_ok"); a.addiu(V0, ZERO, 1); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["once_stub"]); a.sw(T1, 0x198, S0)
        a.li(T1, 0xFFFFFFFF); a.sw(T1, 0x1A0, S0)          # word to be cleared
        a.addiu(T1, ZERO, 2); a.sw(T1, 0x194, S0)          # two failures first
        a.jal("cdinit"); a.nop(); a.sw(V0, 0, S0)
        a.lw(T1, 0x190, S0); a.nop(); a.sw(T1, 8, S0)      # tries used
        a.li(T1, 0xDEAD); a.sw(T1, 0x134, S0)              # poison the installs
        a.sw(T1, 0x19C, S0)
        a.addiu(T1, ZERO, 9); a.sw(T1, 0x194, S0)          # now it always fails
        a.jal("cdinit"); a.nop(); a.sw(V0, 4, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("cdinit"); a.jr(RA); a.nop()               # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdinit2", overrides={"cdinit": "harness_cdinit"}, roots=["once_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(8)), (1, 3))       # third try succeeds
        self.assertEqual(word(4), 0)                       # five failures answer 0
        self.assertEqual(word(0x190), 8)                   # 3 + 5 combiner calls
        self.assertEqual(uword(0x130), DATA + 0xC04)       # data callback installed (not poisoned)
        self.assertEqual((uword(0x134), uword(0x19C)), (0xDEAD, 0xDEAD))  # poison stayed: no reinstall
        self.assertEqual(uword(0x1A0), 0)                  # neighbouring word cleared

    def test_native_libcd_small_entries(self):
        """The native small libcd entries (emitter overrides): the status and mode
        getters, the saved-Setloc address, callback registration answering the
        previous word, and the mode-selected init over three guest stubs."""
        a = Asm(BASE)

        def counting_stub(name, count_off, answer_off):
            a.label(name)
            a.li(T0, DATA); a.lw(T1, count_off, T0); a.nop()
            a.addiu(T1, T1, 1); a.sw(T1, count_off, T0)
            a.lw(V0, answer_off, T0); a.jr(RA); a.nop()

        counting_stub("cdinit_stub", 0x190, 0x19C)
        counting_stub("light_stub", 0x194, 0x190)          # its answer is ignored
        counting_stub("volume_stub", 0x198, 0x1A0)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, stub in ((0x1D8, "cdinit_stub"), (0x1DC, "light_stub"), (0x1E0, "volume_stub")):
            a.li(T1, a.labels[stub]); a.sw(T1, slot, S0)
        a.addiu(T1, ZERO, 0x5A); a.sb(T1, 0x1F0, S0)       # status byte
        a.addiu(T1, ZERO, 0x40); a.sb(T1, 0x1C4, S0)       # saved mode byte
        a.jal("getst"); a.nop(); a.sw(V0, 0, S0)
        a.jal("getmd"); a.nop(); a.sw(V0, 4, S0)
        a.jal("getloc"); a.nop(); a.sw(V0, 8, S0)
        a.li(T1, 0xAAAA); a.sw(T1, 0x134, S0)
        a.li(T1, 0xBBBB); a.sw(T1, 0x130, S0)
        a.li(A0, 0x1234); a.jal("synccb"); a.nop(); a.sw(V0, 0xC, S0)
        a.li(A0, 0x5678); a.jal("datacb"); a.nop(); a.sw(V0, 0x10, S0)
        a.addiu(A0, ZERO, 2); a.jal("imode"); a.nop(); a.sw(V0, 0x14, S0)   # light init only
        a.addiu(A0, ZERO, 0); a.jal("imode"); a.nop(); a.sw(V0, 0x18, S0)   # CD_init only
        a.addiu(A0, ZERO, 1); a.jal("imode"); a.nop(); a.sw(V0, 0x1C, S0)   # plus volume
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x1A0, S0)          # volume now fails
        a.addiu(A0, ZERO, 1); a.jal("imode"); a.nop(); a.sw(V0, 0x20, S0)
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x19C, S0)          # CD_init now fails
        a.addiu(A0, ZERO, 0); a.jal("imode"); a.nop(); a.sw(V0, 0x24, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        for name in ("getst", "getmd", "getloc", "synccb", "datacb", "imode"):
            a.label(name); a.jr(RA); a.nop()               # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdsmall",
            overrides={"getst": "harness_cd_get_status", "getmd": "harness_cd_get_mode",
                       "getloc": "harness_cd_get_setloc", "synccb": "harness_cd_sync_callback",
                       "datacb": "harness_cd_data_callback", "imode": "harness_cd_init_mode"},
            roots=["cdinit_stub", "light_stub", "volume_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(4)), (0x5A, 0x40))                     # getters
        self.assertEqual(uword(8), DATA + 0x1C0)                               # saved Setloc address
        self.assertEqual((word(0xC), uword(0x134)), (0xAAAA, 0x1234))          # sync callback swap
        self.assertEqual((word(0x10), uword(0x130)), (0xBBBB, 0x5678))         # data callback swap
        self.assertEqual([word(o) for o in (0x14, 0x18, 0x1C, 0x20, 0x24)], [1, 1, 1, 0, 0])
        self.assertEqual((word(0x190), word(0x194), word(0x198)), (4, 1, 2))  # init/light/volume calls

    def test_native_libcd_search_file(self):
        """The native CdSearchFile (emitter override): refreshes the root on a disc
        change, descends path components through a stub, scans synthetic records for
        the final name and copies the record, and answers 0 for missing paths."""
        a = Asm(BASE)
        a.label("root_stub")
        a.li(T0, DATA); a.lw(T1, 0x1A8, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1A8, T0)
        a.lw(V0, 0x1B4, T0); a.jr(RA); a.nop()
        a.label("descend_stub")                            # X is missing; anything else descends
        a.li(T0, DATA); a.lw(T1, 0x1AC, T0); a.nop()
        a.addiu(T2, T0, 0x180); a.addu(T2, T2, T1); a.lbu(T3, 0, A1); a.nop(); a.sb(T3, 0, T2)
        a.addiu(T1, T1, 1); a.sw(T1, 0x1AC, T0)
        a.addiu(T2, ZERO, 0x58); a.beq(T3, T2, "descend_fail"); a.nop()
        a.addiu(V0, A0, 10); a.jr(RA); a.nop()
        a.label("descend_fail"); a.addiu(V0, ZERO, -1); a.jr(RA); a.nop()
        a.label("entries_stub")
        a.li(T0, DATA); a.lw(T1, 0x1B0, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1B0, T0)
        a.lw(V0, 0x1B8, T0); a.jr(RA); a.nop()
        a.label("equal_stub")                              # 12-character name equality
        a.addu(T0, A0, ZERO); a.addu(T1, A1, ZERO); a.addu(T2, ZERO, ZERO)
        a.label("equal_loop")
        a.lbu(T3, 0, T0); a.lbu(T9, 0, T1); a.nop(); a.bne(T3, T9, "equal_no"); a.nop()
        a.beq(T3, ZERO, "equal_yes"); a.nop()
        a.addiu(T0, T0, 1); a.addiu(T1, T1, 1); a.addiu(T2, T2, 1); a.slti(T3, T2, 12)
        a.bne(T3, ZERO, "equal_loop"); a.nop()
        a.label("equal_yes"); a.addiu(V0, ZERO, 1); a.jr(RA); a.nop()
        a.label("equal_no"); a.addu(V0, ZERO, ZERO); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, stub in ((0x1D8, "root_stub"), (0x1DC, "descend_stub"),
                           (0x1E0, "entries_stub"), (0x1E4, "equal_stub")):
            a.li(T1, a.labels[stub]); a.sw(T1, slot, S0)

        def put_bytes(offset, data):
            for i in range(0, len(data), 4):
                chunk = data[i:i + 4].ljust(4, b"\0")
                a.li(T1, int.from_bytes(chunk, "little")); a.sw(T1, offset + i, S0)

        put_bytes(0x100, b"OTHER.TXT;1\0")
        put_bytes(0x118, b"TARGET.BIN;1\0")
        put_bytes(0x40, b"\\DIR\\TARGET.BIN;1\0")
        put_bytes(0x60, b"\\X\\FILE\0")
        put_bytes(0x70, b"BAD\0")
        a.li(T1, 0x11223344); a.sw(T1, 0x110, S0)          # target record's first words
        a.li(T1, 0x55667788); a.sw(T1, 0x114, S0)
        a.addiu(T1, ZERO, 111); a.sw(T1, 0x1C8, S0)        # cached disc id
        a.addiu(T1, ZERO, 222); a.sw(T1, 0x1CC, S0)        # current disc id
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x1B4, S0)          # root load succeeds
        a.sw(T1, 0x1B8, S0)                                # entries load succeeds
        a.li(A0, DATA + 0x190); a.li(A1, DATA + 0x40); a.jal("search"); a.nop(); a.sw(V0, 0, S0)
        a.lw(T1, 0x1AC, S0); a.nop(); a.sw(T1, 4, S0)      # descents used
        a.li(A0, DATA + 0x190); a.li(A1, DATA + 0x60); a.jal("search"); a.nop(); a.sw(V0, 8, S0)
        a.li(A0, DATA + 0x190); a.li(A1, DATA + 0x70); a.jal("search"); a.nop(); a.sw(V0, 0xC, S0)
        a.addiu(T1, ZERO, 333); a.sw(T1, 0x1CC, S0)        # disc changed, root load fails
        a.sw(ZERO, 0x1B4, S0)
        a.li(A0, DATA + 0x190); a.li(A1, DATA + 0x40); a.jal("search"); a.nop(); a.sw(V0, 0x10, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("search"); a.jr(RA); a.nop()               # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdsearch", overrides={"search": "harness_cd_search_file"},
            roots=["root_stub", "descend_stub", "entries_stub", "equal_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(uword(0), DATA + 0x110)           # the target record
        self.assertEqual(ram[0x190:0x1A8], ram[0x110:0x128])                  # copied to info
        self.assertEqual((word(4), word(8), word(0xC), word(0x10)), (2, 0, 0, 0))
        self.assertEqual(ram[0x180:0x184], bytes([0, 0x44, 0, 0x58]))          # "", DIR, "", X
        self.assertEqual((word(0x1A8), word(0x1AC), word(0x1B0)), (2, 4, 1))  # root/descend/entries
        self.assertEqual(word(0x1C8), 222)                 # failed refresh keeps the old key

    def test_native_libcd_read_file(self):
        """The native CdReadFile (emitter override): uppercases the name and appends
        the version, searches through a stub, sends Setloc, reads whole sectors,
        advances the static record, and continues the file when the name is null."""
        a = Asm(BASE)
        a.label("copy_stub")
        a.addu(T0, A0, ZERO); a.addu(T1, A1, ZERO)
        a.label("copy_loop")
        a.lbu(T2, 0, T1); a.nop(); a.sb(T2, 0, T0)
        a.addiu(T0, T0, 1); a.addiu(T1, T1, 1); a.bne(T2, ZERO, "copy_loop"); a.nop()
        a.addu(V0, A0, ZERO); a.jr(RA); a.nop()
        a.label("cat_stub")
        a.addu(T3, A0, ZERO); a.addu(T0, A0, ZERO); a.addu(T1, A1, ZERO)
        a.label("cat_find")
        a.lbu(T2, 0, T0); a.nop(); a.beq(T2, ZERO, "cat_copy"); a.nop()
        a.addiu(T0, T0, 1); a.j("cat_find"); a.nop()
        a.label("cat_copy")
        a.lbu(T2, 0, T1); a.nop(); a.sb(T2, 0, T0)
        a.addiu(T0, T0, 1); a.addiu(T1, T1, 1); a.bne(T2, ZERO, "cat_copy"); a.nop()
        a.addu(V0, T3, ZERO); a.jr(RA); a.nop()
        a.label("search_stub")                             # logs the name, fills the size
        a.li(T0, DATA); a.lw(T1, 0x1A0, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1A0, T0)
        a.addu(T9, A0, ZERO); a.addu(T1, A1, ZERO); a.addiu(T2, T0, 0x140); a.addu(T3, ZERO, ZERO)
        a.label("search_log")
        a.lbu(V0, 0, T1); a.nop(); a.sb(V0, 0, T2)
        a.addiu(T1, T1, 1); a.addiu(T2, T2, 1); a.addiu(T3, T3, 1); a.slti(V0, T3, 24)
        a.bne(V0, ZERO, "search_log"); a.nop()
        a.lw(V0, 0x1A4, T0); a.nop(); a.beq(V0, ZERO, "search_fail"); a.nop()
        a.lw(T1, 0x1A8, T0); a.nop(); a.sw(T1, 4, T9)
        a.label("search_fail"); a.jr(RA); a.nop()
        a.label("control_stub")
        a.li(T0, DATA); a.lw(T1, 0x1AC, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1AC, T0)
        a.sw(A0, 0x1E0, T0); a.addiu(V0, ZERO, 1); a.jr(RA); a.nop()
        a.label("read_stub")
        a.li(T0, DATA); a.lw(T1, 0x1B4, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1B4, T0)
        a.sw(A0, 0x1B8, T0); a.addiu(V0, ZERO, 1); a.jr(RA); a.nop()
        a.label("pos_stub")
        a.li(T0, DATA); a.lw(V0, 0x1E4, T0); a.jr(RA); a.nop()
        a.label("intpos_stub")
        a.li(T0, DATA); a.sw(A0, 0x1E8, T0); a.addu(V0, A1, ZERO); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, stub in ((0x1C0, "copy_stub"), (0x1C4, "cat_stub"), (0x1C8, "search_stub"),
                           (0x1CC, "control_stub"), (0x1D0, "read_stub"), (0x1D4, "pos_stub"),
                           (0x1D8, "intpos_stub")):
            a.li(T1, a.labels[stub]); a.sw(T1, slot, S0)

        def put_bytes(offset, data):
            for i in range(0, len(data), 4):
                chunk = data[i:i + 4].ljust(4, b"\0")
                a.li(T1, int.from_bytes(chunk, "little")); a.sw(T1, offset + i, S0)

        put_bytes(0x40, b"\\dir\\file.bin\0")
        put_bytes(0x1B0, b";1\0")
        a.li(T1, DATA + 0x190); a.sw(T1, 0x1A4, S0)        # search succeeds
        a.li(T1, 5000); a.sw(T1, 0x1A8, S0)                # file size it fills
        a.li(T1, 1000); a.sw(T1, 0x1E4, S0)                # position conversion answer
        a.li(A0, DATA + 0x40); a.li(A1, DATA + 0x80); a.addiu(A2, ZERO, 0)
        a.jal("read"); a.nop(); a.sw(V0, 0, S0)
        a.lw(T1, 0x1B8, S0); a.nop(); a.sw(T1, 0x10, S0)   # sectors read first
        a.lw(T1, 0x1E8, S0); a.nop(); a.sw(T1, 0xC, S0)    # position advanced to
        a.li(T1, 2000); a.sw(T1, 0x1E4, S0)
        a.addiu(A0, ZERO, 0); a.li(A1, DATA + 0x80); a.li(A2, 2048)
        a.jal("read"); a.nop(); a.sw(V0, 4, S0)            # continue the same file
        a.sw(ZERO, 0x1A4, S0)                              # search now fails
        a.li(A0, DATA + 0x40); a.li(A1, DATA + 0x80); a.addiu(A2, ZERO, 0)
        a.jal("read"); a.nop(); a.sw(V0, 8, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("read"); a.jr(RA); a.nop()                 # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdread", overrides={"read": "harness_cd_read_file"},
            roots=["copy_stub", "cat_stub", "search_stub", "control_stub", "read_stub",
                   "pos_stub", "intpos_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        self.assertEqual((word(0), word(4), word(8)), (5000, 2048, 0))
        self.assertEqual(ram[0x140:0x150], b"\\DIR\\FILE.BIN;1\0")              # transformed name
        self.assertEqual((word(0x10), word(0x1B8)), (3, 1))                    # sectors per read
        self.assertEqual((word(0xC), word(0x1E8)), (1003, 2001))               # positions advanced
        self.assertEqual(word(0x194), 4996)                # record size, less both sector counts
        self.assertEqual((word(0x1A0), word(0x1AC), word(0x1B4)), (2, 2, 2))  # search/send/read calls
        self.assertEqual(word(0x1E0), 2)                   # Setloc through the send

    def test_native_libcd_read_start(self):
        """The native sector-read start (emitter override): fills the read state,
        picks the sector word count from the mode bits, saves and clears the
        callbacks, pauses on a busy status, and answers the set-up's sign."""
        a = Asm(BASE)

        def stub(label, count, answer, save=None):
            a.label(label)
            a.li(T0, DATA); a.lw(T1, count, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, count, T0)
            if save is not None:
                a.sw(A0, save, T0)
            a.lw(V0, answer, T0); a.jr(RA); a.nop()

        stub("sync_stub", 0x198, 0x180)
        stub("data_stub", 0x19C, 0x184)
        stub("extra_stub", 0x1A0, 0x188)
        stub("vsync_stub", 0x1A4, 0x18C)
        stub("status_stub", 0x1A8, 0x190)
        stub("pause_stub", 0x1AC, 0x1B8, save=0x1B4)
        stub("setup_stub", 0x1B0, 0x194)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, name in ((0x1C0, "sync_stub"), (0x1C4, "data_stub"), (0x1C8, "extra_stub"),
                           (0x1CC, "vsync_stub"), (0x1D0, "status_stub"), (0x1D4, "pause_stub"),
                           (0x1D8, "setup_stub")):
            a.li(T1, a.labels[name]); a.sw(T1, slot, S0)
        for offset, value in ((0x180, 0x11111111), (0x184, 0x22222222), (0x188, 0x33333333),
                              (0x18C, 777), (0x190, 0x20), (0x194, 7), (0x1B8, 1), (0x1F0, 1)):
            a.li(T1, value); a.sw(T1, offset, S0)

        def snap(out, state):
            a.lw(T1, state, S0); a.nop(); a.sw(T1, out, S0)

        a.addiu(A0, ZERO, 12); a.li(A1, DATA + 0x80); a.li(A2, 0x80)
        a.jal("readstart"); a.nop(); a.sw(V0, 0, S0)
        for out, state in ((0x20, 0x100), (0x24, 0x104), (0x28, 0x10C), (0x2C, 0x110),
                           (0x30, 0x11C), (0x34, 0x124), (0x38, 0x128), (0x3C, 0x12C)):
            snap(out, state)
        a.sw(ZERO, 0x190, S0); a.sw(ZERO, 0x194, S0); a.sw(ZERO, 0x1F0, S0)
        a.li(T1, 0x44444444); a.sw(T1, 0x12C, S0)          # untouched when the third callback is off
        a.addiu(A0, ZERO, 3); a.li(A1, DATA + 0x90); a.li(A2, 0xA0)
        a.jal("readstart"); a.nop(); a.sw(V0, 4, S0)
        snap(0x40, 0x10C); snap(0x44, 0x110); snap(0x48, 0x12C)
        a.li(T1, 0x80); a.sw(T1, 0x190, S0); a.addiu(T1, ZERO, -1); a.sw(T1, 0x194, S0)
        a.addiu(A0, ZERO, 1); a.li(A1, DATA + 0x90); a.li(A2, 0x90)
        a.jal("readstart"); a.nop(); a.sw(V0, 8, S0)
        snap(0x50, 0x10C); snap(0x54, 0x110)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("readstart"); a.jr(RA); a.nop()            # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdreadstart", overrides={"readstart": "harness_cd_read_start"},
            roots=["sync_stub", "data_stub", "extra_stub", "vsync_stub", "status_stub",
                   "pause_stub", "setup_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(4), word(8)), (1, 0, 0))
        self.assertEqual((word(0x20), uword(0x24), word(0x28), word(0x2C), word(0x30)),
                         (12, DATA + 0x80, 0xA0, 512, 777))
        self.assertEqual((word(0x34), word(0x38), word(0x3C)),
                         (0x11111111, 0x22222222, 0x33333333))                 # saved callbacks
        self.assertEqual((word(0x40), word(0x44), word(0x48)), (0xA0, 585, 0x44444444))
        self.assertEqual((word(0x50), word(0x54)), (0xB0, 582))
        self.assertEqual((word(0x198), word(0x19C), word(0x1A0), word(0x1A4),
                          word(0x1A8), word(0x1AC), word(0x1B0)), (3, 3, 1, 3, 3, 2, 3))
        self.assertEqual(word(0x1B4), 9)                   # Pause through the blocking send

    def test_native_libcd_read_wait(self):
        """The native read-completion wait (emitter override): answers the
        remaining count on a nonblocking pass, restarts through the set-up on a
        negative count or a stale activity stamp, times out at 1200 vblanks,
        and finishes through CdReady in every case."""
        a = Asm(BASE)
        a.label("vsync_stub")
        a.li(T0, DATA); a.lw(T1, 0x184, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x184, T0)
        a.lw(V0, 0x180, T0); a.jr(RA); a.nop()
        a.label("setup_stub")                              # a restart that finishes at once
        a.li(T0, DATA); a.lw(T1, 0x188, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x188, T0)
        a.sw(A0, 0x18C, T0)
        a.lw(T1, 0x1A4, T0); a.nop(); a.sw(T1, 0x114, T0)  # remaining sectors after it
        a.lw(T1, 0x180, T0); a.nop(); a.sw(T1, 0x118, T0)  # activity stamp: now
        a.lw(V0, 0x190, T0); a.jr(RA); a.nop()
        a.label("ready_stub")
        a.li(T0, DATA); a.lw(T1, 0x194, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x194, T0)
        a.sw(A0, 0x198, T0); a.sw(A1, 0x19C, T0); a.lw(V0, 0x1A0, T0); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, name in ((0x1C0, "vsync_stub"), (0x1C4, "setup_stub"), (0x1C8, "ready_stub")):
            a.li(T1, a.labels[name]); a.sw(T1, slot, S0)
        a.addiu(T1, ZERO, -1); a.sw(T1, 0x190, S0)         # set-up answer (the wait ignores it)
        a.addiu(T1, ZERO, 123); a.sw(T1, 0x1A0, S0)        # CdReady answer (also ignored)
        a.sw(ZERO, 0x1A4, S0)                              # a restart leaves nothing remaining

        def set_state(total, remaining, activity, start, now):
            for offset, value in ((0x100, total), (0x114, remaining), (0x118, activity),
                                  (0x11C, start), (0x180, now)):
                a.li(T1, value); a.sw(T1, offset, S0)

        set_state(99, 5, 1000, 1000, 1001)
        a.addiu(A0, ZERO, 1); a.li(A1, DATA + 0x80); a.jal("readwait"); a.nop(); a.sw(V0, 0, S0)
        a.lw(T1, 0x198, S0); a.nop(); a.sw(T1, 0x20, S0)   # CdReady's mode
        a.lw(T1, 0x19C, S0); a.nop(); a.sw(T1, 0x24, S0)   # and its result pointer
        set_state(0, -2, 1000, 1000, 1001)                 # negative count: restart, none left
        a.addiu(A0, ZERO, 0); a.li(A1, DATA + 0x84); a.jal("readwait"); a.nop(); a.sw(V0, 4, S0)
        set_state(9, 9, 1000, 1000, 3000)                  # 1200-vblank timeout
        a.addiu(A0, ZERO, 0); a.li(A1, DATA + 0x88); a.jal("readwait"); a.nop(); a.sw(V0, 8, S0)
        set_state(4, 4, 1000, 1000, 2000)                  # stale activity: restart, then done
        a.addiu(A0, ZERO, 0); a.li(A1, DATA + 0x8C); a.jal("readwait"); a.nop(); a.sw(V0, 0xC, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("readwait"); a.jr(RA); a.nop()             # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdreadwait", overrides={"readwait": "harness_cd_read_wait"},
            roots=["vsync_stub", "setup_stub", "ready_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(4), word(8), word(0xC)), (5, 0, -1, 0))
        self.assertEqual((word(0x20), uword(0x24)), (1, DATA + 0x80))
        self.assertEqual((word(0x184), word(0x188), word(0x194)), (8, 2, 4))  # VSync/set-up/CdReady calls
        self.assertEqual(word(0x18C), 1)                   # set-up rerun argument
        self.assertEqual((word(0x114), word(0x118)), (0, 2000))               # left by the restart
        self.assertEqual(uword(0x19C), DATA + 0x8C)        # last CdReady result pointer

    def test_native_libcd_read_setup(self):
        """The native read set-up (emitter override): starts ReadN on fresh and
        restarted reads, installs the read callbacks, and answers -1 when the
        drive is busy or the Setloc or Setmode send fails."""
        a = Asm(BASE)

        def stub(label, count, last=None, answer=None):
            a.label(label)
            a.li(T0, DATA); a.lw(T1, count, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, count, T0)
            if last is not None:
                a.sw(A0, last, T0)
            if answer is None:
                a.addu(V0, ZERO, ZERO)
            else:
                a.lw(V0, answer, T0)
            a.jr(RA); a.nop()

        stub("sync_stub", 0x148, last=0x174)
        stub("data_stub", 0x14C, last=0x178)
        stub("extra_stub", 0x150, last=0x17C)
        stub("vsync_stub", 0x154, answer=0x134)
        stub("status_stub", 0x158, answer=0x130)
        stub("mode_stub", 0x168, answer=0x138)
        stub("clear_stub", 0x170)
        a.label("setloc_stub")
        a.li(T0, DATA); a.lw(T1, 0x164, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x164, T0)
        a.li(V0, DATA + 0xF4); a.jr(RA); a.nop()
        stub("pos_stub", 0x16C, last=0x188, answer=0x144)
        a.label("plain_stub")                              # logs commands; answers per command
        a.li(T0, DATA); a.lw(T2, 0x15C, T0); a.nop(); a.addiu(T1, T2, 1); a.sw(T1, 0x15C, T0)
        a.addiu(T3, T0, 0x18C); a.addu(T3, T3, T2); a.sb(A0, 0, T3)
        a.addiu(T2, ZERO, 2); a.beq(A0, T2, "plain_setloc"); a.nop()
        a.addiu(T2, ZERO, 14); a.beq(A0, T2, "plain_setmode"); a.nop()
        a.addiu(V0, ZERO, 1); a.jr(RA); a.nop()
        a.label("plain_setloc"); a.sw(A1, 0x180, T0); a.lw(V0, 0x13C, T0); a.jr(RA); a.nop()
        a.label("plain_setmode"); a.lbu(T1, 0, A1); a.nop(); a.sw(T1, 0x184, T0)
        a.lw(V0, 0x140, T0); a.jr(RA); a.nop()
        a.label("noresult_stub")
        a.li(T0, DATA); a.lw(T2, 0x160, T0); a.nop(); a.addiu(T1, T2, 1); a.sw(T1, 0x160, T0)
        a.addiu(T3, T0, 0x194); a.addu(T3, T3, T2); a.sb(A0, 0, T3)
        a.addiu(V0, ZERO, 1); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, name in ((0x19C, "sync_stub"), (0x1A0, "data_stub"), (0x1A4, "extra_stub"),
                           (0x1A8, "vsync_stub"), (0x1AC, "status_stub"), (0x1B0, "plain_stub"),
                           (0x1B4, "noresult_stub"), (0x1B8, "setloc_stub"), (0x1BC, "mode_stub"),
                           (0x1C0, "pos_stub"), (0x1C4, "clear_stub")):
            a.li(T1, a.labels[name]); a.sw(T1, slot, S0)
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x198, S0)          # third callback enabled

        def set_case(total, mode, status, now, saved, setloc_ok, setmode_ok):
            for offset, value in ((0x100, total), (0x104, DATA + 0xF0), (0x108, 0x5555),
                                  (0x10C, mode), (0x110, 512), (0x114, 99), (0x118, 0),
                                  (0x11C, 55), (0x120, 0), (0x130, status), (0x134, now),
                                  (0x138, saved), (0x13C, setloc_ok), (0x140, setmode_ok),
                                  (0x144, 1234)):
                a.li(T1, value); a.sw(T1, offset, S0)

        def snap(out, offset):
            a.lw(T1, offset, S0); a.nop(); a.sw(T1, out, S0)

        set_case(7, 0xA0, 0, 100, 0xA0, 1, 1)              # fresh start, mode already saved
        a.addiu(A0, ZERO, 0); a.jal("setup"); a.nop(); a.sw(V0, 0, S0)
        for out, offset in ((0x20, 0x108), (0x24, 0x114), (0x28, 0x118), (0x2C, 0x120),
                            (0x30, 0x15C), (0x34, 0x160)):
            snap(out, offset)
        set_case(8, 0x80, 0, 100, 0xA0, 1, 1)              # restart: Pause, Setloc, Setmode
        a.addiu(A0, ZERO, 1); a.jal("setup"); a.nop(); a.sw(V0, 4, S0)
        for out, offset in ((0x40, 0x178), (0x44, 0x17C), (0x48, 0x180), (0x4C, 0x184),
                            (0x50, 0x108), (0x54, 0x114)):
            snap(out, offset)
        set_case(9, 0x80, 0, 100, 0xA0, 0, 1)              # restart Setloc fails
        a.addiu(A0, ZERO, 1); a.jal("setup"); a.nop(); a.sw(V0, 8, S0); snap(0x60, 0x114)
        set_case(3, 0xA0, 0x10, 64, 0xA0, 1, 1)            # busy status: Getstat and out
        a.addiu(A0, ZERO, 0); a.jal("setup"); a.nop(); a.sw(V0, 0xC, S0)
        snap(0x64, 0x11C); snap(0x68, 0x114)
        set_case(6, 0x80, 0, 100, 0xA0, 1, 0)              # Setmode fails
        a.addiu(A0, ZERO, 0); a.jal("setup"); a.nop(); a.sw(V0, 0x10, S0); snap(0x6C, 0x114)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("setup"); a.jr(RA); a.nop()                # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdreadsetup", overrides={"setup": "harness_cd_read_setup"},
            roots=["sync_stub", "data_stub", "extra_stub", "vsync_stub", "status_stub",
                   "plain_stub", "noresult_stub", "setloc_stub", "mode_stub", "pos_stub",
                   "clear_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(4), word(8), word(0xC), word(0x10)), (7, 8, -1, -1, -1))
        self.assertEqual((uword(0x20), word(0x24), word(0x28), word(0x2C), word(0x30), word(0x34)),
                         (DATA + 0xF0, 7, 100, 1234, 0, 1))
        self.assertEqual((uword(0x40), uword(0x44), uword(0x48), word(0x4C)),
                         (DATA + 0x1D0, DATA + 0x1D4, DATA + 0xF4, 0x80))      # installed callbacks
        self.assertEqual((uword(0x50), word(0x54), word(0x60), word(0x64), word(0x68), word(0x6C)),
                         (DATA + 0xF0, 8, -1, 64, -1, -1))
        self.assertEqual((word(0x148), word(0x14C), word(0x150), word(0x154), word(0x158),
                          word(0x15C), word(0x160), word(0x164), word(0x168), word(0x16C),
                          word(0x170)), (5, 7, 7, 4, 5, 6, 3, 4, 3, 2, 3))
        self.assertEqual(ram[0x18C:0x192], bytes([9, 2, 14, 9, 2, 14]))       # plain sends in order
        self.assertEqual(ram[0x194:0x197], bytes([6, 6, 1]))                  # ReadN, ReadN, Getstat
        self.assertEqual(uword(0x188), DATA + 0xF4)        # position conversion input

    def test_native_libcd_sector_count(self):
        """The native sector-count callback (emitter override): advances the
        destination and current sector, counts down, and at zero restores the
        saved callbacks, pauses and calls the completion callback."""
        a = Asm(BASE)

        def stub(label, count, last):
            a.label(label)
            a.li(T0, DATA); a.lw(T1, count, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, count, T0)
            a.sw(A0, last, T0); a.addu(V0, ZERO, ZERO); a.jr(RA); a.nop()

        stub("sync_stub", 0x140, 0x144)
        stub("data_stub", 0x148, 0x14C)
        stub("extra_stub", 0x150, 0x154)
        a.label("pause_stub")
        a.li(T0, DATA); a.lw(T1, 0x158, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x158, T0)
        a.sw(A0, 0x15C, T0); a.addiu(V0, ZERO, 1); a.jr(RA); a.nop()
        a.label("completion_stub")
        a.li(T0, DATA); a.lw(T1, 0x160, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x160, T0)
        a.sw(A0, 0x164, T0); a.sw(A1, 0x168, T0); a.lw(V0, 0x16C, T0); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, name in ((0x1A0, "sync_stub"), (0x1A4, "data_stub"), (0x1A8, "extra_stub"),
                           (0x1AC, "pause_stub")):
            a.li(T1, a.labels[name]); a.sw(T1, slot, S0)
        a.li(T1, 0x1234); a.sw(T1, 0x16C, S0)              # completion callback's answer

        def set_state(words, remaining, sector, extra):
            for offset, value in ((0x108, DATA + 0x80), (0x110, words), (0x114, remaining),
                                  (0x120, sector), (0x124, 0x1111), (0x128, 0x2222),
                                  (0x12C, 0x3333), (0x130, DATA + 0x90), (0x198, extra)):
                a.li(T1, value); a.sw(T1, offset, S0)

        def snap(out, offset):
            a.lw(T1, offset, S0); a.nop(); a.sw(T1, out, S0)

        set_state(512, 3, 40, 1)
        a.li(T1, a.labels["completion_stub"]); a.sw(T1, 0x19C, S0)
        a.jal("count"); a.nop(); a.sw(V0, 0, S0)
        snap(0x20, 0x108); snap(0x24, 0x114); snap(0x28, 0x120)
        set_state(585, 1, 41, 1)                           # last sector, with completion
        a.jal("count"); a.nop(); a.sw(V0, 4, S0)
        for out, offset in ((0x30, 0x108), (0x34, 0x114), (0x38, 0x120), (0x40, 0x14C),
                            (0x44, 0x154), (0x48, 0x144), (0x4C, 0x15C), (0x50, 0x164),
                            (0x54, 0x168)):
            snap(out, offset)
        set_state(512, 1, 50, 0)                           # last sector, no third or completion
        a.sw(ZERO, 0x19C, S0)
        a.jal("count"); a.nop(); a.sw(V0, 8, S0)
        snap(0x60, 0x108); snap(0x64, 0x114); snap(0x68, 0x120)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("count"); a.jr(RA); a.nop()                # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdsectorcount", overrides={"count": "harness_cd_sector_count"},
            roots=["sync_stub", "data_stub", "extra_stub", "pause_stub", "completion_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(4), word(8)), (2, 0x1234, 0))
        self.assertEqual((uword(0x20), word(0x24), word(0x28)), (DATA + 0x80 + 512 * 4, 2, 41))
        self.assertEqual((uword(0x30), word(0x34), word(0x38)), (DATA + 0x80 + 585 * 4, 0, 42))
        self.assertEqual((word(0x40), word(0x44), word(0x48), word(0x4C)),
                         (0x2222, 0x3333, 0x1111, 9))      # restored callbacks, then Pause
        self.assertEqual((word(0x50), uword(0x54)), (2, DATA + 0x90))
        self.assertEqual((uword(0x60), word(0x64), word(0x68)), (DATA + 0x80 + 512 * 4, 0, 51))
        self.assertEqual((word(0x140), word(0x148), word(0x150), word(0x158), word(0x160)),
                         (2, 2, 1, 2, 1))

    def test_native_libcd_read_data(self):
        """The native read data callback (emitter override): transfers the
        header and sector through the DMA entries, advances by hand without
        the sector-count callback, restarts failed reads, and finishes at the
        last sector through the completion callback."""
        a = Asm(BASE)

        def stub(label, count, last=None, answer=None):
            a.label(label)
            a.li(T0, DATA); a.lw(T1, count, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, count, T0)
            if last is not None:
                a.sw(A0, last, T0)
            if answer is None:
                a.addu(V0, ZERO, ZERO)
            else:
                a.lw(V0, answer, T0)
            a.jr(RA); a.nop()

        def dma_stub(label, count, last0, last1, log):
            a.label(label)
            a.li(T0, DATA); a.lw(T2, count, T0); a.nop(); a.addiu(T1, T2, 1); a.sw(T1, count, T0)
            a.sw(A0, last0, T0); a.sw(A1, last1, T0)
            a.sll(T2, T2, 2); a.addiu(T3, T0, log); a.addu(T3, T3, T2); a.sw(A1, 0, T3)
            a.addiu(V0, ZERO, 1); a.jr(RA); a.nop()

        stub("extra_stub", 0x144, last=0x148)
        dma_stub("dmasync_stub", 0x14C, 0x150, 0x154, 0x1D4)
        dma_stub("dmaasync_stub", 0x15C, 0x160, 0x164, 0x1E0)
        stub("datasync_stub", 0x168)
        stub("pos_stub", 0x16C, last=0x170, answer=0x138)
        stub("vsync_stub", 0x174, answer=0x134)
        a.label("setup_stub")                              # restart leaves five sectors
        a.li(T0, DATA); a.lw(T1, 0x178, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x178, T0)
        a.sw(A0, 0x17C, T0); a.lw(T1, 0x13C, T0); a.nop(); a.sw(T1, 0x114, T0)
        a.lw(V0, 0x13C, T0); a.jr(RA); a.nop()
        stub("datareg_stub", 0x180, last=0x184)
        stub("syncreg_stub", 0x188, last=0x18C)
        a.label("pause_stub")
        a.li(T0, DATA); a.lw(T1, 0x190, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x190, T0)
        a.sw(A0, 0x194, T0); a.addiu(V0, ZERO, 1); a.jr(RA); a.nop()
        a.label("completion_stub")
        a.li(T0, DATA); a.lw(T1, 0x198, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x198, T0)
        a.sw(A0, 0x19C, T0); a.sw(A1, 0x1A0, T0); a.lw(V0, 0x140, T0); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, name in ((0x1AC, "extra_stub"), (0x1B0, "dmasync_stub"), (0x1B4, "dmaasync_stub"),
                           (0x1B8, "datasync_stub"), (0x1BC, "pos_stub"), (0x1C0, "vsync_stub"),
                           (0x1C4, "setup_stub"), (0x1C8, "datareg_stub"), (0x1CC, "syncreg_stub"),
                           (0x1D0, "pause_stub")):
            a.li(T1, a.labels[name]); a.sw(T1, slot, S0)
        a.li(T1, a.labels["completion_stub"]); a.sw(T1, 0x1A8, S0)
        for offset, value in ((0x134, 1001), (0x13C, 5), (0x140, 0x4321)):
            a.li(T1, value); a.sw(T1, offset, S0)

        def set_state(words, remaining, sector, extra, header):
            for offset, value in ((0x104, DATA + 0xF0), (0x108, DATA + 0xF0), (0x110, words),
                                  (0x114, remaining), (0x118, 0), (0x11C, 1000), (0x120, sector),
                                  (0x124, 0x1111), (0x128, 0x2222), (0x12C, 0x3333),
                                  (0x138, header), (0x1A4, extra)):
                a.li(T1, value); a.sw(T1, offset, S0)

        def call_data(code, result, out):
            a.addiu(A0, ZERO, code); a.li(A1, result); a.jal("data"); a.nop(); a.sw(V0, out, S0)

        def snap(out, offset):
            a.lw(T1, offset, S0); a.nop(); a.sw(T1, out, S0)

        set_state(512, 9, 40, 1, 40)                       # a code other than data-ready
        call_data(2, DATA + 0x90, 0)
        snap(0x20, 0x114); snap(0x24, 0x130); snap(0x28, 0x118); snap(0x2C, 0x178)
        set_state(512, 2, 40, 0, 40)                       # synchronous, header matches
        call_data(1, DATA + 0x94, 4)
        snap(0x40, 0x108); snap(0x44, 0x114); snap(0x48, 0x120)
        set_state(512, 2, 40, 1, 41)                       # asynchronous header mismatch
        call_data(1, DATA + 0x98, 8)
        snap(0x60, 0x114); snap(0x64, 0x148); snap(0x68, 0x168)
        set_state(585, 1, 50, 1, 50)                       # asynchronous whole sector
        call_data(1, DATA + 0x9C, 0xC)
        snap(0x70, 0x108); snap(0x74, 0x114); snap(0x78, 0x120); snap(0x7C, 0x164)
        set_state(585, 1, 60, 0, 60)                       # synchronous last sector
        call_data(1, DATA + 0xA0, 0x10)
        snap(0x80, 0x108); snap(0x84, 0x114); snap(0x88, 0x120); snap(0x8C, 0x19C); snap(0x90, 0x1A0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("data"); a.jr(RA); a.nop()                 # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdreaddata", overrides={"data": "harness_cd_read_data"},
            roots=["extra_stub", "dmasync_stub", "dmaasync_stub", "datasync_stub", "pos_stub",
                   "vsync_stub", "setup_stub", "datareg_stub", "syncreg_stub", "pause_stub",
                   "completion_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(4), word(8), word(0xC), word(0x10)),
                         (1001, 1001, 1001, 1001, 0x4321))
        self.assertEqual((word(0x20), uword(0x24), word(0x28), word(0x2C)), (5, DATA + 0x90, 1001, 1))
        self.assertEqual((uword(0x40), word(0x44), word(0x48)), (DATA + 0xF0 + 512 * 4, 1, 41))
        self.assertEqual((word(0x60), uword(0x64), word(0x68)), (5, DATA + 0x1F8, 1))
        self.assertEqual((uword(0x70), word(0x74), word(0x78), word(0x7C)), (DATA + 0xF0, 1, 50, 585))
        self.assertEqual((uword(0x80), word(0x84), word(0x88), word(0x8C), uword(0x90)),
                         (DATA + 0xF0 + 585 * 4, 0, 61, 2, DATA + 0xA0))
        self.assertEqual((word(0x144), word(0x14C), word(0x15C), word(0x168), word(0x16C),
                          word(0x174), word(0x178), word(0x180), word(0x188), word(0x190),
                          word(0x198)), (2, 3, 3, 1, 2, 14, 2, 1, 1, 1, 1))
        self.assertEqual((word(0x1D4), word(0x1D8), word(0x1DC)), (3, 512, 585))       # DMA sync sizes
        self.assertEqual((word(0x1E0), word(0x1E4), word(0x1E8)), (3, 512, 585))       # DMA async sizes
        self.assertEqual(uword(0x170), DATA + 0xFFEC0)     # header words in the guest frame
        self.assertEqual(word(0x17C), 1)                   # read set-up rerun argument

    def test_native_libcd_dma_entries(self):
        """The native sector DMA entries (emitter overrides) over a synthetic
        disc: ReadN makes a sector ready, the synchronous entry transfers its
        first words and restores COM_DELAY, and the asynchronous entry then
        transfers the following words from the same FIFO."""
        raw = bytearray()
        for n in range(4):
            sector = bytearray(2352)
            sector[1:11] = b"\xff" * 10
            sector[12:16] = bytes([0, 2, n, 1])
            for i in range(512):
                sector[24 + 4 * i:28 + 4 * i] = (0xA5000000 + n * 512 + i).to_bytes(4, "little")
            raw += sector
        (self.tmp / "dma.bin").write_bytes(bytes(raw))
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA); a.lui(T0, 0x1F80)
        for offset, value in ((0x100, 0x1F801800), (0x104, 0x1F801803), (0x108, 0x1F801018),
                              (0x10C, 0x1F801020), (0x110, 0x1F8010F0), (0x114, 0x1F8010B0),
                              (0x118, 0x1F8010B4), (0x11C, 0x1F8010B8)):
            a.li(T1, value); a.sw(T1, offset, S0)

        def command(number, params=()):
            a.sb(ZERO, 0x1800, T0)
            for param in params:
                a.addiu(T1, ZERO, param); a.sb(T1, 0x1802, T0)
            a.addiu(T1, ZERO, number); a.sb(T1, 0x1801, T0)
            a.jal("cdwait"); a.nop()

        def snapshot_regs(base):
            for i, offset in enumerate((0x1018, 0x1020, 0x10F0, 0x10B4, 0x10B8)):
                a.lw(T1, offset, T0); a.nop(); a.sw(T1, base + 4 * i, S0)

        command(0x0E, (0,))                                # Setmode: plain 2048-byte sectors
        command(0x02, (0, 2, 0))                           # Setloc 00:02:00 (LBA 0)
        command(0x06)                                      # ReadN: first the reading answer...
        a.jal("cdwait"); a.nop()                           # ...then the sector-ready answer
        a.li(A0, DATA + 0x1000); a.addiu(A1, ZERO, 3); a.jal("dmasync"); a.nop(); a.sw(V0, 0x20, S0)
        snapshot_regs(0x40)
        a.li(T2, DATA + 0x1000)
        for i in range(3):
            a.lw(T1, 4 * i, T2); a.nop(); a.sw(T1, 4 * i, S0)
        a.li(A0, DATA + 0x1100); a.addiu(A1, ZERO, 2); a.jal("dmaasync"); a.nop(); a.sw(V0, 0x24, S0)
        snapshot_regs(0x54)
        a.li(T2, DATA + 0x1100)
        for i in range(2):
            a.lw(T1, 4 * i, T2); a.nop(); a.sw(T1, 0xC + 4 * i, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("cdwait")                                  # one CD interrupt, acknowledged
        a.lui(T0, 0x1F80); a.addiu(T1, ZERO, 1); a.sb(T1, 0x1800, T0)
        a.label("cdwait_poll"); a.lbu(T1, 0x1803, T0); a.nop()
        a.andi(T1, T1, 0x1F); a.beq(T1, ZERO, "cdwait_poll"); a.nop()
        a.lbu(V0, 0x1801, T0); a.addiu(T1, ZERO, 0x1F); a.sb(T1, 0x1803, T0); a.jr(RA); a.nop()
        a.label("dmasync"); a.jr(RA); a.nop()              # native (tests/harness.c)
        a.label("dmaasync"); a.jr(RA); a.nop()             # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cddma", overrides={"dmasync": "harness_cd_dma_sync",
                                           "dmaasync": "harness_cd_dma_async"},
            env={"HARNESS_DISC": str(self.tmp / "dma.bin")})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0x20), word(0x24)), (1, 1))
        self.assertEqual((uword(0), uword(4), uword(8)), (0xA5000000, 0xA5000001, 0xA5000002))
        self.assertEqual((uword(0xC), uword(0x10)), (0xA5000003, 0xA5000004))
        self.assertEqual((uword(0x40), word(0x44), uword(0x48), uword(0x4C), uword(0x50)),
                         (0x00020943, 4901, 0x0765C321, 0x00010003, 0))
        self.assertEqual((uword(0x54), word(0x58), uword(0x5C), uword(0x60), uword(0x64)),
                         (0x21020843, 4901, 0x0765C321, 0x00010002, 0x00400100))

    def test_native_libcd_stream_start(self):
        """The native streaming start (emitter override): always sends Setmode
        and ReadS, and only for a mode with its 0x100 bit records the 0x20
        flag and installs the two streaming callbacks."""
        a = Asm(BASE)
        a.label("control_stub")
        a.li(T0, DATA); a.lw(T2, 0x120, T0); a.nop(); a.addiu(T1, T2, 1); a.sw(T1, 0x120, T0)
        a.addiu(T3, T0, 0x130); a.addu(T3, T3, T2); a.sb(A0, 0, T3)
        a.addiu(T2, ZERO, 14); a.bne(A0, T2, "control_done"); a.nop()
        a.lbu(T1, 0, A1); a.nop(); a.sw(T1, 0x128, T0)
        a.label("control_done"); a.addiu(V0, A0, 100); a.jr(RA); a.nop()

        def reg_stub(label, count, last):
            a.label(label)
            a.li(T0, DATA); a.lw(T1, count, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, count, T0)
            a.sw(A0, last, T0); a.addu(V0, ZERO, ZERO); a.jr(RA); a.nop()

        reg_stub("extra_stub", 0x140, 0x144)
        reg_stub("data_stub", 0x148, 0x14C)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, name in ((0x104, "control_stub"), (0x108, "extra_stub"), (0x10C, "data_stub")):
            a.li(T1, a.labels[name]); a.sw(T1, slot, S0)
        a.li(T1, 0x55); a.sw(T1, 0x100, S0)                # flag sentinel

        def call_start(mode, out, flag_out, byte_out):
            a.li(A0, mode); a.jal("start"); a.nop(); a.sw(V0, out, S0)
            a.lw(T1, 0x100, S0); a.nop(); a.sw(T1, flag_out, S0)
            a.lw(T1, 0x128, S0); a.nop(); a.sw(T1, byte_out, S0)

        call_start(0x0040, 0, 0x20, 0x30)                  # no streaming bit
        call_start(0x0120, 4, 0x24, 0x34)                  # streaming, 0x20 set
        call_start(0x0100, 8, 0x28, 0x38)                  # streaming, 0x20 clear
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("start"); a.jr(RA); a.nop()                # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdstreamstart", overrides={"start": "harness_cd_stream_start"},
            roots=["control_stub", "extra_stub", "data_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(4), word(8)), (127, 127, 127))        # ReadS answers
        self.assertEqual((word(0x20), word(0x24), word(0x28)), (0x55, 0, 1))   # mode flag word
        self.assertEqual((word(0x30), word(0x34), word(0x38)), (0x40, 0x20, 0))
        self.assertEqual(ram[0x130:0x136], bytes([14, 27, 14, 27, 14, 27]))
        self.assertEqual((word(0x140), word(0x148)), (2, 2))
        self.assertEqual((uword(0x144), uword(0x14C)), (DATA + 0x110, DATA + 0x114))

    def test_native_libcd_stream_setup(self):
        """The native streaming set-up (emitter override): stores its first
        arguments through the guest helper, clears the ring state, and records
        the mode bit, callback and stack fifth argument."""
        a = Asm(BASE)
        a.label("store_stub")                              # the guest helper's three stores
        a.li(T0, DATA); a.lw(T1, 0x1A4, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1A4, T0)
        a.sw(A0, 0x138, T0); a.sw(A1, 0x114, T0); a.sw(A2, 0x134, T0)
        a.addiu(V0, ZERO, 0x777); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA); a.li(T1, a.labels["store_stub"]); a.sw(T1, 0x1A0, S0)

        def fill():
            for offset in (0x100, 0x108, 0x110, 0x118, 0x130, 0x190, 0x194):
                a.li(T1, 0x55555555); a.sw(T1, offset, S0)
            a.li(T1, 0xAAAABBBB); a.sw(T1, 0x104, S0)

        def call_setup(mode, arg1, arg2, callback, fifth, out):
            fill()
            a.addiu(A0, ZERO, mode); a.li(A1, arg1); a.li(A2, arg2); a.li(A3, callback)
            a.li(T1, fifth); a.sw(T1, 16, SP)
            a.jal("setup"); a.nop(); a.sw(V0, out, S0)

        def snap(out, offset):
            a.lw(T1, offset, S0); a.nop(); a.sw(T1, out, S0)

        call_setup(3, 0x11111111, 0x22222222, DATA + 0x90, 0x44444444, 0)
        for out, offset in ((0x20, 0x100), (0x24, 0x104), (0x28, 0x108), (0x2C, 0x110),
                            (0x30, 0x118), (0x34, 0x130), (0x38, 0x190), (0x3C, 0x194)):
            snap(out, offset)
        call_setup(2, 0x33333333, 0x44444444, DATA + 0x94, 0x55555555, 4)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("setup"); a.jr(RA); a.nop()                # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdstreamsetup", overrides={"setup": "harness_cd_stream_setup"},
            roots=["store_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(4)), (0x777, 0x777))
        self.assertEqual((word(0x20), uword(0x24), word(0x28), word(0x2C), word(0x30), word(0x34)),
                         (0, 0xAAAA0000, 1, 0, 0, 0))
        self.assertEqual((uword(0x38), uword(0x3C)), (DATA + 0x90, 0x44444444))
        self.assertEqual((word(0x100), uword(0x104), word(0x108), uword(0x114), uword(0x134),
                          word(0x138)), (0, 0xAAAA0000, 0, 0x33333333, 0x44444444, 1))
        self.assertEqual((uword(0x190), uword(0x194)), (DATA + 0x94, 0x55555555))
        self.assertEqual(word(0x1A4), 2)

    def test_native_libcd_stream_ring(self):
        """The native streaming ring entries (emitter overrides): release
        clears a counted run of state-4 entries and leaves the read index
        after them; read wraps on state 1 and hands out a state-2 entry."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA); a.li(T1, DATA + 0x100); a.sw(T1, 0xC0, S0)

        def set_word(offset, value):
            a.li(T1, value); a.sw(T1, offset, S0)

        def set_entry(index, state, count=None):
            a.li(T2, DATA + 0x100); a.addiu(T1, ZERO, state); a.sh(T1, index * 32, T2)
            if count is not None:
                a.addiu(T1, ZERO, count); a.sh(T1, index * 32 + 6, T2)

        def snap_word(out, offset):
            a.lw(T1, offset, S0); a.nop(); a.sw(T1, out, S0)

        def snap_entry(out, index):
            a.li(T2, DATA + 0x100); a.lhu(T1, index * 32, T2); a.nop(); a.sw(T1, out, S0)

        set_word(0xC4, 2); set_word(0xAC, 99)
        set_entry(2, 4, 3); set_entry(3, 0x7777); set_entry(4, 0x7777); set_entry(5, 0x7777)
        a.li(A0, DATA + 0x100 + 2 * 32 + 2 * 2016); a.jal("release"); a.nop(); a.sw(V0, 0, S0)
        snap_word(0x20, 0xAC)
        for out, index in ((0x24, 2), (0x28, 3), (0x2C, 4), (0x30, 5)):
            snap_entry(out, index)
        set_word(0xC4, 0); set_word(0xAC, 99); set_entry(1, 2, 3)
        a.li(A0, DATA + 0x100 + 2016); a.jal("release"); a.nop(); a.sw(V0, 4, S0)
        snap_word(0x34, 0xAC)
        set_entry(3, 4, 0)
        a.li(A0, DATA + 0x100 + 3 * 2016); a.jal("release"); a.nop(); a.sw(V0, 8, S0)
        snap_word(0x38, 0xAC); snap_entry(0x3C, 3)

        def call_read(out):
            set_word(0xC8, 0x55555555); set_word(0xCC, 0x55555555)
            a.li(A0, DATA + 0xC8); a.li(A1, DATA + 0xCC); a.jal("read"); a.nop(); a.sw(V0, out, S0)

        set_word(0xAC, 1); set_word(0xB4, 0); set_word(0xC4, 2); set_entry(1, 2)
        call_read(0x40); snap_word(0x50, 0xC8); snap_word(0x54, 0xCC); snap_entry(0x58, 1)
        set_word(0xAC, 2); set_entry(2, 3)
        call_read(0x44); snap_word(0x5C, 0xC8); snap_word(0x60, 0xCC); snap_entry(0x64, 2)
        set_word(0xAC, 3); set_word(0xB4, 1); set_entry(3, 1); set_entry(0, 2)
        call_read(0x48); snap_word(0x68, 0xC8); snap_word(0x6C, 0xCC)
        snap_entry(0x70, 3); snap_entry(0x74, 0); snap_word(0x78, 0xAC)
        set_word(0xAC, 4); set_word(0xB4, 0); set_entry(4, 1); set_entry(0, 3)
        call_read(0x4C)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("release"); a.jr(RA); a.nop()              # native (tests/harness.c)
        a.label("read"); a.jr(RA); a.nop()                 # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdstreamring", overrides={"release": "harness_cd_stream_release",
                                                  "read": "harness_cd_stream_read"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        half = lambda o: int.from_bytes(ram[o:o + 2], "little")  # noqa: E731
        self.assertEqual((word(0), word(4), word(8)), (0, 1, 0))
        self.assertEqual((word(0x20), word(0x24), word(0x28), word(0x2C), word(0x30)),
                         (5, 0, 0, 0, 0x7777))
        self.assertEqual((word(0x34), word(0x38), word(0x3C)), (99, 3, 4))
        self.assertEqual((word(0x40), word(0x44), word(0x48), word(0x4C)), (0, 1, 0, 1))
        self.assertEqual((uword(0x50), uword(0x54), word(0x58)),
                         (DATA + 0x100 + 2 * 32 + 2016, DATA + 0x100 + 32, 4))
        self.assertEqual((uword(0x5C), uword(0x60), word(0x64)), (0x55555555, 0x55555555, 3))
        self.assertEqual((uword(0x68), uword(0x6C), word(0x70), word(0x74), word(0x78)),
                         (DATA + 0x100 + 2 * 32, DATA + 0x100, 0, 4, 0))
        self.assertEqual((word(0xAC), uword(0xC8), uword(0xCC)), (0, 0x55555555, 0x55555555))
        self.assertEqual((half(0x100), half(0x100 + 4 * 32)), (3, 1))

    def test_native_libcd_stream_stop(self):
        """The native streaming stop (emitter override): clears the callback
        pair selected by the mode word inside the critical section and writes
        both CD port bytes before leaving it."""
        a = Asm(BASE)

        def log_stub(label, ident, answer=0):
            a.label(label)
            a.li(T0, DATA); a.lw(T2, 0x14C, T0); a.nop(); a.addiu(T1, T2, 1); a.sw(T1, 0x14C, T0)
            a.addiu(T3, T0, 0x150); a.addu(T3, T3, T2); a.addiu(T1, ZERO, ident); a.sb(T1, 0, T3)
            a.addiu(T3, T0, 0x160); a.addu(T3, T3, T2); a.sb(A0, 0, T3)
            a.addiu(V0, ZERO, answer); a.jr(RA); a.nop()

        log_stub("enter_stub", 1)
        log_stub("modeextra_stub", 2)
        log_stub("modedata_stub", 3)
        log_stub("extra_stub", 4)
        log_stub("data_stub", 5)
        log_stub("exit_stub", 6, 0x777)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, name in ((0x10C, "enter_stub"), (0x110, "exit_stub"), (0x114, "extra_stub"),
                           (0x118, "data_stub"), (0x11C, "modeextra_stub"), (0x120, "modedata_stub")):
            a.li(T1, a.labels[name]); a.sw(T1, slot, S0)
        a.li(T1, DATA + 0x130); a.sw(T1, 0x104, S0)
        a.li(T1, DATA + 0x134); a.sw(T1, 0x108, S0)

        def call_stop(mode, out, port_out):
            a.li(T1, mode); a.sw(T1, 0x100, S0)
            a.li(T1, 0xFFFFFFFF); a.sw(T1, 0x130, S0); a.sw(T1, 0x134, S0)
            a.jal("stop"); a.nop(); a.sw(V0, out, S0)
            a.lw(T1, 0x130, S0); a.nop(); a.sw(T1, port_out, S0)
            a.lw(T1, 0x134, S0); a.nop(); a.sw(T1, port_out + 4, S0)

        call_stop(1, 0, 0x20)
        call_stop(0, 4, 0x28)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("stop"); a.jr(RA); a.nop()                 # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdstreamstop", overrides={"stop": "harness_cd_stream_stop"},
            roots=["enter_stub", "exit_stub", "extra_stub", "data_stub", "modeextra_stub",
                   "modedata_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(4)), (0x777, 0x777))
        self.assertEqual(ram[0x150:0x158], bytes([1, 2, 3, 6, 1, 4, 5, 6]))
        self.assertEqual(ram[0x160:0x168], bytes(8))       # every clear passed callback 0
        self.assertEqual((uword(0x20), uword(0x24), uword(0x28), uword(0x2C)),
                         (0xFFFFFF00, 0xFFFFFF00, 0xFFFFFF00, 0xFFFFFF00))

    def test_native_libcd_stream_sector_count(self):
        """The native streaming sector-count callback (emitter override):
        marks and copies the current entry, advances to the next index, calls
        the user callback when installed, and clears the pending word."""
        a = Asm(BASE)
        a.label("user_stub")
        a.li(T0, DATA); a.lw(T1, 0x1A0, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1A0, T0)
        a.sw(A0, 0x1A4, T0); a.sw(A1, 0x1A8, T0); a.lw(V0, 0x1AC, T0); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA); a.li(T1, DATA + 0x100); a.sw(T1, 0xC0, S0)
        a.li(T1, 0x2468); a.sw(T1, 0x1AC, S0)

        def set_word(offset, value):
            a.li(T1, value); a.sw(T1, offset, S0)

        def set_entry(index, trailing, word8):
            a.li(T2, DATA + 0x100)
            a.li(T1, trailing); a.sw(T1, index * 32 + 28, T2)
            a.li(T1, word8); a.sw(T1, index * 32 + 8, T2)
            a.addiu(T1, ZERO, 0x7777); a.sh(T1, index * 32, T2)

        def snap_word(out, offset):
            a.lw(T1, offset, S0); a.nop(); a.sw(T1, out, S0)

        def snap_entry(out, index):
            a.li(T2, DATA + 0x100); a.lhu(T1, index * 32, T2); a.nop(); a.sw(T1, out, S0)

        set_word(0xA8, 2); set_word(0xA4, 7); set_word(0x9C, 99)
        a.li(T1, a.labels["user_stub"]); a.sw(T1, 0x190, S0)
        set_entry(2, 0x11223344, 0x55667788)
        a.li(A1, DATA + 0x90); a.jal("count"); a.nop(); a.sw(V0, 0, S0)
        snap_entry(0x20, 2); snap_word(0x24, 0x180); snap_word(0x28, 0x184)
        snap_word(0x2C, 0xA8); snap_word(0x30, 0x9C); snap_word(0x34, 0x1A4); snap_word(0x38, 0x1A8)
        set_word(0xA8, 3); set_word(0xA4, 9); set_word(0x9C, 88); set_word(0x190, 0)
        set_entry(3, 0xAABBCCDD, 0x13579BDF)
        a.li(A1, DATA + 0x94); a.jal("count"); a.nop(); a.sw(V0, 4, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("count"); a.jr(RA); a.nop()                # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdstreamcount", overrides={"count": "harness_cd_stream_sector_count"},
            roots=["user_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        half = lambda o: int.from_bytes(ram[o:o + 2], "little")  # noqa: E731
        self.assertEqual((uword(0), uword(4)), (0x2468, 0x13579BDF))
        self.assertEqual((word(0x20), uword(0x24), uword(0x28), word(0x2C), word(0x30)),
                         (2, 0x11223344, 0x55667788, 7, 0))
        self.assertEqual(uword(0x38), DATA + 0x90)
        self.assertEqual(uword(0x34), a.labels["user_stub"])  # called with its own address in a0
        self.assertEqual((half(0x100 + 3 * 32), uword(0x180), uword(0x184), word(0xA8), word(0x9C)),
                         (2, 0xAABBCCDD, 0x13579BDF, 9, 0))
        self.assertEqual(word(0x1A0), 1)

    def test_native_libcd_stream_reset(self):
        """The native streaming reset (emitter override): clears the indexes,
        pending and remaining state words, and passes the saved ring count
        to the guest entry-clear helper."""
        a = Asm(BASE)
        a.label("clear_stub")
        a.li(T0, DATA); a.lw(T1, 0x1A4, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x1A4, T0)
        a.sw(A0, 0x1A8, T0); a.sw(A1, 0x1AC, T0); a.addiu(V0, ZERO, 0x777); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA); a.li(T1, a.labels["clear_stub"]); a.sw(T1, 0x1A0, S0)

        def fill(count):
            for offset in (0x80, 0x8C, 0x9C, 0xA4, 0xA8, 0xAC):
                a.li(T1, 0x55555555); a.sw(T1, offset, S0)
            a.li(T1, 0xAAAABBBB); a.sw(T1, 0x84, S0)
            a.addiu(T1, ZERO, count); a.sw(T1, 0xC4, S0)

        def snap(out, offset):
            a.lw(T1, offset, S0); a.nop(); a.sw(T1, out, S0)

        fill(5); a.jal("reset"); a.nop(); a.sw(V0, 0, S0)
        for out, offset in ((0x20, 0x80), (0x24, 0x84), (0x28, 0x8C), (0x2C, 0x9C),
                            (0x30, 0xA4), (0x34, 0xA8), (0x38, 0xAC), (0x3C, 0x1A8),
                            (0x40, 0x1AC)):
            snap(out, offset)
        fill(0); a.jal("reset"); a.nop(); a.sw(V0, 4, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("reset"); a.jr(RA); a.nop()                # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdstreamreset", overrides={"reset": "harness_cd_stream_reset"},
            roots=["clear_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0), word(4)), (0x777, 0x777))
        self.assertEqual((word(0x20), uword(0x24), word(0x28), word(0x2C), word(0x30),
                          word(0x34), word(0x38)), (0, 0xAAAA0000, 0, 0, 0, 0, 0))
        self.assertEqual((word(0x3C), word(0x40)), (0, 5))  # helper got (0, saved count)
        self.assertEqual((word(0x80), uword(0x84), word(0x8C), word(0x9C), word(0xA4),
                          word(0xA8), word(0xAC), word(0xC4)), (0, 0xAAAA0000, 0, 0, 0, 0, 0, 0))
        self.assertEqual((word(0x1A4), word(0x1A8), word(0x1AC)), (2, 0, 0))

    def test_native_libcd_stream_handler(self):
        """The native streaming data handler (emitter override): early exits
        for a pending sector, a not-ready wait, a flagged result and an
        occupied ring entry; a DMA header fetch that then fails its tag
        check (status 5); a first sector in copy mode that marks its entry
        and calls the user callback (status 8); and a last sector in copy
        mode that copies its 504 data words, marks the entry 3 and calls
        the sector-count callback (status 10)."""
        a = Asm(BASE)
        a.label("wait_stub")
        a.li(T0, DATA)
        a.lw(T1, 0x148, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x148, T0)
        a.lw(T1, 0x144, T0); a.nop(); a.sb(T1, 0, A1)
        a.lw(V0, 0x140, T0); a.nop(); a.jr(RA); a.nop()
        a.label("dma_stub")
        a.li(T0, DATA)
        a.sw(A0, 0x160, T0); a.sw(A1, 0x164, T0); a.sw(A2, 0x168, T0); a.sw(A3, 0x16C, T0)
        a.lw(T1, 16, SP); a.nop(); a.sw(T1, 0x170, T0)
        a.lw(T1, 20, SP); a.nop(); a.sw(T1, 0x174, T0)
        a.lw(T1, 0x14C, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x14C, T0)
        a.addiu(V0, ZERO, 0); a.jr(RA); a.nop()
        a.label("count_stub")
        a.li(T0, DATA)
        a.lw(T1, 0x150, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x150, T0)
        a.jr(RA); a.nop()
        a.label("cb_stub")
        a.li(T0, DATA)
        a.lw(T1, 0x154, T0); a.nop(); a.addiu(T1, T1, 1); a.sw(T1, 0x154, T0)
        a.sw(A0, 0x158, T0)
        a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)

        def setw(off, val):
            a.li(T1, val); a.sw(T1, off, S0)

        def snap(out, off):
            a.lw(T1, off, S0); a.nop(); a.sw(T1, out, S0)

        for off, val in ((0x110, DATA + 0x340), (0x114, DATA + 0x344), (0x118, DATA + 0x348),
                         (0x11C, DATA + 0x34C), (0x120, DATA + 0x350), (0x124, DATA + 0x354),
                         (0x128, DATA + 0x358), (0x130, a.labels["wait_stub"]),
                         (0x134, a.labels["dma_stub"]), (0x138, a.labels["count_stub"]),
                         (0x108, a.labels["cb_stub"])):
            setw(off, val)

        def reset_state():
            for off in range(0x80, 0xC8, 4):
                a.sw(ZERO, off, S0)
            for off in (0x400, 0x420, 0x440, 0x460):
                a.sw(ZERO, off, S0)
            setw(0xC0, DATA + 0x400); setw(0xC4, 4); setw(0x98, 7); setw(0x10C, 0x1234)
            a.sw(ZERO, 0x100, S0); a.sw(ZERO, 0x140, S0); a.sw(ZERO, 0x144, S0)
            setw(0x344, 0xABABABAB)
            a.sw(ZERO, 0x354, S0); a.sw(ZERO, 0x358, S0)

        def fill_sector(base, idx, total, count, tag):
            a.li(T2, base)
            setw_ = lambda val, off: (a.li(T1, val), a.sw(T1, off, T2))  # noqa: E731
            setw_(0x1C000160, 0); setw_((total << 16) | idx, 4); setw_(count, 8)
            for off in (12, 16, 20, 24, 28):
                a.sw(ZERO, off, T2)
            a.addiu(T2, T2, 32); a.addiu(T3, ZERO, 0); a.li(T1, 504)
            a.label("fill" + tag)
            a.addiu(T0, T3, 0x1000); a.sw(T0, 0, T2); a.addiu(T2, T2, 4); a.addiu(T3, T3, 1)
            a.sltu(T0, T3, T1); a.bne(T0, ZERO, "fill" + tag); a.nop()

        reset_state(); setw(0x9C, 1)                       # pending already set
        a.jal("handler"); a.nop(); snap(0x00, 0x10C)
        reset_state(); setw(0x140, 5)                      # wait answers 5
        a.jal("handler"); a.nop(); snap(0x04, 0x10C)
        reset_state(); setw(0x144, 4)                      # result byte bit 2
        a.jal("handler"); a.nop(); snap(0x08, 0x10C)
        reset_state(); setw(0x400, 9)                      # ring entry occupied
        a.jal("handler"); a.nop(); snap(0x0C, 0x10C)
        reset_state(); setw(0x100, 1)                      # DMA header, bad tag
        a.jal("handler"); a.nop(); snap(0x78, 0x10C)
        reset_state()                                      # first sector, copy mode
        fill_sector(DATA + 0x2000, 0, 5, 3, "a")
        setw(0xB0, DATA + 0x2000)
        a.jal("handler"); a.nop()
        snap(0x10, 0x10C); snap(0x14, 0xA0); snap(0x18, 0x80); snap(0x1C, 0xB8)
        snap(0x20, 0x400); snap(0x24, 0x41C)
        reset_state()                                      # last sector, copy mode
        fill_sector(DATA + 0x2000, 1, 2, 3, "b")
        setw(0xB0, DATA + 0x2000); setw(0x84, 1); setw(0x80, 3); setw(0x90, 0xBEEF)
        a.jal("handler"); a.nop()
        snap(0x30, 0x10C); snap(0x40, 0x400)
        snap(0x48, 0x480); snap(0x4C, 0x484); snap(0x50, 0x480 + 4 * 503)
        snap(0x68, 0x34C); snap(0x6C, 0x350)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("handler"); a.jr(RA); a.nop()              # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "cdstreamhandler", overrides={"handler": "harness_cd_stream_handler"},
            roots=["wait_stub", "dma_stub", "count_stub", "cb_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0x00), word(0x04), word(0x08), word(0x0C), word(0x78)),
                         (0x1234, 0x1234, 3, 4, 5))
        self.assertEqual((word(0x160), uword(0x164), word(0x168), word(0x16C),
                          hex(uword(0x170)), word(0x174)),
                         (3, DATA + 0x400, 0, 8, "0x11000000", 0))
        self.assertEqual((word(0x10), word(0x14), word(0x18), word(0x1C), uword(0x20), uword(0x24)),
                         (8, 1, 3, 1, 0x1C000001, 0xABABABAB))
        self.assertEqual((word(0x154), uword(0x158)), (1, DATA + 0x400))
        self.assertEqual((word(0x30), uword(0x40), word(0x48), word(0x4C), word(0x50)),
                         (10, 0x1C000003, 0x1000, 0x1001, 0x11F7))
        self.assertEqual((hex(uword(0x68)), word(0x6C)), ("0x21020843", 4901))
        self.assertEqual((word(0xA4), word(0x9C), word(0x98), word(0xA0), word(0x80),
                          word(0x84), uword(0xBC)),
                         (1, 1, 0xBEEF, 1, 0, 0, DATA + 0x480))
        self.assertEqual((word(0x148), word(0x14C), word(0x150)), (6, 1, 1))

    def test_native_libgte_setters_sqrt_normalize(self):
        """The first native libgte entries (emitter overrides): the rotation
        and translation setters copy a matrix's words into the GTE control
        registers, the geometry setters shift the offsets and set the
        projection plane, the square root normalizes by the leading-zero
        count through the layout's table (filled here with the index itself,
        so the results are arithmetic on it), and the long/short normalize
        entries square and sum in the GTE and scale by the constant 4096
        table, which leaves the components to be shifted back by the count.
        The scaled square root runs the same inputs for comparison."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for i in range(8):                                    # matrix words 0..28
            a.li(T1, 0x100 + i); a.sw(T1, 0x80 + 4 * i, S0)
        a.li(A0, DATA + 0x80); a.jal("setrot"); a.nop()
        a.li(A0, DATA + 0x80); a.jal("settrans"); a.nop()
        for reg in range(8):
            a.cfc2(T1, reg); a.nop(); a.sw(T1, 4 * reg, S0)
        a.addiu(A0, ZERO, 3); a.addiu(A1, ZERO, -2); a.jal("geomoff"); a.nop()
        a.addiu(A0, ZERO, 320); a.jal("geomscr"); a.nop()
        for i, reg in enumerate((24, 25, 26)):
            a.cfc2(T1, reg); a.nop(); a.sw(T1, 0x20 + 4 * i, S0)
        a.li(T2, DATA + 0x300); a.addiu(T3, ZERO, 0); a.li(T1, 128)   # sqrt table: entry = index
        a.label("fillsqrt")
        a.sh(T3, 0, T2); a.addiu(T2, T2, 2); a.addiu(T3, T3, 1)
        a.sltu(T0, T3, T1); a.bne(T0, ZERO, "fillsqrt"); a.nop()
        a.li(T2, DATA + 0x400); a.addiu(T3, ZERO, 0)                  # rsqrt table: all 4096
        a.label("fillrsqrt")
        a.li(T0, 4096); a.sh(T0, 0, T2); a.addiu(T2, T2, 2); a.addiu(T3, T3, 1)
        a.sltu(T0, T3, T1); a.bne(T0, ZERO, "fillrsqrt"); a.nop()
        a.addiu(A0, ZERO, 0); a.jal("sqrt"); a.nop(); a.sw(V0, 0x30, S0)
        a.addiu(A0, ZERO, 25); a.jal("sqrt"); a.nop(); a.sw(V0, 0x34, S0)
        a.li(A0, 100 << 24); a.jal("sqrt"); a.nop(); a.sw(V0, 0x38, S0)
        a.addiu(A0, ZERO, 0); a.jal("sqrts"); a.nop(); a.sw(V0, 0x68, S0)
        a.addiu(A0, ZERO, 25); a.jal("sqrts"); a.nop(); a.sw(V0, 0x6C, S0)
        a.li(A0, 100 << 24); a.jal("sqrts"); a.nop(); a.sw(V0, 0x70, S0)
        for i, v in enumerate((3, 4, 0)):                             # long vector (3,4,0)
            a.li(T1, v); a.sw(T1, 0xA0 + 4 * i, S0)
        a.li(A0, DATA + 0xA0); a.li(A1, DATA + 0xB0); a.jal("norml"); a.nop(); a.sw(V0, 0x3C, S0)
        for i in range(3):
            a.lw(T1, 0xB0 + 4 * i, S0); a.nop(); a.sw(T1, 0x40 + 4 * i, S0)
        for i, v in enumerate((0, 5, 0)):                             # short vector (0,5,0)
            a.li(T1, v); a.sh(T1, 0xC0 + 2 * i, S0)
        a.li(A0, DATA + 0xC0); a.li(A1, DATA + 0xC8); a.jal("norms"); a.nop(); a.sw(V0, 0x4C, S0)
        for i in range(3):
            a.lh(T1, 0xC8 + 2 * i, S0); a.nop(); a.sw(T1, 0x50 + 4 * i, S0)
        a.li(A0, DATA + 0xA0); a.li(A1, DATA + 0xD0); a.jal("normls"); a.nop()   # long in, short out
        for i in range(3):
            a.lh(T1, 0xD0 + 2 * i, S0); a.nop(); a.sw(T1, 0x5C + 4 * i, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        for name in ("setrot", "settrans", "geomoff", "geomscr", "sqrt", "sqrts", "norml", "norms", "normls"):
            a.label(name); a.jr(RA); a.nop()                          # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "gtelib", overrides={"setrot": "harness_gte_set_rot",
                                            "settrans": "harness_gte_set_trans",
                                            "geomoff": "harness_gte_geom_offset",
                                            "geomscr": "harness_gte_geom_screen",
                                            "sqrt": "harness_gte_sqrt",
                                            "sqrts": "harness_gte_sqrt_scaled",
                                            "norml": "harness_gte_normalize_long",
                                            "norms": "harness_gte_normalize_short",
                                            "normls": "harness_gte_normalize_lts"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(tuple(word(4 * i) for i in range(8)),
                         (0x100, 0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107))
        self.assertEqual((uword(0x20), uword(0x24), word(0x28)), (0x30000, 0xFFFE0000, 320))
        self.assertEqual((word(0x30), word(0x34), word(0x38)), (0, 2, 36 << 9))
        # The scaled form widens by (31 - count) / 2 then shifts down 12:
        # for 25 the table's 36 shifted by 2 vanishes; for 100<<24 it is
        # the plain form's 36<<9 shifted down 6 more.
        self.assertEqual((word(0x68), word(0x6C), word(0x70)), (0, 0, 36 << 3))
        # The GPF results keep their 12 fraction bits in the IR reads, so the
        # components come back as (3,4,0) << 12 and (0,5,0) << 12, each
        # shifted right by the count's (31-26)/2 = 2.
        self.assertEqual((word(0x3C), word(0x40), word(0x44), word(0x48)), (25, 3072, 4096, 0))
        self.assertEqual((word(0x4C), word(0x50), word(0x54), word(0x58)), (25, 0, 5120, 0))
        self.assertEqual((word(0x5C), word(0x60), word(0x64)), (3072, 4096, 0))

    def test_native_libgte_apply_and_rot_trans_pers(self):
        """The apply-matrix and one-vertex perspective entries: with an
        identity rotation matrix and translation (100, 200, 300), applying
        the matrix to (10, 20, 30) stores the long results (110, 220, 330)
        and clean flags; with no translation and H = 256, the perspective
        entry on (32, 64, 256) stores the same SXY2, IR0 and flags the GTE
        reads back, and answers the depth 256 >> 2. The depth FIFO reader
        then stores (0, 0, 0, 256), and the two depth-queue setters land
        in control registers 27 and 28. The matrix getter reads the
        identity and translation back, and the given-matrix apply with a
        twice-identity matrix doubles the vector into halfwords, and
        composing the identity with a matrix of elements 100..900
        reproduces that matrix in place, translation words untouched,
        and the into-second form doubles it the same way in place;
        the into-third form copies it on to fresh ground; the long-vector
        apply round-trips (70000, -40000, 123456) through the identity.
        The depth-range setup on (100, 1100, 1000) installs DQA -28 and
        DQB 4505<<12 through its setters, and stays quiet 50 apart.
        First,
        the geometry init runs its guest helper stub, sets the COP2 bit
        in the status register it answers, and loads the defaults."""
        a = Asm(BASE)
        a.label("inithelper")
        a.li(T0, DATA); a.addiu(T1, ZERO, 0x5A5A); a.sw(T1, 0x1A8, T0); a.jr(RA); a.nop()
        a.label("dqa_stub")
        a.li(T0, DATA); a.sw(A0, 0xD8, T0); a.lw(T1, 0x128, T0); a.nop()
        a.addiu(T1, T1, 1); a.sw(T1, 0x128, T0); a.jr(RA); a.nop()
        a.label("dqb_stub")
        a.li(T0, DATA); a.sw(A0, 0xDC, T0); a.lw(T1, 0x12C, T0); a.nop()
        a.addiu(T1, T1, 1); a.sw(T1, 0x12C, T0); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["inithelper"]); a.sw(T1, 0x1A0, S0)
        a.jal("initgeom"); a.nop(); a.sw(V0, 0x7C, S0)
        a.mfc0(T1, 12); a.nop(); a.sw(T1, 0x130, S0)
        for i, reg in enumerate((24, 25, 26, 27, 28, 29, 30)):
            a.cfc2(T1, reg); a.nop(); a.sw(T1, 0x134 + 4 * i, S0)
        for i, v in enumerate((0x1000, 0, 0x1000, 0, 0x1000, 100, 200, 300)):   # identity + translation
            a.li(T1, v); a.sw(T1, 0x80 + 4 * i, S0)
        a.li(A0, DATA + 0x80); a.jal("setrot"); a.nop()
        a.li(A0, DATA + 0x80); a.jal("settrans"); a.nop()
        a.li(A0, DATA + 0x100); a.jal("getmat"); a.nop()
        for i in range(8):
            a.lw(T1, 0x100 + 4 * i, S0); a.nop(); a.sw(T1, 0x4C + 4 * i, S0)
        a.li(T1, 10 | (20 << 16)); a.sw(T1, 0xC0, S0)
        a.li(T1, 30); a.sw(T1, 0xC4, S0)
        a.li(A0, DATA + 0xC0); a.li(A1, DATA + 0xC8); a.li(A2, DATA + 0xD4)
        a.jal("applyrot"); a.nop(); a.sw(V0, 0x00, S0)
        for i in range(3):
            a.lw(T1, 0xC8 + 4 * i, S0); a.nop(); a.sw(T1, 0x04 + 4 * i, S0)
        a.lw(T1, 0xD4, S0); a.nop(); a.sw(T1, 0x10, S0)
        for i, v in enumerate((0x2000, 0, 0x2000, 0, 0x2000)):   # twice-identity matrix
            a.li(T1, v); a.sw(T1, 0xA0 + 4 * i, S0)
        a.li(A0, DATA + 0xA0); a.li(A1, DATA + 0xC0); a.li(A2, DATA + 0x120)
        a.jal("applyshort"); a.nop(); a.sw(V0, 0x78, S0)
        for i in range(3):
            a.lh(T1, 0x120 + 2 * i, S0); a.nop(); a.sw(T1, 0x6C + 4 * i, S0)
        for i, v in enumerate((0x1000, 0, 0x1000, 0, 0x1000, 111, 222, 333)):
            a.li(T1, v); a.sw(T1, 0x1B0 + 4 * i, S0)          # identity, sentinel translation
        for i, v in enumerate((100 | (200 << 16), 300 | (400 << 16), 500 | (600 << 16),
                               700 | (800 << 16), 900)):
            a.li(T1, v); a.sw(T1, 0x1D0 + 4 * i, S0)          # elements 100..900
        a.li(A0, DATA + 0x1B0); a.li(A1, DATA + 0x1D0)
        a.jal("mulmat"); a.nop(); a.sw(V0, 0x164, S0)
        for i in range(5):
            a.lw(T1, 0x1B0 + 4 * i, S0); a.nop(); a.sw(T1, 0x150 + 4 * i, S0)
        for i, v in enumerate((0x2000, 0, 0x2000, 0, 0x2000)):
            a.li(T1, v); a.sw(T1, 0x1B0 + 4 * i, S0)          # twice-identity as the first matrix
        a.li(A0, DATA + 0x1B0); a.li(A1, DATA + 0x1D0)
        a.jal("mulmat2"); a.nop(); a.sw(V0, 0x180, S0)
        for i in range(5):
            a.lw(T1, 0x1D0 + 4 * i, S0); a.nop(); a.sw(T1, 0x16C + 4 * i, S0)
        for i, v in enumerate((0x1000, 0, 0x1000, 0, 0x1000)):
            a.li(T1, v); a.sw(T1, 0x1B0 + 4 * i, S0)          # identity again
        a.li(A0, DATA + 0x1B0); a.li(A1, DATA + 0x1D0); a.li(A2, DATA + 0x1F0)
        a.jal("mulmat3"); a.nop(); a.sw(V0, 0x198, S0)
        for i in range(5):
            a.lw(T1, 0x1F0 + 4 * i, S0); a.nop(); a.sw(T1, 0x184 + 4 * i, S0)
        for i, v in enumerate((70000, (-40000) % (1 << 32), 123456)):
            a.li(T1, v); a.sw(T1, 0x210 + 4 * i, S0)          # a long vector past 16 bits
        a.li(A0, DATA + 0x1B0); a.li(A1, DATA + 0x210); a.li(A2, DATA + 0x220)
        a.jal("applylong"); a.nop(); a.sw(V0, 0x1AC, S0)
        for i in range(3):
            a.lw(T1, 0x220 + 4 * i, S0); a.nop(); a.sw(T1, 0x1E4 + 4 * i, S0)
        for i in range(3):                                    # clear the translation
            a.sw(ZERO, 0x94 + 4 * i, S0)
        a.li(A0, DATA + 0x80); a.jal("setrot"); a.nop()
        a.li(A0, DATA + 0x80); a.jal("settrans"); a.nop()
        a.addiu(A0, ZERO, 0); a.addiu(A1, ZERO, 0); a.jal("geomoff"); a.nop()
        a.addiu(A0, ZERO, 256); a.jal("geomscr"); a.nop()
        a.li(T1, 32 | (64 << 16)); a.sw(T1, 0xC0, S0)
        a.li(T1, 256); a.sw(T1, 0xC4, S0)
        a.li(A0, DATA + 0xC0); a.li(A1, DATA + 0xE0); a.li(A2, DATA + 0xE4); a.li(A3, DATA + 0xE8)
        a.jal("rtpers"); a.nop(); a.sw(V0, 0x14, S0)
        a.mfc2(T1, 14); a.nop(); a.sw(T1, 0x18, S0)           # SXY2 read back
        a.mfc2(T1, 8); a.nop(); a.sw(T1, 0x1C, S0)            # IR0 read back
        a.cfc2(T1, 31); a.nop(); a.sw(T1, 0x20, S0)           # FLAG read back
        a.mfc2(T1, 19); a.nop(); a.sw(T1, 0x24, S0)           # SZ3 read back
        for i, off in enumerate((0xE0, 0xE4, 0xE8)):
            a.lw(T1, off, S0); a.nop(); a.sw(T1, 0x28 + 4 * i, S0)
        a.li(A0, DATA + 0xF0); a.li(A1, DATA + 0xF4); a.li(A2, DATA + 0xF8); a.li(A3, DATA + 0xFC)
        a.jal("depths"); a.nop()                              # the SZ FIFO after one RTPS
        for i in range(4):
            a.lw(T1, 0xF0 + 4 * i, S0); a.nop(); a.sw(T1, 0x34 + 4 * i, S0)
        a.addiu(A0, ZERO, -8); a.jal("deptha"); a.nop()
        a.li(A0, 0x1000); a.jal("depthb"); a.nop()
        a.cfc2(T1, 27); a.nop(); a.sw(T1, 0x44, S0)
        a.cfc2(T1, 28); a.nop(); a.sw(T1, 0x48, S0)
        a.li(T1, a.labels["dqa_stub"]); a.sw(T1, 0x230, S0)
        a.li(T1, a.labels["dqb_stub"]); a.sw(T1, 0x234, S0)
        a.addiu(A0, ZERO, 100); a.addiu(A1, ZERO, 1100); a.addiu(A2, ZERO, 1000)
        a.jal("depthrange"); a.nop()
        a.addiu(A0, ZERO, 100); a.addiu(A1, ZERO, 150); a.addiu(A2, ZERO, 1000)
        a.jal("depthrange"); a.nop()                          # under 100 apart: no calls
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        for name in ("setrot", "settrans", "geomoff", "geomscr", "applyrot", "rtpers",
                     "depths", "deptha", "depthb", "getmat", "applyshort", "initgeom", "mulmat",
                     "mulmat2", "mulmat3", "applylong", "depthrange"):
            a.label(name); a.jr(RA); a.nop()                  # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "gteapply", overrides={"setrot": "harness_gte_set_rot",
                                              "settrans": "harness_gte_set_trans",
                                              "geomoff": "harness_gte_geom_offset",
                                              "geomscr": "harness_gte_geom_screen",
                                              "applyrot": "harness_gte_apply_rot_trans",
                                              "rtpers": "harness_gte_rot_trans_pers",
                                              "depths": "harness_gte_store_depths",
                                              "deptha": "harness_gte_set_depth_a",
                                              "depthb": "harness_gte_set_depth_b",
                                              "getmat": "harness_gte_get_matrix",
                                              "applyshort": "harness_gte_apply_matrix_short",
                                              "initgeom": "harness_gte_init_geom",
                                              "mulmat": "harness_gte_mul_matrix",
                                              "mulmat2": "harness_gte_mul_matrix2",
                                              "mulmat3": "harness_gte_mul_matrix3",
                                              "applylong": "harness_gte_apply_matrix_long",
                                              "depthrange": "harness_gte_set_depth_range"},
            roots=["inithelper", "dqa_stub", "dqb_stub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((word(0x00), word(0x04), word(0x08), word(0x0C), uword(0x10)),
                         (0, 110, 220, 330, 0))
        self.assertEqual((word(0x14), word(0x24)), (64, 256))
        self.assertEqual((uword(0x28), uword(0x2C), uword(0x30)),
                         (uword(0x18), uword(0x1C), uword(0x20)))
        self.assertEqual(tuple(word(0x34 + 4 * i) for i in range(4)), (0, 0, 0, 256))
        self.assertEqual((word(0x44), word(0x48)), (-8, 0x1000))
        self.assertEqual(tuple(uword(0x4C + 4 * i) for i in range(8)),
                         (0x1000, 0, 0x1000, 0, 0x1000, 100, 200, 300))
        self.assertEqual((tuple(word(0x6C + 4 * i) for i in range(3)), uword(0x78)),
                         ((20, 40, 60), DATA + 0x120))
        self.assertEqual(word(0x1A8), 0x5A5A)                  # the guest helper ran
        self.assertEqual(uword(0x7C), uword(0x130))           # answers the status register
        self.assertTrue(uword(0x130) & 0x40000000)            # COP2 enabled
        self.assertEqual(tuple(word(0x134 + 4 * i) for i in range(7)),
                         (0, 0, 1000, -4194, 0x01400000, 341, 256))
        self.assertEqual(tuple(uword(0x150 + 4 * i) for i in range(5)),
                         (100 | (200 << 16), 300 | (400 << 16), 500 | (600 << 16),
                          700 | (800 << 16), 900))
        self.assertEqual((tuple(word(0x1C4 + 4 * i) for i in range(3)), uword(0x164)),
                         ((111, 222, 333), DATA + 0x1B0))
        self.assertEqual(tuple(uword(0x16C + 4 * i) for i in range(5)),
                         (200 | (400 << 16), 600 | (800 << 16), 1000 | (1200 << 16),
                          1400 | (1600 << 16), 1800))
        self.assertEqual(uword(0x180), DATA + 0x1D0)
        self.assertEqual(tuple(uword(0x184 + 4 * i) for i in range(5)),
                         (200 | (400 << 16), 600 | (800 << 16), 1000 | (1200 << 16),
                          1400 | (1600 << 16), 1800))
        self.assertEqual(uword(0x198), DATA + 0x1F0)
        self.assertEqual((tuple(word(0x1E4 + 4 * i) for i in range(3)), uword(0x1AC)),
                         ((70000, -40000, 123456), DATA + 0x220))
        self.assertEqual((word(0xD8), word(0xDC), word(0x128), word(0x12C)),
                         (-28, 4505 << 12, 1, 1))

    def test_native_libgte_rot_matrix(self):
        """The rotation-matrix builder over a synthetic trig table whose
        entry 0 is sine 0, cosine 1000h and whose entry 256 is sine and
        cosine both 1000h: zero angles build the identity, and a first
        angle of -256 negates its sine through the web of products. The
        second builder (first angle in the middle role) also builds the
        identity at zero, and at (-256, -256, 0) combines differently.
        The third builder (negated first sine alone) does the same at
        zero and at (0, -256, 0). The first GTE builder (negated second
        sine alone, products through GPF) does the same at zero and at
        (-256, -256, 0)."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, 0x1000 << 16); a.sw(T1, 0x400, S0)
        a.li(T1, (0x1000 << 16) | 0x1000); a.sw(T1, 0x400 + 4 * 256, S0)
        a.sh(ZERO, 0, S0); a.sh(ZERO, 2, S0); a.sh(ZERO, 4, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotmat"); a.nop(); a.sw(V0, 0x60, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0x80 + 4 * i, S0)
        a.addiu(T1, ZERO, -256); a.sh(T1, 0, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotmat"); a.nop(); a.sw(V0, 0x64, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0xC0 + 4 * i, S0)
        a.sh(ZERO, 0, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotmat1"); a.nop(); a.sw(V0, 0x68, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0x100 + 4 * i, S0)
        a.addiu(T1, ZERO, -256); a.sh(T1, 0, S0); a.sh(T1, 2, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotmat1"); a.nop(); a.sw(V0, 0x6C, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0x140 + 4 * i, S0)
        a.sh(ZERO, 0, S0); a.sh(ZERO, 2, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotmat2"); a.nop(); a.sw(V0, 0x70, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0x164 + 4 * i, S0)
        a.addiu(T1, ZERO, -256); a.sh(T1, 2, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotmat2"); a.nop(); a.sw(V0, 0x74, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0x188 + 4 * i, S0)
        a.sh(ZERO, 2, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotmat3"); a.nop(); a.sw(V0, 0x78, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0x1B0 + 4 * i, S0)
        a.addiu(T1, ZERO, -256); a.sh(T1, 0, S0); a.sh(T1, 2, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotmat3"); a.nop(); a.sw(V0, 0x7C, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0x1D8 + 4 * i, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("rotmat"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("rotmat1"); a.jr(RA); a.nop()
        a.label("rotmat2"); a.jr(RA); a.nop()
        a.label("rotmat3"); a.jr(RA); a.nop()
        stop, _, ram = self.run_program(
            a, "main", "gterot", overrides={"rotmat": "harness_gte_rot_matrix",
                                            "rotmat1": "harness_gte_rot_matrix_first",
                                            "rotmat2": "harness_gte_rot_matrix_first_neg",
                                            "rotmat3": "harness_gte_rot_matrix_gte_second_neg"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x60), uword(0x64)), (DATA + 0x40, DATA + 0x40))
        self.assertEqual(tuple(word(0x80 + 4 * i) for i in range(9)),
                         (0x1000, 0, 0, 0, 0x1000, 0, 0, 0, 0x1000))
        self.assertEqual(tuple(word(0xC0 + 4 * i) for i in range(9)),
                         (0x1000, 0, 0, 0, 0x1000, 0x1000, 0, -0x1000, 0x1000))
        self.assertEqual((uword(0x68), uword(0x6C)), (DATA + 0x40, DATA + 0x40))
        self.assertEqual(tuple(word(0x100 + 4 * i) for i in range(9)),
                         (0x1000, 0, 0, 0, 0x1000, 0, 0, 0, 0x1000))
        self.assertEqual(tuple(word(0x140 + 4 * i) for i in range(9)),
                         (0x1000, 0, -0x1000, 0x1000, 0x1000, 0x1000, 0x1000, -0x1000, 0x1000))
        self.assertEqual((uword(0x70), uword(0x74)), (DATA + 0x40, DATA + 0x40))
        self.assertEqual(tuple(word(0x164 + 4 * i) for i in range(9)),
                         (0x1000, 0, 0, 0, 0x1000, 0, 0, 0, 0x1000))
        self.assertEqual(tuple(word(0x188 + 4 * i) for i in range(9)),
                         (0x1000, 0, -0x1000, 0, 0x1000, 0, 0x1000, 0, 0x1000))
        self.assertEqual((uword(0x78), uword(0x7C)), (DATA + 0x40, DATA + 0x40))
        self.assertEqual(tuple(word(0x1B0 + 4 * i) for i in range(9)),
                         (0x1000, 0, 0, 0, 0x1000, 0, 0, 0, 0x1000))
        self.assertEqual(tuple(word(0x1D8 + 4 * i) for i in range(9)),
                         (0x1000, 0x1000, -0x1000, 0, 0x1000, 0x1000, 0x1000, -0x1000, 0x1000))

    def test_native_libgte_rot_matrix_gte(self):
        """The GTE rotation-matrix builders over the same synthetic trig
        table as the plain builders' test (entry 0: sine 0, cosine 1000h;
        entry 256: both 1000h). The second GTE builder (second angle's
        sine alone, positive, at offset 4) builds the identity at zero
        angles and combines its web at (-256, 0, -256). The third GTE
        builder (first angle in the middle role, negated sine alone)
        does the same at zero and at (0, -256, -256)."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, 0x1000 << 16); a.sw(T1, 0x400, S0)
        a.li(T1, (0x1000 << 16) | 0x1000); a.sw(T1, 0x400 + 4 * 256, S0)
        a.sh(ZERO, 0, S0); a.sh(ZERO, 2, S0); a.sh(ZERO, 4, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotg1"); a.nop(); a.sw(V0, 0x60, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0x80 + 4 * i, S0)
        a.addiu(T1, ZERO, -256); a.sh(T1, 0, S0); a.sh(T1, 4, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotg1"); a.nop(); a.sw(V0, 0x64, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0xC0 + 4 * i, S0)
        a.sh(ZERO, 0, S0); a.sh(ZERO, 4, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotg2"); a.nop(); a.sw(V0, 0x68, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0x100 + 4 * i, S0)
        a.addiu(T1, ZERO, -256); a.sh(T1, 2, S0); a.sh(T1, 4, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x40); a.jal("rotg2"); a.nop(); a.sw(V0, 0x6C, S0)
        for i in range(9):
            a.lh(T1, 0x40 + 2 * i, S0); a.nop(); a.sw(T1, 0x140 + 4 * i, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("rotg1"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("rotg2"); a.jr(RA); a.nop()
        stop, _, ram = self.run_program(
            a, "main", "gterotg", overrides={"rotg1": "harness_gte_rot_matrix_gte_second",
                                             "rotg2": "harness_gte_rot_matrix_gte_first_neg"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x60), uword(0x64)), (DATA + 0x40, DATA + 0x40))
        self.assertEqual(tuple(word(0x80 + 4 * i) for i in range(9)),
                         (0x1000, 0, 0, 0, 0x1000, 0, 0, 0, 0x1000))
        self.assertEqual(tuple(word(0xC0 + 4 * i) for i in range(9)),
                         (0x1000, 0x1000, 0, -0x1000, 0x1000, 0x1000, 0x1000, -0x1000, 0x1000))
        self.assertEqual((uword(0x68), uword(0x6C)), (DATA + 0x40, DATA + 0x40))
        self.assertEqual(tuple(word(0x100 + 4 * i) for i in range(9)),
                         (0x1000, 0, 0, 0, 0x1000, 0, 0, 0, 0x1000))
        self.assertEqual(tuple(word(0x140 + 4 * i) for i in range(9)),
                         (0x1000, 0x1000, -0x1000, -0x1000, 0x1000, 0, 0x1000, 0x1000, 0x1000))

    def test_native_libgte_rot_trans_pers4(self):
        """The four-vertex transform under the identity matrix, no offset,
        H 256: the front-facing quad (0,0),(16,0),(0,16),(16,16) at z 256
        answers the clip result 256 and stores its four screen points, IR0
        (from DQB), the AVSZ4 OTZ and the combined flags through the stack
        pointers; with the middle vertices swapped the clip result is -256
        and only the first flags store lands."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -64); a.sw(RA, 60, SP)
        a.li(S0, DATA)
        gte_set(a, {}, {0: 0x1000, 1: 0, 2: 0x1000, 3: 0, 4: 0x1000,
                        5: 0, 6: 0, 7: 0, 24: 0, 25: 0, 26: 256,
                        27: 0, 28: 0x100000, 30: 256})
        for i, (x, y) in enumerate(((0, 0), (16, 0), (0, 16), (16, 16))):
            a.li(T1, x | (y << 16)); a.sw(T1, 8 * i, S0)
            a.li(T1, 256); a.sw(T1, 8 * i + 4, S0)
        for run, (p1, p2) in enumerate(((0x08, 0x10), (0x10, 0x08))):
            base = 0x40 + 0x20 * run
            for j in range(7):
                a.li(T1, 0xDEADBEEF); a.sw(T1, base + 4 * j, S0)
                a.li(T1, DATA + base + 4 * j); a.sw(T1, 16 + 4 * j, SP)
            a.li(A0, DATA); a.li(A1, DATA + p1); a.li(A2, DATA + p2); a.li(A3, DATA + 0x18)
            a.jal("rtpers4"); a.nop(); a.sw(V0, base + 0x1C, S0)
        a.lw(RA, 60, SP); a.jr(RA); a.addiu(SP, SP, 64)
        a.label("rtpers4"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "gtert4", overrides={"rtpers4": "harness_gte_rot_trans_pers4"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x40), uword(0x44), uword(0x48), uword(0x4C)),
                         (0, 0x10, 0x100000, 0x100010))
        self.assertEqual((word(0x50), word(0x54), uword(0x58), word(0x5C)),
                         (0x100, 64, 0, 256))
        self.assertEqual((uword(0x60), uword(0x64), uword(0x68), uword(0x6C),
                          uword(0x70), uword(0x74)),
                         (0xDEADBEEF,) * 6)
        self.assertEqual((uword(0x78), word(0x7C)), (0, -256))

    def test_native_libgte_arctan(self):
        """The arctangent over a synthetic table (entry 0 is 0, entry 512
        is 222): both zero answers 0; the ratio side reads the table, the
        reciprocal side subtracts it from 1024; a negative second argument
        folds through 2048, a negative first negates; a zero second
        argument gives the quarter turn; large arguments take the
        divide-down-first path to the same entry."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.sh(ZERO, 0x400, S0)
        a.li(T1, 222); a.sh(T1, 0x400 + 2 * 512, S0)
        cases = ((0, 0), (0, 5), (1, 2), (2, 1), (-1, 2), (1, -2), (1, 0),
                 (0x200000, 0x400000))
        for i, (x, y) in enumerate(cases):
            a.li(A0, x % (1 << 32)); a.li(A1, y % (1 << 32))
            a.jal("atan"); a.nop(); a.sw(V0, 4 * i, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("atan"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "gteatan", overrides={"atan": "harness_gte_arctan"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        self.assertEqual(tuple(word(4 * i) for i in range(8)),
                         (0, 0, 222, 802, -222, 1826, 1024, 222))

    def test_native_libgte_subdiv_packet(self):
        """The subdivision leaf: the packet at a0 takes the old ordering
        head marked as five following words, then the +16 words of the
        context and of the four vertex structures in t0..t3; the head
        becomes the packet's masked address and a0 ends 24 bytes on."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, 0x00ABCDEF); a.sw(T1, 0x90, S0)              # the old head word
        a.li(T1, DATA + 0x90); a.sw(T1, 0x84, S0)             # context+20 -> head
        a.li(T1, 0x11111111); a.sw(T1, 0x80, S0)              # context+16
        for i, v in enumerate((0x22222222, 0x33333333, 0x44444444, 0x55555555)):
            a.li(T1, v); a.sw(T1, 0xA0 + 0x20 * i, S0)        # vertex i +16, at +0x90+0x20*i base below
        a.li(A0, DATA + 0x40); a.li(A1, DATA + 0x70)
        a.li(T0, DATA + 0x90); a.li(T1, DATA + 0xB0); a.li(T2, DATA + 0xD0); a.li(T3, DATA + 0xF0)
        a.jal("packet"); a.nop(); a.sw(A0, 0x00, S0)
        for i in range(6):
            a.lw(T1, 0x40 + 4 * i, S0); a.nop(); a.sw(T1, 0x04 + 4 * i, S0)
        a.lw(T1, 0x90, S0); a.nop(); a.sw(T1, 0x1C, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("packet"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "gtepkt", overrides={"packet": "harness_gte_subdiv_packet"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(uword(0x00), DATA + 0x40 + 24)
        self.assertEqual(tuple(uword(0x04 + 4 * i) for i in range(6)),
                         (0x05000000 | 0x00ABCDEF, 0x11111111, 0x22222222,
                          0x33333333, 0x44444444, 0x55555555))
        self.assertEqual(uword(0x1C), (DATA + 0x40) & 0xFFFFFF)

    def test_native_libgte_subdiv_quad(self):
        """The quad subdivision on the (0,0),(16,0),(0,16),(16,16) quad at
        z 256 under the identity matrix: at depth 2 it recurses once and
        emits sixteen packets (the first sub-quad's first packet and the
        saved return address in the child frame checked); at depth 1 it
        emits the four midpoint packets directly; with all depths under
        half the projection plane, or all points past one screen side, it
        answers the cursor untouched."""
        CTXW = 0x00C0FFEE
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        gte_set(a, {}, {0: 0x1000, 1: 0, 2: 0x1000, 3: 0, 4: 0x1000,
                        5: 0, 6: 0, 7: 0, 24: 0, 25: 0, 26: 256, 27: 0, 28: 0, 30: 0})
        for i, (x, y) in enumerate(((0, 0), (16, 0), (0, 16), (16, 16))):
            v = 0x400 + 0x20 * i
            a.li(T1, x | (y << 16)); a.sw(T1, v, S0)
            a.li(T1, 256); a.sw(T1, v + 4, S0)
            a.li(T1, x | (y << 16)); a.sw(T1, v + 16, S0)   # screen point as transformed
            a.li(T1, 256); a.sw(T1, v + 20, S0)
            a.li(T1, DATA + v); a.sw(T1, 0x600 + 120 + 4 * i, S0)
        a.li(T1, 200); a.sw(T1, 0x504, S0); a.sw(T1, 0x508, S0)
        a.li(T1, CTXW); a.sw(T1, 0x510, S0)
        a.li(T1, DATA + 0x520); a.sw(T1, 0x514, S0)
        # depth 2: recurse once, sixteen packets at DATA
        a.li(T1, 2); a.sw(T1, 0x500, S0)
        a.li(T1, 0x00ABCDEF); a.sw(T1, 0x520, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x500); a.addiu(A2, ZERO, 0); a.li(A3, DATA + 0x600)
        a.jal("subdiv"); a.nop()
        a.label("ret1"); a.sw(V0, 0x1C0, S0)
        for i in range(6):
            a.lw(T1, 4 * i, S0); a.nop(); a.sw(T1, 0x1C4 + 4 * i, S0)
        a.lw(T1, 0x520, S0); a.nop(); a.sw(T1, 0x1DC, S0)
        a.lw(T1, 360, S0); a.nop(); a.sw(T1, 0x1E0, S0)
        a.lw(T1, 0x600 + 140 + 136, S0); a.nop(); a.sw(T1, 0x1E4, S0)
        # depth 1: four packets at DATA
        a.li(T1, 1); a.sw(T1, 0x500, S0)
        a.li(T1, 0x00ABCDEF); a.sw(T1, 0x520, S0)
        a.li(A0, DATA); a.li(A1, DATA + 0x500); a.addiu(A2, ZERO, 0); a.li(A3, DATA + 0x600)
        a.jal("subdiv"); a.nop(); a.sw(V0, 0x1E8, S0)
        a.lw(T1, 0x520, S0); a.nop(); a.sw(T1, 0x1EC, S0)
        # near: all depths 10 -> untouched cursor
        for i in range(4):
            a.li(T1, 10); a.sw(T1, 0x400 + 0x20 * i + 20, S0)
        a.li(T1, 0xDEADBEEF); a.sw(T1, 0x60, S0)
        a.li(A0, DATA + 0x60); a.li(A1, DATA + 0x500); a.addiu(A2, ZERO, 0); a.li(A3, DATA + 0x600)
        a.jal("subdiv"); a.nop(); a.sw(V0, 0x1F0, S0)
        # off-screen: depths back, all screen x 500 -> untouched cursor
        for i in range(4):
            a.li(T1, 256); a.sw(T1, 0x400 + 0x20 * i + 20, S0)
            a.li(T1, 500); a.sw(T1, 0x400 + 0x20 * i + 16, S0)
        a.li(T1, 0xDEADBEEF); a.sw(T1, 0x64, S0)
        a.li(A0, DATA + 0x64); a.li(A1, DATA + 0x500); a.addiu(A2, ZERO, 0); a.li(A3, DATA + 0x600)
        a.jal("subdiv"); a.nop(); a.sw(V0, 0x1F4, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("subdiv"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        stop, _, ram = self.run_program(
            a, "main", "gtesubdiv", overrides={"subdiv": "harness_gte_subdiv_quad"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        masked = lambda o: (DATA + o) & 0xFFFFFF  # noqa: E731
        pkt = lambda b, old, w2, w3, w4, w5: (0x05000000 | old, CTXW, w2, w3, w4, w5)  # noqa: E731
        self.assertEqual(uword(0x1C0), DATA + 384)
        self.assertEqual(tuple(uword(0x1C4 + 4 * i) for i in range(6)),
                         pkt(0, 0x00ABCDEF, 0, 4, 0x40000, 0x40004))
        self.assertEqual((uword(0x1DC), uword(0x1E0), uword(0x1E4)),
                         (masked(360), 0x05000000 | masked(336), a.labels["ret1"]))
        leaf = (pkt(0, 0x00ABCDEF, 0, 8, 0x80000, 0x80008)
                + pkt(24, masked(0), 0x10, 0x80010, 8, 0x80008)
                + pkt(48, masked(24), 0x100000, 0x80000, 0x100008, 0x80008)
                + pkt(72, masked(48), 0x100010, 0x100008, 0x80010, 0x80008))
        self.assertEqual(tuple(uword(4 * i) for i in range(24)), leaf)
        self.assertEqual((uword(0x1E8), uword(0x1EC)), (DATA + 96, masked(72)))
        self.assertEqual((uword(0x1F0), uword(0x60)), (DATA + 0x60, 0xDEADBEEF))
        self.assertEqual((uword(0x1F4), uword(0x64)), (DATA + 0x64, 0xDEADBEEF))

    def test_native_libgte_subdiv_transform(self):
        """The wrapper: four unaligned vectors are copied into the work
        structure, transformed (screen points and depths into the
        structures), and subdivided from the stack-given cursor at depth
        1, answering it 96 bytes on with the same four packets as the
        subdivision test; a back-facing order answers the cursor as
        given and stores nothing."""
        CTXW = 0x00C0FFEE
        a = Asm(BASE)
        a.label("pers4"); a.jr(RA); a.nop()                   # native (tests/harness.c)
        a.label("depths"); a.jr(RA); a.nop()
        a.label("subdiv"); a.jr(RA); a.nop()
        a.label("wrap"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -48); a.sw(RA, 44, SP)
        a.li(S0, DATA)
        gte_set(a, {}, {0: 0x1000, 1: 0, 2: 0x1000, 3: 0, 4: 0x1000,
                        5: 0, 6: 0, 7: 0, 24: 0, 25: 0, 26: 256, 27: 0, 28: 0, 30: 0})
        a.li(T1, a.labels["pers4"]); a.sw(T1, 0x240, S0)
        a.li(T1, a.labels["depths"]); a.sw(T1, 0x244, S0)
        a.li(T1, a.labels["subdiv"]); a.sw(T1, 0x248, S0)
        for i, (x, y) in enumerate(((0, 0), (16, 0), (0, 16), (16, 16))):
            v = 0x301 + 12 * i                                # deliberately unaligned
            for k, byte in enumerate((x, 0, y, 0, 0, 1)):    # x, y, z=256 as halfwords
                a.li(T1, byte); a.sb(T1, v + k, S0)
        a.li(T1, 1); a.sw(T1, 0x400, S0)
        a.li(T1, 200); a.sw(T1, 0x404, S0); a.sw(T1, 0x408, S0)
        a.li(T1, CTXW); a.sw(T1, 0x530, S0)
        a.li(T1, DATA + 0x530); a.sw(T1, 16, SP)
        a.li(T1, DATA + 0x520); a.sw(T1, 24, SP)
        a.li(T1, DATA + 0x400); a.sw(T1, 28, SP)
        a.li(T1, 0x00ABCDEF); a.sw(T1, 0x520, S0)
        a.li(T1, DATA); a.sw(T1, 20, SP)
        a.li(A0, DATA + 0x301); a.li(A1, DATA + 0x30D)
        a.li(A2, DATA + 0x319); a.li(A3, DATA + 0x325)
        a.jal("wrap"); a.nop(); a.sw(V0, 0x100, S0)
        for j, off in enumerate((0x428, 0x42C, 0x470, 0x410, 0x414, 0x520)):
            a.lw(T1, off, S0); a.nop(); a.sw(T1, 0x104 + 4 * j, S0)
        a.li(T1, 0xDEADBEEF); a.sw(T1, 0x60, S0); a.sw(T1, 0x428, S0)
        a.li(T1, DATA + 0x60); a.sw(T1, 20, SP)
        a.li(A0, DATA + 0x301); a.li(A1, DATA + 0x319)   # middle vectors swapped
        a.li(A2, DATA + 0x30D); a.li(A3, DATA + 0x325)
        a.jal("wrap"); a.nop(); a.sw(V0, 0x11C, S0)
        a.lw(T1, 0x428, S0); a.nop(); a.sw(T1, 0x120, S0)
        a.lw(RA, 44, SP); a.jr(RA); a.addiu(SP, SP, 48)
        stop, _, ram = self.run_program(
            a, "main", "gtesubdivwrap",
            overrides={"pers4": "harness_gte_rot_trans_pers4",
                       "depths": "harness_gte_store_depths",
                       "subdiv": "harness_gte_subdiv_quad",
                       "wrap": "harness_gte_subdiv_transform"},
            roots=["pers4", "depths", "subdiv"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        masked = lambda o: (DATA + o) & 0xFFFFFF  # noqa: E731
        pkt = lambda old, w2, w3, w4, w5: (0x05000000 | old, CTXW, w2, w3, w4, w5)  # noqa: E731
        leaf = (pkt(0x00ABCDEF, 0, 8, 0x80000, 0x80008)
                + pkt(masked(0), 0x10, 0x80010, 8, 0x80008)
                + pkt(masked(24), 0x100000, 0x80000, 0x100008, 0x80008)
                + pkt(masked(48), 0x100010, 0x100008, 0x80010, 0x80008))
        self.assertEqual(tuple(uword(4 * i) for i in range(24)), leaf)
        self.assertEqual(uword(0x100), DATA + 96)
        self.assertEqual((uword(0x104), uword(0x108), uword(0x10C)), (0, 256, 0x100010))
        self.assertEqual((uword(0x110), uword(0x114), uword(0x118)),
                         (CTXW, DATA + 0x520, masked(72)))
        self.assertEqual((uword(0x11C), uword(0x60), uword(0x120)),
                         (DATA + 0x60, 0xDEADBEEF, 0xDEADBEEF))

    def test_native_libgpu_attributes(self):
        """The two pure libgpu attribute assemblers: the texture-page
        identifier packs colour mode, semi-transparency mode, x in
        64-word steps and the two y bits; the CLUT identifier packs y
        high and x in 16-word steps, masked to a halfword."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.addiu(A0, ZERO, 2); a.addiu(A1, ZERO, 1); a.li(A2, 640); a.li(A3, 256 + 512)
        a.jal("tpage"); a.nop(); a.sw(V0, 0x00, S0)
        a.addiu(A0, ZERO, 0); a.addiu(A1, ZERO, 0); a.addiu(A2, ZERO, 0); a.addiu(A3, ZERO, 0)
        a.jal("tpage"); a.nop(); a.sw(V0, 0x04, S0)
        a.li(A0, 5 | (1 << 24)); a.li(A1, 6 | (1 << 24)); a.li(A2, 63); a.li(A3, 511)
        a.jal("tpage"); a.nop(); a.sw(V0, 0x08, S0)
        a.li(A0, 320); a.li(A1, 481)
        a.jal("clut"); a.nop(); a.sw(V0, 0x0C, S0)
        a.li(A0, 0); a.li(A1, 0)
        a.jal("clut"); a.nop(); a.sw(V0, 0x10, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("tpage"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("clut"); a.jr(RA); a.nop()
        stop, _, ram = self.run_program(
            a, "main", "gpuattr", overrides={"tpage": "harness_gpu_texture_page",
                                             "clut": "harness_gpu_clut_id"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        # (2<<7) | (1<<5) | ((768&0x100)>>4) | ((640&0x3FF)>>6) | ((768&0x200)<<2)
        self.assertEqual(uword(0x00), 0x100 | 0x20 | 0x10 | 10 | 0x800)
        self.assertEqual(uword(0x04), 0)
        # arguments masked: (1<<7) | (2<<5) | ((511&0x100)>>4) | 0 | 0
        self.assertEqual(uword(0x08), (1 << 7) | (2 << 5) | 0x10)
        self.assertEqual(uword(0x0C), ((481 << 6) | 20) & 0xFFFF)
        self.assertEqual(uword(0x10), 0)

    def test_native_libgpu_load_image(self):
        """The image load: the guard runs first under the layout's name
        with the rect, then the queue table's +8 worker runs with the
        table's +32 word, the rect, command 8 and the data; the guard's
        and worker's arguments are recorded by guest stubs and the
        worker's answer comes back."""
        a = Asm(BASE)
        a.label("guardstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9); a.jr(RA); a.nop()
        a.label("workerstub")
        a.li(T9, DATA)
        a.sw(A0, 0x08, T9); a.sw(A1, 0x0C, T9); a.sw(A2, 0x10, T9); a.sw(A3, 0x14, T9)
        a.addiu(V0, ZERO, 42); a.jr(RA); a.nop()
        a.label("loadimg"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, DATA + 0x280); a.sw(T1, 0x240, S0)           # table pointer word
        a.li(T1, a.labels["guardstub"]); a.sw(T1, 0x248, S0)
        a.li(T1, a.labels["workerstub"]); a.sw(T1, 0x288, S0)  # table +8
        a.li(T1, 0xFEED); a.sw(T1, 0x2A0, S0)                  # table +32
        a.li(A0, DATA + 0x300); a.li(A1, DATA + 0x320)
        a.jal("loadimg"); a.nop(); a.sw(V0, 0x18, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpuload", overrides={"loadimg": "harness_gpu_load_image"},
            roots=["guardstub", "workerstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x00), uword(0x04)), (DATA + 0x2C0, DATA + 0x300))
        self.assertEqual((uword(0x08), uword(0x0C), uword(0x10), uword(0x14)),
                         (0xFEED, DATA + 0x300, 8, DATA + 0x320))
        self.assertEqual(uword(0x18), 42)

    def test_native_libgpu_load_worker(self):
        """The image load worker: the deadline arm runs first; the rect
        is clamped in place; with the DMA-ready bit already set the
        header words and the remainder data words go to the data port
        and the DMA words take the advanced source and the block count.
        An over-limit width with a negative height answers -1."""
        a = Asm(BASE)
        a.label("armstub")
        a.li(T9, DATA); a.lw(T2, 0x1C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x1C, T9)
        a.jr(RA); a.nop()
        a.label("waitstub")
        a.addiu(V0, ZERO, 0); a.jr(RA); a.nop()
        a.label("worker"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["armstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["waitstub"]); a.sw(T1, 0x25C, S0)
        for i in range(5):                                    # port pointers
            a.li(T1, DATA + 0x2C0 + 4 * i); a.sw(T1, 0x294 + 4 * i, S0)
        a.li(T1, 0x04000000); a.sw(T1, 0x2C4, S0)             # DMA-ready status
        a.li(T1, 1024); a.sh(T1, 0x2B0, S0)                   # limits
        a.li(T1, 512); a.sh(T1, 0x2B2, S0)
        a.li(T1, (20 << 16) | 10); a.sw(T1, 0x300, S0)        # rect y|x
        a.li(T1, (3 << 16) | 40); a.sw(T1, 0x304, S0)         # rect h|w
        for i in range(16):
            a.li(T1, 0xA0 + i); a.sw(T1, 0x320 + 4 * i, S0)  # data
        a.li(A0, DATA + 0x300); a.li(A1, DATA + 0x320)
        a.jal("worker"); a.nop(); a.sw(V0, 0x100, S0)
        for i in range(5):
            a.lw(T1, 0x2C0 + 4 * i, S0); a.nop(); a.sw(T1, 0x104 + 4 * i, S0)
        a.lw(T1, 0x304, S0); a.nop(); a.sw(T1, 0x118, S0)
        a.li(T1, (0xFFFC << 16) | 2000); a.sw(T1, 0x30C, S0)  # rect2 h|w (h=-4)
        a.li(A0, DATA + 0x308); a.li(A1, DATA + 0x320)
        a.jal("worker"); a.nop(); a.sw(V0, 0x11C, S0)
        a.lw(T1, 0x30C, S0); a.nop(); a.sw(T1, 0x120, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpuloadworker", overrides={"worker": "harness_gpu_load_worker"},
            roots=["armstub", "waitstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(uword(0x1C), 2)                      # arm ran twice
        self.assertEqual(uword(0x100), 0)
        self.assertEqual(uword(0x104), 0xAB)                  # data port: 12th word
        self.assertEqual(uword(0x108), 0x04000002)            # control: DMA mode
        self.assertEqual(uword(0x10C), DATA + 0x320 + 48)     # DMA address
        self.assertEqual(uword(0x110), (3 << 16) | 0x10)      # DMA blocks
        self.assertEqual(uword(0x114), 0x01000201)            # DMA channel
        self.assertEqual(uword(0x118), (3 << 16) | 40)        # rect kept
        self.assertEqual(uword(0x11C), 0xFFFFFFFF)
        self.assertEqual(uword(0x120), 1024)                  # width clamped, height zeroed

    def test_native_libgpu_store_worker(self):
        """The image store worker, the load worker's mirror: with both
        status bits set it sends the C0 header, reads the remainder
        words from the data port into the buffer (here the port cell
        holds the last header word written, so that is what lands),
        and sets the DMA tail up the other way. An empty area is -1."""
        a = Asm(BASE)
        a.label("armstub")
        a.li(T9, DATA); a.lw(T2, 0x1C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x1C, T9)
        a.jr(RA); a.nop()
        a.label("waitstub")                                   # raises the status bits again
        a.li(T9, DATA); a.lw(T2, 0x20, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x20, T9)
        a.li(T2, 0x0C000000); a.sw(T2, 0x2C4, T9)
        a.addiu(V0, ZERO, 0); a.jr(RA); a.nop()
        a.label("worker"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["armstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["waitstub"]); a.sw(T1, 0x25C, S0)
        for i in range(5):                                    # port pointers
            a.li(T1, DATA + 0x2C0 + 4 * i); a.sw(T1, 0x294 + 4 * i, S0)
        a.li(T1, 0x0C000000); a.sw(T1, 0x2C4, S0)             # both status bits
        a.li(T1, 1024); a.sh(T1, 0x2B0, S0)                   # limits
        a.li(T1, 512); a.sh(T1, 0x2B2, S0)
        a.li(T1, (20 << 16) | 10); a.sw(T1, 0x300, S0)        # rect y|x
        a.li(T1, (3 << 16) | 40); a.sw(T1, 0x304, S0)         # rect h|w
        a.li(A0, DATA + 0x300); a.li(A1, DATA + 0x140)
        a.jal("worker"); a.nop(); a.sw(V0, 0x100, S0)
        for i in range(5):
            a.lw(T1, 0x2C0 + 4 * i, S0); a.nop(); a.sw(T1, 0x104 + 4 * i, S0)
        a.li(T1, (0xFFFC << 16) | 2000); a.sw(T1, 0x30C, S0)  # rect2 h|w (h=-4)
        a.li(A0, DATA + 0x308); a.li(A1, DATA + 0x140)
        a.jal("worker"); a.nop(); a.sw(V0, 0x118, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpustoreworker", overrides={"worker": "harness_gpu_store_worker"},
            roots=["armstub", "waitstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(uword(0x1C), 2)                      # arm ran twice
        self.assertEqual(uword(0x100), 0)
        self.assertEqual(uword(0x104), (3 << 16) | 40)        # data port: last header word
        self.assertEqual(uword(0x108), 0x04000003)            # control: DMA read mode
        self.assertEqual(uword(0x10C), DATA + 0x140 + 48)     # DMA address
        self.assertEqual(uword(0x110), (3 << 16) | 0x10)      # DMA blocks
        self.assertEqual(uword(0x114), 0x01000200)            # DMA channel
        self.assertEqual(uword(0x140), (3 << 16) | 40)        # first word read back
        self.assertEqual(uword(0x16C), (3 << 16) | 40)        # 12th word read back
        self.assertEqual(uword(0x20), 1)                      # one wait (the second)
        self.assertEqual(uword(0x118), 0xFFFFFFFF)

    def test_native_libgpu_queue_submit(self):
        """The queue submission over recording stubs, four cases: idle
        runs the callback at once (its answer discarded for 0) with
        the mode saved and restored; busy stores the call in the next
        ring slot, copying the data inline when the count is nonzero
        and pointing at it when zero, then drains and answers the
        backlog; a full ring waits (the wait stub frees a slot) and
        drains before submitting."""
        a = Asm(BASE)
        a.label("armstub")
        a.li(T9, DATA); a.lw(T2, 0x1C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x1C, T9)
        a.jr(RA); a.nop()
        a.label("waitstub")                                   # frees the ring
        a.li(T9, DATA); a.lw(T2, 0x20, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x20, T9)
        a.sw(ZERO, 0x274, T9); a.addiu(V0, ZERO, 0); a.jr(RA); a.nop()
        a.label("drainstub")                                  # advances out by the step cell
        a.li(T9, DATA); a.lw(T2, 0x24, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x24, T9)
        a.lw(T2, 0x60, T9); a.lw(T3, 0x274, T9); a.nop(); a.addu(T3, T3, T2); a.sw(T3, 0x274, T9)
        a.jr(RA); a.nop()
        a.label("modestub")                                   # logs a0, answers 0x55
        a.li(T9, DATA); a.lw(T2, 0x2C, T9); a.nop(); a.sll(T3, T2, 2); a.addu(T3, T3, T9)
        a.sw(A0, 0x30, T3); a.addiu(T2, T2, 1); a.sw(T2, 0x2C, T9)
        a.li(V0, 0x55); a.jr(RA); a.nop()
        a.label("syncstub")
        a.li(T9, DATA); a.sw(A0, 0x58, T9); a.sw(A1, 0x5C, T9); a.jr(RA); a.nop()
        a.label("cbstub")
        a.li(T9, DATA); a.lw(T2, 0x28, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x28, T9)
        a.sw(A0, 0x50, T9); a.sw(A1, 0x54, T9); a.li(V0, 99); a.jr(RA); a.nop()
        a.label("submit"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, name in ((0x258, "armstub"), (0x25C, "waitstub"), (0x260, "drainstub"),
                           (0x264, "modestub"), (0x268, "syncstub")):
            a.li(T1, a.labels[name]); a.sw(T1, slot, S0)
        for i in range(5):                                    # port pointers
            a.li(T1, DATA + 0x2C0 + 4 * i); a.sw(T1, 0x294 + 4 * i, S0)
        a.li(T1, 0x04000000); a.sw(T1, 0x2C4, S0)             # status ready
        a.li(T1, 1); a.sw(T1, 0x60, S0)                       # drain step
        a.li(T1, 0xB0); a.sw(T1, 0x320, S0)
        a.li(T1, 0xB1); a.sw(T1, 0x324, S0)
        cb = a.labels["cbstub"]
        # 1: idle -> immediate
        a.li(A0, cb); a.li(A1, 0x1111); a.li(A2, 0); a.li(A3, 0x2222)
        a.jal("submit"); a.nop(); a.sw(V0, 0x100, S0)
        a.lw(T1, 0x288, S0); a.nop(); a.sw(T1, 0x104, S0)     # state +8
        a.lw(T1, 0x278, S0); a.nop(); a.sw(T1, 0x108, S0)     # saved mode
        a.lw(T1, 0x50, S0); a.nop(); a.sw(T1, 0x11C, S0)
        a.lw(T1, 0x54, S0); a.nop(); a.sw(T1, 0x120, S0)
        # 2: busy, inline copy
        a.li(T1, 1); a.sb(T1, 0x281, S0); a.sw(T1, 0x270, S0)  # queue mode, in=1
        a.li(A0, cb); a.li(A1, DATA + 0x320); a.li(A2, 8); a.li(A3, 0x3333)
        a.jal("submit"); a.nop(); a.sw(V0, 0x10C, S0)
        a.lw(T1, 0x270, S0); a.nop(); a.sw(T1, 0x110, S0)
        a.li(T0, DATA + 0x1000 + 96)
        for j in range(5):
            a.lw(T1, 4 * j, T0); a.nop(); a.sw(T1, 0x140 + 4 * j, S0)
        # 3: busy, no copy
        a.li(A0, cb); a.li(A1, DATA + 0x330); a.li(A2, 0); a.li(A3, 0x4444)
        a.jal("submit"); a.nop(); a.sw(V0, 0x114, S0)
        a.li(T0, DATA + 0x1000 + 192)
        for j in range(3):
            a.lw(T1, 4 * j, T0); a.nop(); a.sw(T1, 0x160 + 4 * j, S0)
        # 4: full ring -> wait frees -> immediate
        a.sb(ZERO, 0x281, S0); a.sw(ZERO, 0x60, S0)
        a.sw(ZERO, 0x270, S0); a.li(T1, 1); a.sw(T1, 0x274, S0)
        a.li(A0, cb); a.li(A1, 0x5555); a.li(A2, 0); a.li(A3, 0x6666)
        a.jal("submit"); a.nop(); a.sw(V0, 0x118, S0)
        a.lw(T1, 0x50, S0); a.nop(); a.sw(T1, 0x170, S0)
        a.lw(T1, 0x54, S0); a.nop(); a.sw(T1, 0x174, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpusubmit", overrides={"submit": "harness_gpu_queue_submit"},
            roots=["armstub", "waitstub", "drainstub", "modestub", "syncstub", "cbstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x1C), uword(0x20), uword(0x24), uword(0x28), uword(0x2C)),
                         (4, 1, 3, 2, 8))
        self.assertEqual([uword(0x30 + 4 * i) for i in range(8)], [0, 0x55] * 4)
        self.assertEqual((uword(0x58), uword(0x5C)), (2, a.labels["drainstub"]))
        self.assertEqual((uword(0x100), uword(0x104), uword(0x108)), (0, 1, 0x55))
        self.assertEqual((uword(0x11C), uword(0x120)), (0x1111, 0x2222))
        self.assertEqual((uword(0x10C), uword(0x110)), (1, 2))
        self.assertEqual((uword(0x140), uword(0x144), uword(0x148), uword(0x14C), uword(0x150)),
                         (cb, DATA + 0x1000 + 96 + 12, 0x3333, 0xB0, 0xB1))
        self.assertEqual(uword(0x114), 1)
        self.assertEqual((uword(0x160), uword(0x164), uword(0x168)), (cb, DATA + 0x330, 0x4444))
        self.assertEqual(uword(0x118), 0)
        self.assertEqual((uword(0x170), uword(0x174)), (0x5555, 0x6666))

    def test_native_libgpu_queue_drain(self):
        """The queue drain over recording stubs, four cases: a busy
        channel answers 1 at once; an empty ring with the completion
        flag set clears it and runs the completion callback (with its
        own address in a0); two queued calls run in ring order and
        the completion follows; entering the last slot with no
        completion callback pending unregisters through sync (2, 0)."""
        a = Asm(BASE)
        a.label("modestub")                                   # logs a0, answers 0x55
        a.li(T9, DATA); a.lw(T2, 0x2C, T9); a.nop(); a.sll(T3, T2, 2); a.addu(T3, T3, T9)
        a.sw(A0, 0x30, T3); a.addiu(T2, T2, 1); a.sw(T2, 0x2C, T9)
        a.li(V0, 0x55); a.jr(RA); a.nop()
        a.label("syncstub")
        a.li(T9, DATA); a.lw(T2, 0x20, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x20, T9)
        a.sw(A0, 0x58, T9); a.sw(A1, 0x5C, T9); a.jr(RA); a.nop()
        a.label("donestub")
        a.li(T9, DATA); a.lw(T2, 0x24, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x24, T9)
        a.sw(A0, 0x48, T9); a.jr(RA); a.nop()
        a.label("cbstub")                                     # logs argument pairs
        a.li(T9, DATA); a.lw(T2, 0x28, T9); a.nop(); a.sll(T3, T2, 3); a.addu(T3, T3, T9)
        a.sw(A0, 0x80, T3); a.sw(A1, 0x84, T3); a.addiu(T2, T2, 1); a.sw(T2, 0x28, T9)
        a.jr(RA); a.nop()
        a.label("drain"); a.jr(RA); a.nop()                   # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["modestub"]); a.sw(T1, 0x264, S0)
        a.li(T1, a.labels["syncstub"]); a.sw(T1, 0x268, S0)
        for i in range(5):                                    # port pointers
            a.li(T1, DATA + 0x2C0 + 4 * i); a.sw(T1, 0x294 + 4 * i, S0)
        a.li(T1, 0x04000000); a.sw(T1, 0x2C4, S0)             # status ready
        cb, done = a.labels["cbstub"], a.labels["donestub"]
        a.li(T0, DATA + 0x1000)                               # the three slots
        for k, (arg0, arg1) in enumerate(((0x111, 0x222), (0x333, 0x444), (0x555, 0x666))):
            a.li(T1, cb); a.sw(T1, 96 * k, T0)
            a.li(T1, arg0); a.sw(T1, 96 * k + 4, T0)
            a.li(T1, arg1); a.sw(T1, 96 * k + 8, T0)
        # A: channel busy
        a.li(T1, 0x01000000); a.sw(T1, 0x2D0, S0)
        a.jal("drain"); a.nop(); a.sw(V0, 0x100, S0)
        a.sw(ZERO, 0x2D0, S0)
        # B: empty ring, completion pending
        a.li(T1, 1); a.sw(T1, 0x288, S0)
        a.li(T1, done); a.sw(T1, 0x28C, S0)
        a.jal("drain"); a.nop(); a.sw(V0, 0x104, S0)
        a.lw(T1, 0x288, S0); a.nop(); a.sw(T1, 0x110, S0)     # flag after
        a.lw(T1, 0x27C, S0); a.nop(); a.sw(T1, 0x114, S0)     # saved mode
        # C: two queued, then completion again
        a.li(T1, 1); a.sw(T1, 0x288, S0)
        a.li(T1, 2); a.sw(T1, 0x270, S0)                      # in=2, out=0
        a.jal("drain"); a.nop(); a.sw(V0, 0x108, S0)
        a.lw(T1, 0x274, S0); a.nop(); a.sw(T1, 0x118, S0)     # out after
        # D: one queued, no completion -> unregister
        a.sw(ZERO, 0x288, S0); a.sw(ZERO, 0x28C, S0)
        a.li(T1, 3); a.sw(T1, 0x270, S0)                      # in=3, out=2
        a.jal("drain"); a.nop(); a.sw(V0, 0x10C, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpudrain", overrides={"drain": "harness_gpu_queue_drain"},
            roots=["modestub", "syncstub", "donestub", "cbstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x100), uword(0x104), uword(0x108), uword(0x10C)), (1, 0, 0, 0))
        self.assertEqual((uword(0x2C), uword(0x20), uword(0x24), uword(0x28)), (6, 1, 2, 3))
        self.assertEqual([uword(0x30 + 4 * i) for i in range(6)], [0, 0x55] * 3)
        self.assertEqual((uword(0x58), uword(0x5C)), (2, 0))
        self.assertEqual(uword(0x48), done)
        self.assertEqual((uword(0x110), uword(0x114), uword(0x118)), (0, 0x55, 2))
        self.assertEqual([(uword(0x80 + 8 * i), uword(0x84 + 8 * i)) for i in range(3)],
                         [(0x111, 0x222), (0x333, 0x444), (0x555, 0x666)])

    def test_native_libgpu_mode_worker(self):
        """The mode worker over recording stubs: every call zeroes the
        ring inside the mode wrap. Mode 1 restarts the channel and
        sets the control bit; mode 0 clears the mirror and queue
        through the fill stub and answers the get-mode stub's answer;
        mode 2 touches nothing; mode 5 clears like 0 without the
        get-mode call."""
        a = Asm(BASE)
        a.label("modestub")                                   # logs a0, answers 0x55
        a.li(T9, DATA); a.lw(T2, 0x2C, T9); a.nop(); a.sll(T3, T2, 2); a.addu(T3, T3, T9)
        a.sw(A0, 0x30, T3); a.addiu(T2, T2, 1); a.sw(T2, 0x2C, T9)
        a.li(V0, 0x55); a.jr(RA); a.nop()
        a.label("fillstub")                                   # logs (a0, a1, a2) triples
        a.li(T9, DATA); a.lw(T2, 0x28, T9); a.nop()
        a.sll(T3, T2, 1); a.addu(T3, T3, T2); a.sll(T3, T3, 2); a.addu(T3, T3, T9)
        a.sw(A0, 0x80, T3); a.sw(A1, 0x84, T3); a.sw(A2, 0x88, T3)
        a.addiu(T2, T2, 1); a.sw(T2, 0x28, T9); a.jr(RA); a.nop()
        a.label("getstub")
        a.li(T9, DATA); a.lw(T2, 0x24, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x24, T9)
        a.sw(A0, 0x48, T9); a.li(V0, 0x2A); a.jr(RA); a.nop()
        a.label("mode"); a.jr(RA); a.nop()                    # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["fillstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["getstub"]); a.sw(T1, 0x25C, S0)
        a.li(T1, a.labels["modestub"]); a.sw(T1, 0x264, S0)
        for i in range(5):                                    # port pointers
            a.li(T1, DATA + 0x2C0 + 4 * i); a.sw(T1, 0x294 + 4 * i, S0)
        a.li(T1, DATA + 0x2D8); a.sw(T1, 0x26C, S0)           # extra pointer
        a.li(T1, 0x10); a.sw(T1, 0x2D8, S0)                   # extra cell
        a.li(T1, 3); a.sw(T1, 0x270, S0)                      # ring in/out before
        a.li(T1, 2); a.sw(T1, 0x274, S0)
        # mode 1
        a.li(A0, 1); a.jal("mode"); a.nop(); a.sw(V0, 0x100, S0)
        for src, dst in ((0x2C4, 0x110), (0x2D0, 0x114), (0x2D8, 0x118),
                         (0x270, 0x120), (0x274, 0x124), (0x280, 0x128)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, dst, S0)
        # mode 0
        a.li(T1, 0x10); a.sw(T1, 0x2D8, S0); a.li(T1, 0xEE); a.sw(T1, 0x2C4, S0)
        a.li(A0, 0); a.jal("mode"); a.nop(); a.sw(V0, 0x104, S0)
        a.lw(T1, 0x2C4, S0); a.nop(); a.sw(T1, 0x11C, S0)
        a.lw(T1, 0x2D8, S0); a.nop(); a.sw(T1, 0x12C, S0)
        # mode 2 (sentinels must survive)
        a.li(T1, 0xEE); a.sw(T1, 0x2C4, S0); a.sw(T1, 0x2D0, S0)
        a.li(A0, 2); a.jal("mode"); a.nop(); a.sw(V0, 0x108, S0)
        a.lw(T1, 0x2C4, S0); a.nop(); a.sw(T1, 0x130, S0)
        a.lw(T1, 0x2D0, S0); a.nop(); a.sw(T1, 0x134, S0)
        # mode 5
        a.li(A0, 5); a.jal("mode"); a.nop(); a.sw(V0, 0x10C, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpumode", overrides={"mode": "harness_gpu_mode_worker"},
            roots=["modestub", "fillstub", "getstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x100), uword(0x104), uword(0x108), uword(0x10C)), (0, 0x2A, 0, 0))
        self.assertEqual((uword(0x2C), uword(0x28), uword(0x24)), (8, 4, 1))
        self.assertEqual([uword(0x30 + 4 * i) for i in range(8)], [0, 0x55] * 4)
        self.assertEqual((uword(0x110), uword(0x114), uword(0x118)), (0x01000000, 1025, 0x810))
        self.assertEqual((uword(0x120), uword(0x124), uword(0x128)), (0, 0, 0x55))
        self.assertEqual((uword(0x11C), uword(0x12C)), (0, 0x810))
        self.assertEqual((uword(0x130), uword(0x134)), (0xEE, 0xEE))
        self.assertEqual(uword(0x48), 0)
        self.assertEqual([(uword(0x80 + 12 * i), uword(0x84 + 12 * i), uword(0x88 + 12 * i))
                          for i in range(4)],
                         [(DATA + 0x400, 0, 256), (DATA + 0x1000, 0, 6144)] * 2)

    def test_native_libgpu_deadline_check(self):
        """The deadline check over recording stubs: inside the deadline
        it answers 0 and the poll counter advances; past the deadline
        it prints (string, backlog, status, channel, address on the
        stack), resets the ring and channel inside the mode wrap and
        answers -1; the counter alone trips it past 0xF0000."""
        a = Asm(BASE)
        a.label("tickstub")                                   # answers the "now" cell
        a.li(T9, DATA); a.lw(T2, 0x24, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x24, T9)
        a.lw(V0, 0x60, T9); a.nop(); a.jr(RA); a.nop()
        a.label("printstub")                                  # records a0-a3 and the stack word
        a.li(T9, DATA); a.lw(T2, 0x28, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x28, T9)
        a.sw(A0, 0x80, T9); a.sw(A1, 0x84, T9); a.sw(A2, 0x88, T9); a.sw(A3, 0x8C, T9)
        a.lw(T2, 16, SP); a.nop(); a.sw(T2, 0x90, T9); a.jr(RA); a.nop()
        a.label("modestub")                                   # logs a0, answers 0x55
        a.li(T9, DATA); a.lw(T2, 0x2C, T9); a.nop(); a.sll(T3, T2, 2); a.addu(T3, T3, T9)
        a.sw(A0, 0x30, T3); a.addiu(T2, T2, 1); a.sw(T2, 0x2C, T9)
        a.li(V0, 0x55); a.jr(RA); a.nop()
        a.label("check"); a.jr(RA); a.nop()                   # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["tickstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["printstub"]); a.sw(T1, 0x25C, S0)
        a.li(T1, a.labels["modestub"]); a.sw(T1, 0x264, S0)
        for i in range(5):                                    # port pointers
            a.li(T1, DATA + 0x2C0 + 4 * i); a.sw(T1, 0x294 + 4 * i, S0)
        a.li(T1, DATA + 0x2D8); a.sw(T1, 0x26C, S0)           # extra pointer
        a.li(T1, 1000); a.sw(T1, 0x284, S0)                   # deadline
        a.li(T1, 100); a.sw(T1, 0x60, S0)                     # now
        # 1: inside the deadline
        a.jal("check"); a.nop(); a.sw(V0, 0x100, S0)
        a.lw(T1, 0x288, S0); a.nop(); a.sw(T1, 0x120, S0)     # counter after
        # 2: past the deadline
        a.li(T1, 0xA0); a.sw(T1, 0x2C4, S0)
        a.li(T1, 0xB0); a.sw(T1, 0x2C8, S0)
        a.li(T1, 0xC0); a.sw(T1, 0x2D0, S0)
        a.li(T1, 0x10); a.sw(T1, 0x2D8, S0)
        a.li(T1, 5); a.sw(T1, 0x270, S0)                      # in=5, out=2
        a.li(T1, 2); a.sw(T1, 0x274, S0)
        a.li(T1, 2000); a.sw(T1, 0x60, S0)
        a.jal("check"); a.nop(); a.sw(V0, 0x104, S0)
        for src, dst in ((0x2C4, 0x110), (0x2D0, 0x114), (0x2D8, 0x118),
                         (0x270, 0x128), (0x274, 0x12C), (0x280, 0x130)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, dst, S0)
        for j in range(5):                                    # the print record
            a.lw(T1, 0x80 + 4 * j, S0); a.nop(); a.sw(T1, 0x140 + 4 * j, S0)
        # 3: the counter at the edge, then past it
        a.li(T1, 100); a.sw(T1, 0x60, S0)
        a.li(T1, 0xF0000); a.sw(T1, 0x288, S0)
        a.jal("check"); a.nop(); a.sw(V0, 0x108, S0)
        a.lw(T1, 0x288, S0); a.nop(); a.sw(T1, 0x124, S0)
        a.jal("check"); a.nop(); a.sw(V0, 0x10C, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpudeadline", overrides={"check": "harness_gpu_deadline_check"},
            roots=["tickstub", "printstub", "modestub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x100), uword(0x104), uword(0x108), uword(0x10C)),
                         (0, 0xFFFFFFFF, 0, 0xFFFFFFFF))
        self.assertEqual((uword(0x24), uword(0x28), uword(0x2C)), (4, 2, 4))
        self.assertEqual([uword(0x30 + 4 * i) for i in range(4)], [0, 0x55] * 2)
        self.assertEqual((uword(0x120), uword(0x124)), (1, 0xF0001))
        self.assertEqual((uword(0x140), uword(0x144), uword(0x148), uword(0x14C), uword(0x150)),
                         (DATA + 0x2E0, 3, 0xA0, 0xC0, 0xB0))
        self.assertEqual((uword(0x110), uword(0x114), uword(0x118)), (0x01000000, 1025, 0x810))
        self.assertEqual((uword(0x128), uword(0x12C), uword(0x130)), (0, 0, 0x55))

    def test_native_libgpu_list_dma(self):
        """The list DMA start: the enable bit is set, the channel is
        pointed at the list's last word with the count and started,
        the deadline arms, and the busy poll answers the count once
        the wait stub clears the channel; a failing wait answers -1."""
        a = Asm(BASE)
        a.label("armstub")
        a.li(T9, DATA); a.lw(T2, 0x1C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x1C, T9)
        a.jr(RA); a.nop()
        a.label("waitstub")                                   # behaviour from the mode cell
        a.li(T9, DATA); a.lw(T2, 0x20, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x20, T9)
        a.lw(V0, 0x60, T9); a.nop()
        a.bne(V0, ZERO, "waitdone"); a.nop()
        a.sw(ZERO, 0x2DC, T9)                                 # channel done
        a.label("waitdone"); a.jr(RA); a.nop()
        a.label("startdma"); a.jr(RA); a.nop()                # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["armstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["waitstub"]); a.sw(T1, 0x25C, S0)
        for k, off in enumerate((0xA8, 0xAC, 0xB0, 0xB4)):    # channel pointers (+20..+32)
            a.li(T1, DATA + 0x2D4 + 4 * k); a.sw(T1, 0x294 + off - 0x94, S0)
        a.li(T1, 0x10); a.sw(T1, 0x2E0, S0)                   # enable cell (+32 target)
        a.li(A0, DATA + 0x300); a.li(A1, 5)
        a.jal("startdma"); a.nop(); a.sw(V0, 0x100, S0)
        for j in range(4):
            a.lw(T1, 0x2D4 + 4 * j, S0); a.nop(); a.sw(T1, 0x110 + 4 * j, S0)
        a.li(T1, 7); a.sw(T1, 0x60, S0)                       # wait now fails
        a.li(T1, 0x20); a.sw(T1, 0x2E0, S0)
        a.li(A0, DATA + 0x300); a.li(A1, 3)
        a.jal("startdma"); a.nop(); a.sw(V0, 0x104, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpulistdma", overrides={"startdma": "harness_gpu_list_dma"},
            roots=["armstub", "waitstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x100), uword(0x104)), (5, 0xFFFFFFFF))
        self.assertEqual((uword(0x1C), uword(0x20)), (2, 2))
        self.assertEqual((uword(0x110), uword(0x114), uword(0x118), uword(0x11C)),
                         (DATA + 0x300 + 16, 5, 0, 0x08000010))

    def test_native_libgpu_get_gpu_mode(self):
        """The GPU mode probe: it sends 0x10000007 to the control
        port and reads the data port back. A 2 answers 1, or 2 after
        sending 0x09000001 when a0's bit 3 is set; anything else
        pushes the status-derived E1 word out and answers 0."""
        a = Asm(BASE)
        a.label("probe"); a.jr(RA); a.nop()                   # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for i in range(5):                                    # port pointers
            a.li(T1, DATA + 0x2C0 + 4 * i); a.sw(T1, 0x294 + 4 * i, S0)
        a.li(T1, 2); a.sw(T1, 0x2C0, S0)                      # info answer 2
        a.li(A0, 0); a.jal("probe"); a.nop(); a.sw(V0, 0x100, S0)
        a.lw(T1, 0x2C4, S0); a.nop(); a.sw(T1, 0x110, S0)
        a.li(A0, 8); a.jal("probe"); a.nop(); a.sw(V0, 0x104, S0)
        a.lw(T1, 0x2C4, S0); a.nop(); a.sw(T1, 0x114, S0)
        a.li(T1, 5); a.sw(T1, 0x2C0, S0)                      # other answer
        a.li(A0, 0); a.jal("probe"); a.nop(); a.sw(V0, 0x108, S0)
        a.lw(T1, 0x2C0, S0); a.nop(); a.sw(T1, 0x118, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpuprobe", overrides={"probe": "harness_gpu_get_gpu_mode"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x100), uword(0x104), uword(0x108)), (1, 2, 0))
        self.assertEqual((uword(0x110), uword(0x114)), (0x10000007, 0x09000001))
        self.assertEqual(uword(0x118), 0xE1001007)

    def test_native_libgpu_direct_fronts(self):
        """The direct transfer fronts over recording stubs: the load
        front guards, arms the deadline inline (tick + 240, counter
        zeroed), registers and runs the table's +32 word with the
        rect and data; the store front runs +28 after one wait; a
        failing wait answers -1; the move front builds its packet
        and runs +24 with the packet less 8, and an empty rect is -1."""
        a = Asm(BASE)
        a.label("guardstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9); a.jr(RA); a.nop()
        a.label("tickstub")
        a.li(T9, DATA); a.lw(V0, 0x60, T9); a.nop(); a.jr(RA); a.nop()
        a.label("waitstub")                                   # mode cell: 0 clears busy, else the answer
        a.li(T9, DATA); a.lw(T2, 0x20, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x20, T9)
        a.lw(V0, 0x64, T9); a.nop()
        a.bne(V0, ZERO, "waitdone"); a.nop()
        a.sw(ZERO, 0x2D0, T9)
        a.label("waitdone"); a.jr(RA); a.nop()
        a.label("syncstub")
        a.li(T9, DATA); a.sw(A0, 0x58, T9); a.sw(A1, 0x5C, T9); a.jr(RA); a.nop()
        a.label("workstub")                                   # logs (a0, a1) pairs
        a.li(T9, DATA); a.lw(T2, 0x28, T9); a.nop(); a.sll(T3, T2, 3); a.addu(T3, T3, T9)
        a.sw(A0, 0x80, T3); a.sw(A1, 0x84, T3); a.addiu(T2, T2, 1); a.sw(T2, 0x28, T9)
        a.jr(RA); a.nop()
        a.label("loadd"); a.jr(RA); a.nop()                   # native (tests/harness.c)
        a.label("stored"); a.jr(RA); a.nop()
        a.label("moved"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, name in ((0x248, "guardstub"), (0x258, "tickstub"),
                           (0x25C, "waitstub"), (0x268, "syncstub")):
            a.li(T1, a.labels[name]); a.sw(T1, slot, S0)
        a.li(T1, DATA + 0x340); a.sw(T1, 0x240, S0)           # queue table pointer
        a.li(T1, a.labels["workstub"])
        a.sw(T1, 0x358, S0); a.sw(T1, 0x35C, S0); a.sw(T1, 0x360, S0)  # table +24/+28/+32
        for i in range(5):                                    # port pointers
            a.li(T1, DATA + 0x2C0 + 4 * i); a.sw(T1, 0x294 + 4 * i, S0)
        a.li(T1, 0x04000000); a.sw(T1, 0x2C4, S0)             # status ready
        a.li(T1, 100); a.sw(T1, 0x60, S0)                     # now
        a.li(T1, 77); a.sw(T1, 0x288, S0)                     # stale counter
        a.li(T1, (3 << 16) | 40); a.sw(T1, 0x304, S0)         # rect h|w
        a.li(T1, 0x11112222); a.sw(T1, 0x300, S0)             # rect word0
        # 1: load direct, idle
        a.li(A0, DATA + 0x300); a.li(A1, DATA + 0x320)
        a.jal("loadd"); a.nop(); a.sw(V0, 0x100, S0)
        a.lw(T1, 0x284, S0); a.nop(); a.sw(T1, 0x110, S0)     # deadline armed
        a.lw(T1, 0x288, S0); a.nop(); a.sw(T1, 0x114, S0)     # counter zeroed
        # 2: store direct, one wait while the channel is busy
        a.li(T1, 0x01000000); a.sw(T1, 0x2D0, S0)
        a.li(A0, DATA + 0x300); a.li(A1, DATA + 0x330)
        a.jal("stored"); a.nop(); a.sw(V0, 0x104, S0)
        # 3: load direct, the wait fails
        a.li(T1, 0x01000000); a.sw(T1, 0x2D0, S0)
        a.li(T1, 7); a.sw(T1, 0x64, S0)
        a.li(A0, DATA + 0x300); a.li(A1, DATA + 0x320)
        a.jal("loadd"); a.nop(); a.sw(V0, 0x108, S0)
        # 4: move direct
        a.sw(ZERO, 0x64, S0); a.sw(ZERO, 0x2D0, S0)
        a.li(A0, DATA + 0x300); a.li(A1, 0x1234); a.li(A2, 0x567)
        a.jal("moved"); a.nop(); a.sw(V0, 0x10C, S0)
        for j in range(3):
            a.lw(T1, 0x2F0 + 4 * j, S0); a.nop(); a.sw(T1, 0x118 + 4 * j, S0)
        # 5: move direct with an empty width
        a.li(T1, 3 << 16); a.sw(T1, 0x304, S0)
        a.li(A0, DATA + 0x300); a.li(A1, 1); a.li(A2, 2)
        a.jal("moved"); a.nop(); a.sw(V0, 0x124, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpudirect",
            overrides={"loadd": "harness_gpu_load_direct",
                       "stored": "harness_gpu_store_direct",
                       "moved": "harness_gpu_move_direct"},
            roots=["guardstub", "tickstub", "waitstub", "syncstub", "workstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x00), uword(0x04)), (DATA + 0x2E0, DATA + 0x300))
        self.assertEqual((uword(0x58), uword(0x5C)), (2, DATA + 0x666))
        self.assertEqual((uword(0x100), uword(0x104), uword(0x108), uword(0x10C), uword(0x124)),
                         (0, 0, 0xFFFFFFFF, 0, 0xFFFFFFFF))
        self.assertEqual((uword(0x110), uword(0x114)), (340, 0))
        self.assertEqual((uword(0x20), uword(0x28)), (2, 3))
        self.assertEqual([(uword(0x80 + 8 * i), uword(0x84 + 8 * i)) for i in range(3)],
                         [(DATA + 0x300, DATA + 0x320), (DATA + 0x300, DATA + 0x330),
                          (DATA + 0x2E8, 0x11112222)])
        self.assertEqual((uword(0x118), uword(0x11C), uword(0x120)),
                         (0x11112222, (0x567 << 16) | 0x1234, (3 << 16) | 40))

    def test_native_libgpu_draw_sync(self):
        """The draw sync over recording stubs: blocking with an empty
        idle ring answers 0 after arming; with a backlog it drains
        (the stub advances out by the step cell) and waits; a failing
        wait answers -1. Polling answers the backlog after one drain,
        or 1 while busy with an empty ring."""
        a = Asm(BASE)
        a.label("armstub")
        a.li(T9, DATA); a.lw(T2, 0x1C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x1C, T9)
        a.jr(RA); a.nop()
        a.label("drainstub")                                  # advances out by the step cell
        a.li(T9, DATA); a.lw(T2, 0x24, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x24, T9)
        a.lw(T2, 0x60, T9); a.lw(T3, 0x274, T9); a.nop(); a.addu(T3, T3, T2); a.sw(T3, 0x274, T9)
        a.jr(RA); a.nop()
        a.label("waitstub")
        a.li(T9, DATA); a.lw(T2, 0x20, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x20, T9)
        a.lw(V0, 0x64, T9); a.nop(); a.jr(RA); a.nop()
        a.label("sync"); a.jr(RA); a.nop()                    # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["armstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["waitstub"]); a.sw(T1, 0x25C, S0)
        a.li(T1, a.labels["drainstub"]); a.sw(T1, 0x260, S0)
        for i in range(5):                                    # port pointers
            a.li(T1, DATA + 0x2C0 + 4 * i); a.sw(T1, 0x294 + 4 * i, S0)
        a.li(T1, 0x04000000); a.sw(T1, 0x2C4, S0)             # status ready
        a.li(T1, 2); a.sw(T1, 0x60, S0)                       # drain step
        # 1: blocking, empty and idle
        a.li(A0, 0); a.jal("sync"); a.nop(); a.sw(V0, 0x100, S0)
        # 2: blocking with a backlog the drain stub clears
        a.li(T1, 2); a.sw(T1, 0x270, S0)                      # in=2, out=0
        a.li(A0, 0); a.jal("sync"); a.nop(); a.sw(V0, 0x104, S0)
        # 3: blocking, the wait fails
        a.li(T1, 4); a.sw(T1, 0x270, S0)                      # in=4, out=2
        a.li(T1, 7); a.sw(T1, 0x64, S0)
        a.li(A0, 0); a.jal("sync"); a.nop(); a.sw(V0, 0x108, S0)
        # 4: poll with a backlog (drain runs, step 0 keeps it)
        a.sw(ZERO, 0x64, S0); a.sw(ZERO, 0x60, S0)
        a.li(T1, 5); a.sw(T1, 0x270, S0)                      # in=5, out=2
        a.li(T1, 2); a.sw(T1, 0x274, S0)
        a.li(A0, 1); a.jal("sync"); a.nop(); a.sw(V0, 0x10C, S0)
        # 5: poll, empty ring but the status is not ready
        a.li(T1, 2); a.sw(T1, 0x270, S0)                      # in=out=2
        a.sw(T1, 0x274, S0)
        a.sw(ZERO, 0x2C4, S0)
        a.li(A0, 1); a.jal("sync"); a.nop(); a.sw(V0, 0x110, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpudrawsync", overrides={"sync": "harness_gpu_draw_sync"},
            roots=["armstub", "drainstub", "waitstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x100), uword(0x104), uword(0x108), uword(0x10C), uword(0x110)),
                         (0, 0, 0xFFFFFFFF, 3, 1))
        self.assertEqual((uword(0x1C), uword(0x20), uword(0x24)), (3, 2, 3))

    def test_native_libgpu_put_draw_env_direct(self):
        """The direct draw-environment writer: the width and height
        clamp in place to one below the limits; the wide path fills
        buffer A with the full command set and buffer B through three
        read-start calls; the narrow path fills the short form; the
        set-up entry sends buffer A either way."""
        a = Asm(BASE)
        a.label("readstub")                                   # logs a0, answers 0x100+a0
        a.li(T9, DATA); a.lw(T2, 0x28, T9); a.nop(); a.sll(T3, T2, 2); a.addu(T3, T3, T9)
        a.sw(A0, 0x80, T3); a.addiu(T2, T2, 1); a.sw(T2, 0x28, T9)
        a.li(V0, 0x100); a.addu(V0, V0, A0); a.jr(RA); a.nop()
        a.label("setupstub")
        a.li(T9, DATA); a.lw(T2, 0x24, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x24, T9)
        a.sw(A0, 0x58, T9); a.jr(RA); a.nop()
        a.label("putenv"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["readstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["setupstub"]); a.sw(T1, 0x25C, S0)
        for i in range(5):                                    # port pointers
            a.li(T1, DATA + 0x2C0 + 4 * i); a.sw(T1, 0x294 + 4 * i, S0)
        a.li(T1, 0x123); a.sw(T1, 0x2C4, S0)                  # status word
        a.li(T1, 1024); a.sh(T1, 0x2B0, S0)                   # limits
        a.li(T1, 512); a.sh(T1, 0x2B2, S0)
        # wide: x=10, width 40, height 600 -> clamps to 511
        a.li(T1, (7 << 16) | 10); a.sw(T1, 0x300, S0)
        a.li(T1, (600 << 16) | 40); a.sw(T1, 0x304, S0)
        a.li(A0, DATA + 0x300); a.li(A1, 0x80000001)
        a.jal("putenv"); a.nop(); a.sw(V0, 0x100, S0)
        for j in range(9):
            a.lw(T1, 0x400 + 4 * j, S0); a.nop(); a.sw(T1, 0x110 + 4 * j, S0)
        for j in range(4):
            a.lw(T1, 0x440 + 4 * j, S0); a.nop(); a.sw(T1, 0x138 + 4 * j, S0)
        a.lw(T1, 0x304, S0); a.nop(); a.sw(T1, 0x148, S0)     # rect after clamp
        # narrow: x=0, width 64
        a.li(T1, 7 << 16); a.sw(T1, 0x300, S0)
        a.li(T1, (10 << 16) | 64); a.sw(T1, 0x304, S0)
        a.li(A0, DATA + 0x300); a.li(A1, 0x80000001)
        a.jal("putenv"); a.nop(); a.sw(V0, 0x104, S0)
        for j in range(6):
            a.lw(T1, 0x400 + 4 * j, S0); a.nop(); a.sw(T1, 0x150 + 4 * j, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpuputenv", overrides={"putenv": "harness_gpu_put_draw_env"},
            roots=["readstub", "setupstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x100), uword(0x104)), (0, 0))
        self.assertEqual((uword(0x28), uword(0x24)), (3, 2))
        self.assertEqual([uword(0x80 + 4 * i) for i in range(3)], [3, 4, 5])
        self.assertEqual(uword(0x58), DATA + 0x400)
        self.assertEqual([uword(0x110 + 4 * j) for j in range(9)],
                         [0x08100440, 0xE3000000, 0xE4FFFFFF, 0xE5000000, 0xE6000000,
                          0xE1000523, 0x60000001, (7 << 16) | 10, (511 << 16) | 40])
        self.assertEqual([uword(0x138 + 4 * j) for j in range(4)],
                         [0x03FFFFFF, 0xE3000103, 0xE4000104, 0xE5000105])
        self.assertEqual(uword(0x148), (511 << 16) | 40)
        self.assertEqual([uword(0x150 + 4 * j) for j in range(6)],
                         [0x05FFFFFF, 0xE6000000, 0xE1000523, 0x02000001,
                          7 << 16, (10 << 16) | 64])

    def test_native_libgpu_set_draw_env_packet(self):
        """The draw-environment packet builder over canned word
        entries: the clip words take the origin and the far corner
        (origin plus size minus one), the offset, mode and window
        words take their environment fields; with the +24 byte set a
        coloured rectangle follows (colour bytes 25-27, origin less
        the offset, size clamped one below the limits) and the count
        byte is 9 instead of 6."""
        a = Asm(BASE)

        def word_stub(name, cell, answer, nargs=2):
            a.label(name)
            a.li(T9, DATA); a.sw(A0, cell, T9); a.sw(A1, cell + 4, T9)
            if nargs == 3:
                a.sw(A2, cell + 8, T9)
            a.li(V0, answer); a.jr(RA); a.nop()

        word_stub("e3stub", 0x80, 0xE3000001)
        word_stub("e4stub", 0x88, 0xE4000002)
        word_stub("offstub", 0x90, 0xE5000003)
        word_stub("modestub", 0x98, 0xE1000004, nargs=3)
        a.label("winstub")
        a.li(T9, DATA); a.sw(A0, 0xA4, T9); a.li(V0, 0xE2000005); a.jr(RA); a.nop()
        a.label("build"); a.jr(RA); a.nop()                   # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, name in ((0x258, "e3stub"), (0x25C, "e4stub"), (0x260, "offstub"),
                           (0x264, "modestub"), (0x268, "winstub")):
            a.li(T1, a.labels[name]); a.sw(T1, slot, S0)
        a.li(T1, 1024); a.sh(T1, 0x2B0, S0)                   # limits
        a.li(T1, 512); a.sh(T1, 0x2B2, S0)
        a.li(T1, (7 << 16) | 10); a.sw(T1, 0x300, S0)         # rect y|x
        a.li(T1, (600 << 16) | 40); a.sw(T1, 0x304, S0)       # rect h|w
        a.li(T1, (4 << 16) | 3); a.sw(T1, 0x308, S0)          # offset
        a.li(T1, 0x1234); a.sh(T1, 0x314, S0)                 # +20
        for off, byte in ((0x316, 0x56), (0x317, 0x9A), (0x318, 1),
                          (0x319, 0x11), (0x31A, 0x22), (0x31B, 0x33)):
            a.li(T1, byte); a.sb(T1, off, S0)
        a.li(T1, 0xEE); a.sw(T1, 0x45C, S0)                   # packet sentinel at +28
        a.li(A0, DATA + 0x440); a.li(A1, DATA + 0x300)
        a.jal("build"); a.nop()
        for j in range(10):
            a.lw(T1, 0x440 + 4 * j, S0); a.nop(); a.sw(T1, 0x110 + 4 * j, S0)
        a.lbu(T1, 0x443, S0); a.nop(); a.sw(T1, 0x13C, S0)    # count byte
        a.sb(ZERO, 0x318, S0)                                 # plain packet this time
        a.li(A0, DATA + 0x440); a.li(A1, DATA + 0x300)
        a.jal("build"); a.nop()
        a.lbu(T1, 0x443, S0); a.nop(); a.sw(T1, 0x140, S0)
        a.lw(T1, 0x45C, S0); a.nop(); a.sw(T1, 0x144, S0)     # +28 untouched
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpusetenv", overrides={"build": "harness_gpu_set_draw_env_packet"},
            roots=["e3stub", "e4stub", "offstub", "modestub", "winstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x80), uword(0x84)), (10, 7))
        self.assertEqual((uword(0x88), uword(0x8C)), (49, 606))
        self.assertEqual((uword(0x90), uword(0x94)), (3, 4))
        self.assertEqual((uword(0x98), uword(0x9C), uword(0xA0)), (0x9A, 0x56, 0x1234))
        self.assertEqual(uword(0xA4), DATA + 0x30C)
        self.assertEqual([uword(0x110 + 4 * j) for j in range(10)],
                         [9 << 24, 0xE3000001, 0xE4000002, 0xE5000003, 0xE1000004,
                          0xE2000005, 0xE6000000, 0x60332211, (3 << 16) | 7, (511 << 16) | 40])
        self.assertEqual((uword(0x13C), uword(0x140), uword(0x144)), (9, 6, 0x60332211))

    def test_native_libgpu_set_draw_env_packet_fill(self):
        """The split packet builder: the wide rect takes the 0x60
        command with the origin shifted by the offset, the narrow
        rect (x and width multiples of 64) takes 0x02 with the origin
        as-is; the size clamps the same in both."""
        a = Asm(BASE)

        def word_stub(name, answer):
            a.label(name)
            a.li(V0, answer); a.jr(RA); a.nop()

        word_stub("e3stub", 0xE3000001)
        word_stub("e4stub", 0xE4000002)
        word_stub("offstub", 0xE5000003)
        word_stub("modestub", 0xE1000004)
        word_stub("winstub", 0xE2000005)
        a.label("build"); a.jr(RA); a.nop()                   # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for slot, name in ((0x258, "e3stub"), (0x25C, "e4stub"), (0x260, "offstub"),
                           (0x264, "modestub"), (0x268, "winstub")):
            a.li(T1, a.labels[name]); a.sw(T1, slot, S0)
        a.li(T1, 1024); a.sh(T1, 0x2B0, S0)
        a.li(T1, 512); a.sh(T1, 0x2B2, S0)
        a.li(T1, (7 << 16) | 10); a.sw(T1, 0x300, S0)         # wide: x=10
        a.li(T1, (600 << 16) | 40); a.sw(T1, 0x304, S0)
        a.li(T1, (4 << 16) | 3); a.sw(T1, 0x308, S0)
        for off, byte in ((0x318, 1), (0x319, 0x11), (0x31A, 0x22), (0x31B, 0x33)):
            a.li(T1, byte); a.sb(T1, off, S0)
        a.li(A0, DATA + 0x440); a.li(A1, DATA + 0x300)
        a.jal("build"); a.nop()
        for j in (7, 8, 9):
            a.lw(T1, 0x440 + 4 * j, S0); a.nop(); a.sw(T1, 0x110 + 4 * (j - 7), S0)
        a.lbu(T1, 0x443, S0); a.nop(); a.sw(T1, 0x11C, S0)
        a.li(T1, 7 << 16); a.sw(T1, 0x300, S0)                # narrow: x=0, w=64
        a.li(T1, (600 << 16) | 64); a.sw(T1, 0x304, S0)
        a.li(A0, DATA + 0x440); a.li(A1, DATA + 0x300)
        a.jal("build"); a.nop()
        for j in (7, 8, 9):
            a.lw(T1, 0x440 + 4 * j, S0); a.nop(); a.sw(T1, 0x120 + 4 * (j - 7), S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpusetenvfill", overrides={"build": "harness_gpu_set_draw_env_fill"},
            roots=["e3stub", "e4stub", "offstub", "modestub", "winstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([uword(0x110 + 4 * j) for j in range(3)],
                         [0x60332211, (3 << 16) | 7, (511 << 16) | 40])
        self.assertEqual(uword(0x11C), 9)
        self.assertEqual([uword(0x120 + 4 * j) for j in range(3)],
                         [0x02332211, 7 << 16, (511 << 16) | 64])

    def test_native_libgpu_rect_guard(self):
        """The rect debug guard: level 0 is silent; level 2 prints the
        info string with the name, then the rect string with x, y, w and
        h in the stack slot; level 1 with an over-wide rect prints the
        warning string instead, and a valid rect at level 1 is silent.
        The print stub records both calls in sequence."""
        a = Asm(BASE)
        a.label("printstub")
        a.li(T9, DATA)
        a.lw(T3, 0x40, T9); a.nop()                       # call index
        a.sll(T3, T3, 5); a.addu(T3, T3, T9)
        a.sw(A0, 0x00, T3); a.sw(A1, 0x04, T3); a.sw(A2, 0x08, T3); a.sw(A3, 0x0C, T3)
        a.lw(T2, 16, SP); a.nop(); a.sw(T2, 0x10, T3)
        a.lw(T3, 0x40, T9); a.nop(); a.addiu(T3, T3, 1); a.sw(T3, 0x40, T9)
        a.jr(RA); a.nop()
        a.label("guard"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["printstub"]); a.sw(T1, 0x290, S0)
        a.li(T1, 1024); a.sh(T1, 0x282, S0)
        a.li(T1, 512); a.sh(T1, 0x284, S0)
        for i, h in enumerate((10, 20, 30, 40)):            # rect x y w h at DATA+0x300
            a.li(T1, h); a.sh(T1, 0x300 + 2 * i, S0)
        def run(level, slot):
            a.li(T1, level); a.sb(T1, 0x280, S0)
            a.sw(ZERO, 0x40, S0)
            a.li(A0, DATA + 0x310); a.li(A1, DATA + 0x300)
            a.jal("guard"); a.nop()
            a.lw(T1, 0x40, S0); a.nop(); a.sw(T1, slot, S0)
            for i in range(5):
                a.lw(T1, 4 * i, S0); a.nop(); a.sw(T1, slot + 4 + 4 * i, S0)
            for i in range(5):
                a.lw(T1, 0x20 + 4 * i, S0); a.nop(); a.sw(T1, slot + 24 + 4 * i, S0)
        run(0, 0x100)
        run(2, 0x130)
        run(1, 0x160)                                      # valid: silent
        a.li(T1, 2000); a.sh(T1, 0x304, S0)                # w past the limit
        run(1, 0x190)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpuguard", overrides={"guard": "harness_gpu_rect_guard"},
            roots=["printstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(uword(0x100), 0)
        self.assertEqual(uword(0x130), 2)
        self.assertEqual((uword(0x134), uword(0x138)), (DATA + 0x2B0, DATA + 0x310))
        self.assertEqual((uword(0x148), uword(0x14C), uword(0x150)), (DATA + 0x2C0, 10, 20))
        self.assertEqual((uword(0x154), uword(0x158)), (30, 40))
        self.assertEqual(uword(0x160), 0)
        self.assertEqual(uword(0x190), 2)
        self.assertEqual((uword(0x194), uword(0x198)), (DATA + 0x2A0, DATA + 0x310))
        self.assertEqual((uword(0x1A8), uword(0x1B4)), (DATA + 0x2C0, 2000))

    def test_native_libgpu_load_wrappers(self):
        """The three load wrappers over a recording load stub: the CLUT
        loads build (x, y, 256 or 16, 1) and answer the CLUT identifier;
        the texture load scales its stack width by colour mode (quarter
        at 0, half at 1, kept at 2, toward zero throughout) and answers
        the texture-page identifier."""
        a = Asm(BASE)
        a.label("loadstub")
        a.li(T9, DATA)
        for i in range(4):
            a.lh(T2, 2 * i, A0); a.nop(); a.sw(T2, 4 * i, T9)
        a.sw(A1, 0x10, T9); a.jr(RA); a.nop()
        a.label("clutid"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("tpgid"); a.jr(RA); a.nop()
        a.label("lclut256"); a.jr(RA); a.nop()
        a.label("lclut16"); a.jr(RA); a.nop()
        a.label("ltex"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -48); a.sw(RA, 44, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["loadstub"]); a.sw(T1, 0x250, S0)

        def snapshot(slot):
            for i in range(5):
                a.lw(T1, 4 * i, S0); a.nop(); a.sw(T1, slot + 4 * i, S0)

        a.li(T1, a.labels["clutid"]); a.sw(T1, 0x254, S0)
        a.li(A0, DATA + 0x320); a.li(A1, 320); a.li(A2, 481)
        a.jal("lclut256"); a.nop(); a.sw(V0, 0x100, S0); snapshot(0x104)
        a.li(A0, DATA + 0x320); a.li(A1, 16); a.li(A2, 2)
        a.jal("lclut16"); a.nop(); a.sw(V0, 0x118, S0); snapshot(0x11C)
        a.li(T1, a.labels["tpgid"]); a.sw(T1, 0x254, S0)

        def tex(mode, w, slot):
            a.li(T1, 7); a.sw(T1, 16, SP)                    # stack5 = y
            a.li(T1, w % (1 << 32)); a.sw(T1, 20, SP)        # stack6 = width
            a.li(T1, 9); a.sw(T1, 24, SP)                    # stack7 = height
            a.li(A0, DATA + 0x320); a.li(A1, mode % (1 << 32)); a.li(A2, 640); a.li(A3, 5)
            a.jal("ltex"); a.nop(); a.sw(V0, slot, S0); snapshot(slot + 4)

        tex(2, 101, 0x130)
        tex(0, 101, 0x148)
        tex(1, 101, 0x160)
        tex(0, -101, 0x178)
        a.lw(RA, 44, SP); a.jr(RA); a.addiu(SP, SP, 48)
        stop, _, ram = self.run_program(
            a, "main", "gpuloadwrap",
            overrides={"clutid": "harness_gpu_clut_id",
                       "tpgid": "harness_gpu_texture_page",
                       "lclut256": "harness_gpu_load_clut_256",
                       "lclut16": "harness_gpu_load_clut_16",
                       "ltex": "harness_gpu_load_texture"},
            roots=["loadstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        rect = lambda slot: tuple(word(slot + 4 + 4 * i) for i in range(4))  # noqa: E731
        self.assertEqual(uword(0x100), ((481 << 6) | 20) & 0xFFFF)
        self.assertEqual(rect(0x100), (320, 481, 256, 1))
        self.assertEqual(uword(0x114), DATA + 0x320)
        self.assertEqual(uword(0x118), (2 << 6) | 1)
        self.assertEqual(rect(0x118), (16, 2, 16, 1))
        tpage = lambda mode: (mode & 3) << 7  # noqa: E731
        self.assertEqual((uword(0x130), rect(0x130)), (tpage(2), (5, 7, 101, 9)))
        self.assertEqual((uword(0x148), rect(0x148)), (tpage(0), (5, 7, 25, 9)))
        self.assertEqual((uword(0x160), rect(0x160)), (tpage(1), (5, 7, 50, 9)))
        self.assertEqual(rect(0x178), (5, 7, -25, 9))

    def test_native_libgpu_small_entries(self):
        """The 20-byte structure setter places its four halfwords, zeroes
        the rest of the structure (over seeded garbage) and answers the
        structure; the flag-word getter answers the layout's word."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -48); a.sw(RA, 44, SP)
        a.li(S0, DATA)
        for i in range(5):
            a.li(T1, 0xDEADBEEF); a.sw(T1, 0x80 + 4 * i, S0)
        a.li(T1, 0x12345678); a.sw(T1, 0x260, S0)
        a.li(T1, 44); a.sw(T1, 16, SP)
        a.li(A0, DATA + 0x80); a.li(A1, 0x11111); a.li(A2, -2 % (1 << 32)); a.li(A3, 33)
        a.jal("prim20"); a.nop(); a.sw(V0, 0x00, S0)
        a.jal("flagword"); a.nop(); a.sw(V0, 0x04, S0)
        a.lw(RA, 44, SP); a.jr(RA); a.addiu(SP, SP, 48)
        a.label("prim20"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("flagword"); a.jr(RA); a.nop()
        stop, _, ram = self.run_program(
            a, "main", "gpusmall", overrides={"prim20": "harness_gpu_set_prim20",
                                              "flagword": "harness_gpu_get_flag_word"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        hword = lambda o: int.from_bytes(ram[o:o + 2], "little", signed=True)  # noqa: E731
        self.assertEqual((uword(0x00), uword(0x04)), (DATA + 0x80, 0x12345678))
        self.assertEqual(tuple(hword(0x80 + 2 * i) for i in range(10)),
                         (0x1111, -2, 33, 44, 0, 0, 0, 0, 0, 0))

    def test_native_libgpu_set_prim28(self):
        """The 28-byte structure setter over seeded garbage: the argument
        halfwords land twice, the constants and zeroes land, and the byte
        at +23 follows the flag word's limit (257 when it reads zero, 289
        otherwise) on the stack argument at the boundary value 270."""
        a = Asm(BASE)
        a.label("flagword"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("prim28"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -48); a.sw(RA, 44, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["flagword"]); a.sw(T1, 0x264, S0)
        a.li(T1, 270); a.sw(T1, 16, SP)

        def run(flag, slot):
            for i in range(7):
                a.li(T1, 0xDEADBEEF); a.sw(T1, 0x80 + 4 * i, S0)
            a.li(T1, flag); a.sw(T1, 0x260, S0)
            a.li(A0, DATA + 0x80); a.li(A1, 11); a.li(A2, 22); a.li(A3, 33)
            a.jal("prim28"); a.nop(); a.sw(V0, slot, S0)
            for i in range(7):
                a.lw(T1, 0x80 + 4 * i, S0); a.nop(); a.sw(T1, slot + 4 + 4 * i, S0)

        run(0, 0x100)
        run(1, 0x120)
        a.lw(RA, 44, SP); a.jr(RA); a.addiu(SP, SP, 48)
        stop, _, ram = self.run_program(
            a, "main", "gpuprim28", overrides={"flagword": "harness_gpu_get_flag_word",
                                               "prim28": "harness_gpu_set_prim28"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        hword = lambda o: int.from_bytes(ram[o:o + 2], "little", signed=True)  # noqa: E731
        self.assertEqual((uword(0x100), uword(0x120)), (DATA + 0x80, DATA + 0x80))
        self.assertEqual(tuple(hword(0x104 + 2 * i) for i in range(11)),
                         (11, 22, 33, 270, 11, 22, 0, 0, 0, 0, 10))
        self.assertEqual(tuple(ram[0x104 + 22 + i] for i in range(6)), (1, 0, 0, 0, 0, 0))
        self.assertEqual(ram[0x124 + 23], 1)

    def test_native_libgpu_dispatches(self):
        """The two queue dispatches over recording stubs: the one-rect
        dispatch prints only at debug level 2 and always calls the
        table's +60 worker with its arguments; the fill dispatch guards
        the rect under its name and calls the +8 worker with the +12
        word, command 8 and the packed low bytes of (a3, a2, a1)."""
        a = Asm(BASE)
        a.label("printstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9)
        a.lw(T2, 0x1C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x1C, T9)
        a.jr(RA); a.nop()
        a.label("workerstub")
        a.li(T9, DATA)
        a.sw(A0, 0x08, T9); a.sw(A1, 0x0C, T9); a.sw(A2, 0x10, T9); a.sw(A3, 0x14, T9)
        a.addiu(V0, ZERO, 7); a.jr(RA); a.nop()
        a.label("guardstub")
        a.li(T9, DATA); a.sw(A0, 0x20, T9); a.sw(A1, 0x24, T9); a.jr(RA); a.nop()
        a.label("disp60"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("fill"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, DATA + 0x280); a.sw(T1, 0x240, S0)           # queue table pointer
        a.li(T1, a.labels["printstub"]); a.sw(T1, 0x290, S0)
        a.li(T1, a.labels["guardstub"]); a.sw(T1, 0x248, S0)
        a.li(T1, a.labels["workerstub"]); a.sw(T1, 0x288, S0)  # table +8
        a.li(T1, 0xABCD); a.sw(T1, 0x28C, S0)                  # table +12
        a.li(T1, a.labels["workerstub"]); a.sw(T1, 0x2BC, S0)  # table +60
        a.sb(ZERO, 0x280, S0)                                  # debug level (table's spare first byte)
        a.li(A0, DATA + 0x300); a.li(A1, DATA + 0x320)
        a.jal("disp60"); a.nop(); a.sw(V0, 0x100, S0)
        a.lw(T1, 0x1C, S0); a.nop(); a.sw(T1, 0x104, S0)
        for i in range(4):
            a.lw(T1, 0x08 + 4 * i, S0); a.nop(); a.sw(T1, 0x108 + 4 * i, S0)
        a.li(T1, 2); a.sb(T1, 0x280, S0)
        a.li(A0, DATA + 0x300); a.li(A1, DATA + 0x320)
        a.jal("disp60"); a.nop(); a.sw(V0, 0x118, S0)
        a.lw(T1, 0x1C, S0); a.nop(); a.sw(T1, 0x11C, S0)
        a.lw(T1, 0x00, S0); a.nop(); a.sw(T1, 0x120, S0)
        a.lw(T1, 0x04, S0); a.nop(); a.sw(T1, 0x124, S0)
        a.sb(ZERO, 0x280, S0)                                  # restore table first byte
        a.li(A0, DATA + 0x300)
        a.li(A1, 0x112); a.li(A2, 0x234); a.li(A3, 0x378)
        a.jal("fill"); a.nop(); a.sw(V0, 0x128, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpudispatch",
            overrides={"disp60": "harness_gpu_dispatch60",
                       "fill": "harness_gpu_fill_rect"},
            roots=["printstub", "workerstub", "guardstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x100), uword(0x104)), (7, 0))
        self.assertEqual((uword(0x108), uword(0x10C)), (DATA + 0x300, DATA + 0x320))
        self.assertEqual((uword(0x118), uword(0x11C)), (7, 1))
        self.assertEqual((uword(0x120), uword(0x124)), (DATA + 0x2D0, DATA + 0x300))
        self.assertEqual(uword(0x128), 7)
        self.assertEqual((uword(0x20), uword(0x24)), (DATA + 0x2D4, DATA + 0x300))
        self.assertEqual((uword(0x08), uword(0x0C), uword(0x10), uword(0x14)),
                         (0xABCD, DATA + 0x300, 8, (0x78 << 16) | (0x34 << 8) | 0x12))

    def test_native_libgpu_debug_setters(self):
        """The two debug setters over a recording print stub: setting the
        level answers the old byte and reports the three state bytes only
        for a nonzero new level; setting the state word answers the old
        word, stores the new one, and prints only at level 2."""
        a = Asm(BASE)
        a.label("printstub")
        a.li(T9, DATA)
        a.lw(T2, 0x30, T9); a.nop(); a.sll(T2, T2, 4); a.addu(T2, T2, T9)
        a.sw(A0, 0x00, T2); a.sw(A1, 0x04, T2); a.sw(A2, 0x08, T2); a.sw(A3, 0x0C, T2)
        a.lw(T2, 0x30, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x30, T9)
        a.jr(RA); a.nop()
        a.label("setlevel"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("setword"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["printstub"]); a.sw(T1, 0x290, S0)
        a.li(T1, 9); a.sb(T1, 0x280, S0)
        a.li(T1, 3); a.sb(T1, 0x282, S0)
        a.li(T1, 7); a.sb(T1, 0x283, S0)
        a.li(T1, 0xFEED); a.sw(T1, 0x28C, S0)
        a.addiu(A0, ZERO, 0)
        a.jal("setlevel"); a.nop(); a.sw(V0, 0x100, S0)
        a.lbu(T1, 0x282, S0); a.nop(); a.sw(T1, 0x104, S0)
        a.lw(T1, 0x30, S0); a.nop(); a.sw(T1, 0x108, S0)
        a.addiu(A0, ZERO, 2)
        a.jal("setlevel"); a.nop(); a.sw(V0, 0x10C, S0)
        a.lbu(T1, 0x282, S0); a.nop(); a.sw(T1, 0x110, S0)
        a.lw(T1, 0x30, S0); a.nop(); a.sw(T1, 0x114, S0)
        for i in range(4):
            a.lw(T1, 4 * i, S0); a.nop(); a.sw(T1, 0x118 + 4 * i, S0)
        a.li(A0, 0xBEEF)
        a.jal("setword"); a.nop(); a.sw(V0, 0x128, S0)
        a.lw(T1, 0x28C, S0); a.nop(); a.sw(T1, 0x12C, S0)
        a.lw(T1, 0x30, S0); a.nop(); a.sw(T1, 0x130, S0)
        a.lw(T1, 0x10, S0); a.nop(); a.sw(T1, 0x134, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpudebug",
            overrides={"setlevel": "harness_gpu_set_debug_level",
                       "setword": "harness_gpu_set_state_word"},
            roots=["printstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x100), uword(0x104), uword(0x108)), (3, 0, 0))
        self.assertEqual((uword(0x10C), uword(0x110), uword(0x114)), (0, 2, 1))
        self.assertEqual(tuple(uword(0x118 + 4 * i) for i in range(4)),
                         (DATA + 0x2D8, 2, 9, 7))
        self.assertEqual((uword(0x128), uword(0x12C), uword(0x130)), (0xFEED, 0xBEEF, 2))
        self.assertEqual(uword(0x134), DATA + 0x2DC)

    def test_native_libgpu_dispatch8_mode(self):
        """The +8 dispatch guards the rect, then runs the +8 worker with
        (the table's +28 word, the rect, 8, a1) and answers as it does.
        The mode-byte setter answers the old byte and stays silent when
        the value matches; on a change (compared as a full word) it
        prints at level 2, runs the +52 worker with 1, stores the low
        byte, and only then runs the sync entry with (2, 0)."""
        a = Asm(BASE)
        a.label("guardstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9); a.jr(RA); a.nop()
        a.label("workerstub")
        a.li(T9, DATA); a.sw(A0, 0x08, T9); a.sw(A1, 0x0C, T9)
        a.sw(A2, 0x10, T9); a.sw(A3, 0x14, T9)
        a.addiu(V0, ZERO, 9); a.jr(RA); a.nop()
        a.label("worker52")
        a.li(T9, DATA); a.sw(A0, 0x18, T9)
        a.lw(T2, 0x34, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x34, T9)
        a.jr(RA); a.nop()
        a.label("printstub")
        a.li(T9, DATA); a.sw(A0, 0x1C, T9); a.sw(A1, 0x20, T9)
        a.lw(T2, 0x38, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x38, T9)
        a.jr(RA); a.nop()
        a.label("syncstub")
        a.li(T9, DATA); a.sw(A0, 0x24, T9); a.sw(A1, 0x28, T9)
        a.lbu(T3, 0x281, T9); a.nop(); a.sw(T3, 0x2C, T9)
        a.lw(T2, 0x3C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x3C, T9)
        a.jr(RA); a.nop()
        a.label("disp8"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("setmode"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["guardstub"]); a.sw(T1, 0x264, S0)
        a.li(T1, a.labels["syncstub"]); a.sw(T1, 0x26C, S0)
        a.li(T1, a.labels["printstub"]); a.sw(T1, 0x290, S0)
        a.li(T1, DATA + 0x2A0); a.sw(T1, 0x240, S0)
        a.li(T1, a.labels["workerstub"]); a.sw(T1, 0x2A0 + 8, S0)
        a.li(T1, a.labels["worker52"]); a.sw(T1, 0x2A0 + 52, S0)
        a.li(T1, 0x11223344); a.sw(T1, 0x2A0 + 28, S0)
        a.li(A0, DATA + 0x80); a.li(A1, 0xCAFE)
        a.jal("disp8"); a.nop(); a.sw(V0, 0x100, S0)
        for i, src in enumerate((0x00, 0x04, 0x08, 0x0C, 0x10, 0x14)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x104 + 4 * i, S0)
        a.li(T1, 3); a.sb(T1, 0x281, S0); a.sb(ZERO, 0x282, S0)
        a.addiu(A0, ZERO, 3)
        a.jal("setmode"); a.nop(); a.sw(V0, 0x11C, S0)
        a.lw(T1, 0x34, S0); a.nop(); a.sw(T1, 0x120, S0)
        a.lw(T1, 0x3C, S0); a.nop(); a.sw(T1, 0x124, S0)
        a.li(T1, 2); a.sb(T1, 0x282, S0)
        a.addiu(A0, ZERO, 5)
        a.jal("setmode"); a.nop(); a.sw(V0, 0x128, S0)
        for i, src in enumerate((0x18, 0x1C, 0x20, 0x24, 0x28, 0x2C, 0x34, 0x38, 0x3C)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x12C + 4 * i, S0)
        a.lbu(T1, 0x281, S0); a.nop(); a.sw(T1, 0x150, S0)
        a.li(A0, 0x105)
        a.jal("setmode"); a.nop(); a.sw(V0, 0x154, S0)
        a.lw(T1, 0x3C, S0); a.nop(); a.sw(T1, 0x158, S0)
        a.lbu(T1, 0x281, S0); a.nop(); a.sw(T1, 0x15C, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpudisp8mode",
            overrides={"disp8": "harness_gpu_dispatch8",
                       "setmode": "harness_gpu_set_mode_byte"},
            roots=["guardstub", "workerstub", "worker52", "printstub", "syncstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        rect = DATA + 0x80
        self.assertEqual(uword(0x100), 9)
        self.assertEqual(tuple(uword(0x104 + 4 * i) for i in range(6)),
                         (DATA + 0x2E0, rect, 0x11223344, rect, 8, 0xCAFE))
        self.assertEqual((uword(0x11C), uword(0x120), uword(0x124)), (3, 0, 0))
        self.assertEqual(uword(0x128), 3)
        self.assertEqual(tuple(uword(0x12C + 4 * i) for i in range(9)),
                         (1, DATA + 0x2E4, 5, 2, 0, 5, 1, 1, 1))
        self.assertEqual((uword(0x150), uword(0x154), uword(0x158), uword(0x15C)),
                         (5, 5, 2, 5))

    def test_native_libgpu_fillflag_pair_copy(self):
        """The flagged fill packs the colour with the top bit set; the
        pair dispatch runs the +60 worker with 0 and then the +20
        worker with (a0+4, the byte at a0+3), answering as the second
        does; the state copy runs its entry with (a0, the source, 92)
        and answers a0 whatever the copy answered."""
        a = Asm(BASE)
        a.label("guardstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9); a.jr(RA); a.nop()
        a.label("workerstub")
        a.li(T9, DATA); a.sw(A0, 0x08, T9); a.sw(A1, 0x0C, T9)
        a.sw(A2, 0x10, T9); a.sw(A3, 0x14, T9)
        a.addiu(V0, ZERO, 6); a.jr(RA); a.nop()
        a.label("w60")
        a.li(T9, DATA); a.sw(A0, 0x18, T9); a.addiu(V0, ZERO, 3); a.jr(RA); a.nop()
        a.label("w20")
        a.li(T9, DATA); a.sw(A0, 0x1C, T9); a.sw(A1, 0x20, T9)
        a.addiu(V0, ZERO, 4); a.jr(RA); a.nop()
        a.label("copystub")
        a.li(T9, DATA); a.sw(A0, 0x24, T9); a.sw(A1, 0x28, T9); a.sw(A2, 0x2C, T9)
        a.addiu(V0, ZERO, 77); a.jr(RA); a.nop()
        a.label("fillf"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("pair"); a.jr(RA); a.nop()
        a.label("copy"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["guardstub"]); a.sw(T1, 0x264, S0)
        a.li(T1, a.labels["copystub"]); a.sw(T1, 0x270, S0)
        a.li(T1, DATA + 0x2A0); a.sw(T1, 0x240, S0)
        a.li(T1, a.labels["workerstub"]); a.sw(T1, 0x2A0 + 8, S0)
        a.li(T1, a.labels["w60"]); a.sw(T1, 0x2A0 + 60, S0)
        a.li(T1, a.labels["w20"]); a.sw(T1, 0x2A0 + 20, S0)
        a.li(T1, 0x11223344); a.sw(T1, 0x2A0 + 12, S0)
        a.li(A0, DATA + 0x80); a.li(A1, 0x11); a.li(A2, 0x22); a.li(A3, 0x33)
        a.jal("fillf"); a.nop(); a.sw(V0, 0x100, S0)
        for i, src in enumerate((0x00, 0x04, 0x08, 0x0C, 0x10, 0x14)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x104 + 4 * i, S0)
        a.li(T1, 0x99); a.sb(T1, 0x83, S0)
        a.li(A0, DATA + 0x80)
        a.jal("pair"); a.nop(); a.sw(V0, 0x11C, S0)
        for i, src in enumerate((0x18, 0x1C, 0x20)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x120 + 4 * i, S0)
        a.li(A0, DATA + 0x88)
        a.jal("copy"); a.nop(); a.sw(V0, 0x12C, S0)
        for i, src in enumerate((0x24, 0x28, 0x2C)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x130 + 4 * i, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpufillflag",
            overrides={"fillf": "harness_gpu_fill_flagged",
                       "pair": "harness_gpu_dispatch_pair",
                       "copy": "harness_gpu_copy_state"},
            roots=["guardstub", "workerstub", "w60", "w20", "copystub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        rect = DATA + 0x80
        self.assertEqual(uword(0x100), 6)
        self.assertEqual(tuple(uword(0x104 + 4 * i) for i in range(6)),
                         (DATA + 0x2E0, rect, 0x11223344, rect, 8, 0x80332211))
        self.assertEqual(uword(0x11C), 4)
        self.assertEqual((uword(0x120), uword(0x124), uword(0x128)),
                         (0, rect + 4, 0x99))
        self.assertEqual(uword(0x12C), rect + 8)
        self.assertEqual((uword(0x130), uword(0x134), uword(0x138)),
                         (rect + 8, DATA + 0x2E8, 92))

    def test_native_libgpu_print8_link_store(self):
        """The print-then-+8 dispatch prints at level 2 and runs the +8
        worker with (the +24 word, a0, 0, 0). The link dispatch prints
        with both arguments, runs the +44 worker, tags the link word
        with the next address under a count of 4, and points a0's word
        at the link word, answering a0. The state store runs the set-up
        entry on (a0+28, a0), sets the low 24 bits at a0+28, runs the
        +8 worker with (the +24 word, a0+28, 64, 0), and copies the 92
        bytes to the state slot 14 past the debug base."""
        a = Asm(BASE)
        a.label("printstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9); a.sw(A2, 0x08, T9)
        a.jr(RA); a.nop()
        a.label("workerstub")
        a.li(T9, DATA); a.sw(A0, 0x0C, T9); a.sw(A1, 0x10, T9)
        a.sw(A2, 0x14, T9); a.sw(A3, 0x18, T9)
        a.addiu(V0, ZERO, 6); a.jr(RA); a.nop()
        a.label("w44")
        a.li(T9, DATA); a.sw(A0, 0x1C, T9); a.sw(A1, 0x20, T9)
        a.addiu(V0, ZERO, 3); a.jr(RA); a.nop()
        a.label("setupstub")
        a.li(T9, DATA); a.sw(A0, 0x24, T9); a.sw(A1, 0x28, T9)
        a.li(T2, 0x12000000); a.sw(T2, 0, A0)
        a.addiu(V0, ZERO, 2); a.jr(RA); a.nop()
        a.label("copystub")
        a.li(T9, DATA); a.sw(A0, 0x2C, T9); a.sw(A1, 0x30, T9); a.sw(A2, 0x34, T9)
        a.addiu(V0, ZERO, 77); a.jr(RA); a.nop()
        a.label("pd8"); a.jr(RA); a.nop()                    # native (tests/harness.c)
        a.label("linkd"); a.jr(RA); a.nop()
        a.label("store"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["printstub"]); a.sw(T1, 0x290, S0)
        a.li(T1, a.labels["copystub"]); a.sw(T1, 0x270, S0)
        a.li(T1, a.labels["setupstub"]); a.sw(T1, 0x274, S0)
        a.li(T1, DATA + 0x2A0); a.sw(T1, 0x240, S0)
        a.li(T1, a.labels["workerstub"]); a.sw(T1, 0x2A0 + 8, S0)
        a.li(T1, a.labels["w44"]); a.sw(T1, 0x2A0 + 44, S0)
        a.li(T1, 0x44556677); a.sw(T1, 0x2A0 + 24, S0)
        a.li(T1, 2); a.sb(T1, 0x282, S0)
        a.li(A0, DATA + 0x80)
        a.jal("pd8"); a.nop(); a.sw(V0, 0x100, S0)
        for i, src in enumerate((0x00, 0x04, 0x0C, 0x10, 0x14, 0x18)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x104 + 4 * i, S0)
        a.li(A0, DATA + 0x88); a.li(A1, 0xBEEF)
        a.jal("linkd"); a.nop(); a.sw(V0, 0x11C, S0)
        for i, src in enumerate((0x00, 0x04, 0x08, 0x1C, 0x20)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x120 + 4 * i, S0)
        a.lw(T1, 0x2F0, S0); a.nop(); a.sw(T1, 0x134, S0)
        a.lw(T1, 0x88, S0); a.nop(); a.sw(T1, 0x138, S0)
        a.li(A0, DATA + 0x90)
        a.jal("store"); a.nop(); a.sw(V0, 0x13C, S0)
        for i, src in enumerate((0x00, 0x04, 0x24, 0x28, 0x0C, 0x10, 0x14, 0x18,
                                 0x2C, 0x30, 0x34)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x140 + 4 * i, S0)
        a.lw(T1, 0x90 + 28, S0); a.nop(); a.sw(T1, 0x16C, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpuprint8link",
            overrides={"pd8": "harness_gpu_print_dispatch8",
                       "linkd": "harness_gpu_link_dispatch",
                       "store": "harness_gpu_store_state"},
            roots=["printstub", "workerstub", "w44", "setupstub", "copystub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        at = DATA + 0x80
        self.assertEqual(uword(0x100), 6)
        self.assertEqual(tuple(uword(0x104 + 4 * i) for i in range(6)),
                         (DATA + 0x2E0, at, 0x44556677, at, 0, 0))
        at2 = DATA + 0x88
        self.assertEqual(uword(0x11C), at2)
        self.assertEqual(tuple(uword(0x120 + 4 * i) for i in range(5)),
                         (DATA + 0x2E4, at2, 0xBEEF, at2, 0xBEEF))
        self.assertEqual((uword(0x134), uword(0x138)), (0x041002F4, 0x001002F0))
        at3 = DATA + 0x90
        self.assertEqual(uword(0x13C), at3)
        self.assertEqual(tuple(uword(0x140 + 4 * i) for i in range(11)),
                         (DATA + 0x2E8, at3, at3 + 28, at3, 0x44556677, at3 + 28,
                          64, 0, DATA + 0x282 + 14, at3, 92))
        self.assertEqual(uword(0x16C), 0x12FFFFFF)

    def test_native_libgpu_store_linked(self):
        """The linked store prints with (a0, a1), sets up (a1+28, a1),
        merges a0's low 24 bits under the top byte already at a1+28,
        runs the +8 worker, and copies a1's 92 bytes to the state,
        answering as the copy does."""
        a = Asm(BASE)
        a.label("printstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9); a.sw(A2, 0x08, T9)
        a.jr(RA); a.nop()
        a.label("setupstub")
        a.li(T9, DATA); a.sw(A0, 0x0C, T9); a.sw(A1, 0x10, T9)
        a.li(T2, 0xAB000000); a.sw(T2, 0, A0); a.jr(RA); a.nop()
        a.label("workerstub")
        a.li(T9, DATA); a.sw(A0, 0x14, T9); a.sw(A1, 0x18, T9)
        a.sw(A2, 0x1C, T9); a.sw(A3, 0x20, T9)
        a.addiu(V0, ZERO, 6); a.jr(RA); a.nop()
        a.label("copystub")
        a.li(T9, DATA); a.sw(A0, 0x24, T9); a.sw(A1, 0x28, T9); a.sw(A2, 0x2C, T9)
        a.addiu(V0, ZERO, 77); a.jr(RA); a.nop()
        a.label("slink"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["printstub"]); a.sw(T1, 0x290, S0)
        a.li(T1, a.labels["setupstub"]); a.sw(T1, 0x274, S0)
        a.li(T1, a.labels["copystub"]); a.sw(T1, 0x270, S0)
        a.li(T1, DATA + 0x2A0); a.sw(T1, 0x240, S0)
        a.li(T1, a.labels["workerstub"]); a.sw(T1, 0x2A0 + 8, S0)
        a.li(T1, 0x44556677); a.sw(T1, 0x2A0 + 24, S0)
        a.li(T1, 2); a.sb(T1, 0x282, S0)
        a.li(A0, 0xFF123456); a.li(A1, DATA + 0x80)
        a.jal("slink"); a.nop(); a.sw(V0, 0x100, S0)
        for i, src in enumerate((0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x18,
                                 0x1C, 0x20, 0x24, 0x28, 0x2C)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x104 + 4 * i, S0)
        a.lw(T1, 0x80 + 28, S0); a.nop(); a.sw(T1, 0x134, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpustorelinked",
            overrides={"slink": "harness_gpu_store_linked"},
            roots=["printstub", "setupstub", "workerstub", "copystub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        at = DATA + 0x80
        self.assertEqual(uword(0x100), 77)
        self.assertEqual(tuple(uword(0x104 + 4 * i) for i in range(12)),
                         (DATA + 0x2EC, 0xFF123456, at, at + 28, at,
                          0x44556677, at + 28, 64, 0, DATA + 0x282 + 14, at, 92))
        self.assertEqual(uword(0x134), 0xAB123456)

    def test_native_libgpu_reset_graph(self):
        """The graphics reset: mode 3 registers, then initialises
        (fill 128 zero, second reset, install with the table's low 24
        bits, the mode byte stored with a 1 and the two table
        halfwords, 0xFF fills at +16 and +108) and answers the mode
        byte; mode 5 initialises without registering; mode 1 only
        prints and runs the +52 worker with 1."""
        a = Asm(BASE)
        a.label("fillstub")
        a.li(T9, DATA); a.lw(T3, 0x78, T9); a.nop()
        a.sw(A0, 0, T3); a.sw(A1, 4, T3); a.sw(A2, 8, T3)
        a.addiu(T3, T3, 12); a.sw(T3, 0x78, T9)
        a.lw(T2, 0x6C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x6C, T9)
        a.jr(RA); a.nop()
        a.label("regstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9); a.sw(A2, 0x08, T9)
        a.lw(T2, 0x70, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x70, T9)
        a.jr(RA); a.nop()
        a.label("reset2stub")
        a.li(T9, DATA)
        a.lw(T2, 0x74, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x74, T9)
        a.jr(RA); a.nop()
        a.label("installstub")
        a.li(T9, DATA); a.sw(A0, 0x0C, T9); a.jr(RA); a.nop()
        a.label("getmodestub")
        a.li(T9, DATA); a.sw(A0, 0x10, T9); a.lw(V0, 0x64, T9); a.jr(RA); a.nop()
        a.label("printstub")
        a.li(T9, DATA); a.sw(A0, 0x14, T9); a.sw(A1, 0x18, T9); a.jr(RA); a.nop()
        a.label("w52")
        a.li(T9, DATA); a.sw(A0, 0x1C, T9); a.addiu(V0, ZERO, 4); a.jr(RA); a.nop()
        a.label("resetg"); a.jr(RA); a.nop()                 # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["fillstub"]); a.sw(T1, 0x268, S0)
        a.li(T1, a.labels["regstub"]); a.sw(T1, 0x278, S0)
        a.li(T1, a.labels["reset2stub"]); a.sw(T1, 0x27C, S0)
        a.li(T1, a.labels["installstub"]); a.sw(T1, 0x250, S0)
        a.li(T1, a.labels["getmodestub"]); a.sw(T1, 0x254, S0)
        a.li(T1, a.labels["printstub"]); a.sw(T1, 0x290, S0)
        a.li(T1, DATA + 0x2A0); a.sw(T1, 0x240, S0)
        a.li(T1, a.labels["w52"]); a.sw(T1, 0x2A0 + 52, S0)
        a.li(T1, DATA + 0x40); a.sw(T1, 0x78, S0)            # fill record pointer
        a.li(T1, 640); a.sh(T1, 0x310 + 8, S0)
        a.li(T1, 480); a.sh(T1, 0x330 + 8, S0)
        a.addiu(T1, ZERO, 2); a.sw(T1, 0x64, S0)             # getmode answer
        a.li(T1, 2); a.sb(T1, 0x282, S0)
        a.addiu(A0, ZERO, 3)
        a.jal("resetg"); a.nop(); a.sw(V0, 0x100, S0)
        for i, src in enumerate((0x00, 0x04, 0x08, 0x0C, 0x10, 0x6C, 0x70, 0x74)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x104 + 4 * i, S0)
        for i, src in enumerate((0x40, 0x44, 0x48, 0x4C, 0x50, 0x54)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x124 + 4 * i, S0)
        a.lw(T1, 0x280, S0); a.nop(); a.sw(T1, 0x13C, S0)
        a.lw(T1, 0x284, S0); a.nop(); a.sw(T1, 0x140, S0)
        a.addiu(A0, ZERO, 1)
        a.jal("resetg"); a.nop(); a.sw(V0, 0x144, S0)
        for i, src in enumerate((0x14, 0x18, 0x1C, 0x6C, 0x70)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x148 + 4 * i, S0)
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x64, S0)
        a.li(T1, DATA + 0x40); a.sw(T1, 0x78, S0)
        a.li(T1, 320); a.sh(T1, 0x310 + 4, S0)
        a.li(T1, 240); a.sh(T1, 0x330 + 4, S0)
        a.addiu(A0, ZERO, 5)
        a.jal("resetg"); a.nop(); a.sw(V0, 0x15C, S0)
        a.lw(T1, 0x70, S0); a.nop(); a.sw(T1, 0x160, S0)
        a.lw(T1, 0x284, S0); a.nop(); a.sw(T1, 0x164, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpuresetgraph",
            overrides={"resetg": "harness_gpu_reset_graph"},
            roots=["fillstub", "regstub", "reset2stub", "installstub",
                   "getmodestub", "printstub", "w52"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        state = DATA + 0x280
        self.assertEqual(uword(0x100), 2)
        self.assertEqual(tuple(uword(0x104 + 4 * i) for i in range(8)),
                         (DATA + 0x304, DATA + 0x248, state,
                          (DATA + 0x2A0) & 0xFFFFFF, 3, 3, 1, 1))
        self.assertEqual(tuple(uword(0x124 + 4 * i) for i in range(6)),
                         (state, 0, 128, state + 16, 0xFFFFFFFF, 92))
        self.assertEqual((uword(0x13C), uword(0x140)), (0x20102, 640 | (480 << 16)))
        self.assertEqual(uword(0x144), 4)
        self.assertEqual(tuple(uword(0x148 + 4 * i) for i in range(5)),
                         (DATA + 0x300, 1, 1, 3, 1))
        self.assertEqual((uword(0x15C), uword(0x160), uword(0x164)),
                         (1, 1, 320 | (240 << 16)))

    def test_native_libgpu_move_dispatch(self):
        """The move dispatch guards the rect, answers -1 for a zero
        width or a zero height without touching the worker, and
        otherwise packs (rect word 0, a2 high | a1 low, rect word 1)
        into the packet and runs the +8 worker with (the +24 word,
        the packet less 8, 20, 0)."""
        a = Asm(BASE)
        a.label("guardstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9); a.jr(RA); a.nop()
        a.label("workerstub")
        a.li(T9, DATA); a.sw(A0, 0x08, T9); a.sw(A1, 0x0C, T9)
        a.sw(A2, 0x10, T9); a.sw(A3, 0x14, T9)
        a.lw(T2, 0x30, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x30, T9)
        a.addiu(V0, ZERO, 6); a.jr(RA); a.nop()
        a.label("move"); a.jr(RA); a.nop()                   # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["guardstub"]); a.sw(T1, 0x264, S0)
        a.li(T1, DATA + 0x2A0); a.sw(T1, 0x240, S0)
        a.li(T1, a.labels["workerstub"]); a.sw(T1, 0x2A0 + 8, S0)
        a.li(T1, 0x44556677); a.sw(T1, 0x2A0 + 24, S0)
        a.li(T1, 0x00020001); a.sw(T1, 0x80, S0)             # rect word 0
        a.li(T1, 0x00040003); a.sw(T1, 0x84, S0)             # w=3, h=4
        a.li(A0, DATA + 0x80); a.li(A1, 0xCAFE); a.li(A2, 0xBEEF)
        a.jal("move"); a.nop(); a.sw(V0, 0x100, S0)
        for i, src in enumerate((0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x30)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x104 + 4 * i, S0)
        for i, src in enumerate((0x2F0, 0x2F4, 0x2F8)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x120 + 4 * i, S0)
        a.sh(ZERO, 0x84, S0)                                 # w = 0
        a.li(A0, DATA + 0x80); a.li(A1, 1); a.li(A2, 2)
        a.jal("move"); a.nop(); a.sw(V0, 0x12C, S0)
        a.li(T1, 3); a.sh(T1, 0x84, S0); a.sh(ZERO, 0x86, S0)  # h = 0
        a.li(A0, DATA + 0x80); a.li(A1, 1); a.li(A2, 2)
        a.jal("move"); a.nop(); a.sw(V0, 0x130, S0)
        a.lw(T1, 0x30, S0); a.nop(); a.sw(T1, 0x134, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpumove",
            overrides={"move": "harness_gpu_move_dispatch"},
            roots=["guardstub", "workerstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        rect = DATA + 0x80
        self.assertEqual(uword(0x100), 6)
        self.assertEqual(tuple(uword(0x104 + 4 * i) for i in range(7)),
                         (DATA + 0x2E0, rect, 0x44556677, DATA + 0x2F0 - 8, 20, 0, 1))
        self.assertEqual(tuple(uword(0x120 + 4 * i) for i in range(3)),
                         (0x00020001, 0xBEEFCAFE, 0x00040003))
        self.assertEqual((uword(0x12C), uword(0x130), uword(0x134)),
                         (0xFFFFFFFF, 0xFFFFFFFF, 1))

    def test_native_libgpu_font_flush(self):
        """The font flush renders 'Ab~c123Z' into three 16-byte packets
        (letters folded to the same cells, the ~c escape recolours the
        third), wraps at the width, stops at the height on the
        newline, clears the stream's word and first text byte, and
        answers stream+16; a negative index with an empty current
        stream answers 0; an out-of-range index falls back to the
        current stream."""
        a = Asm(BASE)
        a.label("setupstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9)
        a.lw(T2, 0x30, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x30, T9)
        a.jr(RA); a.nop()
        a.label("primstub")
        a.li(T9, DATA); a.sw(A0, 0x34, T9); a.sw(A1, 0x38, T9)
        a.lw(T2, 0x3C, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x3C, T9)
        a.jr(RA); a.nop()
        a.label("flushstub")
        a.li(T9, DATA); a.sw(A0, 0x04, T9)
        a.lw(T2, 0x40, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x40, T9)
        a.jr(RA); a.nop()
        a.label("fontf"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["setupstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["primstub"]); a.sw(T1, 0x25C, S0)
        a.li(T1, a.labels["flushstub"]); a.sw(T1, 0x260, S0)
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x244, S0)            # count = 1
        s = 0x380
        a.sb(ZERO, s + 7, S0)
        a.li(T1, 16); a.sh(T1, s + 8, S0)
        a.li(T1, 8); a.sh(T1, s + 10, S0)
        a.li(T1, 24); a.sh(T1, s + 12, S0)
        a.li(T1, 16); a.sh(T1, s + 14, S0)
        a.li(T1, 100); a.sw(T1, s + 28, S0)
        a.li(T1, DATA + 0x480); a.sw(T1, s + 32, S0)
        a.li(T1, DATA + 0x400); a.sw(T1, s + 36, S0)
        a.li(T1, 0x777); a.sw(T1, s + 40, S0)
        a.sw(ZERO, s + 44, S0)
        for i, ch in enumerate(b"Ab~c123Z\nQ\x00"):
            a.li(T1, ch); a.sb(T1, 0x400 + i, S0)
        a.addiu(A0, ZERO, 0)
        a.jal("fontf"); a.nop(); a.sw(V0, 0x100, S0)
        for i, src in enumerate((0x00, 0x04, 0x30, 0x3C, 0x40)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x104 + 4 * i, S0)
        for pi in range(3):
            for j, off in enumerate((4, 8, 12)):
                a.lw(T1, 0x480 + 16 * pi + off, S0); a.nop()
                a.sw(T1, 0x118 + 12 * pi + 4 * j, S0)
        a.lw(T1, s + 40, S0); a.nop(); a.sw(T1, 0x13C, S0)
        a.lbu(T1, 0x400, S0); a.nop(); a.sw(T1, 0x140, S0)
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x248, S0)            # current = 1 (empty)
        a.li(A0, -1)
        a.jal("fontf"); a.nop(); a.sw(V0, 0x144, S0)
        a.lw(T1, 0x30, S0); a.nop(); a.sw(T1, 0x148, S0)
        a.sw(ZERO, 0x248, S0)                                # current = 0
        a.li(T1, 0x51); a.sb(T1, 0x400, S0)                  # 'Q'
        a.sb(ZERO, 0x401, S0)
        a.li(T1, DATA + 0x480); a.sw(T1, s + 32, S0)
        a.addiu(A0, ZERO, 5)
        a.jal("fontf"); a.nop(); a.sw(V0, 0x14C, S0)
        a.lw(T1, 0x3C, S0); a.nop(); a.sw(T1, 0x150, S0)
        a.lw(T1, 0x480 + 12, S0); a.nop(); a.sw(T1, 0x154, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpufontflush",
            overrides={"fontf": "harness_gpu_font_flush"},
            roots=["setupstub", "primstub", "flushstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        env = DATA + 0x380 + 16
        self.assertEqual(uword(0x100), env)
        self.assertEqual(tuple(uword(0x104 + 4 * i) for i in range(5)),
                         (env, env, 1, 3, 1))
        self.assertEqual(tuple(uword(0x118 + 4 * i) for i in range(9)),
                         (0x00808080, 0x00080010, 0x1008,
                          0x00808080, 0x00080018, 0x1010,
                          0x00302010, 0x00080020, 0x1850))
        self.assertEqual((uword(0x13C), uword(0x140)), (0, 0))
        self.assertEqual((uword(0x144), uword(0x148)), (0, 1))
        self.assertEqual((uword(0x14C), uword(0x150), uword(0x154)), (env, 4, 0x1808))

    def test_native_libgpu_font_print(self):
        """The formatted print appends to the stream: %5d of -42
        space-pads to '  -42', %04x zero-pads, %c and %s and %% work,
        the answer is the used count with a terminating zero; a
        second call appends; a full stream answers -1; with a0 itself
        a format pointer the current stream is used and the arguments
        start at a1."""
        a = Asm(BASE)
        a.label("lenstub")
        a.addiu(V0, ZERO, 0)
        a.label("lenloop"); a.lbu(T0, 0, A0); a.nop()
        a.beq(T0, ZERO, "lendone"); a.nop()
        a.addiu(A0, A0, 1); a.addiu(V0, V0, 1); a.b("lenloop"); a.nop()
        a.label("lendone"); a.jr(RA); a.nop()
        a.label("fontp"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -64); a.sw(RA, 60, SP)
        a.li(S0, DATA)
        for i in range(33):
            a.li(T1, 0x8008A1A0); a.sw(T1, 0x600 + 4 * i, S0)
        a.li(T1, 0x8008A0E8); a.sw(T1, 0x600, S0); a.sw(T1, 0x600 + 4 * 32, S0)
        a.li(T1, 0x8008A160); a.sw(T1, 0x600 + 4 * 11, S0)
        a.li(T1, 0x8008A068); a.sw(T1, 0x600 + 4 * 12, S0)
        a.li(T1, 0x8008A180); a.sw(T1, 0x600 + 4 * 27, S0)
        a.li(T1, DATA + 0x690); a.sw(T1, 0x24C, S0)
        a.li(T1, a.labels["lenstub"]); a.sw(T1, 0x250, S0)
        for i, ch in enumerate(b"0123456789abcdef"):
            a.li(T1, ch); a.sb(T1, 0x690 + i, S0)
        for i, ch in enumerate(b"v=%5d|%04x|%c|%s|%%\x00"):
            a.li(T1, ch); a.sb(T1, 0x6C0 + i, S0)
        for i, ch in enumerate(b"hi\x00"):
            a.li(T1, ch); a.sb(T1, 0x6E0 + i, S0)
        for i, ch in enumerate(b"n=%d\x00"):
            a.li(T1, ch); a.sb(T1, 0x6F0 + i, S0)
        a.addiu(T1, ZERO, 1); a.sw(T1, 0x244, S0)
        s = 0x380
        a.li(T1, 60); a.sw(T1, s + 28, S0)
        a.li(T1, DATA + 0x400); a.sw(T1, s + 36, S0)
        a.sw(ZERO, s + 40, S0)
        a.addiu(A0, ZERO, 0); a.li(A1, DATA + 0x6C0)
        a.li(A2, -42); a.li(A3, 0xAB)
        a.li(T1, 0x4B); a.sw(T1, 16, SP)
        a.li(T1, DATA + 0x6E0); a.sw(T1, 20, SP)
        a.jal("fontp"); a.nop(); a.sw(V0, 0x100, S0)
        a.li(T2, DATA + 0x108); a.li(T3, DATA + 0x400); a.addiu(T0, ZERO, 22)
        a.label("cpy1"); a.lbu(T1, 0, T3); a.addiu(T3, T3, 1)
        a.sb(T1, 0, T2); a.addiu(T2, T2, 1)
        a.addiu(T0, T0, -1); a.bne(T0, ZERO, "cpy1"); a.nop()
        for i, ch in enumerate(b"%d\x00"):
            a.li(T1, ch); a.sb(T1, 0x6C0 + i, S0)
        a.addiu(A0, ZERO, 0); a.li(A1, DATA + 0x6C0); a.addiu(A2, ZERO, 7)
        a.jal("fontp"); a.nop(); a.sw(V0, 0x104, S0)
        a.li(T1, 20); a.sw(T1, s + 28, S0)
        a.li(T1, 0x78); a.sb(T1, 0x6C0, S0); a.sb(ZERO, 0x6C1, S0)
        a.addiu(A0, ZERO, 0); a.li(A1, DATA + 0x6C0)
        a.jal("fontp"); a.nop(); a.sw(V0, 0x120, S0)
        a.li(T1, 60); a.sw(T1, s + 28, S0); a.sw(ZERO, s + 40, S0)
        a.sw(ZERO, 0x248, S0)
        a.li(A0, DATA + 0x6F0); a.addiu(A1, ZERO, 123)
        a.jal("fontp"); a.nop(); a.sw(V0, 0x124, S0)
        a.li(T2, DATA + 0x128); a.li(T3, DATA + 0x400); a.addiu(T0, ZERO, 7)
        a.label("cpy2"); a.lbu(T1, 0, T3); a.addiu(T3, T3, 1)
        a.sb(T1, 0, T2); a.addiu(T2, T2, 1)
        a.addiu(T0, T0, -1); a.bne(T0, ZERO, "cpy2"); a.nop()
        a.lw(RA, 60, SP); a.jr(RA); a.addiu(SP, SP, 64)
        stop, _, ram = self.run_program(
            a, "main", "gpufontprint",
            overrides={"fontp": "harness_gpu_font_print"},
            roots=["lenstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(uword(0x100), 19, bytes(ram[0x108:0x130]))
        self.assertEqual(bytes(ram[0x108:0x108 + 20]), b"v=  -42|00ab|K|hi|%\x00")
        self.assertEqual(uword(0x104), 20)
        self.assertEqual(uword(0x120), 0xFFFFFFFF)
        self.assertEqual(uword(0x124), 5)
        self.assertEqual(bytes(ram[0x128:0x128 + 6]), b"n=123\x00")

    def test_native_libgpu_set_draw_env(self):
        """The draw-environment setter always sends the 0x05 clip
        command; on a fresh cache it also sends the mode word and the
        clamped 0x06/0x07 window and caches the 20 bytes; with
        everything cached and the mode byte not 8 only the 0x05 goes
        out; with the getter answering 8 the mode is resent (the byte
        differs) and the window recomputed under the PAL clamps, and
        with the byte cached at 8 the window alone is resent."""
        a = Asm(BASE)
        a.label("workerstub")
        a.li(T9, DATA); a.lw(T3, 0x50, T9); a.nop()
        a.sw(A0, 0, T3); a.addiu(T3, T3, 4); a.sw(T3, 0x50, T9)
        a.jr(RA); a.nop()
        a.label("getterstub")
        a.li(T9, DATA); a.lw(V0, 0x54, T9); a.jr(RA); a.nop()
        a.label("copystub")
        a.li(T9, DATA); a.sw(A0, 0x58, T9); a.sw(A1, 0x5C, T9); a.sw(A2, 0x60, T9)
        a.addiu(T0, ZERO, 0)
        a.label("cpyloop"); a.lbu(T1, 0, A1); a.addiu(A1, A1, 1)
        a.sb(T1, 0, A0); a.addiu(A0, A0, 1)
        a.addiu(T0, T0, 1); a.bne(T0, A2, "cpyloop"); a.nop()
        a.jr(RA); a.nop()
        a.label("printstub"); a.jr(RA); a.nop()
        a.label("drawenv"); a.jr(RA); a.nop()                # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, DATA); a.sw(T1, 0x50, S0)
        a.li(T1, a.labels["getterstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["copystub"]); a.sw(T1, 0x25C, S0)
        a.li(T1, a.labels["printstub"]); a.sw(T1, 0x290, S0)
        a.li(T1, DATA + 0x2A0); a.sw(T1, 0x240, S0)
        a.li(T1, a.labels["workerstub"]); a.sw(T1, 0x2A0 + 16, S0)
        a.sb(ZERO, 0x282, S0)
        a.li(T1, 8); a.sb(T1, 0x37D, S0)                     # centring byte, class 1
        a.li(T1, 600); a.sh(T1, 0x358, S0)
        a.li(T1, 3200); a.sh(T1, 0x35A, S0)
        a.li(T1, 600); a.sh(T1, 0x3F8, S0)                     # mode-8/class-1 pair
        a.li(T1, 3200); a.sh(T1, 0x3FA, S0)
        e = 0x400
        for off, v in ((0, 10), (2, 20), (4, 320), (6, 240), (8, 0), (10, 0),
                       (12, 320), (14, 240)):
            a.li(T1, v); a.sh(T1, e + off, S0)
        a.sw(ZERO, 0x54, S0)                                 # getter answers 0
        a.li(A0, DATA + e)
        a.jal("drawenv"); a.nop(); a.sw(V0, 0x100, S0)
        a.lw(T1, 0x50, S0); a.nop(); a.sw(T1, 0x104, S0)
        a.li(T1, DATA + e)
        a.addiu(A0, T1, 0)
        a.jal("drawenv"); a.nop()
        a.lw(T1, 0x50, S0); a.nop(); a.sw(T1, 0x108, S0)
        a.li(T1, 8); a.sw(T1, 0x54, S0); a.sb(T1, e + 18, S0)
        a.li(A0, DATA + e)
        a.jal("drawenv"); a.nop()
        a.lw(T1, 0x50, S0); a.nop(); a.sw(T1, 0x10C, S0)
        a.li(A0, DATA + e)
        a.jal("drawenv"); a.nop()
        a.lw(T1, 0x50, S0); a.nop(); a.sw(T1, 0x110, S0)
        for i in range(12):
            a.lw(T1, 4 * i, S0); a.nop(); a.sw(T1, 0x114 + 4 * i, S0)
        for i, src in enumerate((0x58, 0x5C, 0x60)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x144 + 4 * i, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpudrawenv",
            overrides={"drawenv": "harness_gpu_set_draw_env"},
            roots=["workerstub", "getterstub", "copystub", "printstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        env = DATA + 0x400
        self.assertEqual(uword(0x100), env)
        self.assertEqual(tuple((uword(0x104 + 4 * i) - DATA) // 4 for i in range(4)),
                         (4, 5, 9, 12))
        self.assertEqual(tuple(uword(0x114 + 4 * i) for i in range(12)),
                         (0x0500500A, 0x08000001, 0x06CDA258, 0x07040010,
                          0x0500500A,
                          0x0500500A, 0x08000001, 0x06CBC258, 0x07040C13,
                          0x0500500A, 0x06CBC258, 0x07040C13))
        self.assertEqual(tuple(uword(0x144 + 4 * i) for i in range(3)),
                         (DATA + 0x282 + 106, env, 20))

    def test_native_libgpu_font_load(self):
        """The font load runs the CLUT load on (the info block, a0,
        a1+128) and keeps its answer at the identifier word's high
        half, runs the texture load on (the block +512, 0, 0, a0)
        with stack arguments (a1, 128, 32) and keeps that answer at
        the low half, zeroes the stream count, and clears 384 stream
        bytes, answering as the clear does."""
        a = Asm(BASE)
        a.label("clutstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9); a.sw(A2, 0x08, T9)
        a.li(V0, 0x11112222); a.jr(RA); a.nop()
        a.label("texstub")
        a.li(T9, DATA); a.sw(A0, 0x0C, T9); a.sw(A1, 0x10, T9)
        a.sw(A2, 0x14, T9); a.sw(A3, 0x18, T9)
        a.lw(T2, 16, SP); a.nop(); a.sw(T2, 0x1C, T9)
        a.lw(T2, 20, SP); a.nop(); a.sw(T2, 0x20, T9)
        a.lw(T2, 24, SP); a.nop(); a.sw(T2, 0x24, T9)
        a.li(V0, 0x33334444); a.jr(RA); a.nop()
        a.label("clearstub")
        a.li(T9, DATA); a.sw(A0, 0x28, T9); a.sw(A1, 0x2C, T9); a.sw(A2, 0x30, T9)
        a.addiu(V0, ZERO, 55); a.jr(RA); a.nop()
        a.label("fontl"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["clutstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["texstub"]); a.sw(T1, 0x25C, S0)
        a.li(T1, a.labels["clearstub"]); a.sw(T1, 0x260, S0)
        a.li(T1, 9); a.sw(T1, 0x244, S0)
        a.li(A0, DATA + 0x400); a.li(A1, 0x9000)
        a.jal("fontl"); a.nop(); a.sw(V0, 0x100, S0)
        for i in range(13):
            a.lw(T1, 4 * i, S0); a.nop(); a.sw(T1, 0x104 + 4 * i, S0)
        a.lw(T1, 0x2F0, S0); a.nop(); a.sw(T1, 0x138, S0)
        a.lw(T1, 0x244, S0); a.nop(); a.sw(T1, 0x13C, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpufontload",
            overrides={"fontl": "harness_gpu_font_load"},
            roots=["clutstub", "texstub", "clearstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        info = DATA + 0x390
        self.assertEqual(uword(0x100), 55)
        self.assertEqual(tuple(uword(0x104 + 4 * i) for i in range(13)),
                         (info, DATA + 0x400, 0x9000 + 128,
                          info + 512, 0, 0, DATA + 0x400, 0x9000, 128, 32,
                          DATA + 0x380, 0, 384))
        self.assertEqual(uword(0x138), 0x22224444)
        self.assertEqual(uword(0x13C), 0)

    def test_native_libgpu_leaves(self):
        """The small leaves: the tag swap cross-links two packet
        words (top bytes kept, low 24 swapped for the address), the
        terminator sets the low 24, semi-transparency toggles bit 1,
        the header writes count and code bytes, the draw-mode and
        offset words compose, and the port layer reads status, sends
        words with the byte mirror, sends a list after its header,
        sets a transfer up, starts a read, forwards three arguments,
        and arms the deadline at sync(-1)+240."""
        names = ["tswa", "tter", "semi", "hdr7", "dmw", "offw", "stat",
                 "sword", "rbyte", "slist", "setup", "rstart", "fwd3", "arm"]
        a = Asm(BASE)
        a.label("fwdstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9)
        a.sw(A2, 0x08, T9); a.sw(A3, 0x0C, T9)
        a.addiu(V0, ZERO, 9); a.jr(RA); a.nop()
        a.label("syncstub")
        a.li(T9, DATA); a.sw(A0, 0x10, T9)
        a.li(V0, 1000); a.jr(RA); a.nop()
        for n in names:
            a.label(n); a.jr(RA); a.nop()                    # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["fwdstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["syncstub"]); a.sw(T1, 0x25C, S0)
        for i in range(5):
            a.li(T1, DATA + 0x500 + 16 * i); a.sw(T1, 0x294 + 4 * i, S0)
        a.li(T1, 0xAA112233); a.sw(T1, 0x400, S0)
        a.li(T1, 0xBB445566); a.sw(T1, 0x410, S0)
        a.li(A0, DATA + 0x400); a.li(A1, DATA + 0x410)
        a.jal("tswa"); a.nop()
        a.lw(T1, 0x400, S0); a.nop(); a.sw(T1, 0x100, S0)
        a.lw(T1, 0x410, S0); a.nop(); a.sw(T1, 0x104, S0)
        a.li(A0, DATA + 0x410)
        a.jal("tter"); a.nop()
        a.lw(T1, 0x410, S0); a.nop(); a.sw(T1, 0x108, S0)
        a.li(T1, 0x40); a.sb(T1, 0x407, S0)
        a.li(A0, DATA + 0x400); a.addiu(A1, ZERO, 1)
        a.jal("semi"); a.nop()
        a.lbu(T1, 0x407, S0); a.nop(); a.sw(T1, 0x10C, S0)
        a.li(A0, DATA + 0x400); a.addiu(A1, ZERO, 0)
        a.jal("semi"); a.nop()
        a.lbu(T1, 0x407, S0); a.nop(); a.sw(T1, 0x110, S0)
        a.li(A0, DATA + 0x400)
        a.jal("hdr7"); a.nop()
        a.lbu(T1, 0x403, S0); a.nop(); a.sw(T1, 0x114, S0)
        a.lbu(T1, 0x407, S0); a.nop(); a.sw(T1, 0x118, S0)
        a.addiu(A0, ZERO, 1); a.addiu(A1, ZERO, 1); a.li(A2, 0xFFFF)
        a.jal("dmw"); a.nop(); a.sw(V0, 0x11C, S0)
        a.addiu(A0, ZERO, 0); a.addiu(A1, ZERO, 0); a.addiu(A2, ZERO, 0)
        a.jal("dmw"); a.nop(); a.sw(V0, 0x120, S0)
        a.li(A0, 0x1234); a.li(A1, 0x1555)
        a.jal("offw"); a.nop(); a.sw(V0, 0x124, S0)
        a.li(T1, 0x1C400800); a.sw(T1, 0x510, S0)
        a.jal("stat"); a.nop(); a.sw(V0, 0x128, S0)
        a.li(A0, 0xE6000007)
        a.jal("sword"); a.nop()
        a.lw(T1, 0x510, S0); a.nop(); a.sw(T1, 0x12C, S0)
        a.lbu(T1, 0x556, S0); a.nop(); a.sw(T1, 0x130, S0)
        a.li(A0, 0xE6)
        a.jal("rbyte"); a.nop(); a.sw(V0, 0x134, S0)
        a.li(T1, 11); a.sw(T1, 0x600, S0)
        a.li(T1, 22); a.sw(T1, 0x604, S0)
        a.li(T1, 33); a.sw(T1, 0x608, S0)
        a.li(A0, DATA + 0x600); a.addiu(A1, ZERO, 3)
        a.jal("slist"); a.nop(); a.sw(V0, 0x138, S0)
        a.lw(T1, 0x510, S0); a.nop(); a.sw(T1, 0x13C, S0)
        a.lw(T1, 0x500, S0); a.nop(); a.sw(T1, 0x140, S0)
        a.li(T1, 0x999); a.sw(T1, 0x530, S0)
        a.li(A0, 0xABCD)
        a.jal("setup"); a.nop()
        for i, src in enumerate((0x510, 0x520, 0x530, 0x540)):
            a.lw(T1, src, S0); a.nop(); a.sw(T1, 0x144 + 4 * i, S0)
        a.li(T1, 0xFF123456); a.sw(T1, 0x500, S0)
        a.addiu(A0, ZERO, 2)
        a.jal("rstart"); a.nop(); a.sw(V0, 0x154, S0)
        a.lw(T1, 0x510, S0); a.nop(); a.sw(T1, 0x158, S0)
        a.addiu(A0, ZERO, 10); a.addiu(A1, ZERO, 20)
        a.addiu(A2, ZERO, 30); a.addiu(A3, ZERO, 40)
        a.jal("fwd3"); a.nop(); a.sw(V0, 0x15C, S0)
        a.li(T1, 0x777); a.sw(T1, 0x2AC, S0)
        a.jal("arm"); a.nop()
        for i in range(5):
            a.lw(T1, 4 * i, S0); a.nop(); a.sw(T1, 0x160 + 4 * i, S0)
        a.lw(T1, 0x2A8, S0); a.nop(); a.sw(T1, 0x174, S0)
        a.lw(T1, 0x2AC, S0); a.nop(); a.sw(T1, 0x178, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpuleaves",
            overrides=dict(zip(names, [
                "harness_gpu_tag_swap", "harness_gpu_tag_terminate",
                "harness_gpu_prim_semi_trans", "harness_gpu_prim_header7",
                "harness_gpu_draw_mode_word", "harness_gpu_offset_word",
                "harness_gpu_status", "harness_gpu_send_word",
                "harness_gpu_read_byte", "harness_gpu_send_list",
                "harness_gpu_setup_transfer", "harness_gpu_read_start",
                "harness_gpu_forward3", "harness_gpu_arm_deadline"])),
            roots=["fwdstub", "syncstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(tuple(uword(0x100 + 4 * i) for i in range(3)),
                         (0xAA100410, 0xBB112233, 0xBBFFFFFF))
        self.assertEqual(tuple(uword(0x10C + 4 * i) for i in range(4)),
                         (0x42, 0x40, 7, 36))
        self.assertEqual(tuple(uword(0x11C + 4 * i) for i in range(3)),
                         (0xE1000FFF, 0xE1000000, 0xE52AAA34))
        self.assertEqual(tuple(uword(0x128 + 4 * i) for i in range(4)),
                         (0x1C400800, 0xE6000007, 7, 7))
        self.assertEqual(tuple(uword(0x138 + 4 * i) for i in range(3)),
                         (0, 0x04000000, 33))
        self.assertEqual(tuple(uword(0x144 + 4 * i) for i in range(4)),
                         (0x04000002, 0xABCD, 0, 0x01000401))
        self.assertEqual((uword(0x154), uword(0x158), uword(0x15C)),
                         (0x123456, 0x10000002, 9))
        self.assertEqual(tuple(uword(0x160 + 4 * i) for i in range(5)),
                         (10, 20, 0, 30, 0xFFFFFFFF))
        self.assertEqual((uword(0x174), uword(0x178)), (1240, 0))

    def test_native_libgpu_clip_packets(self):
        """The clip words clamp against the limit halfwords; the
        window word composes from the 8-byte struct (0 for none);
        the clip, offset, window and mode packets write their count
        byte and words through the entries; the callback registers
        with (2, the callback); the 20-byte state copy answers the
        destination."""
        a = Asm(BASE)
        a.label("lostub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9)
        a.li(V0, 0x111); a.jr(RA); a.nop()
        a.label("histub")
        a.li(T9, DATA); a.sw(A0, 0x08, T9); a.sw(A1, 0x0C, T9)
        a.li(V0, 0x222); a.jr(RA); a.nop()
        a.label("offstub")
        a.li(T9, DATA); a.sw(A0, 0x10, T9); a.sw(A1, 0x14, T9)
        a.li(V0, 0x333); a.jr(RA); a.nop()
        a.label("winstub")
        a.li(T9, DATA); a.sw(A0, 0x18, T9)
        a.li(V0, 0x444); a.jr(RA); a.nop()
        a.label("modestub")
        a.li(T9, DATA); a.sw(A0, 0x1C, T9); a.sw(A1, 0x20, T9); a.sw(A2, 0x24, T9)
        a.li(V0, 0x555); a.jr(RA); a.nop()
        a.label("winstub2")
        a.li(T9, DATA); a.sw(A0, 0x28, T9)
        a.li(V0, 0x666); a.jr(RA); a.nop()
        a.label("syncstub")
        a.li(T9, DATA); a.sw(A0, 0x2C, T9); a.sw(A1, 0x30, T9)
        a.addiu(V0, ZERO, 3); a.jr(RA); a.nop()
        a.label("copystub")
        a.li(T9, DATA); a.sw(A0, 0x34, T9); a.sw(A1, 0x38, T9); a.sw(A2, 0x3C, T9)
        a.addiu(V0, ZERO, 0); a.jr(RA); a.nop()
        for n in ("e3", "wword", "sclip", "soff", "swin", "smode", "regcb", "cpy20"):
            a.label(n); a.jr(RA); a.nop()                    # native (tests/harness.c)
        a.label("main")
        a.addiu(SP, SP, -48); a.sw(RA, 44, SP)
        a.li(S0, DATA)
        a.li(T1, 1024); a.sh(T1, 0x2B0, S0)
        a.li(T1, 512); a.sh(T1, 0x2B2, S0)
        a.li(A0, 2000); a.li(A1, -5)
        a.jal("e3"); a.nop(); a.sw(V0, 0x100, S0)
        a.li(A0, 100); a.li(A1, 700)
        a.jal("e3"); a.nop(); a.sw(V0, 0x104, S0)
        a.li(T1, 16); a.sb(T1, 0x400, S0)
        a.li(T1, 32); a.sb(T1, 0x402, S0)
        a.li(T1, -16); a.sh(T1, 0x404, S0)
        a.li(T1, -8); a.sh(T1, 0x406, S0)
        a.li(A0, DATA + 0x400)
        a.jal("wword"); a.nop(); a.sw(V0, 0x108, S0)
        a.addiu(A0, ZERO, 0)
        a.jal("wword"); a.nop(); a.sw(V0, 0x10C, S0)
        a.li(T1, a.labels["lostub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["histub"]); a.sw(T1, 0x25C, S0)
        for off, v in ((0, 10), (2, 20), (4, 30), (6, 40)):
            a.li(T1, v); a.sh(T1, 0x410 + off, S0)
        a.li(A0, DATA + 0x420); a.li(A1, DATA + 0x410)
        a.jal("sclip"); a.nop(); a.sw(V0, 0x110, S0)
        a.lw(T1, 0x424, S0); a.nop(); a.sw(T1, 0x114, S0)
        a.lw(T1, 0x428, S0); a.nop(); a.sw(T1, 0x118, S0)
        a.lbu(T1, 0x423, S0); a.nop(); a.sw(T1, 0x11C, S0)
        a.li(T1, a.labels["offstub"]); a.sw(T1, 0x258, S0)
        a.li(T1, -3); a.sh(T1, 0x430, S0)
        a.li(T1, 5); a.sh(T1, 0x432, S0)
        a.li(A0, DATA + 0x440); a.li(A1, DATA + 0x430)
        a.jal("soff"); a.nop(); a.sw(V0, 0x120, S0)
        a.lw(T1, 0x444, S0); a.nop(); a.sw(T1, 0x124, S0)
        a.lw(T1, 0x448, S0); a.nop(); a.sw(T1, 0x128, S0)
        a.li(T1, a.labels["winstub"]); a.sw(T1, 0x258, S0)
        a.li(A0, DATA + 0x450); a.li(A1, DATA + 0x400)
        a.jal("swin"); a.nop()
        a.lw(T1, 0x454, S0); a.nop(); a.sw(T1, 0x12C, S0)
        a.li(T1, a.labels["modestub"]); a.sw(T1, 0x258, S0)
        a.li(T1, a.labels["winstub2"]); a.sw(T1, 0x25C, S0)
        a.li(T1, 0x777); a.sw(T1, 16, SP)
        a.li(A0, DATA + 0x460); a.addiu(A1, ZERO, 1)
        a.addiu(A2, ZERO, 2); a.li(A3, 0x1FFFF)
        a.jal("smode"); a.nop(); a.sw(V0, 0x130, S0)
        a.lw(T1, 0x464, S0); a.nop(); a.sw(T1, 0x134, S0)
        a.lw(T1, 0x468, S0); a.nop(); a.sw(T1, 0x138, S0)
        a.li(T1, a.labels["syncstub"]); a.sw(T1, 0x258, S0)
        a.jal("regcb"); a.nop(); a.sw(V0, 0x13C, S0)
        a.li(T1, a.labels["copystub"]); a.sw(T1, 0x258, S0)
        a.li(A0, DATA + 0x480)
        a.jal("cpy20"); a.nop(); a.sw(V0, 0x140, S0)
        for i in range(16):
            a.lw(T1, 4 * i, S0); a.nop(); a.sw(T1, 0x144 + 4 * i, S0)
        a.lw(RA, 44, SP); a.jr(RA); a.addiu(SP, SP, 48)
        stop, _, ram = self.run_program(
            a, "main", "gpuclippkt",
            overrides={"e3": "harness_gpu_clip_e3",
                       "wword": "harness_gpu_window_word",
                       "sclip": "harness_gpu_set_clip",
                       "soff": "harness_gpu_set_offset",
                       "swin": "harness_gpu_set_window",
                       "smode": "harness_gpu_set_mode_packet",
                       "regcb": "harness_gpu_register_callback",
                       "cpy20": "harness_gpu_copy20"},
            roots=["lostub", "histub", "offstub", "winstub", "modestub",
                   "winstub2", "syncstub", "copystub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual((uword(0x100), uword(0x104)), (0xE30003FF, 0xE307FC64))
        self.assertEqual((uword(0x108), uword(0x10C)), (0xE2020822, 0))
        self.assertEqual(tuple(uword(0x110 + 4 * i) for i in range(4)),
                         (0x222, 0x111, 0x222, 2))
        self.assertEqual(tuple(uword(0x120 + 4 * i) for i in range(3)),
                         (0x333, 0x333, 0))
        self.assertEqual(uword(0x12C), 0x444)
        self.assertEqual(tuple(uword(0x130 + 4 * i) for i in range(3)),
                         (0x666, 0x555, 0x666))
        self.assertEqual(uword(0x13C), 3)
        self.assertEqual(uword(0x140), DATA + 0x480)
        self.assertEqual(tuple(uword(0x144 + 4 * i) for i in range(16)),
                         (10, 20, 39, 59, 0xFFFFFFFD, 5, DATA + 0x400,
                          1, 2, 0xFFFF, 0x777, 2, DATA + 0x666,
                          DATA + 0x480, DATA + 0x2B8, 20))

    def test_native_libgpu_display(self):
        """The byte fill and the display setter: the fill writes the byte
        count times (and nothing at count zero, answering -1 either way);
        switching on runs the +16 worker with 0x03000000 silently at
        level 0; switching off at level 2 prints, fills the twenty
        scratch bytes with 0xFF, and runs the worker with 0x03000001."""
        a = Asm(BASE)
        a.label("printstub")
        a.li(T9, DATA); a.sw(A0, 0x00, T9); a.sw(A1, 0x04, T9)
        a.lw(T2, 0x30, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0x30, T9)
        a.jr(RA); a.nop()
        a.label("workerstub")
        a.li(T9, DATA); a.sw(A0, 0x08, T9); a.addiu(V0, ZERO, 7); a.jr(RA); a.nop()
        a.label("fillb"); a.jr(RA); a.nop()                  # native (tests/harness.c)
        a.label("display"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T1, a.labels["printstub"]); a.sw(T1, 0x290, S0)
        a.li(T1, a.labels["fillb"]); a.sw(T1, 0x268, S0)
        a.li(T1, DATA + 0x2A0); a.sw(T1, 0x240, S0)
        a.li(T1, a.labels["workerstub"]); a.sw(T1, 0x2A0 + 16, S0)   # table +16
        a.li(A0, DATA + 0x80); a.li(A1, 0xAB); a.addiu(A2, ZERO, 5)
        a.jal("fillb"); a.nop(); a.sw(V0, 0x100, S0)
        a.li(A0, DATA + 0x90); a.li(A1, 0xCD); a.addiu(A2, ZERO, 0)
        a.jal("fillb"); a.nop(); a.sw(V0, 0x104, S0)
        a.sb(ZERO, 0x282, S0)
        a.addiu(A0, ZERO, 1)
        a.jal("display"); a.nop()
        a.lw(T1, 0x08, S0); a.nop(); a.sw(T1, 0x108, S0)
        a.lw(T1, 0x30, S0); a.nop(); a.sw(T1, 0x10C, S0)
        a.li(T1, 2); a.sb(T1, 0x282, S0)
        a.addiu(A0, ZERO, 0)
        a.jal("display"); a.nop()
        a.lw(T1, 0x08, S0); a.nop(); a.sw(T1, 0x110, S0)
        a.lw(T1, 0x30, S0); a.nop(); a.sw(T1, 0x114, S0)
        a.lw(T1, 0x00, S0); a.nop(); a.sw(T1, 0x118, S0)
        a.lw(T1, 0x04, S0); a.nop(); a.sw(T1, 0x11C, S0)
        a.li(T2, DATA + 0x120); a.li(T3, DATA + 0x2EC); a.addiu(T0, ZERO, 20)
        a.label("cpy"); a.lbu(T1, 0, T3); a.addiu(T3, T3, 1)
        a.sb(T1, 0, T2); a.addiu(T2, T2, 1)
        a.addiu(T0, T0, -1); a.bne(T0, ZERO, "cpy"); a.nop()
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(
            a, "main", "gpudisplay",
            overrides={"fillb": "harness_gpu_fill_bytes",
                       "display": "harness_gpu_set_display"},
            roots=["printstub", "workerstub"])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(tuple(ram[0x80 + i] for i in range(7)), (0xAB,) * 5 + (0, 0))
        self.assertEqual((uword(0x100), uword(0x104)), (0xFFFFFFFF, 0xFFFFFFFF))
        self.assertEqual((uword(0x108), uword(0x10C)), (0x03000000, 0))
        self.assertEqual((uword(0x110), uword(0x114)), (0x03000001, 1))
        self.assertEqual((uword(0x118), uword(0x11C)), (DATA + 0x2E0, 0))
        self.assertEqual(tuple(ram[0x120 + i] for i in range(20)), (0xFF,) * 20)

    def test_bios_strstr(self):
        """BIOS A(24h) strstr: finds a needle in the middle and at the last
        character, answers the haystack itself for an empty needle, and 0
        when the needle is absent or longer than the haystack tail."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for off, val in ((0x80, 0x6C6C6568), (0x84, 0x6F77206F), (0x88, 0x00646C72),   # "hello world"
                         (0x90, 0x00726F77), (0x98, 0x007A7978),                       # "wor", "xyz"
                         (0xA8, 0x6C6C6568), (0xAC, 0x6F77206F), (0xB0, 0x21646C72),   # "hello world!"
                         (0xB8, 0x00000064)):                                          # "d"
            a.li(T1, val); a.sw(T1, off, S0)
        a.sw(ZERO, 0xA0, S0)                                                           # ""
        for i, needle in enumerate((0x90, 0x98, 0xA0, 0xA8, 0xB8)):
            a.li(A0, DATA + 0x80); a.li(A1, DATA + needle)
            a.jal("strstr"); a.nop(); a.sw(V0, 4 * i, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        bios_stub(a, "strstr", 0xA0, 0x24)
        stop, _, ram = self.run_program(a, "main", "biosstrstr")
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        uword = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(tuple(uword(4 * i) for i in range(5)),
                         (DATA + 0x86, 0, DATA + 0x80, 0, DATA + 0x8A))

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

    def test_dma_dicr_byte_writes(self):
        """DICR's enable byte written and read back a byte at a time, as libraries do around DMA."""
        a = Asm(BASE)
        a.label("main")
        a.lui(T0, 0x1F80)
        a.li(S0, DATA)
        a.li(T1, 1 << 27); a.sw(T1, 0x10F0, T0)                       # DPCR: channel 6 enabled
        a.li(T1, 1 << 23); a.sw(T1, 0x10F4, T0)                       # DICR: master enable only
        a.lbu(T1, 0x10F6, T0); a.nop(); a.ori(T1, T1, 0x40); a.sb(T1, 0x10F6, T0)   # DICR byte 2: add channel 6
        a.lw(T1, 0x10F4, T0); a.nop(); a.sw(T1, 0, S0)
        a.lbu(T1, 0x10F6, T0); a.nop(); a.sw(T1, 4, S0)
        a.li(T1, DATA + 0x100); a.sw(T1, 0x10E0, T0)                  # an ordering-table clear
        a.addiu(T1, ZERO, 3); a.sw(T1, 0x10E4, T0)
        a.li(T1, 0x11000002); a.sw(T1, 0x10E8, T0)
        a.lw(T1, 0x10F4, T0); a.nop(); a.sw(T1, 8, S0)                 # its flag should be up
        a.addiu(T1, ZERO, 0x40); a.sb(T1, 0x10F7, T0)                 # acknowledge it by its byte
        a.lw(T1, 0x10F4, T0); a.nop(); a.sw(T1, 12, S0)
        a.jr(RA); a.nop()
        stop, _, ram = self.run_program(a, "main", "dicrbyte")
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")       # noqa: E731
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        self.assertEqual(word(0), 0x00C00000)                         # the byte landed in byte 2
        self.assertEqual(word(4), 0xC0)                               # and reads back from there
        self.assertNotEqual(word(8) & (1 << 30), 0)                   # channel 6 flag after the transfer
        self.assertEqual(word(12) & (1 << 30), 0)                     # acknowledged
        self.assertEqual(word(12) & 0x00C00000, 0x00C00000)           # enables untouched

    def test_mdec_mono_block_by_register(self):
        """MDEC(3) and MDEC(2) set the tables, MDEC(1) decodes one DC-only mono block at 8 bit."""
        scale = [0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82,
                 0x7D8A, 0x6A6D, 0x471C, 0x18F8, 0xE707, 0xB8E3, 0x9592, 0x8275,
                 0x7641, 0x30FB, 0xCF04, 0x89BE, 0x89BE, 0xCF04, 0x30FB, 0x7641,
                 0x6A6D, 0xE707, 0x8275, 0xB8E3, 0x471C, 0x7D8A, 0x18F8, 0x9592,
                 0x5A82, 0xA57D, 0xA57D, 0x5A82, 0x5A82, 0xA57D, 0xA57D, 0x5A82,
                 0x471C, 0x8275, 0x18F8, 0x6A6D, 0x9592, 0xE707, 0x7D8A, 0xB8E3,
                 0x30FB, 0x89BE, 0x7641, 0xCF04, 0xCF04, 0x7641, 0x89BE, 0x30FB,
                 0x18F8, 0xB8E3, 0x6A6D, 0x8275, 0x7D8A, 0x9592, 0x471C, 0xE707]
        a = Asm(BASE)
        a.label("main")
        a.lui(T0, 0x1F80)
        a.li(S0, DATA)
        a.li(T1, 3 << 29); a.sw(T1, 0x1820, T0)                       # set scale table
        for i in range(0, 64, 2):
            a.li(T1, scale[i] | (scale[i + 1] << 16)); a.sw(T1, 0x1820, T0)
        a.li(T1, 2 << 29); a.sw(T1, 0x1820, T0)                       # set quant table, luminance only
        for _ in range(16):
            a.li(T1, 0x01010101); a.sw(T1, 0x1820, T0)                # every quantizer 1
        a.li(T1, (1 << 29) | (1 << 27) | 1); a.sw(T1, 0x1820, T0)     # decode, 8 bit, one parameter word
        a.li(T1, 0xFE000410); a.sw(T1, 0x1820, T0)                    # Q=1 DC=16, then end of block
        a.lw(T1, 0x1824, T0); a.nop(); a.sw(T1, 0, S0)                # status with data waiting
        for i in range(16):
            a.lw(T1, 0x1820, T0); a.nop(); a.sw(T1, 64 + 4 * i, S0)
        a.lw(T1, 0x1824, T0); a.nop(); a.sw(T1, 4, S0)                # status drained
        a.jr(RA); a.nop()
        stop, _, ram = self.run_program(a, "main", "mdecmono")
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")       # noqa: E731
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        self.assertEqual(ram[64:128], bytes([0x82]) * 64)             # DC 16 through the IDCT, unsigned
        self.assertEqual(word(0) & (1 << 31), 0)                      # data out waiting
        self.assertEqual(word(0) & (1 << 29), 0)                      # not busy
        self.assertEqual(word(0) & 0xFFFF, 0xFFFF)                    # no parameters remain
        self.assertNotEqual(word(4) & (1 << 31), 0)                   # empty after the reads

    def test_mdec_colored_block_by_dma(self):
        """One DC-only colored macroblock in by DMA0 and out by DMA1, at 15 bit with bit15 set."""
        scale = [0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82,
                 0x7D8A, 0x6A6D, 0x471C, 0x18F8, 0xE707, 0xB8E3, 0x9592, 0x8275,
                 0x7641, 0x30FB, 0xCF04, 0x89BE, 0x89BE, 0xCF04, 0x30FB, 0x7641,
                 0x6A6D, 0xE707, 0x8275, 0xB8E3, 0x471C, 0x7D8A, 0x18F8, 0x9592,
                 0x5A82, 0xA57D, 0xA57D, 0x5A82, 0x5A82, 0xA57D, 0xA57D, 0x5A82,
                 0x471C, 0x8275, 0x18F8, 0x6A6D, 0x9592, 0xE707, 0x7D8A, 0xB8E3,
                 0x30FB, 0x89BE, 0x7641, 0xCF04, 0xCF04, 0x7641, 0x89BE, 0x30FB,
                 0x18F8, 0xB8E3, 0x6A6D, 0x8275, 0x7D8A, 0x9592, 0x471C, 0xE707]

        def tdiv(a, b):
            return abs(a) // b if a >= 0 else -(abs(a) // b)

        def idct_dc(v):                                               # the book's two passes, DC only
            p1 = tdiv(v * (0x5A82 >> 3) + 0xFFF, 0x2000)
            return tdiv(p1 * (0x5A82 >> 3) + 0xFFF, 0x2000)

        def sat8(v):
            return max(-128, min(127, v))

        y, cr, cb = idct_dc(80), idct_dc(40), idct_dc(-24)
        r = (sat8(y + ((359 * cr) >> 8)) & 0xFF) ^ 0x80
        g = (sat8(y - ((88 * cb) >> 8) - ((183 * cr) >> 8)) & 0xFF) ^ 0x80
        b = (sat8(y + ((454 * cb) >> 8)) & 0xFF) ^ 0x80
        pixel = 0x8000 | ((b >> 3) << 10) | ((g >> 3) << 5) | (r >> 3)

        a = Asm(BASE)
        a.label("main")
        a.lui(T0, 0x1F80)
        a.li(S0, DATA)
        a.li(T1, 3 << 29); a.sw(T1, 0x1820, T0)
        for i in range(0, 64, 2):
            a.li(T1, scale[i] | (scale[i + 1] << 16)); a.sw(T1, 0x1820, T0)
        a.li(T1, (2 << 29) | 1); a.sw(T1, 0x1820, T0)                 # both quant tables
        for _ in range(32):
            a.li(T1, 0x01010101); a.sw(T1, 0x1820, T0)
        for i, w in enumerate([0xFE000428, 0xFE0007E8, 0xFE000450, 0xFE000450, 0xFE000450, 0xFE000450]):
            a.li(T1, w); a.sw(T1, 0x400 + 4 * i, S0)                  # Cr, Cb, Y1..Y4: DCT then FE00h
        a.li(T1, (1 << 30) | (1 << 29)); a.sw(T1, 0x1824, T0)         # MDEC1: both DMA requests on
        a.li(T1, (1 << 29) | (3 << 27) | (1 << 25) | 6); a.sw(T1, 0x1820, T0)   # decode, 15 bit, bit15
        a.li(T1, -1); a.sw(T1, 0x10F0, T0)                            # DPCR: everything enabled
        a.li(T1, DATA + 0x400); a.sw(T1, 0x1080, T0)                  # DMA0 from the RLE words
        a.addiu(T1, ZERO, 6); a.sw(T1, 0x1084, T0)
        a.li(T1, 0x11000001); a.sw(T1, 0x1088, T0)
        a.li(T1, DATA); a.sw(T1, 0x1090, T0)                          # DMA1 to the window
        a.addiu(T1, ZERO, 128); a.sw(T1, 0x1094, T0)
        a.li(T1, 0x11000000); a.sw(T1, 0x1098, T0)
        a.jr(RA); a.nop()
        stop, _, ram = self.run_program(a, "main", "mdeccolor")
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        self.assertEqual(ram, pixel.to_bytes(2, "little") * 256)

    # SPU register offsets from 0x1F800000, and the ADPCM sample every block below decodes to.
    SPU_V0_VOL_L, SPU_V0_PITCH, SPU_V0_START, SPU_V0_ADSR, SPU_V0_ENVX = 0x1C00, 0x1C04, 0x1C06, 0x1C08, 0x1C0C
    SPU_MAIN_L, SPU_MAIN_R, SPU_KON, SPU_ENDX, SPU_IRQ_ADDR = 0x1D80, 0x1D82, 0x1D88, 0x1D9C, 0x1DA4
    SPU_TRANSFER, SPU_CNT, SPU_MAIN_CUR_L, SPU_V0_VOL_CUR_L = 0x1DA6, 0x1DAA, 0x1DB8, 0x1E00

    ROOM_REVERB = [0x007D, 0x005B, 0x6D80, 0x54B8, 0xBED0, 0x0000, 0x0000, 0xBA80,
                   0x5800, 0x5300, 0x04D6, 0x0333, 0x03F0, 0x0227, 0x0374, 0x01EF,
                   0x0334, 0x01B5, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
                   0x0000, 0x0000, 0x01B4, 0x0136, 0x00B8, 0x005C, 0x8000, 0x8000]   # psx-spx's Room preset

    def spu_program(self, flags: int, reverb_eon: bool = False) -> Asm:
        """Two flat ADPCM blocks (every sample 0x7000) up by DMA4, voice 0 keyed on, then a long spin.
        Block 2 carries the loop flags given, so it either loops (3) or ends muted (1). With
        reverb_eon, psx-spx's Room reverb is set up and voice 0 sends to it."""
        a = Asm(BASE)
        a.label("main")
        a.lui(T0, 0x1F80)
        a.li(S0, DATA)
        for i, w in enumerate([0x77770000, 0x77777777, 0x77777777, 0x77777777,
                               0x77770000 | (flags << 8), 0x77777777, 0x77777777, 0x77777777]):
            a.li(T1, w); a.sw(T1, 0x100 + 4 * i, S0)                  # byte 0: shift/filter 0; byte 1: flags
        a.addiu(T1, ZERO, 0x200); a.sh(T1, self.SPU_TRANSFER, T0)     # sound RAM byte 0x1000
        a.li(T1, -1); a.sw(T1, 0x10F0, T0)                            # DPCR: everything enabled
        a.li(T1, DATA + 0x100); a.sw(T1, 0x10C0, T0)                  # DMA4 from the blocks
        a.addiu(T1, ZERO, 8); a.sw(T1, 0x10C4, T0)
        a.li(T1, 0x11000001); a.sw(T1, 0x10C8, T0)
        a.li(T1, 0x3FFF); a.sh(T1, self.SPU_MAIN_L, T0); a.sh(T1, self.SPU_MAIN_R, T0)
        a.sh(T1, self.SPU_V0_VOL_L, T0); a.sh(T1, self.SPU_V0_VOL_L + 2, T0)
        a.li(T1, 0x1000); a.sh(T1, self.SPU_V0_PITCH, T0)             # pitch 1.0
        a.addiu(T1, ZERO, 0x200); a.sh(T1, self.SPU_V0_START, T0)
        a.addiu(T1, ZERO, 0x200); a.sh(T1, self.SPU_IRQ_ADDR, T0)     # IRQ when the start block is read
        a.addiu(T1, ZERO, 0x0047); a.sh(T1, self.SPU_V0_ADSR, T0)     # fast attack, decay to sustain 0x4000
        a.li(T1, 0x1F00); a.sh(T1, self.SPU_V0_ADSR + 2, T0)          # sustain holds (slowest shift)
        a.li(T1, 0xC040); a.sh(T1, self.SPU_CNT, T0)                  # on, unmuted, IRQ enabled
        if reverb_eon:
            a.li(T1, 0xFB28); a.sh(T1, 0x1DA2, T0)                    # ESA: 0x26C0 bytes at RAM's top
            for i, v in enumerate(self.ROOM_REVERB):
                a.li(T1, v); a.sh(T1, 0x1DC0 + 2 * i, T0)
            a.li(T1, 0x7FFF); a.sh(T1, 0x1D84, T0); a.sh(T1, 0x1D86, T0)   # reverb out volume, full
            a.addiu(T1, ZERO, 1); a.sh(T1, 0x1D98, T0)                # EON0: voice 0 to reverb
            a.li(T1, 0xC0C0); a.sh(T1, self.SPU_CNT, T0)              # reverb master enable too
        a.addiu(T1, ZERO, 1); a.sh(T1, self.SPU_KON, T0)              # key on voice 0
        a.li(T3, 1000000)
        a.label("spin"); a.addiu(T3, T3, -1); a.bne(T3, ZERO, "spin"); a.nop()
        for i, off in enumerate([self.SPU_ENDX, self.SPU_V0_ENVX, self.SPU_V0_VOL_CUR_L, self.SPU_MAIN_CUR_L]):
            a.lhu(T1, off, T0); a.nop(); a.sh(T1, 2 * i, S0)
        a.lhu(T1, 0x1070, T0); a.nop(); a.sh(T1, 8, S0)               # I_STAT
        a.jr(RA); a.nop()
        return a

    def sound_pairs(self, name: str) -> list[tuple[int, int]]:
        raw = (self.tmp / name / "sound.raw").read_bytes()
        return [(int.from_bytes(raw[i:i + 2], "little", signed=True),
                 int.from_bytes(raw[i + 2:i + 4], "little", signed=True)) for i in range(0, len(raw) - 3, 4)]

    def test_spu_voice_key_on_loops_and_sounds(self):
        """A looping voice comes up, holds its envelope, sets ENDX and the SPU IRQ, and reaches the mix."""
        a = self.spu_program(3)                                        # block 2: loop end + repeat
        sound = str(self.tmp / "spuloop" / "sound.raw")
        stop, _, ram = self.run_program(a, "main", "spuloop", env={"HARNESS_SOUND": sound})
        half = lambda o: int.from_bytes(ram[o:o + 2], "little")        # noqa: E731
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        self.assertEqual(half(0) & 1, 1)                               # ENDX: the loop-end block was passed
        self.assertTrue(0x3B00 <= half(2) <= 0x4100)                   # ENVX: decayed to the sustain level
        self.assertEqual(half(4), 0x7FFE)                              # current voice volume (0x3FFF doubled)
        self.assertEqual(half(6), 0x7FFE)                              # current main volume
        self.assertNotEqual(half(8) & (1 << 9), 0)                     # IRQ9 from the IRQ address
        pairs = self.sound_pairs("spuloop")
        self.assertGreater(len(pairs), 1500)
        self.assertLess(abs(pairs[0][0]), 0x100)                       # envelope still closed at the start
        for left, right in pairs[100:]:
            self.assertEqual(left, right)                              # one voice, equal volumes
        self.assertTrue(0x2E00 <= pairs[1000][0] <= 0x4200)            # 0x7000 at about half envelope

    def test_spu_voice_end_and_mute(self):
        """An end block without repeat silences the voice: ENDX stays, ENVX goes to zero, output stops."""
        a = self.spu_program(1)                                        # block 2: loop end, no repeat
        sound = str(self.tmp / "spuend" / "sound.raw")
        stop, _, ram = self.run_program(a, "main", "spuend", env={"HARNESS_SOUND": sound})
        half = lambda o: int.from_bytes(ram[o:o + 2], "little")        # noqa: E731
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        self.assertEqual(half(0) & 1, 1)                               # ENDX stays until the next key on
        self.assertEqual(half(2), 0)                                   # ENVX: muted by the end block
        pairs = self.sound_pairs("spuend")
        self.assertGreater(len(pairs), 1500)
        self.assertNotEqual(pairs[20][0], 0)                           # it sounded before the end
        self.assertTrue(all(left == 0 and right == 0 for left, right in pairs[200:]))

    @staticmethod
    def xa_disc(sectors: int = 8) -> bytes:
        """Raw form-2 XA audio sectors: stereo 37.8 kHz 4-bit, every sample decoding to 0x7000."""
        group = bytearray(128)
        group[16:] = bytes([0x77]) * 112              # headers 0 (shift 0, filter 0), nibbles 7
        out = bytearray()
        for n in range(sectors):
            s = bytearray(2352)
            s[1:11] = b"\xff" * 10
            s[12:16] = bytes([0, 2, n, 2])             # header; the model does not check it
            s[16:24] = bytes([1, 0, 0x64, 0x01]) * 2   # file 1, channel 0; realtime+form2+audio; stereo
            for g in range(18):
                s[24 + 128 * g:24 + 128 * (g + 1)] = group
            out += s
        return bytes(out)

    def test_xa_audio_reaches_the_spu(self):
        """Setmode asks for XA to the SPU, ReadN streams the disc, and the mix carries the decoded level."""
        (self.tmp / "xa.bin").write_bytes(self.xa_disc())
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.lui(T0, 0x1F80)
        a.li(S0, DATA)
        a.li(T1, 0x7FFF); a.sh(T1, 0x1DB0, T0); a.sh(T1, 0x1DB2, T0)   # CD volume, full
        a.li(T1, 0xC001); a.sh(T1, 0x1DAA, T0)                         # SPU on, unmuted, CD enabled
        a.sb(ZERO, 0x1800, T0)                                         # Setmode: XA-ADPCM to the SPU
        a.addiu(T1, ZERO, 0x40); a.sb(T1, 0x1802, T0)
        a.addiu(T1, ZERO, 0x0E); a.sb(T1, 0x1801, T0)
        a.jal("cdwait"); a.nop(); a.sw(V0, 0, S0)
        a.sb(ZERO, 0x1800, T0)                                         # Setloc 00:02:00 (LBA 0)
        a.sb(ZERO, 0x1802, T0)
        a.addiu(T1, ZERO, 2); a.sb(T1, 0x1802, T0)
        a.sb(ZERO, 0x1802, T0)
        a.addiu(T1, ZERO, 0x02); a.sb(T1, 0x1801, T0)
        a.jal("cdwait"); a.nop()
        a.sb(ZERO, 0x1800, T0)                                         # ReadN
        a.addiu(T1, ZERO, 0x06); a.sb(T1, 0x1801, T0)
        a.jal("cdwait"); a.nop(); a.sw(V0, 4, S0)
        a.li(T3, 1000000)
        a.label("spin"); a.addiu(T3, T3, -1); a.bne(T3, ZERO, "spin"); a.nop()
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("cdwait")                                              # one INT, answered: stat in v0
        a.lui(T0, 0x1F80)
        a.addiu(T1, ZERO, 1); a.sb(T1, 0x1800, T0)
        a.label("cdwait_poll"); a.lbu(T1, 0x1803, T0); a.nop()
        a.andi(T1, T1, 0x1F); a.beq(T1, ZERO, "cdwait_poll"); a.nop()
        a.lbu(V0, 0x1801, T0)
        a.addiu(T1, ZERO, 0x1F); a.sb(T1, 0x1803, T0)                  # acknowledge
        a.jr(RA); a.nop()
        sound = str(self.tmp / "cdxa" / "sound.raw")
        stop, _, ram = self.run_program(a, "main", "cdxa",
                                        env={"HARNESS_SOUND": sound, "HARNESS_DISC": str(self.tmp / "xa.bin")})
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")        # noqa: E731
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        self.assertEqual(word(0), 0x2)                                 # Setmode answered: motor on
        self.assertEqual(word(4) & 0x20, 0x20)                         # ReadN answered: reading
        pairs = self.sound_pairs("cdxa")
        self.assertGreater(len(pairs), 3000)
        for left, right in pairs[1200:]:
            self.assertEqual(left, right)                              # the same level on both sides
            self.assertTrue(28600 <= left <= 28740)                    # 0x7000 through the CD volume

    def test_spu_reverb_tail_outlives_the_voice(self):
        """With psx-spx's Room reverb and voice 0 sent to it, the mix falls silent when the voice ends
        and then sounds again from the reverb buffer alone; without the send it stays silent."""
        def run(eon: bool, name: str):
            a = self.spu_program(1, reverb_eon=eon)                    # end + mute: the voice stops early
            sound = str(self.tmp / name / "sound.raw")
            stop, _, _ = self.run_program(a, "main", name, env={"HARNESS_SOUND": sound})
            self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
            return self.sound_pairs(name)

        def peak(pairs, lo, hi):
            return max((abs(left) for left, _ in pairs[lo:hi]), default=0)

        wet = run(True, "spurev")
        self.assertGreater(len(wet), 3900)
        self.assertNotEqual(wet[20][0], 0)                             # the voice itself, dry
        self.assertEqual(peak(wet, 200, 1000), 0)                      # voice over; Room's taps not reached yet
        self.assertGreater(peak(wet, 2000, 3900), 1000)                # then the buffer alone sounds
        self.assertGreater(peak(wet, len(wet) - 200, len(wet)), 0)     # and is still sounding at the end

        dry = run(False, "spudry")
        self.assertEqual(peak(dry, 200, len(dry)), 0)                  # without reverb, silence after the end

    def card_program(self, saving: bool) -> Asm:
        """The card BIOS surface: init, info, a direct sector read; then either create+write+read back
        a two-block file (saving) or reopen, verify and delete it. Results land in the window."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        for i, w in enumerate([0x30307562, 0x5345543A, 0x56415354, 0x00000045]):   # "bu00:TESTSAVE"
            a.li(T1, w); a.sw(T1, 0x40 + 4 * i, S0)
        for i, w in enumerate([0x30307562, 0x00002A3A]):                          # "bu00:*"
            a.li(T1, w); a.sw(T1, 0x60 + 4 * i, S0)
        a.addiu(A0, ZERO, 1); a.jal("InitCard"); a.nop()
        a.jal("StartCard"); a.nop()
        a.jal("bu_init"); a.nop()
        a.addiu(A0, ZERO, 0); a.jal("card_info"); a.nop(); a.sw(V0, 0, S0)
        a.addiu(A0, ZERO, 0); a.jal("card_wait"); a.nop(); a.sw(V0, 4, S0)
        a.addiu(A0, ZERO, 0); a.addiu(A1, ZERO, 0); a.addiu(A2, S0, 0x100)
        a.jal("read_sector"); a.nop(); a.sw(V0, 8, S0)
        a.addiu(A0, ZERO, 0); a.jal("card_wait"); a.nop(); a.sw(V0, 12, S0)
        a.lhu(T1, 0x100, S0); a.nop(); a.sw(T1, 16, S0)                           # "MC" of sector 0
        if saving:
            a.addiu(T3, ZERO, 0)                                                  # payload: 256 patterned bytes
            a.label("fill"); a.addiu(T1, T3, 0); a.sll(T1, T1, 3); a.subu(T1, T1, T3)
            a.addiu(T1, T1, 3); a.addiu(T2, S0, 0x100); a.addu(T2, T2, T3); a.sb(T1, 0, T2)
            a.addiu(T3, T3, 1); a.addiu(T1, ZERO, 256); a.bne(T3, T1, "fill"); a.nop()
            a.addiu(A0, S0, 0x40); a.li(A1, 2 | (1 << 9) | (2 << 16))
            a.jal("FileOpen"); a.nop(); a.sw(V0, 20, S0); a.addu(S2, V0, ZERO)    # create, two blocks
            a.addu(A0, S2, ZERO); a.addiu(A1, S0, 0x100); a.addiu(A2, ZERO, 256)
            a.jal("FileWrite"); a.nop(); a.sw(V0, 24, S0)
            a.addu(A0, S2, ZERO); a.addiu(A1, ZERO, 0); a.addiu(A2, ZERO, 0)
            a.jal("FileSeek"); a.nop()
            a.addiu(T3, ZERO, 0)                                                  # clear, read back, compare
            a.label("wipe"); a.addiu(T2, S0, 0x100); a.addu(T2, T2, T3); a.sb(ZERO, 0, T2)
            a.addiu(T3, T3, 1); a.addiu(T1, ZERO, 256); a.bne(T3, T1, "wipe"); a.nop()
            a.addu(A0, S2, ZERO); a.addiu(A1, S0, 0x100); a.addiu(A2, ZERO, 256)
            a.jal("FileRead"); a.nop(); a.sw(V0, 28, S0)
        else:
            a.addiu(A0, S0, 0x40); a.addiu(A1, ZERO, 1)
            a.jal("FileOpen"); a.nop(); a.sw(V0, 20, S0); a.addu(S2, V0, ZERO)    # reopen for reading
            a.addu(A0, S2, ZERO); a.addiu(A1, S0, 0x100); a.addiu(A2, ZERO, 256)
            a.jal("FileRead"); a.nop(); a.sw(V0, 24, S0)
        a.addiu(T3, ZERO, 0); a.addiu(T1, ZERO, 1); a.sw(T1, 32, S0)              # compare verdict
        a.label("cmp"); a.addiu(T1, T3, 0); a.sll(T1, T1, 3); a.subu(T1, T1, T3); a.addiu(T1, T1, 3)
        a.andi(T1, T1, 0xFF); a.addiu(T2, S0, 0x100); a.addu(T2, T2, T3); a.lbu(T2, 0, T2); a.nop()
        a.beq(T1, T2, "cmp_ok"); a.nop(); a.sw(ZERO, 32, S0)
        a.label("cmp_ok"); a.addiu(T3, T3, 1); a.addiu(T1, ZERO, 256); a.bne(T3, T1, "cmp"); a.nop()
        a.addu(A0, S2, ZERO); a.jal("FileClose"); a.nop(); a.sw(V0, 36, S0)
        if not saving:
            a.addiu(A0, S0, 0x40); a.jal("FileDelete"); a.nop(); a.sw(V0, 40, S0)
            a.addiu(A0, S0, 0x40); a.addiu(A1, ZERO, 1)
            a.jal("FileOpen"); a.nop(); a.sw(V0, 44, S0)                          # deleted: no open
        a.addiu(A0, S0, 0x60); a.addiu(A1, S0, 0x80)
        a.jal("firstfile"); a.nop(); a.sw(V0, 48, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        bios_stub(a, "InitCard", 0xB0, 0x4A)
        bios_stub(a, "StartCard", 0xB0, 0x4B)
        bios_stub(a, "bu_init", 0xA0, 0x70)
        bios_stub(a, "card_info", 0xA0, 0xAB)
        bios_stub(a, "card_wait", 0xB0, 0x5D)
        bios_stub(a, "read_sector", 0xB0, 0x4F)
        bios_stub(a, "FileOpen", 0xB0, 0x32)
        bios_stub(a, "FileSeek", 0xB0, 0x33)
        bios_stub(a, "FileRead", 0xB0, 0x34)
        bios_stub(a, "FileWrite", 0xB0, 0x35)
        bios_stub(a, "FileClose", 0xB0, 0x36)
        bios_stub(a, "FileDelete", 0xB0, 0x45)
        bios_stub(a, "firstfile", 0xB0, 0x42)
        return a

    def test_memory_card_file_round_trip(self):
        """A formatted card in slot 1: the BIOS reports it, a file is created, written, read back,
        listed, and (next run, same image) found again and deleted; the image matches psx-spx."""
        card = str(self.tmp / "card.mcd")
        env = {"HARNESS_CARD": card}
        word = lambda ram, o: int.from_bytes(ram[o:o + 4], "little")             # noqa: E731

        stop, _, ram = self.run_program(self.card_program(True), "main", "cardsave", env=env)
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        self.assertEqual([word(ram, o) for o in (0, 4, 8, 12)], [1, 1, 1, 1])    # info/wait/sector/wait
        self.assertEqual(ram[16:18], b"MC")
        self.assertNotEqual(word(ram, 20), 0xFFFFFFFF)                            # created
        self.assertEqual([word(ram, o) for o in (24, 28, 32, 48)], [256, 256, 1, DATA + 0x80])
        self.assertEqual(ram[0x80:0x8A], b"TESTSAVE\x00\x00")                     # firstfile: name
        self.assertEqual([word(ram, 0x94), word(ram, 0x98), word(ram, 0xA0)], [0x50, 0x4000, 64])

        image = Path(card).read_bytes()                                           # psx-spx's data format
        self.assertEqual(len(image), 0x20000)
        self.assertEqual(image[0:2], b"MC")
        self.assertEqual(image[0x7F], 0x0E)
        directory = image[0x80:0x100]                                             # frame 1: the file's head
        self.assertEqual([int.from_bytes(directory[o:o + 4], "little") for o in (0, 4)], [0x51, 0x4000])
        self.assertEqual(int.from_bytes(directory[8:10], "little"), 1)            # next: block 2
        self.assertEqual(directory[0x0A:0x12], b"TESTSAVE")
        checksum = 0
        for byte in directory[:0x7F]:
            checksum ^= byte
        self.assertEqual(directory[0x7F], checksum)
        self.assertEqual(int.from_bytes(image[0x100:0x104], "little"), 0x53)      # frame 2: last block
        self.assertEqual(image[0x2000:0x2100], bytes(((i * 7 + 3) & 0xFF) for i in range(256)))

        stop, _, ram = self.run_program(self.card_program(False), "main", "cardload", env=env)
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        self.assertNotEqual(word(ram, 20), 0xFFFFFFFF)                            # reopened
        self.assertEqual([word(ram, o) for o in (24, 32, 40)], [256, 1, 1])       # read back, deleted
        self.assertEqual(word(ram, 44), 0xFFFFFFFF)                               # and no longer opens
        self.assertEqual(word(ram, 0x94), 0xA0)                                   # listed as deleted

    def test_pad_read_on_the_controller_port(self):
        """The pad read in its digital mode, as the libraries do it: 01 42 00 00 00, /ACK after all but the last."""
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
        self._emit_pad_xfer(a)
        stop, _, ram = self.run_program(a, "main", "pad", env={"HARNESS_PAD": hex(0x4008)})   # cross + start
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-3000:])
        self.assertEqual(list(ram[0:5]), [0xFF, 0x41, 0x5A, 0xF7, 0xBF])   # high-Z, ID 5A41h, buttons active low
        self.assertEqual(list(ram[8:13]), [1, 1, 1, 1, 0])                 # no /ACK after the last byte
        self.assertEqual(list(ram[16:18]), [0xFF, 0])                      # empty slot: high-Z, no /ACK
        self.assertEqual(list(ram[18:20]), [0xFF, 0])                      # no memory card
        stat = int.from_bytes(ram[20:22], "little")
        self.assertEqual(stat & 0x0287, 0x0005)                            # idle: TX ready 1 and 2, no IRQ
        self.assertIn("SIO0 slot 1: 01>ff 42>41 00>5a 00>f7 00>bf (4 ACK)", self.last_trace)

    def test_pad_configuration_commands(self):
        """Config mode the libraries' way: 43h in, 45h answered, 44h analog, 43h out, then a 9-byte read."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.lui(T0, 0x1F80)
        a.addiu(T1, ZERO, 0x40); a.sh(T1, 0x104A, T0)                 # JOY_CTRL: reset
        a.sh(ZERO, 0x104A, T0)
        a.addiu(T1, ZERO, 0x0D); a.sh(T1, 0x1048, T0)                 # JOY_MODE
        a.addiu(T1, ZERO, 0x88); a.sh(T1, 0x104E, T0)                 # JOY_BAUD: about 250 kHz
        a.li(S0, DATA)
        selections = [
            (0,  [0x01, 0x43, 0x00, 0x01, 0x00]),                     # enter config (answers as a read)
            (8,  [0x01, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00]),
            (24, [0x01, 0x44, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00]),   # analog LED on
            (40, [0x01, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00]),
            (56, [0x01, 0x43, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00]),   # leave config
            (72, [0x01, 0x42, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00]),   # an analog read
        ]
        for at, send in selections:
            a.lui(T0, 0x1F80); a.li(T1, 0x1003); a.sh(T1, 0x104A, T0)      # TXEN, /JOY1, ACK interrupt
            for i, byte in enumerate(send):
                a.addiu(A0, ZERO, byte); a.jal("xfer"); a.nop()
                a.sb(V0, at + i, S0)
            a.lui(T0, 0x1F80); a.sh(ZERO, 0x104A, T0)                      # deselect
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        self._emit_pad_xfer(a)
        stop, _, ram = self.run_program(a, "main", "padcfg", env={"HARNESS_PAD": hex(0x4008)})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-3000:])
        self.assertEqual(list(ram[0:5]), [0xFF, 0x41, 0x5A, 0xF7, 0xBF])          # still digital, this once
        self.assertEqual(list(ram[8:17]), [0xFF, 0xF3, 0x5A, 0x01, 0x02, 0x00, 0x02, 0x01, 0x00])
        self.assertEqual(list(ram[24:33]), [0xFF, 0xF3, 0x5A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00])
        self.assertEqual(list(ram[40:49]), [0xFF, 0xF3, 0x5A, 0x01, 0x02, 0x01, 0x02, 0x01, 0x00])   # LED on
        self.assertEqual(list(ram[56:65]), [0xFF, 0xF3, 0x5A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00])
        self.assertEqual(list(ram[72:81]), [0xFF, 0x73, 0x5A, 0xF7, 0xBF, 0x80, 0x80, 0x80, 0x80])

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

    def fiber_program(self, procs: list[tuple[str, int, int, int]]) -> Asm:
        """main hands the process entries (a0..a3, zero-terminated) to the harness's native dispatcher.
        Each process appends its letter to a shared log three times, sleeping between turns, and leaves
        its counter and a magic it held in s2 across every sleep in its two words of the window."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        for reg, (label, *_rest) in zip((A0, A1, A2, A3), procs):
            a.la(reg, label)
        for reg in (A0, A1, A2, A3)[len(procs):]:
            a.move(reg, ZERO)
        a.jal("dispatch"); a.nop()
        a.li(T0, DATA); a.addiu(T1, ZERO, 1); a.sw(T1, 0x1C, T0)      # main carried on after them
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        for label, letter, slot, magic in procs:
            a.label(label)
            a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
            a.addiu(S0, ZERO, 0)
            a.li(S2, magic)
            a.label(label + "_loop")
            a.li(T0, DATA); a.lw(T1, 0x10, T0); a.nop()               # the shared log cursor
            a.li(T2, DATA + 0x20); a.addu(T2, T2, T1)
            a.addiu(T3, ZERO, letter); a.sb(T3, 0, T2)
            a.addiu(T1, T1, 1); a.sw(T1, 0x10, T0)
            a.addiu(S0, S0, 1)
            a.sltiu(T1, S0, 3); a.beq(T1, ZERO, label + "_done"); a.nop()
            a.jal("sleep"); a.nop()
            a.j(label + "_loop"); a.nop()
            a.label(label + "_done")
            a.li(T0, DATA); a.sw(S0, slot, T0); a.sw(S2, slot + 8, T0)
            a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("dispatch"); a.jr(RA); a.nop()                        # native (tests/harness.c)
        a.label("sleep"); a.jr(RA); a.nop()                           # native
        return a

    def test_processes_take_turns_on_host_fibers(self):
        """Two guest processes on host fibers, switched by native overrides, in strict turn order."""
        procs = [("proc_a", ord("A"), 0x00, 0xA5A5A5A5), ("proc_b", ord("B"), 0x04, 0xB5B5B5B5)]
        a = self.fiber_program(procs)
        stop, _, ram = self.run_program(
            a, "main", "fibers", roots=[p[0] for p in procs],
            overrides={"dispatch": "harness_fiber_dispatch", "sleep": "harness_fiber_yield"})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-3000:])   # the program returned
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")       # noqa: E731
        self.assertEqual(bytes(ram[0x20:0x26]), b"ABABAB")            # turns strictly alternate
        self.assertEqual(word(0x10), 6)                               # the log cursor
        self.assertEqual([word(0x00), word(0x04)], [3, 3])            # each ran its loop out
        self.assertEqual([word(0x08), word(0x0C)], [0xA5A5A5A5, 0xB5B5B5B5])   # s2 survived every switch
        self.assertEqual(word(0x1C), 1)                               # main resumed after the dispatcher

    def test_a_stop_inside_a_fiber_ends_the_run(self):
        """psx_stop on a process fiber: the run ends from the main fiber, with that stop, not a crash."""
        a = Asm(BASE)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.la(A0, "good"); a.la(A1, "bad"); a.move(A2, ZERO); a.move(A3, ZERO)
        a.jal("dispatch"); a.nop()
        a.li(T0, DATA); a.addiu(T1, ZERO, 1); a.sw(T1, 0x1C, T0)      # never reached
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("good")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(T0, DATA); a.lw(T1, 0x10, T0); a.nop()
        a.li(T2, DATA + 0x20); a.addu(T2, T2, T1)
        a.addiu(T3, ZERO, ord("A")); a.sb(T3, 0, T2)
        a.addiu(T1, T1, 1); a.sw(T1, 0x10, T0)
        a.jal("sleep"); a.nop()                                       # hands over to "bad"
        a.li(T0, DATA); a.addiu(T3, ZERO, ord("C")); a.sb(T3, 0x21, T0)   # never reached
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("bad")
        a.brk()                                                       # an error stop, inside the fiber
        a.jr(RA); a.nop()
        a.label("dispatch"); a.jr(RA); a.nop()
        a.label("sleep"); a.jr(RA); a.nop()
        stop, _, ram = self.run_program(
            a, "main", "fiber-stop", roots=["good", "bad"],
            overrides={"dispatch": "harness_fiber_dispatch", "sleep": "harness_fiber_yield"})
        self.assertEqual(stop, 4, self.last_stderr + self.last_trace[-3000:])   # PSX_STOP_ERROR
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")       # noqa: E731
        self.assertEqual(bytes(ram[0x20:0x22]), b"A\0")               # good ran once, and never resumed
        self.assertEqual(word(0x10), 1)
        self.assertEqual(word(0x1C), 0)                               # main never carried on

    # -- the GTE (psx-spx, "Geometry Transformation Engine (GTE)"): the commands the first game runs --

    def gte_words(self, ram: bytes, count: int) -> list[int]:
        return [int.from_bytes(ram[4 * i:4 * i + 4], "little", signed=True) for i in range(count)]

    def gte_main(self, body) -> Asm:
        a = Asm(BASE)
        a.label("main")
        body(a)
        a.jr(RA)
        a.nop()
        return a

    def test_gte_mvmva_multiplies_and_translates(self):
        """Identity rotation scaled by 1.0, plus a translation: MAC and IR hold V0+TR. sf=1."""
        def body(a):
            gte_set(a,
                    data={0: ((-200 & 0xFFFF) << 16) | 100, 1: 300},          # V0 = (100, -200, 300)
                    ctrl={0: 0x1000, 2: 0x1000, 4: 0x1000,                    # RT11 = RT22 = RT33 = 1.0
                          5: 10, 6: 20, 7: 30})                               # TR = (10, 20, 30)
            a.gte(0x480012)                                                   # MVMVA sf=1 mx=RT v=V0 cv=TR lm=0
            gte_store(a, [25, 26, 27, 9, 10, 11])                             # MAC1..3, IR1..3, FLAG
        stop, _, ram = self.run_program(self.gte_main(body), "main", "gte-mvmva")
        self.assertEqual(stop, 5, self.last_stderr)
        self.assertEqual(self.gte_words(ram, 7), [110, -180, 330, 110, -180, 330, 0])

    def test_gte_mvmva_saturates_ir_and_sets_flag(self):
        """A near-8x diagonal takes IR past 16 bits: lm=1 clamps at 0, FLAG carries both IR bits."""
        def body(a):
            gte_set(a,
                    data={0: ((-8192 & 0xFFFF) << 16) | 8192, 1: 0},          # V0 = (8192, -8192, 0)
                    ctrl={0: 0x7FFF, 2: 0x7FFF, 4: 0x7FFF})                   # diag = 7.9998
            a.gte(0x486412)                                                   # MVMVA sf=1 cv=None lm=1
            gte_store(a, [25, 26, 27, 9, 10, 11])
        stop, _, ram = self.run_program(self.gte_main(body), "main", "gte-mvmva-sat")
        self.assertEqual(stop, 5, self.last_stderr)
        words = self.gte_words(ram, 7)
        self.assertEqual(words[:6], [65534, -65534, 0, 32767, 0, 0])          # MAC keeps the value, IR clamps
        self.assertEqual(words[6] & 0xFFFFFFFF, 0x81800000)                   # IR1+IR2 saturated, summary bit

    def test_gte_rtps_projects_one_vertex(self):
        """Identity rotation: the vertex lands at (OFX + x*H/z, OFY + y*H/z) in the FIFO heads."""
        def body(a):
            gte_set(a,
                    data={0: ((-128 & 0xFFFF) << 16) | 256, 1: 512},          # V0 = (256, -128, 512)
                    ctrl={0: 0x1000, 2: 0x1000, 4: 0x1000,
                          24: 160 << 16, 25: 120 << 16, 26: 512})             # OFX, OFY, H
            a.gte(0x0180001)                                                  # RTPS sf=1
            gte_store(a, [14, 19, 8, 9, 10, 11])                              # SXY2, SZ3, IR0, IR1..3, FLAG
        stop, _, ram = self.run_program(self.gte_main(body), "main", "gte-rtps")
        self.assertEqual(stop, 5, self.last_stderr)
        words = self.gte_words(ram, 7)
        self.assertEqual(words[0] & 0xFFFFFFFF, ((-8 & 0xFFFF) << 16) | 416)   # SX=160+256, SY=120-128
        self.assertEqual(words[1:], [512, 0, 256, -128, 512, 0])

    def test_gte_nclip_and_avsz3(self):
        """The clip test's signed area in MAC0, then the averaged Z in OTZ."""
        def body(a):
            gte_set(a,
                    data={12: 0, 13: 10, 14: 20 << 16,                        # (0,0), (10,0), (0,20)
                          17: 100, 18: 200, 19: 300},                         # SZ1..SZ3
                    ctrl={29: 0x1000})                                        # ZSF3 = 1.0 in 12-bit fraction
            a.gte(0x1400006)                                                  # NCLIP
            a.li(T2, DATA)
            a.swc2(24, 0, T2)                                                 # MAC0 = 10*20
            a.gte(0x158002D)                                                  # AVSZ3
            a.swc2(7, 4, T2)                                                  # OTZ
            a.swc2(24, 8, T2)                                                 # MAC0
            a.cfc2(T0, 31)
            a.nop()
            a.sw(T0, 12, T2)
        stop, _, ram = self.run_program(self.gte_main(body), "main", "gte-nclip")
        self.assertEqual(stop, 5, self.last_stderr)
        self.assertEqual(self.gte_words(ram, 4), [200, 600, 600 * 4096, 0])

    def test_gte_op_and_sqr(self):
        """Cross product against the rotation diagonal, then squares (the big one saturates IR3)."""
        def body(a):
            gte_set(a,
                    data={9: 2, 10: 3, 11: 4},                                # IR = (2, 3, 4)
                    ctrl={0: 5, 2: 6, 4: 7})                                  # D = (RT11, RT22, RT33) = (5, 6, 7)
            a.gte(0x170000C)                                                  # OP sf=0 lm=0
            a.li(T2, DATA)
            for i, reg in enumerate((25, 26, 27)):
                a.swc2(reg, 4 * i, T2)
            gte_set(a, data={9: -3, 10: 4, 11: 256}, ctrl={})
            a.gte(0x0A00028)                                                  # SQR sf=0
            gte_store(a, [25, 26, 27, 9, 10, 11], offset=12)
        stop, _, ram = self.run_program(self.gte_main(body), "main", "gte-op-sqr")
        self.assertEqual(stop, 5, self.last_stderr)
        words = self.gte_words(ram, 10)
        self.assertEqual(words[:3], [4 * 6 - 3 * 7, 2 * 7 - 4 * 5, 3 * 5 - 2 * 6])
        self.assertEqual(words[3:9], [9, 16, 65536, 9, 16, 32767])
        self.assertEqual(words[9] & 0xFFFFFFFF, 0x00400000)                   # IR3 saturated; outside the summary

    def test_gte_dpcs_depth_cues_a_colour(self):
        """Half-way to a black far colour (IR0 = 1/2): each byte halves in the FIFO, code kept."""
        def body(a):
            gte_set(a,
                    data={6: 0x2A204080, 8: 0x0800},                          # RGBC R=80h G=40h B=20h code 2Ah; IR0
                    ctrl={21: 0, 22: 0, 23: 0})                               # FC = black
            a.gte(0x0780010)                                                  # DPCS
            gte_store(a, [22, 9, 10, 11])                                     # RGB2, IR1..3, FLAG
        stop, _, ram = self.run_program(self.gte_main(body), "main", "gte-dpcs")
        self.assertEqual(stop, 5, self.last_stderr)
        words = self.gte_words(ram, 5)
        self.assertEqual(words[0] & 0xFFFFFFFF, 0x2A102040)
        self.assertEqual(words[1:], [1024, 512, 256, 0])

    # -- VRAM and its transfers (psx-spx, "GPU Memory Transfer Commands") --

    def gpu_main(self, body) -> Asm:
        a = Asm(BASE)
        a.label("main")
        a.lui(T2, 0x1F80)
        body(a)
        a.jr(RA)
        a.nop()
        return a

    def test_gpu_fill_lands_in_vram_and_reads_back(self):
        """A quick fill converts its 24-bit colour to 15-bit (low 3 bits dropped, bit15 clear)."""
        def body(a):
            gp0(a, 0x028008F8, (10 << 16) | 32, (2 << 16) | 16)   # fill R=F8 G=08 B=80 at (32,10), 16x2
            gpu_readback(a, 32, 10, 4, 1, 0x00)
            gpu_readback(a, 44, 11, 2, 1, 0x08)                  # the second row, near the right edge
            gpu_readback(a, 48, 10, 2, 1, 0x0C)                  # just past the fill: untouched
        stop, _, ram = self.run_program(self.gpu_main(body), "main", "gpu-fill")
        self.assertEqual(stop, 5, self.last_stderr)
        pix = 31 | (1 << 5) | (16 << 10)                         # 0x403F
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0), word(4), word(8)], [pix | (pix << 16)] * 3)
        self.assertEqual(word(0x0C), 0)

    def test_gpu_cpu_to_vram_and_vram_copy(self):
        """CPU-to-VRAM data lands halfword by halfword, and a VRAM-to-VRAM copy duplicates it."""
        def body(a):
            gp0(a, 0xA0000000, (20 << 16) | 16, (1 << 16) | 4, 0x11112222, 0x33334444)
            gp0(a, 0x80000000, (20 << 16) | 16, (21 << 16) | 24, (1 << 16) | 4)
            gpu_readback(a, 24, 21, 4, 1, 0x00)
        stop, _, ram = self.run_program(self.gpu_main(body), "main", "gpu-copy")
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0), word(4)], [0x11112222, 0x33334444])

    # -- the GPU's primitives: clipped to the drawing area, offset, textured, blended --

    def draw_area(self, a: Asm) -> None:
        gp0(a, 0xE1000400, 0xE3000000, 0xE4000000 | (239 << 10) | 319, 0xE5000000)   # E1: draw to display allowed

    def test_gpu_flat_triangle_fills_to_its_edges(self):
        """A flat triangle lands inside its edges only; the pixel past the hypotenuse stays empty."""
        def vert(x, y):
            return (y << 16) | x
        def body(a):
            self.draw_area(a)
            gp0(a, 0x200000FF, vert(10, 10), vert(26, 10), vert(10, 26))   # flat red
            gpu_readback(a, 10, 10, 4, 1, 0x00)
            gpu_readback(a, 24, 10, 4, 1, 0x08)
        stop, _, ram = self.run_program(self.gpu_main(body), "main", "gpu-tri")
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0), word(4)], [0x001F001F, 0x001F001F])
        self.assertEqual([word(8), word(0xC)], [0x0000001F, 0])  # x=24 in, x=25..27 past the edge

    def test_gpu_textured_rect_through_a_clut(self):
        """A raw-texture rectangle samples a 4-bit texture through its CLUT; colour 0 is transparent."""
        def body(a):
            self.draw_area(a)
            gp0(a, 0xA0000000, (256 << 16) | 0, (1 << 16) | 1, 0x0321)      # texels 1,2,3,0 in page (0,256)
            gp0(a, 0xA0000000, (300 << 16) | 0, (1 << 16) | 4, 0x001F0000, 0x7C0003E0)   # CLUT: -, red, green, blue
            gp0(a, 0xA0000000, (20 << 16) | 20, (1 << 16) | 4, 0x12341234, 0x12341234)   # backdrop
            gp0(a, 0xE1000410)                                               # texpage: base (0,256), 4-bit, draw allowed
            gp0(a, 0x65000000, (20 << 16) | 20, (0x4B00 << 16), (1 << 16) | 4)           # raw textured rect
            gpu_readback(a, 20, 20, 4, 1, 0x00)
        stop, _, ram = self.run_program(self.gpu_main(body), "main", "gpu-rect-tex")
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0), word(4)], [0x03E0001F, 0x12347C00])

    def test_gpu_semi_transparent_rect_averages_with_backdrop(self):
        """Mode 0 blending in 8-bit space: half of red over blue gives 15 red and 15 blue."""
        def body(a):
            self.draw_area(a)
            gp0(a, 0xA0000000, (40 << 16) | 40, (1 << 16) | 2, 0x7C007C00)   # blue backdrop
            gp0(a, 0xE1000400)                                               # semi-transparency mode 0, draw allowed
            gp0(a, 0x620000F8, (40 << 16) | 40, (1 << 16) | 2)               # semi-transparent red rect
            gpu_readback(a, 40, 40, 2, 1, 0x00)
        stop, _, ram = self.run_program(self.gpu_main(body), "main", "gpu-rect-blend")
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0), 0x3C0F3C0F)

    def test_gpu_lines_flat_and_gouraud(self):
        """Endpoints are included; a gouraud line reaches each vertex colour at its ends."""
        def vert(x, y):
            return (y << 16) | x
        def body(a):
            self.draw_area(a)
            gp0(a, 0x4000F800, vert(5, 5), vert(8, 5))                       # flat green
            gp0(a, 0x50000000, vert(10, 30), 0x000000F8, vert(18, 30))       # gouraud black to red
            gpu_readback(a, 5, 5, 4, 1, 0x00)
            gpu_readback(a, 9, 5, 1, 1, 0x08)
            gpu_readback(a, 10, 30, 9, 1, 0x10)
        stop, _, ram = self.run_program(self.gpu_main(body), "main", "gpu-lines")
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0), word(4), word(8)], [0x03E003E0, 0x03E003E0, 0])
        shades = [int.from_bytes(ram[0x10 + 2 * i:0x12 + 2 * i], "little") for i in range(9)]
        self.assertEqual(shades[0], 0)
        self.assertEqual(shades[4], 15)          # halfway: 248 * 4/8 = 124, 124>>3 = 15
        self.assertEqual(shades[8], 31)

    def test_gpu_mask_bit_guards_transfers(self):
        """GP0(E6h): set-mask forces bit15 on written halfwords; check-mask then protects them."""
        def body(a):
            gp0(a, 0xE6000001)                                   # set mask while drawing
            gp0(a, 0xA0000000, (30 << 16) | 0, (1 << 16) | 2, 0x00020001)
            gp0(a, 0xE6000002)                                   # check mask before draw
            gp0(a, 0xA0000000, (30 << 16) | 0, (1 << 16) | 2, 0x77777777)   # must not land
            gp0(a, 0xA0000000, (30 << 16) | 2, (1 << 16) | 2, 0x55554444)   # unmasked pixels: lands
            gp0(a, 0xE6000000)
            gpu_readback(a, 0, 30, 4, 1, 0x00)
        stop, _, ram = self.run_program(self.gpu_main(body), "main", "gpu-mask")
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([word(0), word(4)], [0x80028001, 0x55554444])

    def test_discarded_load_still_reads_device(self):
        """Loading JOY_STAT into zero must hit the same disabled-device check as loading v0."""
        for dest in (V0, ZERO):
            with self.subTest(dest=dest):
                a = Asm(BASE)
                a.label("main")
                a.li(T0, 0x1F801044)
                a.lhu(dest, 0, T0)
                a.jr(RA)
                a.nop()
                stop, _, _ = self.run_program(a, "main", f"discard-{dest}", env={"HARNESS_DISABLE_DEVICE": "sio0"})
                self.assertEqual(stop, 4, self.last_stderr)
                self.assertIn("disabled device sio0", self.last_stderr)
                self.assertIn("JOY_STAT", self.last_stderr)

    def test_disabled_device_stops_on_mmio_and_dedicated_dma(self):
        """Disabling a device family traps both its I/O registers and its dedicated DMA channel."""
        a = Asm(BASE)
        a.label("main")
        a.li(T0, 0x1F801044)
        a.lhu(V0, 0, T0)
        a.jr(RA)
        a.nop()
        stop, _, _ = self.run_program(a, "main", "dev-sio0-off", env={"HARNESS_DISABLE_DEVICE": "sio0"})
        self.assertEqual(stop, 4, self.last_stderr)
        self.assertIn("disabled device sio0", self.last_stderr)

        b = Asm(BASE)
        b.label("main")
        b.li(T0, 0x1F8010B8)
        b.sw(ZERO, 0, T0)
        b.jr(RA)
        b.nop()
        stop, _, _ = self.run_program(b, "main", "dev-cdrom-dma-off", env={"HARNESS_DISABLE_DEVICE": "cdrom"})
        self.assertEqual(stop, 4, self.last_stderr)
        self.assertIn("disabled device cdrom", self.last_stderr)

        c = Asm(BASE)
        c.label("main")
        c.li(T0, 0x1F8010E0)
        c.sw(ZERO, 0, T0)
        c.jr(RA)
        c.nop()
        stop, _, _ = self.run_program(c, "main", "dev-gpu-ok", env={"HARNESS_DISABLE_DEVICE": "sio0,cdrom"})
        self.assertEqual(stop, 5, self.last_stderr)
        stop, _, _ = self.run_program(c, "main", "dev-gpu-off", env={"HARNESS_DISABLE_DEVICE": "gpu"})
        self.assertEqual(stop, 4, self.last_stderr)
        self.assertIn("disabled device gpu", self.last_stderr)

    def test_native_libpad_runs_with_sio0_disabled(self):
        """Native libpad delivers buttons, sticks, modes and vblank flag directly with SIO0 switched off."""
        a = Asm(BASE)
        for stub in ("pad_init", "pad_start", "pad_stop", "pad_state", "pad_vflag",
                     "pad_act", "pad_align", "pad_mode", "pad_info"):
            a.label(stub)
            a.jr(RA)
            a.nop()
        a.label("main")
        a.addiu(SP, SP, -32)
        a.sw(RA, 28, SP)
        # PadInitDirect(DATA+0x00, DATA+0x30)
        a.li(A0, DATA)
        a.li(A1, DATA + 0x30)
        a.jal("pad_init"); a.nop()
        # PadSetAct(0, DATA+0x60, 2) and PadSetActAlign(0, DATA+0x70)
        a.li(A0, 0); a.li(A1, DATA + 0x60); a.li(A2, 2)
        a.jal("pad_act"); a.nop()
        a.li(A0, 0); a.li(A1, DATA + 0x70)
        a.jal("pad_align"); a.nop()
        # PadStartCom()
        a.jal("pad_start"); a.nop()
        # Check PadGetState(0), PadGetState(0x10), PadGetVblankFlag() twice
        a.li(S0, DATA + 0x80)
        a.li(A0, 0); a.jal("pad_state"); a.nop(); a.sw(V0, 0, S0)
        a.li(A0, 0x10); a.jal("pad_state"); a.nop(); a.sw(V0, 4, S0)
        a.jal("pad_vflag"); a.nop(); a.sw(V0, 8, S0)
        a.jal("pad_vflag"); a.nop(); a.sw(V0, 12, S0)
        # Copy digital 4 bytes from buf0 to DATA+0x90
        a.li(T0, DATA); a.lw(T1, 0, T0); a.nop(); a.sw(T1, 0x10, S0)
        # Switch to analog mode: PadSetMainMode(0, 1, 1) and query PadInfoMode(0, 1, 0)
        a.li(A0, 0); a.li(A1, 1); a.li(A2, 1)
        a.jal("pad_mode"); a.nop(); a.sw(V0, 0x14, S0)
        a.li(A0, 0); a.li(A1, 1); a.li(A2, 0)
        a.jal("pad_info"); a.nop(); a.sw(V0, 0x18, S0)
        # PadStopCom() then PadGetState(0) -> 0
        a.jal("pad_stop"); a.nop()
        a.li(A0, 0); a.jal("pad_state"); a.nop(); a.sw(V0, 0x1C, S0)
        a.lw(RA, 28, SP); a.nop()
        a.jr(RA)
        a.addiu(SP, SP, 32)

        overrides = {
            "pad_init": "harness_pad_init_direct",
            "pad_start": "harness_pad_start_com",
            "pad_stop": "harness_pad_stop_com",
            "pad_state": "harness_pad_get_state",
            "pad_vflag": "harness_pad_vblank_flag",
            "pad_act": "harness_pad_set_act",
            "pad_align": "harness_pad_set_act_align",
            "pad_mode": "harness_pad_set_main_mode",
            "pad_info": "harness_pad_info_mode",
        }
        # Hold Start (0x0008) + Cross (0x4000) -> 0x4008 pressed -> active-low ~0x4008 = 0xBFF7
        stop, _, ram = self.run_program(
            a, "main", "native-libpad", overrides=overrides,
            env={"HARNESS_PAD": "0x4008", "HARNESS_DISABLE_DEVICE": "sio0"},
        )
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0x80), 6)           # slot 0 PadStateStable
        self.assertEqual(word(0x84), 0)           # slot 1 PadStateDiscon
        self.assertEqual(word(0x88), 1)           # vblank flag first read
        self.assertEqual(word(0x8C), 0)           # vblank flag cleared on second read
        self.assertEqual(word(0x90), 0xBFF74100)  # digital packet: 00 41 F7 BF
        self.assertEqual(word(0x94), 1)           # PadSetMainMode accepted
        self.assertEqual(word(0x98), 7)           # PadInfoMode curID == 7 (analog)
        self.assertEqual(word(0x9C), 0)           # PadGetState(0) == 0 after PadStopCom
        # Analog packet left in buf0 (DATA+0x00): 00 73 F7 BF 80 80 80 80
        self.assertEqual(word(0x00), 0xBFF77300)
        self.assertEqual(word(0x04), 0x80808080)
        # Slot 1 buffer (DATA+0x30): disconnected FF 00
        self.assertEqual(ram[0x30:0x32], b"\xff\x00")

    @staticmethod
    def _make_raw_sector(lba: int, user_data: bytes = b"", submode: int = 0x08, coding: int = 0) -> bytes:
        sec = bytearray(2352)
        sec[0:12] = b"\x00" + b"\xff" * 10 + b"\x00"
        total = lba + 150
        bcd = lambda v: ((v // 10) << 4) | (v % 10)  # noqa: E731
        sec[12] = bcd(total // 4500)
        sec[13] = bcd((total // 75) % 60)
        sec[14] = bcd(total % 75)
        sec[15] = 2  # Mode 2
        # XA subheader (2 copies of 4 bytes at 16..23)
        sub = bytes([1, 0, submode, coding])
        sec[16:20] = sub
        sec[20:24] = sub
        sec[24:24 + len(user_data)] = user_data
        return bytes(sec)

    @staticmethod
    def _iso_dir_record(name: bytes, lba: int, size: int, is_dir: bool = False) -> bytes:
        nlen = len(name)
        rlen = 33 + nlen + (1 if (33 + nlen) % 2 else 0)
        rec = bytearray(rlen)
        rec[0] = rlen
        rec[2:6] = lba.to_bytes(4, "little")
        rec[6:10] = lba.to_bytes(4, "big")
        rec[10:14] = size.to_bytes(4, "little")
        rec[14:18] = size.to_bytes(4, "big")
        rec[25] = 0x02 if is_dir else 0x00
        rec[32] = nlen
        rec[33:33 + nlen] = name
        return bytes(rec)

    def test_direct_libcd_iso_and_sector_reads_with_cdrom_disabled(self):
        """Direct-disc libcd handles ISO 9660 search, whole-sector ReadN, GetlocP+Sync, and CdReadFile with cdrom disabled."""
        disc_path = self.tmp / "direct_iso.bin"
        sectors = [self._make_raw_sector(i) for i in range(24)]
        # Primary Volume Descriptor at LBA 16 pointing to root dir at LBA 18
        pvd = bytearray(2048)
        pvd[0] = 1
        pvd[1:6] = b"CD001"
        root_rec = self._iso_dir_record(b"\x00", 18, 2048, is_dir=True)
        pvd[156:156 + len(root_rec)] = root_rec
        sectors[16] = self._make_raw_sector(16, bytes(pvd))
        # Root dir at LBA 18 containing subdirectory DATA at LBA 19
        root_dir = self._iso_dir_record(b"\x00", 18, 2048, True) + self._iso_dir_record(b"DATA", 19, 2048, True)
        sectors[18] = self._make_raw_sector(18, root_dir)
        # DATA dir at LBA 19 containing HELLO.BIN;1 at LBA 20, size 2500
        data_dir = self._iso_dir_record(b"\x00", 19, 2048, True) + self._iso_dir_record(b"HELLO.BIN;1", 20, 2500, False)
        sectors[19] = self._make_raw_sector(19, data_dir)
        payload0 = b"OPENMKSF_DIRECT_CD_SECTOR0" + bytes(range(256))
        payload1 = b"SECTOR1_TAIL"
        sectors[20] = self._make_raw_sector(20, payload0)
        sectors[21] = self._make_raw_sector(21, payload1)
        disc_path.write_bytes(b"".join(sectors))

        a = Asm(BASE)
        stubs = ("cd_init", "cd_search", "cd_pos2int", "cd_ctrl", "cd_ctrlf", "cd_ctrlb",
                 "cd_sync", "cd_ready", "cd_getsec", "cd_readfile", "cd_readsync")
        for s in stubs:
            a.label(s); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        # Write path string "\\DATA\\HELLO.BIN;1\0" at DATA+0x00
        path_bytes = b"\\DATA\\HELLO.BIN;1\x00"
        for i, b in enumerate(path_bytes):
            a.li(T0, b); a.sb(T0, i, S0)
        # CdInit()
        a.jal("cd_init"); a.nop()
        # CdSearchFile(DATA+0x40, DATA+0x00) -> v0
        a.addiu(A0, S0, 0x40); a.addu(A1, S0, ZERO)
        a.jal("cd_search"); a.nop(); a.sw(V0, 0x80, S0)
        # CdPosToInt(DATA+0x40) -> LBA 20
        a.addiu(A0, S0, 0x40); a.jal("cd_pos2int"); a.nop(); a.sw(V0, 0x84, S0)
        # CdControlB(CdlSetmode=0x0E, &0xA0, 0)  [2x + whole sector]
        a.li(T0, 0xA0); a.sb(T0, 0x60, S0)
        a.li(A0, 0x0E); a.addiu(A1, S0, 0x60); a.li(A2, 0)
        a.jal("cd_ctrlb"); a.nop()
        # CdControl(CdlReadN=0x06, DATA+0x40, 0)
        a.li(A0, 0x06); a.addiu(A1, S0, 0x40); a.li(A2, 0)
        a.jal("cd_ctrl"); a.nop()
        # CdReady(0, 0)
        a.li(A0, 0); a.li(A1, 0); a.jal("cd_ready"); a.nop(); a.sw(V0, 0x88, S0)
        # CdGetSector(DATA+0x2000, 515)  [12-byte header+subhdr + 2048 bytes]
        a.li(A0, DATA + 0x2000); a.li(A1, 515); a.jal("cd_getsec"); a.nop()
        # CdPosToInt(DATA+0x2000) -> LBA 20 from whole-sector header
        a.li(A0, DATA + 0x2000); a.jal("cd_pos2int"); a.nop(); a.sw(V0, 0x8C, S0)
        # Copy first 16 bytes of whole-sector payload (DATA+0x200C) into DATA+0x100
        a.li(T0, DATA + 0x200C)
        for off in (0, 4, 8, 12):
            a.lw(T1, off, T0); a.nop(); a.sw(T1, 0x100 + off, S0)
        # CdControlF(CdlGetlocP=0x11, 0) then CdSync(0, DATA+0x68)
        a.li(A0, 0x11); a.li(A1, 0); a.jal("cd_ctrlf"); a.nop()
        a.li(A0, 0); a.addiu(A1, S0, 0x68); a.jal("cd_sync"); a.nop(); a.sw(V0, 0x90, S0)
        # CdControlB(CdlPause=0x09, 0, 0)
        a.li(A0, 0x09); a.li(A1, 0); a.li(A2, 0); a.jal("cd_ctrlb"); a.nop()
        # CdReadFile("\\DATA\\HELLO.BIN;1", DATA+0x3000, 4096) + CdReadSync(0, DATA+0x74)
        a.addu(A0, S0, ZERO); a.li(A1, DATA + 0x3000); a.li(A2, 4096)
        a.jal("cd_readfile"); a.nop(); a.sw(V0, 0x94, S0)
        a.li(A0, 0); a.addiu(A1, S0, 0x74); a.jal("cd_readsync"); a.nop(); a.sw(V0, 0x98, S0)
        # Copy first 16 bytes of sector 0 (DATA+0x3000) to DATA+0x120 and sector 1 (DATA+0x3800) to DATA+0x140
        a.li(T0, DATA + 0x3000); a.li(T2, DATA + 0x3800)
        for off in (0, 4, 8, 12):
            a.lw(T1, off, T0); a.nop(); a.sw(T1, 0x120 + off, S0)
            a.lw(T3, off, T2); a.nop(); a.sw(T3, 0x140 + off, S0)
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        overrides = {
            "cd_init": "harness_cd_direct_init",
            "cd_search": "harness_cd_direct_search_file",
            "cd_pos2int": "harness_cd_direct_pos_to_int",
            "cd_ctrl": "harness_cd_direct_control",
            "cd_ctrlf": "harness_cd_direct_control_f",
            "cd_ctrlb": "harness_cd_direct_control_b",
            "cd_sync": "harness_cd_direct_sync",
            "cd_ready": "harness_cd_direct_ready",
            "cd_getsec": "harness_cd_direct_get_sector",
            "cd_readfile": "harness_cd_direct_read_file",
            "cd_readsync": "harness_cd_direct_read_sync",
        }
        cycles_seen = {}
        for instant in (0, 1):
            env = {"HARNESS_DISC": str(disc_path), "HARNESS_DISABLE_DEVICE": "cdrom"}
            if instant:
                env["HARNESS_INSTANT_CD"] = "1"
            stop, _, ram = self.run_program(a, "main", f"direct-cd-iso-{instant}",
                                            overrides=overrides, env=env)
            self.assertEqual(stop, 5, self.last_stderr)
            m = re.search(r"\((\d+) cycles,", self.last_stderr)
            self.assertIsNotNone(m, self.last_stderr)
            cycles_seen[instant] = int(m.group(1))
            word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
            self.assertEqual(word(0x80), DATA + 0x40)      # CdSearchFile returned fp
            self.assertEqual(word(0x44), 2500)             # fp->size
            self.assertEqual(word(0x84), 20)               # fp->pos LBA == 20
            self.assertEqual(word(0x88), 1)                # CdReady == CdlDataReady
            self.assertEqual(word(0x8C), 20)               # whole-sector header LBA == 20
            self.assertEqual(ram[0x100:0x110], payload0[:16])
            self.assertEqual(word(0x90), 2)                # CdSync == CdlComplete
            self.assertEqual(ram[0x68:0x6D], bytes([1, 1, 0x00, 0x00, 0x21]))  # GetlocP relative LBA 21
            self.assertEqual(word(0x94), 4096)             # CdReadFile bytes
            self.assertEqual(word(0x98), 0)                # CdReadSync remaining == 0
            self.assertEqual(ram[0x74], 2)                 # CdlComplete
            self.assertEqual(ram[0x120:0x130], payload0[:16])
            self.assertEqual(ram[0x140:0x14C], payload1)
        # Instant mode must skip drive latency cleanly
        self.assertLess(cycles_seen[1] * 10, cycles_seen[0])

    def test_direct_libcd_str_ring_and_xa_with_cdrom_disabled(self):
        """Direct-disc STR ring assembles multi-sector frames and routes XA-ADPCM audio to SPU with cdrom disabled."""
        disc_path = self.tmp / "direct_str.bin"
        sound_path = self.tmp / "direct_str.raw"
        sectors = [self._make_raw_sector(i) for i in range(26)]

        def make_str_sector(lba: int, sec_idx: int, nsec: int, frame_no: int, fill: int) -> bytes:
            hdr = bytearray(32)
            hdr[0:2] = (0x0160).to_bytes(2, "little")
            hdr[4:6] = sec_idx.to_bytes(2, "little")
            hdr[6:8] = nsec.to_bytes(2, "little")
            hdr[8:12] = frame_no.to_bytes(4, "little")
            hdr[16:18] = (320).to_bytes(2, "little")
            hdr[18:20] = (240).to_bytes(2, "little")
            return self._make_raw_sector(lba, bytes(hdr) + bytes([fill]) * 2016)

        # Interleave: video sec 0, XA-ADPCM audio sector (non-zero nibbles), video sec 1
        sectors[20] = make_str_sector(20, 0, 2, 1, 0x5A)
        xa_data = bytearray(2324)
        for g in range(18):
            base = g * 128
            # Non-zero shift/filter=0 and alternating +7/-7 nibbles so decoded PCM is clearly non-zero
            xa_data[base + 16:base + 128] = bytes([0x79] * 112)
        sectors[21] = self._make_raw_sector(21, bytes(xa_data), submode=0x24, coding=0x01)
        sectors[22] = make_str_sector(22, 1, 2, 1, 0xA5)
        disc_path.write_bytes(b"".join(sectors))

        a = Asm(BASE)
        stubs = ("cd_init", "cd_int2pos", "cd_ctrl", "st_ring", "st_stream",
                 "st_start", "st_next", "st_free", "st_stop")
        for s in stubs:
            a.label(s); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.jal("cd_init"); a.nop()
        # StSetRing(DATA+0x2000, 8), StSetStream(0, 1, 0xFFFFFFFF, 0, 0)
        a.li(A0, DATA + 0x2000); a.li(A1, 8); a.jal("st_ring"); a.nop()
        a.li(A0, 0); a.li(A1, 1); a.li(A2, -1); a.li(A3, 0); a.sw(ZERO, 16, SP)
        a.jal("st_stream"); a.nop()
        # CdIntToPos(20, DATA+0x10), CdControl(CdlSetloc=2, DATA+0x10, 0), CdRead2(0x1C0)
        a.li(A0, 20); a.addiu(A1, S0, 0x10); a.jal("cd_int2pos"); a.nop()
        a.li(A0, 2); a.addiu(A1, S0, 0x10); a.li(A2, 0); a.jal("cd_ctrl"); a.nop()
        a.li(A0, 0x1C0); a.jal("st_start"); a.nop()
        # Poll StGetNext(DATA+0x20, DATA+0x24) until it returns 0
        a.label("poll")
        a.addiu(A0, S0, 0x20); a.addiu(A1, S0, 0x24)
        a.jal("st_next"); a.nop()
        a.bne(V0, ZERO, "poll"); a.nop()
        # Copy first byte of chunk 0 and chunk 1 + header fields to DATA+0x40..
        a.lw(T0, 0x20, S0); a.lw(T1, 0x24, S0); a.nop()
        a.lbu(T2, 0, T0); a.lbu(T3, 2016, T0); a.nop()
        a.sw(T2, 0x40, S0); a.sw(T3, 0x44, S0)
        a.lw(T2, 8, T1); a.lhu(T3, 16, T1); a.lhu(A1, 18, T1); a.nop()
        a.sw(T2, 0x48, S0); a.sw(T3, 0x4C, S0); a.sw(A1, 0x50, S0)
        # StFreeRing(addr) -> DATA+0x54, StUnSetRing()
        a.addu(A0, T0, ZERO); a.jal("st_free"); a.nop(); a.sw(V0, 0x54, S0)
        a.jal("st_stop"); a.nop()
        # Spin a short while so the SPU mixes the decoded XA samples into sound_path
        a.li(T0, 8000)
        a.label("mix_wait")
        a.addiu(T0, T0, -1); a.bne(T0, ZERO, "mix_wait"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        overrides = {
            "cd_init": "harness_cd_direct_init",
            "cd_int2pos": "harness_cd_direct_int_to_pos",
            "cd_ctrl": "harness_cd_direct_control",
            "st_ring": "harness_cd_direct_st_set_ring",
            "st_stream": "harness_cd_direct_st_set_stream",
            "st_start": "harness_cd_direct_stream_start",
            "st_next": "harness_cd_direct_st_get_next",
            "st_free": "harness_cd_direct_st_free_ring",
            "st_stop": "harness_cd_direct_stream_stop",
        }
        stop, _, ram = self.run_program(
            a, "main", "direct-cd-str", overrides=overrides,
            env={"HARNESS_DISC": str(disc_path), "HARNESS_SOUND": str(sound_path),
                 "HARNESS_DISABLE_DEVICE": "cdrom"},
        )
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0x40), 0x5A)   # chunk 0 byte
        self.assertEqual(word(0x44), 0xA5)   # chunk 1 byte
        self.assertEqual(word(0x48), 1)      # frameCount
        self.assertEqual(word(0x4C), 320)    # width
        self.assertEqual(word(0x50), 240)    # height
        self.assertEqual(word(0x54), 0)      # StFreeRing ok
        pcm = sound_path.read_bytes()
        self.assertTrue(any(b != 0 for b in pcm), "expected non-zero XA audio mixed by SPU")

    def test_native_libmcrd_over_card_with_sio0_disabled(self):
        """Native libmcrd creates, writes, reads, and formats saves directly over card.c with SIO0 disabled."""
        card_path = self.tmp / "mcrd_test.mcd"
        if card_path.exists():
            card_path.unlink()

        a = Asm(BASE)
        stubs = ("mc_init", "mc_start", "mc_stop", "mc_end", "mc_exist", "mc_accept",
                 "mc_create", "mc_write", "mc_read", "mc_sync", "mc_format")
        for s in stubs:
            a.label(s); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        # Save name "BASLUS-00824\0" at DATA+0x00, write payload at DATA+0x100
        for i, b in enumerate(b"BASLUS-00824\x00"):
            a.li(T0, b); a.sb(T0, i, S0)
        for i, b in enumerate(b"MKSF_SAVE_DATA_OK!"):
            a.li(T0, b); a.sb(T0, 0x100 + i, S0)

        a.li(A0, 1); a.jal("mc_init"); a.nop()
        a.jal("mc_start"); a.nop()
        # 1) Sync when idle -> -1 (stored at DATA+0x40)
        a.li(A0, 1); a.addiu(A1, S0, 0x20); a.addiu(A2, S0, 0x24)
        a.jal("mc_sync"); a.nop(); a.sw(V0, 0x40, S0)
        # 2) Exist(0x10) empty slot 2 -> sync cmds=1, rslt=1
        a.li(A0, 0x10); a.jal("mc_exist"); a.nop()
        a.li(A0, 0); a.addiu(A1, S0, 0x20); a.addiu(A2, S0, 0x24)
        a.jal("mc_sync"); a.nop(); a.lw(T0, 0x24, S0); a.nop(); a.sw(T0, 0x44, S0)
        # 3) Exist(0x00) slot 1 -> sync rslt=3 (NewCard); Accept(0x00) -> sync rslt=0 (None)
        a.li(A0, 0); a.jal("mc_exist"); a.nop()
        a.li(A0, 0); a.addiu(A1, S0, 0x20); a.addiu(A2, S0, 0x24)
        a.jal("mc_sync"); a.nop(); a.lw(T0, 0x24, S0); a.nop(); a.sw(T0, 0x48, S0)
        a.li(A0, 0); a.jal("mc_accept"); a.nop()
        a.li(A0, 0); a.addiu(A1, S0, 0x20); a.addiu(A2, S0, 0x24)
        a.jal("mc_sync"); a.nop(); a.lw(T0, 0x24, S0); a.nop(); a.sw(T0, 0x4C, S0)
        # 4) CreateFile(0, name, 1) -> 0; duplicate CreateFile -> 6 (AlreadyExist)
        a.li(A0, 0); a.addu(A1, S0, ZERO); a.li(A2, 1)
        a.jal("mc_create"); a.nop(); a.sw(V0, 0x50, S0)
        a.li(A0, 0); a.addu(A1, S0, ZERO); a.li(A2, 1)
        a.jal("mc_create"); a.nop(); a.sw(V0, 0x54, S0)
        # 5) WriteFile(0, name, DATA+0x100, 0, 32) + Sync -> rslt=0
        a.li(A0, 0); a.addu(A1, S0, ZERO); a.addiu(A2, S0, 0x100); a.li(A3, 0)
        a.li(T0, 32); a.sw(T0, 16, SP); a.jal("mc_write"); a.nop()
        a.li(A0, 0); a.addiu(A1, S0, 0x20); a.addiu(A2, S0, 0x24)
        a.jal("mc_sync"); a.nop(); a.lw(T0, 0x24, S0); a.nop(); a.sw(T0, 0x58, S0)
        # 6) ReadFile(0, name, DATA+0x140, 0, 32) + Sync -> rslt=0
        a.li(A0, 0); a.addu(A1, S0, ZERO); a.addiu(A2, S0, 0x140); a.li(A3, 0)
        a.li(T0, 32); a.sw(T0, 16, SP); a.jal("mc_read"); a.nop()
        a.li(A0, 0); a.addiu(A1, S0, 0x20); a.addiu(A2, S0, 0x24)
        a.jal("mc_sync"); a.nop(); a.lw(T0, 0x24, S0); a.nop(); a.sw(T0, 0x5C, S0)
        # 7) Format(0) -> 0, then ReadFile -> rslt=5 (FileNotExist)
        a.li(A0, 0); a.jal("mc_format"); a.nop(); a.sw(V0, 0x60, S0)
        a.li(A0, 0); a.addu(A1, S0, ZERO); a.addiu(A2, S0, 0x180); a.li(A3, 0)
        a.li(T0, 32); a.sw(T0, 16, SP); a.jal("mc_read"); a.nop()
        a.li(A0, 0); a.addiu(A1, S0, 0x20); a.addiu(A2, S0, 0x24)
        a.jal("mc_sync"); a.nop(); a.lw(T0, 0x24, S0); a.nop(); a.sw(T0, 0x64, S0)
        a.jal("mc_stop"); a.nop()
        a.jal("mc_end"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        overrides = {
            "mc_init": "harness_mcrd_init",
            "mc_start": "harness_mcrd_start",
            "mc_stop": "harness_mcrd_stop",
            "mc_end": "harness_mcrd_end",
            "mc_exist": "harness_mcrd_exist",
            "mc_accept": "harness_mcrd_accept",
            "mc_create": "harness_mcrd_create_file",
            "mc_write": "harness_mcrd_write_file",
            "mc_read": "harness_mcrd_read_file",
            "mc_sync": "harness_mcrd_sync",
            "mc_format": "harness_mcrd_format",
        }
        stop, _, ram = self.run_program(
            a, "main", "native-libmcrd", overrides=overrides,
            env={"HARNESS_CARD": str(card_path), "HARNESS_DISABLE_DEVICE": "sio0"},
        )
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0x40), 0xFFFFFFFF)  # idle sync == -1
        self.assertEqual(word(0x44), 1)           # slot 2 not present
        self.assertEqual(word(0x48), 3)           # slot 1 new card
        self.assertEqual(word(0x4C), 0)           # slot 1 accepted
        self.assertEqual(word(0x50), 0)           # create ok
        self.assertEqual(word(0x54), 6)           # duplicate create -> AlreadyExist
        self.assertEqual(word(0x58), 0)           # write ok
        self.assertEqual(word(0x5C), 0)           # read ok
        self.assertEqual(ram[0x140:0x140 + 18], b"MKSF_SAVE_DATA_OK!")
        self.assertEqual(word(0x60), 0)           # format ok
        self.assertEqual(word(0x64), 5)           # read after format -> FileNotExist

    def test_libmcrd_rejects_incomplete_transfers_before_modifying_data(self):
        """A request past the last byte must fail at Sync without a partial write or read."""
        a = Asm(BASE)
        overrides = {"create": "harness_mcrd_create_file", "read": "harness_mcrd_read_file",
                     "write": "harness_mcrd_write_file", "sync": "harness_mcrd_sync"}
        for name in overrides:
            a.label(name); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(T0, 0x41); a.sw(T0, 0, S0)
        a.li(A0, 0); a.move(A1, S0); a.li(A2, 1); a.jal("create"); a.nop()
        a.sw(V0, 4, S0)
        for offset in range(0x100, 0x160, 4):
            a.li(T0, 0x11111111 if offset < 0x120 else 0x22222222)
            a.sw(T0, offset, S0)
        cases = [("write", 8160, 32, 0x100), ("write", 8176, 32, 0x120), ("write", 8192, 32, 0x120),
                 ("read", 8176, 32, 0x140), ("read", 8192, 32, 0x140), ("read", 8160, 32, 0x160),
                 ("read", 8192, 0, 0x140)]
        for index, (op, pos, size, buf) in enumerate(cases):
            a.li(A0, 0); a.move(A1, S0); a.addiu(A2, S0, buf); a.li(A3, pos)
            a.li(T0, size); a.sw(T0, 16, SP); a.jal(op); a.nop()
            a.li(A0, 0); a.li(A1, 0); a.addiu(A2, S0, 8 + index * 4); a.jal("sync"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(a, "main", "card-range", overrides=overrides,
                                        env={"HARNESS_CARD": str(self.tmp / "card-range.mcd")})
        self.assertEqual(stop, 5, self.last_stderr)
        self.assertEqual([int.from_bytes(ram[o:o+4], "little") for o in range(4, 36, 4)],
                         [0, 0, 2, 2, 2, 2, 0, 0])
        self.assertEqual(ram[0x140:0x160], bytes([0x22]) * 32)
        self.assertEqual(ram[0x160:0x180], bytes([0x11]) * 32)

    def test_direct_libgpu_runs_with_gpu_disabled(self):
        """Direct libgpu renders ClearImage, LoadImage, MoveImage, ClearOTagR+DrawOTag, StoreImage with gpu disabled."""
        a = Asm(BASE)
        stubs = ("g_reset", "g_mask", "g_sync", "g_clear", "g_load", "g_store",
                 "g_move", "g_otcr", "g_drawot", "g_putdraw", "g_putdisp")
        for s in stubs:
            a.label(s); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        # ResetGraph(0), SetDispMask(1)
        a.li(A0, 0); a.jal("g_reset"); a.nop()
        a.li(A0, 1); a.jal("g_mask"); a.nop()
        # DRAWENV at DATA+0x00: clip={0,0,320,240}, ofs={0,0}, dfe=1 (byte +23)
        a.li(T0, 320); a.sh(T0, 4, S0)
        a.li(T0, 240); a.sh(T0, 6, S0)
        a.li(T0, 1); a.sb(T0, 23, S0)
        a.addu(A0, S0, ZERO); a.jal("g_putdraw"); a.nop()
        # DISPENV at DATA+0x60: disp={0,0,320,240}
        a.li(T0, 320); a.sh(T0, 0x64, S0)
        a.li(T0, 240); a.sh(T0, 0x66, S0)
        a.addiu(A0, S0, 0x60); a.jal("g_putdisp"); a.nop()
        # LoadImage({16, 16, 2, 1}, &pixels) with pixels 0x1234, 0x5678
        a.li(T0, 16); a.sh(T0, 0x80, S0); a.sh(T0, 0x82, S0)
        a.li(T0, 2); a.sh(T0, 0x84, S0); a.li(T0, 1); a.sh(T0, 0x86, S0)
        a.li(T0, 0x56781234); a.sw(T0, 0x88, S0)
        a.addiu(A0, S0, 0x80); a.addiu(A1, S0, 0x88); a.jal("g_load"); a.nop()
        # MoveImage({16, 16, 2, 1}, 32, 32)
        a.addiu(A0, S0, 0x80); a.li(A1, 32); a.li(A2, 32); a.jal("g_move"); a.nop()
        # StoreImage({32, 32, 2, 1}, DATA+0x90) -> verify VRAM round-trip == 0x56781234
        a.li(T0, 32); a.sh(T0, 0x80, S0); a.sh(T0, 0x82, S0)
        a.addiu(A0, S0, 0x80); a.addiu(A1, S0, 0x90); a.jal("g_store"); a.nop()
        # ClearOTagR(DATA+0x100, 4) -> link a GP0(0x60) monochrome rect (10,10,4,4, color 0x00FF00) into ot[2]
        a.addiu(A0, S0, 0x100); a.li(A1, 4); a.jal("g_otcr"); a.nop()
        # Build 3-word tile packet at DATA+0x120: tag = (3<<24) | (ot[2] & 0xFFFFFF)
        a.lw(T0, 0x108, S0); a.nop()
        a.li(T1, 0x03000000); a.or_(T0, T0, T1); a.sw(T0, 0x120, S0)
        a.li(T0, 0x6000FF00); a.sw(T0, 0x124, S0)      # flat green rect (r=0,g=255,b=0 -> 5-bit g=31 -> 0x03E0)
        a.li(T0, 0x000A000A); a.sw(T0, 0x128, S0)      # x=10, y=10
        a.li(T0, 0x00040004); a.sw(T0, 0x12C, S0)      # w=4, h=4
        a.li(T0, (DATA + 0x120) & 0xFFFFFF); a.sw(T0, 0x108, S0)
        # DrawOTag(DATA+0x10C) [ot[3]], DrawSync(0)
        a.addiu(A0, S0, 0x10C); a.jal("g_drawot"); a.nop()
        a.li(A0, 0); a.jal("g_sync"); a.nop(); a.sw(V0, 0x98, S0)
        # StoreImage({10, 10, 2, 1}, DATA+0x94) -> verify drawn green pixels 0x03E003E0
        a.li(T0, 10); a.sh(T0, 0x80, S0); a.sh(T0, 0x82, S0)
        a.addiu(A0, S0, 0x80); a.addiu(A1, S0, 0x94); a.jal("g_store"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        overrides = {
            "g_reset": "harness_gpu_direct_reset_graph",
            "g_mask": "harness_gpu_direct_set_disp_mask",
            "g_sync": "harness_gpu_direct_draw_sync",
            "g_clear": "harness_gpu_direct_clear_image",
            "g_load": "harness_gpu_direct_load_image",
            "g_store": "harness_gpu_direct_store_image",
            "g_move": "harness_gpu_direct_move_image",
            "g_otcr": "harness_gpu_direct_clear_otag_r",
            "g_drawot": "harness_gpu_direct_draw_otag",
            "g_putdraw": "harness_gpu_direct_put_draw_env",
            "g_putdisp": "harness_gpu_direct_put_disp_env",
        }
        stop, _, ram = self.run_program(
            a, "main", "direct-libgpu", overrides=overrides,
            env={"HARNESS_DISABLE_DEVICE": "gpu"},
        )
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0x90), 0x56781234)  # LoadImage -> MoveImage -> StoreImage round-trip
        self.assertEqual(word(0x94), 0x03E003E0)  # DrawOTag flat green rectangle rendered into VRAM
        self.assertEqual(word(0x98), 0)           # DrawSync == 0
        self.assertEqual(word(0x100), 0x00FFFFFF) # ClearOTagR terminator

    def test_direct_libpress_runs_with_mdec_disabled(self):
        """Direct libpress decodes multi-slice MDEC streams with chained double-buffer callbacks and mdec disabled."""
        a = Asm(BASE)
        for s in ("p_reset", "p_in", "p_out", "p_out_cb", "p_out_sync"):
            a.label(s); a.jr(RA); a.nop()

        # DecDCToutCallback: double-buffer chain like real STR players — arms next slice into alternate buffer
        # BEFORE reading the just-finished slice's first word.
        a.label("out_cb")
        a.addiu(SP, SP, -24); a.sw(RA, 20, SP); a.sw(S0, 16, SP)
        a.li(S0, DATA)
        a.lw(T0, 0x48, S0); a.nop()               # slice count so far (0, 1, 2)
        a.addiu(T1, T0, 1); a.sw(T1, 0x48, S0)
        a.bne(T0, ZERO, "cb_not_0"); a.nop()
        a.li(A0, DATA + 0x1200); a.li(A1, 128); a.jal("p_out"); a.nop()
        a.li(T2, DATA + 0x1000); a.lw(T3, 0, T2); a.nop(); a.sw(T3, 0x40, S0)
        a.j("cb_done"); a.nop()
        a.label("cb_not_0")
        a.li(T1, 1); a.bne(T0, T1, "cb_not_1"); a.nop()
        a.li(T2, DATA + 0x1200); a.lw(T3, 0, T2); a.nop(); a.sw(T3, 0x44, S0)
        a.j("cb_done"); a.nop()
        a.label("cb_not_1")
        a.li(T2, DATA + 0x1400); a.lw(T3, 0, T2); a.nop(); a.sw(T3, 0x4C, S0)
        a.label("cb_done")
        a.lw(S0, 16, SP); a.lw(RA, 20, SP); a.jr(RA); a.addiu(SP, SP, 24)

        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(A0, 0); a.jal("p_reset"); a.nop()
        a.li(A0, a.labels["out_cb"]); a.jal("p_out_cb"); a.nop()
        # 2-macroblock colored MDEC(1) stream: macroblock 0 bright (Y=+64), macroblock 1 dark (Y=-64)
        a.li(T2, DATA + 0x800)
        a.li(T0, 0x3800000C); a.sw(T0, 0, T2)
        a.li(T0, 0xFE000400); a.sw(T0, 4, T2); a.sw(T0, 8, T2)
        a.li(T0, 0xFE000440)
        for off in (12, 16, 20, 24):
            a.sw(T0, off, T2)
        a.li(T0, 0xFE000400); a.sw(T0, 28, T2); a.sw(T0, 32, T2)
        a.li(T0, 0xFE0007C0)
        for off in (36, 40, 44, 48):
            a.sw(T0, off, T2)
        a.li(A0, DATA + 0x800); a.li(A1, 2); a.jal("p_in"); a.nop()
        a.li(A0, DATA + 0x1000); a.li(A1, 128); a.jal("p_out"); a.nop()
        # Deferred DecDCTout armed BEFORE DecDCTin (1 macroblock, mode=0 -> STP=0)
        a.li(A0, DATA + 0x1400); a.li(A1, 128); a.jal("p_out"); a.nop()
        a.li(A0, 1); a.jal("p_out_sync"); a.nop(); a.sw(V0, 0x54, S0)
        a.li(T2, DATA + 0x900)
        a.li(T0, 0x38000006); a.sw(T0, 0, T2)
        a.li(T0, 0xFE000400); a.sw(T0, 4, T2); a.sw(T0, 8, T2)
        a.li(T0, 0xFE000420)
        for off in (12, 16, 20, 24):
            a.sw(T0, off, T2)
        a.li(A0, DATA + 0x900); a.li(A1, 0); a.jal("p_in"); a.nop()
        a.li(A0, 1); a.jal("p_out_sync"); a.nop(); a.sw(V0, 0x58, S0)
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        overrides = {
            "p_reset": "harness_press_reset",
            "p_in": "harness_press_in",
            "p_out": "harness_press_out",
            "p_out_cb": "harness_press_out_cb",
            "p_out_sync": "harness_press_out_sync",
        }
        stop, _, ram = self.run_program(
            a, "main", "direct-libpress", overrides=overrides, roots=["out_cb"],
            env={"HARNESS_DISABLE_DEVICE": "mdec"},
        )
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0x48), 3)                # all 3 out_cb invocations ran
        self.assertEqual(word(0x54), 1)                # deferred DecDCTout reported busy before DecDCTin
        self.assertEqual(word(0x58), 0)                # idle after DecDCTin fulfilled it
        p0, p1, p2 = word(0x40), word(0x44), word(0x4C)
        self.assertNotEqual(p0 & 0x8000, 0)            # STP bit15 set on mode=2
        self.assertNotEqual(p1 & 0x8000, 0)            # STP bit15 set on mode=2
        self.assertEqual(p2 & 0x8000, 0)               # STP bit15 clear on mode=0
        self.assertGreater(p0 & 0x1F, p1 & 0x1F)       # slice 0 (DC=+64) brighter than slice 1 (DC=-64)
        self.assertGreater(p2 & 0x1F, p1 & 0x1F)       # slice 2 (DC=+32) brighter than slice 1 (DC=-64)

    def test_direct_libspu_runs_with_spu_disabled(self):
        """Direct libspu uploads ADPCM, configures voice + reverb, keys on and mixes PCM with spu disabled."""
        a = Asm(BASE)
        stubs = ("s_init", "s_tsa", "s_write", "s_read", "s_done", "s_rev", "s_revp",
                 "s_revd", "s_revv", "s_key", "s_kon_attr", "s_kstat", "s_cattr")
        for s in stubs:
            a.label(s); a.jr(RA); a.nop()

        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        # SpuInit(0)
        a.li(A0, 0); a.jal("s_init"); a.nop()
        # SpuCommonAttr at DATA+0x00: mask=0x03 (MVOLL|MVOLR), mvol={0x3FFF, 0x3FFF}
        a.li(T0, 0x0003); a.sw(T0, 0x00, S0)
        a.li(T0, 0x3FFF); a.sh(T0, 0x04, S0); a.sh(T0, 0x06, S0)
        a.addu(A0, S0, ZERO); a.jal("s_cattr"); a.nop()
        # 16-byte looping ADPCM block at DATA+0x30: shift=0, filter=0, flags=0x06 (loop start+loop), loud nibbles
        a.li(T0, 0x77770600); a.sw(T0, 0x30, S0)
        a.li(T0, 0x77777777); a.sw(T0, 0x34, S0)
        a.li(T0, 0x99999999); a.sw(T0, 0x38, S0)
        a.li(T0, 0x99999999); a.sw(T0, 0x3C, S0)
        # SpuSetTransferStartAddr(0x1010) -> returns 0x1010
        a.li(A0, 0x1010); a.jal("s_tsa"); a.nop(); a.sw(V0, 0x100, S0)
        # SpuWrite(DATA+0x30, 16) -> returns 16; SpuRead back to DATA+0x40
        a.addiu(A0, S0, 0x30); a.li(A1, 16); a.jal("s_write"); a.nop(); a.sw(V0, 0x104, S0)
        a.li(A0, 0); a.jal("s_done"); a.nop(); a.sw(V0, 0x108, S0)
        a.addiu(A0, S0, 0x40); a.li(A1, 16); a.jal("s_read"); a.nop()
        # SpuReverbAttr at DATA+0x50: mask=0x07 (MODE|DEPTHL|DEPTHR), mode=0x101 (ROOM|CLEAR_WA), depth={0x2000,0x2000}
        a.li(T0, 0x0007); a.sw(T0, 0x50, S0)
        a.li(T0, 0x0101); a.sw(T0, 0x54, S0)
        a.li(T0, 0x2000); a.sh(T0, 0x58, S0); a.sh(T0, 0x5A, S0)
        a.addiu(A0, S0, 0x50); a.jal("s_revp"); a.nop(); a.sw(V0, 0x10C, S0)
        a.li(A0, 1); a.jal("s_rev"); a.nop(); a.sw(V0, 0x110, S0)
        a.li(A0, 1); a.li(A1, 1); a.jal("s_revv"); a.nop(); a.sw(V0, 0x114, S0)
        # SpuVoiceAttr at DATA+0x80: voice=1, mask=0x60093 (VOLL|VOLR|PITCH|ADDR|ADSR1|ADSR2)
        a.li(T0, 1); a.sw(T0, 0x80, S0)
        a.li(T0, 0x00060093); a.sw(T0, 0x84, S0)
        a.li(T0, 0x3FFF); a.sh(T0, 0x88, S0); a.sh(T0, 0x8A, S0)
        a.li(T0, 0x1000); a.sh(T0, 0x94, S0)
        a.li(T0, 0x1010); a.sw(T0, 0x9C, S0)
        a.li(T0, 0x00FF); a.sh(T0, 0xBA, S0)           # adsr1: instant attack, max sustain
        a.li(T0, 0x0000); a.sh(T0, 0xBC, S0)           # adsr2: hold sustain
        a.addiu(A0, S0, 0x80); a.jal("s_kon_attr"); a.nop()
        # Spin ~120,000 cycles (~156 SPU samples -> 4+ mix blocks) so SPU mixes voice 0
        a.li(T0, 20000)
        a.label("mix_wait")
        a.addiu(T0, T0, -1)
        a.bne(T0, ZERO, "mix_wait"); a.nop()
        # SpuGetAllKeysStatus(DATA+0x120) -> voice 0 must be 1 (SPU_ON), voice 1 must be 0 (SPU_OFF)
        a.addiu(A0, S0, 0x120); a.jal("s_kstat"); a.nop()
        # Key off voice 0
        a.li(A0, 0); a.li(A1, 1); a.jal("s_key"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        overrides = {
            "s_init": "harness_spu_init",
            "s_tsa": "harness_spu_set_tsa",
            "s_write": "harness_spu_write",
            "s_read": "harness_spu_read",
            "s_done": "harness_spu_is_done",
            "s_rev": "harness_spu_set_rev",
            "s_revp": "harness_spu_set_rev_param",
            "s_revd": "harness_spu_set_rev_depth",
            "s_revv": "harness_spu_set_rev_voice",
            "s_key": "harness_spu_set_key",
            "s_kon_attr": "harness_spu_key_on_attr",
            "s_kstat": "harness_spu_keys_status",
            "s_cattr": "harness_spu_common_attr",
        }
        sound_file = self.tmp / "direct-libspu.pcm"
        stop, _, ram = self.run_program(
            a, "main", "direct-libspu", overrides=overrides,
            env={"HARNESS_DISABLE_DEVICE": "spu", "HARNESS_SOUND": str(sound_file)},
        )
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0x100), 0x1010)          # transfer start addr
        self.assertEqual(word(0x104), 16)              # bytes written
        self.assertEqual(word(0x108), 1)               # transfer completed
        self.assertEqual(ram[0x40:0x50], ram[0x30:0x40])  # SpuWrite -> SpuRead round-trip
        self.assertEqual(word(0x10C), 0)               # SpuSetReverbModeParam ok
        self.assertEqual(word(0x110), 1)               # SpuSetReverb on
        self.assertEqual(word(0x114), 1)               # SpuSetReverbVoice mask
        self.assertEqual(ram[0x120], 1)                # voice 0 == SPU_ON
        self.assertEqual(ram[0x121], 0)                # voice 1 == SPU_OFF
        pcm = sound_file.read_bytes()
        self.assertGreaterEqual(len(pcm), 32 * 4)
        samples = [int.from_bytes(pcm[i:i + 2], "little", signed=True) for i in range(0, len(pcm), 2)]
        self.assertGreater(max(abs(s) for s in samples), 1000)

    def test_callback_dma_skip_with_dma_disabled(self):
        """libetc block_init/close/open and libcd install_handler skip DPCR/DICR when dma is disabled."""
        a = Asm(BASE)
        a.label("noop"); a.li(V0, 0); a.jr(RA); a.nop()
        a.label("b_next")  # pops block_init's 24-byte (s0, ra) frame
        a.lw(RA, 20, SP); a.lw(S0, 16, SP); a.li(V0, 0x1111); a.jr(RA); a.addiu(SP, SP, 24)
        for s in ("b_init", "b_close", "b_open", "c_inst"):
            a.label(s); a.jr(RA); a.nop()

        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        # Stubs
        a.li(T0, a.labels["noop"])
        for off in (0x50, 0x54, 0x6C):
            a.sw(T0, off, S0)
        a.li(T0, a.labels["b_next"]); a.sw(T0, 0x58, S0)
        # Non-DMA scratch targets for I_STAT/I_MASK, real DPCR/DICR for DMA slots
        a.li(T0, DATA + 0x100); a.sw(T0, 0x40, S0); a.sw(T0, 0x128, S0)
        a.li(T0, DATA + 0x104); a.sw(T0, 0x44, S0); a.sw(T0, 0x12C, S0)
        a.li(T0, 0x1F8010F0); a.sw(T0, 0x48, S0); a.sw(T0, 0x130, S0)
        a.li(T0, 0x1F8010F4); a.sw(T0, 0x15C, S0)
        # Run block_init -> returns 0x1111 from b_next without writing DPCR
        a.jal("b_init"); a.nop(); a.sw(V0, 0x110, S0)
        # Run block_close (with guard=1 at DATA+0x180) -> returns block without reading/writing DPCR
        a.li(T0, 1); a.sh(T0, 0x180, S0)
        a.jal("b_close"); a.nop(); a.sw(V0, 0x114, S0)
        # Run block_open (with guard=0 at DATA+0x160) -> returns block without writing DPCR
        a.jal("b_open"); a.nop(); a.sw(V0, 0x118, S0)
        # Run install_handler -> returns 0x5678 without writing DICR
        a.jal("c_inst"); a.nop(); a.sw(V0, 0x11C, S0)
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        overrides = {
            "b_init": "harness_etc_block_init",
            "b_close": "harness_etc_block_close",
            "b_open": "harness_etc_block_open",
            "c_inst": "harness_cd_install_handler",
        }
        stop, _, ram = self.run_program(
            a, "main", "dma-skip", overrides=overrides, roots=["noop", "b_next"],
            env={"HARNESS_DISABLE_DEVICE": "dma"},
        )
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0x110), 0x1111)
        self.assertEqual(word(0x114), DATA + 0x180)
        self.assertEqual(word(0x118), DATA + 0x160)
        self.assertEqual(word(0x11C), 0x5678)

    def test_bios_setmem_and_outdated_pad(self):
        """BIOS A(9Fh) SetMem, B(12h/13h) InitPad/StartPad, B(15h/16h) OutdatedPad."""
        a = Asm(BASE)
        a.label("setmem"); a.li(T2, 0xA0); a.jr(T2); a.li(T1, 0x9F)
        a.label("init_pad"); a.li(T2, 0xB0); a.jr(T2); a.li(T1, 0x12)
        a.label("start_pad"); a.li(T2, 0xB0); a.jr(T2); a.li(T1, 0x13)
        a.label("pad_init"); a.li(T2, 0xB0); a.jr(T2); a.li(T1, 0x15)
        a.label("pad_get"); a.li(T2, 0xB0); a.jr(T2); a.li(T1, 0x16)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(A0, 2); a.jal("setmem"); a.nop()
        a.li(A0, 0x20000001); a.li(A1, DATA + 0x100); a.li(A2, 0); a.li(A3, 0)
        a.jal("pad_init"); a.nop(); a.sw(V0, 0x104, S0)
        a.jal("pad_get"); a.nop(); a.sw(V0, 0x108, S0)
        a.li(A0, DATA + 0x110); a.li(A1, 34); a.li(A2, DATA + 0x140); a.li(A3, 34)
        a.jal("init_pad"); a.nop(); a.jal("start_pad"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(a, "main", "bios-pad-setmem")
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0x104), 2)
        self.assertEqual(word(0x100), 0xFFFFFFFF)
        self.assertEqual(word(0x108), 0xFFFFFFFF)
        self.assertEqual(list(ram[0x110:0x114]), [0x00, 0x41, 0xFF, 0xFF])
        self.assertEqual(list(ram[0x140:0x144]), [0xFF, 0xFF, 0xFF, 0xFF])

    def test_bios_strncat_and_patch_pad(self):
        """BIOS A(16h) strncat and libapi _patch_pad kernel hooks (B0Table[0x5B] + 0x884 / + 0x894)."""
        a = Asm(BASE)
        a.label("strncat"); a.li(T2, 0xA0); a.jr(T2); a.li(T1, 0x16)
        a.label("get_b0"); a.li(T2, 0xB0); a.jr(T2); a.li(T1, 0x57)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        # dest = "ab\0" at DATA+0x100, src = "cdef\0" at DATA+0x120
        a.li(T0, 0x00006261); a.sw(T0, 0x100, S0)
        a.li(T0, 0x66656463); a.sw(T0, 0x120, S0)
        a.sw(ZERO, 0x124, S0)
        a.addiu(A0, S0, 0x100); a.addiu(A1, S0, 0x120); a.li(A2, 2)
        a.jal("strncat"); a.nop()
        a.sw(V0, 0x140, S0)
        # Look up B0Table via B(57h) GetB0Table, read entry 0x5B, call +0x884 and +0x894
        a.jal("get_b0"); a.nop()
        a.lw(T0, 0x5B * 4, V0); a.nop()
        a.sw(T0, 0x150, S0)
        a.addiu(T9, T0, 0x884); a.jalr(T9); a.nop()
        a.lw(T0, 0x150, S0); a.nop()
        a.addiu(T9, T0, 0x894); a.jalr(T9); a.nop()
        a.li(T0, 0x12345678); a.sw(T0, 0x144, S0)
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(a, "main", "bios-strncat-patchpad")
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0x140), DATA + 0x100)
        self.assertEqual(ram[0x100:0x105], b"abcd\x00")
        self.assertEqual(word(0x144), 0x12345678)

    def test_bios_krom2rawadd(self):
        """BIOS B(51h) Krom2RawAdd returns BIOS ROM offsets for valid Shift-JIS codes and -1 otherwise."""
        a = Asm(BASE)
        a.label("krom"); a.li(T2, 0xB0); a.jr(T2); a.li(T1, 0x51)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.li(A0, 0x8140); a.jal("krom"); a.nop(); a.sw(V0, 0x100, S0)
        a.li(A0, 0x889F); a.jal("krom"); a.nop(); a.sw(V0, 0x104, S0)
        a.li(A0, 0x0041); a.jal("krom"); a.nop(); a.sw(V0, 0x108, S0)
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(a, "main", "bios-krom")
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0x100), 0xBFC66000)
        self.assertEqual(word(0x104), 0xBFC69D68)
        self.assertEqual(word(0x108), 0xFFFFFFFF)

    def test_gpu_interlace_480i_display_and_draw(self):
        """480i interlaced mode allows drawing into the single 480-line display buffer with dfe=0."""
        def body(a):
            a.lui(T0, 0x1F80)
            for cmd in (0x08000026, 0x05000000, 0x07040010):
                a.li(T1, cmd); a.sw(T1, 0x1814, T0)
            gp0(a, 0xE1000200, 0xE3000000, 0xE4000000 | (479 << 10) | 511, 0xE5000000)  # dfe=0
            gp0(a, 0x600000F8, (300 << 16) | 10, (16 << 16) | 16)  # solid red 16x16 at (10, 300)
            gpu_readback(a, 10, 300, 2, 1, 0x00)
        stop, _, ram = self.run_program(self.gpu_main(body), "main", "gpu-480i")
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0), 0x001F001F)

    def test_bios_strncpy_bcopy_qsort_calloc(self):
        """BIOS A(1Ah) strncpy, A(27h) bcopy, A(2Ch) memmove, A(2Dh) memcmp, A(31h) qsort, A(37h) calloc."""
        a = Asm(BASE)
        a.label("strncpy"); a.li(T2, 0xA0); a.jr(T2); a.li(T1, 0x1A)
        a.label("bcopy"); a.li(T2, 0xA0); a.jr(T2); a.li(T1, 0x27)
        a.label("memcmp"); a.li(T2, 0xA0); a.jr(T2); a.li(T1, 0x2D)
        a.label("qsort"); a.li(T2, 0xA0); a.jr(T2); a.li(T1, 0x31)
        a.label("calloc"); a.li(T2, 0xA0); a.jr(T2); a.li(T1, 0x37)
        a.label("init_heap"); a.li(T2, 0xA0); a.jr(T2); a.li(T1, 0x39)
        a.label("cmp_i32")
        a.lw(T0, 0, A0); a.lw(T1, 0, A1); a.nop()
        a.subu(V0, T0, T1); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        # strncpy("hi\0", n=6) pads trailing NULs
        a.li(T0, 0x00006968); a.sw(T0, 0x100, S0)
        a.li(T0, 0x58585858); a.sw(T0, 0x110, S0); a.sw(T0, 0x114, S0)
        a.addiu(A0, S0, 0x110); a.addiu(A1, S0, 0x100); a.li(A2, 6)
        a.jal("strncpy"); a.nop()
        # overlapping bcopy(DATA+0x120, DATA+0x122, 4) of "ABCD" -> "ABABCD"
        a.li(T0, 0x44434241); a.sw(T0, 0x120, S0)
        a.addiu(A0, S0, 0x120); a.addiu(A1, S0, 0x122); a.li(A2, 4)
        a.jal("bcopy"); a.nop()
        # qsort 4 words [30, 10, 40, 20] at DATA+0x140
        for i, v in enumerate((30, 10, 40, 20)):
            a.li(T0, v); a.sw(T0, 0x140 + 4 * i, S0)
        a.addiu(A0, S0, 0x140); a.li(A1, 4); a.li(A2, 4); a.li(A3, a.labels["cmp_i32"])
        a.jal("qsort"); a.nop()
        # InitHeap + calloc(4, 4)
        a.li(T0, 0xDEADBEEF); a.sw(T0, 0x180, S0); a.sw(T0, 0x184, S0)
        a.addiu(A0, S0, 0x180); a.li(A1, 0x80); a.jal("init_heap"); a.nop()
        a.li(A0, 4); a.li(A1, 4); a.jal("calloc"); a.nop()
        a.sw(V0, 0x160, S0)
        # memcmp equal -> 0
        a.addiu(A0, S0, 0x110); a.addiu(A1, S0, 0x100); a.li(A2, 3)
        a.jal("memcmp"); a.nop(); a.sw(V0, 0x164, S0)
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(a, "main", "bios-std", roots=["cmp_i32"])
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(ram[0x110:0x116], b"hi\x00\x00\x00\x00")
        self.assertEqual(ram[0x120:0x126], b"ABABCD")
        self.assertEqual([word(0x140 + 4 * i) for i in range(4)], [10, 20, 30, 40])
        self.assertEqual(word(0x160), DATA + 0x180)
        self.assertEqual(ram[0x180:0x190], bytes(16))
        self.assertEqual(word(0x164), 0)

    def test_cdda_cue_and_direct_read(self):
        """Multi-track CUE sheet parsing, GetTN/GetTD, direct CdRead, and Red Book CD-DA playback with cdrom disabled."""
        # Track 01: 10 data sectors; sector 2 carries magic payload at user-data offset 24
        t1 = bytearray(10 * 2352)
        t1[2 * 2352 + 24:2 * 2352 + 32] = b"TERASKAS"
        t1_path = self.tmp / "disc_t01.bin"
        t1_path.write_bytes(t1)
        # Track 02: 4 audio sectors (2 pregap + 2 loud PCM tone sectors)
        t2 = bytearray(4 * 2352)
        for sec in (2, 3):
            base = sec * 2352
            for i in range(588):
                s = 12000 if (i & 8) else -12000
                t2[base + 4 * i:base + 4 * i + 2] = s.to_bytes(2, "little", signed=True)
                t2[base + 4 * i + 2:base + 4 * i + 4] = s.to_bytes(2, "little", signed=True)
        t2_path = self.tmp / "disc_t02.bin"
        t2_path.write_bytes(t2)
        cue_path = self.tmp / "disc.cue"
        cue_path.write_text(
            'FILE "disc_t01.bin" BINARY\n'
            '  TRACK 01 MODE2/2352\n'
            '    INDEX 01 00:00:00\n'
            'FILE "disc_t02.bin" BINARY\n'
            '  TRACK 02 AUDIO\n'
            '    INDEX 00 00:00:00\n'
            '    INDEX 01 00:00:02\n',
            encoding="utf-8",
        )

        a = Asm(BASE)
        for s in ("cd_init", "cd_ctl", "cd_read", "cd_rsync"):
            a.label(s); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.jal("cd_init"); a.nop()
        # GetTN -> DATA+0x00 (expect [stat, 0x01, 0x02])
        a.li(A0, 0x13); a.li(A1, 0); a.addiu(A2, S0, 0x00); a.jal("cd_ctl"); a.nop()
        # GetTD(2) -> DATA+0x08 (track 2 INDEX 01 is at LBA 10+2=12, +150 = 162 -> 00:02:12 -> mm=00, ss=02)
        a.li(T0, 2); a.sb(T0, 0x04, S0)
        a.li(A0, 0x14); a.addiu(A1, S0, 0x04); a.addiu(A2, S0, 0x08); a.jal("cd_ctl"); a.nop()
        # Setloc(LBA 2 -> MSF 00:02:02) + CdRead(1, DATA+0x80, 0x80) + CdReadSync(0, 0)
        a.li(T0, 0x00020200); a.sw(T0, 0x10, S0)
        a.li(A0, 0x02); a.addiu(A1, S0, 0x10); a.li(A2, 0); a.jal("cd_ctl"); a.nop()
        a.li(A0, 1); a.addiu(A1, S0, 0x80); a.li(A2, 0x80); a.jal("cd_read"); a.nop()
        a.li(A0, 0); a.li(A1, 0); a.jal("cd_rsync"); a.nop()
        # Setloc(LBA 12 -> MSF 00:02:12 BCD = {0x00, 0x02, 0x12}) + Play
        a.li(T0, 0x00120200); a.sw(T0, 0x14, S0)
        a.li(A0, 0x03); a.addiu(A1, S0, 0x14); a.li(A2, 0); a.jal("cd_ctl"); a.nop()
        # Wait ~2 sectors (~950,000 cycles) so CD-DA feeds SPU and mixes audio
        a.li(T0, 180000)
        a.label("spin")
        a.addiu(T0, T0, -1)
        a.bne(T0, ZERO, "spin"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        sound_file = self.tmp / "cdda-direct.pcm"
        stop, _, ram = self.run_program(
            a, "main", "cdda-direct",
            overrides={
                "cd_init": "harness_cd_direct_init",
                "cd_ctl": "harness_cd_direct_control",
                "cd_read": "harness_cd_direct_read",
                "cd_rsync": "harness_cd_direct_read_sync",
            },
            env={
                "HARNESS_DISC": str(cue_path),
                "HARNESS_DISABLE_DEVICE": "cdrom",
                "HARNESS_SOUND": str(sound_file),
            },
        )
        self.assertEqual(stop, 5, self.last_stderr)
        self.assertEqual(list(ram[0x01:0x03]), [0x01, 0x02])
        self.assertEqual(list(ram[0x09:0x0B]), [0x00, 0x02])
        self.assertEqual(ram[0x80:0x88], b"TERASKAS")
        pcm = sound_file.read_bytes()
        samples = [int.from_bytes(pcm[i:i + 2], "little", signed=True) for i in range(0, len(pcm), 2)]
        self.assertGreater(max(abs(s) for s in samples), 2000)

    def test_gpu_hw_sink_records_uploads_fills_and_primitives(self):
        """psx_gpu_hw_sink receives reset, upload, fill, copy, and triangle/quad/line/rect callbacks with gpu disabled."""
        a = Asm(BASE)
        for s in ("g_reset", "g_putdraw", "g_load", "g_move", "g_clear", "g_drawprim", "hw_stats", "g_store"):
            a.label(s); a.jr(RA); a.nop()

        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        # ResetGraph(0)
        a.li(A0, 0); a.jal("g_reset"); a.nop()
        # DRAWENV at DATA+0x00: clip (0,0)-(320,240), tpage=0x0025 (abr=1), isbg=1
        a.sw(ZERO, 0x00, S0)
        a.li(T0, (240 << 16) | 320); a.sw(T0, 0x04, S0)
        a.sw(ZERO, 0x08, S0); a.sw(ZERO, 0x0C, S0); a.sw(ZERO, 0x10, S0)
        a.li(T0, 0x0025); a.sh(T0, 0x14, S0)
        a.li(T0, 1); a.sb(T0, 0x17, S0)                     # allow drawing into the display area
        a.li(T0, 1); a.sb(T0, 0x18, S0)
        a.addu(A0, S0, ZERO); a.jal("g_putdraw"); a.nop()
        # LoadImage 4x2 at (64,0) from DATA+0x60 + MoveImage to (128,0) + ClearImage
        a.li(T0, 64); a.sw(T0, 0x20, S0)
        a.li(T0, (2 << 16) | 4); a.sw(T0, 0x24, S0)
        a.addiu(A0, S0, 0x20); a.addiu(A1, S0, 0x60); a.jal("g_load"); a.nop()
        a.addiu(A0, S0, 0x20); a.li(A1, 128); a.li(A2, 0); a.jal("g_move"); a.nop()
        a.addiu(A0, S0, 0x20); a.li(A1, 10); a.li(A2, 20); a.li(A3, 30); a.jal("g_clear"); a.nop()
        # Quad (2 tris) + Line (2 tris) + Rect (2 tris) via DrawPrim = 6 triangles total
        a.li(T0, 0x05000000); a.sw(T0, 0x80, S0)              # 5-word flat quad (0x28)
        a.li(T0, 0x28FFFFFF); a.sw(T0, 0x84, S0)
        a.li(T0, (10 << 16) | 10); a.sw(T0, 0x88, S0)
        a.li(T0, (10 << 16) | 50); a.sw(T0, 0x8C, S0)
        a.li(T0, (50 << 16) | 10); a.sw(T0, 0x90, S0)
        a.li(T0, (50 << 16) | 50); a.sw(T0, 0x94, S0)
        a.addiu(A0, S0, 0x80); a.jal("g_drawprim"); a.nop()
        a.li(T0, 0x03000000); a.sw(T0, 0xA0, S0)              # 3-word line (0x40)
        a.li(T0, 0x4000FF00); a.sw(T0, 0xA4, S0)
        a.li(T0, (5 << 16) | 5); a.sw(T0, 0xA8, S0)
        a.li(T0, (15 << 16) | 25); a.sw(T0, 0xAC, S0)
        a.addiu(A0, S0, 0xA0); a.jal("g_drawprim"); a.nop()
        a.li(T0, 0x04000000); a.sw(T0, 0xB0, S0)              # 4-word textured semi-transparent rect (0x66)
        a.li(T0, 0x66808080); a.sw(T0, 0xB4, S0)
        a.li(T0, (20 << 16) | 30); a.sw(T0, 0xB8, S0)
        a.li(T0, 0x00000000); a.sw(T0, 0xBC, S0)
        a.li(T0, (12 << 16) | 16); a.sw(T0, 0xC0, S0)
        a.addiu(A0, S0, 0xB0); a.jal("g_drawprim"); a.nop()
        # Read back recorded sink stats to DATA+0x100
        a.addiu(A0, S0, 0x100); a.jal("hw_stats"); a.nop()
        # The hardware sink must leave StoreImage seeing the same pixels as the CPU renderer.
        a.li(T0, 0x02000000); a.sw(T0, 0x80, S0)
        a.li(T0, 0x680000FF); a.sw(T0, 0x84, S0)            # 1x1 red rectangle
        a.li(T0, (8 << 16) | 8); a.sw(T0, 0x88, S0)
        a.addiu(A0, S0, 0x80); a.jal("g_drawprim"); a.nop()
        a.li(T0, 0x00010001); a.sw(T0, 0x24, S0)
        for x, y, off in [(16, 16, 0x130), (5, 5, 0x134), (8, 8, 0x138)]:
            a.li(T0, (y << 16) | x); a.sw(T0, 0x20, S0)
            a.addiu(A0, S0, 0x20); a.addiu(A1, S0, off); a.jal("g_store"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        overrides = {
            "g_reset": "harness_gpu_direct_reset_graph",
            "g_putdraw": "harness_gpu_direct_put_draw_env",
            "g_load": "harness_gpu_direct_load_image",
            "g_move": "harness_gpu_direct_move_image",
            "g_clear": "harness_gpu_direct_clear_image",
            "g_drawprim": "harness_gpu_direct_draw_prim",
            "hw_stats": "harness_gpu_hw_stats",
            "g_store": "harness_gpu_direct_store_image",
        }
        stop, _, ram = self.run_program(
            a, "main", "gpu-hw-sink", overrides=overrides,
            env={"HARNESS_DISABLE_DEVICE": "gpu", "HARNESS_GPU_HW_PROBE": "1"},
        )
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual(word(0x100), 1)                      # on_reset
        self.assertEqual(word(0x104), 1)                      # on_vram_upload
        self.assertEqual(word(0x108), 2)                      # on_vram_fill (PutDrawEnv isbg + ClearImage)
        self.assertEqual(word(0x10C), 1)                      # on_vram_copy
        self.assertEqual(word(0x110), 6)                      # on_tri: 2 (quad) + 2 (line) + 2 (rect)
        self.assertEqual(word(0x114), (239 << 16) | 319)      # clip_x2=319, clip_y2=239
        self.assertEqual(word(0x118) & 0xFF, 0x25)            # tpage preserved
        self.assertEqual(word(0x11C), 0x7)                    # textured=1 | abe=1 | is_rect=1
        self.assertEqual(word(0x120), (32 << 16) | 46)        # rect bottom-right vertex (30+16, 20+12)
        self.assertEqual(word(0x130), 0x7FFF)                # white quad
        self.assertEqual(word(0x134), 0x03E0)                # green line
        self.assertEqual(word(0x138), 0x001F)                # red rectangle

    def test_bios_load_and_execute(self):
        """BIOS A(51h) LoadAndExecute stops cleanly with PSX_STOP_EXEC (7) and records the target path."""
        a = Asm(BASE)
        a.label("load_exec"); a.addiu(T2, ZERO, 0xA0); a.jr(T2); a.addiu(T1, ZERO, 0x51)
        a.label("main")
        a.li(S0, DATA)
        # Write "cdrom:\\TOP00.EXE;1\0" to DATA
        msg = b"cdrom:\\TOP00.EXE;1\x00\x00\x00"
        for off in range(0, len(msg), 4):
            w = int.from_bytes(msg[off:off + 4], "little")
            a.li(T0, w); a.sw(T0, off, S0)
        a.addu(A0, S0, ZERO)
        a.li(A1, 0x801FFFF0)
        a.li(A2, 0)
        a.jal("load_exec"); a.nop()
        a.jr(RA); a.nop()

        stop, _, _ = self.run_program(a, "main", "bios-loadexec")
        self.assertEqual(stop, 7, self.last_stderr)
        self.assertIn('LoadAndExecute("cdrom:\\TOP00.EXE;1", 801ffff0, 00000000)', self.last_stderr)

    def test_libcd_direct_sync_cb_and_split_get_sector(self):
        """CdControlF delivers CdSyncCallback(CdlComplete), and sequential CdGetSector calls advance the sector cursor."""
        # Build a 1-sector Mode 2 Form 1 disc image at LBA 0 (MSF 00:02:00) with recognizable payload 0xCAFEBABE.
        sec = bytearray(2352)
        sec[12:16] = bytes([0x00, 0x02, 0x00, 0x02])           # MSF 00:02:00, mode 2
        sec[24:28] = (0xCAFEBABE).to_bytes(4, "little")        # first payload word
        with tempfile.TemporaryDirectory() as tmp:
            disc = Path(tmp) / "test.bin"
            disc.write_bytes(bytes(sec) * 2)
            a = Asm(BASE)
            for name in ("cd_init", "cd_sync_cb", "cd_ctrl_f", "cd_ready", "cd_get_sec"):
                a.label(name); a.jr(RA); a.nop()
            a.label("my_sync_cb")
            a.li(T0, DATA); a.sw(A0, 0x100, T0); a.jr(RA); a.nop()
            a.label("main")
            a.addiu(SP, SP, -32); a.sw(RA, 28, SP); a.li(S0, DATA)
            a.jal("cd_init"); a.nop()
            a.la(A0, "my_sync_cb"); a.jal("cd_sync_cb"); a.nop()
            # CdlSetmode(0x20 = CdlModeSize1 -> 2340 B starting at raw[12])
            a.li(T0, 0x20); a.sb(T0, 0x10, S0)
            a.li(A0, 0x0E); a.addiu(A1, S0, 0x10); a.jal("cd_ctrl_f"); a.nop()
            # CdlSetloc(00:02:00) + CdlReadN
            a.li(T0, 0x00000200); a.sw(T0, 0x14, S0)
            a.li(A0, 0x02); a.addiu(A1, S0, 0x14); a.jal("cd_ctrl_f"); a.nop()
            a.li(A0, 0x06); a.addu(A1, ZERO, ZERO); a.jal("cd_ctrl_f"); a.nop()
            # Wait for sector ready, then split-read: 3 words (header) -> DATA+0x110, 4 words (payload) -> DATA+0x120
            a.addu(A0, ZERO, ZERO); a.addu(A1, ZERO, ZERO); a.jal("cd_ready"); a.nop()
            a.addiu(A0, S0, 0x110); a.li(A1, 3); a.jal("cd_get_sec"); a.nop()
            a.addiu(A0, S0, 0x120); a.li(A1, 4); a.jal("cd_get_sec"); a.nop()
            a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)
            overrides = {
                "cd_init": "harness_cd_direct_init",
                "cd_sync_cb": "harness_cd_direct_sync_cb",
                "cd_ctrl_f": "harness_cd_direct_control_f",
                "cd_ready": "harness_cd_direct_ready",
                "cd_get_sec": "harness_cd_direct_get_sector",
            }
            stop, _, ram = self.run_program(
                a, "main", "cd-direct-sync-split", overrides=overrides, roots=["my_sync_cb"],
                env={"HARNESS_DISC": str(disc), "HARNESS_DISABLE_DEVICE": "cdrom"},
            )
            self.assertEqual(stop, 5, self.last_stderr)
            word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
            self.assertEqual(word(0x100), 2)            # CdlComplete delivered to CdSyncCallback
            self.assertEqual(word(0x110), 0x02000200)   # raw[12..15]: MSF 00:02:00 + mode 2
            self.assertEqual(word(0x120), 0xCAFEBABE)   # raw[24..27]: payload advanced past 12-byte header

    def test_libgpu_direct_reset_graph_mode3_and_guest_env(self):
        """ResetGraph(3) preserves display enable, and psx_libgpu_direct_init_guest_env writes 1024x512 VRAM bounds."""
        a = Asm(BASE)
        for name in ("g_reset", "g_mask", "g_init_env", "g_stat"):
            a.label(name); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP); a.li(S0, DATA)
        # Cold reset (mode 0) -> display disabled (GPUSTAT bit 23 = 1)
        a.li(A0, 0); a.jal("g_reset"); a.nop()
        a.jal("g_stat"); a.nop(); a.sw(V0, 0x00, S0)
        # Enable display -> bit 23 = 0
        a.li(A0, 1); a.jal("g_mask"); a.nop()
        # Warm reset (mode 3) -> MUST preserve display enable (bit 23 = 0)
        a.li(A0, 3); a.jal("g_reset"); a.nop()
        a.jal("g_stat"); a.nop(); a.sw(V0, 0x04, S0)
        # Populate guest GPU_ENV header at DATA+0x20
        a.addiu(A0, S0, 0x20); a.jal("g_init_env"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)
        overrides = {
            "g_reset": "harness_gpu_direct_reset_graph",
            "g_mask": "harness_gpu_direct_set_disp_mask",
            "g_init_env": "harness_gpu_direct_init_env",
            "g_stat": "harness_gpu_direct_get_stat",
        }
        stop, _, ram = self.run_program(
            a, "main", "gpu-direct-mode3-env", overrides=overrides,
            env={"HARNESS_DISABLE_DEVICE": "gpu"},
        )
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertTrue(word(0x00) & (1 << 23))       # mode 0 blanks display
        self.assertFalse(word(0x04) & (1 << 23))      # mode 3 keeps display enabled
        self.assertEqual(ram[0x20:0x28], bytes([2, 1, 0, 0, 0x00, 0x04, 0x00, 0x02]))

    def test_libcd_direct_st_cd_interrupt_ingests_frame(self):
        """StCdInterrupt called via CdReadyCallback assembles an STR frame for StGetNext."""
        sec = bytearray(2352)
        sec[12:16] = bytes([0x00, 0x02, 0x00, 0x02])
        # STR header at raw[24..55]: id=0x0160, type=0x8001, sec_count=0, n_sectors=1, frame_no=1, payload=0xDEADBEEF
        sec[24:28] = (0x80010160).to_bytes(4, "little")
        sec[28:32] = (0x00010000).to_bytes(4, "little")
        sec[32:36] = (1).to_bytes(4, "little")
        sec[56:60] = (0xDEADBEEF).to_bytes(4, "little")
        with tempfile.TemporaryDirectory() as tmp:
            disc = Path(tmp) / "str.bin"
            disc.write_bytes(bytes(sec) * 2)
            a = Asm(BASE)
            for name in ("cd_init", "st_ring", "st_stream", "cd_ready_cb", "cd_ctrl", "cd_ready", "st_next", "st_intr"):
                a.label(name); a.jr(RA); a.nop()
            a.label("my_ready_cb")
            a.addiu(SP, SP, -16); a.sw(RA, 12, SP); a.jal("st_intr"); a.nop()
            a.lw(RA, 12, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 16)
            a.label("main")
            a.addiu(SP, SP, -32); a.sw(RA, 28, SP); a.li(S0, DATA)
            a.jal("cd_init"); a.nop()
            # Ring at DATA+0x1000, 4 sectors; stream mode 1, frames 1..0xFFFFFFFF
            a.addiu(A0, S0, 0x1000); a.li(A1, 4); a.jal("st_ring"); a.nop()
            a.li(A0, 1); a.li(A1, 1); a.li(A2, 0xFFFFFFFF); a.addu(A3, ZERO, ZERO); a.jal("st_stream"); a.nop()
            a.la(A0, "my_ready_cb"); a.jal("cd_ready_cb"); a.nop()
            # CdlSetloc(00:02:00) + CdlReadS (0x1B)
            a.li(T0, 0x00000200); a.sw(T0, 0x10, S0)
            a.li(A0, 0x02); a.addiu(A1, S0, 0x10); a.addu(A2, ZERO, ZERO); a.jal("cd_ctrl"); a.nop()
            a.li(A0, 0x1B); a.addu(A1, ZERO, ZERO); a.addu(A2, ZERO, ZERO); a.jal("cd_ctrl"); a.nop()
            # Poll StGetNext(&addr, &hdr) until the sector event fires my_ready_cb -> st_intr
            a.label("poll")
            a.addiu(A0, S0, 0x20); a.addiu(A1, S0, 0x24); a.jal("st_next"); a.nop()
            a.bne(V0, ZERO, "poll"); a.nop()
            a.sw(V0, 0x28, S0)
            # Load first payload word from *addr -> DATA+0x2C
            a.lw(T0, 0x20, S0); a.nop(); a.lw(T1, 0, T0); a.nop(); a.sw(T1, 0x2C, S0)
            a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)
            overrides = {
                "cd_init": "harness_cd_direct_init",
                "st_ring": "harness_cd_direct_st_set_ring",
                "st_stream": "harness_cd_direct_st_set_stream",
                "cd_ready_cb": "harness_cd_direct_data_cb",
                "cd_ctrl": "harness_cd_direct_control",
                "cd_ready": "harness_cd_direct_ready",
                "st_next": "harness_cd_direct_st_get_next",
                "st_intr": "harness_cd_direct_st_cd_interrupt",
            }
            stop, _, ram = self.run_program(
                a, "main", "cd-direct-st-intr", overrides=overrides, roots=["my_ready_cb"],
                env={"HARNESS_DISC": str(disc), "HARNESS_DISABLE_DEVICE": "cdrom"},
            )
            self.assertEqual(stop, 5, self.last_stderr)
            word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
            self.assertEqual(word(0x28), 0)            # StGetNext succeeded
            self.assertEqual(word(0x2C), 0xDEADBEEF)   # Frame payload ingested via StCdInterrupt

    def test_gte_widescreen_scales_x_and_preserves_nclip(self):
        """psx_gte_set_widescreen(3, 4) scales projected X around OFX by 3/4, keeps Y exact, preserves NCLIP sign."""
        a = Asm(BASE)
        a.label("set_ws"); a.jr(RA); a.nop()
        a.label("rtps_cnt"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        # Identity rotation matrix, zero translation, OFX=256<<16, OFY=120<<16, H=200
        gte_set(a, {
            0: (0 << 16) | (160 & 0xFFFF), 1: 200,      # V0 = (160, 0, 200) -> 4:3 (416,120), 16:9 (376,120)
            2: (80 << 16) | (0 & 0xFFFF), 3: 200,       # V1 = (0, 80, 200)  -> (256, 200)
            4: (0 << 16) | ((-160) & 0xFFFF), 5: 200,   # V2 = (-160, 0, 200)-> 4:3 (96,120), 16:9 (136,120)
        }, {
            0: 0x00001000, 1: 0x00000000, 2: 0x00001000, 3: 0x00000000, 4: 0x00001000,
            5: 0, 6: 0, 7: 0,
            24: 256 << 16, 25: 120 << 16, 26: 200,
        })
        a.jal("rtps_cnt"); a.nop()
        a.sw(V0, 0x00, S0)
        # 4:3 baseline RTPT + NCLIP
        a.gte(0x0280030)
        a.gte(0x1400006)
        a.swc2(12, 0x04, S0); a.swc2(13, 0x08, S0); a.swc2(14, 0x0C, S0); a.swc2(24, 0x10, S0)
        # Switch to 16:9 widescreen (3/4 X scale)
        a.li(A0, 3); a.li(A1, 4); a.jal("set_ws"); a.nop()
        a.sw(V0, 0x14, S0)
        a.gte(0x0280030)
        a.gte(0x1400006)
        a.swc2(12, 0x18, S0); a.swc2(13, 0x1C, S0); a.swc2(14, 0x20, S0); a.swc2(24, 0x24, S0)
        a.jal("rtps_cnt"); a.nop()
        a.sw(V0, 0x28, S0)
        # Restore 1/1
        a.li(A0, 1); a.li(A1, 1); a.jal("set_ws"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        stop, _, ram = self.run_program(a, "main", "gte-widescreen", overrides={
            "set_ws": "harness_gte_set_widescreen",
            "rtps_cnt": "harness_gte_rtps_count",
        })
        self.assertEqual(stop, 5, self.last_stderr)
        u32 = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        s32 = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        xy = lambda o: (int.from_bytes(ram[o:o + 2], "little", signed=True),  # noqa: E731
                        int.from_bytes(ram[o + 2:o + 4], "little", signed=True))
        self.assertEqual(u32(0x14), 1)
        self.assertEqual(xy(0x04), (416, 120))          # 4:3 V0
        self.assertEqual(xy(0x08), (256, 200))          # 4:3 V1
        self.assertEqual(xy(0x0C), (96, 120))           # 4:3 V2
        self.assertEqual(xy(0x18), (376, 120))          # 16:9 V0: 256 + 160*3/4 = 376, Y unchanged
        self.assertEqual(xy(0x1C), (256, 200))          # 16:9 V1: center X unchanged, Y unchanged
        self.assertEqual(xy(0x20), (136, 120))          # 16:9 V2: 256 - 160*3/4 = 136, Y unchanged
        self.assertGreater(s32(0x10), 0)
        self.assertGreater(s32(0x24), 0)                # NCLIP sign preserved
        self.assertEqual(u32(0x28) - u32(0x00), 6)      # 2 x RTPT = 6 vertex projections

    def test_mouse_input_and_game_frame_hook(self):
        """Mouse deltas accumulate, consume clears them, and psx_game_frame_hook runs on vblank."""
        a = Asm(BASE)
        a.label("setup_mouse"); a.jr(RA); a.nop()
        a.label("vsync"); a.jr(RA); a.nop()
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        a.li(S0, DATA)
        a.addiu(A0, S0, 0x40); a.jal("setup_mouse"); a.nop()
        a.sw(V0, 0x00, S0)
        # Wait one vblank using native VSync (layout at DATA+0x80)
        a.li(T0, 0); a.sw(T0, 0x80, S0)
        a.li(A0, 0); a.jal("vsync"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        stop, _, ram = self.run_program(a, "main", "mouse-hook", overrides={
            "setup_mouse": "harness_mouse_setup",
            "vsync": "harness_wait_one_vblank",
        })
        self.assertEqual(stop, 5, self.last_stderr)
        s32 = lambda o: int.from_bytes(ram[o:o + 4], "little", signed=True)  # noqa: E731
        self.assertEqual(s32(0x00), 3)                  # enabled=1 | invert_y=1
        self.assertGreaterEqual(s32(0x40), 1)           # vblank frame number
        self.assertEqual(s32(0x44), 1500)               # (12.5 + 2.5) * 100
        self.assertEqual(s32(0x48), -300)               # (-4.0 + 1.0) * 100
        self.assertEqual(s32(0x4C), 150)                # (1.0 + 0.5) * 100
        self.assertEqual(s32(0x50), 3)                  # LEFT | RIGHT

    def test_png_io_roundtrip_and_compressed_decode(self):
        """runtime/png_io.c writes valid RGBA PNGs (>64KB multi-block) and decodes compressed filtered PNGs."""
        import struct, zlib
        driver = self.tmp / "png_driver.c"
        driver.write_text(
            '#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n#include "png_io.h"\n'
            'int main(int argc, char **argv) {\n'
            '  if (argc == 4 && !strcmp(argv[1], "write")) {\n'
            '    uint32_t w = 256, h = 128;\n'
            '    uint8_t *buf = malloc((size_t)w * h * 4);\n'
            '    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {\n'
            '      uint8_t *p = buf + ((size_t)y * w + x) * 4;\n'
            '      p[0] = (uint8_t)(x * 7 + y * 13); p[1] = (uint8_t)(x * 3 ^ y * 5);\n'
            '      p[2] = (uint8_t)(y * 11); p[3] = ((x + y) % 17 == 0) ? 0 : 255;\n'
            '    }\n'
            '    if (psx_png_write_rgba(argv[2], buf, w, h) != 0) return 1;\n'
            '    uint8_t *got = NULL; uint32_t gw = 0, gh = 0;\n'
            '    if (psx_png_read_rgba(argv[2], &got, &gw, &gh) != 0) return 2;\n'
            '    int ok = (gw == w && gh == h && memcmp(buf, got, (size_t)w * h * 4) == 0);\n'
            '    free(got); free(buf);\n'
            '    if (!ok) return 3;\n'
            '    if (psx_png_read_rgba(argv[3], &got, &gw, &gh) != 0) return 4;\n'
            '    uint32_t sum = 0;\n'
            '    for (size_t i = 0; i < (size_t)gw * gh * 4; i++) sum = sum * 33u + got[i];\n'
            '    printf("%u %u %08x\\n", gw, gh, sum);\n'
            '    free(got); return 0;\n'
            '  }\n'
            '  return 9;\n'
            '}\n'
        )
        exe = self.tmp / f"png_driver{EXE}"
        subprocess.run([CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", *EXTRA_FLAGS,
                        "-I", str(ROOT / "runtime"), str(driver), str(ROOT / "runtime" / "png_io.c"),
                        "-o", str(exe)], check=True)
        # Build a compressed dynamic-Huffman PNG using all 5 scanline filters
        tw, th = 64, 48
        rows = [bytes(((x * 11 + y * 3) & 255, (x * 5 + y * 7) & 255, (x ^ y) & 255, (x * 13) & 255)[c]
                      for x in range(tw) for c in range(4)) for y in range(th)]
        expected = b"".join(rows)
        exp_sum = 0
        for b in expected:
            exp_sum = (exp_sum * 33 + b) & 0xFFFFFFFF
        raw = bytearray()
        prev = bytes(tw * 4)
        for y, row in enumerate(rows):
            ft = y % 5
            raw.append(ft)
            for x, v in enumerate(row):
                a = row[x - 4] if x >= 4 else 0
                b = prev[x]
                c = prev[x - 4] if x >= 4 else 0
                if ft == 0: raw.append(v)
                elif ft == 1: raw.append((v - a) & 0xFF)
                elif ft == 2: raw.append((v - b) & 0xFF)
                elif ft == 3: raw.append((v - ((a + b) >> 1)) & 0xFF)
                else:
                    p = a + b - c
                    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                    pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                    raw.append((v - pr) & 0xFF)
            prev = row
        def chunk(tag, data):
            return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
        z = zlib.compress(bytes(raw), 9)
        comp_png = self.tmp / "comp.png"
        comp_png.write_bytes(b"\x89PNG\r\n\x1a\n" +
                             chunk(b"IHDR", struct.pack(">IIBBBBB", tw, th, 8, 6, 0, 0, 0)) +
                             chunk(b"IDAT", z[:len(z) // 2]) + chunk(b"IDAT", z[len(z) // 2:]) +
                             chunk(b"IEND", b""))
        rt_png = self.tmp / "rt.png"
        out = subprocess.check_output([str(exe), "write", str(rt_png), str(comp_png)], text=True).strip()
        self.assertEqual(out, f"{tw} {th} {exp_sum:08x}")


if __name__ == "__main__":
    unittest.main()
