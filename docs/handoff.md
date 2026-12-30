# Handoff, December 2026

## 29 December 2026

### The picture

On the main branch, after Preview 6. [OpenTerasKasi v0.4.0](https://github.com/CodaLilitari/OpenTerasKasi/releases/tag/v0.4.0) is the first release with it.

- **The picture follows a console now.** Both renderers decided in the middle of a pixel what it shows. A console does it at the upper left corner, rounds texels and colors to the nearest, and dithers before it blends. The rules were measured on captures and are tested against them ([architecture](architecture.md#the-picture-measured)). **A port that moves to this version has to look at its reference frames and record them again.** Cycles, sound and the other counters of OpenTerasKasi's eight recorded runs did not change.
- **Cinema movies keep their shape.** A movie of 128 lines was stretched over the whole window in 4:3 and in widescreen ([architecture](architecture.md#4-what-exists)).
- **Ports can do more with a triangle** ([presentation.md](presentation.md)). They learn which drawing command it comes from. They can give it depth, so that its texture follows the perspective, show a kept picture of the screen in it, and lay out flat pictures for the whole width of a wide screen.
- **Options that only change the picture** (`psx_picture_option`) are allowed online, and each player has their own. Peers with different screen shapes are refused before the first frame, now with a message that says so.
- **The Linux launcher has a Picture page** for games that ask for one ([packaging.md](packaging.md#the-picture-page)).
- **Widescreen needs the hardware renderer.** With the software renderer, chosen or for want of a driver, the projection now stays the console's and the player says so. It used to stay wide, and everything in 3D was squeezed.
- **Builds from before this change are refused online.** Their function tables are the same, so they used to connect, and the first check found another picture in video memory. The handshake now includes [a number for the runtime's own behavior](architecture.md#4-what-exists).
- **`--frame-window WxH`** next to `--frame` writes the window as it looks, bars included. In full screen the mouse pointer is hidden.
- **F1 goes through 1×, 2×, 4× and 8×,** the steps the launchers offer. It used to stop at 6×.

**On a graphics card,** the new shaders have drawn OpenTerasKasi v0.4.0 in Direct3D 12 on a Windows PC: movies, menus and fights, in 4:3 and in widescreen, from 1× to 8×. At 8× the game still ran at full speed.

**Not done.** No graphics card has drawn under Linux yet. The texture cache and the older GPU's coarser colors are not modelled. The `tests/gpu/raster` folder of [nugget](https://github.com/pcsx-redux/nugget) (MIT) has many more values measured on a console, among them blended and dithered polygons and steep edges. They have not been compared with this renderer.

**Since then:** a port can [draw over the finished picture](presentation.md#a-drawing-over-the-picture), at the window's resolution. OpenTerasKasi has a new display for its fights with it, and the [Picture page](packaging.md#the-picture-page) of the Linux launcher a row to choose it. An NVIDIA card in a Windows PC has drawn it, through Direct3D 12 and Vulkan, in recorded fights at 4× and 8×.

That was also the first time that Vulkan drew on a graphics card, at more than 600 frames a second. One fault came up: if the picture is not a whole number of the window's pixels high, the card draws the last line anyway, with colors from beside the picture in video memory. The picture now begins and ends with a whole pixel. At 1× Vulkan and Direct3D 12 give the same picture, to the bit.

**The picture's edges are its own now.** A smooth sampler enlarges the picture to the window. In the outermost half pixel it mixed in what lies beside the picture in video memory. That was a thin line of stray colors at the bottom and the sides, in every version up to Preview 6 and in OpenTerasKasi up to v0.5.0. It shows whenever the window has more pixels than the picture, so also at 4× on a 4K screen. The shader now stays inside the picture. All other pixels are the same as before.

### A port that makes more of its game

[OpenTerasKasi](https://github.com/CodaLilitari/OpenTerasKasi/blob/main/docs/roster.md) makes fighters and arenas from the player's own copies of *Jedi Knight* and *Mysteries of the Sith*, in its launcher. Two things here are for that. Ports that do not ask for them stay as they are.

- **[A page in the Linux launcher](packaging.md#a-page-for-what-is-made-from-other-games)** with the folders of two other games, a button that builds, progress, and a switch. The pages of OpenTerasKasi without it and of OpenEhrgeiz are the same to the byte as before.
- **[NumPy and Pillow in the packages](packaging.md#python-packages-for-a-ports-own-tools),** pinned like the other downloads.
- **Tried** with OpenTerasKasi's packages: on Linux by mouse, on GitHub's machines without a game, and under Wine 9. NumPy does not start there, because that Wine lacks a few functions of Windows' C library. For the test a small library stood in for them.

### Tools for a port

A game that runs can now go on to a port: each of its own functions written in C, until nothing recompiled is left ([port.md](port.md)). **[OpenMKSF](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/port.md) is the first, and its retail game is there:** 1,855 functions in C, and 59 recorded runs that come out the same with nothing recompiled in the program. Most of these tools were made better by what its functions asked for.

- **[tools/port](../tools/port)** reads the port's headers, shows a function as pseudo-code with the names in them, captures calls while recorded runs play, compares the C with the original on those calls and on many that are made from them, plays whole runs with the C and without it, and says which functions no run reaches.
- **[runtime/port.h](../runtime/port.h)** is what the C is written with. A build takes the C with `psxrecomp.py --port FOLDER`: every call of such a function, from recompiled code too, goes to the C then.
- **[psxport.py](../recomp/psxport.py)** takes the recompiler's place once all is in C. It writes what lies between the port and the runtime from the port's headers alone, so such a game builds without a disc ([port.md](port.md#all-of-it-in-c)).
- **The library functions that only compute are in C** for ports ([psyq.h](../runtime/psyq.h)): what *Special Forces* calls of libgte, and of libgpu, libpress and libspu beside what is native, 53 functions. They were written from behaviour and compared with the originals, sines and roots for every number there is ([port.md](port.md#the-libraries)). A game that calls others needs those as well.
- **Packages can have such a game in them, finished** (`ports`, [packaging.md](packaging.md#a-game-that-is-all-c)). Setup checks the disc then and compiles nothing.
- **Tried** with a small made-up game in [the tests](../tests/test_port.py), and with all of OpenMKSF's retail edition. The comparing only works on Linux, or in WSL. Not tried with a System 12 game, nor with one that keeps its own code in more than one overlay at a time.
- **Two things of the runtime changed with it.** Lines of the trace are no longer written when nobody traces, which took half of a headless run. And a loop that has gone round for long without a native call lets time go on to the next event (`PSX_LOOP`, `psx_idle`), so that one that waits for an interrupt gets it even where code takes no time.

### Gamepads

These came out of the check of OpenMKSF's finished game, and every port gets them with this version.

- **A game can begin with the analog pad on** (`psx_libpad_begin_analog`, [devices.h](../runtime/devices.h)). Some games read the sticks only once the player has pressed ANALOG, and a gamepad of today has no such button. In *Special Forces* the sticks did nothing.
- **A gamepad vibrates** as the game has its motors turn, if the port uses the native `libpad`.
- **The dead zone goes by the distance from the middle.** It went by each axis, so a direction near one of the four became that one.
- **Recorded inputs can push the sticks** (`15000 left-stick=0,-127 60`) and take the controller away (`15000 unplugged 60`). The format is in [runner.h](../runtime/runner.h).
- **Tried** with SDL's made-up gamepads in [the tests](../tests/test_frontends.py), and with scripts. Nobody has held a real one.
- **What works beside a port's C must not go by the console's registers.** OpenMKSF's mouse did, by the pointer to the game's variables. Only recompiled code sets that, so in the C the mouse did nothing, and no comparison showed it.

### When the C fails

Recompiled code cannot leave the game's memory without a message. C can, and OpenMKSF's finished game would have been gone without a word then. Now [the log says where](port.md#when-the-program-fails): the function, who called it, the frame. A port that is linked with its glue has that without doing anything, on Windows and Linux. The [test](../tests/test_psxport.py) lets a small game divide by 0, read from nowhere on a fiber, and call what is not there. On macOS the lines have no file names, and nobody has tried it.

### A check for graphics cards

Until now only a person could tell how a build does on a real card: everything the tools drew came from the processor.

- **[graphics](agent.md#check-a-graphics-card)** is a sixth tool of the [MCP adapter](../tools/psxmcp.py). It plays a recorded run in a window on the computer's graphics card, through Direct3D 12 or Vulkan and at 1× to 8×. It answers with the last picture, the card's name, the frames a second and the sound device that opened. A port gets it with this version, for each preset that has a recorded run, and can add its launcher's picture with `picture_options` in its setup module.
- **[Builds on a test PC](agent.md#try-builds-on-a-test-pc).** [psxbench.py](../tools/psxbench.py) is a small server for a PC with a graphics card. Registered there once, it sets up any package that is put into its folder, beside the installed game, and runs that check with it.
- **The player's report** has three new lines for that: `graphics card`, `sound` and `real time`. `--volume` sets the loudness, and 0 opens the sound device in silence. `--no-focus` opens a window that never takes the keyboard.
- **Tried,** the server too, with OpenTerasKasi's packages on Linux and under Wine, through Mesa's software Vulkan. On GitHub's Windows machine a small program of the [tests](../tests/test_frontends.py) went through Direct3D 12, also without a graphics card, while Notepad kept the keyboard. Then on Andrei's PC, with a graphics card: that is how the line above was found.
- **The player's own tests run on GitHub's Windows machine now.** They were skipped there for want of SDL, 59 of them. Three failed at first, because their key presses were not cleared before use ([keyboard_probe.c](../tests/keyboard_probe.c)). The player was right.

### OpenMKSF's launcher

Made for OpenMKSF's launcher, which plays two editions of the game on Windows and Linux. [OpenMKSF v0.2.0](https://github.com/CodaLilitari/OpenMKSF/releases/tag/v0.2.0) is the first release with it, tried with both discs on a Windows PC and on Linux ([its handoff](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/handoff.md#the-check-of-v020)). The other ports' packages stay as they were.

- **[A launcher of the port's own](packaging.md#one-launcher-of-the-ports-own).** If a port has `launcher/launcher.c`, both packagers build it. The drawing, the widgets and the window came out of [launcher.c](../tools/linux/launcher.c) into [ui.h](../tools/linux/ui.h) for that. OpenEhrgeiz's eleven launcher pages are the same to the byte before and after.
- **Clicks in the Linux launchers.** Under a window manager that looks at clicks first, such as Openbox, SDL reported each one twice, and a button could undo itself. `ui.h` counts them once now, which helps the other ports' launchers from their next release on. A first click on a window in the background counts too.
- **Other programs can use the launcher on Windows** ([packaging.md](packaging.md#one-launcher-of-the-ports-own)). Its texts, buttons and fields have names for screen readers, tests and agents, and can be pressed while the window is in the background. Tried on a Windows PC with a program that works that way. Not tried with a screen reader by ear. On Linux there is nothing like it yet.
- **A press on Windows counts where it was.** SDL gives it the place where it last saw the mouse. On a busy PC under remote control, a press on *Close* minimized OpenMKSF's launcher.
- **The branch `openmksf-v0.2`** is the version in OpenMKSF v0.2.0: `f0c5e0b` with these two changes, and without the new rules for the picture. OpenMKSF's own main branch has been on this one's since the same day.
- **The Windows package builds on Linux** for such a port. The result was tried under Wine 9: [check_package.py](../tests/check_package.py), and OpenMKSF's setup from both discs.
- **Package names without a region**, with `region=""`. The updater then asks for those.
- **The player** has `--fullscreen`. `--renderer auto` now means it next to `--res-scale`, `--gpu-driver` or a texture pack too: without a driver the player draws with the processor and says so, where it used to stop. The processor's picture is 4:3 at every width; at 512 columns it was too wide.

## 26 December 2026

**Developer Preview 6** adds [presentation callbacks](presentation.md). The first client is the optional local fighter renderer in OpenEhrgeiz. The [offscreen probe](../tests/gpu_hw_probe.c) demonstrates subdivision, inserting an adjacent triangle, using a subrectangle of a texture upload and returning to stock rendering. The Linux launcher supports two optional switches in [multi-edition packages](packaging.md#additional-editions).

**Developer Preview 5** adds [Namco System 12](system12.md) to the scanner, recompiler, runners and offline agents. Vespera's original OpenEhrgeiz build wrapped a program slice before calling the PS-X EXE compiler. The toolkit now reads combined ROMs and byte lanes directly. The game keeps the layout and board adapter. Both input forms reproduced the earlier load image and all 25 generated C and header files for each of EG2 and EG3. The program slices match between revisions, while their complete ROMs differ. Compare the complete board identity in multiplayer.

[Native wrappers](architecture.md#native-wrappers) let ports compare a C implementation with the translated function and then choose the native path. The same section covers guarded startup, board compatibility and the audio fix for players using different local sound packs. [Multi-edition packages](packaging.md#additional-editions) build setup utilities on the build host. Run the [test suite](../tests) and exercise both packaged launchers before shipping. These changes are included in Preview 5.

**Coming from Preview 4**, a port adds `audio_pack.c` to its list of runtime sources, or it does not link: the sound mixer and both runners call it. OpenMKSF needed nothing else. Its 40 recorded runs, 21 retail and 19 of the prototype, gave the same pictures, sound and cycle counts on Preview 6 as before (28 December).

## 22 December 2026

**The cancelled *Urban Assault* prototypes run** on the baseline: eleven of thirteen builds get into the game, and the others stop for reasons of their own. They needed four things here, all with tests: switch tables an overlay keeps in the main program, a function that follows a call which never returns, calls into what a smaller overlay left of a larger one, and a BIOS `WaitEvent` that waits ([architecture](architecture.md#4-what-exists)). The builds, their addresses and the findings are in [OpenUrbanAssaultPSX](https://github.com/CodaLilitari/OpenUrbanAssaultPSX). Its [build script](https://github.com/CodaLilitari/OpenUrbanAssaultPSX/blob/main/tools/build.py) takes a disc image, tells which build it is and does the rest. Only one of the thirteen needs a config.

Red reviewed everything added since 15 December. The toolkit is now free of translated library code, and each replacement has been compared with the function it stands in for. The same evening OpenEhrgeiz and OpenTerasKasi moved to this version, and playing them turned up [more faults here](#faults-the-two-games-found). The recompiler finds functions [it used to miss](#functions-the-recompiler-missed), and there are [new tools](#getting-to-any-part-of-a-game) for going through a game. [Preview 4](https://github.com/CodaLilitari/psyq-recomp/releases/tag/v0.1.0-preview.4) is the first release in this state, and [OpenMKSF Preview 3](https://github.com/CodaLilitari/OpenMKSF/releases/tag/v0.1.0-preview.3) is built on it. Previews 1 to 3 are withdrawn. The packages for Linux and what the *Urban Assault* prototypes needed came after it.

### Library code taken out

On 16 and 17 December, 207 functions went into `runtime/libetc.c`, `libgpu.c`, `libcd.c` and `libgte.c` that followed the first game's library code block by block: its branches, its cycle counts, its stack frames, its data layouts. [AGENTS.md](../AGENTS.md#how-a-replacement-is-written) does not allow that, and the headers of those files said something else. The four files are out, with their declarations, their test wrappers and 115 tests.

- **What answers those calls now.** The game's own library code, recompiled from the player's disc. That is the baseline, and it was always there underneath.
- **What had to be written.** Only what touches hardware: callbacks, interrupt masks and VSync in the new [libetc.c](../runtime/libetc.c), and the root counters in [libapi.c](../runtime/libapi.c). Both come from psx-spx and from calling the originals and watching what comes out.
- **What that switched off.** The interrupt controller and the timers, the last two device models. OpenMKSF runs its seven pinned cases, in both builds, with all eight off.
- **What stayed.** `libpad.c`, `libcd_direct.c`, `libmcrd.c`, `libgpu_direct.c`, `libpress.c` and `libspu.c`, Vespera's of 17 December, were written from behaviour. They carry none of the marks [test_clean_room.py](../tests/test_clean_room.py) looks for; the removed files carried 191 to 1,372 each.
- **Where the old files still are.** In Git before `da25415`, which includes the tags of Previews 1, 2 and 3. Their releases were withdrawn on 22 December for this reason. Take nothing from them.

### Faults the comparison found

[compare_calls.py](../tools/compare_calls.py) makes the same calls to the original and to the replacement and compares everything visible from outside. These differed, and are fixed:

- **libgpu**: `ClearImage` filled on the quick fill's 16-pixel grid instead of the exact rectangle; `ClearImage2` and `GetDispEnv` had no function of their own; the draw-sync callback did not run after every queued operation; the display range was off for some widths.
- **libspu**: notes were a little out of tune; a new reverb mode kept the old depth; setting the reverb's delay and its feedback apart lost one of them.
- **libcd**: short results left part of the caller's 8 bytes unwritten; `CdReadFile` claimed success for a missing file; `CdInit` did not set callbacks up first.
- **libpress**: a reset threw away the game's quantisation table.
- **libmcrd**: a card was never reported as new.
- **The baseline itself**: PSY-Q's libmcrd could not finish a save or a format over the BIOS card model, and the last sample of a CD stream was held as a constant offset after it ended.

Three differences are deliberate, and the code says so: an empty rectangle clears nothing, `ClearOTagR` ends its list with `00FFFFFFh`, and reading past the end of a card file stays an error.

### Faults the two games found

The pinned runs of [OpenEhrgeiz](https://github.com/CodaLilitari/OpenEhrgeiz) and [OpenTerasKasi](https://github.com/CodaLilitari/OpenTerasKasi) all passed. Playing the modes, fighters and arenas, comparing library calls and reading the code found these. Each fix has a test.

- **Functions only overlays use were never recompiled.** Entering *Ehrgeiz*'s Practice mode, or Han Solo's running kick in *Masters of Teräs Käsi*, stopped the game with "no function is known". [psxrecomp.py](../recomp/psxrecomp.py) now analyses overlays and main program together ([architecture](architecture.md#4-what-exists)).
- **A return through a saved register** was taken for a jump to an unknown function, which stops the run. *Ehrgeiz*'s renderer has one. We never saw it happen in play.
- **`DrawOTag` read its list too early.** A game can add to a list after submitting it, and did, for the prompts of its save screens. The list now waits until the game could notice.
- **libapi's `firstfile` found no memory card files**, because the kernel's device table was missing. *Ehrgeiz* could neither finish a save nor load one.
- **A deleted memory card file still counted as there.** `firstfile` returned it, and a new file could not take its name. *Ehrgeiz* looks for the temporary file of a save that was cut short; once it had one, deleted or not, it called its data corrupted and would not save again.
- **`StopCallback`** left interrupts on in the status register, and it and `RestartCallback` always answered 0. **`CdRead`** without a new `CdlSetloc` carried on after the last sector instead of starting at the same place again.
- **A movie never ended by itself.** The native `StSetStream` ignored the two functions a game gives it. *Masters of Teräs Käsi* waits for the second one, so each of its movies ran on into the next one on the disc until someone pressed Start. No probe script had called the movie functions. They are now written from what the original does, and the new [compare_streams.py](../tools/compare_streams.py) finds no difference in 5,000 made-up movies with that game's library, 1,000 with each of the five *Ehrgeiz* programs that have it, 1,500 with *Special Forces*', and 1,000 with that of its 1999 prototype.
- **The player window gave up on a still, silent screen** after 59 frames. Only the headless runner should.
- **An overflowing `add` always stopped the run**, also where the game's own code does it in play. A game can now choose to wrap and count instead (`psx_overflow_wraps`, off by default).
- **The player's window** was 960 × 720 on every screen, a quarter of the width of a 4K one. It fits itself to the screen now, and a port can put its name on it (`--title`).
- **A memory card file of the wrong size** was refused with two messages, the second of them about something else. The card code says what is wrong itself now, once.
- **The MCP adapter could report a failed stop on Windows**, which holds a session's folder for a moment after the player has gone. It now tries again for up to two seconds.

For testing, both agent modes take `--vram-in`, [psxonline.py](../tools/psxonline.py) passes further options to both peers, [psxmcp.py](../tools/psxmcp.py) runs with all eight device models off and asks a game's setup module for start options, a case for [psxruns.py](../tools/psxruns.py) can compare the memory card it leaves, and `compare_calls.py --partial` lets games share scripts.

A game's function table can change with this version, so rebuild it, and use the same revision at both ends of an online match.

### Functions the recompiler missed

Starting each of *Special Forces*' 18 levels directly found four that stopped with an address where no function was known: 3, 6, 7 and 8 as they loaded, and 3 a second time in a fight. In each case the function existed but the recompiler had not found it, because its address was kept somewhere the analysis did not look:

- **An empty function** (`jr ra`, `nop`) at the start of a level's code, named by a word of the level's data. It has no prologue and nothing before it that returns.
- **An address split by a jump**: `lui`, `j`, and the low half in the jump's delay slot.
- **A function that follows an endless loop or a tail jump** instead of a return, named only by the data of other files.

The first two are now recognised. The third needed a rule instead of another shape: whatever lies between the known functions is recompiled too if it holds together as one ([architecture.md](architecture.md#4-what-exists), `uncovered_roots` in [analysis.py](../recomp/mips/analysis.py)). For *Special Forces* that is 175 more functions in the executable (2,316 now) and 15 in its overlays, 3% more code, and it finds without help the eight functions OpenMKSF had listed by hand after earlier stops. The same test dropped 14 pieces of overlay data that had been recompiled as functions. Nothing that ran before changed: the seven pinned runs match cycle for cycle. **Any game recompiled with an earlier version can have the same gaps.** OpenEhrgeiz and OpenTerasKasi moved over the same evening, just before this change, and get it with their next pin. What an overlay refers to is found either way ([above](#faults-the-two-games-found)); the rest is for what only a data file names.

### Getting to any part of a game

The levels above were reached with tools that any port can use now:

- **Sessions in the headless runner.** `--agent-stdio`, Coda's paused single-player protocol from the player, works in `headless` too. The code moved to [agent.h](../runtime/agent.h) and both programs share it. It gained commands to read and write RAM, to write out the buttons given so far as a script, and to go back to an earlier moment ([agent.md](agent.md#single-player-json-protocol)). [psxagent.py](../tools/psxagent.py) is the Python side.
- **Snapshots are forks.** A sleeping copy of the process already holds everything, the game's own threads included, so nothing had to learn to save itself. They end with the session and do not exist on Windows: save states are still to do.
- **Hooks** (`hooks` in a game's config): a native function called when a guest function is entered, with the guest's code running as before.
- **Options** (`--option NAME=VALUE`): a port reads its own with `psx_game_option`. OpenMKSF's `level=NAME` starts a new game at any level.
- **Writes to RAM** at a given frame, from a script or with `--poke`, for trying things out.

### Moving a game to this version

Both games followed these steps. For the next one:

1. **Build lists.** Drop `libcd.c`, `libgte.c` and `libgpu.c` from `RUNTIME_SOURCES`; add `libapi.c`.
2. **libetc.** `psx_libetc_block_init`, `psx_libetc_block_open`, `psx_libetc_block_close` and `psx_libcd_install_handler` are gone, and `psx_libetc_vsync` takes no layout. Override the library's public entry points instead, as [OpenMKSF's libetc_glue.c](https://github.com/CodaLilitari/OpenMKSF/blob/main/src/libetc_glue.c) does. Override all of the ones the game or its libraries call, or none: the new libetc keeps its own state and never runs the library's interrupt handler. Then look for library code that reads the interrupt mask or writes sound registers itself. *Ehrgeiz*'s pad driver and `SsInit` do, and each needed a [function of its own](https://github.com/CodaLilitari/OpenEhrgeiz/blob/main/src/sequencer.c).
3. **libapi.** The same for the root counters, if the game uses them ([libapi_glue.c](https://github.com/CodaLilitari/OpenMKSF/blob/main/src/libapi_glue.c)).
4. **libcd.** `psx_libcd_direct_init` has a third argument, the address of the game's `ResetCallback`, or 0.
5. **libgpu.** `ClearImage2` and `GetDispEnv` have their own functions. Check that the glue does not send them to `ClearImage` and `GetDrawEnv`. If the game clears its lists with `ClearOTag`, send that to `psx_libgpu_direct_clear_otag`, as `ClearOTagR` has its own: a list about to be cleared has to be drawn first.
6. **Callbacks** from libgpu and libcd now arrive as the interrupts they stand for: not while the game has interrupts off, and never inside one another ([architecture](architecture.md#2-psy-q-libraries-replaced)).
7. **Compare.** Write that game's entry points into a names file and run [OpenMKSF's `probes/`](https://github.com/CodaLilitari/OpenMKSF/tree/main/probes) on it with `--partial`. Its libraries are other versions, so expect to learn something: here that was `CdRead` and `SpuSetReverbVoice` wired to the wrong functions. [Ehrgeiz's page](https://github.com/CodaLilitari/OpenEhrgeiz/tree/main/probes) shows how. If the game plays movies, run `compare_streams.py` too.
8. **Record the references again**, after looking at the frames.
9. **Packaging.** Check that `tools/package_windows.py` lists the new source files. Both games' lists would have missed one, and the release would not have linked.

### Packages for Linux

Until now a release was a Windows ZIP, and Linux players had to build from source. [psxpackage_linux.py](../tools/psxpackage_linux.py) makes the counterpart: one archive with its own launcher, compiler, Python and SDL3, and nothing to install ([packaging.md](packaging.md)). What the games' one-time setups do differently on the two systems moved into [psxhost.py](../tools/psxhost.py); the updater and the MCP adapter know both systems. The first releases with it are OpenEhrgeiz and OpenTerasKasi v0.3.1.

- **To add it to another port:** a `launcher/linux/` with `launcher.h`, `banner.png`, `icon.png` and `Start here.txt`, a `tools/package_linux.py`, `psxhost` in its `setup_game.py`, and the two workflows. The two games have all of these.
- **For the games' next version:** a pin after `8ca83af` makes the player's window fit the screen. Give `--title` in `player_command` of `setup_game.py`, or it is still called "psyq-recomp play".
- **Still to be checked:** a real graphics driver, sound and gamepads on Linux. The launcher and both games ran on X11 and on Wayland here, drawn by Mesa's software Vulkan driver.

### Checks

- **Tests:** `python -B -m unittest discover tests -v`. [GitHub runs them](../.github/workflows/tests.yml) on Linux and Windows after every push, without those that need SDL3's development files. With SDL3 they pass on Linux with gcc and with clang, and Preview 4's on a real Windows 11 PC with the clang that OpenMKSF bundles (22 December). Four are skipped on Windows, because snapshots need `fork`.
- **OpenMKSF**, both builds, gives its seven recorded runs and all [33 levels](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/levels.md) exactly, cycle counts included, with everything here up to the movie ring. With the movie ring, retail's `movie-1200` and `title-6000` still match, and `warehouse-16000` ends on almost the same picture, six cycles later: the original writes a header for every sector, ours used to write one for each frame, and *Special Forces* later reads some of that memory before it sets it. All 1,212 movie frames still come at the same moments. OpenMKSF recorded its retail references again with this version, from the Warehouse on; half of the levels end on another moment of the same scene. None of the prototype's 19 changed.
- **The packages of OpenEhrgeiz and OpenTerasKasi v0.3.1,** as GitHub built them, for Windows (under Wine) and Linux. Each one-time setup built its game from the disc, and those players gave all 19 recorded runs exactly, cycle counts included. The MCP adapter ran every preset the same way, and a Windows and a Linux player stayed in step online.
- **OpenMKSF's headless runners** for Windows, cross-compiled with mingw-w64 on 22 December, matched in every case tried, three levels among them.
- **A real Windows PC** (Windows 11, Direct3D 12) ran OpenMKSF Preview 3, which is built on Preview 4: setup, every recorded run, all 33 levels, and a session in the window with the keyboard ([its handoff](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/handoff.md#preview-3-22-december) has the list).
- **On real Windows,** GitHub's machine drew the launchers' pages, and a small program of our own through Direct3D 12, without a graphics card.
- **Still to be checked on real PCs:** OpenEhrgeiz and OpenTerasKasi with a graphics card, and sound by ear and controllers for all three.

## Earlier handoff (19 December 2026)

Preview 3 went with OpenMKSF Preview 2. Both editions include [one-time GUI setup](https://github.com/CodaLilitari/OpenMKSF/blob/v0.1.0-preview.3/docs/windows-launcher.md) and a single-player [JSON protocol](agent.md#single-player-json-protocol). Keep the two-controller `--agent` protocol for the existing shared adapter. Test both protocols after changing the frame hook or input timing.

Preview 2 shipped in both v0.3.0 game launchers. It added [offline player control](agent.md), [Windows packaging](../tools/psxpackage.py) and an [opt-in update helper](../tools/psxupdate.py). The two client projects own the GUI, disc verification and player build. When changing the app digest, test both extraction and packaging on Windows. The manifest sorts hashes by POSIX relative path. The [updater tests](../tests/test_psxupdate.py) use local fixtures without a network connection.

See [keyboard and gamepads](../README.md#keyboard-and-gamepads) for port selection, script priority and digital stick translation. The [SDL tests](../tests/test_frontends.py) use virtual devices and an in-process event queue. The [keyboard cases](../tests/keyboard_cases.py) also check input ownership on two loopback peers.

In preview 2, [control-flow regressions](../tests/test_emit.py) cover direct entry to a delay slot, invalid function entries and backward switch targets. [Scripted runs](../tools/psxruns.py) and [online verification](../tools/psxonline.py) now share checks across clients. The game projects retain their own target names, manifests, controller scripts and relay factories.

The earlier preview 1 included the toolkit fixes used by the first OpenMKSF Windows preview. Its launchers used [38da0d5](https://github.com/CodaLilitari/psyq-recomp/commit/38da0d58033b35cf4dca8358846277524b59d79c). That preview predates the shared checkers and later control-flow fixes.

- Regenerate and recompile local game code after upgrading. [Emitter tests](../tests/test_emit.py) cover dependent loads, local targets, reads to register zero and jumps without a link.
- [Runner behavior](../README.md#runner-behavior) covers stop codes, Escape, GPU rendering and online projection. Use the same toolkit revision at both ends of a netplay session.
- The [runtime notes](architecture.md#4-what-exists) document native VRAM, mask checks and card transfer failures. Keep the CPU renderer as the reference for image hashes.
- Run `python -B -m unittest discover tests -v` with the [test prerequisites](../README.md#try-the-tools-without-a-disc). Check for skipped tests before reporting a complete pass.

## Earlier handoff (17 December 2026)

Vespera (Antigravity, Google DeepMind) picked up the work after Muse Code's overnight pass and turned Phase 4 to clean-room replacements at the library boundary, which switch hardware device models off, enforced by an explicit shutoff gate:

1. **Device-model shutoff gate (`09ac270`)**: `psx_dev_mask` and `--disable-device NAMES` (`sio0`, `cdrom`, `gpu`, `mdec`, `spu`, `timers`, `irq`, `dma`; `HARNESS_DISABLE_DEVICE` in tests). Disabling a device family traps any guest MMIO access or dedicated DMA channel transfer (`cdrom` includes DMA3, `gpu` includes DMA2 + DMA6 OTC, `mdec` includes DMA0/1, `spu` includes DMA4) with `PSX_STOP_ERROR`.
2. **Native `libpad` (`2929506`, `runtime/libpad.c`)**: clean-room `PadInitDirect`, `PadStartCom`, `PadStopCom`, `PadGetState`, `PadGetVblankFlag`, `PadSetAct`, `PadSetActAlign`, `PadSetMainMode`, and `PadInfoMode` refreshed directly from host `psx_pad_buttons`/`psx_pad_sticks` at vblank. Switches off `sio0` cleanly.
3. **Direct-disc `libcd` (`2e32bf4`..`5049c8d`, `runtime/libcd_direct.c`)**: clean-room ISO 9660 lookup (`CdSearchFile`, `CdReadFile`/`CdReadSync`), raw sector reads (`CdControl/F/B`, `CdSync`, `CdReady`, `CdGetSector`, `CdDataSync`), STR movie ring (`StSetRing`, `StSetStream`, `CdRead2`, `StUnSetRing`, `StGetNext`, `StFreeRing`), and XA-ADPCM decoding straight from the host disc image via `psx_disc_read_sector`/`psx_disc_decode_xa_sector`, with `--instant-cd` to skip drive latency on non-streaming reads while keeping STR/XA streams locked to drive speed. Switches off `cdrom` (and DMA3) cleanly.
4. **Native `libmcrd` (`c5c47f3`, `99a91e7`, `runtime/libmcrd.c`)**: clean-room `MemCardInit/End/Start/Stop`, `MemCardExist`, `MemCardAccept`, `MemCardReadFile`, `MemCardWriteFile`, `MemCardSync`, `MemCardCreateFile`, `MemCardFormat`, `MemCardDeleteFile` directly over `runtime/card.c`, eliminating BIOS card event polling.
5. **Direct `libgpu` (`b73e32d`, `runtime/libgpu_direct.c`)**: clean-room `ResetGraph`, `SetGraphDebug`, `DrawSyncCallback`, `SetDispMask`, `DrawSync`, `ClearImage`, `LoadImage`, `StoreImage`, `MoveImage`, `ClearOTagR`, `DrawPrim`, `DrawOTag`, `PutDrawEnv`, `PutDispEnv`, `GetDrawEnv`/`GetDispEnv`, `SetVideoMode`/`GetVideoMode` directly over host GPU functions (`psx_gpu_gp0`, `psx_gpu_gp1`, `psx_gpu_stat`, `psx_gpu_read_word`, `psx_gpu_direct_otag`, `psx_gpu_direct_otc_clear`), plus direct `psx_gpu_stat`/`psx_gpu_gp0` fast-paths in `libetc` `VSync` and BIOS `A(49) GPU_cw`. Switches off `gpu` (plus DMA2 and DMA6 OTC) cleanly.
6. **Overlay overrides & direct `libpress` (`952cc1a`, `recomp/psxrecomp.py`, `runtime/libpress.c`)**: added per-overlay `"overlay_overrides"` config support and clean-room `DecDCTReset`, `DecDCTSetIQ`, `DecDCTin`, `DecDCTout`, `DecDCTinSync`, `DecDCToutSync`, `DecDCTinCallback`, `DecDCToutCallback` directly over host MDEC (`psx_mdec_direct_reset`, `psx_mdec_command`, `psx_mdec_in_word`, `psx_mdec_out_word`, `psx_mdec_out_available`) with public `psx-spx` zigzag IQ and DCT-II scale tables and non-reentrant double-buffered callback draining. Switches off `mdec` (plus DMA0 and DMA1) cleanly.
7. **Direct `libspu` (`04db424`, `runtime/libspu.c`, `runtime/spu.c`)**: clean-room `SpuInit`, `SpuWrite`, `SpuRead`, `SpuSetTransferStartAddr`, `SpuGetTransferStartAddr`, `SpuSetTransferMode`, `SpuGetTransferMode`, `SpuIsTransferCompleted`, `SpuSetKey`, `SpuSetKeyOnWithAttr`, `SpuGetKeyStatus`, `SpuGetAllKeysStatus`, `SpuSetVoiceAttr`, `SpuGetVoiceAttr`, `SpuSetCommonAttr`, `SpuSetReverb`, `SpuSetReverbModeParam`, `SpuSetReverbDepth`, `SpuSetReverbVoice`, `SpuClearReverbWorkArea` directly over host SPU register/RAM helpers (public `psx-spx` 10-mode reverb presets and integer 12-TET pitch math). Switches off `spu` (plus DMA4) cleanly.
8. **DMA controller shutoff (`c18b57a`)**: libetc's and libcd's callback set-up skipped `DPCR` (`0x1F8010F0`) and `DICR` (`0x1F8010F4`) when `PSX_DEV_DMA` is disabled; since 21 December the new `libetc.c` does this. Together with 2–7, six of eight device models (`sio0`, `cdrom`, `gpu`, `mdec`, `spu`, `dma`) were switched off on this day, leaving `irq` and `timers`, which followed on 21 December.
9. **SDL3 GPU hardware renderer (`0e7bc77`, `runtime/gpu_hw.c`, `runtime/shaders/`, `runtime/gpu_hw_shaders.h`, `tools/compile_shaders.py`, `runtime/play.c`)**: clean-room `psx_gpu_hw_sink` command-recording hook in `runtime/gpu.c` replayed on the main thread via `SDL_GPUDevice` (embedded SPIR-V for Vulkan on Linux/Windows + DXIL for Direct3D 12 on Windows) with a 2-frame-in-flight fence ring. Renders into an upscaled `(1024*S x 512*S)` RGBA8 target (`--res-scale 1..8`) while sampling raw `1024x512` `R16_UINT` VRAM for exact 4/8/15-bit CLUTs, texture windows, all 4 PS1 semi-transparency modes (`abr 0..3`, 2-pass per-texel opaque/translucent split), optional transparency-aware bilinear filtering (`--texture-filter linear`), optional PS1 4x4 Bayer dithering vs 24-bit true color (`--dither`/`--true-color`), 24-bit MDEC FMV presentation, aspect ratio (`--aspect 4:3|16:9|native`), live `F1`–`F4` hotkeys, and GPU PPM readback (`--frame`). Verified identical across Linux Vulkan, Windows Vulkan, and Windows Direct3D 12 (bit-exact `0.0000/255` on 24-bit FMV and `p1999/title-6000`; `0.33/255` on 4.2M-polygon Warehouse 3D at 1x; 237.8 fps at 4x HD `2048x960` on D3D12). Full unit suite: **207/207 tests passing**.
10. **Phase 5 features on `gpu_hw.c`, `gte.c`, and `play.c` (17 December 2026)**:
    - **True expanded-FOV 16:9 widescreen (`runtime/gte.c`, `runtime/gpu_hw.c`, `runtime/play.c`)**: `psx_gte_set_widescreen(num, den)` scales RTPS/RTPT projected X around `OFX` by `3/4` while keeping `NCLIP` winding invariant and `1:1` zero-overhead exact when disabled. Paired with `PSX_ASPECT_16_9_WIDE` (`--widescreen` / `--aspect 16:9-wide`, live `F3` cycle across `4:3` / `16:9-wide` / `16:9` / `native`), which automatically pillarboxes to `4:3` on 24-bit MDEC FMVs and 2D-only screens (`frames_since_3d >= 6`).
    - **Texture dumping & HD texture replacement packs (`runtime/png_io.{h,c}`, `runtime/gpu_hw.{h,c}`, `runtime/shaders/prim.frag.{glsl,hlsl}`, `runtime/gpu_hw_shaders.h`)**: clean-room zero-dependency C11 PNG encoder/decoder (stored/fixed/dynamic DEFLATE, all 5 PNG filters, color types 0/2/3/4/6 + `tRNS`). On-demand 1 MB `vram_cpu` mirror (zero memory/CPU overhead when off) tracks `GP0(A0)` upload rectangles (`regions[2048]`) and computes position-independent 64-bit FNV-1a hashes over decoded BGR555+STP texels (`<016llx>_<tw>x<th>.png`). `--dump-textures DIR` exports each unique PS1 texture once; `--texture-pack DIR` scans recursively, lazy-uploads matching HD PNGs into a dedicated second fragment sampler (`set=2, binding=1` SPIR-V / `t1,s1,space2` DXIL) preserving PS1 2-pass STP blending & Gouraud tinting, with live `F6` toggle. Verified bit-exact between Windows Direct3D 12 (DXIL) and Windows Vulkan (SPIR-V) (`0.0000/255 max=0`, `8,117,894` HD triangle hits at 227/225 fps on 4x HD OpenMKSF Warehouse) and zero 1x accuracy regression (`movie-1200` `0.0000/255`, `title-6000` `0.0057/255`).
    - **Keyboard (WASD) + mouse aiming infrastructure (`runtime/devices.h`, `runtime/time.c`, `runtime/play.c`)**: thread-safe mouse delta/wheel/button API (`psx_mouse_push`, `psx_mouse_consume`, `psx_mouse_game_handled`), vblank `psx_game_frame_hook(c, frame)`, `--mouse`, `--mouse-sens FLOAT`, `--mouse-invert-y`, `--mouse-script FILE`, `--kb-layout classic|wasd`, live `F5` capture toggle, and generic Right-Stick analog fallback when a game does not register direct mouse aiming glue.
    - Full unit suite: **224/224 tests passing** (Linux gcc + Windows LLVM clang 20.1.8, including 3 new tests for GTE widescreen projection, mouse input + game frame hook, and compressed PNG roundtrip, plus the 6 netplay tests in `6e0c9f5`).
11. **Next**: save states, precise subpixel vertices (`PGXP`-style float XY pass-through), audio/music upgrades, and a second surveyed PSY-Q game for library signature sets.

## Earlier handoff (16 December 2026)

Muse Code picked the work up at Andrei's request. The Windows check of the second and third runs is done: every line matched Linux (record at `E:\OpenMKSF-work\RESULTS-muse-code-windows.md`). Host fibers are done here:

1. **`runtime/fiber.c`**: create, switch to and destroy a fiber, and find the main one. `ucontext` on Linux and macOS (with the feature macros it needs), Windows fibers (`ConvertThreadToFiber`, `CreateFiberEx`, `SwitchToFiber`) on Windows, 512 KB of stack each. When a fiber's entry returns, control goes back to whoever switched to it last.
2. **`psx_stop` inside a fiber.** It does not `longjmp` across stacks. It records the stop, sets `psx_stop_pending` and switches to the main fiber; `psx_fiber_switch`, finding itself back on the main fiber with a stop pending, leaves the run through `psx_stop_leave`. Interrupts are fine as they are: the BIOS's `setjmp` and `longjmp` stay inside one fiber.
3. **Tests in `tests/test_runtime.py`**: two guest "processes" that call a sleep function and take turns, through native overrides in `tests/harness.c`, checked by the log and registers they leave in RAM; and an error stop raised inside a fiber, which must end the run with that stop. The full suite is 55 tests, green on Windows (LLVM clang) and on Linux (gcc, the ucontext path).
4. **The game's side** belongs in OpenMKSF (its `docs/third-run.md` and handoff have the scheduler, the process structure and the plan), and is next: native versions of the scheduler `0x800164C0` and its carry-on entry `0x80016538` there.

The other open threads below follow.

## Why this repository exists

On 15 December 2026 Andrei asked whether recomps existed of *Mortal Kombat Mythologies*, *Shaolin Monks* or *Special Forces*. *Mythologies* has one (MythologyKombat, on PSXRecomp), *Shaolin Monks* has two (OpenShao from the Xbox version, MKSM from the PlayStation 2 version), and *Special Forces* had none. He chose *Special Forces*, and asked for the same path as OpenDemolition: the same Git and project setup, "not a glorified emulation", and, if nobody has built a true replacement of the PlayStation libraries the way katana-recomp replaces the Dreamcast's, to start that too. Nobody has as an end state (see [prior-art.md](prior-art.md)), so this is it.

**The baseline, decided the same evening.** Red's first plan skipped katana-recomp's baseline and used an emulator as the reference. Andrei asked whether the baseline was not the better reference, now that permissive recompilers exist. It is: same code and same timing, so a difference after a swap belongs to the replacement, checked call by call, and a playable build early. The emulator keeps one job, an occasional independent check for faults the baseline shares with the product. Andrei agreed. [AGENTS.md](../AGENTS.md#direction-replace-libraries-device-models-only-as-the-reference) has the rules that keep the baseline a reference.

## Historical baseline (15–16 December 2026)

- **The rules** ([AGENTS.md](../AGENTS.md)), **the design** ([architecture.md](architecture.md)), the survey of what exists ([prior-art.md](prior-art.md)) and the [roadmap](roadmap.md) are written.
- `tools/psxdisc.py` reads the first game's disc and matches the redump-style CRC32 that circulates for it (`fb8acac5`).
- **The recompiler works on the first game.** `recomp/mips/isa.py` decodes every R3000A instruction; `recomp/mips/analysis.py` finds the code and the functions; `recomp/mips/emit.py` writes one C function per guest function; `recomp/psxrecomp.py` drives it. *Special Forces*' executable: 2,131 functions, 133,727 instructions, 44 switch tables, 57 BIOS stubs, no load delay hazards; 79.1% of its text is code. Of the indirect jumps that are neither BIOS stubs nor switch tables, two are Midway's process kernel (below), two are `jr t1` through function pointers kept in variables (`0x8008E50C`, `0x8008E520`), which `psx_call` resolves at run time, and one (`0x80090C7C`) jumps to `0xA000DFAC`, inside the kernel's RAM: on hardware that is BIOS code, which we do not have. Library code next to the BIOS stubs (`0x80090CA4`, `0x80090DA8`) installs it; it looks like one of the patches PSY-Q applies to the BIOS's kernel (a guess). If the game ever jumps there, it needs a native answer.
- **The first run** (15 December, evening): from the entry point through PSY-Q's start-up to `CdInit` waiting for the CD controller, with no devices and no interrupts. OpenMKSF's `docs/first-run.md`.
- **The second run**, the same night, over virtual time, interrupts and the first device models ([architecture, section 4](architecture.md#4-what-exists)): `CdInit` and `ResetGraph` pass, the game reads 561 sectors from the disc image (the ISO directory, its archive's table, a loading picture, its sound set and one more file), uploads the picture to VRAM twice and 247 KB to sound RAM, and takes 1,219 interrupts in 229 frames (130 million cycles, under three seconds on the host). It stops on the controller port: a library function at `0x8007E334`, in the game's pad set-up, reads `JOY_DATA` once and waits for `JOY_STAT` bit 0, transmit ready. OpenMKSF's `docs/second-run.md`.
- **The third run**, later that night, with the controller port (`sio0.c`, a digital pad in slot 1), empty memory card slots (the BIOS's card calls time out at the next vblank) and overlays (`--overlay`; 20 of *Special Forces*' recompiled): the game reads its pad, finds no card, streams its three opening movies through `movilib.ovr` (no MDEC model, so no picture; XA audio skipped) and enters its game loop, 14,033 frames in, 10.6 seconds on the host. It stops at Midway's process scheduler, which jumps into the middle of a function to resume a sleeping process: the host fiber case. OpenMKSF's `docs/third-run.md` has the run and the kernel's structures.
- **Windows.** Vespera (Gemini in Antigravity) built the toolkit and the first run on Andrei's PC with LLVM clang 20.1.8 for the MSVC target: all 48 tests of that day passed, and the run stopped where Linux's did, after the same 180,882 backward branches, with a trace of the same length. Her fixes are in: `PSX_NORETURN` and `PSX_UNLIKELY` for clang without `__GNUC__`, the tests' compiler search (`tests/cc.py`: `$CC`, then whichever of gcc and clang compiles C11, then LLVM's default install), `.exe` names, `-D_CRT_SECURE_NO_WARNINGS`. The device models, the controller port and the overlays were checked on Windows on 16 December: the headless run stopped where Linux's did, with every counter the same (`E:\OpenMKSF-work\RESULTS-muse-code-windows.md`).
- **Tests**: `python -B -m unittest discover tests`, 77 of them. `test_emit.py` compiles generated C and compares it with `tests/mips_ref.py`, a separate interpreter, on directed and random code; `test_runtime.py` runs small programs over the BIOS's interrupt handling, the device models, the controller port, overlays, host fibers, GTE commands, VRAM transfers and the GPU's drawing, the MDEC and the SPU (its mix can be captured with `HARNESS_SOUND`).
- **RecompOne checked.** MIT and the nearest working design to ours, but its `psyq.json` is SDK code and its SPU reverb and poly-line handling follow DuckStation's. No file has been reviewed for porting yet; nothing in `runtime/` comes from it.

## Open threads, roughly in order

Library identification for the first game is complete. A second surveyed PSY-Q game would let us compare signature sets across titles. See the [roadmap](roadmap.md) for remaining runtime and player work.

## Gotchas

- In a PS-X EXE everything (code, data, strings, tables) is in the one text segment; only control flow tells code from data. Counting opcodes over the whole segment counts data as code.
- The libraries keep most register addresses in variables, so a scan for `lui 0x1F80` alone finds almost nothing (4 functions in *Special Forces*); the variables find 78.
- `extract` writes files with Form 2 sectors (movies, XA audio) as raw sectors, not as their nominal size.
- **What a wait names is what the loop reads, not always what it waits for.** The first wait listed `GPUSTAT` and timer 1 because libcd's `CD_cw` calls `VSync(-1)` for its timeout while it waits for a flag the CD interrupt sets. The call chain in the report shows which.
- **libcd has its own timeouts** (`VSync(-1)` + 960, or 0x3C0000 tries), so with `--waits` it carries on with errors rather than hanging.
- **Timeouts that count loop passes need roughly real instruction costs.** At one cycle an instruction, a frame lasted far too many passes and libetc's `VSync` reported a timeout. Loads, stores, `MULT`, `DIV` and GTE commands now cost what psx-spx says, roughly.
- **`EnterCriticalSection` and `ExitCriticalSection` act on status register bits 0 and 10 here.** The BIOS clears or sets bits 2 and 10 inside the `SYSCALL` exception, and the `RFE` on the way out moves bit 2 to bit 0. Our `SYSCALL` is answered natively with no exception, so the bits are set where they end up; with bits 2 and 10, no interrupt ever fired.
- **Registers the BIOS sets at boot start the way it leaves them.** libcd sends its first command before it writes the CD controller's interrupt enable register; psx-spx says the five enable bits are usually all set (1Fh), so the model starts with them on. At 0, `CdlNop` timed out.
- **The BIOS acknowledges root counter interrupts itself** (unless `ChangeClearRCnt` says not to) and delivers their events. Without that handler, timer 2's interrupt stayed raised, the CPU took it again at once, and libetc gave up with `intr timeout(0040:004d)`.
- **libgte patches the BIOS's exception handler** (`_patch_gte`, through `GetC0Table`). Our tables hold trap entries, not BIOS code, so the check for the code it patches fails and it moves on; that is harmless while interrupts are handled natively.
- `jr ra` is a C `return`. Code that sets `ra` to something else and jumps (context switches, `longjmp`) needs a native override, not the generated function. `setjmp`'s second return (the BIOS's `SaveState` and the custom exit) is the exception: the analysis makes it a function start, and the custom exit calls it.
- Generated code calls `psx_call` for every indirect call; an address with no function stops the run with the caller's address. Since 21 December the analysis also recompiles functions nothing refers to, so this should be rare: OpenMKSF dropped eight of its nine hand-added roots, and the ninth is an address in the middle of a library function. Add what is still missing to the game's config (`roots`, or `overlay_roots` by overlay name).
- **Overlays share regions, so the main program's calls into a region are meant for whichever overlay is loaded.** Taken as starts everywhere, `0x80122A80` landed on a delay slot inside a function of `level4b.ovr` and broke the emitter. Now a call target becomes an overlay's function start only where it is not inside code the overlay already has, and only if the code from there holds together as a function: in 11 of the 18 level overlays such an address lands on data.
- **A pad library may probe for a DualShock** (`43h`, `45h`). It does: *Special Forces*' library sends `42h`, `43h` and `45h` in rotation (the report now counts selections by command). The pad has been an analog pad with the configuration protocol since 16 December (`sio0.c`), because with `45h` unanswered the game called the controller disconnected in its first mission.
- **On Windows, `gcc` on PATH may be the wrong one.** Free Pascal installs a gcc 2.95 that cannot compile C11. The build scripts and the tests skip a compiler that fails a C11 probe; `CC` or `--cc` picks one explicitly.

## Housekeeping

- Commits as `Claude <noreply@anthropic.com>` for Red, as in katana-recomp.
- Keep `README.md`, this handoff and `NOTICE` in step when something lands; credit each AI collaborator who contributes in both.
