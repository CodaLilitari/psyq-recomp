"""The packagers' own steps, without a compiler: what goes in, and that the updater takes what comes out."""
from __future__ import annotations

import os
from pathlib import Path
import re
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zipfile

KIT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(KIT / "tools"))
import psxpackage as windows  # noqa: E402
import psxpackage_linux as linux  # noqa: E402
import psxupdate as update  # noqa: E402


def windows_lines(source):
    """The lines that a compiler for Windows reads. Only the question for the system is answered, all others stay open."""
    answers = []
    for line in source.splitlines():
        word = re.match(r"\s*#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)", line)
        if not word:
            if False not in answers:
                yield line
        elif word[1].startswith("if"):
            system = re.fullmatch(r"\s*(!?)\s*(?:defined\s*\(?)?\s*(_WIN32|__linux__|__GLIBC__)\s*\)?\s*", word[2])
            answers.append((system[2] == "_WIN32") != (system[1] == "!" or word[1] == "ifndef") if system else None)
        elif word[1] == "endif":
            answers.pop()
        elif answers[-1] is not None:
            answers[-1] = not answers[-1]


class Packages(unittest.TestCase):
    def test_finished_ports_get_the_standalone_define(self):
        from unittest.mock import Mock
        app = self.root / "app"
        (self.root / "port-trial").mkdir()
        port = {"trial": windows.Port(config="trial.json", sources=())}
        with patch.object(windows, "port_units", return_value={}), patch.object(windows, "compile_units") as compile_c, \
                patch.object(windows.subprocess, "run"):
            windows.build_ports(self.root, app, self.root, [], port, ["clang"])
            self.assertEqual(compile_c.call_args.args[2], ["clang", "-DPSYQ_PORT_ONLY=1"])
        compiler = Mock(work=self.root)
        with patch.object(linux, "port_units", return_value={}), patch.object(linux, "compile_units") as compile_c, \
                patch.object(linux, "starts"):
            linux.build_ports(self.root, app, compiler, [], port)
            self.assertEqual(compile_c.call_args.args[2:], ("-DPSYQ_PORT_ONLY=1",))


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

    def wheel(self, name, *members):
        path = self.root / name
        with zipfile.ZipFile(path, "w") as z:
            for member in members:
                z.writestr(member, member)
        return {"windows": ("aa/bb/" + name, windows.digest(path))}

    def test_python_packages_go_where_python_finds_them(self):
        """Without what only their developers need, and with their licences among the notices."""
        good = self.wheel("good-1.0-cp313.whl", "good/__init__.py", "good/lib/files.py", "good/lib/help.lib", "good/tests/test_it.py",
                          "good/core.pyi", "good/include/good.h", "good.libs/one.dll", "good-1.0.dist-info/licenses/LICENSE", "good-1.0.dist-info/METADATA")
        app = self.root / "app"
        with patch.object(windows, "WHEELS", {"good": good, "bad": self.wheel("bad.whl", "../outside.py")}):
            windows.add_wheels(["good"], "windows", self.root, app, app / "python")
            self.assertEqual({p.relative_to(app).as_posix() for p in app.rglob("*") if p.is_file()}, {
                "python/good/__init__.py", "python/good/lib/files.py", "python/good.libs/one.dll", "python/good-1.0.dist-info/licenses/LICENSE",
                "python/good-1.0.dist-info/METADATA", "notices/good/LICENSE"})
            with self.assertRaisesRegex(ValueError, "Invalid path"):
                windows.add_wheels(["bad"], "windows", self.root, app, app / "elsewhere")
            (self.root / "good-1.0-cp313.whl").write_bytes(b"something else")
            with self.assertRaisesRegex(ValueError, "Expected good-1.0"):
                windows.add_wheels(["good"], "windows", self.root, app, app / "again")

    def test_the_engine_finds_its_headers_on_windows(self):
        """Its build there has the headers that the package brings for setup, and those that psxpackage.py names."""
        listed = (KIT / "tools/windows/llvm-mingw-files.txt").read_text(encoding="utf-8").split()
        there = {name.partition("include/")[2] for name in listed if name.endswith(".h")} | set(windows.MORE_HEADERS)
        asked = {}
        for path in sorted((KIT / "runtime").glob("*.[ch]")):
            for line in windows_lines(path.read_text(encoding="utf-8")):
                if include := re.match(r"\s*#\s*include\s*<([\w/.]+)>", line):
                    asked.setdefault(include[1], path.name)
        self.assertGreater(len(asked), 10)
        self.assertEqual({name: file for name, file in asked.items() if not name.startswith("SDL3/") and name not in there}, {})

    def test_the_wheels_are_for_the_python_in_the_packages(self):
        self.assertTrue(windows.PYTHON[0].startswith("python-3.13.") and linux.PYTHON[0].startswith("cpython-3.13."))
        for name, files in windows.WHEELS.items():
            for system, platform in (("windows", "win_amd64"), ("linux", "x86_64")):
                self.assertRegex(files[system][0], rf"^[0-9a-f/]+/{name}-[\d.]+-cp313-cp313-.*{platform}\.whl$")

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

    def test_mixed_build_carries_just_the_selected_c_and_glue_tools(self):
        root, app = self.root / "project", self.root / "app"
        (root / "port").mkdir(parents=True)
        for name in ("menu.c", "menu.h", "unused.c", "port_names.h", "port_glue.c", "dump.bin"):
            (root / "port" / name).write_text("test")
        windows.mixed_payload(root, app, ["readme.txt"])
        self.assertFalse(app.exists())
        windows.mixed_payload(root, app, ["port/menu.h", "port/menu.c"])
        self.assertEqual(sorted(p.name for p in (app / "port").iterdir()), ["menu.c", "menu.h"])
        self.assertTrue((app / "psyq-recomp/tools/port/glue.py").is_file())
        self.assertTrue((app / "psyq-recomp/runtime/port.h").is_file())
        for wrong in ("dump.bin", "../menu.c", "port_names.h", "port_glue.c"):
            with self.assertRaises(ValueError):
                windows.mixed_payload(root, app, ["port/" + wrong])

    def test_what_both_packages_share_follows_the_port(self):
        """Its own licence before this toolkit's copy, its tables, and an updater that asks for its files."""
        root, app = self.root / "port", self.root / "app"
        for name in ("LICENSE", "LICENSE-ADDENDUM.md", "NOTICE", "launcher/disc_setup.py", "launcher/setup_game.py",
                     "launcher/settings.tsv", "data/disc-us.json", "data/runs-us.json", "tools/build_headless.py", "config/game.json"):
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text("ours\n", encoding="utf-8")
        (root / "launcher/release.txt").write_text("v1.2.3\n", encoding="ascii")
        windows.shared_payload(root, "OpenMKSF", {"game": []}, [], app, "")
        self.assertEqual((app / "notices/OpenMKSF/NOTICE").read_text(encoding="utf-8"), "ours\n")
        self.assertEqual((app / "notices/psyq-recomp/NOTICE").read_bytes(), (KIT / "NOTICE").read_bytes())
        self.assertTrue((app / "settings.tsv").is_file())
        self.assertFalse((app / "psxmcp.py").exists())                  # nothing in this port tells it what to offer
        (root / "launcher/agent.json").write_text("{}\n", encoding="ascii")
        windows.shared_payload(root, "OpenMKSF", {"game": []}, [], app, "-EU")
        self.assertTrue((app / "psxmcp.py").is_file())
        text = (app / "psxupdate.py").read_text(encoding="utf-8")
        self.assertIn('\nPROJECT = "OpenMKSF"\nREGION = "-EU"\n', text)
        for title, tag, region in (("../port", "v1.2.3", ""), ("Port", "v1.2.3-beta", ""), ("Port", "v1.2.3", "-eu/")):
            with self.subTest(title=title, tag=tag, region=region), self.assertRaises(ValueError):
                windows.include_updater(app, title, tag, region)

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
