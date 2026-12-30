"""Offline MCP regressions. Synthetic pad schedules, frames and player pipes only."""
from __future__ import annotations

import base64
from contextlib import redirect_stdout
import hashlib
import io
import json
import os
from pathlib import Path
from queue import Empty
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, call, patch
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import psxmcp as mcp  # noqa: E402

# Whitespace in pixel data, distinct rows, zero and high bytes must round-trip.
PIXELS = b"\n\r \xff\x00\x01\x80\x02\x03\x04\x05\x00"
PPM = b"P6\n2 2\n255\n" + PIXELS


class Inputs(unittest.TestCase):
    def test_masks_and_releases(self):
        self.assertEqual(mcp.holds({"frames": 7200}), [(7200, 0, 0)])
        self.assertEqual(mcp.holds({"sequence": [
            {"frames": 1, "p1": ["start", "cross", "start"], "p2": ["left", "square"]},
            {"frames": 2, "p2": ["l1", "r2"]},
        ]}), [(1, 0x4008, 0x8080), (2, 0, 0x0600)])

    def test_reject_invalid_or_excessive_holds(self):
        bad = [{}, {"frames": 2, "path": "unknown"}, {"sequence": []}, {"sequence": [1]},
               {"frames": 1, "sequence": [{"frames": 2}]},
               {"sequence": [{"frames": 1}] * 129},
               {"sequence": [{"frames": 7200}, {"frames": 1}]}]
        bad += [{"frames": n} for n in (True, 1.0, "3", 0, -1, 7201)]
        bad += [{"frames": 1, "p1": p} for p in ("up", None, ["a"], [1], ["up"] * 17)]
        for args in bad:
            with self.subTest(args=args), self.assertRaises(ValueError):
                mcp.holds(args)

    def test_preset_stops_before_sampling_checkpoint(self):
        script = "# start paused at frame 1\n1-3 up\n2 CROSS+Start 3 # overlap\n6 right\n12 down"
        self.assertEqual(mcp.preset_holds(script, 1), [])
        self.assertEqual(mcp.preset_holds(script, 12), [
            [1, 0x10, 0], [2, 0x4018, 0], [1, 0x4008, 0], [1, 0, 0], [6, 0x20, 0],
        ])

    def test_malformed_presets_fail_cleanly(self):
        for script, frame in (("3", 10), ("3 nope", 10), ("", True), ("", 0), ("", 7201)):
            with self.subTest(script=script, frame=frame), self.assertRaises(ValueError):
                mcp.preset_holds(script, frame)


class Frame(unittest.TestCase):
    def test_png_dimensions_rgb_scanlines_and_checksums(self):
        png, w, h = mcp.frame_png(PPM)
        self.assertEqual((w, h), (2, 2))
        stream = io.BytesIO(png)
        self.assertEqual(stream.read(8), b"\x89PNG\r\n\x1a\n")
        chunks = {}
        for name in (b"IHDR", b"IDAT", b"IEND"):
            size, kind = struct.unpack(">I4s", stream.read(8))
            self.assertEqual(kind, name)
            chunks[kind] = stream.read(size)
            self.assertEqual(struct.unpack(">I", stream.read(4))[0], zlib.crc32(kind + chunks[kind]))
        self.assertEqual(struct.unpack(">IIBBBBB", chunks[b"IHDR"]), (2, 2, 8, 2, 0, 0, 0))
        self.assertEqual(zlib.decompress(chunks[b"IDAT"]), b"\0" + PIXELS[:6] + b"\0" + PIXELS[6:])
        self.assertEqual(chunks[b"IEND"], b"")
        self.assertEqual(stream.read(), b"")

    def test_reject_invalid_truncated_oversized_or_extra_data(self):
        wide, tall = b"P6\n1025 1\n255\n" + bytes(3075), b"P6\n1 513\n255\n" + bytes(1539)
        for data in (b"", PPM[1:], PPM[:-1], PPM + b"\0", PPM.replace(b"255", b"127"), b"P6\n0 1\n255\n", wide, tall):
            with self.subTest(header=data[:16]), self.assertRaises(ValueError):
                mcp.frame_png(data)
        self.assertEqual(mcp.frame_png(wide, mcp.WINDOW[True])[1:], (1025, 1))      # a window's picture is larger

    def test_how_much_two_pictures_differ(self):
        self.assertEqual(mcp.unlike(PPM, PPM), 0)
        near, far = bytearray(PPM), bytearray(PPM)
        near[-3] += 9                       # the console's 32 steps lie 8 or 9 of the 255 levels apart
        far[-3] += 10
        far[-1] += 200                      # in the same pixel
        self.assertEqual((mcp.unlike(PPM, bytes(near)), mcp.unlike(bytes(far), PPM)), (0, 25))
        with self.assertRaises(ValueError):
            mcp.unlike(PPM, b"P6\n4 1\n255\n" + PIXELS)


