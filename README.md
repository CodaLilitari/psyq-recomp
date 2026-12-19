# psyq-recomp

A clean-room toolkit for native PC ports of PlayStation games built with Sony's PSY-Q libraries. The plan: translate the game's own MIPS R3000A code into C ahead of time, and stop the PlayStation at the library boundary. Calls into libgpu, libgte, libcd, libspu, libpad, libetc and the rest land in native code. Models of the console's chips exist only as the baseline those replacements are checked against, and are switched off as each family is replaced. It is the PlayStation counterpart of [katana-recomp](https://github.com/CodaLilitari/katana-recomp) and works the same way.

**Status, 17 December 2026.** The disc reader, survey tool, recompiler (overlays and overlay overrides included), runtime core, baseline device models (timers, IRQ, DMA, CD-ROM + XA, GPU + CPU renderer, GTE, MDEC, SPU + reverb, SIO0 analog pad, memory cards), and SDL3 play front end (`runtime/play.c` + hardware-accelerated SDL3 GPU renderer `runtime/gpu_hw.c` with embedded Vulkan SPIR-V and Direct3D 12 DXIL shaders, clean-room zero-dependency PNG I/O `runtime/png_io.c`, `--res-scale 1..8`, true expanded-FOV `--widescreen` / `--aspect 4:3|16:9-wide|16:9|native` with smart 4:3 pillarboxing on FMVs & 2D screens, `--dump-textures` & recursive `--texture-pack` HD texture replacement, `--mouse` / `--kb-layout wasd|classic` + mouse aiming hook, `--texture-filter nearest|linear`, and `--dither`/`--true-color`) are complete and tested (`python -B -m unittest discover tests`, 224 tests on that date). Phase 4 clean-room boundary replacements now switch off six of the eight PlayStation hardware device models through the `--disable-device` shutoff gate (`runtime/memory.c`): native `libpad` (`runtime/libpad.c`) switches off SIO0, direct-disc `libcd` (`runtime/libcd_direct.c`, with optional `--instant-cd`) switches off the CD-ROM controller and DMA3, native `libmcrd` (`runtime/libmcrd.c`) routes saves directly over `runtime/card.c`, direct `libgpu` (`runtime/libgpu_direct.c`) switches off GPU MMIO, DMA2, and DMA6 OTC, direct `libpress` (`runtime/libpress.c`) switches off MDEC, DMA0, and DMA1, direct `libspu` (`runtime/libspu.c`) switches off SPU MMIO and DMA4, and `libetc`/`libcd` callback init skips `DPCR`/`DICR` when `dma` is disabled. Both targets in OpenMKSF (retail US and the May 1999 prototype) run through intro FMVs, title, and 4x HD widescreen gameplay with HD texture packs and keyboard/mouse aiming on Linux Vulkan and Windows Direct3D 12/Vulkan with `--disable-device sio0,cdrom,gpu,mdec,spu,dma`, leaving only VBlank IRQ and timers active. [Roadmap](docs/roadmap.md) · [Architecture](docs/architecture.md) · [Prior art](docs/prior-art.md) · [Developer handoff](docs/handoff.md)

