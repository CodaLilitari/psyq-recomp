"""Tests for tools/psxdisc.py on a synthetic Mode 2 image built here (no game data)."""
from __future__ import annotations

import io
import os
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stdout

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "tools"))
import psxdisc  # noqa: E402

SECTORS = 32


def both16(value: int) -> bytes:
    return struct.pack("<H", value) + struct.pack(">H", value)


def both32(value: int) -> bytes:
    return struct.pack("<I", value) + struct.pack(">I", value)


def record(name: bytes, lba: int, size: int, directory: bool, xa: int) -> bytes:
    pad = b"" if len(name) % 2 else b"\x00"
    system_use = b"\x00\x00\x00\x00" + struct.pack(">H", xa) + b"XA" + b"\x00" * 6
    body = (b"\x00" + both32(lba) + both32(size) + bytes([100, 6, 12, 18, 20, 52, 0])
            + bytes([2 if directory else 0, 0, 0]) + both16(1) + bytes([len(name)]) + name + pad + system_use)
    return bytes([len(body) + 1]) + body


def make_exe(code: bytes) -> bytes:
    header = bytearray(0x800)
    header[0:8] = b"PS-X EXE"
    struct.pack_into("<10I", header, 0x10, 0x80010000, 0, 0x80010000, len(code), 0, 0, 0, 0, 0x801FFFF0, 0)
    marker = b"Sony Computer Entertainment Inc. for Test area"
    header[0x4C:0x4C + len(marker)] = marker
    return bytes(header) + code


def sector(lba: int, data: bytes, form2: bool = False) -> bytes:
    lba_abs = lba + 150
    msf = bytes(int(str(v), 16) for v in (lba_abs // 4500, (lba_abs // 75) % 60, lba_abs % 75))
    submode = 0x20 if form2 else 0x08
    sub = bytes([0, 0, submode, 0]) * 2
    payload = data.ljust(2324 if form2 else 2048, b"\x00")
    raw = psxdisc.SYNC + msf + b"\x02" + sub + payload
    return raw.ljust(2352, b"\x00")


def build_image(directory: str) -> str:
    cnf = b"BOOT = cdrom:\\TEST.EXE;1\r\nTCB = 4\r\nEVENT = 10\r\nSTACK = 801fff00\r\n"
    exe = make_exe(b"\x08\x00\xe0\x03" + b"\x00" * 2044)  # jr ra; nop; padding
    sectors = {}
    root_lba, cnf_lba, exe_lba, movie_lba = 18, 19, 20, 22
    pvd = bytearray(2048)
    pvd[0:7] = b"\x01CD001\x01"
    pvd[8:40] = b"PLAYSTATION".ljust(32)
    pvd[40:72] = b"TESTVOL".ljust(32)
    pvd[80:88] = both32(SECTORS)
    pvd[128:132] = both16(2048)
    root = record(b"\x00", root_lba, 2048, True, psxdisc.XA_DIRECTORY | psxdisc.XA_MODE2_FORM1)
    pvd[156:156 + 34] = root[:34]
    pvd[813:830] = b"2000061310005800\x24"
    sectors[16] = bytes(pvd)
    sectors[17] = b"\xffCD001\x01"
    entries = (record(b"\x00", root_lba, 2048, True, 0x8D55) + record(b"\x01", root_lba, 2048, True, 0x8D55)
               + record(b"MOVIE.STR;1", movie_lba, 2 * 2048, False, 0x3D55)
               + record(b"SYSTEM.CNF;1", cnf_lba, len(cnf), False, 0x0D55)
               + record(b"TEST.EXE;1", exe_lba, len(exe), False, 0x0D55))
    sectors[root_lba] = entries
    sectors[cnf_lba] = cnf
    sectors[exe_lba] = exe[:2048]
    sectors[exe_lba + 1] = exe[2048:]
    sectors[4] = b"          Licensed  by          Sony Computer Entertainment Test"
    bin_path = os.path.join(directory, "test.bin")
    with open(bin_path, "wb") as handle:
        for lba in range(SECTORS):
            form2 = lba == movie_lba + 1
            handle.write(sector(lba, sectors.get(lba, b""), form2))
    cue_path = os.path.join(directory, "test.cue")
    with open(cue_path, "w", encoding="ascii") as handle:
        handle.write('FILE "test.bin" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n')
    return cue_path


class PsxDiscTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.cue = build_image(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_cue_and_entries(self) -> None:
        with psxdisc.Disc(self.cue) as disc:
            self.assertEqual(disc.track.sectors, SECTORS)
            self.assertEqual(disc.track.data_offset, 24)
            paths = {e.path: e for e in disc.entries()}
            self.assertEqual(sorted(paths), ["/MOVIE.STR", "/SYSTEM.CNF", "/TEST.EXE"])
            self.assertEqual(paths["/TEST.EXE"].lba, 20)
            self.assertEqual(paths["/MOVIE.STR"].xa_attributes, 0x3D55)
            self.assertEqual(disc.scan_forms(paths["/MOVIE.STR"]), 1)
            self.assertEqual(disc.scan_forms(paths["/TEST.EXE"]), 0)

    def test_find_accepts_boot_paths(self) -> None:
        with psxdisc.Disc(self.cue) as disc:
            self.assertEqual(disc.find("cdrom:\\TEST.EXE;1").path, "/TEST.EXE")
            with self.assertRaises(psxdisc.DiscError):
                disc.find("/NOPE.BIN")

    def test_identify_reads_cnf_and_exe(self) -> None:
        out = io.StringIO()
        with redirect_stdout(out):
            code = psxdisc.main(["identify", self.cue])
        self.assertEqual(code, 0)
        text = out.getvalue()
        self.assertIn("BOOT = cdrom:\\TEST.EXE;1", text)
        self.assertIn("pc0 0x80010000", text)
        self.assertIn("volume id    TESTVOL", text)

    def test_exe_header(self) -> None:
        with psxdisc.Disc(self.cue) as disc:
            header = psxdisc.parse_exe(disc.read_file(disc.find("/TEST.EXE")))
        self.assertEqual(header["t_addr"], 0x80010000)
        self.assertTrue(header["text_matches_file"])
        self.assertIn("Test area", header["marker"])

    def test_extract_writes_form2_raw(self) -> None:
        out_dir = os.path.join(self.tmp.name, "out")
        with redirect_stdout(io.StringIO()):
            self.assertEqual(psxdisc.main(["extract", self.cue, out_dir]), 0)
        self.assertEqual(os.path.getsize(os.path.join(out_dir, "MOVIE.STR")), 2 * 2352)
        with open(os.path.join(out_dir, "SYSTEM.CNF"), "rb") as handle:
            self.assertTrue(handle.read().startswith(b"BOOT"))

    def test_bare_image_guess(self) -> None:
        bin_path = os.path.join(self.tmp.name, "test.bin")
        track = psxdisc.guess_bare_image(bin_path)
        self.assertEqual((track.sector_size, track.data_offset), (2352, 24))


if __name__ == "__main__":
    unittest.main()
