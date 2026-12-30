"""Local, offline MCP adapter for a packaged PSX player. Python 3.10+, stdio only.

Five tools step a player without a window. Their names follow OpenMKGold's offline
interface, and they use the PSX player's vblank protocol. The sixth, graphics, plays
a recorded run in a window on this computer's graphics card and tells how it went.
Only the installed launcher supplies paths.
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
from queue import Empty, Queue
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

APP = Path(__file__).resolve().parent
BUTTONS = "select l3 r3 start up right down left l2 r2 l1 r1 triangle circle cross square".split()
VERSIONS = ("2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05")
MAX_FRAMES = 7200
DRIVERS = ("direct3d12", "vulkan") if os.name == "nt" else ("vulkan",)
SCALES = (1, 2, 4, 8)
WINDOW = {False: (960, 720), True: (1278, 720)}         # by widescreen: what --scale 3 opens


def mask(names):
    if not isinstance(names, list) or len(names) > 16 or any(n not in BUTTONS for n in names):
        raise ValueError("Use an array of PlayStation button names.")
    return sum(1 << BUTTONS.index(name) for name in set(names))


def holds(args):
    steps = args.get("sequence", [args])
    if "sequence" in args and len(args) != 1:
        raise ValueError("Supply a sequence or a single hold.")
    if not isinstance(steps, list) or not 1 <= len(steps) <= 128:
        raise ValueError("Supply 1 to 128 holds.")
    result = []
    for item in steps:
        if not isinstance(item, dict) or set(item) - {"frames", "p1", "p2"}:
            raise ValueError("Expected frames, p1 and p2.")
        count = item.get("frames")
        if type(count) is not int or not 1 <= count <= MAX_FRAMES:
            raise ValueError("frames must be an integer from 1 to 7200.")
        result.append((count, mask(item.get("p1", [])), mask(item.get("p2", []))))
    if sum(s[0] for s in result) > MAX_FRAMES:
        raise ValueError("Use at most 7200 frames per call.")
    return result


def preset_holds(script, frame):
    """Replay the project's input schedule from vblank 1 to the requested checkpoint."""
    if type(frame) is not int or not 1 <= frame <= MAX_FRAMES:
        raise ValueError("Invalid preset frame.")
    pad = [0] * frame
    for line in script.splitlines():
        fields = line.partition("#")[0].split()
        if not fields:
            continue
        if len(fields) not in (2, 3):
            raise ValueError("Invalid preset input.")
        start, _, end = fields[0].partition("-")
        first = int(start)
        last = int(end) if end else first + (int(fields[2]) if len(fields) > 2 else 6) - 1
        bits = mask(fields[1].lower().split("+"))
        for i in range(max(first, 1), min(frame, last + 1)):
            pad[i] |= bits
    result = []
    for bits in pad[1:]:
        if result and result[-1][1] == bits:
            result[-1][0] += 1
        else:
            result.append([1, bits, 0])
    return result


def frame_pixels(data, largest=(1024, 512)):
    """Width, height and RGB24 pixels of a P6 picture from the player."""
    header = re.match(rb"P6\n([1-9]\d{0,3}) ([1-9]\d{0,3})\n255\n", data)
    if not header:
        raise ValueError("Missing game frame.")
    w, h = int(header[1]), int(header[2])
    rgb = data[header.end():]
    if w > largest[0] or h > largest[1] or len(rgb) != w * h * 3:
        raise ValueError("Incomplete game frame.")
    return w, h, rgb


def frame_png(data, largest=(1024, 512)):
    """Encode the player's RGB24 output without an imaging dependency."""
    w, h, rgb = frame_pixels(data, largest)

    def chunk(kind, payload):
        return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload))

    rows = b"".join(b"\0" + rgb[i:i + 3*w] for i in range(0, len(rgb), 3*w))
    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
           chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
    return png, w, h


