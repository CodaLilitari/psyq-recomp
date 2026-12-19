# Controlling a paused player

The [play front end](../runtime/play.c) provides a local stdio interface for test harnesses and game-specific adapters. Build with the current runtime. Start a fresh process in a private, writable directory and connect separate stdin, stdout and stderr pipes.

```sh
play GAME.EXE --agent-stdio --disc GAME.BIN
```

Supply a matching boot file and disc. The usual `--stack` and `--disable-device` options apply. Agent sessions run on the CPU without physical input, a presentation window, a memory card file or netplay. They reject script, capture path and network options before launching. The caller owns process lifetime and should set a timeout.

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

[Front-end tests](../tests/test_frontends.py) compare scripted and stepped input, CPU frames, malformed commands, guest logging and shutdown. The [OpenMKGold agent workflow](https://github.com/CodaLilitari/OpenMKGold/blob/548f171bd0fad78d36c53b8451c3b70ea8171d72/docs/agent.md) informed the choice of an isolated, frame-stepped process. MCP framing, installed game paths, presets and updates stay in the game project.
