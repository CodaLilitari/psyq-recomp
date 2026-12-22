"""Tests for tools/psxscan.py on synthetic MIPS code assembled here (no game data)."""
from __future__ import annotations

import contextlib
import io
import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "tools"))
import psxscan  # noqa: E402

BASE = 0x80010000
NOP = 0x00000000
JR_RA = 0x03E00008


def jal(target: int) -> int:
    return (0x03 << 26) | ((target >> 2) & 0x03FFFFFF)


def lui(rt: int, imm: int) -> int:
    return (0x0F << 26) | (rt << 16) | imm


def lw(rt: int, offset: int, base: int) -> int:
    return (0x23 << 26) | (base << 21) | (rt << 16) | (offset & 0xFFFF)


def sw(rt: int, offset: int, base: int) -> int:
    return (0x2B << 26) | (base << 21) | (rt << 16) | (offset & 0xFFFF)


def addiu(rt: int, rs: int, imm: int) -> int:
    return (0x09 << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def assemble() -> tuple[bytes, dict[str, int]]:
    """Entry calls three functions: one writes the GPU and reads a CD register variable, one is a BIOS
    stub (printf), one runs two GTE commands. A data word holds the CD controller's address."""
    entry = BASE
    func = BASE + 0x20
    printf = BASE + 0x60
    gte = BASE + 0x80
    var = BASE + 0xA0
    words = [NOP] * (0xC0 // 4)

    def put(address: int, values: list[int]) -> None:
        for i, value in enumerate(values):
            words[(address - BASE) // 4 + i] = value

    put(entry, [jal(func), NOP, jal(printf), NOP, jal(gte), NOP, JR_RA, NOP])
    put(func, [addiu(29, 29, -8), lui(8, 0x1F80), sw(0, 0x1814, 8), lui(9, var >> 16),
               lw(10, var & 0xFFFF, 9), lw(11, 0, 10), JR_RA, addiu(29, 29, 8)])
    put(printf, [0x240A00A0, 0x01400008, 0x2409003F])
    put(gte, [addiu(29, 29, -8), 0x4A180001, 0x4A280030, JR_RA, addiu(29, 29, 8)])
    put(var, [0x1F801800])
    code = struct.pack(f"<{len(words)}I", *words)
    header = bytearray(0x800)
    header[0:8] = b"PS-X EXE"
    struct.pack_into("<4I", header, 0x10, entry, 0, BASE, len(code))
    return bytes(header) + code, {"entry": entry, "func": func, "printf": printf, "gte": gte, "var": var}


class PsxScanTest(unittest.TestCase):
    def setUp(self) -> None:
        data, self.labels = assemble()
        self.tmp = tempfile.TemporaryDirectory()
        self.path = os.path.join(self.tmp.name, "test.exe")
        with open(self.path, "wb") as handle:
            handle.write(data)
        self.result = psxscan.scan(psxscan.Binary(self.path, None))

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_functions(self) -> None:
        for name in ("entry", "func", "printf", "gte"):
            self.assertIn(self.labels[name], self.result["functions"], name)
        self.assertNotIn(self.labels["var"], self.result["code"])

    def test_bios_stub(self) -> None:
        self.assertEqual(self.result["bios"][self.labels["printf"]], ("A", 0x3F))
        self.assertEqual(psxscan.BIOS_NAMES[("A", 0x3F)], "printf")

    def test_hardware_direct_and_via_variable(self) -> None:
        groups = self.result["hardware"][self.labels["func"]]
        self.assertEqual(groups["gpu"], 1)
        self.assertEqual(groups["cdrom"], 1)
        self.assertEqual(self.result["io_variables"], {self.labels["var"]: "cdrom"})

    def test_gte(self) -> None:
        self.assertEqual(self.result["gte"][self.labels["gte"]], 2)
        self.assertEqual(self.result["gte_commands"][0x01], 1)
        self.assertEqual(self.result["gte_commands"][0x30], 1)

    def test_bios_calls_and_identify(self) -> None:
        self.assertEqual(self.result["bios_calls"][self.labels["entry"]]["printf"], 1)
        labels = psxscan.identify(self.result, self.labels["func"])
        self.assertEqual(labels[self.labels["entry"]][0], "game")
        self.assertIn(labels[self.labels["func"]][0], ("libcd", "libgpu"))
        self.assertEqual(labels[self.labels["printf"]][0], "bios")
        self.assertEqual(labels[self.labels["gte"]][0], "libgte")

    def test_tables(self) -> None:
        """--boundary lists what the game calls in the libraries, --libraries the ranges of two or more."""
        boundary, libraries = (os.path.join(self.tmp.name, name) for name in ("boundary.tsv", "libraries.tsv"))
        with contextlib.redirect_stdout(io.StringIO()):
            psxscan.main([self.path, "--lib-start", hex(self.labels["func"]), "--identify",
                          "--boundary", boundary, "--libraries", libraries])
        with open(boundary, encoding="utf-8") as handle:
            rows = [line.rstrip("\n").split("\t") for line in handle]
        self.assertEqual(rows[0], ["address", "bytes", "jal_callers", "bios", "hardware", "gte_ops"])
        self.assertEqual([row[0] for row in rows[1:]],
                         [f"{self.labels[name]:#010x}" for name in ("func", "printf", "gte")])
        self.assertEqual(rows[1][2:], ["1", "", "cdrom:1,gpu:1", "0"])
        self.assertEqual(rows[2][3], "A(3F) printf")
        with open(libraries, encoding="utf-8") as handle:
            self.assertEqual(handle.read(), "library\tstart\tlast_function\tfunctions\tdirect_evidence\n")
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            psxscan.main([self.path, "--boundary", boundary])

    def test_raw_overlay_needs_base(self) -> None:
        raw = os.path.join(self.tmp.name, "raw.ovr")
        with open(raw, "wb") as handle:
            handle.write(struct.pack("<2I", JR_RA, NOP))
        with self.assertRaises(SystemExit):
            psxscan.Binary(raw, None)
        self.assertEqual(psxscan.Binary(raw, 0x80122600).end, 0x80122608)


if __name__ == "__main__":
    unittest.main()
