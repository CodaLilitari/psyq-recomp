"""Drive the real player through its offline VBlank protocol in test_frontends."""
import concurrent.futures
from pathlib import Path
import subprocess
import tempfile


class AgentCases:
    def agent_process(self, *args, early=False):
        _, env = self.command(self.play, env={"TEST_AGENT": "1", "SDL_AUDIO_DRIVER": "invalid",
                                             "SDL_VIDEO_DRIVER": "invalid"})
        env.pop("TEST_AGENT_EXIT", None)
        if early:
            env["TEST_AGENT_EXIT"] = "1"
        return [self.play, self.work / "loop.exe", "--agent", *args], env

    def test_agent_turns_and_current_display(self):
        cmd, env = self.agent_process("--stack", "0x801ffff0", "--disable-device", "sio0,cdrom,gpu,mdec,spu,dma")
        with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(1) as pool:
            shot = Path(folder) / "agent.ppm"
            with subprocess.Popen(cmd, cwd=folder, env=env, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as child:
                def reply(command=None):
                    if command is not None:
                        child.stdin.write(command + "\n")
                        child.stdin.flush()
                    return pool.submit(child.stdout.readline).result(timeout=5).rstrip()

                try:
                    first = reply()
                    self.assertRegex(first, r"^READY 1 \d+$")
                    self.assertFalse(shot.exists())
                    self.assertEqual(reply("SHOT"), "SHOT")
                    header = b"P6\n256 240\n255\n"
                    self.assertEqual(shot.read_bytes(), header + bytes(256 * 240 * 3))
                    later = reply("STEP 3 16384 65535")
                    self.assertRegex(later, r"^READY 4 \d+$")
                    self.assertGreater(int(later.split()[2]), int(first.split()[2]))
                    self.assertEqual(reply("SHOT"), "SHOT")
                    red = shot.read_bytes()
                    self.assertTrue(red.startswith(header + b"\xff\x00\x00" * 16))
                    self.assertEqual(reply("SHOT"), "SHOT")
                    self.assertEqual(shot.read_bytes(), red)
                    self.assertRegex(reply("STEP 1 0 8"), r"^READY 5 \d+$")
                    self.assertEqual(reply("SHOT"), "SHOT")
                    self.assertTrue(shot.read_bytes().startswith(header + b"\x00\xff\x00" * 16))
                    self.assertEqual(reply("STOP"), "")
                    self.assertEqual(child.wait(timeout=5), 0)
                    self.assertEqual(child.stderr.read().splitlines(), [
                        "pads 1 4000 ffff", "pads 2 4000 ffff", "pads 3 4000 ffff", "pads 4 0000 0008",
                    ])
                finally:
                    if child.poll() is None:
                        child.kill()
                        child.wait(timeout=5)

    def test_agent_starts_from_a_vram_snapshot(self):
        blue = b"\x00\x7c" * 16
        with tempfile.TemporaryDirectory() as folder:
            snapshot, shot = Path(folder) / "vram.bin", Path(folder) / "agent.ppm"
            snapshot.write_bytes(blue + bytes(1024 * 512 * 2 - len(blue)))
            cmd, env = self.agent_process("--vram-in", "vram.bin")
            run = subprocess.run(cmd, cwd=folder, env=env, input="SHOT\nSTOP\n", text=True, capture_output=True, timeout=5)
            self.assertEqual((run.returncode, run.stdout.splitlines()[1:]), (0, ["SHOT"]), run.stderr)
            self.assertTrue(shot.read_bytes().startswith(b"P6\n256 240\n255\n" + b"\x00\x00\xff" * 16 + bytes(3)))
            for name, code in (("missing.bin", 70), ("--stack", 64)):
                with self.subTest(name=name):
                    cmd, env = self.agent_process("--vram-in", name)
                    run = subprocess.run(cmd, cwd=folder, env=env, input="STOP\n", text=True, capture_output=True, timeout=5)
                    self.assertEqual((run.returncode, run.stdout), (code, ""), run.stderr)

    def test_agent_eof_and_early_guest_exit(self):
        for data, early, code in [("", False, 0), ("STEP 7200 1 2\n", True, 5)]:
            with self.subTest(data=data):
                cmd, env = self.agent_process(early=early)
                result = subprocess.run(cmd, cwd=self.work, env=env, input=data, text=True,
                                        capture_output=True, timeout=5)
                self.assertEqual(result.returncode, code, result.stderr)
                self.assertRegex(result.stdout, r"^READY 1 \d+\n$")

    def test_agent_rejects_invalid_commands(self):
        cmd, env = self.agent_process()
        for line in ("STEP 0 1 2", "STEP 7201 1 2", "STEP 1 65536 2", "STEP 1 -1 0", "STEP 1 2 +3",
                     "STEP 1 2 99999999999999", "STEP 1 2 0xff", "STEP 1 2", "STEP 1 2 3 4",
                     "SHOT other.ppm", "SHOT\0trailing", "STOP" + "x" * 80):
            with self.subTest(line=line):
                run = subprocess.run(cmd, cwd=self.work, env=env, input=line + "\n", text=True,
                                     capture_output=True, timeout=5)
                self.assertEqual(run.returncode, 64, run.stderr)
                self.assertRegex(run.stdout, r"^READY 1 \d+\n$")

    def test_agent_rejects_interactive_and_file_options(self):
        for args in (("--p2",), ("--renderer", "gpu"), ("--card", "save.mcd"), ("--input2", "test.txt"),
                     ("--host", "0"), ("--trace", "log"), ("--frame", "shot.ppm"), ("--stack", "0x12xx"),
                     ("--agent",), ("second.exe",)):
            with self.subTest(args=args):
                cmd, env = self.agent_process(*args)
                run = subprocess.run(cmd, cwd=self.work, env=env, input="STOP\n", text=True,
                                     capture_output=True, timeout=5)
                self.assertEqual(run.returncode, 64, run.stderr)
                self.assertEqual(run.stdout, "")
