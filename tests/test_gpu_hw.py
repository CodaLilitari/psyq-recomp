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
            for x, plain, leaning in [(12, 6, 2), (60, 129, 52), (85, 193, 111), (107, 249, 231)]:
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
