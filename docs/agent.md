# Offline player protocol

The [SDL player](../runtime/play.c) accepts a dedicated --agent mode for deterministic controller tests. Its [MCP adapter](../tools/psxmcp.py) supplies fixed local paths, a temporary working directory and project-specific presets. The client projects package the adapter with their own installation check, reference scripts and preset list. Complete [one-time Windows setup](../README.md#play-on-windows) with your original disc. Once the launcher shows **Ready to play**, close it before starting a separate MCP session.

## Use from an MCP client

In the unpacked Windows release folder, print the installation-specific stdio entry.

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

## Implement a client for the raw player

Launch a player built for the relevant target in an empty working directory. Pass the matching executable as the positional argument, --agent and only the normal --disc, --stack and --disable-device options as needed. Use separate pipes for stdin and stdout. Keep diagnostics on stderr.

The player pauses at the first vertical blank and replies with READY followed by the decimal frame and CPU cycle count. It stops at the next command boundary after each request. Each line ends with a newline.

| Request | Result |
| --- | --- |
| STEP 6 16384 8 | Hold P1 Cross and P2 Start for six frames and reply with READY at the next pause. |
| SHOT | Write agent.ppm in the working directory, close it and reply with SHOT. |
| STOP or end of input | Exit normally at a command boundary. |

STEP takes a positive decimal count up to 7,200 and two unsigned decimal 16-bit masks. From least to most significant bit, the names are select, l3, r3, start, up, right, down, left, l2, r2, l1, r1, triangle, circle, cross and square. Zero releases a pad. Each pause occurs inside the frame hook. The CPU cycle count can differ slightly from a report written after exiting the guest loop at the same frame.

See the [compiled pipe tests](../tests/agent_cases.py) and [adapter tests](../tests/test_psxmcp.py). These use synthetic data. For an end-to-end check, compare each named checkpoint's screenshot hash with its case in the client project's data/runs-us.json. Keep generated images and local builds private.
