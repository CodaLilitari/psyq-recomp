"""The server that tries whole packages, with a made-up package. Its programs are a few lines of Python."""
from __future__ import annotations

import io
import json
import os
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import psxbench  # noqa: E402
import psxmcp  # noqa: E402

SETUP = """
import os, sys
from pathlib import Path
DISC = "disc.bin"
def home(): return Path(os.environ[%r]) / "Port/us"
if __name__ == "__main__":
    disc = home() / "game" / DISC
    if "--disc" in sys.argv:
        disc.parent.mkdir(parents=True)
        disc.write_bytes(Path(sys.argv[sys.argv.index("--disc") + 1]).read_bytes())
    if not disc.is_file():
        sys.exit(10)
    print("Compiling..."); print("RESULT")
    sys.exit("RESULT" == "no compiler")
""" % psxbench.DATA
ADAPTER = """
import json, os, sys
call = json.loads(sys.stdin.readline())
text = json.dumps([call["method"], call["params"], os.environ[%r]])
print(json.dumps({"jsonrpc": "2.0", "id": call["id"], "result": {"isError": False, "content": [{"type": "text", "text": text}]}}))
""" % psxbench.DATA


class Bench(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.home, self.root = Path(temp.name) / "Joué local", Path(temp.name) / "bench"
        (self.root / "builds").mkdir(parents=True)
        self.bench = psxbench.Bench(self.root)
        for ctx in (patch.dict(os.environ, {psxbench.DATA: str(self.home)}), patch.object(psxbench, "PYTHON", sys.executable)):
            ctx.start()
            self.addCleanup(ctx.stop)

    def package(self, name, result="done"):
        files = {"setup_game.py": SETUP.replace("RESULT", result), "psxmcp.py": ADAPTER, "release.txt": "v1.2.3\n",
                 "agent.json": '{"first": {"target": "x"}, "fight": {"target": "x", "case": "fight-9"}}'}
        path = self.root / "builds" / name
        if name.endswith(".zip"):
            with zipfile.ZipFile(path, "w") as archive:
                for file, text in files.items():
                    archive.writestr("Port/app/" + file, text)
            return
        with tarfile.open(path, "w:gz") as archive:
            for file, text in files.items():
                entry = tarfile.TarInfo("Port/app/" + file)
                entry.size = len(text.encode())
                archive.addfile(entry, io.BytesIO(text.encode()))

    def install(self):
        disc = self.home / "Port/us/game/disc.bin"
        disc.parent.mkdir(parents=True)
        disc.write_bytes(b"a disc")

    def ask(self, name, args=None, error=False):
        reply = psxmcp.dispatch(self.bench, {"jsonrpc": "2.0", "id": 7, "method": "tools/call",
                                             "params": {"name": name, "arguments": args or {}}})["result"]
        text = reply["content"][0]["text"]
        self.assertEqual(reply["isError"], error, text)
        return text if error else json.loads(text)

    def test_a_build_is_set_up_beside_the_installed_game(self):
        self.install()
        self.package("new.zip")
        self.package("other.tar.gz", "also done")
        self.assertEqual([b["build"] for b in self.ask("builds")["builds"]], ["new.zip", "other.tar.gz"])
        self.assertIsNone(self.ask("builds")["ready"])
        self.assertIn("Set a build up first", self.ask("graphics", {"preset": "fight"}, error=True))
        for build in ("new.zip", "other.tar.gz"):
            got = self.ask("setup", {"build": build})
            self.assertEqual((got["build"], got["project"], got["release"], got["presets"]), (build, "Port", "v1.2.3", ["fight"]))
            self.assertEqual(self.ask("builds")["ready"]["sha256"], got["sha256"])
            method, params, data = self.ask("graphics", {"preset": "fight", "scale": 8})
            self.assertEqual((method, params), ("tools/call", {"name": "graphics", "arguments": {"preset": "fight", "scale": 8}}))
            self.assertEqual(Path(data), self.root / "data")
        self.assertEqual((self.root / "data/Port/us/game/disc.bin").read_bytes(), b"a disc")
        self.assertEqual([p.relative_to(self.home).as_posix() for p in self.home.rglob("*") if p.is_file()],
                         ["Port/us/game/disc.bin"])

    def test_what_stands_in_the_way_is_said(self):
        self.package("new.zip")
        self.assertIn("Set Port up once", self.ask("setup", {"build": "new.zip"}, error=True))
        self.install()
        self.package("broken.zip", "no compiler")
        self.assertEqual(self.ask("setup", {"build": "broken.zip"}, error=True), "Setup failed: Compiling... / no compiler")
        self.assertIsNone(self.ask("builds")["ready"])
        whole = (self.root / "builds/broken.zip").read_bytes()
        for name, data in (("half.zip", whole[:len(whole) // 2]), ("half.tar.gz", b"\x1f\x8b\x08"), ("empty.zip", b"")):
            (self.root / "builds" / name).write_bytes(data)
            self.assertEqual(self.ask("setup", {"build": name}, error=True), name + " is not a whole package.")
        for args in ({}, {"build": "../new.zip"}, {"build": "new.zip", "disc": "x"}, {"build": ["new.zip"]}):
            with self.subTest(args=args):
                self.ask("setup", args, error=True)

    def test_tools(self):
        tools = {t["name"]: t["inputSchema"] for t in psxmcp.dispatch(
            self.bench, {"jsonrpc": "2.0", "id": 1, "method": "tools/list"})["result"]["tools"]}
        self.assertEqual(list(tools), ["builds", "setup", "graphics"])
        # A client may hold on to this list while other builds come in.
        self.assertNotIn("enum", {**tools["setup"]["properties"]["build"], **tools["graphics"]["properties"]["preset"]})
        self.assertEqual(tools["graphics"]["properties"]["scale"]["enum"], list(psxmcp.SCALES))
        self.assertTrue(all(schema["additionalProperties"] is False for schema in tools.values()))


if __name__ == "__main__":
    unittest.main()
