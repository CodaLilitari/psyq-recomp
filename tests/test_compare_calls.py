"""tools/compare_calls.py: a native function is checked against the recompiled original by calling both."""
import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ROOT / "tests"), str(ROOT / "tools")]
from asm import A0, A1, A2, A3, RA, S0, SP, T0, V0, ZERO, Asm  # noqa: E402
from cc import CC, WINDOWS  # noqa: E402

BASE = 0x80010000
RIGHT = """
void native_fill(psx_cpu *c) {
    for (uint32_t i = 0; i < c->r[6]; i++) psx_sb(c, c->r[4] + i, c->r[5], 0);
    c->r[2] = c->r[4];
}
void native_visit(psx_cpu *c) {
    uint32_t function = c->r[4], count = c->r[5];
    c->r[29] -= 32;
    for (uint32_t i = 0; i < count; i++) { c->r[4] = i; psx_call(c, function, 0); }
    c->r[29] += 32;
    c->r[2] = count;
}
"""


@unittest.skipUnless(CC, "no C11 compiler")
class CompareCalls(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.tmp.name)
        a = Asm(BASE)
        a.label("main"); a.jal("fill"); a.nop(); a.jal("visit"); a.nop(); a.jr(RA); a.nop()
        a.label("fill")                                          # fill(address, byte, count): answers address
        a.move(V0, A0)
        a.label("next"); a.beq(A2, ZERO, "done"); a.addiu(A2, A2, -1); a.sb(A1, 0, A0); a.addiu(A0, A0, 1)
        a.beq(ZERO, ZERO, "next"); a.nop()
        a.label("done"); a.jr(RA); a.nop()
        a.label("visit")                                         # visit(function, count): calls it with 0, 1, ...
        a.addiu(SP, SP, -40); a.sw(RA, 32, SP); a.sw(S0, 28, SP); a.sw(A0, 20, SP); a.sw(A1, 24, SP); a.move(S0, ZERO)
        a.label("again"); a.lw(A3, 24, SP); a.nop(); a.beq(S0, A3, "end"); a.lw(T0, 20, SP); a.move(A0, S0)
        a.jalr(T0); a.nop(); a.beq(ZERO, ZERO, "again"); a.addiu(S0, S0, 1)
        a.label("end"); a.move(V0, S0); a.lw(RA, 32, SP); a.lw(S0, 28, SP); a.jr(RA); a.addiu(SP, SP, 40)
        code = a.assemble()
        code += bytes(-len(code) % 0x800)
        header = bytearray(0x800)
        header[:8] = b"PS-X EXE"
        struct.pack_into("<4I", header, 0x10, a.labels["main"], 0, BASE, len(code))
        (cls.dir / "TEST.EXE").write_bytes(bytes(header) + code)
        cls.labels = a.labels
        (cls.dir / "calls.txt").write_text(
            f"let fill {cls.labels['fill']:#x}\nlet visit {cls.labels['visit']:#x}\n"
            "poke 0x80100000 0x11111111 0x22222222 0x33333333\n"
            "fill 0x80100001 0xAB 6    # a comment\npeek 0x80100000 3\n"
            "arguments 1 1\nvisit @1 3\nvisit? @2 0\ncount 3\nvisit! @3 5\nwatch time irq\nframes 2\n", encoding="utf-8")

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def compare(self, source: str, *more: str) -> subprocess.CompletedProcess:
        src = self.dir / "src"
        src.mkdir(exist_ok=True)
        (src / "native.c").write_text('#include "runtime.h"\n' + source, encoding="utf-8")
        config = {"overrides": {f"{self.labels[n]:#x}": f"native_{n}" for n in ("fill", "visit")}}
        (self.dir / "game.json").write_text(json.dumps(config), encoding="utf-8")
        return subprocess.run([sys.executable, "-B", str(ROOT / "tools" / "compare_calls.py"), "--exe", str(self.dir / "TEST.EXE"),
                               "--config", str(self.dir / "game.json"), "--src", str(src), "--script",
                               str(self.dir / "calls.txt"), "--out", str(self.dir / "out"), *more],
                              capture_output=True, text=True, timeout=600)

    def test_same_and_different(self):
        same = self.compare(RIGHT)
        self.assertEqual(same.returncode, 0, same.stdout + same.stderr)
        self.assertIn("the same: ", same.stdout)
        original = (self.dir / "out" / "original.txt").read_text(encoding="utf-8")
        self.assertIn("peek 80100000: ababab11 22ababab 33333333", original)
        self.assertEqual([line.strip() for line in original.splitlines() if "@1" in line], ["@1 0", "@1 1", "@1 2"])
        self.assertIn("    = 0\n", original)                    # visit? with nothing to visit
        self.assertIn("    returned\n", original)
        self.assertIn("    @3 ran 5 times\n", original)
        # one byte short, and a callback argument off by one: both show, and the exit status says so
        wrong = self.compare(RIGHT.replace("i < c->r[6]", "i + 1 < c->r[6]").replace("c->r[4] = i;", "c->r[4] = i + 1;"))
        self.assertEqual(wrong.returncode, 1, wrong.stdout + wrong.stderr)
        self.assertIn("+peek 80100000: ababab11 2222abab 33333333", wrong.stdout)
        self.assertIn("+    @1 3", wrong.stdout)
        # a register it must keep
        spoils = self.compare(RIGHT.replace("c->r[2] = count;", "c->r[2] = count; c->r[16] = 1;"))
        self.assertIn("+    r16 not preserved: 00000001", spoils.stdout)
        # the original alone, as when learning what a function does
        alone = self.compare(RIGHT, "--original")
        self.assertEqual((alone.returncode, alone.stdout.strip()), (0, original.strip()))

    def test_script_mistakes_are_named(self):
        import compare_calls
        for line, message in (("launch 1", "neither a command nor a name"), ("watch cheese", "cannot watch cheese"),
                              ("poke here 1", "is not a number")):
            with self.assertRaises(SystemExit) as stop:
                compare_calls.resolve([("calls.txt:1", line)])
            self.assertIn(message, str(stop.exception))
            self.assertIn("calls.txt:1", str(stop.exception))

    def test_a_shared_script_can_make_calls_a_game_lacks(self):
        import compare_calls
        lines = [("names:1", "let VSync 0x80012340"), ("calls:1", "VSync 0"), ("calls:2", "StopRCnt! 1"), ("calls:3", "CdMix? 2")]
        with self.assertRaises(SystemExit):
            compare_calls.resolve(lines)
        missing: set[str] = set()
        self.assertEqual(compare_calls.resolve(lines, missing), ["call 0x80012340 VSync 0x0"])
        self.assertEqual(missing, {"StopRCnt", "CdMix"})
        with self.assertRaises(SystemExit):                      # still a mistake, not a library call
            compare_calls.resolve([("calls:4", "wathc gpu")], missing)


if __name__ == "__main__":
    unittest.main()
