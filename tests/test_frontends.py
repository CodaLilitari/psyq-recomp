"""Run the actual command-line front ends with a synthetic guest and SDL dummy drivers."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

from asm import Asm, V0
from cc import CC, EXE, EXTRA_FLAGS, WINDOWS
from test_emit import BASE, ROOT, RUNTIME


# Queue events inside our own SDL process. No desktop input or real window is involved.
SDL_GAME = r"""
#include <SDL3/SDL.h>
#include <stdlib.h>
#include "runtime.h"
void psx_game_init(psx_cpu *c) {
    (void)c;
    const char *keys = getenv("TEST_MOUSE_KEYS");
    if (!keys) return;
    for (; *keys; keys++) {
        SDL_Event e = {0};
        e.type = SDL_EVENT_KEY_DOWN;
        e.key.scancode = *keys == 'C' ? SDL_SCANCODE_F5 : SDL_SCANCODE_ESCAPE;
        e.key.repeat = *keys == 'R';
        if (!SDL_PushEvent(&e)) abort();
    }
    SDL_Delay(100); /* allow the main thread to handle the entire sequence before the first vblank */
}
"""


@unittest.skipUnless(CC, "needs a C11 compiler")
class Frontends(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory(prefix="psyq-runners-")
        cls.addClassCleanup(folder.cleanup)
        cls.work = Path(folder.name)
        rt = ROOT / "runtime"
        loop = Asm(BASE)
        loop.label("main")
        loop.addiu(V0, V0, 1)
        loop.j("main")
        loop.nop()
        (cls.work / "loop.exe").write_bytes(loop.exe("main"))
        subprocess.run([sys.executable, "-B", str(ROOT / "recomp/psxrecomp.py"), "loop.exe", "--out", "."],
                       cwd=cls.work, check=True, stdout=subprocess.DEVNULL, timeout=30)
        common = [CC, "-std=c11", "-O1", "-fwrapv", "-fno-strict-aliasing", *EXTRA_FLAGS, "-I", str(rt)]
        sources = [*(rt / f for f in RUNTIME + ["net.c"]), *cls.work.glob("recomp_*.c")]
        subprocess.run([*common, "-c", *sources], cwd=cls.work, check=True, timeout=120)
        objects = [*cls.work.glob("*.o"), *cls.work.glob("*.obj")]
        libraries = ["-lws2_32"] if WINDOWS else []
        cls.headless = cls.work / ("headless" + EXE)
        subprocess.run([*common, rt / "headless.c", rt / "game_none.c", *objects, *libraries, "-o", cls.headless],
                       cwd=cls.work, check=True, timeout=60)
        cls.play = None
        if WINDOWS and os.environ.get("SDL3_DIR"):
            sdl = Path(os.environ["SDL3_DIR"]).resolve()
            lib = sdl / "lib/x64"
            shutil.copyfile(lib / "SDL3.dll", cls.work / "SDL3.dll")
            flags = ["-I", sdl / "include", lib / "SDL3.lib"]
        elif shutil.which("pkg-config") and not subprocess.run(["pkg-config", "--exists", "sdl3"]).returncode:
            flags = shlex.split(subprocess.check_output(["pkg-config", "--cflags", "--libs", "sdl3"], text=True))
        else:
            return
        (cls.work / "test_game.c").write_text(SDL_GAME)
        cls.play = cls.work / ("play" + EXE)
        subprocess.run([*common, rt / "play.c", rt / "gpu_hw.c", rt / "png_io.c", "test_game.c", *objects,
                        *flags, *libraries, "-o", cls.play], cwd=cls.work, check=True, timeout=90)

    def launch(self, binary, *args, keys=""):
        if binary is None:
            self.skipTest("SDL3 development files unavailable")
        options = ["--renderer", "cpu", "--mute"] if binary == self.play else []
        report = self.work / (self._testMethodName + ".txt")
        result = subprocess.run([binary, "loop.exe", *options, *args, "--report", report], cwd=self.work,
                                env=dict(os.environ, SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy",
                                         TEST_MOUSE_KEYS=keys), timeout=12, capture_output=True, text=True)
        return result, report

    def test_host_errors_do_not_alias_wait_or_spin(self):
        for binary in [self.headless, self.play]:
            if binary is None:
                continue
            for options, code in [(("--disable-device", "BAD"), 64), (("--disc", "absent.bin"), 70)]:
                result, report = self.launch(binary, "--frames", "3", *options)
                self.assertEqual(result.returncode, code, result.stderr)
                self.assertFalse(report.exists())

    def test_play_exits_on_cycle_budget_alone(self):
        result, report = self.launch(self.play, "--budget", "50000", "--unthrottled")
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertIn("stop: budget used up", report.read_text())

    def test_escape_releases_capture_and_ignores_repeat(self):
        result, report = self.launch(self.play, "--frames", "3", "--mouse", keys="CER")
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertIn("3 frames", report.read_text())

    def test_second_escape_quits(self):
        result, report = self.launch(self.play, "--frames", "60", "--mouse", keys="CEE")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(report.exists())
