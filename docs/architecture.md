# Architecture

psyq-recomp makes native PC programs of PlayStation games built with PSY-Q. The aim is a port, not an emulator: the game's own code runs as native code, and **the PlayStation stops at PSY-Q's library boundary**. It is the design of [katana-recomp](https://github.com/CodaLilitari/katana-recomp) moved to the PlayStation, baseline included.

```
  game code (MIPS R3000A)      ──recompiled ahead of time──▶  C, compiled natively
  PSY-Q libraries the game     ──identified, then replaced──▶  native replacements
   calls (libgpu, libgte,                                       (renderer, files, input,
   libcd, libspu, libpad, …)                                     sound, saves, movies)
  the baseline (reference)     ──libraries recompiled over──▶  device models, switched off
                                  models of the devices          family by family
```

This is the design agreed on 15 December 2026; [the roadmap](roadmap.md) orders the work. The recompiler, the runtime core and the first device models exist since the same day (section 4); the replacements do not yet.

## 1. Game code, recompiled

- The game's MIPS R3000A code is translated ahead of time into C11, one C function per game function, and compiled with the runtime. No interpreter, no JIT.
- Registers live in a context structure: the 32 general registers, `HI` and `LO`. Branch delay slots are emitted in order.
- **Load delay slots.** On the R3000A a loaded value arrives one instruction late (psx-spx, "CPU Specifications"). Compiled code normally never depends on this, but hand-written assembly can. Where the instruction after a load reads the loaded register, the recompiler emits the old value for that instruction and lists the site, so each one gets looked at.
- **Memory.** Main RAM (2 MB, with its mirrors in the first 8 MB and in the KUSEG, KSEG0 and KSEG1 segments) and the 1 KB scratchpad at `0x1F800000` are host arrays reached by a fast path. I/O addresses go to the baseline's device models while a family is still on the baseline; with every family replaced, an I/O access is a hard error with the address logged, unless the game's own code is listed as touching that hardware.
- **The GTE.** On the PlayStation the geometry engine is coprocessor 2, part of the CPU's instruction set, and games use it inline: *Mortal Kombat: Special Forces* has 1,764 GTE instructions in 66 of its own functions. The recompiler turns each GTE instruction into a call to a native implementation written from psx-spx's GTE chapter. It is the CPU's own arithmetic, not a device model, like the SH-4 FPU in katana-recomp. Because vertices go through it, it is also a feature hook: precise vertices for the renderer (as PGXP does in emulators), and widescreen through the projection.
- **Coprocessor 0.** On the baseline, interrupts reach the recompiled libraries through a minimal COP0 at safe points. Once libetc and libapi are replaced, the game code never sees one. Game code that reads or writes COP0 itself is listed per game.
- **Indirect jumps and calls** (`jr`, `jalr`, switch tables, callbacks) go through a dispatch table of known function entries. An unknown target is a hard error with the address logged, never a silent fallback.
- **Code that switches stacks.** Some games run their own cooperative threads: a scheduler restores a thread's registers and stack pointer and jumps to the address where it last went to sleep, which is in the middle of a function. One C function per guest function cannot follow that jump. Each such thread gets a host fiber (its own host stack) instead, and the game's switch functions are answered by native code that switches fibers; the guest code that saves and restores registers in guest memory still runs. *Special Forces* has one: Midway's process kernel at `0x800164C0` (OpenMKSF's `config/slus_00824.json`).
- **Overlays.** Code a game loads at run time is recompiled ahead of time too, from a per-game table of overlay files, load addresses and hashes (`recomp/psxrecomp.py --overlay NAME=FILE@BASE`). *Special Forces* keeps 22 overlay files in its main archive; the 20 with code load at one of two fixed addresses. Each overlay's functions get its name in theirs and a `psx_overlay` table. A call into an overlay region goes to the overlay whose code is in RAM at that moment: the first word of the function called and 32 code words sampled across the overlay must match. Calls from the main program into a region are function starts of an overlay only where they fit it (not inside code it already has).

