# Roadmap

Each phase is checked against a game before the next starts. The first game is *Mortal Kombat: Special Forces* (OpenMKSF).

## Phase 0: disc tools (done, 15 December 2026)

- `tools/psxdisc.py`: CUE/BIN and bare images, ISO 9660 with XA attributes, Form 2 sector counts, extraction (Form 2 files as raw sectors), redump-style hashes, `SYSTEM.CNF`, PS-X EXE headers.
- Tests on a synthetic image (`tests/test_psxdisc.py`).

## Phase 1: analysis (done for the first game, 15 December 2026)

- `tools/psxscan.py` (15 December): control-flow discovery from the entry point, `jal` targets, prologues and code pointers in data; BIOS call stubs; I/O access, direct and through variables; GTE use; calls that leave the binary; the library boundary given the libraries' start address.
- `recomp/mips/isa.py` and `recomp/mips/analysis.py` (15 December): the full decoder with a test per opcode; discovery as a module that `psxscan.py` uses; switch tables bounded by their `sltiu`, also with the base in a saved register; callbacks without a frame, from data and from the addresses code builds; the second return of `setjmp`; per-function bodies, tail calls, load delay hazards.
- Done, 15 December: overlay entry points from the main program's calls, each taken only where it fits the overlay's code.
- Done, 21 December: functions nothing refers to, found between the others and recompiled when they hold together as code, so that a pointer from an overlay or a data file has something to land on. `recomp-report.txt` lists them. `psxscan.py --boundary` and `--libraries` write the two survey tables.
- Next: library identification, by behaviour first (registers touched, BIOS calls made, strings printed), then signature sets once two or three PSY-Q games have been surveyed.
- Done, 16 December: behaviour identification (`psxscan.py --identify`, with `--lib-start`): each library function is labelled from the registers it touches, its GTE use, the BIOS calls it makes and the strings it prints, then by the labelled functions it calls (a caller of libspu that touches no SPU register is labelled libsnd), then by locality, because libraries link contiguously. Every label carries its evidence in the TSV and stays a hypothesis. For *Special Forces*: 390 of 712 library functions labelled (21 December; 355 of 622 at first); all five hand-named library functions in the game's config match, except `VSync`, which the tool puts in libgpu because it polls GPUSTAT (OpenMKSF's `data/libraries-us.tsv`). Signature sets still wait for a second surveyed game.

## Phase 2: the recompiler (first version, 15 December 2026)

