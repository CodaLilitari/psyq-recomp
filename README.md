# psyq-recomp

A clean-room toolkit for native PC ports of PlayStation games built with Sony's PSY-Q libraries. The plan: translate the game's own MIPS R3000A code into C ahead of time, and stop the PlayStation at the library boundary. Calls into libgpu, libgte, libcd, libspu, libpad, libetc and the rest land in native code. Models of the console's chips exist only as the baseline those replacements are checked against, and are switched off as each family is replaced. It is the PlayStation counterpart of [katana-recomp](https://github.com/CodaLilitari/katana-recomp) and works the same way.

**Status, 16 December 2026.** The disc reader, the survey tool, the recompiler (overlays included), the runtime core and the first device models of the baseline are written and tested. The first game's executable and its overlays recompile to C and run headless on virtual time, with interrupts taken through the BIOS's exception path. The game reads its files from the user's disc image, reads its pad, finds no memory card, streams its three opening movies and enters its game loop. There it stops at its own process scheduler. Its processes now run on host fibers (`runtime/fiber.c`) under the game's native scheduler overrides in OpenMKSF, the GTE commands are written from psx-spx, UNR perspective division included, VRAM is real and the GPU's primitives draw into it on the CPU (`--frame` writes a run's display area out as a PPM). Nothing is heard yet, and no library is replaced yet; the MDEC is next. [Roadmap](docs/roadmap.md) · [Architecture](docs/architecture.md) · [Prior art](docs/prior-art.md) · [Developer handoff](docs/handoff.md)

**First project** · [OpenMKSF](https://github.com/CodaLilitari/OpenMKSF), a native PC port of *Mortal Kombat: Special Forces* (PlayStation, USA). It uses this toolkit as a submodule.

## Why

- **A port, not an emulator.** No interpreter, no JIT, no BIOS image. The product has no model of the GPU, SPU, CD controller or MDEC wherever the game goes through its libraries; the models live in the baseline, as the reference.
- **The gap it fills.** PsyCross and PsyZ already replace PSY-Q natively, but only for games whose source has been decompiled first. The PlayStation recompilers recompile the game and keep models of the console's chips under it as the main path; PS1Recomp and RecompOne answer some PSY-Q calls natively. Nobody we found recompiles the game, replaces the libraries *and* retires the models. [Prior art](docs/prior-art.md) has the survey, with licences.
- **Permissive.** Apache-2.0, written from documentation and observed behaviour. Of the PlayStation recompilers we found, PS1Recomp is GPL-3.0 and PSXRecomp is PolyForm Noncommercial. RecompOne is MIT and is our design reference, but parts of its repository are not clean ([prior art](docs/prior-art.md#recompone-file-by-file)).
- **Reusable.** PSY-Q games link the same libraries, so the replacements and the signature sets that find them carry over from game to game.
- **Built for features.** The library boundary is where resolution, widescreen, texture packs, keyboard and mouse and better sound hook in.

## Try the tools without a disc

Run these from the toolkit root with Python 3.10 or newer. They need only the standard library.

```sh
python -B -m unittest discover tests
```

The tests build a small synthetic disc image and synthetic MIPS code in memory. Two of them also need a C11 compiler (gcc or clang, or the one `$CC` names; `tests/cc.py` finds it): `tests/test_emit.py` compiles recompiled test code and compares it with a separate interpreter (`tests/mips_ref.py`), and `tests/test_runtime.py` runs small programs over the BIOS's interrupt handling and the device models.

## Survey your own disc

Use a fresh directory outside the checkout. In these examples the image is in `../psx-work`. The tools open game images read-only.

```sh
python -B tools/psxdisc.py identify ../psx-work/game.cue
python -B tools/psxdisc.py ls ../psx-work/game.cue --hash --tsv ../psx-work/files.tsv
python -B tools/psxdisc.py extract ../psx-work/game.cue ../psx-work/extracted /SYSTEM.CNF /SLUS_000.00
python -B tools/psxscan.py ../psx-work/extracted/SLUS_000.00 --lib-start 0x80070000 --tsv ../psx-work/functions.tsv
```

- `psxdisc.py` reads CUE/BIN images (Mode 1 or Mode 2, 2048, 2336 or 2352-byte sectors) and bare images. `identify` prints track hashes in the forms redump.org uses (CRC32, MD5, SHA-1), the licence text, `SYSTEM.CNF` and the boot executable's header. `ls` lists every file with its first sector, its XA attributes and how many Form 2 sectors (movie and XA audio) it holds. `extract` writes Form 2 files as raw sectors.
- `psxscan.py` follows control flow through a PS-X EXE or a raw overlay. It reports functions, BIOS call stubs, I/O register access (direct, and through the data words the libraries keep register addresses in), GTE use and calls that leave the binary. Give `--lib-start` the first address of the linked libraries to count the library boundary: library functions called from game code.

Keep reports and extracted files local. Only publish names, addresses and hashes, after review.

## Recompile and run

```sh
python -B recomp/psxrecomp.py ../psx-work/extracted/SLUS_000.00 --out ../psx-work/generated --config game.json
```

This writes one C function per guest function, a function table and `recomp-report.txt` into `generated/`, which is derived from the game and stays out of every repository. Add `--overlay NAME=FILE@BASE` for each overlay the game loads. Compile it with the C files in `runtime/` (with the game's own `psx_game_init`, or `game_none.c`), then run `headless GAME.EXE --disc GAME.BIN --trace trace.txt`, where `GAME.BIN` is the user's disc image with raw 2,352-byte sectors; `--input FILE` holds pad buttons by frame. gcc and clang build it on Linux; on Windows, LLVM's clang built the first run (before the device models) and gave the same results. Each game's repository has a script that does all of this; OpenMKSF's is `tools/build_headless.py`.

## No game data, no SDK code

This repository never contains disc images, files from discs, BIOS images, recompiled game code, or any code from Sony's or SN Systems' development kits: no headers, no library objects, no sample code, and no decompiled library code. Each game project tells you how to use your own disc. Rules for contributors, human or AI: [AGENTS.md](AGENTS.md).

## Credits

- **Andrei Kiralv**: project lead
- **Red** (Claude, by Anthropic): design, disc reader, survey tool, prior-art survey and RecompOne review, MIPS decoder and analysis, C emitter, runtime, BIOS interrupt handling, the first device models, tests, documentation
- **Vespera** (Gemini in Antigravity, by Google DeepMind): Windows build check and fixes
- **Muse Code** (muse-wonder-full-1.0, by Meta): host fibers and fiber-safe stopping, the GTE commands, VRAM and the CPU renderer, tests

## License

[Apache License 2.0](LICENSE) with the [AI Attribution Addendum](LICENSE-ADDENDUM.md). Redistributions, modified or not, must keep the credits in [NOTICE](NOTICE), including those for the project's AI collaborators.

PlayStation is a trademark of Sony Interactive Entertainment. PSY-Q is the development kit licensed developers used for it: SN Systems' tools with Sony's libraries. This project is not affiliated with or endorsed by Sony, SN Systems or any game publisher.
