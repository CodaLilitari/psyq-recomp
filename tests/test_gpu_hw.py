"""Optional SDL3 offscreen test. Windows uses SDL3_DIR, Linux uses pkg-config."""
import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from cc import CC, EXE, EXTRA_FLAGS, WINDOWS

HERE = Path(__file__).resolve().parent
RT = HERE.parent / "runtime"


@unittest.skipUnless(CC, "needs a C11 compiler")
class HardwareRenderer(unittest.TestCase):
    def test_native_vram_and_hd_display(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            env = os.environ.copy()
            if WINDOWS:
                if not env.get("SDL3_DIR"):
                    self.skipTest("set SDL3_DIR to the SDL3 development folder")
                sdl = Path(env["SDL3_DIR"]).resolve()
                lib = sdl / "lib" / "x64"
                shutil.copyfile(lib / "SDL3.dll", work / "SDL3.dll")
                flags = ["-I", str(sdl / "include")]
                if "gcc" in Path(CC).name.lower():
                    flags += ["-L", str(lib), "-l:SDL3.dll"]
                else:
                    flags += [str(lib / "SDL3.lib")]
            else:
                if not shutil.which("pkg-config"):
                    self.skipTest("needs pkg-config and SDL3")
                result = subprocess.run(["pkg-config", "--cflags", "--libs", "sdl3"],
                                        text=True, capture_output=True, timeout=15)
                if result.returncode:
                    self.skipTest("needs the SDL3 development package")
                flags = shlex.split(result.stdout)
                env.setdefault("SDL_VIDEO_DRIVER", "offscreen")
            binary = work / ("gpu-test" + EXE)
            sources = [HERE / "gpu_hw_probe.c", RT / "gpu.c", RT / "gpu_hw.c", RT / "png_io.c"]
            subprocess.run([CC, "-std=c11", "-O2", *EXTRA_FLAGS, "-I", str(RT), *map(str, sources),
                            *flags, "-o", str(binary)], check=True, cwd=work, timeout=120)
            result = subprocess.run([str(binary)], cwd=work, env=env, timeout=45, text=True, capture_output=True)
            if result.returncode == 77:
                self.skipTest(result.stderr.strip())
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            baseline = (work / "1x.ppm").read_bytes()
            self.assertEqual(baseline, (work / "restored.ppm").read_bytes())
            original = baseline.split(b"\n", 3)[3]
            for x in (96, 100):
                i = 3 * (256 * 8 + x)
                self.assertEqual(original[i:i+3].hex(), "0000ff", result.stdout + result.stderr)
            edited = (work / "edited.ppm").read_bytes().split(b"\n", 3)[3]
            for x, y, rgb in [(54, 20, "0000ff"), (67, 32, "0000ff"), (78, 20, "ffff00"),
                              (64, 8, "00ff00"), (96, 8, "00ff00"), (100, 8, "0000ff")]:
                i = 3 * (256 * y + x)
                self.assertEqual(edited[i:i+3].hex(), rgb, (x, y))
            self.assertNotEqual(edited, baseline.split(b"\n", 3)[3])
            # A quad shaded from 0 at x=10 to 255 at x=110. With its right edge four times as far away, the middle of
            # the screen shows a fifth of the way along it. The position of the edges must not move.
            red = lambda name, x, y=60: (work / name).read_bytes().split(b"\n", 3)[3][3 * (256 * y + x)]
            for x, plain, leaning in [(12, 5, 1), (60, 128, 51), (85, 191, 109), (107, 247, 227)]:
                self.assertAlmostEqual(red("upright.ppm", x), plain, delta=2, msg=f"plain at {x}")
                self.assertAlmostEqual(red("leaning.ppm", x), leaning, delta=2, msg=f"in perspective at {x}")
            for name in ("upright.ppm", "leaning.ppm"):
                self.assertEqual([red(name, x) for x in (9, 110)], [0, 0], name)
                self.assertEqual(red(name, 0x90, 0x28), 255, name)
            # The kept picture has all bits of the colors, and what was painted over it later does not matter. Next to it
            # the same texture as the game sees it. With nothing kept, that is shown everywhere.
            for name, scale, row in [("kept.ppm", 1, ["010203", "090a0b", "111213", "191a1b"]),
                                     ("kept2x.ppm", 2, ["010203", "090a0b", "111213", "191a1b"]),
                                     ("unkept.ppm", 1, [None, None, "ffffff", "ffffff"])]:
                rgb = (work / name).read_bytes().split(b"\n", 3)[3]
                for y in (100, 101):
                    for x, color in zip((208, 209, 210, 211, 216, 200), [*row, "ffffff", "ffffff"]):
                        at = 3 * scale * (256 * scale * y + x)
                        if color:
                            self.assertEqual(rgb[at:at+3].hex(), color, f"{name} at ({x},{y})")
            # The port's own drawing is in the kept picture too: its upper left quarter there, seen with the picture's own colors
            # added to nothing. Outside of it the kept picture is as before.
            rgb = (work / "kept-boxes.ppm").read_bytes().split(b"\n", 3)[3]
            for (x, y), color in {(208, 100): "00ff00", (209, 100): "00ff00", (210, 100): "111213", (211, 100): "191a1b",
                                  (208, 101): "010203", (209, 101): "090a0b", (216, 100): "ffffff"}.items():
                at = 3 * (256 * y + x)
                self.assertEqual(rgb[at:at+3].hex(), color, f"kept with a box at ({x},{y})")
            # At 2x: a line and a column that the console shows whole, blended once, also when it takes two halves. The last
            # triangle has exact corners and stays a wedge.
            rgb = (work / "holograms.ppm").read_bytes().split(b"\n", 3)[3]
            blue = lambda x, y: rgb[3 * (512 * y + x) + 2]  # noqa: E731
            for y, want in [(40, 255), (48, 128), (56, 128)]:
                for row, inside in ((y - 1, 0), (y, 1), (y + 1, 1), (y + 2, 0)):
                    found = {blue(x, row) for x in range(40, 120)}
                    self.assertTrue(all(abs(v - want * inside) <= 1 for v in found), (y, row, found))
                    self.assertEqual([blue(39, row), blue(120, row)], [0, 0])
            for y in range(39, 121):
                self.assertEqual([blue(x, y) for x in range(159, 163)], [0, 255, 255, 0] if 40 <= y < 120 else [0] * 4, y)
            self.assertEqual([blue(44, 65), blue(116, 65)], [0, 255])
            # At 1x with the console's colors: what the software renderer draws.
            rgb = (work / "crowd.ppm").read_bytes().split(b"\n", 3)[3]
            vram = (work / "crowd.bin").read_bytes()
            different = sum(rgb[3 * i + k] >> 3 != (int.from_bytes(vram[2 * i:2 * i + 2], "little") >> 5 * k & 31)
                            for i in range(256 * 240) for k in range(3))
            self.assertLess(different, 256 * 240 * 3 // 100, "of 184320 values, most of them in lines")
            # The picture on the screen: 4:3 whatever its pixels are, with bars beside it on a wide screen unless the game's port
            # arranges flat pictures itself. A movie of 128 lines keeps its cinema shape, as wide as the window is. In a window of
            # an odd size the picture still begins and ends with a whole pixel.
            for name, x0, y0, x1, y1 in [("tv", 0, 0, 640, 480), ("tv-odd", 0, 0, 639, 479), ("tv-odd-wide", 159, 0, 1119, 720), ("tv-flat", 160, 0, 1120, 720), ("tv-arranged", 0, 0, 1280, 720),
                                         ("movie", 0, 112, 640, 368), ("movie-wide", 0, 104, 1280, 616)]:
                dims, _, rgb = (work / f"{name}.ppm").read_bytes().split(b"\n", 3)[1:]
                w, h = map(int, dims.split())
                lit = lambda x, y: any(rgb[3 * (w * y + x):][:3])  # noqa: E731
                self.assertTrue(all(lit(x, y) for x in (x0, x1 - 1) for y in (y0, y1 - 1)), name)
                self.assertFalse(any(lit(x, h // 2) for x in (x0 - 1, x1) if 0 <= x < w), name)
                self.assertFalse(any(lit(w // 2, y) for y in (y0 - 1, y1) if 0 <= y < h), name)
            # Enlarged, the picture is smooth, but nothing of what lies beside it in video memory gets into its edges.
            for name in ("framed", "framed2x"):
                rgb = (work / f"{name}.ppm").read_bytes().split(b"\n", 3)[3]
                self.assertEqual({rgb[i:i + 3] for i in range(0, len(rgb), 3)}, {b"\xff\0\0"}, name)
            # The port's own drawing in the window, over a red picture: in the same units on every screen, from the picture's edge.
            for name, right in [("tv-boxes", 1120), ("wide-boxes", 1280)]:
                rgb = (work / f"{name}.ppm").read_bytes().split(b"\n", 3)[3]
                pixel = lambda x, y: rgb[3 * (1280 * y + x):][:3]  # noqa: E731
                for y, want in [(75, (0, 0, 255)), (135, (127, 64, 0)), (195, (255, 0, 96)), (225, (255, 0, 0))]:
                    for x in (right - 149, right - 121):
                        self.assertTrue(all(abs(a - b) <= 1 for a, b in zip(pixel(x, y), want)), (name, x, y, tuple(pixel(x, y))))
                    for x in (right - 151, right - 119):
                        self.assertEqual(tuple(pixel(x, y)), (255, 0, 0), (name, x, y))
            self.assertEqual(set((work / "drawn.ppm").read_bytes().split(b"\n", 3)[3][::3]), {255}, "not in video memory")
            self.assertEqual((work / "movie-boxes.ppm").read_bytes(), (work / "movie-wide.ppm").read_bytes())
            for scale in (1, 2):
                fmt, dims, depth, rgb = (work / f"{scale}x.ppm").read_bytes().split(b"\n", 3)
                w, h = 256 * scale, 240 * scale
                self.assertEqual((fmt, dims, depth, len(rgb)), (b"P6", f"{w} {h}".encode(), b"255", w*h*3))
                for x, color in [(8, "ff0000"), (16, "ff0000"), (24, "ff0000"),
                                 (31, "00ff00"), (32, "ff0000"), (33, "00ff00"), (48, "010203")]:
                    if scale == 2 and x == 48:  # scale change reconstructs from native 15-bit VRAM
                        continue
                    at = 3 * scale * (w*8 + x)
                    self.assertEqual(rgb[at:at+3].hex(), color, f"{scale}x at ({x},8): {result.stdout}")
