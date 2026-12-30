# Working on psyq-recomp

These rules apply to human contributors and AI agents alike. The design is in [docs/architecture.md](docs/architecture.md); where the work stands is in [docs/handoff.md](docs/handoff.md).

## Direction: replace libraries; device models only as the reference

Andrei set this for the PlayStation work on 15 December 2026: a port, "not a glorified emulation", with the same arrangement katana-recomp has had since 14 December.

- **The product:** the game's own MIPS code, recompiled, with the PSY-Q library functions it calls replaced by native code. Replacements are the work.
- **Then the port:** once a game runs that way, its project can write each of the game's own functions in C and compare it with the original, until nothing recompiled is left ([docs/port.md](docs/port.md)). OpenMKSF does so since 29 December 2026.
- **The baseline:** the game *and its libraries* recompiled over models of the console's devices (GPU, SPU, CD controller, MDEC, DMA, timers, interrupt controller, controller and memory-card port), with BIOS calls answered natively and no BIOS image. It brings a game up and is the reference replacements are checked against: same code, same runtime, same timing, call by call. It is not the product.
- Device models go only as deep as the games need to run as that reference. Once a game runs, new model work needs a reason in the commit message: game code that touches that hardware directly, or a fault that stops the baseline serving as the reference.
- A replacement is finished when the game behaves the same with it as on the baseline, and the model under that family can be switched off.
- A stock emulator, run outside the project, is an occasional independent check. It catches faults the baseline shares with the replacements, such as a recompiler or GTE bug.

## Generic only

This repository holds what every PSY-Q game can use: the recompiler, the runtime, the device models of the baseline, the native library replacements, the signature sets and the tools. Anything that belongs to one game (its addresses, overlay table, symbol names, config, patches, feature glue) lives in that game's repository, which uses this one as a submodule. The first is OpenMKSF.

## Never commit game files or SDK code

- No retail game data: no disc images, no files from a disc or anything converted from them (a texture saved as a PNG is still the texture), no BIOS images. Screenshots of a build running are documentation and are fine; a game's own repository is the place for them.
- **No code derived from a game:** recompiler output and the pseudo-code that `tools/port` prints are made locally and never committed. The C of a port, written by hand from an understanding of what the game does, belongs in that game's own repository, never here.
- **No code from Sony's or SN Systems' development kits**, leaked or otherwise: no headers, no library objects, no sample code, no decompiled library code, and no dumps of library machine code. That rules out PsyZ's `decomp/` directory, the psxsdk sources in sotn-decomp, and RecompOne's `psyq.json` (over a million instruction words of PSY-Q libraries, about 89% of them unmasked). The replacements are written from what the libraries are observed to do in game binaries and from public documentation such as psx-spx.
- Library signatures are fine when they are byte patterns with the relocated operands masked, plus hashes, built from game binaries: they identify functions without containing them.

## How a replacement is written

The recompiled original, translated on the player's machine from the player's disc, is always there as the baseline. A replacement has to earn its place: it switches a device model off, or does something the original cannot (saves as files, a second player over the network, more pixels). A function that neither touches hardware nor needs to change stays recompiled, until a port is ready to ship without any recompiled code.

1. **Learn what the function does from outside.** Public documentation first (psx-spx), then the function itself, called with arguments and watched: what it answers, which callbacks it runs and in what order, what it writes to memory and registers. `tools/compare_calls.py --original` does this on the recompiled original.
2. **Write that behaviour, not the library's code.** Do not translate the machine code, by hand or with a model, and do not write from a listing of it. Reading a function to name it is fine; the note says what it is for, what it takes and what it answers. A replacement has no copy of the original's stack frame, no saved registers, no cycles charged for instructions it does not run, no copy of its tables and no addresses of its variables. Its state lives in the runtime.
3. **Check it against the original.** `tools/compare_calls.py` makes the same calls to both and compares everything visible from outside. Then run the game's pinned cases with the device model off. Timing changes, so frames that depend on random numbers change too: look at them, and say so when recording new references.

`tests/test_clean_room.py` fails on the marks a translation leaves in `runtime/lib*.c`. It is there because four files written that way got in on 16 and 17 December 2026; they were taken out on 21 December ([docs/handoff.md](docs/handoff.md)). It does not replace reading the change.

## Clean room: no copyleft or non-commercial code

The project is Apache-2.0 with an attribution addendum. Do not copy, translate or closely paraphrase code from PS1Recomp (GPL-3.0), PSXRecomp (PolyForm Noncommercial), sotn-decomp (AGPL-3.0), or from PlayStation emulators (DuckStation, Mednafen and Beetle PSX, PCSX-Redux and their relatives). Reading their documentation for ideas is fine; say so in `docs/` when an idea came from one. Permissively licensed code (BSD, MIT, zlib, public domain), such as SDL or libchdr, can be vendored with its licence kept intact.

**RecompOne** is MIT and may be read, and ported file by file after a review recorded in [docs/prior-art.md](docs/prior-art.md#recompone-file-by-file), with its notice kept. Never take its `psyq.json` (above), the reverb in `RecompOne.Runtime/Hardware/Spu.cs` (marked in its source as copied from DuckStation), the poly-line handling in `RecompOne.Runtime/Gpu/Gpu.cs` (worked out from DuckStation's, by its own comment and commit `0916f49`), or its UI assets (controller art from PCSX2 under GPL-3.0). PsyCross and PsyZ are MIT too: check where any header or table came from before taking it.

## Evidence

Every claim in `docs/` should point at something checkable: a psx-spx section, an address in a named binary, a hash, a test. Mark guesses as guesses. When something turns out wrong, correct the doc rather than adding a contradicting note.

## Code

- Runtime, device models and generated code: C11. The recompiler and the analysis tools: Python 3.10+, standard library preferred; name any extra dependency at the top of the script.
- Layout: `recomp/mips/` (decoder, analysis, emitter), `recomp/psxrecomp.py` (the recompiler's command line), `runtime/` (C11), `tools/` (disc and survey tools), `tools/port/` (what a port is written and compared with), `tests/` (`python -B -m unittest discover tests`; `test_emit.py` and `test_runtime.py` need a C11 compiler, which `tests/cc.py` finds).
- A change to the emitter or the runtime's instruction helpers gets a case in `tests/test_emit.py`, checked against `tests/mips_ref.py`. Keep the two written separately: the reference is only worth having if it was not derived from the emitter. A change to the BIOS's interrupt handling or to a device model gets a case in `tests/test_runtime.py`.
- The runtime and the generated code must build with gcc and clang on Linux and with clang for the MSVC target on Windows. Guard compiler extensions with `__GNUC__ || __clang__` and give `_MSC_VER` a fallback: clang for the MSVC target defines `__clang__` but not `__GNUC__`.
- Tools that read game files must be read-only.
- The runtime must stay deterministic for a given input stream: no wall-clock time, host thread order or uninitialised memory may reach game-visible state.

## Credits

Add yourself to the Credits section of `README.md` when you contribute. AI collaborators also go in `NOTICE`, whose credits the license addendum protects (`LICENSE-ADDENDUM.md`). Code ported from another project keeps its licence notice in `NOTICE` and in the file.
