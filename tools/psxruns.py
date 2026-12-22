"""Validate psyq-recomp front-end results using the current invocation's files only.

Extends the launcher and reference checks from OpenMKSF (see NOTICE).
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import signal
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

# runtime/runtime.h and runtime/cpu.c. Codes 1 and 2 also indicated host errors in old runners.
STOPS = {1: "waiting on a device", 2: "spinning on memory", 5: "program ended",
         6: "budget used up", 7: "exec requested"}


def _fields(text: str, pattern: str) -> tuple:
    match = re.search("^" + pattern, text, re.M)
    if not match:
        raise ValueError(f"missing or malformed {pattern.split(':')[0]} in report")
    return match.groups()


def parse_stop(text: str) -> dict:
    stop, = _fields(text, r"stop: (.+?) at [0-9a-f]{8}\b")
    cycles, frames = _fields(text, r"virtual time: (\d+) cycles, (\d+) frames$")
    return dict(stop=stop, cycles=int(cycles), frames=int(frames))


def parse_report(text: str) -> dict:
    result = parse_stop(text)
    sectors, xa, cdda = _fields(
        text, r"CD-ROM: (\d+) sectors read, (\d+) XA audio sectors played(?: \(direct disc\))?"
              r"(?:, (\d+) CD-DA sectors played)?(?:; commands:.*)?$")
    blocks, = _fields(text, r"MDEC: (\d+) macroblocks decoded\b")
    samples, voices = _fields(text, r"SPU: (\d+) samples mixed, (\d+) voices keyed on\b")
    result.update(sectors_read=int(sectors), xa_played=int(xa), cdda_played=int(cdda or 0),
                  macroblocks=int(blocks), samples_mixed=int(samples), voices_keyed=int(voices))
    if result["stop"] == STOPS[7]:
        result["exec_target"], = _fields(text, r"exec: (\S+)")
    return result


def frame_hash(path: Path) -> str:
    data = path.read_bytes()
    header = re.match(rb"P6\n([1-9]\d*) ([1-9]\d*)\n255\n", data)
    if not header or len(data) != header.end() + 3 * int(header[1]) * int(header[2]):
        raise ValueError(f"invalid or truncated P6 frame in {path.name}")
    return hashlib.sha256(data).hexdigest()


def sound_hash(path: Path, samples: int) -> str:
    # headless.c writes 44.1 kHz stereo PCM with one 16-bit value per channel.
    data = path.read_bytes()
    size = samples * 4
    if (not samples or len(data) != 44 + size or
            struct.unpack_from("<4sI8sIHHIIHH4sI", data) !=
            (b"RIFF", 36 + size, b"WAVEfmt ", 16, 1, 2, 44100, 176400, 4, 16, b"data", size)):
        raise ValueError(f"invalid {path.name} or length disagrees with SPU sample count")
    return hashlib.sha256(data).hexdigest()


class TaskProcess(subprocess.Popen):
    """An isolated GUI task. The wrapper can have a compiler, runner or launcher underneath."""

    def __init__(self, command: list[str], cwd: Path):
        super().__init__(command, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, errors="replace", bufsize=1, start_new_session=os.name == "posix")

    def cancel(self) -> None:
        if self.poll() is not None:
            return
        if os.name == "nt":
            # Terminating just the Python wrapper leaves the child holding the log pipe.
            tool = Path(os.environ["SystemRoot"]) / "System32" / "taskkill.exe"
            result = subprocess.run([tool, "/PID", str(self.pid), "/T", "/F"], capture_output=True,
                                    creationflags=subprocess.CREATE_NO_WINDOW, timeout=10)
            if result.returncode and self.poll() is None:
                raise OSError(result.stderr.decode(errors="replace").strip() or "could not cancel task")
        else:
            try:
                os.killpg(self.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass  # the task ended while the user was cancelling it


def run_guest(command: list[str], report: Path | None, *, windowed: bool = False,
              allow_exec: bool = False) -> int:
    """Translate a documented guest stop to success only if its new report agrees."""
    try:
        with tempfile.TemporaryDirectory(dir=report.parent if report else None) as tmp:
            fresh = Path(tmp) / "report.txt"
            code = subprocess.run([*command, "--report", str(fresh)]).returncode
            if windowed and code == 0 and not fresh.exists():
                return 0  # closing the window can interrupt a still-running guest
            if code not in range(1, 8):
                if not code:
                    raise ValueError("runner returned without a guest stop")
                return code
            if not fresh.is_file():
                print(f"runner exited {code} without a fresh report", file=sys.stderr)
                return code
            if code in STOPS:
                got = parse_stop(fresh.read_text(encoding="utf-8", errors="replace"))
                if got["stop"] != STOPS[code]:
                    raise ValueError(f"runner exit {code} disagrees with report ({got['stop']})")
            if report:
                fresh.replace(report)
                print(f"report: {report}", flush=True)
            return 0 if code in STOPS and (code != 7 or allow_exec) else code
    except (OSError, ValueError) as error:
        print(f"runner error: {error}", file=sys.stderr)
        return 70


CARD_BYTES = 128 * 1024


def run_case(command: list[str], case: dict, out: Path, *, exec_target: str | None = None) -> dict:
    """Run to the exact frame budget or a specified earlier LoadAndExecute handoff. A case with "sound"
    also compares the mix, and one with "card" gets a new memory card in slot 1 and compares what is on it."""
    frames = case["frames"]
    if not isinstance(frames, int) or frames <= 0:
        raise ValueError("frame budget must be positive")
    code = 7 if exec_target else 6
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        folder = Path(tmp)
        report, frame, sound, card = (folder / name for name in ("report.txt", "frame.ppm", "sound.wav", "card.mcd"))
        args = [*command, "--frames", str(frames), "--report", str(report), "--frame", str(frame)]
        if case.get("sound"):
            args += ["--sound", str(sound)]
        if case.get("card"):
            args += ["--card", str(card)]
        proc = subprocess.run(args, capture_output=True, text=True, errors="replace")
        if proc.returncode != code:
            detail = proc.stderr.strip() or proc.stdout.strip()
            raise ValueError(f"runner exited {proc.returncode}, expected {code} ({STOPS[code]})\n{detail}".rstrip())
        got = parse_report(report.read_text(encoding="utf-8", errors="replace"))
        actual = got.pop("frames")
        if got["stop"] != STOPS[code] or not got["cycles"]:
            raise ValueError(f"unexpected stop {got['stop']} after {got['cycles']} cycles")
        if exec_target:
            if got["exec_target"] != exec_target or actual > frames:
                raise ValueError(f"expected handoff to {exec_target} by frame {frames}, "
                                 f"got {got['exec_target']} at frame {actual}")
        elif actual != frames:
            raise ValueError(f"expected {frames} frames, got {actual}")
        got["frame_sha256"] = frame_hash(frame)
        outputs = [report, frame]
        if case.get("sound"):
            got["sound_sha256"] = sound_hash(sound, got["samples_mixed"])
            outputs.append(sound)
        if case.get("card"):
            image = card.read_bytes()
            if len(image) != CARD_BYTES or not image.startswith(b"MC"):
                raise ValueError(f"invalid memory card image of {len(image)} bytes")
            got["card_sha256"] = hashlib.sha256(image).hexdigest()
            outputs.append(card)
        for path in outputs:
            path.replace(out / path.name)
        return got


def write_manifest(path: Path, manifest: dict) -> None:
    """Replace a validated set of references in one operation on the same filesystem."""
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        staged = Path(tmp) / path.name
        staged.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8", newline="\n")
        staged.replace(path)


def check_cases(manifest_path: Path, manifest: dict, runs: list[tuple[dict, list[str]]],
                output: Path, *, update: bool, cdda: bool = False,
                exec_targets: dict[str, str] | None = None) -> int:
    """Check all selected cases. Do not commit a partial batch of new reference values."""
    if not runs:
        print("no runs selected", file=sys.stderr)
        return 2
    failures = 0
    for case, command in runs:
        name = case["name"]
        target = (exec_targets or {}).get(name)
        try:
            got = run_case(command, case, output / name, exec_target=target)
        except (OSError, ValueError) as error:
            print(f"{name}: FAIL ({error})", file=sys.stderr)
            failures += 1
            continue
        if not cdda:
            del got["cdda_played"]
        if update:
            case["expected"] = got
            print(f"{name}: ready ({got['cycles']} cycles, frame {got['frame_sha256'][:12]}...)")
            continue
        expected = case.get("expected") or {}
        if expected != got:
            failures += 1
            print(f"{name}: FAIL")
            if not expected:
                print("  no references recorded; run with --update once")
            for key in sorted(expected.keys() | got.keys()):
                if expected.get(key) != got.get(key):
                    print(f"  {key}: expected {expected.get(key)!r}, got {got.get(key)!r}")
        else:
            end = f"exec {target}" if target else f"{case['frames']} frames"
            print(f"{name}: ok ({got['cycles']} cycles, {end})")

    if update and not failures:
        try:
            write_manifest(manifest_path, manifest)
        except OSError as error:
            print(f"failed to save {manifest_path}: {error}", file=sys.stderr)
            return 1
        print(f"wrote {manifest_path}")
    elif update:
        print(f"{manifest_path.name} unchanged: {failures} failed case(s)", file=sys.stderr)
    return 1 if failures else 0
