"""The JSON control protocol on the headless runner, through tools/psxagent.py: looking, writing RAM, snapshots,
and scripts that repeat what was done by hand. test_frontends.py covers the same protocol on the player."""
import os
import signal
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(ROOT / "tools"))

import psxagent  # noqa: E402
from asm import T0, V0, V1, ZERO, Asm  # noqa: E402
from cc import CC, EXE, EXTRA_FLAGS, WINDOWS  # noqa: E402
from test_runtime import RUNTIME  # noqa: E402

BASE = 0x80010000
COUNTER = 0x80020000        # goes up all the time
TOTAL = 0x80020004          # goes up by whatever is at STEP
STEP = 0x80020008


def guest() -> bytes:
    a = Asm(BASE)
    a.label("main")
    a.lui(T0, COUNTER >> 16)
    a.label("loop")
    a.lw(V0, 0, T0); a.nop(); a.addiu(V0, V0, 1); a.sw(V0, 0, T0)
    a.lw(V0, 4, T0); a.lw(V1, 8, T0); a.nop(); a.addu(V0, V0, V1); a.sw(V0, 4, T0)
    a.b("loop"); a.nop()
    return a.exe("main")


class AgentCleanupTest(unittest.TestCase):
    @staticmethod
    def stopped():
        session = object.__new__(psxagent.Agent)
        session.child = Mock(returncode=0)
        session.folder = Mock()
        return session

    @patch("time.sleep")
    def test_release_runner_log_after_windows_sharing_violation(self, delay):
        session = self.stopped()
        busy = PermissionError("runner.log still open")
        busy.winerror = 32
        session.folder.cleanup.side_effect = [busy, None]
        self.assertEqual(session.close(), 0)
        self.assertEqual(session.folder.cleanup.call_count, 2)
        delay.assert_called_once()

    @patch("time.sleep")
    def test_do_not_hide_persistent_errors(self, delay):
        for code in (5, 32):
            session = self.stopped()
            error = PermissionError("cleanup failed")
            error.winerror = code
            session.folder.cleanup.side_effect = error
            with self.assertRaises(PermissionError):
                session.close()
            self.assertEqual(session.folder.cleanup.call_count, 6 if code == 32 else 1)


