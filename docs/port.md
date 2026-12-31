# A port: the game's own code in C

A recompiled game runs, but nobody can read it. This page is about the step after: writing each of the game's own functions in C, one at a time, until nothing recompiled is left. The game stays playable all the way, and every function is compared with the one it replaces.

*Mortal Kombat: Special Forces* was the first to go all the way, on 29 December 2026: 1,855 functions of its own, 121,000 instructions, and 53 of the libraries. It is built [without a disc](#all-of-it-in-c) now.

The idea is that of [katana-recomp's port](https://github.com/CodaLilitari/katana-recomp/blob/main/docs/port.md), which OpenDemolition and OpenMKGold went through. The tools here are other ones, since PlayStation games gave the chance to do two things differently: the C looks like a program of its own, without registers or addresses in it, and a function is compared outside of the running game, thousands of times in a second. [OpenMKSF](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/port.md) uses them.

```c
/* Whether anybody else is so near that he could be hit */
int32_t somebody_near(const struct character *who, int32_t reach) {
    for (struct character *other = AT(struct character, g_characters.next); other; other = AT(struct character, other->next))
        if (other != who && other->health > 0 && distance(&who->place, &other->place) < reach) return 1;
    return 0;
}
```

## How it fits together

The game's project has a folder `port/` with headers and C files, and a small script that tells the tools about the game ([OpenMKSF's](https://github.com/CodaLilitari/OpenMKSF/blob/main/tools/mksf_port.py)).

**The headers** say what is known of the game, in a form that both the compiler and the tools read:

```c
/* 80019e2c */ void *heap_allocate(int32_t bytes);              // bytes: 0 to 200000
DATA(800b4c0c, REF(struct process) g_running)
GONE(800166cc, "gives the address at which a process goes on after its sleep")

struct free_block {
    union {
        SIZE(8)
        FIELD(0x00, uint32_t bytes)
        FIELD(0x04, REF(struct free_block) next)
    };
};
```

A prototype with an address belongs to the game's function there. As soon as a `.c` file defines it, everybody calls the C, the recompiled code as well. Until then C that calls it gets to the recompiled one, and does not have to know. [glue.py](../tools/port/glue.py) writes what is needed in between, and checks each offset and size as the C is compiled.

**The C** works on the game's data where the game keeps it, in the console's memory. There an address is a number of 32 bits, a `ref`; `AT(struct process, r)` makes a pointer of it and `ADDRESS(p)` a number of the pointer. [port.h](../runtime/port.h) has everything the C can use: data by name, calls through a pointer, the GTE.

`AT`, `port_ram` and `ADDRESS` follow the current RAM size. With 2 MiB, `0x80210010` aliases `0x80010010`. With 4 MiB enabled, the two addresses are distinct. The call comparison uses a retail 2 MiB image and accepts stacks in any of its four cached mirrors. [test_port_memory.py](../tests/test_port_memory.py) exercises the switch and [test_port.py](../tests/test_port.py) places a stack in the highest mirror.

**The builds** take the C with `psxrecomp.py --port FOLDER`. What a game's own functions cost in virtual time falls away with them: code in C takes no time, but for a little at each call of something that is not in C, so that a loop that asks a native function again and again gets somewhere. Interrupts come at those calls and in `port_wait`, nowhere else. A loop that gives up after so many questions needs fewer here than on the console: `TRIES(0xc0000, 0x18000)` has the original's number where the two are compared, and the other one in the player.

**What a project adds to its game**, such as bodies that stay, is called from the game's C. As long as the function in question was recompiled, a hook on its address did that. Once it is in C the hook is gone, since C that calls it does not come by there. [OpenMKSF](https://github.com/CodaLilitari/OpenMKSF/blob/main/port/extras.h) keeps such calls together in one header, with empty functions behind them for the comparison with the original, where nothing may be added.

## The libraries

Whatever of Sony's libraries reaches a device is native before a port begins ([architecture](architecture.md#2-psy-q-libraries-replaced)). What is left only calculates, or writes into memory: sines and roots, matrices, the GTE's settings, the heads of polygons, and a movie's frames, unpacked for the MDEC. [psyq.h](../runtime/psyq.h) has these in C, for every port to call. A port's own file gives them the names that its headers have, one line each, and the recompiled code calls them too from then on:

```c
int32_t rsin(int32_t angle) { return psyq_rsin(angle); }
```

- **They are the library's to the last bit**, the numbers and what is left in the GTE, for every input that does not stop the library. A game's positions and decisions hang on them. Where the library stops the program, as with a division by 0, the comment in psyq.h says what these do.
- **They were written from outside.** The recompiled functions were called with chosen arguments until a rule gave the same: every one of the 2³² numbers for sines, cosines and roots, and hundreds of thousands to millions of vectors, matrices and surfaces for the others. The tables that the library has are calculated. Only the codes in a movie's frames are listed, from psx-spx: they are MPEG-1's. All 10,933 frames of the game's movies come out the same, and 90,000 made of random bits.
- **[test_psyq.py](../tests/test_psyq.py)** keeps it that way without a game. Its checksums are the library's own, those of *Special Forces* (SLUS_008.24). Another game may have another version. [psyq_probe.c](../tests/psyq_probe.c) says how to print that one's.
- **Not all functions are there**, only those that a port has needed so far. The next ones are written the same way ([AGENTS.md](../AGENTS.md#how-a-replacement-is-written)).

### Polygon setup through pointers

The US game selects its packet initializer from a table at `800760c8`. We called the eight targets
from `8006df24` to `8006dfb0` on prefilled packets. Only the length byte at offset 3 and command byte
at 7 changed. [The polygon probe](../tests/test_psyq.py) checks every byte for all eight combinations
of triangle or quad, texture and shading. See [PSX-SPX polygon commands](https://psx-spx.consoledev.net/graphicsprocessingunitgpu/).

### Pads, cards and still images

The US edition of *Masters of Teräs Käsi* uses two controller interfaces during startup. The legacy one
takes an address for the button word. The other takes two buffer addresses with independent lengths.
The port supplies these addresses in game memory. See [the BIOS function summary](https://psx-spx.consoledev.net/kernelbios/)
and [psyq_api.c](../runtime/psyq_api.c). At the call boundaries for `8006cb24`, `8006c9f4`, `8006ca5c`,
`80075d54`, `80075da8` and `80075d0c`, we recorded the order of system calls, table inquiries and pad or
card operations. The host BIOS owns the handlers. It needs no firmware patches. The synthetic
`pads` probe in [test_psyq.py](../tests/test_psyq.py) also checks a stop, unequal lengths and slot two.

For the stills, [psyq_press.c](../runtime/psyq_press.c) has two endings for the same
[BS bitstream](https://psx-spx.consoledev.net/cdromfileformats/). The default fills to the requested
transfer count. On `SLUS_005.62`, calling `8006bd40` on synthetic one- and six-block inputs produced
a whole final word and a further 32 words of end markers, even when we varied the transfer count
from 1 to 128. Use `psyq_dec_dct_vlc_block` for that convention. The `padding` probe checks both an
odd and an even code count. Neither convention changes the header that the video device receives.

### Selecting a rotation convention

The US `SLUS_005.62` black-box comparisons exposed a second convention in the matrix functions. A quarter turn is reflected around entry 1023 there. The `psyq_rot_matrix_1023`, `psyq_rot_matrix_zyx_1023` and `psyq_rot_axis_1023` entry points keep that choice local to the game. The previous functions and standalone sine and cosine retain their existing results. [The small library test](../tests/test_psyq.py) covers this version, including axis order, local and world scaling, matrix registers, and textured packets with and without a window. Its [probe](../tests/psyq_probe.c) uses synthetic inputs.

## The tools

`python3 -B tools/GAME_port.py COMMAND`. What they make from the game stays in a work folder outside of the checkout.

| | |
| --- | --- |
| `read FUNCTION` | Shows a function as short pseudo-code, with the names of the headers. To read, never to commit. |
| `list`, `uses`, `fields` | What is there and who calls it; who reads or writes an address; which offsets from a pointer are used, how wide |
| `capture` | Plays all recorded runs and keeps calls of every function |
| `check` | Compares the C with the original on those calls, and on many that are made from them |
| `runs` | Plays whole recorded runs with the C and without it, and compares all the game does to the outside |
| `check --run RUN --frames FIRST-LAST` | Compares every call in some frames of such a run: finds the function that makes it differ |
| `seen` | Which functions the recorded runs call, and what another run would add |
| `coverage` | How much is done |

They need Linux with GCC or Clang and GNU ld. WSL is fine.

## How a function is checked

**Capturing.** [capture.c](../tools/port/capture.c) is the headless runner with the original game in it. For some of the calls of each function it writes down everything the function gets from outside: its arguments, each word of memory at the moment when the function reads it for the first time, and what the native functions it calls give back. It also keeps the whole memory, every few hundred frames. Of some 84,000 calls in the 23 recorded runs of *Mortal Kombat: Special Forces*, 8,762 are kept: those that go through parts of a function that no other one does, and a few more of each.

**Comparing.** [check.c](../tools/port/check.c) has the original and the C in one program and lets both run such a call, one after the other. Whenever either calls a native function, and at the end, these have to be the same:

- every word of memory that either of them has changed,
- which native function it is and what it is given. A pointer may lead to somewhere else if the same is there: C has its variables on the host's stack.
- the result, if the prototype has one or a caller of the original reads it,
- those of the GTE's registers that somebody reads later, before anything else has set them.

**Changing.** Then it changes something that the function gets, a word that it reads, an argument, an answer of a native function, and compares again. If the original goes through a new part of its code then, the change is kept to build on. That gets into corners that no recorded run has been in. Values are taken from what the function compares with, addresses only become other addresses of the same type, and a comment behind a prototype (`frames: 0 to 1000`) keeps numbers within what the callers can give, or an address at the only one there is (`room: 0x801136c8 to 0x801136c8`). Behind the game's data it does the same (`DATA(800b530e, int16_t g_options_choice)  // 0 to 4`). What `rand` gives stays between 0 and 32,767. A function that no run calls is given arguments that others were called with, in the memory of that moment.

That memory is from between two frames. Some things are otherwise while the game's functions run, and the project's script says what (`usual`, in the words of `--with` below): that a process is running, say. Without that, whatever sleeps would find a fault, and nothing behind its first sleep would ever be compared in a call that is made up.

Where no change gets by itself, one can say how things should be: `check FUNCTION --with 'g_player->mode = 2' --with 'a0->health = 0'`, with the names of the headers and of the parameters. `read FUNCTION --missing` shows whether that led to the part in question. A line `CHECK_WITH(FUNCTION, "g_player->mode=2", "a0->health=0")` in front of the C keeps such a state, and `check` tries it every time. With `CHECK_ONLY_WITH` it tries nothing else, for a function that makes no sense without: a library that cuts a thing into a number of pieces, say, when the number is still 0. And `CHECK_CAPTURED(FUNCTION, "why")` leaves out the calls with other functions' arguments: for one that reads a file by its name, when no file has the name that somebody else was given.

**What does not count.** The stack, and time. Parts of a structure whose name begins with `pad`. What the project's `port/allowed.c` names, with the reason; there it can also say what never changes in the game, which other places serve as a stack, and which functions never come back ([port.h](../runtime/port.h)). And what the original itself only has by chance: if the two differ, the original runs once more, with other values in the unused part of the stack and in registers that nobody has set. The same goes for memory that the game has just given out. What differs then as well is left out, and `check` says which words those are. C sets such a word to 0. If something is made up and the original even goes another way with other leftovers, there is nothing to compare with: such trials are left out as well, and `check` says how many.

A difference is shown with the change that led to it and the way the original took:

```
heap_give  8001a31c: DIFFERENT; 110 comparisons, 8 of them captured calls; 12 of 12 blocks
    call 9, frame 6739, with 80150bc8 8015ebb0 80115468 00000008:
      by native call 1: g_blocks[2].bytes (80104e78): 8015f1b8 in the original, 3 in ours
      changed for this trial: g_free_blocks.next (800b4d24) is 3
      the original went 1a31c 1a330 1a33c 1a344 1a360 1a370 1a3a0
```

If every captured call comes out the same, `check` says that the function is `DIFFERENT in calls that are made up`. That is often a mistake that no run has met yet. Sometimes it is a state that cannot be, such as a level that is half there. Limits, `usual` and the project's `allowed.c` keep most of those away, but another seed (`-s`) can always find a new one.

**What it does not show.** A function that no recorded run calls is only compared with calls that somebody made up. `NOT COMPARED` means that not even one of those made sense to the original, and `read --missing` marks parts of a function that no comparison went through. A function that waits for an interrupt cannot be compared alone. For that there are whole runs.

## Whole runs

`runs` plays a recorded run twice, with the C and without it, and notes every call of a native function with what it is given, how often it is repeated, and how many random numbers were drawn; how the controllers' motors turn, and all of video memory whenever a new picture is shown ([follow.c](../tools/port/follow.c)). Both have to be the same to the last one. That shows what single calls cannot: that things come in the right order, that nothing is left out between them, and that what looked like chance was not.

The two would take different time, since C costs none, and then a game does other things. So in these builds only native functions take time, always the same for a call. Interrupts come at the same moments then, whatever the code in between is made of.

**What nobody has set** is the other thing that differs. The original finds in it what others have left on the stack, and C has no such stack. So in whole runs the original finds 0 there: in all of its own part of the stack as a function begins, and in memory that the game gives out (`gives_memory` in the script, `port_fresh` in the C). Where C has a better answer than 0, it says so, `UNSET(here->y)`, and has 0 only in whole runs.

Use `runs --sound` to compare the complete mixed WAV as well. Each side plays anew, including the reference, so a replaced user sound bank cannot reuse a previous recording. The command reports sample frames and SHA-256, removes its temporary recordings, and fails on an empty, missing or different recording. A match measures agreement. To show that a particular effect is audible, also check what the game actually submitted to the mixer.

For a native call with a selector inside a constant structure, a game may provide `port/allowed.c` with `port_ignores` as declared in [port.h](../runtime/port.h). Both programs use it. Keep the selector and every selected byte in the comparison. The remaining fields of a stack record can contain data the called routine never consults.

For fixed save locations that a routine shares with ordinary data at other times, guard `port_is_stack` with `port_visited(FUNCTION(name))` under `#ifdef SPY_REPLAY`. It checks for a basic block in the current original trial. Keep this exception as narrow as possible. For native transfers through a pointer, `port_looks_at` can supply the actual byte count from the first argument for output buffers too. The call checker keeps at most 4096 bytes per pointed argument. Use whole runs for larger transfers.

**When a run differs**, `runs` shows the first call that does, who makes it in each of the two, and with what:

```
play-sewers: DIFFERENT from frame 1169 on; 34057 native calls, 11611 in callbacks
  the game: native call 12472 is BIOS function A0:2F in frame 1169 in the original, BIOS function A0:2F in frame 1169 in ours; the one before it comes 1 times more often there
    the original: random_below < move_reaction_41 < character_choose_move < player_process, with 00000004 8014dda0 00000021 00000013
    ours: bios_rand < random_below < move_reaction_41 < character_choose_move < player_process, with 8013e85c 8014de28 00000001 00000001
```

Often the mistake is some frames older than that. `runs RUN --frame 1169` puts all calls of a frame side by side. And `check --run RUN --frames 1163-1167` captures each call of these frames, tens of thousands, and compares them all. What it finds is the function, or one that makes something of leftovers. The one above was found that way: an enemy who looks for a way round a corner, and a height that the original forgets.

## All of it in C

When all that the game calls is in C or native, nothing has to be recompiled any more, and nothing of the game is needed to build it:

```
python -B recomp/psxport.py PORT --out generated/ --config config/game.json --overlay level1.ovr=20596@0x80122600
```

[psxport.py](../recomp/psxport.py) writes what lies between the port and the runtime, from the headers alone. As long as something is missing it says what. `runs` takes the finished program as soon as there is one. For it the headers and the C have to say three things that the game's executable has said until then:

- **Which functions are the BIOS's**, by table and number: `/* 8008d59c A0:2F */ int32_t bios_rand(void);`
- **Which overlay has been loaded:** `port_overlay_loaded(name)`, called by the function that loads it. Recompiled code is recognised by its instructions, but here there are none.
- **How the program begins:** the few lines that the compiler puts before `main`, which clear the variables and set the stack. In C they are a function like the others, at the address where the console begins.

The game's data still comes from the player's disc, at run time: the executable is loaded for its tables and texts, and the overlays for theirs. A package can have the finished program in it then ([packaging](packaging.md)), and setup takes seconds.

## When the program fails

Recompiled code stops with a message before it does any harm. C is a program like any other: an address that is none, or a division by 0, ends it. The log then says where that was ([failure.h](../runtime/failure.h)). Here a pointer of *Special Forces*' sound driver was broken on purpose:

```
failure: no memory is at 0x1d
  in chip_track_stop+0x5a (player+0xc9e8a)
  from player+0x9f4c7
  from track_stop+0xb3 (player+0x114f63)
  ...
The game failed in chip_track_stop, in frame 8027: no memory is at 0x1d. Please report it with this log.
```

The names come from the port's headers, so a program without symbols has them as well. The last line is the one that a launcher shows. It works on Windows and Linux, also on the stacks that a game's own processes get. If the runtime stops the C, for example because something is missing, `called from` gives the same names.

## Getting a game started

1. The game has to run natively up to its library boundary, with recorded runs that show much of it.
2. A script like OpenMKSF's: where the game's own code is, the overlays, the recorded runs as arguments of the headless runner, native functions during which the rest of the game goes on (a switch to another process), and the one that shows a picture.
3. `port/library.h` with prototypes of the library functions the game calls. The names of parameters and the sizes of what they lead to are what the comparison goes by. And `port/library.c`, which calls [psyq.h](../runtime/psyq.h) for those that need no device.
4. In `psx_game_init`: `port_cpu = c;`
5. `gives_memory` in the script and `port_fresh` in the C, for the function that gives out memory. `usual` in the script, for what is so while the game's functions run and not between two frames.

[The tests](../tests/test_port.py) do all of that with a small game that they assemble themselves.
