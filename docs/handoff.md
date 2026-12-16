# Handoff, December 2026

## Why this repository exists

On 15 December 2026 Andrei asked whether recomps existed of *Mortal Kombat Mythologies*, *Shaolin Monks* or *Special Forces*. *Mythologies* has one (MythologyKombat, on PSXRecomp), *Shaolin Monks* has two (OpenShao from the Xbox version, MKSM from the PlayStation 2 version), and *Special Forces* had none. He chose *Special Forces*, and asked for the same path as OpenDemolition: the same Git and project setup, "not a glorified emulation", and, if nobody has built a true replacement of the PlayStation libraries the way katana-recomp replaces the Dreamcast's, to start that too. Nobody has (see [prior-art.md](prior-art.md)), so this is it.

## Where things stand

- **Day one.** The rules ([AGENTS.md](../AGENTS.md)), the design ([architecture.md](architecture.md)), the survey of what exists ([prior-art.md](prior-art.md)) and the [roadmap](roadmap.md) are written.
- `tools/psxdisc.py` reads the first game's disc and matches the redump-style CRC32 that circulates for it (`fb8acac5`).
- `tools/psxscan.py` surveys its executable in about a fifth of a second: 70.4% of the text reached as code, 1,858 function starts, 57 BIOS call stubs, 67 functions touching I/O registers, and the library boundary (159 library functions called from game code). The figures are OpenMKSF's, in its `docs/disc-notes.md`.
- Tests: `python -B -m unittest discover tests` (synthetic disc and code, standard library only).
- Nothing is recompiled yet, and there is no runtime.

## Open threads, roughly in order

1. **Andrei's decision on reference behaviour** ([architecture.md](architecture.md#reference-behaviour-an-open-question)): an emulator run outside the project (Red's recommendation) or an in-repo baseline of device models (katana-recomp's way). Until he decides, write no device model.
2. **The decoder and discovery as a module** (`recomp/mips/`), with a test per opcode, then the C emitter.
3. **Library identification for the first game**: name the 159 boundary functions by behaviour, starting with libetc, libcd and libgpu, and record the names in OpenMKSF's symbol map.
4. **A second PSY-Q game surveyed**, to start the signature sets and to see what stays the same between library versions.

## Gotchas

- In a PS-X EXE everything (code, data, strings, tables) is in the one text segment; only control flow tells code from data. Counting opcodes over the whole segment counts data as code.
- The libraries keep most register addresses in variables, so a scan for `lui 0x1F80` alone finds almost nothing (4 functions in *Special Forces*); the variables find 67.
- `extract` writes files with Form 2 sectors (movies, XA audio) as raw sectors, not as their nominal size.

## Housekeeping

- Commits as `Claude <noreply@anthropic.com>` for Red, as in katana-recomp.
- Keep `README.md`, this handoff and `NOTICE` in step when something lands.
