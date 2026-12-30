# Offline player protocol

The [SDL player](../runtime/play.c) has two protocols for deterministic offline tests. Both pause at the same frame boundary. The [headless runner](../runtime/headless.c) speaks the single-player one too, and [psxagent.py](../tools/psxagent.py) drives either from Python ([below](#from-python)). Run the game’s launcher once with the supported media for that edition, then configure the matching MCP adapter. Only the calling client receives requested game images. Use a trusted client as it may forward those images to a model.

| Project | Native mode | MCP setup |
| --- | --- | --- |
| OpenMKSF retail or prototype | `--agent-stdio`, one controller | [OpenMKSF setup and recorded routes](https://github.com/CodaLilitari/OpenMKSF/blob/main/docs/agent.md) |
| OpenEhrgeiz and OpenTerasKasi | `--agent`, two controllers | [Shared adapter](#use-from-an-mcp-client) |

## Use from an MCP client

For OpenEhrgeiz and OpenTerasKasi, complete the one-time setup of the [Windows](../README.md#play-on-windows-or-linux) or [Linux package](packaging.md) with your own media. In OpenEhrgeiz v0.4.0, set up each desired edition separately. The package may supply an `agent_command` callback to resolve a named preset to a verified local player and its board files. A preset can name a packaged input script and frame count, or a recorded case. The adapter never imports media. Once the launcher shows **Ready to play**, close it before starting a separate MCP session. In the unpacked release folder, print the installation-specific stdio entry.

~~~powershell
.\app\python\python.exe -I -B -X utf8 .\app\psxmcp.py --print-config
~~~

~~~sh
./app/python/bin/python3 -I -B -X utf8 ./app/psxmcp.py --print-config     # Linux
~~~

Review the paths before configuring your client. Generate a new entry if you move or update the release. The server reads newline-delimited JSON-RPC on stdin and writes replies on stdout. It supports initialization, ping and [MCP tool discovery and calls](https://modelcontextprotocol.io/specification/2025-11-25/server/tools). Only the client receives requested images. A client may share them with a model.

1. Call **start** with an empty object for frame 1, or select a preset advertised by **tools/list**. Each preset starts a fresh, offline instance. The server checks the installed release and file hashes before starting. With a native-only OpenTerasKasi installation, select `native`, `native-title`, `native-select`, `native-fight` or `native-practice`. After building the optional fighters, `native-roster` plays a Practice round with them. The original presets use Classic. A launcher can implement `agent_input(entry, script)` to adapt a shared recording before stepping or checking graphics.
2. Call **state** to inspect the target, frame, cycle count and last button masks. A stopped session reports only its running flag.
3. Call **step** with one hold or a sequence. For example, the following arguments hold both pads for six frames, then release both for four frames.

~~~json
{"sequence":[{"frames":6,"p1":["right","cross"],"p2":["left"]},{"frames":4}]}
~~~

4. Call **screenshot** to read the current CPU frame without advancing it. The response contains a PNG plus the SHA-256 of the source P6 file for comparison with reference runs. It never captures the desktop.
5. Call **stop** to close the child and remove its temporary directory. End of input also stops the child. Each server owns one session. It cannot attach to another process.

A step accepts 1 to 128 holds totaling up to 7,200 frames. The adapter allows 120 seconds for player responses per call. A transition into a different executable ends the session. Restart at a named preset for the next executable. This mode provides no memory cards, hardware input, game window, audio output or network connection.

### Check a graphics card

Sessions draw with the processor, so they say nothing about a graphics card. For that there is a sixth tool, **graphics**. It plays a preset's recorded run in a game window, drawn by the card, and sends the last picture and what the player noticed. Presets without a recorded run are not offered.

~~~json
{"preset":"fight","driver":"vulkan","scale":8,"widescreen":true}
~~~

Only `preset` is needed. `scale` is 1, 2, 4 (the default) or 8 times the console's resolution. `driver` is `direct3d12` or `vulkan` on Windows and `vulkan` on Linux. Without it SDL chooses, as in the launcher.

| In the reply | What it says |
| --- | --- |
| `renderer`, `graphics_card` | Driver, scale and shape, then the card and its driver's version. `llvmpipe` and `Microsoft Basic Render Driver` are not cards: the processor drew. |
| `real_time` | Frames a second, the slowest frame, and how many took longer than the console has for one. The game needs 59.8 a second. |
| `sound` | The sound device that opened, or why none did. |
| `unlike_software_renderer` | At 1x in 4:3 only: the share of pixels that visibly differ from the software renderer's picture of the same frame. |

The run goes as fast as the computer allows and is silent. Its window never takes the keyboard and closes after the last frame. A call has 120 seconds; at 8x the processor alone can need more. What it cannot tell is how the sound sounds, how the motion looks at normal speed and whether a gamepad works.

A game's setup module can define `picture_options(scale, widescreen)`, which returns what its launcher adds to the player's command for that picture. At 1x that should be nothing but the console's own picture. Without the function the adapter asks for the scale and the shape alone. On Linux the server needs `DISPLAY` or `WAYLAND_DISPLAY`, and `XDG_RUNTIME_DIR`. Some clients do not hand them on; put them in the entry's `env` then.

### Try builds on a test PC

A new build would need someone at the PC each time, to set it up and to restart the client. [psxbench.py](../tools/psxbench.py) is for whoever makes the packages: a PC with a graphics card registers it once, and any build can then be tried there from a client. The packages do not contain it.

Give it a folder of its own, with [psxmcp.py](../tools/psxmcp.py) beside it, a folder `builds`, and a Python of 3.10 or later. The folder `app/python` of any package will do for that. The entry for the client:

~~~powershell
.\python\python.exe -I -B -X utf8 .\psxbench.py --print-config
~~~

1. Put packages into `builds` as GitHub built them. **builds** lists them with their SHA-256.
2. **setup** with `{"build":"NAME.zip"}` unpacks one and builds its game, from the copy of the disc that the game installed on that PC has. It only reads the installed game and leaves its saves alone.
3. **graphics** takes what is described above and asks the adapter of that package.

Everything stays in that folder: the package that was unpacked last and, for each game, a copy of the disc and the built player. Whatever lies in `builds` can be run, so let nobody else write there.

A game whose programs hand state to each other can define `start_options(game, manifest, target, folder)` in its setup module. The adapter appends the options it returns to the player's command. OpenEhrgeiz uses it to start its fighter with the settings its title program writes.

For either protocol, a game-specific launcher may pass `--target system12` with its local load image and adapter options. A standalone [Python agent](../tools/psxagent.py) accepts `Agent(runner, image, target="system12")`. Supply any port-specific media paths through the port's options because the Python agent runs in a temporary directory.

## Two-controller text protocol

Launch a player built for the relevant target in an empty working directory. Pass the matching executable as the positional argument, --agent and only the normal --disc, --stack, --disable-device and --vram-in options as needed. The last one starts from a 1 MiB video memory snapshot written by --vram-out, for a program that expects what an earlier one left there. Use separate pipes for stdin and stdout. Keep diagnostics on stderr.

The player pauses at the first vertical blank and replies with READY followed by the decimal frame and CPU cycle count. It stops at the next command boundary after each request. Each line ends with a newline.

| Request | Result |
| --- | --- |
| STEP 6 16384 8 | Hold P1 Cross and P2 Start for six frames and reply with READY at the next pause. |
| SHOT | Write agent.ppm in the working directory, close it and reply with SHOT. |
| STOP or end of input | Exit normally at a command boundary. |

STEP takes a positive decimal count up to 7,200 and two unsigned decimal 16-bit masks. From least to most significant bit, the names are select, l3, r3, start, up, right, down, left, l2, r2, l1, r1, triangle, circle, cross and square. Zero releases a pad. Each pause occurs inside the frame hook. The CPU cycle count can differ slightly from a report written after exiting the guest loop at the same frame.

See the [compiled pipe tests](../tests/agent_cases.py) and [adapter tests](../tests/test_psxmcp.py). These use synthetic data. For an end-to-end check, compare each named checkpoint's screenshot hash with its case in the client project's data/runs-us.json. Keep generated images and local builds private.

## Single-player JSON protocol

The [play front end](../runtime/play.c) provides a local stdio interface for test harnesses and game-specific adapters. The second controller stays disconnected. This mode is mutually exclusive with `--agent`. Start a fresh process in a private, writable directory and connect separate stdin, stdout and stderr pipes.

```sh
play GAME.EXE --agent-stdio --disc GAME.BIN
headless GAME.EXE --agent-stdio --disc GAME.BIN
```

`headless` has it since 22 December, and the commands in the second table are as new. The two programs share [agent.h](../runtime/agent.h) and answer alike; headless needs no SDL.

Supply a matching boot file and disc. The usual `--stack`, `--disable-device` and `--vram-in` options apply, and `--option NAME=VALUE` sets an option of the game's port. Agent sessions run on the CPU without physical input, a presentation window, a memory card file or netplay. They reject script, capture path and network options before launching. The caller owns process lifetime and should set a timeout.

Send one ASCII command per line. The first pause is at virtual frame 1. Send `state` to receive the initial reply. For every command except `quit` expect one JSON object on its own line on stdout. Keep diagnostics and guest output on stderr separate.

| Request | Behavior |
| --- | --- |
| `state` | Report the paused frame, cycle counter and last latched controller mask without advancing. |
| `step 12 16` | Hold Up on port one for twelve frames. From frame 1 the next reply is at frame 13. |
| `step 1 0` | Release all buttons and advance one frame. |
| `shot` | Write the paused CPU display to `agent.ppm` in P6 format and return the current state. Read and remove the file before requesting another. An existing file is never overwritten. |
| `quit` | Exit without another reply. Closing stdin also ends the session at the next pause. |

These look inside a run, change it, or go back in it:

| Request | Behavior |
| --- | --- |
| `peek 0x800b5248 4` | Add `words`, that many 32-bit words of main RAM (1 to 1,024) from an aligned address. |
| `poke 0x801195d0 0x10003` | Write a word of main RAM before the paused frame goes on. |
| `ram` | Write main RAM (2 MiB on PlayStation, 4 MiB on System 12) to `agent.ram`, under the same rules as `shot`. |
| `script` | Write everything given so far to `agent.txt` in the [`--input` format](../runtime/runner.h), pokes included. Running that file from the start comes to the same place. |
| `snap NAME` | Remember this moment under a name (1 to 31 letters, digits, `-` or `_`). The same name again replaces it. |
| `load NAME` | Go back to it. The reply is the state of that moment. A snapshot can be loaded any number of times. |
| `drop NAME` | Forget it. |

**Snapshots** are sleeping copies of the whole process, so they hold everything a run consists of: memory, the game's own threads, sound, and whatever the native replacements keep. They end with the session, take a few megabytes each, and need `fork`, so on Windows these three commands answer with an error. They are not save states, which have to outlive the program.

Successful replies have integer `frame`, `cycles` and `buttons` fields. An `error` field signals a rejected command or failed operation. If the game stops by itself, the session ends with the runner's [exit code](../README.md#runner-behavior) and the last lines on stderr give the reason and the functions it was in. An unexpected EOF during a step means the caller needs to check the process result and discard incomplete work.

Step counts are decimal integers from 1 through 7,200. Button masks are decimal integers from 0 through 65,535, with set bits denoting presses in [PSX_PAD order](../runtime/devices.h). For example, Up plus Cross is `16400`. The mask supplied at paused frame F is applied before that frame's game input poll and held through F + count − 1. Pausing and inspecting the result consumes no guest time.

### From Python

[psxagent.py](../tools/psxagent.py) starts a runner in a temporary directory, sends the commands and removes the directory afterwards. It needs only the standard library.

```python
from psxagent import Agent

with Agent("build/headless", "GAME.EXE", disc="GAME.BIN", options={"level": "sewers"}) as game:
    game.step(6200)
    game.step(10, "start")            # hold Start for ten frames
    game.step(700)
    game.snap("standing")
    for direction in ("up", "left", "right"):
        game.load("standing")
        game.step(60, direction, "cross")
        print(direction, game.frame, hex(game.peek(0x80010000)[0]))
        open(f"{direction}.png", "wb").write(game.png())
    game.save("route.txt")            # everything since power-on, for --input
```

An `AgentError` carries the runner's last lines when the game stops.

[Agent tests](../tests/test_agent.py) check the commands, snapshots, scripts and stops on both programs. [Front-end tests](../tests/test_frontends.py) compare scripted and stepped input, CPU frames, malformed commands, guest logging and shutdown. The [OpenMKGold agent workflow](https://github.com/CodaLilitari/OpenMKGold/blob/548f171bd0fad78d36c53b8451c3b70ea8171d72/docs/agent.md) informed the choice of an isolated, frame-stepped process. OpenMKSF supplies its own MCP adapter, installed game paths, presets and updates.
