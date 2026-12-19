"""Run the actual command-line front ends with a synthetic guest and SDL dummy drivers."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

from agent_cases import AgentCases
from asm import Asm, V0
from cc import CC, EXE, EXTRA_FLAGS, WINDOWS
from keyboard_cases import KeyboardCases
from test_emit import BASE, ROOT, RUNTIME


# Queue events inside our own SDL process. No desktop input or real window is involved.
SDL_GAME = r"""
#include <SDL3/SDL.h>
#include <stdlib.h>
#include "devices.h"
void gamepad_probe(psx_cpu *c);
void keyboard_probe(psx_cpu *c);
static void agent_probe(psx_cpu *c, uint64_t frame) {
    fprintf(stderr, "pads %llu %04x %04x\n", (unsigned long long)frame, psx_pad_buttons[0], psx_pad_buttons[1]);
    /* Paint a red or green stripe according to port one. */
    psx_gpu_gp0(psx_pad_buttons[0] ? 0x020000ff : 0x0200ff00);
    psx_gpu_gp0(0);
    psx_gpu_gp0(0x00010010);
    if (frame == 2 && getenv("TEST_AGENT_EXIT")) psx_stop(PSX_STOP_EXIT, c->pc, "end of test");
}
void psx_game_init(psx_cpu *c) {
    if (getenv("TEST_AGENT")) {
        if (SDL_WasInit(0) || psx_spu_sink || psx_gpu_hw || !psx_pad_connected[1] ||
            strcmp(SDL_GetHint(SDL_HINT_AUDIO_DRIVER), "dummy") ||
            strcmp(SDL_GetHint(SDL_HINT_VIDEO_DRIVER), "dummy")) exit(97);
        puts("guest log on stdout");
        fflush(stdout);
        psx_game_frame_hook = agent_probe;
    }
    if (getenv("TEST_GAMEPADS")) gamepad_probe(c);
    if (getenv("TEST_KEYBOARD")) keyboard_probe(c);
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
class Frontends(AgentCases, KeyboardCases, unittest.TestCase):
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
        probes = [ROOT / "tests/gamepad_probe.c", ROOT / "tests/keyboard_probe.c"]
        subprocess.run([*common, rt / "play.c", rt / "gpu_hw.c", rt / "png_io.c", "test_game.c", *probes, *objects,
                        *flags, *libraries, "-o", cls.play], cwd=cls.work, check=True, timeout=90)

    def command(self, binary, *args, keys="", keyboard="", pads=0, env=None):
        if binary is None:
            self.skipTest("SDL3 development files unavailable")
        options = ["--renderer", "cpu", "--mute"] if binary == self.play else []
        child_env = dict(os.environ, SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy",
                         SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS="1",
                         SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT="0xfafa/0x1111", TEST_MOUSE_KEYS=keys)
        for var, value in (("TEST_GAMEPADS", pads), ("TEST_KEYBOARD", keyboard)):
            child_env.pop(var, None)
            if value:
                child_env[var] = str(value)
        child_env.update(env or {})
        return [binary, "loop.exe", *options, *args], child_env

    def launch(self, binary, *args, **kwargs):
        command, child_env = self.command(binary, *args, **kwargs)
        report = self.work / (self._testMethodName + ".txt")
        result = subprocess.run([*command, "--report", report], cwd=self.work, env=child_env,
                                timeout=12, capture_output=True, text=True)
        return result, report

    def pad_packets(self, *args, pads=2, frames=30):
        result, _ = self.launch(self.play, "--frames", str(frames), *args, pads=pads)
        self.assertEqual(result.returncode, 6, result.stderr)
        return [line[5:] for line in result.stdout.splitlines() if line.startswith("pads ")]

    def test_local_gamepads_and_hotplug(self):
        # Digital mode omits L3/R3. Analog adds them and reports RX, RY, LX, LY.
        self.assertEqual(self.pad_packets("--p2", "--stick-dpad"), [
            "41:4531 41:2ac8",
            "73:4533:40c0ff00 73:2acc:ff0080a0",
            "73:0000:80808080 73:28cc:ff0080a0",  # P2 releases R2, stays on port 2 when P1 leaves
            "73:9030:808000ff 73:28cc:ff0080a0",  # new pad on P1, D-pad overrides opposite stick
            "73:0000:80808080 73:0000:80808080",
        ])

    def test_single_player_uses_spare_after_disconnect(self):
        self.assertEqual(self.pad_packets(frames=18), [
            "41:4501 disconnected",               # left stick stays analog by default
            "73:4503:40c0ff00 disconnected",
            "73:28cc:ff0080a0 disconnected",
        ])

    def test_keyboard_player_one_gamepad_player_two(self):
        self.assertEqual(self.pad_packets("--gamepad-port", "2", "--stick-dpad", pads=1, frames=12), [
            "41:2000 41:4531", "73:2000:80808080 73:4533:40c0ff00",
        ])

    def test_scripts_override_only_the_selected_port(self):
        (self.work / "pad.txt").write_text("0 triangle 50\n")
        self.assertEqual(self.pad_packets("--p2", "--input", "pad.txt", frames=12), [
            "41:1000 41:2ac8", "73:1000:80808080 73:2acc:ff0080a0",
        ])
        self.assertEqual(self.pad_packets("--input2", "pad.txt", frames=12), [
            "41:4501 41:1000", "73:4503:40c0ff00 73:1000:80808080",
        ])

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
