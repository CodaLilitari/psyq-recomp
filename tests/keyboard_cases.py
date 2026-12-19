"""SDL event and BIOS checks for test_frontends.Frontends."""
import socket
import subprocess


class KeyboardCases:
    def test_keyboard_both_ports_focus_and_short_taps(self):
        for layout in ("classic", "wasd"):
            with self.subTest(layout=layout):
                run, _ = self.launch(self.play, "--frames", "42", "--p2", "--kb-layout", layout, keyboard=layout)
                self.assertEqual(run.returncode, 6, run.stderr)
                self.assertIn("controls complete", run.stdout, run.stdout)
                self.assertIn("keys 41 00000000", run.stdout)

    def test_conflicting_controller_sources(self):
        for options in (["--gamepad-port", "0"], ["--gamepad-port", "2", "--input2", "missing"],
                        ["--join", "127.0.0.1:1", "--gamepad-port", "2"],
                        ["--host", "127.0.0.1:1", "--input2", "missing"]):
            with self.subTest(options=options):
                run, _ = self.launch(self.play, *options)
                self.assertEqual(run.returncode, 64, run.stderr)

    def test_online_keyboard_uses_local_controls_on_both_peers(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.bind(("127.0.0.1", 0))
            address = f"127.0.0.1:{sock.getsockname()[1]}"
        peers = []
        try:
            for role in ("host", "join"):
                cmd, env = self.command(self.play, "--frames", "40", "--" + role, address, keyboard=role)
                peers.append(subprocess.Popen(cmd, env=env, cwd=self.work, stdout=subprocess.PIPE,
                                              stderr=subprocess.PIPE, text=True))
            for p in peers:
                out, err = p.communicate(timeout=12)
                self.assertEqual(p.returncode, 6, err)
                # Host Cross, joining player Circle. Their local P2 keys are ignored.
                self.assertIn("keys 30 20004000", out, out)
        finally:
            for p in peers:
                if p.poll() is None:
                    p.kill()
                p.communicate(timeout=5)
