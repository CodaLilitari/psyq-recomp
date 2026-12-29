"""The runtime with the baseline's devices: interrupts through the BIOS's exception path, timers, DMA,
the controller port.

Programs are assembled here, recompiled, compiled with the runtime and tests/harness.c, and run;
the checks are on what they leave in RAM. Needs a C11 compiler (tests/cc.py).
"""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(HERE))

from asm import A0, A1, A2, A3, GP, RA, S0, S2, SP, T0, T1, T2, T3, T9, V0, V1, ZERO, Asm  # noqa: E402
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
                    overrides: dict[str, str] | None = None, hooks: dict[str, str] | None = None,
                    roots: list[str] | None = None, window: int = 512) -> tuple[int, list[int], bytes]:
        code = a.assemble()
        image = analysis.Image(BASE, code)
        starts = {a.labels[entry]} | {a.labels[r] for r in roots or []} | {a.labels[k] for k in overrides or {}}
        program = analysis.analyse(image, starts, use_pointers=False)
        options = emit.Options(overrides={a.labels[k]: v for k, v in (overrides or {}).items()},
                               hooks={a.labels[k]: v for k, v in (hooks or {}).items()})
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
                                 str(window), hex(a.labels[entry])], capture_output=True, text=True,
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

    NATIVES = {
        "ResetCallback": "harness_etc_reset_callback", "StopCallback": "harness_etc_stop_callback",
        "RestartCallback": "harness_etc_restart_callback", "CheckCallback": "harness_etc_check_callback",
        "InterruptCallback": "harness_etc_interrupt_callback", "DMACallback": "harness_etc_dma_callback",
        "VSyncCallback": "harness_etc_vsync_callback", "VSyncCallbacks": "harness_etc_vsync_callbacks",
        "GetIntrMask": "harness_etc_get_intr_mask", "SetIntrMask": "harness_etc_set_intr_mask",
        "VSync": "harness_etc_vsync", "SetRCnt": "harness_api_set_rcnt", "GetRCnt": "harness_api_get_rcnt",
        "StartRCnt": "harness_api_start_rcnt", "StopRCnt": "harness_api_stop_rcnt",
        "ResetRCnt": "harness_api_reset_rcnt", "frames": "harness_frames", "timer_mode": "harness_timer_mode",
        "CdInit": "harness_cd_direct_init", "CdControl": "harness_cd_direct_control",
        "CdRead2": "harness_cd_direct_stream_start", "StSetRing": "harness_cd_direct_st_set_ring",
        "StClearRing": "harness_cd_direct_st_clear_ring", "StSetStream": "harness_cd_direct_st_set_stream",
        "StSetMask": "harness_cd_direct_st_set_mask", "StGetNext": "harness_cd_direct_st_get_next",
        "StFreeRing": "harness_cd_direct_st_free_ring",
    }
    GAME_GP = 0x80123450

    def native_calls(self, name: str, calls: list, disable: str | None, bios: dict | None = None, env: dict | None = None):
        """Make `calls` in order from guest code: (function, a0, a1, a2, a3, stack), each answer kept. An argument
        "cb1" to "cb3" is a callback that logs (its number, sp, gp, CheckCallback) and then spoils every
        caller-saved register. ("spin", n) loops in guest code until n callbacks have run, and answers 1 if
        its registers survived them. ("text", address, string) and ("poke", address, words...) write memory and
        ("peek", address) answers the word there. Returns the answers and the log."""
        a = Asm(BASE)
        for label in self.NATIVES:
            a.label(label); a.jr(RA); a.nop()
        for label, (vector, number) in (bios or {}).items():
            bios_stub(a, label, vector, number)
        for n in (1, 2, 3):
            a.label(f"cb{n}")
            a.addiu(SP, SP, -24); a.sw(RA, 16, SP); a.sw(S0, 20, SP)
            a.li(T0, DATA); a.lw(T1, 0, T0); a.nop(); a.sll(S0, T1, 4); a.addu(S0, S0, T0)
            a.addiu(T1, T1, 1); a.sw(T1, 0, T0)
            a.addiu(T2, ZERO, n); a.sw(T2, 0x10, S0); a.sw(SP, 0x14, S0); a.sw(GP, 0x18, S0)
            a.jal("CheckCallback"); a.nop(); a.sw(V0, 0x1C, S0)
            a.lw(RA, 16, SP); a.lw(S0, 20, SP)
            for r in (V0, V1, A0, A1, A2, A3, T0, T1, T2, T3, T9): a.li(r, 0xBAD0BAD0)
            a.mult(T1, T2)
            a.jr(RA); a.addiu(SP, SP, 24)
        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP); a.li(GP, self.GAME_GP); a.li(S0, DATA)
        for i, (function, *args) in enumerate(calls):
            if function == "spin":
                a.li(V1, 0x1234567); a.li(T3, 0x7654321); a.li(T2, 3); a.mult(V1, T2); a.li(A3, 77)
                a.label(f"spin{i}")
                a.lw(T1, 0, S0); a.nop(); a.sltiu(T1, T1, args[0]); a.bne(T1, ZERO, f"spin{i}"); a.nop()
                a.mflo(T1); a.subu(T1, T1, V1); a.subu(T1, T1, V1); a.subu(T1, T1, V1)   # LO == 3 * V1
                a.li(T0, 0x7654321); a.xor(T0, T0, T3); a.or_(T1, T1, T0)
                a.addiu(T0, A3, -77); a.or_(T1, T1, T0); a.addiu(T0, T2, -3); a.or_(T1, T1, T0)
                a.sltiu(V0, T1, 1)
            elif function == "text":
                a.li(T0, args[0])
                for k, byte in enumerate(args[1].encode() + b"\0"):
                    a.addiu(T1, ZERO, byte); a.sb(T1, k, T0)
            elif function in ("poke", "peek"):
                a.li(T0, args[0])
                for k, value in enumerate(args[1:]):
                    a.li(T1, value & 0xFFFFFFFF); a.sw(T1, 4 * k, T0)
                a.lw(V0, 0, T0); a.nop()
            else:
                args = [a.labels[v] if isinstance(v, str) else v & 0xFFFFFFFF for v in args]
                for v in args[4:]:
                    a.li(T0, v); a.sw(T0, 16, SP)
                for r, v in zip((A0, A1, A2, A3), args):
                    a.li(r, v)
                a.jal(function); a.nop()
            a.sw(V0, 0x100 + 4 * i, S0)
        a.lw(RA, 28, SP); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(a, "main", name, overrides=self.NATIVES, roots=["cb1", "cb2", "cb3"],
                                        window=max(512, 0x100 + 4 * len(calls)),
                                        env={**(env or {}), **({"HARNESS_DISABLE_DEVICE": disable} if disable else {})})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")       # noqa: E731
        log = [tuple(word(0x10 + 16 * k + 4 * j) for j in range(4)) for k in range(min(word(0), 15))]
        return [word(0x100 + 4 * i) for i in range(len(calls))], log, a.labels

    def test_native_libetc_callbacks_and_vsync(self):
        """Callbacks run in slot order at each vblank, on the kernel's stack with the game's gp, and VSync counts
        vblanks, with the interrupt, DMA, timer and GPU registers all switched off."""
        calls = [("ResetCallback",), ("ResetCallback",), ("GetIntrMask",),
                 ("VSyncCallback", "cb1"), ("VSyncCallback", "cb2"),                  # answers the one it replaces
                 ("VSyncCallbacks", 7, "cb3"), ("VSyncCallbacks", 0, "cb1"), ("VSyncCallbacks", 8, "cb1"),
                 ("CheckCallback",), ("VSync", -1), ("VSync", 0), ("VSync", -1), ("frames",),
                 ("VSyncCallbacks", 7, 0), ("VSyncCallbacks", 0, 0),
                 ("VSync", 3), ("VSync", -1), ("VSync", 2), ("VSync", -1), ("spin", 9),
                 ("VSyncCallback", 0), ("VSync", 0), ("VSync", 1), ("frames",)]
        out, log, labels = self.native_calls("etc-callbacks", calls, "irq,dma,timers,gpu")
        self.assertEqual(out[:3], [1, 0, 0x009])                      # set up once; vblank and DMA enabled
        self.assertEqual(out[3:8], [0, labels["cb1"], 0, 0, 0])
        self.assertEqual(out[8:13], [0, 0, 0, 1, 1])                  # one vblank waited for
        self.assertEqual([entry[0] for entry in log[:3]], [1, 2, 3])  # slot 0, VSyncCallback's, slot 7
        self.assertEqual(out[13:15], [labels["cb3"], labels["cb1"]])
        self.assertEqual((out[16], out[18]), (4, 6))                  # three vblanks after the wait, then two
        self.assertEqual(out[19], 1)                                  # an interrupted loop keeps its registers
        self.assertEqual(out[20], labels["cb2"])
        self.assertEqual([entry[0] for entry in log], [1, 2, 3, 2, 2, 2, 2, 2, 2])   # none after it was removed
        for _, sp, gp, inside in log:
            self.assertEqual((sp, gp, inside), (0x8000EFF0 - 24, self.GAME_GP, 1))
        self.assertGreater(out[21], 0)                                # scanlines since the wait before the loop
        self.assertLess(out[22], 3)                                   # VSync(1): almost none since the last one
        self.assertEqual(out[23], 8)

    def test_native_libetc_stop_restart_and_masks(self):
        """StopCallback holds every callback until RestartCallback; the masks answer what they replace."""
        calls = [("ResetCallback",), ("VSyncCallback", "cb1"), ("VSync", 0),
                 ("StopCallback",), ("GetIntrMask",), ("VSync", 0), ("VSync", 0),
                 ("RestartCallback",), ("VSync", 0),
                 ("InterruptCallback", 9, "cb2"), ("GetIntrMask",), ("InterruptCallback", 9, 0), ("GetIntrMask",),
                 ("InterruptCallback", 11, "cb2"), ("SetIntrMask", 0), ("VSync", 0), ("SetIntrMask", 9),
                 ("VSync", 0), ("VSync", -1)]
        out, log, labels = self.native_calls("etc-stop", calls, "irq,dma,timers,gpu")
        self.assertEqual((out[3], out[4], out[7]), (1, 0, 1))
        self.assertEqual(out[9:14], [0, 0x209, labels["cb2"], 0x009, 0])
        self.assertEqual((out[14], out[16]), (0x009, 0))
        # vblanks 1, 4, then 5 held by the mask until SetIntrMask lets it through, then 6
        self.assertEqual([entry[0] for entry in log], [1, 1, 1, 1])
        self.assertEqual(out[18], 6)

    def test_native_libetc_while_stopped(self):
        """Between StopCallback and RestartCallback, as Ehrgeiz's library answers (OpenEhrgeiz's probes/stop.txt)."""
        calls = [("RestartCallback",), ("ResetCallback",), ("InterruptCallback", 9, "cb2"), ("StopCallback",), ("StopCallback",),
                 ("SetIntrMask", 0x41), ("GetIntrMask",), ("InterruptCallback", 9, 0), ("VSyncCallback", "cb1"),
                 ("RestartCallback",), ("RestartCallback",), ("GetIntrMask",), ("VSync", 0),
                 ("StopCallback",), ("ResetCallback",), ("GetIntrMask",), ("VSyncCallback", 0), ("InterruptCallback", 9, 0)]
        out, log, labels = self.native_calls("etc-stopped", calls, "irq,dma,timers,gpu")
        self.assertEqual(out[:7], [0, 1, 0, 1, 0, 0, 0x41])
        self.assertEqual(out[7:9], [labels["cb2"], 0])                # told, but not changed; the vblank's was set
        self.assertEqual(out[9:12], [1, 0, 0x209])                    # the mask of before, not the one set meanwhile
        self.assertEqual([entry[0] for entry in log], [1])
        self.assertEqual(out[13:], [1, 1, 0x009, 0, 0])               # started afresh, with no callbacks

    def test_native_libetc_dma_callback_on_the_baseline(self):
        """With the DMA model on, a transfer's end reaches the callback set for its channel, and only that one."""
        for channel, expected in ((6, [2]), (2, [])):
            a = [("ResetCallback",), ("DMACallback", channel, "cb2"), ("clear_table", DATA + 0x1F0, 4), ("VSync", 0),
                 ("DMACallback", channel, 0), ("clear_table", DATA + 0x1F0, 4), ("VSync", 0)]
            Runtime.NATIVES["clear_table"] = "harness_start_otc"
            try:
                out, log, labels = self.native_calls(f"etc-dma{channel}", a, "irq,timers")
            finally:
                del Runtime.NATIVES["clear_table"]
            self.assertEqual([entry[0] for entry in log], expected)
            self.assertEqual((out[1], out[4]), (0, labels["cb2"]))

    def test_native_root_counters(self):
        """SetRCnt's modes as the library sets them, the answers per counter, and a repeating timer event,
        with the timer and interrupt registers switched off."""
        calls, modes = [("ResetCallback",)], []
        for n, flags, mode in ((0, 0x0000, 0x148), (0, 0x0001, 0x048), (0, 0x1010, 0x159), (1, 0x0011, 0x049),
                               (1, 0x2000, 0x148), (2, 0x1000, 0x258), (2, 0x1010, 0x258), (2, 0x0001, 0x048)):
            calls += [("SetRCnt", 0xF2000000 | n, 0x1234, flags), ("timer_mode", n)]
            modes += [1, mode]
        out, _, _ = self.native_calls("rcnt-modes", calls, "irq,timers")
        self.assertEqual(out[1:], modes)
        calls = [("ResetCallback",), ("SetRCnt", 0xF2000003, 1, 0), ("StartRCnt", 0xF2000003), ("StopRCnt", 0xF2000003),
                 ("GetRCnt", 0xF2000003), ("ResetRCnt", 0xF2000003), ("StartRCnt", 0xF2000000), ("GetIntrMask",),
                 ("StopRCnt", 0xF2000000), ("GetIntrMask",)]
        out, _, _ = self.native_calls("rcnt-answers", calls, "irq,timers")
        self.assertEqual(out[1:], [0, 0, 1, 0, 0, 1, 0x018, 1, 0x008])    # the vblank counter only starts and stops
        # 120 times a second: SetRCnt(2, 35280, interrupt) and an event with a handler, as games run their sound
        calls = [("ResetCallback",), ("SetRCnt", 0xF2000002, 35280, 0x1000), ("StartRCnt", 0xF2000002),
                 ("OpenEvent", 0xF2000002, 2, 0x1000, "cb3"), ("EnableEvent", 0xF1000000),
                 ("VSync", 0), ("VSync", 4), ("StopRCnt", 0xF2000002), ("VSync", 3), ("GetRCnt", 0xF2000002)]
        out, log, _ = self.native_calls("rcnt-event", calls, "irq,timers",
                                        bios={"OpenEvent": (0xB0, 0x08), "EnableEvent": (0xB0, 0x0C)})
        self.assertEqual({entry[0] for entry in log}, {3})
        self.assertIn(len(log), (9, 10))                              # two a frame for five frames, less a partial
        self.assertLess(out[9], 35281)

    def test_bios_wait_event(self):
        """WaitEvent on an enabled event runs the clock until an interrupt delivers it, and takes it; on a disabled
        or closed event it answers 0 at once; on one nothing will ever deliver, the run stops and says which."""
        bios = {"OpenEvent": (0xB0, 0x08), "CloseEvent": (0xB0, 0x09), "WaitEvent": (0xB0, 0x0A), "TestEvent": (0xB0, 0x0B),
                "EnableEvent": (0xB0, 0x0C), "DisableEvent": (0xB0, 0x0D)}
        event = 0xF1000000
        calls = [("ResetCallback",), ("SetRCnt", 0xF2000002, 35280, 0x1000), ("StartRCnt", 0xF2000002),    # 120 a second
                 ("OpenEvent", 0xF2000002, 2, 0x2000, 0), ("WaitEvent", event), ("EnableEvent", event), ("frames",),
                 ("WaitEvent", event), ("TestEvent", event), *[("WaitEvent", event)] * 7, ("frames",),
                 ("DisableEvent", event), ("WaitEvent", event), ("CloseEvent", event), ("WaitEvent", event)]
        out, _, _ = self.native_calls("wait-event", calls, None, bios=bios)
        self.assertEqual(out[3:6], [event, 0, 1])
        self.assertEqual(out[7:9], [1, 0])                             # delivered once, and taken
        self.assertEqual(out[9:16], [1] * 7)
        self.assertIn(out[16] - out[6], (3, 4))                        # eight at 120 a second: four frames
        self.assertEqual(out[17:], [1, 0, 1, 0])
        a = Asm(BASE)
        for name in ("OpenEvent", "EnableEvent", "WaitEvent"):
            bios_stub(a, name, *bios[name])
        a.label("main")
        a.li(A0, 0xF0000009); a.addiu(A1, ZERO, 0x20); a.li(A2, 0x2000); a.jal("OpenEvent"); a.move(A3, ZERO)
        a.move(S0, V0); a.jal("EnableEvent"); a.move(A0, S0); a.jal("WaitEvent"); a.move(A0, S0)
        stop, _, _ = self.run_program(a, "main", "wait-event-never")
        self.assertEqual(stop, 1, self.last_stderr)
        self.assertIn("WaitEvent(f1000000) on class f0000009", self.last_stderr + self.last_trace)

    def test_bios_timer_functions(self):
        """B(02h) to B(06h), as psx-spx describes them; the mode comes from flag bits 4, 0 and 12."""
        bios = {"init_timer": (0xB0, 0x02), "get_timer": (0xB0, 0x03), "enable_timer_irq": (0xB0, 0x04),
                "disable_timer_irq": (0xB0, 0x05), "restart_timer": (0xB0, 0x06)}
        calls = [("ResetCallback",), ("init_timer", 1, 0x4000, 0x1010), ("timer_mode", 1), ("init_timer", 0, 0x4000, 1),
                 ("timer_mode", 0), ("init_timer", 3, 1, 0), ("enable_timer_irq", 1), ("GetIntrMask",),
                 ("disable_timer_irq", 1), ("GetIntrMask",), ("VSync", 0), ("get_timer", 1), ("restart_timer", 1),
                 ("get_timer", 1), ("restart_timer", 3), ("get_timer", 3), ("enable_timer_irq", 3)]
        out, _, _ = self.native_calls("bios-timers", calls, "irq,timers", bios=bios)
        self.assertEqual(out[1:11], [1, 0x159, 1, 0x048, 0, 1, 0x029, 1, 0x009, out[10]])
        self.assertGreater(out[11], 200)                              # hblanks: most of a frame has passed
        self.assertEqual((out[12], out[14], out[15], out[16]), (1, 0, 0, 0))
        self.assertLess(out[13], 3)

    def test_bios_card_events(self):
        """A non-blocking card file answers 0 for "started" and ends with the file's and SwCARD's events; a format
        ends with HwCARD's (what PSY-Q's libmcrd waits for)."""
        card = self.tmp / "events.mcd"
        card.unlink(missing_ok=True)
        bios = {"OpenEvent": (0xB0, 0x08), "EnableEvent": (0xB0, 0x0C), "FileOpen": (0xB0, 0x32), "FileSeek": (0xB0, 0x33),
                "FileRead": (0xB0, 0x34), "FileWrite": (0xB0, 0x35), "FileClose": (0xB0, 0x36),
                "FormatDevice": (0xB0, 0x41), "InitCard": (0xB0, 0x4A), "StartCard": (0xB0, 0x4B)}
        name = DATA + 0x400
        calls = [("ResetCallback",), ("text", name, "bu00:TEST"), ("text", name + 32, "bu00:"),
                 ("OpenEvent", 0, 4, 0x1000, "cb1"), ("EnableEvent", 0xF1000000),
                 ("OpenEvent", 0xF4000001, 4, 0x1000, "cb2"), ("EnableEvent", 0xF1000001),
                 ("OpenEvent", 0xF0000011, 4, 0x1000, "cb3"), ("EnableEvent", 0xF1000002),
                 ("InitCard", 1), ("StartCard",), ("FileOpen", name, 0x00010200), ("FileClose", 0),
                 ("FileOpen", name, 0x8002), ("FileWrite", 0, name, 128), ("VSync", 2),
                 ("FileSeek", 0, 0, 0), ("FileRead", 0, name + 0x200, 128), ("VSync", 2), ("FileClose", 0),
                 ("FileOpen", name, 0x0001), ("FileRead", 0, name + 0x300, 128), ("VSync", 2), ("FileClose", 0),
                 ("FormatDevice", name + 32), ("VSync", 2)]
        out, log, _ = self.native_calls("card-events", calls, None, bios=bios, env={"HARNESS_CARD": str(card)})
        self.assertEqual(out[11:16], [0, 0, 0, 0, out[15]])           # file 0 made, closed, opened; a write started
        self.assertEqual((out[17], out[21], out[24]), (0, 128, 1))    # a read started; a blocking one done; formatted
        self.assertEqual([entry[0] for entry in log], [1, 2, 1, 2, 3])

    def test_native_libgpu_clears_and_environments(self):
        """A clear covers exactly its rectangle, clipped to VRAM, whatever the mask settings; GetDispEnv answers 20
        bytes; the display range is the original's for each width (measured with tools/compare_calls.py)."""
        names = ("clear_image", "clear_image2", "store_image", "put_disp_env", "get_disp_env", "draw_prim")
        extra = {n: f"harness_gpu_direct_{n}" for n in names} | {"range": "harness_gpu_display_control", "mode": "harness_gpu_draw_mode"}
        extra["vram"] = "harness_gpu_peek"
        rect, pixels, env = DATA + 0x400, DATA + 0x500, DATA + 0x600
        xy = lambda x, y: (x & 0xFFFF) | ((y & 0xFFFF) << 16)                              # noqa: E731
        calls, at = [("ResetCallback",)], {}

        def add(name, *more):
            """Append calls, and remember where the answers of the last len(more) of them start."""
            at[name] = len(calls)
            calls.extend(more)

        def show(x, y):                                                                  # 16 pixels of VRAM, as 8 words
            calls.extend([("poke", rect, xy(x, y), xy(16, 1)), ("store_image", rect, pixels)])
            add((x, y), *[("peek", pixels + 4 * k) for k in range(8)])

        add("mask bits on", ("poke", DATA + 0x700, 0x01FFFFFF, 0xE6000003), ("draw_prim", DATA + 0x700))
        add("red", ("poke", rect, xy(5, 7), xy(10, 2)), ("clear_image", rect, 0xFF, 0, 0))
        add("observed", ("vram", 5, 7), ("vram", 1029, 519), ("vram", 15, 7))
        show(0, 7); show(0, 9)
        add("blue", ("poke", rect, xy(1020, 511), xy(16, 4)), ("clear_image2", rect, 0, 0, 0xFF))
        add("mode", ("mode",))
        show(1008, 511); show(0, 511); show(1008, 0)
        add("env", ("poke", env, xy(16, 256), xy(320, 240), 0, 0, 0), ("put_disp_env", env))
        add("start", ("range", 5), ("range", 6), ("range", 7))
        add("sentinel", ("poke", env, *[0xEEEEEEEE] * 6), ("get_disp_env", env))
        add("got", *[("peek", env + 4 * k) for k in range(6)])
        ranges = {(256, 0): (590, 3150, 16, 256), (368, 0): (539, 3227, 16, 256), (512, 0): (615, 3175, 16, 256),
                  (640, 0): (620, 3180, 16, 256), (320, xy(10, 8)): (680, 3240, 24, 258),
                  (320, xy(-40, -40)): (500, 2840, 16, 216), (320, xy(400, 300)): (3250, 3290, 257, 258)}
        for width, screen in ranges:
            calls.extend([("poke", env, 0, xy(width, 240), screen, 0, 0), ("put_disp_env", env)])
            add((width, screen, "range"), ("range", 6), ("range", 7))
        old = dict(Runtime.NATIVES)
        Runtime.NATIVES.update(extra)
        try:
            out, _, _ = self.native_calls("libgpu", calls, "irq,dma,timers,gpu")
        finally:
            Runtime.NATIVES.clear()
            Runtime.NATIVES.update(old)
        row = lambda where: [h for w in out[at[where]:at[where] + 8] for h in (w & 0xFFFF, w >> 16)]   # noqa: E731
        self.assertEqual(row((0, 7)), [0] * 5 + [0x001F] * 10 + [0])
        self.assertEqual(out[at["observed"]:at["observed"] + 3], [0x1F, 0x1F, 0])
        self.assertEqual(row((0, 9)), [0] * 16)
        self.assertEqual(out[at["mode"]], 0x400)                      # drawing to the display allowed, mask bits off
        self.assertEqual(row((1008, 511)), [0] * 12 + [0x7C00] * 4)
        self.assertEqual((row((0, 511)), row((1008, 0))), ([0] * 16, [0] * 16))          # and no further round
        self.assertEqual(out[at["start"]:at["start"] + 3], [256 << 10 | 16, 3160 << 12 | 600, 256 << 10 | 16])
        self.assertEqual(out[at["got"]:at["got"] + 6], [xy(16, 256), xy(320, 240), 0, 0, 0, 0xEEEEEEEE])
        for key, (left, right, top, bottom) in ranges.items():
            with self.subTest(width=key[0], screen=hex(key[1])):
                where = at[(*key, "range")]
                self.assertEqual(out[where:where + 2], [right << 12 | left, bottom << 10 | top])

    def test_native_libspu_pitch_and_reverb(self):
        """A pitch worked out from notes is the equal-tempered one; a new reverb mode starts at depth 0; a delay and a
        feedback set apart both stay."""
        attr, reverb, reg = DATA + 0x400, DATA + 0x480, lambda r: ("register", r)
        extra = {"set_voice": "harness_spu_voice_attr", "reverb_mode": "harness_spu_set_rev_param",
                 "register": "harness_spu_register"}
        calls = [("ResetCallback",)]
        notes = ((0x3C00, 0x3C00, 0x1000), (0x3C40, 0x3C00, 0x1078), (0x3C40, 0x3D00, 0x1173), (0x3C00, 0x3C01, 0x1002),
                 (0x3C00, 0x4800, 0x2000), (0x3C00, 0x3000, 0x0800), (0x3C00, 0x5400, 0x3FFF), (0x4500, 0x0000, 0x004C))
        for center, note, _ in notes:
            calls += [("poke", attr, 1, 0x60, 0, 0, 0, note << 16, center), ("set_voice", attr), reg(4)]
        calls += [("poke", reverb, 7, 4, 0x20003000, 0, 0), ("reverb_mode", reverb), reg(0x184), reg(0x1C0),
                  ("poke", reverb, 6, 4, 0x20003000, 0, 0), ("reverb_mode", reverb), reg(0x184), reg(0x186),
                  ("poke", reverb, 9, 7, 0, 64, 0), ("reverb_mode", reverb), reg(0x1D4),
                  ("poke", reverb, 16, 7, 0, 0, 100), ("reverb_mode", reverb), reg(0x1D4), reg(0x1CE)]
        old = dict(Runtime.NATIVES)
        Runtime.NATIVES.update(extra)
        try:
            out, _, _ = self.native_calls("libspu", calls, "irq,dma,timers,spu")
        finally:
            Runtime.NATIVES.clear()
            Runtime.NATIVES.update(old)
        self.assertEqual([out[3 + 3 * k] for k in range(len(notes))], [pitch for _, _, pitch in notes])
        self.assertEqual((out[27], out[28]), (0, 0x00E3))
        self.assertEqual((out[31], out[32]), (0x3000, 0x2000))
        self.assertEqual((out[35], out[38]), (out[35], out[35]))      # the feedback left the delay alone
        self.assertNotEqual(out[35], 0x1FFF)
        self.assertEqual(out[39], (100 * 129 << 8) // 127 & 0xFFFF)

    def test_sounds_of_the_ports_own(self):
        """They play at their own rate and volumes under the main volume, loop or end by themselves, stop when told,
        and are silent while the game has muted the SPU."""
        samples = DATA + 0x800
        extra = {"own_sound": "harness_own_sound", "own_playing": "harness_own_sound_playing", "own_stop": "harness_own_sound_stop"}
        calls = [("ResetCallback",), ("poke", 0x1F801D80, 0x3FFF3FFF), ("poke", 0x1F801DA8, 0xC0000000),   # volume, sound on
                 ("poke", samples, *[0x20002000] * 64), ("VSync", 0),
                 ("own_sound", samples, 128, 1, 5512, 0), ("own_playing", 0), ("VSync", 3), ("own_playing", 0),   # 23 ms
                 ("own_sound", samples, 64, 2, 44100, 1), ("VSync", 6), ("own_playing", 1),
                 ("poke", 0x1F801DA8, 0x80000000), ("VSync", 4), ("poke", 0x1F801DA8, 0xC0000000), ("VSync", 3),
                 ("own_stop", 1), ("VSync", 3), ("own_playing", 1), ("own_sound", samples, 0, 1, 44100, 0)]
        sound = self.tmp / "own-sounds" / "sound.raw"
        old = dict(Runtime.NATIVES)
        Runtime.NATIVES.update(extra)
        try:
            out, _, _ = self.native_calls("own-sounds", calls, "irq,dma,timers", env={"HARNESS_SOUND": str(sound)})
        finally:
            Runtime.NATIVES.clear()
            Runtime.NATIVES.update(old)
        self.assertEqual((out[5], out[6], out[8]), (1, 1, 0))
        self.assertEqual((out[9], out[11], out[18], out[19]), (1, 1, 0, 0))
        runs: list[list[int]] = []                                     # [left, right, samples] of each stretch
        for left, right in self.sound_pairs("own-sounds"):
            if runs and runs[-1][:2] == [left, right]:
                runs[-1][2] += 1
            else:
                runs.append([left, right, 1])
        loud = [r for r in runs if r[0] and r[2] > 200]
        self.assertEqual(len(loud), 3, runs)                           # the short one, the loop, the loop after the mute
        for left, right, _ in loud:
            self.assertTrue(0x1FF0 <= left <= 0x2000 and 0x0FF0 <= right <= 0x1000)
        self.assertTrue(1000 <= loud[0][2] <= 1030)                    # 128 samples at 5512 Hz are 1024 at 44100
        self.assertTrue(4 * 735 - 100 <= max(r[2] for r in runs if not r[0] and runs.index(r) > runs.index(loud[1])) )

    def test_native_libraries_deliver_callbacks_as_interrupts(self):
        """A draw-sync or CD callback waits while interrupts are off, runs once they are on, on the kernel's stack,
        and one that sets off another is followed by it, not interrupted."""
        natives = {"DrawSyncCallback": "harness_gpu_direct_draw_sync_cb", "ClearImage": "harness_gpu_direct_clear_image",
                   "CdInit": "harness_cd_direct_init", "CdSyncCallback": "harness_cd_direct_sync_callback",
                   "CdControlF": "harness_cd_direct_control_f"}
        old = dict(Runtime.NATIVES)
        Runtime.NATIVES.update(natives)
        try:
            calls = [("ResetCallback",), ("CdInit",), ("GetIntrMask",), ("DrawSyncCallback", "cb1"), ("CdSyncCallback", "cb2"),
                     ("SetIntrMask", 0), ("ClearImage", DATA + 0x400, 0, 0, 0), ("ClearImage", DATA + 0x400, 0, 0, 0),
                     ("CdControlF", 1), ("CdControlF", 1), ("CheckCallback",), ("SetIntrMask", 0x00D), ("spin", 3),
                     ("DrawSyncCallback", 0), ("ClearImage", DATA + 0x400, 0, 0, 0), ("VSync", 0)]
            out, log, labels = self.native_calls("deliveries", calls, "irq,dma,timers,gpu,cdrom")
        finally:
            Runtime.NATIVES.clear()
            Runtime.NATIVES.update(old)
        self.assertEqual(out[2], 0x00D)                               # CdInit lets the CD interrupt through
        self.assertEqual(out[12], 1)                                  # the loop's registers survived
        # interrupts go by number: the CD's (2), once for each command, then the DMA's (3), once for both clears
        self.assertEqual([entry[0] for entry in log], [2, 2, 1])
        for _, sp, gp, inside in log:
            self.assertEqual((sp, gp, inside), (0x8000EFF0 - 32 - 24, self.GAME_GP, 1))
        self.assertEqual(out[13], labels["cb1"])

    def test_kernel_lists_the_memory_card_device(self):
        """libapi's firstfile looks for "bu" in the kernel's device table before it calls the BIOS."""
        a = Asm(BASE)
        a.label("main")
        a.li(S0, DATA)
        a.lw(T0, 0x150, ZERO); a.lw(T1, 0x154, ZERO); a.nop()
        a.sw(T1, 0, S0); a.addu(T1, T0, T1)
        a.label("next")
        a.lw(T2, 0, T0); a.nop(); a.beq(T2, ZERO, "skip"); a.nop()
        a.lbu(T3, 0, T2); a.li(V0, ord("b")); a.bne(T3, V0, "skip"); a.nop()
        a.lbu(T3, 1, T2); a.li(V0, ord("u")); a.bne(T3, V0, "skip"); a.nop()
        a.lbu(T3, 2, T2); a.nop(); a.beq(T3, ZERO, "found"); a.nop()
        a.label("skip")
        a.addiu(T0, T0, 0x50); a.sltu(V0, T0, T1); a.bne(V0, ZERO, "next"); a.nop()
        a.jr(RA); a.nop()
        a.label("found")
        a.lw(T3, 4, T0); a.lw(V0, 8, T0); a.sw(T3, 4, S0); a.sw(V0, 8, S0)
        a.jr(RA); a.nop()
        stop, _, window = self.run_program(a, "main", "device_table")
        self.assertEqual(stop, 5)
        self.assertEqual([int.from_bytes(window[i:i + 4], "little") for i in (0, 4, 8)], [0x320, 0x14, 0x80])

    def test_overflow_can_wrap(self):
        """A trapping add stops the run, unless the game says its code overflows in play: then the sum wraps."""
        a = Asm(BASE)
        a.label("main")
        a.li(T0, 0x7FFFFFFF); a.label("first"); a.addi(V0, T0, 1); a.add(V1, T0, T0); a.lui(T1, 0x8000)
        a.sub(A0, T1, T0); a.jr(RA); a.nop()
        stop, _, _ = self.run_program(a, "main", "overflow_stop")
        self.assertEqual(stop, 4)
        self.assertIn(f"{BASE:08x}: integer overflow exception in function {BASE:08x}", self.last_stderr)
        stop, regs, _ = self.run_program(a, "main", "overflow_wrap", {"HARNESS_OVERFLOW_WRAPS": "1"})
        self.assertEqual((stop, regs[V0], regs[V1], regs[A0]), (5, 0x80000000, 0xFFFFFFFE, 1), self.last_stderr)
        self.assertIn(f"integer overflows wrapped: 3, the first at {a.labels['first']:08x} (function {BASE:08x})",
                      self.last_stderr)

    def test_failed_game_initialization_can_be_retried_before_running(self):
        a = Asm(BASE)
        a.label("main")
        a.addiu(V0, A0, 2)
        a.jr(RA)
        a.nop()
        stop, regs, _ = self.run_program(a, "main", "init_retry", {"HARNESS_TRY_INIT": "1"})
        self.assertEqual((stop, regs[V0]), (5, 42))
        self.assertIn("Game initialization failed: test board is missing", self.last_stderr)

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

    def _record_stub(self, a, name, base, answer_off):
        """A stub recording (a0, a1, ra, count) at base and
        answering the word at answer_off."""
        a.label(name)
        a.li(T9, DATA); a.lw(T2, base + 12, T9); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, base + 12, T9)
        a.sw(A0, base, T9); a.sw(A1, base + 4, T9); a.sw(RA, base + 8, T9)
        a.lw(V0, answer_off, T9); a.jr(RA); a.nop()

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

    def play_xa(self, name: str, sectors: int, spins: int = 1000000) -> tuple[bytes, list]:
        """Setmode asks for XA to the SPU, ReadN streams the disc; the RAM window and the mix."""
        (self.tmp / "xa.bin").write_bytes(self.xa_disc(sectors))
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
        a.li(T3, spins)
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
        sound = str(self.tmp / name / "sound.raw")
        stop, _, ram = self.run_program(a, "main", name,
                                        env={"HARNESS_SOUND": sound, "HARNESS_DISC": str(self.tmp / "xa.bin")})
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        return ram, self.sound_pairs(name)

    def test_xa_audio_ends_in_silence(self):
        """After the last sector the CD input fades out; it does not stay at its last sample, nor click."""
        _, pairs = self.play_xa("cdxa-end", 1, spins=2000000)
        left = [l for l, _ in pairs]
        last = max(i for i, v in enumerate(left) if v > 28000)         # one sector: 2,016 pairs at 37.8 kHz
        self.assertGreater(len(left), last + 600)
        self.assertEqual(set(left[last + 600:]), {0})
        self.assertLess(max(a - b for a, b in zip(left[last:], left[last + 1:])), 500)

    def test_xa_audio_reaches_the_spu(self):
        """The mix carries the decoded level for as long as sectors arrive."""
        ram, pairs = self.play_xa("cdxa", 8)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")        # noqa: E731
        self.assertEqual(word(0), 0x2)                                 # Setmode answered: motor on
        self.assertEqual(word(4) & 0x20, 0x20)                         # ReadN answered: reading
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
        if not saving:
            a.addiu(A0, ZERO, 1); a.jal("set_card_find_mode"); a.nop()
            a.addiu(A0, S0, 0x60); a.addiu(A1, S0, 0x80)
            a.jal("firstfile"); a.nop(); a.sw(V0, 52, S0)                         # asked for deleted files
            a.jal("get_card_find_mode"); a.nop(); a.sw(V0, 56, S0)
            a.addiu(A0, ZERO, 0); a.jal("set_card_find_mode"); a.nop()
            a.addiu(A0, S0, 0x40); a.li(A1, 2 | (1 << 9) | (1 << 16))
            a.jal("FileOpen"); a.nop(); a.sw(V0, 60, S0)                          # its name can be used again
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
        bios_stub(a, "set_card_find_mode", 0xC0, 0x1A)
        bios_stub(a, "get_card_find_mode", 0xC0, 0x1D)
        return a

    def test_memory_card_file_round_trip(self):
        """A formatted card in slot 1: the BIOS reports it, a file is created, written, read back,
        listed, and (next run, same image) found again and deleted; the image matches psx-spx.
        A deleted file is out of the way: not listed unless asked for, and its name can be used again."""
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
        self.assertEqual([word(ram, o) for o in (48, 52, 56)], [0, DATA + 0x80, 1])
        self.assertEqual(word(ram, 0x94), 0xA0)                                   # listed as deleted
        self.assertNotEqual(word(ram, 60), 0xFFFFFFFF)                            # created again, one block
        after = Path(card).read_bytes()
        self.assertEqual([after[0x80 * i] for i in (1, 2, 3)], [0x51, 0xA3, 0xA0])

        # The same name twice, the deleted file first: the one that exists is opened, read and deleted.
        both = bytearray(image)
        both[0x80], both[0x100] = 0xA1, 0xA3
        both[0x180:0x200] = image[0x80:0x100]
        both[0x184:0x18A] = (0x2000).to_bytes(4, "little") + b"\xFF\xFF"
        both[0x6000:0x8000], both[0x2000:0x4000] = image[0x2000:0x4000], bytes(0x2000)
        Path(card).write_bytes(both)
        stop, _, ram = self.run_program(self.card_program(False), "main", "cardboth", env=env)
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-2000:])
        self.assertEqual([word(ram, o) for o in (24, 32, 40, 48)], [256, 1, 1, 0])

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

    def test_end_of_a_larger_overlay(self):
        """A small overlay loaded over a larger one calls a function in the part of it that is still there."""
        OVL = 0x80180000
        large, small = Asm(OVL), Asm(OVL)
        large.label("entry"); large.addiu(V0, ZERO, 0x1111); large.jr(RA); large.nop()
        while large.here < OVL + 0x80:
            large.word(0x3C000000 | large.here & 0xFFFF)              # lui zero, n: nothing the small one has
        large.label("kept"); large.addiu(V0, V0, 0x0100); large.jr(RA); large.nop()
        small.label("entry"); small.addiu(SP, SP, -24); small.sw(RA, 20, SP); small.addiu(V0, ZERO, 0x2222)
        small.jal(OVL + 0x80); small.nop()
        small.lw(RA, 20, SP); small.nop(); small.jr(RA); small.addiu(SP, SP, 24)
        a = Asm(BASE)
        a.label("main"); a.addiu(SP, SP, -32); a.sw(RA, 28, SP); a.li(S0, DATA)
        for n, (blob, size) in enumerate((("blob_large", len(large.assemble())), ("blob_small", len(small.assemble())))):
            a.la(A0, blob); a.addiu(A1, ZERO, size // 4); a.jal("load"); a.nop()
            a.li(T9, OVL); a.jalr(T9); a.nop()
            a.sw(V0, 4 * n, S0)
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("load"); a.li(T0, OVL)
        a.label("copy"); a.lw(T1, 0, A0); a.addiu(A0, A0, 4); a.sw(T1, 0, T0); a.addiu(A1, A1, -1)
        a.bne(A1, ZERO, "copy"); a.addiu(T0, T0, 4)
        a.jr(RA); a.nop()
        for name, o in (("blob_large", large), ("blob_small", small)):
            a.label(name)
            code = o.assemble()
            for i in range(0, len(code), 4):
                a.word(int.from_bytes(code[i:i + 4], "little"))
        stop, _, ram = self.run_program(a, "main", "overlay_end", overlays=[
            ("large.ovr", large, ["entry", "kept"]), ("small.ovr", small, ["entry"])])
        self.assertEqual(stop, 5, self.last_stderr + self.last_trace[-3000:])
        self.assertEqual([int.from_bytes(ram[o:o + 4], "little") for o in (0, 4)], [0x1111, 0x2322])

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

    def test_a_hook_runs_on_entry_and_the_function_after_it(self):
        a = Asm(BASE)
        a.label("main"); a.addiu(SP, SP, -32); a.sw(RA, 28, SP)
        for _ in range(3):
            a.li(A0, DATA); a.jal("add"); a.addiu(A1, ZERO, 4)
        a.la(T0, "add"); a.li(A0, DATA); a.jalr(T0); a.addiu(A1, ZERO, 4)      # and through a pointer
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)
        a.label("add")                                                         # *a0 += 10, a1 times
        a.lw(T1, 0, A0); a.addiu(A1, A1, -1); a.addiu(T1, T1, 10); a.sw(T1, 0, A0)
        a.bne(A1, ZERO, "add"); a.nop()                                        # going round again is not a call
        a.jr(RA); a.nop()
        stop, _, ram = self.run_program(a, "main", "hook", hooks={"add": "harness_hook"})
        self.assertEqual(stop, 5, self.last_stderr)
        self.assertEqual([int.from_bytes(ram[o:o + 4], "little") for o in (0, 4)], [160, 4])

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
        self.assertEqual([word(8), word(0xC)], [0x001F001F, 0])  # x=24 and 25 in, 26 on the edge, which is outside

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
                 "cd_sync", "cd_ready", "cd_getsec", "cd_readfile", "cd_readsync", "cd_read")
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
        # CdControlB(CdlSetloc=0x02, DATA+0x40, 0), then CdRead(1, address, 80h) and CdReadSync(0, 0), twice
        a.li(A0, 0x02); a.addiu(A1, S0, 0x40); a.li(A2, 0); a.jal("cd_ctrlb"); a.nop()
        for n in (0, 1):
            a.li(A0, 1); a.li(A1, DATA + 0x5000 + 0x1000 * n); a.li(A2, 0x80); a.jal("cd_read"); a.nop()
            a.li(A0, 0); a.li(A1, 0); a.jal("cd_readsync"); a.nop()
            a.li(T0, DATA + 0x5000 + 0x1000 * n); a.lw(T1, 0, T0); a.nop(); a.sw(T1, 0x150 + 4 * n, S0)
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        overrides = {
            "cd_read": "harness_cd_direct_read",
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
            self.assertEqual(ram[0x150:0x158], payload0[:4] * 2)   # the second CdRead began at the same position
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

    RING = DATA + 0x2000

    def movie(self, name: str, slots: int, stream: tuple, steps: list, mode: int = 0x1C0):
        """Play a made-up movie to native libcd. A step is a sector (frame, sector, sectors in the frame), which
        has arrived when the step is over, or a call. StGetNext answers its slot, or None. Returns the answers to
        the calls, what each slot said after each step, and which callbacks ran."""
        def sector(lba: int, step: tuple) -> bytes:
            header = struct.pack("<HHHHI20x", 0x0160, 0x8001, step[1], step[2], step[0])
            return self._make_raw_sector(lba, header + bytes([step[0], step[1]]) * 1008)

        arriving = [step for step in steps if not isinstance(step[0], str)]
        raw = [self._make_raw_sector(i) for i in range(20)]
        for step in arriving:                                 # five sectors pass in two vblanks: the third is the movie's
            raw += [sector(len(raw) + 2, step) if k == 2 else self._make_raw_sector(len(raw) + k) for k in range(5)]
        disc = self.tmp / f"{name}.bin"
        disc.write_bytes(b"".join(raw + [self._make_raw_sector(len(raw) + k) for k in range(10)]))

        out = DATA + 0x1000
        calls = [("ResetCallback",), ("CdInit",), ("StSetRing", self.RING, slots), ("StSetStream", 1, *stream, "cb1", "cb2"),
                 ("poke", out, 0x00200200), ("CdControl", 2, out, 0), ("VSync", 0), ("CdRead2", mode)]    # from 00:02:20
        made = []
        for step in steps:
            made.append(len(calls))
            if step[0] == "StGetNext":
                calls += [("StGetNext", out, out + 4), ("peek", out), ("peek", out + 4)]
            elif step[0] == "StFreeRing":
                calls.append(("StFreeRing", self.RING + 32 * slots + 2016 * step[1]))
            else:
                calls.append(step if isinstance(step[0], str) else ("VSync", 2))
            calls += [("peek", self.RING + 32 * slot) for slot in range(slots)]
        answers, log, _ = self.native_calls(name, calls, "cdrom,irq,dma", env={"HARNESS_DISC": str(disc)})
        results, slots_said = [], []
        for step, i in zip(steps, made):
            if step[0] == "StGetNext" and answers[i] == 0:
                slot = (answers[i + 2] - self.RING) // 32
                self.assertEqual(answers[i + 1], self.RING + 32 * slots + 2016 * slot)
                results.append(slot)
            elif isinstance(step[0], str):
                results.append(None if step[0] == "StGetNext" else answers[i])
            i += 3 if step[0] == "StGetNext" else 1
            slots_said.append([word & 0xFFFF for word in answers[i:i + slots]])
        return results, slots_said, [entry[0] for entry in log]

    def test_native_movie_stream_keeps_whole_frames_and_tells_the_game(self):
        """Frames count from the start frame, whole, one at a time, and never the end frame. The first callback
        hears of each, the second of the end."""
        get, wrong, first, last, empty = ("StGetNext",), ("StFreeRing", 1), ("StFreeRing", 0), ("StFreeRing", 2), [0, 0, 0, 0]
        results, slots, callbacks = self.movie("movie", 4, (2, 7), [
            (1, 0, 2), (1, 1, 2),                             # before the start frame
            (2, 0, 2), get, (2, 1, 2), get,                   # no frame until it is whole
            (3, 0, 1), get, wrong, first, get,                # the next one only after the last is given back
            (4, 0, 2), (5, 0, 1), last, get,                  # 4 goes to slot 0, loses a sector, and takes 5 with it
            (6, 0, 1), get, first,
            (7, 0, 1), (8, 0, 1), get,                        # the end: from here it waits for the start frame
            (2, 0, 1), get])
        self.assertEqual(results, [None, 0, None, 1, 0, 2, 0, None, 0, 0, None, 1])
        self.assertEqual(slots[:2], [empty, empty])
        self.assertEqual(slots[2:6], [[3, 0, 0, 0], [3, 0, 0, 0], [2, 3, 0, 0], [4, 3, 0, 0]])
        self.assertEqual(slots[6:11], [[4, 3, 2, 0]] * 3 + [[0, 0, 2, 0], [0, 0, 4, 0]])
        self.assertEqual(slots[11:15], [[3, 0, 4, 1], [0, 0, 4, 1], [0, 0, 0, 1], empty])
        self.assertEqual(slots[15:21], [[2, 0, 0, 0], [4, 0, 0, 0], empty, empty, empty, empty])
        self.assertEqual(slots[21:], [[0, 2, 0, 0], [0, 4, 0, 0]])
        self.assertEqual(callbacks, [1, 1, 1, 2, 1])

    def test_native_movie_stream_with_no_room_and_with_other_limits(self):
        """A frame that finds no room is lost, with the sector after it. StSetMask sets other limits. Without an
        end frame the ring is filled once, and the first frame that has no room is the end."""
        get = ("StGetNext",)
        results, slots, callbacks = self.movie("movie-mask", 3, (1, 0xFFFFFFFF), [
            (1, 0, 2), (1, 1, 2), (2, 0, 1),                  # the last slot always stays free
            get, ("StFreeRing", 0), (3, 0, 1), (4, 0, 1), get, ("StFreeRing", 0),
            ("StSetMask", 1, 6, 8), (5, 0, 1), (6, 0, 1), get, ("StFreeRing", 1), (7, 0, 1), (8, 0, 1)])
        self.assertEqual(results, [0, 0, 0, 0, 0, 1, 0])
        self.assertEqual(slots[:5], [[3, 0, 0], [2, 3, 0], [2, 3, 0], [4, 3, 0], [0, 0, 0]])
        self.assertEqual(slots[5:9], [[0, 0, 0], [2, 0, 1], [4, 0, 0], [0, 0, 0]])
        self.assertEqual(slots[9:14], [[0, 0, 0], [0, 0, 0], [0, 2, 0], [0, 4, 0], [0, 0, 0]])
        self.assertEqual(slots[14:], [[2, 0, 1], [2, 0, 1]])
        self.assertEqual(callbacks, [1, 1, 1, 1, 2])
        place = ("peek", self.RING + 28)                      # the last word of a header
        results, slots, callbacks = self.movie("movie-once", 3, (1, 0), [
            (1, 0, 1), place, get, ("StFreeRing", 0), (2, 0, 1), (3, 0, 1), get, ("StFreeRing", 1), get, (4, 0, 1)])
        self.assertEqual(results, [0, 0, 0, 1, 0, None])
        self.assertEqual(slots[4:], [[0, 2, 0], [0, 2, 1], [0, 4, 1], [0, 0, 1], [0, 0, 1], [0, 0, 1]])
        self.assertEqual(callbacks, [1, 1, 2])
        results, _, _ = self.movie("movie-whole", 3, (1, 0), [(1, 0, 1), place], mode=0x1E0)
        self.assertEqual(results, [0x02220200])               # whole sectors: it is from 00:02:22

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
        # 3) Exist(0x00) slot 1 -> sync rslt=3 (NewCard); Accept(0x00) -> 3 the first time, then rslt=0 (None)
        a.li(A0, 0); a.jal("mc_exist"); a.nop()
        a.li(A0, 0); a.addiu(A1, S0, 0x20); a.addiu(A2, S0, 0x24)
        a.jal("mc_sync"); a.nop(); a.lw(T0, 0x24, S0); a.nop(); a.sw(T0, 0x48, S0)
        for answer in (0x68, 0x4C):
            a.li(A0, 0); a.jal("mc_accept"); a.nop()
            a.li(A0, 0); a.addiu(A1, S0, 0x20); a.addiu(A2, S0, 0x24)
            a.jal("mc_sync"); a.nop(); a.lw(T0, 0x24, S0); a.nop(); a.sw(T0, answer, S0)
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
        self.assertEqual(word(0x68), 3)           # accepted, as a new card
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

    def test_direct_lists_take_what_the_game_adds_after_submitting_them(self):
        """DrawOTag returns before the GPU has read the list, so a primitive linked just after it is still drawn."""
        LISTS, TILES, OUT = DATA + 0x100, DATA + 0x160, DATA + 0x1C0
        a = Asm(BASE)
        names = ("reset_graph", "draw_sync", "draw_sync_cb", "store_image", "clear_otag", "clear_otag_r", "draw_otag",
                 "put_draw_env")
        for s in names:
            a.label(s); a.jr(RA); a.nop()

        def tile(index, entry):        # link a 4x4 green tile at x = 16 * index, y = 16 into a list entry
            at = TILES + 16 * index
            a.li(T2, at); a.li(T3, entry); a.lw(T0, 0, T3); a.li(T1, 0x00FFFFFF); a.and_(T0, T0, T1)
            a.li(T1, 0x03000000); a.or_(T0, T0, T1); a.sw(T0, 0, T2)
            a.li(T0, 0x6000FF00); a.sw(T0, 4, T2); a.li(T0, (16 << 16) | (16 * index)); a.sw(T0, 8, T2)
            a.li(T0, 0x00040004); a.sw(T0, 12, T2); a.li(T0, at & 0xFFFFFF); a.sw(T0, 0, T3)

        def pixels(index):             # read two of its pixels back
            a.li(T0, (16 << 16) | (16 * index)); a.sw(T0, 0x80, S0); a.li(T0, 0x00010002); a.sw(T0, 0x84, S0)
            a.addiu(A0, S0, 0x80); a.li(A1, OUT + 4 * index); a.jal("store_image"); a.nop()

        def ot(index): return LISTS + 16 * index

        def call(name, *args):
            for reg, value in zip((A0, A1), args): a.li(reg, value)
            a.jal(name); a.nop()

        a.label("drawn")               # DrawSyncCallback
        a.lw(T0, 0x90, S0); a.nop(); a.addiu(T0, T0, 1); a.jr(RA); a.sw(T0, 0x90, S0)

        a.label("main")
        a.addiu(SP, SP, -32); a.sw(RA, 28, SP); a.li(S0, DATA)
        call("reset_graph", 0)
        a.li(T0, 320); a.sh(T0, 4, S0); a.li(T0, 240); a.sh(T0, 6, S0); a.li(T0, 1); a.sb(T0, 23, S0)
        call("put_draw_env", DATA)
        # 0: linked after the call, seen by the next GPU command
        call("clear_otag_r", ot(0), 2); call("draw_otag", ot(0) + 4); tile(0, ot(0)); pixels(0)
        # 1 and 2: each list is cleared for the next frame right after it was submitted
        call("clear_otag_r", ot(1), 2); tile(1, ot(1)); call("draw_otag", ot(1) + 4); call("clear_otag_r", ot(1), 2); pixels(1)
        call("clear_otag", ot(2), 2); tile(2, ot(2)); call("draw_otag", ot(2)); call("clear_otag", ot(2), 2); pixels(2)
        # 3: linked after the call, waited for with DrawSync, then the tile's colour changes for the next frame
        call("clear_otag_r", ot(3), 2); call("draw_otag", ot(3) + 4); tile(3, ot(3)); call("draw_sync", 0)
        a.sw(V0, 0x94, S0); a.li(T2, TILES + 16 * 3); a.li(T0, 0x600000FF); a.sw(T0, 4, T2); pixels(3)
        # 4: the same with nothing but the end of the frame in between
        call("clear_otag_r", ot(4), 2); call("draw_otag", ot(4) + 4); tile(4, ot(4))
        a.li(T0, 0x1F801070); a.li(T1, ~1 & 0xFFFF); a.sw(T1, 0, T0)
        a.label("frame"); a.lw(T1, 0, T0); a.nop(); a.andi(T1, T1, 1); a.beq(T1, ZERO, "frame"); a.nop()
        a.li(T2, TILES + 16 * 4); a.li(T0, 0x600000FF); a.sw(T0, 4, T2); pixels(4)
        # 5: a game that asked to hear when its lists are drawn hears it at once, as before
        a.la(A0, "drawn"); a.jal("draw_sync_cb"); a.nop()
        call("clear_otag_r", ot(5), 2); tile(5, ot(5)); call("draw_otag", ot(5) + 4)
        a.lw(T0, 0x90, S0); a.nop(); a.sw(T0, 0x98, S0); pixels(5)
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)
        stop, _, ram = self.run_program(a, "main", "direct-list", env={"HARNESS_DISABLE_DEVICE": "gpu,dma"},
                                        overrides={s: f"harness_gpu_direct_{s}" for s in names}, roots=("drawn",))
        self.assertEqual(stop, 5, self.last_stderr)
        word = lambda o: int.from_bytes(ram[o:o + 4], "little")  # noqa: E731
        self.assertEqual([hex(word(OUT - DATA + 4 * i)) for i in range(6)], ["0x3e003e0"] * 6)
        self.assertEqual((word(0x94), word(0x98)), (0, 1))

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
        a.label("observe"); a.jr(RA); a.nop()
        a.label("unwidened"); a.jr(RA); a.nop()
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
        a.li(A0, 0); a.jal("observe"); a.nop()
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
        a.addiu(A0, S0, 0x30); a.jal("observe"); a.nop()
        # A routine that covers the whole picture may ask for the console's own projection in between
        a.li(A0, 1); a.jal("unwidened"); a.nop()
        a.gte(0x0280030)
        a.swc2(12, 0x60, S0); a.swc2(13, 0x64, S0); a.swc2(14, 0x68, S0)
        a.li(A0, 0); a.jal("unwidened"); a.nop()
        a.gte(0x0280030)
        a.swc2(12, 0x6C, S0)
        # Restore 1/1
        a.li(A0, 1); a.li(A1, 1); a.jal("set_ws"); a.nop()
        a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

        stop, _, ram = self.run_program(a, "main", "gte-widescreen", overrides={
            "set_ws": "harness_gte_set_widescreen",
            "rtps_cnt": "harness_gte_rtps_count",
            "observe": "harness_projection",
            "unwidened": "harness_projection_unwidened",
        })
        self.assertEqual(stop, 5, self.last_stderr)
        self.assertEqual(ram[0x60:0x6C], ram[0x04:0x10])                 # as in 4:3
        self.assertEqual(ram[0x6C:0x70], ram[0x18:0x1C])                 # and wide again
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
        self.assertEqual([s32(i) for i in range(0x30, 0x48, 4)], [6, -160, 200, 136, 150, 200])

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
