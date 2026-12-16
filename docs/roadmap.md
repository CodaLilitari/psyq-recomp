# Roadmap

Each phase is checked against a game before the next starts. The first game is *Mortal Kombat: Special Forces* (OpenMKSF).

## Phase 0: disc tools (done, 15 December 2026)

- `tools/psxdisc.py`: CUE/BIN and bare images, ISO 9660 with XA attributes, Form 2 sector counts, extraction (Form 2 files as raw sectors), redump-style hashes, `SYSTEM.CNF`, PS-X EXE headers.
- Tests on a synthetic image (`tests/test_psxdisc.py`).

## Phase 1: analysis (done for the first game, 15 December 2026)

- `tools/psxscan.py` (15 December): control-flow discovery from the entry point, `jal` targets, prologues and code pointers in data; BIOS call stubs; I/O access, direct and through variables; GTE use; calls that leave the binary; the library boundary given the libraries' start address.
- `recomp/mips/isa.py` and `recomp/mips/analysis.py` (15 December): the full decoder with a test per opcode; discovery as a module that `psxscan.py` uses; switch tables bounded by their `sltiu`, also with the base in a saved register; callbacks without a frame; per-function bodies, tail calls, load delay hazards.
- Next: overlay entry points from the main program's calls; library identification, by behaviour first (registers touched, BIOS calls made, strings printed), then signature sets once two or three PSY-Q games have been surveyed.

## Phase 2: the recompiler (first version, 15 December 2026)

- `recomp/mips/emit.py` and `recomp/psxrecomp.py`: C11 per function with branch and load delay slots, `HI`/`LO`, overflow traps, COP0 and GTE calls; a function table for indirect calls; a report of everything that needs a look. Tested against a separate interpreter on directed and random code (`tests/test_emit.py`).
- First game: *Special Forces*' executable, 2,060 functions and 128,066 instructions, recompiles in about 1.3 seconds to 11 MB of C, which gcc builds in under 20 seconds at `-O1` on two cores.
- Next: overlays from a per-game table (recompiled ahead of time, chosen at run time by hash); native overrides wired to `psx_register_native`; host fibers for games that switch stacks.

## Phase 3: runtime core and the baseline (started)

- Done, 15 December: guest memory (RAM, mirrors, scratchpad, the kernel area traced), every I/O register named and traced, COP0 and `SYSCALL`, the BIOS functions *Special Forces* calls up to its first device wait, the GTE register file, a headless runner that stops at the first wait on a device. *Special Forces* runs from its entry point through PSY-Q's start-up to `CdInit` waiting for the CD controller (OpenMKSF's `docs/first-run.md`).
- Next: interrupts (`I_STAT` and `I_MASK`, the BIOS's exception dispatch through the `SysEnqIntRP` chains, events), then the models in the order the game asks for them: the CD controller with the vblank interrupt (timers and GPU status), then the GPU, DMA, SPU, controller port, MDEC. The GTE commands, from psx-spx's GTE chapter. Deterministic frame stepping.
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
