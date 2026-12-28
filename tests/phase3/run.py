"""Compile and run Phase 3 cached seek commit wait tests."""
import os
from pathlib import Path
import shlex
import subprocess
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = Path(os.environ.get("TIZEN_ROOT", HERE.parents[1])).resolve()


def main():
    with TemporaryDirectory(prefix="tizen-phase3-") as tmp:
        build = Path(tmp).resolve()
        cc = shlex.split(os.environ.get("CC", "cc"), posix=(os.name != "nt"))
        exe = build / ("test_seek_wait.exe" if os.name == "nt" else "test_seek_wait")
        subprocess.run([
            *cc, "-std=c11", "-O2", "-UNDEBUG", "-Wall", "-Wextra", "-Werror",
            "-I" + str(ROOT / "src"), str(HERE / "test_seek_wait.c"), "-o", str(exe), "-lm"
        ], check=True, cwd=ROOT)
        subprocess.run([str(exe)], check=True, timeout=15)


if __name__ == "__main__":
    main()
