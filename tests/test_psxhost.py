"""The one-time setup's steps on this system (tools/psxhost.py)."""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

KIT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(KIT / "tests"), str(KIT / "tools")]
import cc  # noqa: E402
import psxhost  # noqa: E402


class Host(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()

    def test_files_are_found_whatever_their_case(self):
        folder = self.root / "Disc Images"
        folder.mkdir()
        file = folder / "Game (USA).BIN"
        file.write_bytes(b"x")
        for wanted in ("Disc Images/Game (USA).BIN", "disc images/game (usa).bin"):
            self.assertTrue(psxhost.existing(self.root / wanted).samefile(file))
        missing = folder / "Other.bin"
        self.assertEqual(psxhost.existing(missing), missing)
        try:
            (folder / "GAME (USA).bin").write_bytes(b"y")
        except OSError:
            return
        if len(list(folder.iterdir())) == 2:                         # case matters here
            self.assertEqual(psxhost.existing(file), file)           # an exact name wins
            unclear = folder / "game (usa).bin"
            self.assertEqual(psxhost.existing(unclear), unclear)     # no guess between two

    def test_the_compiler_is_not_led_astray(self):
        with patch.dict(os.environ, CPATH="/somewhere", LD_LIBRARY_PATH="/else", LD_PRELOAD="overlay.so", KEPT="yes"):
            compiler = psxhost.Compiler(self.root / "app", self.root)
        self.assertEqual(compiler.env["KEPT"], "yes")
        self.assertFalse({"CPATH", "LD_LIBRARY_PATH", "LD_PRELOAD"} & set(compiler.env))
        self.assertEqual(compiler.env["PATH"].split(os.pathsep)[0], str(self.root / "app/cc/bin"))

    @unittest.skipIf(psxhost.WINDOWS, "Windows names its folder itself")
    def test_the_data_folder_follows_the_desktop_standard(self):
        for given, expected in ((str(self.root / "data"), self.root / "data"), ("", self.root / ".local/share"),
                                ("relative", self.root / ".local/share")):
            with patch.dict(os.environ, HOME=str(self.root), XDG_DATA_HOME=given):
                self.assertEqual(psxhost.data_folder(), expected)

    def test_the_steps_that_make_a_player(self):
        app, player = self.root / "app", self.root / "game" / psxhost.program("demo-play")
        (app / "engine").mkdir(parents=True)
        (app / "engine/objects.json").write_text('{"demo": ["rt_play.o", "port_glue.o"], "other": ["rt_play.o"]}')
        compiler = psxhost.Compiler(app, self.root)
        command = [str(part) for part in compiler.compile("recomp_000.c")]
        self.assertEqual(command[0], str(app / "cc/bin" / psxhost.program("clang")))
        self.assertEqual(command[command.index("-c") + 1], "recomp_000.c")
        self.assertEqual(command[command.index("-o") + 1], "recomp_000.o")
        link = [str(part) for part in compiler.link("demo", player, ["recomp_000.c", "recomp_table.c"])]
        self.assertEqual(link[link.index("-o") + 1], str(player))
        for name in ("recomp_000.o", "recomp_table.o", str(app / "engine/rt_play.o"), str(app / "engine/port_glue.o")):
            self.assertEqual(link.count(name), 1, name)
        if not psxhost.WINDOWS:                                      # nothing from the player's own system
            self.assertIn("-nostdlibinc", command)
            self.assertFalse([part for part in link if part.startswith("-l")])


class Header(unittest.TestCase):
    @unittest.skipIf(cc.CC is None or cc.WINDOWS, "needs a C11 compiler on Linux or macOS")
    def test_the_small_header_is_enough_for_translated_code(self):
        """A Linux player's computer has no C library headers, so psx.h may only need the compiler's own and ours."""
        own = subprocess.run([cc.CC, "-print-file-name=include"], capture_output=True, text=True, check=True).stdout.strip()
        with tempfile.TemporaryDirectory() as temp:
            source = Path(temp) / "code.c"
            source.write_text('#include "psx.h"\nuint32_t f(psx_cpu *c) { psx_sw(c, 4, 1, 0); return psx_lw(c, 4, 0); }\n')
            subprocess.run([cc.CC, "-std=c11", "-ffreestanding", "-nostdinc", "-isystem", KIT / "tools/linux/include",
                            "-isystem", own, "-I", KIT / "runtime", "-Wall", "-Werror", "-c", source,
                            "-o", Path(temp) / "code.o"], check=True)


if __name__ == "__main__":
    unittest.main()
