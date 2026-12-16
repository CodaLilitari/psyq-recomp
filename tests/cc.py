"""The C compiler the tests use: $CC, else the first of gcc and clang that compiles C11 (on Windows also
LLVM's default install). A compiler that cannot, such as the gcc 2.95 that Free Pascal puts on PATH, is
skipped. Found by Vespera's Windows check, 15 December 2026."""
from __future__ import annotations

import os
import platform
import shutil
import subprocess
import tempfile
from pathlib import Path

WINDOWS = platform.system() == "Windows"
EXE = ".exe" if WINDOWS else ""
EXTRA_FLAGS = ["-D_CRT_SECURE_NO_WARNINGS"] if WINDOWS else []


def _works(cc: str) -> bool:
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) / "probe.c"
        source.write_text("#include <stdint.h>\n#include <string.h>\nint main(void) { uint32_t x = 0; return (int)x; }\n")
        try:
            return subprocess.run([cc, "-std=c11", "-c", str(source), "-o", str(Path(tmp) / "probe.o")],
                                  capture_output=True, timeout=60).returncode == 0
        except (OSError, subprocess.TimeoutExpired):
            return False


def find_cc() -> str | None:
    wanted = os.environ.get("CC")
    if wanted:
        return wanted if Path(wanted).exists() else shutil.which(wanted)
    candidates = [shutil.which("gcc"), shutil.which("clang")]
    if WINDOWS:
        candidates.append(r"C:\Program Files\LLVM\bin\clang.exe")
    for cc in candidates:
        if cc and Path(cc).exists() and _works(cc):
            return cc
    return None


CC = find_cc()
