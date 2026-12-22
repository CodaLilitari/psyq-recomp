# Offline player protocol

The [SDL player](../runtime/play.c) has two protocols for deterministic offline tests. Both pause at the same frame boundary. Run the game’s launcher once with your supported disc, then configure the matching MCP adapter. Only the calling client receives requested game images. Use a trusted client as it may forward those images to a model.

| Windows project | Native mode | MCP setup |
| --- | --- | --- |
| OpenMKSF retail or prototype | `--agent-stdio`, one controller | [OpenMKSF setup and recorded routes](https://github.com/CodaLilitari/OpenMKSF/blob/v0.1.0-preview.2/docs/agent.md) |
| OpenEhrgeiz and OpenTerasKasi | `--agent`, two controllers | [Shared adapter](#use-from-an-mcp-client) |

## Use from an MCP client

For OpenEhrgeiz and OpenTerasKasi, complete [one-time Windows setup](../README.md#play-on-windows) with your original disc. Once the launcher shows **Ready to play**, close it before starting a separate MCP session. In the unpacked release folder, print the installation-specific stdio entry.

~~~powershell
.\app\python\python.exe -I -B -X utf8 .\app\psxmcp.py --print-config
~~~

Review the paths before configuring your client. Generate a new entry if you move or update the release. The server reads newline-delimited JSON-RPC on stdin and writes replies on stdout. It supports initialization, ping and [MCP tool discovery and calls](https://modelcontextprotocol.io/specification/2025-11-25/server/tools). Only the client receives requested images. A client may share them with a model.

1. Call **start** with an empty object for frame 1, or select a preset advertised by **tools/list**. Each preset starts a fresh, offline instance. The server checks the installed release and file hashes before starting.
2. Call **state** to inspect the target, frame, cycle count and last button masks. A stopped session reports only its running flag.
3. Call **step** with one hold or a sequence. For example, the following arguments hold both pads for six frames, then release both for four frames.

~~~json
{"sequence":[{"frames":6,"p1":["right","cross"],"p2":["left"]},{"frames":4}]}
~~~

4. Call **screenshot** to read the current CPU frame without advancing it. The response contains a PNG plus the SHA-256 of the source P6 file for comparison with reference runs. It never captures the desktop.
5. Call **stop** to close the child and remove its temporary directory. End of input also stops the child. Each server owns one session. It cannot attach to another process.

A step accepts 1 to 128 holds totaling up to 7,200 frames. The adapter allows 120 seconds for player responses per call. A transition into a different executable ends the session. Restart at a named preset for the next executable. This mode provides no memory cards, hardware input, game window, audio output or network connection.

A game whose programs hand state to each other can define `start_options(game, manifest, target, folder)` in its setup module. The adapter appends the options it returns to the player's command. OpenEhrgeiz uses it to start its fighter with the settings its title program writes.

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

The [play front end](../runtime/play.c) provides a local stdio interface for test harnesses and game-specific adapters. Use Preview 3 or later. The second controller stays disconnected. This mode is mutually exclusive with `--agent`. Start a fresh process in a private, writable directory and connect separate stdin, stdout and stderr pipes.

```sh
play GAME.EXE --agent-stdio --disc GAME.BIN
```

Supply a matching boot file and disc. The usual `--stack`, `--disable-device` and `--vram-in` options apply. Agent sessions run on the CPU without physical input, a presentation window, a memory card file or netplay. They reject script, capture path and network options before launching. The caller owns process lifetime and should set a timeout.

Send one ASCII command per line. The first pause is at virtual frame 1. Send `state` to receive the initial reply. For every command except `quit` expect one JSON object on its own line on stdout. Keep diagnostics and guest output on stderr separate.

| Request | Behavior |
| --- | --- |
| `state` | Report the paused frame, cycle counter and last latched controller mask without advancing. |
| `step 12 16` | Hold Up on port one for twelve frames. From frame 1 the next reply is at frame 13. |
| `step 1 0` | Release all buttons and advance one frame. |
| `shot` | Write the paused CPU display to `agent.ppm` in P6 format and return the current state. Read and remove the file before requesting another. An existing file is never overwritten. |
| `quit` | Exit without another reply. Closing stdin also ends the session at the next pause. |

Successful replies have integer `frame`, `cycles` and `buttons` fields. An `error` field signals a rejected command or failed operation. An unexpected EOF during a step means the caller needs to check the process result and discard incomplete work.

Step counts are decimal integers from 1 through 7,200. Button masks are decimal integers from 0 through 65,535, with set bits denoting presses in [PSX_PAD order](../runtime/devices.h). For example, Up plus Cross is `16400`. The mask supplied at paused frame F is applied before that frame's game input poll and held through F + count − 1. Pausing and inspecting the result consumes no guest time.

[Front-end tests](../tests/test_frontends.py) compare scripted and stepped input, CPU frames, malformed commands, guest logging and shutdown. The [OpenMKGold agent workflow](https://github.com/CodaLilitari/OpenMKGold/blob/548f171bd0fad78d36c53b8451c3b70ea8171d72/docs/agent.md) informed the choice of an isolated, frame-stepped process. OpenMKSF supplies its own MCP adapter, installed game paths, presets and updates.