def unlike(first, second):
    """The share of pixels, in percent, where a colour is off by more than one of the console's 32 steps."""
    w, h, a = frame_pixels(first)
    if (w, h) != frame_pixels(second)[:2]:
        raise ValueError("The two pictures differ in size.")
    off = bytes(abs(x - y) > 9 for x, y in zip(a, frame_pixels(second)[2]))
    return round(100 * sum(any(off[i:i + 3]) for i in range(0, len(off), 3)) / (w * h), 2)


def recorded(presets):
    """The presets that replay a run. The others only name a program to start."""
    return [name for name in presets if {"case", "input"} & set(presets[name])]


def graphics_args(args, presets):
    if set(args) - {"preset", "driver", "scale", "widescreen"} or args.get("preset") not in recorded(presets):
        raise ValueError("Use a preset with a recorded run, from tools/list.")
    driver, scale, wide = args.get("driver"), args.get("scale", 4), args.get("widescreen", False)
    if driver not in (None, *DRIVERS):
        raise ValueError("This system has the driver" + ("s " if DRIVERS[1:] else " ") + " and ".join(DRIVERS) + ".")
    if type(scale) is not int or scale not in SCALES or type(wide) is not bool:
        raise ValueError("scale is 1, 2, 4 or 8, and widescreen is true or false.")
    return args["preset"], driver, scale, wide


def object_schema(props, required=()):
    return {"type": "object", "properties": props, "required": list(required), "additionalProperties": False}


def tools(presets):
    buttons = {"type": "array", "items": {"type": "string", "enum": BUTTONS}, "maxItems": 16}
    single = {"frames": {"type": "integer", "minimum": 1, "maximum": MAX_FRAMES}, "p1": buttons, "p2": buttons}
    sequence = {"type": "array", "minItems": 1, "maxItems": 128, "items": object_schema(single, ["frames"])}
    definitions = [
        ("start", "Start a private offline player. Default is the fighter at frame 1. Stop before restarting.",
         {"preset": {"type": "string", "enum": list(presets)}}),
        ("state", "Read the active target, paused frame, CPU cycles and last controller masks.", {}),
        ("step", "Hold buttons for frames, or submit a sequence. Omitted buttons release. Limit 7200 frames.",
         {**single, "sequence": sequence}),
        ("screenshot", "Send the current game frame to this client as a private PNG without advancing.", {}),
        ("stop", "Stop only this server's offline child and remove temporary files.", {}),
    ]
    result = [{"name": name, "description": description, "inputSchema": object_schema(props)}
              for name, description, props in definitions]
    if recorded(presets):
        result.append({
            "name": "graphics",
            "description": "Play a preset's recorded run in a game window on this computer's graphics card, as fast as "
                           "it goes, silently and without taking the keyboard. Reports the card, the speed and the "
                           "sound device and sends the last picture. The window closes by itself after some seconds.",
            "inputSchema": object_schema({
                "preset": {"type": "string", "enum": recorded(presets)},
                "driver": {"type": "string", "enum": list(DRIVERS), "description": "Default: SDL's choice, as in the launcher."},
                "scale": {"type": "integer", "enum": list(SCALES), "description":
                          "Times the console's resolution. Default 4. At 1 in 4:3 the picture is the console's own "
                          "and is compared with the software renderer's."},
                "widescreen": {"type": "boolean", "description": "16:9 with more of the scene. Default false."},
            }, ["preset"])})
    return result


def pump(stream, output):
    try:
        for line in stream:
            output.put(line.strip())
    finally:
        output.put(None)


