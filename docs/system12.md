# Namco System 12

Use `--target system12` for a MIPS program stored in a System 12 ROM. Both [psxscan](../tools/psxscan.py) and [psxrecomp](../recomp/psxrecomp.py) understand the same program layout. The headless runner, SDL3 player and offline agent can use that target too.

OpenEhrgeiz is the first tested port. Its [arcade configuration](https://github.com/CodaLilitari/OpenEhrgeiz/blob/main/config/arcade.json) describes the program in both EG2 and EG3. Its [board adapter](https://github.com/CodaLilitari/OpenEhrgeiz/blob/main/src/arcade/s12_glue.c) and sound driver live with the game. Other titles need their own hardware research and validation.

## Starting a port

Work outside the repository with a verified dump of your own board. Identify what the boot code copies to RAM, where it transfers control and which register values it supplies. The toolkit currently handles one contiguous, uncompressed program region. Keep the archive checks, chip names and the evidence for the layout in the port.

The following `board.json` describes the **invented test program** from [the target tests](../tests/test_system12_target.py). Replace every value for your board.

```json
{
  "system12": {
    "offset": "0x40",
    "size": 2048,
    "load": "0x80210000",
    "entry": "0x80210004",
    "gp": "0x80216000",
    "sp": "0x803fff00"
  }
}
```

| Field | Meaning |
| --- | --- |
| `offset` | Byte offset into the **combined** program region, after joining byte lanes |
| `size` | Bytes to copy, including any padding used by the port |
| `load` | Destination in the board's 4 MiB of main memory |
| `entry` | First guest instruction inside that block |
| `gp`, `sp` | Initial global pointer and stack pointer |

Use integers or quoted hexadecimal values. All six fields are mandatory, unsigned and word aligned. The loader checks the source span, destination span, entry and pointers. A stack at the upper boundary of RAM is allowed. Other recompiler settings such as `roots`, `wrappers` and `overrides` sit alongside `system12`.

## Scan and recompile

Run from the toolkit root with a dedicated external build directory. For a reconstructed program region use these commands.

```sh
python -B tools/psxscan.py ../board/mainrom.bin --target system12 --config ../board/board.json --tsv ../board/functions.tsv
python -B recomp/psxrecomp.py ../board/mainrom.bin --target system12 --config ../board/board.json --out ../board/gen
```

For two equal-sized program chips supply the even byte lane first and the odd byte lane separately. Both commands accept this form.

```sh
python -B recomp/psxrecomp.py ../board/even.bin --odd-rom ../board/odd.bin --target system12 --config ../board/board.json --out ../board/gen
```

The [loader](../recomp/system12.py) interleaves bytes in memory. It cannot tell you if you swapped the chips or chose another revision. Verify the program region against your port's expected digest. The report records two SHA-256 values, one for the combined ROM and one for the generated load image. Two different ROM revisions can carry the same executable slice.

A `system12` layout selects the target when `--target` is omitted from the scanner or compiler. `--base` is reserved for raw overlays. Ordinary PS-X EXE builds work as before. For each System 12 build the compiler writes the normal C and report files and a local `system12.exe`. This last file contains a 2,048-byte PS-X EXE load record and the selected MIPS code. **Keep it private with the ROMs, generated C and compiled player.** Supply the load image to the linked runner. It is a data file, even on Windows.

## Run and check

Link the generated code with the runtime and your port's adapter. The following commands assume the adapter can find the rest of the board data in its working directory.

```sh
./headless gen/system12.exe --target system12 --frames 60 --report run.txt
./play gen/system12.exe --target system12
./play gen/system12.exe --target system12 --agent
```

The runtime target selects **4 MiB main RAM and 2 MiB VRAM** before loading the image or a VRAM snapshot. The report gives the selected profile and actual capacities. `--agent-stdio` also takes this flag. With [psxagent](../tools/psxagent.py) pass `target="system12"`. The default PlayStation profile uses 2 MiB and 1 MiB. Individual `--ram-4mb` and `--vram-2mb` options remain available for ports with special memory needs.

The port must supply board I/O and ROM banking through the [external bus interface](../runtime/devices.h), plus any needed peripheral, sound, input and timing behavior. Run the reference path first. Compare deterministic inputs, frame captures, RAM, VRAM and audio when replacing individual functions with [native code](architecture.md#native-wrappers). For online play include the verified revision and all simulation-relevant board state in the [compatibility checks](../runtime/net.h).

## Test without ROMs

```sh
python -B -m unittest discover tests -p "test_system12*.py"
```

The suite constructs small programs and checks byte lanes, the load record, function discovery above 2 MiB, RAM and VRAM sizes, agent access, bus hooks, media handling and invalid inputs. It requires a C compiler. For the data-backed checks see [OpenEhrgeiz's native port notes](https://github.com/CodaLilitari/OpenEhrgeiz/blob/main/docs/native-port.md).
