"""The packagers' own steps, without a compiler: what goes in, and that the updater takes what comes out."""
from __future__ import annotations

import os
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

KIT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(KIT / "tools"))
import psxpackage as windows  # noqa: E402
import psxpackage_linux as linux  # noqa: E402
import psxupdate as update  # noqa: E402


class Packages(unittest.TestCase):
    def test_independent_programs_use_only_named_local_sources(self):
        src = self.root / "src"
        src.mkdir()
        units = [src / "draw.c", src / "window.c"]
        for unit in units:
            unit.touch()
        (self.root / "other.c").touch()
        spec = ("example-tool", ["draw.c", "window.c"], "EXAMPLE_SDL")
        self.assertEqual(list(windows.program_sources(self.root, [spec])),
                         [("example-tool", units, "-DEXAMPLE_SDL")])
        for item in (("../example", spec[1], spec[2]), ("tool", spec[1], "A=1"),
                     ("tool", ["draw.c", "./draw.c"], "APP"), ("tool", [], "APP"),
                     ("tool", ["missing.c"], "APP"), ("tool", ["../other.c"], "APP"), spec):
            with self.subTest(spec=item), self.assertRaises(ValueError):
                list(windows.program_sources(self.root, [spec, item]))

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()

    def test_the_updater_takes_a_linux_package(self):
        folder = self.root / "ExamplePort"
        programs = {"ExamplePort", "app/python/bin/python3", "app/cc/bin/clang", "app/cc/bin/ld.lld"}
        for name in {*update.REQUIRED, *update.LINUX.required, *programs} - {"app/version.txt"}:
            path = folder / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text({"app/edition.txt": "ExamplePort", "app/release.txt": "v1.2.3"}.get(name, name) + "\n")
            path.chmod(0o775 if name in programs else 0o664)
        windows.seal(folder / "app")
        archives = [self.root / "one.tar.gz", self.root / "two.tar.gz"]
        for archive in archives:
            linux.pack(folder, archive, 1_000_000_000)
        self.assertEqual(archives[0].read_bytes(), archives[1].read_bytes())
        with tarfile.open(archives[0]) as packed:
            self.assertEqual({(m.uid, m.gid, m.uname, m.gname, m.mtime) for m in packed}, {(0, 0, "", "", 1_000_000_000)})
            if os.name != "nt":
                self.assertEqual({m.name.partition("/")[2] for m in packed if m.isfile() and m.mode == 0o755}, programs)
                self.assertEqual({m.mode for m in packed if m.isfile()}, {0o755, 0o644})
        with patch.object(update, "PROJECT", "ExamplePort"), patch.object(update, "HOST", update.LINUX):
            update.unpack(archives[0], self.root / "new", "v1.2.3")
        names = {p.relative_to(folder).as_posix() for p in folder.rglob("*") if p.is_file()}
        self.assertEqual(names, {p.relative_to(self.root / "new").as_posix() for p in (self.root / "new").rglob("*") if p.is_file()})

    def test_the_parts_of_python_that_stay(self):
        for name in ("json/__init__.py", "ssl.py", "tarfile.py", "lib-dynload/_ssl.so", "lib-dynload/_struct.so",
                     "encodings/cp1252.py", "importlib/resources/abc.py", "test_not_a_folder.py"):
            self.assertIsNone(linux.UNUSED.match(name), name)
        for name in ("test/support/__init__.py", "tkinter/ttk.py", "site-packages/pip/__init__.py", "turtle.py",
                     "lib-dynload/_tkinter.cpython-313-x86_64-linux-gnu.so", "lib-dynload/xxsubtype.so", "config-3.13/Makefile"):
            self.assertIsNotNone(linux.UNUSED.match(name), name)

    def test_only_the_projects_own_sources_are_compiled(self):
        units, targets = windows.engine_units(self.root, ["cpu.c", "play.c"], {"one": ["glue.c"], "two": ["two/glue.c", "glue.c"]})
        self.assertEqual(units["rt_cpu.o"], KIT / "runtime/cpu.c")
        self.assertEqual(targets["two"], ["rt_cpu.o", "rt_play.o", "port_two_glue.o", "port_glue.o"])
        for sources in ({"one": ["../elsewhere.c"]}, {"one": ["glue.cpp"]}):
            with self.assertRaises(ValueError):
                windows.engine_units(self.root, ["cpu.c"], sources)

    def test_reads_what_a_program_takes_from_the_c_library(self):
        listing = ("\nplayer:     file format elf64-x86-64\n\nDYNAMIC SYMBOL TABLE:\n"
                   "0000000000000000      DF *UND*\t0000000000000000 (GLIBC_2.34) __libc_start_main\n"
                   "0000000000000000      DO *UND*\t0000000000000000 (GLIBC_2.2.5) stderr\n"
                   "0000000000000000      DF *UND*\t0000000000000000 (SDL3_0.0.0) SDL_Init\n"
                   "0000000000000000  w   D  *UND*\t0000000000000000  __gmon_start__\n"
                   "0000000000201000 g    DF .text\t0000000000000010  Base        main\n")
        build = linux.Build(self.root, self.root, self.root, {})
        with patch.object(build, "run", return_value=listing):
            self.assertEqual(build.imports(Path("player")), {"__libc_start_main": ("GLIBC_2.34", "F"), "stderr": ("GLIBC_2.2.5", "O")})
            self.assertEqual(build.glibc(Path("player")), (2, 34))


if __name__ == "__main__":
    unittest.main()
