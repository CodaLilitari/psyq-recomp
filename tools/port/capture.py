"""Plays the recorded runs of a game and keeps calls of its functions, for `check` to play again (spy.h).

SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
"""
from __future__ import annotations

import argparse
import concurrent.futures
import os
import subprocess
import time
from pathlib import Path

from . import build

KINDS = ("calls", "images", "pages")


def remove(path: Path) -> None:
    for kind in KINDS:
        path.with_name(f"{path.name}.{kind}").unlink(missing_ok=True)


def complete(path: Path) -> bool:
    return all(path.with_name(f"{path.name}.{kind}").is_file() for kind in KINDS)


def distill(checker: Path, out: Path, sources: list[Path]) -> str:
    """the calls of `sources` that show the most, into `out`"""
    result = subprocess.run([str(checker), "-d", str(out) + ".part", *map(str, sources)], capture_output=True, text=True)
    if result.returncode:
        raise SystemExit(f"{out.name}: the calls cannot be read again (exit code {result.returncode})\n{result.stderr[-2000:]}")
    for kind in KINDS:
        os.replace(f"{out}.part.{kind}", f"{out}.{kind}")
    return result.stdout.strip().rpartition("\n")[2]


def main(game, command, argv):
    parser = argparse.ArgumentParser(prog=f"{game.script} {command}")
    parser.add_argument("--edition")
    parser.add_argument("--only", action="append", help="this recorded run; may be given several times")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    args = parser.parse_args(argv)
    edition = game.edition(args.edition)
    watch = build.watch(game, edition)
    capturer, checker = watch.capturer(), watch.checker()
    folder = game.work / edition.name / "calls"
    folder.mkdir(parents=True, exist_ok=True)
    runs = [r for r in edition.runs() if not args.only or r[0] in args.only]
    if args.only and len(runs) != len(set(args.only)):
        raise SystemExit(f"recorded runs: {' '.join(name for name, _ in edition.runs())}")
    print(f"{edition.name}: {len(watch.functions)} functions, {len(runs)} runs", flush=True)

    def one(case):
        name, arguments = case
        raw, out, began = folder / f"{name}.raw", folder / name, time.time()
        log = folder / f"{name}.log"
        with open(log, "w", encoding="utf-8") as f:
            code = subprocess.run([str(capturer), *arguments, "--report", str(folder / f"{name}.report")], stdout=f, stderr=f,
                                  env={**os.environ, "PORT_CAPTURE": str(raw)}).returncode
        if code not in range(8) or not complete(raw):
            raise SystemExit(f"{name}: the run ended with {code}\n{log.read_text(encoding='utf-8')[-2000:]}")
        size = raw.with_name(raw.name + ".calls").stat().st_size
        said = distill(checker, out, [raw])
        remove(raw)
        print(f"{name}: {size >> 20} MB of calls in {time.time() - began:.0f} s; {said}", flush=True)
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        list(pool.map(one, runs))
    have = [folder / name for name, _ in edition.runs() if complete(folder / name)]
    print(f"all: {distill(checker, game.work / edition.name / 'calls-kept', have)}")
    return 0