@unittest.skipUnless(CC, "needs a C11 compiler")
class AgentTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory(prefix="psyq-agent-")
        cls.addClassCleanup(folder.cleanup)
        cls.work = Path(folder.name)
        cls.exe = cls.work / "count.exe"
        cls.exe.write_bytes(guest())
        subprocess.run([sys.executable, "-B", str(ROOT / "recomp/psxrecomp.py"), "count.exe", "--out", "."],
                       cwd=cls.work, check=True, stdout=subprocess.DEVNULL, timeout=30)
        cls.runner = cls.work / ("headless" + EXE)
        cls.build(ROOT / "runtime/game_none.c", cls.runner)

    @classmethod
    def build(cls, game, runner):
        rt = ROOT / "runtime"
        subprocess.run([CC, "-std=c11", "-O1", "-fwrapv", "-fno-strict-aliasing", *EXTRA_FLAGS, "-I", str(rt), "-I", ".",
                        *(rt / f for f in RUNTIME + ["net.c", "headless.c"]), game,
                        *cls.work.glob("recomp_*.c"), *(["-lws2_32"] if WINDOWS else []), "-o", runner],
                       cwd=cls.work, check=True, timeout=120)

    def agent(self):
        game = psxagent.Agent(self.runner, self.exe)
        self.addCleanup(game.close)
        return game

    def headless(self, *options):
        """A run without the protocol: its report and its RAM."""
        ram = self.work / (self._testMethodName + ".ram")
        report = self.work / (self._testMethodName + ".txt")
        result = subprocess.run([self.runner, self.exe, "--ram", ram, "--report", report, *options], cwd=self.work,
                                capture_output=True, text=True, timeout=30)
        return result, report.read_text() if report.exists() else "", ram.read_bytes() if ram.exists() else b""

    def test_looking_costs_nothing(self):
        game = self.agent()
        self.assertEqual(game.frame, 1)
        game.step(20, "up", "cross")
        self.assertEqual((game.frame, game.state["buttons"]), (21, 0x4010))
        before = dict(game.state)
        count, total, step = game.peek(COUNTER, 3)
        self.assertGreater(count, 20)
        self.assertEqual((total, step), (0, 0))
        self.assertEqual(game.peek(COUNTER & 0x1FFFFFFF), [count])                 # the same RAM, by another address
        ram = game.ram()
        self.assertEqual(len(ram), 0x200000)
        self.assertEqual(int.from_bytes(ram[COUNTER & 0x1FFFFF:][:4], "little"), count)
        self.assertTrue(game.shot().startswith(b"P6\n"))
        self.assertTrue(game.png().startswith(b"\x89PNG"))
        self.assertEqual({k: game.ask("state")[k] for k in before}, before)

    def test_nothing_new_does_not_end_a_session(self):
        """This guest only counts. A run of its own takes that for a wait and stops; here the caller decides."""
        result, report, _ = self.headless("--frames", "200")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("with nothing new", report)
        self.assertEqual(self.agent().step(200)["frame"], 201)

    def test_starting_from_a_vram_snapshot(self):
        blue = b"\x00\x7c" * 16
        vram = self.work / "vram.bin"
        vram.write_bytes(blue + bytes(1024 * 512 * 2 - len(blue)))
        with psxagent.Agent(self.runner, self.exe, vram_in=vram) as game:
            self.assertTrue(game.shot().startswith(b"P6\n256 240\n255\n" + b"\x00\x00\xff" * 16 + bytes(3)))
        with self.assertRaisesRegex(psxagent.AgentError, "exit 70"):
            psxagent.Agent(self.runner, self.exe, vram_in=self.work / "missing.bin")

    def test_bad_requests_change_nothing(self):
        game = self.agent()
        for command in ("peek 0x80020001 1", "peek 0x80020000 0", "peek 0x80020000 1025", "peek 0x801ffffc 2",
                        "peek 0x1f801810 1", "peek 0x80020000", "poke 0x1f801810 1", "poke 0x80020002 1",
                        "poke 0x80020000 0x100000000", "poke 0x80020000 -1", "snap a/b", "snap ", "snap " + "x" * 32,
                        "load nothing", "drop nothing", "restart"):
            with self.subTest(command=command), self.assertRaises(psxagent.AgentError):
                game.ask(command)
        self.assertEqual(game.ask("state")["frame"], 1)
        with self.assertRaises(ValueError):
            game.step(1, "jump")

    def test_a_poke_is_part_of_the_script(self):
        game = self.agent()
        game.step(5)
        game.poke(STEP, 3)
        game.step(3, "right")
        game.step(4, "right")
        game.step(6)
        game.poke(STEP, 0)
        game.step(10, "square")
        count, total = game.peek(COUNTER, 2)
        self.assertGreater(total, 0)
        script = self.work / "route.txt"
        game.save(script)
        self.assertEqual(script.read_text(), "6 poke 0x80020008=0x00000003\n6 right 7\n19 poke 0x80020008=0x00000000\n"
                                             "19 square 10\n# up to frame 29\n")
        # The same run without stopping, and again by hand. (A run that ends at a frame budget stops a few
        # instructions past the pause.)
        again = self.agent()
        again.play(script)
        self.assertEqual((again.state, again.ram()), (game.state, game.ram()))
        result, report, ram = self.headless("--input", script, "--frames", "29")
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertIn("script: 2 words of RAM to write", report)
        self.assertEqual(int.from_bytes(ram[TOTAL & 0x1FFFFF:][:4], "little"), total)
        # --poke does the same as a poke line.
        _, _, ram = self.headless("--poke", f"6:{STEP:#x}=3", "--poke", f"19:{STEP:#x}=0", "--frames", "29")
        self.assertEqual(int.from_bytes(ram[TOTAL & 0x1FFFFF:][:4], "little"), total)

    def test_scripts_are_checked(self):
        for number, line in enumerate(("5 poke 0x80020001=1", "5 poke 0x80020000", "5 poke 0x1f801810=1", "5 fly 3",
                                       "5 poke 0x80020000=0x1ffffffff")):
            with self.subTest(line=line):
                script = self.work / f"bad{number}.txt"
                script.write_text("# a comment\n" + line + "\n")
                result, report, _ = self.headless("--input", script, "--frames", "10")
                self.assertEqual((result.returncode, report), (70, ""))
                self.assertIn(":2:", result.stderr)
        result, report, _ = self.headless("--poke", "0x80020000=1", "--frames", "10")
        self.assertEqual((result.returncode, report), (64, ""))
        long = self.work / "long.txt"                                   # there is no limit on the number of lines
        long.write_text("".join(f"{frame} up 1\n" for frame in range(2, 5002, 2)) + "3 poke 0x80020008=1\n")
        result, _, ram = self.headless("--input", long, "--frames", "10")
        self.assertEqual(result.returncode, 6, result.stderr)

    def test_game_options(self):
        """--option goes to the game's native code, and one it does not know is refused."""
        for option, code, message in (("speed=3", 64, "this game has no option speed=3"), ("speed", 64, "NAME=VALUE")):
            result, report, _ = self.headless("--option", option, "--frames", "3")
            self.assertEqual((result.returncode, report), (code, ""))
            self.assertIn(message, result.stderr)
        source = self.work / "options.c"
        source.write_text("""#include "runtime.h"
            #include <stdio.h>
            #include <stdlib.h>
            #include <string.h>
            void psx_game_init(psx_cpu *c) {
                const char *step = psx_game_option("step");
                (void)c;
                if (step && atoi(step) > 9) { fputs("step goes up to 9\\n", stderr); psx_game_option_reject("step"); }
                else if (step) { uint32_t v = (uint32_t)atoi(step); memcpy(psx_ram + 0x20008, &v, 4); }
                if (psx_game_option("other")) exit(99);
                const char *tint = psx_picture_option("tint"), *in_game = psx_game_option_in_game();
                if (tint) printf("tint %s, in the game: %s\\n", tint, in_game ? in_game : "nothing");
            }""")
        runner = self.work / ("options" + EXE)
        self.build(source, runner)
        ram = self.work / "options.ram"
        run = [runner, self.exe, "--frames", "5", "--ram", ram]
        for given, step in ((["--option", "step=2"], 2), (["--option", "step=2", "--option", "step=5"], 5), ([], 0)):
            result = subprocess.run([*run, *given], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 6, result.stderr)
            self.assertEqual(int.from_bytes(ram.read_bytes()[STEP & 0x1FFFFF:][:4], "little"), step)
            reported = [line for line in result.stdout.splitlines() if line.startswith("option: ")]
            self.assertEqual(reported, ["option: " + text for text in given[1::2]])
        # What only changes the picture is allowed online. One that the game sees is not, also next to such a one.
        for given, said in ((["tint=red"], "tint red, in the game: nothing"), (["tint=red", "step=2"], "tint red, in the game: step=2")):
            result = subprocess.run([*run, *(part for text in given for part in ("--option", text))],
                                    capture_output=True, text=True, timeout=30)
            self.assertEqual((result.returncode, result.stdout.splitlines()[0]), (6, said), result.stderr)
        for option, message in (("steps=2", "this game has no option steps=2\n"),
                                ("step=10", "step goes up to 9\nthis game has no option step=10\n")):
            result = subprocess.run([*run, "--option", option], capture_output=True, text=True, timeout=30)
            self.assertEqual((result.returncode, result.stderr), (64, message))
        with psxagent.Agent(runner, self.exe, options={"step": 4}) as game:
            self.assertEqual(game.peek(STEP), [4])
        with self.assertRaisesRegex(psxagent.AgentError, "no option steps=2"):
            psxagent.Agent(runner, self.exe, options={"steps": 2})

    def test_a_guest_that_stops_says_why(self):
        source = self.work / "stops.c"
        source.write_text("""#include "devices.h"
            static void stop(psx_cpu *c, uint64_t frame) { if (frame == 5) psx_stop(PSX_STOP_ERROR, c->pc, "out of cheese"); }
            void psx_game_init(psx_cpu *c) { (void)c; psx_game_frame_hook = stop; }""")
        runner = self.work / ("stops" + EXE)
        self.build(source, runner)
        with psxagent.Agent(runner, self.exe) as game:
            game.step(3)
            with self.assertRaisesRegex(psxagent.AgentError, "(?s)guest stopped during step .exit 4.*out of cheese"):
                game.step(3)

    @unittest.skipIf(WINDOWS, "snapshots need fork")
    def test_snapshots(self):
        game = self.agent()
        self.assertEqual(game.step(10), game.snap("ten"))
        at_ten = (dict(game.state), game.ram())
        first = (game.step(30, "up"), game.ram())
        game.snap("forty")
        game.step(5, "down")
        for _ in range(3):                                              # as often as you like, from anywhere
            self.assertEqual((game.load("ten"), game.ram()), at_ten)
            self.assertEqual((game.step(30, "up"), game.ram()), first)
        self.assertEqual(game.load("forty")["frame"], 41)               # kept by another branch
        self.assertEqual(game.script(), "11 up 30\n# up to frame 41\n") # the script is this branch's own
        game.poke(STEP, 7)
        game.snap("ten")                                                # a name can be used again
        game.step(3)
        self.assertEqual((game.load("ten")["frame"], game.peek(STEP)), (41, [7]))
        game.drop("ten")
        with self.assertRaises(psxagent.AgentError):
            game.load("ten")
        self.assertEqual(game.load("forty")["frame"], 41)
        self.assertEqual(game.close(), 0)

    @unittest.skipIf(WINDOWS, "snapshots need fork")
    def test_many_loads_in_a_row(self):
        """Each hands the session to a new process. Now and then one used to get lost on the way."""
        game = self.agent()
        game.snap("a")
        game.step(1)
        game.snap("b")
        for n in range(1500):
            self.assertEqual(game.load("ab"[n % 2])["frame"], 1 + n % 2)
            if n % 100 == 99:
                game.snap("b" if n % 2 else "a")
        self.assertEqual(game.close(), 0)

    @unittest.skipUnless(Path("/proc/self/cmdline").exists(), "looks for the processes in /proc")
    def test_a_loaded_run_that_disappears_ends_the_session(self):
        game = self.agent()
        game.snap("a")
        game.load("a")
        runs = [int(p.parent.name) for p in Path("/proc").glob("[0-9]*/cmdline") if p.read_bytes().startswith(bytes(self.runner))]
        self.assertGreaterEqual(len(runs), 3)                           # the first, the sleeper and the one that runs
        for pid in set(runs) - {game.child.pid}:
            os.kill(pid, signal.SIGKILL)
        self.assertEqual(game.child.wait(timeout=30), 70)
        with self.assertRaisesRegex(psxagent.AgentError, "the loaded run ended without a result"):
            game.ask("state")

    @unittest.skipIf(WINDOWS, "snapshots need fork")
    def test_nothing_is_left_behind(self):
        """However the run ends, its sleeping copies and their pipes go with it."""
        def leftovers(tmp):
            alive = subprocess.run(["ps", "-A", "-o", "command"], capture_output=True, text=True).stdout
            return sorted(p.name for p in Path(tmp).iterdir()), sum(str(self.runner) in line for line in alive.splitlines())

        for ending in ("quit", "quit after a load", "closed input", "killed"):
            with self.subTest(ending=ending), tempfile.TemporaryDirectory() as tmp:
                child = subprocess.Popen([self.runner, self.exe, "--agent-stdio"], cwd=tmp, stdin=subprocess.PIPE,
                                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                         env=dict(os.environ, TMPDIR=tmp))

                def ask(command):
                    child.stdin.write(command.encode() + b"\n")
                    child.stdin.flush()
                    return child.stdout.readline()

                for command in ("step 3 0", "snap a", "step 3 0", "snap b"):
                    self.assertIn(b'"frame"', ask(command))
                self.assertEqual(leftovers(tmp)[1], 3)
                if ending != "quit":
                    self.assertIn(b'"frame":4', ask("load a"))
                    self.assertIn(b'"frame":5', ask("step 1 0"))
                if ending == "killed":
                    child.kill()
                    child.stdin.close()
                else:
                    child.stdin.write(b"quit\n" if ending.startswith("quit") else b"")
                    child.stdin.close()
                self.assertEqual(child.stdout.read(), b"")              # the pipe closes: nobody holds it any more
                self.assertEqual(child.wait(timeout=10), -9 if ending == "killed" else 0)
                child.stdout.close()
                self.assertEqual(leftovers(tmp), ([], 0))


if __name__ == "__main__":
    unittest.main()
