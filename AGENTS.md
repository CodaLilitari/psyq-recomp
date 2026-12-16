# Working on psyq-recomp

These rules apply to human contributors and AI agents alike. The design is in [docs/architecture.md](docs/architecture.md); where the work stands is in [docs/handoff.md](docs/handoff.md).

## Direction: replace libraries, do not model the machine

Andrei set this for the PlayStation work on 15 December 2026, as for [katana-recomp](https://github.com/CodaLilitari/katana-recomp): a port, "not a glorified emulation".

- The game's own MIPS code is recompiled ahead of time. Calls into PSY-Q libraries land in native replacements; the libraries are identified, not recompiled into the product.
- Do not write a model of the GPU, SPU, CD controller, MDEC, DMA, timers or interrupt controller. Register-level handling is added only where a game's own code touches that hardware directly, and the commit message says which game function does it.
- **Open question for Andrei:** katana-recomp brought games up on recompiled libraries over device models and uses that build as the reference for native code. Red's recommendation here is to skip that baseline and take reference behaviour from a stock emulator run outside the project (frames, RAM at safe points, call logs), because the first PSY-Q game surveyed never touches I/O registers outside its libraries. Until Andrei decides, write no device model.
- A replacement is finished when the game behaves the same with it as on the reference, at the points the tests compare.

## Generic only

This repository holds what every PSY-Q game can use: the recompiler, the runtime, the native library replacements, the signature sets and the tools. Anything that belongs to one game (its addresses, overlay table, symbol names, config, patches, feature glue) lives in that game's repository, which uses this one as a submodule. The first is OpenMKSF.

## Never commit game files or SDK code

- No retail game data: no disc images, no files from a disc or anything converted from them (a texture saved as a PNG is still the texture), no BIOS images. Screenshots of a build running are documentation and are fine; a game's own repository is the place for them.
- **No code derived from a game:** recompiler output is generated locally under `generated/` and never committed. Decompiled game code belongs in a separate decompilation repository, never here.
- **No code from Sony's or SN Systems' development kits**, leaked or otherwise: no headers, no library objects, no sample code, and no decompiled library code. That rules out PsyZ's `decomp/` directory and the psxsdk sources in sotn-decomp, which are decompiled PSY-Q. The replacements are written from what the libraries are observed to do in game binaries and from public documentation such as psx-spx.
- Library signatures (byte patterns with relocated operands masked, plus hashes) are fine: they identify functions without containing them.

## Clean room: no copyleft or non-commercial code

The project is Apache-2.0 with an attribution addendum. Do not copy, translate or closely paraphrase code from PS1Recomp (GPL-3.0), PSXRecomp (PolyForm Noncommercial), sotn-decomp (AGPL-3.0), or from PlayStation emulators (DuckStation, Mednafen and Beetle PSX, PCSX-Redux and their relatives). Reading their documentation for ideas is fine; say so in `docs/` when an idea came from one. Permissively licensed code (BSD, MIT, zlib, public domain), such as SDL or libchdr, can be vendored with its licence kept intact. PsyCross and PsyZ are MIT, but check where any header or table came from before taking it, and never take anything derived from Sony's SDK.

## Evidence

Every claim in `docs/` should point at something checkable: a psx-spx section, an address in a named binary, a hash, a test. Mark guesses as guesses. When something turns out wrong, correct the doc rather than adding a contradicting note.

## Code

- Runtime and generated code: C11. The recompiler and the analysis tools: Python 3.10+, standard library preferred; name any extra dependency at the top of the script.
- Tools that read game files must be read-only.
- The runtime must stay deterministic for a given input stream: no wall-clock time, host thread order or uninitialised memory may reach game-visible state.

## Credits

Add yourself to the Credits section of `README.md` when you contribute. AI collaborators also go in `NOTICE`, whose credits the license addendum protects (`LICENSE-ADDENDUM.md`).
