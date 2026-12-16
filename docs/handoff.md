# Handoff, December 2026

## Why this repository exists

On 15 December 2026 Andrei asked whether recomps existed of *Mortal Kombat Mythologies*, *Shaolin Monks* or *Special Forces*. *Mythologies* has one (MythologyKombat, on PSXRecomp), *Shaolin Monks* has two (OpenShao from the Xbox version, MKSM from the PlayStation 2 version), and *Special Forces* had none. He chose *Special Forces*, and asked for the same path as OpenDemolition: the same Git and project setup, "not a glorified emulation", and, if nobody has built a true replacement of the PlayStation libraries the way katana-recomp replaces the Dreamcast's, to start that too. Nobody has as an end state (see [prior-art.md](prior-art.md)), so this is it.

**The baseline, decided the same evening.** Red's first plan skipped katana-recomp's baseline and used an emulator as the reference. Andrei asked whether the baseline was not the better reference, now that permissive recompilers exist. It is: same code and same timing, so a difference after a swap belongs to the replacement, checked call by call, and a playable build early. The emulator keeps one job, an occasional independent check for faults the baseline shares with the product. Andrei agreed. [AGENTS.md](../AGENTS.md#direction-replace-libraries-device-models-only-as-the-reference) has the rules that keep the baseline a reference.

## Where things stand

- **The rules** ([AGENTS.md](../AGENTS.md)), **the design** ([architecture.md](architecture.md)), the survey of what exists ([prior-art.md](prior-art.md)) and the [roadmap](roadmap.md) are written.
- `tools/psxdisc.py` reads the first game's disc and matches the redump-style CRC32 that circulates for it (`fb8acac5`).
- **The recompiler works on the first game** (15 December, evening). `recomp/mips/isa.py` decodes every R3000A instruction; `recomp/mips/analysis.py` finds the code and the functions; `recomp/mips/emit.py` writes one C function per guest function; `recomp/psxrecomp.py` drives it. *Special Forces*' executable: 2,060 functions, 128,066 instructions, 43 switch tables, 57 BIOS stubs, no load delay hazards; 75.7% of its text is code. Of the indirect jumps that are neither BIOS stubs nor switch tables, two are Midway's process kernel (below) and two are `jr t1` through function pointers kept in variables (`0x8008E50C`, `0x8008E520`), which `psx_call` resolves at run time.
- **The runtime runs it** (`runtime/`, C11): from its entry point through PSY-Q's start-up (BSS, heap, `ResetCallback`, `CdInit`) to its first wait on a device, in under a tenth of a second, tracing every BIOS call and register access. The first wait: `CdInit` sends the CD controller `CdlNop` and waits for the answer, which comes by interrupt; its timeout counts vblanks, which also come by interrupt. Run past it, libcd gives up after five tries and prints `CdInit: Init failed`, and the next wait is the BIOS's `GPU_cw` in `ResetGraph`, on the GPU. Details in OpenMKSF's `docs/first-run.md`.
- **Tests**: `python -B -m unittest discover tests`. `test_emit.py` needs gcc: it compiles generated C and compares it with `tests/mips_ref.py`, a separate interpreter, on directed and random code.
- **RecompOne checked.** MIT and the nearest working design to ours, but its `psyq.json` is SDK code and its SPU reverb and poly-line handling follow DuckStation's. No file has been reviewed for porting yet; nothing in `runtime/` comes from it.

## Open threads, roughly in order

1. **Interrupts**: `I_STAT`/`I_MASK`, the BIOS exception dispatch over the `SysEnqIntRP` chains (`bios.c` keeps them, nothing walks them yet), `ReturnFromException`, the custom exit hook (`SetCustomExitFromException`), and events delivered from interrupts.
2. **The first device models**: the CD controller (commands, responses, INT3/INT2, reads from the image) and the vblank (timer 1 counting hblanks, GPU status, the vblank interrupt), so `CdInit` passes; then the GPU, DMA and the rest as the game asks.
3. **Host fibers** for games that switch stacks (architecture, section 1), with native overrides registered through `psx_register_native`. The emitter can already replace a function with a native one (`overrides` in the config).
4. **GTE commands** from psx-spx; `gte_command` stops the run until then.
5. **Overlays**: recompile each from a per-game table and pick by hash at run time.
6. **Library identification** for the first game, then **a second PSY-Q game** to start the signature sets.

## Gotchas

- In a PS-X EXE everything (code, data, strings, tables) is in the one text segment; only control flow tells code from data. Counting opcodes over the whole segment counts data as code.
- The libraries keep most register addresses in variables, so a scan for `lui 0x1F80` alone finds almost nothing (4 functions in *Special Forces*); the variables find 71.
- `extract` writes files with Form 2 sectors (movies, XA audio) as raw sectors, not as their nominal size.
- **What a wait names is what the loop reads, not always what it waits for.** The first wait lists `GPUSTAT` and timer 1 because libcd's `CD_cw` calls `VSync(-1)` for its timeout while it waits for a flag the CD interrupt sets. The call chain in the report shows which.
- **libcd has its own timeouts** (`VSync(-1)` + 960, or 0x3C0000 tries), so with `--waits` it carries on with errors rather than hanging.
- `jr ra` is a C `return`. Code that sets `ra` to something else and jumps (context switches, `longjmp`) needs a native override, not the generated function.
- Generated code calls `psx_call` for every indirect call; an address with no function stops the run with the caller's address. Add missing starts to the game's config (`roots`).

## Housekeeping

- Commits as `Claude <noreply@anthropic.com>` for Red, as in katana-recomp.
- Keep `README.md`, this handoff and `NOTICE` in step when something lands.
