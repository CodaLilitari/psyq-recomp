#!/usr/bin/env python3
"""Play a recompiled game from Python, one step at a time: hold buttons, look, and go back.

    from psxagent import Agent

    with Agent("build/game-headless", "GAME.EXE", disc="GAME.BIN", stack=0x801FFF00) as game:
        game.step(600)                          # nothing held for 600 frames
        game.snap("menu")                       # keep this moment (Linux and macOS)
        game.step(10, "up", "cross")
        lives, = game.peek(0x800B5430)
        open("now.ppm", "wb").write(game.shot())
        game.load("menu")                       # and go back to it, as often as you like
        game.save("route.txt")                  # an --input file: the same run from the start

The runner is the toolkit's headless front end, or the player; both take --agent-stdio (docs/agent.md). The
game waits while Python thinks, and thinking costs no guest time, so the same calls give the same run.
"""
from __future__ import annotations

import json
import re
import subprocess
import tempfile
import time
from pathlib import Path

BUTTONS = "select l3 r3 start up right down left l2 r2 l1 r1 triangle circle cross square".split()
STEP_LIMIT = 7200


class AgentError(RuntimeError):
    """The runner turned a command down, or ended."""


def mask(names) -> int:
    """The pad bits of some button names; "up+cross" counts as two."""
    bits = 0
    for name in names:
        for part in name.split("+"):
            if part not in ("", "none"):
                bits |= 1 << BUTTONS.index(part)
    return bits


def schedule(text: str, start: int) -> list[tuple[str, int, int]]:
    """What an --input script asks for from frame `start` on: ("step", frames, mask) and ("poke", address, value)."""
    holds, pokes, end = [], [], 0
    for line in text.splitlines():
        if match := re.match(r"# up to frame (\d+)", line):
            end = int(match[1])
        fields = line.partition("#")[0].split()
        if len(fields) == 3 and fields[1] == "poke":
            address, _, value = fields[2].partition("=")
            pokes.append((int(fields[0], 0), int(address, 0), int(value, 0)))
        elif len(fields) >= 2:
            first, frames = int(fields[0], 0), int(fields[2], 0) if len(fields) > 2 else 6
            holds.append((first, first + frames, mask([fields[1].lower()])))
    end = max([end, start, *(last for _, last, _ in holds), *(frame for frame, _, _ in pokes)])
    turns = sorted({start, end, *(f for hold in holds for f in hold[:2]), *(p[0] for p in pokes)})
    turns = [f for f in turns if start <= f <= end]
    plan: list[tuple[str, int, int]] = []
    for at, until in zip(turns, [*turns[1:], end]):
        plan += [("poke", address, value) for frame, address, value in pokes if frame == at]
        bits = 0
        for first, last, buttons in holds:
            if first <= at < last:
                bits |= buttons
        if until > at:
            plan.append(("step", until - at, bits))
    return plan