## 2. PSY-Q libraries, replaced

Calls from game code to a library function land in a native replacement once that family is replaced; until then they run recompiled, on the baseline.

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
| BIOS call stubs of libc and libapi (`printf`, `memcpy`, `malloc`, events…) | native functions, on the baseline too | |

How it works:

- **Arguments.** A replacement receives its arguments as the game passed them: `a0` to `a3` and the stack, result in `v0` (the MIPS calling convention PSY-Q uses). Pointers are guest addresses, translated through the same memory map as recompiled code. That is the main difference from PsyCross, which works on native pointers because its games are rebuilt from source.
- **Identification.** First by survey: `tools/psxscan.py` finds the BIOS call stubs, the functions that touch I/O registers (directly or through the variables the libraries keep register addresses in) and the library functions game code calls. Names come from behaviour and documentation. Later, signature sets built from several games name the functions automatically: masked byte patterns plus hashes, never library code itself. The libraries' RCS `$Id` strings give their versions: in *Special Forces*, libgpu's `sys.c` is revision 1.140 of 12 January 1998.
- **Checking.** With a replacement switched on, the same scripted run is compared with the baseline: frames, RAM at safe points, and the replacement's answers against the recompiled library's, call by call, where the library can run beside it.
- **Order.** The families that game code depends on to start come first: libetc and libapi, then libcd, then libgpu with the GTE, then input, sound, saves and movies.

## 3. The baseline

