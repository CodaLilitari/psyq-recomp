# Roadmap

Each phase is checked against a game before the next starts. The first game is *Mortal Kombat: Special Forces* (OpenMKSF).

## Phase 0: disc tools (done, 15 December 2026)

- `tools/psxdisc.py`: CUE/BIN and bare images, ISO 9660 with XA attributes, Form 2 sector counts, extraction (Form 2 files as raw sectors), redump-style hashes, `SYSTEM.CNF`, PS-X EXE headers.
- Tests on a synthetic image (`tests/test_psxdisc.py`).

## Phase 1: analysis (started)

- `tools/psxscan.py` (15 December): control-flow discovery from the entry point, `jal` targets, prologues and code pointers in data; simple switch tables; BIOS call stubs; I/O access, direct and through variables; GTE use; calls that leave the binary; the library boundary given the libraries' start address.
- Next: move the decoder and discovery into `recomp/mips/` (decoder, analysis) as katana-recomp has `recomp/sh4/`; resolve more switch tables and callbacks; overlay entry points from the main program's calls; a full instruction decoder with tests for every opcode.
- Then: library identification, by behaviour first (registers touched, BIOS calls made, strings printed), then signature sets once two or three PSY-Q games have been surveyed.

## Phase 2: the recompiler

- Emit C11 per function: integer instructions, branch and load delay slots, `HI`/`LO`, traps, GTE calls.
- Dispatch table for indirect calls and jumps; overlays from a per-game table.
- Tests from synthetic instruction sequences, as katana-recomp's integer suite does.

## Phase 3: runtime core and the baseline

- Guest memory (RAM, mirrors, scratchpad), the GTE, a minimal COP0 for the baseline's interrupts, BIOS calls answered natively, a headless runner and deterministic frame stepping.
- Device models from psx-spx, as deep as the first game needs: interrupt controller, timers, DMA, CD controller (reads from the image), GPU (commands into a CPU renderer for checks and a GPU renderer for play), controller port, SPU, MDEC. RecompOne's runtime is the design reference ([prior-art.md](prior-art.md#recompone-file-by-file)).
- The play front end from katana-recomp: window, controls and bindings, frame pacing.
- Goal: the first game boots on the baseline, from its first movie to a level, headless and in a window, with the same results on Windows and Linux.

## Phase 4: library replacements (the product)

In this order, each checked against the baseline and its model switched off once it passes:

1. libetc and libapi: VSync, callbacks, events, root counters.
2. libcd: file lookups and reads from the disc image, read callbacks.
3. libgpu and the GTE functions: ordering tables, primitives, environments, VRAM transfers, on the GPU renderer.
4. libpad: input.
5. libspu and libsnd: the mixer.
6. libcard, libmcrd and BIOS memory-card files: saves.
7. libpress and CD streaming: movies.

## Phase 5: features

At the boundary, as katana-recomp has them: texture dumps and packs, keyboard and mouse, rebinding, resolution and widescreen, precise vertices, save states. Which ones, and in what order, is up to each game's project.
