# Prior art

Red surveyed what exists on 15 December 2026, when Andrei asked whether there are better decompilers to learn from, and whether anyone has done a true replacement of the PlayStation libraries the way katana-recomp does for the Dreamcast. The first pass missed RecompOne; it was added the same evening, after Andrei asked about permissive recompilers. Licences were read from each repository's own licence file that day.

## The ways people bring PlayStation games to PC

PsyZ's README draws the main distinction well (paraphrased):

- **Emulator:** runs the original binary, PSY-Q included, over an official BIOS and emulated GPU, SPU and CD-ROM.
- **Recomp:** translates the MIPS code to C ahead of time and replaces the BIOS at a high level, but register accesses still go to emulated chips, and the recompiled PSY-Q still sits between the game and them. PS1Recomp and RecompOne go a step further and answer some PSY-Q functions natively, with the chip models still underneath as the main path.
- **Source port:** compiles the game's *decompiled* source against a native replacement of PSY-Q. No BIOS, no registers, no emulated chips.

psyq-recomp aims at a combination nobody we found has as its end state: **recompile the game's code, replace PSY-Q at the functions the game calls, and switch the device models off** once each family is replaced. The models stay as the baseline the replacements are checked against. katana-recomp is the same design for the Dreamcast.

## Replacements of PSY-Q (source level)

