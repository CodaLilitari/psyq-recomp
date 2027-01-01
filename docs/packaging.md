# Packages for Windows and Linux

A port's release has nothing of the game in it. The player gives the launcher their own disc once; the package then translates the game, compiles it and links it with the port's engine, on their computer and without a network. A game that is [all C](#a-game-that-is-all-c) needs only its data from the disc. Two packages do that for [OpenEhrgeiz](https://github.com/CodaLilitari/OpenEhrgeiz), [OpenTerasKasi](https://github.com/CodaLilitari/OpenTerasKasi) and [OpenMKSF](https://github.com/CodaLilitari/OpenMKSF):

| | Windows x64 | Linux x64 |
| --- | --- | --- |
| Built by | [psxpackage.py](../tools/psxpackage.py), on Windows, or on Linux for a port with [a launcher of its own](#one-launcher-of-the-ports-own) | [psxpackage_linux.py](../tools/psxpackage_linux.py), on Ubuntu 22.04 |
| Launcher | the game's `launcher/Launcher.cs` (.NET Framework 4.8), or its `launcher/launcher.c` | [linux/launcher.c](../tools/linux/launcher.c) with the game's `launcher/linux/` (SDL3), or its `launcher/launcher.c` |
| Compiler, from [llvm-mingw 20261215](https://github.com/mstorsjo/llvm-mingw/releases/tag/20261215) | Clang and LLD 23.1.8 for Windows | the same release for Linux |
| Python | 3.13.15, the embeddable package from python.org | 3.13.18 from [python-build-standalone](https://github.com/astral-sh/python-build-standalone), without the modules setup never loads |
| SDL3 | 3.4.2, the official build | 3.4.22, built by [build_sdl3.sh](../tools/linux/build_sdl3.sh) |
| Needs | Windows 10 or 11 | glibc 2.35 or newer, and what every desktop has: libstdc++, zlib, zstd |
| File | `NAME-US-win64.zip` | `NAME-US-linux-x64.tar.gz` |

A port that is not for one region passes `region=""` to both packagers, and has `NAME-win64.zip` and `NAME-linux-x64.tar.gz`. Its updater asks for those.

Every download is pinned by its SHA-256. [get_build_tools.py](../tools/get_build_tools.py) fetches them.

## What the two share

- **`launcher/setup_game.py`** in each game checks the disc, builds the player and starts it. What differs between the systems is in [psxhost.py](../tools/psxhost.py): file names, the folder for the user's files (`%LOCALAPPDATA%` or `$XDG_DATA_HOME`, usually `~/.local/share`), and the commands that compile and link.
- **[psxupdate.py](../tools/psxupdate.py)** looks for a newer release if the player wants that, and installs the file for its own system beside the current folder. It takes regular files only and checks sizes, the SHA-256 that GitHub publishes and the package's own digest first.
- **[psxmcp.py](../tools/psxmcp.py)** offers the installed game to a local MCP client ([agent.md](agent.md)), if the port has a `launcher/agent.json`.
- **Online play.** Use the same simulation in the Windows and Linux packages. If the release includes two engines, distinguish them in the handshake.

## Python packages for a port's own tools

The Python in both packages has the standard library only. If something a port does on the player's computer needs more, its packagers name it: `wheels=("numpy", "pillow")`. [psxpackage.py](../tools/psxpackage.py) has the list to choose from (`WHEELS`), with the files on PyPI for both systems and their SHA-256, and `get_build_tools.py windows|linux FOLDER numpy pillow` downloads them. Setup installs nothing. The files go where the package's own Python finds them, without tests, type stubs and headers, and the licences go into `app/notices` too. NumPy and Pillow take 45 MB more on Windows and 65 MB on Linux, a third of that in the download. If `setup_game.py` names the modules in `MODULES`, [check_package.py](../tests/check_package.py) imports them.

## A game that is all C

Once a project has written its whole game in C ([port.md](port.md#all-of-it-in-c)), the program is made with the package, like any other. Both packagers take such games as `ports`, by the name they have in `app/engine`:

```python
ports={"slus_00824": psxpackage.Port(config="config/slus_00824.json", sources=("process_kernel.c", "added/remains.c", ...),
                                     overlays=(("level1.ovr", 20596, 0x80122600), ...))}
```

`sources` are files of the project's `src/`, `folder` is where the game's C is (`port` if nothing is said), and `overlays` have a name, a size and a load address. The build needs no disc. The Windows and Linux packagers define `PSYQ_PORT_ONLY=1` for each finished program, so it can select a C entry point and explicitly register its overlays. They leave it undefined when compiling objects for a translated game. `setup_game.py` copies the program from `app/engine` in place of compiling one, and names it in `FINISHED`, not in `TARGETS`, so that [check_package.py](../tests/check_package.py) starts it. A package can have both kinds: *OpenMKSF* has the finished retail game, and a compiler for the prototype, which has other code.

### Two players for the same disc

A project can pass both `sources` and `ports` for one disc. For example, [OpenTerasKasi](https://github.com/CodaLilitari/OpenTerasKasi/blob/main/tools/package_windows.py) supplies objects for Classic and builds `motk-native` from C on the build host. Its setup uses one copy of the disc data. A player who selects Native C first can add Classic later from those files.

- Give each program a distinct name. List the translated target in `TARGETS` and the finished one in `FINISHED`. [test_psxpackage.py](../tests/test_psxpackage.py) exercises the two kinds of build.
- In the shared [Linux launcher](../tools/linux/launcher.c), define `GAME_NATIVE` as the checkbox label, and `GAME_NATIVE_TEXT` and `GAME_CLASSIC_TEXT` as a sentence about each player. The launcher remembers `c-port=on` or `c-port=off` and forwards `--native` for local and online play. A new installation begins with the finished player. Whoever has a game installed and has not chosen yet keeps Classic. The project's Windows launcher and setup script must handle that choice too. Leave the macro undefined for a single engine.
- A game whose two simulations differ can give one a distinct ID with `psx_net_extension` before starting the session. Check a mixed pair as well as two matching peers.

## One launcher of the port's own

A port that has `launcher/launcher.c` gets that as its launcher, in both packages. It is a C23 program on SDL3, usually on [linux/ui.h](../tools/linux/ui.h): text, buttons, fields, focus by keyboard and gamepad, and the window, all drawn in software. The port defines `GAME_NAME` and the `GAME_` colors, includes that header and writes `run_page()`. `GAME_BUTTON` can draw the buttons another way. [OpenMKSF's](https://github.com/CodaLilitari/OpenMKSF/blob/main/launcher/launcher.c) has two editions, a page of settings and a list of levels.

- The port also has `launcher/icon.ico` for Windows, one `launcher/Start here.txt`, and any tables the launcher and `setup_game.py` read as `launcher/*.tsv`. They go into `app/`.
- **On Windows** SDL3.dll is in `app/engine`, not beside the launcher. It is linked to load late, so the launcher loads it by its path first (`wWinMain` in OpenMKSF's).
- **The Windows package can be built on Linux**, with the same release of the compiler made for Linux, which `get_build_tools.py linux` downloads. One job can build both.
- **On Windows other programs can read the page and press its buttons:** screen readers, tests, agents. `ui.h` writes down every text, button and field while it draws them, and [windows/access.h](../tools/windows/access.h) answers with them through Microsoft Active Accessibility, which UI Automation reads too. A press takes the way of the Enter key and works while the window is in the background. A port gets this without doing anything. It can say more with `CHOICE`, for buttons of which one is chosen, and with `named`, for a button whose label needs the row it stands in (*The dead: Stay*).
- **A press counts where Windows says it was.** SDL puts it where it last saw the mouse. When the pointer has just jumped into the window, as remote control does it, that could be another button.
- `PAGES` in `setup_game.py` names the pages that [check_package.py](../tests/check_package.py) has the launcher draw.

## Additional editions

A game can declare optional setup utilities with the packagers' *helpers* keyword. Each tuple gives an output name, a C source path relative to the game's source directory and a preprocessor definition. Both builders compile these on the build host, before the package reaches the player. The utilities ship without any original game files.

In a multi-edition Linux launcher, the game's launcher header defines *GAME_EDITIONS*, names the media and feature options, and supplies the edition and music lookups. Its *editions.h* owns the file fields, preferences, edition checks and pages. The optional *GAME_MEDIA_OPTIONS* callback can infer the edition from the supplied files and reject incompatible combinations. A launcher without these definitions keeps the single-disc flow.

Define `GAME_OPT_IN_1` and `GAME_OPT_IN_2` together to forward two independent, initially disabled switches. The game's page reads and writes `options.enabled[0]` and `options.enabled[1]`. The common settings reader accepts ten lines. Treat absent opt-in lines in older settings files as off. The Windows launcher and setup script must use the same option names and defaults.

The game can export *EDITION_PAGES* and *BOARD_TARGETS* from its setup module for [check_package.py](../tests/check_package.py). The latter verifies clean failure without the required board media. A five-frame launch with real board media and a longer recorded fight still need local testing.

A port can also pass `programs=[("example-tool", ["main.c", "draw.c"], "EXAMPLE_SDL")]` to both packagers for an independent C11 application. Each entry names the executable, its sources under `src/` and the definition enabling the window. The builders link only those sources, SDL3 and host system libraries. They add the program to `app/engine` before calculating the package digest. On Linux it finds SDL3 in the same directory. On Windows the build of these and of the port's own sources can use a few additional headers from the checked compiler archive, among them `errno.h`, `fcntl.h` and `math.h` (`MORE_HEADERS` in [psxpackage.py](../tools/psxpackage.py)). They are not in the package. A source of the engine that needs another one has to be added there, and a test says so. See [the source checks](../tests/test_psxpackage.py) and the two packagers above.

## The Picture page

The Linux launcher has a page for the picture if the game's launcher header defines `GAME_PICTURE`, a sentence of its own about these options. The Windows launcher of [OpenTerasKasi](https://github.com/CodaLilitari/OpenTerasKasi/blob/main/launcher/Launcher.cs) has the same page. It offers:

| Setting | What the setup script gets |
| --- | --- |
| 4:3 or widescreen | `--widescreen` |
| Sharpness 1×, 2×, 4× or 8× | `--res-scale N` |
| Steady 3D | `--plain-3d` if it is off |
| Smooth textures | `--smooth-textures` |
| Full screen | `--fullscreen` |
| Life bars and names, or whatever `GAME_DISPLAY` is called | `--display WORD` |
| Skip movies, or whatever `GAME_SKIP_MOVIES` says | `--skip-movies` |

The last box is only there if the header defines `GAME_SKIP_MOVIES`, its label, and `GAME_SKIP_MOVIES_HELP`, the line for `--help`. The row above it is only there if the header defines `GAME_DISPLAY`, its title, with `GAME_DISPLAY_OPTIONS`, the words, and `GAME_DISPLAY_NAMES`, what the page calls them. It is for games that can [draw their display anew](presentation.md#a-drawing-over-the-picture). The first word is what a player gets at first, and the last one the game's own display, for those who have chosen the console's sharpness. This choice has a line of its own in `launcher.ini`, so that an older launcher still reads the other one.

The script translates them for the player, because only the port knows what "steady" means for its game: OpenTerasKasi passes `--option smooth=1`. Both launchers keep the choice in the same line of `launcher.ini`. Online, both players need the same screen shape. The rest is up to each of them.

## A page for what is made from other games

A port can build optional content from a player's own PC games, as [OpenTerasKasi](https://github.com/CodaLilitari/OpenTerasKasi/blob/main/docs/roster.md) does with extra fighters. Define `GAME_ADDON` in the game's Linux launcher header to enable the page. The player can choose where the games are, build once and switch the result on and off.

Use the same order for `GAME_SOURCES` (one to three long options), `GAME_SOURCE_NAMES` (display labels) and `GAME_ADDON_EXAMPLES` (preview paths). The launcher derives the row count from the options. Every row has a folder chooser. To let one row also accept an image, define `GAME_SOURCE_IMAGE` as its zero-based index and `GAME_SOURCE_FILTER` as an SDL filter such as `"cue;bin;iso;img"`. The image and folder buttons populate the same path. The port handles validation and reads the selected source.

With `GAME_ADDON` set to `"roster"`, the launcher calls `setup_game.py` as follows.

| Option | What setup does |
| --- | --- |
| `--roster-state` | Prints a line for each configured source, `NAME=PATH`, with nothing behind the `=` if it is not found, and `roster=` with a sentence about what has been built. The names are those of the options in `GAME_SOURCES`, without their dashes. |
| `--build-roster`, with the paths as given in `GAME_SOURCES` | Builds and exits. A line that ends with `(3 of 40)...` moves the progress bar, and the last line stays on the page. |
| `--roster` | Plays with it. Online it is left out. |

The page offers to play with it once `GAME_ADDON_FILE` is there, a file in the folder of the installed game. The choice is a line of `launcher.ini`, `roster=on` or `roster=off`. If `setup_game.py` has `ASKS = (("&Fighters", "Nothing is built yet"),)`, [check_package.py](../tests/check_package.py) presses that button of a Windows launcher made with Windows Forms and waits for the answer. The other definitions are texts: see [the header](https://github.com/CodaLilitari/OpenTerasKasi/blob/main/launcher/linux/launcher.h).

## The Linux player

Linking a program normally needs a distribution's development packages. Setup must not ask for those, so the package brings the three things that linking would take from them:

- [`include/string.h`](../tools/linux/include/string.h): all that translated code needs of the C library's headers. A [test](../tests/test_psxhost.py) keeps it that way.
- [`start.s`](../tools/linux/start.s): the first instructions of a program, written from the System V ABI.
- `libc-names.so`: a list of the C library functions the engine calls, with their versions and nothing behind them. The packager makes it from a program linked on the build system, then links again with the list alone and checks that both programs start and ask for the same.

The player runs at a fixed address. Position-independent code, or the game's code in a library of its own, took a quarter to a third more processor time in *Ehrgeiz*'s fighter, because the address of the game's RAM then takes a register in every function. The stack, the heap and all libraries are still placed at random.

## Checking a package

[check_package.py](../tests/check_package.py) tries an unpacked package without a disc. A small PlayStation program of our own takes the way a game takes, once for each program of the port; the launcher draws its pages; the updater reaches GitHub. On Windows it also opens the launcher. The window has to come up in the middle of the screen, and a button has to take a click while another window covers it. A message box in its place, for example about a missing font, fails the check with its text. The games' `Packages` workflow does this on Windows and on Ubuntu, Debian, Fedora, Arch Linux and openSUSE.

That leaves the game itself: a release still needs a setup from the real disc and the recorded runs, on both systems, before it goes out. The games' `docs/releasing.md` has the steps.
