"""tools/compare_streams.py: made-up movies, played to two streaming libraries. Here both are ours, or one is missing."""
import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ROOT / "tests"), str(ROOT / "tools")]
import compare_streams  # noqa: E402
from asm import RA, Asm  # noqa: E402
from cc import CC  # noqa: E402

BASE = 0x80010000
GLUE = '#include "runtime.h"\n#include "cdda.h"\n' + "\n".join(f"void {name}(psx_cpu *c) {{ {call}; }}" for name, call in {
    "ResetCallback": "psx_libetc_reset_callback(c, 0)", "CdInit": "psx_libcd_direct_init(c, 0, 0)",
    "CdIntToPos": "psx_libcd_direct_int_to_pos(c, 0)", "CdControlB": "psx_libcd_direct_control_b(c, 0)",
    "CdRead2": "psx_libcd_direct_stream_start(c, 0)", "StSetRing": "psx_libcd_direct_st_set_ring(c, 0)",
    "StSetStream": "psx_libcd_direct_st_set_stream(c, 0)", "StSetMask": "psx_libcd_direct_st_set_mask(c, 0)",
    "StGetNext": "psx_libcd_direct_st_get_next(c, 0)", "StFreeRing": "psx_libcd_direct_st_free_ring(c, 0)",
}.items()) + "\n"


class Movies(unittest.TestCase):
    def test_a_number_always_makes_the_same_movie(self):
        for number in range(50):
            slots, movie, script = compare_streams.make(number)
            self.assertEqual((slots, movie, script), compare_streams.make(number))
            self.assertTrue(all(step[2] < slots for step in movie if step))       # a frame never fills the ring
            image = compare_streams.disc(movie)
            self.assertEqual(len(image) % 2352, 0)
            step, first = movie[0] or movie[1], compare_streams.START + (0 if movie[0] else 5)
            header = image[first * 2352 + 24:]
            self.assertEqual(struct.unpack_from("<HHHHI", header), (0x0160, 0x8001, step[1], step[2], step[0]))
        self.assertNotEqual(compare_streams.make(1), compare_streams.make(2))

    def test_what_a_free_slot_holds_does_not_count(self):
        lines = ["peek 80100000: 80010000 00020001", "peek 80100020: 80010001 5", "peek 80100040: 80010003 00020000",
                 "peek 80180100: 00000000 00000000"]
        self.assertEqual(compare_streams.without_free_slots(lines, 3), ["slot 0: free", "slot 1: passed over", *lines[2:]])

    @unittest.skipUnless(CC, "no C11 compiler")
    def test_the_same_and_different(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            a = Asm(BASE)
            a.label("main"); a.jr(RA); a.nop()
            names = [name for name in compare_streams.FUNCTIONS if name not in compare_streams.OPTIONAL]
            for name in names:                                   # a library that does nothing
                a.label(name); a.jr(RA); a.nop()
            code = a.assemble()
            header = bytearray(0x800)
            header[:8] = b"PS-X EXE"
            struct.pack_into("<4I", header, 0x10, a.labels["main"], 0, BASE, 0x800)
            (folder / "TEST.EXE").write_bytes(bytes(header) + code.ljust(0x800, b"\0"))
            (folder / "src").mkdir()
            (folder / "src" / "glue.c").write_text(GLUE, encoding="utf-8")
            (folder / "game.json").write_text(json.dumps({"overrides": {f"{a.labels[n]:#x}": n for n in names}}), encoding="utf-8")
            (folder / "names.txt").write_text("".join(f"let {n} {a.labels[n]:#x}\n" for n in names), encoding="utf-8")

            def compare(*more: str) -> subprocess.CompletedProcess:
                return subprocess.run([sys.executable, "-B", str(ROOT / "tools" / "compare_streams.py"), "--exe",
                                       str(folder / "TEST.EXE"), "--config", str(folder / "game.json"), "--src",
                                       str(folder / "src"), "--script", str(folder / "names.txt"), "--out", str(folder / "out"),
                                       "--first", "7", "--count", "4", *more], capture_output=True, text=True, timeout=600)

            keep = [word for name in names for word in ("--keep", f"{a.labels[name]:#x}")]
            same = compare(*keep)
            self.assertEqual((same.returncode, same.stdout), (0, "the same: 4 movies\n"), same.stderr)
            names_file = folder / "names.txt"                     # the ring goes where the names file says
            plain = names_file.read_text(encoding="utf-8")
            for ring, said in (("0x80140000", "the same: 4 movies\n"),
                               ("0x90000000", "the original itself stopped in 4: is the ring, at 0x90000000, among ")):
                names_file.write_text(plain + f"let Ring {ring}   # free\n", encoding="utf-8")
                moved = compare(*keep)
                self.assertTrue(moved.stdout.endswith(said) if said.endswith("\n") else said in moved.stdout, moved.stdout + moved.stderr)
            names_file.write_text(plain, encoding="utf-8")
            at = keep.index(f"{a.labels['StSetStream']:#x}")      # the original now never starts a stream
            wrong = compare(*keep[:at - 1], *keep[at + 1:])
            self.assertEqual(wrong.returncode, 1, wrong.stdout + wrong.stderr)
            self.assertIn("movie 7:\n--- original\n+++ native\n", wrong.stdout)
            self.assertIn("of 4 movies differ", wrong.stdout)
            (folder / "names.txt").write_text(f"let StSetRing {a.labels['StSetRing']:#x}\n", encoding="utf-8")
            unnamed = compare()
            self.assertNotEqual(unnamed.returncode, 0)
            self.assertIn("no address given for CdControlB, CdInit", unnamed.stderr)


if __name__ == "__main__":
    unittest.main()
