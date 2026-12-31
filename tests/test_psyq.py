"""PSY-Q's library functions in C (runtime/psyq.h): that they do what they are for, and that they give what the library gives.

Each checksum below is the library's own. psyq_probe.c calls a function for every angle, for all numbers of up to 24 bits, or
for a million matrices and vectors, always the same ones, and adds up what it gives and what is in the GTE afterwards. It was
linked once with the recompiled library of a game (SLUS_008.24), and here it is linked with the C."""
import math
import subprocess
import tempfile
import unittest
from pathlib import Path

from cc import CC, EXE, EXTRA_FLAGS

HERE = Path(__file__).resolve().parent
RT = HERE.parent / "runtime"

LIBRARY = {
    "rsin": "660f4555b8a8df71", "rcos": "f4548a05f4204ad7", "ratan2": "8c32b37ec4a3c8ba",
    "square_root0": "5e5d043af3fa6216", "square_root12": "7f4dc91c6e78a81c",
    "vector_normal": "d28ae74bb3209000", "vector_normal_s": "3b73cade696dfb8b", "vector_normal_ss": "3b73cade696dfb8b",
    "rot_matrix": "c33cd8709bda88bc", "rot_matrix_yxz": "07eaf0242d237c03", "rot_matrix_zxy": "4d354b86d7332ca7",
    "rot_matrix_gte": "67f50cfa8d7cda02", "rot_matrix_yxz_gte": "77ce9a25d6b77ec4", "rot_matrix_zyx_gte": "9a6190ad20a41fea",
    "mul_matrix0": "5059ac944bc565e2", "mul_matrix": "79890cdf832c7aeb", "mul_matrix2": "a0b435f5c5e545f6",
    "apply_matrix_sv": "5fa26acfed3fa8bb", "apply_matrix_lv": "13e7de059a8b9051",
    "settings": "99242b0fb3a84153", "fog": "887a34a273d39017",          # settings: to and from the GTE, and a point through it
    "divide_f4": "07328bf90ab05aa4",
    "packets": "0f58e24da4c20634", "default_settings": "1b73392646589c18",
    "sound": "0b726b403fcd16c4", "frames": "8578772213e945ee",
}


def turn(axis: str, angle: int) -> list[list[float]]:
    s, c = math.sin(math.tau * angle / 4096), math.cos(math.tau * angle / 4096)
    return {"x": [[1, 0, 0], [0, c, -s], [0, s, c]], "y": [[c, 0, s], [0, 1, 0], [-s, 0, c]],
            "z": [[c, -s, 0], [s, c, 0], [0, 0, 1]]}[axis]


def product(a, b):
    return [[sum(a[r][k] * b[k][c] for k in range(3)) for c in range(len(b[0]))] for r in range(3)]


def matrix(numbers) -> list[list[float]]:
    return [[n / 4096 for n in numbers[r:r + 3]] for r in (0, 3, 6)]


