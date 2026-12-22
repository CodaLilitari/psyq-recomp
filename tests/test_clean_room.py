"""The library replacements are written from behaviour, not translated (AGENTS.md, "How a replacement is written").

Code translated from a library's machine code keeps its shape: it charges the original's instruction count block by
block, saves and restores the registers the original saved, and works on the original's variables at their addresses
in one game. The replacements here have no use for any of that, so these marks are not allowed in runtime/lib*.c."""
import re
import unittest
from pathlib import Path

RUNTIME = Path(__file__).resolve().parent.parent / "runtime"
MARKS = {
    "charges cycles for instructions it does not run": r"\bcycles\s*(?:\+|-)=|\bcycles\s*=[^=]",
    "touches registers a function only saves and restores (s0-s7, fp, ra)": r"\br\[\s*(?:1[6-9]|2[0-3]|30|31)\s*\]",
    "names an address in one game's memory": r"\b0x80[01][0-9A-Fa-f]{5}(?=u?\b)(?!0{5})",
}


def marks(source: str) -> list[str]:
    """What gives a translation away in this C source, comments aside."""
    code = re.sub(r"/\*.*?\*/|//[^\n]*", lambda m: "\n" * m.group().count("\n"), source, flags=re.S)
    found = []
    for number, line in enumerate(code.splitlines(), 1):
        for what, pattern in MARKS.items():
            for match in re.finditer(pattern, line):
                if match.group().lower() in ("0x80000000", "0x80000000u"):       # a bit, not an address
                    continue
                found.append(f"line {number} {what}: {line.strip()}")
    return found


class CleanRoom(unittest.TestCase):
    def test_no_library_replacement_is_a_translation(self):
        files = sorted(RUNTIME.glob("lib*.c"))
        self.assertGreaterEqual(len(files), 8)
        for path in files:
            with self.subTest(path.name):
                self.assertEqual(marks(path.read_text(encoding="utf-8")), [])

    def test_the_marks_are_recognised(self):
        translated = ("void f(psx_cpu *c) {\n    c->cycles += 13;\n    psx_sw(c, sp + 0x14, c->r[31], pc);\n"
                      "    uint32_t busy = psx_lw(c, 0x800ADA30u, pc);\n}\n")
        self.assertEqual(len(marks(translated)), 3)
        self.assertEqual(marks("/* c->cycles += 13; 0x800ADA30 */\nuint32_t bit = 0x80000000u, v = c->r[4];\n"
                               "if (c->cycles >= then) c->r[2] = 0;\n"), [])


if __name__ == "__main__":
    unittest.main()