class Protocol(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        app = root / "app"
        (app / "data").mkdir(parents=True)
        (app / "edition.txt").write_text("ExamplePort", encoding="ascii")
        (app / "version.txt").write_text("build", encoding="ascii")
        (app / "agent.json").write_text('{"first":{"target":"demo"}}', encoding="ascii")
        (app / "data/disc-us.json").write_text('{"system_cnf":{"STACK":"8000"}}', encoding="ascii")
        (root / "ExamplePort/us/game").mkdir(parents=True)
        self.session = mcp.Session(app)
        self.addCleanup(self.session.stop)
        self.setup = SimpleNamespace(PROJECT="ExamplePort", TARGETS=["demo"], DISC="demo.bin",
                                     player=lambda target: "test.exe", executable=lambda *args: "demo.exe",
                                     cached=Mock(return_value=True))
        self.spawn = Mock(side_effect=AssertionError("A real child must never be started"))
        for ctx in (patch.dict(os.environ, LOCALAPPDATA=str(root)),
                    patch.dict(sys.modules, setup_game=self.setup),
                    patch.object(mcp.subprocess, "Popen", self.spawn)):
            ctx.start()
            self.addCleanup(ctx.stop)

    def player(self, replies=""):
        child = Mock(stdout=io.StringIO("READY 1 100\n" + replies))
        child.poll.return_value = None
        self.spawn.side_effect = None
        self.spawn.return_value = child
        return child

    def rpc(self, method, **params):
        reply = mcp.dispatch(self.session, {"jsonrpc": "2.0", "id": "x", "method": method, "params": params})
        self.assertEqual((reply["jsonrpc"], reply["id"]), ("2.0", "x"))
        return reply

    def tool(self, name, args=None, *, error=False):
        result = self.rpc("tools/call", name=name, arguments={} if args is None else args)["result"]
        self.assertEqual(result["isError"], error, result["content"][0])
        return result["content"]

    def state(self, name="state", **args):
        return json.loads(self.tool(name, args)[0]["text"])

    def test_stop_waits_while_windows_still_holds_the_folder(self):
        self.player()
        self.state("start")
        folder, cleanup, held = self.session.temp, self.session.temp.cleanup, [PermissionError(13, "in use")] * 2

        def busy():
            if held:
                raise held.pop()
            cleanup()

        with patch.object(folder, "cleanup", busy), patch.object(mcp.time, "sleep") as wait:
            self.assertEqual(self.state("stop"), {"running": False})
        self.assertEqual(wait.call_args_list, [call(0.1), call(0.4)])
        self.assertFalse(Path(folder.name).exists())

    def test_the_setup_module_says_where_the_game_is(self):
        elsewhere = self.session.app.parent / "elsewhere"
        (elsewhere / "game").mkdir(parents=True)
        self.setup.home = lambda: elsewhere
        self.player()
        with patch.dict(os.environ):
            del os.environ["LOCALAPPDATA"]
            self.state("start")
        self.assertEqual(self.spawn.call_args.args[0][0], elsewhere / "game/test.exe")
        self.assertEqual(self.setup.cached.call_args.args[0], elsewhere / "game")

    def test_negotiation_and_tool_discovery(self):
        for requested, accepted in (("2024-11-05", "2024-11-05"), ("unknown", mcp.VERSIONS[0])):
            info = self.rpc("initialize", protocolVersion=requested)["result"]
            self.assertEqual(info["protocolVersion"], accepted)
            self.assertEqual(info["serverInfo"]["name"], "ExamplePort")
            self.assertIn("tools", info["capabilities"])
        schemas = {t["name"]: t["inputSchema"] for t in self.rpc("tools/list")["result"]["tools"]}
        self.assertEqual(set(schemas), {"start", "step", "state", "screenshot", "stop"})
        self.assertEqual(schemas["start"]["properties"]["preset"]["enum"], ["first"])
        self.assertTrue(all(s["additionalProperties"] is False for s in schemas.values()))
        self.assertEqual(self.rpc("ping")["result"], {})
        self.assertEqual(self.rpc("missing")["error"]["code"], -32601)

    def test_notifications_and_invalid_requests_do_not_run_tools(self):
        request = {"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "start"}}
        with patch.object(self.session, "call") as run:
            self.assertIsNone(mcp.dispatch(self.session, request))
            for bad in ([], {}, dict(request, id=[]), dict(request, id=True)):
                with self.subTest(bad=bad):
                    result = mcp.dispatch(self.session, bad)
                    self.assertEqual(result["error"]["code"], -32600)
                    self.assertIsNone(result["id"])
            self.assertEqual(mcp.dispatch(self.session, dict(request, id=0, params=[]))["error"]["code"], -32602)
            run.assert_not_called()

    def test_stdio_parse_error_recovers_and_eof_stops_player(self):
        self.player()
        self.state("start")
        src = io.TextIOWrapper(io.BytesIO(
            b'{bad json}\n{"jsonrpc":"2.0","method":"notifications/initialized"}\n'
            b'{"jsonrpc":"2.0","id":0,"method":"ping"}\n'))
        out = io.StringIO()
        with src, patch.object(mcp, "Session", return_value=self.session), patch.object(sys, "stdin", src), \
                patch.object(sys, "argv", ["psxmcp.py"]), redirect_stdout(out):
            mcp.main()
        error, pong = map(json.loads, out.getvalue().splitlines())
        self.assertEqual(error["error"]["code"], -32700)
        self.assertEqual(pong, {"jsonrpc": "2.0", "id": 0, "result": {}})
        self.assertIsNone(self.session.child)

    def test_no_external_launch_or_unverified_start(self):
        for name, args in (("start", {"preset": "other"}), ("start", {"path": "example.exe"}),
                           ("state", []), ("step", {"frames": 1}), ("screenshot", {}), ("unknown", {})):
            with self.subTest(name=name, args=args):
                self.tool(name, args, error=True)
        self.setup.cached.return_value = False
        self.tool("start", error=True)
        self.spawn.assert_not_called()
        self.assertFalse(self.state()["running"])

    def test_two_pad_sequence_and_stop(self):
        child = self.player("READY 3 999\nREADY 4 1100\n")
        self.assertEqual(self.state("start")["frame"], 1)
        self.assertIn("--agent", self.spawn.call_args.args[0])
        cwd = self.session.cwd
        self.tool("start", error=True)
        self.tool("step", {"sequence": [{"frames": 1}, {"frames": 0}]}, error=True)
        child.stdin.write.assert_not_called()
        state = self.state("step", sequence=[{"frames": 2, "p1": ["start"]}, {"frames": 1, "p2": ["r1"]}])
        self.assertEqual((state["frame"], state["cycles"], state["p1"], state["p2"]), (4, 1100, 0, 2048))
        self.assertEqual(self.state(), state)
        self.assertFalse(self.state("stop")["running"])
        self.assertEqual(child.stdin.write.call_args_list, [
            call("STEP 2 8 0\n"), call("STEP 1 0 2048\n"), call("STOP\n"),
        ])
        self.assertFalse(cwd.exists())

    def test_setup_can_prepare_a_target(self):
        """OpenEhrgeiz's fighter needs the settings its title program leaves in video memory."""
        self.player()
        self.state("start")
        plain = self.spawn.call_args.args[0]
        self.tool("stop")
        self.setup.start_options = Mock(return_value=["--vram-in", "title.bin"])
        self.player()
        self.state("start")
        self.assertEqual(self.spawn.call_args.args[0][len(plain):], ["--vram-in", "title.bin"])
        game, manifest, target, cwd = self.setup.start_options.call_args.args
        self.assertEqual((game.name, manifest["system_cnf"]["STACK"], target, cwd), ("game", "8000", "demo", self.session.cwd))
        self.assertEqual(cwd.parent, game.parent)
        self.tool("stop")
        self.setup.start_options.side_effect = OSError("no title program")
        self.tool("start", error=True)
        self.assertFalse(self.state()["running"])

    def test_setup_can_adapt_a_shared_recording_before_either_replay(self):
        entry = {"target": "demo", "input": "trial.txt", "frames": 90}
        self.session.presets["short"] = entry
        original = "10 START 4\n50 CROSS 5\n"
        (self.session.app / "trial.txt").write_text(original, encoding="utf-8")
        self.setup.agent_input = Mock(return_value="50 CROSS 5\n")
        cmd, script, frames = self.session.prepare("short")
        self.assertIn("--agent", cmd)
        self.setup.agent_input.assert_called_once_with(entry, original)
        self.assertEqual((script, frames), ("50 CROSS 5\n", 90))
        self.session.stop()
        self.assertEqual(self.session.prepare("first")[1], "")
        self.setup.agent_input.assert_called_once()

    def test_a_package_can_bring_its_own_command(self):
        """OpenEhrgeiz has several editions, each with a player and files of its own."""
        self.setup.agent_command = Mock(return_value=["arcade.exe", "--roms", "x", "--agent"])
        self.setup.cached.return_value = False                  # that is for the command to look at
        self.player()
        self.assertEqual(self.state("start")["target"], "demo")
        self.assertEqual(self.spawn.call_args.args[0], ["arcade.exe", "--roms", "x", "--agent"])
        home, entry, version, cwd = self.setup.agent_command.call_args.args
        self.assertEqual((home, entry, version, cwd), (self.session.app.parent / "ExamplePort/us", {"target": "demo"},
                                                       "build", self.session.cwd))

    def test_screenshot_discards_stale_pixels_and_does_not_step(self):
        child = self.player("SHOT\n")
        before = self.state("start")
        path = self.session.cwd / "agent.ppm"
        path.write_bytes(b"stale")

        def respond(command):
            if command == "SHOT\n":
                self.assertFalse(path.exists())
                path.write_bytes(PPM)

        child.stdin.write.side_effect = respond
        text, image = self.tool("screenshot")
        result = json.loads(text["text"])
        self.assertEqual((result["width"], result["height"]), (2, 2))
        self.assertEqual(result["frame_sha256"], hashlib.sha256(PPM).hexdigest())
        self.assertEqual(image["mimeType"], "image/png")
        self.assertEqual(base64.b64decode(image["data"], validate=True), mcp.frame_png(PPM)[0])
        self.assertFalse(path.exists())
        self.assertEqual(self.state(), before)

    def graphics(self, frames=(PPM,), code=6, stderr=b"", report=None):
        """A preset with a recorded run, and a player that ends with these pictures, one run after the other."""
        self.session.presets["fight"] = {"target": "demo", "case": "fight-9"}
        app = self.session.app
        (app / "runs").mkdir()
        (app / "runs/fight.txt").write_text("3 cross\n", encoding="ascii")
        (app / "data/runs-us.json").write_text(
            '{"cases":[{"name":"fight-9","input":"runs/fight.txt","frames":9}]}', encoding="ascii")
        self.runs, pictures = [], list(frames)

        def run(cmd, cwd, env, timeout, **_):
            self.assertEqual((cwd / cmd[cmd.index("--input") + 1]).read_text(), "3 cross\n")
            self.assertLessEqual(timeout, 120)
            self.assertFalse([p for p in cwd.iterdir() if p.name != "input.txt"])       # nothing old is read again
            self.runs.append(SimpleNamespace(cmd=cmd, env=env, cwd=cwd))
            if code == 6:
                (cwd / cmd[cmd.index("--frame") + 1]).write_bytes(pictures.pop(0))
                (cwd / cmd[cmd.index("--report") + 1]).write_text(report or (
                    "stop: budget used up at 80010000\n  9 frames run\nrenderer: SDL3 GPU (vulkan, 4x)\n"
                    "graphics card: Card® 9 (1.2)\nsound: wasapi, Speakers, 48000 Hz\n"
                    "real time: 1.00 s, 8.0 frames a second\nSPU: 9 samples\n"), encoding="utf-8")
            return SimpleNamespace(returncode=code, stderr=stderr)

        ctx = patch.object(mcp.subprocess, "run", run)
        ctx.start()
        self.addCleanup(ctx.stop)

    def test_graphics_check_is_offered_where_a_run_is_recorded(self):
        self.graphics()
        tool = self.rpc("tools/list")["result"]["tools"][-1]
        schema = tool["inputSchema"]
        self.assertEqual((tool["name"], schema["required"]), ("graphics", ["preset"]))
        self.assertEqual(schema["properties"]["preset"]["enum"], ["fight"])
        self.assertEqual(schema["properties"]["driver"]["enum"], list(mcp.DRIVERS))
        self.assertFalse(schema["additionalProperties"])
        for args in ({}, {"preset": "first"}, {"preset": ["fight"]}, {"preset": "fight", "driver": "metal"},
                     {"preset": "fight", "scale": 3}, {"preset": "fight", "scale": True}, {"preset": "fight", "scale": "4"},
                     {"preset": "fight", "widescreen": 1}, {"preset": "fight", "frames": 9}):
            with self.subTest(args=args):
                self.tool("graphics", args, error=True)
        self.assertFalse(self.runs)

    def test_graphics_check_plays_the_run_in_a_quiet_window(self):
        self.graphics()
        text, image = self.tool("graphics", {"preset": "fight", "driver": "vulkan", "scale": 8, "widescreen": True})
        run, = self.runs
        options = [str(part) for part in run.cmd]
        self.assertNotIn("--agent", options)
        self.assertLessEqual({"--unthrottled", "--no-focus"}, set(options))
        for name, value in (("--frames", "9"), ("--renderer", "gpu"), ("--gpu-driver", "vulkan"), ("--res-scale", "8"),
                            ("--aspect", "16:9-wide"), ("--frame-window", "1278x720"), ("--volume", "0")):
            self.assertEqual(options[options.index(name) + 1], value)
        self.assertFalse(run.cwd.exists())
        self.assertEqual(self.state(), {"running": False})
        self.assertEqual(json.loads(text["text"]), {
            "project": "ExamplePort", "preset": "fight", "frames": 9, "renderer": "SDL3 GPU (vulkan, 4x)",
            "graphics_card": "Card® 9 (1.2)", "sound": "wasapi, Speakers, 48000 Hz",
            "real_time": "1.00 s, 8.0 frames a second", "width": 2, "height": 2,
            "frame_sha256": hashlib.sha256(PPM).hexdigest()})
        self.assertEqual(base64.b64decode(image["data"]), mcp.frame_png(PPM)[0])

    def test_the_consoles_own_picture_is_compared_with_the_software_renderer(self):
        other = bytearray(PPM)
        other[-1] = 255
        self.graphics([PPM, bytes(other)])
        self.setup.picture_options = Mock(return_value=["--res-scale", "1", "--plain"])
        text, image = self.tool("graphics", {"preset": "fight", "scale": 1})
        self.setup.picture_options.assert_called_once_with(1, False)
        shown, reference = self.runs
        self.assertIn("--plain", shown.cmd)
        self.assertNotIn("--frame-window", shown.cmd)           # as drawn, or there is nothing to compare
        self.assertNotIn("--gpu-driver", shown.cmd)
        self.assertEqual(reference.cmd[reference.cmd.index("--renderer") + 1], "cpu")
        self.assertEqual(reference.env["SDL_VIDEO_DRIVER"], "dummy")
        self.assertEqual(json.loads(text["text"])["unlike_software_renderer"], "25.0 % of the pixels")
        self.assertEqual(base64.b64decode(image["data"]), mcp.frame_png(PPM)[0])

    def test_graphics_check_says_why_there_is_no_picture(self):
        self.graphics(code=70, stderr=b"no audio device: x\r\nSDL GPU backend failed: no card\r\n")
        self.assertEqual(self.tool("graphics", {"preset": "fight"}, error=True)[0]["text"], "SDL GPU backend failed: no card")
        for code, stderr, words in ((0, b"", "was closed"), (3, b"", "exit 3")):
            with patch.object(mcp.subprocess, "run", return_value=SimpleNamespace(returncode=code, stderr=stderr)):
                self.assertIn(words, self.tool("graphics", {"preset": "fight"}, error=True)[0]["text"])
        with patch.object(mcp.subprocess, "run", side_effect=subprocess.TimeoutExpired("player", 120)):
            self.assertIn("120 seconds", self.tool("graphics", {"preset": "fight"}, error=True)[0]["text"])
        self.assertFalse(self.runs[0].cwd.exists())
        self.assertFalse(list(self.runs[0].cwd.parent.glob("local-agent-*")))

    def test_a_graphics_check_leaves_a_session_alone(self):
        self.graphics()
        self.player()
        before = self.state("start")
        self.tool("graphics", {"preset": "fight"}, error=True)
        self.assertFalse(self.runs)
        self.assertEqual(self.state(), before)

    def test_bad_player_reply_or_eof_ends_only_this_session(self):
        for reply in ("READY 3 999\n", "not ready\n", "exec: next.exe\n", ""):
            with self.subTest(reply=reply):
                self.player(reply)
                self.state("start")
                cwd = self.session.cwd
                self.tool("step", {"frames": 1}, error=True)
                self.assertFalse(self.state()["running"])
                self.assertFalse(cwd.exists())

    def test_unresponsive_player_times_out_and_is_reaped(self):
        child = self.player()
        self.state("start")
        cwd = self.session.cwd
        child.wait.side_effect = [subprocess.TimeoutExpired("player", 2), 0]
        with patch.object(self.session.lines, "get", side_effect=Empty) as receive:
            self.tool("step", {"frames": 1}, error=True)
        self.assertLessEqual(receive.call_args.kwargs["timeout"], 120)
        child.kill.assert_called_once_with()
        self.assertEqual(child.wait.call_count, 2)
        self.assertFalse(cwd.exists())
        self.assertFalse(self.state()["running"])

    def test_restart_after_unexpected_player_exit(self):
        old = self.player()
        self.state("start")
        cwd = self.session.cwd
        old.poll.return_value = 1
        self.player()
        self.assertEqual(self.state("start")["frame"], 1)
        self.assertFalse(cwd.exists())
        self.assertEqual(self.spawn.call_count, 2)
