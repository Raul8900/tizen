"""Run native startup tests locally. No Tizen SDK, media, network or TV required.

From the repository root run python3 -B tests/tizen_startup/run.py.
Set CC to a GNU C compiler with pthreads, e.g. zig cc -target x86_64-windows-gnu.
"""
import os
from pathlib import Path
import shlex
import subprocess
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = Path(os.environ.get("TIZEN_ROOT", HERE.parents[1])).resolve()


def main():
    with TemporaryDirectory() as tmp:
        build = Path(tmp)
        (build / "SDL2").mkdir()
        (build / "SDL2/SDL.h").write_text(
            "#pragma once\n"
            "typedef unsigned Uint32;\ntypedef int SDL_GLattr;\n"
            "Uint32 SDL_GetTicks(void);\n"
        )
        # host_bridge.h provides dlopen/dlsym declarations. Never load a library.
        (build / "dlfcn.h").write_text(
            "#define RTLD_DEFAULT ((void *)0)\n#define RTLD_NOW 2\n#define RTLD_GLOBAL 256\n"
        )
        exe = build / ("startup.exe" if os.name == "nt" else "startup")
        cc = shlex.split(os.environ.get("CC", "cc"))
        cmd = [*cc, "-std=gnu11", "-O2", "-pthread", "-Wall", "-Wextra",
               "-Wno-unused-parameter", "-Wno-misleading-indentation",
               "-Wno-missing-field-initializers", "-I" + str(build),
               "-I" + str(ROOT / "src"), str(HERE / "test_startup.c"), "-o", str(exe), "-lm"]
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True, timeout=30)


if __name__ == "__main__":
    main()
