"""Try packages on this computer: a local MCP server for a test PC. Python 3.10+, stdio only, with psxmcp.py beside it.

builds/ beside this file holds packages as GitHub builds them. setup unpacks one and builds its game in data/, from the
copy of the disc that the installed game has. That game and its saves are only read. graphics hands a call on to the
package's own adapter. A client names a build, never a path.
"""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import time
import zipfile

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))
import psxmcp  # noqa: E402

DATA, PYTHON = ("LOCALAPPDATA", "python/python.exe") if os.name == "nt" else ("XDG_DATA_HOME", "python/bin/python3")
WHERE = "import sys; sys.path.insert(0, sys.argv[1]); import setup_game as s; print(s.home() / 'game' / s.DISC)"


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


class Bench:
    project = "psyq-bench"

    def __init__(self, root=ROOT):
        self.root, self.unpacked = root, root / "unpacked"

    def stop(self):
        """Every call ends what it began."""

    def tools(self):
        """No lists of names in here: clients ask once, and builds come and go."""
        calls = [
            ("builds", "List the packages in the bench's builds folder and say which one is set up.", {}, ()),
            ("setup", "Unpack a package and build its game from the installed game's copy of the disc. Takes half a minute "
                      "or more. The installed game and its saves stay as they are. Answers with the presets for graphics.",
             {"build": {"type": "string", "description": "One that builds lists."}}, ["build"]),
        ]
        result = [dict(name=name, description=text, inputSchema=psxmcp.object_schema(props, required))
                  for name, text, props, required in calls]
        graphics, = (tool for tool in psxmcp.tools({"": {"case": ""}}) if tool["name"] == "graphics")
        graphics["inputSchema"]["properties"]["preset"] = {"type": "string", "description": "One that setup answered with."}
        return [*result, graphics]

    def builds(self):
        return {p.name: p for p in sorted(self.root.glob("builds/*")) if p.name.endswith((".zip", ".tar.gz"))}

    def current(self):
        """The build that is set up. Its record is the last thing setup writes."""
        try:
            return json.loads((self.unpacked / "ready.json").read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return {}

    def run(self, app, *command, seconds, data=True, **options):
        """The package's own Python, which sees the bench's data folder in place of the user's."""
        env = {**os.environ, **({DATA: str(self.root / "data")} if data else {})}
        try:
            return subprocess.run([app / PYTHON, "-I", "-B", "-X", "utf8", *command], env=env, timeout=seconds,
                                  stdout=subprocess.PIPE, encoding="utf-8", errors="replace",
                                  creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0), **options)
        except subprocess.TimeoutExpired:
            raise RuntimeError(f"The package was not done after {seconds} seconds.") from None

    def setup(self, build):
        if build not in [*self.builds()]:
            raise ValueError("Name one of the packages that builds lists.")
        package = self.builds()[build]
        if self.unpacked.exists():
            shutil.rmtree(self.unpacked)
        self.unpacked.mkdir()
        try:
            if package.suffix == ".zip":
                with zipfile.ZipFile(package) as archive:
                    archive.extractall(self.unpacked)
            else:
                with tarfile.open(package) as archive:
                    archive.extractall(self.unpacked, filter="data")
            app, = self.unpacked.glob("*/app")
        except (zipfile.BadZipFile, tarfile.TarError, EOFError, ValueError):
            raise RuntimeError(f"{build} is not a whole package.") from None
        (self.root / "data").mkdir(exist_ok=True)
        quiet = dict(stdin=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        done = self.run(app, app / "setup_game.py", "--setup-only", seconds=900, **quiet)
        if done.returncode == 10:                       # it needs the disc
            disc = self.run(app, "-c", WHERE, app, seconds=60, data=False, **quiet).stdout.strip()
            if not Path(disc).is_file():
                raise RuntimeError(f"Set {app.parent.name} up once with its own launcher. The bench copies the disc from there.")
            done = self.run(app, app / "setup_game.py", "--setup-only", "--disc", disc, seconds=900, **quiet)
        if done.returncode:
            raise RuntimeError("Setup failed: " + " / ".join(done.stdout.strip().splitlines()[-3:]))
        presets = json.loads((app / "agent.json").read_text(encoding="utf-8"))
        record = dict(build=build, sha256=digest(package), project=app.parent.name, release=(app / "release.txt").read_text(encoding="utf-8").strip(),
                      presets=psxmcp.recorded(presets), app=app.relative_to(self.root).as_posix())
        (self.unpacked / "ready.json").write_text(json.dumps(record), encoding="utf-8")
        return record

    def graphics(self, args):
        ready = self.current()
        if not ready:
            raise ValueError("Set a build up first.")
        app = self.root / ready["app"]
        call = {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "graphics", "arguments": args}}
        # Its 120 seconds are for the run. Checking the installed files takes some, too.
        said = self.run(app, app / "psxmcp.py", input=json.dumps(call) + "\n", stderr=subprocess.DEVNULL, seconds=180)
        try:
            return json.loads(said.stdout)["result"]
        except (ValueError, KeyError):
            raise RuntimeError("The package's adapter did not answer.") from None

    def call(self, name, args):
        if not isinstance(args, dict):
            raise ValueError("Expected tool arguments.")
        if name == "graphics":
            return self.graphics(args)
        started = time.monotonic()
        if name == "builds" and not args:
            result = dict(builds=[dict(build=build, sha256=digest(path)) for build, path in self.builds().items()],
                          ready=self.current() or None)
        elif name == "setup" and set(args) == {"build"}:
            result = dict(self.setup(args["build"]), seconds=round(time.monotonic() - started, 1))
        else:
            raise ValueError("Unknown tool or unexpected arguments.")
        return {"content": [{"type": "text", "text": json.dumps(result)}], "isError": False}


if __name__ == "__main__":
    psxmcp.serve(Bench(), __file__, __doc__)
