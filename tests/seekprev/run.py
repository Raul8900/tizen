"""Host tests for Tizen's five-cell strip. Requires a Linux C11 compiler with
pthreads, or Zig cc (x86_64-windows-gnu) on Windows. No media or TV needed.
From the repository root run python3 -B tests/seekprev/run.py
"""
from pathlib import Path
import os
import re
import shlex
import subprocess
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = Path(os.environ.get("PREVIEW_ROOT", HERE.parents[1])).resolve()

def main():
    with TemporaryDirectory() as tmp:
        build = Path(tmp)
        # The test never calls SDL, GL, the media library, or storage functions.
        # Provide just declarations here. Unused sections are dropped at link.
        (build / "SDL2").mkdir()
        (build / "SDL2" / "SDL.h").write_text(
            "typedef unsigned Uint32;\n"
            "typedef struct SDL_Window SDL_Window;\n"
            "typedef struct SDL_KeyboardEvent SDL_KeyboardEvent;\n"
            "typedef union SDL_Event SDL_Event;\n"
            "char *SDL_GetBasePath(void);\n"
            "void SDL_free(void *);\n"
            "void SDL_Delay(unsigned);\n"
        )
        cc = shlex.split(os.environ.get("CC", "cc"))
        if os.name == "nt":
            # COFF can require references in dead sections to resolve. Give
            # public functions local linkage in a temporary copy so the C
            # compiler can drop unrelated entry points on Windows too.
            (build / "core").mkdir()
            for name in ("seekprev.c", "seekprev.h"):
                rel = Path("core") / name
                code = (ROOT / "src" / rel).read_text(encoding="utf8")
                code = re.sub(r"^(?=(?:int|double|void)\s+sp_\w+\()", "static ", code, flags=re.M)
                (build / rel).write_text(code, encoding="utf8")
            (build / "sys").mkdir()
            (build / "sys" / "statvfs.h").write_text(
                "struct statvfs { unsigned long f_bavail, f_frsize; };\n"
                "int statvfs(const char *, struct statvfs *);\n"
                "#include <direct.h>\n"
                "#define mkdir(path, mode) _mkdir(path)\n"
            )
            (build / "dlfcn.h").write_text(
                "#define RTLD_NOW 2\n#define RTLD_LOCAL 0\n"
                "void *dlopen(const char *, int);\nvoid *dlsym(void *, const char *);\n"
            )
            (build / "utime.h").write_text("#include <sys/utime.h>\n")
        exe = build / ("preview.exe" if os.name == "nt" else "preview")
        cmd = [*cc, "-std=gnu11", "-O2", "-pthread", "-Wall", "-Wextra",
               "-Wno-unused-parameter", "-Wno-misleading-indentation",
               "-Wno-unused-function",
               "-Wno-missing-field-initializers", "-ffunction-sections",
               "-fdata-sections", "-Wl,--gc-sections", "-I"+str(build),
               "-I"+str(ROOT / "src"), "-I"+str(ROOT / "third_party/stb"),
               "-I"+str(ROOT / "third_party/cjson"),
               str(HERE / "test_strip.c"), "-o", str(exe), "-lm"]
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True, timeout=30)

if __name__ == "__main__":
    main()
