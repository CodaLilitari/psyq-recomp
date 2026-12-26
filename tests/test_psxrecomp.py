"""The recompiler's command line on a main program and an overlay that use each other's functions."""
import contextlib
import io
import json
import re
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from asm import GP, RA, S7, SP, T0, V0, Asm  # noqa: E402
from recomp import psxrecomp  # noqa: E402

BASE, REGION = 0x80010000, 0x80100000


def programs() -> tuple[Asm, Asm]:
    main, overlay = Asm(BASE), Asm(REGION)
    main.label("main")
    main.addiu(SP, SP, -24); main.sw(RA, 20, SP)
    main.jal(REGION); main.nop()
    main.lw(RA, 20, SP); main.nop()
    main.jr(RA); main.addiu(SP, SP, 24)
    # The main program refers to none of these, and none starts with a stack frame.
    main.label("called")
    main.move(S7, RA); main.word(lambda: 0x0C000000 | (overlay.labels["back"] >> 2) & 0x03FFFFFF); main.nop()
    main.move(RA, S7); main.jr(RA); main.nop()
    main.label("installed"); main.jr(RA); main.li(V0, 2)
    main.label("listed"); main.jr(RA); main.li(V0, 3)
    main.label("unused"); main.jr(RA); main.li(V0, 4)
    # Data in front of it hides this one from anything but a reference.
    main.data(0xFFFFFFFF)
    main.label("behind data"); main.li(V0, 6); main.jr(RA); main.nop()

    overlay.label("start")
    overlay.addiu(SP, SP, -24); overlay.sw(RA, 20, SP)
    overlay.jal(main.labels["called"]); overlay.nop()
    overlay.jal(main.labels["behind data"]); overlay.nop()
    overlay.la(T0, main.labels["installed"]); overlay.sw(T0, 0, GP)
    overlay.lw(RA, 20, SP); overlay.nop()
    overlay.jr(RA); overlay.addiu(SP, SP, 24)
    overlay.label("back"); overlay.jr(RA); overlay.li(V0, 5)      # only `called` calls it
    overlay.data(main.labels["listed"])
    return main, overlay


class Overlays(unittest.TestCase):
    def test_reference_entry_is_private_for_main_and_overlay(self):
        main, overlay = programs()
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            (work / "main.exe").write_bytes(main.exe("main"))
            (work / "panel.bin").write_bytes(overlay.assemble())
            config = {"wrappers": {hex(main.labels["called"]): "on_call"},
                      "overlay_wrappers": {"panel": {hex(overlay.labels["back"]): "on_return"}}}
            settings = work / "config.json"
            settings.write_text(json.dumps(config))
            cmd = [str(work / "main.exe"), "--out", str(work / "out"), "--config", str(settings),
                   "--overlay", f"panel={work / 'panel.bin'}@{REGION:#x}"]
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(psxrecomp.main(cmd), 0)
            for prefix, name in (("recomp", "on_call"), ("ovl_panel", "on_return")):
                body = (work / f"out/{prefix}_000.c").read_text(encoding="utf-8")
                self.assertRegex(body, rf"\b{name}\(c, f_\w+_reference, 0x[0-9A-F]{{8}}u\);")
                self.assertNotIn("_reference", (work / f"out/{prefix}_table.c").read_text(encoding="utf-8"))
            for key in ["hooks", "overrides"]:
                settings.write_text(json.dumps({**config, key: {hex(main.labels["called"]): "other"}}))
                with self.assertRaisesRegex(SystemExit, "wrappers"):
                    psxrecomp.main(cmd)

    def test_functions_used_only_across_images(self):
        main, overlay = programs()
        with tempfile.TemporaryDirectory(prefix="psyq-recomp-overlay-") as folder:
            work = Path(folder)
            (work / "main.exe").write_bytes(main.exe("main"))
            (work / "panel.bin").write_bytes(overlay.assemble())
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(psxrecomp.main([str(work / "main.exe"), "--out", str(work / "out"),
                                                 "--overlay", f"panel={work / 'panel.bin'}@{REGION:#x}"]), 0)
            table = (work / "out/recomp_table.c").read_text(encoding="utf-8")
            overlay_table = (work / "out/ovl_panel_table.c").read_text(encoding="utf-8")
            report = (work / "out/recomp-report.txt").read_text(encoding="utf-8")
        found = {int(a, 16) for a in re.findall(r"\{ 0x([0-9A-F]{8})u, f_", table)}
        used = ("called", "installed", "listed", "behind data")
        self.assertEqual(found, {main.labels[n] for n in ("main", "unused", *used)})
        in_overlay = {int(a, 16) for a in re.findall(r"\{ 0x([0-9A-F]{8})u, (?:0x[0-9A-F]+u, )?f_panel_", overlay_table)}
        self.assertEqual(in_overlay, {overlay.labels["start"], overlay.labels["back"]})
        listed = report.split("functions nothing in this image refers to: 5\n", 1)[1].splitlines()[:5]
        self.assertEqual({int(line.split(",")[0], 16) for line in listed if line.endswith("; named by panel")},
                         {main.labels[n] for n in used})
        self.assertIn(f"  {main.labels['unused']:#010x}, 2 instructions", listed)


if __name__ == "__main__":
    unittest.main()
