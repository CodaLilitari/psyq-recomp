# Roadmap

Each phase is checked against a game before the next starts. The first game is *Mortal Kombat: Special Forces* (OpenMKSF).

## Phase 0: disc tools (done, 15 December 2026)

- `tools/psxdisc.py`: CUE/BIN and bare images, ISO 9660 with XA attributes, Form 2 sector counts, extraction (Form 2 files as raw sectors), redump-style hashes, `SYSTEM.CNF`, PS-X EXE headers.
- Tests on a synthetic image (`tests/test_psxdisc.py`).

## Phase 1: analysis (started)

- `tools/psxscan.py` (15 December): control-flow discovery from the entry point, `jal` targets, prologues and code pointers in data; simple switch tables; BIOS call stubs; I/O access, direct and through variables; GTE use; calls that leave the binary; the library boundary given the libraries' start address.
- Next: move the decoder and discovery into `recomp/mips/` (decoder, analysis) as katana-recomp has `recomp/sh4/`; resolve more switch tables and callbacks; overlay entry points from the main program's calls; a full instruction decoder with tests for every opcode.
- Then: library identification. Start with behaviour (which registers a function touches, which BIOS calls it makes, which strings it prints), then signature sets once two or three PSY-Q games have been surveyed.

## Phase 2: the recompiler

- Emit C11 per function: integer instructions, branch and load delay slots, `HI`/`LO`, traps, GTE calls.
- Dispatch table for indirect calls and jumps; overlays from a per-game table.
- Tests from synthetic instruction sequences, as katana-recomp's integer suite does.

## Phase 3: runtime core

- Guest memory (RAM, mirrors, scratchpad), the GTE, the boundary dispatcher (every library entry a logged stub at first), a headless runner and deterministic frame stepping.
- Goal: the first game reaches its first library call and every call after it is logged, with no device model.

## Phase 4: library replacements

In this order, each checked against the reference behaviour (see the open question in [architecture.md](architecture.md#reference-behaviour-an-open-question)):

1. libetc and libapi: VSync, callbacks, events, root counters, BIOS stubs.
2. libcd: file lookups and reads from the disc image, read callbacks.
3. libgpu and the GTE: ordering tables, primitives, environments, VRAM transfers, on a GPU renderer; the first frame.
4. libpad: input.
5. libspu and libsnd: the mixer.
6. libcard, libmcrd and BIOS memory-card files: saves.
7. libpress and CD streaming: movies.

## Phase 5: features

At the boundary: resolution scaling, widescreen, texture dumps and packs, keyboard and mouse, rebinding, precise vertices, save states. Which ones, and in what order, is up to each game's project.
