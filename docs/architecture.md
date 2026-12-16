# Architecture

psyq-recomp makes native PC programs of PlayStation games built with PSY-Q. The aim is a port, not an emulator: the game's own code runs as native code, and **the PlayStation stops at PSY-Q's library boundary**. It is the design of [katana-recomp](https://github.com/CodaLilitari/katana-recomp) moved to the PlayStation.

```
  game code (MIPS R3000A)      ──recompiled ahead of time──▶  C, compiled natively
  PSY-Q libraries the game     ──identified, not recompiled──▶ native replacements
   calls (libgpu, libgte,                                       (renderer, files, input,
   libcd, libspu, libpad, …)                                     sound, saves, movies)
  direct hardware access       ──only where game code does it──▶ register-level handling
   by game code
```

Nothing below is built yet. This is the design the first session agreed to follow; [the roadmap](roadmap.md) orders the work.

## 1. Game code, recompiled

- The game's MIPS R3000A code is translated ahead of time into C11, one C function per game function, and compiled with the runtime. No interpreter, no JIT.
- Registers live in a context structure: the 32 general registers, `HI` and `LO`. Branch delay slots are emitted in order.
- **Load delay slots.** On the R3000A a loaded value arrives one instruction late (psx-spx, "CPU Specifications"). Compiled code normally never depends on this, but hand-written assembly can. Where the instruction after a load reads the loaded register, the recompiler emits the old value for that instruction and lists the site, so each one gets looked at.
- **Memory.** Main RAM (2 MB, with its mirrors in the first 8 MB and in the KUSEG, KSEG0 and KSEG1 segments) and the 1 KB scratchpad at `0x1F800000` are host arrays reached by a fast path. Any other address is a hard error with the address logged, unless a replacement owns it or the game's own code is listed as touching that hardware.
- **The GTE.** On the PlayStation the geometry engine is coprocessor 2, part of the CPU's instruction set, and games use it inline: *Mortal Kombat: Special Forces* has 1,264 GTE instructions in 58 of its own functions. The recompiler turns each GTE instruction into a call to a native implementation written from psx-spx's GTE chapter. It is not a device model: it is the CPU's own arithmetic, like the SH-4 FPU in katana-recomp. Because vertices go through it, it is also a feature hook: precise vertices for the renderer (as PGXP does in emulators), and widescreen through the projection.
- **Coprocessor 0.** Exceptions and interrupts belong to the libraries (libetc, libapi and the BIOS calls they wrap), which are replaced, so the recompiled game code never sees an interrupt. Game code that reads or writes COP0 itself is listed per game.
- **Indirect jumps and calls** (`jr`, `jalr`, switch tables, callbacks) go through a dispatch table of known function entries. An unknown target is a hard error with the address logged, never a silent fallback.
- **Overlays.** Code a game loads at run time is recompiled ahead of time too, from a per-game table of overlay files, load addresses and hashes. *Special Forces* keeps 22 overlay files in its main archive; those with code load at one of two fixed addresses. The runtime records which overlay was last loaded at each address (by the hash of the bytes the game read there), and dispatch picks that overlay's recompiled functions.

## 2. PSY-Q libraries, replaced

Calls from game code to a library function land in a native replacement; the library's own code is not emitted.

| Library family | Native replacement | Feature hooks it enables |
| --- | --- | --- |
| libgpu (ordering tables, primitives, drawing and display environments, VRAM transfers) | a renderer on a modern GPU API that walks the game's ordering tables in guest memory | resolution, widescreen, texture dump and replacement, filtering |
| libgte functions (`RotTransPers` and friends) | native, sharing the GTE implementation | vertex precision |
| libcd (`CdInit`, `CdControl`, `CdRead`, `CdSearchFile` and their callbacks) | reads from the user's disc image | load times, instant reads |
| libpress and CD streaming (MDEC, STR movies) | native MDEC decoding with the XA soundtrack | movies at higher quality |
| libspu, libsnd (voices, transfers to sound RAM, reverb, SEQ and VAB) | a native mixer with ADPCM decoding | resampling, reverb quality |
| libpad and the BIOS pad routines | host input through SDL | keyboard and mouse, rebinding, analog sticks |
| libcard, libmcrd and BIOS file I/O on `bu00:` and `bu10:` | memory cards as files | saves on disk |
| libetc, libapi (VSync, callbacks, events, root counters) | host frame timing | fixed-step frames for determinism |
| BIOS call stubs of libc and libapi (`printf`, `memcpy`, `malloc`, events…) | native functions | |

How it works:

- **Arguments.** A replacement receives its arguments as the game passed them: `a0` to `a3` and the stack, result in `v0` (the MIPS calling convention PSY-Q uses). Pointers are guest addresses, translated through the same memory map as recompiled code. That is the main difference from PsyCross, which works on native pointers because its games are rebuilt from source.
- **Identification.** First by survey: `tools/psxscan.py` finds the BIOS call stubs, the functions that touch I/O registers (directly or through the variables the libraries keep register addresses in) and the library functions game code calls. Names come from behaviour and documentation. Later, signature sets (byte patterns with relocated operands masked, plus hashes) built from several games name the functions automatically. The libraries' RCS `$Id` strings give their versions: in *Special Forces*, libgpu's `sys.c` is revision 1.140 of 12 January 1998.
- **Order.** The families that game code depends on to start come first: libetc and libapi, then libcd (to load anything), then libgpu with the GTE (to see anything), then input, sound, saves and movies.

## 3. Hardware, only where game code does it

Register-level handling is written only for hardware a game's own code touches outside the libraries, and each case names the game function. *Special Forces* has none: no function below its libraries' start address touches an I/O register, by psxscan's count (the scratchpad is memory, not hardware).

## Reference behaviour: an open question

A replacement needs something to be checked against. katana-recomp's answer was a baseline: the libraries recompiled over models of the console's devices. For psyq-recomp Red recommends **not** building that baseline, and taking reference behaviour from a stock emulator run outside the project instead: frame hashes, RAM at chosen VSyncs, and a log of the library calls the game makes. No device model then ever enters the repository. Andrei decides; until he does, no device model is written.

## Determinism, save states and features

The runtime stays deterministic for a given input stream: frames advance on the replaced VSync, and nothing host-specific reaches game-visible state. A safe point after each VSync is where save states, rewinds and netplay would hook in, as in katana-recomp.

## What the runtime does without

No BIOS image, no interpreter, no JIT, and no model of the GPU, SPU, CD controller, MDEC, DMA, timers or interrupt controller.

## Repositories

- **psyq-recomp** (this repository): the recompiler, the runtime, the library replacements, the signature sets and the tools. Generic only.
- **One repository per game**, using this one as a submodule: addresses, overlay tables, symbol names, config, patches, feature glue. The first is OpenMKSF.
- **Later, per game:** a separate repository for a matching decompilation, so that game-derived source never lives in the port.