- **What it is.** The game and its libraries recompiled together, over models of the GPU (GP0 and GP1 commands, VRAM, drawing through a renderer), the SPU (voices, ADPCM, envelopes, reverb), the CD controller (commands, responses, interrupts, reads from the image, XA and CD audio), the MDEC, DMA, the timers, the interrupt controller, and the controller and memory-card port. BIOS calls are answered natively; there is no BIOS image.
- **Why.** It is the strongest reference a replacement can have: identical code and timing, so a difference after a swap is the replacement's. And it gives a playable build early, on which texture packs, controls and save states can land while the replacements are written. OpenDemolition got both from katana-recomp's baseline.
- **Its limits.** It shares the recompiler and the GTE with the product, so faults there show up on both sides and every comparison still matches: OpenDemolition's logo movies decoded as green blocks in every build until the SH-4's `FMOV` word order was fixed. That is what the occasional emulator run is for. And it can grow into the product by accident, which is why [AGENTS.md](../AGENTS.md#direction-replace-libraries-device-models-only-as-the-reference) caps how deep the models go.
- **Starting points.** psx-spx for every device. RecompOne's runtime (MIT) as a design reference, and a source file by file once [reviewed](prior-art.md#recompone-file-by-file); never its `psyq.json`, its SPU reverb or its poly-line handling.
- **Game code that touches hardware itself** gets register-level handling in the product, named per function. *Special Forces* has none: no function below its libraries' start address touches an I/O register, by psxscan's count.

## 4. What exists (15 December 2026)

- **`recomp/mips/isa.py`**: the R3000A decoder, every opcode (COP0, GTE moves, commands, `LWC2`/`SWC2`), with what each instruction reads, writes and where it can go. Words that decode to nothing are data.
- **`recomp/mips/analysis.py`**: code and function discovery. Roots: the entry point, `jal` targets, BIOS call stubs, `addiu sp, sp, -n` right after a `jr ra`, code addresses in data that land on a prologue or right after a `jr ra` and its delay slot (callbacks without a frame), addresses that code builds with `lui` and `addiu` or `ori` and that land on the same (callbacks installed at run time, followed until no new ones turn up), and the second return of a `setjmp`: the instruction after a call to the BIOS's `SaveState`, where the exception exit comes back. Switch tables are read up to the bound of their `sltiu`, including tables whose base sits in a saved register set at the top of the function. Each function is walked on its own: a branch or jump to another function's start is a tail call, and functions may share code (each gets its own copy). Load delay hazards are listed per function. `tools/psxscan.py` uses the same module.
- **`recomp/mips/emit.py`** and **`recomp/psxrecomp.py`**: one C function per guest function. A branch's condition is taken before its delay slot runs; a delay slot that is also a branch target is emitted twice; `jal` is a C call, `jr ra` a C `return`, a switch a C `switch`, and `jalr`, `jr` to other registers and calls that leave the image go through `psx_call`. A load whose next instruction reads the loaded register gives that instruction the old value. `add`, `addi` and `sub` trap on overflow. Each line carries its address and disassembly. The report lists everything that needs a look: indirect jumps without a table, paths that run into data, load delay hazards, calls that leave the image.
- **Virtual time.** Each basic block adds its estimated cost to the CPU's cycle counter as it runs: one cycle an instruction, five for a load, two for a store, nine for `MULT`, 36 for `DIV`, and each GTE command its count from psx-spx's GTE timing table. Device events (the vblank, the timers, the CD controller) are scheduled on that counter, and generated code checks whether one is due at every backward branch and on every access that leaves RAM's fast path. A run is the same every time and on every host. The costs are estimates. So far what matters is that the libraries' own timeouts, which count passes of a loop, do not expire before the hardware would have answered: at one cycle for every instruction, libetc's `VSync` timed out.
- **`runtime/`** (C11): the CPU context and RAM with an inline fast path (`psx.h`); everything else through a slow path that names each I/O register from psx-spx, routes the modelled ones to their device and traces every access (`memory.c`); dispatch, COP0, `SYSCALL`, traps and stopping (`cpu.c`); host fibers for games that switch stacks (`fiber.c`, 16 December: ucontext or Windows fibers, and a stop raised on a fiber leaves the run from the main one); the BIOS functions games call, answered natively (`bios.c`); the GTE register file and commands, with saturation and the perspective division as psx-spx gives them (`gte.c`, commands 16 December); the clock and its events (`time.c`); a headless runner (`headless.c`).
- **Interrupts, the BIOS's way.** The interrupt controller (`irq.c`) raises an interrupt when `I_STAT & I_MASK` and the status register allow it. `bios.c` then does what psx-spx says the BIOS's exception handler does: saves the CPU, runs the root counter handler (timers 0 to 2 and the vblank: acknowledge unless `ChangeClearRCnt` said not to, then deliver the counter's event), runs the handlers queued with `SysEnqIntRP` by priority on the kernel's own stack, and takes the exit set with `SetCustomExitFromException` like a `longjmp`; `ReturnFromException` resumes the interrupted code with its registers and status register. Events delivered with `EvMdINTR` call their handler, with `EvMdNOINTR` they are marked ready for `TestEvent`. The BIOS's function tables sit in kernel RAM at the addresses psx-spx gives, so `GetB0Table` and `GetC0Table` work, and their entries are traps that stop the run if anything jumps into them.
- **The first device models** (`devices.h`, written from psx-spx, as deep as *Special Forces* has needed so far):
  - **timers** (`timers.c`): counters worked out from the clock when read, with the system clock, the system clock over eight, hblanks or the dot clock as source; interrupts at the target or at FFFFh scheduled for the cycle they happen; of the synchronisation modes, only timer 2's stops;
  - **GPU** (`gpu.c`): NTSC timing (263 lines of about 2,153 cycles, the vblank interrupt at line 240), `GPUSTAT` and the GP1 commands, and a GP0 parser that knows each command's length, VRAM transfers and the draw mode `GPUSTAT` reports. It draws nothing yet: it counts what it is sent;
  - **DMA** (`dma.c`): each transfer runs to the end as soon as it starts, then sets its `DICR` flag and raises the DMA interrupt if enabled; ordering-table clears, GPU transfers (blocks and linked lists, word by word into the GP0 parser), CD-ROM transfers from the controller's data FIFO, SPU transfers into sound RAM;
  - **CD controller** (`cdrom.c`): the index registers, parameter and response FIFOs, the INT3/INT2/INT1/INT5 sequence with the drive's status as it is when each response is read, 26 commands, from `Getstat`, `Setloc`, `ReadN` and `Pause` to `GetID` and `ReadTOC` (any other gets an INT5 error), and sectors from the user's raw 2,352-byte image at single or double speed. CD audio and XA-ADPCM are not played: XA sectors the game asked to hear are counted and skipped;
  - **SPU** (`spu.c`): the registers, `SPUSTAT` following `SPUCNT` at once, and 512 KB of sound RAM filled by the FIFO or by DMA; no voices and no mixer yet;
  - **controller port** (`sio0.c`): byte transfers at the rate `JOY_BAUD` sets, the RX FIFO, `/ACK` and IRQ7, with its level-triggered acknowledge; a standard digital pad in slot 1 (`psx_pad_buttons`; `43h` answered like `42h`, a guess), nothing in slot 2, no memory card.

  Registers of devices not modelled yet (the MDEC, the serial port) either keep what was written to them or read 0.
- **Memory cards: none.** `_card_info`, `_card_load`, `read_card_sector` and `write_card_sector` return at once; at the next vblank after `StartCard` the BIOS's card handling delivers the timeout event (spec 0100h) on SwCARD or HwCARD, and `_card_status` reports 11h, as with no card.
- **Overlays** (`cpu.c`): `psx_register_overlays` takes the tables `recomp_overlays.c` lists; `psx_call` tries the main program's functions first, then the overlay whose code is in RAM. The trace notes each change of overlay in a region.
- **Input.** `headless --input FILE` holds pad buttons from given frames (`FRAME BUTTON[+BUTTON...] [FRAMES]`), through `psx_frame_hook`; a window build will feed `psx_pad_buttons` from the keyboard the same way.
- **Waits.** The runner stops at the first wait on a device: up to eight register reads (same address, same value, same place in the code) repeated two million times with no register write in between, or about 33.5 million cycles (eight checks, 59 frames) with nothing new in the trace: no new I/O access, BIOS call, interrupt or COP0 change. It names the registers, the function and, on Linux, the chain of recompiled functions on the host stack. `--waits N` runs past N waits; `--frames N` and `--budget CYCLES` stop a run.
- **Tests.** `tests/test_emit.py` compiles generated C for directed cases (each ALU operation, `DIV`/`DIVU` edge cases, unaligned loads and stores, delay slots, links, switches, load delays, traps) and for 48 random functions, and compares registers, `HI`/`LO` and RAM with `tests/mips_ref.py`, a separate interpreter written for the tests. Deliberately breaking the emitter (no load delays, condition after the delay slot, `LWL` and `LWR` swapped) makes them fail. `tests/test_runtime.py` runs small programs on the runtime: a vblank interrupt taken through a `SysEnqIntRP` handler and the custom exit, timer 2 reaching its target, an ordering table cleared by DMA, a pad read through the controller port (and empty slots), two overlays loaded in turn at one address, each calling back into the main program, and (16 December) two guest processes taking turns on host fibers, with a stop raised inside a fiber.

## Determinism, save states and features

The runtime stays deterministic for a given input stream: frames advance on VSync, and nothing host-specific reaches game-visible state. A safe point after each VSync is where save states and rewinds hook in, as in katana-recomp. Much of katana-recomp's front end does not depend on the console (the window, controls and bindings, the texture-pack format, save-state plumbing, the mixer); it is our own Apache-2.0 code and can come across.

## What the runtime does without

No BIOS image, no interpreter, no JIT. In the product, no device models either: the baseline's models are switched off family by family as replacements land.

## Repositories

- **psyq-recomp** (this repository): the recompiler, the runtime, the baseline's device models, the library replacements, the signature sets and the tools. Generic only.
- **One repository per game**, using this one as a submodule: addresses, overlay tables, symbol names, config, patches, feature glue. The first is OpenMKSF.
- **Later, per game:** a separate repository for a matching decompilation, so that game-derived source never lives in the port.
