"""The software renderer against pictures from a console: raster_probe.c draws scenes from ps1-tests by Jakub Czekanski, and
each checksum below is that of the console's own video memory there (gpu/*/vram.png, cut to 15 bits a pixel)."""
import hashlib
import subprocess
import tempfile
import unittest
from pathlib import Path

from cc import CC, EXE, EXTRA_FLAGS

HERE = Path(__file__).resolve().parent
RT = HERE.parent / "runtime"

CONSOLE = [
    # scene, (left, top, right, bottom), checksum of the capture
    ("triangle", (0, 0, 320, 512), "ae7baca7754bb7c8"),            # shaded, plain and dithered
    ("triangle", (512, 0, 1024, 512), "0fcfcce4447ccdb2"),
    ("quad", (0, 0, 320, 240), "1f611e7a64296d5b"),                # blended polygons that share edges
    ("uv-interpolation", (0, 0, 256, 256), "969caf7726926c3f"),    # two texels over 1 to 255 pixels
    ("uv-interpolation", (0, 256, 256, 512), "b37e3d7db2f6016c"),  # two colors, plain and dithered
    ("uv-interpolation", (256, 256, 512, 512), "cfd8012cd0ca0e50"),
    ("lines", (0, 0, 320, 240), "3807fd71040c3034"),
    ("transparency", (0, 0, 320, 240), "68e405b77557eb8a"),
    ("texture-flip", (0, 0, 516, 512), "edfe47ad3ee91a0f"),
    ("texture-flip", (516, 256, 1024, 512), "2216aa99d9079b83"),
]
WITHOUT_BIT_15 = bytes(i & 0x7F for i in range(256))


@unittest.skipUnless(CC, "needs a C11 compiler")
class Raster(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.work = Path(cls.tmp.name)
        binary = cls.work / ("raster" + EXE)
        subprocess.run([CC, "-std=c11", "-O2", *EXTRA_FLAGS, "-I", str(RT), str(HERE / "raster_probe.c"), str(RT / "gpu.c"),
                        "-o", str(binary)], check=True, timeout=120)
        subprocess.run([str(binary)], check=True, cwd=cls.work, timeout=60)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_every_pixel_is_the_consoles(self):
        for scene, (x0, y0, x1, y1), checksum in CONSOLE:
            with self.subTest(scene=scene, left=x0, top=y0):
                vram = (self.work / f"{scene}.bin").read_bytes()
                part = bytearray(b"".join(vram[(y * 1024 + x0) * 2:(y * 1024 + x1) * 2] for y in range(y0, y1)))
                part[1::2] = part[1::2].translate(WITHOUT_BIT_15)
                self.assertEqual(hashlib.sha256(part).hexdigest()[:16], checksum)

    def test_texel_times_colour(self):
        """Measured on 24 rectangles of gpu/rectangles there: the texel's five bits times the colour, by 16, cut to five bits."""
        vram = (self.work / "coloured.bin").read_bytes()
        pixel = lambda x, y: int.from_bytes(vram[(y * 1024 + x) * 2:][:2], "little")  # noqa: E731
        for row, colour in enumerate((0, 32, 100, 119, 128, 129, 200, 255, 128)):     # the last one is a raw texture
            for texel in range(32):
                bright = min(255, texel * colour // 16) >> 3
                self.assertEqual(pixel(texel, row), bright * 0x0421 | (0 if texel else 0x8000), (texel, colour))

    def test_where_a_texture_is_counted_from(self):
        """No console capture has such a case. In Mednafen 1.29's pictures of Mortal Kombat: Special Forces it is the leftmost
        corner, and of two equally far left the one that comes later on the way around. The steps are cut, so an exact half goes
        back towards that corner: line 14 of 28 shows row 15 counted from above and row 16 counted from below."""
        vram = (self.work / "corners.bin").read_bytes()
        rows = [int.from_bytes(vram[(14 * 1024 + x) * 2:][:2], "little") - 1 for x in (0, 64)]
        self.assertEqual(rows, [15, 16])


if __name__ == "__main__":
    unittest.main()
