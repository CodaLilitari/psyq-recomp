"""Fresh-output, launcher exit and reference-update regressions using synthetic files."""
import hashlib
import io
import json
import subprocess
import sys
import tempfile
import unittest
import wave
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import psxruns  # noqa: E402

REPORT = """stop: budget used up at 80010000 (function 80010000)
virtual time: 1000 cycles, 3 frames
CD-ROM: 13 sectors read, 4 XA audio sectors played (direct disc), 7 CD-DA sectors played
MDEC: 2 macroblocks decoded, 3 words in, 5 words out
SPU: 1 samples mixed, 0 voices keyed on
"""
FRAME = b"P6\n1 1\n255\n\x01\x02\x03"
CARD = b"MC" + bytes(128 * 1024 - 2)


class Runs(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.output = Path(temp.name)
        self.manifest = self.output / "runs.json"
        self.manifest.write_bytes(b'{"cases": []}\n')
        self.case = dict(name="test", frames=3, sound=True)
        self.code, self.text, self.frame, self.audio, self.card = 6, REPORT, FRAME, bytes(4), CARD
        self.err = io.StringIO()

    def runner(self, args, **kwargs):
        def path(flag):
            return Path(args[args.index(flag) + 1])

        if self.text is not None:
            path("--report").write_text(self.text, encoding="utf-8")
        if "--frame" in args and self.frame is not None:
            path("--frame").write_bytes(self.frame)
        if "--sound" in args and self.audio is not None:
            with wave.open(str(path("--sound")), "wb") as stream:
                stream.setparams((2, 2, 44100, 0, "NONE", ""))
                stream.writeframes(self.audio)
        if "--card" in args and self.card is not None:
            assert not path("--card").exists(), "a card from an earlier run"
            path("--card").write_bytes(self.card)
        return subprocess.CompletedProcess(args, self.code, "", "bad device")

    def check(self, *, update=True, targets=None, cases=None):
        cases = cases or [self.case]
        with (patch.object(subprocess, "run", side_effect=self.runner),
              redirect_stdout(io.StringIO()), redirect_stderr(self.err)):
            return psxruns.check_cases(self.manifest, {"cases": cases}, [(c, ["runner"]) for c in cases],
                                       self.output, update=update, cdda=True, exec_targets=targets)

    def test_stale_outputs_never_count(self):
        self.assertEqual(self.check(), 0)
        self.assertEqual(self.check(update=False), 0)
        original = self.manifest.read_bytes()
        self.text = self.audio = self.frame = None
        for self.code in (2, 6, 64, 70):
            with self.subTest(exit=self.code):
                self.assertEqual(self.check(update=False), 1)
                self.assertEqual(self.check(), 1)
                self.assertEqual(self.manifest.read_bytes(), original)
                self.assertEqual((self.output / "test/frame.ppm").read_bytes(), FRAME)
        self.assertIn("bad device", self.err.getvalue())

    def test_update_is_all_or_nothing(self):
        original = self.manifest.read_bytes()
        second = dict(name="second", frames=4)
        self.assertEqual(self.check(cases=[self.case, second]), 1)
        self.assertEqual(self.manifest.read_bytes(), original)

    def test_reject_partial_or_inconsistent_output(self):
        for field, value in (("frame", FRAME[:-1]), ("audio", None), ("audio", bytes(8)),
                             ("text", REPORT.replace("1000 cycles", "0 cycles")),
                             ("text", REPORT.replace("SPU:", "missing:")),
                             ("text", REPORT.replace("7 CD-DA", "bad CD-DA")),
                             ("text", REPORT.replace("budget used up", "error"))):
            with self.subTest(field=field), patch.object(self, field, value):
                self.assertEqual(self.check(), 1)

    def test_direct_disc_audio_counter(self):
        self.assertEqual(self.check(), 0)
        self.assertEqual(json.loads(self.manifest.read_bytes())["cases"][0]["expected"]["cdda_played"], 7)
        self.text = REPORT.replace(", 7 CD-DA sectors played", "")
        self.assertEqual(self.check(update=False), 1)
        self.assertEqual(psxruns.parse_report(self.text)["cdda_played"], 0)

    def test_card_contents_are_compared(self):
        self.case["card"] = True
        for _ in range(2):                       # each run gets a new card, not the one the last run left
            self.assertEqual(self.check(), 0)
        expected = json.loads(self.manifest.read_bytes())["cases"][0]["expected"]["card_sha256"]
        self.assertEqual(expected, hashlib.sha256(CARD).hexdigest())
        self.assertEqual((self.output / "test/card.mcd").read_bytes(), CARD)
        for card in (CARD[:-1] + b"\x01", CARD[:-1], b"XX" + CARD[2:], None):
            with self.subTest(size=card and len(card)), patch.object(self, "card", card):
                self.assertEqual(self.check(update=False), 1)

    def test_exec_is_a_separate_stop(self):
        self.code = 7
        self.text = REPORT.replace("budget used up", "exec requested").replace("3 frames", "0 frames")
        targets = {"test": r"cdrom:\NEXT.EXE;1"}
        self.assertEqual(self.check(targets=targets), 1)
        self.text += "exec: cdrom:\\NEXT.EXE;1 (stack 801ffff0+0)\n"
        self.assertEqual(self.check(), 1)
        self.assertEqual(self.check(targets={"test": "wrong"}), 1)
        self.assertEqual(self.check(targets=targets), 0)
        self.assertEqual(self.check(targets=targets, update=False), 0)

    def test_cancel_stops_child_holding_output_pipe(self):
        child = "import time; print('ready', flush=True); time.sleep(4); print('orphan')"
        parent = f"import subprocess,sys; subprocess.run([sys.executable, '-c', {child!r}], timeout=8)"
        with psxruns.TaskProcess([sys.executable, "-c", parent], self.output) as task:
            self.assertEqual(task.stdout.readline().strip(), "ready")
            task.cancel()
            # EOF requires the grandchild to have released its inherited handle too.
            output, _ = task.communicate(timeout=3)
            self.assertNotIn("orphan", output)
            self.assertNotEqual(task.returncode, 0)

    def test_exit_and_report_must_agree(self):
        report = self.output / "previous.txt"
        report.write_text(REPORT, encoding="utf-8")
        with (patch.object(subprocess, "run", side_effect=self.runner),
              redirect_stdout(io.StringIO()), redirect_stderr(self.err)):
            self.text = None
            for self.code in (1, 2, 5, 6, 7, 64, 70):
                self.assertEqual(psxruns.run_guest(["runner"], report), self.code)
            self.code = 0
            self.assertEqual(psxruns.run_guest(["runner"], None, windowed=True), 0)
            self.assertNotEqual(psxruns.run_guest(["runner"], report), 0)
            self.code, self.text = 2, REPORT
            self.assertNotEqual(psxruns.run_guest(["runner"], report), 0)
            self.assertEqual(report.read_text(encoding="utf-8"), REPORT)
            for self.code, stop in psxruns.STOPS.items():
                self.text = REPORT.replace("budget used up", stop)
                self.assertEqual(psxruns.run_guest(["runner"], report, allow_exec=True), 0)
                self.assertEqual(report.read_text(encoding="utf-8"), self.text)
