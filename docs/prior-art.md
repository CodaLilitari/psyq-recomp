# Prior art

Red surveyed what exists on 15 December 2026, when Andrei asked whether there are better decompilers to learn from, and whether anyone has done a true replacement of the PlayStation libraries the way katana-recomp does for the Dreamcast. Licences were read from each repository's own licence file that day.

## The three ways people bring PlayStation games to PC

PsyZ's README draws the distinction well (paraphrased):

- **Emulator:** runs the original binary, PSY-Q included, over an official BIOS and emulated GPU, SPU and CD-ROM.
- **Recomp:** translates the MIPS code to C ahead of time and replaces the BIOS at a high level, but every register access still goes to emulated chips, and the recompiled PSY-Q still sits between the game and them.
- **Source port:** compiles the game's *decompiled* source against a native replacement of PSY-Q. No BIOS, no registers, no emulated chips.

psyq-recomp is a fourth combination that nobody we found has built: **recompile the game's code, and replace PSY-Q at the functions the game calls**, without decompiling the game first and without emulated chips. katana-recomp is the same design for the Dreamcast.

## Replacements of PSY-Q (source level)

| Project | What it is | Licence | What we take from it |
| --- | --- | --- | --- |
| [PsyCross](https://github.com/OpenDriver2/PsyCross) (OpenDriver2) | A reimplementation of the PSY-Q API (libgpu, libgte, libspu, libcd and more) on SDL2, OpenGL and OpenAL, with a software GTE and PGXP-Z for precise vertices. It grew from Gh0stBlade's TOMB5 HLE layer, and REDRIVER2 runs on it. | MIT | The closest thing to our replacements, but it expects source code with native pointers. Its handling of primitives, ordering tables and SPU ADPCM is the best reference for our libgpu and libspu work. Check where any header came from before vendoring it. |
| [PsyZ](https://github.com/Xeeynamo/psyz) | A drop-in PSY-Q replacement for decompiled games, on many platforms, with an optional GPU and SPU emulation layer behind emulated registers. | MIT, but its `decomp/` directory is decompiled PSY-Q | Its porting guide and backends are worth reading. **Never take anything from `decomp/`**: decompiled Sony code breaks our clean room. |

## Recompilers (game code to C)

| Project | What it is | Licence | What we take from it |
| --- | --- | --- | --- |
| [PSXRecomp](https://github.com/mstan/psxrecomp) (R.A.I.D. community) | Static recompiler with a hardware-accurate runtime; the recompiled BIOS (OpenBIOS or retail) is the kernel, with an optional thin HLE tier. Used by MythologyKombat (*Mortal Kombat Mythologies*) and *Bloody Roar II Recompiled*. | PolyForm Noncommercial 1.0.0 | Nothing: not open source, and the opposite design. Its overlay capture and caching show the overlay problem is real. |
| [PS1Recomp](https://github.com/PS1Recomp/ps1-recomp) | MIPS to C++ static recompiler. BIOS calls handled at a high level, a few PSY-Q functions intercepted (VSync, DrawSync, DrawOTag and others), with GPU, SPU, CD-ROM, DMA and MDEC models underneath. | GPL-3.0 | No code. Its documentation is the nearest published design to ours, and it shows that intercepting PSY-Q at function level is workable in a recompiled game. |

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

1. Write the recompiler ourselves (Apache-2.0). Neither public recompiler can be used, one for its licence and the other for its licence and design.
2. Write the replacements ourselves, using PsyCross (MIT) as the behavioural reference for libgpu and libspu. Unlike PsyCross, ours read and write the game's memory through guest addresses, because the game is recompiled rather than recompiled from source.
3. Build signature sets for identification from observed game binaries. Several PSY-Q games of different library versions will tell us which functions stay the same.