- `recomp/mips/emit.py` and `recomp/psxrecomp.py`: C11 per function with branch and load delay slots, `HI`/`LO`, overflow traps, COP0 and GTE calls, and each basic block's estimated cycles; a function table for indirect calls; a report of everything that needs a look. Tested against a separate interpreter on directed and random code (`tests/test_emit.py`).
- First game: *Special Forces*' executable, 2,131 functions and 133,727 instructions, recompiles in under two seconds to 11 MB of C, which gcc or clang builds in about 20 seconds at `-O1` on two cores.
- Done, 15 December: overlays, recompiled ahead of time with their own names and tables, and chosen at run time by the code in RAM (`--overlay`).
- Done, 16 December: host fibers for games that switch stacks (`runtime/fiber.c`: ucontext on Linux and macOS, Windows fibers on Windows), with a stop raised on a fiber leaving the run from the main one. Native overrides of a game's switch functions are the game's side (*Special Forces*' process kernel is next).

## Phase 3: runtime core and the baseline (started)

- Done, 15 December: guest memory (RAM, mirrors, scratchpad, the kernel area traced), every I/O register named and traced, COP0 and `SYSCALL`, the BIOS functions *Special Forces* calls so far, the GTE register file, a headless runner that stops at the first wait on a device. *Special Forces* ran from its entry point through PSY-Q's start-up to `CdInit` waiting for the CD controller (OpenMKSF's `docs/first-run.md`).
- Done the same evening: virtual time with deterministic events; interrupts through the BIOS's exception path (the `SysEnqIntRP` chains, the root counters' events, the custom exit, `ReturnFromException`); first models of the timers, the GPU's registers and timing, DMA, the CD controller reading the user's image, and the SPU's registers and sound RAM ([architecture](architecture.md#4-what-exists)). *Special Forces* passes `CdInit` and `ResetGraph`, reads the disc's directory, its archive's table, a loading picture, its sound set and one more file, and waits on the controller port (OpenMKSF's `docs/second-run.md`).
- Done the same night: the controller port with a digital pad, empty memory card slots answered by the BIOS's timeouts, scripted pad input for headless runs. *Special Forces* reads its pad, finds no card, streams its three opening movies and enters its game loop, where its process scheduler needs fibers (OpenMKSF's `docs/third-run.md`).
- Done, 16 December: the GTE commands from psx-spx's GTE chapter — every listed opcode, with 44-bit saturation to FLAG and the perspective division done the hardware's (UNR) way.
- Done, 16 December: VRAM — the memory transfer commands and the quick fill land halfword by halfword, and a run can write its display area out (`--frame`).
- Done, 16 December: the GPU's primitives in a CPU renderer — polygons, lines and rectangles, flat, gouraud and textured, with the drawing area and offset, texture windows, semi-transparency, dithering and the mask bit.
- Done, 16 December: the MDEC — macroblock decoding from psx-spx, so *Special Forces*' movies have pictures (and byte-sized writes to the DMA registers, which the movie code's DMA callback arming needed).
- Done, 16 December: the SPU's voices and mixer — ADPCM, envelopes, sweeps, noise, capture buffers and the IRQ address, with the mix out through `psx_spu_sink`. Reverb is still to do.
- Done, 16 December: XA audio — the CD controller decodes XA-ADPCM sectors to the SPU's CD input.
- Done, 16 December: SPU reverb — the book's formula at 22050 Hz over the ESA work area, with its 39-tap resampling FIR in and out.
- Done, 16 December: library identification for the first game (Phase 1's `--identify`); signature sets wait for a second surveyed PSY-Q game, and none is on hand yet.
- Device models from psx-spx, as deep as the first game needs: interrupt controller, timers, DMA, CD controller (reads from the image; XA audio), GPU (commands into a CPU renderer for checks and a GPU renderer for play), controller port, SPU, MDEC. RecompOne's runtime is the design reference ([prior-art.md](prior-art.md#recompone-file-by-file)).
- The [SDL3 front end](../runtime/play.c) runs the guest on its own thread with keyboard and gamepad input, SPU audio and frame pacing. For headless image comparisons use `--renderer cpu`, identical inputs and a fixed frame budget. The GPU display can differ with scaling, filtering and higher color depth.
- Done, 16 December: memory cards (`runtime/card.c`): 128 KB images in psx-spx's data format behind the BIOS card calls and the `bu00:`/`bu10:` file functions, so games can save; no card remains the default.
- Goal: the first game boots on the baseline, from its first movie to a level, headless and in a window, with the same results on Windows and Linux.

## Phase 4: library replacements (the product)

In this order, each checked against the baseline and enforced via `--disable-device` once its hardware model is switched off:

1. Device-model shutoff gate (`--disable-device`, done 17 December): traps any guest MMIO or dedicated DMA access to a retired device family.
2. libetc and libapi (`runtime/libetc.c`, `runtime/libapi.c`, done 21 December): VSync, callbacks, interrupt masks and root counters, written from behaviour in place of the versions of 16 and 17 December ([handoff](handoff.md)); **interrupt controller and timers switched off (`--disable-device irq,timers`)**.
3. libpad (`runtime/libpad.c`, done 17 December): direct host input at vblank; **SIO0 hardware model switched off (`--disable-device sio0`)**.
4. libcd (`runtime/libcd_direct.c`, done 17 December): direct ISO 9660 lookup, sector reads, STR movie ring, XA-ADPCM audio, and optional `--instant-cd`; **CD-ROM controller & DMA3 switched off (`--disable-device cdrom`)**.
5. libmcrd / libcard (`runtime/libmcrd.c`, done 17 December): direct memory card saves over `runtime/card.c`, eliminating BIOS card event polling.
6. libgpu (`runtime/libgpu_direct.c`, done 17 December): direct environments, ordering tables, primitives, and VRAM transfers over the host renderer; **GPU MMIO, DMA2, and DMA6 OTC switched off (`--disable-device gpu`)**.
7. libpress (`runtime/libpress.c` + `"overlay_overrides"` in `recomp/psxrecomp.py`, done 17 December): direct MDEC movie decoding and double-buffered callbacks; **MDEC, DMA0, and DMA1 switched off (`--disable-device mdec`)**.
8. libspu (`runtime/libspu.c`, done 17 December): direct SPU voice control, reverb presets, and sound RAM transfers; **SPU MMIO and DMA4 switched off (`--disable-device spu`)**.
9. DMA controller (done 17 December, by the new `runtime/libetc.c` since 21 December): **DMA controller switched off (`--disable-device dma`)**. With item 2, all eight device models are off in both OpenMKSF builds.
10. The [SDL3 GPU renderer](../runtime/gpu_hw.c) supports Vulkan and Direct3D 12, `--res-scale 1..8`, 24-bit true color, aspect ratio control and optional bilinear filtering. The [native VRAM checks](../tests/test_gpu_hw.py) cover mask behavior and sampling at different scales.
11. Done, 21 December: every replacement compared with the original it stands in for, call by call (`tools/compare_calls.py`). It found faults in libgpu, libspu, libcd, libpress and libmcrd, now fixed ([handoff](handoff.md)). A second game's libraries, which are other versions, should go through the same comparison.
12. For ports, done 29 December: what *Special Forces* calls of libgte, and of libgpu, libpress and libspu beside what is native, in plain C (`runtime/psyq.h`, [port.md](port.md#the-libraries)). With that a game can do without the recompiler: OpenMKSF's retail edition does.
13. Remaining: libsnd, the other functions of libgte and libgpu, and the rest of libcd and libetc run recompiled from the player's disc. They touch no hardware, so they need a replacement only where it does something the original cannot, or for a port that is to ship no recompiled code at all ([OpenMKSF's end state](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/roadmap.md#phase-7-end-state-a-true-port)).

## Namco System 12

Preview 5 supports a [board program target](system12.md) from survey to offline agents. OpenEhrgeiz exercises the two tested arcade revisions. To bring up another game, validate its boot layout and device contracts independently. Keep ROM maps in the individual ports. Move a shared device interface here when another port demonstrates the need.

## Phase 5: features

At the boundary, as katana-recomp has them:

- **Done, 17 December:** true expanded-FOV 16:9 widescreen projection (`psx_gte_set_widescreen`, `--widescreen` / offline `F3`, automatic 4:3 pillarboxing on 24-bit MDEC FMVs and 2D-only screens).
- **Done, 17 December:** clean-room zero-dependency C11 PNG I/O (`runtime/png_io.c`), position-independent VRAM-hashed texture dumping (`--dump-textures DIR`), and recursive lazy-loaded HD texture replacement packs (`--texture-pack DIR`, `F6` live toggle, embedded SPIR-V + DXIL HD sampler).
- **Done, 17 December:** keyboard (WASD) + mouse input (`--mouse`, `--mouse-sens`, `--mouse-invert-y`, `--mouse-script`, `--kb-layout classic|wasd`, `F5` live capture toggle) and per-vblank `psx_game_frame_hook` for game-specific aiming glue (with generic Right-Stick fallback).
- [Two-player netplay](../runtime/net.h) supports direct UDP and relay sessions. Both peers must agree on the expanded projection before playing. [Netplay tests](../tests/test_net.py) cover the handshake.
- **Done, 29 December:** exact corners, textures in perspective, a kept copy of the picture and flat pictures laid out for a wide screen, for ports that say what their triangles are ([presentation.md](presentation.md)); drawing rules [measured on a console](architecture.md#the-picture-measured).
- **Done, 21 December:** what a port needs to reach any part of its game: hooks on guest functions, options of the port's own (`--option`), writes to RAM from a script, and headless [agent sessions](agent.md#single-player-json-protocol) with snapshots.
- **Remaining:** save states that outlive the program (a snapshot is a sleeping process; [state](architecture.md#2-psy-q-libraries-replaced) lists what one has to hold), key rebinding config, and additional game-driven features.
