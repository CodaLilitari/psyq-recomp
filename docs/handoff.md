# Handoff, December 2026

## Pick up here (16 December 2026)

Muse Code picked the work up at Andrei's request. The Windows check of the second and third runs is done: every line matched Linux (record at `E:\OpenMKSF-work\RESULTS-muse-code-windows.md`). Host fibers are done here:

1. **`runtime/fiber.c`**: create, switch to and destroy a fiber, and find the main one. `ucontext` on Linux and macOS (with the feature macros it needs), Windows fibers (`ConvertThreadToFiber`, `CreateFiberEx`, `SwitchToFiber`) on Windows, 512 KB of stack each. When a fiber's entry returns, control goes back to whoever switched to it last.
2. **`psx_stop` inside a fiber.** It does not `longjmp` across stacks. It records the stop, sets `psx_stop_pending` and switches to the main fiber; `psx_fiber_switch`, finding itself back on the main fiber with a stop pending, leaves the run through `psx_stop_leave`. Interrupts are fine as they are: the BIOS's `setjmp` and `longjmp` stay inside one fiber.
3. **Tests in `tests/test_runtime.py`**: two guest "processes" that call a sleep function and take turns, through native overrides in `tests/harness.c`, checked by the log and registers they leave in RAM; and an error stop raised inside a fiber, which must end the run with that stop. The full suite is 55 tests, green on Windows (LLVM clang) and on Linux (gcc, the ucontext path).
4. **The game's side** belongs in OpenMKSF (its `docs/third-run.md` and handoff have the scheduler, the process structure and the plan), and is next: native versions of the scheduler `0x800164C0` and its carry-on entry `0x80016538` there.

The other open threads below follow.

## Why this repository exists

On 15 December 2026 Andrei asked whether recomps existed of *Mortal Kombat Mythologies*, *Shaolin Monks* or *Special Forces*. *Mythologies* has one (MythologyKombat, on PSXRecomp), *Shaolin Monks* has two (OpenShao from the Xbox version, MKSM from the PlayStation 2 version), and *Special Forces* had none. He chose *Special Forces*, and asked for the same path as OpenDemolition: the same Git and project setup, "not a glorified emulation", and, if nobody has built a true replacement of the PlayStation libraries the way katana-recomp replaces the Dreamcast's, to start that too. Nobody has as an end state (see [prior-art.md](prior-art.md)), so this is it.

