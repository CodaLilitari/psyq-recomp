"""Run and verify two deterministic PS-X headless peers on the loopback interface.

Adapted from the OpenEhrgeiz and OpenTerasKasi online checkers (see NOTICE).
A project's launcher supplies its runner paths, scripts and local relay factory.
The relay must provide port, relayed_packets, poll_once(timeout) and close().
"""
from __future__ import annotations

import os
import re
import socket
import subprocess
import tempfile
import threading
import time
from collections.abc import Callable
from contextlib import closing
from pathlib import Path

import psxruns

CHECK_INTERVAL = 30  # PSX_NET_CHECK_INTERVAL in psyq-recomp/runtime/net.h
STOP_BUDGET = 6
NET_RE = re.compile(
    r"^netplay: slot (P\d) \((host|guest), (direct|relay[^)]*)\), delay (\d+) frames, "
    r"rtt (\d+) ms, frames (\d+), stalls (\d+), checks (\d+), desync (.+)$", re.M
)


def free_udp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def parse_net_report(text: str) -> dict:
    m = NET_RE.search(text)
    if not m:
        return {}
    return {
        "slot": m.group(1),
        "role": m.group(2),
        "transport": m.group(3),
        "delay": int(m.group(4)),
        "rtt_ms": int(m.group(5)),
        "frames": int(m.group(6)),
        "stalls": int(m.group(7)),
        "checks": int(m.group(8)),
        "desync": m.group(9),
    }


def run_peers(mode: str, tmp: Path, host: list[str], guest: list[str], env: dict,
              relay_errors: list[Exception]) -> None:
    """Bound both processes by one deadline, including when a peer never connects."""
    peers = {}
    deadline = time.monotonic() + 180
    try:
        for role, cmd in (("host", host), ("guest", guest)):
            if role == "guest":
                time.sleep(0.15)
            # One peer's diagnostics must never fill a pipe while we wait for the other.
            with (tmp / f"{role}.out").open("wb") as output:
                peers[role] = subprocess.Popen(cmd, env=env, stdout=output, stderr=subprocess.STDOUT)
        while True:
            if relay_errors:
                raise RuntimeError(f"relay failed: {relay_errors[0]}") from relay_errors[0]
            for role, proc in peers.items():
                rc = proc.poll()
                if rc is not None and rc != STOP_BUDGET:
                    detail = (tmp / f"{role}.out").read_text(encoding="utf-8", errors="replace")
                    raise RuntimeError(f"{mode}: {role} exited with {rc}, expected {STOP_BUDGET}: {detail.strip()}")
            if all(proc.returncode is not None for proc in peers.values()):
                return
            if time.monotonic() >= deadline:
                raise RuntimeError(f"{mode}: timed out after 180 seconds")
            time.sleep(0.05)
    finally:
        pending = [proc for proc in peers.values() if proc.poll() is None]
        for proc in pending:
            proc.kill()
        for proc in pending:
            proc.wait(timeout=5)


def checked_report(path: Path, mode: str, role: str, frames: int, delay: int) -> dict:
    text = path.read_text(encoding="utf-8")
    report = parse_net_report(text)
    expected = {
        "slot": "P1" if role == "host" else "P2",
        "role": role,
        "transport": "direct" if mode == "direct" else "relay room 1999",
        "frames": frames,
        "delay": delay,
        "desync": "none",
    }
    run = psxruns.parse_stop(text)
    if run["stop"] != "budget used up" or run["frames"] != frames or run["cycles"] <= 0:
        raise RuntimeError(f"{mode}: {role} did not complete the requested {frames} frames")
    for key, value in expected.items():
        if report.get(key) != value:
            raise RuntimeError(f"{mode}: {role} expected {key}={value}, got {report.get(key)}")
    return report


