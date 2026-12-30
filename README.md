# psyq-recomp

A clean-room toolkit for native PC ports of **PlayStation** and [**Namco System 12**](docs/system12.md) games. It translates MIPS code into C11 ahead of time and lets each project replace library calls and game systems with portable code. The toolkit supplies native PSY-Q implementations and reference device models for comparison. It is the PlayStation counterpart of [katana-recomp](https://github.com/CodaLilitari/katana-recomp).

**Developer Preview 6 · v0.1.0-preview.6 · 26 December 2026** · [Download the toolkit source](https://github.com/CodaLilitari/psyq-recomp/releases/tag/v0.1.0-preview.6) · [OpenMKSF for Windows and Linux](https://github.com/CodaLilitari/OpenMKSF/releases/latest)

Preview 6 adds [optional display callbacks](docs/presentation.md). A port can observe projected 3D points, identify textures and refine the shape or lighting of selected surfaces. The original GPU commands still determine what the game reads back.

## Play on Windows or Linux

### OpenEhrgeiz and OpenTerasKasi

[OpenEhrgeiz](https://github.com/CodaLilitari/OpenEhrgeiz/releases/latest) and [OpenTerasKasi](https://github.com/CodaLilitari/OpenTerasKasi/releases/latest) run on Windows 10 and 11 and on Linux, both x64. Each package includes its own graphical launcher, compiler, Python and SDL3. No separate toolkit download is needed.

| OpenEhrgeiz | OpenTerasKasi |
| --- | --- |
| [Windows ZIP](https://github.com/CodaLilitari/OpenEhrgeiz/releases/latest/download/OpenEhrgeiz-US-win64.zip) · [Linux tar.gz](https://github.com/CodaLilitari/OpenEhrgeiz/releases/latest/download/OpenEhrgeiz-US-linux-x64.tar.gz) | [Windows ZIP](https://github.com/CodaLilitari/OpenTerasKasi/releases/latest/download/OpenTerasKasi-US-win64.zip) · [Linux tar.gz](https://github.com/CodaLilitari/OpenTerasKasi/releases/latest/download/OpenTerasKasi-US-linux-x64.tar.gz) |
| [![OpenEhrgeiz one-time setup](https://raw.githubusercontent.com/CodaLilitari/OpenEhrgeiz/main/docs/screenshots/windows-setup.png)](https://github.com/CodaLilitari/OpenEhrgeiz/tree/main/docs/screenshots) | [![OpenTerasKasi one-time setup](https://raw.githubusercontent.com/CodaLilitari/OpenTerasKasi/main/docs/screenshots/windows-setup.png)](https://github.com/CodaLilitari/OpenTerasKasi/tree/main/docs/screenshots) |
| US SLUS-00809 · CUE or raw BIN with XA music · System 12 ZIPs for arcade editions | US SLUS-00562 · CUE with all 17 tracks |
| Guides: [Windows](https://github.com/CodaLilitari/OpenEhrgeiz/blob/main/docs/windows-launcher.md) · [Linux](https://github.com/CodaLilitari/OpenEhrgeiz/blob/main/docs/linux-launcher.md) | Guides: [Windows](https://github.com/CodaLilitari/OpenTerasKasi/blob/main/docs/windows-launcher.md) · [Linux](https://github.com/CodaLilitari/OpenTerasKasi/blob/main/docs/linux-launcher.md) |

Extract the entire package, open the game’s launcher and select your original disc or the board archives for your edition. Choose **Set up and play** for the offline build. Later, open the same file and choose **Play**. The **Controls** page lists keyboard and SDL3 gamepad mappings. Update checks and [MCP control](docs/agent.md) are optional.

From OpenEhrgeiz v0.4.0, **PlayStation** takes the US disc alone. **Enhanced PSX** can add shared assets from your World archive. **Arcade · World** takes the World archive alone, and **Arcade · US** takes that archive plus the US program. [See the setup guide](https://github.com/CodaLilitari/OpenEhrgeiz/blob/main/docs/windows-launcher.md).

### OpenMKSF

[OpenMKSF](https://github.com/CodaLilitari/OpenMKSF/releases/latest) has one launcher for both editions of *Mortal Kombat: Special Forces*, on Windows 10 and 11 and on Linux, both x64. Nothing else has to be installed.

| US retail · June 2000 | Prototype · May 11, 1999 |
| --- | --- |
| ![The launcher with the US retail edition chosen](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/v0.2.0/docs/launcher-us.png) | ![The launcher with the May 1999 prototype chosen](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/v0.2.0/docs/launcher-p1999.png) |

[Windows ZIP](https://github.com/CodaLilitari/OpenMKSF/releases/latest/download/OpenMKSF-win64.zip) · [Linux tar.gz](https://github.com/CodaLilitari/OpenMKSF/releases/latest/download/OpenMKSF-linux-x64.tar.gz) · [Guide](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/launcher.md)

Extract the whole package, open **OpenMKSF** and drop your own disc image on it, a BIN or a CUE with its BIN. The launcher sees which edition it is. **Set up and play** builds the game, once. [Settings](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/launcher.md#settings) has the resolution, a 16:9 picture, the controls and, for retail, bodies and blood that stay. Every level can be started from a list.

## Toolkit overview

The toolkit includes disc and control-flow analysis, a MIPS recompiler with overlay support, a C11 runtime and two front ends. Use the headless runner for scripted comparisons or the SDL3 player for interactive runs. The [architecture guide](docs/architecture.md) covers the native PSY-Q replacements and reference device models.

Once a game runs on them, its project can go on to a **port**: each of the game's own functions written in C, and compared with the original on calls that were captured while the game played. [docs/port.md](docs/port.md) has the tools for it. OpenMKSF is the first to use them, and its retail edition is the first game that is [all C](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/port.md): nothing of it is recompiled, and it builds without a disc.

[OpenTerasKasi](https://github.com/CodaLilitari/OpenTerasKasi/blob/main/docs/port.md) also builds a standalone C player from its headers and sources. It starts at the title, plays without movies and uses the owner's disc for data. Classic keeps the full movie sequence. Both can share a setup and saves. For an online match both players must select the same engine. The [packaging guide](docs/packaging.md#two-players-for-the-same-disc) describes how to offer both choices.

The PlayStation editions of OpenEhrgeiz, OpenTerasKasi and OpenMKSF run through movies, title and gameplay with `--disable-device sio0,cdrom,gpu,mdec,spu,dma,irq,timers`: every model of a PlayStation device is off, and the game's library calls land in native code. Preview 4 is the first release in this state. Each replacement is [checked against the original](#check-a-replacement-against-the-original). The SDL3 GPU renderer supports Vulkan and Direct3D 12, internal scaling from 1× to 8×, expanded widescreen, texture replacement and mouse aiming.

[Roadmap](docs/roadmap.md) · [Architecture](docs/architecture.md) · [Prior art](docs/prior-art.md) · [Developer handoff](docs/handoff.md)

**First project** · [OpenMKSF](https://github.com/CodaLilitari/OpenMKSF) ([screenshots](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/screenshots/README.md)), a native PC port of *Mortal Kombat: Special Forces* supporting both the June 2000 US retail release (`SLUS-00824`) and Midway's May 11, 1999 prototype (playable Jax & Sonya). It uses this toolkit as a submodule.

## Screenshots

These 17 December [renderer examples](https://github.com/CodaLilitari/OpenMKSF/blob/v0.1.0-preview.3/docs/screenshots/README.md) include optional widescreen and local texture packs. The launcher starts at 4:3.

[OpenMKSF](https://github.com/CodaLilitari/OpenMKSF) (both US retail and the May 11, 1999 prototype) running on `psyq-recomp`'s SDL3 GPU renderer (`direct3d12`, `4x` internal HD scale), captured with six of the eight device models switched off (since 21 December it is all eight):

| US Retail — 4:3 Baseline (`--aspect 4:3`) | US Retail — 16:9 Widescreen (`--widescreen`) |
| :---: | :---: |
| ![OpenMKSF 4:3 at 4x HD](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/v0.1.0-preview.3/docs/screenshots/us-warehouse-4x-43.png) | ![OpenMKSF 16:9-wide at 4x HD](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/v0.1.0-preview.3/docs/screenshots/us-warehouse-4x-wide.png) |

| US Retail — 4x HD Texture Pack (`--texture-pack`) | May 1999 Prototype — Cut Agent Select (`--target p1999`) |
| :---: | :---: |
| ![OpenMKSF with 4x HD Texture Pack](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/v0.1.0-preview.3/docs/screenshots/us-warehouse-4x-wide-hdpack.png) | ![OpenMKSF May 1999 Prototype Agent Select](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/v0.1.0-preview.3/docs/screenshots/p1999-select-agent-4x.png) |

| May 1999 Prototype — Jax Hong Kong (`--widescreen`) | May 1999 Prototype — Sonya + 4x HD Pack (`--texture-pack`) |
| :---: | :---: |
| ![OpenMKSF May 1999 Prototype Jax 16:9-wide](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/v0.1.0-preview.3/docs/screenshots/p1999-jax-4x-wide.png) | ![OpenMKSF May 1999 Prototype Sonya 4x HD Pack](https://raw.githubusercontent.com/CodaLilitari/OpenMKSF/v0.1.0-preview.3/docs/screenshots/p1999-sonya-4x-wide-hdpack.png) |

## Why

- **A port, not an emulator.** No interpreter, no JIT, no BIOS image. The product has no model of the GPU, SPU, CD controller or MDEC wherever the game goes through its libraries; the models live in the baseline, as the reference.
- **The gap it fills.** PsyCross and PsyZ already replace PSY-Q natively, but only for games whose source has been decompiled first. The PlayStation recompilers recompile the game and keep models of the console's chips under it as the main path; PS1Recomp and RecompOne answer some PSY-Q calls natively. Nobody we found recompiles the game, replaces the libraries *and* retires the models. [Prior art](docs/prior-art.md) has the survey, with licences.
- **Permissive.** Apache-2.0, written from documentation and observed behaviour. Of the PlayStation recompilers we found, PS1Recomp is GPL-3.0 and PSXRecomp is PolyForm Noncommercial. RecompOne is MIT and is our design reference, but parts of its repository are not clean ([prior art](docs/prior-art.md#recompone-file-by-file)).
- **Reusable.** PSY-Q games link the same libraries, so the replacements and the signature sets that find them carry over from game to game.
- **Built for features.** The library boundary is where resolution, widescreen, texture packs, keyboard and mouse and better sound hook in.

## Try the tools without a disc

Use Python 3.10 or newer from the toolkit root. The Python tools use the standard library. Install a C11 compiler and SDL3 for the compiled and graphics tests.

```sh
python -B -m unittest discover tests
```

The tests build a synthetic disc and small MIPS programs. For compiled tests, install a C11 compiler such as GCC or Clang, or set `CC`. The emitter tests compare the generated code with an independent interpreter in `tests/mips_ref.py`. The runtime tests exercise interrupts, device models and library calls. SDL tests use `SDL3_DIR` on Windows or `pkg-config sdl3` on Linux. The offscreen renderer test also needs an SDL GPU backend and checks individual pixels at two scales.

## Namco System 12

Pass `--target system12` to the scanner, recompiler and runner. Use a combined program ROM or supply the even and odd byte lanes. The [System 12 guide](docs/system12.md) explains the layout, load image, 4 MiB RAM, 2 MiB VRAM and the adapter each port must supply. **OpenEhrgeiz** uses this path for both arcade revisions. The toolkit can also compare new C implementations against translated functions with [native wrappers](docs/architecture.md#native-wrappers).

```sh
python -B tools/psxscan.py ../board/mainrom.bin --target system12 --config ../board/board.json
python -B recomp/psxrecomp.py ../board/mainrom.bin --target system12 --config ../board/board.json --out ../board/gen
```

## Survey your own disc

Use a fresh directory outside the checkout. In these examples the image is in `../psx-work`. The tools open game images read-only.

```sh
python -B tools/psxdisc.py identify ../psx-work/game.cue
python -B tools/psxdisc.py ls ../psx-work/game.cue --hash --tsv ../psx-work/files.tsv
python -B tools/psxdisc.py extract ../psx-work/game.cue ../psx-work/extracted /SYSTEM.CNF /SLUS_000.00
python -B tools/psxscan.py ../psx-work/extracted/SLUS_000.00 --lib-start 0x80070000 --tsv ../psx-work/functions.tsv
```

- `psxdisc.py` reads CUE/BIN images (Mode 1 or Mode 2, 2048, 2336 or 2352-byte sectors) and bare images. `identify` prints track hashes in the forms redump.org uses (CRC32, MD5, SHA-1), the licence text, `SYSTEM.CNF` and the boot executable's header. `ls` lists every file with its first sector, its XA attributes and how many Form 2 sectors (movie and XA audio) it holds. `extract` writes Form 2 files as raw sectors.
- `psxscan.py` follows control flow through a PS-X EXE or a raw overlay. It reports functions, BIOS call stubs, I/O register access (direct, and through the data words the libraries keep register addresses in), GTE use and calls that leave the binary. Give `--lib-start` the first address of the linked libraries to count the library boundary: library functions called from game code. `--boundary FILE` lists them, and `--identify --libraries FILE` writes a guess at which library sits where.

Keep reports and extracted files local. Only publish names, addresses and hashes, after review.

## Recompile and run

```sh
python -B recomp/psxrecomp.py ../psx-work/extracted/SLUS_000.00 --out ../psx-work/generated --config game.json
```

The recompiler writes C functions, a function table and `recomp-report.txt` under the chosen output directory. Keep that directory outside version control. Add `--overlay NAME=FILE@BASE` for each overlay. Link the generated code to the runtime, one front end and your game's `psx_game_init` or the default in `game_none.c`. [OpenMKSF's build script](https://github.com/CodaLilitari/OpenMKSF/blob/main/tools/build_headless.py) shows how to select the sources.

For a bounded check, run `headless GAME.EXE --disc GAME.BIN --frames 1200 --report report.txt`. Supply your own raw 2,352-byte sector image. Use `--input FILE` for scripted controller input and `--trace FILE` only when you need a detailed trace.

To go through a game step by step, `headless --agent-stdio` takes one command at a time, and [psxagent.py](tools/psxagent.py) drives it from Python: hold buttons, look at the picture and at RAM, go back to an earlier moment, and save the way there as an `--input` script ([how](docs/agent.md#from-python)).

### Port a game function in stages

The [native wrapper interface](docs/architecture.md#native-wrappers) on the main branch lets a game ship one entry point with a native implementation and a callable reference. Test output, state and timing against local media before switching a caller to the new implementation. The game's repository owns the addresses, formats and comparison rules. The toolkit contains no translated game bodies.

### Check a replacement against the original

`tools/compare_calls.py` recompiles a game twice, with its own libraries and with the native replacements, makes the same calls to both and compares what can be seen from outside: answers, callbacks and their order, memory, preserved registers, and the state of the GPU, SPU, timers, DMA and interrupt controller.

```sh
python -B tools/compare_calls.py --exe GAME.EXE --config game.json --src src --script names.txt --script calls.txt
```

With `--original` it only runs the game's own library, which is how to learn what a function does. The script's commands are in the tool's `--help`, and [OpenMKSF's `probes/`](https://github.com/CodaLilitari/OpenMKSF/tree/main/probes) has scripts for eight libraries. Another game can use them too: name its functions in a file of its own, and `--partial` leaves out the calls it has no name for. [OpenEhrgeiz](https://github.com/CodaLilitari/OpenEhrgeiz/tree/main/probes) and [OpenTerasKasi](https://github.com/CodaLilitari/OpenTerasKasi/tree/main/probes) do that and add a few calls. [How a replacement is written](AGENTS.md#how-a-replacement-is-written) has the rules.

The movie functions get made-up movies as well, with sectors missing and a player that comes and goes. This needs the same names file and no disc:

```sh
python -B tools/compare_streams.py --exe GAME.EXE --config game.json --src src --script names.txt --count 1000
```

### Keyboard and gamepads

[The SDL runner](runtime/play.c) accepts the keyboard and the first SDL3 gamepad on port 1. Add `--p2` for a second keyboard layout and a second gamepad on port 2. With `--gamepad-port 2`, the keyboard drives P1 and the first gamepad drives P2. Each player can use their own set of keys even when a controller is connected. A new gamepad fills an open slot. A remaining controller keeps its assignment throughout that process.

| Control | Player 1 or online | Local player 2 | SDL3 gamepad |
|---|---|---|---|
| Up / left / down / right | Arrow keys | I / J / K / L | D-pad or left stick |
| Cross / Circle / Square / Triangle | Z / X / A / S | N / M / U / O | Bottom / right / left / top |
| L1 / R1 | Q / E | Y / P | Shoulder buttons |
| L2 / R2 | 1 / 3 | 7 / 9 | Triggers |
| L3 / R3, if supported by the game | C / V | B / H | Stick clicks |
| Start / Select | Enter / Right Shift | Right Ctrl / Backspace | Start / Back or equivalent |

The keyboard map uses physical key positions on a US keyboard. With `--kb-layout wasd`, P1 can move with WASD or arrows. E or Space, F, V and C are Cross, Circle, Square and Triangle. Left Ctrl and R are L1 and R1. Q and Left Shift are L2 and R2. Z and X are the stick clicks. Tab or Right Shift selects, and Enter starts. P2 keeps the same keys in both layouts.

Use `--stick-dpad` to translate left-stick motion into digital directions as well as analog readings. Without that flag, use the physical D-pad for digital movement. A keyboard direction or D-pad press takes precedence over the stick on the same axis.

Some games read the sticks only once the player has pressed the controller's ANALOG button, which no gamepad of today has. For such a game a port calls `psx_libpad_begin_analog(1)` in its `psx_game_init`. A gamepad vibrates as the game has its motors turn, if the port uses the native `libpad`.

`--input` and `--input2` replace live input independently on each offline port. An online peer uses the primary controls or `--input`, including when joining as player two. The runner rejects conflicting sources for the remote player. [Frontend tests](tests/test_frontends.py) exercise the guest's BIOS and native library packets using SDL keyboard events and virtual gamepads.

### The window

The window opens in the middle of the screen, as large as three quarters of it allow in whole steps of 320 × 240 and never below three steps. `--scale N` picks the number of steps, `--title TEXT` puts the port's name on it, `--fullscreen` starts it over the whole screen and F11 changes between the two.

### Runner behavior

The raw headless and SDL runners return **6** when the requested budget is exhausted. Check the stop reason and frame count in a fresh report before accepting a run. See [runtime.h](runtime/runtime.h) for other guest stops and [runner.h](runtime/runner.h) for host errors. Invalid options return **64**. A missing disc or failed report write returns **70**.

Game projects can use [psxruns.py](tools/psxruns.py) to validate a new report, the runner exit code, a complete P6 frame and an optional stereo WAV or memory card image before replacing references. A run must reach its frame count or a specified `LoadAndExecute` target. [psxonline.py](tools/psxonline.py) checks both peers on loopback, including each 30-frame checkpoint and relay shutdown. The [run tests](tests/test_psxruns.py) and [online tests](tests/test_psxonline.py) use synthetic data.

A frame or cycle budget ends an SDL run automatically. Escape releases a captured mouse. Press it again to quit. Holding the key does not count as a second press.

The software renderer draws [what a console draws](docs/architecture.md#the-picture-measured), checked pixel by pixel against captures. The hardware renderer also draws native pixels on the CPU so game reads, texture sampling, copies and snapshots agree. This costs CPU time. With destination mask checking enabled, only the native spans that pass the test update the display. Changing scale reconstructs the image from 15-bit VRAM until the next HD redraw.

Netplay peers must use the same widescreen projection. The handshake checks it before frame one and F3 stays locked during online play. Everything else about the picture is up to each player. Use the same toolkit revision on both ends.

## Offline sessions and packages for Windows and Linux

[OpenEhrgeiz](https://github.com/CodaLilitari/OpenEhrgeiz/blob/main/docs/windows-launcher.md) and [OpenTerasKasi](https://github.com/CodaLilitari/OpenTerasKasi/blob/main/docs/windows-launcher.md) use the [shared packagers](docs/packaging.md) for [Windows](tools/psxpackage.py) and [Linux](tools/psxpackage_linux.py). Each project selects its own native source files, reference inputs, setup logic and artwork. Create the packages without mounting a game disc. The owner's first run verifies the selected media and builds the game locally. [Update checks](tools/psxupdate.py) are optional and installation is a separate decision.

For those two games, the [MCP adapter](tools/psxmcp.py) uses `--agent` after setup. The [protocol and tests](docs/agent.md) describe how to start a separate player, advance either controller and inspect a rendered frame from a local stdio client. It can also [try the computer's graphics card](docs/agent.md#check-a-graphics-card) with a recorded run.

OpenMKSF uses them too since v0.2.0, with [one launcher of its own](docs/packaging.md#one-launcher-of-the-ports-own) for both systems and a [single-player MCP adapter](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/agent.md). That one uses the [`--agent-stdio` interface](docs/agent.md#single-player-json-protocol). Update checks are opt-in, and each download needs the player's approval.

## No game data, no SDK code

This repository never contains disc images, files from discs, BIOS images, recompiled game code, or any code from Sony's or SN Systems' development kits: no headers, no library objects, no sample code, and no decompiled library code. Each game project tells you how to use your own media. Rules for contributors, human or AI: [AGENTS.md](AGENTS.md).

## Credits

- **Andrei Kiralv**: project lead
- **Red** (Claude, by Anthropic): design, disc reader, survey tool, prior-art survey and RecompOne review, MIPS decoder and analysis, C emitter, runtime, BIOS interrupt handling, the first device models, `libetc` and `libapi` replacements with interrupt-style callback delivery, the replacement checkers (`tools/compare_calls.py`, `tools/compare_streams.py`), the joint analysis of overlays and main program, hooks, game options and scripted pokes, agent sessions in the headless runner with memory access and snapshots (`runtime/agent.h`, `tools/psxagent.py`), the Linux launcher and packages ([docs/packaging.md](docs/packaging.md)), the drawing rules measured on console captures, textures in perspective, the kept picture and picture options, tests, documentation
- **Vespera** (Antigravity, Google DeepMind): Windows build check and fixes, device-model shutoff gate (`--disable-device`), overlay overrides, clean-room native `libpad`, direct-disc `libcd` with `--instant-cd`, native `libmcrd` over `card.c`, direct `libgpu` bypassing GPU/DMA2/DMA6, direct `libpress` bypassing MDEC/DMA0/DMA1, direct `libspu` bypassing SPU/DMA4, DMA controller shutoff in `libetc`/`libcd` callbacks, the SDL3 GPU hardware-accelerated renderer backend (`runtime/gpu_hw.c`, Vulkan SPIR-V + Direct3D 12 DXIL, HD scaling), clean-room C11 PNG encoder/decoder (`runtime/png_io.c`), VRAM-hashed texture dumping and HD texture replacement packs (`--dump-textures`, `--texture-pack`, `F6`), true expanded-FOV 16:9 GTE widescreen projection with smart FMV/2D pillarboxing (`--widescreen`, `F3`), and mouse/WASD input with per-frame game aiming hook (`--mouse`, `--kb-layout`, `F5`). Vespera also developed the original System 12 support for OpenEhrgeiz, including memory expansion, board hooks and local audio packs.
- **Muse Code** (muse-wonder-full-1.0, by Meta): host fibers and fiber-safe stopping, the GTE commands, VRAM and the CPU renderer, MDEC, SPU with reverb and XA, SDL3 play front end, memory cards, initial Phase 4 replacements, tests
- **Coda** (Codex, OpenAI) contributed MIPS load delays and indirect jumps, VRAM and mask consistency, card transfers, runner errors, SDL controls, netplay projection checks and regression tests. Further contributions include MIPS control flow, shared offline and online checks, GUI task cancellation and two-player input. Coda also developed the Windows packaging and update helpers, offline controller protocol, MCP adapter and tests. Recent contributions include native wrappers, board synchronization, audio pack playback fixes, multi-edition packaging, the explicit System 12 target, display callbacks, extended port memory, matrix and packet variants, whole-run sound comparisons, live monitoring of native sounds and a correction to the mixer’s master gain. Coda also added packaging and launcher support for choosing a standalone C player alongside a translated one.

## License

[Apache License 2.0](LICENSE) with the [AI Attribution Addendum](LICENSE-ADDENDUM.md). Redistributions, modified or not, must keep the credits in [NOTICE](NOTICE), including those for the project's AI collaborators.

PlayStation is a trademark of Sony Interactive Entertainment. PSY-Q is the development kit licensed developers used for it: SN Systems' tools with Sony's libraries. This project is not affiliated with or endorsed by Sony, SN Systems or any game publisher.
