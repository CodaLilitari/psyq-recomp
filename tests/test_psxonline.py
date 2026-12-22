"""Validate the online checker using synthetic runner outputs, without a disc or sockets."""
from __future__ import annotations

import itertools
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import psxonline  # noqa: E402


class MatchTest(unittest.TestCase):
    def setUp(self):
        self.log = "30 0123456789abcdef\n60 9876543210abcdef\n"
        self.frame = b"P6\n1 1\n255\n\x01\x02\x03"
        self.peers = []
        self.relay_packets = 20
        self.host_checks = 2
        self.guest_log = None
        self.guest_frame = None

    def spawn(self, cmd, **kwargs):
        host = not self.peers
        role, slot, checks = ("host", "P1", self.host_checks) if host else ("guest", "P2", 0)
        transport = "relay room 1999" if "--relay" in cmd else "direct"
        report = (
            "stop: budget used up at 80010000 (function 80010000)\n  61 frames run\n"
            "virtual time: 1000 cycles, 61 frames\n"
            f"netplay: slot {slot} ({role}, {transport}), delay 4 frames, rtt 10 ms, "
            f"frames 61, stalls 1, checks {checks}, desync none\n"
        )
        if not host:
            report = self.guest_report(report)
        Path(cmd[cmd.index("--report") + 1]).write_text(report, encoding="utf-8")
        log = self.log if host or self.guest_log is None else self.guest_log
        frame = self.frame if host or self.guest_frame is None else self.guest_frame
        Path(cmd[cmd.index("--net-log") + 1]).write_text(log, encoding="utf-8")
        Path(cmd[cmd.index("--frame") + 1]).write_bytes(frame)
        proc = Mock(returncode=self.rc)
        proc.poll.return_value = proc.returncode
        self.peers.append(proc)
        return proc

    def match(self, mode="direct", rc=6, guest_report=str, spawn=None, save_ppm=None, frames=61, delay=4, **more):
        self.peers = []
        self.rc = rc
        self.guest_report = guest_report
        with (patch.object(psxonline, "free_udp_port", return_value=7890),
              patch.object(psxonline.threading, "Thread") as worker,
              patch.object(psxonline.time, "sleep"),
              patch.object(psxonline.subprocess, "Popen", side_effect=spawn or self.spawn)):
            worker.return_value.is_alive.return_value = False
            relay = Mock(return_value=Mock(port=7890, relayed_packets=self.relay_packets))
            return psxonline.run_match(Path("runner"), Path("exe"), Path("disc"), "801ffff0",
                                       Path("p1"), Path("p2"), frames, delay, "25:5", mode, "",
                                       save_ppm=save_ppm, relay_factory=relay, **more)

    def test_both_peers_get_the_same_options(self):
        commands = []

        def spawn(cmd, **kwargs):
            commands.append(cmd)
            return self.spawn(cmd, **kwargs)

        self.match(spawn=spawn, options=("--vram-in", "title.bin"))
        self.assertEqual(len(commands), 2)
        for cmd in commands:
            self.assertEqual(cmd[cmd.index("--vram-in") + 1], "title.bin")

    def test_complete_match(self):
        for mode in ("direct", "relay"):
            with self.subTest(mode=mode):
                result = self.match(mode)
                self.assertEqual(result["frames"], 61)
                self.assertEqual(result["fingerprints_matched"], 2)
                self.assertEqual(result["checks_verified"], 2)

    def test_early_exit_does_not_count_as_a_match(self):
        for rc in (0, 5):
            with self.subTest(rc=rc), self.assertRaises(RuntimeError):
                self.match(rc=rc)

    def test_reject_invalid_limits_before_launch(self):
        for frames, delay in ((0, 4), (-1, 4), (29, 4), (61, 0), (61, 31)):
            with self.subTest(frames=frames, delay=delay), self.assertRaises(ValueError):
                self.match(frames=frames, delay=delay)
            self.assertEqual(self.peers, [])

    def test_do_not_save_an_unverified_frame(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "verified.ppm"
            self.guest_log = self.log.replace("0123", "0124")
            with self.assertRaisesRegex(RuntimeError, "fingerprints diverged"):
                self.match(save_ppm=path)
            self.assertFalse(path.exists())
            self.guest_log = None
            self.guest_frame = self.frame[:-1] + b"\xff"
            with self.assertRaisesRegex(RuntimeError, "PPM frames differed"):
                self.match(save_ppm=path)
            self.assertFalse(path.exists())
            self.guest_frame = None
            self.match(save_ppm=path)
            self.assertEqual(path.read_bytes(), self.frame)

    def test_inconsistent_guest_report(self):
        for old, new in (("frames 61", "frames 30"), ("61 frames\n", "30 frames\n"),
                         ("P2", "P1"), ("direct", "relay room 1999"),
                         ("budget used up", "exit"), ("desync none", "desync frame 60")):
            with self.subTest(field=old), self.assertRaises(RuntimeError):
                self.match(guest_report=lambda report: report.replace(old, new))

    def test_matching_but_incomplete_fingerprints(self):
        for self.log in ("", self.log[:20], self.log.replace("60 ", "30 "), self.log.replace("a", "?")):
            with self.subTest(log=self.log), self.assertRaises(RuntimeError):
                self.match()

    def test_matching_but_truncated_frames(self):
        for self.frame in (b"", self.frame[:-1]):
            with self.subTest(frame=self.frame), self.assertRaises(RuntimeError):
                self.match()

    def test_missing_host_check(self):
        self.host_checks = 1
        with self.assertRaisesRegex(RuntimeError, "host verified 1 of 2"):
            self.match()

    def test_empty_relay(self):
        self.relay_packets = 0
        with self.assertRaises(RuntimeError):
            self.match(mode="relay")

    def test_failed_launch_cleans_up_host(self):
        host = Mock(returncode=None)
        host.poll.return_value = None
        with self.assertRaises(OSError):
            self.match(spawn=[host, OSError("failed to start guest")])
        host.kill.assert_called_once()
        host.wait.assert_called_once()

    def test_timeout_cleans_up_both_peers(self):
        host, guest = Mock(returncode=None), Mock(returncode=None)
        for proc in (host, guest):
            proc.poll.return_value = None
        with patch.object(psxonline.time, "monotonic", side_effect=itertools.count(0, 200)):
            with self.assertRaisesRegex(RuntimeError, "timed out"):
                self.match(spawn=[host, guest])
        for proc in (host, guest):
            proc.kill.assert_called_once()
            proc.wait.assert_called_once()

    def test_relay_failure_cannot_pass_after_forwarding_packets(self):
        fired = threading.Event()

        def fail(_timeout):
            fired.set()
            raise OSError("relay unavailable")

        relay = Mock(port=7890, relayed_packets=1)
        relay.poll_once.side_effect = fail
        with (patch.object(psxonline, "run_peers", side_effect=lambda *args: fired.wait(2)),
              self.assertRaisesRegex(RuntimeError, "relay unavailable")):
            psxonline.run_match(Path("runner"), Path("exe"), Path("disc"), "801ffff0",
                                Path("p1"), Path("p2"), 61, 4, "", "relay", "", relay_factory=lambda *_: relay)
        relay.close.assert_called_once()