def run_match(
    binary: Path,
    exe: Path,
    disc: Path,
    stack: str,
    p1_inp: Path,
    p2_inp: Path,
    frames: int,
    delay: int,
    lag: str,
    mode: str,
    disable_device: str,
    save_ppm: Path | None = None,
    *,
    relay_factory: Callable,
    options: tuple[str, ...] = (),
) -> dict:
    """One match between two headless peers. `options`: further runner options, the same for both."""
    if frames < CHECK_INTERVAL or not 1 <= delay <= 30:
        raise ValueError(f"--frames must be at least {CHECK_INTERVAL} and --delay must be between 1 and 30")
    with tempfile.TemporaryDirectory(prefix=f"psyq-online-{mode}-") as tmp:
        t = Path(tmp)
        env = {**os.environ, "PSX_NET_LAG": lag or "0"}

        relay_srv = None
        relay_stop = threading.Event()
        relay_errors: list[Exception] = []
        relay_thread: threading.Thread | None = None

        base = [str(binary), str(exe), "--stack", "0x" + stack, "--disc", str(disc), "--frames", str(frames)]
        if disable_device:
            base += ["--disable-device", disable_device]
        base += options

        if mode == "direct":
            port = free_udp_port()
            host_net = ["--host", f"127.0.0.1:{port}", "--input-delay", str(delay)]
            guest_net = ["--join", f"127.0.0.1:{port}"]
        elif mode == "relay":
            relay_srv = relay_factory("127.0.0.1", 0)
            rport = relay_srv.port

            def _pump() -> None:
                try:
                    with closing(relay_srv):
                        while not relay_stop.is_set():
                            relay_srv.poll_once(0.01)
                except Exception as error:
                    relay_errors.append(error)  # propagate worker failure to the checker

            relay_thread = threading.Thread(target=_pump, daemon=True)
            relay_thread.start()
            host_net = ["--relay", f"127.0.0.1:{rport}", "--room", "1999", "--relay-host", "--input-delay", str(delay)]
            guest_net = ["--relay", f"127.0.0.1:{rport}", "--room", "1999"]
        else:
            raise ValueError(mode)

        h_cmd = [*base, *host_net, "--input", str(p1_inp), "--net-log", str(t / "host.log"),
                 "--frame", str(t / "host.ppm"), "--report", str(t / "host.rep")]
        g_cmd = [*base, *guest_net, "--input", str(p2_inp), "--net-log", str(t / "guest.log"),
                 "--frame", str(t / "guest.ppm"), "--report", str(t / "guest.rep")]

        t0 = time.monotonic()
        try:
            run_peers(mode, t, h_cmd, g_cmd, env, relay_errors)
        finally:
            if relay_srv is not None:
                relay_stop.set()
                assert relay_thread is not None
                relay_thread.join(timeout=2)
                relayed_count = relay_srv.relayed_packets
            else:
                relayed_count = 0
        elapsed = time.monotonic() - t0

        if relay_thread is not None and relay_thread.is_alive():
            raise RuntimeError("relay worker did not shut down")
        if relay_errors:
            raise RuntimeError(f"relay failed: {relay_errors[0]}") from relay_errors[0]
        if mode == "relay" and not relayed_count:
            raise RuntimeError("relay: no packets forwarded")

        h_rep = checked_report(t / "host.rep", mode, "host", frames, delay)
        g_rep = checked_report(t / "guest.rep", mode, "guest", frames, delay)
        h_log = (t / "host.log").read_text(encoding="utf-8")
        g_log = (t / "guest.log").read_text(encoding="utf-8")

        if h_log != g_log:
            raise RuntimeError(f"{mode}: host and guest --net-log fingerprints diverged!")
        lines = h_log.splitlines()
        expected = frames // CHECK_INTERVAL
        if len(lines) != expected:
            raise RuntimeError(f"{mode}: expected {expected} fingerprints, got {len(lines)}")
        for i, line in enumerate(lines, 1):
            if not re.fullmatch(rf"{i * CHECK_INTERVAL} [0-9a-f]{{16}}", line):
                raise RuntimeError(f"{mode}: invalid fingerprint at frame {i * CHECK_INTERVAL}")
        # runtime/net.c compares the peers' fingerprints on the host only.
        if h_rep["checks"] != expected:
            raise RuntimeError(f"{mode}: host verified {h_rep['checks']} of {expected} fingerprints")
        try:
            digest = psxruns.frame_hash(t / "host.ppm")
        except ValueError as err:
            raise RuntimeError(f"{mode}: {err}") from err
        h_ppm = (t / "host.ppm").read_bytes()
        if h_ppm != (t / "guest.ppm").read_bytes():
            raise RuntimeError(f"{mode}: host and guest final PPM frames differed!")
        if save_ppm is not None:
            save_ppm.parent.mkdir(parents=True, exist_ok=True)
            save_ppm.write_bytes(h_ppm)

        return {
            "mode": mode,
            "frames": frames,
            "delay": delay,
            "lag": lag or "0",
            "elapsed_s": round(elapsed, 2),
            "host_rtt_ms": h_rep["rtt_ms"],
            "guest_rtt_ms": g_rep["rtt_ms"],
            "host_stalls": h_rep["stalls"],
            "guest_stalls": g_rep["stalls"],
            "fingerprints_matched": len(lines),
            "fingerprints_expected": expected,
            "checks_verified": h_rep["checks"],
            "relayed_packets": relayed_count,
            "frame_sha256": digest,
        }