| Project | What it is | Licence | What we take from it |
| --- | --- | --- | --- |
| [PsyCross](https://github.com/OpenDriver2/PsyCross) (OpenDriver2) | A reimplementation of the PSY-Q API (libgpu, libgte, libspu, libcd and more) on SDL2, OpenGL and OpenAL, with a software GTE and PGXP-Z for precise vertices. It grew from Gh0stBlade's TOMB5 HLE layer, and REDRIVER2 runs on it. | MIT | The closest thing to our replacements, but it expects source code with native pointers. Its handling of primitives, ordering tables and SPU ADPCM is a good reference for our libgpu and libspu work. Check where any header came from before vendoring it. |
| [PsyZ](https://github.com/Xeeynamo/psyz) | A drop-in PSY-Q replacement for decompiled games, on many platforms, with an optional GPU and SPU emulation layer behind emulated registers. | MIT, but its `decomp/` directory is decompiled PSY-Q | Its porting guide and backends are worth reading. **Never take anything from `decomp/`**: decompiled Sony code breaks our clean room. |

## Recompilers (game code to C or C#)

| Project | What it is | Licence | What we take from it |
| --- | --- | --- | --- |
| [RecompOne](https://github.com/flafmg/RecompOne) (Flaffy) | Recompiles PlayStation executables to C# (.NET). Its runtime answers BIOS calls natively and models registers, GPU commands, the CD drive, SPU, MDEC, timers and the controller port, with no BIOS image. A signature matcher finds PSY-Q functions, and some are answered natively (`DrawOTag`, several libcd calls). It also has texture and audio replacement, PGXP-style vertices and input recording. GTTeancum's PlayStation *Demolition* recomp runs on it. | MIT, with exceptions below | The nearest working design to ours, baseline included. A design reference, and a source file by file after review ([below](#recompone-file-by-file)). |
| [PSXRecomp](https://github.com/mstan/psxrecomp) (R.A.I.D. community) | Static recompiler with a hardware-accurate runtime; the recompiled BIOS (OpenBIOS or retail) is the kernel, with an optional thin HLE tier. Used by MythologyKombat (*Mortal Kombat Mythologies*), *Bloody Roar II Recompiled* and others. The novapowers0, RetroPortingToolKit and SamSteProjects copies carry the same licence. | PolyForm Noncommercial 1.0.0 | Nothing: not open source. Its overlay capture and caching show the overlay problem is real. |
| [PS1Recomp](https://github.com/PS1Recomp/ps1-recomp) | MIPS to C++ static recompiler. BIOS calls handled at a high level, a few PSY-Q functions intercepted (VSync, DrawSync, DrawOTag and others), with GPU, SPU, CD-ROM, DMA and MDEC models underneath. | GPL-3.0 | No code. Its documentation shows that intercepting PSY-Q at function level is workable in a recompiled game. |

### RecompOne, file by file

RecompOne's licence file is MIT (copyright 2026 flaffy), but three things in the repository are not ours to take. Red checked on 15 December 2026, at commit history up to 7 December (184 commits, 160 of them by flafmg or flaffy):

- **`RecompOne.Recompiler/AutoConfigure/signatures/psyq.json`** (16 MB) holds 2,949 PSY-Q functions in 9,674 variants as instruction words: 1,104,010 words, of which 119,806 have masked digits. The other 89% are the libraries' machine code as shipped. That is SDK code; we build our own masked signatures from game binaries instead.
- **DuckStation.** `RecompOne.Runtime/Hardware/Spu.cs` marks its reverb registers "copied from duckstation", and the reverb code built on them goes with it. `RecompOne.Runtime/Gpu/Gpu.cs` says the poly-line termination was got right by following DuckStation, as does commit `0916f49`. DuckStation's licence is not compatible with MIT or Apache-2.0, so those parts are out.
- **UI assets.** `RecompOne.UI/Assets/Controllers/License.txt` credits the controller art to PCSX2 under GPL-3.0. We have no use for RecompOne's UI anyway.

Everything else credits only psx-spx, PCSX-Redux's RAM map (an idea, for a debug panel) and N64Recomp (an idea, for jump tables). That is not proof of clean provenance. Before any file is ported, read it against psx-spx and record the review here (file, commit, verdict). Ported files keep RecompOne's MIT notice, in the file and in `NOTICE`. Its runtime is C# and ours is C11, so porting means rewriting anyway; the value is in the design and the hard-won details.

| File | Commit | Verdict |
| --- | --- | --- |
| (none reviewed yet) | | |

## Decompilations and the ports built on them

| Project | Notes | Licence |
| --- | --- | --- |
| [REDRIVER2](https://github.com/OpenDriver2/REDRIVER2) | *Driver 2*, decompiled to C and ported on PsyCross; runs on Windows, Linux and the web. | MIT |
| [sotn-decomp](https://github.com/Xeeynamo/sotn-decomp) | Matching decompilation of *Castlevania: Symphony of the Night*; uses splat and asm-differ; holds a decompiled psxsdk. | AGPL-3.0 |
| Others found, licences not checked | *Destruction Derby 2* portable C port, rood-boi (*Vagrant Story* on the rood-reverse decomp), c1 (*Crash Bandicoot*), KAIN2 with Gh0stBlade's porting layer. | |

## Decompilation tooling (for the later matching track)

The matching decompilations above use splat (splitting and disassembly), asm-differ and decomp.me (comparing against the original), and m2c (a first C draft from MIPS). We would use them as tools for a separate decompilation repository, as OpenDemolition plans, not vendor them here. Their licences were not checked.

## Documentation

- **psx-spx** (Martin Korth's nocash PlayStation specification, with Nicolas Noble's updated version): the hardware reference. I/O map, GPU commands, GTE, CD-ROM, SPU, MDEC, BIOS function tables and file formats. Every tool here cites it.
- **PSn00bSDK** ([Lameguy64](https://github.com/Lameguy64/PSn00bSDK)): an open SDK for writing new PlayStation software. Its core is MPL-2.0. Its libraries follow PSY-Q's naming in places but are their own code for real hardware; it documents the hardware through working code, so it is a reference, not a source.

## What this means for psyq-recomp

1. Write the recompiler ourselves, in Python emitting C11 as katana-recomp does. PSXRecomp and PS1Recomp cannot be used for their licences; RecompOne emits C# and its runtime is C#.
2. Build the baseline's device models from psx-spx, with RecompOne as the design reference and, file by file after review, a source.
3. Write the replacements ourselves, with PsyCross and RecompOne's native PSY-Q functions as behavioural references. Ours read and write the game's memory through guest addresses.
4. Build signature sets for identification from observed game binaries, never from library dumps.
5. Bring katana-recomp's console-independent front end across (window, controls, texture packs, save states, mixer): it is our own code.
