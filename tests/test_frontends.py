"""Run the actual command-line front ends with a synthetic guest and SDL dummy drivers."""
import base64
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

from agent_cases import AgentCases
from asm import Asm, V0
from cc import CC, EXE, EXTRA_FLAGS, WINDOWS
from keyboard_cases import KeyboardCases
from test_emit import BASE, ROOT, RUNTIME

sys.path.insert(0, str(ROOT / "tools"))
import psxmcp  # noqa: E402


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
static void observe(psx_cpu *c, uint64_t frame) {
    /* Guest output must not become protocol replies. Also verify the inputs the game sees. */
    printf("input %llu %u\n", (unsigned long long)frame, (unsigned)psx_pad_buttons[0]);
    if (getenv("TEST_AGENT_STOP")) psx_stop(PSX_STOP_EXIT, c->pc, "synthetic guest exit");
}
void psx_game_init(psx_cpu *c) {
    if (getenv("TEST_JSON_AGENT") || getenv("TEST_JSON_REFERENCE")) {
        static uint16_t pixels[1024 * 512];
        pixels[0] = 31;
        psx_gpu_load_vram(pixels);
        psx_gpu_write(c, 0x1f801814u, 0x03000000u, 4);
    }
    if (getenv("TEST_JSON_AGENT")) {
        if (psx_pad_connected[1]) exit(98);
        psx_game_frame_hook = observe;
        return;
    }
    if (getenv("TEST_AGENT")) {
        if (SDL_WasInit(0) || psx_spu_sink || psx_gpu_hw || !psx_pad_connected[1] ||
            strcmp(SDL_GetHint(SDL_HINT_AUDIO_DRIVER), "dummy") ||
            strcmp(SDL_GetHint(SDL_HINT_VIDEO_DRIVER), "dummy")) exit(97);
        puts("guest log on stdout");
        fflush(stdout);
        psx_game_frame_hook = agent_probe;
    }
    if (getenv("TEST_SCENE")) {                  /* a grey field with a red square on a lit screen */
        psx_gpu_gp1(0x03000000);
        psx_gpu_gp0(0x02808080); psx_gpu_gp0(0); psx_gpu_gp0(0x00f00100);
        psx_gpu_gp0(0xe1000500); psx_gpu_gp0(0xe407ffff);
        psx_gpu_gp0(0x600000ff); psx_gpu_gp0(0x00100020); psx_gpu_gp0(0x00400040);
    }
    if (getenv("TEST_WINDOW")) {
        int count = 0, w = 0, h = 0;
        SDL_Window **windows = SDL_GetWindows(&count);
        if (count != 1 || !SDL_GetWindowSize(windows[0], &w, &h)) abort();
        printf("window %s %dx%d%s\n", SDL_GetWindowTitle(windows[0]), w, h,
               SDL_GetWindowFlags(windows[0]) & SDL_WINDOW_NOT_FOCUSABLE ? " without focus" : "");
        printf("projection %s\n", psx_gte_widescreen_enabled() ? "wide" : "4:3");
        SDL_free(windows);
    }
    if (getenv("TEST_ANALOG")) psx_libpad_begin_analog(1);
    if (getenv("TEST_GAMEPADS")) gamepad_probe(c);
    if (getenv("TEST_KEYBOARD")) keyboard_probe(c);
    const char *keys = getenv("TEST_MOUSE_KEYS");
    if (!keys) return;
    for (; *keys; keys++) {
        SDL_Event e;
        SDL_zero(e);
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
        elif not WINDOWS and shutil.which("pkg-config") and \
                not subprocess.run(["pkg-config", "--exists", "sdl3"]).returncode:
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

    def pad_packets(self, *args, pads=2, frames=30, env=None):
        result, _ = self.launch(self.play, "--frames", str(frames), *args, pads=pads, env=env)
        self.assertEqual(result.returncode, 6, result.stderr)
        return [line[5:] for line in result.stdout.splitlines() if line.startswith("pads ")]

    def test_local_gamepads_and_hotplug(self):
        # Digital mode omits L3/R3. Analog adds them and reports RX, RY, LX, LY.
        self.assertEqual(self.pad_packets("--p2", "--stick-dpad"), [
            "41:4531 41:2ac8",
            "73:4533:40c0ff00 73:2acc:ff0070a0",
            "73:0000:80808080 73:28cc:ff0070a0",  # P2 releases R2, stays on port 2 when P1 leaves
            "73:9030:976800ff 73:28cc:ff0070a0",  # new pad on P1, D-pad overrides opposite stick
            "73:0000:80808080 73:0000:80808080",
        ])

    def test_single_player_uses_spare_after_disconnect(self):
        self.assertEqual(self.pad_packets(frames=18), [
            "41:4501 disconnected",               # left stick stays analog by default
            "73:4503:40c0ff00 disconnected",
            "73:28cc:ff0070a0 disconnected",
        ])

    def test_keyboard_player_one_gamepad_player_two(self):
        self.assertEqual(self.pad_packets("--gamepad-port", "2", "--stick-dpad", pads=1, frames=12), [
            "41:2000 41:4531", "73:2000:80808080 73:4533:40c0ff00",
        ])

    def test_scripts_override_only_the_selected_port(self):
        (self.work / "pad.txt").write_text("0 triangle 50\n")
        self.assertEqual(self.pad_packets("--p2", "--input", "pad.txt", frames=12), [
            "41:1000 41:2ac8", "73:1000:80808080 73:2acc:ff0070a0",
        ])
        self.assertEqual(self.pad_packets("--input2", "pad.txt", frames=12), [
            "41:4501 41:1000", "73:4503:40c0ff00 73:1000:80808080",
        ])

    def test_scripts_push_sticks_and_pull_the_plug(self):
        (self.work / "pad.txt").write_text("0 left-stick=-128,127+cross 8\n8 left-stick=5,-100 40\n10 right-stick=127,0+r3 5\n"
                                           "14 unplugged 6\n20 up+left-stick=64,64 8   # the last line about a stick counts\n")
        self.assertEqual(self.pad_packets("--input", "pad.txt"), [
            "41:4000 disconnected",
            "73:0004:ff80851c disconnected",
            "disconnected disconnected",
            "73:0010:8080c0c0 disconnected",
            "73:0000:8080851c disconnected",
        ])

    def test_a_game_can_begin_with_the_analog_pad_on(self):
        (self.work / "pad.txt").write_text("0 left-stick=-128,127+l3 50\n")
        self.assertEqual(self.pad_packets("--input", "pad.txt", frames=8, env={"TEST_ANALOG": "1"}),
                         ["73:0002:808000ff disconnected"])

    def test_a_gamepad_vibrates_as_the_game_has_its_motors_turn(self):
        result, _ = self.launch(self.play, "--frames", "40", pads=1, env={"TEST_MOTORS": "1"})
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertEqual([line for line in result.stdout.splitlines() if line.startswith("motors")],
                         ["motors 8080 ffff", "motors 0000 0000"])

    def test_scripts_refuse_what_is_no_button_and_no_stick(self):
        for part in ("left-stick=128,0", "right-stick=0,-129", "left-stick=1", "left-stick=1,2,3", "stick=1,2", "unplug", "crosss"):
            (self.work / "bad.txt").write_text(f"0 up+{part} 5\n")
            result, _ = self.launch(self.headless, "--input", "bad.txt", "--frames", "2")
            self.assertEqual((result.returncode, f"unknown button '{part}'" in result.stderr), (70, True), part + result.stderr)

    def test_host_errors_do_not_alias_wait_or_spin(self):
        for binary in [self.headless, self.play]:
            if binary is None:
                continue
            (self.work / "short.mcd").write_bytes(b"no memory card")
            for options, code, reason in [(("--disable-device", "BAD"), 64, "unknown device in --disable-device: BAD"),
                                          (("--disc", "absent.bin"), 70, "absent.bin: "),
                                          (("--card", "short.mcd"), 70, "short.mcd: a memory card image is 131072 bytes, this file is 14"),
                                          (("--card", "absent/new.mcd"), 70, "absent/new.mcd: ")]:
                result, report = self.launch(binary, "--frames", "3", *options)
                self.assertEqual(result.returncode, code, result.stderr)
                self.assertTrue(result.stderr.splitlines()[-1].startswith(reason), result.stderr)
                self.assertFalse(report.exists())

    def test_play_exits_on_cycle_budget_alone(self):
        result, report = self.launch(self.play, "--budget", "50000", "--unthrottled")
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertIn("stop: budget used up", report.read_text())

    def test_only_the_headless_runner_stops_when_nothing_happens(self):
        """A still picture can last. Bring-up wants to hear of it, a player wants to go on playing."""
        result, report = self.launch(self.headless, "--frames", "200")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("with nothing new", report.read_text())
        result, report = self.launch(self.play, "--frames", "200", "--unthrottled")
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertIn("200 frames", report.read_text())

    def test_window_name_and_size(self):
        """SDL's dummy screen is 1024x768, too small for more than the least size."""
        for options, shown in (((), "psyq-recomp play 960x720"),
                               (("--scale", "2", "--title", "A port", "--aspect", "16:9"), "A port 852x480"),
                               (("--no-focus",), "psyq-recomp play 960x720 without focus")):
            result, _ = self.launch(self.play, "--frames", "3", *options, env={"TEST_WINDOW": "1"})
            self.assertEqual(result.returncode, 6, result.stderr)
            self.assertIn("window " + shown + "\n", result.stdout)
        self.assertEqual(self.launch(self.play, "--scale", "0")[0].returncode, 64)

    def test_an_automatic_renderer_never_insists_on_the_graphics_card(self):
        options = ("--frames", "3", "--fullscreen", "--res-scale", "4", "--gpu-driver", "nonesuch")
        for renderer, code in (("auto", 6), ("gpu", 70)):
            result, _ = self.launch(self.play, "--renderer", renderer, *options)
            self.assertEqual(result.returncode, code, result.stderr)

    def test_the_report_tells_what_this_computer_brought(self):
        """The graphics check in psxmcp.py reads these lines."""
        result, report = self.launch(self.play, "--frames", "30")
        self.assertEqual(result.returncode, 6, result.stderr)
        host = re.search(r"\nsound: none \(muted\)\nreal time: ([\d.]+) s, [\d.]+ frames a second; the slowest took [\d.]+ ms "
                         r"\(frame \d+\), (\d+) of 29 more than the console's 16\.7 ms\n", report.read_text())
        self.assertTrue(host, report.read_text())
        self.assertGreater(float(host[1]), 0.45)            # 29 turns of 16.7 ms
        self.assertLess(int(host[2]), 15)                   # the wait for its turn is not a frame's own time
        self.assertNotIn("graphics card: ", report.read_text())     # the processor drew

    def test_graphics_check_with_a_player(self):
        """What the MCP adapter asks for and reads, with a real player. Its own tests use a stand-in."""
        if self.play is None:
            self.skipTest("SDL3 development files unavailable")
        app = self.work / "app"
        app.mkdir()
        for name, text in (("edition.txt", "ExamplePort"), ("version.txt", "1"), ("buttons.txt", "3 cross\n"),
                           ("agent.json", '{"scene": {"target": "loop", "input": "buttons.txt", "frames": 9}}')):
            (app / name).write_text(text, encoding="ascii")
        (app / "data").mkdir()
        (app / "data/disc-us.json").write_text("{}", encoding="ascii")
        (self.work / "game").mkdir()
        setup = SimpleNamespace(PROJECT="ExamplePort", home=lambda: self.work,
                                agent_command=lambda *_: [self.play, "../loop.exe", "--agent"])
        env = dict(SDL_VIDEO_DRIVER="dummy" if WINDOWS else "offscreen", SDL_AUDIO_DRIVER="dummy", TEST_SCENE="1")
        with patch.dict(os.environ, env), patch.dict(sys.modules, setup_game=setup):
            for scale, size in ((1, (256, 240)), (4, psxmcp.WINDOW[False])):
                reply = psxmcp.dispatch(psxmcp.Session(app), {
                    "jsonrpc": "2.0", "id": 1, "method": "tools/call",
                    "params": {"name": "graphics", "arguments": {"preset": "scene", "scale": scale}}})["result"]
                text = reply["content"][0]["text"]
                if reply["isError"] and text.startswith("SDL GPU backend failed"):
                    self.skipTest(text)
                self.assertFalse(reply["isError"], text)
                got = json.loads(text)
                self.assertEqual((got["width"], got["height"]), size)
                self.assertIn(f"{scale}x internal scale, 4:3", got["renderer"])
                self.assertRegex(got["sound"], r"^dummy, .+ Hz$")
                self.assertRegex(got["real_time"], r"^[\d.]+ s, .+ of 8 more than")
                self.assertEqual(got.get("unlike_software_renderer"), "0.0 % of the pixels" if scale == 1 else None)
                # The PNG's only data block starts at byte 41. Each row begins with the number of its filter, none.
                rows = zlib.decompress(base64.b64decode(reply["content"][1]["data"])[41:])
                for x, y, low, high in ((64, 48, (240, 0, 0), (255, 0, 0)), (200, 200, (125, 125, 125), (135, 135, 135))):
                    i = (y * size[1] // 240) * (3 * size[0] + 1) + 1 + 3 * (x * size[0] // 256)
                    self.assertTrue(all(a <= c <= b for a, c, b in zip(low, rows[i:i + 3], high)), (scale, x, y, rows[i:i + 3]))

    def test_volume_leaves_the_sound_device_open(self):
        command, env = self.command(self.play, "--frames", "3", "--volume", "0", "--report", "sound.txt")
        command.remove("--mute")
        result = subprocess.run(command, cwd=self.work, env=env, timeout=12, capture_output=True, text=True)
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertRegex((self.work / "sound.txt").read_text(), r"\nsound: dummy, .+, \d+ Hz\n")
        self.assertEqual(self.launch(self.play, "--volume", "101")[0].returncode, 64)

    def test_no_wide_projection_without_the_renderer_that_shows_it(self):
        """The software renderer shows 4:3 only. A wide projection would squeeze everything in 3D."""
        result, _ = self.launch(self.play, "--frames", "3", "--aspect", "16:9-wide", env={"TEST_WINDOW": "1"})
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertIn("projection 4:3\n", result.stdout)
        self.assertIn("no hardware renderer: the picture stays 4:3\n", result.stderr)

    def test_escape_releases_capture_and_ignores_repeat(self):
        result, report = self.launch(self.play, "--frames", "3", "--mouse", keys="CER")
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertIn("3 frames", report.read_text())

    def test_second_escape_quits(self):
        result, report = self.launch(self.play, "--frames", "60", "--mouse", keys="CEE")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(report.exists())

    def agent(self, commands, *options, stop=False):
        if self.play is None:
            self.skipTest("SDL3 development files unavailable")
        # The controller uses ASCII relative names even under a Unicode profile on Windows.
        work = self.work / (self._testMethodName + "-遊")
        work.mkdir(exist_ok=True)
        shutil.copyfile(self.work / "loop.exe", work / "boot")
        if "--disc" in options and "disc.bin" in options:
            (work / "disc.bin").write_bytes(bytes(2352))
        env = dict(os.environ, TEST_JSON_AGENT="1", SDL_VIDEO_DRIVER="no-video", SDL_AUDIO_DRIVER="no-audio")
        if stop:
            env["TEST_AGENT_STOP"] = "1"
        result = subprocess.run([self.play, "boot", *options, "--agent-stdio"], cwd=work,
                                input=commands, env=env, timeout=12, capture_output=True)
        return result, [json.loads(line) for line in result.stdout.splitlines()], work

    def test_agent_pauses_at_vblank_and_holds_input(self):
        result, replies, work = self.agent(
            b"state\r\nstep 2 0\nstep 3 16384\nstep 1 0\nstate\nshot\nquit\nstate\n",
            "--disc", "disc.bin", "--renderer", "cpu", "--stack", "0x801fff00")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([s["frame"] for s in replies], [1, 3, 6, 7, 7, 7])
        self.assertEqual([s["buttons"] for s in replies], [0, 0, 16384, 0, 0, 0])
        self.assertEqual(replies[3:], [replies[3]] * 3)
        self.assertEqual(result.stderr.splitlines(), [b"input 1 0", b"input 2 0", b"input 3 16384",
                                                     b"input 4 16384", b"input 5 16384", b"input 6 0"])
        reference = self.work / "reference.ppm"
        run, report = self.launch(self.play, "--frames", "7", "--frame", reference, "--unthrottled",
                                  env={"TEST_JSON_REFERENCE": "1"})
        self.assertEqual(run.returncode, 6, run.stderr)
        self.assertIn(f'{replies[-1]["cycles"]} cycles, 7 frames', report.read_text())
        self.assertEqual((work / "agent.ppm").read_bytes(), reference.read_bytes())
        self.assertTrue(reference.read_bytes().split(b"\n", 3)[3].startswith(b"\xff\x00\x00"))

    def test_agent_invalid_commands_never_step_and_eof_exits(self):
        invalid = [b"step 0 0", b"step 7201 0", b"step 1 65536", b"step 1 -1", b"step 1 0x10",
                   b"step 1 1 extra", b"step 1 0\0", b"X" * 126 + b"step 1 0", b"quit now", b"shot file"]
        result, replies, work = self.agent(b"\n".join(invalid) + b"\nstate\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(replies), len(invalid) + 1)
        self.assertTrue(all("error" in r for r in replies[:-1]))
        self.assertEqual(replies[-1]["frame"], 1)
        self.assertEqual(list(work.iterdir()), [work / "boot"])

    def test_agent_reports_capture_conflict_and_interrupted_step(self):
        result, replies, work = self.agent(b"shot\nshot\nstep 2 65535\n", stop=True)
        self.assertEqual(result.returncode, 5, result.stderr)
        self.assertEqual(replies[0]["frame"], 1)
        self.assertIn("error", replies[1])
        self.assertIn("error", replies[2])
        self.assertTrue((work / "agent.ppm").read_bytes().startswith(b"P6\n"))

    def test_agent_rejects_other_modes_before_io(self):
        forbidden = ["--input", "--card", "--trace", "--report", "--frame", "--vram-out", "--host",
                     "--join", "--relay", "--mouse-script", "--dump-textures", "--frames"]
        for args in [(opt, "1") for opt in forbidden] + [("--renderer", "gpu"), ("--disc",), ("--card",),
                                                        ("--agent",), ("--agent-stdio",), ("--stack", "0x1z")]:
            with self.subTest(args=args):
                result, replies, work = self.agent(b"", *args)
                self.assertEqual(result.returncode, 64, result.stderr)
                self.assertEqual(replies, [])
                self.assertEqual(list(work.iterdir()), [work / "boot"])