class Session:
    def __init__(self, app=APP):
        self.app = app
        self.project = (app / "edition.txt").read_text(encoding="ascii").strip()
        self.presets = json.loads((app / "agent.json").read_text(encoding="utf-8"))
        self.child = self.temp = None
        self.state = {"running": False}

    def tools(self):
        return tools(self.presets)

    def stop(self):
        if self.child:
            p = self.child
            if p.poll() is None:
                try:
                    p.stdin.write("STOP\n")
                    p.stdin.flush()
                    p.wait(timeout=2)
                except (OSError, subprocess.TimeoutExpired):
                    if p.poll() is None:
                        p.kill()
                    p.wait(timeout=5)
            p.stdin.close()
            self.reader.join(timeout=2)
            p.stdout.close()
            self.child = None
        if self.temp:
            # Windows can hold the folder for a moment after the player has left it.
            for wait in (0.1, 0.4, 1.5, None):
                try:
                    self.temp.cleanup()
                    break
                except PermissionError:
                    if wait is None:
                        raise
                    time.sleep(wait)
            self.temp = None
        self.state = {"running": False}

    def command(self, text, deadline):
        if text:
            self.child.stdin.write(text + "\n")
            self.child.stdin.flush()
        try:
            response = self.lines.get(timeout=max(0, deadline-time.monotonic()))
        except Empty:
            raise RuntimeError("The player did not respond within 120 seconds.") from None
        if not response:
            raise RuntimeError("Player stopped. Verify the installation and restart the session.")
        if response.startswith("exec:"):
            raise RuntimeError("The executable ended. Start the next mode with its named preset.")
        return response

    def ready(self, line, expected):
        match = re.fullmatch(r"READY (\d+) (\d+)", line)
        if not match or int(match[1]) != expected:
            raise RuntimeError("Unexpected player response or frame count.")
        self.state.update(running=True, frame=expected, cycles=int(match[2]))

    def prepare(self, preset):
        """The verified player's command and the preset's run, with a private folder to play it in."""
        import setup_game
        home = getattr(setup_game, "home", None) or (lambda: Path(os.environ["LOCALAPPDATA"]) / self.project / "us")
        game = home() / "game"
        manifest = json.loads((self.app / "data/disc-us.json").read_text(encoding="utf-8"))
        build = (self.app / "version.txt").read_text(encoding="ascii").strip()
        entry = self.presets[preset]
        target = entry["target"]
        custom = getattr(setup_game, "agent_command", None)
        if self.project != setup_game.PROJECT:
            raise RuntimeError("Mismatched game package.")
        if not custom:
            if not setup_game.cached(game, manifest, build):
                raise RuntimeError("Set the game up with this package's launcher first. No installed game was changed.")
            if target not in setup_game.TARGETS:
                raise ValueError("Unknown target.")
        run = entry
        if "case" in entry:
            cases = json.loads((self.app / "data/runs-us.json").read_text(encoding="utf-8"))["cases"]
            run = next(c for c in cases if c["name"] == entry["case"])
        script = (self.app / run["input"]).read_text(encoding="utf-8") if "input" in run else ""
        # An edition can skip an intro. Adapt the recording once so interactive
        # playback and the graphics check still press buttons on the same frames.
        adapt = getattr(setup_game, "agent_input", None)
        if adapt and script:
            script = adapt(entry, script)
        if not game.parent.is_dir():
            raise RuntimeError("Set up this edition in the launcher first.")
        self.temp = tempfile.TemporaryDirectory(prefix="local-agent-", dir=game.parent)
        self.cwd = Path(self.temp.name)
        if custom:
            cmd = custom(game.parent, entry, build, self.cwd)
        else:
            cmd = [game / setup_game.player(target), "../game/" + setup_game.executable(manifest, target),
                   "--disc", "../game/" + setup_game.DISC, "--stack", "0x" + manifest["system_cnf"]["STACK"],
                   "--disable-device", "sio0,cdrom,gpu,mdec,spu,dma,irq,timers", "--agent"]
            # A program can expect what an earlier one leaves in video memory. The game's setup knows how to get it.
            prepare = getattr(setup_game, "start_options", None)
            if prepare:
                cmd += prepare(game, manifest, target, self.cwd)
        return cmd, script, run.get("frames", 1)

    def start(self, preset, deadline):
        cmd, script, frames = self.prepare(preset)
        schedule = preset_holds(script, frames)
        self.child = subprocess.Popen(cmd, cwd=self.cwd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      stderr=subprocess.DEVNULL, text=True, encoding="ascii", errors="replace",
                                      creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        self.lines = Queue()
        self.reader = threading.Thread(target=pump, args=(self.child.stdout, self.lines), daemon=True)
        self.reader.start()
        self.state = dict(project=self.project, target=self.presets[preset]["target"], preset=preset, p1=0, p2=0)
        self.ready(self.command(None, deadline), 1)
        self.advance(schedule, deadline)

    def played(self, cmd, deadline, **env):
        """Let the player reach its last frame. Returns its report and that frame."""
        report, frame = (self.cwd / name for name in ("report.txt", "frame.ppm"))
        for path in (report, frame):
            path.unlink(missing_ok=True)
        try:
            done = subprocess.run([*cmd, "--report", report.name, "--frame", frame.name], cwd=self.cwd,
                                  env={**os.environ, **env}, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.PIPE, timeout=max(1, deadline-time.monotonic()),
                                  creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        except subprocess.TimeoutExpired:
            raise RuntimeError("The run was not over after 120 seconds.") from None
        if done.returncode == 0:
            raise RuntimeError("The game window was closed before the end of the run.")
        if done.returncode != 6:                        # 6: the frames asked for have been played
            said = done.stderr.decode("utf-8", errors="replace").strip().splitlines()
            raise RuntimeError(said[-1] if said else f"The player stopped with exit {done.returncode}.")
        return report.read_text(encoding="utf-8", errors="replace"), frame.read_bytes()

    def graphics(self, preset, driver, scale, wide, deadline):
        """What the launcher's Play button would show, but the input is recorded and nothing waits for a clock."""
        import setup_game
        cmd, script, frames = self.prepare(preset)
        cmd.remove("--agent")
        (self.cwd / "input.txt").write_text(script, encoding="utf-8")
        cmd += ["--input", "input.txt", "--frames", str(frames), "--unthrottled"]
        # A game can add what its launcher does to the picture. At 1x in 4:3 that is nothing: the console's own.
        options = getattr(setup_game, "picture_options", None)
        view = options(scale, wide) if options else ["--res-scale", str(scale), "--aspect", "16:9-wide" if wide else "4:3"]
        view = [*view, "--renderer", "gpu", "--scale", "3", "--no-focus", "--volume", "0",
                "--title", self.project + ", graphics check"]
        if driver:
            view += ["--gpu-driver", driver]
        plain = scale == 1 and not wide
        if not plain:
            view += ["--frame-window", "%dx%d" % WINDOW[wide]]
        report, frame = self.played([*cmd, *view], deadline)
        said = re.findall(r"^(renderer|graphics card|real time|sound): (.+)$", report, re.MULTILINE)
        result = dict(project=self.project, preset=preset, frames=frames, **{k.replace(" ", "_"): v for k, v in said})
        if plain:
            _, reference = self.played([*cmd, "--renderer", "cpu", "--mute"], deadline, SDL_VIDEO_DRIVER="dummy")
            result["unlike_software_renderer"] = f"{unlike(frame, reference)} % of the pixels"
        return result, frame

    def advance(self, schedule, deadline):
        for count, first, second in schedule:
            response = self.command(f"STEP {count} {first} {second}", deadline)
            self.ready(response, self.state["frame"] + count)
            self.state.update(p1=first, p2=second)

    def call(self, name, args):
        if not isinstance(args, dict):
            raise ValueError("Expected tool arguments.")
        if self.child and self.child.poll() is not None:
            self.stop()
        if name == "start":
            preset = args.get("preset", "first")
            if set(args) - {"preset"} or not isinstance(preset, str) or preset not in self.presets:
                raise ValueError("Use a named preset from tools/list.")
            if self.child:
                raise ValueError("Stop the current session before starting another.")
        elif name == "graphics":
            choice = graphics_args(args, self.presets)
            if self.child:
                raise ValueError("Stop the current session before a graphics check.")
        elif name == "step":
            schedule = holds(args)
        elif name not in ("state", "screenshot", "stop") or args:
            raise ValueError("Unknown tool or unexpected arguments.")
        if name in ("step", "screenshot") and not self.child:
            raise ValueError("Start a session first.")
        deadline = time.monotonic() + 120
        data = report = None
        try:
            if name == "start":
                self.start(preset, deadline)
            elif name == "step":
                self.advance(schedule, deadline)
            elif name == "stop":
                self.stop()
            elif name == "graphics":
                report, data = self.graphics(*choice, deadline)
                self.stop()
            elif name == "screenshot":
                path = self.cwd / "agent.ppm"
                path.unlink(missing_ok=True)
                if self.command("SHOT", deadline) != "SHOT":
                    raise RuntimeError("Frame readback failed.")
                data = path.read_bytes()
                path.unlink()
            result = report or dict(self.state)
            content = [{"type": "text"}]
            if data is not None:
                png, w, h = frame_png(data, WINDOW[True] if name == "graphics" else (1024, 512))
                result.update(width=w, height=h, frame_sha256=hashlib.sha256(data).hexdigest())
                content.append({"type": "image", "mimeType": "image/png", "data": base64.b64encode(png).decode("ascii")})
            content[0]["text"] = json.dumps(result)
            return {"content": content, "isError": False}
        except Exception:
            self.stop()
            raise


def dispatch(session, message):
    if (not isinstance(message, dict) or message.get("jsonrpc") != "2.0"
            or not isinstance(message.get("method"), str)
            or ("id" in message and type(message["id"]) not in (str, int))):
        return {"jsonrpc": "2.0", "id": None, "error": {"code": -32600, "message": "Invalid request"}}
    if "id" not in message:
        return None
    name, params = message["method"], message.get("params", {})
    reply = {"jsonrpc": "2.0", "id": message["id"]}
    if not isinstance(params, dict):
        reply["error"] = {"code": -32602, "message": "Expected an object"}
    elif name == "initialize":
        version = params.get("protocolVersion")
        reply["result"] = {"protocolVersion": version if version in VERSIONS else VERSIONS[0],
                           "capabilities": {"tools": {}},
                           "serverInfo": {"name": session.project, "version": "1.1.0"}}
    elif name == "ping":
        reply["result"] = {}
    elif name == "tools/list":
        reply["result"] = {"tools": session.tools()}
    elif name == "tools/call":
        try:
            reply["result"] = session.call(params.get("name"), params.get("arguments", {}))
        except (ValueError, RuntimeError, OSError, KeyError, StopIteration, subprocess.SubprocessError) as error:
            text = str(error) if isinstance(error, (ValueError, RuntimeError)) else "Check the local game installation."
            reply["result"] = {"isError": True, "content": [{"type": "text", "text": text}]}
    else:
        reply["error"] = {"code": -32601, "message": "Unknown method"}
    return reply


def serve(session, script, description):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument("--print-config", action="store_true", help="print local client configuration and exit")
    args = parser.parse_args()
    if args.print_config:
        cfg = {"command": sys.executable, "args": ["-I", "-B", "-X", "utf8", str(Path(script).resolve())]}
        print(json.dumps({"mcpServers": {session.project.lower(): cfg}}, indent=2))
        return
    try:
        for line in sys.stdin.buffer:
            try:
                reply = dispatch(session, json.loads(line))
            except (ValueError, RecursionError):
                reply = {"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": "Invalid JSON"}}
            if reply is not None:
                print(json.dumps(reply, separators=(",", ":")), flush=True)
    finally:
        session.stop()


def main():
    serve(Session(), __file__, __doc__)


if __name__ == "__main__":
    sys.path.insert(0, str(APP))
    main()
