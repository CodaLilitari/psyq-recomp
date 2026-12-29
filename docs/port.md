# A port: the game's own code in C

A recompiled game runs, but nobody can read it. This page is about the step after: writing each of the game's own functions in C, one at a time, until nothing recompiled is left. The game stays playable all the way, and every function is compared with the one it replaces.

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

**The builds** take the C with `psxrecomp.py --port FOLDER`. What a game's own functions cost in virtual time falls away with them: code in C takes no time, but for a little at each call of something that is not in C, so that a loop that asks a native function again and again gets somewhere. Interrupts come at those calls and in `port_wait`, nowhere else.

## The libraries

Whatever of Sony's libraries reaches a device is native before a port begins ([architecture](architecture.md#2-psy-q-libraries-replaced)). What is left only calculates, or writes into memory: sines and roots, matrices, the GTE's settings, the heads of polygons, and a movie's frames, unpacked for the MDEC. [psyq.h](../runtime/psyq.h) has these in C, for every port to call. A port's own file gives them the names that its headers have, one line each, and the recompiled code calls them too from then on:

```c
int32_t rsin(int32_t angle) { return psyq_rsin(angle); }
```

- **They are the library's to the last bit**, the numbers and what is left in the GTE, for every input that does not stop the library. A game's positions and decisions hang on them. Where the library stops the program, as with a division by 0, the comment in psyq.h says what these do.
- **They were written from outside.** The recompiled functions were called with chosen arguments until a rule gave the same: every one of the 2³² numbers for sines, cosines and roots, and hundreds of thousands to millions of vectors, matrices and surfaces for the others. The tables that the library has are calculated. Only the codes in a movie's frames are listed, from psx-spx: they are MPEG-1's. All 10,933 frames of the game's movies come out the same, and 90,000 made of random bits.
- **[test_psyq.py](../tests/test_psyq.py)** keeps it that way without a game. Its checksums are the library's own, those of *Special Forces* (SLUS_008.24). Another game may have another version. [psyq_probe.c](../tests/psyq_probe.c) says how to print that one's.
- **Not all functions are there**, only those that a port has needed so far. The next ones are written the same way ([AGENTS.md](../AGENTS.md#how-a-replacement-is-written)).

## The tools

`python3 -B tools/GAME_port.py COMMAND`. What they make from the game stays in a work folder outside of the checkout.

| | |
| --- | --- |
| `read FUNCTION` | Shows a function as short pseudo-code, with the names of the headers. To read, never to commit. |
| `list`, `uses`, `fields` | What is there and who calls it; who reads or writes an address; which offsets from a pointer are used, how wide |
| `capture` | Plays all recorded runs and keeps calls of every function |
| `check` | Compares the C with the original on those calls, and on many that are made from them |
| `runs` | Plays whole recorded runs with the C and without it, and compares all the game does to the outside |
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

**Changing.** Then it changes something that the function gets, a word that it reads, an argument, an answer of a native function, and compares again. If the original goes through a new part of its code then, the change is kept to build on. That gets into corners that no recorded run has been in. Values are taken from what the function compares with, addresses only become other addresses of the same type, and a comment behind a prototype (`frames: 0 to 1000`) keeps numbers within what the callers can give, or an address at the only one there is (`room: 0x801136c8 to 0x801136c8`). A function that no run calls is given arguments that others were called with, in the memory of that moment.

Where no change gets by itself, one can say how things should be: `check FUNCTION --with 'g_player->mode = 2' --with 'a0->health = 0'`, with the names of the headers and of the parameters. `read FUNCTION --missing` shows whether that led to the part in question. A line `CHECK_WITH(FUNCTION, "g_player->mode=2", "a0->health=0")` in front of the C keeps such a state, and `check` tries it every time. With `CHECK_ONLY_WITH` it tries nothing else, for a function that makes no sense without: a library that cuts a thing into a number of pieces, say, when the number is still 0.

**What does not count.** The stack, and time. Parts of a structure whose name begins with `pad`. What the project's `port/allowed.c` names, with the reason; there it can also say what never changes in the game, which other places serve as a stack, and which functions never come back ([port.h](../runtime/port.h)). And what the original itself only has by chance: if the two differ, the original runs once more, with other values in the unused part of the stack and in registers that nobody has set. What differs then as well is left out, and `check` says which words those are. C sets such a word to 0.

A difference is shown with the change that led to it and the way the original took:

```
heap_give  8001a31c: DIFFERENT; 110 comparisons, 8 of them captured calls; 12 of 12 blocks
    call 9, frame 6739, with 80150bc8 8015ebb0 80115468 00000008:
      by native call 1: g_blocks[2].bytes (80104e78): 8015f1b8 in the original, 3 in ours
      changed for this trial: g_free_blocks.next (800b4d24) is 3
      the original went 1a31c 1a330 1a33c 1a344 1a360 1a370 1a3a0
```

**What it does not show.** A function that no recorded run calls is only compared with calls that somebody made up. `NOT COMPARED` means that not even one of those made sense to the original, and `read --missing` marks parts of a function that no comparison went through. A function that waits for an interrupt cannot be compared alone. For that there are whole runs.

## Whole runs

`runs` plays a recorded run twice, with the C and without it, and notes every call of a native function with what it is given, and all of video memory whenever a new picture is shown ([follow.c](../tools/port/follow.c)). Both have to be the same to the last one.

The two take different time, since C costs none, and then a game does other things. So in these builds only native functions take time, always the same for a call. Interrupts come at the same moments then, whatever the code in between is made of.

## Getting a game started

1. The game has to run natively up to its library boundary, with recorded runs that show much of it.
2. A script like OpenMKSF's: where the game's own code is, the overlays, the recorded runs as arguments of the headless runner, native functions during which the rest of the game goes on (a switch to another process), and the one that shows a picture.
3. `port/library.h` with prototypes of the library functions the game calls. The names of parameters and the sizes of what they lead to are what the comparison goes by. And `port/library.c`, which calls [psyq.h](../runtime/psyq.h) for those that need no device.
4. In `psx_game_init`: `port_cpu = c;`

[The tests](../tests/test_port.py) do all of that with a small game that they assemble themselves.