class Agent:
    """One paused game. `state` is the last reply: its frame, its cycle count and the buttons held."""

    def __init__(self, runner, exe, disc=None, stack=None, disable=(), options=None, vram_in=None, *, target=None):
        if target not in (None, "psx", "system12"):
            raise ValueError("target must be psx or system12")
        self.folder = tempfile.TemporaryDirectory(prefix="psxagent-")
        self.log = Path(self.folder.name) / "runner.log"
        command = [str(Path(runner).resolve()), str(Path(exe).resolve()), "--agent-stdio"]
        if target:
            command += ["--target", target]
        if disc:
            command += ["--disc", str(Path(disc).resolve())]
        if stack:
            command += ["--stack", hex(stack) if isinstance(stack, int) else stack]
        if vram_in:                                             # what the program before this one left there
            command += ["--vram-in", str(Path(vram_in).resolve())]
        if disable:
            command += ["--disable-device", disable if isinstance(disable, str) else ",".join(disable)]
        for name, value in (options or {}).items():             # the game's own: --option NAME=VALUE
            command += ["--option", f"{name}={value}"]
        with self.log.open("wb") as log:
            self.child = subprocess.Popen(command, cwd=self.folder.name, stdin=subprocess.PIPE,
                                          stdout=subprocess.PIPE, stderr=log)
        self.state: dict = {}
        try:
            self.ask("state")
        except BaseException:
            self.close()
            raise

    def __enter__(self) -> "Agent":
        return self

    def __exit__(self, *_) -> None:
        self.close()

    def close(self) -> int | None:
        """End the run; its exit code."""
        if self.child.poll() is None:
            try:
                self.child.communicate(b"quit\n", timeout=10)
            except (OSError, ValueError, subprocess.TimeoutExpired):
                self.child.kill()
                self.child.wait()
        for pipe in (self.child.stdin, self.child.stdout):
            try:
                pipe.close()
            except BrokenPipeError:                         # a command it did not live to read
                pass
        # A Windows log reader can briefly keep runner.log open after the
        # child has exited. Retry only that sharing violation, never the run.
        for attempt in range(6):
            try:
                self.folder.cleanup()
                break
            except PermissionError as error:
                if getattr(error, "winerror", None) != 32 or attempt == 5:
                    raise
                time.sleep(0.025 * (2 ** attempt))
        return self.child.returncode

    def ask(self, command: str) -> dict:
        """One command of the protocol, one reply."""
        try:
            self.child.stdin.write(command.encode("ascii") + b"\n")
            self.child.stdin.flush()
        except (BrokenPipeError, ValueError):
            pass                                            # it ended: the empty reply below says so
        line = self.child.stdout.readline()
        reply = json.loads(line) if line.endswith(b"\n") else {"error": "the run ended"}
        if "error" in reply:
            said = [reply["error"]]
            if self.ended(reply["error"]):
                said[0] += f" (exit {self.child.wait()})"
                said += self.log.read_text(encoding="utf-8", errors="replace").strip().splitlines()[-3:]
            raise AgentError("\n".join(said))
        self.state = reply
        return reply

    @staticmethod
    def ended(error: str) -> bool:
        """Whether an error means that there is no run left to talk to."""
        return error.startswith(("the run ended", "guest stopped"))

    @property
    def frame(self) -> int:
        return self.state["frame"]

    def step(self, frames: int, *buttons: str, bits: int | None = None) -> dict:
        """Hold some buttons for a number of frames."""
        bits = mask(buttons) if bits is None else bits
        while frames > 0:
            now = min(frames, STEP_LIMIT)
            self.ask(f"step {now} {bits}")
            frames -= now
        return self.state

    def play(self, path) -> dict:
        """Do what an --input script says, from this frame to its end."""
        for what, a, b in schedule(Path(path).read_text(encoding="utf-8"), self.frame):
            if what == "poke":
                self.poke(a, b)
            else:
                self.step(a, bits=b)
        return self.state

    def _file(self, command: str, name: str) -> bytes:
        path = Path(self.folder.name) / name
        path.unlink(missing_ok=True)
        self.ask(command)
        data = path.read_bytes()
        path.unlink()
        return data

    def shot(self) -> bytes:
        """The picture, as a binary PPM."""
        return self._file("shot", "agent.ppm")

    def png(self) -> bytes:
        from psxmcp import frame_png                        # the encoder the MCP adapter uses
        return frame_png(self.shot())[0]

    def ram(self) -> bytes:
        """Main RAM, 2 MiB by default or 4 MiB for System 12."""
        return self._file("ram", "agent.ram")

    def peek(self, address: int, count: int = 1) -> list[int]:
        """Words of main RAM."""
        return self.ask(f"peek {address:#x} {count}")["words"]

    def poke(self, address: int, value: int) -> dict:
        """Write a word of main RAM. The script keeps it, so the run can still be repeated."""
        return self.ask(f"poke {address:#x} {value & 0xFFFFFFFF:#x}")

    def snap(self, name: str) -> dict:
        """Keep this moment under a name. Not on Windows, which cannot copy a running process."""
        return self.ask(f"snap {name}")

    def load(self, name: str) -> dict:
        """Go back to a kept moment."""
        return self.ask(f"load {name}")

    def drop(self, name: str) -> dict:
        return self.ask(f"drop {name}")

    def script(self) -> str:
        """Everything given so far, as an --input file."""
        return self._file("script", "agent.txt").decode("ascii")

    def save(self, path) -> None:
        Path(path).write_text(self.script(), encoding="ascii", newline="\n")
