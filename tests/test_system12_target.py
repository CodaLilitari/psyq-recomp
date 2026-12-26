"""A small invented board program, no proprietary game or SDK inputs."""
import contextlib
import io
import json
from pathlib import Path
import subprocess
import sys
import struct
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT), str(ROOT / "tests")]
from asm import Asm, V0  # noqa: E402
from recomp import psxrecomp, system12  # noqa: E402
from recomp.mips import analysis  # noqa: E402


class System12Target(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name)
        self.load = 0x80210000
        self.layout = dict(offset="0x40", size=2048, load=hex(self.load),
                           entry=hex(self.load + 4), gp="0x80216000", sp="0x803fff00")
        a = Asm(self.load)
        a.nop()
        a.label("entry")
        a.addiu(V0, V0, 1)
        a.j("entry")
        a.nop()
        self.exe = a.exe("entry", gp=0x80216000, stack=0x803fff00)
        self.rom = bytes(range(64)) + self.exe[2048:] + b"tail"
        self.main = self.work / "program.bin"
        self.even = self.work / "even.bin"
        self.odd = self.work / "odd.bin"
        self.cfg = self.work / "board.json"
        self.main.write_bytes(self.rom)
        self.even.write_bytes(self.rom[::2])
        self.odd.write_bytes(self.rom[1::2])
        self.cfg.write_text(json.dumps({"system12": self.layout}))
        self.args = ["--target", "system12", "--config", str(self.cfg)]

    def invoke(self, path, dest, *args, expect=0):
        log = io.StringIO()
        with contextlib.redirect_stdout(log), contextlib.redirect_stderr(log):
            try:
                result = psxrecomp.main([str(path), "--out", str(dest), *args])
            except SystemExit as e:
                result = e.code
        self.assertEqual(result, expect, log.getvalue())
        return log.getvalue()

    def test_paired_and_combined_inputs_match_the_existing_emitter(self):
        old = self.work / "reference.exe"
        old.write_bytes(self.exe)
        self.invoke(old, self.work / "reference")
        for mode, path, extra in [("main", self.main, []), ("pair", self.even, ["--odd-rom", str(self.odd)])]:
            with self.subTest(mode=mode):
                out = self.work / mode
                text = self.invoke(path, out, *self.args, *extra)
                self.assertIn("System 12", text)
                self.assertEqual((out / "system12.exe").read_bytes(), self.exe)
                self.assertIn("0x80210004", (out / "recomp-report.txt").read_text())
                self.assertTrue((out / "recomp_000.c").is_file())
                for c in (self.work / "reference").glob("recomp_*.[ch]"):
                    self.assertEqual((out / c.name).read_bytes(), c.read_bytes(), c.name)
                proc = subprocess.run([sys.executable, "-B", str(ROOT / "tools/psxscan.py"), str(path),
                                       *self.args, *extra], capture_output=True, text=True, timeout=15)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertIn("System 12", proc.stdout)
                self.assertIn("entry 0x80210004", proc.stdout)
        self.assertEqual(self.main.read_bytes(), self.rom)
        self.assertEqual(self.odd.read_bytes(), self.rom[1::2])
        self.assertEqual(self.even.read_bytes(), self.rom[::2])

    def test_rejects_wrong_layout_or_mixed_formats_without_outputs(self):
        out = self.work / "result"
        for patch in [dict(offset=-1), dict(offset=0x80), dict(size=0), dict(size=31), dict(size=0x100000000),
                      dict(load=0x803FFFFC, entry=0x803FFFFC), dict(load=0x1F800000, entry=0x1F800000),
                      dict(entry=0x80210003), dict(entry=0x80210800), dict(gp=-5), dict(sp=True),
                      dict(sp="0x80500000"), dict(extra=0), dict(size=None)]:
            with self.subTest(patch=patch):
                self.cfg.write_text(json.dumps({"system12": {**self.layout, **patch}}))
                self.invoke(self.main, out, *self.args, expect=2)
        self.cfg.write_text(json.dumps({"system12": self.layout}))
        self.odd.write_bytes(b"bad")
        for extra in [["--target", "system12"], [*self.args, "--base", "0x80000000"],
                      [*self.args, "--odd-rom", str(self.odd)], ["--odd-rom", str(self.even)],
                      ["--config", str(self.cfg), "--target", "psx"]]:
            self.invoke(self.main, out, *extra, expect=2)
        self.assertFalse(out.exists())
        self.assertEqual(self.main.read_bytes(), self.rom)

    def test_overlay_analysis_respects_the_upper_bank(self):
        args = type("Args", (), {"binary": self.main, "odd_rom": None})()
        board, _, _ = system12.read_program(args, {"system12": self.layout})
        # A tail jump from an overlay to a function above 2 MiB.
        words = struct.pack("<II", (2 << 26) | (self.load >> 2 & 0x3FFFFFF), 0)
        low = 0x80040000
        for parent in [board, None]:
            overlay = analysis.Image(low, words, tables=parent)
            body = analysis.whole_function(overlay, low, set(), set())
            self.assertEqual(body, {low, low + 4} if parent else None)

    def test_rebuild_leaves_neighbouring_roms_alone(self):
        data = self.work / "ovl_graphics.bin"
        data.write_bytes(b"preserve")
        self.invoke(self.main, self.work, "--config", str(self.cfg))
        self.invoke(self.main, self.work, *self.args)
        self.assertEqual(data.read_bytes(), b"preserve")
        self.assertEqual((self.work / "system12.exe").read_bytes(), self.exe)

    def test_rejects_name_collision_with_local_input(self):
        path = self.work / "system12.exe"
        path.write_bytes(self.rom)
        self.invoke(path, self.work, *self.args, expect=2)
        self.assertEqual(path.read_bytes(), self.rom)


if __name__ == "__main__":
    unittest.main()