**First project** · [OpenMKSF](https://github.com/CodaLilitari/OpenMKSF) ([screenshots](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/screenshots/README.md)), a native PC port of *Mortal Kombat: Special Forces* supporting both the June 2000 US retail release (`SLUS-00824`) and Midway's May 11, 1999 prototype (playable Jax & Sonya). It uses this toolkit as a submodule.

## Screenshots

[OpenMKSF](https://github.com/CodaLilitari/OpenMKSF) (both US retail and the May 11, 1999 prototype) running on `psyq-recomp`'s SDL3 GPU renderer (`direct3d12`, `4x` internal HD scale) with six of eight PS1 hardware device models switched off (`--disable-device sio0,cdrom,gpu,mdec,spu,dma`):

| US Retail — 4:3 Baseline (`--aspect 4:3`) | US Retail — 16:9 Widescreen (`--widescreen`) |
| :---: | :---: |
| ![OpenMKSF 4:3 at 4x HD](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/main/docs/screenshots/us-warehouse-4x-43.png) | ![OpenMKSF 16:9-wide at 4x HD](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/main/docs/screenshots/us-warehouse-4x-wide.png) |

| US Retail — 4x HD Texture Pack (`--texture-pack`) | May 1999 Prototype — Cut Agent Select (`--target p1999`) |
| :---: | :---: |
| ![OpenMKSF with 4x HD Texture Pack](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/main/docs/screenshots/us-warehouse-4x-wide-hdpack.png) | ![OpenMKSF May 1999 Prototype Agent Select](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/main/docs/screenshots/p1999-select-agent-4x.png) |

| May 1999 Prototype — Jax Hong Kong (`--widescreen`) | May 1999 Prototype — Sonya + 4x HD Pack (`--texture-pack`) |
| :---: | :---: |
| ![OpenMKSF May 1999 Prototype Jax 16:9-wide](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/main/docs/screenshots/p1999-jax-4x-wide.png) | ![OpenMKSF May 1999 Prototype Sonya 4x HD Pack](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/main/docs/screenshots/p1999-sonya-4x-wide-hdpack.png) |

## Why

- **A port, not an emulator.** No interpreter, no JIT, no BIOS image. The product has no model of the GPU, SPU, CD controller or MDEC wherever the game goes through its libraries; the models live in the baseline, as the reference.
- **The gap it fills.** PsyCross and PsyZ already replace PSY-Q natively, but only for games whose source has been decompiled first. The PlayStation recompilers recompile the game and keep models of the console's chips under it as the main path; PS1Recomp and RecompOne answer some PSY-Q calls natively. Nobody we found recompiles the game, replaces the libraries *and* retires the models. [Prior art](docs/prior-art.md) has the survey, with licences.
- **Permissive.** Apache-2.0, written from documentation and observed behaviour. Of the PlayStation recompilers we found, PS1Recomp is GPL-3.0 and PSXRecomp is PolyForm Noncommercial. RecompOne is MIT and is our design reference, but parts of its repository are not clean ([prior art](docs/prior-art.md#recompone-file-by-file)).
- **Reusable.** PSY-Q games link the same libraries, so the replacements and the signature sets that find them carry over from game to game.
- **Built for features.** The library boundary is where resolution, widescreen, texture packs, keyboard and mouse and better sound hook in.

## Try the tools without a disc

Run these from the toolkit root with Python 3.10 or newer. They need only the standard library.

```sh
python -B -m unittest discover tests
```

As of 19 December, the suite has 235 tests with SDL3 and a supported GPU backend. The tests build a synthetic disc and small MIPS programs. For compiled tests, install a C11 compiler such as GCC or Clang, or set `CC`. The emitter tests compare the generated code with an independent interpreter in `tests/mips_ref.py`. The runtime tests exercise interrupts, device models and library calls. SDL tests use `SDL3_DIR` on Windows or `pkg-config sdl3` on Linux. The offscreen renderer test also needs an SDL GPU backend and checks individual pixels at two scales.

## Survey your own disc

Use a fresh directory outside the checkout. In these examples the image is in `../psx-work`. The tools open game images read-only.

```sh
python -B tools/psxdisc.py identify ../psx-work/game.cue
python -B tools/psxdisc.py ls ../psx-work/game.cue --hash --tsv ../psx-work/files.tsv
python -B tools/psxdisc.py extract ../psx-work/game.cue ../psx-work/extracted /SYSTEM.CNF /SLUS_000.00
python -B tools/psxscan.py ../psx-work/extracted/SLUS_000.00 --lib-start 0x80070000 --tsv ../psx-work/functions.tsv
```

- `psxdisc.py` reads CUE/BIN images (Mode 1 or Mode 2, 2048, 2336 or 2352-byte sectors) and bare images. `identify` prints track hashes in the forms redump.org uses (CRC32, MD5, SHA-1), the licence text, `SYSTEM.CNF` and the boot executable's header. `ls` lists every file with its first sector, its XA attributes and how many Form 2 sectors (movie and XA audio) it holds. `extract` writes Form 2 files as raw sectors.
- `psxscan.py` follows control flow through a PS-X EXE or a raw overlay. It reports functions, BIOS call stubs, I/O register access (direct, and through the data words the libraries keep register addresses in), GTE use and calls that leave the binary. Give `--lib-start` the first address of the linked libraries to count the library boundary: library functions called from game code.

Keep reports and extracted files local. Only publish names, addresses and hashes, after review.

## Recompile and run

```sh
python -B recomp/psxrecomp.py ../psx-work/extracted/SLUS_000.00 --out ../psx-work/generated --config game.json
```

This writes one C function per guest function, a function table and `recomp-report.txt` into `generated/`, which is derived from the game and stays out of every repository. Add `--overlay NAME=FILE@BASE` for each overlay the game loads. Compile it with the C files in `runtime/` (with the game's own `psx_game_init`, or `game_none.c`), then run `headless GAME.EXE --disc GAME.BIN --trace trace.txt`, where `GAME.BIN` is the user's disc image with raw 2,352-byte sectors; `--input FILE` holds pad buttons by frame. gcc and clang build it on Linux; on Windows, LLVM's clang built the first run (before the device models) and gave the same results. Each game's repository has a script that does all of this; OpenMKSF's is `tools/build_headless.py`.

### Runner behavior

The headless and SDL runners reserve exit 64 for invalid options and 70 for host failures such as a missing disc or a failed report write. Guest stops retain the codes in [runtime.h](runtime/runtime.h). A frame or cycle budget ends an SDL run automatically. Escape releases a captured mouse. A second press quits.

The hardware renderer also draws native pixels on the CPU so game reads, texture sampling, copies and snapshots agree. This costs CPU time. With destination mask checking enabled, only the native spans that pass the test update the display. Changing scale reconstructs the image from 15-bit VRAM until the next HD redraw.

Netplay peers must use the same widescreen projection. The handshake checks it before frame one and F3 stays locked during online play. Use the same toolkit revision on both ends.

## No game data, no SDK code

This repository never contains disc images, files from discs, BIOS images, recompiled game code, or any code from Sony's or SN Systems' development kits: no headers, no library objects, no sample code, and no decompiled library code. Each game project tells you how to use your own disc. Rules for contributors, human or AI: [AGENTS.md](AGENTS.md).

## Credits

- **Andrei Kiralv**: project lead
- **Red** (Claude, by Anthropic): design, disc reader, survey tool, prior-art survey and RecompOne review, MIPS decoder and analysis, C emitter, runtime, BIOS interrupt handling, the first device models, tests, documentation
- **Vespera** (Antigravity, Google DeepMind): Windows build check and fixes, device-model shutoff gate (`--disable-device`), overlay overrides, clean-room native `libpad`, direct-disc `libcd` with `--instant-cd`, native `libmcrd` over `card.c`, direct `libgpu` bypassing GPU/DMA2/DMA6, direct `libpress` bypassing MDEC/DMA0/DMA1, direct `libspu` bypassing SPU/DMA4, DMA controller shutoff in `libetc`/`libcd` callbacks, the SDL3 GPU hardware-accelerated renderer backend (`runtime/gpu_hw.c`, Vulkan SPIR-V + Direct3D 12 DXIL, HD scaling), clean-room C11 PNG encoder/decoder (`runtime/png_io.c`), VRAM-hashed texture dumping and HD texture replacement packs (`--dump-textures`, `--texture-pack`, `F6`), true expanded-FOV 16:9 GTE widescreen projection with smart FMV/2D pillarboxing (`--widescreen`, `F3`), and mouse/WASD input with per-frame game aiming hook (`--mouse`, `--kb-layout`, `F5`)
- **Muse Code** (muse-wonder-full-1.0, by Meta): host fibers and fiber-safe stopping, the GTE commands, VRAM and the CPU renderer, MDEC, SPU with reverb and XA, SDL3 play front end, memory cards, initial Phase 4 replacements, tests
- **Coda** (Codex, OpenAI) contributed MIPS load delays and indirect jumps, VRAM and mask consistency, card transfers, runner errors, SDL controls, netplay projection checks and regression tests.

## License

[Apache License 2.0](LICENSE) with the [AI Attribution Addendum](LICENSE-ADDENDUM.md). Redistributions, modified or not, must keep the credits in [NOTICE](NOTICE), including those for the project's AI collaborators.

PlayStation is a trademark of Sony Interactive Entertainment. PSY-Q is the development kit licensed developers used for it: SN Systems' tools with Sony's libraries. This project is not affiliated with or endorsed by Sony, SN Systems or any game publisher.