@unittest.skipUnless(CC, "needs a C11 compiler: gcc, clang, or $CC")
class Psyq(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.probe = Path(cls.tmp.name) / ("psyq_probe" + EXE)
        sources = [HERE / "psyq_probe.c", *sorted(RT.glob("psyq*.c")), RT / "port.c", RT / "gte.c"]
        subprocess.run([CC, "-std=c11", "-O2", "-fwrapv", "-fno-strict-aliasing", *EXTRA_FLAGS, "-I", str(RT),
                        *map(str, sources), "-o", str(cls.probe)], check=True, timeout=120)
        cls.numbers, cls.vectors = ([line.split() for line in cls.ask(name).splitlines()] for name in ("numbers", "vectors"))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    @classmethod
    def ask(cls, *what: str) -> str:
        return subprocess.run([str(cls.probe), *what], check=True, capture_output=True, text=True, timeout=300).stdout

    def given(self, name: str) -> dict:
        found = {words[1]: int(words[2]) for words in self.numbers if words[0] == name}
        self.assertTrue(found)
        return found

    def test_polygon_packet_headers(self):
        # US Teras Kasi looks up all eight through a function table. Only the
        # DMA length and GPU command change in a pre-filled packet.
        heads = ((4, 0x20), (7, 0x24), (6, 0x30), (9, 0x34),
                 (5, 0x28), (9, 0x2c), (8, 0x38), (12, 0x3c))
        self.assertEqual(self.ask("polygons").splitlines(),
                         [f"a5a5a5{n:02x}a5a5a5{cmd:02x}" + "a5" * 48 for n, cmd in heads])

    def test_fixed_mdec_tail(self):
        # One block with and without a nonzero AC. The command is preserved
        # even when its size is smaller or larger than the padded result.
        self.assertEqual(self.ask("padding").splitlines(),
                         [f"{n} 3800 c00 {tail}" for tail in ("fe00 68 65", "1 70 66") for n in (1, 8, 64)])

    def test_scrambled_frames(self):
        # Whatever the head says, the codes are those of the plain frame. The version decides where the 64 ends begin.
        rows = [row.split() for row in self.ask("scrambled").splitlines()]
        self.assertEqual([(row[0], row[1], row[4]) for row in rows], [(v, "1", "same") for v in "2233"])
        for version, _, used, ends, _ in rows:
            self.assertEqual(int(ends), 64 + (int(used) % 2 if version == "2" else 0))

    def test_pad_and_card_bios_protocol(self):
        # Independent port sizes, a second-slot clear and clobbered argument registers.
        calls = self.ask("pads").replace("BIOS function ", "").replace("system call ", "SYS ").splitlines()
        self.assertEqual(calls, [
            "SYS 1", "B0:57", "A0:44", "B0:5B 0", "B0:15 20000001 80040000", "B0:5B 0",
            "SYS 1", "B0:57", "A0:44", "B0:5B 0", "B0:12 80050000 22 80050022 20", "ports 112",
            "B0:13", "B0:5B 0", "start 15b",
            "B0:5B 0", "SYS 1", "B0:4A 1", "SYS 1", "B0:56", "A0:44", "SYS 1", "B0:57", "A0:44", "SYS 2",
            "SYS 1", "B0:4B", "B0:5B 0", "SYS 2",
            "B0:50 10", "B0:4E 10 3f 0", "clear 14e",
            "SYS 1", "B0:4C", "SYS 2", "SR 401",
        ])

    def test_planes_transform_stack_and_image_stream(self):
        # Observed at the US Teras Kasi entry points with made-up arguments.
        # Empty pops and truncated or overflowing blocks have defined safe results.
        rows = [row.split() for row in self.ask("planes").splitlines()]
        self.assertEqual(rows[0], "20010 40020 60030 80040 50 c0060 e0070 100080".split())
        self.assertEqual(rows[1], "10001 20002 30003 40004 5 60006 70007 80008".split())
        self.assertEqual(rows[2], rows[1])
        self.assertEqual([list(map(int, line)) for line in rows[3:8]], [
            [far, 20971520, near, 20971520]
            for far, near in [(-2304, -11520), (-25, -127), (49, 246), (-497, -2486), (0, 0)]])
        self.assertEqual(rows[8:], ["72 9 12 20 56 64".split(), "24 2 0 0 12 20".split()])

    def test_earlier_turns_and_packets(self):
        # Compare outputs of the two orders, the same-buffer transpose, and
        # drawing with and without a window against calls on SLUS_005.62.
        lines = [line.split() for line in self.ask("early").splitlines()]
        self.assertEqual([list(map(int, line)) for line in lines[:4]], [
            [4096, -6, 6, 7, 4095, -6, -6, 7, 4096, 4096, -6, 6, 6, 4096, -6, -6, 6, 4096],
            [3492, -1447, 1567, 2000, 3262, -1447, -738, 2001, 3492, 3492, -893, 1934, 1446, 3721, -893, -1567, 1446, 3492],
            [0, 0, 4096, -4028, 718, 0, -720, -4028, 0, 0, -2667, -3105, 0, -3105, 2667, -4096, 0, 0],
            [1, 4, 7, 4, 5, 8, 7, 8, 9],
        ])
        self.assertEqual(lines[4:], [
            "a4a3a2a1 2456789 0 0 2456789 e1000dcd 0".split(),
            "a5a3a2a1 2456789 e2018b9f 0 2456789 e1000dcd e2018b9f".split(),
        ])

    def test_everything_is_the_librarys(self):
        for name, checksum in LIBRARY.items():
            with self.subTest(name):
                self.assertEqual(self.ask(name).split()[-1], checksum)

    def test_sines_are_the_nearest_whole_numbers(self):
        for name, function in (("rsin", math.sin), ("rcos", math.cos)):
            given = self.given(name)
            self.assertEqual(len(given), 4096)
            for angle, value in given.items():
                self.assertLess(abs(value - 4096 * function(math.tau * int(angle) / 4096)), 0.5)
        self.assertEqual(self.given("rsin")["1024"], 4096)

    def test_roots_are_a_little_too_small(self):
        for name, one in (("root0", 1), ("root12", 4096)):
            for number, value in self.given(name).items():
                exact = math.sqrt(int(number) * one)
                self.assertLessEqual(value, exact)
                self.assertGreater(value, exact * 0.992 - 2)
        self.assertEqual((self.given("root0")["0"], self.given("root0")["100"], self.given("root12")["100"]), (0, 10, 640))

    def test_the_angle_of_a_point(self):
        for point, angle in self.given("ratan2").items():
            y, x = map(int, point.split(","))
            self.assertLess(abs(angle - math.atan2(y, x) * 4096 / math.tau), 1, point)

    def test_turns_are_multiplied_in_the_order_of_their_letters(self):
        orders = {"rot_matrix": "xyz", "rot_matrix_yxz": "yxz", "rot_matrix_zxy": "zxy",
                  "rot_matrix_gte": "xyz", "rot_matrix_yxz_gte": "yxz", "rot_matrix_zyx_gte": "zyx"}
        seen = set()
        for name, angles, *elements in (words for words in self.vectors if words[0] in orders):
            by = dict(zip("xyz", map(int, angles.split(","))))
            first, second, third = (turn(axis, by[axis]) for axis in orders[name])
            self.near(matrix(list(map(int, elements))), product(product(first, second), third), 4 / 4096)
            seen.add(name)
        self.assertEqual(seen, set(orders))

    def test_products(self):
        for name, *numbers in self.vectors:
            products = ("mul_matrix0", "apply_matrix_sv", "apply_matrix_lv", "vector_normal")
            n = list(map(int, numbers)) if name in products else []
            if name == "mul_matrix0":
                self.near(matrix(n[18:]), product(matrix(n[:9]), matrix(n[9:18])), 1.1 / 4096)
            elif name.startswith("apply"):
                self.near([[x] for x in n[12:]], product(matrix(n[:9]), [[x] for x in n[9:12]]), 1)
            elif name == "vector_normal":
                self.assertEqual(n[6], sum(x * x for x in n[:3]))
                if n[6] > 100:
                    self.near([[x / 4096] for x in n[3:6]], [[x / math.sqrt(n[6])] for x in n[:3]], 0.009)

    def test_pieces_fill_the_surface(self):
        """A square of 512 by 256 points, cut twice"""
        pieces = [words[1:] for words in self.vectors if words[0] == "piece"]
        self.assertEqual({(size, color) for size, color, *_ in pieces}, {("5", "28112233")})
        places = [list(zip(*[iter(map(int, p[2:]))] * 2)) for p in pieces]
        boxes = {(min(x for x, _ in p), min(y for _, y in p)) for p in places}
        self.assertEqual(boxes, {(x, y) for x in range(-256, 256, 128) for y in range(-128, 128, 64)})
        for p in places:                                                    # corners as the GPU wants them, in a Z
            self.assertEqual(sorted(p), sorted((x, y) for x in {p[0][0], p[3][0]} for y in {p[0][1], p[3][1]}))
            self.assertEqual((abs(p[0][0] - p[3][0]), abs(p[0][1] - p[3][1])), (128, 64))

    def test_frames_of_movies(self):
        """Two that are put together by hand, from the codes in psx-spx. The scale goes into the upper bits of a block's level."""
        block = ["0000000101", "110", "0111", "000001" "1010101010101010", "10"]
        self.assertEqual(self.ask("frame", "2", "3", "6", "".join(block) + "0111111111").split(),
                         ["0006", "3800", "0C05", "0001", "07FF", "AAAA", *["FE00"] * 8])
        differences = {"011": "0404", "010": "07FC",                                                    # Cr and Cb
                       "001": "0404", "0111": "0410", "000": "040C", "100": "040C"}                     # four of light
        self.assertEqual(self.ask("frame", "3", "1", "8", "".join(code + "10" for code in differences) + "1111111111").split(),
                         ["0008", "3800", *(word for level in differences.values() for word in (level, "FE00")), *["FE00"] * 4])

    def near(self, a, b, most):
        self.assertLessEqual(max(abs(x - y) for p, q in zip(a, b) for x, y in zip(p, q)), most)

    def test_the_start(self):
        """Interrupts are on afterwards, and so is the GTE. What is asked of the BIOS is what the library asks."""
        said = self.ask("start").splitlines()
        begins = ["system call 1", "BIOS function B0:56", "BIOS function A0:44", "system call 2", "SR 40000401"]
        self.assertEqual(said[:10], begins * 2)
        self.assertEqual(said[10:17], [f"control {n} {value}" for n, value in
                                       ((24, 0), (25, 0), (26, 1000), (27, -4194), (28, 0x1400000), (29, 341), (30, 256))])
        self.assertEqual(said[17:], ["system call 1", "system call 1", "system call 2", "were on 1, then 0, SR 40000401"])


if __name__ == "__main__":
    unittest.main()