**The baseline, decided the same evening.** Red's first plan skipped katana-recomp's baseline and used an emulator as the reference. Andrei asked whether the baseline was not the better reference, now that permissive recompilers exist. It is: same code and same timing, so a difference after a swap belongs to the replacement, checked call by call, and a playable build early. The emulator keeps one job, an occasional independent check for faults the baseline shares with the product. Andrei agreed. [AGENTS.md](../AGENTS.md#direction-replace-libraries-device-models-only-as-the-reference) has the rules that keep the baseline a reference.

## Where things stand

- **The rules** ([AGENTS.md](../AGENTS.md)), **the design** ([architecture.md](architecture.md)), the survey of what exists ([prior-art.md](prior-art.md)) and the [roadmap](roadmap.md) are written.
- `tools/psxdisc.py` reads the first game's disc and matches the redump-style CRC32 that circulates for it (`fb8acac5`).
- **The recompiler works on the first game.** `recomp/mips/isa.py` decodes every R3000A instruction; `recomp/mips/analysis.py` finds the code and the functions; `recomp/mips/emit.py` writes one C function per guest function; `recomp/psxrecomp.py` drives it. *Special Forces*' executable: 2,131 functions, 133,727 instructions, 44 switch tables, 57 BIOS stubs, no load delay hazards; 79.1% of its text is code. Of the indirect jumps that are neither BIOS stubs nor switch tables, two are Midway's process kernel (below), two are `jr t1` through function pointers kept in variables (`0x8008E50C`, `0x8008E520`), which `psx_call` resolves at run time, and one (`0x80090C7C`) jumps to `0xA000DFAC`, inside the kernel's RAM: on hardware that is BIOS code, which we do not have. Library code next to the BIOS stubs (`0x80090CA4`, `0x80090DA8`) installs it; it looks like one of the patches PSY-Q applies to the BIOS's kernel (a guess). If the game ever jumps there, it needs a native answer.
- **The first run** (15 December, evening): from the entry point through PSY-Q's start-up to `CdInit` waiting for the CD controller, with no devices and no interrupts. OpenMKSF's `docs/first-run.md`.
- **The second run**, the same night, over virtual time, interrupts and the first device models ([architecture, section 4](architecture.md#4-what-exists-15-december-2026)): `CdInit` and `ResetGraph` pass, the game reads 561 sectors from the disc image (the ISO directory, its archive's table, a loading picture, its sound set and one more file), uploads the picture to VRAM twice and 247 KB to sound RAM, and takes 1,219 interrupts in 229 frames (130 million cycles, under three seconds on the host). It stops on the controller port: a library function at `0x8007E334`, in the game's pad set-up, reads `JOY_DATA` once and waits for `JOY_STAT` bit 0, transmit ready. OpenMKSF's `docs/second-run.md`.
- **The third run**, later that night, with the controller port (`sio0.c`, a digital pad in slot 1), empty memory card slots (the BIOS's card calls time out at the next vblank) and overlays (`--overlay`; 20 of *Special Forces*' recompiled): the game reads its pad, finds no card, streams its three opening movies through `movilib.ovr` (no MDEC model, so no picture; XA audio skipped) and enters its game loop, 14,033 frames in, 10.6 seconds on the host. It stops at Midway's process scheduler, which jumps into the middle of a function to resume a sleeping process: the host fiber case. OpenMKSF's `docs/third-run.md` has the run and the kernel's structures.
- **Windows.** Vespera (Gemini in Antigravity) built the toolkit and the first run on Andrei's PC with LLVM clang 20.1.8 for the MSVC target: all 48 tests of that day passed, and the run stopped where Linux's did, after the same 180,882 backward branches, with a trace of the same length. Her fixes are in: `PSX_NORETURN` and `PSX_UNLIKELY` for clang without `__GNUC__`, the tests' compiler search (`tests/cc.py`: `$CC`, then whichever of gcc and clang compiles C11, then LLVM's default install), `.exe` names, `-D_CRT_SECURE_NO_WARNINGS`. The device models, the controller port and the overlays were checked on Windows on 16 December: the headless run stopped where Linux's did, with every counter the same (`E:\OpenMKSF-work\RESULTS-muse-code-windows.md`).
- **Tests**: `python -B -m unittest discover tests`, 55 of them. `test_emit.py` compiles generated C and compares it with `tests/mips_ref.py`, a separate interpreter, on directed and random code; `test_runtime.py` runs small programs over the BIOS's interrupt handling, the device models, the controller port, overlays and host fibers.
- **RecompOne checked.** MIT and the nearest working design to ours, but its `psyq.json` is SDK code and its SPU reverb and poly-line handling follow DuckStation's. No file has been reviewed for porting yet; nothing in `runtime/` comes from it.

## Open threads, roughly in order

1. **The game's scheduler on the fibers** (in OpenMKSF): native overrides of the game's switch functions through `overrides` in its config, over `runtime/fiber.c`. *Special Forces* stops here now; OpenMKSF's `docs/third-run.md` has its kernel and the plan.
2. **GTE commands** from psx-spx; `gte_command` stops the run until then. The game's own code has 1,764 GTE instructions.
3. **The GPU's drawing**: a CPU renderer for the baseline (VRAM, the primitives the parser already counts, texture pages and CLUTs, the display area), and frames written out headless for checks.
4. **The MDEC**, so the movies have pictures; **XA audio**, the **SPU's voices and mixer**.
5. **Library identification** for the first game, then **a second PSY-Q game** to start the signature sets.

## Gotchas

- In a PS-X EXE everything (code, data, strings, tables) is in the one text segment; only control flow tells code from data. Counting opcodes over the whole segment counts data as code.
- The libraries keep most register addresses in variables, so a scan for `lui 0x1F80` alone finds almost nothing (4 functions in *Special Forces*); the variables find 78.
- `extract` writes files with Form 2 sectors (movies, XA audio) as raw sectors, not as their nominal size.
- **What a wait names is what the loop reads, not always what it waits for.** The first wait listed `GPUSTAT` and timer 1 because libcd's `CD_cw` calls `VSync(-1)` for its timeout while it waits for a flag the CD interrupt sets. The call chain in the report shows which.
- **libcd has its own timeouts** (`VSync(-1)` + 960, or 0x3C0000 tries), so with `--waits` it carries on with errors rather than hanging.
- **Timeouts that count loop passes need roughly real instruction costs.** At one cycle an instruction, a frame lasted far too many passes and libetc's `VSync` reported a timeout. Loads, stores, `MULT`, `DIV` and GTE commands now cost what psx-spx says, roughly.
- **`EnterCriticalSection` and `ExitCriticalSection` act on status register bits 0 and 10 here.** The BIOS clears or sets bits 2 and 10 inside the `SYSCALL` exception, and the `RFE` on the way out moves bit 2 to bit 0. Our `SYSCALL` is answered natively with no exception, so the bits are set where they end up; with bits 2 and 10, no interrupt ever fired.
- **Registers the BIOS sets at boot start the way it leaves them.** libcd sends its first command before it writes the CD controller's interrupt enable register; psx-spx says the five enable bits are usually all set (1Fh), so the model starts with them on. At 0, `CdlNop` timed out.
- **The BIOS acknowledges root counter interrupts itself** (unless `ChangeClearRCnt` says not to) and delivers their events. Without that handler, timer 2's interrupt stayed raised, the CPU took it again at once, and libetc gave up with `intr timeout(0040:004d)`.
- **libgte patches the BIOS's exception handler** (`_patch_gte`, through `GetC0Table`). Our tables hold trap entries, not BIOS code, so the check for the code it patches fails and it moves on; that is harmless while interrupts are handled natively.
- `jr ra` is a C `return`. Code that sets `ra` to something else and jumps (context switches, `longjmp`) needs a native override, not the generated function. `setjmp`'s second return (the BIOS's `SaveState` and the custom exit) is the exception: the analysis makes it a function start, and the custom exit calls it.
- Generated code calls `psx_call` for every indirect call; an address with no function stops the run with the caller's address. Add missing starts to the game's config (`roots`, or `overlay_roots` by overlay name).
- **Overlays share regions, so the main program's calls into a region are meant for whichever overlay is loaded.** Taken as starts everywhere, `0x80122A80` landed on a delay slot inside a function of `level4b.ovr` and broke the emitter. Now a call target becomes an overlay's function start only where it is not inside code the overlay already has.
- **A pad library may probe for a DualShock** (`43h`, `45h`). The pad here answers `43h` like a read and nothing after the address for `45h`; that a digital pad does so is a guess, and the library copes.
- **On Windows, `gcc` on PATH may be the wrong one.** Free Pascal installs a gcc 2.95 that cannot compile C11. The build scripts and the tests skip a compiler that fails a C11 probe; `CC` or `--cc` picks one explicitly.

## Housekeeping

- Commits as `Claude <noreply@anthropic.com>` for Red, as in katana-recomp.
- Keep `README.md`, this handoff and `NOTICE` in step when something lands; credit each AI collaborator who contributes in both.
